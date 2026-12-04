/* Drive shader-visible write-watch scans through the XS submit path.
 * Run with XS_COALESCE_MS=0 to resubmit the same completed command list.
 * XS_WATCH_TIMING=1 enables per-submit timing for --timing and --rewrite. */
#include "d3d12_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s returned %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef void (WINAPI *srv_fn)(void *, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *copy_fn)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
        D3D12_DESCRIPTOR_HEAP_TYPE);

enum { PAGE = 4096, WIDTH = 16 * PAGE, PAGE_SLOTS = PAGE / XS_DESC_INC_CBV_SRV_UAV, PAGES = 256,
        ACTIVE = 96, WARMUP = 4, PASSES = 24 };

static D3D12_CPU_DESCRIPTOR_HANDLE handle(struct xs_desc_heap *heap, unsigned int slot)
{
    return (D3D12_CPU_DESCRIPTOR_HANDLE){(UINT_PTR)(heap->shadow_cpu + (SIZE_T)slot * heap->xbox_inc)};
}

static void write_view(struct xs_desc_heap *heap, unsigned int slot, UINT64 va, bool cbv)
{
    UINT32 view[] = {(UINT32)va, ((va >> 32) & 0xffffu) | (cbv ? 16u << 16 : 0),
            cbv ? 1 : 16, cbv ? 0x2403c : 0x31014204};

    memcpy((void *)handle(heap, slot).ptr, view, sizeof(view));
}

static int submit(struct xs_cmd_queue *queue, struct xs_cmd_list *list, ID3D12Fence *fence, HANDLE done, UINT64 value)
{
    EXPECT(list->host_cl);
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
    return 0;
}

int main(int argc, char **argv)
{
    const bool rewrite = argc == 2 && !strcmp(argv[1], "--rewrite");
    const bool timing = rewrite || (argc == 2 && !strcmp(argv[1], "--timing"));
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            timing ? PAGES * PAGE_SLOTS : 2 * PAGE_SLOTS, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_RESOURCE_DESC resource_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = WIDTH,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    const D3D12_SHADER_RESOURCE_VIEW_DESC texture_desc = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM,
            .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Texture2D.MipLevels = 1};
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list;
    struct xs_desc_heap *heap;
    struct xs_resource *first, *second;
    ID3D12Fence *fence;
    void *allocator, *data;
    BYTE token[XS_DESC_INC_CBV_SRV_UAV];
    UINT64 va;
    unsigned int pass, slot;

    EXPECT((argc == 1 || timing) && dll && done);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    EXPECT(heap->shadow_watch_active);
    device->in_3d_world = 2;
    EXPECT((data = VirtualAlloc(NULL, WIDTH, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    va = (UINT_PTR)data;
    CHECK(METHOD(device, 44, placed_fn)(device, va, &resource_desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&first));
    CHECK(METHOD(list, 9, close_fn)(list));

    for (slot = 0; slot < heap_desc.NumDescriptors; ++slot)
        if (slot % PAGE_SLOTS < ACTIVE) write_view(heap, slot, va + (slot % ACTIVE) * 256, slot % 2);

    if (timing)
    {
        for (pass = 0; pass <= PASSES; ++pass)
        {
            /* Dirty each page with either one changed record or all active slots rewritten. */
            for (slot = 0; slot < heap_desc.NumDescriptors; slot += PAGE_SLOTS)
            {
                unsigned int i, count = rewrite ? ACTIVE : 1;

                for (i = 0; i < count; ++i)
                    write_view(heap, slot + i, va + ((slot + i) % ACTIVE + pass % 2) * 256, i % 2);
            }
            device->dbg_present_count = 50 * pass;
            if (submit(queue, list, fence, done, pass + 1)) return 2;
            EXPECT(heap->entries[0].staged_host_va == first->host_va + (pass % 2) * 256);
            if (pass == WARMUP) puts("descriptor watch warmup complete");
        }
    }
    else
    {
        METHOD(device, 18, srv_fn)(device, NULL, &texture_desc, handle(heap, PAGE_SLOTS));
        memcpy(token, (const void *)handle(heap, PAGE_SLOTS).ptr, sizeof(token));
        memcpy((void *)handle(heap, PAGE_SLOTS + 1).ptr, token, sizeof(token));
        if (submit(queue, list, fence, done, 1)) return 2;
        EXPECT(heap->entries[0].kind == XS_DESC_SRV && heap->entries[0].staged_host_va == first->host_va);
        EXPECT(heap->entries[1].kind == XS_DESC_CBV && heap->entries[1].staged_host_va == first->host_va + 256);
        EXPECT(heap->entries[PAGE_SLOTS + 1].kind == XS_DESC_SRV && heap->entries[PAGE_SLOTS + 1].mirrored_src_heap_id);
        EXPECT(heap->entries[PAGE_SLOTS - 1].kind == XS_DESC_EMPTY);

        METHOD(device, 24, copy_fn)(device, 1, handle(heap, 0), handle(heap, 1), heap_desc.Type);
        METHOD(device, 24, copy_fn)(device, 1, handle(heap, PAGE_SLOTS - 1), handle(heap, 1), heap_desc.Type);
        METHOD(device, 24, copy_fn)(device, 1, handle(heap, PAGE_SLOTS + 1), handle(heap, 1), heap_desc.Type);
        EXPECT(heap->entries[0].kind == XS_DESC_CBV && heap->entries[PAGE_SLOTS - 1].kind == XS_DESC_CBV);
        write_view(heap, 0, va, false);
        memset((void *)handle(heap, PAGE_SLOTS - 1).ptr, 0, heap->xbox_inc);
        memcpy((void *)handle(heap, PAGE_SLOTS + 1).ptr, token, sizeof(token));
        if (submit(queue, list, fence, done, 2)) return 2;
        EXPECT(heap->entries[0].kind == XS_DESC_SRV && heap->entries[0].staged_host_va == first->host_va);
        EXPECT(heap->entries[PAGE_SLOTS - 1].kind == XS_DESC_EMPTY);
        EXPECT(heap->entries[PAGE_SLOTS + 1].kind == XS_DESC_SRV && heap->entries[PAGE_SLOTS + 1].mirrored_src_heap_id);

        CHECK(METHOD(device, 44, placed_fn)(device, va, &resource_desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
        EXPECT(second->host_va != first->host_va);
        write_view(heap, 0, va, false);
        if (submit(queue, list, fence, done, 3)) return 2;
        EXPECT(heap->entries[0].staged_host_va == second->host_va);
        EXPECT(heap->entries[1].staged_host_va == second->host_va + 256);
        IUnknown_Release((IUnknown *)second);
        write_view(heap, 0, va, false);
        if (submit(queue, list, fence, done, 4)) return 2;
        EXPECT(heap->entries[0].staged_host_va == first->host_va);
        EXPECT(heap->entries[1].staged_host_va == first->host_va + 256);
        puts("watched descriptors followed byte restoration, clearing and backing replacement");
    }

    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)first);
    IUnknown_Release((IUnknown *)device);
    VirtualFree(data, 0, MEM_RELEASE);
    CloseHandle(done);
    return 0;
}

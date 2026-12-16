/* Lifecycle test: an occupied texture descriptor retains its old view until the replacement upload is safe. */
#include "d3d12_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "line %d: %s returned %#lx\n", __LINE__, #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef void (WINAPI *srv_fn)(void *, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *uav_fn)(void *, void *, void *, const D3D12_UNORDERED_ACCESS_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *copy_desc_fn)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
        D3D12_DESCRIPTOR_HEAP_TYPE);
typedef void (WINAPI *set_table_fn)(void *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
typedef HRESULT (WINAPI *root_fn)(void *, UINT, const void *, SIZE_T, REFIID, void **);
typedef void (WINAPI *set_heaps_fn)(void *, UINT, void *const *);
typedef void (WINAPI *set_root_fn)(void *, void *);
typedef HRESULT (CDECL *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
        ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef HRESULT (WINAPI *reset_fn)(void *, void *, void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);

static int create_texture_token(HMODULE dll, struct xs_device *device, struct xs_resource **texture, UINT32 *token)
{
    const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_SHADER_RESOURCE_VIEW_DESC view = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM,
            .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Texture2D.MipLevels = 1};
    static BYTE upload_marker;

    CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)texture));
    METHOD(device, 18, srv_fn)(device, *texture, &view, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)token});
    EXPECT(token[0] == XS_DESC_TOKEN_MAGIC && token[3]);

    /* Only the epoch and CPU-backed flags affect this lifecycle check. No upload is required to exercise them. */
    (*texture)->is_placed_x = true;
    (*texture)->cpu_ptr = &upload_marker;
    (*texture)->xg_comp = &upload_marker;
    (*texture)->last_scan_ms = 0;
    (*texture)->texture_upload_epoch = UINT64_MAX;
    return 0;
}

static void *host_view(const struct xs_desc_heap *heap)
{
    void *view;
    memcpy(&view, (const void *)heap->host_cpu_start.ptr, sizeof(view));
    return view;
}

enum { PUBLISHERS = 8, SLOTS = 1u << XS_DESC_PAGE_SHIFT, OWNERS = 160 };

struct publisher
{
    struct xs_device *device;
    struct xs_desc_heap *dst, *src;
    HANDLE start;
    UINT page, odd_only;
};

static DWORD WINAPI publish_page(void *arg)
{
    struct publisher *p = arg;
    copy_desc_fn copy = METHOD(p->device, 24, copy_desc_fn);
    UINT pass, i, base = p->page * SLOTS;

    if (WaitForSingleObject(p->start, 5000) != WAIT_OBJECT_0) return 1;
    for (pass = 0; pass < 16; ++pass)
    {
        for (i = p->odd_only; i < SLOTS / 2; i += 1 + p->odd_only)
        {
            /* Mix hot chains, repeated copies and moves between buckets.
             * The final pass restores the source order on every page. */
            UINT from = pass == 15 ? i : pass % 4 == 0 ? p->odd_only : (i + 14 * (pass / 2)) % (SLOTS / 2);
            D3D12_CPU_DESCRIPTOR_HANDLE dst = {(SIZE_T)p->dst->shadow_cpu + (base + 2 * i) * p->dst->xbox_inc};
            D3D12_CPU_DESCRIPTOR_HANDLE src = {(SIZE_T)p->src->shadow_cpu + (base + 2 * from) * p->src->xbox_inc};

            /* A single token can be deferred until the next bind or submit. */
            copy(p->device, 2, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    }
    return 0;
}

static int check_parallel_revocation(HMODULE dll, struct xs_device *device)
{
    const D3D12_DESCRIPTOR_HEAP_DESC visible = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            PUBLISHERS * SLOTS, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_DESCRIPTOR_HEAP_DESC cpu = {visible.Type, visible.NumDescriptors};
    const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    struct publisher jobs[PUBLISHERS];
    struct xs_resource *owners[OWNERS];
    struct xs_desc_heap *dst, *src;
    HANDLE threads[PUBLISHERS], start;
    UINT phase, i;
    DWORD result;

    CHECK(METHOD(device, 14, heap_fn)(device, &visible, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&dst));
    CHECK(METHOD(device, 14, heap_fn)(device, &cpu, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&src));
    /* More owners than buckets forces collisions even with ideal hashing. */
    for (i = 0; i < OWNERS; ++i)
        CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&owners[i]));
    for (i = 0; i < cpu.NumDescriptors; ++i)
        METHOD(device, 18, srv_fn)(device, owners[i / 2 % OWNERS], NULL,
                (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)src->shadow_cpu + i * src->xbox_inc});

    for (phase = 0; phase < 2; ++phase)
    {
        EXPECT((start = CreateEventW(NULL, TRUE, FALSE, NULL)));
        for (i = 0; i < PUBLISHERS; ++i)
        {
            jobs[i] = (struct publisher){device, dst, src, start, i, phase};
            EXPECT((threads[i] = CreateThread(NULL, 0, publish_page, &jobs[i], 0, NULL)));
        }
        EXPECT(SetEvent(start));
        /* Release even owners while the workers rewrite only odd pairs.
         * Publishers and release can share chains but never a live source. */
        if (phase)
            for (i = 0; i < OWNERS; i += 2)
            {
                EXPECT(!IUnknown_Release((IUnknown *)owners[i]));
                owners[i] = NULL;
            }
        EXPECT(WaitForMultipleObjects(PUBLISHERS, threads, TRUE, 10000) == WAIT_OBJECT_0);
        for (i = 0; i < PUBLISHERS; ++i)
        {
            EXPECT(GetExitCodeThread(threads[i], &result) && !result);
            CloseHandle(threads[i]);
        }
        CloseHandle(start);
        for (i = 0; i < visible.NumDescriptors; ++i)
        {
            if (dst->entries[i].res != owners[i / 2 % OWNERS] || src->entries[i].res != owners[i / 2 % OWNERS])
            {
                fprintf(stderr, "phase %u slot %u expected %p, source %p, destination %p\n",
                        phase, i, owners[i / 2 % OWNERS], src->entries[i].res, dst->entries[i].res);
                return 2;
            }
        }
    }
    for (i = 1; i < OWNERS; i += 2)
        EXPECT(!IUnknown_Release((IUnknown *)owners[i]));
    for (i = 0; i < visible.NumDescriptors; ++i)
    {
        EXPECT(!dst->entries[i].res && dst->entries[i].kind == XS_DESC_EMPTY);
        EXPECT(!src->entries[i].res && src->entries[i].kind == XS_DESC_EMPTY);
    }
    IUnknown_Release((IUnknown *)src);
    IUnknown_Release((IUnknown *)dst);
    puts("Parallel descriptor copies, collision handling and concurrent revocation passed.");
    return 0;
}

static int check_revocation(HMODULE dll, struct xs_device *device, bool paged)
{
    const UINT32 step = 1u << XS_DESC_PAGE_SHIFT, base = XS_DESC_STATIC_END;
    const D3D12_DESCRIPTOR_HEAP_DESC visible = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            paged ? base + (XS_DESC_POOL_PAGES + 1) * step : 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_DESCRIPTOR_HEAP_DESC cpu = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
    const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {.Format = desc.Format, .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D};
    struct xs_desc_heap *heap, *source;
    struct xs_resource *first, *second;
    D3D12_CPU_DESCRIPTOR_HANDLE dst, src;
    copy_desc_fn copy = METHOD(device, 24, copy_desc_fn);
    UINT32 i, page = 0, pending, last = base + XS_DESC_POOL_PAGES * step;
    void *old, *replacement = NULL, *current;

    CHECK(METHOD(device, 14, heap_fn)(device, &visible, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    CHECK(METHOD(device, 14, heap_fn)(device, &cpu, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&source));
    CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&first));
    CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
    src.ptr = (UINT_PTR)source->shadow_cpu;
    dst.ptr = (UINT_PTR)heap->shadow_cpu;
    METHOD(device, 18, srv_fn)(device, first, NULL, src);
    METHOD(device, 19, uav_fn)(device, first, NULL, &uav, (D3D12_CPU_DESCRIPTOR_HANDLE){src.ptr + source->xbox_inc});
    copy(device, 2, dst, src, visible.Type);
    copy(device, 2, (D3D12_CPU_DESCRIPTOR_HANDLE){dst.ptr + 2 * heap->xbox_inc}, src, visible.Type);
    EXPECT(heap->entries[0].res == first && heap->entries[1].res == first && heap->entries[1].kind == XS_DESC_UAV);
    old = host_view(heap);
    if (paged)
    {
        copy(device, 2, (D3D12_CPU_DESCRIPTOR_HANDLE){dst.ptr + (SIZE_T)base * heap->xbox_inc}, src, visible.Type);
        EXPECT(heap->ring_pt && (page = heap->ring_pt[base >> XS_DESC_PAGE_SHIFT]));
        device->dbg_present_count += 64;
        device->submit_epoch += 2;
    }
    METHOD(device, 18, srv_fn)(device, second, NULL, src);
    METHOD(device, 18, srv_fn)(device, second, NULL, (D3D12_CPU_DESCRIPTOR_HANDLE){src.ptr + source->xbox_inc});
    copy(device, 2, (D3D12_CPU_DESCRIPTOR_HANDLE){dst.ptr + 2 * heap->xbox_inc}, src, visible.Type);
    if (paged)
    {
        for (i = base + step; i <= last; i += step)
            copy(device, 2, (D3D12_CPU_DESCRIPTOR_HANDLE){dst.ptr + (SIZE_T)i * heap->xbox_inc}, src, visible.Type);
        EXPECT(!heap->ring_pt[base >> XS_DESC_PAGE_SHIFT] && heap->ring_pt[last >> XS_DESC_PAGE_SHIFT] == page);
        memcpy(&replacement, (void *)(heap->host_cpu_start.ptr + (SIZE_T)page * step * heap->host_inc), sizeof(replacement));
        EXPECT(replacement && replacement != old);
    }
    /* A fresh guest write need not have reached the host at the time of Release. */
    memcpy(heap->shadow_cpu, source->shadow_cpu, source->xbox_inc);
    pending = heap->pending_count;
    EXPECT(!IUnknown_Release((IUnknown *)first));
    EXPECT(old && old != host_view(heap) && !heap->entries[0].res && !heap->entries[1].res);
    EXPECT(heap->entries[2].res == second && heap->entries[3].res == second);
    EXPECT(!memcmp(heap->shadow_cpu, source->shadow_cpu, source->xbox_inc));
    if (paged)
    {
        EXPECT(!heap->ring_pt[base >> XS_DESC_PAGE_SHIFT] && heap->pending_count == pending);
        EXPECT(!heap->entries[base].res && !heap->entries[base + 1].res);
        memcpy(&current, (void *)(heap->host_cpu_start.ptr + (SIZE_T)page * step * heap->host_inc), sizeof(current));
        EXPECT(current == replacement && heap->entries[last].res == second);
    }
    EXPECT(!IUnknown_Release((IUnknown *)second));
    EXPECT(!heap->entries[2].res && !source->entries[0].res);
    IUnknown_Release((IUnknown *)source);
    IUnknown_Release((IUnknown *)heap);
    puts("Released texture copies revoked without a rebind. Replacement views and guest bytes survived.");
    return 0;
}

int main(int argc, char **argv)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC source_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, 0, 0};
    const BOOL hold = argc == 2 && !strcmp(argv[1], "--hold");
    const BOOL paged = argc == 2 && !strcmp(argv[1], "--revoke-paged");
    const BOOL revoke = paged || (argc == 2 && !strcmp(argv[1], "--revoke"));
    const BOOL parallel = argc == 2 && !strcmp(argv[1], "--parallel-revoke");
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_cmd_alloc *allocator;
    struct xs_cmd_list *list;
    struct xs_desc_heap *heap, *source;
    struct xs_resource *textures[3];
    UINT32 tokens[3][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)] = {{0}};
    const D3D12_DESCRIPTOR_RANGE root_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    const D3D12_ROOT_PARAMETER root_param = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
            .DescriptorTable = {1, &root_range}};
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {1, &root_param};
    ID3DBlob *blob;
    void *root;
    ID3D12Fence *fence;
    HANDLE done;
    void *old_view;
    UINT i;

    EXPECT((argc == 1 || hold || revoke || parallel) && dll);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    if (revoke || parallel)
    {
        int status = parallel ? check_parallel_revocation(dll, device) : check_revocation(dll, device, paged);
        IUnknown_Release((IUnknown *)device);
        return status;
    }
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&allocator));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    CHECK(METHOD(device, 14, heap_fn)(device, &source_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&source));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, D3D12_FENCE_FLAG_NONE, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    done = CreateEventW(NULL, FALSE, FALSE, NULL);
    EXPECT(done);
    {
        serialize_fn serialize = (serialize_fn)GetProcAddress(GetModuleHandleA("wined3d.dll"), "vkd3d_serialize_root_signature");
        EXPECT(serialize);
        CHECK(serialize(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
        CHECK(METHOD(device, 16, root_fn)(device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                GUID_EXPORT(IID_ID3D12RootSignature), &root));
        ID3D10Blob_Release(blob);
    }
    METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
    METHOD(list, 33, set_root_fn)(list, root);
    for (i = 0; i < 3; ++i)
        EXPECT(!create_texture_token(dll, device, &textures[i], tokens[i]));

    /* Install the original texture, then request a compatible replacement through CopyDescriptorsSimple. */
    METHOD(device, 18, srv_fn)(device, textures[0], NULL,
            (D3D12_CPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    old_view = host_view(heap);
    EXPECT(old_view && heap->entries[0].res == textures[0]);
    memcpy(source->shadow_cpu, tokens[1], sizeof(tokens[1]));
    memcpy(source->shadow_cpu + source->xbox_inc, tokens[0], sizeof(tokens[0]));
    METHOD(device, 24, copy_desc_fn)(device, 2,
            (D3D12_CPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu},
            (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)source->shadow_cpu}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    if (hold)
        EXPECT(heap->pending_textures && heap->entries[0].res == textures[0] && host_view(heap) == old_view);
    else
        EXPECT(heap->entries[0].res == textures[1] && host_view(heap) != old_view);

    /* Supersede the pending request with a raw placement before its first dirty scan creates an XG layout. */
    textures[2]->is_raw_placed = true;
    textures[2]->xg_comp = NULL;
    textures[2]->texture_upload_epoch = 0;
    memcpy(source->shadow_cpu, tokens[2], sizeof(tokens[2]));
    METHOD(device, 24, copy_desc_fn)(device, 2,
            (D3D12_CPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu},
            (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)source->shadow_cpu}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    if (hold)
        EXPECT(heap->pending_textures && heap->pending_textures->src_gen == tokens[2][3]
                && heap->entries[0].res == textures[0] && host_view(heap) == old_view);
    else
        EXPECT(heap->entries[0].res == textures[2] && host_view(heap) != old_view);

    /* The guest token remains the pending request. It cannot publish while its submission is incomplete. */
    textures[2]->texture_upload_epoch = UINT64_MAX;
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    if (hold)
        EXPECT(heap->pending_textures && heap->entries[0].res == textures[0] && host_view(heap) == old_view);
    else
        EXPECT(heap->entries[0].res == textures[2] && host_view(heap) != old_view);

    for (i = 0; i < 3; ++i)
    {
        textures[i]->is_raw_placed = false;
        textures[i]->is_placed_x = false;
        textures[i]->cpu_ptr = NULL;
        textures[i]->xg_comp = NULL;
    }
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);

    /* Once the upload is ready, the same guest token promotes through the normal publication path. */
    textures[2]->texture_upload_epoch = 1;
    CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
    METHOD(list, 33, set_root_fn)(list, root);
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    EXPECT(!heap->pending_textures && heap->entries[0].res == textures[2] && host_view(heap) != old_view);

    CHECK(METHOD(list, 9, close_fn)(list));
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)source);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)root);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    CloseHandle(done);
    for (i = 0; i < 3; ++i) IUnknown_Release((IUnknown *)textures[i]);
    printf("%s: texture descriptor lifecycle matched\n", hold ? "Hold" : "Immediate");
    return 0;
}

/* Run with the candidate DLLs beside this executable. This fixture uses zero-plane presents. */
#include "d3d12_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s failed with %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef void (WINAPI *srv_fn)(void *, const D3D12_RESOURCE_DESC *, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *uav_fn)(void *, const D3D12_RESOURCE_DESC *, const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
typedef HRESULT (WINAPI *present_fn)(void *, UINT, const void *, const void *);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);

enum { TEXTURE_SIDE = 64, ROW_PITCH = TEXTURE_SIDE * 4, TEXTURE_BYTES = ROW_PITCH * TEXTURE_SIDE, BACKING_BYTES = 65536 };

static D3D12_CPU_DESCRIPTOR_HANDLE ring_descriptor(const struct xs_desc_heap *heap, unsigned int page)
{
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (UINT_PTR)heap->shadow_cpu + (XS_DESC_RING_BASE + (page << XS_DESC_PAGE_SHIFT)) * (SIZE_T)heap->xbox_inc;
    return dst;
}

static HRESULT present(struct xs_cmd_queue *queue)
{
    return METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL);
}

static int sweep(struct xs_device *device, struct xs_cmd_queue *queue, BOOL async)
{
    unsigned int i;

    Sleep(1050);
    CHECK(present(queue));
    if (async)
    {
        for (i = 0; i < 500 && !InterlockedCompareExchangePointer((void **)&device->raw_sweep_result, NULL, NULL); ++i)
            Sleep(2);
        EXPECT(i < 500);
        CHECK(present(queue));
    }
    return 0;
}

static int read_texture(HMODULE dll, struct xs_resource *texture, struct xs_cmd_queue *queue,
        void *allocator, ID3D12Fence *fence, HANDLE finished, UINT64 value)
{
    const D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_READBACK,
            .CreationNodeMask = 1, .VisibleNodeMask = 1 };
    const D3D12_RESOURCE_DESC buffer = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = TEXTURE_BYTES,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    D3D12_TEXTURE_COPY_LOCATION src = { texture->host_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    D3D12_TEXTURE_COPY_LOCATION dst = { NULL, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            { .PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, TEXTURE_SIDE, TEXTURE_SIDE, 1, ROW_PITCH } } };
    D3D12_RESOURCE_BARRIER barrier = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = { texture->host_res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE } };
    struct xs_device *device = texture->dev;
    struct xs_cmd_list *list;
    void *bytes;

    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList),
            (void **)&list));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &heap, 0, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&dst.pResource));
    ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
    ID3D12GraphicsCommandList6_CopyTextureRegion(list->host_cl, &dst, 0, 0, 0, &src, NULL);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, finished));
    EXPECT(WaitForSingleObject(finished, 15000) == WAIT_OBJECT_0);
    CHECK(ID3D12Resource_Map(dst.pResource, 0, NULL, &bytes));
    EXPECT(!memcmp(bytes, texture->cpu_ptr, buffer.Width));
    ID3D12Resource_Unmap(dst.pResource, 0, NULL);
    ID3D12Resource_Release(dst.pResource);
    IUnknown_Release((IUnknown *)list);
    return 0;
}

int main(void)
{
    const BOOL uav = !!getenv("XS_TEST_UAV");
    const BOOL async = getenv("XS_RAW_SWEEP_ASYNC") && *getenv("XS_RAW_SWEEP_ASYNC") == '1';
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, XS_DESC_HEAP_HOST_MAX,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv_desc = {0};
    D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uav_desc = {0};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_RESOURCE_DESC tex = {0};
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_desc_heap *heap;
    struct xs_resource *first, *second;
    ID3D12Resource *first_host;
    ID3D12Fence *fence;
    void *list, *allocator, *first_memory, *second_memory;
    HANDLE finished = CreateEventW(NULL, FALSE, FALSE, NULL);
    unsigned int i;
    DWORD old_protection;

    EXPECT(dll && finished);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), &list));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    EXPECT(heap->ring_pt);
    first_memory = VirtualAlloc(NULL, BACKING_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    second_memory = VirtualAlloc(NULL, BACKING_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    EXPECT(first_memory && second_memory);
    for (i = 0; i < TEXTURE_BYTES; ++i)
        ((BYTE *)second_memory)[i] = (BYTE)(i * 13 + (i >> 8));
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = tex.Height = TEXTURE_SIDE;
    tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    srv_desc.Format = tex.Format;
    srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_desc.Texture2D.MipLevels = 1;
    srv_desc.ResourceLocation = (UINT_PTR)first_memory;
    if (uav)
    {
        tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        uav_desc.Format = tex.Format;
        uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uav_desc.ResourceLocation = (UINT_PTR)first_memory;
        METHOD(device, 71, uav_fn)(device, &tex, &uav_desc, ring_descriptor(heap, 0));
        tex.Flags = 0;
    }
    else
        METHOD(device, 70, srv_fn)(device, &tex, &srv_desc, ring_descriptor(heap, 0));
    first = heap->entries[XS_DESC_RING_BASE].res;
    EXPECT(first && first->host_res && device->raw_placed_count == 1 && heap->ring_pt[XS_DESC_RING_PAGE0]);
    first_host = first->host_res;
    srv_desc.ResourceLocation = (UINT_PTR)second_memory;
    for (i = 1; i < XS_DESC_POOL_PAGES; ++i)
        METHOD(device, 70, srv_fn)(device, &tex, &srv_desc, ring_descriptor(heap, i));
    EXPECT(heap->ring_pt[XS_DESC_RING_PAGE0 + XS_DESC_POOL_PAGES - 1]);
    second = heap->entries[XS_DESC_RING_BASE + (1u << XS_DESC_PAGE_SHIFT)].res;
    EXPECT(second && second != first && device->raw_placed_count == 2);

    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, &list);
    CHECK(METHOD(device, 36, fence_fn)(device, 0, D3D12_FENCE_FLAG_NONE,
            GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, finished));
    EXPECT(WaitForSingleObject(finished, 15000) == WAIT_OBJECT_0 && device->submit_epoch > 0);
    if (read_texture(dll, second, queue, allocator, fence, finished, 2)) return 5;
    for (i = 0; i < 5; ++i)
        CHECK(present(queue));
    METHOD(device, 70, srv_fn)(device, &tex, &srv_desc, ring_descriptor(heap, XS_DESC_POOL_PAGES));
    EXPECT(!heap->ring_pt[XS_DESC_RING_PAGE0] && heap->entries[XS_DESC_RING_BASE].res == first);
    EXPECT(heap->ring_pt[XS_DESC_RING_PAGE0 + XS_DESC_POOL_PAGES]);
    printf("Evicted a real descriptor page after submit epoch %llu\n", (unsigned long long)device->submit_epoch);

    for (i = 0; i < 3; ++i)
        if (sweep(device, queue, async)) return 3;
    EXPECT(!heap->entries[XS_DESC_RING_BASE].res);
    if (uav)
    {
        EXPECT(device->raw_placed_count == 2 && device->raw_placed_res[0] == first && !device->raw_dropped);
        printf("Retained a cached UAV with readable backing after clearing its ghost descriptor\n");
        EXPECT(VirtualProtect(first_memory, BACKING_BYTES, PAGE_NOACCESS, &old_protection));
        if (sweep(device, queue, async)) return 4;
    }
    EXPECT(device->raw_placed_count == 1 && device->raw_placed_res[0] == second && device->raw_dropped == 1);
    for (i = 0; i < device->retired_count; ++i)
        if (device->retired_res[i].res == first_host) break;
    EXPECT(i < device->retired_count && device->retired_res[i].retire_epoch == (UINT64)device->submit_epoch);
    second = heap->entries[XS_DESC_RING_BASE + (1u << XS_DESC_PAGE_SHIFT)].res;
    EXPECT(second && second == device->raw_placed_res[0]);
    if (read_texture(dll, second, queue, allocator, fence, finished, 3)) return 6;
    printf("Kept the reachable texture and retired the evicted copy through the grace queue (async=%u, uav=%u)\n",
            async, uav);
    printf("Matched %u GPU-readback bytes before and after the eviction\n", (unsigned int)TEXTURE_BYTES);

    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)queue);
    EXPECT(!IUnknown_Release((IUnknown *)device));
    CloseHandle(finished);
    VirtualFree(first_memory, 0, MEM_RELEASE);
    VirtualFree(second_memory, 0, MEM_RELEASE);
    return 0;
}

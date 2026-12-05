/* Check Scarlett texture barrier groups and placed-image dependencies. */
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include "d3d12_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { \
    fprintf(stderr, "%s failed with %#lx\n", #call, (unsigned long)hr_); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *barrier_fn)(void *, UINT, const D3D12_BARRIER_GROUP *);

enum { IMAGES = 20, ROUNDS = 256, STRIDE = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT };

static void transition_images(struct xs_cmd_list *list, struct xs_resource *const *xs_images,
        ID3D12Resource *const *images, UINT count, bool to_source, bool repeat)
{
    D3D12_RESOURCE_STATES src = D3D12_RESOURCE_STATE_COPY_SOURCE, dst = D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_BARRIER_LAYOUT src_layout = D3D12_BARRIER_LAYOUT_COPY_SOURCE, dst_layout = D3D12_BARRIER_LAYOUT_COPY_DEST;
    D3D12_BARRIER_ACCESS src_access = D3D12_BARRIER_ACCESS_COPY_SOURCE, dst_access = D3D12_BARRIER_ACCESS_COPY_DEST;
    D3D12_TEXTURE_BARRIER textures[IMAGES + 2];
    D3D12_RESOURCE_BARRIER barriers[IMAGES + 2];
    UINT i;

    for (i = 0; i < count; ++i)
    {
        if (xs_images)
            textures[i] = (D3D12_TEXTURE_BARRIER){D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_COPY,
                    to_source ? dst_access : src_access, to_source ? src_access : dst_access,
                    to_source ? dst_layout : src_layout, to_source ? src_layout : dst_layout,
                    (ID3D12Resource *)xs_images[i], {D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES}};
        else
            barriers[i] = (D3D12_RESOURCE_BARRIER){.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                    .Transition = {images[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            to_source ? dst : src, to_source ? src : dst}};
    }
    if (xs_images)
    {
        D3D12_BARRIER_GROUP group = {D3D12_BARRIER_TYPE_TEXTURE, count, {.pTextureBarriers = textures}};
        METHOD(list, 146, barrier_fn)(list, 1, &group);
    }
    else
    {
        if (repeat)
        {
            barriers[count++] = (D3D12_RESOURCE_BARRIER){.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                    .Transition = {images[0], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, src, dst}};
            barriers[count++] = barriers[0];
        }
        ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, count, barriers);
    }
}

static void copy_pixel(ID3D12GraphicsCommandList6 *list, ID3D12Resource *image, ID3D12Resource *buffer,
        UINT64 offset, bool upload)
{
    const D3D12_TEXTURE_COPY_LOCATION pixel = {.pResource = image, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    const D3D12_TEXTURE_COPY_LOCATION linear = {.pResource = buffer, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            .PlacedFootprint = {offset, {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}}};

    ID3D12GraphicsCommandList6_CopyTextureRegion(list, upload ? &pixel : &linear,
            0, 0, 0, upload ? &linear : &pixel, NULL);
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "--enhanced";
    const bool placed = !strcmp(mode, "--placed") || !strcmp(mode, "--alias-record");
    const bool alias = !strcmp(mode, "--alias-record");
    const UINT count = alias ? 2 : !strcmp(mode, "--single") ? 1 : argc > 3 ? atoi(argv[3]) : IMAGES;
    const UINT rounds = argc > 2 ? atoi(argv[2]) : ROUNDS;
    const D3D12_HEAP_PROPERTIES local = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES upload_heap = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES read_heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_RESOURCE_DESC texture = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1, 1, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN};
    const D3D12_RESOURCE_DESC buffer = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, count * STRIDE, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    ID3D12Heap *heap = NULL;
    ID3D12Resource *images[IMAGES], *upload = NULL, *readback = NULL;
    struct xs_resource *xs_images[IMAGES] = {0};
    struct xs_cmd_list *list;
    struct xs_device *device;
    struct xs_cmd_alloc *allocator;
    ID3D12CommandQueue *queue = NULL;
    ID3D12Fence *fence = NULL;
    D3D12_RESOURCE_ALLOCATION_INFO info;
    LARGE_INTEGER before, after, end, frequency;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);
    UINT i;
    BYTE *data;

    EXPECT(count && count <= IMAGES && dll && done && QueryPerformanceFrequency(&frequency));
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 9, allocator_fn)(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator,
            NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    if (placed)
    {
        D3D12_HEAP_DESC desc = {.Properties = local, .Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};

        info = ID3D12Device2_GetResourceAllocationInfo(device->host_dev, 0, 1, &texture);
        EXPECT(info.SizeInBytes && info.SizeInBytes != ~(UINT64)0);
        desc.SizeInBytes = (alias ? 1 : count) * info.SizeInBytes;
        CHECK(ID3D12Device2_CreateHeap(device->host_dev, &desc, &IID_ID3D12Heap, (void **)&heap));
    }
    for (i = 0; i < count; ++i)
    {
        if (placed)
            CHECK(ID3D12Device2_CreatePlacedResource(device->host_dev, heap, alias ? 0 : i * info.SizeInBytes, &texture,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&images[i]));
        else
        {
            CHECK(METHOD(device, 27, committed_fn)(device, &local, 0, &texture, D3D12_RESOURCE_STATE_COPY_DEST,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&xs_images[i]));
            images[i] = xs_images[i]->host_res;
        }
    }
    if (!alias)
    {
        CHECK(ID3D12Device2_CreateCommandQueue(device->host_dev, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
        CHECK(ID3D12Device2_CreateFence(device->host_dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
        CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &upload_heap, 0, &buffer,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&upload));
        CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &read_heap, 0, &buffer,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
        CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&data));
        for (i = 0; i < count; ++i)
            *(UINT32 *)(data + i * STRIDE) = 0xa0ff0050u + i;
        ID3D12Resource_Unmap(upload, 0, NULL);
        for (i = 0; i < count; ++i)
            copy_pixel(list->host_cl, images[i], upload, i * STRIDE, true);
    }

    QueryPerformanceCounter(&before);
    for (i = 0; i < rounds; ++i)
    {
        transition_images(list, placed ? NULL : xs_images, images, count, true, false);
        transition_images(list, placed ? NULL : xs_images, images, count, false, false);
    }
    QueryPerformanceCounter(&after);
    transition_images(list, placed ? NULL : xs_images, images, count, true, placed && !alias);

    if (!alias)
        for (i = 0; i < count; ++i)
            copy_pixel(list->host_cl, images[i], readback, i * STRIDE, false);
    CHECK(METHOD(list, 9, close_fn)(list));
    if (!alias)
    {
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list->host_cl);
        CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        QueryPerformanceCounter(&end);
        CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data));
        for (i = 0; i < count; ++i)
            EXPECT(*(const UINT32 *)(data + i * STRIDE) == 0xa0ff0050u + i);
        ID3D12Resource_Unmap(readback, 0, NULL);
        printf("%u images matched fenced readback. %.3f ms record, %.3f ms through fence for %u rounds.\n",
                count, 1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart,
                1000.0 * (end.QuadPart - before.QuadPart) / frequency.QuadPart, rounds);
        ID3D12Resource_Release(readback);
        ID3D12Resource_Release(upload);
        ID3D12Fence_Release(fence);
        ID3D12CommandQueue_Release(queue);
    }
    else printf("Recorded ordered transitions for two overlapping images.\n");
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)allocator);
    for (i = 0; i < count; ++i)
        IUnknown_Release(placed ? (IUnknown *)images[i] : (IUnknown *)xs_images[i]);
    if (heap) ID3D12Heap_Release(heap);
    IUnknown_Release((IUnknown *)device);
    CloseHandle(done);
    return 0;
}

/* Check bitwise depth/stencil copies through both image-copy backends. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <stdio.h>

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    fprintf(stderr, "%s returned %#lx\n", #expr, (unsigned long)hr_); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

struct test_device
{
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    HANDLE event;
    UINT64 fence_value;
};

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    const D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}};

    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

static void copy_region(ID3D12GraphicsCommandList *list, ID3D12Resource *dst, UINT dst_sub,
        ID3D12Resource *src, UINT src_sub, const D3D12_BOX *box)
{
    const D3D12_TEXTURE_COPY_LOCATION from = {src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {src_sub}};
    const D3D12_TEXTURE_COPY_LOCATION to = {dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {dst_sub}};

    ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, box);
}

static int create_images(ID3D12Device *device, const D3D12_RESOURCE_DESC *depth, const D3D12_RESOURCE_DESC *color,
        ID3D12Resource **images, BOOL placed)
{
    const D3D12_RESOURCE_DESC *descs[] = {depth, depth, color, color};
    const D3D12_RESOURCE_STATES states[] = {D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST};
    D3D12_HEAP_DESC heap_desc = {.Properties = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1}};
    UINT64 offsets[ARRAYSIZE(descs)];
    ID3D12Heap *heap = NULL;
    UINT i;

    if (placed)
    {
        for (i = 0; i < ARRAYSIZE(descs); ++i)
        {
            D3D12_RESOURCE_ALLOCATION_INFO info = ID3D12Device_GetResourceAllocationInfo(device, 0, 1, descs[i]);

            EXPECT(info.Alignment && info.SizeInBytes != UINT64_MAX);
            offsets[i] = (heap_desc.SizeInBytes + info.Alignment - 1) & ~(info.Alignment - 1);
            heap_desc.SizeInBytes = offsets[i] + info.SizeInBytes;
        }
        CHECK(ID3D12Device_CreateHeap(device, &heap_desc, &IID_ID3D12Heap, (void **)&heap));
    }
    for (i = 0; i < ARRAYSIZE(descs); ++i)
        if (heap)
            CHECK(ID3D12Device_CreatePlacedResource(device, heap, offsets[i], descs[i], states[i],
                    NULL, &IID_ID3D12Resource, (void **)&images[i]));
        else
            CHECK(ID3D12Device_CreateCommittedResource(device, &heap_desc.Properties, 0, descs[i], states[i],
                    NULL, &IID_ID3D12Resource, (void **)&images[i]));
    if (heap) ID3D12Heap_Release(heap);
    return 0;
}

static int check_copy(struct test_device *d, BOOL stencil, BOOL timing, BOOL placed, BOOL grow_scratch, BOOL depth32)
{
    enum { WARMUP = 3, PASSES = 15, MAX_LAYERS = 3 };
    const D3D12_HEAP_PROPERTIES down = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const UINT width = stencil || depth32 ? 2560 : 1024, height = stencil || depth32 ? 1440 : 1024;
    const UINT layers = stencil || depth32 ? 1 : MAX_LAYERS, first_plane = stencil ? layers : 0;
    const UINT clear_flags = D3D12_CLEAR_FLAG_DEPTH | (stencil || depth32 ? D3D12_CLEAR_FLAG_STENCIL : 0);
    const FLOAT depth_values[] = {depth32 ? 0.125f : 0.0f, depth32 ? 0.53125f : 1.0f};
    const DXGI_FORMAT depth_format = depth32 ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT
            : stencil ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_D16_UNORM;
    const DXGI_FORMAT color_format = depth32 ? DXGI_FORMAT_D32_FLOAT : stencil ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UINT;
    const D3D12_RESOURCE_DESC depth_desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height,
            layers, 1, depth_format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    D3D12_RESOURCE_DESC color_desc = depth_desc, buffer_desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 0,
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, layers};
    const D3D12_RECT rect = {9, 11, width - 11, height - 13};
    const D3D12_BOX box = {9, 11, 0, depth32 ? width - 12 : 26, depth32 ? height - 14 : 30, 1};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[MAX_LAYERS];
    ID3D12Resource *images[4], *depth, *roundtrip, *color, *result, *readback;
    D3D12_CPU_DESCRIPTOR_HANDLE dsvs[MAX_LAYERS];
    ID3D12DescriptorHeap *heap;
    LARGE_INTEGER before, after, frequency;
    LONGLONG submit_ticks = 0, total_ticks = 0;
    BYTE *data;
    UINT layer, pass, x, y;

    color_desc.Format = color_format;
    color_desc.Flags = depth32 ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE;
    ID3D12Device_GetCopyableFootprints(d->device, &color_desc, 0, layers, 0, footprints,
            NULL, NULL, &buffer_desc.Width);
    if (create_images(d->device, &depth_desc, &color_desc, images, placed)) return 1;
    depth = images[0];
    roundtrip = images[1];
    color = images[2];
    result = images[3];
    CHECK(ID3D12Device_CreateCommittedResource(d->device, &down, 0, &buffer_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
    CHECK(ID3D12Device_CreateDescriptorHeap(d->device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heap));
    dsvs[0] = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
    for (layer = 0; layer < layers; ++layer)
    {
        const D3D12_DEPTH_STENCIL_VIEW_DESC desc = {.Format = depth_format,
                .ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY, .Texture2DArray = {0, layer, 1}};

        dsvs[layer].ptr = dsvs[0].ptr + layer * ID3D12Device_GetDescriptorHandleIncrementSize(
                d->device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        ID3D12Device_CreateDepthStencilView(d->device, depth, &desc, dsvs[layer]);
    }
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data));
    EXPECT(QueryPerformanceFrequency(&frequency));

    for (pass = 0; pass < (timing ? PASSES : 2); ++pass)
    {
        QueryPerformanceCounter(&before);
        CHECK(ID3D12CommandAllocator_Reset(d->allocator));
        CHECK(ID3D12GraphicsCommandList_Reset(d->list, d->allocator, NULL));
        for (layer = 0; layer < layers; ++layer)
        {
            UINT invert = (pass + layer) & 1;

            ID3D12GraphicsCommandList_ClearDepthStencilView(d->list, dsvs[layer], clear_flags,
                    depth_values[invert], 0x35 + pass, 0, NULL);
            ID3D12GraphicsCommandList_ClearDepthStencilView(d->list, dsvs[layer], clear_flags,
                    depth_values[!invert], 0xab - pass, 1, &rect);
        }
        transition(d->list, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (grow_scratch)
        {
            copy_region(d->list, color, 0, depth, first_plane, &box);
            transition(d->list, color, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(d->list, color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        if (stencil || depth32) copy_region(d->list, color, 0, depth, first_plane, NULL);
        else ID3D12GraphicsCommandList_CopyResource(d->list, color, depth);
        transition(d->list, color, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (stencil || depth32) copy_region(d->list, roundtrip, first_plane, color, 0, NULL);
        else ID3D12GraphicsCommandList_CopyResource(d->list, roundtrip, color);
        transition(d->list, roundtrip, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        ID3D12GraphicsCommandList_CopyResource(d->list, result, color);
        transition(d->list, result, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(d->list, result, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        for (layer = 0; layer < layers; ++layer)
            copy_region(d->list, result, layer, roundtrip, first_plane + layer, &box);
        transition(d->list, result, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (layer = 0; layer < layers; ++layer)
        {
            const D3D12_TEXTURE_COPY_LOCATION from = {result, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {layer}};
            const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                    .PlacedFootprint = footprints[layer]};

            ID3D12GraphicsCommandList_CopyTextureRegion(d->list, &to, 0, 0, 0, &from, NULL);
        }
        transition(d->list, result, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        transition(d->list, roundtrip, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        transition(d->list, color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        transition(d->list, depth, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        CHECK(ID3D12GraphicsCommandList_Close(d->list));
        ID3D12CommandQueue_ExecuteCommandLists(d->queue, 1, (ID3D12CommandList *const *)&d->list);
        QueryPerformanceCounter(&after);
        if (pass >= WARMUP) submit_ticks += after.QuadPart - before.QuadPart;
        CHECK(ID3D12CommandQueue_Signal(d->queue, d->fence, ++d->fence_value));
        CHECK(ID3D12Fence_SetEventOnCompletion(d->fence, d->fence_value, d->event));
        EXPECT(WaitForSingleObject(d->event, 5000) == WAIT_OBJECT_0);
        QueryPerformanceCounter(&after);
        if (pass >= WARMUP) total_ticks += after.QuadPart - before.QuadPart;

        for (layer = 0; layer < layers; ++layer)
            for (y = 0; y < height; ++y)
            {
                const BYTE *row = data + footprints[layer].Offset + y * footprints[layer].Footprint.RowPitch;

                for (x = 0; x < width; ++x)
                {
                    BOOL inside = (x < box.right - box.left && y < box.bottom - box.top)
                            || (x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom);
                    UINT expected = stencil ? (inside ? 0xab - pass : 0x35 + pass)
                            : (inside != ((pass + layer) & 1)) * 0xffff;
                    UINT actual = stencil ? row[x] : depth32 ? ((const UINT32 *)row)[x] : ((const UINT16 *)row)[x];

                    if (depth32) memcpy(&expected, &depth_values[inside != ((pass + layer) & 1)], sizeof(expected));

                    if (actual != expected)
                    {
                        fprintf(stderr, "%s pass %u layer %u (%u,%u): %#x != %#x\n", stencil ? "Stencil" : "Depth",
                                pass, layer, x, y, actual, expected);
                        return 2;
                    }
                }
            }
    }

    printf("%s copy, %ux%ux%u texels matched across both directions and the partial region.\n",
            stencil ? "Stencil" : "Depth", width, height, layers);
    if (timing) printf("%.3f ms record and submit, %.3f ms through fence over %u warm passes.\n",
            1000.0 * submit_ticks / (frequency.QuadPart * (PASSES - WARMUP)),
            1000.0 * total_ticks / (frequency.QuadPart * (PASSES - WARMUP)), PASSES - WARMUP);

    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(result);
    ID3D12Resource_Release(color);
    ID3D12Resource_Release(roundtrip);
    ID3D12Resource_Release(depth);
    ID3D12DescriptorHeap_Release(heap);
    return 0;
}

int main(int argc, char **argv)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    struct test_device d = {0};
    BOOL timing = argc > 1 && (!strcmp(argv[1], "--timing") || !strcmp(argv[1], "--depth32-timing"));
    BOOL placed = argc > 1 && (!strcmp(argv[1], "--placed") || !strcmp(argv[1], "--depth32-placed"));
    BOOL depth32 = argc > 1 && !strncmp(argv[1], "--depth32", 9);
    BOOL grow_scratch = argc > 1 && !strcmp(argv[1], "--scratch-growth");
    int status;

    EXPECT((d.event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&d.device));
    CHECK(ID3D12Device_CreateCommandQueue(d.device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&d.queue));
    CHECK(ID3D12Device_CreateCommandAllocator(d.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&d.allocator));
    CHECK(ID3D12Device_CreateCommandList(d.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, d.allocator,
            NULL, &IID_ID3D12GraphicsCommandList, (void **)&d.list));
    CHECK(ID3D12GraphicsCommandList_Close(d.list));
    CHECK(ID3D12Device_CreateFence(d.device, 0, 0, &IID_ID3D12Fence, (void **)&d.fence));
    if (!(status = check_copy(&d, FALSE, timing, placed, grow_scratch, depth32)) && !depth32)
        status = check_copy(&d, TRUE, timing, placed, grow_scratch, FALSE);
    ID3D12GraphicsCommandList_Release(d.list);
    ID3D12CommandAllocator_Release(d.allocator);
    ID3D12Fence_Release(d.fence);
    ID3D12CommandQueue_Release(d.queue);
    ID3D12Device_Release(d.device);
    CloseHandle(d.event);
    return status;
}

/* Check attachment ordering across depth-only and color-only VkRenderPass clears. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    fprintf(stderr, "%s failed with %#lx\n", #expr, (unsigned long)hr_); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

enum { DEPTH_COUNT = 8, WARMUP = 4, PASSES = 16, ROUNDS = 33 };

static void copy_pixel(ID3D12GraphicsCommandList *list, ID3D12Resource *image, ID3D12Resource *readback,
        UINT64 offset, DXGI_FORMAT format, D3D12_RESOURCE_STATES state)
{
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    D3D12_TEXTURE_COPY_LOCATION src = {.pResource = image, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            .PlacedFootprint = {offset, {format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}}};

    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
}

int main(int argc, char **argv)
{
    const UINT stride = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    const BOOL timing = argc == 2 && !strcmp(argv[1], "--timing");
    const UINT passes = timing ? PASSES : 1, rounds = timing ? ROUNDS : 5;
    const D3D12_DESCRIPTOR_HEAP_DESC dsv_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, DEPTH_COUNT, 0, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0, 0};
    const D3D12_HEAP_PROPERTIES gpu = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES cpu = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_RESOURCE_DESC buffer = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, (DEPTH_COUNT + 1) * stride,
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, 0};
    D3D12_RESOURCE_DESC texture = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1, 1, 1, 1,
            DXGI_FORMAT_D32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    const FLOAT red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
    ID3D12Resource *depth[DEPTH_COUNT], *color = NULL, *readback;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv[DEPTH_COUNT], rtv;
    ID3D12DescriptorHeap *dsv_heap, *rtv_heap = NULL;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12CommandQueue *queue;
    ID3D12Device *device;
    ID3D12Fence *fence;
    LARGE_INTEGER before, after, end, frequency;
    LONGLONG record_ticks = 0, fence_ticks = 0;
    BYTE *data;
    FLOAT expected[DEPTH_COUNT];
    UINT i, round, pass, inc;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);

    EXPECT(done && QueryPerformanceFrequency(&frequency));
    CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
            &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12GraphicsCommandList_Close(list));
    CHECK(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&fence));
    CHECK(ID3D12Device_CreateCommittedResource(device, &cpu, 0, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&readback));
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data));
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &dsv_desc, &IID_ID3D12DescriptorHeap, (void **)&dsv_heap));
    dsv[0] = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(dsv_heap);
    inc = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    for (i = 0; i < DEPTH_COUNT; ++i)
    {
        dsv[i].ptr = dsv[0].ptr + i * inc;
        CHECK(ID3D12Device_CreateCommittedResource(device, &gpu, 0, &texture, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                NULL, &IID_ID3D12Resource, (void **)&depth[i]));
        ID3D12Device_CreateDepthStencilView(device, depth[i], NULL, dsv[i]);
    }
    if (!timing)
    {
        texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        CHECK(ID3D12Device_CreateCommittedResource(device, &gpu, 0, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
                NULL, &IID_ID3D12Resource, (void **)&color));
        CHECK(ID3D12Device_CreateDescriptorHeap(device, &rtv_desc, &IID_ID3D12DescriptorHeap, (void **)&rtv_heap));
        rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtv_heap);
        ID3D12Device_CreateRenderTargetView(device, color, NULL, rtv);
    }

    for (pass = 0; pass < passes; ++pass)
    {
        CHECK(ID3D12CommandAllocator_Reset(allocator));
        CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
        if (pass)
            for (i = 0; i < DEPTH_COUNT; ++i)
            {
                D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                        .Transition = {depth[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE}};

                ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
            }
        QueryPerformanceCounter(&before);
        if (color) ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, red, 0, NULL);
        for (round = 0; round < rounds; ++round)
            for (i = 0; i < DEPTH_COUNT; ++i)
            {
                expected[i] = (1 + pass + round * DEPTH_COUNT + i) / 512.0f;
                ID3D12GraphicsCommandList_ClearDepthStencilView(list, dsv[i], D3D12_CLEAR_FLAG_DEPTH,
                        expected[i], 0, 0, NULL);
                /* The repeated depth clear immediately before this color
                 * clear emits a dependency scoped to depth and stencil. */
                if (color && round == 1 && !i) ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, green, 0, NULL);
            }
        QueryPerformanceCounter(&after);
        for (i = 0; i < DEPTH_COUNT; ++i)
            copy_pixel(list, depth[i], readback, stride * i, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (color) copy_pixel(list, color, readback, stride * DEPTH_COUNT, DXGI_FORMAT_R8G8B8A8_UNORM,
                D3D12_RESOURCE_STATE_RENDER_TARGET);
        CHECK(ID3D12GraphicsCommandList_Close(list));
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list);
        CHECK(ID3D12CommandQueue_Signal(queue, fence, pass + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        QueryPerformanceCounter(&end);
        for (i = 0; i < DEPTH_COUNT; ++i) EXPECT(!memcmp(data + stride * i, &expected[i], sizeof(expected[i])));
        if (color) EXPECT(*(const UINT32 *)(data + stride * DEPTH_COUNT) == 0xff00ff00);
        if (pass >= WARMUP)
        {
            record_ticks += after.QuadPart - before.QuadPart;
            fence_ticks += end.QuadPart - before.QuadPart;
        }
    }
    printf("%u depth clears per pass matched fenced readback%s.\n", rounds * DEPTH_COUNT,
            color ? " with an interleaved color clear" : "");
    if (timing)
        printf("%.3f us recording and %.3f us recording through fence per warm pass\n",
                1e6 * record_ticks / frequency.QuadPart / (passes - WARMUP),
                1e6 * fence_ticks / frequency.QuadPart / (passes - WARMUP));

    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    for (i = 0; i < DEPTH_COUNT; ++i) ID3D12Resource_Release(depth[i]);
    if (color) ID3D12Resource_Release(color);
    if (rtv_heap) ID3D12DescriptorHeap_Release(rtv_heap);
    ID3D12DescriptorHeap_Release(dsv_heap);
    ID3D12Resource_Release(readback);
    ID3D12Fence_Release(fence);
    ID3D12CommandQueue_Release(queue);
    ID3D12Device_Release(device);
    CloseHandle(done);
    return 0;
}

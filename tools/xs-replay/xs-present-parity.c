/* Exercise PresentX with an ordinary DXGI swapchain and a gated host queue. */
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS
#include "d3d12_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    fprintf(stderr, "%s returned %#lx\n", #expr, (unsigned long)hr_); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *removed_fn)(void *);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *present_fn)(void *, UINT, const D3D12XBOX_PRESENT_PLANE_PARAMETERS *,
        const D3D12XBOX_PRESENT_PARAMETERS *);

struct present_job
{
    struct xs_cmd_queue *queue;
    struct xs_resource *source;
};

static HRESULT present(struct xs_cmd_queue *queue, struct xs_resource *source)
{
    D3D12XBOX_PRESENT_PLANE_PARAMETERS plane = {.ResourceCount = 1, .ppResources = &source};

    return METHOD(queue, 32, present_fn)(queue, 1, &plane, NULL);
}

static HRESULT present_copy_fallback(struct xs_cmd_queue *queue, struct xs_resource *source)
{
    D3D12XBOX_PRESENT_PLANE_PARAMETERS planes[2] = {{.ResourceCount = 1, .ppResources = &source}};

    return METHOD(queue, 32, present_fn)(queue, ARRAYSIZE(planes), planes, NULL);
}

static DWORD WINAPI present_thread(void *arg)
{
    const struct present_job *job = arg;

    return present(job->queue, job->source);
}

static int finish(ID3D12CommandQueue *queue, ID3D12Fence *fence, HANDLE done, UINT64 value)
{
    CHECK(ID3D12CommandQueue_Signal(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
    return 0;
}

static int wait_for_color(HWND hwnd, COLORREF expected)
{
    COLORREF pixel = CLR_INVALID;
    HDC dc = GetDC(NULL);
    POINT center = {32, 32};
    unsigned int i;

    EXPECT(dc && ClientToScreen(hwnd, &center));
    for (i = 0; i < 100; ++i)
    {
        MSG msg;

        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        pixel = GetPixel(dc, center.x, center.y);
        if (pixel == expected) break;
        Sleep(10);
    }
    ReleaseDC(NULL, dc);
    printf("Visible pixel %#lx, expected %#lx\n", (unsigned long)pixel, (unsigned long)expected);
    EXPECT(pixel == expected);
    return 0;
}

static int time_present(struct xs_cmd_queue *queue, struct xs_resource *source, HWND hwnd,
        ID3D12Fence *fence, HANDLE done, bool expect_direct)
{
    enum { WARMUP = 12, FRAMES = 120 };
    LARGE_INTEGER start, submitted, end, frequency;
    unsigned int i;

    EXPECT(QueryPerformanceFrequency(&frequency));
    for (i = 0; i < WARMUP; ++i) CHECK(present(queue, source));
    if (finish(queue->host_queue, fence, done, 2)) return 2;
    if (wait_for_color(hwnd, RGB(255, 0, 0))) return 2;
    EXPECT(queue->swapchain && queue->sc_width == 3840 && queue->sc_height == 2160);
    EXPECT(!queue->present_cl == expect_direct);
    QueryPerformanceCounter(&start);
    for (i = 0; i < FRAMES; ++i) CHECK(present(queue, source));
    QueryPerformanceCounter(&submitted);
    if (finish(queue->host_queue, fence, done, 3)) return 2;
    QueryPerformanceCounter(&end);
    EXPECT(!queue->present_cl == expect_direct);
    printf("%s path, %u 4K presents, CPU submit %.3f ms/frame, through queue fence %.3f ms/frame\n",
            expect_direct ? "Direct" : "Copy", (unsigned int)FRAMES,
            1000.0 * (submitted.QuadPart - start.QuadPart) / frequency.QuadPart / FRAMES,
            1000.0 * (end.QuadPart - start.QuadPart) / frequency.QuadPart / FRAMES);
    return 0;
}

int main(int argc, char **argv)
{
    static const float colors[][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
    static const float overwrite[4] = {1, 1, 1, 1};
    const bool expect_deferred = argc == 2 && !strcmp(argv[1], "--deferred");
    const bool removed = argc == 2 && !strcmp(argv[1], "--removed");
    const bool gated_capture = argc == 2 && !strcmp(argv[1], "--capture-gated");
    const bool expect_direct = expect_deferred || (argc == 2 && !strcmp(argv[1], "--direct"));
    const bool expect_overlap = expect_direct || (argc == 2 && !strcmp(argv[1], "--overlap"));
    const bool throughput_direct = argc == 2 && !strcmp(argv[1], "--throughput-direct");
    const bool throughput = throughput_direct || (argc == 2 && !strcmp(argv[1], "--throughput-copy"));
    const unsigned int source_count = throughput ? 1 : ARRAYSIZE(colors);
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_HEAP_PROPERTIES gpu = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, source_count};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 64,
            .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc.Count = 1,
            .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    WNDCLASSW cls = {.lpfnWndProc = DefWindowProcW, .lpszClassName = L"sgaWindowClass"};
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList6 *list;
    ID3D12DescriptorHeap *rtvs;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    ID3D12CommandList *submitted;
    ID3D12Fence *gate, *done_fence;
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_resource *sources[ARRAYSIZE(colors)];
    struct present_job job;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL), thread;
    DWORD status, observation;
    int result = 0;
    HWND hwnd;
    UINT i, step, index;

    EXPECT(dll && done && (argc == 1 || expect_overlap || throughput || removed || gated_capture
            || (argc == 2 && !strcmp(argv[1], "--capture"))));
    cls.hInstance = GetModuleHandleW(NULL);
    EXPECT(RegisterClassW(&cls));
    EXPECT((hwnd = CreateWindowW(cls.lpszClassName, L"XS Present fixture", WS_POPUP | WS_VISIBLE,
            32, 32, throughput ? 512 : 96, throughput ? 288 : 96, NULL, NULL, cls.hInstance, NULL)));
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    if (removed)
    {
        ID3D12Device5 *host;
        struct xs_fence *fence;

        CHECK(ID3D12Device2_QueryInterface(device->host_dev, &IID_ID3D12Device5, (void **)&host));
        CHECK(METHOD(device, 36, fence_fn)(device, 7, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
        EXPECT(fence->gpu_va_mem && *fence->gpu_va_mem == 7);
        CHECK(METHOD(device, 37, removed_fn)(device));
        CHECK(ID3D12Fence_SetEventOnCompletion((ID3D12Fence *)fence, 8, done));
        EXPECT(WaitForSingleObject(done, 0) == WAIT_TIMEOUT);
        ID3D12Device5_RemoveDevice(host);
        EXPECT(WaitForSingleObject(done, 1000) == WAIT_OBJECT_0);
        EXPECT(METHOD(device, 37, removed_fn)(device) == DXGI_ERROR_DEVICE_REMOVED);
        EXPECT(ID3D12Fence_GetCompletedValue((ID3D12Fence *)fence) == ~(UINT64)0);
        /* On Scarlett (xgs12_10.dll), GetCompletedValue() reads *GetGpuAddressX();
         * both must transition to UINT64_MAX so CPU mwaitx pollers exit on loss. */
        EXPECT(*fence->gpu_va_mem == ~(UINT64)0);
        EXPECT(METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL) == DXGI_ERROR_DEVICE_REMOVED);
        IUnknown_Release((IUnknown *)fence);
        ID3D12Device5_Release(host);
        IUnknown_Release((IUnknown *)queue);
        IUnknown_Release((IUnknown *)device);
        DestroyWindow(hwnd);
        CloseHandle(done);
        puts("Device removal woke the guest fence, poisoned GPU-VA memory to UINT64_MAX, and stopped PresentX.");
        return 0;
    }
    CHECK(ID3D12Device2_CreateFence(device->host_dev, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&gate));
    CHECK(ID3D12Device2_CreateFence(device->host_dev, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&done_fence));
    CHECK(ID3D12Device2_CreateCommandAllocator(device->host_dev, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&allocator));
    CHECK(ID3D12Device2_CreateCommandList(device->host_dev, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(ID3D12Device2_CreateDescriptorHeap(device->host_dev, &rtv_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&rtvs));
    step = ID3D12Device2_GetDescriptorHandleIncrementSize(device->host_dev, rtv_desc.Type);
    rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtvs);
    if (throughput)
    {
        desc.Width = 3840;
        desc.Height = 2160;
    }
    for (i = 0; i < source_count; ++i, rtv.ptr += step)
    {
        if (i == 2) desc.Width = 96;
        CHECK(METHOD(device, 27, committed_fn)(device, &gpu, 0, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&sources[i]));
        ID3D12Device2_CreateRenderTargetView(device->host_dev, sources[i]->host_res, NULL, rtv);
        ID3D12GraphicsCommandList6_ClearRenderTargetView(list, rtv, colors[i], 0, NULL);
        if (i != 2)
        {
            barrier.Transition = (D3D12_RESOURCE_TRANSITION_BARRIER){sources[i]->host_res,
                    D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    i ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_SOURCE};
            ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &barrier);
            sources[i]->current_state = barrier.Transition.StateAfter;
        }
    }
    CHECK(ID3D12GraphicsCommandList6_Close(list));
    submitted = (ID3D12CommandList *)list;
    ID3D12CommandQueue_ExecuteCommandLists(queue->host_queue, 1, &submitted);
    if (finish(queue->host_queue, done_fence, done, 1)) return 2;
    if (gated_capture || (argc == 2 && !strcmp(argv[1], "--capture")))
    {
        const char *path = getenv("XS_DUMP_TRIGGER");
        HANDLE file;

        EXPECT(path && *path);
        CHECK(present(queue, sources[0]));
        for (i = 0; i < 2; ++i)
        {
            file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            EXPECT(file != INVALID_HANDLE_VALUE);
            CloseHandle(file);
            CHECK(present(queue, sources[0]));
            EXPECT(GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES);
            if (getenv("XS_CAPTURE_LAYER")) EXPECT(queue->capture_active);
            if (gated_capture)
            {
                WIN32_FIND_DATAA data;
                char pattern[MAX_PATH];
                HANDLE match;

                /* The first captured image must stay on the GPU queue. Neither
                 * a slow fence nor an unfinished file can hold PresentX. */
                EXPECT(getenv("XS_DUMP_DIR") && !getenv("XS_CAPTURE_LAYER"));
                snprintf(pattern, sizeof(pattern), "%s\\rt_%05u_*_P_*.raw", getenv("XS_DUMP_DIR"), 3 + 3 * i);
                CHECK(ID3D12CommandQueue_Wait(queue->host_queue, gate, i + 1));
                job = (struct present_job){queue, sources[i]};
                EXPECT((thread = CreateThread(NULL, 0, present_thread, &job, 0, NULL)));
                observation = WaitForSingleObject(thread, 500);
                match = FindFirstFileA(pattern, &data);
                if (match != INVALID_HANDLE_VALUE) FindClose(match);
                CHECK(ID3D12Fence_Signal(gate, i + 1));
                EXPECT(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0 && GetExitCodeThread(thread, &status) && !status);
                CloseHandle(thread);
                EXPECT(observation == WAIT_OBJECT_0);
                EXPECT(match == INVALID_HANDLE_VALUE);
            }
            else CHECK(present(queue, sources[i]));
            EXPECT(!queue->capture_active);
            CHECK(present(queue, sources[1 - i]));
        }
        /* Release while the final readback can still be outstanding. */
        if (!gated_capture) result = finish(queue->host_queue, done_fence, done, 2);
        goto cleanup;
    }
    if (throughput)
    {
        result = time_present(queue, sources[0], hwnd, done_fence, done, throughput_direct);
        goto cleanup;
    }

    CHECK(present(queue, sources[0]));
    EXPECT(queue->swapchain && queue->sc_hwnd == hwnd);
    if (expect_direct) EXPECT(!queue->present_cl);
    if (wait_for_color(hwnd, RGB(255, 0, 0))) return 2;
    CHECK(ID3D12CommandQueue_Wait(queue->host_queue, gate, 1));
    CHECK(present(queue, sources[0]));
    job = (struct present_job){queue, sources[1]};
    EXPECT((thread = CreateThread(NULL, 0, present_thread, &job, 0, NULL)));
    observation = WaitForSingleObject(thread, 100);
    if (expect_direct && observation == WAIT_OBJECT_0)
    {
        CHECK(ID3D12CommandAllocator_Reset(allocator));
        CHECK(ID3D12GraphicsCommandList6_Reset(list, allocator, NULL));
        rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtvs);
        rtv.ptr += step;
        barrier.Transition = (D3D12_RESOURCE_TRANSITION_BARRIER){sources[1]->host_res,
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET};
        ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &barrier);
        ID3D12GraphicsCommandList6_ClearRenderTargetView(list, rtv, overwrite, 0, NULL);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &barrier);
        CHECK(ID3D12GraphicsCommandList6_Close(list));
        ID3D12CommandQueue_ExecuteCommandLists(queue->host_queue, 1, &submitted);
    }
    CHECK(ID3D12Fence_Signal(gate, 1));
    EXPECT(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0 && GetExitCodeThread(thread, &status) && !status);
    CloseHandle(thread);
    printf("Second PresentX %s while the previous copy was queued behind a fence\n",
            observation == WAIT_OBJECT_0 ? "returned" : "waited");
    EXPECT(observation == (expect_overlap ? WAIT_OBJECT_0 : WAIT_TIMEOUT));
    if (wait_for_color(hwnd, RGB(0, 255, 0))) return 2;
    if (expect_direct)
    {
        CHECK(present(queue, sources[1]));
        if (wait_for_color(hwnd, RGB(255, 255, 255))) return 2;
        EXPECT(!queue->present_cl);
        puts("The later write reached the next present while the preceding present saw the original source.");
    }

    if (expect_overlap)
    {
        if (finish(queue->host_queue, done_fence, done, 2)) return 2;
        CHECK(ID3D12CommandQueue_Wait(queue->host_queue, gate, 2));
        for (i = 0; i < ARRAYSIZE(queue->present_slots); ++i) CHECK(present(queue, sources[0]));
        index = IDXGISwapChain3_GetCurrentBackBufferIndex(queue->swapchain);
        EXPECT(queue->present_slots[index].source == sources[0]);
        EXPECT(ID3D12Fence_GetCompletedValue(queue->present_fence) < queue->present_slots[index].fence_value);
        EXPECT(IUnknown_Release((IUnknown *)sources[0]) == ARRAYSIZE(queue->present_slots));
        sources[0] = NULL;
        EXPECT(SetEvent(queue->present_event));
        CHECK(present(queue, sources[1]));
        EXPECT(IDXGISwapChain3_GetCurrentBackBufferIndex(queue->swapchain) == index);
        EXPECT((thread = CreateThread(NULL, 0, present_thread, &job, 0, NULL)));
        observation = WaitForSingleObject(thread, 100);
        CHECK(ID3D12Fence_Signal(gate, 2));
        EXPECT(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0 && GetExitCodeThread(thread, &status) && !status);
        CloseHandle(thread);
        EXPECT(observation == WAIT_TIMEOUT);
        puts("Three backbuffers were queued. Reusing the first waited for its own fence.");
    }

    CHECK(present(queue, sources[2]));
    EXPECT(queue->swapchain && queue->sc_width == 96);
    if (expect_direct) EXPECT(!queue->present_cl);
    if (wait_for_color(hwnd, RGB(0, 0, 255))) return 2;
    if (expect_deferred)
    {
        IDXGISwapChain3 *swapchain = queue->swapchain;

        for (i = 0; i < ARRAYSIZE(queue->present_slots); ++i) EXPECT(!queue->present_slots[i].buffer);
        if (finish(queue->host_queue, done_fence, done, 3)) return 2;
        CHECK(IDXGISwapChain3_ResizeBuffers(swapchain, 0, 128, 64, DXGI_FORMAT_UNKNOWN, 0));
        CHECK(IDXGISwapChain3_ResizeBuffers(swapchain, 0, 96, 64, DXGI_FORMAT_UNKNOWN, 0));
        CHECK(present(queue, sources[2]));
        EXPECT(queue->swapchain == swapchain && !queue->present_cl);

        index = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain);
        CHECK(present_copy_fallback(queue, sources[2]));
        EXPECT(queue->swapchain == swapchain && queue->present_slots[index].buffer && queue->present_cl);
        index = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain);
        EXPECT(!queue->present_slots[index].buffer);

        CHECK(present(queue, sources[2]));
        EXPECT(IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain) != index && !queue->present_slots[index].buffer);
        if (finish(queue->host_queue, done_fence, done, 4)) return 2;
        if (wait_for_color(hwnd, RGB(0, 0, 255))) return 2;

        CHECK(present(queue, sources[1]));
        EXPECT(queue->sc_width == 64);
        for (i = 0; i < ARRAYSIZE(queue->present_slots); ++i) EXPECT(!queue->present_slots[i].buffer);
        if (wait_for_color(hwnd, RGB(255, 255, 255))) return 2;
        puts("Resized without user buffers, allocated them on copy fallback, then presented directly again.");
    }
cleanup:
    for (i = 0; i < source_count; ++i)
        if (sources[i]) IUnknown_Release((IUnknown *)sources[i]);
    IUnknown_Release((IUnknown *)queue);
    ID3D12Fence_Release(gate);
    ID3D12Fence_Release(done_fence);
    ID3D12DescriptorHeap_Release(rtvs);
    ID3D12GraphicsCommandList6_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    IUnknown_Release((IUnknown *)device);
    DestroyWindow(hwnd);
    CloseHandle(done);
    return result;
}

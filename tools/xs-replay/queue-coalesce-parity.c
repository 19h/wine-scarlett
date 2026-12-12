/* Check fence and label ordering across two Scarlett queues. */
#include "d3d12_xs_private.h"
#include "vkd3d.h"

#include <stdio.h>
#include <string.h>

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define CHECK(expr) EXPECT(SUCCEEDED(expr))

enum { HELD_RUN_WATCHED = 2048, HELD_RUN_WATCHED_LARGE = 4096 };

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *order_fn)(void *, void *, UINT64);
typedef HRESULT (WINAPI *multi_fn)(void *, ID3D12Fence *const *, const UINT64 *, UINT,
        D3D12_MULTIPLE_FENCE_WAIT_FLAGS, HANDLE);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef HRESULT (WINAPI *reset_fn)(void *, void *, void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef void (WINAPI *label_fn)(void *, UINT64, UINT64, UINT, UINT);
typedef void (WINAPI *wait_label_fn)(void *, UINT64, UINT, UINT64, UINT);

static void transition(ID3D12GraphicsCommandList6 *list, ID3D12Resource *resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {0};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &barrier);
}

static int replay(HMODULE dll, struct xs_cmd_queue *queue, void *allocator, ID3D12Resource **resources,
        ID3D12Fence **fences, HANDLE event, volatile LONG64 *label, UINT32 *src, UINT32 *dst, bool split)
{
    ID3D12GraphicsCommandList6 *old_host;
    void *next_allocator;
    struct xs_cmd_list *list;
    struct xs_device *device = queue->dev;
    UINT pass;

    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &next_allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, resources[2], 0, resources[0], 0, sizeof(*src));
    if (split)
    {
        METHOD(list, 72, label_fn)(list, (UINT_PTR)label, 1, 0, 0);
        METHOD(list, 74, wait_label_fn)(list, (UINT_PTR)(label + 1), D3D12_COMPARISON_FUNC_EQUAL, 1, 0);
        EXPECT(list->part_count == 1);
    }
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, resources[2], sizeof(*dst), resources[0], 0, sizeof(*src));
    CHECK(METHOD(list, 9, close_fn)(list));

    for (pass = 1; pass <= 2; ++pass)
    {
        ULONGLONG deadline = GetTickCount64() + 500;
        UINT32 previous = dst[1];

        *src = 0x81000000u + pass;
        __atomic_store_n(label, 0, __ATOMIC_RELEASE);
        __atomic_store_n(label + 1, 0, __ATOMIC_RELEASE);
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        CHECK(METHOD(queue, 16, order_fn)(queue, fences[1], pass));
        CHECK(ID3D12Fence_SetEventOnCompletion(fences[1], pass, event));
        if (split)
        {
            while (!InterlockedCompareExchange64(label, 0, 0) && GetTickCount64() < deadline) Sleep(1);
            EXPECT(InterlockedCompareExchange64(label, 0, 0) == 1 && dst[0] == *src && dst[1] == previous);
            EXPECT(ID3D12Fence_GetCompletedValue(fences[1]) < pass);
            __atomic_store_n(label + 1, 1, __ATOMIC_RELEASE);
        }
        EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
        EXPECT(dst[0] == *src && dst[1] == *src);
    }

    *src = 0x81234567u;
    src[1] = 0x87654321u;
    CHECK(METHOD(queue, 17, order_fn)(queue, fences[0], 1));
    old_host = list->host_cl;
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(list, 10, reset_fn)(list, next_allocator, NULL));
    EXPECT(list->host_cl && list->host_cl != old_host);
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, resources[2], 2 * sizeof(*dst), resources[0],
            sizeof(*src), sizeof(*src));
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    IUnknown_Release((IUnknown *)list);
    CHECK(METHOD(queue, 16, order_fn)(queue, fences[1], 3));
    CHECK(ID3D12Fence_SetEventOnCompletion(fences[1], 3, event));
    EXPECT(WaitForSingleObject(event, 20) == WAIT_TIMEOUT);
    CHECK(ID3D12Fence_Signal(fences[0], 1));
    EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    EXPECT(dst[0] == *src && dst[1] == *src && dst[2] == src[1]);
    IUnknown_Release((IUnknown *)next_allocator);
    printf("The %s list replayed twice and both recordings survived a reset behind a queue wait.\n",
            split ? "split" : "closed");
    return 0;
}

static int blocked_host_submission(HMODULE dll, struct xs_cmd_queue *queue, void *allocator,
        ID3D12Resource **resources, ID3D12Fence **fences, HANDLE event, UINT32 *src, const UINT32 *dst)
{
    PFN_vkd3d_queue_execute_and_signal execute = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"),
            "vkd3d_queue_execute_and_signal");
    ID3D12Fence *gate = ((struct xs_fence *)fences[0])->host_fence;
    struct vkd3d_queue_fence_signal signals[] = {
        {((struct xs_fence *)fences[1])->host_fence, 3}, {((struct xs_fence *)fences[2])->host_fence, 7},
        {((struct xs_fence *)fences[3])->host_fence, 11},
    };
    struct xs_cmd_list *list;
    ID3D12CommandList *host_list;
    UINT i;

    EXPECT(execute);
    CHECK(METHOD(queue->dev, 12, list_fn)(queue->dev, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, resources[2], 0, resources[0], 0, sizeof(*src));
    CHECK(METHOD(list, 9, close_fn)(list));
    host_list = (ID3D12CommandList *)list->host_cl;

    *src = 0x4455abcd;
    CHECK(ID3D12CommandQueue_Wait(queue->host_queue, gate, 1));
    CHECK(execute(queue->host_queue, 1, &host_list, ARRAYSIZE(signals), signals));
    for (i = 0; i < ARRAYSIZE(signals); ++i) EXPECT(!ID3D12Fence_GetCompletedValue(signals[i].fence));
    /* This submission bypasses the XS queue and signals only host fences. */
    CHECK(ID3D12Fence_SetEventOnCompletion(signals[2].fence, 11, event));
    EXPECT(WaitForSingleObject(event, 20) == WAIT_TIMEOUT);
    CHECK(ID3D12Fence_Signal(gate, 1));
    EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    for (i = 0; i < ARRAYSIZE(signals); ++i)
    {
        CHECK(ID3D12Fence_SetEventOnCompletion(signals[i].fence, signals[i].value, event));
        EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    }
    EXPECT(*dst == *src);
    IUnknown_Release((IUnknown *)list);
    puts("A blocked host submission completed the copy and three timeline signals after its wait.");
    return 0;
}

static int time_recording(HMODULE dll, struct xs_cmd_queue *queue, struct xs_cmd_alloc *allocator,
        ID3D12Resource **resources, ID3D12Fence *fence, HANDLE event, UINT32 *src, const UINT32 *dst,
        volatile LONG64 *label, bool placed_upload)
{
    enum { WARMUP = 32, PASSES = 1024 };
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 4096, .Height = 1,
            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    LONGLONG recording_ticks = 0, submit_ticks = 0;
    LARGE_INTEGER start, recorded, submitted, frequency;
    ID3D12Resource *source = resources[0];
    struct xs_resource *placed = NULL;
    struct xs_cmd_list *list;
    UINT pass;

    EXPECT(QueryPerformanceFrequency(&frequency));
    if (placed_upload)
    {
        EXPECT((src = VirtualAlloc(NULL, desc.Width, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
        CHECK(METHOD(queue->dev, 44, placed_fn)(queue->dev, (UINT_PTR)src, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&placed));
        source = placed->host_res;
    }
    CHECK(METHOD(queue->dev, 12, list_fn)(queue->dev, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(list, 9, close_fn)(list));
    for (pass = 1; pass <= PASSES + WARMUP; ++pass)
    {
        CHECK(ID3D12CommandAllocator_Reset(allocator->host_alloc));
        QueryPerformanceCounter(&start);
        CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, resources[2], 0, source, 0, sizeof(*src));
        if (label) METHOD(list, 72, label_fn)(list, (UINT_PTR)label, pass, 0, 0);
        CHECK(METHOD(list, 9, close_fn)(list));
        QueryPerformanceCounter(&recorded);
        *src = 0x81000000u + pass;
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        CHECK(METHOD(queue, 16, order_fn)(queue, fence, pass));
        QueryPerformanceCounter(&submitted);
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass, event));
        EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0 && *dst == *src);
        if (label)
        {
            ULONGLONG deadline = GetTickCount64() + 500;

            while (InterlockedCompareExchange64(label, 0, 0) != pass && GetTickCount64() < deadline) Sleep(1);
            EXPECT(InterlockedCompareExchange64(label, 0, 0) == pass);
        }
        if (pass > WARMUP)
        {
            recording_ticks += recorded.QuadPart - start.QuadPart;
            submit_ticks += submitted.QuadPart - recorded.QuadPart;
        }
    }
    IUnknown_Release((IUnknown *)list);
    printf("%u fresh recordings with checked readbacks, recording %.3f ms, CPU submit %.3f ms\n", (unsigned int)PASSES,
            1000.0 * recording_ticks / frequency.QuadPart, 1000.0 * submit_ticks / frequency.QuadPart);
    if (label) printf("%u CPU labels completed, %llu separate label fence signals\n",
            (unsigned int)(WARMUP + PASSES), (unsigned long long)(queue->dw ? queue->dw->val : 0));
    if (placed)
    {
        printf("%llu separate upload fence signals\n", (unsigned long long)queue->upload_fence_val);
        IUnknown_Release((IUnknown *)placed);
        VirtualFree(src, 0, MEM_RELEASE);
    }
    return 0;
}

static int held_run(HMODULE dll, struct xs_cmd_queue *queue, void *allocator, ID3D12Resource **resources,
        ID3D12Fence **fences, HANDLE event, volatile LONG64 *labels, UINT32 *src, const UINT32 *dst,
        bool short_run, bool observable, bool late_label, UINT fragmented, bool signal_focus, bool transient_boundary)
{
    enum { PAGE = 4096, FRAME = 65536, RUN = 320, WARMUP = 4, PASSES = 32 };
    const UINT count = signal_focus ? 8 : short_run ? 40 : RUN, passes = signal_focus ? 256 : PASSES;
    const UINT watch_count = fragmented ? fragmented : count, stride = fragmented ? 2 * PAGE : PAGE;
    const UINT first_label = observable ? 63 : late_label ? 128 : count;
    const UINT label_stride = late_label ? RUN : 64;
    const bool uses_transient = signal_focus || transient_boundary;
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = PAGE,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_device *device = queue->dev;
    struct xs_resource *watched[HELD_RUN_WATCHED_LARGE], *sparse = NULL;
    struct xs_cmd_list *lists[RUN];
    ID3D12Resource *source = resources[0];
    BYTE *data;
    ULONG_PTR frame_count = 2, frames[2];
    LARGE_INTEGER before, after, retired, frequency;
    UINT64 epochs = 0;
    LONGLONG ticks = 0, retired_ticks = 0;
    UINT i, pass;

    EXPECT(QueryPerformanceFrequency(&frequency));
    if (uses_transient && !device->transient_fence)
        CHECK(ID3D12Device2_CreateFence(device->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                GUID_EXPORT(IID_ID3D12Fence), (void **)&device->transient_fence));
    EXPECT((data = VirtualAlloc(NULL, watch_count * stride, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
    for (i = 0; i < watch_count; ++i)
    {
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(data + i * stride), &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&watched[i]));
        EXPECT(!watched[i]->sparse && watched[i]->uav_buf_shadow);
    }
    if (device->sparse)
    {
        EXPECT((src = VirtualAlloc(NULL, FRAME, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
        EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &frame_count, frames) && frame_count == 2);
        EXPECT(MapUserPhysicalPages(src, 1, frames));
        desc.Width = FRAME;
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)src, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&sparse));
        EXPECT(sparse->sparse);
        source = sparse->host_res;
    }
    for (i = 0; i < count; ++i)
    {
        UINT64 offset = i * sizeof(*src);

        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&lists[i]));
        ID3D12GraphicsCommandList6_CopyBufferRegion(lists[i]->host_cl, resources[2], offset,
                i & 1 ? watched[i]->host_res : source, i & 1 ? 0 : offset, sizeof(*src));
        if (i >= first_label && (i - first_label) % label_stride == 0)
            METHOD(lists[i], 72, label_fn)(lists[i], (UINT_PTR)&labels[i], i + 1, 0, 0);
        CHECK(METHOD(lists[i], 9, close_fn)(lists[i]));
    }

    device->in_3d_world = 2;
    for (pass = 1; pass <= passes + WARMUP; ++pass)
    {
        UINT64 epoch = queue->epoch_last;
        bool drained;
        HRESULT hr;

        device->dbg_present_count = 50 * pass;
        CHECK(METHOD(queue, 17, order_fn)(queue, fences[0], pass));
        METHOD(queue, 10, submit_fn)(queue, count, (void **)lists);
        EXPECT(queue->held_count == count + 1 && ID3D12Fence_GetCompletedValue(fences[1]) < pass);

        if (sparse) EXPECT(MapUserPhysicalPages(src, 1, &frames[pass & 1]));
        for (i = 0; i < count; ++i)
        {
            src[i] = 0x81000000u + pass * RUN + i;
            *(UINT32 *)(data + i * stride) = src[i];
        }
        for (i = first_label; i < count; i += label_stride) __atomic_store_n(&labels[i], 0, __ATOMIC_RELEASE);

        /* Time the public signal's pump before the polling thread can run it. */
        EnterCriticalSection(&device->sched_lock);
        /* Reserve one transient quarter's retirement signal alongside the epoch. */
        if (uses_transient) __atomic_fetch_or(&device->transient_q_dirty, 1, __ATOMIC_RELAXED);
        QueryPerformanceCounter(&before);
        hr = ID3D12Fence_Signal(fences[0], pass);
        if (SUCCEEDED(hr)) hr = METHOD(queue, 16, order_fn)(queue, fences[1], pass);
        QueryPerformanceCounter(&after);
        LeaveCriticalSection(&device->sched_lock);
        CHECK(hr);
        CHECK(ID3D12Fence_SetEventOnCompletion(fences[1], pass, event));
        EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
        if (signal_focus && pass > WARMUP)
        {
            QueryPerformanceCounter(&retired);
            retired_ticks += retired.QuadPart - before.QuadPart;
        }
        EnterCriticalSection(&device->sched_lock);
        drained = !queue->held_count;
        LeaveCriticalSection(&device->sched_lock);
        EXPECT(drained);
        if (uses_transient)
        {
            EXPECT(device->transient_q_fence[0] == pass);
            CHECK(ID3D12Fence_SetEventOnCompletion(device->transient_fence, pass, event));
            EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
        }
        for (i = 0; i < count; ++i) EXPECT(dst[i] == 0x81000000u + pass * RUN + i);
        for (i = first_label; i < count; i += label_stride)
        {
            ULONGLONG deadline = GetTickCount64() + 500;

            while (InterlockedCompareExchange64(&labels[i], 0, 0) != i + 1 && GetTickCount64() < deadline) Sleep(1);
            EXPECT(InterlockedCompareExchange64(&labels[i], 0, 0) == i + 1);
        }
        if (pass > WARMUP)
        {
            ticks += after.QuadPart - before.QuadPart;
            epochs += queue->epoch_last - epoch;
        }
    }
    printf("%u held lists averaged %.3f ms to submit with %.2f host epochs and fenced readbacks\n",
            count, 1000.0 * ticks / (frequency.QuadPart * passes), (double)epochs / passes);
    if (signal_focus)
        printf("Guest fence completed in %.3f ms on average\n",
                1000.0 * retired_ticks / (frequency.QuadPart * passes));
    for (i = 0; i < count; ++i) IUnknown_Release((IUnknown *)lists[i]);
    for (i = 0; i < watch_count; ++i) IUnknown_Release((IUnknown *)watched[i]);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    if (sparse)
    {
        IUnknown_Release((IUnknown *)sparse);
        EXPECT(VirtualFree(src, 0, MEM_RELEASE));
        EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &frame_count, frames));
    }
    return 0;
}

/* Retain only host objects while the last pending guest signal owns the
 * device. The guest queue must release without waiting for our CPU gate,
 * and its worker must drain and exit, including on the last device release. */
static int release_pending(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue)
{
    struct xs_fence *gate, *done;
    ID3D12Fence *host_gate, *host_done;
    HANDLE worker;
    BOOL shared = queue->shares_host_queue;

    EXPECT(queue->dw && DuplicateHandle(GetCurrentProcess(), queue->dw->thread, GetCurrentProcess(),
            &worker, SYNCHRONIZE, FALSE, 0));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&gate));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&done));
    host_gate = gate->host_fence;
    host_done = done->host_fence;
    ID3D12Fence_AddRef(host_gate);
    ID3D12Fence_AddRef(host_done);
    CHECK(ID3D12CommandQueue_Wait(queue->host_queue, host_gate, 1));
    CHECK(METHOD(queue, 16, order_fn)(queue, done, 7));
    EXPECT(!ID3D12Fence_GetCompletedValue(host_done));
    EXPECT(!IUnknown_Release((IUnknown *)queue));
    IUnknown_Release((IUnknown *)gate);
    IUnknown_Release((IUnknown *)done);
    IUnknown_Release((IUnknown *)device);
    EXPECT(WaitForSingleObject(worker, 20) == WAIT_TIMEOUT);
    CHECK(ID3D12Fence_Signal(host_gate, 1));
    EXPECT(WaitForSingleObject(worker, 5000) == WAIT_OBJECT_0);
    EXPECT(ID3D12Fence_GetCompletedValue(host_done) == 7);
    ID3D12Fence_Release(host_gate);
    ID3D12Fence_Release(host_done);
    CloseHandle(worker);
    printf("The %s worker drained and exited after the guest queue and device were released.\n",
            shared ? "shared" : "dedicated");
    return 0;
}

static int fence_set(HMODULE dll, struct xs_device *device)
{
    multi_fn wait = METHOD(device, 84, multi_fn);
    ID3D12Fence *fences[17];
    UINT64 values[ARRAYSIZE(fences)];
    HANDLE any = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE all = CreateEventW(NULL, FALSE, FALSE, NULL);
    UINT i;

    EXPECT(any && all);
    for (i = 0; i < ARRAYSIZE(fences); ++i)
    {
        CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fences[i]));
        values[i] = i + 1;
    }
    CHECK(wait(device, fences, values, 2, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY, any));
    CHECK(wait(device, fences, values, ARRAYSIZE(fences), D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL, all));
    EXPECT(WaitForSingleObject(any, 0) == WAIT_TIMEOUT && WaitForSingleObject(all, 0) == WAIT_TIMEOUT);
    CHECK(ID3D12Fence_Signal(fences[1], 1));
    EXPECT(WaitForSingleObject(any, 0) == WAIT_TIMEOUT);
    CHECK(ID3D12Fence_Signal(fences[1], 2));
    EXPECT(WaitForSingleObject(any, 5000) == WAIT_OBJECT_0);
    for (i = 2; i < ARRAYSIZE(fences); ++i) CHECK(ID3D12Fence_Signal(fences[i], values[i]));
    EXPECT(WaitForSingleObject(all, 0) == WAIT_TIMEOUT);
    CHECK(ID3D12Fence_Signal(fences[0], 1));
    EXPECT(WaitForSingleObject(all, 5000) == WAIT_OBJECT_0);
    EXPECT(WaitForSingleObject(any, 0) == WAIT_TIMEOUT);
    CHECK(wait(device, fences, values, 2, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL, NULL));
    EXPECT(wait(device, fences, values, 0, 0, all) == E_INVALIDARG);
    for (i = 0; i < ARRAYSIZE(fences); ++i) ID3D12Fence_Release(fences[i]);
    CloseHandle(any);
    CloseHandle(all);
    IUnknown_Release((IUnknown *)device);
    puts("Fence sets honored ANY and ALL with distinct values and completion order.");
    return 0;
}

/* A host stall can age every queued part at once. The consumer is
 * deliberately older than the runnable producer on the other queue. */
static int aged_producer(HMODULE dll, struct xs_cmd_queue *producer, struct xs_cmd_queue *consumer,
        void *allocator, ID3D12Resource **resources, ID3D12Fence **fences, HANDLE event,
        volatile LONG64 *label, UINT32 *src, UINT32 *dst, bool chain)
{
    const char *limit = getenv("XS_HOLD_MAX_MS");
    struct xs_device *device = producer->dev;
    struct xs_cmd_list *write, *read, *gate = NULL;
    DWORD timeout = limit && atoi(limit) > 0 ? atoi(limit) : 1000;
    LONG aged = device->ws_rel_age;
    bool queued;

    *src = 0xa57e1234;
    *dst = 0;
    if (chain)
    {
        /* Only the first wait has no producer. Breaking it makes the
         * other queue runnable, which in turn satisfies the read. */
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&gate));
        METHOD(gate, 74, wait_label_fn)(gate, (UINT_PTR)(label + 2), D3D12_COMPARISON_FUNC_EQUAL, 1, 0);
        ID3D12GraphicsCommandList6_CopyBufferRegion(gate->host_cl, resources[2], 32, resources[0], 0, sizeof(*src));
        METHOD(gate, 72, label_fn)(gate, (UINT_PTR)(label + 1), 1, 0, 0);
        CHECK(METHOD(gate, 9, close_fn)(gate));
    }
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&read));
    METHOD(read, 74, wait_label_fn)(read, (UINT_PTR)label, D3D12_COMPARISON_FUNC_EQUAL, 1, 0);
    transition(read->host_cl, resources[1], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList6_CopyBufferRegion(read->host_cl, resources[2], 0, resources[1], 0, sizeof(*dst));
    transition(read->host_cl, resources[1], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(METHOD(read, 9, close_fn)(read));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&write));
    if (chain) METHOD(write, 74, wait_label_fn)(write, (UINT_PTR)(label + 1), D3D12_COMPARISON_FUNC_EQUAL, 1, 0);
    ID3D12GraphicsCommandList6_CopyBufferRegion(write->host_cl, resources[1], 0, resources[0], 0, sizeof(*src));
    METHOD(write, 72, label_fn)(write, (UINT_PTR)label, 1, 0, 0);
    CHECK(METHOD(write, 9, close_fn)(write));

    EnterCriticalSection(&device->submit_lock);
    if (gate) METHOD(consumer, 10, submit_fn)(consumer, 1, (void **)&gate);
    METHOD(consumer, 10, submit_fn)(consumer, 1, (void **)&read);
    METHOD(producer, 10, submit_fn)(producer, 1, (void **)&write);
    EnterCriticalSection(&device->sched_lock);
    queued = producer->held_head && consumer->held_head;
    LeaveCriticalSection(&device->sched_lock);
    Sleep(timeout + 50);
    LeaveCriticalSection(&device->submit_lock);
    EXPECT(queued);

    CHECK(METHOD(consumer, 16, order_fn)(consumer, fences[0], 1));
    CHECK(METHOD(producer, 16, order_fn)(producer, fences[1], 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fences[0], 1, event));
    EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    CHECK(ID3D12Fence_SetEventOnCompletion(fences[1], 1, event));
    EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    printf("Aged consumer read %#x, producer wrote %#x, forced waits %ld.\n",
            *dst, *src, device->ws_rel_age - aged);
    EXPECT(*dst == *src && device->ws_rel_age - aged == (chain ? 1 : 0));
    if (gate) IUnknown_Release((IUnknown *)gate);
    IUnknown_Release((IUnknown *)read);
    IUnknown_Release((IUnknown *)write);
    return 0;
}

int main(int argc, char **argv)
{
    const bool fence_wake = argc == 2 && !strcmp(argv[1], "--fence-wake-timing");
    const bool fence_rewind = argc == 2 && !strcmp(argv[1], "--fence-wake-rewind");
    const bool fence_abandon = argc == 2 && !strcmp(argv[1], "--fence-wake-abandon");
    const bool fence_expire = argc == 2 && !strcmp(argv[1], "--fence-wake-expire");
    const bool run_small = argc == 2 && !strcmp(argv[1], "--held-run-small");
    const bool run_guest_signal = argc == 2 && !strcmp(argv[1], "--held-run-guest-signal");
    const bool run_observable = argc == 2 && !strcmp(argv[1], "--held-run-observable");
    const bool run_fragmented_label = argc == 2 && !strcmp(argv[1], "--held-run-fragmented-label");
    const bool run_fragmented_large = argc == 2 && !strcmp(argv[1], "--held-run-fragmented-large");
    const bool run_fragmented_transient = argc == 2 && !strcmp(argv[1], "--held-run-fragmented-transient");
    const bool run_late_label = run_fragmented_label || (argc == 2 && !strcmp(argv[1], "--held-run-late-label"));
    const UINT run_fragmented = run_fragmented_large ? HELD_RUN_WATCHED_LARGE
            : run_fragmented_label || run_fragmented_transient || (argc == 2 && !strcmp(argv[1], "--held-run-fragmented"))
            ? HELD_RUN_WATCHED : (argc == 2 && !strcmp(argv[1], "--held-run-fragmented-medium")) ? 1024 : 0;
    const bool run_held = run_small || run_guest_signal || run_observable || run_late_label || run_fragmented
            || (argc == 2 && !strcmp(argv[1], "--held-run-plain"));
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_HEAP_PROPERTIES heaps[] = {
        {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1},
        {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1},
        {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1},
    };
    const D3D12_RESOURCE_STATES states[] = {D3D12_RESOURCE_STATE_GENERIC_READ,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = run_held ? 4096 : 256,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    volatile LONG64 *label = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    struct xs_cmd_queue *producer, *consumer;
    struct xs_cmd_list *write, *read;
    struct xs_device *device;
    LARGE_INTEGER gate_start, gate_end, frequency;
    ID3D12Resource *resources[3];
    ID3D12Fence *fences[4];
    UINT32 *src, *dst;
    void *allocator;
    UINT fence_passes = fence_wake ? 96 : fence_expire ? 1 : argc == 1 || fence_rewind || fence_abandon ? 12 : 0;
    LONGLONG gate_ticks = 0;
    UINT pass, i;
    bool split = argc == 2 && !strcmp(argv[1], "--replay-split");
    bool repeat = split || (argc == 2 && !strcmp(argv[1], "--replay"));
    bool completion_fallback = argc == 2 && !strcmp(argv[1], "--completion-fallback");
    bool placed_upload = completion_fallback || (argc == 2 && !strcmp(argv[1], "--placed-completion"));
    bool completion = placed_upload || (argc == 2 && !strcmp(argv[1], "--completion-timing"));
    bool timing = completion || (argc == 2 && !strcmp(argv[1], "--timing"));
    bool blocked = argc == 2 && !strcmp(argv[1], "--blocked-host-submission");
    bool release = argc == 2 && !strcmp(argv[1], "--release-pending");
    bool multi = argc == 2 && !strcmp(argv[1], "--fence-set");
    bool chain = argc == 2 && !strcmp(argv[1], "--aged-chain");
    bool aged = chain || (argc == 2 && !strcmp(argv[1], "--aged-producer"));

    EXPECT(dll && event && label && (fence_passes || repeat || timing || blocked || run_held || release || multi || aged));
    if (fence_wake) EXPECT(QueryPerformanceFrequency(&frequency));
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    if (multi)
    {
        CloseHandle(event);
        VirtualFree((void *)label, 0, MEM_RELEASE);
        return fence_set(dll, device);
    }
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&producer));
    if (release)
    {
        CloseHandle(event);
        VirtualFree((void *)label, 0, MEM_RELEASE);
        return release_pending(dll, device, producer);
    }
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&consumer));
    EXPECT(producer->shares_host_queue && consumer->shares_host_queue && producer->host_queue == consumer->host_queue);
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    for (i = 0; i < ARRAYSIZE(fences); ++i)
        CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fences[i]));
    for (i = 0; i < ARRAYSIZE(resources); ++i)
        CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &heaps[i], 0, &desc, states[i],
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&resources[i]));
    CHECK(ID3D12Resource_Map(resources[0], 0, NULL, (void **)&src));
    CHECK(ID3D12Resource_Map(resources[2], 0, NULL, (void **)&dst));

    if (aged && aged_producer(dll, producer, consumer, allocator, resources, fences, event, label, src, dst, chain)) return 1;
    if (fence_abandon)
    {
        CHECK(METHOD(producer, 17, order_fn)(producer, fences[0], 1));
        CHECK(METHOD(producer, 16, order_fn)(producer, fences[3], 1));
        EXPECT(WaitForSingleObject(event, 20) == WAIT_TIMEOUT);
        EXPECT(!IUnknown_Release((IUnknown *)producer));
        CHECK(ID3D12Fence_Signal(fences[0], 1));
        EXPECT(!ID3D12Fence_GetCompletedValue(fences[3]));
        CHECK(ID3D12Fence_Signal(fences[0], 0));
        CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&producer));
    }

    if (repeat && replay(dll, producer, allocator, resources, fences, event, label, src, dst, split)) return 1;
    if (blocked && blocked_host_submission(dll, producer, allocator, resources, fences, event, src, dst)) return 1;
    if (run_held && held_run(dll, producer, allocator, resources, fences, event, label, src, dst,
            run_small, run_observable, run_late_label, run_fragmented, run_guest_signal, run_fragmented_transient))
        return 1;
    if (timing)
    {
        ID3D12Fence *saved_epoch = producer->epoch_fence;

        if (completion_fallback) producer->epoch_fence = NULL;
        if (time_recording(dll, producer, allocator, resources, fences[1], event, src, dst,
                completion ? label : NULL, placed_upload)) return 1;
        producer->epoch_fence = saved_epoch;
    }

    for (pass = 1; pass <= fence_passes; ++pass)
    {
        ULONGLONG deadline;

        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&write));
        ID3D12GraphicsCommandList6_CopyBufferRegion(write->host_cl, resources[1], 0, resources[0], 0, sizeof(*src));
        transition(write->host_cl, resources[1], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        METHOD(write, 72, label_fn)(write, (UINT_PTR)label, pass, 0, 0);
        CHECK(METHOD(write, 9, close_fn)(write));

        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&read));
        ID3D12GraphicsCommandList6_CopyBufferRegion(read->host_cl, resources[2], 0, resources[1], 0, sizeof(*dst));
        transition(read->host_cl, resources[1], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        CHECK(METHOD(read, 9, close_fn)(read));

        *src = 0x81000000u + pass;
        CHECK(METHOD(producer, 17, order_fn)(producer, fences[0], pass));
        METHOD(producer, 10, submit_fn)(producer, 1, (void **)&write);
        CHECK(METHOD(producer, 16, order_fn)(producer, fences[1], pass));
        CHECK(METHOD(consumer, 17, order_fn)(consumer, fences[1], pass));
        METHOD(consumer, 10, submit_fn)(consumer, 1, (void **)&read);
        CHECK(METHOD(consumer, 16, order_fn)(consumer, fences[2], pass));
        CHECK(ID3D12Fence_SetEventOnCompletion(fences[2], pass, event));
        EXPECT(WaitForSingleObject(event, fence_wake || fence_expire ? 3 : 20) == WAIT_TIMEOUT);
        EXPECT(InterlockedCompareExchange64(label, 0, 0) == pass - 1);
        EXPECT(device->sched_thread);

        if (fence_wake) QueryPerformanceCounter(&gate_start);
        if (fence_rewind)
        {
            EnterCriticalSection(&device->sched_lock);
            CHECK(ID3D12Fence_Signal(fences[0], pass));
            CHECK(ID3D12Fence_Signal(fences[0], 0));
            LeaveCriticalSection(&device->sched_lock);
        }
        else if (!fence_expire) CHECK(ID3D12Fence_Signal(fences[0], pass));
        EXPECT(WaitForSingleObject(event, fence_rewind || fence_expire ? 250 : 15000) == WAIT_OBJECT_0);
        if (fence_wake)
        {
            QueryPerformanceCounter(&gate_end);
            gate_ticks += gate_end.QuadPart - gate_start.QuadPart;
        }
        EXPECT(*dst == *src);
        deadline = GetTickCount64() + 15000;
        while (InterlockedCompareExchange64(label, 0, 0) != pass && GetTickCount64() < deadline) Sleep(1);
        EXPECT(InterlockedCompareExchange64(label, 0, 0) == pass);
        IUnknown_Release((IUnknown *)read);
        IUnknown_Release((IUnknown *)write);
    }

    if (fence_abandon)
    {
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&write));
        ID3D12GraphicsCommandList6_CopyBufferRegion(write->host_cl, resources[2], 0, resources[0], 0, sizeof(*src));
        CHECK(METHOD(write, 9, close_fn)(write));
        *src = 0x1234fedcu;
        EnterCriticalSection(&device->sched_lock);
        METHOD(producer, 10, submit_fn)(producer, 1, (void **)&write);
        EXPECT(!IUnknown_Release((IUnknown *)producer));
        LeaveCriticalSection(&device->sched_lock);
        producer = NULL;
        CHECK(ID3D12CommandQueue_Signal(consumer->host_queue, ((struct xs_fence *)fences[3])->host_fence, 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(((struct xs_fence *)fences[3])->host_fence, 1, event));
        EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0 && *dst == *src);
        IUnknown_Release((IUnknown *)write);
    }

    ID3D12Resource_Unmap(resources[2], 0, NULL);
    ID3D12Resource_Unmap(resources[0], 0, NULL);
    for (i = 0; i < ARRAYSIZE(resources); ++i) ID3D12Resource_Release(resources[i]);
    for (i = 0; i < ARRAYSIZE(fences); ++i) ID3D12Fence_Release(fences[i]);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)consumer);
    if (producer) IUnknown_Release((IUnknown *)producer);
    IUnknown_Release((IUnknown *)device);
    VirtualFree((void *)label, 0, MEM_RELEASE);
    CloseHandle(event);
    if (fence_wake)
        printf("%u gated cross-queue copies completed in %.3f ms on average after releasing the gate\n",
                fence_passes, 1000.0 * gate_ticks / (frequency.QuadPart * fence_passes));
    else if (fence_expire) puts("The aged fence wait completed its copy and label without a fence signal.");
    else if (fence_rewind) puts("Cross-queue copies and labels completed across fence rewinds.");
    else if (fence_abandon) puts("The replacement queue completed copies and submitted ready work at release after canceling an abandoned wait.");
    else if (fence_passes) puts("Twelve gated cross-queue copies and CPU-visible labels completed in order");
    return 0;
}

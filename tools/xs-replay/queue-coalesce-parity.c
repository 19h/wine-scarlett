/* Check fence and label ordering across two Scarlett queues. */
#include "d3d12_xs_private.h"
#include "vkd3d.h"

#include <stdio.h>
#include <string.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define CHECK(expr) EXPECT(SUCCEEDED(expr))

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *order_fn)(void *, void *, UINT64);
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
    EXPECT(!ID3D12Fence_GetCompletedValue(fences[1]) && !ID3D12Fence_GetCompletedValue(fences[2]));
    CHECK(ID3D12Fence_SetEventOnCompletion(fences[2], 7, event));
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
    puts("A blocked host submission completed the copy and both timeline signals after its wait.");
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
            (unsigned int)(WARMUP + PASSES), (unsigned long long)queue->dw_val);
    if (placed)
    {
        printf("%llu separate upload fence signals\n", (unsigned long long)queue->upload_fence_val);
        IUnknown_Release((IUnknown *)placed);
        VirtualFree(src, 0, MEM_RELEASE);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_HEAP_PROPERTIES heaps[] = {
        {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1},
        {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1},
        {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1},
    };
    const D3D12_RESOURCE_STATES states[] = {D3D12_RESOURCE_STATE_GENERIC_READ,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 256,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    volatile LONG64 *label = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    struct xs_cmd_queue *producer, *consumer;
    struct xs_cmd_list *write, *read;
    struct xs_device *device;
    ID3D12Resource *resources[3];
    ID3D12Fence *fences[3];
    UINT32 *src, *dst;
    void *allocator;
    UINT pass, i;
    bool split = argc == 2 && !strcmp(argv[1], "--replay-split");
    bool repeat = split || (argc == 2 && !strcmp(argv[1], "--replay"));
    bool completion_fallback = argc == 2 && !strcmp(argv[1], "--completion-fallback");
    bool placed_upload = completion_fallback || (argc == 2 && !strcmp(argv[1], "--placed-completion"));
    bool completion = placed_upload || (argc == 2 && !strcmp(argv[1], "--completion-timing"));
    bool timing = completion || (argc == 2 && !strcmp(argv[1], "--timing"));
    bool blocked = argc == 2 && !strcmp(argv[1], "--blocked-host-submission");

    EXPECT(dll && event && label && (argc == 1 || repeat || timing || blocked));
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&producer));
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

    if (repeat && replay(dll, producer, allocator, resources, fences, event, label, src, dst, split)) return 1;
    if (blocked && blocked_host_submission(dll, producer, allocator, resources, fences, event, src, dst)) return 1;
    if (timing)
    {
        ID3D12Fence *saved_epoch = producer->epoch_fence;

        if (completion_fallback) producer->epoch_fence = NULL;
        if (time_recording(dll, producer, allocator, resources, fences[1], event, src, dst,
                completion ? label : NULL, placed_upload)) return 1;
        producer->epoch_fence = saved_epoch;
    }

    for (pass = 1; argc == 1 && pass <= 12; ++pass)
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
        EXPECT(WaitForSingleObject(event, 20) == WAIT_TIMEOUT);
        EXPECT(InterlockedCompareExchange64(label, 0, 0) == pass - 1);
        EXPECT(device->sched_thread);

        CHECK(ID3D12Fence_Signal(fences[0], pass));
        EXPECT(WaitForSingleObject(event, 15000) == WAIT_OBJECT_0);
        EXPECT(*dst == *src);
        deadline = GetTickCount64() + 15000;
        while (InterlockedCompareExchange64(label, 0, 0) != pass && GetTickCount64() < deadline) Sleep(1);
        EXPECT(InterlockedCompareExchange64(label, 0, 0) == pass);
        IUnknown_Release((IUnknown *)read);
        IUnknown_Release((IUnknown *)write);
    }

    ID3D12Resource_Unmap(resources[2], 0, NULL);
    ID3D12Resource_Unmap(resources[0], 0, NULL);
    for (i = 0; i < ARRAYSIZE(resources); ++i) ID3D12Resource_Release(resources[i]);
    for (i = 0; i < ARRAYSIZE(fences); ++i) ID3D12Fence_Release(fences[i]);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)consumer);
    IUnknown_Release((IUnknown *)producer);
    IUnknown_Release((IUnknown *)device);
    VirtualFree((void *)label, 0, MEM_RELEASE);
    CloseHandle(event);
    if (argc == 1) puts("Twelve gated cross-queue copies and CPU-visible labels completed in order");
    return 0;
}

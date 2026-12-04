/* Check fence and label ordering across two Scarlett queues. */
#include "d3d12_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define CHECK(expr) EXPECT(SUCCEEDED(expr))

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *order_fn)(void *, void *, UINT64);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef void (WINAPI *label_fn)(void *, UINT64, UINT64, UINT, UINT);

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

int main(void)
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

    EXPECT(dll && event && label);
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

    for (pass = 1; pass <= 12; ++pass)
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
    puts("Twelve gated cross-queue copies and CPU-visible labels completed in order");
    return 0;
}

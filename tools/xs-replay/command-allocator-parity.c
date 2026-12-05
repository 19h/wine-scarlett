/* Exercise public D3D12 allocator resets with fenced copies and closed lists. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include <windows.h>
#include <d3d12.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    fprintf(stderr, "%s failed with %#lx\n", #expr, (unsigned long)hr_); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

enum { MAX_LISTS = 96, WARMUP_PASSES = 8 };

static int check_stale_recording(ID3D12Device *device, ID3D12CommandQueue *queue, bool destroy)
{
    ID3D12GraphicsCommandList *old, *replacement;
    ID3D12CommandAllocator *allocator;

    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&old));
    EXPECT(ID3D12CommandAllocator_Reset(allocator) == E_FAIL);
    CHECK(ID3D12GraphicsCommandList_Close(old));
    if (destroy)
    {
        EXPECT(!ID3D12CommandAllocator_Release(allocator));
        CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void **)&allocator));
    }
    else CHECK(ID3D12CommandAllocator_Reset(allocator));

    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&replacement));
    CHECK(ID3D12GraphicsCommandList_Close(replacement));
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&old);
    EXPECT(FAILED(ID3D12Device_GetDeviceRemovedReason(device)));
    ID3D12GraphicsCommandList_Release(replacement);
    ID3D12GraphicsCommandList_Release(old);
    ID3D12CommandAllocator_Release(allocator);
    printf("Rejected a closed list after allocator %s.\n", destroy ? "destruction" : "reset");
    return 0;
}

static int wait_for_queue(ID3D12CommandQueue *queue, ID3D12Fence *fence, HANDLE done, UINT64 value)
{
    CHECK(ID3D12CommandQueue_Signal(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
    return 0;
}

static int check_recordings(ID3D12Device *device, ID3D12CommandQueue *queue, D3D12_COMMAND_LIST_TYPE type,
        unsigned int count, unsigned int passes)
{
    const D3D12_HEAP_PROPERTIES upload_heap = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES read_heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_RESOURCE_DESC buffer = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, MAX_LISTS * sizeof(UINT32),
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, 0};
    ID3D12GraphicsCommandList *lists[MAX_LISTS];
    ID3D12CommandList *submit[MAX_LISTS];
    ID3D12CommandAllocator *allocator, *other;
    LARGE_INTEGER before, reset, recorded, queued, frequency;
    LONGLONG reset_ticks = 0, record_ticks = 0, submit_ticks = 0;
    ID3D12Fence *fence, *gate;
    ID3D12Resource *upload, *readback;
    UINT32 *source, *actual;
    unsigned int pass, i, offset;
    HANDLE done;

    EXPECT(count && count <= MAX_LISTS && passes > WARMUP_PASSES && passes <= 1024);
    EXPECT((done = CreateEventW(NULL, FALSE, FALSE, NULL)) && QueryPerformanceFrequency(&frequency));
    CHECK(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&fence));
    CHECK(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&gate));
    CHECK(ID3D12Device_CreateCommandAllocator(device, type, &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandAllocator(device, type, &IID_ID3D12CommandAllocator, (void **)&other));
    CHECK(ID3D12Device_CreateCommittedResource(device, &upload_heap, 0, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&upload));
    CHECK(ID3D12Device_CreateCommittedResource(device, &read_heap, 0, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&source));
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&actual));
    for (i = 0; i < MAX_LISTS; ++i) source[i] = 0x791b0000u | i;

    for (i = 0; i < count; ++i)
    {
        CHECK(ID3D12Device_CreateCommandList(device, 0, type, allocator, NULL,
                &IID_ID3D12GraphicsCommandList, (void **)&lists[i]));
        CHECK(ID3D12GraphicsCommandList_Close(lists[i]));
        submit[i] = (ID3D12CommandList *)lists[i];
    }

    for (pass = 0; pass < passes; ++pass)
    {
        QueryPerformanceCounter(&before);
        CHECK(ID3D12CommandAllocator_Reset(allocator));
        QueryPerformanceCounter(&reset);
        for (i = 0; i < count; ++i)
        {
            offset = (i + pass) % MAX_LISTS;
            CHECK(ID3D12GraphicsCommandList_Reset(lists[i], allocator, NULL));
            ID3D12GraphicsCommandList_CopyBufferRegion(lists[i], readback, i * sizeof(*actual),
                    upload, offset * sizeof(*source), sizeof(*actual));
            CHECK(ID3D12GraphicsCommandList_Close(lists[i]));
        }
        QueryPerformanceCounter(&recorded);
        ID3D12CommandQueue_ExecuteCommandLists(queue, count, submit);
        QueryPerformanceCounter(&queued);
        if (pass >= WARMUP_PASSES)
        {
            reset_ticks += reset.QuadPart - before.QuadPart;
            record_ticks += recorded.QuadPart - reset.QuadPart;
            submit_ticks += queued.QuadPart - recorded.QuadPart;
        }
        if (wait_for_queue(queue, fence, done, pass + 1)) return 2;
        for (i = 0; i < count; ++i) EXPECT(actual[i] == source[(i + pass) % MAX_LISTS]);
    }

    /* A blocked queue must consume the old recording before the new
     * recording on another allocator, even though both use the same list. */
    CHECK(ID3D12CommandAllocator_Reset(allocator));
    CHECK(ID3D12GraphicsCommandList_Reset(lists[0], allocator, NULL));
    ID3D12GraphicsCommandList_CopyBufferRegion(lists[0], readback, 0, upload, 12, 4);
    CHECK(ID3D12GraphicsCommandList_Close(lists[0]));
    CHECK(ID3D12CommandQueue_Wait(queue, gate, 1));
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, submit);
    CHECK(ID3D12GraphicsCommandList_Reset(lists[0], other, NULL));
    ID3D12GraphicsCommandList_CopyBufferRegion(lists[0], readback, 4, upload, 16, 4);
    CHECK(ID3D12GraphicsCommandList_Close(lists[0]));
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, submit);
    CHECK(ID3D12Fence_Signal(gate, 1));
    if (wait_for_queue(queue, fence, done, passes + 1)) return 2;
    EXPECT(actual[0] == source[3] && actual[1] == source[4]);
    source[4] ^= 0x10000;
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, submit);
    if (wait_for_queue(queue, fence, done, passes + 2)) return 2;
    EXPECT(actual[1] == source[4]);
    CHECK(ID3D12Device_GetDeviceRemovedReason(device));

    printf("%u lists, %u warm passes, %.3f us reset, %.3f us recording and %.3f us submit per pass\n",
            count, passes - WARMUP_PASSES,
            1e6 * reset_ticks / frequency.QuadPart / (passes - WARMUP_PASSES),
            1e6 * record_ticks / frequency.QuadPart / (passes - WARMUP_PASSES),
            1e6 * submit_ticks / frequency.QuadPart / (passes - WARMUP_PASSES));
    puts("Fenced copies matched through allocator resets, blocked execution, and replay.");
    for (i = 0; i < count; ++i) ID3D12GraphicsCommandList_Release(lists[i]);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Unmap(upload, 0, NULL);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(upload);
    ID3D12CommandAllocator_Release(other);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12Fence_Release(gate);
    ID3D12Fence_Release(fence);
    CloseHandle(done);
    return 0;
}

int main(int argc, char **argv)
{
    const bool copy = argc > 1 && !strcmp(argv[1], "--copy");
    const bool stale_reset = argc > 1 && !strcmp(argv[1], "--stale-reset");
    const bool stale_release = argc > 1 && !strcmp(argv[1], "--stale-release");
    const D3D12_COMMAND_QUEUE_DESC desc = {copy ? D3D12_COMMAND_LIST_TYPE_COPY : D3D12_COMMAND_LIST_TYPE_DIRECT};
    unsigned int count = argc > 2 ? atoi(argv[2]) : 48;
    unsigned int passes = argc > 3 ? atoi(argv[3]) : 108;
    ID3D12CommandQueue *queue;
    ID3D12Device *device;
    int status;

    CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    CHECK(ID3D12Device_CreateCommandQueue(device, &desc, &IID_ID3D12CommandQueue, (void **)&queue));
    if (stale_reset || stale_release)
        status = check_stale_recording(device, queue, stale_release);
    else
        status = check_recordings(device, queue, desc.Type, count, passes);
    ID3D12CommandQueue_Release(queue);
    ID3D12Device_Release(device);
    return status;
}

/* Exercise raw vertex-buffer snapshots through ordinary XS command lists. */
#include "d3d12_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s returned %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef void (WINAPI *bind_fn)(void *, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW *);

enum { WORKERS = 4, BINDS = 12, SOURCE_BYTES = 1152 * 1024, SOURCE_STEP = 64 };

struct worker
{
    struct xs_cmd_list *list;
    HANDLE start;
    const BYTE *source;
    UINT64 offsets[BINDS];
    unsigned int count;
    bool repeat;
};

static UINT64 bind_snapshot(struct xs_cmd_list *list, const BYTE *source, UINT32 size)
{
    const D3D12_VERTEX_BUFFER_VIEW view = {(UINT_PTR)source, size, 16};

    METHOD(list, 48, bind_fn)(list, 0, 1, &view);
    return list->cur_vbs[0].BufferLocation - list->dev->transient_gpu_va;
}

static DWORD WINAPI record_snapshots(void *arg)
{
    struct worker *worker = arg;
    unsigned int i;

    if (WaitForSingleObject(worker->start, 5000) != WAIT_OBJECT_0) return 1;
    for (i = 0; i < worker->count; ++i)
    {
        UINT32 skip = worker->repeat ? 0 : i * SOURCE_STEP;

        worker->offsets[i] = bind_snapshot(worker->list, worker->source + skip, SOURCE_BYTES - skip);
    }
    return 0;
}

static int read_snapshot(HMODULE dll, struct xs_cmd_list *list, const BYTE *source, UINT64 offset)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, 0};
    struct xs_device *device = list->dev;
    struct xs_cmd_queue *queue;
    ID3D12Resource *result;
    ID3D12Fence *fence;
    void *bytes, *command = list;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);

    EXPECT(done);
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &heap, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, 0, device->transient_buf, offset, desc.Width);
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, &command);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
    CHECK(ID3D12Resource_Map(result, 0, NULL, &bytes));
    EXPECT(!memcmp(bytes, source, (SIZE_T)desc.Width));
    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    CloseHandle(done);
    puts("Fenced readback matched the recorded snapshot.");
    return 0;
}

int main(void)
{
    const unsigned int num_workers = getenv("XS_TEST_STAGE_SERIAL") ? 1 : WORKERS;
    const bool repeat = !!getenv("XS_TEST_STAGE_REPEAT"), wrap = !!getenv("XS_TEST_STAGE_WRAP");
    struct worker work[WORKERS];
    struct xs_device *device;
    void *allocators[WORKERS];
    HANDLE threads[WORKERS], start = CreateEventW(NULL, TRUE, FALSE, NULL);
    LARGE_INTEGER before, after, frequency;
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    BYTE *data;
    UINT64 init_offset, quarter_size = 0;
    UINT32 generation = 0;
    unsigned int i, j;
    DWORD status;

    EXPECT(dll && start && QueryPerformanceFrequency(&frequency));
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    EXPECT((data = VirtualAlloc(NULL, (num_workers + 1) * SOURCE_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    for (i = 0; i < num_workers; ++i)
    {
        struct xs_cmd_list *list;
        BYTE *source = data + (i + 1) * SOURCE_BYTES;

        for (j = 0; j < SOURCE_BYTES; ++j) source[j] = (BYTE)(i * 13 + j + (j >> 12));
        CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocators[i]));
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocators[i], NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
        work[i] = (struct worker){.list = list, .start = start, .source = source,
                .count = wrap ? 1 : BINDS, .repeat = repeat};
    }

    init_offset = bind_snapshot(work[0].list, data, 256);
    EXPECT(device->transient_buf && init_offset >= 4096 && init_offset < device->transient_size);
    if (getenv("XS_TEST_STAGE_WARM"))
    {
        UINT64 bytes = num_workers * (repeat ? 1 : BINDS) * SOURCE_BYTES;

        EXPECT(!wrap && device->transient_head + bytes < device->transient_size / 4);
        memset(device->transient_ptr + device->transient_head, 0, (SIZE_T)bytes);
    }
    if (wrap)
    {
        EXPECT(num_workers == 1);
        quarter_size = device->transient_size / 4;
        generation = device->transient_q_gen[1];
        device->transient_head = quarter_size - 256;
        /* Model a reserved write that is still in progress when another
         * producer tries to reuse this quarter. No GPU work is in flight. */
        device->transient_writes[1] = 1;
    }
    for (i = 0; i < num_workers; ++i)
        EXPECT((threads[i] = CreateThread(NULL, 0, record_snapshots, &work[i], 0, NULL)));
    QueryPerformanceCounter(&before);
    SetEvent(start);
    if (wrap)
    {
        bool held;

        EXPECT(WaitForSingleObject(threads[0], 150) == WAIT_TIMEOUT);
        AcquireSRWLockExclusive(&device->stage_lock);
        held = device->transient_head == quarter_size - 256 && device->transient_q_gen[1] == generation;
        device->transient_writes[1] = 0;
        WakeAllConditionVariable(&device->transient_write_idle);
        ReleaseSRWLockExclusive(&device->stage_lock);
        EXPECT(held);
    }
    EXPECT(WaitForMultipleObjects(num_workers, threads, TRUE, 10000) == WAIT_OBJECT_0);
    QueryPerformanceCounter(&after);

    for (i = 0; i < num_workers; ++i)
    {
        EXPECT(GetExitCodeThread(threads[i], &status) && !status);
        CloseHandle(threads[i]);
        for (j = 0; j < work[i].count; ++j)
        {
            UINT32 skip = repeat ? 0 : j * SOURCE_STEP;
            UINT64 offset = work[i].offsets[j];

            EXPECT(offset >= 4096 && offset <= device->transient_size - (SOURCE_BYTES - skip));
            EXPECT(!memcmp(device->transient_ptr + offset, work[i].source + skip, SOURCE_BYTES - skip));
            if (repeat) EXPECT(offset == work[i].offsets[0]);
        }
    }
    if (wrap)
    {
        EXPECT(work[0].offsets[0] == quarter_size && device->transient_q_gen[1] != generation);
        puts("Ring wrap waited for the pending writer and preserved the snapshot.");
    }
    else
        printf("%u threads staged %u snapshots in %.3f ms (%s)\n", num_workers, num_workers * BINDS,
                1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart, repeat ? "repeated" : "suffixes");

    if (getenv("XS_TEST_STAGE_READBACK"))
    {
        static const BYTE zeros[4096];
        UINT64 old = work[0].offsets[0], updated, partial;
        BYTE *source = (BYTE *)work[0].source;
        DWORD protect;

        source[0] ^= 0x80;
        updated = bind_snapshot(work[0].list, source, SOURCE_BYTES);
        EXPECT(updated != old && device->transient_ptr[updated] != device->transient_ptr[old]);
        EXPECT(!memcmp(device->transient_ptr + updated, source, SOURCE_BYTES));
        EXPECT(VirtualProtect(source + SOURCE_BYTES - sizeof(zeros), sizeof(zeros), PAGE_NOACCESS, &protect));
        partial = bind_snapshot(work[0].list, source, SOURCE_BYTES);
        EXPECT(!memcmp(device->transient_ptr + partial, source, SOURCE_BYTES - sizeof(zeros)));
        EXPECT(!memcmp(device->transient_ptr + partial + SOURCE_BYTES - sizeof(zeros), zeros, sizeof(zeros)));
        EXPECT(VirtualProtect(source + SOURCE_BYTES - sizeof(zeros), sizeof(zeros), protect, &protect));
        if (read_snapshot(dll, work[0].list, source, updated)) return 3;
    }

    for (i = 0; i < num_workers; ++i)
    {
        IUnknown_Release((IUnknown *)work[i].list);
        IUnknown_Release((IUnknown *)allocators[i]);
    }
    CloseHandle(start);
    VirtualFree(data, 0, MEM_RELEASE);
    IUnknown_Release((IUnknown *)device);
    return 0;
}

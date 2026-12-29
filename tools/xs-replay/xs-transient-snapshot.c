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
typedef HRESULT (WINAPI *reset_fn)(void *, void *, void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef void (WINAPI *bind_fn)(void *, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW *);
typedef void (WINAPI *bind_index_fn)(void *, const D3D12_INDEX_BUFFER_VIEW *);

enum { WORKERS = 4, BINDS = 12, SOURCE_BYTES = 1152 * 1024, SOURCE_STEP = 64 };

struct worker
{
    struct xs_cmd_list *list;
    HANDLE start;
    const BYTE *source;
    UINT64 addresses[BINDS];
    unsigned int count;
    bool repeat, reverse;
};

static UINT64 bind_snapshot(struct xs_cmd_list *list, const BYTE *source, UINT32 size)
{
    const D3D12_VERTEX_BUFFER_VIEW view = {(UINT_PTR)source, size, 16};

    METHOD(list, 48, bind_fn)(list, 0, 1, &view);
    return list->cur_vbs[0].BufferLocation;
}

static const BYTE *snapshot_data(const struct xs_cmd_list *list, UINT64 va, UINT size,
        ID3D12Resource **resource, UINT64 *offset)
{
    const struct xs_indirect_upload *page;
    const struct xs_device *dev = list->dev;

    *offset = va - dev->transient_gpu_va;
    if (dev->transient_buf && *offset < dev->transient_size && size <= dev->transient_size - *offset)
    {
        *resource = dev->transient_buf;
        return dev->transient_ptr + *offset;
    }
    for (page = list->alloc->indirect_uploads; page; page = page->next)
    {
        *offset = va - page->va;
        if (*offset < page->size && size <= page->size - *offset)
        {
            *resource = page->resource;
            return page->data + *offset;
        }
    }
    return NULL;
}

static DWORD WINAPI record_snapshots(void *arg)
{
    struct worker *worker = arg;
    unsigned int i;

    if (WaitForSingleObject(worker->start, 5000) != WAIT_OBJECT_0) return 1;
    for (i = 0; i < worker->count; ++i)
    {
        UINT32 skip = worker->repeat ? 0 : (worker->reverse ? worker->count - 1 - i : i) * SOURCE_STEP;

        worker->addresses[i] = bind_snapshot(worker->list, worker->source + skip, SOURCE_BYTES - skip);
    }
    return 0;
}

static int read_snapshot(HMODULE dll, struct xs_cmd_list *list, const BYTE *source, UINT64 va)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, 0};
    struct xs_device *device = list->dev;
    struct xs_cmd_queue *queue;
    ID3D12Resource *result, *upload;
    ID3D12Fence *fence;
    void *bytes, *command = list;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);
    UINT64 offset, value;

    EXPECT(done);
    EXPECT(snapshot_data(list, va, desc.Width, &upload, &offset));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &heap, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, 0, upload, offset, desc.Width);
    CHECK(METHOD(list, 9, close_fn)(list));
    for (value = 1; value <= 2; ++value)
    {
        METHOD(queue, 10, submit_fn)(queue, 1, &command);
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        CHECK(ID3D12Resource_Map(result, 0, NULL, &bytes));
        EXPECT(!memcmp(bytes, source, (SIZE_T)desc.Width));
        ID3D12Resource_Unmap(result, 0, NULL);
    }
    ID3D12Resource_Release(result);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    CloseHandle(done);
    puts("Fenced readbacks matched the recorded snapshot on both submissions.");
    return 0;
}

/* A closed list can still be submitted. Discard its recording before
 * testing how many pages an idle allocator returns at reset. */
static int reset_idle_allocator(struct xs_cmd_list *list, void *allocator, void *other)
{
    CHECK(METHOD(list, 9, close_fn)(list));
    CHECK(METHOD(list, 10, reset_fn)(list, other, NULL));
    CHECK(METHOD(list, 9, close_fn)(list));
    CHECK(METHOD(allocator, 8, close_fn)(allocator));
    return 0;
}

static int check_slabs(struct xs_cmd_list *list, void *allocator, void *other, BYTE *source)
{
    struct xs_cmd_alloc *alloc = list->alloc;
    struct xs_device *dev = alloc->dev;
    const UINT size = 1024 * 1024;
    UINT round, i;

    for (round = 0; round < 3; ++round)
    {
        UINT64 first = 0, offset;
        const BYTE *snapshot;
        ID3D12Resource *resource;

        for (i = 0; i < 320; ++i)
        {
            UINT64 va;
            source[0] = i;
            va = bind_snapshot(list, source, size);
            EXPECT(va);
            if (!i) first = va;
            if (i == 158)
            {
                CHECK(METHOD(list, 9, close_fn)(list));
                CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
            }
        }
        snapshot = snapshot_data(list, first, size, &resource, &offset);
        EXPECT(snapshot && !snapshot[0]);
        EXPECT(dev->indirect_upload_slab_count == 10 && !dev->indirect_upload_free_count);
        if (reset_idle_allocator(list, allocator, other)) return 1;
        EXPECT(!alloc->indirect_uploads);
        EXPECT(dev->indirect_upload_slab_count == 8 && dev->indirect_upload_free_count == 256);
        CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    }
    puts("Slabs trimmed from 320 to 256 MiB after each allocator reset.");
    return 0;
}

static int check_upload_ranges(const struct xs_indirect_upload *pages, bool shared)
{
    const struct xs_indirect_upload *p, *q;

    for (p = pages; p; p = p->next)
    {
        EXPECT(!!p->heap == shared);
        if (!p->heap) continue;
        EXPECT(!(p->heap_offset % D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT));
        EXPECT(p->heap_offset + (UINT64)p->size <= (32ull << 20));
        for (q = p->next; q; q = q->next)
            if (p->heap == q->heap)
                EXPECT(p->heap_offset + p->size <= q->heap_offset || q->heap_offset + q->size <= p->heap_offset);
    }
    return 0;
}

/* Keep all pages live. The final page fits a heap but crosses the
 * per-device reservation limit. Use the maximum size for an IA snapshot. */
static int check_upload_limit(struct xs_cmd_list *list, void *allocator, void *other)
{
    struct xs_cmd_alloc *alloc = list->alloc;
    struct xs_device *dev = alloc->dev;
    const struct xs_indirect_upload *page;
    const BYTE *copies[65];
    const UINT size = 8u << 20;
    BYTE *source;
    UINT i;

    EXPECT(dev->large_upload_slabs && !dev->large_upload_heap_count);
    EXPECT((source = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    for (i = 0; i < ARRAYSIZE(copies); ++i)
    {
        ID3D12Resource *resource;
        UINT64 va, offset;

        source[0] = i + 1;
        source[size - 1] = 255 - i;
        va = bind_snapshot(list, source, size);
        copies[i] = snapshot_data(list, va, size, &resource, &offset);
        EXPECT(copies[i] && !offset);
        for (page = alloc->indirect_uploads; page && page->resource != resource; page = page->next) {}
        EXPECT(page && page->size == size);
        EXPECT(!!page->heap == (i + 1 < ARRAYSIZE(copies)));
        EXPECT(dev->large_upload_heap_count == min(i / 4 + 1, 16u));
    }
    for (i = 0; i < ARRAYSIZE(copies); ++i)
        EXPECT(copies[i][0] == i + 1 && copies[i][size - 1] == 255 - i);
    VirtualFree(source, 0, MEM_RELEASE);
    if (reset_idle_allocator(list, allocator, other)) return 1;
    EXPECT(!alloc->indirect_uploads && dev->large_upload_heap_count < 16);
    EXPECT(dev->indirect_upload_large_bytes <= (256ull << 20));
    EXPECT(dev->indirect_upload_large_allocated - dev->indirect_upload_large_freed
            == dev->indirect_upload_large_bytes);
    CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    puts("Upload heap overflow preserved every snapshot.");
    return 0;
}

/* Increasing an IA view in small steps must not pin every previous
 * upload until destruction of a long-lived command allocator. */
static int check_growth(struct xs_cmd_list *list, void *allocator, void *other, BYTE *source)
{
    struct xs_cmd_alloc *alloc = list->alloc;
    struct xs_device *dev = alloc->dev;
    const struct xs_indirect_upload *page;
    UINT64 peak = 0, idle = 0, first = 0;
    UINT i, round;

    for (i = 1; i <= 256; ++i)
    {
        UINT size = 1024 * 1024 + i * 512;
        UINT64 bytes = 0, va, offset;
        ID3D12Resource *resource;
        const BYTE *snapshot;

        source[size - 1] = i;
        va = bind_snapshot(list, source, size);
        if (i == 1) first = va;
        EXPECT(va == first);
        snapshot = snapshot_data(list, va, size, &resource, &offset);
        EXPECT(snapshot && !memcmp(snapshot, source, size));
        for (page = alloc->indirect_uploads; page; page = page->next) bytes += page->size;
        if (bytes > peak) peak = bytes;
        if (reset_idle_allocator(list, allocator, other)) return 1;
        EXPECT(!alloc->indirect_uploads && dev->indirect_upload_large_bytes == SOURCE_BYTES);
        CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    }
    printf("Increasing IA sizes retained up to %llu bytes per allocator.\n", (unsigned long long)peak);
    EXPECT(peak <= 2 * SOURCE_BYTES);
    EXPECT(dev->indirect_upload_large_hits == 255 && dev->indirect_upload_large_allocated == SOURCE_BYTES);

    /* A single recording may exceed the idle budget. Only trim at reset. */
    for (i = 0; i < 240; ++i)
    {
        source[0] = i;
        EXPECT(bind_snapshot(list, source, SOURCE_BYTES));
    }
    for (page = alloc->indirect_uploads; page; page = page->next) idle += page->size;
    EXPECT(idle == 240ull * SOURCE_BYTES && !dev->indirect_upload_large_bytes);
    EXPECT(!check_upload_ranges(alloc->indirect_uploads, dev->large_upload_slabs));
    EXPECT(dev->large_upload_heap_count == (dev->large_upload_slabs ? 9 : 0));
    if (reset_idle_allocator(list, allocator, other)) return 1;
    idle = 0;
    for (page = dev->indirect_upload_large; page; page = page->next) idle += page->size;
    EXPECT(!alloc->indirect_uploads && idle == dev->indirect_upload_large_bytes);
    EXPECT(idle && idle <= 256ull * 1024 * 1024);
    EXPECT(dev->indirect_upload_large_allocated - dev->indirect_upload_large_freed == idle);
    printf("Idle upload pages after a 270 MiB recording: %llu bytes.\n", (unsigned long long)idle);
    CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    if (!dev->large_upload_slabs) return 0;

    /* Alternate sizes after the burst forces evictions and leaves holes.
     * Recheck the oldest live bytes after placing the last resource. */
    EXPECT((source = VirtualAlloc(NULL, 8u << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    for (round = 0; round < 4; ++round)
    {
        const BYTE *copies[48];
        UINT sizes[ARRAYSIZE(copies)];

        for (i = 0; i < ARRAYSIZE(copies); ++i)
        {
            ID3D12Resource *resource;
            UINT64 va, offset;

            sizes[i] = (9u + (i * 13 + round * 7) % 56) << 17;
            source[0] = i + 1;
            source[sizes[i] - 1] = round + 1;
            va = bind_snapshot(list, source, sizes[i]);
            copies[i] = snapshot_data(list, va, sizes[i], &resource, &offset);
            EXPECT(copies[i]);
        }
        EXPECT(!check_upload_ranges(alloc->indirect_uploads, true));
        for (i = 0; i < ARRAYSIZE(copies); ++i)
            EXPECT(copies[i][0] == i + 1 && copies[i][sizes[i] - 1] == round + 1);
        if (reset_idle_allocator(list, allocator, other)) return 1;
        EXPECT(dev->indirect_upload_large_bytes <= (256ull << 20));
        EXPECT(!check_upload_ranges(dev->indirect_upload_large, true));
        CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    }
    VirtualFree(source, 0, MEM_RELEASE);
    puts("Mixed widths survived upload heap reuse and eviction.");
    return 0;
}

int main(void)
{
    const unsigned int num_workers = getenv("XS_TEST_STAGE_SERIAL") ? 1 : WORKERS;
    const bool repeat = !!getenv("XS_TEST_STAGE_REPEAT"), wrap = !!getenv("XS_TEST_STAGE_WRAP");
    const bool owned = !!getenv("XS_TEST_STAGE_OWNER");
    const bool reverse = !!getenv("XS_TEST_STAGE_REVERSE");
    struct worker work[WORKERS];
    struct xs_device *device;
    void *allocators[WORKERS];
    HANDLE threads[WORKERS], start = CreateEventW(NULL, TRUE, FALSE, NULL);
    LARGE_INTEGER before, after, frequency;
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    BYTE *data;
    UINT64 init_offset, ring_head, quarter_size = 0;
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
                .count = wrap ? 1 : BINDS, .repeat = repeat, .reverse = reverse};
    }

    if (getenv("XS_TEST_STAGE_SLABS") || getenv("XS_TEST_STAGE_GROWTH") || getenv("XS_TEST_STAGE_UPLOAD_LIMIT"))
    {
        void *other;
        int result;

        CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &other));
        if (getenv("XS_TEST_STAGE_SLABS"))
            result = check_slabs(work[0].list, allocators[0], other, data);
        else if (getenv("XS_TEST_STAGE_UPLOAD_LIMIT"))
            result = check_upload_limit(work[0].list, allocators[0], other);
        else
            result = check_growth(work[0].list, allocators[0], other, data);
        IUnknown_Release((IUnknown *)other);
        if (result) return 2;
        goto cleanup;
    }
    init_offset = bind_snapshot(work[0].list, data, 256);
    init_offset -= device->transient_gpu_va;
    EXPECT(device->transient_buf && init_offset >= 4096 && init_offset < device->transient_size);
    ring_head = device->transient_head;
    if (getenv("XS_TEST_STAGE_WARM"))
    {
        UINT64 bytes = num_workers * (repeat ? 1 : BINDS) * SOURCE_BYTES;

        EXPECT(!wrap && device->transient_head + bytes < device->transient_size / 4);
        if (owned)
        {
            for (i = 0; i < num_workers; ++i)
            {
                for (j = 0; j < (reverse ? BINDS : 1); ++j)
                {
                    UINT skip = reverse ? (BINDS - 1 - j) * SOURCE_STEP : 0;

                    EXPECT(bind_snapshot(work[i].list, work[i].source + skip, SOURCE_BYTES - skip));
                }
                CHECK(METHOD(work[i].list, 9, close_fn)(work[i].list));
                CHECK(METHOD(allocators[i], 8, close_fn)(allocators[i]));
                CHECK(METHOD(work[i].list, 10, reset_fn)(work[i].list, allocators[i], NULL));
            }
        }
        else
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

        EXPECT(WaitForSingleObject(threads[0], owned ? 500 : 150) == (owned ? WAIT_OBJECT_0 : WAIT_TIMEOUT));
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
            UINT32 skip = repeat ? 0 : (reverse ? work[i].count - 1 - j : j) * SOURCE_STEP;
            ID3D12Resource *resource;
            UINT64 offset;
            const BYTE *snapshot = snapshot_data(work[i].list, work[i].addresses[j], SOURCE_BYTES - skip,
                    &resource, &offset);

            EXPECT(snapshot && !memcmp(snapshot, work[i].source + skip, SOURCE_BYTES - skip));
            if (owned) EXPECT(resource != device->transient_buf);
            if ((owned && !reverse) || repeat) EXPECT(work[i].addresses[j] == work[i].addresses[0] + skip);
        }
    }
    if (wrap)
    {
        if (owned)
        {
            EXPECT(device->transient_head == quarter_size - 256 && device->transient_q_gen[1] == generation);
            puts("The allocator upload completed while the shared ring had a pending writer.");
        }
        else
        {
            EXPECT(work[0].addresses[0] == device->transient_gpu_va + quarter_size && device->transient_q_gen[1] != generation);
            puts("Ring wrap waited for the pending writer and preserved the snapshot.");
        }
    }
    else
    {
        UINT64 bytes = device->transient_head - ring_head;

        if (owned)
        {
            EXPECT(!bytes);
            for (i = 0; i < num_workers; ++i)
            {
                const struct xs_indirect_upload *page;

                EXPECT(work[i].list->alloc->indirect_uploads);
                if (!reverse) EXPECT(!work[i].list->alloc->indirect_uploads->next);
                for (page = work[i].list->alloc->indirect_uploads; page; page = page->next)
                    bytes += page == work[i].list->alloc->indirect_upload ? work[i].list->alloc->indirect_upload_offset : page->size;
            }
        }
        printf("%u threads bound %u snapshots in %.3f ms (%s), %llu upload bytes reserved.\n",
                num_workers, num_workers * BINDS, 1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart,
                repeat ? "repeated" : reverse ? "reverse suffixes" : "suffixes", (unsigned long long)bytes);
    }

    if (getenv("XS_TEST_STAGE_READBACK"))
    {
        static const BYTE zeros[4096];
        const BYTE *old, *updated, *partial;
        UINT64 va, offset;
        ID3D12Resource *resource;
        BYTE *source = (BYTE *)work[0].source;
        DWORD protect;

        old = snapshot_data(work[0].list, work[0].addresses[0], SOURCE_BYTES, &resource, &offset);
        EXPECT(old);
        source[0] ^= 0x80;
        va = bind_snapshot(work[0].list, source, SOURCE_BYTES);
        updated = snapshot_data(work[0].list, va, SOURCE_BYTES, &resource, &offset);
        EXPECT(updated && updated != old && updated[0] != old[0]);
        EXPECT(!memcmp(updated, source, SOURCE_BYTES));
        EXPECT(VirtualProtect(source + SOURCE_BYTES - sizeof(zeros), sizeof(zeros), PAGE_NOACCESS, &protect));
        partial = snapshot_data(work[0].list, bind_snapshot(work[0].list, source, SOURCE_BYTES), SOURCE_BYTES,
                &resource, &offset);
        EXPECT(partial && !memcmp(partial, source, SOURCE_BYTES - sizeof(zeros)));
        EXPECT(!memcmp(partial + SOURCE_BYTES - sizeof(zeros), zeros, sizeof(zeros)));
        EXPECT(VirtualProtect(source + SOURCE_BYTES - sizeof(zeros), sizeof(zeros), protect, &protect));
        if (owned)
        {
            struct xs_cmd_list *list = work[0].list;
            D3D12_INDEX_BUFFER_VIEW view = {(UINT_PTR)source + 16, SOURCE_BYTES - 16, DXGI_FORMAT_R32_UINT};
            const BYTE *indexed;

            METHOD(list, 47, bind_index_fn)(list, &view);
            indexed = snapshot_data(list, list->alloc->ia_snapshot.va, view.SizeInBytes, &resource, &offset);
            EXPECT(list->host_ib_set && list->alloc->ia_snapshot.source == view.BufferLocation);
            EXPECT(indexed && !memcmp(indexed, source + 16, view.SizeInBytes));
            /* Force the shared ring through all quarters before the old upload
             * is first submitted. Each allocation dirties only a small page. */
            for (i = 0; i < 4; ++i)
            {
                UINT64 quarter = device->transient_head / (device->transient_size / 4);

                device->transient_head = (quarter + 1) * (device->transient_size / 4) - 256;
                data[0]++;
                EXPECT(bind_snapshot(work[0].list, data, 512));
            }
            EXPECT(!memcmp(updated, source, SOURCE_BYTES));
        }
        if (read_snapshot(dll, work[0].list, source, va)) return 3;
        if (owned)
        {
            struct xs_cmd_list *list = work[0].list;
            struct xs_host_alloc *owner;
            const BYTE *replacement;

            source[0] ^= 0x40;
            CHECK(METHOD(list, 10, reset_fn)(list, allocators[0], NULL));
            EXPECT(bind_snapshot(list, source, SOURCE_BYTES) != va);
            EXPECT(updated[0] != source[0]);
            CHECK(METHOD(list, 9, close_fn)(list));
            owner = list->alloc->pooled_alloc;
            CHECK(METHOD(allocators[0], 8, close_fn)(allocators[0]));
            /* A closed recording leases its pages until the list is
             * reopened. A replacement pool must detach the old uploads
             * without invalidating the snapshot still held by the list. */
            if (owner != list->alloc->pooled_alloc)
            {
                EXPECT(!list->alloc->indirect_uploads);
                EXPECT(updated[0] == (source[0] ^ 0x40));
                EXPECT(!memcmp(updated + 1, source + 1, SOURCE_BYTES - 1));
            }
            CHECK(METHOD(list, 10, reset_fn)(list, allocators[0], NULL));
            va = bind_snapshot(list, source, SOURCE_BYTES);
            if (owner == list->alloc->pooled_alloc) EXPECT(va == work[0].addresses[0]);
            replacement = snapshot_data(list, va, SOURCE_BYTES, &resource, &offset);
            EXPECT(replacement && !memcmp(replacement, source, SOURCE_BYTES));
            puts("Upload snapshots matched across allocator reset.");
        }
    }

cleanup:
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

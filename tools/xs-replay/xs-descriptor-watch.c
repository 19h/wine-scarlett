/* Drive shader-visible write-watch scans through the XS submit path.
 * Run with XS_COALESCE_MS=0 to resubmit the same completed command list.
 * XS_WATCH_TIMING=1 enables per-submit timing for the descriptor timing modes.
 * Append --bound to --rewrite, --paged-rewrite or --paged-staged-distinct to include
 * the backend's flush of a bound heap in the fenced submit timing.
 * Use --rewrite for hosts whose descriptor limit is below the XS paged heap size.
 * Append --write-payload to --paged-staged-distinct to refresh distinct mirrors.
 * --paged-staged-share checks overlapping mirrors across workers and submissions.
 * --queue-intervals also advances PresentX across a timestamp ring wrap.
 * --paged-staged-wrap forces ring reuse between watched views in one submit.
 * Pass a byte width and watched page count after --write-payload,
 * --keep-payload or --revoke-payload to vary the distinct-view workload.
 * Revocation alternates inaccessible and live payloads across descriptor pages,
 * then restores access without moving the views.
 * --paged-history-limit checks descriptor reuse across a large dirty range.
 * --paged-history-stream checks the same pages in a single submit.
 * --paged-metadata reads back the GPU stride and record-count tables after
 * sparse and dense edits through the guest heap mapping and concurrent
 * API writes to paged slots after Close.
 * --paged-va-dense alternates changed and unchanged inline views during
 * distant VA churn. --paged-va-dense-local churns within the same region.
 * --api-writes, --api-writes-identity and --api-writes-paged time the
 * out-of-line CBV API and CPU submit. --distinct writes each slot once.
 * --copy-records uses CopyDescriptorsSimple with inline CBV sources. */
#include "d3d12_xs_private.h"
#include "winternl.h"
#include "ntstatus.h"
#include "wine/gameos_memory.h"

#include <stdio.h>

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s returned %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *set_heaps_fn)(void *, UINT, struct xs_desc_heap *const *);
typedef HRESULT (WINAPI *reset_fn)(void *, struct xs_cmd_alloc *, void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef void (WINAPI *cbv_fn)(void *, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *srv_fn)(void *, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *copy_fn)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
        D3D12_DESCRIPTOR_HEAP_TYPE);
typedef void (WINAPI *raw_srv_fn)(void *, const D3D12_RESOURCE_DESC *, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
typedef HRESULT (WINAPI *remap_fn)(void *, UINT, const void *, UINT64, UINT, UINT);
typedef HRESULT (WINAPI *clear_mapping_fn)(void *, UINT64, UINT, UINT);
typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);
typedef HRESULT (WINAPI *present_fn)(void *, UINT, const void *, const void *);

enum { PAGE = 4096, WIDTH = 16 * PAGE, PAGE_SLOTS = PAGE / XS_DESC_INC_CBV_SRV_UAV, PAGES = 256,
        ACTIVE = 96, WARMUP = 4, PASSES = 24, STAGED_MAX_WIDTH = 4096 };

static unsigned int page_slot(unsigned int first, unsigned int page, bool scattered)
{
    /* Four active ranges with the same low nine bits in the guest page ID. */
    if (scattered) page = (page % (PAGES / 4)) + (page / (PAGES / 4)) * 512;
    return first + page * PAGE_SLOTS;
}

static D3D12_CPU_DESCRIPTOR_HANDLE handle(struct xs_desc_heap *heap, unsigned int slot)
{
    return (D3D12_CPU_DESCRIPTOR_HANDLE){(UINT_PTR)(heap->shadow_cpu + (SIZE_T)slot * heap->xbox_inc)};
}

static void write_view_sized(struct xs_desc_heap *heap, unsigned int slot, UINT64 va, bool cbv, UINT32 size)
{
    UINT32 view[] = {(UINT32)va, ((va >> 32) & 0xffffu) | (cbv ? 16u << 16 : 0),
            cbv ? 1 : size, cbv ? 0x2403c : 0x31014204};

    memcpy((void *)handle(heap, slot).ptr, view, sizeof(view));
}

static void write_view(struct xs_desc_heap *heap, unsigned int slot, UINT64 va, bool cbv)
{
    write_view_sized(heap, slot, va, cbv, 16);
}

static UINT64 staged_view_va(UINT64 va, unsigned int slot, unsigned int variant, bool distinct, UINT32 stride)
{
    return distinct ? va + WIDTH + stride * (2 * slot + variant) : va + WIDTH - 4 * (1 + variant);
}

static int submit(struct xs_cmd_queue *queue, struct xs_cmd_list *list, ID3D12Fence *fence, HANDLE done, UINT64 value)
{
    EXPECT(list->host_cl);
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
    return 0;
}

/* Repeated page-local and cross-worker references must see the same
 * complete image, including a rewrite between two uses of the same key. */
static int shared_mirrors(struct xs_device *device, struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        struct xs_desc_heap *heap, ID3D12Fence *fence, HANDLE done, unsigned int first, bool intervals)
{
    enum { BLOCKS = 64, VIEWS = 4, LARGE = 40 * WIDTH };
    const UINT32 sizes[VIEWS] = {LARGE, 2 * WIDTH, LARGE - PAGE, 2 * PAGE};
    const unsigned int passes = intervals ? 192 : PASSES;
    UINT64 offsets[VIEWS], addresses[VIEWS];
    LARGE_INTEGER before, after, freq;
    unsigned int pass, block, i;
    BYTE *data;
    LONGLONG ticks = 0;

    EXPECT((data = VirtualAlloc(NULL, 2 * LARGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    EXPECT(QueryPerformanceFrequency(&freq));
    for (i = 0; i < VIEWS; ++i)
        addresses[i] = (UINT_PTR)(data + (i / 2) * LARGE);
    for (pass = 0; pass < passes; ++pass)
    {
        memset(data, pass + 1, LARGE);
        memset(data + LARGE, 0x80 + pass, LARGE);
        /* The two extents at each base share a prefix. Change the
         * suffix separately so a short copy cannot satisfy both. */
        data[LARGE - 1] = 0x40 + pass;
        data[2 * LARGE - PAGE - 1] = 0xc0 + pass;
        for (block = 0; block < BLOCKS; ++block)
            for (i = 0; i < VIEWS; ++i)
            {
                unsigned int slot = first + 2 * block * PAGE_SLOTS + (i ^ (pass & 3));

                write_view_sized(heap, slot, addresses[i], false, sizes[i]);
            }
        QueryPerformanceCounter(&before);
        if (submit(queue, list, fence, done, pass + 1)) return 2;
        QueryPerformanceCounter(&after);
        if (pass >= WARMUP) ticks += after.QuadPart - before.QuadPart;
        if (intervals) CHECK(METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL));

        for (block = 0; block < BLOCKS; ++block)
            for (i = 0; i < VIEWS; ++i)
            {
                unsigned int slot = first + 2 * block * PAGE_SLOTS + (i ^ (pass & 3));
                const struct xs_desc_entry *entry = &heap->entries[slot];
                UINT64 offset = entry->staged_host_va - device->transient_gpu_va;

                EXPECT(entry->gpu_va == addresses[i] && entry->staged_host_sz == sizes[i]);
                EXPECT(offset < device->transient_size && sizes[i] <= device->transient_size - offset);
                if (!block)
                {
                    offsets[i] = offset;
                    EXPECT(!memcmp((const BYTE *)device->transient_ptr + offset,
                            (const void *)(UINT_PTR)addresses[i], sizes[i]));
                }
                else EXPECT(offsets[i] == offset);
            }
    }
    VirtualFree(data, 0, MEM_RELEASE);
    printf("Shared mirrors matched across %u scattered pages and %u submits, %.3f ms warm\n",
            BLOCKS, passes, ticks * 1000.0 / freq.QuadPart / (passes - WARMUP));
    return 0;
}

enum { API_THREADS = 4, API_SLOTS = 512 };

struct api_writer
{
    struct xs_device *device;
    struct xs_desc_heap *heap;
    HANDLE start;
    UINT64 va;
    unsigned int base, rounds, pass;
    bool copy_records;
    UINT32 cbv_size;
};

static DWORD WINAPI write_inline_cbvs(void *arg)
{
    const struct api_writer *writer = arg;
    cbv_fn create = METHOD(writer->device, 17, cbv_fn);
    copy_fn copy = METHOD(writer->device, 24, copy_fn);
    unsigned int i, round;

    if (WaitForSingleObject(writer->start, 5000) != WAIT_OBJECT_0) return 1;
    for (round = 0; round < writer->rounds; ++round)
    {
        const D3D12_CONSTANT_BUFFER_VIEW_DESC desc = {writer->va + 256 * ((writer->pass + round) & 1),
                writer->cbv_size ? writer->cbv_size : 256};
        D3D12_CPU_DESCRIPTOR_HANDLE source = handle(writer->heap,
                writer->heap->desc.NumDescriptors - 2 + ((writer->pass + round) & 1));

        for (i = 0; i < API_SLOTS; ++i)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE dst = handle(writer->heap, writer->base + i);

            if (writer->copy_records)
                copy(writer->device, 1, dst, source, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            else create(writer->device, &desc, dst);
        }
    }
    return 0;
}

static int time_inline_cbvs(struct xs_device *device, struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        struct xs_desc_heap *heap, struct xs_resource *resource, unsigned int base,
        ID3D12Fence *fence, HANDLE done, bool distinct, bool copy_records)
{
    const unsigned int rounds = distinct ? 1 : 16, warmup = 4, passes = 12;
    struct api_writer writers[API_THREADS];
    HANDLE threads[API_THREADS], start;
    LARGE_INTEGER before, after, frequency;
    LONGLONG ticks = 0;
    unsigned int pass, i;

    EXPECT(QueryPerformanceFrequency(&frequency));
    EXPECT((start = CreateEventW(NULL, TRUE, FALSE, NULL)));
    if (copy_records)
    {
        cbv_fn create = METHOD(device, 17, cbv_fn);
        unsigned int source = heap->desc.NumDescriptors - 2;

        EXPECT(base + API_THREADS * API_SLOTS <= source);
        for (i = 0; i < 2; ++i)
        {
            D3D12_CONSTANT_BUFFER_VIEW_DESC desc = {resource->xbox_va + 256 * i, 256};

            create(device, &desc, handle(heap, source + i));
        }
    }
    for (pass = 0; pass < warmup + passes; ++pass)
    {
        EXPECT(ResetEvent(start));
        for (i = 0; i < API_THREADS; ++i)
        {
            writers[i] = (struct api_writer){device, heap, start, resource->xbox_va,
                    base + i * API_SLOTS, rounds, pass, copy_records};
            EXPECT((threads[i] = CreateThread(NULL, 0, write_inline_cbvs, &writers[i], 0, NULL)));
        }
        QueryPerformanceCounter(&before);
        EXPECT(SetEvent(start));
        EXPECT(WaitForMultipleObjects(API_THREADS, threads, TRUE, 5000) == WAIT_OBJECT_0);
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        QueryPerformanceCounter(&after);
        if (pass >= warmup) ticks += after.QuadPart - before.QuadPart;

        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        for (i = 0; i < API_THREADS * API_SLOTS; ++i)
            EXPECT(heap->entries[base + i].staged_host_va == resource->host_va + 256 * ((pass + rounds - 1) & 1));
        for (i = 0; i < API_THREADS; ++i)
        {
            DWORD status;

            EXPECT(GetExitCodeThread(threads[i], &status) && !status);
            CloseHandle(threads[i]);
        }
    }
    CloseHandle(start);
    printf("%u API CBV %s over %u slots and CPU submit averaged %.3f ms over %u passes\n",
            API_THREADS * API_SLOTS * rounds, copy_records ? "copies" : "writes",
            API_THREADS * API_SLOTS, ticks * 1000.0 / frequency.QuadPart / passes, passes);
    return 0;
}

struct upload_fence_probe
{
    ID3D12Fence *fence;
    HANDLE release;
    UINT64 value;
    LONG released;
};

static DWORD WINAPI release_upload_probe(void *arg)
{
    struct upload_fence_probe *probe = arg;

    /* A finite deadline keeps the eager recorder safe to run as a control. */
    WaitForSingleObject(probe->release, 125);
    InterlockedExchange(&probe->released, 1);
    return FAILED(ID3D12Fence_Signal(probe->fence, probe->value));
}

static int idle_upload_slot(HMODULE dll, struct xs_cmd_queue *queue, struct xs_cmd_list *list, ID3D12Fence *done_fence,
        HANDLE done, BYTE *data, const BYTE *actual, BYTE *expected, UINT bytes)
{
    const UINT slot = queue->upload_slot;
    const UINT64 saved_value = queue->upload_slot_fence_val[slot];
    const UINT64 saved_next = queue->upload_fence_val;
    const UINT32 saved_epoch = queue->upload_epoch_slots & (1u << slot);
    ID3D12Fence *saved_fence = queue->upload_fence;
    struct upload_fence_probe probe;
    UINT i;
    bool waited[2];

    CHECK(ID3D12Device2_CreateFence(queue->dev->host_dev, 0,
            D3D12_FENCE_FLAG_NONE, GUID_EXPORT(IID_ID3D12Fence), (void **)&probe.fence));
    EXPECT((probe.release = CreateEventW(NULL, FALSE, FALSE, NULL)));
    queue->upload_fence = probe.fence;
    queue->upload_fence_val = 2;
    queue->upload_epoch_slots &= ~(1u << slot);
    for (i = 0; i < ARRAYSIZE(waited); ++i)
    {
        HANDLE thread;
        DWORD status;

        if (i)
        {
            memset(data, 0x5c, 64);
            memset(expected, 0x5c, 64);
        }
        EXPECT(queue->upload_slot == slot);
        queue->upload_slot_fence_val[slot] = probe.value = i + 1;
        probe.released = 0;
        EXPECT((thread = CreateThread(NULL, 0, release_upload_probe, &probe, 0, NULL)));
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        waited[i] = InterlockedCompareExchange(&probe.released, 0, 0) != 0;
        EXPECT(SetEvent(probe.release));
        EXPECT(WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0 && GetExitCodeThread(thread, &status) && !status);
        CloseHandle(thread);
        ResetEvent(probe.release);
        CHECK(METHOD(queue, 16, signal_fn)(queue, done_fence, i + 2));
        CHECK(ID3D12Fence_SetEventOnCompletion(done_fence, i + 2, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        EXPECT(!memcmp(actual, expected, bytes));
    }
    queue->upload_fence = saved_fence;
    queue->upload_fence_val = saved_next;
    queue->upload_slot_fence_val[slot] = saved_value;
    queue->upload_epoch_slots = (queue->upload_epoch_slots & ~(1u << slot)) | saved_epoch;
    CloseHandle(probe.release);
    ID3D12Fence_Release(probe.fence);
    printf("Upload slot wait: clean %u, dirty %u. Both reads matched after the fence.\n", waited[0], waited[1]);
    EXPECT(!waited[0] && waited[1]);
    return 0;
}

static int retry_upload_slot(HMODULE dll, struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        ID3D12Fence *fence, HANDLE done, struct xs_resource *placed, BYTE *data, const BYTE *actual, BYTE *expected,
        UINT bytes, UINT64 value, UINT stride)
{
    const UINT slot = queue->upload_slot;
    const UINT64 saved_value = queue->upload_slot_fence_val[slot];
    ID3D12GraphicsCommandList *blocker, *saved_list = queue->upload_cl[slot];
    ID3D12CommandAllocator *blocked, *saved_allocator = queue->upload_alloc[slot];
    UINT offset;
    int status;
    bool retry;

    CHECK(ID3D12Device2_CreateCommandAllocator(queue->dev->host_dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
            GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&blocked));
    CHECK(ID3D12Device2_CreateCommandList(queue->dev->host_dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            blocked, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&blocker));
    /* A recording list prevents allocator reset, without requiring a GPU wait. */
    queue->upload_alloc[slot] = blocked;
    queue->upload_cl[slot] = blocker;
    queue->upload_slot_fence_val[slot] = 0;
    for (offset = 128; offset + 64 <= bytes; offset += stride)
    {
        memset(data + offset, 0x61, 64);
        data[offset] = data[offset + 63] = 0xff;
    }
    status = submit(queue, list, fence, done, value);
    retry = placed->uav_watch_initial;
    queue->upload_slot_fence_val[slot] = saved_value;
    queue->upload_cl[slot] = saved_list;
    queue->upload_alloc[slot] = saved_allocator;
    CHECK(ID3D12GraphicsCommandList_Close(blocker));
    ID3D12GraphicsCommandList_Release(blocker);
    ID3D12CommandAllocator_Release(blocked);
    EXPECT(!status && retry && queue->upload_slot == slot && !memcmp(actual, expected, bytes));

    /* Leave some dirty runs untouched after the reset. Rewrite both ends
     * of the others to the inverse of the failed snapshot. A retry must
     * not compare against that snapshot or a modified version of it. */
    for (offset = 128; offset + 64 <= bytes; offset += stride)
    {
        if ((offset / stride) & 1)
            data[offset] = data[offset + 63] = 0;
        memcpy(expected + offset, data + offset, 64);
    }
    if (submit(queue, list, fence, done, value + 1)) return 2;
    EXPECT(!memcmp(actual, expected, bytes));
    printf("Fenced upload retry matched after a failed reset (stride %u bytes).\n", stride);
    return 0;
}

static int upload_parity(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        struct xs_cmd_alloc *allocator, ID3D12Fence *fence, HANDLE done, const char *mode)
{
    enum { RUN = 64, WARMUP = 4, PASSES = 24 };
    const bool dense = !strcmp(mode, "--upload-contiguous");
    const bool large_fragments = !strcmp(mode, "--upload-fragments-large");
    const bool single = !strcmp(mode, "--upload-single");
    const bool idle_slot = !strcmp(mode, "--upload-idle-slot");
    const bool more_page_tails = !strcmp(mode, "--upload-page-tails-dense");
    const bool page_tails = more_page_tails || !strcmp(mode, "--upload-page-tails");
    const bool full_scan = !strcmp(mode, "--upload-fullscan");
    const bool mixed = !strcmp(mode, "--upload-scatter-mixed");
    const bool windowed = !strncmp(mode, "--upload-scatter-", strlen("--upload-scatter-"));
    /* Include more than one kernel page result and a partial final page. */
    const UINT bytes = full_scan ? 24 * 1024 * 1024 + RUN : dense ? 5 * 1024 * 1024
            : large_fragments ? 9 * 1024 * 1024 + RUN
            : windowed && !mixed ? 512 * 1024 : more_page_tails ? 2 * 1024 * 1024 : 1024 * 1024;
    const UINT stride = full_scan ? 521 * PAGE : page_tails ? PAGE : dense ? RUN
            : mixed ? 16 * RUN : windowed ? 4 * RUN : 2 * RUN;
    const UINT offset = windowed ? (64u << 20) - bytes / 2 : 0;
    const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1,
            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES};
    ID3D12Resource *seed, *result;
    struct xs_resource *placed;
    BYTE *reservation, *data, *actual, *mapped, *expected;
    LARGE_INTEGER before, after, completed, frequency;
    UINT64 ticks = 0, fence_ticks = 0;
    unsigned int pass, off;
    DWORD old_protection;
    int status = 0;

    EXPECT((reservation = VirtualAlloc(NULL, offset + bytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
    data = reservation + offset;
    EXPECT((expected = malloc(bytes)));
    memset(expected, 0x7d, bytes);
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &up, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&seed));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    CHECK(ID3D12Resource_Map(seed, 0, NULL, (void **)&mapped));
    memcpy(mapped, expected, bytes);
    ID3D12Resource_Unmap(seed, 0, NULL);
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    desc.Width += offset;
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)reservation, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&placed));
    barrier.Transition.pResource = placed->host_res;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, placed->host_res, offset, seed, 0, bytes);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = windowed ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_GENERIC_READ;
    ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
    CHECK(METHOD(list, 9, close_fn)(list));
    if (submit(queue, list, fence, done, 1)) return 2;

    CHECK(ID3D12CommandAllocator_Reset(allocator->host_alloc));
    CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&actual));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, 0, placed->host_res, offset, bytes);
    CHECK(METHOD(list, 9, close_fn)(list));
    EXPECT(QueryPerformanceFrequency(&frequency));
    if (getenv("XS_WATCH_TRAFFIC"))
    {
        device->in_3d_world = 2;
        device->dbg_present_count = 50;
    }
    if (idle_slot)
    {
        status = idle_upload_slot(dll, queue, list, fence, done, data, actual, expected, bytes);
        if (!status) status = retry_upload_slot(dll, queue, list, fence, done, placed, data, actual, expected, bytes, 4, bytes);
        if (!status) status = retry_upload_slot(dll, queue, list, fence, done, placed, data, actual, expected, bytes, 6, 2 * PAGE);
    }
    else for (pass = 1; pass <= PASSES + 2; ++pass)
    {
        UINT size = single ? RUN : bytes;
        UINT protect_offset = (bytes - 1) & ~(PAGE - 1);

        if (pass == PASSES + 1)
        {
            EXPECT(VirtualProtect(data + protect_offset, PAGE, PAGE_NOACCESS, &old_protection));
            size = min(size, protect_offset);
        }
        if (pass == PASSES + 2) EXPECT(VirtualProtect(data + protect_offset, PAGE, PAGE_READWRITE, &old_protection));
        for (off = page_tails || full_scan ? PAGE - RUN : 0; off < size; off += stride)
        {
            unsigned int write_size = windowed ? RUN * (1 + off / stride % 3) : RUN;

            if (windowed && off == bytes / 2) continue;
            if (mixed)
            {
                static const unsigned int blocks[] = {1, 2, 1, 5, 1, 2, 3, 4, 1, 6, 2, 7, 1, 8, 1, 9};

                write_size = RUN * blocks[off / stride % ARRAYSIZE(blocks)];
            }
            if (page_tails && (off & PAGE))
            {
                /* Resetting write watch observes this store, but the GPU's
                 * bytes on the clean block must survive. */
                memset(data + off, 0, RUN);
                continue;
            }
            if (mixed)
            {
                unsigned int i;

                for (i = 0; i < write_size; ++i)
                    data[off + i] = expected[off + i] = (BYTE)(pass * 131 + off / stride + i * 19);
            }
            else
            {
                memset(data + off, pass, write_size);
                memset(expected + off, pass, write_size);
            }
        }
        if (windowed)
        {
            /* The copy that crosses the writable view boundary must also arrive. */
            memset(data + bytes / 2 - RUN, pass, 2 * RUN);
            memset(expected + bytes / 2 - RUN, pass, 2 * RUN);
        }
        if (full_scan && size == bytes)
        {
            memset(data + bytes - RUN, pass, RUN);
            memset(expected + bytes - RUN, pass, RUN);
        }
        QueryPerformanceCounter(&before);
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        QueryPerformanceCounter(&after);
        if (pass > WARMUP && pass <= PASSES) ticks += after.QuadPart - before.QuadPart;
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        QueryPerformanceCounter(&completed);
        if (pass > WARMUP && pass <= PASSES) fence_ticks += completed.QuadPart - before.QuadPart;
        EXPECT(!memcmp(actual, expected, bytes));
    }
    if (!idle_slot)
        printf("%s preserved GPU-only bytes and matched fenced readback, %.3f ms/submit, %.3f ms through fence\n",
                mode, 1000.0 * ticks / frequency.QuadPart / (PASSES - WARMUP),
                1000.0 * fence_ticks / frequency.QuadPart / (PASSES - WARMUP));
    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    ID3D12Resource_Release(seed);
    IUnknown_Release((IUnknown *)placed);
    EXPECT(VirtualFree(reservation, 0, MEM_RELEASE));
    free(expected);
    return status;
}

static int fullscan_batch_parity(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        struct xs_cmd_alloc *allocator, ID3D12Fence *fence, HANDLE done, const char *mode)
{
    enum { MAX_BUFFERS = 513, RUN = 64, WARMUP = 4, PASSES = 24 };
    const bool chunks = !strcmp(mode, "--upload-watch-chunks");
    const bool tail = !strcmp(mode, "--upload-fullscan-batch-tail");
    const bool holes = !strcmp(mode, "--upload-fullscan-batch-holes");
    const bool wide = !strcmp(mode, "--upload-fullscan-batch-wide");
    const bool physical = !strcmp(mode, "--upload-fullscan-physical");
    const bool split = !strcmp(mode, "--upload-fullscan-split");
    const bool dense = !strcmp(mode, "--upload-fullscan-dense");
    const bool rearm = split || dense || !strcmp(mode, "--upload-fullscan-rearm");
    const UINT count = chunks ? MAX_BUFFERS : wide || physical ? 5 : tail ? 33 : dense ? 96 : 16;
    const UINT span = chunks ? 65536 : wide || physical ? 6 * 1024 * 1024 : tail ? 768 * 1024 : 1536 * 1024;
    const UINT bytes = count * span;
    const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES};
    ID3D12Resource *seed, *result;
    struct xs_resource *placed[MAX_BUFFERS];
    BYTE *data[MAX_BUFFERS], *expected, *mapped, *actual, *pool = NULL, *writer = NULL;
    ULONG_PTR frames = bytes / 65536 + 1, *pfns = NULL;
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    UINT observed = 0;
    LARGE_INTEGER before, after, frequency;
    UINT64 ticks = 0;
    UINT i, pass;
    DWORD old_protection;

    EXPECT((expected = malloc(bytes)));
    memset(expected, 0x7d, bytes);
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &up, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&seed));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    CHECK(ID3D12Resource_Map(seed, 0, NULL, (void **)&mapped));
    memcpy(mapped, expected, bytes);
    ID3D12Resource_Unmap(seed, 0, NULL);
    if (physical)
    {
        struct gameos_read_epoch epoch;
        struct gameos_watch_range query;
        UINT retry;

        EXPECT(call && (pfns = malloc(frames * sizeof(*pfns))));
        EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &frames, pfns) && frames == bytes / 65536 + 1);
        pool = VirtualAlloc(NULL, bytes, MEM_RESERVE, PAGE_READWRITE);
        writer = VirtualAlloc(NULL, bytes + 65536, MEM_RESERVE, PAGE_READWRITE);
        EXPECT(pool && writer && MapUserPhysicalPages(pool, frames - 1, pfns)
                && MapUserPhysicalPages(writer, frames, pfns));
        memset(writer, 0, bytes);
        memset(writer + bytes, 0x5c, 65536);
        query = (struct gameos_watch_range){(UINT_PTR)pool, 65536};
        for (retry = 0; retry < 128; ++retry)
        {
            if (!call(GAMEOS_PEEK_PHYSICAL_MIRRORS, &query, sizeof(query), &epoch, sizeof(epoch))) break;
            Sleep(1);
        }
        EXPECT(retry < 128 && !epoch.sequence);
    }
    if (rearm)
    {
        /* Start with an uncommitted reservation ending in a missing
         * allocation. Complete the reservation before the first submit.
         * Commit both parts only after the GPU seed. */
        pool = VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_TOP_DOWN, PAGE_READWRITE);
        EXPECT(pool && VirtualFree(pool, 0, MEM_RELEASE));
        for (i = 0; i < count; ++i)
        {
            data[i] = pool + i * span;
            EXPECT(VirtualAlloc(data[i], span - 65536, MEM_RESERVE | MEM_WRITE_WATCH,
                    PAGE_READWRITE) == data[i]);
        }
    }
    desc.Width = span;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for (i = 0; i < count; ++i)
    {
        if (physical) data[i] = pool + i * span;
        else if (!rearm) EXPECT((data[i] = VirtualAlloc(NULL, span, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)data[i], &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&placed[i]));
        if (!physical) EXPECT(!!placed[i]->uav_watch_active == chunks);
        if (rearm)
        {
            BYTE *tail = data[i] + span - 65536;

            EXPECT(VirtualAlloc(tail, 65536, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE) == tail);
        }
        barrier.Transition.pResource = placed[i]->host_res;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, placed[i]->host_res, 0, seed, i * span, span);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
        ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
    }
    CHECK(METHOD(list, 9, close_fn)(list));
    if (submit(queue, list, fence, done, 1)) return 2;
    CHECK(ID3D12CommandAllocator_Reset(allocator->host_alloc));
    CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    for (i = 0; i < count; ++i)
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, i * span, placed[i]->host_res, 0, span);
    CHECK(METHOD(list, 9, close_fn)(list));

    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&actual));
    if (rearm)
        for (i = 0; i < count; ++i)
        {
            BYTE *tail = data[i] + span - 65536;

            EXPECT(!placed[i]->uav_watch_active);
            EXPECT(VirtualAlloc(data[i], span - 65536, MEM_COMMIT, PAGE_READWRITE) == data[i]);
            EXPECT(VirtualAlloc(tail, 65536, MEM_COMMIT, PAGE_READWRITE) == tail);
            if (split)
            {
                EXPECT(VirtualProtect(tail - PAGE, PAGE, PAGE_READWRITE | PAGE_GUARD, &old_protection));
                EXPECT(VirtualProtect(tail + PAGE, PAGE, PAGE_NOACCESS, &old_protection));
            }
        }
    if (holes)
        for (i = 0; i < count; ++i)
            EXPECT(VirtualProtect(data[i] + span / 2, PAGE, PAGE_NOACCESS, &old_protection));
    if (wide)
    {
        /* Leave more than sixteen readable extents in one resource. The
         * gaps and all unchanged lines must retain the GPU seed. */
        for (i = 1; i < 48; i += 2)
            EXPECT(VirtualProtect(data[1] + span - i * PAGE, PAGE, PAGE_NOACCESS, &old_protection));
        EXPECT(VirtualProtect(data[2] + span - PAGE, PAGE, PAGE_READWRITE | PAGE_GUARD, &old_protection));
    }
    EXPECT(QueryPerformanceFrequency(&frequency));
    if (getenv("XS_WATCH_TRAFFIC"))
    {
        device->in_3d_world = 2;
        device->dbg_present_count = 50;
    }
    for (pass = 1; pass <= PASSES + 2; ++pass)
    {
        if (physical)
        {
            UINT off = 4 * 1024 * 1024 + PAGE;

            /* Keep one 4 KiB page hidden inside a 64 KiB tile while
             * the other mapping changes it. Catch up only on restore. */
            if (pass == 7)
            {
                EXPECT(VirtualProtect(data[4] + off, PAGE, PAGE_NOACCESS, &old_protection));
                memset(writer + 4 * span + off, 0x9a, RUN);
            }
            if (pass == 14)
            {
                EXPECT(VirtualProtect(data[4] + off, PAGE, PAGE_READWRITE, &old_protection));
                memset(expected + 4 * span + off, 0x9a, RUN);
            }
            if (pass == 17)
            {
                /* A failed publication can change the shadow alone. */
                EnterCriticalSection(&device->upload_lock);
                xs_uav_invalidate_shadow(placed[2], off, RUN);
                placed[2]->uav_buf_shadow[off] ^= 0xff;
                LeaveCriticalSection(&device->upload_lock);
                memcpy(expected + 2 * span + off, data[2] + off, RUN);
            }
        }
        if (physical && pass % 4)
        {
            /* The writer is a different mapping, and the notice below
             * will cover only the first word of each placed buffer. */
            UINT offset = (pass * 3 % count) * span + 65536 * 11 + 12;

            *(UINT32 *)(writer + offset) = 0x81000000 | pass;
            memcpy(expected + offset - 12, writer + offset - 12, RUN);
            if (pass == 13)
            {
                offset = span * 3 + 9 * 65536;
                EXPECT(MapUserPhysicalPages(pool + offset, 1, pfns + frames - 1));
                memset(expected + offset, 0x5c, 65536);
            }
        }
        if (wide && pass <= PASSES)
        {
            /* After Close, cross both layout and upload chunk boundaries.
             * A single changed byte publishes its complete cache line. */
            UINT size = 4 * 1024 * 1024 + RUN;
            UINT offset = 2 * 1024 * 1024 - RUN;

            memset(data[0], pass, size);
            memset(expected, pass, size);
            data[1][offset + 7] = pass;
            memcpy(expected + span + offset, data[1] + offset, RUN);
            for (i = 2; i <= 48; i += 2)
            {
                offset = span - i * PAGE;
                memset(data[1] + offset, pass, RUN);
                memset(expected + span + offset, pass, RUN);
            }
        }
        if (pass == PASSES + 1)
        {
            UINT offset = span / 2 + (holes ? 10 : 1) * PAGE;

            if (holes)
                for (i = 1; i < 10; i += 2)
                    EXPECT(VirtualProtect(data[0] + span / 2 + i * PAGE, PAGE, PAGE_NOACCESS, &old_protection));
            EXPECT(VirtualProtect(data[0] + span / 2, PAGE, PAGE_NOACCESS, &old_protection));
            memset(data[0] + offset, pass, RUN);
            memset(expected + offset, pass, RUN);
        }
        if (pass == PASSES + 2)
        {
            if (holes)
                for (i = 1; i < 10; i += 2)
                    EXPECT(VirtualProtect(data[0] + span / 2 + i * PAGE, PAGE, PAGE_READWRITE, &old_protection));
            EXPECT(VirtualProtect(data[0] + span / 2, PAGE, PAGE_READWRITE, &old_protection));
            memset(data[0] + span / 2, pass, RUN);
            memset(expected + span / 2, pass, RUN);
        }
        if (chunks && (pass == 2 || pass == 12))
        {
            /* Dirty several pages per allocation, then return to sparse
             * updates. Include the last, single-interval chunk. */
            for (i = 0; i < count; ++i)
            {
                UINT j;

                for (j = 0; j < span; j += PAGE)
                {
                    memset(data[i] + j, i % 200 + pass, RUN);
                    memset(expected + i * span + j, i % 200 + pass, RUN);
                }
            }
        }
        for (i = pass % 3; i < count; i += 3)
        {
            UINT offset = ((i * 17 + pass * 13) % (span / PAGE)) * PAGE + PAGE - RUN;

            if (wide && offset >= span - 48 * PAGE) offset -= 48 * PAGE;
            if (split && offset >= span - 65536 - PAGE) offset -= 65536 + PAGE;
            if (holes && offset / PAGE == span / (2 * PAGE)) offset += PAGE;
            memset(data[i] + offset, pass, RUN);
            memset(expected + i * span + offset, pass, RUN);
        }
        if (holes)
        {
            UINT offset = 64 * 1024 - RUN;

            memset(data[0] + offset, pass, 2 * RUN);
            memset(expected + offset, pass, 2 * RUN);
        }
        if (physical)
        {
            struct gameos_watch_range queries[8];
            struct gameos_read_epoch epochs[8];
            UINT j, retry;

            /* Rearm after the write. A saved pointer alone cannot prove
             * equality once its physical generation changes. */
            for (i = 0; i < bytes / 65536; i += ARRAYSIZE(queries))
            {
                for (j = 0; j < ARRAYSIZE(queries); ++j)
                    queries[j] = (struct gameos_watch_range){(UINT_PTR)pool + (i + j) * 65536, 65536};
                for (retry = 0; retry < 128; ++retry)
                {
                    if (!call(GAMEOS_QUERY_PHYSICAL_MIRRORS, queries, sizeof(queries), epochs, sizeof(epochs))) break;
                    Sleep(1);
                }
                EXPECT(retry < 128);
            }
            for (i = 0; i < count; ++i)
            {
                UINT64 notice[] = {(UINT_PTR)data[i], sizeof(UINT32), 0};
                EXPECT(placed[i]->uav_watch_active);
                EXPECT(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
            }
            CHECK(METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL));
        }
        if (split)
        {
            /* The notification names one word. Both pieces can be written
             * independently before the ordinary write watch is reset. */
            for (i = 0; i < count; ++i)
            {
                UINT64 notice[] = {(UINT_PTR)data[i], sizeof(UINT32), 0};
                UINT offset = span - 65536;

                if (pass == 7) EXPECT(VirtualProtect(data[i] + offset + PAGE, PAGE, PAGE_READWRITE, &old_protection));
                if (pass == 15) EXPECT(VirtualProtect(data[i] + offset + PAGE, PAGE, PAGE_NOACCESS, &old_protection));
                if (pass >= 7 && pass < 15) offset += PAGE;
                memset(data[i] + offset, pass, RUN);
                memset(expected + i * span + offset, pass, RUN);
                if (pass > 1) EXPECT(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
            }
            if (pass > 1) CHECK(METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL));
        }
        if (dense && pass == 1)
        {
            /* Exceed one worker's snapshot. Leave GPU-written gaps at the
             * end of every four pages, across slices and reservations. */
            const UINT block = 4 * PAGE, changed = block - 28 * RUN;
            UINT j;

            for (i = 0; i < count; ++i)
            {
                EXPECT(placed[i]->uav_shadow_pristine);
                for (j = 0; j < span; j += block)
                {
                    memset(data[i] + j, i + 1, changed);
                    memset(expected + i * span + j, i + 1, changed);
                }
            }

            /* A shadow merge before first upload invalidates the zero
             * comparison. Only this cache line in the gap must become zero. */
            EnterCriticalSection(&device->upload_lock);
            xs_uav_invalidate_shadow(placed[0], changed, RUN);
            placed[0]->uav_buf_shadow[changed] = 1;
            LeaveCriticalSection(&device->upload_lock);
            memset(expected + changed, 0, RUN);
        }
        if (rearm && (pass == 1 || split))
            for (i = 0; i < count; ++i)
            {
                memset(data[i] + span - RUN, 0xc6, RUN);
                memset(expected + (i + 1) * span - RUN, 0xc6, RUN);
                EXPECT(!ResetWriteWatch(data[i], span - 65536));
                EXPECT(!ResetWriteWatch(data[i] + span - 65536, 65536));
            }
        QueryPerformanceCounter(&before);
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        QueryPerformanceCounter(&after);
        if (pass > WARMUP && pass <= PASSES) ticks += after.QuadPart - before.QuadPart;
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        EXPECT(!memcmp(actual, expected, bytes));
        if (rearm || chunks)
            for (i = 0; i < count; ++i) EXPECT(placed[i]->uav_watch_active);
        if (dense)
            for (i = 0; i < count; ++i) EXPECT(!placed[i]->uav_shadow_pristine);
        if (split)
            for (i = 0; i < count; ++i)
            {
                MEMORY_BASIC_INFORMATION info;
                EXPECT(VirtualQuery(data[i] + span - 65536 - PAGE, &info, sizeof(info)) == sizeof(info));
                EXPECT(info.Protect & PAGE_GUARD);
            }
        if (physical)
        {
            UINT j;

            for (i = 0; i < count; ++i)
                if (placed[i]->uav_tiles)
                    for (j = 0; j < span / 65536; ++j)
                        if (placed[i]->uav_tiles[j].confirmed) ++observed;
        }
    }
    if (wide)
    {
        MEMORY_BASIC_INFORMATION info;

        EXPECT(VirtualQuery(data[2] + span - PAGE, &info, sizeof(info)) == sizeof(info));
        EXPECT(info.Protect & PAGE_GUARD);
    }
    printf("%u %s buffers matched fenced readback, %.3f ms/submit\n",
            count, chunks ? "watched" : physical ? "physical" : rearm ? "rearmed" : "fallback",
            1000.0 * ticks / frequency.QuadPart / (PASSES - WARMUP));
    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    ID3D12Resource_Release(seed);
    for (i = 0; i < count; ++i)
    {
        IUnknown_Release((IUnknown *)placed[i]);
        if (rearm) EXPECT(VirtualFree(data[i] + span - 65536, 0, MEM_RELEASE));
        if (!physical) EXPECT(VirtualFree(data[i], 0, MEM_RELEASE));
    }
    if (physical)
    {
        EXPECT(observed);
        printf("%u protected subranges confirmed at submission fences.\n", observed);
        EXPECT(VirtualFree(pool, 0, MEM_RELEASE));
        EXPECT(VirtualFree(writer, 0, MEM_RELEASE));
        EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &frames, pfns));
        free(pfns);
    }
    free(expected);
    return 0;
}

static int remap_parity(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        ID3D12Fence *fence, HANDLE done, const char *mode)
{
    enum { FRAME = 65536, BOUNDARY = 16 * 1024 * 1024, OTHER = 2048, REPEATS = 1024 };
    const bool fallback = !strcmp(mode, "--remap-fallback");
    const bool wide = !strcmp(mode, "--remap-wide");
    const UINT32 other_count = wide || !strcmp(mode, "--remap-timing") ? OTHER : 0;
    const bool timing = !wide && (other_count || !strcmp(mode, "--remap-small"));
    /* Cross a 16 MiB boundary, skip two pages and remap one more. */
    const UINT pages = wide ? 160 : 1;
    struct page_range { UINT kind, first, count; } ranges[] = {{1, 1, pages}, {3, 0, 2}, {1, 1, 1}};
    struct page_batch { UINT64 va; UINT count; const struct page_range *ranges; } batch = {0, ARRAYSIZE(ranges), ranges};
    const SIZE_T offsets[] = {0, (pages - 1) * FRAME + 16, pages * FRAME, (pages + 2) * FRAME, 0};
    const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = PAGE, .Height = 1,
            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_RESOURCE_DESC tex = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 4, .Height = 4,
            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC view = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM,
            .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, .Texture2D.MipLevels = 1,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    struct xs_resource *res[ARRAYSIZE(offsets)], *raw, *raw_skipped;
    struct xs_desc_heap *heap;
    ID3D12Resource *result;
    IUnknown *unrelated[OTHER];
    ULONG_PTR pfn_count = 2, pfns[2];
    BYTE *reservation, *pool, *dst;
    UINT32 i, *actual;
    LARGE_INTEGER before, after, frequency;

    EXPECT((reservation = VirtualAlloc(NULL, 2 * BOUNDARY, MEM_RESERVE, PAGE_READWRITE)));
    EXPECT((pool = VirtualAlloc(NULL, 2 * FRAME, MEM_RESERVE, PAGE_READWRITE)));
    EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &pfn_count, pfns) && pfn_count == 2);
    EXPECT(MapUserPhysicalPages(pool, 2, pfns));
    memset(pool, 0x11, FRAME);
    memset(pool + FRAME, 0x22, FRAME);
    dst = (BYTE *)(((UINT_PTR)reservation + FRAME + BOUNDARY - 1) & ~(UINT_PTR)(BOUNDARY - 1)) - FRAME;
    batch.va = (UINT_PTR)dst;
    for (i = 0; i < pages + 3; ++i) EXPECT(MapUserPhysicalPages(dst + i * FRAME, 1, pfns));

    for (i = 0; i < other_count; ++i)
        CHECK(METHOD(device, 27, committed_fn)(device, &up, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&unrelated[i]));
    for (i = 0; i < ARRAYSIZE(res); ++i)
    {
        if (i == ARRAYSIZE(res) - 1) desc.Width = (wide ? 12u : 9u) << 20; /* Uses 16 MiB buckets. */
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(dst + offsets[i]), &desc,
                D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&res[i]));
        res[i]->cpu_dirty = false;
    }
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    view.ResourceLocation = batch.va;
    METHOD(device, 70, raw_srv_fn)(device, &tex, &view, handle(heap, 0));
    EXPECT((raw = heap->entries[0].res) && raw->is_raw_placed);
    raw->cpu_dirty = false;
    view.ResourceLocation = batch.va + pages * FRAME;
    METHOD(device, 70, raw_srv_fn)(device, &tex, &view, handle(heap, 1));
    EXPECT((raw_skipped = heap->entries[1].res) && raw_skipped->is_raw_placed);
    raw_skipped->cpu_dirty = false;
    if (wide) EXPECT(device->va_count >= OTHER && !device->va_range_incomplete && device->va_index.small_heads);
    if (fallback) device->va_range_incomplete = device->raw_range_incomplete = true;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&before);
    for (i = 0; i < (timing ? REPEATS : 1); ++i)
    {
        ranges[0].first = ranges[2].first = !(i & 1);
        CHECK(METHOD(queue, 31, remap_fn)(queue, 1, &batch, (UINT_PTR)pool, 2, 0));
    }
    QueryPerformanceCounter(&after);
    EXPECT(res[0]->cpu_dirty && res[1]->cpu_dirty && res[3]->cpu_dirty && res[4]->cpu_dirty && raw->cpu_dirty);
    if (!timing)
    {
        const struct page_batch tail = {batch.va + offsets[3], 1, &ranges[2]};

        EXPECT(!res[2]->cpu_dirty && !raw_skipped->cpu_dirty);
        res[4]->cpu_dirty = false;
        CHECK(METHOD(queue, 31, remap_fn)(queue, 1, &tail, (UINT_PTR)pool, 2, 0));
        EXPECT(res[4]->cpu_dirty); /* The wide buffer also spans the tail's bucket. */
    }
    IUnknown_Release((IUnknown *)res[4]);

    desc.Width = 4 * sizeof(*actual);
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&actual));
    for (i = 0; i < 4; ++i)
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, i * sizeof(*actual), res[i]->host_res, 0,
                sizeof(*actual));
    CHECK(METHOD(list, 9, close_fn)(list));
    if (submit(queue, list, fence, done, 1)) return 2;
    for (i = 0; i < 4; ++i) EXPECT(actual[i] == (timing || i == 2 ? 0x11111111 : 0x22222222));
    if (timing)
        printf("%u unrelated resources, %.3f us/remap across %u batches\n", other_count,
                1000000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart / REPEATS, REPEATS);
    else
    {
        MEMORY_BASIC_INFORMATION memory;

        res[0]->cpu_dirty = false;
        res[1]->cpu_dirty = false;
        raw->cpu_dirty = false;
        CHECK(METHOD(queue, 30, clear_mapping_fn)(queue, batch.va, 1, 0));
        EXPECT(res[0]->cpu_dirty && res[1]->cpu_dirty == !wide && raw->cpu_dirty);
        EXPECT(VirtualQuery(dst, &memory, sizeof(memory)) && memory.State == MEM_RESERVE);
    }
    puts("Remap aliases and skipped pages matched fenced readback");
    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    IUnknown_Release((IUnknown *)heap);
    for (i = 0; i < 4; ++i) IUnknown_Release((IUnknown *)res[i]);
    for (i = 0; i < other_count; ++i) IUnknown_Release(unrelated[i]);
    EXPECT(VirtualFree(reservation, 0, MEM_RELEASE));
    EXPECT(VirtualFree(pool, 0, MEM_RELEASE));
    EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &pfn_count, pfns));
    return 0;
}

static int placed_zero_parity(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue,
        struct xs_cmd_list *list, ID3D12Fence *fence, HANDLE done)
{
    enum { COUNT = 87, STRIDE = 2 * PAGE };
    static const unsigned int widths[] = {8, 1040, PAGE};
    const D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES readback = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = STRIDE,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_resource *resources[COUNT];
    ID3D12GraphicsCommandList *seed;
    ID3D12CommandAllocator *allocator;
    ID3D12Resource *poison, *result;
    ID3D12CommandList *seed_list;
    ID3D12Fence *seed_fence;
    LARGE_INTEGER before, after, frequency;
    BYTE *data, *actual, *mapped;
    unsigned int compact = 0, i, j;

    EXPECT((data = VirtualAlloc(NULL, COUNT * STRIDE,
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
    EXPECT(QueryPerformanceFrequency(&frequency));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &upload, 0, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&poison));
    CHECK(ID3D12Resource_Map(poison, 0, NULL, (void **)&mapped));
    memset(mapped, 0xa5, STRIDE);
    ID3D12Resource_Unmap(poison, 0, NULL);
    desc.Width = COUNT * STRIDE;
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &readback, 0, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    CHECK(ID3D12Device2_CreateCommandAllocator(device->host_dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
            GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&allocator));
    CHECK(ID3D12Device2_CreateFence(device->host_dev, 0, D3D12_FENCE_FLAG_NONE,
            GUID_EXPORT(IID_ID3D12Fence), (void **)&seed_fence));
    CHECK(ID3D12Device2_CreateCommandList(device->host_dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&seed));
    for (i = 0; i < COUNT; ++i)
    {
        desc.Width = i + 1 == COUNT ? PAGE + 3 : widths[i % ARRAYSIZE(widths)];
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(data + i * STRIDE), &desc,
                D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&resources[i]));
        compact += resources[i]->host_is_pooled
                && resources[i]->host_pool_size < D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        /* Seed the actual backing on the host queue without draining the XS zero list. */
        ID3D12GraphicsCommandList_CopyBufferRegion(seed, resources[i]->host_res, 0, poison, 0, desc.Width);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, i * STRIDE,
                resources[i]->host_res, 0, desc.Width);
    }
    CHECK(ID3D12GraphicsCommandList_Close(seed));
    seed_list = (ID3D12CommandList *)seed;
    ID3D12CommandQueue_ExecuteCommandLists(queue->host_queue, 1, &seed_list);
    CHECK(ID3D12CommandQueue_Signal(queue->host_queue, seed_fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(seed_fence, 1, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);

    CHECK(METHOD(list, 9, close_fn)(list));
    for (i = 0; i < COUNT; i += 2)
    {
        unsigned int width = resources[i]->desc.Width;

        data[i * STRIDE + 1] = i + 1;
        data[i * STRIDE + width - 1] = 0x7d;
    }
    QueryPerformanceCounter(&before);
    if (submit(queue, list, fence, done, 1)) return 2;
    QueryPerformanceCounter(&after);
    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&actual));
    for (i = 0; i < COUNT; ++i)
        for (j = 0; j < resources[i]->desc.Width; ++j)
            EXPECT(actual[i * STRIDE + j] == data[i * STRIDE + j]);
    printf("%u placed buffers (%u compact) matched every byte after zero and late writes in %.3f ms through fence\n",
            COUNT, compact, 1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);
    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    ID3D12Resource_Release(poison);
    ID3D12GraphicsCommandList_Release(seed);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12Fence_Release(seed_fence);
    for (i = 0; i < COUNT; ++i) IUnknown_Release((IUnknown *)resources[i]);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    return 0;
}

struct placed_snapshot_probe
{
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list;
    ID3D12Fence *fence;
    HANDLE done;
    UINT64 first;
    unsigned int min_passes;
    LONG stop;
};

static DWORD WINAPI submit_placed_snapshot_probe(void *argument)
{
    const struct placed_snapshot_probe *probe = argument;
    unsigned int i;

    /* A fixed number of short scans can finish before the observer gets
     * scheduled. Keep submitting until observation or its deadline. */
    for (i = 0; i < probe->min_passes || !ReadAcquire(&probe->stop); ++i)
        if (submit(probe->queue, probe->list, probe->fence, probe->done, probe->first + i)) return 1;
    return 0;
}

static int placed_snapshot_retirement(struct xs_device *device, struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        ID3D12Fence *fence, HANDLE done, UINT64 first, struct xs_resource **victims, UINT count, bool check_cache)
{
    struct placed_snapshot_probe probe = {queue, list, fence, done, first, check_cache ? 0 : 32, 0};
    ULONGLONG deadline = GetTickCount64() + 5000;
    HANDLE thread;
    DWORD status;
    bool verified = false;

    EXPECT((thread = CreateThread(NULL, 0, submit_placed_snapshot_probe, &probe, 0, NULL)));
    while (GetTickCount64() < deadline && WaitForSingleObject(thread, 0) == WAIT_TIMEOUT)
    {
        if (TryEnterCriticalSection(&device->lock))
        {
            if (device->placed_watch_snapshot_active)
            {
                UINT i;

                verified = true;
                for (i = 0; i < count; ++i)
                {
                    struct xs_resource *retiring = victims[i];
                    UINT64 generation = device->placed_watch_generation;
                    ULONG refs = IUnknown_Release((IUnknown *)retiring);

                    victims[i] = NULL;
                    verified &= !refs && device->placed_watch_retired == retiring && retiring->uav_buf_shadow
                            && retiring->host_res && !retiring->placed_watch_registered
                            && device->placed_watch_generation == generation + 1;
                }
                InterlockedExchange(&probe.stop, 1);
            }
            LeaveCriticalSection(&device->lock);
            if (!victims[0]) break;
        }
        SwitchToThread();
    }
    InterlockedExchange(&probe.stop, 1);
    EXPECT(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
    EXPECT(GetExitCodeThread(thread, &status));
    CloseHandle(thread);
    EXPECT(!status);
    EXPECT(verified);
    EXPECT(!device->placed_watch_retired && !device->placed_watch_snapshot_active);
    puts("Last releases unregistered the buffers while the snapshot still held their backing through scan completion.");
    return 0;
}

static int placed_timing(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        struct xs_cmd_alloc *allocator, ID3D12Fence *fence, HANDLE done, const char *mode)
{
    enum { BUFFERS = 2048, MEASURED = 64, FIRST = 8, SAMPLES = 8, BURST_OFFSET = 128 * 1024 * 1024 };
    enum { WRAP_BUFFERS = 64 * GAMEOS_WATCH_GROUP_SIZE + 16 };
    const bool idle = !strcmp(mode, "--placed-idle");
    const bool retire_cache = !strcmp(mode, "--placed-snapshot-retire-cache");
    const bool retire_overflow = !strcmp(mode, "--placed-snapshot-retire-overflow");
    const bool retire_snapshot = retire_cache || retire_overflow || !strcmp(mode, "--placed-snapshot-retire");
    const bool protection_churn = !strcmp(mode, "--placed-churn");
    const bool resource_churn = !strcmp(mode, "--placed-resource-churn");
    const bool overlapping = !strcmp(mode, "--placed-overlapping");
    const bool interleaved_gap = !strcmp(mode, "--placed-interleaved-gap-churn");
    const bool interleaved_residency = !strcmp(mode, "--placed-interleaved-residency-churn");
    const bool interleaved_membership = !strcmp(mode, "--placed-interleaved-membership-churn");
    const bool changing_count = !strcmp(mode, "--placed-changing-count");
    const bool storage_wrap = !strcmp(mode, "--placed-storage-wrap");
    const bool storage_partial = !strcmp(mode, "--placed-storage-partial");
    const bool storage_residency = storage_wrap || storage_partial || !strcmp(mode, "--placed-storage-residency");
    const bool storage_overflow = !strcmp(mode, "--placed-storage-overflow");
    const bool storage = storage_residency || storage_overflow || !strcmp(mode, "--placed-storage");
    const bool churn = !strcmp(mode, "--placed-publish-churn");
    const bool layout_overlap = !strcmp(mode, "--placed-layout-burst-overlap");
    const bool layout_burst = layout_overlap || !strcmp(mode, "--placed-layout-burst");
    const bool interleaved = storage_residency || interleaved_gap || interleaved_residency
            || interleaved_membership || changing_count
            || !strcmp(mode, "--placed-interleaved");
    const bool gap_churn = interleaved_gap || !strcmp(mode, "--placed-gap-churn");
    const bool residency_churn = layout_overlap || interleaved_residency || !strcmp(mode, "--placed-residency-churn");
    const bool covered_churn = residency_churn || !strcmp(mode, "--placed-covered-churn");
    const bool fragmented = gap_churn || !strcmp(mode, "--placed-fragmented");
    const bool separated_dense = !strcmp(mode, "--placed-separated-dense");
    const bool separated = separated_dense || !strcmp(mode, "--placed-separated");
    const bool small_shadows = !strcmp(mode, "--placed-small-shadows");
    const bool compute = !strcmp(mode, "--placed-publish-compute");
    const bool burst = !strcmp(mode, "--placed-publish-burst");
    const bool dense = !strcmp(mode, "--placed-publish-dense");
    const unsigned int copy_width = dense ? PAGE : sizeof(UINT32);
    const bool publish = dense || compute || burst || small_shadows || churn || !strcmp(mode, "--placed-publish")
            || !strcmp(mode, "--placed-publish-copy");
    const unsigned int count = retire_overflow ? 544 : retire_cache ? 513 : retire_snapshot ? 512
            : storage_wrap ? WRAP_BUFFERS : small_shadows || churn ? BUFFERS
            : burst ? 35 : publish ? 144 : BUFFERS;
    const UINT32 stride = separated ? 512 * 1024 : fragmented || storage ? 2 * PAGE : PAGE;
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = PAGE,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    const D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES readback = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC copy_desc = desc;
    D3D12_RESOURCE_DESC placed_desc = desc;
    struct xs_resource *resources[WRAP_BUFFERS], *cover = NULL;
    struct xs_desc_heap *heap = NULL;
    ID3D12Resource *result;
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    struct gameos_watch_plan *probe;
    struct gameos_watch_slice slice;
    LARGE_INTEGER before, after, frequency;
    unsigned int i, unchanged = 0;
    bool probe_supported = true;
    UINT64 ticks = 0, membership_ticks = 0;
    UINT32 first_value = 0;
    UINT32 sampled_values[SAMPLES] = {0};
    BYTE *data, *gap_watch = NULL;
    UINT32 *actual;

    EXPECT(QueryPerformanceFrequency(&frequency));
    if (separated)
    {
        EXPECT((data = VirtualAlloc(NULL, (SIZE_T)count * stride, MEM_RESERVE, PAGE_NOACCESS)));
        EXPECT(VirtualFree(data, 0, MEM_RELEASE));
        for (i = 0; i < count; ++i)
        {
            BYTE *address = data + (SIZE_T)i * stride;

            EXPECT(VirtualAlloc(address, PAGE, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE) == address);
        }
        EXPECT((gap_watch = VirtualAlloc(data + 5 * stride + stride / 2, PAGE,
                MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
    }
    else if (layout_burst)
    {
        EXPECT((data = VirtualAlloc(NULL, BURST_OFFSET + PAGE, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE)));
        EXPECT(VirtualAlloc(data, count * stride, MEM_COMMIT, PAGE_READWRITE) == data);
        EXPECT(VirtualAlloc(data + BURST_OFFSET, PAGE, MEM_COMMIT, PAGE_READWRITE) == data + BURST_OFFSET);
    }
    else
        EXPECT((data = VirtualAlloc(NULL, count * stride + PAGE, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
    if (overlapping)
    {
        copy_desc.Width = BUFFERS * PAGE;
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)data, &copy_desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&cover));
    }
    EXPECT(call && (probe = calloc(1, sizeof(*probe) + sizeof(probe->ranges[0]))));
    probe->ranges[0] = (struct gameos_watch_sliced_range){(UINT_PTR)data, count * stride};
    QueryPerformanceCounter(&before);
    for (i = 0; i < count; ++i)
    {
        static const UINT32 widths[] = {8, 1040, 1040, PAGE, PAGE};
        const unsigned int index = interleaved ? (i % 16) * (count / 16) + i / 16 : i;

        if (small_shadows) placed_desc.Width = widths[i % ARRAYSIZE(widths)];
        if (storage) placed_desc.Width = stride;
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(data + index * stride), &placed_desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&resources[index]));
    }
    QueryPerformanceCounter(&after);
    if (small_shadows)
    {
        const struct xs_mem_pool *pool = &device->mem_pools[1];
        unsigned int compact = 0, separate = 0, spills = 0, local_blocks = 0, system_blocks = 0;
        UINT64 bytes = 0;

        for (i = 0; i < count; ++i)
        {
            MEMORY_BASIC_INFORMATION mbi;
            const struct xs_resource *res = resources[i];

            EXPECT(res->uav_buf_shadow && VirtualQuery(res->uav_buf_shadow, &mbi, sizeof(mbi)));
            separate += res->uav_buf_shadow == mbi.AllocationBase;
            compact += res->host_is_pooled && res->host_pool_size < D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            spills += res->host_in_sysmem;
            if (res->host_is_pooled) bytes += res->host_pool_size;
        }
        for (i = 0; i < pool->block_count; ++i)
        {
            if (!pool->blocks[i].heap) continue;
            if (pool->blocks[i].sysmem) ++system_blocks;
            else ++local_blocks;
        }
        printf("%u small placed buffers created in %.3f ms, %u separate shadow reservations\n", count,
                1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart, separate);
        printf("%u compact buffers, %llu pooled bytes, %u local and %u system blocks, %u committed spills\n",
                compact, (unsigned long long)bytes, local_blocks, system_blocks, spills);
    }
    if (dense)
    {
        const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                count * PAGE_SLOTS, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};

        CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
        EXPECT(heap->shadow_watch_active);
        METHOD(list, 32, set_heaps_fn)(list, 1, &heap);
    }
    copy_desc.Width = (publish ? count : separated ? SAMPLES : storage_residency ? 3 + SAMPLES : storage ? 3 : 2)
            * copy_width;
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &readback, 0, &copy_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&actual));
    if (publish)
        for (i = 0; i < count; ++i)
        {
            if (compute)
            {
                const D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                        .Transition = {resources[i]->host_res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE}};

                ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
            }
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, i * copy_width,
                    resources[i]->host_res, small_shadows ? resources[i]->desc.Width - sizeof(*actual) : 0,
                    copy_width);
        }
    else if (separated)
        for (i = 0; i < SAMPLES; ++i)
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, i * sizeof(*actual),
                    resources[(i + 1) * count / SAMPLES - 1]->host_res, 0, sizeof(*actual));
    else
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, 0,
                resources[count - 1]->host_res, 0, sizeof(*actual));
    if (cover) ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, sizeof(*actual), cover->host_res,
            (count - 1) * PAGE, sizeof(*actual));
    if (storage) ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, 2 * sizeof(*actual),
            resources[count - 1]->host_res, PAGE, sizeof(*actual));
    if (storage_residency)
        for (i = 0; i < SAMPLES; ++i)
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, (3 + i) * sizeof(*actual),
                    resources[(i + 1) * count / (SAMPLES + 1)]->host_res, PAGE, sizeof(*actual));
    if (covered_churn || storage) ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, sizeof(*actual),
            resources[0]->host_res, 0, sizeof(*actual));
    CHECK(METHOD(list, 9, close_fn)(list));

    for (i = 0; i < FIRST + MEASURED; ++i)
    {
        IUnknown *aliases[32];
        unsigned int alias_count = churn ? 1 + (i * 13) % ARRAYSIZE(aliases) : 0;
        IUnknown *unrelated = NULL;
        unsigned int j;
        DWORD previous;
        UINT64 classified = probe->classified_generation;

        if (protection_churn)
            EXPECT(VirtualProtect(data + count * stride, PAGE, i % 2 ? PAGE_READWRITE : PAGE_NOACCESS, &previous));
        if (gap_churn)
            for (j = 0; j < 8; ++j)
                EXPECT(VirtualProtect(data + ((interleaved_gap ? BUFFERS : 0) + 2 * j + 1) * PAGE, PAGE,
                        i % 2 ? PAGE_READWRITE : PAGE_NOACCESS, &previous));
        if (covered_churn)
        {
            EXPECT(VirtualProtect(data, PAGE, i % 2 ? PAGE_READWRITE : residency_churn ? PAGE_NOACCESS : PAGE_READONLY,
                    &previous));
            if (i % 2) *(UINT32 *)data = first_value = 0x5ca10000 | i;
        }
        /* Wrap the layout journal after the optional covered mutation. */
        if (layout_burst)
            for (j = 0; j < 320; ++j)
                EXPECT(VirtualProtect(data + BURST_OFFSET, PAGE, j % 2 ? PAGE_READWRITE : PAGE_NOACCESS, &previous));
        if (resource_churn)
            CHECK(METHOD(device, 27, committed_fn)(device, &upload, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&unrelated));
        /* Append a changing, unsorted tail of overlapping ranges. Reuse
         * indices at different addresses while the recorded list stays live. */
        for (j = 0; j < alias_count; ++j)
        {
            unsigned int index = (i * 127 + j * 509) % count;

            CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(data + index * stride), &desc,
                    D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&aliases[j]));
        }
        if (interleaved_membership || (changing_count && (i & 1)) || (storage_residency && (i & 4)))
        {
            /* Alternate an appended buffer with a view that sorts into a
             * complete group. Only the latter should disturb earlier groups. */
            UINT index = changing_count && (i & 2) ? count / 2 - 1 : count;

            if (changing_count) QueryPerformanceCounter(&before);
            CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(data + index * stride), &desc,
                    D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&unrelated));
            if (changing_count)
            {
                QueryPerformanceCounter(&after);
                if (i >= FIRST) membership_ticks += after.QuadPart - before.QuadPart;
            }
        }
        if (dense)
        {
            /* Change every word and rotate the page named by each descriptor
             * after Close. Both snapshots must be ready for the same submit. */
            for (j = 0; j < count * PAGE / sizeof(UINT32); ++j)
                ((UINT32 *)data)[j] = ((j + 1) * 0x9e3779b9u) ^ ((i + 1) * 0x7f4a7c15u);
            for (j = 0; j < count; ++j)
                write_view(heap, j * PAGE_SLOTS, (UINT_PTR)(data + ((j + i) % count) * stride), j & 1);
        }
        else if (publish)
            for (j = 0; j < count; ++j)
                *(UINT32 *)(data + j * stride + (small_shadows ? resources[j]->desc.Width - sizeof(*actual) : 0))
                        = (j + 1) << 16 | (i + 1);
        else if (separated)
        {
            if (separated_dense)
                for (j = 0; j < count; ++j) *(UINT32 *)(data + (SIZE_T)j * stride) = i + 1;
            for (j = 0; j < SAMPLES; ++j)
                if (!i || separated_dense || ((i + j) & 1))
                {
                    sampled_values[j] = i + 1;
                    if (!separated_dense)
                        *(UINT32 *)(data + ((j + 1) * count / SAMPLES - 1) * (SIZE_T)stride) = i + 1;
                }
            gap_watch[0] = i + 1;
        }
        else if (storage)
        {
            /* Simulate writes through another mapping once the plan is
             * warm. An event covering one or many buffers only touches
             * the first word of the last buffer. Its second page needs
             * refreshing too. Keep the ordinary write at the other end. */
            BYTE *last = data + (count - 1) * stride;
            UINT32 extra = i % 3 == 0 ? 128 : i % 3 == 1 ? 16 : 0;
            UINT64 notice[] = {(UINT_PTR)last - extra * stride, extra * stride + sizeof(UINT32), 0};
            ULONG_PTR dirty_count = 1;
            void *dirty;
            DWORD gran;

            /* Change several disjoint groups during a storage notification.
             * Hidden buffers must retain their bytes. Reopening must capture
             * the new contents even with no remaining dirty bit. */
            if (storage_residency)
            {
                for (j = 0; j < SAMPLES; ++j)
                {
                    BYTE *view = data + ((j + 1) * count / (SAMPLES + 1)) * stride;
                    BOOL visible = i < FIRST || (i & 1);

                    /* Leave a prefix visible in alternating views. The returning
                     * page must be read even when the dirty bit is already gone. */
                    UINT32 prefix = storage_partial && (j & 1) ? PAGE : 0;

                    if (i >= FIRST)
                        EXPECT(VirtualProtect(view + prefix, stride - prefix,
                                visible ? PAGE_READWRITE : PAGE_NOACCESS, &previous));
                    if (!visible) continue;
                    *(UINT32 *)(view + PAGE) = sampled_values[j] = ((j + 1) << 16) | i;
                    if (i >= FIRST) EXPECT(!ResetWriteWatch(view, stride));
                }
            }
            *(UINT32 *)data = first_value = 0x4de10000 | i;
            *(UINT32 *)last = i;
            *(UINT32 *)(last + PAGE) = ~i;
            if (i >= FIRST)
            {
                EXPECT(device->watch_plan && resources[count - 1]->uav_watch_active);
                EXPECT(!ResetWriteWatch(last, stride));
                if (storage_overflow && i < FIRST + 4)
                {
                    /* Leave a byte gap between notices to defeat adjacent
                     * range coalescing. Keep the final buffer out of the
                     * retained prefix, on either side of both limits. */
                    static const UINT32 sizes[] = {4095, 4096, GAMEOS_TEX_EVENT_CAPACITY - 1, GAMEOS_TEX_EVENT_CAPACITY};
                    UINT32 k;

                    for (k = 0; k < sizes[i - FIRST]; ++k)
                    {
                        UINT64 filler[] = {(UINT_PTR)data + 2 * k, 1, 0};

                        EXPECT(!call(GAMEOS_NOTIFY_STORAGE_WRITE, filler, sizeof(filler), NULL, 0));
                    }
                }
                EXPECT(!call(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
                /* A partial final group can share a mask bit with the first
                 * group. Exercise both notifications and ordinary writes. */
                if (storage_wrap && (i & 1))
                {
                    UINT64 first[] = {(UINT_PTR)data, sizeof(UINT32), 0};

                    EXPECT(!ResetWriteWatch(data, stride));
                    EXPECT(!call(GAMEOS_NOTIFY_STORAGE_WRITE, first, sizeof(first), NULL, 0));
                }
                CHECK(METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL));
                EXPECT(!GetWriteWatch(0, last, stride, &dirty, &dirty_count, &gran) && !dirty_count);
            }
        }
        else if (!idle)
            data[(count - 1) * stride] = i;
        QueryPerformanceCounter(&before);
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        QueryPerformanceCounter(&after);
        if (i >= FIRST) ticks += after.QuadPart - before.QuadPart;
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, i + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, i + 1, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        if (dense)
        {
            EXPECT(!memcmp(actual, data, (SIZE_T)count * PAGE));
            for (j = 0; j < count; ++j)
                EXPECT(heap->entries[j * PAGE_SLOTS].staged_host_va == resources[(j + i) % count]->host_va);
        }
        else if (publish)
            for (j = 0; j < count; ++j) EXPECT(actual[j] == ((j + 1) << 16 | (i + 1)));
        else if (separated)
        {
            ULONG_PTR dirty_count = 1;
            void *dirty;
            DWORD gran;

            for (j = 0; j < SAMPLES; ++j) EXPECT(actual[j] == sampled_values[j]);
            EXPECT(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, gap_watch, PAGE, &dirty, &dirty_count, &gran)
                    && dirty_count == 1 && dirty == gap_watch);
        }
        else
            EXPECT(actual[0] == (idle ? 0 : i) && (!cover || actual[1] == i));
        if (storage) EXPECT(actual[2] == ~i);
        if (storage_residency)
            for (j = 0; j < SAMPLES; ++j) EXPECT(actual[3 + j] == sampled_values[j]);
        if (covered_churn || storage) EXPECT(actual[1] == first_value);
        for (j = 0; j < alias_count; ++j) IUnknown_Release(aliases[j]);
        if (unrelated)
        {
            if (changing_count) QueryPerformanceCounter(&before);
            IUnknown_Release(unrelated);
            if (changing_count)
            {
                QueryPerformanceCounter(&after);
                if (i >= FIRST) membership_ticks += after.QuadPart - before.QuadPart;
            }
        }
        if (probe_supported)
        {
            LONG status = call(GAMEOS_QUERY_WATCH_PLAN, probe, sizeof(*probe) + sizeof(probe->ranges[0]),
                    &slice, sizeof(slice));

            EXPECT(!status || status == STATUS_NOT_SUPPORTED || status == STATUS_NOT_IMPLEMENTED);
            probe_supported = !status;
            if (probe_supported && i >= FIRST && probe->classified_generation == classified) ++unchanged;
        }
    }
    printf("%u %splaced buffers, %.3f ms/submit%s", count + overlapping, interleaved ? "interleaved " : "",
            1000.0 * ticks / frequency.QuadPart / MEASURED,
            resource_churn ? " with resource churn" : interleaved_membership ? " with membership churn"
            : changing_count ? " with changing membership count"
            : storage ? " with storage notifications and ordinary watched writes"
            : layout_overlap ? " with overlapping layout churn and journal wrap"
            : layout_burst ? " with disjoint layout churn and journal wrap"
            : protection_churn ? " with protection churn"
            : overlapping ? " with overlapping buffers" : gap_churn ? " with gap protection churn"
            : residency_churn ? " with changing residency" : covered_churn ? " with covered protection churn"
            : separated_dense ? " in separate reservations with dense writes" : separated ? " in separate reservations"
            : fragmented ? " on separated pages"
            : publish ? " with every buffer updated and read back" : idle ? " with no CPU writes" : "");
    if (probe_supported) printf(", %u of %u envelope probes unchanged\n", unchanged, MEASURED);
    else puts(", envelope probe unavailable");
    if (changing_count) printf("%.3f ms/submit including buffer creation and release\n",
            1000.0 * (ticks + membership_ticks) / frequency.QuadPart / MEASURED);
    if (interleaved_residency)
    {
        UINT32 *last = (UINT32 *)(data + (count - 1) * stride);
        IUnknown *tail[GAMEOS_WATCH_GROUP_SIZE + 1];
        UINT32 last_value = FIRST + MEASURED - 1;
        DWORD previous;

        /* Repeat the same protection transitions with a complete and a
         * partial watch group added together, then removed on reopening. */
        for (i = 0; i < 2; ++i)
        {
            unsigned int j, aliases = i ? ARRAY_SIZE(tail) : 0;

            for (j = 0; j < aliases; ++j)
                CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(data + (j + 1) * stride), &desc,
                        D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&tail[j]));
            EXPECT(VirtualProtect(data, PAGE, PAGE_NOACCESS, &previous));
            EXPECT(VirtualProtect(last, PAGE, PAGE_NOACCESS, &previous));
            if (submit(queue, list, fence, done, FIRST + MEASURED + 2 * i + 1)) return 2;
            EXPECT(actual[0] == last_value && actual[1] == first_value);

            for (j = aliases; j; --j) IUnknown_Release(tail[j - 1]);
            EXPECT(VirtualProtect(data, PAGE, PAGE_READWRITE, &previous));
            EXPECT(VirtualProtect(last, PAGE, PAGE_READWRITE, &previous));
            *(UINT32 *)data = first_value = 0x28bea71c + i;
            *last = last_value = 0x612ed503 + i;
            if (submit(queue, list, fence, done, FIRST + MEASURED + 2 * i + 2)) return 2;
            EXPECT(actual[0] == last_value && actual[1] == first_value);
        }
        puts("Fenced readback matched two distant watch groups with and without membership changes.");
    }
    if (interleaved_membership)
    {
        UINT32 *source = (UINT32 *)(data + count * stride);

        for (i = 0; i < 3; ++i)
        {
            UINT32 value = 0xca5e0000 | i;
            struct xs_resource *replacement;
            ULONG_PTR dirty_count = 1;
            void *dirty;
            DWORD gran;

            CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)source, &desc, D3D12_RESOURCE_STATE_COMMON,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&replacement));
            CHECK(ID3D12CommandAllocator_Reset(allocator->host_alloc));
            CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, 0,
                    replacement->host_res, 0, sizeof(*actual));
            CHECK(METHOD(list, 9, close_fn)(list));
            *source = value;
            /* The replacement needs its initial upload even when this
             * guest write is no longer reported by the write watch. */
            EXPECT(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, source, PAGE, &dirty, &dirty_count, &gran));
            if (submit(queue, list, fence, done, FIRST + MEASURED + i + 1)) return 2;
            EXPECT(actual[0] == value);
            IUnknown_Release((IUnknown *)replacement);
        }
        puts("Same-address replacements uploaded late bytes after their write-watch bits were cleared.");
    }
    if (gap_churn)
    {
        UINT32 *last = (UINT32 *)(data + (count - 1) * stride);
        DWORD previous;

        for (i = 0; i < 2; ++i)
        {
            EXPECT(VirtualProtect(last, PAGE, i ? PAGE_READWRITE : PAGE_NOACCESS, &previous));
            if (i) *last = 0x71bc955e;
            METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
            CHECK(METHOD(queue, 16, signal_fn)(queue, fence, FIRST + MEASURED + i + 1));
            CHECK(ID3D12Fence_SetEventOnCompletion(fence, FIRST + MEASURED + i + 1, done));
            EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
            EXPECT(actual[0] == (i ? 0x71bc955e : FIRST + MEASURED - 1));
        }
        puts("covered page retained its GPU contents while protected and published fresh bytes after reopening");
    }
    if (retire_snapshot)
    {
        const UINT32 replacement = 0x5ca11e77;
        const UINT retired_count = retire_overflow ? ARRAY_SIZE(device->placed_watch_changes) + 1 : 1;

        if (placed_snapshot_retirement(device, queue, list, fence, done,
                FIRST + MEASURED + 3, resources, retired_count, retire_cache || retire_overflow)) return 2;
        EXPECT(actual[0] == FIRST + MEASURED - 1);
        if (retire_cache)
        {
            EXPECT(device->wbuf_count == count - retired_count && device->wbuf_generation == device->placed_watch_generation);
            for (i = retired_count; i < count; ++i)
                EXPECT(resources[i]->wbuf_idx < device->wbuf_count
                        && device->wbuf_cache[resources[i]->wbuf_idx] == resources[i]);
            puts("The borrowed scan updated the cached membership before returning.");
        }
        if (retire_overflow)
        {
            EXPECT(device->wbuf_generation != device->placed_watch_generation);
            puts("An overfull change log expired the cached membership.");
        }
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)data, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&resources[0]));
        CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, 0, resources[0]->host_res, 0, sizeof(*actual));
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, sizeof(*actual),
                resources[count - 1]->host_res, 0, sizeof(*actual));
        CHECK(METHOD(list, 9, close_fn)(list));
        *(UINT32 *)data = replacement;
        *(UINT32 *)(data + (count - 1) * stride) = replacement + 1;
        if (submit(queue, list, fence, done, ID3D12Fence_GetCompletedValue(fence) + 1)) return 2;
        EXPECT(actual[0] == replacement && actual[1] == replacement + 1);
        puts("The next scan published the write to the replacement at the same guest address.");
    }
    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    if (heap) IUnknown_Release((IUnknown *)heap);
    if (cover) IUnknown_Release((IUnknown *)cover);
    for (i = 0; i < count; ++i)
        if (resources[i]) IUnknown_Release((IUnknown *)resources[i]);
    if (separated)
    {
        for (i = 0; i < count; ++i) EXPECT(VirtualFree(data + (SIZE_T)i * stride, 0, MEM_RELEASE));
        EXPECT(VirtualFree(gap_watch, 0, MEM_RELEASE));
    }
    else EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    free(probe);
    return 0;
}

static int grouped_watch_parity(void)
{
    enum { RANGES = GAMEOS_WATCH_GROUP_SIZE + 1 };
    struct
    {
        UINT64 generation, classified, first, end;
        struct gameos_watch_sliced_range ranges[RANGES];
    } query = {0};
    struct
    {
        struct gameos_watch_slice slices[3 * RANGES];
        struct gameos_watch_group groups[2];
    } result = {0};
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    UINT64 classified;
    DWORD previous;
    BYTE *data;
    unsigned int i;

    EXPECT(call && (data = VirtualAlloc(NULL, (RANGES + 1) * PAGE,
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
    for (i = 0; i < RANGES; ++i)
        query.ranges[i] = (struct gameos_watch_sliced_range){(UINT_PTR)(data + i * PAGE), PAGE};
    EXPECT(call(GAMEOS_QUERY_GROUPED_WATCH_PLAN, &query, sizeof(query), &result, sizeof(result) - 1)
            == STATUS_INVALID_PARAMETER);
    EXPECT(!call(GAMEOS_QUERY_GROUPED_WATCH_PLAN, &query, sizeof(query), &result, sizeof(result)));
    EXPECT(query.ranges[0].count == 1 && query.ranges[RANGES - 1].count == 1);
    EXPECT(result.groups[0].slice_count == RANGES - 1 && result.groups[1].slice_count == 1);
    EXPECT(result.groups[0].changed && result.groups[1].changed);
    result.groups[0].changed = result.groups[1].changed = 0;
    classified = query.classified;
    EXPECT(VirtualProtect(data, PAGE, PAGE_READONLY, &previous));
    EXPECT(!call(GAMEOS_QUERY_GROUPED_WATCH_PLAN, &query, sizeof(query), &result, sizeof(result)));
    EXPECT(query.generation != classified && query.classified == classified);
    EXPECT(!result.groups[0].changed && !result.groups[1].changed);
    EXPECT(VirtualProtect(data, PAGE, PAGE_NOACCESS, &previous));
    EXPECT(!call(GAMEOS_QUERY_GROUPED_WATCH_PLAN, &query, sizeof(query), &result, sizeof(result)));
    EXPECT(query.ranges[0].count == 0 && result.groups[0].slice_count == RANGES - 2);
    EXPECT(query.classified != classified && query.ranges[RANGES - 1].count == 1);
    EXPECT(result.slices[query.ranges[RANGES - 1].first].start == (UINT_PTR)(data + (RANGES - 1) * PAGE));
    EXPECT(result.groups[0].changed && !result.groups[1].changed);
    result.groups[0].changed = 0;
    query.ranges[RANGES - 1].address += PAGE;
    result.groups[1].validated_generation = query.generation = 0;
    EXPECT(!call(GAMEOS_QUERY_GROUPED_WATCH_PLAN, &query, sizeof(query), &result, sizeof(result)));
    EXPECT(query.ranges[0].count == 0 && query.ranges[RANGES - 1].count == 1);
    EXPECT(result.slices[query.ranges[RANGES - 1].first].start == (UINT_PTR)(data + RANGES * PAGE));
    EXPECT(!result.groups[0].changed && result.groups[1].changed);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    puts("grouped watch layout follows protection and range changes across group boundaries");
    return 0;
}

static int watch_index_parity(void)
{
    enum { RANGES = 2, SPANS = 2 };
    struct
    {
        struct gameos_indexed_watch_plan index;
        UINT64 generation, classified, first, end;
        struct gameos_watch_sliced_range ranges[RANGES];
        struct gameos_watch_span spans[SPANS];
    } query = {0};
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    struct gameos_watch_slice slices[RANGES];
    DWORD previous;
    UINT64 generation;
    unsigned int i;
    BYTE *data;

    EXPECT(call && (data = VirtualAlloc(NULL, 12 * PAGE, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
    query.index = (struct gameos_indexed_watch_plan){RANGES, SPANS, (BYTE *)query.spans - (BYTE *)&query};
    query.ranges[0] = (struct gameos_watch_sliced_range){(UINT_PTR)data + 32, 16};
    query.ranges[1] = (struct gameos_watch_sliced_range){(UINT_PTR)data + 11 * PAGE, PAGE};
    query.spans[0] = (struct gameos_watch_span){(UINT_PTR)data, (UINT_PTR)data + PAGE};
    query.spans[1] = (struct gameos_watch_span){(UINT_PTR)data + 11 * PAGE, (UINT_PTR)data + 12 * PAGE};
    EXPECT(!call(GAMEOS_QUERY_INDEXED_WATCH_PLAN, &query, sizeof(query), slices, sizeof(slices)));
    EXPECT(query.ranges[0].count == 1 && query.ranges[1].count == 1 && query.classified);
    EXPECT(call(GAMEOS_QUERY_INDEXED_WATCH_PLAN, &query, sizeof(query) - 1, slices, sizeof(slices)) != 0);
    generation = query.classified;
    for (i = 1; i < 11; ++i) EXPECT(VirtualProtect(data + i * PAGE, PAGE, PAGE_NOACCESS, &previous));
    EXPECT(!call(GAMEOS_QUERY_INDEXED_WATCH_PLAN, &query, sizeof(query), slices, sizeof(slices)));
    EXPECT(query.classified == generation && query.generation > generation);
    EXPECT(VirtualProtect(data, PAGE, PAGE_NOACCESS, &previous));
    EXPECT(!call(GAMEOS_QUERY_INDEXED_WATCH_PLAN, &query, sizeof(query), slices, sizeof(slices)));
    EXPECT(query.ranges[0].count == 0 && query.ranges[1].count == 1 && query.classified > generation);
    generation = query.classified;
    EXPECT(VirtualProtect(data, PAGE, PAGE_READWRITE, &previous));
    EXPECT(!call(GAMEOS_QUERY_INDEXED_WATCH_PLAN, &query, sizeof(query), slices, sizeof(slices)));
    EXPECT(query.ranges[0].count == 1 && query.ranges[1].count == 1 && query.classified > generation);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    puts("indexed watch plan retained exact coverage through ten gap changes and rejected covered changes");
    return 0;
}

static int overlap_parity(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        void *allocator, ID3D12Fence *fence, HANDLE done)
{
    struct
    {
        D3D12_DESCRIPTOR_HEAP_DESC desc;
        UINT64 address, size;
    } placed_heap = {{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, PAGE_SLOTS, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0}, 0, PAGE};
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = PAGE,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_resource *resources[3];
    struct xs_desc_heap *heap, *extra_heap = NULL;
    struct xs_cmd_list *replacement_list = NULL;
    ID3D12Resource *result;
    ID3D12GraphicsCommandList6 *host = list->host_cl;
    const UINT32 replacement_value = 0x5ca11e77;
    UINT32 *values;
    DWORD previous;
    BYTE *data;
    unsigned int pass;

    EXPECT((data = VirtualAlloc(NULL, 4 * PAGE, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
    EXPECT(VirtualProtect(data + 2 * PAGE, PAGE, PAGE_NOACCESS, &previous));
    placed_heap.address = (UINT_PTR)data;
    CHECK(METHOD(device, 14, heap_fn)(device, &placed_heap.desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    EXPECT(heap->shadow_watch_active && heap->shadow_cpu == data);
    for (pass = 0; pass < ARRAYSIZE(resources); ++pass)
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(data + pass * PAGE), &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&resources[pass]));
    desc.Width = 6 * sizeof(*values);
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&values));
    ID3D12GraphicsCommandList6_CopyBufferRegion(host, result, 0, resources[0]->host_res, 0, 16);
    ID3D12GraphicsCommandList6_CopyBufferRegion(host, result, 16, resources[2]->host_res, 0, 4);
    CHECK(METHOD(list, 9, close_fn)(list));

    for (pass = 1; pass <= 6; ++pass)
    {
        if (pass == 3)
        {
            placed_heap.address = (UINT_PTR)(data + 3 * PAGE);
            CHECK(METHOD(device, 14, heap_fn)(device, &placed_heap.desc,
                    GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&extra_heap));
            EXPECT(extra_heap->shadow_watch_active && extra_heap->shadow_cpu == data + 3 * PAGE);
        }
        if (pass == 5)
        {
            IUnknown_Release((IUnknown *)extra_heap);
            extra_heap = NULL;
        }
        if (pass == 6)
        {
            /* The saved watch layout has the same guest address and width,
             * but a different resource must receive the upload. */
            D3D12_RESOURCE_DESC replacement_desc = resources[1]->desc;

            EXPECT(!IUnknown_Release((IUnknown *)resources[1]));
            CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(data + PAGE), &replacement_desc,
                    D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&resources[1]));
            CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
                    GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&replacement_list));
            list = replacement_list;
            host = list->host_cl;
            ID3D12GraphicsCommandList6_CopyBufferRegion(host, result, 0, resources[0]->host_res, 0, 16);
            ID3D12GraphicsCommandList6_CopyBufferRegion(host, result, 16, resources[2]->host_res, 0, 4);
            ID3D12GraphicsCommandList6_CopyBufferRegion(host, result, 20, resources[1]->host_res, 0, 4);
            CHECK(METHOD(list, 9, close_fn)(list));
            memcpy(data + PAGE, &replacement_value, sizeof(replacement_value));
        }
        if (extra_heap) write_view(extra_heap, 0, resources[1]->xbox_va + 32 * pass, false);
        if (pass >= 4) write_view(heap, 0, resources[1]->xbox_va + 16 * pass, false);
        if (pass == 5) EXPECT(VirtualProtect(data + 2 * PAGE, PAGE, PAGE_READWRITE, &previous));
        if (pass >= 5) *(UINT32 *)(data + 2 * PAGE) = 0xa5a50000 + pass;
        if (submit(queue, list, fence, done, pass)) return 2;
        if (extra_heap) EXPECT(extra_heap->entries[0].staged_host_va == resources[1]->host_va + 32 * pass);
        if (pass >= 4)
        {
            /* The same dirty page feeds both the heap and the buffer. */
            EXPECT(heap->entries[0].staged_host_va == resources[1]->host_va + 16 * pass);
            EXPECT(!memcmp(values, data, 16));
        }
        EXPECT(values[4] == (pass >= 5 ? 0xa5a50000 + pass : 0));
        if (pass == 6) EXPECT(values[5] == replacement_value);
    }
    puts("overlapping heap, newly readable page and replaced buffer all followed the submitted writes");
    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    IUnknown_Release((IUnknown *)replacement_list);
    IUnknown_Release((IUnknown *)heap);
    for (pass = 0; pass < ARRAYSIZE(resources); ++pass) IUnknown_Release((IUnknown *)resources[pass]);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    return 0;
}

static int metadata_parity(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue,
        struct xs_cmd_list *list, struct xs_desc_heap *heap, ID3D12Fence *fence, HANDLE done, UINT64 va)
{
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
            .Width = heap->stride_elems * sizeof(UINT32), .Height = 1, .DepthOrArraySize = 1,
            .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    const D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
            | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER barrier = {0};
    ID3D12Resource *result;
    UINT32 *values;
    unsigned int pass, page, i;

    enum { WRITERS = 12 };
    struct api_writer writers[WRITERS];
    HANDLE threads[WRITERS], start;
    EXPECT(heap->stride_vram && heap->stride_buf);
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&values));
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = heap->stride_buf;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = state;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, 0, heap->stride_buf, 0, desc.Width);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = state;
    ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
    CHECK(METHOD(list, 9, close_fn)(list));

    EXPECT((start = CreateEventW(NULL, TRUE, FALSE, NULL)));
    /* Identity slots span two bitmap words. Rewrite a single watched page
     * between parallel scans, checking untouched pages after every fence. */
    for (pass = 1; pass <= 6; ++pass)
    {
        for (page = 0; page < PAGES; ++page)
        {
            if (!(pass % 2) && page != PAGES / 2) continue;
            for (i = 0; i < ACTIVE; ++i)
            {
                UINT32 slot = page * (XS_DESC_RING_BASE / PAGES) + i;
                UINT32 stride = 4 * (1 + (pass + i) % 4);
                UINT32 view[] = {(UINT32)va, ((va >> 32) & 0xffffu) | (stride << 16),
                        1 + page + pass, 0x11014fac};

                memcpy((void *)handle(heap, slot).ptr, view, sizeof(view));
            }
        }
        /* More publishers than dirty maps. Adjacent pairs write different
         * slots on the same metadata page, others write different pages. */
        EXPECT(ResetEvent(start));
        for (i = 0; i < WRITERS; ++i)
        {
            writers[i] = (struct api_writer){device, heap, start, va,
                    XS_DESC_RING_BASE + i * API_SLOTS, 1, pass, false, 256 * (pass + i)};
            EXPECT((threads[i] = CreateThread(NULL, 0, write_inline_cbvs, &writers[i], 0, NULL)));
        }
        EXPECT(SetEvent(start));
        EXPECT(WaitForMultipleObjects(WRITERS, threads, TRUE, 5000) == WAIT_OBJECT_0);
        for (i = 0; i < WRITERS; ++i)
        {
            DWORD status;

            EXPECT(GetExitCodeThread(threads[i], &status) && !status);
            CloseHandle(threads[i]);
        }
        if (submit(queue, list, fence, done, pass)) return 2;
        for (i = 0; i < WRITERS * API_SLOTS; ++i)
        {
            UINT32 slot = XS_DESC_RING_BASE + i;
            UINT32 host = heap->entries[slot].staged_host_idx;

            EXPECT(host >= XS_DESC_RING_BASE && host < (XS_DESC_NULL_PAGE << XS_DESC_PAGE_SHIFT));
            EXPECT((values[host] & 0x3fff) == 16);
            EXPECT(values[XS_DESC_RECORDS_BASE + host] == writers[i / API_SLOTS].cbv_size / 16);
        }
        for (page = 0; page < PAGES; ++page)
        {
            UINT32 version = pass - (!(pass % 2) && page != PAGES / 2);

            for (i = 0; i < ACTIVE; ++i)
            {
                UINT32 slot = page * (XS_DESC_RING_BASE / PAGES) + i;

                EXPECT((values[slot] & 0x3fff) == 4 * (1 + (version + i) % 4));
                EXPECT(values[XS_DESC_RECORDS_BASE + slot] == 1 + page + version);
            }
        }
    }
    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    CloseHandle(start);
    puts("GPU stride and record-count tables matched dense, single-page and concurrent API updates");
    return 0;
}

/* A raw inline view needs a zero high half. Change just one high bit
 * per submission so an incorrect record mask cannot be hidden by
 * synchronising another valid view in the same page. */
static int watch_mask_parity(struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        struct xs_desc_heap *heap, ID3D12Fence *fence, HANDLE done, UINT64 va)
{
    unsigned int pass, slot;

    for (slot = 0; slot < PAGE_SLOTS; ++slot)
    {
        UINT64 address = va + 256 * slot;
        UINT32 words[8] = {(UINT32)address, address >> 32, 256, 1};

        words[4 + slot / 32] = 1u << (slot % 32);
        memcpy((void *)handle(heap, slot).ptr, words, sizeof(words));
    }
    if (submit(queue, list, fence, done, 1)) return 2;
    for (slot = 0; slot < PAGE_SLOTS; ++slot)
        EXPECT(heap->entries[slot].kind == XS_DESC_EMPTY);

    for (pass = 0; pass < PAGE_SLOTS; ++pass)
    {
        UINT32 *words;

        slot = (pass * 37 + 63) % PAGE_SLOTS;
        words = (UINT32 *)handle(heap, slot).ptr;
        words[4 + slot / 32] = 0;
        if (submit(queue, list, fence, done, pass + 2)) return 2;
        EXPECT(heap->entries[slot].kind == XS_DESC_CBV);
        EXPECT(heap->entries[slot].gpu_va == va + 256 * slot);
    }

    /* Check every low half at once, with the upper words unchanged. */
    for (slot = 0; slot < PAGE_SLOTS; ++slot)
    {
        UINT32 *words = (UINT32 *)handle(heap, slot).ptr;
        UINT64 address = va + 256 * (PAGE_SLOTS + slot);

        words[0] = (UINT32)address;
        words[1] = address >> 32;
    }
    if (submit(queue, list, fence, done, PAGE_SLOTS + 2)) return 2;
    for (slot = 0; slot < PAGE_SLOTS; ++slot)
    {
        EXPECT(heap->entries[slot].kind == XS_DESC_CBV);
        EXPECT(heap->entries[slot].gpu_va == va + 256 * (PAGE_SLOTS + slot));
    }
    puts("all descriptor mask bits followed single high-half changes and dense low-half replacements");
    return 0;
}

int main(int argc, char **argv)
{
    const bool api_identity = argc >= 2 && !strcmp(argv[1], "--api-writes-identity");
    const bool watch_masks = argc == 2 && !strcmp(argv[1], "--watch-masks");
    const bool api_paged = api_identity || (argc >= 2 && !strcmp(argv[1], "--api-writes-paged"));
    const bool api_writes = api_paged || (argc >= 2 && !strcmp(argv[1], "--api-writes"));
    const bool api_distinct = api_writes && argc >= 3 && !strcmp(argv[2], "--distinct");
    const bool api_copy = api_writes && ((argc == 3 && !strcmp(argv[2], "--copy-records"))
            || (argc == 4 && api_distinct && !strcmp(argv[3], "--copy-records")));
    const bool bound = argc == 3 && !strcmp(argv[2], "--bound");
    const bool paged_rewrite = argc >= 2 && !strcmp(argv[1], "--paged-rewrite");
    const bool intervals = argc == 2 && !strcmp(argv[1], "--queue-intervals");
    const bool staged_share = intervals || (argc == 2 && !strcmp(argv[1], "--paged-staged-share"));
    const bool staged_wrap = argc == 2 && !strcmp(argv[1], "--paged-staged-wrap");
    const bool staged_distinct = staged_wrap || (argc >= 2 && !strcmp(argv[1], "--paged-staged-distinct"));
    const bool revoke_payload = staged_distinct && argc == 5 && !strcmp(argv[2], "--revoke-payload");
    const bool write_payload = revoke_payload || (staged_distinct && argc >= 3 && !strcmp(argv[2], "--write-payload"));
    const bool sized = staged_distinct && argc == 5 && (write_payload || !strcmp(argv[2], "--keep-payload"));
    const unsigned int staged_width = sized ? strtoul(argv[3], NULL, 0) : 16;
    const unsigned int staged_stride = (staged_width + 15) & ~15u;
    const bool va_gap_burst = argc == 2 && !strcmp(argv[1], "--paged-va-gap-burst");
    const bool va_gap_many = argc == 2 && !strcmp(argv[1], "--paged-va-gap-many");
    const bool va_gap_stable = argc == 2 && !strcmp(argv[1], "--paged-va-gap-stable");
    const bool va_gap = va_gap_burst || va_gap_many || va_gap_stable || (argc == 2 && !strcmp(argv[1], "--paged-va-gap"));
    const bool va_burst = va_gap_burst || (argc == 2 && !strcmp(argv[1], "--paged-va-burst"));
    const bool va_partial_burst = argc == 2 && !strcmp(argv[1], "--paged-va-partial-burst");
    const bool va_partial = va_partial_burst || (argc == 2 && !strcmp(argv[1], "--paged-va-partial"));
    const bool va_dense_local = argc == 2 && !strcmp(argv[1], "--paged-va-dense-local");
    const bool va_dense = va_dense_local || (argc == 2 && !strcmp(argv[1], "--paged-va-dense"));
    const bool va_churn = va_dense || va_gap || va_burst || (argc == 2 && !strcmp(argv[1], "--paged-va-churn"));
    const UINT32 region_size = 1u << XS_VA_REGION_SHIFT;
    const UINT32 churn_offset = va_gap || va_burst || va_partial_burst || (va_dense && !va_dense_local) ? region_size : WIDTH;
    const bool staged_rewrite = staged_distinct || (argc == 2 && !strcmp(argv[1], "--paged-staged-rewrite"));
    const bool staged = staged_share || staged_rewrite || (argc == 2 && !strcmp(argv[1], "--paged-staged"));
    const bool scattered = argc == 2 && !strcmp(argv[1], "--paged-scattered");
    const bool history_stream = argc == 2 && !strcmp(argv[1], "--paged-history-stream");
    const bool at_history_limit = history_stream || (argc == 2 && !strcmp(argv[1], "--paged-history-limit"));
    const bool overflow = at_history_limit || (argc == 2 && !strcmp(argv[1], "--paged-overflow"));
    const bool rewrite = va_dense || paged_rewrite || staged_rewrite
            || ((argc == 2 || bound) && !strcmp(argv[1], "--rewrite"));
    const bool metadata = argc == 2 && !strcmp(argv[1], "--paged-metadata");
    const bool paged = metadata || api_paged || va_churn || va_partial || paged_rewrite || scattered || overflow || staged
            || (argc == 2 && !strcmp(argv[1], "--paged-timing"));
    const bool evict = paged && !rewrite && !va_churn && !va_partial && !scattered && !metadata && !api_paged;
    const bool timing = rewrite || paged || (argc == 2 && !strcmp(argv[1], "--timing"));
    const bool copy_queue = argc == 2 && (!strcmp(argv[1], "--placed-publish-copy") || !strcmp(argv[1], "--upload-scatter-copy"));
    const bool compute_queue = argc == 2 && (!strcmp(argv[1], "--placed-publish-compute") || !strcmp(argv[1], "--upload-scatter-compute"));
    const bool placed_zero = argc == 2 && !strcmp(argv[1], "--placed-zero-init");
    const bool placed = argc == 2 && (!strcmp(argv[1], "--placed-churn")
            || !strcmp(argv[1], "--placed-layout-burst") || !strcmp(argv[1], "--placed-layout-burst-overlap")
            || !strcmp(argv[1], "--placed-resource-churn") || !strcmp(argv[1], "--placed-gap-churn")
            || !strcmp(argv[1], "--placed-covered-churn") || !strcmp(argv[1], "--placed-residency-churn")
            || !strcmp(argv[1], "--placed-interleaved-gap-churn") || !strcmp(argv[1], "--placed-interleaved-residency-churn")
            || !strcmp(argv[1], "--placed-interleaved-membership-churn") || !strcmp(argv[1], "--placed-interleaved")
            || !strcmp(argv[1], "--placed-changing-count")
            || !strcmp(argv[1], "--placed-storage") || !strcmp(argv[1], "--placed-storage-residency")
            || !strcmp(argv[1], "--placed-storage-wrap") || !strcmp(argv[1], "--placed-storage-overflow")
            || !strcmp(argv[1], "--placed-storage-partial")
            || !strcmp(argv[1], "--placed-overlapping") || !strcmp(argv[1], "--placed-fragmented")
            || !strcmp(argv[1], "--placed-small-shadows") || !strcmp(argv[1], "--placed-snapshot-retire")
            || !strcmp(argv[1], "--placed-snapshot-retire-cache") || !strcmp(argv[1], "--placed-snapshot-retire-overflow")
            || !strcmp(argv[1], "--placed-separated") || !strcmp(argv[1], "--placed-separated-dense")
            || !strcmp(argv[1], "--placed-timing") || !strcmp(argv[1], "--placed-idle") || !strcmp(argv[1], "--placed-publish")
            || !strcmp(argv[1], "--placed-publish-dense")
            || !strcmp(argv[1], "--placed-publish-burst") || !strcmp(argv[1], "--placed-publish-copy")
            || !strcmp(argv[1], "--placed-publish-compute") || !strcmp(argv[1], "--placed-publish-churn"));
    const bool overlap = argc == 2 && !strcmp(argv[1], "--overlap");
    const bool remap = argc == 2 && (!strcmp(argv[1], "--remap") || !strcmp(argv[1], "--remap-fallback")
            || !strcmp(argv[1], "--remap-timing") || !strcmp(argv[1], "--remap-small") || !strcmp(argv[1], "--remap-wide"));
    const bool full_scan_batch = argc == 2 && (!strcmp(argv[1], "--upload-fullscan-batch")
            || !strcmp(argv[1], "--upload-watch-chunks")
            || !strcmp(argv[1], "--upload-fullscan-batch-holes")
            || !strcmp(argv[1], "--upload-fullscan-batch-wide")
            || !strcmp(argv[1], "--upload-fullscan-physical") || !strcmp(argv[1], "--upload-fullscan-rearm")
            || !strcmp(argv[1], "--upload-fullscan-split") || !strcmp(argv[1], "--upload-fullscan-dense")
            || !strcmp(argv[1], "--upload-fullscan-batch-tail"));
    const bool upload = argc == 2 && (!strcmp(argv[1], "--upload-fragments") || !strcmp(argv[1], "--upload-contiguous")
            || !strcmp(argv[1], "--upload-fragments-large")
            || !strcmp(argv[1], "--upload-single") || !strcmp(argv[1], "--upload-idle-slot") || !strcmp(argv[1], "--upload-page-tails")
            || !strcmp(argv[1], "--upload-page-tails-dense")
            || !strcmp(argv[1], "--upload-fullscan") || !strcmp(argv[1], "--upload-scatter-windows")
            || !strcmp(argv[1], "--upload-scatter-copy") || !strcmp(argv[1], "--upload-scatter-compute")
            || !strcmp(argv[1], "--upload-scatter-mixed"));
    HMODULE dll;
    HANDLE done;
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = copy_queue ? D3D12_COMMAND_LIST_TYPE_COPY
            : compute_queue ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            evict ? XS_DESC_STATIC_END + ((XS_DESC_POOL_PAGES + 1u) << XS_DESC_PAGE_SHIFT)
                    : paged ? XS_DESC_HEAP_HOST_MAX + 1 : api_writes ? API_THREADS * API_SLOTS + (api_copy ? 2 : 0)
                    : timing ? PAGES * PAGE_SLOTS : 2 * PAGE_SLOTS,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    /* Static pages stay resident and can give raw views persistent backing. */
    const unsigned int first_slot = (evict || staged) ? XS_DESC_STATIC_END
            : paged ? XS_DESC_RING_BASE + 20 * (1u << XS_DESC_PAGE_SHIFT) : 0;
    const unsigned int page_count = sized ? strtoul(argv[4], NULL, 0)
            : at_history_limit ? 2304 : overflow ? 640 : timing ? PAGES : 2;
    const unsigned int end_slot = first_slot + page_count * PAGE_SLOTS;
    const UINT32 distant_count = va_gap_many ? 4 : va_gap || va_partial ? 1 : 0;
    const UINT32 far_offset = va_partial && !va_partial_burst ? WIDTH : 2 * churn_offset;
    const SIZE_T guest_bytes = WIDTH + (staged_distinct ? 2 * staged_stride * (end_slot - first_slot)
            : (1 + distant_count + (va_dense || va_gap || va_burst || va_partial_burst)) * churn_offset)
            + (va_dense || va_partial ? region_size : 0);
    const D3D12_RESOURCE_DESC resource_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = WIDTH,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    const D3D12_SHADER_RESOURCE_VIEW_DESC texture_desc = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM,
            .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Texture2D.MipLevels = 1};
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list;
    struct xs_desc_heap *heap;
    struct xs_resource *first, *second, *replacement = NULL, *distant[4];
    ID3D12Fence *fence;
    void *allocator, *data;
    BYTE token[XS_DESC_INC_CBV_SRV_UAV];
    LARGE_INTEGER before, after, frequency;
    LONGLONG submit_ticks = 0;
    UINT64 va;
    unsigned int pass, slot, page, initial_history;
    int ret = 0;

    if (argc == 2 && !strcmp(argv[1], "--watch-index"))
        return watch_index_parity();
    if (argc == 2 && !strcmp(argv[1], "--watch-groups"))
        return grouped_watch_parity();
    EXPECT(argc <= 2 || api_copy || (argc == 3 && api_distinct) || (bound && rewrite)
            || (argc == 3 && write_payload) || sized);
    EXPECT(staged_width && staged_width <= STAGED_MAX_WIDTH && page_count && (!sized || page_count <= PAGES));
    dll = LoadLibraryA("d3d12_xs.dll");
    done = CreateEventW(NULL, FALSE, FALSE, NULL);
    EXPECT((argc == 1 || watch_masks || api_writes || timing || placed || placed_zero || overlap || remap
            || upload || full_scan_batch) && dll && done);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, queue_desc.Type, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, queue_desc.Type, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    if (placed || placed_zero || overlap || remap || upload || full_scan_batch)
    {
        int status = placed ? placed_timing(dll, device, queue, list, allocator, fence, done, argv[1])
                : placed_zero ? placed_zero_parity(dll, device, queue, list, fence, done)
                : remap ? remap_parity(dll, device, queue, list, fence, done, argv[1])
                : upload ? upload_parity(dll, device, queue, list, allocator, fence, done, argv[1])
                : full_scan_batch ? fullscan_batch_parity(dll, device, queue, list, allocator, fence, done, argv[1])
                : overlap_parity(dll, device, queue, list, allocator, fence, done);

        IUnknown_Release((IUnknown *)fence);
        IUnknown_Release((IUnknown *)list);
        IUnknown_Release((IUnknown *)allocator);
        IUnknown_Release((IUnknown *)queue);
        IUnknown_Release((IUnknown *)device);
        CloseHandle(done);
        return status;
    }
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    EXPECT(heap->shadow_watch_active);
    EXPECT(!paged || heap->ring_pt);
    initial_history = heap->watch_page_count;
    device->in_3d_world = 2;
    EXPECT((data = VirtualAlloc(NULL, guest_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    va = (UINT_PTR)data;
    if (va_gap || va_burst) va = (va + churn_offset) & ~((UINT64)churn_offset - 1);
    if (va_dense || va_partial) va = (va + region_size) & ~((UINT64)region_size - 1);
    CHECK(METHOD(device, 44, placed_fn)(device, va, &resource_desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&first));
    if (metadata)
    {
        ret = metadata_parity(dll, device, queue, list, heap, fence, done, va);
        goto cleanup;
    }
    for (slot = 0; slot < distant_count; ++slot)
        CHECK(METHOD(device, 44, placed_fn)(device, va + far_offset + slot * churn_offset,
                &resource_desc, D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&distant[slot]));
    if (bound)
    {
        EXPECT(QueryPerformanceFrequency(&frequency));
        METHOD(list, 32, set_heaps_fn)(list, 1, &heap);
    }
    CHECK(METHOD(list, 9, close_fn)(list));

    if (watch_masks)
    {
        ret = watch_mask_parity(queue, list, heap, fence, done, va);
        goto cleanup;
    }

    if (staged_share)
    {
        ret = shared_mirrors(device, queue, list, heap, fence, done, first_slot, intervals);
        goto cleanup;
    }

    if (staged_wrap)
    {
        /* First prime three adjacent slots. Then move the second view to
         * the first descriptor and force the next two allocations to wrap
         * into its quarter. All records change on every pass. After the
         * fence, fresh views must be able to reclaim the original page. */
        static const UINT indices[][3] = {{0, 1, 2}, {1, 3, 4}, {5, 6, 7}};
        UINT64 original = 0;
        UINT32 generation = 0;

        for (pass = 0; pass < ARRAY_SIZE(indices); ++pass)
        {
            for (slot = 0; slot < ARRAY_SIZE(indices[pass]); ++slot)
            {
                UINT64 address = va + WIDTH + 256 * indices[pass][slot];

                memset((void *)(UINT_PTR)address, 0x40 + 4 * pass + slot, 256);
                write_view_sized(heap, first_slot + slot, address, false, 256);
            }
            if (pass) device->transient_head = device->transient_size - 256;
            if (submit(queue, list, fence, done, pass + 1)) return 2;
            EXPECT(device->transient_q_gen[0] != generation);
            generation = device->transient_q_gen[0];
            for (slot = 0; slot < ARRAY_SIZE(indices[pass]); ++slot)
            {
                const struct xs_desc_entry *entry = &heap->entries[first_slot + slot];
                UINT64 offset = entry->staged_host_va - device->transient_gpu_va;
                UINT64 address = va + WIDTH + 256 * indices[pass][slot];

                EXPECT(entry->gpu_va == address && entry->staged_host_sz == 256);
                EXPECT(offset < device->transient_size && device->transient_size - offset >= 256);
                EXPECT(!memcmp((const BYTE *)device->transient_ptr + offset, (const void *)(UINT_PTR)address, 256));
                if (!pass && !slot) original = offset;
                if (pass == 2 && !slot) EXPECT(offset == original);
            }
        }
        puts("Watched mirrors survived wrap within a submit and retired after its fence");
        goto cleanup;
    }

    if (api_writes)
    {
        ret = time_inline_cbvs(device, queue, list, heap, first, api_identity ? 0 : first_slot, fence, done, api_distinct, api_copy);
        goto cleanup;
    }

    for (page = 0; page < page_count; ++page)
    {
        unsigned int start = page_slot(first_slot, page, scattered);

        for (slot = start; slot < start + ACTIVE; ++slot)
        {
            UINT32 region = ((slot - start) / 2) % (1 + distant_count);
            UINT64 offset = 0;

            if (va_partial)
            {
                if (slot - start == 2 || slot - start == 3) offset = far_offset;
            }
            else if (region) offset = (region + 1) * churn_offset;

            write_view_sized(heap, slot, staged ? staged_view_va(va, slot - first_slot, 0, staged_distinct, staged_stride)
                    : va + (slot % ACTIVE) * 256 + offset, (!paged || va_churn || va_partial) && slot % 2, staged_width);
            if (va_partial && slot - start == 3)
            {
                /* The legacy CBV stores its VA one word later than the native
                 * CBV at slot 63. Both must follow the distant replacement. */
                UINT64 address = va + (slot % ACTIVE) * 256 + offset;
                UINT32 legacy[] = {XS_DESC_CBV_MAGIC, (UINT32)address, address >> 32, 16};

                memcpy((void *)handle(heap, slot).ptr, legacy, sizeof(legacy));
            }
        }
    }

    if (timing)
    {
        for (pass = 0; pass <= (history_stream ? 0 : PASSES); ++pass)
        {
            unsigned int variant = ((paged && !rewrite) || va_dense ? pass / 2 : pass) % 2;
            bool use_distant = ((pass + 1) / 2) % 2;
            bool revoked = revoke_payload && pass == WARMUP + 2;
            SIZE_T payload_pitch = 2 * staged_stride * PAGE_SLOTS;
            DWORD protections[PAGES], ignored;
            BYTE marker = 0x80 + pass;

            if (staged_rewrite && !staged_distinct) memset((BYTE *)data + WIDTH - 8, marker, 24);
            if (va_partial)
            {
                if (replacement)
                {
                    IUnknown_Release((IUnknown *)replacement);
                    replacement = NULL;
                }
                else if (pass)
                {
                    CHECK(METHOD(device, 44, placed_fn)(device, va + far_offset, &resource_desc,
                            D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&replacement));
                    EXPECT(replacement->host_va != distant[0]->host_va);
                }
            }
            if ((va_churn && !va_gap_stable) || va_partial_burst)
            {
                unsigned int i, mutations = va_burst || va_partial_burst ? XS_VA_HISTORY_SIZE / 2 + 1 : 1;

                for (i = 0; i < mutations; ++i)
                {
                    CHECK(METHOD(device, 44, placed_fn)(device, va + churn_offset, &resource_desc,
                            D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
                    IUnknown_Release((IUnknown *)second);
                }
            }
            /* Alternate changed records with same-byte writes in paged timing mode. */
            for (page = 0; page < page_count; ++page)
            {
                unsigned int i, count = rewrite ? ACTIVE : 1;

                slot = page_slot(first_slot, page, scattered);

                if (write_payload)
                    memset((BYTE *)data + WIDTH + 2 * staged_stride * (slot - first_slot),
                            marker + page, 2 * staged_stride * count);
                for (i = 0; i < count; ++i)
                    write_view_sized(heap, slot + i, staged ? staged_view_va(va, slot + i - first_slot, variant, staged_distinct, staged_stride)
                            : va + ((slot + i) % ACTIVE + variant) * 256, (!paged || va_dense) && i % 2, staged_width);
                /* Switch the records on either side of the change-mask
                 * boundary, then remap their backing without rewriting them. */
                if (va_partial && (pass & 1))
                    for (i = 63; i <= 64; ++i)
                        write_view(heap, slot + i, va + (use_distant ? far_offset : 0)
                                + ((slot + i) % ACTIVE) * 256, i % 2);
            }
            device->dbg_present_count = 50 * pass;
            if (bound) QueryPerformanceCounter(&before);
            /* Each descriptor page starts on a payload page boundary. Only
             * the revoked sources should keep their previous snapshot. */
            if (revoked)
                for (page = 0; page < page_count; page += 2)
                    EXPECT(VirtualProtect((BYTE *)data + WIDTH + page * payload_pitch, PAGE,
                            PAGE_NOACCESS, &protections[page]));
            if (submit(queue, list, fence, done, pass + 1)) return 2;
            if (revoked)
                for (page = 0; page < page_count; page += 2)
                    EXPECT(VirtualProtect((BYTE *)data + WIDTH + page * payload_pitch, PAGE,
                            protections[page], &ignored));
            if (bound)
            {
                QueryPerformanceCounter(&after);
                if (pass > WARMUP) submit_ticks += after.QuadPart - before.QuadPart;
            }
            if (staged)
            {
                for (page = 0; page < (revoke_payload ? page_count : 1); ++page)
                {
                    const unsigned int index = page * PAGE_SLOTS;
                    const struct xs_desc_entry *entry = &heap->entries[first_slot + index];
                    UINT64 offset = entry->staged_host_va - device->transient_gpu_va;

                    EXPECT(entry->gpu_va == staged_view_va(va, index, variant, staged_distinct, staged_stride)
                            && entry->staged_host_sz == staged_width);
                    EXPECT(!entry->native_buffer_va_generation);
                    EXPECT(offset < device->transient_size && staged_width <= device->transient_size - offset);
                    if ((staged_rewrite && !staged_distinct) || write_payload)
                    {
                        BYTE expected[STAGED_MAX_WIDTH];

                        /* Each submit must refresh the shared range even when
                         * it uses the same slot and layout as an older submit. */
                        memset(expected, marker + page - (revoked && !(page & 1) ? 2 : 0), staged_width);
                        EXPECT(!memcmp((const BYTE *)device->transient_ptr + offset, expected, staged_width));
                    }
                }
            }
            else EXPECT(heap->entries[first_slot].staged_host_va == first->host_va + (first_slot % ACTIVE + variant) * 256);
            if (va_dense)
            {
                for (page = 0; page < page_count; ++page)
                {
                    unsigned int start = page_slot(first_slot, page, false), i;

                    for (i = 0; i < ACTIVE; ++i)
                        EXPECT(heap->entries[start + i].staged_host_va == first->host_va + ((start + i) % ACTIVE + variant) * 256);
                }
            }
            if (va_gap)
                EXPECT(heap->entries[first_slot + 2].staged_host_va == distant[0]->host_va + ((first_slot + 2) % ACTIVE) * 256);
            if (va_partial)
                for (page = 0; page < page_count; ++page)
                {
                    unsigned int start = page_slot(first_slot, page, false), i;

                    for (i = 1; i < ACTIVE; ++i)
                    {
                        bool far_view = i == 2 || i == 3 || (use_distant && (i == 63 || i == 64));
                        struct xs_resource *backing = far_view ? (replacement ? replacement : distant[0]) : first;

                        EXPECT(heap->entries[start + i].staged_host_va == backing->host_va + ((start + i) % ACTIVE) * 256);
                    }
                }
            if (paged)
            {
                unsigned int page = first_slot >> XS_DESC_PAGE_SHIFT;
                unsigned int host_page = heap->ring_pt[page];

                EXPECT(host_page >= XS_DESC_RING_PAGE0);
                EXPECT(heap->entries[first_slot + ACTIVE - 1].staged_host_idx
                        == (host_page << XS_DESC_PAGE_SHIFT) + ACTIVE - 1);
                EXPECT(heap->pool_touch[host_page - XS_DESC_RING_PAGE0] == device->dbg_present_count);
            }
            if (scattered || overflow)
            {
                for (page = 0; page < page_count; ++page)
                {
                    unsigned int start = page_slot(first_slot, page, scattered);
                    unsigned int host = heap->ring_pt[start >> XS_DESC_PAGE_SHIFT];

                    EXPECT(host >= XS_DESC_RING_PAGE0);
                    EXPECT(heap->entries[start].staged_host_va == first->host_va + (start % ACTIVE + variant) * 256);
                    EXPECT(heap->entries[start + ACTIVE - 1].staged_host_idx
                            == (host << XS_DESC_PAGE_SHIFT) + (start % (1u << XS_DESC_PAGE_SHIFT)) + ACTIVE - 1);
                    EXPECT(heap->pool_touch[host - XS_DESC_RING_PAGE0] == device->dbg_present_count);
                }
            }
            if (pass == WARMUP) puts("descriptor watch warmup complete");
        }
        if (write_payload)
        {
            BYTE expected[STAGED_MAX_WIDTH];

            for (page = 0; page < page_count; ++page)
            {
                unsigned int start = page_slot(first_slot, page, false);

                memset(expected, 0x80 + PASSES + page, staged_width);
                for (slot = start; slot < start + ACTIVE; ++slot)
                {
                    const struct xs_desc_entry *entry = &heap->entries[slot];
                    UINT64 offset = entry->staged_host_va - device->transient_gpu_va;

                    EXPECT(entry->staged_host_sz == staged_width && offset <= device->transient_size - staged_width);
                    EXPECT(!memcmp((const BYTE *)device->transient_ptr + offset, expected, staged_width));
                }
            }
            printf("Verified updated bytes in %u distinct staged views after the fence\n", page_count * ACTIVE);
        }
        if (overflow) printf("Watched %u pages with %u history blocks (%s)\n", page_count,
                heap->watch_page_count, heap->watch_page_map ? "mapped" : "direct");
        if (history_stream) EXPECT(initial_history && heap->watch_page_count == initial_history);
        if (at_history_limit && !history_stream)
        {
            const unsigned int cold_slot = end_slot + 2 * PAGE_SLOTS;
            const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = {va, 256};

            if (heap->watch_page_limit) EXPECT(!heap->watch_page_map[cold_slot / PAGE_SLOTS]);
            METHOD(device, 17, cbv_fn)(device, &cbv, handle(heap, cold_slot));
            EXPECT(heap->entries[cold_slot].kind == XS_DESC_CBV);
            memset((void *)handle(heap, cold_slot).ptr, 0, heap->xbox_inc);
            device->dbg_present_count += 50;
            if (submit(queue, list, fence, done, PASSES + 2)) return 2;
            EXPECT(heap->entries[cold_slot].kind == XS_DESC_EMPTY);
            if (heap->watch_page_limit) EXPECT(!heap->watch_page_map[cold_slot / PAGE_SLOTS]);

            write_view(heap, cold_slot, va + 256, false);
            device->dbg_present_count += 50;
            if (submit(queue, list, fence, done, PASSES + 3)) return 2;
            EXPECT(heap->entries[cold_slot].staged_host_va == first->host_va + 256);
            puts("Empty uncached block cleared a host view and published a following write");
        }
        if (bound)
            printf("Bound heap submit and fence averaged %.3f ms over %d warm passes\n",
                    submit_ticks * 1000.0 / frequency.QuadPart / (PASSES - WARMUP), PASSES - WARMUP);
        if (staged_rewrite && !staged_distinct)
        {
            const struct xs_desc_entry *entry = &heap->entries[first_slot];
            DWORD old_protection;
            UINT64 offset;
            BYTE expected[16];

            EXPECT(VirtualProtect((BYTE *)data + WIDTH, PAGE, PAGE_NOACCESS, &old_protection));
            write_view(heap, first_slot, va + WIDTH - 16, false);
            ((UINT32 *)handle(heap, first_slot).ptr)[2] = 32;
            if (submit(queue, list, fence, done, PASSES + 2)) return 2;
            EXPECT(entry->staged_host_va == first->host_va + WIDTH - 16 && entry->staged_host_sz == 16);

            EXPECT(VirtualProtect((BYTE *)data + WIDTH, PAGE, old_protection, &old_protection));
            memset(expected, 0x5a, sizeof(expected));
            memcpy((BYTE *)data + WIDTH - 4, expected, sizeof(expected));
            write_view(heap, first_slot, va + WIDTH - 4, false);
            if (submit(queue, list, fence, done, PASSES + 3)) return 2;
            offset = entry->staged_host_va - device->transient_gpu_va;
            EXPECT(entry->staged_host_sz == 16 && offset < device->transient_size);
            EXPECT(!memcmp((const BYTE *)device->transient_ptr + offset, expected, sizeof(expected)));
            puts("Watched staging picked up new bytes after access returned");
        }
        if (va_churn)
        {
            struct xs_resource *unrelated;
            UINT32 overlap_offset = va_burst ? PAGE : 0;

            /* In the burst case the replacement begins in the preceding VA region. */
            CHECK(METHOD(device, 44, placed_fn)(device, va - overlap_offset, &resource_desc, D3D12_RESOURCE_STATE_COMMON,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
            EXPECT(second->host_va != first->host_va);
            /* Overwrite the recorded overlapping registration before the next scan. */
            for (pass = 0; pass <= XS_VA_HISTORY_SIZE / 2; ++pass)
            {
                CHECK(METHOD(device, 44, placed_fn)(device, va + churn_offset, &resource_desc, D3D12_RESOURCE_STATE_COMMON,
                        NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&unrelated));
                IUnknown_Release((IUnknown *)unrelated);
            }
            write_view(heap, first_slot, va + (first_slot % ACTIVE) * 256, false);
            if (submit(queue, list, fence, done, PASSES + 2)) return 2;
            EXPECT(heap->entries[first_slot].staged_host_va == second->host_va + overlap_offset + (first_slot % ACTIVE) * 256);
            EXPECT(heap->entries[first_slot + 1].staged_host_va == second->host_va + overlap_offset + ((first_slot + 1) % ACTIVE) * 256);
            IUnknown_Release((IUnknown *)second);
            write_view(heap, first_slot, va + (first_slot % ACTIVE) * 256, false);
            if (submit(queue, list, fence, done, PASSES + 3)) return 2;
            EXPECT(heap->entries[first_slot].staged_host_va == first->host_va + (first_slot % ACTIVE) * 256);
            EXPECT(heap->entries[first_slot + 1].staged_host_va == first->host_va + ((first_slot + 1) % ACTIVE) * 256);
            puts("watched paged SRV and CBV followed VA replacement after journal wrap and restored alias after removal");
        }
        if (va_dense)
        {
            CHECK(METHOD(device, 44, placed_fn)(device, va, &resource_desc, D3D12_RESOURCE_STATE_COMMON,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
            EXPECT(second->host_va != first->host_va);
            write_view(heap, first_slot, va + (first_slot % ACTIVE) * 256, false);
            if (submit(queue, list, fence, done, PASSES + 4)) return 2;
            EXPECT(heap->entries[first_slot].staged_host_va == second->host_va + (first_slot % ACTIVE) * 256);
            EXPECT(heap->entries[first_slot + 1].staged_host_va == second->host_va + ((first_slot + 1) % ACTIVE) * 256);
            IUnknown_Release((IUnknown *)second);
            write_view(heap, first_slot, va + (first_slot % ACTIVE) * 256, false);
            if (submit(queue, list, fence, done, PASSES + 5)) return 2;
            EXPECT(heap->entries[first_slot].staged_host_va == first->host_va + (first_slot % ACTIVE) * 256);
            EXPECT(heap->entries[first_slot + 1].staged_host_va == first->host_va + ((first_slot + 1) % ACTIVE) * 256);
            puts("watched paged SRV and CBV followed a single overlapping mutation and its removal");
        }
        if (va_gap)
        {
            CHECK(METHOD(device, 44, placed_fn)(device, va + far_offset, &resource_desc, D3D12_RESOURCE_STATE_COMMON,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
            write_view(heap, first_slot, va + (first_slot % ACTIVE) * 256, false);
            if (submit(queue, list, fence, done, PASSES + 4)) return 2;
            EXPECT(heap->entries[first_slot + 2].staged_host_va == second->host_va + ((first_slot + 2) % ACTIVE) * 256);
            EXPECT(heap->entries[first_slot + 3].staged_host_va == second->host_va + ((first_slot + 3) % ACTIVE) * 256);
            IUnknown_Release((IUnknown *)second);
            write_view(heap, first_slot, va + (first_slot % ACTIVE) * 256, false);
            if (submit(queue, list, fence, done, PASSES + 5)) return 2;
            EXPECT(heap->entries[first_slot + 2].staged_host_va == distant[0]->host_va + ((first_slot + 2) % ACTIVE) * 256);
            EXPECT(heap->entries[first_slot + 3].staged_host_va == distant[0]->host_va + ((first_slot + 3) % ACTIVE) * 256);
            puts("watched paged SRV and CBV followed replacement of the distant backing");
        }
        if (scattered)
        {
            static const unsigned int blocks[] = {0, 2, 3, 65, 66, 68, 69};
            enum { EXTRA_PAGES = 1800, ISLANDS = PAGES / 2 - 1 };
            DWORD protect[ISLANDS], old;
            unsigned int extra = first_slot + 2048 * PAGE_SLOTS;

            /* Populate another part of the heap without exhausting
             * the host descriptor page pool. */
            EXPECT(extra + EXTRA_PAGES * PAGE_SLOTS <= heap_desc.NumDescriptors);
            for (page = 0; page < EXTRA_PAGES; ++page)
                write_view(heap, extra + page * PAGE_SLOTS, va, false);
            if (submit(queue, list, fence, done, PASSES + 2)) return 2;

            write_view(heap, first_slot, va + WIDTH - 256, false);
            if (submit(queue, list, fence, done, PASSES + 3)) return 2;
            EXPECT(heap->entries[first_slot].staged_host_va == first->host_va + WIDTH - 256);

            /* A normal API publisher must invalidate the cache of the
             * destination even when the guest restores the prior bytes. */
            METHOD(device, 24, copy_fn)(device, 1, handle(heap, first_slot), handle(heap, extra), heap_desc.Type);
            write_view(heap, first_slot, va + WIDTH - 256, false);
            if (submit(queue, list, fence, done, PASSES + 4)) return 2;
            EXPECT(heap->entries[first_slot].staged_host_va == first->host_va + WIDTH - 256);
            /* Leave a gap before each pair so two dirty blocks of one
             * descriptor page straddle a claim boundary. The last pair
             * also consumes the odd tail of the sorted watch list. */
            for (page = 0; page < ARRAY_SIZE(blocks); ++page)
            {
                slot = page_slot(first_slot, blocks[page], true) + ACTIVE - 1;
                write_view(heap, slot, va + WIDTH - (page + 1) * 256, false);
            }
            if (submit(queue, list, fence, done, PASSES + 5)) return 2;
            for (page = 0; page < ARRAY_SIZE(blocks); ++page)
            {
                slot = page_slot(first_slot, blocks[page], true) + ACTIVE - 1;
                EXPECT(heap->entries[slot].staged_host_va == first->host_va + WIDTH - (page + 1) * 256);
            }
            /* Split one heap across a non-integral number of query chunks.
             * The protected pages are dirty too. Leave those slots alone
             * and publish every block on either side of the holes. */
            EXPECT(!(handle(heap, first_slot).ptr % PAGE));
            for (page = 0; page < ISLANDS; ++page)
            {
                slot = page_slot(first_slot, 2 * page, true);
                write_view(heap, slot, va + (1 + page % ACTIVE) * 256, false);
                write_view(heap, slot + PAGE_SLOTS, va + WIDTH - 256, false);
                EXPECT(VirtualProtect((void *)handle(heap, slot + PAGE_SLOTS).ptr, PAGE, PAGE_NOACCESS, &protect[page]));
            }
            write_view(heap, page_slot(first_slot, 2 * ISLANDS, true), va + 512, false);
            if (submit(queue, list, fence, done, PASSES + 6)) return 2;
            EXPECT(heap->entries[page_slot(first_slot, 2 * ISLANDS, true)].staged_host_va == first->host_va + 512);
            {
                typedef void (WINAPI *island_uav_fn)(void *, void *, void *,
                        const D3D12_UNORDERED_ACCESS_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {.Format = DXGI_FORMAT_R32_UINT,
                        .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D};
                unsigned int j, reverse;

                /* Raw guest copies of the 32-byte view outlive a direct write to
                 * its origin, independent of which address gets scanned first. */
                for (reverse = 0; reverse < 2; ++reverse)
                {
                    for (j = 0; j < ISLANDS - 1; j += 2)
                    {
                        unsigned int src = page_slot(first_slot, 2 * (j + reverse), true) + 71;
                        unsigned int dst = page_slot(first_slot, 2 * (j + 1 - reverse), true) + 73;
                        const UINT32 *dw = (const UINT32 *)handle(heap, src).ptr;

                        METHOD(device, 19, island_uav_fn)(device, NULL, NULL, &uav, handle(heap, src));
                        EXPECT(heap->entries[src].kind == XS_DESC_UAV);
                        EXPECT(dw[0] == XS_DESC_TOKEN_MAGIC && dw[3]);
                        memcpy((void *)handle(heap, dst).ptr, dw, heap->xbox_inc);
                        write_view(heap, src, va + WIDTH - (2 + j) * 256, false);
                    }
                    if (submit(queue, list, fence, done, PASSES + 7 + reverse)) return 2;
                    for (j = 0; j < ISLANDS - 1; j += 2)
                    {
                        unsigned int src = page_slot(first_slot, 2 * (j + reverse), true) + 71;
                        unsigned int dst = page_slot(first_slot, 2 * (j + 1 - reverse), true) + 73;
                        EXPECT(heap->entries[src].kind == XS_DESC_SRV);
                        EXPECT(heap->entries[dst].kind == XS_DESC_UAV);
                        EXPECT(heap->entries[dst].format == uav.Format);
                    }
                }
            }
            for (page = 0; page < ISLANDS; ++page)
            {
                slot = page_slot(first_slot, 2 * page, true);
                EXPECT(heap->entries[slot].staged_host_va == first->host_va + (1 + page % ACTIVE) * 256);
                slot += PAGE_SLOTS;
                EXPECT(heap->entries[slot].staged_host_va == first->host_va + (slot % ACTIVE) * 256);
                EXPECT(VirtualProtect((void *)handle(heap, slot).ptr, PAGE, protect[page], &old));
                EXPECT(old == PAGE_NOACCESS);
                write_view(heap, slot, va + WIDTH - 512, false);
            }
            if (submit(queue, list, fence, done, PASSES + 9)) return 2;
            for (page = 0; page < ISLANDS; ++page)
            {
                slot = page_slot(first_slot, 2 * page + 1, true);
                EXPECT(heap->entries[slot].staged_host_va == first->host_va + WIDTH - 512);
            }
            puts("scattered watched pages survived gaps, restored access and API publication");
        }
        if (evict)
        {
            unsigned int xpage = first_slot >> XS_DESC_PAGE_SHIFT, old_page = heap->ring_pt[xpage];
            unsigned int page, host_page;
            UINT64 newer_epoch = device->submit_epoch + 2;

            /* All measured lists are fenced. Model a concurrent reader that
             * already published a newer stamp while our lookup was delayed.
             * Force the lookup to refresh the frame on the same host page. */
            EXPECT(old_page >= XS_DESC_RING_PAGE0 && old_page < XS_DESC_NULL_PAGE);
            heap->pool_touch[old_page - XS_DESC_RING_PAGE0] = (UINT32)device->dbg_present_count - 1;
            heap->pool_touch_epoch[old_page - XS_DESC_RING_PAGE0] = newer_epoch;
            METHOD(device, 24, copy_fn)(device, 1, handle(heap, first_slot + ACTIVE), handle(heap, 0), heap_desc.Type);
            EXPECT(heap->ring_pt[xpage] == old_page);
            EXPECT(heap->pool_touch[old_page - XS_DESC_RING_PAGE0] == device->dbg_present_count);
            EXPECT(heap->pool_touch_epoch[old_page - XS_DESC_RING_PAGE0] == newer_epoch);

            /* Advance beyond that stamp before replacing pages. */
            device->dbg_present_count += 50;
            device->submit_epoch = newer_epoch + 1;
            for (page = end_slot >> XS_DESC_PAGE_SHIFT; page <= xpage + XS_DESC_POOL_PAGES; ++page)
                METHOD(device, 24, copy_fn)(device, 1, handle(heap, page << XS_DESC_PAGE_SHIFT), handle(heap, 0), heap_desc.Type);
            EXPECT(!heap->ring_pt[xpage]);

            /* The watch does not allocate unmapped ring pages. Bring the
             * page back via an unused slot, leaving the measured views alone. */
            METHOD(device, 24, copy_fn)(device, 1, handle(heap, first_slot + ACTIVE), handle(heap, 0), heap_desc.Type);
            EXPECT(heap->ring_pt[xpage] && heap->ring_pt[xpage] != old_page);
            write_view(heap, first_slot, va + (first_slot % ACTIVE) * 256, false);
            if (submit(queue, list, fence, done, PASSES + (at_history_limit ? 4 : 2))) return 2;
            host_page = heap->ring_pt[xpage];
            EXPECT(host_page && host_page != old_page);
            for (slot = first_slot; slot < first_slot + ACTIVE; ++slot)
            {
                if (staged && slot != first_slot)
                {
                    EXPECT(heap->entries[slot].gpu_va == va + WIDTH - 4 && heap->entries[slot].staged_host_sz == 16);
                    EXPECT(heap->entries[slot].staged_host_va - device->transient_gpu_va < device->transient_size);
                }
                else EXPECT(heap->entries[slot].staged_host_va == first->host_va + (slot % ACTIVE) * 256);
                EXPECT(heap->entries[slot].staged_host_idx == (host_page << XS_DESC_PAGE_SHIFT) + slot - first_slot);
                EXPECT(heap->entries[slot].staged_pool_gen == heap->pool_gen[host_page - XS_DESC_RING_PAGE0]);
            }
            puts("watched paged views were republished after host page reuse");
        }
    }
    else
    {
        METHOD(device, 18, srv_fn)(device, NULL, &texture_desc, handle(heap, PAGE_SLOTS));
        memcpy(token, (const void *)handle(heap, PAGE_SLOTS).ptr, sizeof(token));
        memcpy((void *)handle(heap, PAGE_SLOTS + 1).ptr, token, sizeof(token));
        if (submit(queue, list, fence, done, 1)) return 2;
        EXPECT(heap->entries[0].kind == XS_DESC_SRV && heap->entries[0].staged_host_va == first->host_va);
        EXPECT(heap->entries[1].kind == XS_DESC_CBV && heap->entries[1].staged_host_va == first->host_va + 256);
        EXPECT(heap->entries[PAGE_SLOTS + 1].kind == XS_DESC_SRV && heap->entries[PAGE_SLOTS + 1].mirrored_src_heap_id);
        EXPECT(heap->entries[PAGE_SLOTS - 1].kind == XS_DESC_EMPTY);

        METHOD(device, 24, copy_fn)(device, 1, handle(heap, 0), handle(heap, 1), heap_desc.Type);
        METHOD(device, 24, copy_fn)(device, 1, handle(heap, PAGE_SLOTS - 1), handle(heap, 1), heap_desc.Type);
        METHOD(device, 24, copy_fn)(device, 1, handle(heap, PAGE_SLOTS + 1), handle(heap, 1), heap_desc.Type);
        if (submit(queue, list, fence, done, 2)) return 2;
        EXPECT(heap->entries[0].kind == XS_DESC_CBV && heap->entries[PAGE_SLOTS - 1].kind == XS_DESC_CBV);
        write_view(heap, 0, va, false);
        memset((void *)handle(heap, PAGE_SLOTS - 1).ptr, 0, heap->xbox_inc);
        memcpy((void *)handle(heap, PAGE_SLOTS + 1).ptr, token, sizeof(token));
        if (submit(queue, list, fence, done, 3)) return 2;
        EXPECT(heap->entries[0].kind == XS_DESC_SRV && heap->entries[0].staged_host_va == first->host_va);
        EXPECT(heap->entries[PAGE_SLOTS - 1].kind == XS_DESC_EMPTY);
        EXPECT(heap->entries[PAGE_SLOTS + 1].kind == XS_DESC_SRV && heap->entries[PAGE_SLOTS + 1].mirrored_src_heap_id);

        CHECK(METHOD(device, 44, placed_fn)(device, va, &resource_desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
        EXPECT(second->host_va != first->host_va);
        write_view(heap, 0, va, false);
        if (submit(queue, list, fence, done, 4)) return 2;
        EXPECT(heap->entries[0].staged_host_va == second->host_va);
        EXPECT(heap->entries[1].staged_host_va == second->host_va + 256);
        IUnknown_Release((IUnknown *)second);
        write_view(heap, 0, va, false);
        if (submit(queue, list, fence, done, 5)) return 2;
        EXPECT(heap->entries[0].staged_host_va == first->host_va);
        EXPECT(heap->entries[1].staged_host_va == first->host_va + 256);
        {
            UINT32 raw[8] = {(UINT32)va, (UINT32)(va >> 32), 64, 1};
            void *dst = (void *)handle(heap, PAGE_SLOTS + 1).ptr;

            /* A guest slot can temporarily hold a raw V# between copies of the same texture. */
            memcpy(dst, raw, sizeof(raw));
            if (submit(queue, list, fence, done, 6)) return 2;
            EXPECT(heap->entries[PAGE_SLOTS + 1].kind == XS_DESC_CBV && heap->entries[PAGE_SLOTS + 1].gpu_va == va);
            memcpy(dst, token, sizeof(token));
            if (submit(queue, list, fence, done, 7)) return 2;
            EXPECT(heap->entries[PAGE_SLOTS + 1].kind == XS_DESC_SRV);
        }
        puts("watched descriptors followed byte restoration, clearing and backing replacement");
    }

cleanup:
    if (replacement) IUnknown_Release((IUnknown *)replacement);
    for (slot = 0; slot < distant_count; ++slot) IUnknown_Release((IUnknown *)distant[slot]);
    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)first);
    IUnknown_Release((IUnknown *)device);
    VirtualFree(data, 0, MEM_RELEASE);
    CloseHandle(done);
    return ret;
}

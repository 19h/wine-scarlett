/* Exercise inline native SRVs through the XS root table path.
 * The --paged case requires the host root-signature deserializer. */
#include "d3d12_xs_private.h"
#include "winternl.h"
#include "ntstatus.h"
#include "wine/gameos_memory.h"

#include <stdio.h>

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s returned %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef HRESULT (WINAPI *reset_fn)(void *, void *, void *);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *srv_fn)(void *, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef HRESULT (WINAPI *root_fn)(void *, UINT, const void *, SIZE_T, REFIID, void **);
typedef void (WINAPI *set_heaps_fn)(void *, UINT, void *const *);
typedef void (WINAPI *set_root_fn)(void *, void *);
typedef void (WINAPI *set_table_fn)(void *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *copy_fn)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
        D3D12_DESCRIPTOR_HEAP_TYPE);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef HRESULT (CDECL *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
        ID3DBlob **, ID3DBlob **);
typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);

enum { PAGE = 4096, WIDTH = 16 * PAGE, SLOTS = 128, PASSES = 16000, RECORD = 16, THREADS = 4, READ_REGION = 1u << 21 };
enum { SUBMIT_MIRRORS = 4096, SUBMIT_LIST_MIRRORS = 32 };

struct table_worker
{
    struct xs_cmd_list *list;
    D3D12_GPU_DESCRIPTOR_HANDLE table;
    HANDLE start;
};

static void WINAPI bind_and_consume(void *list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table)
{
    METHOD(list, 35, set_table_fn)(list, index, table);
    /* XS resolves a deferred table when the root state is consumed. */
    METHOD(list, 14, void (WINAPI *)(void *, UINT, UINT, UINT))(list, 0, 1, 1);
}

static DWORD WINAPI bind_tables(void *arg)
{
    struct table_worker *worker = arg;
    unsigned int i;

    if (WaitForSingleObject(worker->start, 5000) != WAIT_OBJECT_0) return 1;
    for (i = 0; i < PASSES; ++i) bind_and_consume(worker->list, 0, worker->table);
    return 0;
}

static void write_srv(struct xs_desc_heap *heap, UINT32 slot, UINT64 va, UINT32 size)
{
    UINT32 view[] = {(UINT32)va, va >> 32, size, 0x31014204};

    memcpy(heap->shadow_cpu + (SIZE_T)slot * heap->xbox_inc, view, sizeof(view));
}

static void write_structured_srv(struct xs_desc_heap *heap, UINT32 slot, UINT64 va, UINT32 stride, UINT32 records)
{
    UINT32 view[] = {(UINT32)va, (va >> 32) | (stride << 16), records, 0x11014fac};

    memcpy(heap->shadow_cpu + (SIZE_T)slot * heap->xbox_inc, view, sizeof(view));
}

static UINT32 oldest_pool_page(const struct xs_desc_heap *heap, UINT32 frame, UINT64 safe_epoch)
{
    UINT32 i, best = ~0u, best_age = 0;

    for (i = 0; i < XS_DESC_POOL_PAGES; ++i)
    {
        UINT32 pool = (heap->pool_cursor + i) % XS_DESC_POOL_PAGES;
        UINT32 age = frame - heap->pool_touch[pool];

        if (heap->pool_owner[pool] > XS_DESC_STATIC_PAGES && age >= 5
                && age > best_age && heap->pool_touch_epoch[pool] < safe_epoch)
        {
            best_age = age;
            best = pool;
        }
    }
    return best;
}

static int pending_reuse(struct xs_cmd_list *list, struct xs_desc_heap *heap, struct xs_resource *res,
        UINT32 base, UINT32 slots, bool clean, bool sparse, bool dense, bool check_victims)
{
    enum { REPLACEMENTS = 128 };
    struct xs_device *device = heap->dev;
    copy_fn copy = METHOD(device, 24, copy_fn);
    set_table_fn set_table = bind_and_consume;
    const UINT32 first = base >> XS_DESC_PAGE_SHIFT, last = (base + slots - 1) >> XS_DESC_PAGE_SHIFT;
    const UINT32 newer = first + XS_DESC_POOL_PAGES;
    const D3D12_CPU_DESCRIPTOR_HANDLE src = {(UINT_PTR)heap->shadow_cpu};
    UINT32 evicted[REPLACEMENTS], evicted_count = 0, restored = 0, page, slot;
    LARGE_INTEGER before, after, frequency;
    D3D12_GPU_DESCRIPTOR_HANDLE table;
    UINT64 replacement_ticks = 0;

    for (page = last + 1; page < newer; ++page)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {src.ptr + ((SIZE_T)page << XS_DESC_PAGE_SHIFT) * heap->xbox_inc};
        D3D12_CPU_DESCRIPTOR_HANDLE source = src;
        UINT32 offset = (page % 4) * 64 + (page % 2 ? 63 : 0);

        if (sparse)
        {
            dst.ptr += offset * heap->xbox_inc;
            source.ptr += (SIZE_T)base * heap->xbox_inc;
        }

        /* Exhaust the small oldest group, then admit the youngest group
         * only when the safe epoch advances during replacements. */
        if (check_victims && page == XS_DESC_STATIC_PAGES + 8) ++device->dbg_present_count;
        if (check_victims && page == XS_DESC_STATIC_PAGES + 72)
        {
            ++device->dbg_present_count;
            /* Recording stamps the next epoch. A victim must predate the safe epoch. */
            device->submit_epoch += 2;
        }
        copy(device, 1, dst, source, heap->desc.Type);
        if (sparse)
        {
            EXPECT(heap->entries[(page << XS_DESC_PAGE_SHIFT) + offset].kind == XS_DESC_SRV);
            if (!(page % 2)) memset((void *)dst.ptr, 0, heap->xbox_inc);
            if (!(page % 8)) write_srv(heap, (page << XS_DESC_PAGE_SHIFT) + 65, res->xbox_va + 2 * RECORD, RECORD);
        }
        if (dense && page % 32 == 1)
            for (slot = 0; slot < (1u << XS_DESC_PAGE_SHIFT); ++slot)
                write_srv(heap, (page << XS_DESC_PAGE_SHIFT) + slot, res->xbox_va + slot * RECORD, RECORD);
    }
    EXPECT(heap->pending_count);
    EXPECT(QueryPerformanceFrequency(&frequency));
    if (clean)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE raw = {src.ptr + (SIZE_T)base * heap->xbox_inc}, dst;

        /* Reserve two slots distinct from the sparse page probes. Keep
         * the record count but change the stride before the page drains. */
        slot = ((newer - 1) << XS_DESC_PAGE_SHIFT) + 1;
        write_srv(heap, slot, res->xbox_va + RECORD, RECORD);
        dst.ptr = src.ptr + (SIZE_T)(slot + 1) * heap->xbox_inc;
        copy(device, 1, dst, raw, heap->desc.Type);
        EXPECT(heap->entries[slot + 1].staged_host_sz == RECORD && !heap->entries[slot + 1].srv_stride);
        write_structured_srv(heap, slot + 1, res->xbox_va, 4, RECORD);
        table.ptr = src.ptr + (SIZE_T)base * heap->xbox_inc;
        QueryPerformanceCounter(&before);
        set_table(list, 0, table);
        QueryPerformanceCounter(&after);
        printf("Pending drain without evictions (%s): %.3f ms\n", dense ? "dense bursts" : sparse ? "sparse" : "empty",
                1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);
        EXPECT(!heap->pending_count && heap->entries[slot].staged_host_va == res->host_va + RECORD);
        EXPECT(heap->entries[slot + 1].srv_stride == 4 && heap->entries[slot + 1].staged_host_sz == 4 * RECORD);
        if (sparse)
        {
            for (page = last + 1; page < newer; ++page)
            {
                slot = (page << XS_DESC_PAGE_SHIFT) + (page % 4) * 64 + (page % 2 ? 63 : 0);
                EXPECT(heap->entries[slot].kind == (page % 2 ? XS_DESC_SRV : XS_DESC_EMPTY));
                if (!(page % 8))
                    EXPECT(heap->entries[(page << XS_DESC_PAGE_SHIFT) + 65].staged_host_va == res->host_va + 2 * RECORD);
                if (dense && page % 32 == 1)
                    for (slot = 0; slot < (1u << XS_DESC_PAGE_SHIFT); ++slot)
                        EXPECT(heap->entries[(page << XS_DESC_PAGE_SHIFT) + slot].staged_host_va == res->host_va + slot * RECORD);
            }
        }
        return 0;
    }
    /* No command lists are in flight. Reuse an old host slot before its
     * queued descriptor population has run. */
    device->dbg_present_count += 64;
    if (!check_victims) device->submit_epoch += 2;
    for (page = newer; page < newer + REPLACEMENTS; ++page)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {src.ptr + ((SIZE_T)page << XS_DESC_PAGE_SHIFT) * heap->xbox_inc};
        UINT32 pool = ~0u;

        if (check_victims)
        {
            if (page == newer + 1)
            {
                /* Touch a candidate after the first eviction has searched the pool. */
                UINT32 next = oldest_pool_page(heap, device->dbg_present_count, device->submit_epoch);
                D3D12_CPU_DESCRIPTOR_HANDLE recent;

                EXPECT(next != ~0u && heap->pool_owner[next]);
                recent.ptr = src.ptr + ((SIZE_T)(heap->pool_owner[next] - 1) << XS_DESC_PAGE_SHIFT) * heap->xbox_inc;
                copy(device, 1, recent, src, heap->desc.Type);
            }
            if (page == newer + 32) device->submit_epoch += 2;
            if (page == newer + 64) ++device->dbg_present_count;
            pool = oldest_pool_page(heap, device->dbg_present_count, device->submit_epoch);
            EXPECT(pool != ~0u);
        }
        QueryPerformanceCounter(&before);
        copy(device, 1, dst, src, heap->desc.Type);
        QueryPerformanceCounter(&after);
        replacement_ticks += after.QuadPart - before.QuadPart;
        if (check_victims) EXPECT(heap->ring_pt[page] == XS_DESC_RING_PAGE0 + pool);
    }
    if (check_victims) printf("%u victim selections matched the full scan, %.3f ms for replacements\n",
            REPLACEMENTS, 1000.0 * replacement_ticks / frequency.QuadPart);
    for (page = last + 1; page < newer; ++page)
    {
        if (heap->ring_pt[page]) continue;
        EXPECT(evicted_count < REPLACEMENTS);
        evicted[evicted_count++] = page;
        write_srv(heap, page << XS_DESC_PAGE_SHIFT, res->xbox_va, RECORD);
    }
    EXPECT(evicted_count);

    /* This descriptor is outside the bound table. It must still be
     * populated on its current host page when the pending jobs drain. */
    slot = (newer + REPLACEMENTS - 1) << XS_DESC_PAGE_SHIFT;
    write_srv(heap, slot, res->xbox_va + RECORD, RECORD);
    table.ptr = src.ptr + ((SIZE_T)newer << XS_DESC_PAGE_SHIFT) * heap->xbox_inc;
    QueryPerformanceCounter(&before);
    set_table(list, 0, table);
    QueryPerformanceCounter(&after);
    for (page = 0; page < evicted_count; ++page) restored += !!heap->ring_pt[evicted[page]];
    printf("Pending drain rebuilt %u of %u evicted pages in %.3f ms\n", restored, evicted_count,
            1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);
    EXPECT(!heap->pending_count && heap->entries[slot].staged_host_va == res->host_va + RECORD);
    EXPECT(!restored);

    /* Queue a batch for the opportunistic drain without touching the
     * first evicted page. Explicit use must still rebuild its view. */
    EXPECT(evicted_count > 8);
    device->submit_epoch += 2;
    device->dbg_present_count += 64;
    for (page = evicted_count - 8; page < evicted_count; ++page)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {src.ptr + ((SIZE_T)evicted[page] << XS_DESC_PAGE_SHIFT) * heap->xbox_inc};

        copy(device, 1, dst, src, heap->desc.Type);
    }
    EXPECT(!heap->ring_pt[evicted[0]]);
    slot = evicted[0] << XS_DESC_PAGE_SHIFT;
    table.ptr = src.ptr + (SIZE_T)slot * heap->xbox_inc;
    set_table(list, 0, table);
    EXPECT(heap->ring_pt[evicted[0]] && heap->entries[slot].staged_host_va == res->host_va);
    EXPECT(!heap->pending_count);
    return 0;
}

static UINT64 read_epoch(const struct gameos_read_epoch *epoch)
{
    UINT64 region = __atomic_load_n((const UINT64 *)(UINT_PTR)epoch->region_address, __ATOMIC_ACQUIRE);
    UINT64 global = __atomic_load_n((const UINT64 *)(UINT_PTR)epoch->global_address, __ATOMIC_ACQUIRE);

    return max(region, global);
}

static int read_layout(void)
{
    enum { REGION = 2 * 1024 * 1024, WIDTH = 40 * 1024 * 1024 };
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    struct gameos_read_epoch epoch;
    struct gameos_read_range range;
    BYTE *data, *aligned;
    DWORD old;

    EXPECT(call && (data = VirtualAlloc(NULL, WIDTH + REGION, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    aligned = (BYTE *)(((UINT_PTR)data + REGION - 1) & ~((UINT_PTR)REGION - 1));
    range = (struct gameos_read_range){(UINT_PTR)aligned, 2 * PAGE};
    EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
    EXPECT(range.readable == 2 * PAGE && epoch.sequence && read_epoch(&epoch) == epoch.sequence);
    EXPECT(VirtualProtect(aligned + REGION, PAGE, PAGE_NOACCESS, &old));
    EXPECT(read_epoch(&epoch) == epoch.sequence);
    EXPECT(VirtualProtect(aligned + REGION + PAGE, WIDTH - REGION - PAGE, PAGE_READONLY, &old));
    EXPECT(read_epoch(&epoch) == epoch.sequence);
    EXPECT(VirtualProtect(aligned + PAGE, PAGE, PAGE_READWRITE | PAGE_GUARD, &old));
    EXPECT(read_epoch(&epoch) != epoch.sequence);
    EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
    EXPECT(range.readable == PAGE && read_epoch(&epoch) == epoch.sequence);
    EXPECT(VirtualFree(aligned + PAGE, PAGE, MEM_DECOMMIT));
    EXPECT(read_epoch(&epoch) != epoch.sequence);
    EXPECT(VirtualAlloc(aligned + PAGE, PAGE, MEM_COMMIT, PAGE_READWRITE) == aligned + PAGE);
    EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
    EXPECT(range.readable == 2 * PAGE && read_epoch(&epoch) == epoch.sequence);
    EXPECT(VirtualProtect(aligned, WIDTH, PAGE_NOACCESS, &old));
    EXPECT(read_epoch(&epoch) != epoch.sequence);
    EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
    EXPECT(!range.readable && read_epoch(&epoch) == epoch.sequence);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    EXPECT(read_epoch(&epoch) != epoch.sequence);
    EXPECT(VirtualAlloc(data, WIDTH + REGION, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == data);
    EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
    EXPECT(range.readable == 2 * PAGE && read_epoch(&epoch) == epoch.sequence);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    /* A free address has no reservation to follow. A new allocation at
     * the same address must invalidate the negative staging result. */
    EXPECT(!call(GAMEOS_QUERY_STAGE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
    EXPECT(!range.readable && epoch.sequence && read_epoch(&epoch) == epoch.sequence);
    EXPECT(VirtualAlloc(data, WIDTH + REGION, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == data);
    EXPECT(read_epoch(&epoch) != epoch.sequence);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    puts("read layout follows guard, recommit, wide protection, release and address reuse");
    return 0;
}

static int stage_layout(void)
{
    enum { ROWS = 16, PAGES = 4 };
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    struct gameos_read_epoch epochs[ROWS];
    struct gameos_read_range ranges[ROWS];
    UINT i, page, prefix;
    BYTE *data;
    DWORD old;

    EXPECT(call && (data = VirtualAlloc(NULL, ROWS * PAGES * PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    for (i = 0; i < ROWS; ++i)
    {
        BYTE *row = data + i * PAGES * PAGE;
        ranges[i] = (struct gameos_read_range){(UINT_PTR)row + 1, PAGES * PAGE - 2};
        for (page = 0; page < PAGES; ++page)
            if (!(i & (1u << page)))
                EXPECT(VirtualProtect(row + page * PAGE, PAGE,
                        page & 1 ? PAGE_NOACCESS : PAGE_READWRITE | PAGE_GUARD, &old));
    }
    EXPECT(call(GAMEOS_QUERY_STAGE_RANGES, ranges, sizeof(ranges), epochs,
            sizeof(epochs[0])) == STATUS_INVALID_PARAMETER);
    EXPECT(!call(GAMEOS_QUERY_STAGE_RANGES, ranges, sizeof(ranges), epochs, sizeof(epochs)));
    for (i = 0; i < ROWS; ++i)
    {
        for (prefix = 0; i & (1u << prefix); ++prefix) {}
        EXPECT(ranges[i].readable == (prefix ? min(prefix * PAGE - 1, ranges[i].size) : 0));
        if (i >> prefix) EXPECT(!epochs[i].sequence);
        else EXPECT(epochs[i].sequence && read_epoch(&epochs[i]) == epochs[i].sequence);
    }
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    puts("staging proofs distinguish all prefix and scattered four-page layouts");
    return 0;
}

static int scan_layout(void)
{
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    struct gameos_watch_sliced_range ranges[6];
    struct
    {
        struct gameos_read_epoch epochs[ARRAYSIZE(ranges)];
        struct gameos_watch_slice slices[4];
    } result;
    MEMORY_BASIC_INFORMATION mbi;
    UINT_PTR base;
    BYTE *data;
    DWORD old;
    UINT32 i;

    EXPECT(call && (data = VirtualAlloc(NULL, 3 * READ_REGION, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    base = (((UINT_PTR)data + READ_REGION - 1) & ~(UINT_PTR)(READ_REGION - 1)) + READ_REGION - 3 * PAGE;
    EXPECT(VirtualProtect((void *)(base + PAGE), PAGE, PAGE_READWRITE | PAGE_GUARD, &old));
    EXPECT(VirtualFree((void *)(base + 3 * PAGE), PAGE, MEM_DECOMMIT));
    EXPECT(VirtualProtect((void *)(base + 5 * PAGE), PAGE, PAGE_NOACCESS, &old));
    ranges[0] = (struct gameos_watch_sliced_range){base + 29, 6 * PAGE - 41};
    ranges[1] = (struct gameos_watch_sliced_range){base + PAGE + 3, 42};
    ranges[2] = (struct gameos_watch_sliced_range){base + 4 * PAGE + 7, 1};
    ranges[3] = (struct gameos_watch_sliced_range){base, READ_REGION + 1};
    ranges[4] = (struct gameos_watch_sliced_range){~(UINT64)0 - 4, 9};
    ranges[5] = (struct gameos_watch_sliced_range){base, 0};

    EXPECT(call(GAMEOS_QUERY_SCAN_SLICES, ranges, sizeof(ranges) - 1, &result, sizeof(result)) == STATUS_INVALID_PARAMETER);
    EXPECT(call(GAMEOS_QUERY_SCAN_SLICES, ranges, sizeof(ranges), &result, sizeof(result.epochs) - 1)
            == STATUS_INVALID_PARAMETER);
    EXPECT(call(GAMEOS_QUERY_SCAN_SLICES, ranges, sizeof(ranges), &result, sizeof(result) - 1) == STATUS_INVALID_PARAMETER);
    /* A short result must not publish the prefix of a fragmented range.
     * Its unused slots are available to later ranges in the same query. */
    memset(&result, 0xff, sizeof(result));
    EXPECT(!call(GAMEOS_QUERY_SCAN_SLICES, ranges, sizeof(ranges), &result,
            sizeof(result.epochs) + 2 * sizeof(result.slices[0])));
    EXPECT(ranges[0].count == ~0u && !result.epochs[0].sequence);
    EXPECT(!ranges[1].count && result.epochs[1].sequence);
    EXPECT(!ranges[2].first && ranges[2].count == 1 && result.epochs[2].sequence);
    for (i = 3; i < ARRAYSIZE(ranges); ++i) EXPECT(ranges[i].count == ~0u && !result.epochs[i].sequence);

    EXPECT(!call(GAMEOS_QUERY_SCAN_SLICES, ranges, sizeof(ranges), &result, sizeof(result)));
    EXPECT(!ranges[0].first && ranges[0].count == 3 && result.epochs[0].sequence);
    EXPECT(!ranges[1].count && ranges[2].first == 3 && ranges[2].count == 1);
    for (i = 0; i < 3; ++i)
    {
        EXPECT(result.slices[i].start == base + 2 * i * PAGE && result.slices[i].end == base + (2 * i + 1) * PAGE);
        EXPECT(result.slices[i].allocation_base == (UINT_PTR)data);
    }
    EXPECT(VirtualQuery((void *)(base + PAGE), &mbi, sizeof(mbi)) == sizeof(mbi) && (mbi.Protect & PAGE_GUARD));
    EXPECT(read_epoch(&result.epochs[0]) == result.epochs[0].sequence);
    EXPECT(VirtualAlloc((void *)(base + 3 * PAGE), PAGE, MEM_COMMIT, PAGE_READWRITE));
    EXPECT(read_epoch(&result.epochs[0]) != result.epochs[0].sequence);
    EXPECT(!call(GAMEOS_QUERY_SCAN_SLICES, ranges, sizeof(ranges), &result, sizeof(result)));
    EXPECT(ranges[0].count == 2 && result.slices[1].start == base + 2 * PAGE && result.slices[1].end == base + 5 * PAGE);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    return 0;
}

static int read_layout_batch(void)
{
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    struct gameos_read_epoch epochs[10];
    struct gameos_read_range ranges[10];
    BYTE *data, *left, *right, *other;
    DWORD old;
    UINT32 i;

    EXPECT(call && (data = VirtualAlloc(NULL, 3 * READ_REGION, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    EXPECT((other = VirtualAlloc(NULL, 2 * PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    EXPECT(VirtualProtect(other, PAGE, PAGE_NOACCESS, &old));
    left = (BYTE *)(((UINT_PTR)data + READ_REGION - 1) & ~(UINT_PTR)(READ_REGION - 1));
    right = left + READ_REGION;
    ranges[0] = (struct gameos_read_range){(UINT_PTR)left, PAGE};
    ranges[1] = (struct gameos_read_range){(UINT_PTR)(right - PAGE), 2 * PAGE};
    ranges[2] = (struct gameos_read_range){(UINT_PTR)right, 0};
    ranges[3] = (struct gameos_read_range){(UINT_PTR)(right + PAGE), PAGE};
    ranges[4] = (struct gameos_read_range){(UINT_PTR)(right - PAGE + 32), 2 * PAGE};
    ranges[5] = (struct gameos_read_range){(UINT_PTR)(right - PAGE + 64), 64};
    ranges[6] = (struct gameos_read_range){(UINT_PTR)other, 2 * PAGE};
    ranges[7] = (struct gameos_read_range){(UINT_PTR)(right - PAGE + 96), 64};
    ranges[8] = (struct gameos_read_range){(UINT_PTR)(other + PAGE + 32), 64};
    ranges[9] = (struct gameos_read_range){(UINT_PTR)(data + 3 * READ_REGION - 64), 128};
    EXPECT(call(GAMEOS_QUERY_READABLE_RANGES, ranges, sizeof(ranges), epochs, sizeof(epochs[0])) == STATUS_INVALID_PARAMETER);
    EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, ranges, sizeof(ranges), epochs, sizeof(epochs)));
    EXPECT(ranges[0].readable == PAGE && ranges[1].readable == 2 * PAGE && !ranges[2].readable);
    EXPECT(epochs[0].sequence && epochs[1].sequence && !epochs[2].sequence);
    EXPECT(VirtualProtect(right, PAGE, PAGE_NOACCESS, &old));
    EXPECT(read_epoch(&epochs[0]) == epochs[0].sequence && read_epoch(&epochs[1]) != epochs[1].sequence);
    EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, ranges, sizeof(ranges), epochs, sizeof(epochs)));
    EXPECT(ranges[0].readable == PAGE && ranges[1].readable == PAGE);
    EXPECT(ranges[3].readable == PAGE && ranges[4].readable == PAGE - 32 && ranges[5].readable == 64);
    EXPECT(!ranges[6].readable && ranges[7].readable == 64 && ranges[8].readable == 64);
    EXPECT(ranges[9].readable == ~(UINT64)0 && !epochs[9].sequence);
    for (i = 0; i < ARRAYSIZE(ranges); ++i)
    {
        struct gameos_read_range range = ranges[i];
        struct gameos_read_epoch epoch;

        EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
        EXPECT(range.readable == ranges[i].readable && !memcmp(&epoch, &epochs[i], sizeof(epoch)));
    }
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    EXPECT(VirtualFree(other, 0, MEM_RELEASE));
    puts("Batched read layouts matched single queries across overlaps, a gap and a view boundary.");
    return 0;
}

static int read_layout_batch_timing(void)
{
    enum { RANGES = 64, BYTES = 512, BATCHES = 16384 };
    static const char *const locality[] = {"Adjacent", "Alternating", "Dispersed", "Single"};
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    struct gameos_read_range ranges[RANGES];
    struct gameos_read_epoch epochs[RANGES];
    LARGE_INTEGER before, after, frequency;
    BYTE *data[RANGES];
    UINT32 i, pass, mode;

    EXPECT(call && QueryPerformanceFrequency(&frequency));
    for (i = 0; i < ARRAYSIZE(data); ++i)
        EXPECT((data[i] = VirtualAlloc(NULL, RANGES * BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    for (mode = 0; mode < ARRAYSIZE(locality); ++mode)
    {
        UINT32 count = mode == 3 ? 1 : RANGES;

        for (i = 0; i < count; ++i)
        {
            UINT32 view = mode >= 2 ? i : (i & 1) * mode;

            ranges[i] = (struct gameos_read_range){(UINT_PTR)(data[view] + i * BYTES), BYTES};
        }
        QueryPerformanceCounter(&before);
        for (pass = 0; pass < BATCHES; ++pass)
            EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, ranges, count * sizeof(*ranges), epochs, count * sizeof(*epochs)));
        QueryPerformanceCounter(&after);
        for (i = 0; i < count; ++i) EXPECT(ranges[i].readable == BYTES && read_epoch(&epochs[i]) == epochs[i].sequence);
        printf("%s view batches averaged %.3f us per batch\n", locality[mode],
                1000000.0 * (after.QuadPart - before.QuadPart) / (frequency.QuadPart * BATCHES));
    }
    for (i = 0; i < ARRAYSIZE(data); ++i) EXPECT(VirtualFree(data[i], 0, MEM_RELEASE));
    return 0;
}

static int read_layout_pair(bool timing)
{
    enum { WIDTH = 40 * 1024 * 1024 };
    graphics_call call = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    struct gameos_read_epoch epoch;
    struct gameos_read_range range;
    LARGE_INTEGER before, after, frequency;
    BYTE *data, *aligned, *right;
    DWORD old;
    UINT32 i;

    EXPECT(call && (data = VirtualAlloc(NULL, WIDTH + READ_REGION, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    aligned = (BYTE *)(((UINT_PTR)data + READ_REGION - 1) & ~(UINT_PTR)(READ_REGION - 1));
    right = aligned + READ_REGION;
    if (timing)
    {
        /* Enable ordinary stamps in both builds before testing writer cost. */
        range = (struct gameos_read_range){(UINT_PTR)right, PAGE};
        EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
        EXPECT(range.readable == PAGE && epoch.sequence);
    }
    range = (struct gameos_read_range){(UINT_PTR)(right - PAGE), 2 * PAGE};
    EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
    EXPECT(range.readable == 2 * PAGE);
    if (timing)
    {
        EXPECT(QueryPerformanceFrequency(&frequency));
        QueryPerformanceCounter(&before);
        for (i = 0; i < PASSES; ++i)
            EXPECT(VirtualProtect(right, PAGE, (i & 1) ? PAGE_READWRITE : PAGE_READONLY, &old));
        QueryPerformanceCounter(&after);
        printf("%u layout changes with pair stamps %s, %.3f ms total\n", PASSES, epoch.sequence ? "enabled" : "unavailable",
                1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);
    }
    else
    {
        EXPECT(epoch.sequence && read_epoch(&epoch) == epoch.sequence);
        EXPECT(VirtualProtect(right + READ_REGION, PAGE, PAGE_NOACCESS, &old));
        EXPECT(read_epoch(&epoch) == epoch.sequence);
        /* A wide range starting just beyond the pair may cross many regions.
         * Extending it back by one page must invalidate the pair. */
        EXPECT(VirtualProtect(right + READ_REGION, WIDTH - 2 * READ_REGION, PAGE_READONLY, &old));
        EXPECT(read_epoch(&epoch) == epoch.sequence);
        EXPECT(VirtualProtect(right + READ_REGION - PAGE, WIDTH - 2 * READ_REGION + PAGE, PAGE_READWRITE, &old));
        EXPECT(read_epoch(&epoch) != epoch.sequence);
        EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
        EXPECT(range.readable == 2 * PAGE && epoch.sequence && read_epoch(&epoch) == epoch.sequence);
        EXPECT(VirtualProtect(right, PAGE, PAGE_NOACCESS, &old));
        EXPECT(read_epoch(&epoch) != epoch.sequence);
        EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
        EXPECT(range.readable == PAGE && epoch.sequence && read_epoch(&epoch) == epoch.sequence);
        EXPECT(VirtualProtect(right - PAGE, PAGE, PAGE_NOACCESS, &old));
        EXPECT(read_epoch(&epoch) != epoch.sequence);
        EXPECT(VirtualProtect(right - PAGE, 2 * PAGE, PAGE_READWRITE, &old));
        EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
        EXPECT(range.readable == 2 * PAGE && epoch.sequence && read_epoch(&epoch) == epoch.sequence);
        EXPECT(VirtualProtect(aligned, WIDTH, PAGE_NOACCESS, &old));
        EXPECT(read_epoch(&epoch) != epoch.sequence);
        range.size = READ_REGION + 2 * PAGE;
        EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
        EXPECT(!range.readable && !epoch.sequence);
        range.size = 2 * PAGE;
        EXPECT(!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
        EXPECT(!range.readable && epoch.sequence && read_epoch(&epoch) == epoch.sequence);
        puts("pair stamp follows either region and wide changes, and skips unrelated regions");
    }
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    if (!timing) EXPECT(read_epoch(&epoch) != epoch.sequence);
    return 0;
}

static void *paged_host_view(const struct xs_desc_heap *heap, UINT32 slot)
{
    UINT32 page = heap->ring_pt[slot >> XS_DESC_PAGE_SHIFT];
    UINT32 index = (page << XS_DESC_PAGE_SHIFT) | (slot & ((1u << XS_DESC_PAGE_SHIFT) - 1));
    void *view;

    if (!page) return NULL;
    memcpy(&view, (const void *)(heap->host_cpu_start.ptr + (SIZE_T)index * heap->host_inc), sizeof(view));
    return view;
}

static int create_texture_token(HMODULE dll, struct xs_device *device, struct xs_resource **texture, UINT32 *token)
{
    const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_SHADER_RESOURCE_VIEW_DESC view = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM,
            .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Texture2D.MipLevels = 1};

    CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)texture));
    METHOD(device, 18, srv_fn)(device, *texture, &view, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)token});
    EXPECT(token[0] == XS_DESC_TOKEN_MAGIC && token[3]);
    return 0;
}

static int paged_texture_tables(HMODULE dll, struct xs_cmd_list *list, struct xs_desc_heap *heap,
        UINT32 base, UINT32 count, bool identity)
{
    const UINT32 page_size = 1u << XS_DESC_PAGE_SHIFT, first_page = base >> XS_DESC_PAGE_SHIFT;
    const UINT32 last_page = (base + count - 1) >> XS_DESC_PAGE_SHIFT;
    struct xs_device *device = heap->dev;
    D3D12_GPU_DESCRIPTOR_HANDLE table = {(UINT_PTR)heap->shadow_cpu + (SIZE_T)base * heap->xbox_inc};
    D3D12_CPU_DESCRIPTOR_HANDLE empty = {(UINT_PTR)heap->shadow_cpu};
    struct xs_resource *textures[2];
    UINT32 tokens[2][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)];
    struct xs_desc_entry *entries = heap->entries + base;
    set_table_fn set_table = bind_and_consume;
    copy_fn copy = METHOD(device, 24, copy_fn);
    LARGE_INTEGER before, after, frequency;
    UINT32 i, page;
    void *host_views[2];

    EXPECT(heap->ring_pt && QueryPerformanceFrequency(&frequency));
    for (i = 0; i < ARRAYSIZE(textures); ++i)
        if (create_texture_token(dll, device, &textures[i], tokens[i])) return 2;
    for (i = 0; i < count; ++i)
        memcpy(heap->shadow_cpu + (SIZE_T)(base + i) * heap->xbox_inc, tokens[0], sizeof(tokens[0]));
    set_table(list, 0, table);
    EXPECT(list->dbg_cmp_tbl_sync[0] == count && first_page != last_page);
    EXPECT(heap->ring_pt[first_page] && (heap->ring_pt[first_page] == first_page) == identity);
    EXPECT((host_views[0] = paged_host_view(heap, base)));
    for (i = 0; i < count; ++i) EXPECT(entries[i].kind == XS_DESC_SRV && entries[i].res == textures[0]);

    QueryPerformanceCounter(&before);
    for (i = 0; i < PASSES; ++i) set_table(list, 0, table);
    QueryPerformanceCounter(&after);
    printf("%u paged table binds of %u immutable textures, %.3f ms total\n", PASSES, count,
            1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);

    /* A new source token invalidates the table while its host pages remain resident. */
    memcpy((void *)table.ptr, tokens[1], sizeof(tokens[1]));
    set_table(list, 0, table);
    EXPECT(entries[0].kind == XS_DESC_SRV && entries[0].res == textures[1]);
    EXPECT((host_views[1] = paged_host_view(heap, base)) && host_views[1] != host_views[0]);
    set_table(list, 0, table);
    IUnknown_Release((IUnknown *)textures[0]);
    /* Bindless reads can reach the resident page without another table bind. */
    EXPECT(entries[0].res == textures[1] && paged_host_view(heap, base) == host_views[1]);
    for (i = 1; i < count; ++i)
        EXPECT(!entries[i].res && paged_host_view(heap, base + i) != host_views[0]);
    set_table(list, 0, table);
    EXPECT(entries[0].kind == XS_DESC_SRV && entries[0].res == textures[1]);
    for (i = 1; i < count; ++i)
        EXPECT(entries[i].kind == XS_DESC_EMPTY && entries[i].mirrored_src_gen == tokens[0][3]
                && paged_host_view(heap, base + i) != host_views[0]);

    /* Certify the replacement texture, then recycle its host pages without submitting the list. */
    for (i = 0; i < count; ++i)
        memcpy(heap->shadow_cpu + (SIZE_T)(base + i) * heap->xbox_inc, tokens[1], sizeof(tokens[1]));
    set_table(list, 0, table);
    device->dbg_present_count += 64;
    ++device->submit_epoch;
    for (page = last_page + 1; page <= last_page + XS_DESC_POOL_PAGES; ++page)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {empty.ptr + (SIZE_T)page * page_size * heap->xbox_inc};

        copy(device, 1, dst, empty, heap->desc.Type);
    }
    EXPECT(!!heap->ring_pt[first_page] == identity && !!heap->ring_pt[last_page] == identity);
    device->dbg_present_count += 64;
    ++device->submit_epoch;
    set_table(list, 0, table);
    EXPECT(heap->ring_pt[first_page] && heap->ring_pt[last_page] && !heap->pending_count);
    for (i = 0; i < count; ++i)
        EXPECT(entries[i].kind == XS_DESC_SRV && entries[i].res == textures[1]
                && entries[i].mirrored_src_gen == tokens[1][3] && paged_host_view(heap, base + i) == host_views[1]);
    CHECK(METHOD(list, 9, close_fn)(list));
    IUnknown_Release((IUnknown *)textures[1]);
    puts("Paged texture tables followed token replacement, texture retirement and host page reuse.");
    return 0;
}

static int submit_descriptor_list(struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        ID3D12Fence *fence, HANDLE done, UINT64 value)
{
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
    return 0;
}

struct root_worker
{
    struct xs_cmd_list *list;
    UINT64 va;
    HANDLE start;
};

static DWORD WINAPI bind_root_window(void *arg)
{
    struct root_worker *worker = arg;

    if (WaitForSingleObject(worker->start, 5000) != WAIT_OBJECT_0) return 1;
    METHOD(worker->list, 43, void (WINAPI *)(void *, UINT, UINT64))(worker->list, 0, worker->va);
    return 0;
}

/* Root SRVs carry an address but no length. A later binding can read
 * through the page that was bound first, including across pipeline types. */
static int root_window(HMODULE dll, struct xs_cmd_list *list, serialize_fn serialize)
{
    const D3D12_ROOT_PARAMETER param = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV};
    const D3D12_ROOT_SIGNATURE_DESC layout = {1, &param};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 2 * sizeof(UINT32),
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_device *device = list->dev;
    struct xs_cmd_queue *queue;
    struct xs_resource *res = NULL;
    ID3D12Resource *readback;
    ID3D12Fence *fence;
    ID3DBlob *blob;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);
    BYTE *data = VirtualAlloc(NULL, 2 * WIDTH, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    struct root_worker workers[THREADS];
    HANDLE start = CreateEventW(NULL, TRUE, FALSE, NULL), threads[THREADS];
    void *allocators[THREADS];
    UINT64 lo, hi, offset;
    UINT32 i, *values, mirrors = 0;
    DWORD old, status;
    void *root;

    EXPECT(data && done && start && !((UINT_PTR)data % WIDTH));
    EXPECT(VirtualProtect(data + PAGE, PAGE, PAGE_NOACCESS, &old));
    EXPECT(VirtualProtect(data + 2 * WIDTH - PAGE, PAGE, PAGE_NOACCESS, &old));
    lo = (UINT_PTR)data + 3 * PAGE + 48;
    hi = (UINT_PTR)data + WIDTH + 4 * PAGE + 16;
    CHECK(serialize(&layout, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
    CHECK(METHOD(device, 16, root_fn)(device, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), GUID_EXPORT(IID_ID3D12RootSignature), &root));
    ID3D10Blob_Release(blob);
    METHOD(list, 33, set_root_fn)(list, root);
    METHOD(list, 34, set_root_fn)(list, root);
    for (i = 0; i < THREADS; ++i)
    {
        CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocators[i]));
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocators[i], NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&workers[i].list));
        METHOD(workers[i].list, 33, set_root_fn)(workers[i].list, root);
        workers[i].va = hi + i * PAGE;
        workers[i].start = start;
        EXPECT((threads[i] = CreateThread(NULL, 0, bind_root_window, &workers[i], 0, NULL)));
    }
    EXPECT(SetEvent(start));
    EXPECT(WaitForMultipleObjects(THREADS, threads, TRUE, 10000) == WAIT_OBJECT_0);
    CloseHandle(start);
    METHOD(list, 43, void (WINAPI *)(void *, UINT, UINT64))(list, 0, hi);
    METHOD(list, 44, void (WINAPI *)(void *, UINT, UINT64))(list, 0, lo);
    for (i = 0; i < THREADS; ++i)
    {
        EXPECT(GetExitCodeThread(threads[i], &status) && !status);
        CloseHandle(threads[i]);
        EXPECT(workers[i].list->cmp_root_val[0] == list->cmp_root_val[0] + i * PAGE);
        CHECK(METHOD(workers[i].list, 9, close_fn)(workers[i].list));
        IUnknown_Release((IUnknown *)workers[i].list);
        IUnknown_Release((IUnknown *)allocators[i]);
    }
    for (i = 0; i < device->va_count; ++i)
    {
        const struct xs_va_node *node = &device->va_nodes[i];
        if (node->base <= hi + (THREADS - 1) * PAGE && node->base + node->size > lo) ++mirrors;
        if (lo >= node->base && lo - node->base < node->size) res = node->res;
    }
    EXPECT(mirrors == 1);
    EXPECT(res && res->host_res && res->host_va && res->xbox_va <= lo);
    offset = lo - res->xbox_va;
    EXPECT(res->xbox_va >= (UINT_PTR)data + 2 * PAGE);
    EXPECT(res->xbox_va + res->desc.Width <= (UINT_PTR)data + 2 * WIDTH - PAGE);
    EXPECT(list->gfx_root_val[0] == res->host_va + offset);
    EXPECT(offset + hi - lo + 2 * PAGE + sizeof(UINT32) <= res->desc.Width);
    EXPECT(list->gfx_root_val[0] + hi - lo == list->cmp_root_val[0]);

    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &heap, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, 0, res->host_res, offset, sizeof(UINT32));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, sizeof(UINT32),
            res->host_res, offset + hi - lo + 2 * PAGE, sizeof(UINT32));
    CHECK(METHOD(list, 9, close_fn)(list));
    *(UINT32 *)(UINT_PTR)lo = 0x13572468;
    *(UINT32 *)(UINT_PTR)(hi + 2 * PAGE) = 0x24681357;
    if (submit_descriptor_list(queue, list, fence, done, 1)) return 2;
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&values));
    EXPECT(values[0] == 0x13572468 && values[1] == 0x24681357);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(readback);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)root);
    CloseHandle(done);
    puts("Reverse-order compute and graphics SRVs share a bounded window with both late writes visible.");
    return 0;
}

static int snapshot_pressure(HMODULE dll, struct xs_cmd_list *list, serialize_fn serialize, bool pending)
{
    const D3D12_ROOT_PARAMETER param = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV};
    const D3D12_ROOT_SIGNATURE_DESC layout = {1, &param};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    enum { CAPACITY = 1024, STRIDE = 65536 };
    UINT count = pending ? 2 : CAPACITY, per_quarter = 0;
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = count * sizeof(UINT32),
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_device *device = list->dev;
    struct xs_cmd_queue *queue;
    ID3D12Resource *readback;
    ID3D12Fence *fence;
    ID3DBlob *blob;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);
    BYTE *data = VirtualAlloc(NULL, count * STRIDE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    UINT32 i, gen = 0, *values;
    UINT64 quarter = 0;
    void *root;

    EXPECT(data && done);
    CHECK(serialize(&layout, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
    CHECK(METHOD(device, 16, root_fn)(device, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), GUID_EXPORT(IID_ID3D12RootSignature), &root));
    ID3D10Blob_Release(blob);
    METHOD(list, 33, set_root_fn)(list, root);
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &heap, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    for (i = 0; i < count; ++i)
    {
        ID3D12Resource *src = NULL;
        UINT64 va, off;

        *(UINT32 *)(data + i * STRIDE) = i + 1;
        METHOD(list, 41, void (WINAPI *)(void *, UINT, UINT64))(list, 0, (UINT_PTR)(data + i * STRIDE));
        va = list->cmp_root_val[0];
        EXPECT(va && device->transient_buf && device->transient_fence);
        if (!i)
        {
            gen = device->transient_q_gen[0];
            if (pending)
            {
                /* Force a wrap with an outstanding submission in quarter zero. */
                device->transient_q_fence[0] = ++device->transient_fence_seq;
                device->transient_head = device->transient_size - 256;
            }
            else
            {
                UINT64 prefix = va - device->transient_gpu_va;

                /* Preserve the zero range at the front of quarter zero.
                 * The first snapshot follows it, including after wrap. */
                EXPECT(prefix < device->transient_size && !(prefix % STRIDE));
                quarter = prefix + 2 * STRIDE;
                EXPECT(quarter <= device->transient_size / 4);
                device->transient_size = 4 * quarter;
                /* The allocator never leaves its head exactly on a
                 * boundary. The last CBV must use overflow storage. */
                per_quarter = quarter / STRIDE - 1;
                EXPECT(per_quarter <= (CAPACITY - 2) / 3);
                count = 2 + 3 * per_quarter;
            }
        }
        off = va - device->transient_gpu_va;
        if (i + 1 < count)
        {
            EXPECT(off < device->transient_size);
            if (i) EXPECT(off == (1 + (i - 1) / per_quarter) * quarter + (i - 1) % per_quarter * STRIDE);
            else EXPECT(off < device->transient_size / 4);
            src = device->transient_buf;
        }
        else
        {
            struct xs_indirect_upload *page;
            if (pending)
            {
                CHECK(ID3D12Fence_Signal(device->transient_fence, device->transient_fence_seq));
                EXPECT(device->transient_q_gen[0] == gen);
            }
            for (page = list->alloc->indirect_uploads; page; page = page->next)
                if (va - page->va < page->size)
                {
                    off = va - page->va;
                    src = page->resource;
                    break;
                }
            EXPECT(src);
        }
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, i * sizeof(UINT32), src, off, sizeof(UINT32));
    }
    CHECK(METHOD(list, 9, close_fn)(list));
    for (i = 0; i < count; ++i) *(UINT32 *)(data + i * STRIDE) = 0xace00000 + i;
    if (submit_descriptor_list(queue, list, fence, done, 1)) return 2;
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&values));
    for (i = 0; i < count; ++i) EXPECT(values[i] == 0xace00000 + i);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(readback);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    CloseHandle(done);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    printf("%u root snapshots retained and refreshed across %s\n", count, pending ? "pending fence" : "ring pressure");
    return 0;
}

static int read_mirror_ranges(HMODULE dll, struct xs_cmd_list *list, const struct xs_desc_entry *entries,
        UINT32 count, UINT32 references)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = count * sizeof(UINT32),
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_device *device = list->dev;
    struct xs_cmd_queue *queue;
    ID3D12Resource *readback;
    ID3D12Fence *fence;
    UINT32 *values, i;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);

    EXPECT(done);
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &heap, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    for (i = 0; i < count; ++i)
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, i * sizeof(UINT32), device->transient_buf,
                entries[i].staged_host_va - device->transient_gpu_va, sizeof(UINT32));
    CHECK(METHOD(list, 9, close_fn)(list));
    for (i = 0; i < count; ++i) *(UINT32 *)(UINT_PTR)entries[i].gpu_va = 0x515a0000 + i;
    if (submit_descriptor_list(queue, list, fence, done, 1)) return 2;
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&values));
    for (i = 0; i < count; ++i)
    {
        if (values[i] != 0x515a0000 + i)
            fprintf(stderr, "Mirror %u after Close returned %#x, expected %#x\n", i, values[i], 0x515a0000 + i);
        EXPECT(values[i] == 0x515a0000 + i);
    }
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(readback);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    CloseHandle(done);
    printf("%u mirror ranges refreshed after Close and matched fenced readback\n", count);
    EXPECT(list->sref_count == references);
    return 0;
}

/* Stop a live descriptor refresh in its completed-epoch query, after
 * lookup and comparison but before it reacquires the publication lock.
 * A second, idle queue supplies the timing probe, never the GPU wait. */
struct mirror_gate
{
    ID3D12Fence iface;
    HANDLE entered, resume;
    struct xs_desc_heap *heap;
    DWORD worker;
    LONG samples;
    BOOL timed_out;
};

static UINT64 WINAPI mirror_completed(ID3D12Fence *iface)
{
    struct mirror_gate *gate = CONTAINING_RECORD(iface, struct mirror_gate, iface);

    if (GetCurrentThreadId() == gate->worker && InterlockedIncrement(&gate->samples) == 1)
    {
        SetEvent(gate->entered);
        gate->timed_out = WaitForSingleObject(gate->resume, 5000) != WAIT_OBJECT_0;
    }
    return 1;
}

static DWORD WINAPI copy_mirror_descriptor(void *arg)
{
    struct mirror_gate *gate = arg;
    struct xs_desc_heap *heap = gate->heap;
    D3D12_CPU_DESCRIPTOR_HANDLE src = {(SIZE_T)heap->shadow_cpu}, dst = {src.ptr + 2 * heap->xbox_inc};

    gate->worker = GetCurrentThreadId();
    METHOD(heap->dev, 24, copy_fn)(heap->dev, 2, dst, src, heap->desc.Type);
    return 0;
}

static int check_mirror_holes(HMODULE dll, struct xs_cmd_list *list, struct xs_desc_heap *heap,
        D3D12_GPU_DESCRIPTOR_HANDLE table, UINT mode)
{
    enum { SPAN = 4 * 1024 * 1024 };
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = mode == 1 ? 4 * SPAN : 2 * SPAN,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_device *device = list->dev;
    struct xs_cmd_queue *queue;
    ID3D12Resource *result;
    ID3D12Fence *fence;
    BYTE *data, *actual, *expected;
    DWORD protect;
    UINT64 offsets[2];
    HANDLE done;
    UINT i, pass, count = mode == 2 ? 4 : mode == 4 ? 6 : mode == 5 ? 13 : 1;
    UINT bytes = mode == 1 ? 4 * SPAN : 2 * SPAN;

    EXPECT((done = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &props, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    EXPECT((data = VirtualAlloc(NULL, 2 * SPAN,
            MEM_RESERVE | MEM_COMMIT | (mode == 5 ? MEM_WRITE_WATCH : 0), PAGE_READWRITE)));
    EXPECT((expected = calloc(1, bytes)));

    /* An unrelated upload immediately after the reserved zero range must
     * never be visible through any byte of the inaccessible source. */
    memset(data, 0x7d, SPAN);
    memset(expected, 0x7d, SPAN);
    memset(data + SPAN, 0x51, SPAN);
    if (mode == 3)
    {
        memcpy(expected + SPAN, data + SPAN, SPAN);
        memset(expected + SPAN + PAGE, 0, PAGE);
        EXPECT(VirtualProtect(data + SPAN + PAGE, PAGE, PAGE_NOACCESS, &protect));
    }
    else if (mode >= 4) memcpy(expected + SPAN, data + SPAN, SPAN);
    else EXPECT(VirtualProtect(data + SPAN, SPAN, PAGE_NOACCESS, &protect));
    for (i = 0; i < 2; ++i)
        write_srv(heap, i, (UINT_PTR)(data + i * SPAN), SPAN);
    bind_and_consume(list, 0, table);
    for (i = 0; i < 2; ++i)
    {
        const struct xs_desc_entry *entry = &heap->entries[i];

        offsets[i] = entry->staged_host_va - device->transient_gpu_va;
        EXPECT(entry->staged_host_sz == SPAN && offsets[i] <= device->transient_size - SPAN);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, i * SPAN,
                device->transient_buf, offsets[i], SPAN);
    }
    if (mode == 1)
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, 2 * SPAN,
                device->transient_buf, 0, 2 * SPAN);
    CHECK(METHOD(list, 9, close_fn)(list));
    for (pass = 1; pass <= count; ++pass)
    {
        if (mode == 2)
        {
            EXPECT(VirtualProtect(data + SPAN, SPAN, PAGE_READWRITE, &protect));
            memset(data + SPAN, 0x40 + pass, SPAN);
            memcpy(expected + SPAN, data + SPAN, SPAN);
        }
        if (mode == 4)
        {
            BYTE *view = data + SPAN, *out = expected + SPAN;

            if (pass == 1)
            {
                EXPECT(VirtualProtect(view, PAGE, PAGE_READWRITE | PAGE_GUARD, &protect));
                EXPECT(VirtualFree(view + 2 * PAGE, PAGE, MEM_DECOMMIT));
                EXPECT(VirtualProtect(view + 4 * PAGE, PAGE, PAGE_NOACCESS, &protect));
                memset(out, 0, PAGE);
                memset(out + 2 * PAGE, 0, PAGE);
                memset(out + 4 * PAGE, 0, PAGE);
            }
            else if (pass == 2)
                out[SPAN - 1] = view[SPAN - 1] = 0xc3;
            else if (pass == 3)
            {
                /* A wholly hidden allocation retains the last visible image. */
                EXPECT(VirtualAlloc(view + 2 * PAGE, PAGE, MEM_COMMIT, PAGE_READWRITE));
                EXPECT(VirtualProtect(view, SPAN, PAGE_NOACCESS, &protect));
            }
            else if (pass == 4)
            {
                EXPECT(VirtualProtect(view, SPAN, PAGE_READWRITE, &protect));
                memset(view, 0x9b, SPAN);
                memcpy(out, view, SPAN);
            }
            else if (pass == 5)
            {
                EXPECT(VirtualProtect(view + PAGE, PAGE, PAGE_NOACCESS, &protect));
                memset(out + PAGE, 0, PAGE);
                out[3 * PAGE] = view[3 * PAGE] = 0xa2;
            }
            else
            {
                /* Return to the exact recording-time bytes after a refresh. */
                EXPECT(VirtualProtect(view, SPAN, PAGE_READWRITE, &protect));
                memset(view, 0x51, SPAN);
                memcpy(out, view, SPAN);
            }
        }
        if (mode == 5)
        {
            /* Replay one closed list. Another consumer can collect some
             * or all writes before these same addresses are checked again. */
            if (pass == 1) EXPECT(!ResetWriteWatch(data, bytes));
            if (pass >= 3 && pass <= 10)
            {
                UINT at = (pass - 3) * (SPAN / 4) + (pass & 1 ? 65535 : 0);
                BYTE *page = data + (at & ~(PAGE - 1));

                expected[at] = data[at] = pass;
                expected[at + 1] = data[at + 1] = 2 * pass;
                if (pass & 1) EXPECT(!ResetWriteWatch(page, PAGE));
            }
            if (pass == 11)
            {
                expected[0] = data[0] = 7;
                expected[bytes - 1] = data[bytes - 1] = 8;
                EXPECT(!ResetWriteWatch(data, bytes));
            }
            if (pass == 12)
            {
                EXPECT(VirtualFree(data, 0, MEM_RELEASE));
                EXPECT(VirtualAlloc(data, bytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE) == data);
                memset(expected, 0, bytes);
            }
        }
        if (submit_descriptor_list(queue, list, fence, done, pass)) return 2;
        if (mode == 4 && pass <= 2)
        {
            MEMORY_BASIC_INFORMATION mbi;
            EXPECT(VirtualQuery(data + SPAN, &mbi, sizeof(mbi)) && (mbi.Protect & PAGE_GUARD));
        }
        CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&actual));
        for (i = 0; i < bytes && actual[i] == expected[i]; ++i) {}
        if (i != bytes)
            fprintf(stderr, "Pass %u view %u at %u returned %#x, expected %#x (offsets %I64u/%I64u).\n",
                    pass, i / SPAN, i % SPAN, actual[i], expected[i], offsets[0], offsets[1]);
        ID3D12Resource_Unmap(result, 0, NULL);
        EXPECT(i == bytes);
    }
    if (mode == 5) printf("Fenced private views matched all bytes on %u submission(s).\n", pass - 1);
    else printf("Fenced views with inaccessible memory matched all bytes on %u submission(s).\n", pass - 1);
    free(expected);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    CloseHandle(done);
    ID3D12Resource_Release(result);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    return 0;
}

static int check_mirror_handoff(HMODULE dll, struct xs_cmd_list *list, struct xs_desc_heap *heap,
        D3D12_GPU_DESCRIPTOR_HANDLE table, UINT32 bytes)
{
    static const ID3D12FenceVtbl probe_vtbl = {.GetCompletedValue = mirror_completed};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_DESCRIPTOR_HEAP_DESC cpu = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = sizeof(UINT32),
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    const UINT32 first = 0x11223344, next = 0x55667788;
    struct mirror_gate gate = {.iface.lpVtbl = &probe_vtbl};
    struct xs_device *device = list->dev;
    struct xs_cmd_queue *queue, *idle;
    ID3D12Fence *fence, *block, *saved;
    struct xs_stage_ent *slot;
    ID3D12Resource *readback;
    HANDLE done, thread;
    DWORD stopped, joined;
    UINT32 *data, *mapped, held, after;
    UINT64 off, prior, submitted, completed;
    HRESULT wait_hr = E_FAIL;

    EXPECT((done = CreateEventW(NULL, FALSE, FALSE, NULL)));
    EXPECT((gate.entered = CreateEventW(NULL, FALSE, FALSE, NULL)));
    EXPECT((gate.resume = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&idle));
    CHECK(METHOD(device, 14, heap_fn)(device, &cpu, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&gate.heap));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateFence(device->host_dev, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&block));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &props, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    EXPECT((data = VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    *data = first;
    write_srv(heap, 0, (UINT_PTR)data, bytes);
    bind_and_consume(list, 0, table);
    EXPECT(list->sref_count == 1 && list->sref[0].key_va == (UINT_PTR)data);
    off = heap->entries[0].staged_host_va - device->transient_gpu_va;
    EXPECT(off < device->transient_size && off == list->sref[0].ring_off);
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, 0, device->transient_buf, off, sizeof(UINT32));
    CHECK(METHOD(list, 9, close_fn)(list));
    if (submit_descriptor_list(queue, list, fence, done, 1)) return 2;
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&mapped));
    EXPECT(*mapped == first);
    *mapped = 0; /* A missed second execution must not pass on old readback data. */
    ID3D12Resource_Unmap(readback, 0, NULL);
    slot = device->stage_ents + list->sref[0].ent;
    prior = slot->sync_epoch;
    EXPECT(prior && prior <= ID3D12Fence_GetCompletedValue(queue->epoch_fence));
    EXPECT(idle != queue && !idle->epoch_last);
    /* Copy on a separate CPU heap so the handoff can use the list's
     * shader-visible heap independently of the refresh being tested. */
    write_srv(gate.heap, 0, (UINT_PTR)data, bytes);
    *data = next;
    AcquireSRWLockExclusive(&device->epoch_queues_lock);
    saved = idle->epoch_fence;
    idle->epoch_fence = &gate.iface;
    idle->epoch_last = 1;
    ReleaseSRWLockExclusive(&device->epoch_queues_lock);
    thread = CreateThread(NULL, 0, copy_mirror_descriptor, &gate, 0, NULL);
    stopped = thread ? WaitForSingleObject(gate.entered, 5000) : WAIT_FAILED;
    if (stopped == WAIT_OBJECT_0)
    {
        /* Reserve the same, unchanged bytes for another real submission.
         * Its GPU read cannot execute until the CPU refresh has returned. */
        *data = first;
        wait_hr = ID3D12CommandQueue_Wait(queue->host_queue, block, 1);
        if (SUCCEEDED(wait_hr)) METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        *data = next;
    }
    submitted = queue->epoch_last;
    SetEvent(gate.resume);
    joined = thread ? WaitForSingleObject(thread, 5000) : WAIT_FAILED;
    completed = ID3D12Fence_GetCompletedValue(queue->epoch_fence);
    CHECK(ID3D12Fence_Signal(block, 1));
    AcquireSRWLockExclusive(&device->epoch_queues_lock);
    idle->epoch_fence = saved;
    idle->epoch_last = 0;
    ReleaseSRWLockExclusive(&device->epoch_queues_lock);
    EXPECT(stopped == WAIT_OBJECT_0 && joined == WAIT_OBJECT_0 && !gate.timed_out);
    CHECK(wait_hr);
    EXPECT(submitted > prior && completed < submitted && slot->sync_epoch > prior);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 2));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 2, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&mapped));
    held = *mapped;
    ID3D12Resource_Unmap(readback, 0, NULL);
    if (submit_descriptor_list(queue, list, fence, done, 3)) return 2;
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&mapped));
    after = *mapped;
    ID3D12Resource_Unmap(readback, 0, NULL);
    printf("Handoff of %u bytes returned %#x before the update and %#x after it.\n", bytes, held, after);
    EXPECT(held == first && after == next);
    CloseHandle(thread);
    CloseHandle(gate.resume);
    CloseHandle(gate.entered);
    CloseHandle(done);
    ID3D12Resource_Release(readback);
    ID3D12Fence_Release(block);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)gate.heap);
    IUnknown_Release((IUnknown *)idle);
    IUnknown_Release((IUnknown *)queue);
    VirtualFree(data, 0, MEM_RELEASE);
    return 0;
}

static int check_mirror_density(HMODULE dll, struct xs_cmd_list *list, struct xs_desc_heap *heap,
        D3D12_GPU_DESCRIPTOR_HANDLE table)
{
    /* A 512 MiB ring can hold almost two million 256-byte slots. Keep
     * one recording live across the old one-million-entry limit. */
    enum { BOUNDARY = 1u << 20, COUNT = BOUNDARY + SLOTS };
    static const UINT indices[] = {0, BOUNDARY - 2, BOUNDARY - 1, COUNT - 1};
    struct xs_desc_entry saved[ARRAYSIZE(indices)];
    struct xs_device *device = list->dev;
    BYTE *data;
    UINT i, j;
    int ret;

    EXPECT((data = VirtualAlloc(NULL, COUNT * RECORD, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    for (i = 0; i < COUNT; i += SLOTS)
    {
        for (j = 0; j < SLOTS; ++j)
            write_srv(heap, j, (UINT_PTR)(data + (i + j) * RECORD), RECORD);
        bind_and_consume(list, 0, table);
        for (j = 0; j < ARRAYSIZE(indices); ++j)
        {
            if (indices[j] < i || indices[j] >= i + SLOTS) continue;
            saved[j] = heap->entries[indices[j] - i];
            EXPECT(saved[j].gpu_va == (UINT_PTR)(data + indices[j] * RECORD));
            EXPECT(saved[j].staged_host_va - device->transient_gpu_va < device->transient_size);
        }
    }
    printf("Dense mirrors %u recorded, %u references, %u committed entries\n",
            COUNT, list->sref_count, device->stage_ent_commit);
    ret = read_mirror_ranges(dll, list, saved, ARRAYSIZE(indices), COUNT);
    VirtualFree(data, 0, MEM_RELEASE);
    return ret;
}

static CONST_VTBL ID3D12Device2Vtbl *spill_host;
static ID3D12Resource *spill_buffers[SLOTS];
static UINT spill_count, reserve_attempts, fail_reserve;
static bool reserving;

/* Collect the backing allocations independently of the XS mirror index. */
static HRESULT WINAPI capture_spill(ID3D12Device2 *iface, const D3D12_HEAP_PROPERTIES *props,
        D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE *clear, REFIID iid, void **out)
{
    bool upload = props->Type == D3D12_HEAP_TYPE_UPLOAD && desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    bool reserve = reserving && upload && desc->Width == (16u << 20);
    HRESULT hr;

    if (reserve && ++reserve_attempts == fail_reserve)
    {
        if (out) *out = NULL;
        return E_OUTOFMEMORY;
    }
    hr = spill_host->CreateCommittedResource(iface, props, flags, desc, state, clear, iid, out);
    if (SUCCEEDED(hr) && out && *out && upload && (!reserving || reserve) && spill_count < ARRAYSIZE(spill_buffers))
    {
        spill_buffers[spill_count++] = *out;
        ID3D12Resource_AddRef((ID3D12Resource *)*out);
    }
    return hr;
}

static int check_mirror_spills(HMODULE dll, struct xs_cmd_list *list, struct xs_desc_heap *heap,
        D3D12_GPU_DESCRIPTOR_HANDLE table, struct xs_resource *native)
{
    enum { SPILLS = SLOTS / 2 };
    const UINT QUARTER = (getenv("XS_TEST_MIRROR_LARGE") ? 8 : 4) * WIDTH;
    const UINT EXTENT = QUARTER - WIDTH;
    const char *expected = getenv("XS_TEST_MIRROR_BLOCKS"), *fail = getenv("XS_TEST_MIRROR_FAIL");
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = SPILLS * EXTENT,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_device *device = list->dev;
    struct xs_desc_entry *entries = heap->entries;
    ID3D12Device2Vtbl vtbl = *device->host_dev->lpVtbl;
    struct xs_cmd_queue *queue;
    ID3D12Resource *result;
    ID3D12Fence *fence;
    HANDLE done;
    BYTE *data = VirtualAlloc(NULL, EXTENT + SLOTS * PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    UINT64 addresses[SPILLS];
    UINT i, j, pass, reserved;
    BYTE *mapped;

    EXPECT(data);
    EXPECT((done = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &props, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    spill_host = device->host_dev->lpVtbl;
    vtbl.CreateCommittedResource = capture_spill;
    if (fail) fail_reserve = strtoul(fail, NULL, 10);
    reserving = true;
    device->host_dev->lpVtbl = &vtbl;
    write_srv(heap, 0, (UINT_PTR)data, 256);
    bind_and_consume(list, 0, table);
    device->host_dev->lpVtbl = spill_host;
    reserving = false;
    reserved = spill_count;
    if (expected) EXPECT(reserved == strtoul(expected, NULL, 10));
    if (fail_reserve) EXPECT(reserve_attempts == fail_reserve);
    EXPECT(device->transient_size >= 4 * QUARTER);
    device->transient_size = 4 * QUARTER;

    /* A pin in the middle of each quarter forces every larger view
     * outside the ring. Leave native SRVs interleaved with these views. */
    for (i = 0; i < 4; ++i)
    {
        device->transient_head = i * QUARTER + QUARTER / 2;
        write_srv(heap, 0, (UINT_PTR)data + (i + 1) * PAGE, 256);
        bind_and_consume(list, 0, table);
        EXPECT(entries[0].staged_host_va == device->transient_gpu_va + i * QUARTER + QUARTER / 2);
    }
    for (i = 0; i < SPILLS; ++i)
        write_srv(heap, 2 * i, (UINT_PTR)data + i * PAGE, EXTENT);
    device->host_dev->lpVtbl = &vtbl;
    bind_and_consume(list, 0, table);
    device->host_dev->lpVtbl = spill_host;
    if (reserved >= (EXTENT > 3 * WIDTH ? 2 : 1)) EXPECT(spill_count == reserved);
    else EXPECT(spill_count > reserved);
    for (i = 0; i < SPILLS; ++i)
    {
        addresses[i] = entries[2 * i].staged_host_va;
        EXPECT(addresses[i] && addresses[i] - device->transient_gpu_va >= device->transient_size);
        EXPECT(entries[2 * i].staged_host_sz == EXTENT);
        for (j = 0; j < i; ++j) EXPECT(addresses[i] != addresses[j]);
        write_srv(heap, 2 * i, (UINT_PTR)data + (SPILLS - 1 - i) * PAGE, EXTENT);
    }
    bind_and_consume(list, 0, table);
    for (i = 0; i < SPILLS; ++i)
    {
        EXPECT(entries[2 * i].staged_host_va == addresses[SPILLS - 1 - i]);
        EXPECT(entries[2 * i].staged_host_sz == EXTENT);
        EXPECT(entries[2 * i + 1].staged_host_va == native->host_va + 64 * (2 * i + 1));
        for (j = 0; j < spill_count; ++j)
        {
            UINT64 base = ID3D12Resource_GetGPUVirtualAddress(spill_buffers[j]);
            UINT64 width = ID3D12Resource_GetDesc(spill_buffers[j]).Width;

            if (addresses[i] < base || width < EXTENT || addresses[i] - base > width - EXTENT) continue;
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, i * EXTENT,
                    spill_buffers[j], addresses[i] - base, EXTENT);
            break;
        }
        EXPECT(j < spill_count);
    }
    CHECK(METHOD(list, 9, close_fn)(list));
    /* Each page changes after Close and again between executions. Adjacent
     * mirrors overlap in guest memory and must refresh independently. */
    for (pass = 1; pass <= 2; ++pass)
    {
        for (i = 0; i < EXTENT + SLOTS * PAGE; ++i)
            data[i] = (BYTE)(pass * 43 + i / PAGE + i * 7);
        EXPECT(!submit_descriptor_list(queue, list, fence, done, pass));
        CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&mapped));
        for (i = 0; i < SPILLS; ++i)
            EXPECT(!memcmp(mapped + i * EXTENT, data + i * PAGE, EXTENT));
        ID3D12Resource_Unmap(result, 0, NULL);
    }
    for (i = 0; i < spill_count; ++i) ID3D12Resource_Release(spill_buffers[i]);
    ID3D12Resource_Release(result);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    CloseHandle(done);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    printf("Rebound and refreshed %u overflow mirrors alongside native SRVs. Upload buffers %u (%u reserved).\n",
            SPILLS, spill_count, reserved);
    return 0;
}

static int check_submit_layout(HMODULE dll, struct xs_cmd_list *list, struct xs_desc_heap *heap,
        void *allocator, void *root, bool churn, bool wide, bool writes, bool split, bool fault, bool mixed)
{
    enum { WARMUP = 8, RUNS = 64, DIRTY_STRIDE = 8, ROTATING_SLOT = 13 };
    const UINT32 spacing = wide ? PAGE : 1024, size = wide ? PAGE : 512;
    const UINT32 slots[] = {0, SUBMIT_MIRRORS / 2, SUBMIT_MIRRORS - 1, ROTATING_SLOT};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES readback_heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = sizeof(slots),
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_device *device = list->dev;
    struct xs_cmd_list *lists[SUBMIT_MIRRORS / SUBMIT_LIST_MIRRORS];
    struct xs_cmd_list *ordered[ARRAYSIZE(lists)];
    const UINT32 list_count = split ? ARRAYSIZE(lists) : 1;
    const UINT32 mirrors_per_list = SUBMIT_MIRRORS / list_count;
    const UINT32 mirrors_per_bind = split ? SUBMIT_LIST_MIRRORS : SLOTS;
    struct xs_cmd_queue *queue;
    ID3D12Resource *result;
    ID3D12Fence *fence;
    struct xs_stage_ent *fault_entry = NULL;
    BYTE *data, *allocation;
    UINT32 i, l, pass, expected[ARRAYSIZE(slots)] = {0}, *values;
    LARGE_INTEGER before, after, frequency;
    UINT64 ticks = 0;
    DWORD old_protection;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);

    EXPECT(done && QueryPerformanceFrequency(&frequency));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &readback_heap, 0, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    EXPECT((allocation = VirtualAlloc(NULL, SUBMIT_MIRRORS * spacing + READ_REGION,
            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    data = (BYTE *)(((UINT_PTR)allocation + READ_REGION - 1) & ~(UINT_PTR)(READ_REGION - 1));
    for (i = 0; i < SUBMIT_MIRRORS; ++i)
        write_srv(heap, i, (UINT_PTR)(data + i * spacing), size);
    lists[0] = list;
    for (l = 0; l < list_count; ++l)
    {
        UINT32 first = l * mirrors_per_list, end = first + mirrors_per_list;
        const UINT32 overlap = split && churn && l ? 8 : 0;

        if (l)
        {
            CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
                    GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&lists[l]));
            METHOD(lists[l], 32, set_heaps_fn)(lists[l], 1, (void *const *)&heap);
            METHOD(lists[l], 33, set_root_fn)(lists[l], root);
        }
        for (i = first; i < end; i += mirrors_per_bind)
        {
            D3D12_GPU_DESCRIPTOR_HANDLE table = {(UINT_PTR)heap->shadow_cpu + (SIZE_T)i * heap->xbox_inc};

            bind_and_consume(lists[l], 0, table);
            if (overlap)
            {
                table.ptr -= overlap * heap->xbox_inc;
                bind_and_consume(lists[l], 0, table);
            }
        }
        EXPECT(lists[l]->sref_count == mirrors_per_list + overlap);
        for (i = 0; i < ARRAYSIZE(slots); ++i)
        {
            UINT64 offset;

            if (slots[i] < first || slots[i] >= end) continue;
            offset = heap->entries[slots[i]].staged_host_va - device->transient_gpu_va;
            EXPECT(offset >= PAGE && offset < device->transient_size - sizeof(UINT32));
            ID3D12GraphicsCommandList6_CopyBufferRegion(lists[l]->host_cl, result, i * sizeof(UINT32),
                    device->transient_buf, offset + size - sizeof(UINT32), sizeof(UINT32));
        }
        CHECK(METHOD(lists[l], 9, close_fn)(lists[l]));
    }
    /* Put references from both layout regions in the same comparison
     * window while protection changes invalidate only the first region. */
    for (l = 0; l < list_count; ++l)
        ordered[l] = lists[mixed ? l / 2 + (l % 2) * (list_count / 2) : l];
    if (fault)
    {
        UINT64 address = (UINT_PTR)(data + ROTATING_SLOT * spacing);

        for (i = 0; i < list->sref_count && list->sref[i].key_va != address; ++i) ;
        EXPECT(i < list->sref_count);
        fault_entry = &device->stage_ents[list->sref[i].ent];
    }
    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&values));
    for (pass = 0; pass < WARMUP + RUNS; ++pass)
    {
        bool protect = (churn || pass >= WARMUP + RUNS - 2) && !(pass & 1);
        bool force_fault = fault_entry && pass == WARMUP;
        LONG previous_faults = device->stage_n_fault;

        if (writes)
            for (i = pass % DIRTY_STRIDE; i < SUBMIT_MIRRORS; i += DIRTY_STRIDE)
                *(UINT32 *)(data + i * spacing + size - sizeof(UINT32)) = 0x81000000u + pass;
        if (writes && pass % DIRTY_STRIDE == ROTATING_SLOT % DIRTY_STRIDE)
            expected[ARRAYSIZE(slots) - 1] = 0x81000000u + pass;
        for (i = 0; i < ARRAYSIZE(slots) - 1; ++i)
        {
            UINT32 marker = 0x79100000u + pass * ARRAYSIZE(slots) + i;

            *(UINT32 *)(data + slots[i] * spacing + size - sizeof(UINT32)) = marker;
            if (i || !protect) expected[i] = marker;
        }
        if (protect) EXPECT(VirtualProtect(data, PAGE, PAGE_NOACCESS, &old_protection));
        if (mixed && pass == WARMUP)
        {
            const struct gameos_read_epoch *left = &device->stage_ents[ordered[0]->sref[0].ent].read_epoch;
            const struct gameos_read_epoch *right = &device->stage_ents[ordered[1]->sref[0].ent].read_epoch;

            EXPECT(protect && left->sequence && read_epoch(left) != left->sequence
                    && right->sequence && read_epoch(right) == right->sequence);
        }
        if (fault_entry)
        {
            BYTE *source = data + ROTATING_SLOT * spacing;
            UINT32 marker = 0x81000000u + pass;

            *(UINT32 *)(source + size - sizeof(marker)) = marker;
            if (force_fault)
            {
                graphics_call query = (graphics_call)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
                struct gameos_read_range range = {(UINT_PTR)source, size};
                struct gameos_read_epoch epoch = {0};

                EXPECT(query && VirtualProtect(source, size, PAGE_NOACCESS, &old_protection));
                EXPECT(!query(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch)));
                EXPECT(epoch.sequence && !range.readable && fault_entry->hashed && fault_entry->readable == size);
                /* Force the read to see a formerly readable layout. This
                 * models a page being revoked after a stamp is checked. */
                fault_entry->read_epoch = epoch;
            }
            else expected[ARRAYSIZE(slots) - 1] = marker;
        }
        QueryPerformanceCounter(&before);
        METHOD(queue, 10, submit_fn)(queue, list_count, (void **)ordered);
        QueryPerformanceCounter(&after);
        if (pass >= WARMUP) ticks += after.QuadPart - before.QuadPart;
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        EXPECT(!memcmp(values, expected, sizeof(expected)));
        if (force_fault)
        {
            EXPECT(device->stage_n_fault > previous_faults);
            EXPECT(VirtualProtect(data + ROTATING_SLOT * spacing, size, old_protection, &old_protection));
        }
        if (protect) EXPECT(VirtualProtect(data, PAGE, old_protection, &old_protection));
    }
    printf("%u mirrors of %u bytes across %u lists averaged %.3f ms per CPU submit with fenced layout readback\n",
            SUBMIT_MIRRORS, size, list_count, 1000.0 * ticks / (frequency.QuadPart * RUNS));
    if (fault) puts("A fault in the mirror comparison preserved the old bytes and refreshed after access returned.");
    for (l = 1; l < list_count; ++l) IUnknown_Release((IUnknown *)lists[l]);
    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    VirtualFree(allocation, 0, MEM_RELEASE);
    CloseHandle(done);
    return 0;
}

static int paged_submit_reuse(HMODULE dll, struct xs_cmd_list *list, struct xs_desc_heap *heap,
        void *allocator, UINT32 base, bool guarded, bool cleared)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const UINT32 page_size = 1u << XS_DESC_PAGE_SHIFT, target_page = base >> XS_DESC_PAGE_SHIFT;
    const UINT32 first = target_page * page_size, other = first + PAGE / heap->xbox_inc;
    struct xs_device *device = heap->dev;
    D3D12_CPU_DESCRIPTOR_HANDLE empty = {(SIZE_T)heap->shadow_cpu};
    D3D12_CPU_DESCRIPTOR_HANDLE dst = {empty.ptr + (SIZE_T)first * heap->xbox_inc};
    D3D12_CPU_DESCRIPTOR_HANDLE other_dst = {dst.ptr + PAGE};
    D3D12_GPU_DESCRIPTOR_HANDLE table = {dst.ptr};
    UINT32 tokens[2][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)];
    struct xs_resource *textures[2];
    struct xs_cmd_queue *queue;
    ID3D12Fence *fence;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);
    copy_fn copy = METHOD(device, 24, copy_fn);
    ULONG_PTR dirty = 2;
    DWORD granularity, old_protection;
    void *dirty_pages[2], *neighbour;
    UINT32 i;

    EXPECT(done && heap->shadow_watch_active && heap->ring_pt);
    for (i = 0; i < ARRAYSIZE(textures); ++i)
        if (create_texture_token(dll, device, &textures[i], tokens[i])) return 2;
    memcpy((void *)dst.ptr, tokens[0], sizeof(tokens[0]));
    memcpy(heap->shadow_cpu + (SIZE_T)other * heap->xbox_inc, tokens[0], sizeof(tokens[0]));
    bind_and_consume(list, 0, table);
    table.ptr += PAGE;
    bind_and_consume(list, 0, table);
    EXPECT((neighbour = paged_host_view(heap, other)) && heap->entries[other].res == textures[0]);
    EXPECT(!GetWriteWatch(WRITE_WATCH_FLAG_RESET, (void *)dst.ptr, 2 * PAGE, dirty_pages, &dirty, &granularity));
    CHECK(METHOD(list, 9, close_fn)(list));

    /* Exercise publication by the heap scan. Submitting the recording
     * used to populate the page would remap it as a bound table first. */
    CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    CHECK(METHOD(list, 9, close_fn)(list));

    device->dbg_present_count += 64;
    ++device->submit_epoch;
    for (i = target_page + 1; i <= target_page + XS_DESC_POOL_PAGES; ++i)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE pressure = {empty.ptr + (SIZE_T)i * page_size * heap->xbox_inc};

        copy(device, 1, pressure, empty, heap->desc.Type);
    }
    EXPECT(!heap->ring_pt[target_page]);
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    if (submit_descriptor_list(queue, list, fence, done, 1)) return 2;
    EXPECT(!heap->ring_pt[target_page]);
    device->dbg_present_count += 64;
    ++device->submit_epoch;
    if (cleared)
    {
        EXPECT(heap->entries[other].kind == XS_DESC_SRV);
        memset((void *)dst.ptr, 0, 2 * PAGE);
    }
    if (guarded)
        EXPECT(VirtualProtect((void *)other_dst.ptr, PAGE, PAGE_READWRITE | PAGE_GUARD, &old_protection));
    copy(device, 1, dst, cleared ? empty : (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)tokens[1]}, heap->desc.Type);
    EXPECT(!!heap->ring_pt[target_page] == cleared);
    if (submit_descriptor_list(queue, list, fence, done, 2)) return 2;
    EXPECT(heap->ring_pt[target_page] && !heap->pending_count);
    EXPECT(cleared ? heap->entries[first].kind == XS_DESC_EMPTY : heap->entries[first].res == textures[1]);
    if (cleared)
    {
        EXPECT(heap->entries[other].kind == XS_DESC_EMPTY && paged_host_view(heap, other) != neighbour);
        puts("A remapped zero page cleared metadata from its previous publication.");
    }
    else if (guarded)
    {
        MEMORY_BASIC_INFORMATION layout;

        EXPECT(paged_host_view(heap, other) != neighbour);
        EXPECT(VirtualQuery((void *)other_dst.ptr, &layout, sizeof(layout)) == sizeof(layout)
                && (layout.Protect & PAGE_GUARD));
        EXPECT(VirtualProtect((void *)other_dst.ptr, PAGE, old_protection, &old_protection));
        copy(device, 1, other_dst, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)tokens[0]}, heap->desc.Type);
        if (submit_descriptor_list(queue, list, fence, done, 3)) return 2;
        EXPECT(paged_host_view(heap, other) == neighbour);
        puts("Page publication preserved a neighbouring guard and accepted a copy after access returned.");
    }
    else
    {
        EXPECT(paged_host_view(heap, other) == neighbour);
        puts("A page mapped by the submit scan also published its untouched neighbouring texture.");
    }

    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)queue);
    for (i = 0; i < ARRAYSIZE(textures); ++i) IUnknown_Release((IUnknown *)textures[i]);
    CloseHandle(done);
    return 0;
}

static int sparse_inline_tables(HMODULE dll, struct xs_cmd_list *list, struct xs_desc_heap *heap, UINT32 base)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_HEAP_PROPERTIES read_heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = WIDTH,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_GPU_DESCRIPTOR_HANDLE table = {(UINT_PTR)heap->shadow_cpu + (SIZE_T)base * heap->xbox_inc};
    struct xs_device *device = heap->dev;
    struct xs_desc_entry *entries = heap->entries + base;
    const UINT32 folded = SLOTS / 2;
    struct xs_cmd_queue *queue;
    struct xs_resource *placed;
    ID3D12Resource *result;
    ID3D12Fence *fence;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);
    ULONG_PTR count = 4, frames[4], remap[2];
    LARGE_INTEGER before, after, frequency;
    BYTE *data, *actual;
    UINT64 va;
    UINT32 i;
    set_table_fn set_table = METHOD(list, 35, set_table_fn);

    EXPECT(heap->ring_pt && done && QueryPerformanceFrequency(&frequency));
    EXPECT((data = VirtualAlloc(NULL, 4 * WIDTH, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 4);
    EXPECT(MapUserPhysicalPages(data, 4, frames));
    va = (UINT_PTR)data;
    CHECK(METHOD(device, 44, placed_fn)(device, va, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&placed));
    EXPECT(placed->sparse);
    for (i = 0; i < folded; ++i)
    {
        write_srv(heap, base + i, va + 2 * WIDTH + RECORD * i, RECORD);
        write_srv(heap, base + folded + i, va + WIDTH - RECORD / 2, RECORD);
    }
    /* Occupy the first pool page so the second half of the tested table folds. */
    set_table(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){table.ptr + ((UINT64)heap->xbox_inc << (XS_DESC_PAGE_SHIFT + 2))});
    set_table(list, 0, table);
    EXPECT(list->dbg_cmp_tbl_sync[0] == SLOTS);
    EXPECT(entries[0].staged_host_idx == base && entries[folded].staged_host_idx != base + folded);
    for (i = 0; i < SLOTS; ++i)
        EXPECT(entries[i].res && entries[i].res->sparse && entries[i].staged_host_sz == RECORD);
    QueryPerformanceCounter(&before);
    for (i = 0; i < PASSES; ++i) set_table(list, 0, table);
    QueryPerformanceCounter(&after);
    printf("%u table binds of %u sparse SRVs, %.3f ms total\n", PASSES, SLOTS,
            1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);

    write_srv(heap, base, va + 2 * WIDTH + PAGE, RECORD);
    write_srv(heap, base + folded, va + WIDTH - 4, RECORD);
    set_table(list, 0, table);
    EXPECT(entries[0].gpu_va == va + 2 * WIDTH + PAGE && entries[folded].gpu_va == va + WIDTH - 4);
    set_table(list, 0, table);
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    desc.Width = 2 * RECORD;
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &read_heap, 0, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&actual));
    for (i = 0; i < 2; ++i)
    {
        const struct xs_desc_entry *entry = &entries[i * folded];

        EXPECT(entry->res && entry->res->sparse && entry->staged_host_sz == RECORD);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, i * RECORD, entry->res->host_res,
                entry->staged_host_va - entry->res->host_va, RECORD);
    }
    CHECK(METHOD(list, 9, close_fn)(list));
    remap[0] = frames[3];
    remap[1] = frames[1];
    EXPECT(MapUserPhysicalPages(data + WIDTH, 2, remap));
    memset(data + 2 * WIDTH + PAGE, 0x31, RECORD);
    memset(data + WIDTH - 4, 0x72, RECORD);
    if (submit_descriptor_list(queue, list, fence, done, 1)) return 2;
    EXPECT(!memcmp(actual, data + 2 * WIDTH + PAGE, RECORD));
    EXPECT(!memcmp(actual + RECORD, data + WIDTH - 4, RECORD));
    puts("Rewritten table entries preserved both sparse views through a remap after Close.");

    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    IUnknown_Release((IUnknown *)placed);
    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)queue);
    CloseHandle(done);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames));
    return 0;
}

static int scratch_views(HMODULE dll, struct xs_cmd_list *list, struct xs_desc_heap *heap,
        struct xs_resource *res, D3D12_GPU_DESCRIPTOR_HANDLE table)
{
    typedef void (WINAPI *placed_srv_fn)(void *, struct xs_resource *, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *,
            D3D12_CPU_DESCRIPTOR_HANDLE);
    typedef void (WINAPI *raw_srv_fn)(void *, const D3D12_RESOURCE_DESC *, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *,
            D3D12_CPU_DESCRIPTOR_HANDLE);
    const D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv = {.Format = DXGI_FORMAT_R32_TYPELESS,
            .ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .ResourceLocation = res->xbox_va,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Buffer = {.FirstElement = 3, .NumElements = 5, .Flags = D3D12_BUFFER_SRV_FLAG_RAW}};
    struct xs_device *device = heap->dev;
    raw_srv_fn create = METHOD(device, 70, raw_srv_fn);
    placed_srv_fn explicit_view = METHOD(device, 46, placed_srv_fn);
    D3D12_RESOURCE_DESC layout = res->desc;
    struct xs_resource *other;
    copy_fn copy = METHOD(device, 24, copy_fn);
    D3D12_CPU_DESCRIPTOR_HANDLE src, dst = {table.ptr};
    struct xs_desc_heap *scratch;
    UINT32 base = (table.ptr - (UINT_PTR)heap->shadow_cpu) / heap->xbox_inc;
    struct xs_desc_entry *e = heap->entries + base;
    unsigned int i;

    CHECK(METHOD(device, 14, heap_fn)(device, &desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&scratch));
    src.ptr = (UINT_PTR)scratch->shadow_cpu;
    /* An explicit object or a non-default swizzle still needs a host view. */
    explicit_view(device, res, &srv, src);
    EXPECT(*(UINT32 *)src.ptr == XS_DESC_TOKEN_MAGIC);
    srv.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 0, 2, 3);
    create(device, &layout, &srv, src);
    EXPECT(*(UINT32 *)src.ptr == XS_DESC_TOKEN_MAGIC);
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    layout.Width = 31;
    create(device, &layout, &srv, src);
    EXPECT(*(UINT32 *)src.ptr == XS_DESC_TOKEN_MAGIC);

    /* The five records starting at byte 12 exactly fit a 32-byte layout. */
    layout.Width = 32;
    ((UINT32 *)src.ptr)[4] = 0x12345678;
    create(device, &layout, &srv, src);
    EXPECT(((UINT32 *)src.ptr)[4] == 0x12345678);
    EXPECT(*(UINT32 *)src.ptr == (UINT32)(res->xbox_va + 12));
    layout = res->desc;
    memcpy((void *)dst.ptr, (void *)src.ptr, heap->xbox_inc);
    dst.ptr += heap->xbox_inc;
    copy(device, 1, dst, src, desc.Type);
    srv.Format = DXGI_FORMAT_UNKNOWN;
    srv.Buffer.Flags = 0;
    srv.Buffer.StructureByteStride = 12;
    srv.Buffer.FirstElement = 7;
    create(device, &layout, &srv, src);
    EXPECT(*(UINT32 *)src.ptr == (UINT32)(res->xbox_va + 84));
    dst.ptr += heap->xbox_inc;
    copy(device, 1, dst, src, desc.Type);
    srv.Format = DXGI_FORMAT_R16_UINT;
    srv.Buffer.StructureByteStride = 0;
    create(device, &layout, &srv, src);
    EXPECT(*(UINT32 *)src.ptr == XS_DESC_TOKEN_MAGIC);
    IUnknown_Release((IUnknown *)scratch);

    bind_and_consume(list, 0, table);
    for (i = 0; i < 3; ++i)
    {
        EXPECT(e[i].staged_host_va == res->host_va + (i == 2 ? 84 : 12));
        EXPECT(e[i].staged_host_sz == (i == 2 ? 60 : 20));
        EXPECT(e[i].buffer_records == (i == 2 ? 5 : 20));
        EXPECT(e[i].native_buffer_va_generation);
        EXPECT(!e[i].res && xs_buffer_srv_targets(&e[i], res, e[i].size_bytes));
        EXPECT(!xs_buffer_srv_targets(&e[i], res, (UINT64)e[i].size_bytes + 1));
    }

    /* A cull table may be address-only, but an upload mirror, an unrelated
     * explicit object and a truncated view must not identify the arena. */
    {
        struct xs_desc_entry v = e[2];

        v.staged_host_sz -= 4;
        EXPECT(!xs_buffer_srv_targets(&v, res, e[2].size_bytes));
        v = e[2];
        v.staged_q_gen = 1;
        EXPECT(!xs_buffer_srv_targets(&v, res, 4));
        v = e[2];
        v.staged_host_va += 4;
        EXPECT(!xs_buffer_srv_targets(&v, res, 4));
        v = e[2];
        v.needs_population = true;
        EXPECT(!xs_buffer_srv_targets(&v, res, 4));
        v = e[2];
        v.gpu_va = res->xbox_va + res->desc.Width - 4;
        v.staged_host_va = res->host_va + res->desc.Width - 4;
        EXPECT(xs_buffer_srv_targets(&v, res, 4));
        EXPECT(!xs_buffer_srv_targets(&v, res, 8));
    }

    CHECK(METHOD(device, 44, placed_fn)(device, res->xbox_va, &layout, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&other));
    EXPECT(other->host_va != res->host_va);
    bind_and_consume(list, 0, table);
    for (i = 0; i < 3; ++i)
    {
        struct xs_desc_entry explicit = e[i];

        EXPECT(e[i].staged_host_va == other->host_va + (i == 2 ? 84 : 12));
        EXPECT(!xs_buffer_srv_targets(&e[i], res, 4));
        EXPECT(xs_buffer_srv_targets(&e[i], other, e[i].size_bytes));
        explicit.res = res;
        explicit.staged_host_va = 0;
        EXPECT(xs_buffer_srv_targets(&explicit, res, 4));
        EXPECT(!xs_buffer_srv_targets(&explicit, other, 4));
    }
    IUnknown_Release((IUnknown *)other);
    bind_and_consume(list, 0, table);
    for (i = 0; i < 3; ++i)
    {
        EXPECT(e[i].staged_host_va == res->host_va + (i == 2 ? 84 : 12));
        EXPECT(xs_buffer_srv_targets(&e[i], res, e[i].size_bytes));
    }

    /* A raw view of twenty bytes and five four-byte records bind the
     * same host range. The shader can still read V# word two directly. */
    for (i = 0; i < 4; ++i)
    {
        UINT32 stride = i & 1 ? 0 : 4;
        UINT32 records = stride ? 5 : 20;
        UINT64 va = res->xbox_va + 12;

        if (stride) write_structured_srv(heap, base, va, stride, records);
        else write_srv(heap, base, va, records);
        bind_and_consume(list, 0, table);
        EXPECT(e[0].staged_host_va == res->host_va + 12 && e[0].staged_host_sz == 20);
        EXPECT(e[0].buffer_records == records && e[0].srv_stride == stride);
        EXPECT(e[1].buffer_records == 20 && e[2].buffer_records == 5);
        if (heap->stride_ptr)
            EXPECT(heap->stride_ptr[XS_DESC_RECORDS_BASE + e[0].staged_host_idx] == records);
    }
    puts("address-only SRV copies, explicit control, replacement and removal passed");
    return 0;
}

int main(int argc, char **argv)
{
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    const bool root_range = argc == 2 && !strcmp(argv[1], "--root-window");
    const bool rebind = argc == 2 && !strcmp(argv[1], "--scratch-rebind");
    const bool scratch_paged = rebind || (argc == 2 && !strcmp(argv[1], "--scratch-inline-paged"));
    const bool scratch = scratch_paged || (argc == 2 && !strcmp(argv[1], "--scratch-inline"));
    const bool snapshot_fence = argc == 2 && !strcmp(argv[1], "--snapshot-fence");
    const bool mirror_spills = argc == 2 && !strcmp(argv[1], "--mirror-spills");
    const bool mirror_density = argc == 2 && !strcmp(argv[1], "--mirror-density");
    const UINT mirror_holes = argc == 2 && !strcmp(argv[1], "--mirror-unreadable") ? 1
            : argc == 2 && !strcmp(argv[1], "--mirror-restore") ? 2
            : argc == 2 && !strcmp(argv[1], "--mirror-pieces") ? 3
            : argc == 2 && !strcmp(argv[1], "--mirror-remap") ? 4
            : argc == 2 && !strcmp(argv[1], "--mirror-private") ? 5 : 0;
    const UINT32 handoff = argc == 2 && !strcmp(argv[1], "--mirror-handoff") ? 256
            : argc == 2 && !strcmp(argv[1], "--mirror-handoff-large") ? 5 * (1u << 19) : 0;
    const bool snapshots = snapshot_fence || (argc == 2 && !strcmp(argv[1], "--snapshot-pressure"));
    const bool live_contended = argc == 2 && !strcmp(argv[1], "--contended-live");
    const bool mirror_contended = argc == 2 && !strcmp(argv[1], "--contended-mirrors");
    const bool layout_boundary_timing = argc == 2 && !strcmp(argv[1], "--layout-boundary-timing");
    const bool layout_boundary = layout_boundary_timing || (argc == 2 && !strcmp(argv[1], "--layout-boundary"));
    const bool dense_live = layout_boundary_timing || (argc == 2 && !strcmp(argv[1], "--dense-live-timing"));
    const bool live = argc == 2 && !strcmp(argv[1], "--live-timing");
    const bool adjacent = argc == 2 && !strcmp(argv[1], "--adjacent-live-timing");
    const bool shared_mirror = argc == 2 && !strcmp(argv[1], "--shared-mirror-timing");
    const bool mirror_capacity = argc == 2 && !strcmp(argv[1], "--mirror-capacity");
    const bool mirror_overflow = argc == 2 && !strcmp(argv[1], "--mirror-overflow");
    const bool mirror_regions = argc == 2 && !strcmp(argv[1], "--mirror-regions");
    const bool submit_split_mixed = argc == 2 && !strcmp(argv[1], "--submit-layout-mixed-churn");
    const bool submit_split_churn = submit_split_mixed || (argc == 2 && !strcmp(argv[1], "--submit-layout-lists-churn"));
    const bool submit_split = submit_split_churn || (argc == 2 && !strcmp(argv[1], "--submit-layout-lists"));
    const bool submit_layout_churn = submit_split_churn || (argc == 2 && !strcmp(argv[1], "--submit-layout-churn"));
    const bool submit_layout_short_writes = argc == 2 && !strcmp(argv[1], "--submit-layout-short-writes");
    const bool submit_layout_writes = argc == 2 && !strcmp(argv[1], "--submit-layout-writes");
    const bool submit_layout_fault = argc == 2 && !strcmp(argv[1], "--submit-layout-fault");
    const bool submit_layout_wide = submit_layout_fault || submit_layout_writes || (argc == 2 && !strcmp(argv[1], "--submit-layout-wide"));
    const bool submit_layout = submit_split || submit_layout_churn || submit_layout_wide || submit_layout_short_writes
            || (argc == 2 && !strcmp(argv[1], "--submit-layout"));
    const bool mirror = shared_mirror || mirror_capacity || mirror_overflow || mirror_regions
            || (argc == 2 && !strcmp(argv[1], "--mirror-timing"));
    const bool va_gap_burst = argc == 2 && !strcmp(argv[1], "--va-gap-burst");
    const bool va_gap_mirror = argc == 2 && !strcmp(argv[1], "--va-gap-mirror");
    const bool va_gap = va_gap_burst || va_gap_mirror || (argc == 2 && !strcmp(argv[1], "--va-gap"));
    const bool va_burst = va_gap_burst || (argc == 2 && !strcmp(argv[1], "--va-burst"));
    const bool va_churn = va_gap || va_burst || (argc == 2 && !strcmp(argv[1], "--va-churn"));
    const UINT32 churn_offset = va_burst || va_gap ? 1u << XS_VA_REGION_SHIFT : WIDTH;
    const UINT32 other_offset = 2 * churn_offset;
    const bool layout = mirror || mirror_contended || (argc == 2 && !strcmp(argv[1], "--layout-timing"));
    const bool benchmark = live || dense_live || adjacent || (layout && !mirror_contended)
            || va_churn || (argc == 2 && !strcmp(argv[1], "--timing"));
    const bool contended = live_contended || mirror_contended || (argc == 2 && !strcmp(argv[1], "--contended"));
    const bool pending_dense = argc == 2 && !strcmp(argv[1], "--paged-pending-dense");
    const bool pending_sparse = pending_dense || (argc == 2 && !strcmp(argv[1], "--paged-pending-sparse"));
    const bool pending_clean = pending_sparse || (argc == 2 && !strcmp(argv[1], "--paged-pending-clean"));
    const bool check_victims = argc == 2 && !strcmp(argv[1], "--paged-victims");
    const bool pending = pending_clean || check_victims || (argc == 2 && !strcmp(argv[1], "--paged-pending"));
    const bool texture_identity = argc == 2 && !strcmp(argv[1], "--paged-textures-identity");
    const bool paged_textures = texture_identity || (argc == 2 && !strcmp(argv[1], "--paged-textures"));
    const bool paged_guard = argc == 2 && !strcmp(argv[1], "--paged-submit-map-guard");
    const bool paged_clear = argc == 2 && !strcmp(argv[1], "--paged-submit-map-clear");
    const bool paged_submit = paged_guard || paged_clear || (argc == 2 && !strcmp(argv[1], "--paged-submit-map"));
    const bool sparse_tables = argc == 2 && !strcmp(argv[1], "--sparse-tables");
    const bool recycle = argc == 2 && !strcmp(argv[1], "--paged");
    const bool paged = pending || paged_textures || paged_submit || recycle || scratch_paged;
    /* The first guest page must be evictable for the recycle check. The
     * start of the paged heap still belongs to the static bindless area. */
    const UINT32 base = recycle || scratch_paged || paged_submit ? XS_DESC_STATIC_END + (1u << XS_DESC_PAGE_SHIFT) - 1
            : sparse_tables ? XS_DESC_RING_BASE - SLOTS / 2
            : paged ? (paged_textures && !texture_identity ? XS_DESC_STATIC_END : XS_DESC_RING_BASE)
            + (1u << XS_DESC_PAGE_SHIFT) - SLOTS / 2 : 0;
    const UINT32 slots = rebind ? 3 : submit_split ? SUBMIT_LIST_MIRRORS
            : paged && !paged_textures && !paged_submit ? XS_DESC_MAX_SYNC_SLOTS
            : mirror_overflow ? SLOTS + 1 : SLOTS;
    const UINT32 mirror_slots = mirror_capacity || mirror_overflow ? slots : 3 * slots / 4;
    const UINT32 distant_start = va_gap_mirror ? 1 : slots / 2;
    const SIZE_T allocation_size = va_churn ? (va_gap ? 3 : 1) * churn_offset + WIDTH : WIDTH + PAGE + 2 * READ_REGION;
    const D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slots, 0, 0, 0};
    const D3D12_ROOT_PARAMETER param = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
            .DescriptorTable = {1, &range}};
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {1, &param};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            recycle || paged_submit ? base + (XS_DESC_POOL_PAGES << XS_DESC_PAGE_SHIFT) + 1
                    : submit_layout ? SUBMIT_MIRRORS : pending ? 1245184 : paged || sparse_tables ? XS_DESC_HEAP_HOST_MAX + 1
                    : adjacent || mirror ? 2 * slots : slots,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = WIDTH,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_device *device;
    struct xs_desc_heap *heap;
    struct xs_desc_entry *entries;
    struct xs_resource *first, *second, *other_region = NULL;
    struct xs_cmd_list *list;
    D3D12_GPU_DESCRIPTOR_HANDLE table, next_table;
    LARGE_INTEGER before, after, frequency;
    void *allocator, *root;
    ID3DBlob *blob;
    BYTE *data, *allocation;
    DWORD old_protection;
    UINT64 va;
    UINT32 generation;
    unsigned int i;
    serialize_fn serialize;
    set_table_fn set_table;
    int status = 0;

    if (argc == 2 && !strcmp(argv[1], "--read-layout")) return read_layout();
    if (argc == 2 && !strcmp(argv[1], "--stage-layout")) return stage_layout();
    if (argc == 2 && !strcmp(argv[1], "--scan-layout")) return scan_layout();
    if (argc == 2 && !strcmp(argv[1], "--read-layout-batch")) return read_layout_batch();
    if (argc == 2 && !strcmp(argv[1], "--read-layout-batch-timing")) return read_layout_batch_timing();
    if (argc == 2 && !strcmp(argv[1], "--read-layout-pair")) return read_layout_pair(false);
    if (argc == 2 && !strcmp(argv[1], "--read-layout-write-timing")) return read_layout_pair(true);
    EXPECT((argc == 1 || scratch || benchmark || contended || paged || layout_boundary || sparse_tables
            || submit_layout || snapshots || mirror_spills || mirror_density || mirror_holes || handoff || root_range)
            && dll && QueryPerformanceFrequency(&frequency));
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    EXPECT(!!device->sparse == sparse_tables);
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    EXPECT(!paged || heap->ring_pt);
    entries = heap->entries + base;
    EXPECT((serialize = (serialize_fn)GetProcAddress(GetModuleHandleA("wined3d.dll"), "vkd3d_serialize_root_signature")));
    if (root_range) return root_window(dll, list, serialize);
    if (snapshots) return snapshot_pressure(dll, list, serialize, snapshot_fence);
    CHECK(serialize(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
    CHECK(METHOD(device, 16, root_fn)(device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
            GUID_EXPORT(IID_ID3D12RootSignature), &root));
    ID3D10Blob_Release(blob);
    METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
    METHOD(list, 33, set_root_fn)(list, root);
    set_table = bind_and_consume;
    table.ptr = (UINT_PTR)(heap->shadow_cpu + (SIZE_T)base * heap->xbox_inc);
    next_table.ptr = table.ptr + slots * heap->xbox_inc;

    if (mirror_holes) return check_mirror_holes(dll, list, heap, table, mirror_holes);
    if (handoff) return check_mirror_handoff(dll, list, heap, table, handoff);
    if (mirror_density) return check_mirror_density(dll, list, heap, table);

    if (submit_layout)
    {
        int status = check_submit_layout(dll, list, heap, allocator, root,
                submit_layout_churn, submit_layout_wide, submit_layout_writes || submit_layout_short_writes,
                submit_split, submit_layout_fault, submit_split_mixed);

        IUnknown_Release((IUnknown *)list);
        IUnknown_Release((IUnknown *)root);
        IUnknown_Release((IUnknown *)allocator);
        IUnknown_Release((IUnknown *)heap);
        IUnknown_Release((IUnknown *)device);
        return status;
    }

    if (sparse_tables || paged_textures || paged_submit)
    {
        int status = sparse_tables ? sparse_inline_tables(dll, list, heap, base)
                : paged_submit ? paged_submit_reuse(dll, list, heap, allocator, base, paged_guard, paged_clear)
                : paged_texture_tables(dll, list, heap, base, slots, texture_identity);

        IUnknown_Release((IUnknown *)list);
        IUnknown_Release((IUnknown *)root);
        IUnknown_Release((IUnknown *)allocator);
        IUnknown_Release((IUnknown *)heap);
        IUnknown_Release((IUnknown *)device);
        return status;
    }

    EXPECT((allocation = VirtualAlloc(NULL, allocation_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    /* Keep timing runs inside one NTDLL layout region unless the test
     * explicitly needs an SRV with no single-region readability proof. */
    data = va_churn ? allocation : (BYTE *)(((UINT_PTR)allocation + READ_REGION - 1) & ~(UINT_PTR)(READ_REGION - 1));
    if (va_gap) data = (BYTE *)(((UINT_PTR)allocation + churn_offset - 1) & ~(UINT_PTR)(churn_offset - 1));
    if (layout_boundary) data += READ_REGION - WIDTH;
    va = (UINT_PTR)data;
    CHECK(METHOD(device, 44, placed_fn)(device, va, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&first));
    if (scratch)
    {
        status = scratch_views(dll, list, heap, first, table);
        goto done;
    }
    if (va_gap)
        CHECK(METHOD(device, 44, placed_fn)(device, va + other_offset, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&other_region));
    for (i = 0; i < slots; ++i)
        write_srv(heap, base + i, va + (va_gap && i >= distant_start ? other_offset : 0) + 64 * i, RECORD);
    set_table(list, 0, table);
    EXPECT(list->dbg_cmp_tbl_sync[0] == slots);
    for (i = 0; i < slots; ++i)
    {
        UINT64 expected = (va_gap && i >= distant_start ? other_region : first)->host_va + 64 * i;

        if (entries[i].staged_host_va != expected || entries[i].staged_host_sz != RECORD)
        {
            fprintf(stderr, "slot %u of %u requested has VA %#llx, size %u, expected VA %#llx, size %u\n",
                    i, list->dbg_cmp_tbl_sync[0], (unsigned long long)entries[i].staged_host_va,
                    entries[i].staged_host_sz, (unsigned long long)expected, RECORD);
            return 2;
        }
    }

    if (mirror_spills) return check_mirror_spills(dll, list, heap, table, first);
    if (adjacent)
    {
        /* These ranges are adjacent in a single host descriptor page. */
        for (i = 0; i < slots; ++i) write_srv(heap, base + slots + i, va + 64 * i, RECORD);
        write_srv(heap, base + slots, va + WIDTH - RECORD, 2 * RECORD);
        set_table(list, 0, next_table);
    }
    if (live || live_contended || dense_live || adjacent)
    {
        UINT32 live_slots = dense_live ? 3 * slots / 4 : 1;

        for (i = 0; i < live_slots; ++i) write_srv(heap, base + i, va + WIDTH - RECORD, 2 * RECORD);
        set_table(list, 0, table);
        EXPECT(!entries[0].native_buffer_va_generation && entries[0].staged_host_sz == 2 * RECORD);
    }
    if (layout)
    {
        if (mirror_regions)
        {
            graphics_call query = (graphics_call)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
            struct gameos_read_range region[] = {{va + WIDTH, PAGE}, {va + READ_REGION + WIDTH, PAGE}};
            struct gameos_read_epoch epoch[2];

            EXPECT(query && !query(GAMEOS_QUERY_READABLE_RANGES, &region[0], sizeof(region[0]), &epoch[0], sizeof(epoch[0])));
            EXPECT(!query(GAMEOS_QUERY_READABLE_RANGES, &region[1], sizeof(region[1]), &epoch[1], sizeof(epoch[1])));
            EXPECT(epoch[0].sequence && epoch[1].sequence && epoch[0].region_address != epoch[1].region_address);
            CHECK(METHOD(device, 44, placed_fn)(device, va + READ_REGION, &desc, D3D12_RESOURCE_STATE_COMMON,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&other_region));
        }
        /* Each view crosses the end of its placed buffer. */
        for (i = 0; i < mirror_slots; ++i)
        {
            UINT32 view = shared_mirror ? 0 : i;
            UINT32 region_offset = mirror_regions && i >= mirror_slots / 2 ? READ_REGION : 0;

            write_srv(heap, base + i, va + region_offset + WIDTH - (view + 1) * RECORD, (view + 2) * RECORD);
        }
        set_table(list, 0, table);
        EXPECT(!entries[0].native_buffer_va_generation && entries[0].staged_host_sz == 2 * RECORD);
    }
    if (pending)
    {
        if (pending_reuse(list, heap, first, base, slots, pending_clean, pending_sparse, pending_dense, check_victims)) return 2;
    }
    else if (mirror)
    {
        enum { RECORDINGS = 2048 };
        UINT32 mirror_ranges = shared_mirror ? 1 : mirror_slots;
        UINT64 host_va = entries[0].staged_host_va;
        UINT32 old_generation = device->transient_q_gen[0];
        UINT64 other_host_va = entries[mirror_slots / 2].staged_host_va;

        CHECK(METHOD(list, 9, close_fn)(list));
        QueryPerformanceCounter(&before);
        for (i = 0; i < RECORDINGS; ++i)
        {
            CHECK(ID3D12CommandAllocator_Reset(((struct xs_cmd_alloc *)allocator)->host_alloc));
            CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
            METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
            METHOD(list, 33, set_root_fn)(list, root);
            set_table(list, 0, table);
            EXPECT(list->sref_count == mirror_ranges);
            EXPECT(entries[0].staged_host_va == host_va);
            CHECK(METHOD(list, 9, close_fn)(list));
        }
        QueryPerformanceCounter(&after);
        printf("%u list recordings with %u mirror ranges, %.3f ms total\n", RECORDINGS, mirror_ranges,
                1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);

        CHECK(ID3D12CommandAllocator_Reset(((struct xs_cmd_alloc *)allocator)->host_alloc));
        CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
        METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
        METHOD(list, 33, set_root_fn)(list, root);
        set_table(list, 0, table);
        if (read_mirror_ranges(dll, list, entries, mirror_ranges, mirror_ranges)) return 2;

        /* A protection change invalidates the view. A wrap around pinned
         * pages must preserve both the address and the original note. */
        CHECK(ID3D12CommandAllocator_Reset(((struct xs_cmd_alloc *)allocator)->host_alloc));
        CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
        METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
        METHOD(list, 33, set_root_fn)(list, root);
        set_table(list, 0, table);
        set_table(list, 0, table);
        EXPECT(list->sref[0].quarter == 0);
        EXPECT(VirtualProtect(data + WIDTH, PAGE, PAGE_NOACCESS, &old_protection));
        set_table(list, 0, table);
        EXPECT(entries[0].staged_host_va == first->host_va + WIDTH - RECORD && entries[0].staged_host_sz == RECORD);
        if (mirror_regions) EXPECT(entries[mirror_slots / 2].staged_host_va == other_host_va);
        EXPECT(VirtualProtect(data + WIDTH, PAGE, old_protection, &old_protection));
        set_table(list, 0, table);
        set_table(list, 0, table);
        EXPECT(entries[0].staged_host_va == host_va && entries[0].staged_host_sz == 2 * RECORD);

        device->transient_head = device->transient_size - 256;
        write_srv(heap, base + slots, va + WIDTH - 512, 544);
        set_table(list, 0, next_table);
        EXPECT(device->transient_q_gen[0] != old_generation);
        set_table(list, 0, table);
        EXPECT(entries[0].staged_host_va == host_va);
        EXPECT(list->sref_count == mirror_ranges + 1);
        EXPECT(list->sref[0].q_gen == old_generation);
        EXPECT(list->sref[mirror_ranges].q_gen == device->transient_q_gen[0]);
        EXPECT(entries[slots].staged_host_va != host_va);
        CHECK(METHOD(list, 9, close_fn)(list));
        puts("same-list binds followed a protection change and a ring wrap from another table");
    }
    else if (va_churn)
    {
        const unsigned int passes = va_burst ? 32 : 128;
        const unsigned int mutations = va_burst ? XS_VA_HISTORY_SIZE / 2 + 1 : 1;
        const unsigned int probe_slot = va_gap_mirror ? distant_start : 0;
        const UINT64 expected = va_gap_mirror ? other_region->host_va + 64 * distant_start : first->host_va;
        D3D12_RESOURCE_DESC replacement = desc;
        UINT64 ticks = 0;
        unsigned int reused = 0;

        if (va_gap_mirror)
        {
            write_srv(heap, base, va + WIDTH - RECORD, 2 * RECORD);
            set_table(list, 0, table);
            EXPECT(list->sref_count == 1 && !entries[0].native_buffer_va_generation);
            replacement.Width += PAGE;
        }
        for (i = 0; i < passes; ++i)
        {
            unsigned int j;

            generation = entries[probe_slot].native_buffer_va_generation;
            for (j = 0; j < mutations; ++j)
            {
                CHECK(METHOD(device, 44, placed_fn)(device, va + churn_offset, &desc, D3D12_RESOURCE_STATE_COMMON,
                        NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
                IUnknown_Release((IUnknown *)second);
            }
            QueryPerformanceCounter(&before);
            set_table(list, 0, table);
            QueryPerformanceCounter(&after);
            ticks += after.QuadPart - before.QuadPart;
            EXPECT(entries[probe_slot].staged_host_va == expected && entries[probe_slot].native_buffer_va_generation);
            if (generation == entries[probe_slot].native_buffer_va_generation) ++reused;
        }
        printf("%u table binds after unrelated VA churn, %.3f ms total, %u unchanged generations\n", passes,
                1000.0 * ticks / frequency.QuadPart, reused);

        CHECK(METHOD(device, 44, placed_fn)(device, va, &replacement, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
        EXPECT(second->host_va != first->host_va);
        set_table(list, 0, table);
        EXPECT(entries[0].staged_host_va == second->host_va + (va_gap_mirror ? WIDTH - RECORD : 0));
        IUnknown_Release((IUnknown *)second);
        set_table(list, 0, table);
        if (va_gap_mirror) EXPECT(!entries[0].native_buffer_va_generation && entries[0].staged_host_sz == 2 * RECORD);
        else EXPECT(entries[0].staged_host_va == first->host_va);
        if (va_gap)
        {
            CHECK(METHOD(device, 44, placed_fn)(device, va + other_offset, &desc, D3D12_RESOURCE_STATE_COMMON,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
            set_table(list, 0, table);
            EXPECT(entries[distant_start].staged_host_va == second->host_va + 64 * distant_start);
            if (va_gap_mirror) EXPECT(!entries[0].native_buffer_va_generation && entries[0].staged_host_sz == 2 * RECORD);
            else EXPECT(entries[0].staged_host_va == first->host_va);
            IUnknown_Release((IUnknown *)second);
            set_table(list, 0, table);
            EXPECT(entries[distant_start].staged_host_va == other_region->host_va + 64 * distant_start);
            puts("both root table backings followed replacement and removal");
        }
        if (va_gap_mirror && read_mirror_ranges(dll, list, entries, 1, 1)) return 2;
    }
    else if (benchmark)
    {
        const char *description = layout_boundary ? " across a layout boundary" : dense_live ? " with dense live tails"
                : adjacent ? " from adjacent mixed tables"
                : live ? " with a live tail" : layout ? " with distinct views across the same page pair" : "";

        QueryPerformanceCounter(&before);
        for (i = 0; i < PASSES; ++i) set_table(list, 0, adjacent && (i & 1) ? next_table : table);
        QueryPerformanceCounter(&after);
        printf("%u table binds of %u SRVs%s, %.3f ms total\n", PASSES, SLOTS, description,
                1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);
    }
    else if (contended)
    {
        HANDLE threads[THREADS], start = CreateEventW(NULL, TRUE, FALSE, NULL);
        struct table_worker workers[THREADS];
        void *allocators[THREADS];

        EXPECT(start);
        for (i = 0; i < THREADS; ++i)
        {
            CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocators[i]));
            CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocators[i], NULL,
                    GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&workers[i].list));
            METHOD(workers[i].list, 32, set_heaps_fn)(workers[i].list, 1, (void *const *)&heap);
            METHOD(workers[i].list, 33, set_root_fn)(workers[i].list, root);
            workers[i].table = table;
            workers[i].start = start;
            EXPECT((threads[i] = CreateThread(NULL, 0, bind_tables, &workers[i], 0, NULL)));
        }
        QueryPerformanceCounter(&before);
        EXPECT(SetEvent(start));
        EXPECT(WaitForMultipleObjects(THREADS, threads, TRUE, 10000) == WAIT_OBJECT_0);
        QueryPerformanceCounter(&after);
        printf("%u table binds of %u SRVs%s across %u threads, %.3f ms total\n", PASSES * THREADS, SLOTS,
                mirror_contended ? " with distinct mirrors" : live_contended ? " with a live tail" : "", THREADS,
                1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart);
        for (i = 0; i < THREADS; ++i)
        {
            DWORD status;

            EXPECT(GetExitCodeThread(threads[i], &status) && !status);
            if (mirror_contended) EXPECT(workers[i].list->sref_count == mirror_slots);
            CloseHandle(threads[i]);
            IUnknown_Release((IUnknown *)workers[i].list);
            IUnknown_Release((IUnknown *)allocators[i]);
        }
        CloseHandle(start);
    }
    else
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {table.ptr + (slots - 1) * heap->xbox_inc}, src = {table.ptr};
        D3D12_RESOURCE_DESC wider = desc;

        /* Warm the table, replace a view through the API, and restore the old guest words. */
        set_table(list, 0, table);
        if (paged)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE null_src = {(UINT_PTR)heap->shadow_cpu};
            D3D12_CPU_DESCRIPTOR_HANDLE fill;
            UINT32 first_page = base >> XS_DESC_PAGE_SHIFT;
            UINT32 last_page = (base + slots - 1) >> XS_DESC_PAGE_SHIFT;
            UINT32 old_page = heap->ring_pt[first_page];

            /* No GPU work is in flight. Recording stamps submit_epoch + 1
             * and recycling requires a strictly later safe epoch. */
            device->dbg_present_count = 64;
            device->submit_epoch += 2;
            for (i = last_page + 1; i <= first_page + XS_DESC_POOL_PAGES; ++i)
            {
                fill.ptr = null_src.ptr + ((SIZE_T)i << XS_DESC_PAGE_SHIFT) * heap->xbox_inc;
                METHOD(device, 24, copy_fn)(device, 1, fill, null_src, heap_desc.Type);
            }
            EXPECT(old_page && !heap->ring_pt[first_page]);

            device->dbg_present_count = 128;
            device->submit_epoch += 2;
            METHOD(device, 24, copy_fn)(device, 1, fill, null_src, heap_desc.Type);
            set_table(list, 0, table);
            EXPECT(heap->ring_pt[first_page] && heap->ring_pt[first_page] != old_page);
            for (i = 0; i < slots; ++i)
            {
                UINT32 idx = base + i;
                UINT32 host_page = heap->ring_pt[idx >> XS_DESC_PAGE_SHIFT];

                EXPECT(entries[i].staged_host_idx == (host_page << XS_DESC_PAGE_SHIFT) + (idx & ((1u << XS_DESC_PAGE_SHIFT) - 1)));
            }
            puts("paged table republished after host page reuse");
        }
        METHOD(device, 24, copy_fn)(device, 1, dst, src, heap_desc.Type);
        set_table(list, 0, table);
        EXPECT(entries[slots - 1].staged_host_va == first->host_va);
        write_srv(heap, base + slots - 1, va + 64 * (slots - 1), RECORD);
        set_table(list, 0, table);
        EXPECT(entries[slots - 1].staged_host_va == first->host_va + 64 * (slots - 1));

        generation = entries[0].native_buffer_va_generation;
        EXPECT(generation && entries[slots - 1].native_buffer_va_generation == generation);
        CHECK(METHOD(device, 44, placed_fn)(device, va, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
        EXPECT(second->host_va && second->host_va != first->host_va);
        set_table(list, 0, table);
        EXPECT(entries[0].staged_host_va == second->host_va && entries[0].native_buffer_va_generation != generation);
        IUnknown_Release((IUnknown *)second);
        set_table(list, 0, table);
        EXPECT(entries[0].staged_host_va == first->host_va && entries[0].native_buffer_va_generation);

        write_srv(heap, base, va + WIDTH - RECORD, 2 * RECORD);
        set_table(list, 0, table);
        EXPECT(!entries[0].native_buffer_va_generation && entries[0].staged_host_sz == 2 * RECORD);
        EXPECT(entries[0].staged_host_va - device->transient_gpu_va < device->transient_size);
        EXPECT(VirtualProtect(data + WIDTH, PAGE, PAGE_NOACCESS, &old_protection));
        set_table(list, 0, table);
        EXPECT(!entries[0].native_buffer_va_generation && entries[0].staged_host_sz == RECORD);
        EXPECT(entries[0].staged_host_va == first->host_va + WIDTH - RECORD);
        EXPECT(VirtualProtect(data + WIDTH, PAGE, old_protection, &old_protection));
        set_table(list, 0, table);
        EXPECT(!entries[0].native_buffer_va_generation && entries[0].staged_host_sz == 2 * RECORD);

        /* Replacing the VA must invalidate a certified mirror even if its
         * guest descriptor, readable tail and transient quarter all match. */
        set_table(list, 0, table);
        wider.Width += PAGE;
        CHECK(METHOD(device, 44, placed_fn)(device, va, &wider, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
        set_table(list, 0, table);
        EXPECT(entries[0].staged_host_va == second->host_va + WIDTH - RECORD && entries[0].native_buffer_va_generation);
        IUnknown_Release((IUnknown *)second);
        set_table(list, 0, table);
        EXPECT(!entries[0].native_buffer_va_generation && entries[0].staged_host_sz == 2 * RECORD);
        EXPECT(entries[0].staged_host_va - device->transient_gpu_va < device->transient_size);
        printf("Native SRVs followed descriptor restoration, resource replacement and readable-tail changes\n");
    }

done:
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)root);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)heap);
    if (other_region) IUnknown_Release((IUnknown *)other_region);
    IUnknown_Release((IUnknown *)first);
    IUnknown_Release((IUnknown *)device);
    VirtualFree(allocation, 0, MEM_RELEASE);
    return status;
}

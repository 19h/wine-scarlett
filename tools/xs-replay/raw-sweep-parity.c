/* Run with the candidate DLLs beside this executable. This fixture uses zero-plane presents. */
#include "d3d12_xs_private.h"
#include "../xg_xs/xg_xs_private.h"
#include "wine/gameos_memory.h"

#include <stdio.h>

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s failed with %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *owned_srv_fn)(void *, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *srv_fn)(void *, const D3D12_RESOURCE_DESC *, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *uav_fn)(void *, const D3D12_RESOURCE_DESC *, const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *copy_fn)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
        D3D12_DESCRIPTOR_HEAP_TYPE);
typedef HRESULT (WINAPI *present_fn)(void *, UINT, const void *, const void *);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);

enum { TEXTURE_SIDE = 64, ROW_PITCH = TEXTURE_SIDE * 4, TEXTURE_BYTES = ROW_PITCH * TEXTURE_SIDE, BACKING_BYTES = 65536 };

static D3D12_CPU_DESCRIPTOR_HANDLE ring_descriptor(const struct xs_desc_heap *heap, unsigned int page)
{
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    /* The low paged region is pinned. Put the eviction candidate in the
     * first dynamic page, and fill the displaced static slot later. */
    if (!page) page = XS_DESC_STATIC_PAGES - XS_DESC_RING_PAGE0;
    else if (page == XS_DESC_STATIC_PAGES - XS_DESC_RING_PAGE0) page = 0;
    dst.ptr = (UINT_PTR)heap->shadow_cpu + (XS_DESC_RING_BASE + (page << XS_DESC_PAGE_SHIFT)) * (SIZE_T)heap->xbox_inc;
    return dst;
}

static HRESULT present(struct xs_cmd_queue *queue)
{
    return METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL);
}

static const ID3D12Device2Vtbl *growth_host_vtbl;
static LONG growth_heap_calls;
static bool growth_inject_failure;
static HANDLE growth_entered, growth_resume;

static HRESULT WINAPI growth_create_heap(ID3D12Device2 *iface,
        const D3D12_HEAP_DESC *desc, REFIID iid, void **out)
{
    LONG call = InterlockedIncrement(&growth_heap_calls);

    if (growth_entered)
    {
        SetEvent(growth_entered);
        if (WaitForSingleObject(growth_resume, 5000) != WAIT_OBJECT_0)
        {
            *out = NULL;
            return E_FAIL;
        }
    }
    else
    {
        /* Hold the allocator's miss window open for the concurrent callers. */
        Sleep(50);
    }
    if (call == 1 && growth_inject_failure)
    {
        *out = NULL;
        return E_OUTOFMEMORY;
    }
    return growth_host_vtbl->CreateHeap(iface, desc, iid, out);
}

struct pool_growth_worker
{
    struct xs_device *device;
    const GUID *iid;
    const D3D12_RESOURCE_DESC *desc;
    HANDLE start;
    struct xs_resource *image;
};

static DWORD WINAPI pool_growth_worker(void *arg)
{
    struct pool_growth_worker *work = arg;

    if (WaitForSingleObject(work->start, 5000) != WAIT_OBJECT_0) return 1;
    if (FAILED(METHOD(work->device, 44, placed_fn)(work->device, 0, work->desc,
            D3D12_RESOURCE_STATE_COMMON, NULL, work->iid, (void **)&work->image)))
        return 2;
    return !work->image->host_res;
}

static int check_pool_growth(HMODULE dll, struct xs_device *device)
{
    enum { WORKERS = 4 };
    D3D12_RESOURCE_DESC tex = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2048, 2048, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const bool twice = !!getenv("XS_TEST_POOL_GROWTH_TWICE");
    const bool expect_shared = !!getenv("XS_TEST_POOL_GROWTH_SHARED");
    ID3D12Device2Vtbl vtbl = *device->host_dev->lpVtbl;
    struct pool_growth_worker work[WORKERS];
    HANDLE threads[WORKERS], start;
    unsigned int i, j, pooled = 0, expected;
    DWORD status;

    EXPECT(!device->mem_pools[0].block_count);
    if (twice) tex.Width *= 2;
    EXPECT((start = CreateEventW(NULL, TRUE, FALSE, NULL)));
    growth_host_vtbl = device->host_dev->lpVtbl;
    vtbl.CreateHeap = growth_create_heap;
    device->host_dev->lpVtbl = &vtbl;
    growth_heap_calls = 0;
    growth_inject_failure = !!getenv("XS_TEST_POOL_GROWTH_FAILURE");

    for (i = 0; i < WORKERS; ++i)
    {
        work[i] = (struct pool_growth_worker){device, GUID_EXPORT(IID_ID3D12Resource), &tex, start};
        EXPECT((threads[i] = CreateThread(NULL, 0, pool_growth_worker, &work[i], 0, NULL)));
    }
    SetEvent(start);
    EXPECT(WaitForMultipleObjects(WORKERS, threads, TRUE, 10000) == WAIT_OBJECT_0);
    device->host_dev->lpVtbl = growth_host_vtbl;
    for (i = 0; i < WORKERS; ++i)
    {
        const struct xs_resource *r = work[i].image;

        EXPECT(GetExitCodeThread(threads[i], &status) && !status && r);
        CloseHandle(threads[i]);
        if (!r->host_is_pooled) continue;
        ++pooled;
        for (j = 0; j < i; ++j)
        {
            const struct xs_resource *other = work[j].image;

            if (!other->host_is_pooled || r->host_pool_block != other->host_pool_block) continue;
            EXPECT(r->host_pool_off + r->host_pool_size <= other->host_pool_off
                    || other->host_pool_off + other->host_pool_size <= r->host_pool_off);
        }
    }
    CloseHandle(start);
    EXPECT(pooled == WORKERS - growth_inject_failure);
    expected = expect_shared ? (twice ? 2 : 1) : pooled;
    printf("%u concurrent textures, %u pooled, %ld host heap calls, %u retained blocks%s\n",
            WORKERS, pooled, (long)growth_heap_calls, device->mem_pools[0].block_count,
            growth_inject_failure ? " with first heap creation failed" : "");
    EXPECT(device->mem_pools[0].block_count == expected && growth_heap_calls == expected + growth_inject_failure);
    for (i = 0; i < WORKERS; ++i) IUnknown_Release((IUnknown *)work[i].image);
    return 0;
}

/* Model a queue that accepts more work during the retirement grace period.
 * Advance its real fence explicitly so the test has no GPU timing dependency. */
static int check_retire_window(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue)
{
    struct xs_submission_ticket delayed = {0};
    const D3D12_RESOURCE_DESC tex = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 256, 256, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    struct xs_mem_pool *pool = &device->mem_pools[0];
    struct xs_resource *image;
    UINT64 live, epoch;

    EXPECT(queue->epoch_fence && !device->retired_count);
    CHECK(METHOD(device, 44, placed_fn)(device, 0, &tex, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&image));
    EXPECT(image->host_is_pooled && !image->host_pool_idx);
    live = pool->live_bytes;
    IUnknown_Release((IUnknown *)image);
    EXPECT(device->retired_count == 1 && live);
    device->retired_res[device->retired_first].retire_ms = GetTickCount64() - 16000;
    epoch = InterlockedIncrement64(&device->submit_epoch);
    queue->epoch_last = epoch;
    CHECK(present(queue));
    EXPECT(device->retired_count == 1 && pool->live_bytes == live);
    CHECK(ID3D12Fence_Signal(queue->epoch_fence, epoch));
    /* A later, unrelated submission must not move the goalpost. */
    queue->epoch_last = InterlockedIncrement64(&device->submit_epoch);
    CHECK(present(queue));
    EXPECT(!device->retired_count && !pool->live_bytes);
    CHECK(ID3D12Fence_Signal(queue->epoch_fence, queue->epoch_last));
    CHECK(METHOD(device, 44, placed_fn)(device, 0, &tex, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&image));
    IUnknown_Release((IUnknown *)image);
    device->retired_res[device->retired_first].retire_ms = GetTickCount64() - 16000;
    /* A delayed CPU handoff has no GPU fence value yet. */
    delayed.serial = ++device->ticket_serial;
    device->tickets = &delayed;
    CHECK(present(queue));
    EXPECT(device->retired_count == 1 && pool->live_bytes == live);
    EXPECT(!device->retired_res[device->retired_first].armed);
    queue->epoch_last = InterlockedIncrement64(&device->submit_epoch);
    /* Leave newer work pending while the earlier handoff finishes. */
    delayed.serial = ++device->ticket_serial;
    CHECK(present(queue));
    EXPECT(device->retired_count == 1 && pool->live_bytes == live);
    EXPECT(device->retired_res[device->retired_first].armed);
    CHECK(ID3D12Fence_Signal(queue->epoch_fence, queue->epoch_last));
    CHECK(present(queue));
    EXPECT(!device->retired_count && !pool->live_bytes);
    device->tickets = NULL;
    if (getenv("XS_TEST_RETIRE_HELD"))
    {
        void *allocator, *list;
        UINT64 serial = device->ticket_serial;

        CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), &list));
        CHECK(METHOD(list, 9, close_fn)(list));
        EnterCriticalSection(&device->submit_lock);
        METHOD(queue, 10, submit_fn)(queue, 1, &list);
        EXPECT(queue->held_head && device->tickets && device->tickets->serial == serial + 1);
        CHECK(present(queue));
        EXPECT(!device->tickets && !queue->held_head);
        LeaveCriticalSection(&device->submit_lock);
        CHECK(ID3D12Fence_SetEventOnCompletion(queue->epoch_fence, queue->epoch_last, NULL));
        EXPECT(ID3D12Fence_GetCompletedValue(queue->epoch_fence) == queue->epoch_last);
        IUnknown_Release((IUnknown *)list);
        IUnknown_Release((IUnknown *)allocator);
    }
    puts("Retirement covered late submissions and ignored unrelated work.");
    return 0;
}

static int check_pool_growth_retire(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue)
{
    const D3D12_RESOURCE_DESC tex = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2048, 2048, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const bool expect_shared = !!getenv("XS_TEST_POOL_GROWTH_SHARED");
    const GUID *iid = GUID_EXPORT(IID_ID3D12Resource);
    struct xs_mem_pool *pool = &device->mem_pools[0];
    ID3D12Device2Vtbl vtbl = *device->host_dev->lpVtbl;
    struct pool_growth_worker work = {device, iid, &tex};
    struct xs_resource *images[4];
    DWORD entered, done, status;
    unsigned int i;
    HANDLE thread;
    HRESULT hr;

    for (i = 0; i < ARRAYSIZE(images); ++i)
    {
        CHECK(METHOD(device, 44, placed_fn)(device, 0, &tex, D3D12_RESOURCE_STATE_COMMON,
                NULL, iid, (void **)&images[i]));
        EXPECT(images[i]->host_is_pooled && !images[i]->host_pool_idx && !images[i]->host_pool_block);
    }
    EXPECT(!images[0]->host_pool_off && pool->block_count == 1 && pool->blocks[0].size == pool->blocks[0].used);
    IUnknown_Release((IUnknown *)images[0]);
    Sleep(3100);
    EXPECT(device->retired_count == 1 && pool->blocks[0].size == pool->blocks[0].used);

    EXPECT((work.start = CreateEventW(NULL, TRUE, TRUE, NULL)));
    EXPECT((growth_entered = CreateEventW(NULL, TRUE, FALSE, NULL)));
    EXPECT((growth_resume = CreateEventW(NULL, TRUE, FALSE, NULL)));
    growth_host_vtbl = device->host_dev->lpVtbl;
    vtbl.CreateHeap = growth_create_heap;
    device->host_dev->lpVtbl = &vtbl;
    thread = CreateThread(NULL, 0, pool_growth_worker, &work, 0, NULL);
    entered = thread ? WaitForSingleObject(growth_entered, 5000) : WAIT_FAILED;
    hr = entered == WAIT_OBJECT_0 ? present(queue) : E_FAIL;
    SetEvent(growth_resume);
    done = thread ? WaitForSingleObject(thread, 7000) : WAIT_FAILED;
    device->host_dev->lpVtbl = growth_host_vtbl;
    EXPECT(done == WAIT_OBJECT_0 && GetExitCodeThread(thread, &status) && !status);
    EXPECT(SUCCEEDED(hr));
    CloseHandle(thread);
    CloseHandle(work.start);
    CloseHandle(growth_entered);
    CloseHandle(growth_resume);

    EXPECT(!device->retired_count && growth_heap_calls == 1 && work.image->host_is_pooled);
    printf("Retirement during heap creation left %u blocks, new image in block %u at offset %llu\n",
            pool->block_count, work.image->host_pool_block, (unsigned long long)work.image->host_pool_off);
    EXPECT(pool->block_count == (expect_shared ? 1 : 2));
    EXPECT(work.image->host_pool_block == (expect_shared ? 0 : 1) && !work.image->host_pool_off);
    IUnknown_Release((IUnknown *)work.image);
    for (i = 1; i < ARRAYSIZE(images); ++i) IUnknown_Release((IUnknown *)images[i]);
    return 0;
}

/* Redirect a DEFAULT request below XS. This exercises the backing query
 * without exhausting the device's memory. A Vulkan fault-injection layer
 * can instead fail the first local allocation of each size. */
static HRESULT WINAPI backing_create_heap(ID3D12Device2 *iface, const D3D12_HEAP_DESC *desc, REFIID iid, void **out)
{
    D3D12_HEAP_DESC spill = *desc;

    spill.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
    spill.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    spill.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
    return growth_host_vtbl->CreateHeap(iface, &spill, iid, out);
}

static HRESULT WINAPI backing_create_committed(ID3D12Device2 *iface, const D3D12_HEAP_PROPERTIES *props,
        D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE *cv, REFIID iid, void **out)
{
    const D3D12_HEAP_PROPERTIES spill = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE,
            D3D12_MEMORY_POOL_L0, 1, 1};

    return growth_host_vtbl->CreateCommittedResource(iface, &spill, flags, desc, state, cv, iid, out);
}

static int check_pool_backing(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue)
{
    const bool inject = !!getenv("XS_TEST_POOL_DRIVER_FALLBACK");
    const bool buffers = !!getenv("XS_TEST_POOL_BUDGET_BUFFER");
    const UINT64 block_bytes = 64ull << 20, slice_bytes = 16ull << 20;
    const GUID *iid = GUID_EXPORT(IID_ID3D12Resource);
    D3D12_MEMORY_POOL (CDECL *get_pool)(ID3D12Heap *, ID3D12Resource *);
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2048, 2048, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    D3D12_RESOURCE_DESC rt = desc;
    struct xs_mem_pool *pool = &device->mem_pools[buffers ? 1 : 0];
    ID3D12Device2Vtbl vtbl = *device->host_dev->lpVtbl;
    struct xs_resource *resources[5], *replacement, *dedicated;
    D3D12_MEMORY_POOL backing;
    unsigned int i, local = 1;
    HRESULT result;

    get_pool = (void *)GetProcAddress(GetModuleHandleA("wined3d.dll"), "vkd3d_get_memory_pool");
    EXPECT(get_pool && get_pool(NULL, NULL) == D3D12_MEMORY_POOL_UNKNOWN);
    EXPECT(get_pool((ID3D12Heap *)device->host_dev, NULL) == D3D12_MEMORY_POOL_UNKNOWN);
    EXPECT(get_pool(NULL, (ID3D12Resource *)device->host_dev) == D3D12_MEMORY_POOL_UNKNOWN);
    EXPECT(!device->vram_placed_bytes && !pool->block_count);
    if (buffers)
    {
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = slice_bytes;
        desc.Height = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    }

    growth_host_vtbl = device->host_dev->lpVtbl;
    vtbl.CreateHeap = backing_create_heap;
    vtbl.CreateCommittedResource = backing_create_committed;
    if (!inject) device->host_dev->lpVtbl = &vtbl;
    result = METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, iid, (void **)&resources[0]);
    device->host_dev->lpVtbl = growth_host_vtbl;
    CHECK(result);
    EXPECT(resources[0]->host_is_pooled && pool->block_count == 1);
    backing = get_pool(pool->blocks[0].heap, NULL);
    EXPECT(backing == get_pool(NULL, resources[0]->host_res));
    EXPECT(get_pool(pool->blocks[0].heap, resources[0]->host_res) == D3D12_MEMORY_POOL_UNKNOWN);
    if (!inject && backing == D3D12_MEMORY_POOL_UNKNOWN)
    {
        EXPECT(!pool->blocks[0].sysmem && !resources[0]->host_in_sysmem && device->vram_placed_bytes == block_bytes);
        IUnknown_Release((IUnknown *)resources[0]);
        puts("No distinct memory pools, requested placement preserved.");
        return 0;
    }
    EXPECT(backing == D3D12_MEMORY_POOL_L0 && pool->blocks[0].sysmem);
    EXPECT(resources[0]->host_in_sysmem && !device->vram_placed_bytes);

    if (getenv("XS_TEST_POOL_FIT_LARGE"))
    {
        /* Fill the remaining slots without allocating their payloads. The
         * next growth rebuilds the index around the original spill. */
        local = 64;
        EXPECT(pool->block_cap < local && !device->pool_fits[buffers ? 1 : 0]);
        EXPECT((pool->blocks = HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                pool->blocks, local * sizeof(*pool->blocks))));
        for (i = 1; i < local; ++i)
        {
            struct xs_pool_block *full = &pool->blocks[i];

            full->heap = pool->blocks[0].heap;
            ID3D12Heap_AddRef(full->heap);
            full->size = full->used = block_bytes;
            full->sysmem = full->default_heap = true;
            pool->live_bytes += block_bytes;
        }
        pool->block_count = pool->block_cap = local;
    }

    rt.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    rt.Width = rt.Height = 1024;
    if (!inject) device->host_dev->lpVtbl = &vtbl;
    result = METHOD(device, 44, placed_fn)(device, 0, &rt, D3D12_RESOURCE_STATE_COMMON,
            NULL, iid, (void **)&dedicated);
    device->host_dev->lpVtbl = growth_host_vtbl;
    CHECK(result);
    EXPECT(!dedicated->host_is_pooled && dedicated->host_in_sysmem && !dedicated->vram_bytes);
    EXPECT(get_pool(NULL, dedicated->host_res) == D3D12_MEMORY_POOL_L0 && !device->vram_placed_bytes);
    IUnknown_Release((IUnknown *)dedicated);

    for (i = 1; i < ARRAYSIZE(resources); ++i)
    {
        CHECK(METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, iid, (void **)&resources[i]));
        EXPECT(resources[i]->host_is_pooled && resources[i]->host_pool_block == (i == 4 ? local : 0));
        EXPECT(resources[i]->host_in_sysmem == (i < 4));
    }
    EXPECT(pool->block_count == local + 1 && device->vram_placed_bytes == block_bytes);
    if (local > 1) EXPECT(device->pool_fits[buffers ? 1 : 0]);
    EXPECT(get_pool(NULL, resources[4]->host_res) == D3D12_MEMORY_POOL_L1);

    /* A hole in the lower-index spill must not win over available local space. */
    IUnknown_Release((IUnknown *)resources[0]);
    Sleep(3100);
    CHECK(present(queue));
    EXPECT(!device->retired_count);
    CHECK(METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, iid, (void **)&replacement));
    EXPECT(replacement->host_is_pooled && !replacement->host_in_sysmem
            && replacement->host_pool_block == local && replacement->host_pool_off == slice_bytes);
    EXPECT(device->vram_placed_bytes == block_bytes && pool->block_count == local + 1);
    if (inject && buffers && getenv("XS_TEST_POOL_COMPACT"))
    {
        struct xs_resource *fill[2], *compact;

        /* Fill the local block. The recovered hole is physically L0 but
         * still has a DEFAULT heap, so sub-64 KiB binding remains legal. */
        for (i = 0; i < ARRAYSIZE(fill); ++i)
        {
            CHECK(METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                    NULL, iid, (void **)&fill[i]));
            EXPECT(fill[i]->host_is_pooled && fill[i]->host_pool_block == local);
        }
        desc.Width = 256;
        CHECK(METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, iid, (void **)&compact));
        EXPECT(compact->host_is_pooled && compact->host_in_sysmem && !compact->host_pool_block
                && compact->host_pool_size < D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
        EXPECT(get_pool(NULL, compact->host_res) == D3D12_MEMORY_POOL_L0);
        EXPECT(device->vram_placed_bytes == block_bytes && pool->block_count == local + 1);
        IUnknown_Release((IUnknown *)compact);
        for (i = 0; i < ARRAYSIZE(fill); ++i) IUnknown_Release((IUnknown *)fill[i]);
    }
    IUnknown_Release((IUnknown *)replacement);
    for (i = 1; i < ARRAYSIZE(resources); ++i) IUnknown_Release((IUnknown *)resources[i]);
    puts("Pooled and dedicated fallback accounted, local space reused after retirement.");
    return 0;
}

static int check_pool_budget(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue)
{
    const UINT64 block_bytes = 64ull << 20, slice_bytes = 16ull << 20;
    const bool buffers = !!getenv("XS_TEST_POOL_BUDGET_BUFFER");
    const bool expect_reuse = !!getenv("XS_TEST_POOL_BUDGET_REUSE");
    const D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2048, 2048, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const GUID *iid = GUID_EXPORT(IID_ID3D12Resource);
    struct xs_mem_pool *pool = &device->mem_pools[buffers ? 1 : 0];
    struct xs_resource *resources[5], *replacement, *ineligible, *flagged;
    unsigned int i, pooled = 0;

    if (buffers)
    {
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = slice_bytes;
        desc.Height = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    }
    EXPECT(!device->vram_placed_bytes && !pool->block_count);
    for (i = 0; i < ARRAYSIZE(resources); ++i)
    {
        const bool local = !i || (expect_reuse && i < 4);
        const struct xs_resource *r;

        CHECK(METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, iid, (void **)&resources[i]));
        r = resources[i];
        EXPECT(r->host_res && r->host_is_pooled == local && r->host_in_sysmem != local);
        EXPECT(device->vram_placed_bytes == block_bytes && pool->block_count == 1 && !pool->blocks[0].sysmem);
        if (local)
        {
            ++pooled;
            EXPECT(!r->host_pool_block && r->host_pool_idx == (buffers ? 1u : 0u)
                    && r->host_pool_off == i * slice_bytes && r->host_pool_size == slice_bytes);
        }
    }

    IUnknown_Release((IUnknown *)resources[0]);
    Sleep(3100);
    CHECK(present(queue));
    EXPECT(!device->retired_count);
    if (buffers) desc.Width *= 2;
    else desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    CHECK(METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, iid, (void **)&ineligible));
    EXPECT(!ineligible->host_is_pooled && ineligible->host_in_sysmem);
    if (buffers) desc.Width = slice_bytes;
    else desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    CHECK(METHOD(device, 27, committed_fn)(device, &hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED,
            &desc, D3D12_RESOURCE_STATE_COMMON, NULL, iid, (void **)&flagged));
    EXPECT(!flagged->host_is_pooled && flagged->host_in_sysmem);
    CHECK(METHOD(device, 27, committed_fn)(device, &hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, iid, (void **)&replacement));
    EXPECT(replacement->host_is_pooled == expect_reuse && replacement->host_in_sysmem != expect_reuse);
    if (expect_reuse) EXPECT(!replacement->host_pool_block && !replacement->host_pool_off);
    EXPECT(device->vram_placed_bytes == block_bytes && pool->block_count == 1);
    printf("%s budget: %u local placements, %u system-memory spills, retired range reused: %u\n",
            buffers ? "Buffer" : "Texture", pooled, (unsigned int)ARRAYSIZE(resources) - pooled,
            (unsigned int)replacement->host_is_pooled);
    IUnknown_Release((IUnknown *)replacement);
    IUnknown_Release((IUnknown *)ineligible);
    IUnknown_Release((IUnknown *)flagged);
    for (i = 1; i < ARRAYSIZE(resources); ++i) IUnknown_Release((IUnknown *)resources[i]);
    return 0;
}

static int check_pool_budget_mixed(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue)
{
    const UINT64 block_bytes = 64ull << 20;
    const bool expect_reuse = !!getenv("XS_TEST_POOL_BUDGET_REUSE");
    const bool buffers = !!getenv("XS_TEST_POOL_BUDGET_BUFFER");
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2048, 2048, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const GUID *iid = GUID_EXPORT(IID_ID3D12Resource);
    struct xs_mem_pool *pool = &device->mem_pools[buffers];
    struct xs_spill_reserve *spares = &device->spill[buffers];
    const UINT other_count = device->spill[!buffers].count;
    struct xs_resource *resources[5], *spill, *replacement;
    const char *reserve = getenv("XS_TEST_SPILL_HEAPS");
    ID3D12Heap *next = NULL;
    unsigned int count = reserve ? strtoul(reserve, NULL, 10) : 0;
    unsigned int i;

    if (buffers)
    {
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 16ull << 20;
        desc.Height = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    }
    if (reserve)
    {
        EXPECT(spares->count == count && !pool->block_count);
        if (count) next = spares->heaps[count - 1];
    }
    /* With an 80 MiB budget the fifth 16 MiB resource grows the pool in L0. */
    for (i = 0; i < ARRAYSIZE(resources); ++i)
    {
        CHECK(METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, iid, (void **)&resources[i]));
        EXPECT(resources[i]->host_is_pooled && resources[i]->host_pool_block == (i == 4));
        if (reserve) EXPECT(spares->count == count - (count && i == 4));
    }
    if (next) EXPECT(pool->blocks[1].heap == next);
    EXPECT(device->vram_placed_bytes == block_bytes && pool->block_count == 2
            && !pool->blocks[0].sysmem && pool->blocks[1].sysmem);
    desc.Width *= 2;
    CHECK(METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, iid, (void **)&spill));
    EXPECT(!spill->host_is_pooled && spill->host_in_sysmem);

    /* A buffer slice is limited to 16 MiB. Keep the 32 MiB request above
     * as the dedicated control and retire exactly one buffer slice. */
    if (buffers) desc.Width /= 2;
    IUnknown_Release((IUnknown *)resources[0]);
    if (!buffers) IUnknown_Release((IUnknown *)resources[1]);
    Sleep(3100);
    CHECK(present(queue));
    EXPECT(!device->retired_count);
    CHECK(METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, iid, (void **)&replacement));
    EXPECT(replacement->host_is_pooled == expect_reuse && replacement->host_in_sysmem != expect_reuse);
    if (expect_reuse) EXPECT(!replacement->host_pool_block && !replacement->host_pool_off);
    EXPECT(device->vram_placed_bytes == block_bytes && pool->block_count == 2);
    if (reserve) EXPECT(spares->count == count - !!count);
    if (count == 1 && expect_reuse)
    {
        struct xs_resource *more[4];

        if (!buffers) desc.Width /= 2;
        for (i = 0; i < ARRAYSIZE(more); ++i)
        {
            CHECK(METHOD(device, 44, placed_fn)(device, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                    NULL, iid, (void **)&more[i]));
            EXPECT(more[i]->host_is_pooled && more[i]->host_pool_block == 1 + (i == 3));
        }
        EXPECT(!spares->count && pool->block_count == 3 && pool->blocks[2].sysmem);
        EXPECT(device->vram_placed_bytes == block_bytes);
        for (i = 0; i < ARRAYSIZE(more); ++i) IUnknown_Release((IUnknown *)more[i]);
    }
    EXPECT(device->spill[!buffers].count == other_count);
    printf("Mixed budget: spilled with only L0 space available, retired local range reused: %u\n",
            (unsigned int)replacement->host_is_pooled);
    IUnknown_Release((IUnknown *)replacement);
    IUnknown_Release((IUnknown *)spill);
    for (i = buffers ? 1 : 2; i < ARRAYSIZE(resources); ++i) IUnknown_Release((IUnknown *)resources[i]);
    return 0;
}

static int time_pool_allocations(HMODULE dll, struct xs_device *device, const D3D12_RESOURCE_DESC *desc,
        unsigned int seed)
{
    enum { COUNT = 8192 };
    struct xs_resource **images;
    LARGE_INTEGER before, after, frequency;
    unsigned int i;

    EXPECT((images = HeapAlloc(GetProcessHeap(), 0, COUNT * sizeof(*images))));
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&before);
    for (i = 0; i < COUNT; ++i)
    {
        CHECK(METHOD(device, 44, placed_fn)(device, 0, desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&images[i]));
        EXPECT(images[i]->host_is_pooled && images[i]->host_pool_idx == 0 && images[i]->host_pool_block >= seed);
    }
    QueryPerformanceCounter(&after);
    printf("%u placed textures past %u fragmented blocks, %.3f ms\n", COUNT, seed,
            (after.QuadPart - before.QuadPart) * 1000.0 / frequency.QuadPart);
    if (getenv("XS_TEST_POOL_FIT_INDEX")) EXPECT(device->pool_fits[0]);
    for (i = 0; i < COUNT; ++i) IUnknown_Release((IUnknown *)images[i]);
    HeapFree(GetProcessHeap(), 0, images);
    return 0;
}

static int check_pool_fit(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue)
{
    const bool timing = !!getenv("XS_TEST_POOL_FIT_TIMING");
    const unsigned int seed = timing ? 256 : getenv("XS_TEST_POOL_FIT_LARGE") ? 64 : 0;
    const UINT64 block_bytes = 64ull << 20;
    D3D12_RESOURCE_DESC tex = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2048, 2048, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    D3D12_RESOURCE_DESC small_desc = tex;
    struct xs_resource *images[13], *first, *merged;
    struct xs_mem_pool *pool = &device->mem_pools[0];
    UINT64 offset;
    UINT32 i, block, retained = 0;

    if (seed)
    {
        const D3D12_HEAP_DESC desc = {block_bytes, {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1},
                D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, pool->heap_flags};
        ID3D12Heap *heap;

        /* Model already full blocks without allocating their payloads. Normal
         * placement grows the table and constructs the index on the next block. */
        EXPECT(!pool->block_count);
        CHECK(ID3D12Device2_CreateHeap(device->host_dev, &desc, GUID_EXPORT(IID_ID3D12Heap), (void **)&heap));
        EXPECT((pool->blocks = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, seed * sizeof(*pool->blocks))));
        for (i = 0; i < seed; ++i)
        {
            struct xs_pool_block *mock = &pool->blocks[i];

            ID3D12Heap_AddRef(heap);
            mock->heap = heap;
            mock->default_heap = true;
            mock->size = mock->used = block_bytes;
            if (timing)
            {
                unsigned int j;

                mock->free_cap = mock->free_count = 29;
                EXPECT((mock->free_ranges = HeapAlloc(GetProcessHeap(), 0, mock->free_count * sizeof(*mock->free_ranges))));
                for (j = 0; j < mock->free_count; ++j)
                    mock->free_ranges[j] = (struct xs_pool_range){(UINT64)j << 20, 4096};
                mock->used -= mock->free_count * 4096;
            }
            pool->live_bytes += mock->used;
        }
        ID3D12Heap_Release(heap);
        pool->block_count = pool->block_cap = seed;
    }

    small_desc.Width = small_desc.Height = 64;
    if (timing) return time_pool_allocations(dll, device, &small_desc, seed);
    CHECK(METHOD(device, 44, placed_fn)(device, 0, &small_desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&first));
    EXPECT(first->host_is_pooled && first->host_pool_idx == 0 && !first->host_pool_off);
    for (i = 0; i < ARRAYSIZE(images); ++i)
    {
        CHECK(METHOD(device, 44, placed_fn)(device, 0, &tex, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&images[i]));
        EXPECT(images[i]->host_is_pooled && images[i]->host_pool_idx == 0);
    }
    block = images[0]->host_pool_block;
    offset = images[0]->host_pool_off;
    EXPECT(pool->block_count == seed + 4 && block == first->host_pool_block && offset > 0);
    if (getenv("XS_TEST_POOL_FIT_INDEX")) EXPECT(device->pool_fits[0]);
    EXPECT(images[1]->host_pool_block == block && images[1]->host_pool_off == offset + images[0]->host_pool_size);

    IUnknown_Release((IUnknown *)images[0]);
    IUnknown_Release((IUnknown *)images[1]);
    Sleep(3100);
    CHECK(present(queue));
    EXPECT(!device->retired_count);
    tex.Width *= 2;
    CHECK(METHOD(device, 44, placed_fn)(device, 0, &tex, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&merged));
    EXPECT(merged->host_is_pooled && merged->host_pool_idx == 0
            && merged->host_pool_block == block && merged->host_pool_off == offset);

    IUnknown_Release((IUnknown *)first);
    IUnknown_Release((IUnknown *)merged);
    for (i = 2; i < ARRAYSIZE(images); ++i) IUnknown_Release((IUnknown *)images[i]);
    Sleep(3100);
    CHECK(present(queue));
    EXPECT(!device->retired_count && pool->live_bytes == seed * block_bytes);
    for (i = 0; i < pool->block_count; ++i) retained += pool->blocks[i].heap != NULL;
    EXPECT(retained == seed + 2);

    for (i = 0; i < 5; ++i)
    {
        CHECK(METHOD(device, 44, placed_fn)(device, 0, &tex, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&images[i]));
        EXPECT(images[i]->host_is_pooled && images[i]->host_pool_idx == 0);
    }
    EXPECT(pool->block_count == seed + 4);
    for (i = 0; i < 5; ++i) IUnknown_Release((IUnknown *)images[i]);
    puts("Mixed texture alignment, retired span coalescing, block trimming and slot reuse passed.");
    return 0;
}

static int collect_sweep(struct xs_device *device, struct xs_cmd_queue *queue, BOOL async)
{
    unsigned int i;

    Sleep(1050);
    CHECK(present(queue));
    if (async)
    {
        for (i = 0; i < 500 && !InterlockedCompareExchangePointer((void **)&device->raw_sweep_result, NULL, NULL); ++i)
            Sleep(2);
        EXPECT(i < 500);
    }
    return 0;
}

static int sweep(struct xs_device *device, struct xs_cmd_queue *queue, BOOL async)
{
    if (collect_sweep(device, queue, async)) return 1;
    if (async) CHECK(present(queue));
    return 0;
}

/* Overwrite one descriptor with more distinct views than two pressure
 * batches. Keep the final binding and reacquire two candidates between
 * presents, including one whose descriptor is immediately overwritten. */
static int check_sweep_backlog(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue, BOOL async)
{
    enum { VIEWS = 4353 };
    /* Put both live slots in a partial page after a full turn of empty stripes. */
    const UINT first = getenv("XS_TEST_SWEEP_TAIL") ? (XS_DESC_STRIPE_COUNT << XS_DESC_PAGE_SHIFT) + 1 : 0;
    const D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, first + 2,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv = {0};
    struct xs_resource *last, *reused[2], *published = NULL;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    struct xs_desc_heap *heap;
    BYTE *data;
    unsigned int i, n;

    data = VirtualAlloc(NULL, VIEWS * 16 + 4, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    EXPECT(data);
    CHECK(METHOD(device, 14, heap_fn)(device, &desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    srv.Format = DXGI_FORMAT_R16_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.NumElements = 8;
    dst.ptr = (UINT_PTR)heap->shadow_cpu + first * heap->xbox_inc;
    for (i = 0; i < VIEWS; ++i)
    {
        srv.ResourceLocation = (UINT_PTR)data + 4 + 16 * i;
        METHOD(device, 46, srv_fn)(device, NULL, &srv, dst);
    }
    last = heap->entries[first].res;
    EXPECT(last && device->raw_placed_count == VIEWS);
    if (sweep(device, queue, async)) return 3;
    EXPECT(!device->raw_dropped);
    Sleep(1050);
    if (collect_sweep(device, queue, async)) return 4;
    if (async)
    {
        if (getenv("XS_TEST_SWEEP_BORROW"))
        {
            bool private_watch = last->static_upload_watch;
            bool *active = private_watch ? &device->placed_watch_snapshot_active : &device->static_upload_snapshot_active;

            /* The worker already collected the idle views. Model the interval
             * after borrowing the array and before returning it. No submit
             * thread runs in this fixture. Check both owners independently. */
            EXPECT((private_watch ? device->static_upload_watch_count : device->static_upload_count) == VIEWS);
            EnterCriticalSection(&device->lock);
            EXPECT(!*active);
            *active = true;
            LeaveCriticalSection(&device->lock);
            for (i = 0; i < 8 && device->raw_sweep_result; ++i)
                CHECK(present(queue));
            EXPECT(!device->raw_sweep_result && !device->raw_dropped && device->raw_placed_count == VIEWS);
            EnterCriticalSection(&device->lock);
            *active = false;
            LeaveCriticalSection(&device->lock);
            if (collect_sweep(device, queue, async)) return 5;
        }
        if (first)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE empty = {(UINT_PTR)heap->shadow_cpu};
            UINT64 generation;

            /* The worker observed an empty first page. Publish an idle candidate
             * there before the first batch and keep it through all three batches. */
            published = device->raw_placed_res[0];
            EXPECT(published != last && published->raw_idle == XS_RAW_UNNAMED);
            generation = published->raw_use_generation;
            srv.ResourceLocation = published->xbox_va;
            METHOD(device, 46, srv_fn)(device, NULL, &srv, empty);
            EXPECT(heap->entries[0].res == published && published->raw_use_generation != generation);
        }
        CHECK(present(queue));
    }
    EXPECT(device->raw_dropped == 2048 && device->raw_sweep_busy);
    EXPECT(device->raw_placed_count == VIEWS - 2048 && device->raw_sweep_result);
    if (getenv("XS_TEST_SWEEP_STOP"))
    {
        IUnknown_Release((IUnknown *)heap);
        puts("Stopping with a pending sweep batch");
        return 0;
    }
    dst.ptr += heap->xbox_inc;
    for (i = n = 0; i < device->raw_placed_count && n < 2; ++i)
    {
        struct xs_resource *r = device->raw_placed_res[i];

        if (r == last || r == published) continue;
        reused[n++] = r;
        srv.ResourceLocation = r->xbox_va;
        METHOD(device, 46, srv_fn)(device, NULL, &srv, dst);
        EXPECT(heap->entries[first + 1].res == r);
    }
    EXPECT(n == 2);
    CHECK(present(queue));
    EXPECT(device->raw_dropped == 4096 && device->raw_sweep_result);
    /* A new scan may already be due when the last batch arrives. */
    Sleep(1050);
    CHECK(present(queue));
    EXPECT(device->raw_sweep_count == 2u + (async && !!getenv("XS_TEST_SWEEP_BORROW")));
    EXPECT(device->raw_placed_count == 3u + !!published && device->raw_dropped == VIEWS - device->raw_placed_count);
    EXPECT(!device->raw_sweep_result && !device->raw_sweep_busy);
    for (i = 0; i < device->raw_placed_count; ++i)
    {
        struct xs_resource *r = device->raw_placed_res[i];

        EXPECT(r == last || r == reused[0] || r == reused[1] || r == published);
        EXPECT(r->raw_index == i && r->raw_hash_prev && *r->raw_hash_prev == r);
    }
    if (published) EXPECT(heap->entries[0].res == published && published->raw_idle == XS_RAW_ACTIVE);
    EXPECT(heap->entries[first].res == last && heap->entries[first + 1].res == reused[1]);
    IUnknown_Release((IUnknown *)heap);
    puts("Drained idle copies over three presents and retained all reactivated views");
    return 0;
}

static int check_sweep_index(const struct xs_device *device)
{
    UINT32 i, j;

    for (i = 0; i < device->desc_heap_count; ++i)
    {
        const struct xs_desc_heap *heap = device->desc_heaps[i];

        if (heap->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) continue;
        EXPECT(heap->raw_copy_slots);
        for (j = 0; j < heap->desc.NumDescriptors; ++j)
        {
            const struct xs_desc_entry *entry = &heap->entries[j];
            bool expected = (entry->kind == XS_DESC_SRV || entry->kind == XS_DESC_UAV)
                    && entry->res && entry->res->is_raw_placed;

            EXPECT(!!(heap->raw_copy_slots[j / 64] & (1ull << (j % 64))) == expected);
        }
    }
    return 0;
}

static int read_texture_region(HMODULE dll, struct xs_resource *texture, struct xs_cmd_queue *queue,
        void *allocator, ID3D12Fence *fence, HANDLE finished, UINT64 value,
        const D3D12_BOX *box, const void *expected)
{
    const D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_READBACK,
            .CreationNodeMask = 1, .VisibleNodeMask = 1 };
    const D3D12_RESOURCE_DESC buffer = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = TEXTURE_BYTES,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    D3D12_TEXTURE_COPY_LOCATION src = { texture->host_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    D3D12_TEXTURE_COPY_LOCATION dst = { NULL, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            { .PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, TEXTURE_SIDE, TEXTURE_SIDE, 1, ROW_PITCH } } };
    D3D12_RESOURCE_BARRIER barrier = { .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = { texture->host_res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE } };
    struct xs_device *device = texture->dev;
    struct xs_cmd_list *list;
    void *bytes;

    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList),
            (void **)&list));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &heap, 0, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&dst.pResource));
    ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
    ID3D12GraphicsCommandList6_CopyTextureRegion(list->host_cl, &dst, 0, 0, 0, &src, box);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, finished));
    EXPECT(WaitForSingleObject(finished, 15000) == WAIT_OBJECT_0);
    CHECK(ID3D12Resource_Map(dst.pResource, 0, NULL, &bytes));
    EXPECT(!memcmp(bytes, expected, buffer.Width));
    ID3D12Resource_Unmap(dst.pResource, 0, NULL);
    ID3D12Resource_Release(dst.pResource);
    IUnknown_Release((IUnknown *)list);
    return 0;
}

static int read_texture(HMODULE dll, struct xs_resource *texture, struct xs_cmd_queue *queue,
        void *allocator, ID3D12Fence *fence, HANDLE finished, UINT64 value)
{
    return read_texture_region(dll, texture, queue, allocator, fence, finished, value, NULL, texture->cpu_ptr);
}

static int sweep_now(struct xs_device *device, struct xs_cmd_queue *queue)
{
    if (device->raw_sweep_work)
    {
        WaitForThreadpoolWorkCallbacks(device->raw_sweep_work, FALSE);
        if (device->raw_sweep_result) CHECK(present(queue));
    }
    device->raw_sweep_ms = 0;
    CHECK(present(queue));
    if (device->raw_sweep_work)
    {
        WaitForThreadpoolWorkCallbacks(device->raw_sweep_work, FALSE);
        if (device->raw_sweep_result) CHECK(present(queue));
    }
    return 0;
}

static int flush_texture_uploads(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue,
        void *allocator, ID3D12Fence *fence, HANDLE finished, UINT64 value)
{
    void *list;

    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), &list));
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, &list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, finished));
    EXPECT(WaitForSingleObject(finished, 15000) == WAIT_OBJECT_0);
    IUnknown_Release((IUnknown *)list);
    return 0;
}

static int submit_texture_uploads(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue,
        void *allocator, ID3D12Fence *fence, HANDLE finished, UINT64 value)
{
    if (flush_texture_uploads(dll, device, queue, allocator, fence, finished, value)) return 1;
    CHECK(present(queue));
    return 0;
}

/* The raw queue and the rotating cold scan may name the same image. Also
 * exercise the case where more checks succeed than fit in the submission. */
static int check_texture_pressure(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue, HANDLE finished)
{
    typedef UINT64 (__cdecl *texel_offset_fn)(void *, UINT32, UINT32, UINT64, UINT32, UINT32, UINT32, UINT32 *);
    enum { RAW_COUNT = 1024, PLACED_COUNT = 640, TILE = 65536, LIMIT = 8 };
    const D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, RAW_COUNT,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_RESOURCE_DESC tex = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
            .Width = TEXTURE_SIDE, .Height = TEXTURE_SIDE, .DepthOrArraySize = 1, .MipLevels = 1,
            .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc.Count = 1, .Layout = 0x105};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv = {.Format = tex.Format, .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, .Texture2D.MipLevels = 1};
    LONG (WINAPI *notify)(ULONG, void *, ULONG, void *, ULONG) =
            (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    struct xs_resource *placed[PLACED_COUNT];
    struct xs_desc_heap *heap;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    UINT i, capacity, ready = 0, pending = 0;
    ID3D12Fence *fence;
    void *allocator;
    UINT64 before, offset, notice[3] = {0};
    BYTE *data, expected[TEXTURE_BYTES];

    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 14, heap_fn)(device, &desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, D3D12_FENCE_FLAG_NONE, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    data = VirtualAlloc(NULL, (RAW_COUNT + PLACED_COUNT) * TILE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    EXPECT(data);
    for (i = 0; i < RAW_COUNT + PLACED_COUNT; ++i)
        memset(data + i * TILE, 1 + i % 251, TILE);
    for (i = 0; i < RAW_COUNT; ++i)
    {
        srv.ResourceLocation = (UINT_PTR)(data + i * TILE);
        dst.ptr = (UINT_PTR)heap->shadow_cpu + (SIZE_T)i * heap->xbox_inc;
        METHOD(device, 70, srv_fn)(device, &tex, &srv, dst);
    }
    EXPECT(device->raw_dirty_count == RAW_COUNT);
    device->raw_cold_cursor = RAW_COUNT - 256;
    before = device->upload_tex_bytes;
    if (flush_texture_uploads(dll, device, queue, allocator, fence, finished, 1)) return 3;
    EXPECT(device->upload_tex_bytes - before == RAW_COUNT * TEXTURE_BYTES);
    EXPECT(!device->raw_dirty_count);
    CHECK(present(queue));
    if (read_texture(dll, heap->entries[RAW_COUNT - 1].res, queue, allocator, fence, finished, 2)) return 3;
    CHECK(present(queue));

    /* Prime the full checksums of the next queue prefix. These checks
     * consume the drain budget without producing any uploads. The cold
     * scan and the late raw drain then encounter the same two changes. */
    notice[1] = TILE;
    for (i = 0; i < LIMIT; ++i)
    {
        notice[0] = (UINT_PTR)(data + i * TILE);
        EXPECT(!notify(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    }
    CHECK(present(queue));
    if (submit_texture_uploads(dll, device, queue, allocator, fence, finished, 3)) return 3;
    for (i = 0; i < LIMIT + 2; ++i)
    {
        if (i < LIMIT) EXPECT(heap->entries[i].res->last_full_checksum);
        else memset(data + i * TILE, 0x43 + i, TILE);
        notice[0] = (UINT_PTR)(data + i * TILE);
        EXPECT(!notify(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    }
    CHECK(present(queue));
    EXPECT(device->raw_dirty_count == LIMIT + 2);
    device->raw_cold_cursor = 0;
    capacity = queue->held_texs_cap;
    queue->held_texs_cap = LIMIT;
    before = device->upload_tex_bytes;
    if (flush_texture_uploads(dll, device, queue, allocator, fence, finished, 4)) return 3;
    queue->held_texs_cap = capacity;
    printf("Late raw drain copied %llu bytes, remaining %u.\n",
            (unsigned long long)(device->upload_tex_bytes - before), device->raw_dirty_count);
    EXPECT(!device->raw_dirty_count && device->upload_tex_bytes - before == 2 * TEXTURE_BYTES);
    CHECK(present(queue));
    if (read_texture(dll, heap->entries[LIMIT].res, queue, allocator, fence, finished, 5)) return 3;
    if (read_texture(dll, heap->entries[LIMIT + 1].res, queue, allocator, fence, finished, 6)) return 3;
    CHECK(present(queue));

    for (i = 0; i < PLACED_COUNT; ++i)
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(data + (RAW_COUNT + i) * TILE), &tex,
                D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&placed[i]));

    /* A storage write changes a texel outside the periodic checksum. Only
     * the notification prompts a full comparison of this already current tile. */
    if (submit_texture_uploads(dll, device, queue, allocator, fence, finished, 7)) return 4;
    EXPECT(notify && placed[0]->xg_comp);
    offset = METHOD(placed[0]->xg_comp, 6, texel_offset_fn)(placed[0]->xg_comp, 0, 0, 6, 0, 0, 0, NULL);
    EXPECT(offset >= 8 && offset < TILE);
    for (i = 0; i < PLACED_COUNT; ++i)
    {
        EXPECT(placed[i]->uploaded_subres_count == 1 && !placed[i]->cpu_dirty && !placed[i]->last_full_checksum);
        data[(RAW_COUNT + i) * TILE + offset] ^= 0x71;
    }
    notice[0] = (UINT_PTR)(data + RAW_COUNT * TILE);
    notice[1] = PLACED_COUNT * TILE;
    EXPECT(!notify(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    CHECK(present(queue));
    EXPECT(placed[0]->stream_dirty && placed[PLACED_COUNT - 1]->stream_dirty);

    /* Limit the existing output array without changing the amount of work. */
    capacity = queue->held_texs_cap;
    EXPECT(capacity >= PLACED_COUNT);
    queue->held_texs_cap = LIMIT;
    if (submit_texture_uploads(dll, device, queue, allocator, fence, finished, 8)) return 5;
    queue->held_texs_cap = capacity;
    for (i = 0; i < PLACED_COUNT; ++i)
    {
        if (placed[i]->last_full_checksum) ++ready;
        else if (placed[i]->stream_dirty) ++pending;
    }
    EXPECT(ready == LIMIT && pending == PLACED_COUNT - LIMIT);
    for (i = 0; i < PLACED_COUNT && !placed[i]->stream_dirty; ++i) {}
    EXPECT(i < PLACED_COUNT);
    memset(expected, 1 + (RAW_COUNT + i) % 251, sizeof(expected));
    expected[6 * 4] ^= 0x71;
    if (read_texture_region(dll, placed[i], queue, allocator, fence, finished, 9, NULL, expected)) return 6;
    for (i = 0; i < PLACED_COUNT; ++i)
    {
        EXPECT(placed[i]->last_full_checksum && !placed[i]->stream_dirty);
        IUnknown_Release((IUnknown *)placed[i]);
    }
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)heap);
    VirtualFree(data, 0, MEM_RELEASE);
    printf("Verified %u unique raw uploads and %u deferred placed uploads.\n", RAW_COUNT, pending);
    return 0;
}

/* Exercise raw placed SRVs through the public creation and copy paths. Make mip 0
 * unreadable for one submission while an independent image in that batch succeeds. */
static int check_mip_publication(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue, HANDLE finished)
{
    typedef HRESULT (__cdecl *create_comp_fn)(const void *, void **);
    typedef HRESULT (__cdecl *layout_fn)(void *, XG_RESOURCE_LAYOUT *);
    typedef HRESULT (__cdecl *tile_fn)(void *, void *, UINT32, UINT32, const void *, UINT32, UINT32);
    typedef ULONG (__cdecl *release_comp_fn)(void *);
    const D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_RESOURCE_DESC tex = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
            .Width = 256, .Height = 256, .DepthOrArraySize = 1, .MipLevels = 3,
            .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc.Count = 1, .Layout = 0x105};
    const D3D12_BOX box = {0, 0, 0, TEXTURE_SIDE, TEXTURE_SIDE, 1};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv = {.Format = tex.Format, .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, .Texture2D = {2, 1}};
    LONG (WINAPI *notify)(ULONG, void *, ULONG, void *, ULONG) =
            (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    HMODULE xg = LoadLibraryA("xg_xs.dll");
    D3D12_CPU_DESCRIPTOR_HANDLE slots[5];
    struct xs_resource *coarse, *fine, *other;
    struct xs_desc_heap *heap;
    XG_RESOURCE_LAYOUT layout;
    ID3D12Fence *fence;
    void *allocator, *computer, *old_view, *view;
    BYTE *a, *b, *linear, *guard;
    UINT64 notice[3] = {0};
    DWORD protection;
    UINT i;

    EXPECT(xg && notify);
    CHECK(((create_comp_fn)GetProcAddress(xg, "XGCreateTextureComputer"))(&tex, &computer));
    CHECK(METHOD(computer, 2, layout_fn)(computer, &layout));
    a = VirtualAlloc(NULL, layout.SizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    b = VirtualAlloc(NULL, (layout.SizeBytes + 65535) & ~65535ull, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    linear = VirtualAlloc(NULL, tex.Width * tex.Height * 4, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    EXPECT(a && b && linear);
    memset(a, 0x5a, layout.SizeBytes);
    memset(b, 0x73, layout.SizeBytes);
    memset(linear, 0x82, tex.Width * tex.Height * 4);
    CHECK(METHOD(computer, 8, tile_fn)(computer, a, 0, 0, linear, tex.Width * 4, 0));
    METHOD(computer, 1, release_comp_fn)(computer);
    guard = a + layout.Plane[0].BaseOffsetBytes + layout.Plane[0].MipLayout[0].OffsetBytes + 8192;

    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 14, heap_fn)(device, &desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, D3D12_FENCE_FLAG_NONE, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    srv.ResourceLocation = (UINT_PTR)a;
    for (i = 0; i < ARRAYSIZE(slots); ++i)
    {
        slots[i].ptr = (UINT_PTR)heap->shadow_cpu + (SIZE_T)i * heap->xbox_inc;
        METHOD(device, 70, srv_fn)(device, &tex, &srv, slots[i]);
    }
    coarse = heap->entries[0].res;
    EXPECT(coarse && coarse->host_base_mip == 2);
    if (submit_texture_uploads(dll, device, queue, allocator, fence, finished, 1)) return 3;
    memset(linear, 0x5a, TEXTURE_BYTES);
    if (read_texture_region(dll, coarse, queue, allocator, fence, finished, 2, &box, linear)) return 4;
    memcpy(&old_view, (void *)heap->host_cpu_start.ptr, sizeof(old_view));
    EXPECT(old_view && coarse->texture_upload_epoch && coarse->texture_upload_epoch != UINT64_MAX);

    srv.Texture2D.MostDetailedMip = 0;
    srv.Texture2D.MipLevels = 3;
    METHOD(device, 70, srv_fn)(device, &tex, &srv, slots[0]);
    EXPECT(heap->pending_textures && heap->pending_textures->old_res == coarse);
    fine = heap->pending_textures->new_res;
    EXPECT(fine && fine != coarse && !fine->host_base_mip);
    METHOD(device, 24, copy_fn)(device, 1, slots[1], slots[0], desc.Type);
    METHOD(device, 70, srv_fn)(device, &tex, &srv, slots[2]);
    EXPECT(heap->pending_tex_count == 3 && device->pending_tex_total == 3);

    /* A different VA is an immediate replacement despite the identical shape.
     * Copying it over a pending promotion must cancel that promotion. */
    srv.ResourceLocation = (UINT_PTR)b;
    METHOD(device, 70, srv_fn)(device, &tex, &srv, slots[3]);
    other = heap->entries[3].res;
    EXPECT(other && other->cpu_ptr == b && !other->host_base_mip);
    METHOD(device, 24, copy_fn)(device, 1, slots[2], slots[3], desc.Type);
    EXPECT(heap->entries[2].res == other && heap->pending_tex_count == 2);
    EXPECT(VirtualProtect(guard, 4096, PAGE_NOACCESS, &protection));
    if (submit_texture_uploads(dll, device, queue, allocator, fence, finished, 3)) return 5;
    memset(linear, 0x73, TEXTURE_BYTES);
    if (read_texture_region(dll, other, queue, allocator, fence, finished, 4, &box, linear)) return 6;
    CHECK(present(queue));
    memcpy(&view, (void *)heap->host_cpu_start.ptr, sizeof(view));
    EXPECT(view == old_view && heap->entries[0].res == coarse && heap->entries[1].res == coarse);
    EXPECT(device->pending_tex_total == 2 && !device->pending_tex_pub_stat);
    EXPECT(!fine->texture_upload_epoch || fine->texture_upload_epoch == UINT64_MAX);

    EXPECT(VirtualProtect(guard, 4096, protection, &protection));
    notice[0] = (UINT_PTR)a;
    notice[1] = layout.SizeBytes;
    EXPECT(!notify(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
    if (submit_texture_uploads(dll, device, queue, allocator, fence, finished, 5)) return 7;
    memset(linear, 0x82, TEXTURE_BYTES);
    if (read_texture_region(dll, fine, queue, allocator, fence, finished, 6, &box, linear)) return 8;
    CHECK(present(queue));
    memcpy(&view, (void *)heap->host_cpu_start.ptr, sizeof(view));
    EXPECT(view && view != old_view && heap->entries[0].res == fine && heap->entries[1].res == fine);
    EXPECT(heap->entries[2].res == other && heap->entries[4].res == coarse);
    EXPECT(!heap->pending_textures && !heap->pending_tex_count && !device->pending_tex_total);
    EXPECT(device->pending_tex_pub_stat == 2 && !heap->pending_tex_bits[0]);
    printf("Verified static mip promotion, independent upload, pending copy and overwrite.\n");

    if (getenv("XS_TEST_DETACHED_UPLOAD"))
    {
        typedef HRESULT (WINAPI *remap_fn)(void *, UINT, const void *, UINT64, UINT, UINT);
        const struct { UINT kind, first, count; } range = {1, 0, (layout.SizeBytes + 65535) >> 16};
        const struct { UINT64 va; UINT count; const void *ranges; } batch = {(UINT_PTR)b, 1, &range};
        UINT32 token[8] = {0};
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = {(UINT_PTR)token};
        ULONG_PTR count = 1, frame;
        BYTE *page;

        /* Keep a freestanding CPU descriptor and remove both visible names. */
        METHOD(device, 70, srv_fn)(device, &tex, &srv, cpu);
        METHOD(device, 24, copy_fn)(device, 1, slots[2], slots[0], desc.Type);
        METHOD(device, 24, copy_fn)(device, 1, slots[3], slots[0], desc.Type);
        EXPECT(heap->entries[2].res == fine && heap->entries[3].res == fine);
        if (sweep_now(device, queue)) return 9;
        EXPECT(other->raw_idle == XS_RAW_DETACHED_ONLY && other->raw_deferred_dirty);
        EXPECT(fine->raw_idle == XS_RAW_ACTIVE && coarse->raw_idle == XS_RAW_ACTIVE);

        memset(b, 0x41, layout.SizeBytes);
        notice[0] = (UINT_PTR)b;
        EXPECT(!notify(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
        if (submit_texture_uploads(dll, device, queue, allocator, fence, finished, 7)) return 10;
        memset(linear, 0x73, TEXTURE_BYTES);
        if (read_texture_region(dll, other, queue, allocator, fence, finished, 8, &box, linear)) return 11;
        EXPECT(other->raw_idle == XS_RAW_DETACHED_ONLY && !other->in_raw_dirty_list);

        /* The later remap supersedes the write. A detached name still prevents
         * retirement, and copying the token back must replay the remap first. */
        EXPECT((page = VirtualAlloc(NULL, 65536, MEM_RESERVE, PAGE_READWRITE)));
        EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, &frame) && count == 1);
        EXPECT(MapUserPhysicalPages(page, 1, &frame));
        memset(page, 0x96, 65536);
        CHECK(METHOD(queue, 31, remap_fn)(queue, 1, &batch, (UINT_PTR)page, 1, 0));
        EXPECT(other->raw_deferred_remap && !other->in_raw_dirty_list);
        EXPECT(b[0] == 0x96);
        if (sweep_now(device, queue)) return 12;
        EXPECT(other->raw_idle == XS_RAW_DETACHED_ONLY && other->raw_deferred_remap);
        METHOD(device, 24, copy_fn)(device, 1, slots[2], cpu, desc.Type);
        EXPECT(heap->entries[2].res == other && other->raw_idle == XS_RAW_ACTIVE);
        EXPECT(!other->raw_deferred_remap && !other->raw_deferred_dirty && other->cpu_dirty);
        EXPECT(!other->texture_upload_epoch && other->in_raw_dirty_list);
        if (submit_texture_uploads(dll, device, queue, allocator, fence, finished, 9)) return 13;
        memset(linear, 0x96, TEXTURE_BYTES);
        if (read_texture_region(dll, other, queue, allocator, fence, finished, 10, &box, linear)) return 14;
        if (sweep_now(device, queue)) return 15;
        EXPECT(other->raw_idle == XS_RAW_ACTIVE && other->texture_upload_epoch && !other->cpu_dirty);
        EXPECT(VirtualFree(page, 0, MEM_RELEASE));
        EXPECT(VirtualFree(b, 0, MEM_RELEASE));
        b = NULL;
        EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, &frame));
        printf("Verified detached-only retention, deferred writes, remap replay and visible copy.\n");
    }

    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)allocator);
    VirtualFree(linear, 0, MEM_RELEASE);
    VirtualFree(a, 0, MEM_RELEASE);
    if (b) VirtualFree(b, 0, MEM_RELEASE);
    FreeLibrary(xg);
    return 0;
}

struct raw_view_worker
{
    struct xs_device *device;
    const D3D12_RESOURCE_DESC *texture;
    const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *srv;
    const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *uav;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
};

static DWORD WINAPI create_raw_view(void *arg)
{
    const struct raw_view_worker *work = arg;

    if (work->uav)
        METHOD(work->device, 71, uav_fn)(work->device, work->texture, work->uav, work->dst);
    else
        METHOD(work->device, 70, srv_fn)(work->device, work->texture, work->srv, work->dst);
    return 0;
}

static int check_raw_publication(struct xs_device *device, struct xs_desc_heap *heap,
        const D3D12_RESOURCE_DESC *texture, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *srv,
        const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *uav)
{
    struct raw_view_worker work[2];
    struct xs_resource *first, *second;
    HANDLE threads[2];
    UINT64 deadline, live = device->mem_pools[0].live_bytes;
    unsigned int i;
    LONG waiters;

    /* Stop both creators at the allocator, after the cache misses but before
     * either can publish. Wine's critical section counts waiters above zero. */
    EnterCriticalSection(&device->pool_lock);
    for (i = 0; i < ARRAYSIZE(threads); ++i)
    {
        work[i] = (struct raw_view_worker){device, texture, srv, uav, ring_descriptor(heap, i)};
        threads[i] = CreateThread(NULL, 0, create_raw_view, &work[i], 0, NULL);
        if (!threads[i]) break;
    }
    deadline = GetTickCount64() + 5000;
    while ((waiters = ReadAcquire(&device->pool_lock.LockCount)) < 2 && i == ARRAYSIZE(threads)
            && GetTickCount64() < deadline)
        Sleep(1);
    LeaveCriticalSection(&device->pool_lock);
    if (i && WaitForMultipleObjects(i, threads, TRUE, 10000) != WAIT_OBJECT_0) ExitProcess(3);
    while (i) CloseHandle(threads[--i]);
    EXPECT(waiters == 2);
    first = heap->entries[XS_DESC_STATIC_END].res;
    second = heap->entries[XS_DESC_RING_BASE + (1u << XS_DESC_PAGE_SHIFT)].res;
    printf("Concurrent raw views: copies=%u, live pool bytes added=%llu\n",
            device->raw_placed_count, (unsigned long long)(device->mem_pools[0].live_bytes - live));
    EXPECT(first && first == second && first->host_res);
    EXPECT(device->raw_placed_count == 1 && device->raw_placed_res[0] == first);
    EXPECT(first->host_is_pooled && device->mem_pools[0].live_bytes == live + first->host_pool_size);
    return 0;
}

int main(void)
{
    const BOOL alias = !!getenv("XS_TEST_SWEEP_ALIAS");
    const BOOL check_index = !!getenv("XS_TEST_SWEEP_INDEX");
    const BOOL dense = !!getenv("XS_TEST_SWEEP_DENSE");
    const BOOL uav = !!getenv("XS_TEST_UAV");
    const BOOL publication = !!getenv("XS_TEST_RAW_PUBLICATION");
    const BOOL reactivate = !!getenv("XS_TEST_RAW_REACTIVATE");
    const BOOL async = !getenv("XS_RAW_SWEEP_ASYNC") || strcmp(getenv("XS_RAW_SWEEP_ASYNC"), "0");
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, XS_DESC_HEAP_HOST_MAX,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv_desc = {0};
    D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC uav_desc = {0};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_RESOURCE_DESC tex = {0};
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_desc_heap *heap;
    struct xs_resource *first, *second, *ordinary = NULL;
    ID3D12Resource *first_host;
    ID3D12Fence *fence;
    void *list, *allocator, *first_memory, *second_memory, *ordinary_memory = NULL;
    HANDLE finished = CreateEventW(NULL, FALSE, FALSE, NULL);
    UINT64 fence_value = 1;
    unsigned int i;
    DWORD old_protection;

    EXPECT(dll && finished);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    if (getenv("XS_TEST_POOL_GROWTH"))
    {
        int status = check_pool_growth(dll, device);

        IUnknown_Release((IUnknown *)device);
        CloseHandle(finished);
        return status;
    }
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    if (getenv("XS_TEST_TEXTURE_PRESSURE") || getenv("XS_TEST_MIP_PUBLICATION") || getenv("XS_TEST_DETACHED_UPLOAD"))
    {
        int status = getenv("XS_TEST_TEXTURE_PRESSURE")
                ? check_texture_pressure(dll, device, queue, finished)
                : check_mip_publication(dll, device, queue, finished);
        IUnknown_Release((IUnknown *)queue);
        IUnknown_Release((IUnknown *)device);
        CloseHandle(finished);
        return status;
    }
    if (getenv("XS_TEST_SWEEP_BACKLOG"))
    {
        int status = check_sweep_backlog(dll, device, queue, async);

        IUnknown_Release((IUnknown *)queue);
        IUnknown_Release((IUnknown *)device);
        CloseHandle(finished);
        return status;
    }
    if (getenv("XS_TEST_POOL_GROWTH_RETIRE") || getenv("XS_TEST_RETIRE_WINDOW"))
    {
        int status = getenv("XS_TEST_RETIRE_WINDOW") ? check_retire_window(dll, device, queue)
                : check_pool_growth_retire(dll, device, queue);

        IUnknown_Release((IUnknown *)queue);
        IUnknown_Release((IUnknown *)device);
        CloseHandle(finished);
        return status;
    }
    if (getenv("XS_TEST_POOL_FIT"))
    {
        int status = check_pool_fit(dll, device, queue);

        IUnknown_Release((IUnknown *)queue);
        IUnknown_Release((IUnknown *)device);
        CloseHandle(finished);
        return status;
    }
    if (getenv("XS_TEST_POOL_BUDGET") || getenv("XS_TEST_POOL_BACKING"))
    {
        int status = getenv("XS_TEST_POOL_BACKING") ? check_pool_backing(dll, device, queue)
                : getenv("XS_TEST_POOL_BUDGET_MIXED") ? check_pool_budget_mixed(dll, device, queue)
                : check_pool_budget(dll, device, queue);

        IUnknown_Release((IUnknown *)queue);
        IUnknown_Release((IUnknown *)device);
        CloseHandle(finished);
        return status;
    }
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), &list));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    EXPECT(heap->ring_pt);
    first_memory = VirtualAlloc(NULL, BACKING_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    second_memory = VirtualAlloc(NULL, alias ? 4 * BACKING_BYTES : BACKING_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    EXPECT(first_memory && second_memory);
    if (publication || reactivate) memset(first_memory, 0x5a, TEXTURE_BYTES);
    for (i = 0; i < TEXTURE_BYTES; ++i)
        ((BYTE *)second_memory)[i] = (BYTE)(i * 13 + (i >> 8));
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = tex.Height = TEXTURE_SIDE;
    tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    srv_desc.Format = tex.Format;
    srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_desc.Texture2D.MipLevels = 1;
    EXPECT(!alias || !uav);
    /* Make the older copy span several buckets, with a newer view of the
     * same address ahead of it in both the exact and first page chains. */
    if (alias) tex.Height = 3 * BACKING_BYTES / ROW_PITCH;
    srv_desc.ResourceLocation = (UINT_PTR)(alias ? second_memory : first_memory);
    if (uav)
    {
        tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        uav_desc.Format = tex.Format;
        uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uav_desc.ResourceLocation = (UINT_PTR)first_memory;
        if (publication)
        {
            if (check_raw_publication(device, heap, &tex, NULL, &uav_desc)) return 2;
        }
        else METHOD(device, 71, uav_fn)(device, &tex, &uav_desc, ring_descriptor(heap, 0));
        tex.Flags = 0;
    }
    else if (publication)
    {
        if (check_raw_publication(device, heap, &tex, &srv_desc, NULL)) return 2;
    }
    else
        METHOD(device, 70, srv_fn)(device, &tex, &srv_desc, ring_descriptor(heap, 0));
    first = heap->entries[XS_DESC_STATIC_END].res;
    EXPECT(first && first->host_res && device->raw_placed_count == 1 && heap->ring_pt[XS_DESC_STATIC_PAGES]);
    first_host = first->host_res;
    tex.Height = TEXTURE_SIDE;
    srv_desc.ResourceLocation = (UINT_PTR)second_memory;
    for (i = 1; i < XS_DESC_POOL_PAGES; ++i)
        METHOD(device, 70, srv_fn)(device, &tex, &srv_desc, ring_descriptor(heap, i));
    EXPECT(heap->ring_pt[XS_DESC_RING_PAGE0 + XS_DESC_POOL_PAGES - 1]);
    second = heap->entries[XS_DESC_RING_BASE + (1u << XS_DESC_PAGE_SHIFT)].res;
    EXPECT(second && second != first && device->raw_placed_count == 2);
    if (alias)
    {
        const struct xs_va_index_ent *entries = device->raw_range_index.ents;
        UINT32 e = first->raw_range_head;

        EXPECT(e && second->raw_range_head && entries[e].raw.next_page);
        EXPECT(entries[e].raw.prev == second->raw_range_head);
        EXPECT(second->raw_hash_next == first && first->raw_hash_prev == &second->raw_hash_next);
    }

    if (dense)
    {
        enum { FIRST = 16, VIEWS = XS_DESC_RING_BASE - FIRST };
        const D3D12_SHADER_RESOURCE_VIEW_DESC srv = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM,
                .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
                .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, .Texture2D.MipLevels = 1};
        D3D12_CPU_DESCRIPTOR_HANDLE src = {(UINT_PTR)heap->shadow_cpu + FIRST * heap->xbox_inc};

        EXPECT(FIRST + VIEWS <= XS_DESC_RING_BASE);
        EXPECT((ordinary_memory = VirtualAlloc(NULL, BACKING_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)ordinary_memory, &tex, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&ordinary));
        METHOD(device, 18, owned_srv_fn)(device, ordinary, &srv, src);
        for (i = 1; i < VIEWS; i *= 2)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE dst = {src.ptr + i * heap->xbox_inc};

            METHOD(device, 24, copy_fn)(device, min(i, VIEWS - i), dst, src, heap_desc.Type);
        }
        EXPECT(heap->entries[FIRST + VIEWS - 1].res == ordinary);
    }

    if (check_index)
    {
        const D3D12_DESCRIPTOR_HEAP_DESC scratch_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
        struct xs_desc_heap *scratch;
        D3D12_CPU_DESCRIPTOR_HANDLE src, dst = {(UINT_PTR)heap->shadow_cpu};

        CHECK(METHOD(device, 14, heap_fn)(device, &scratch_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&scratch));
        src.ptr = (UINT_PTR)scratch->shadow_cpu;
        METHOD(device, 70, srv_fn)(device, &tex, &srv_desc, src);
        METHOD(device, 24, copy_fn)(device, 1, dst, src, heap_desc.Type);
        memcpy((BYTE *)dst.ptr + heap->xbox_inc, (const void *)src.ptr, heap->xbox_inc);
        IUnknown_Release((IUnknown *)scratch);
        EXPECT(!check_sweep_index(device));
    }

    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, &list);
    CHECK(METHOD(device, 36, fence_fn)(device, 0, D3D12_FENCE_FLAG_NONE,
            GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, finished));
    EXPECT(WaitForSingleObject(finished, 15000) == WAIT_OBJECT_0 && device->submit_epoch > 0);
    if (check_index)
    {
        EXPECT(heap->entries[0].res == second && heap->entries[1].res == second);
        EXPECT(!check_sweep_index(device));
    }
    if (publication && !uav && !alias && read_texture(dll, first, queue, allocator, fence, finished, ++fence_value))
        return 5;
    if (read_texture(dll, second, queue, allocator, fence, finished, ++fence_value)) return 5;
    for (i = 0; i < 5; ++i)
        CHECK(present(queue));
    /* Finish the pre-eviction scan. The next present would otherwise
     * consume this result instead of starting the first post-eviction scan. */
    if (device->raw_sweep_work)
    {
        WaitForThreadpoolWorkCallbacks(device->raw_sweep_work, FALSE);
        if (device->raw_sweep_result) CHECK(present(queue));
    }
    METHOD(device, 70, srv_fn)(device, &tex, &srv_desc, ring_descriptor(heap, XS_DESC_POOL_PAGES));
    EXPECT(!heap->ring_pt[XS_DESC_STATIC_PAGES] && heap->entries[XS_DESC_STATIC_END].res == first);
    EXPECT(heap->ring_pt[XS_DESC_RING_PAGE0 + XS_DESC_POOL_PAGES]);
    printf("Evicted a real descriptor page after submit epoch %llu\n", (unsigned long long)device->submit_epoch);

    if (reactivate)
    {
        const BOOL deferred = !!getenv("XS_TEST_RAW_DEFERRED");
        LONG (WINAPI *notify)(ULONG, void *, ULONG, void *, ULONG) =
                (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
        D3D12_CPU_DESCRIPTOR_HANDLE dst = ring_descriptor(heap, 0);
        UINT64 notice[] = {(UINT_PTR)first_memory, TEXTURE_BYTES, 0};
        struct xs_desc_entry *entry = &heap->entries[XS_DESC_STATIC_END];
        UINT64 generation = first->raw_use_generation;

        EXPECT(notify && !alias && !uav && !publication);
        if (sweep(device, queue, async)) return 3;
        EXPECT(entry->res == first && first->raw_idle == XS_RAW_UNNAMED && !first->raw_deferred_dirty);
        if (deferred)
        {
            memset(first_memory, 0x3c, TEXTURE_BYTES);
            EXPECT(!notify(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
            CHECK(present(queue));
            EXPECT(first->raw_idle == XS_RAW_UNNAMED && first->raw_deferred_dirty);
        }

        /* Populate the page through a neighbour. Explicitly recreating
         * the first view here would wake its copy through the VA cache. */
        dst.ptr += heap->xbox_inc;
        METHOD(device, 70, srv_fn)(device, &tex, &srv_desc, dst);
        EXPECT(heap->ring_pt[XS_DESC_STATIC_PAGES]);
        if (read_texture(dll, first, queue, allocator, fence, finished, ++fence_value)) return 7;
        EXPECT(entry->res == first && first->raw_use_generation > generation);
        memset(first_memory, 0xa5, TEXTURE_BYTES);
        EXPECT(!notify(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0));
        CHECK(present(queue));
        if (read_texture(dll, first, queue, allocator, fence, finished, ++fence_value)) return 8;
        EXPECT(first->raw_idle == XS_RAW_ACTIVE && !first->raw_deferred_dirty);
        if (check_index) EXPECT(!check_sweep_index(device));
        printf("Matched %u bytes on page reactivation and after storage write (async=%u, deferred=%u)\n",
                (unsigned int)TEXTURE_BYTES, async, deferred);
        goto done;
    }

    for (i = 0; i < 3; ++i)
        if (sweep(device, queue, async)) return 3;
    EXPECT(!heap->entries[XS_DESC_STATIC_END].res);
    if (check_index) EXPECT(!check_sweep_index(device));
    if (uav)
    {
        EXPECT(device->raw_placed_count == 2 && device->raw_placed_res[0] == first && !device->raw_dropped);
        printf("Retained a cached UAV with readable backing after clearing its ghost descriptor\n");
        EXPECT(VirtualProtect(first_memory, BACKING_BYTES, PAGE_NOACCESS, &old_protection));
        if (sweep(device, queue, async)) return 4;
    }
    EXPECT(device->raw_placed_count == 1 && device->raw_placed_res[0] == second && device->raw_dropped == 1);
    /* Unlinking the cache entry precedes the asynchronous range removal
     * and enqueue. Wait for publication under the same lock as the worker. */
    for (i = 0; i < 500; ++i)
    {
        UINT32 j;
        BOOL retired = FALSE;

        EnterCriticalSection(&device->lock);
        for (j = 0; j < device->retired_count; ++j)
        {
            const struct xs_retired_host_res *entry = &device->retired_res[device->retired_first + j];

            if (entry->res == first_host && entry->retire_epoch == (UINT64)device->submit_epoch)
            {
                retired = TRUE;
                break;
            }
        }
        LeaveCriticalSection(&device->lock);
        if (retired) break;
        Sleep(2);
    }
    EXPECT(i < 500);
    if (alias)
    {
        const struct xs_va_index *ix = &device->raw_range_index;
        UINT32 e = second->raw_range_head;

        EXPECT(e && ix->ents[e].res == second && !ix->ents[e].next && !ix->ents[e].raw.prev);
        EXPECT(second->raw_hash_prev && *second->raw_hash_prev == second && !second->raw_hash_next);
        for (i = 1; i < ix->ent_count; ++i)
            EXPECT(!ix->ents[i].res || ix->ents[i].res == second);
    }
    second = heap->entries[XS_DESC_RING_BASE + (1u << XS_DESC_PAGE_SHIFT)].res;
    EXPECT(second && second == device->raw_placed_res[0]);
    if (read_texture(dll, second, queue, allocator, fence, finished, ++fence_value)) return 6;
    printf("Kept the reachable texture and retired the evicted copy through the grace queue (async=%u, uav=%u)\n",
            async, uav);
    printf("Matched %u GPU-readback bytes before and after the eviction\n", (unsigned int)TEXTURE_BYTES);

done:
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)heap);
    if (ordinary) IUnknown_Release((IUnknown *)ordinary);
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)queue);
    EXPECT(!IUnknown_Release((IUnknown *)device));
    CloseHandle(finished);
    VirtualFree(first_memory, 0, MEM_RELEASE);
    VirtualFree(second_memory, 0, MEM_RELEASE);
    if (ordinary_memory) VirtualFree(ordinary_memory, 0, MEM_RELEASE);
    return 0;
}

/* Drive the XS placement and submission ABI with software Vulkan. */
#include "d3d12_xs_private.h"

#include <stdio.h>

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s returned %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);

enum { PAGE = 65536, WINDOW = 1024, PREFIX = PAGE - WINDOW / 2, PASSES = 10, POOL_FRAMES = 262144, BANK_TILES = 1024 };
enum { CPU_PAGE = 4096, FALLBACK_WIDTH = 3 * CPU_PAGE + 3, RESULT_STRIDE = WINDOW + 16 };
enum { SCRATCH_COPY_FIRST = 128, SCRATCH_COPY_WORDS = 64, SCRATCH_COPIES = 512 };

enum sparse_view_remap
{
    SPARSE_VIEW_STABLE,
    SPARSE_VIEW_FRAGMENTED,
    SPARSE_VIEW_WITH_OVERLAP,
    SPARSE_VIEW_WITH_MANY_OVERLAPS,
};

static int watch_timing(HMODULE dll, struct xs_device *device, HANDLE finished,
        bool remap, bool relevant_remap, bool many_leases, bool dense, bool clean, bool equal,
        enum sparse_view_remap view_mode)
{
    enum { FRAMES = 256, ALIASES = 4096, MEASURED = 64, WARMUP = 8, SAMPLES = 32,
            VIEWS = 512, OVERLAP_VIEWS = 160, OVERLAP_TILES = 128, OVERLAP_FRAMES = 3072,
            MANY_OVERLAP_VIEWS = 1893, MANY_OVERLAP_TILES = 11, MANY_OVERLAP_FRAMES = 2560,
            REGION = 2 * 1024 * 1024 };
    const bool view_remap = view_mode == SPARSE_VIEW_FRAGMENTED;
    const bool short_views = view_mode == SPARSE_VIEW_WITH_MANY_OVERLAPS;
    const bool lease_rebind = short_views || view_mode == SPARSE_VIEW_WITH_OVERLAP;
    const unsigned int extra_frames = remap || view_remap || lease_rebind ? 2 : 0;
    const unsigned int frame_count = short_views ? MANY_OVERLAP_FRAMES : lease_rebind ? OVERLAP_FRAMES : FRAMES;
    const unsigned int view_count = short_views ? MANY_OVERLAP_VIEWS : lease_rebind ? OVERLAP_VIEWS : many_leases ? VIEWS : 0;
    const unsigned int overlap_tiles = short_views ? MANY_OVERLAP_TILES : OVERLAP_TILES;
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = (UINT64)frame_count * PAGE,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list;
    struct xs_resource *source;
    struct xs_resource *views[MANY_OVERLAP_VIEWS];
    ID3D12Resource *result;
    ID3D12Fence *fence;
    void *allocator;
    ULONG_PTR frames[OVERLAP_FRAMES + 2], count = frame_count + extra_frames;
    BYTE *data, *aliases = NULL, *outside = NULL, *outside_base = NULL, *late_alias = NULL;
    UINT32 *values, pass, i;
    LARGE_INTEGER before, after, frequency;
    UINT64 ticks = 0;

    EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == frame_count + extra_frames);
    EXPECT((data = VirtualAlloc(NULL, (SIZE_T)frame_count * PAGE, MEM_RESERVE, PAGE_READWRITE)));
    if (view_remap)
    {
        ULONG_PTR reverse[FRAMES];

        for (i = 0; i < FRAMES; ++i) reverse[i] = frames[FRAMES - 1 - i];
        EXPECT(MapUserPhysicalPages(data, FRAMES, reverse));
    }
    else if (lease_rebind)
    {
        EXPECT((aliases = VirtualAlloc(NULL, 2 * PAGE, MEM_RESERVE, PAGE_READWRITE)));
        EXPECT(MapUserPhysicalPages(data, frame_count, frames));
        EXPECT(MapUserPhysicalPages(aliases, 2, frames + frame_count));
    }
    else
    {
        EXPECT((aliases = VirtualAlloc(NULL, 2 * ALIASES * PAGE, MEM_RESERVE, PAGE_READWRITE)));
        EXPECT(MapUserPhysicalPages(data, FRAMES, frames));
        for (i = 0; i < ALIASES; ++i)
            EXPECT(MapUserPhysicalPages(aliases + 2 * i * PAGE, 1, frames + i % FRAMES));
    }
    if (remap)
    {
        EXPECT((outside_base = VirtualAlloc(NULL, 4 * REGION, MEM_RESERVE, PAGE_READWRITE)));
        outside = (BYTE *)(((UINT_PTR)outside_base + 2 * REGION - 1) & ~(REGION - 1));
        EXPECT((late_alias = VirtualAlloc(NULL, PAGE, MEM_RESERVE, PAGE_READWRITE)));
    }

    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)data, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&source));
    EXPECT(source->sparse);
    if (lease_rebind)
    {
        desc.Width = 2 * PAGE;
        CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)aliases, &desc,
                D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&views[0]));
        EXPECT(views[0]->sparse);
        desc.Width = overlap_tiles * PAGE;
        for (i = 1; i < view_count; ++i)
        {
            unsigned int offset = (i - 1) * (frame_count - overlap_tiles) / (view_count - 2);

            CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(data + (SIZE_T)offset * PAGE),
                    &desc, D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&views[i]));
            EXPECT(views[i]->sparse && views[i] != views[i - 1]);
        }
    }
    else if (many_leases)
    {
        desc.Width = PAGE;
        for (i = 0; i < view_count; ++i)
        {
            CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(aliases + 2 * i * PAGE), &desc,
                    D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&views[i]));
            EXPECT(views[i]->sparse);
        }
    }
    desc.Width = (SAMPLES + (lease_rebind ? 2 : 0)) * sizeof(*values);
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&values));
    for (i = 0; i < SAMPLES; ++i)
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, i * sizeof(*values), source->host_res,
                (frame_count / SAMPLES * i + 1) * PAGE - CPU_PAGE, sizeof(*values));
    if (lease_rebind)
        for (i = 0; i < 2; ++i)
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, result, (SAMPLES + i) * sizeof(*values),
                    views[0]->host_res, i * PAGE, sizeof(*values));
    CHECK(METHOD(list, 9, close_fn)(list));
    EXPECT(QueryPerformanceFrequency(&frequency));
    for (pass = 1; pass <= MEASURED + WARMUP; ++pass)
    {
        UINT32 remapped_sample = UINT32_MAX;

        if (relevant_remap)
        {
            if (pass % 8)
            {
                remapped_sample = pass % 2;
                EXPECT(MapUserPhysicalPages(outside, 1, &frames[remapped_sample * FRAMES / SAMPLES]));
                *(UINT32 *)(outside + PAGE - CPU_PAGE) = pass;
            }
            else EXPECT(MapUserPhysicalPages(outside, 1, NULL));
        }
        else if (outside) EXPECT(MapUserPhysicalPages(outside, 1, &frames[FRAMES + pass % 2]));
        if (late_alias && pass == 4)
        {
            /* The newly mapped address supplies the only write to sample
             * zero on this pass. Its parent frame is already leased. */
            EXPECT(MapUserPhysicalPages(late_alias, 1, frames));
            *(UINT32 *)(late_alias + PAGE - CPU_PAGE) = pass;
        }
        if (view_remap)
        {
            EXPECT(MapUserPhysicalPages(data, 1, &frames[FRAMES + pass % 2]));
            for (i = 0; i < SAMPLES; ++i)
                *(UINT32 *)(data + (FRAMES / SAMPLES * i + 1) * PAGE - CPU_PAGE) = pass;
        }
        else if (lease_rebind)
        {
            ULONG_PTR order[] = {frames[frame_count + pass % 2], frames[frame_count + 1 - pass % 2]};

            if (pass == WARMUP)
            {
                IUnknown_Release((IUnknown *)views[view_count - 1]);
                views[view_count - 1] = NULL;
            }
            EXPECT(MapUserPhysicalPages(aliases, 2, order));
            *(UINT32 *)aliases = 0x81000000u + pass;
            *(UINT32 *)(aliases + PAGE) = 0x82000000u + pass;
            for (i = 0; i < SAMPLES; ++i)
                *(UINT32 *)(data + (frame_count / SAMPLES * i + 1) * PAGE - CPU_PAGE) = pass;
        }
        else if (dense)
        {
            for (i = 0; i < ALIASES; ++i)
                *(UINT32 *)(aliases + (2 * i + 1) * PAGE - CPU_PAGE) = equal ? 1 : pass;
        }
        else if (clean)
        {
            if (pass == 1)
                for (i = 0; i < SAMPLES; ++i)
                    *(UINT32 *)(data + (FRAMES / SAMPLES * i + 1) * PAGE - CPU_PAGE) = 1;
        }
        else if (pass == 2)
        {
            /* The contiguous source yields more dirty pages than one GameOS result. */
            for (i = 0; i < FRAMES * PAGE; i += CPU_PAGE) data[i] = 2;
        }
        else
        {
            for (i = late_alias && pass == 4 ? 1 : 0; i < SAMPLES; ++i)
            {
                UINT32 alias = ((pass + i) % (ALIASES / FRAMES)) * FRAMES + FRAMES / SAMPLES * i;

                if (i != remapped_sample) *(UINT32 *)(aliases + (2 * alias + 1) * PAGE - CPU_PAGE) = pass;
            }
        }
        QueryPerformanceCounter(&before);
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        QueryPerformanceCounter(&after);
        if (pass > WARMUP) ticks += after.QuadPart - before.QuadPart;
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass, finished));
        EXPECT(WaitForSingleObject(finished, 5000) == WAIT_OBJECT_0);
        for (i = 0; i < SAMPLES; ++i) EXPECT(values[i] == ((clean || equal) ? 1 : pass));
        if (lease_rebind) EXPECT(values[SAMPLES] == 0x81000000u + pass && values[SAMPLES + 1] == 0x82000000u + pass);
    }
    if (view_remap)
        printf("%u fragments, one view remap and %u fenced readbacks per pass, %.3f ms/submit\n",
                FRAMES, SAMPLES, 1000.0 * ticks / frequency.QuadPart / MEASURED);
    else if (lease_rebind)
        printf("%u overlapping views, one two-tile swap and %u fenced readbacks per pass, %.3f ms/submit\n",
                view_count - 2, SAMPLES + 2, 1000.0 * ticks / frequency.QuadPart / MEASURED);
    else
        printf("%u scattered aliases, %u leases and %u fenced readbacks per pass, %.3f ms/submit%s\n",
                ALIASES, 1 + (many_leases ? VIEWS : 0), SAMPLES, 1000.0 * ticks / frequency.QuadPart / MEASURED,
                clean ? " with no further writes" : dense ? " with every alias dirty" : relevant_remap ? " with tracked remaps"
                : remap ? " with unrelated remaps" : "");
    ID3D12Resource_Unmap(result, 0, NULL);
    ID3D12Resource_Release(result);
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)source);
    for (i = 0; i < view_count; ++i)
        if (views[i]) IUnknown_Release((IUnknown *)views[i]);
    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)queue);
    if (aliases) EXPECT(VirtualFree(aliases, 0, MEM_RELEASE));
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    if (outside) EXPECT(VirtualFree(outside_base, 0, MEM_RELEASE) && VirtualFree(late_alias, 0, MEM_RELEASE));
    EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames));
    return 0;
}

static int check_idle_copy(HMODULE dll, struct xs_cmd_queue *queue, void *allocator, ID3D12Resource *upload,
        ID3D12Resource *readback, ID3D12Fence *fence, HANDLE finished, UINT64 value)
{
    struct xs_cmd_list *list;
    BYTE *data;

    CHECK(METHOD(queue->dev, 12, list_fn)(queue->dev, 0, queue->m_Type, allocator,
            NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, 0, upload, 0, 4);
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(ID3D12Device2_GetDeviceRemovedReason(queue->dev->host_dev));
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, finished));
    EXPECT(WaitForSingleObject(finished, 5000) == WAIT_OBJECT_0);
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data));
    EXPECT(data[0] == 0xa5 && data[3] == 0xa5);
    ID3D12Resource_Unmap(readback, 0, NULL);
    IUnknown_Release((IUnknown *)list);
    return 0;
}

struct sparse_upload_probe
{
    ID3D12Fence *fence;
    HANDLE release;
    BYTE *alias_va, *new_bytes;
    ULONG_PTR frame;
    UINT64 value;
    LONG released;
};

static DWORD WINAPI release_sparse_upload_slot(void *arg)
{
    struct sparse_upload_probe *probe = arg;
    bool mapped = true;

    WaitForSingleObject(probe->release, 125);
    if (probe->new_bytes)
    {
        memset(probe->new_bytes, 0x6e, 4);
        mapped = MapUserPhysicalPages(probe->alias_va, 1, &probe->frame);
    }
    InterlockedExchange(&probe->released, 1);
    return FAILED(ID3D12Fence_Signal(probe->fence, probe->value)) || !mapped;
}

static int check_sparse_upload_slot(HMODULE dll, struct xs_cmd_queue *queue, void *allocator,
        struct xs_resource *alias, BYTE *alias_va, BYTE *writer, BYTE *next, ULONG_PTR *frames,
        ID3D12Resource *upload, ID3D12Resource *readback, ID3D12Fence *fence, HANDLE finished,
        bool eager, bool wait_on_equal)
{
    struct sparse_upload_probe probe = {.alias_va = alias_va, .frame = frames[1]};
    ID3D12Fence *saved_fence;
    struct xs_cmd_list *seed, *list;
    UINT64 saved_value, saved_next;
    UINT32 slot, saved_epoch, pass;
    bool waited[3];
    double submit_ms[ARRAYSIZE(waited)];
    LARGE_INTEGER before, after, frequency;
    BYTE *data;

    EXPECT(MapUserPhysicalPages(alias_va, 1, frames));
    CHECK(METHOD(queue->dev, 12, list_fn)(queue->dev, 0, queue->m_Type, allocator,
            NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&seed));
    ID3D12GraphicsCommandList6_CopyBufferRegion(seed->host_cl, alias->host_res, 4, upload, 0, 4);
    CHECK(METHOD(seed, 9, close_fn)(seed));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&seed);
    CHECK(METHOD(queue->dev, 12, list_fn)(queue->dev, 0, queue->m_Type, allocator,
            NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, 0, alias->host_res, 0, 8);
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, finished));
    EXPECT(WaitForSingleObject(finished, 5000) == WAIT_OBJECT_0);
    IUnknown_Release((IUnknown *)seed);
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data));
    EXPECT(data[0] == 0x11 && data[3] == 0x11 && data[4] == 0xa5 && data[7] == 0xa5);
    EXPECT(QueryPerformanceFrequency(&frequency));

    CHECK(ID3D12Device2_CreateFence(queue->dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
            GUID_EXPORT(IID_ID3D12Fence), (void **)&probe.fence));
    EXPECT((probe.release = CreateEventW(NULL, FALSE, FALSE, NULL)));
    slot = queue->upload_slot;
    saved_fence = queue->upload_fence;
    saved_value = queue->upload_slot_fence_val[slot];
    saved_next = queue->upload_fence_val;
    saved_epoch = queue->upload_epoch_slots & (1u << slot);
    queue->upload_fence = probe.fence;
    queue->upload_fence_val = ARRAYSIZE(waited);
    queue->upload_epoch_slots &= ~(1u << slot);
    for (pass = 0; pass < ARRAYSIZE(waited); ++pass)
    {
        DWORD status;
        HANDLE thread;

        if (pass == 1) ((volatile BYTE *)writer)[PREFIX] = 0x11;
        if (pass == 2)
        {
            writer[PREFIX] = 0x5c;
            probe.new_bytes = next + PREFIX;
        }
        EXPECT(queue->upload_slot == slot);
        queue->upload_slot_fence_val[slot] = probe.value = pass + 1;
        probe.released = 0;
        EXPECT((thread = CreateThread(NULL, 0, release_sparse_upload_slot, &probe, 0, NULL)));
        EXPECT(QueryPerformanceCounter(&before));
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        EXPECT(QueryPerformanceCounter(&after));
        submit_ms[pass] = 1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart;
        waited[pass] = InterlockedCompareExchange(&probe.released, 0, 0) != 0;
        EXPECT(SetEvent(probe.release));
        EXPECT(WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0 && GetExitCodeThread(thread, &status) && !status);
        CloseHandle(thread);
        ResetEvent(probe.release);
        CHECK(ID3D12Device2_GetDeviceRemovedReason(queue->dev->host_dev));
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass + 2));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 2, finished));
        EXPECT(WaitForSingleObject(finished, 5000) == WAIT_OBJECT_0);
        EXPECT(data[0] == (pass == 2 ? 0x6e : 0x11) && data[3] == data[0]);
        EXPECT(data[4] == (pass == 2 ? 0x22 : 0xa5) && data[7] == data[4]);
    }
    queue->upload_fence = saved_fence;
    queue->upload_fence_val = saved_next;
    queue->upload_slot_fence_val[slot] = saved_value;
    queue->upload_epoch_slots = (queue->upload_epoch_slots & ~(1u << slot)) | saved_epoch;
    CloseHandle(probe.release);
    ID3D12Fence_Release(probe.fence);
    ID3D12Resource_Unmap(readback, 0, NULL);
    IUnknown_Release((IUnknown *)list);
    printf("Sparse upload slot wait: clean %u (%.3f ms), equal write %u (%.3f ms), dirty %u (%.3f ms)."
            " The fenced read matched a remap during the wait.\n",
            waited[0], submit_ms[0], waited[1], submit_ms[1], waited[2], submit_ms[2]);
    EXPECT(waited[0] == eager && waited[1] == wait_on_equal && waited[2]);
    return 0;
}

int main(int argc, char **argv)
{
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    HANDLE finished = CreateEventW(NULL, FALSE, FALSE, NULL);
    const bool wide = argc == 2 && !strcmp(argv[1], "--bank-boundary");
    const bool empty_first = argc == 2 && !strcmp(argv[1], "--empty-first");
    const bool copy_scratch = argc == 2 && !strcmp(argv[1], "--copy-scratch");
    const bool eager_slot = argc == 2 && !strcmp(argv[1], "--upload-idle-slot-eager");
    const bool wait_on_equal = eager_slot || (argc == 2 && !strcmp(argv[1], "--upload-idle-slot-before-compare"));
    const bool idle_slot = wait_on_equal || (argc == 2 && !strcmp(argv[1], "--upload-idle-slot"));
    const bool many_leases = argc == 2 && !strcmp(argv[1], "--watch-many-leases");
    const bool relevant_remap = argc == 2 && !strcmp(argv[1], "--watch-tracked-remap");
    const bool remap = many_leases || relevant_remap || (argc == 2 && !strcmp(argv[1], "--watch-unrelated-remap"));
    const bool equal = argc == 2 && !strcmp(argv[1], "--watch-dense-equal");
    const bool dense = equal || (argc == 2 && !strcmp(argv[1], "--watch-dense"));
    const bool clean = argc == 2 && !strcmp(argv[1], "--watch-clean");
    const bool view_remap = argc == 2 && !strcmp(argv[1], "--fragmented-view-remap");
    const bool lease_rebind = argc == 2 && !strcmp(argv[1], "--overlapping-view-remap");
    const bool short_views = argc == 2 && !strcmp(argv[1], "--many-overlapping-view-remap");
    const bool timing = remap || dense || clean || view_remap || lease_rebind || short_views
            || (argc == 2 && !strcmp(argv[1], "--watch-timing"));
    const UINT32 first = wide ? BANK_TILES - 1 : 0;
    const UINT64 boundary = (UINT64)(first + 1) * PAGE;
    const ULONG_PTR physical_count = first + 3;
    const ULONG_PTR spare_count = POOL_FRAMES - 1 - physical_count;
    const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = WINDOW,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
    const bool resident[PASSES] = {false, true, true, true, false, false, true, false, false, true};
    struct xs_device *device;
    struct xs_cmd_queue *queue[2];
    struct xs_resource *source, *alias, *fallback;
    struct xs_cmd_list *list;
    ID3D12Resource *upload, *readback;
    ID3D12Fence *fence;
    void *allocator[2];
    ULONG_PTR *pfns, count = physical_count, *fill, reused;
    BYTE *data, *guest, *alias_va, *writer, *fallback_va;
    unsigned int pass, i;

    EXPECT((argc == 1 || wide || empty_first || idle_slot || timing || copy_scratch) && dll && finished);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    EXPECT(device->sparse);
    if (timing)
    {
        enum sparse_view_remap view_mode = view_remap ? SPARSE_VIEW_FRAGMENTED
                : lease_rebind ? SPARSE_VIEW_WITH_OVERLAP : short_views ? SPARSE_VIEW_WITH_MANY_OVERLAPS : SPARSE_VIEW_STABLE;
        int status = watch_timing(dll, device, finished, remap, relevant_remap, many_leases, dense, clean, equal, view_mode);

        IUnknown_Release((IUnknown *)device);
        CloseHandle(finished);
        return status;
    }
    EXPECT((pfns = malloc(physical_count * sizeof(*pfns))));
    for (i = 0; i < 2; ++i)
    {
        queue_desc.Type = i ? D3D12_COMMAND_LIST_TYPE_COPY : D3D12_COMMAND_LIST_TYPE_DIRECT;
        CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue[i]));
        CHECK(METHOD(device, 9, allocator_fn)(device, queue_desc.Type, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator[i]));
    }
    EXPECT(queue[0]->host_queue == queue[1]->host_queue);
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));

    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &up, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&upload));
    desc.Width = PASSES * RESULT_STRIDE;
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&data));
    memset(data, 0xa5, 4);
    ID3D12Resource_Unmap(upload, 0, NULL);

    EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == physical_count);
    EXPECT((guest = VirtualAlloc(NULL, physical_count * PAGE, MEM_RESERVE, PAGE_READWRITE)));
    EXPECT((alias_va = VirtualAlloc(NULL, 2 * PAGE, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    EXPECT((writer = VirtualAlloc(NULL, PAGE, MEM_RESERVE, PAGE_READWRITE)));
    EXPECT((fallback_va = VirtualAlloc(NULL, FALLBACK_WIDTH, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
    EXPECT(MapUserPhysicalPages(guest, physical_count, pfns) && MapUserPhysicalPages(writer, 1, pfns + first));
    for (i = 0; i < 3; ++i) memset(guest + (first + i) * PAGE, 0x11 * (1 + i), PAGE);

    desc.Width = WINDOW;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(alias_va + PREFIX), &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&alias));
    if (empty_first)
    {
        /* The sparse device has a live reservation and no frame leases yet. */
        EXPECT(alias->sparse);
        if (check_idle_copy(dll, queue[0], allocator[0], upload, readback, fence, finished, 1)) return 2;
        puts("First sparse submission completed with only an unpopulated reservation.");
    }
    desc.Width = (physical_count - 1) * PAGE;
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)guest, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&source));
    if (idle_slot)
    {
        EXPECT(source->sparse && alias->sparse);
        if (check_sparse_upload_slot(dll, queue[0], allocator[0], alias, alias_va, writer, guest + PAGE,
                pfns, upload, readback, fence, finished, eager_slot, wait_on_equal)) return 2;
        goto release_sparse;
    }
    desc.Width = FALLBACK_WIDTH;
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)fallback_va, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&fallback));
    EXPECT(source->sparse && alias->sparse && !fallback->sparse && fallback->host_res);

    for (pass = 0; pass < PASSES; ++pass)
    {
        i = pass % 2;
        CHECK(METHOD(device, 12, list_fn)(device, 0, queue[i]->m_Type, allocator[i],
                NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
        if (!pass)
        {
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, source->host_res, boundary - 4, upload, 0, 4);
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, source->host_res,
                    boundary - WINDOW / 2 + 32, upload, 0, 4);
            barrier.Aliasing = (D3D12_RESOURCE_ALIASING_BARRIER){source->host_res, alias->host_res};
            ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
        }
        if (pass == 3)
        {
            LARGE_INTEGER start, end, frequency;
            UINT32 copy;

            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, alias->host_res,
                    WINDOW / 2 - 3, source->host_res, boundary - 4, 4);
            barrier.Aliasing = (D3D12_RESOURCE_ALIASING_BARRIER){alias->host_res, source->host_res};
            ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
            if (copy_scratch)
            {
                QueryPerformanceFrequency(&frequency);
                QueryPerformanceCounter(&start);
                for (copy = 0; copy < SCRATCH_COPIES; ++copy)
                    ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, source->host_res,
                            boundary - WINDOW / 2 + SCRATCH_COPY_FIRST + (copy % SCRATCH_COPY_WORDS) * 4,
                            alias->host_res, WINDOW / 2 - 3, 4);
                QueryPerformanceCounter(&end);
                printf("Recorded %u dependent sparse copies in %.3f ms.\n", SCRATCH_COPIES,
                        1000.0 * (end.QuadPart - start.QuadPart) / frequency.QuadPart);
            }
        }
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, pass * RESULT_STRIDE,
                alias->host_res, 0, resident[pass] ? WINDOW : WINDOW / 2);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, pass * RESULT_STRIDE + WINDOW,
                fallback->host_res, 0, 4);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, pass * RESULT_STRIDE + WINDOW + 4,
                fallback->host_res, 2 * CPU_PAGE, 4);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, pass * RESULT_STRIDE + WINDOW + 8,
                fallback->host_res, FALLBACK_WIDTH - 3, 3);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, pass * RESULT_STRIDE + WINDOW + 12,
                source->host_res, 0, 4);
        CHECK(METHOD(list, 9, close_fn)(list));
        if (pass == 1) EXPECT(VirtualFree(fallback_va + CPU_PAGE, CPU_PAGE, MEM_DECOMMIT));
        fallback_va[0] = 0x80 + pass;
        fallback_va[2 * CPU_PAGE] = 0xa0 + pass;
        if (pass == 1) fallback_va[FALLBACK_WIDTH - 1] = 0x7d;
        if (!pass) EXPECT(MapUserPhysicalPages(alias_va, 1, pfns + first));
        if (pass == 1)
        {
            EXPECT(MapUserPhysicalPages(alias_va + PAGE, 1, &pfns[first + 2]));
            writer[PAGE - 5] = 0x4e;
        }
        if (pass == 3)
        {
            writer[PAGE - 7] = 0x63;
            /* Late CPU patches cross vector boundaries and surround a GPU word. */
            memset(writer + PAGE - WINDOW / 2 + 3, 0x73, 29);
            memset(writer + PAGE - WINDOW / 2 + 36, 0x87, 33);
        }
        if (pass == 4 || pass == 7) EXPECT(MapUserPhysicalPages(alias_va + PAGE, 1, NULL));
        if (pass == 4) EXPECT(VirtualFree(writer + CPU_PAGE, CPU_PAGE, MEM_DECOMMIT));
        if (pass == 5)
        {
            guest[boundary + PAGE + 13] = 0xd2;
            writer[PAGE - 8] = 0x57; /* This partially decommitted alias cannot be watched as a whole tile. */
        }
        if (pass == 6)
        {
            EXPECT(MapUserPhysicalPages(alias_va + PAGE, 1, &pfns[first + 2]));
            EXPECT(MapUserPhysicalPages(writer, 1, pfns + first));
        }
        if (pass == 9)
        {
            /* The old PFN was unbound for two fenced submissions. Reuse its
             * number while leaving its former GPU slot in the dormant cache. */
            count = spare_count;
            EXPECT((fill = malloc(count * sizeof(*fill))));
            EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, fill) && count == spare_count);
            EXPECT(MapUserPhysicalPages(guest + boundary + PAGE, 1, NULL));
            count = 1;
            EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, &pfns[first + 2]) && count == 1);
            EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, &reused) && count == 1 && reused == pfns[first + 2]);
            EXPECT(MapUserPhysicalPages(guest + boundary + PAGE, 1, &reused));
            EXPECT(MapUserPhysicalPages(alias_va + PAGE, 1, &reused));
            count = spare_count;
            EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, fill) && count == spare_count);
            free(fill);
            count = physical_count;
        }
        METHOD(queue[i], 10, submit_fn)(queue[i], 1, (void **)&list);
        CHECK(ID3D12Device2_GetDeviceRemovedReason(device->host_dev));
        CHECK(METHOD(queue[i], 16, signal_fn)(queue[i], fence, pass + 1 + empty_first));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1 + empty_first, finished));
        EXPECT(WaitForSingleObject(finished, 5000) == WAIT_OBJECT_0);
        IUnknown_Release((IUnknown *)list);
    }

    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data));
    for (pass = 0; pass < PASSES; ++pass)
    {
        const BYTE *sample = data + pass * RESULT_STRIDE;

        EXPECT(sample[WINDOW] == 0x80 + pass && sample[WINDOW + 4] == 0xa0 + pass);
        EXPECT(!sample[WINDOW + 8] && !sample[WINDOW + 9] && sample[WINDOW + 10] == (pass ? 0x7d : 0));
        EXPECT(sample[WINDOW + 12] == (wide ? 0 : 0x11));
        for (i = 0; i < (resident[pass] ? WINDOW : WINDOW / 2); ++i)
        {
            BYTE expected = i < WINDOW / 2 ? 0x11 : pass == 9 ? 0 : 0x33;
            if (i >= 32 && i < 36) expected = 0xa5;
            if (pass >= 3 && i >= 3 && i < 32) expected = 0x73;
            if (pass >= 3 && i >= 36 && i < 69) expected = 0x87;
            if (i >= WINDOW / 2 - 4 && i < WINDOW / 2) expected = 0xa5;
            if (pass && i == WINDOW / 2 - 5) expected = 0x4e;
            if (pass >= 3 && i == WINDOW / 2 - 7) expected = 0x63;
            if (pass >= 5 && i == WINDOW / 2 - 8) expected = 0x57;
            if ((pass == 3 || pass == 6) && i == WINDOW / 2) expected = 0xa5;
            if (pass == 6 && i == WINDOW / 2 + 13) expected = 0xd2;
            if (copy_scratch && pass >= 3 && i >= SCRATCH_COPY_FIRST
                    && i < SCRATCH_COPY_FIRST + SCRATCH_COPY_WORDS * 4) expected = 0xa5;
            EXPECT(sample[i] == expected);
        }
    }
    ID3D12Resource_Unmap(readback, 0, NULL);
    IUnknown_Release((IUnknown *)fallback);
release_sparse:
    IUnknown_Release((IUnknown *)alias);
    IUnknown_Release((IUnknown *)source);
    if (empty_first)
    {
        if (check_idle_copy(dll, queue[0], allocator[0], upload, readback, fence, finished, PASSES + 2)) return 2;
        puts("Submission completed after detaching every sparse view.");
    }
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(upload);
    IUnknown_Release((IUnknown *)fence);
    for (i = 0; i < 2; ++i)
    {
        IUnknown_Release((IUnknown *)allocator[i]);
        IUnknown_Release((IUnknown *)queue[i]);
    }
    IUnknown_Release((IUnknown *)device);
    EXPECT(MapUserPhysicalPages(guest, physical_count, NULL) && MapUserPhysicalPages(alias_va, 2, NULL)
            && MapUserPhysicalPages(writer, 1, NULL));
    EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == physical_count);
    free(pfns);
    EXPECT(VirtualFree(guest, 0, MEM_RELEASE) && VirtualFree(alias_va, 0, MEM_RELEASE)
            && VirtualFree(writer, 0, MEM_RELEASE) && VirtualFree(fallback_va, 0, MEM_RELEASE));
    CloseHandle(finished);
    if (!idle_slot)
    {
        puts("7,680 XS placed-buffer bytes matched across shared backing, holes, dormant GPU writes and PFN reuse");
        puts("Legacy watched buffer matched writes on both sides of a decommitted page");
        puts("First-use zero fill and CPU uploads matched through the three-byte buffer tail");
    }
    return 0;
}

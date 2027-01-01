#include "d3d12_xs_private.h"

#include <stdio.h>

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);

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
typedef void (WINAPI *srv_fn)(void *, const D3D12_RESOURCE_DESC *, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);

enum { PAGE = 4096 };

/* Keep the addresses off the 16-byte alignment required by shared upload
 * windows. Exercise exact mirrors even when window sharing is available. */
static int test_raw_keys(HMODULE dll, struct xs_device *device, BYTE *data)
{
    enum { GROUP = 128, VIEWS = 2 * GROUP };
    const D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * VIEWS,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE handle;
    struct xs_desc_heap *heap;
    struct xs_resource *res;
    unsigned int tails[2] = {0}, slot, i;

    CHECK(METHOD(device, 14, heap_fn)(device, &desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    srv.Format = DXGI_FORMAT_R16_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    for (slot = 0; slot < 2 * VIEWS; ++slot)
    {
        /* Vary width at one VA, then VA within the same page at one width.
         * Repeat in reverse order in fresh descriptor slots. */
        i = slot < VIEWS ? slot : 2 * VIEWS - 1 - slot;
        srv.ResourceLocation = (UINT_PTR)data + 4 + (i < GROUP ? 0 : (i - GROUP + 1) * 16);
        srv.Buffer.NumElements = i < GROUP ? (i + 1) * 8 : 8;
        handle.ptr = (UINT_PTR)heap->shadow_cpu + slot * heap->xbox_inc;
        METHOD(device, 46, srv_fn)(device, NULL, &srv, handle);
        res = heap->entries[slot].res;
        EXPECT(res && res->is_raw_placed && res->host_res);
        EXPECT(res->xbox_va == srv.ResourceLocation && res->desc.Width == srv.Buffer.NumElements * 2);
        if (slot >= VIEWS) EXPECT(res == heap->entries[i].res);
    }
    EXPECT(device->raw_placed_count == VIEWS);
    for (i = 0; i < VIEWS; ++i)
    {
        res = heap->entries[i].res;
        EXPECT(res->raw_hash_prev && *res->raw_hash_prev == res);
        if (!res->raw_hash_next) ++tails[i / GROUP];
    }
    printf("Exact raw views reused, bucket tails by width %u/%u, by address %u/%u\n",
            tails[0], GROUP, tails[1], GROUP);
    EXPECT(tails[0] >= GROUP / 2 && tails[1] >= GROUP / 2);
    IUnknown_Release((IUnknown *)heap);
    return 0;
}

/* Use overlapping views, a short final batch, and two writable aliases.
 * Rebinding the reader or writer after Close must affect this submission. */
static BOOL physical_epoch_current(const struct gameos_read_epoch *epoch)
{
    return epoch->sequence && max(*(volatile UINT64 *)(UINT_PTR)epoch->region_address,
            *(volatile UINT64 *)(UINT_PTR)epoch->global_address) == epoch->sequence;
}

static int test_physical(HMODULE dll, struct xs_device *device, HANDLE finished,
        BOOL mirrors, BOOL growth, BOOL regions, BOOL compare)
{
    enum { FRAME = 65536, VIEWS = 4100, STRIDE = 16384, WIDTH = 32768, FRAMES = VIEWS * STRIDE / FRAME + 1 };
    enum { EXTRA = 8 };
    const UINT32 base = (regions ? 16 : 64) * FRAME;
    const UINT32 wide = regions ? 128 * FRAME + PAGE : FRAME + FRAME / 2;
    const unsigned int remap = regions ? base / FRAME + 73 : 3;
    const char *watch = getenv("XS_STATIC_PHYSICAL_WATCH");
    ULONG_PTR count = FRAMES + 1, pfns[FRAMES + 1];
    unsigned int pass, i, submissions = mirrors ? 36 : 24, rewrites = 0, wide_hits = 0, registered = 0;
    BYTE *data, *writer, *snapshot = NULL, *readonly = NULL;
    const BYTE *expected;
    DWORD protection, old;
    enum { HOLE = 23 * FRAME, PARTIAL = HOLE / STRIDE - 1, AFTER = (HOLE + FRAME) / STRIDE };
    BYTE saved[(AFTER - PARTIAL) * WIDTH];
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            regions ? XS_DESC_HEAP_HOST_MAX + 1 : VIEWS + EXTRA, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_HEAP_PROPERTIES read_heap = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };
    const D3D12_RESOURCE_DESC read_desc = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = VIEWS * WIDTH + EXTRA * wide,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE handle;
    struct xs_cmd_queue *queue;
    struct xs_desc_heap *heap;
    struct xs_resource *views[VIEWS + EXTRA];
    struct xs_cmd_list *list;
    ID3D12Resource *readback;
    ID3D12Fence *fence;
    BYTE *read;
    void *allocator;

    EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, pfns) && count == FRAMES + 1);
    data = VirtualAlloc(NULL, FRAMES * FRAME, MEM_RESERVE, PAGE_READWRITE);
    writer = VirtualAlloc(NULL, (FRAMES + 1) * FRAME, MEM_RESERVE, PAGE_READWRITE);
    EXPECT(data && writer && MapUserPhysicalPages(data, FRAMES, pfns)
            && MapUserPhysicalPages(writer, FRAMES + 1, pfns));
    memset(writer, 0x31, FRAMES * FRAME);
    memset(writer + FRAMES * FRAME, 0x74, FRAME);
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &read_heap, 0, &read_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&read));

    if (regions)
    {
        if (compare)
        {
            /* Cover even the remap target. No tile can acquire a write stamp. */
            readonly = VirtualAlloc(NULL, (FRAMES + 1) * FRAME, MEM_RESERVE, PAGE_READWRITE);
            EXPECT(readonly && MapUserPhysicalPages(readonly, FRAMES + 1, pfns));
            EXPECT(VirtualProtect(readonly, (FRAMES + 1) * FRAME, PAGE_READONLY, &old));
        }
        else
        {
            /* A read-only alias disqualifies this one tile from physical
             * write tracking. Later tiles must still enroll. */
            EXPECT(VirtualProtect(data + base, FRAME, PAGE_READONLY, &old));
        }
        snapshot = HeapAlloc(GetProcessHeap(), 0, wide + (EXTRA - 1) * STRIDE);
        EXPECT(snapshot);
        /* Inline V#s exercise the actual paged collector above the typed
         * view size limit. Each descriptor extends past 128 full tiles. */
        for (i = 0; i < EXTRA; ++i)
        {
            UINT64 va = (UINT_PTR)data + base + i * STRIDE;
            UINT32 words[] = {(UINT32)va, (UINT32)(va >> 32) & 0xffff, wide, 0x31014204};

            memcpy(heap->shadow_cpu + (VIEWS + i) * heap->xbox_inc, words, sizeof(words));
        }
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList),
                (void **)&list));
        CHECK(METHOD(list, 9, close_fn)(list));
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, finished));
        EXPECT(WaitForSingleObject(finished, 15000) == WAIT_OBJECT_0);
        IUnknown_Release((IUnknown *)list);
        for (i = 0; i < EXTRA; ++i)
        {
            struct xs_resource *view = views[VIEWS + i] = heap->entries[VIEWS + i].res;

            EXPECT(view && view->cpu_ptr == data + base + i * STRIDE && view->desc.Width == wide);
            EXPECT(!view->static_upload_watch && view->mapped_upload_ptr);
        }
    }

    srv.Format = DXGI_FORMAT_R16_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    for (pass = 1; pass <= submissions; ++pass)
    {
        static const unsigned int counts[] = {192, 193, 231, 357, 4096, 4097, 4099};
        unsigned int active = growth && pass <= ARRAYSIZE(counts) ? counts[pass - 1] : VIEWS;

        /* Exercise both growth across a reallocation and new registrations
         * in spare capacity. Keep every previously registered view live. */
        for (i = registered; i < active + (pass == 1 && !regions ? EXTRA : 0); ++i)
        {
            unsigned int slot = i < active ? i : VIEWS + i - active;

            srv.Buffer.NumElements = (slot < VIEWS ? WIDTH : wide) / 2;
            srv.ResourceLocation = (UINT_PTR)data + (slot < VIEWS ? slot * STRIDE : base + (slot - VIEWS) * STRIDE);
            handle.ptr = (UINT_PTR)heap->shadow_cpu + slot * heap->xbox_inc;
            METHOD(device, 46, srv_fn)(device, NULL, &srv, handle);
            views[slot] = heap->entries[slot].res;
            EXPECT(views[slot] && !views[slot]->static_upload_watch && views[slot]->mapped_upload_ptr);
        }
        registered = active;
        EXPECT(device->static_upload_count == active + EXTRA);
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList),
                (void **)&list));
        for (i = 0; i < active; ++i)
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, i * WIDTH, views[i]->host_res,
                    views[i]->host_pool_idx == XS_MEM_POOL_RAW_SRV ? views[i]->host_pool_off : 0, WIDTH);
        for (i = 0; i < EXTRA; ++i)
        {
            struct xs_resource *view = views[VIEWS + i];
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, VIEWS * WIDTH + i * wide,
                    view->host_res, view->host_pool_idx == XS_MEM_POOL_RAW_SRV ? view->host_pool_off : 0, wide);
        }
        CHECK(METHOD(list, 9, close_fn)(list));
        /* In mirror mode view 3 starts 48 KiB into a tile and ends in
         * a third tile. Touch both through a different VA after Close. */
        if (pass == 13 || pass == 23 || pass == 29)
        {
            struct gameos_read_epoch *epochs = mirrors ? views[VIEWS + 3]->static_upload_wide_epochs : NULL;
            if (epochs && physical_epoch_current(&epochs[0]) && physical_epoch_current(&epochs[1]))
                ++wide_hits;
            writer[base + (pass == 23 ? 3 * STRIDE : 2 * FRAME) + 319] ^= 0x7d;
        }
        /* Rewrite an actually protected view through its second mapping
         * after Close. Stay outside the remapped and partially readable
         * prefix and the ordinary test's first-page edits. */
        if (mirrors && pass > 24)
            for (i = 128; i < VIEWS; ++i)
            {
                const struct gameos_read_epoch *epoch = &views[i]->static_upload_mirror_epoch;
                if (physical_epoch_current(epoch))
                {
                    writer[i * STRIDE + 8192] ^= 0x7d;
                    ++rewrites;
                    break;
                }
            }
        if (pass == 6) EXPECT(MapUserPhysicalPages(data + remap * FRAME, 1, pfns + FRAMES));
        if (pass == 9) EXPECT(MapUserPhysicalPages(data + remap * FRAME, 1, pfns + remap));
        if (pass == 12) EXPECT(MapUserPhysicalPages(writer + 17 * FRAME, 1, pfns + 26));
        if (pass == 14) EXPECT(MapUserPhysicalPages(writer + 17 * FRAME, 1, pfns + 17));
        if (regions && (pass == 4 || pass == 11 || pass == 23))
        {
            writer[base + 17] ^= 0x62;
            writer[base + wide - 1] ^= 0x74;
        }
        if (pass == 15) memset(writer, 0x58, FRAMES * FRAME);
        /* A protected tile clips the preceding view and hides four more.
         * Keep their old GPU bytes until the reader can see the writes. */
        if (pass == 17)
        {
            memcpy(saved, read + PARTIAL * WIDTH, sizeof(saved));
            if (regions) memcpy(snapshot, data + base, wide + (EXTRA - 1) * STRIDE);
            EXPECT(VirtualProtect(data + HOLE, FRAME, PAGE_NOACCESS, &protection));
        }
        if (pass >= 17 && pass <= 19)
        {
            writer[HOLE - 1] += pass;
            writer[HOLE] += pass;
            writer[HOLE + FRAME - 1] += pass;
            saved[STRIDE - 1] = writer[HOLE - 1];
            if (regions) writer[base + wide - 1] ^= 0x94;
        }
        if (pass == 20) EXPECT(VirtualProtect(data + HOLE, FRAME, protection, &old));
        if (pass % 4)
        {
            for (i = 0; i < FRAMES; i += 9)
                (pass % 2 ? data : writer)[i * FRAME + (pass * 1013) % 4096] += pass;
            data[(active - 1) * STRIDE + WIDTH - 1] += pass;
            writer[17 * FRAME + 6] = 23 + pass;
            writer[FRAMES * FRAME + 31] = pass;
        }
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass + regions));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + regions, finished));
        EXPECT(WaitForSingleObject(finished, 15000) == WAIT_OBJECT_0);
        if (regions && pass == 11 && (!watch || strcmp(watch, "0")) && !getenv("XS_AUDIT_TYPED_UPLOAD"))
            EXPECT(views[VIEWS]->static_upload_regions && views[VIEWS]->static_upload_partial);
        /* Verify that this path actually cached the two different prefixes.
         * Their layout stamps must also expire on the protection change. */
        EXPECT(views[PARTIAL]->static_upload_read_epoch.sequence);
        EXPECT(views[PARTIAL + 1]->static_upload_read_epoch.sequence);
        EXPECT(views[PARTIAL]->static_upload_readable == (pass >= 17 && pass <= 19 ? STRIDE : WIDTH));
        EXPECT(views[PARTIAL + 1]->static_upload_readable == (pass >= 17 && pass <= 19 ? 0 : WIDTH));
        for (i = 0; i < active; ++i)
            if (memcmp(read + i * WIDTH, pass >= 17 && pass <= 19 && i >= PARTIAL && i < AFTER
                    ? saved + (i - PARTIAL) * WIDTH : data + i * STRIDE, WIDTH))
            {
                fprintf(stderr, "Fenced physical view %u differed from guest bytes on submission %u\n", i, pass);
                return 2;
            }
        expected = data + base;
        if (regions && pass >= 17 && pass <= 19)
        {
            /* The new prefix is visible. The suffix must still match the
             * last submission before the hole, even beyond the next tile. */
            memcpy(snapshot, data + base, HOLE - base);
            expected = snapshot;
        }
        for (i = 0; i < EXTRA; ++i)
            if (memcmp(read + VIEWS * WIDTH + i * wide, expected + i * STRIDE, wide))
            {
                fprintf(stderr, "Fenced wide physical view %u differed on submission %u\n", i, pass);
                return 2;
            }
        IUnknown_Release((IUnknown *)list);
    }
    if (snapshot) HeapFree(GetProcessHeap(), 0, snapshot);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(readback);
    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)queue);
    EXPECT(VirtualFree(data, 0, MEM_RELEASE));
    EXPECT(VirtualFree(writer, 0, MEM_RELEASE));
    if (readonly) EXPECT(VirtualFree(readonly, 0, MEM_RELEASE));
    EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, pfns));
    if (mirrors)
    {
        EXPECT(rewrites && wide_hits);
        printf("After-Close writes through an observed alias: %u\n", rewrites);
    }
    if (growth)
    {
        printf("Fenced readback matched the growing set of up to %u views on %u submissions.\n",
                VIEWS + EXTRA, submissions);
        return 0;
    }
    printf("Fenced readback matched all %u overlapping physical views on all %u submissions.\n", VIEWS + EXTRA, submissions);
    return 0;
}

int main(int argc, char **argv)
{
    enum { PLACED = 4 * GAMEOS_WATCH_GROUP_SIZE + 1, STRIDE = 65536 };
    const bool mixed = argc > 1 && !strcmp(argv[1], "--mixed-private");
    const bool large = mixed || (argc > 1 && !strcmp(argv[1], "--large-private"));
    const bool wide = large || (argc > 1 && !strcmp(argv[1], "--wide"));
    const bool reset_small = argc > 1 && !strcmp(argv[1], "--reset-small");
    const bool compare = argc > 1 && !strcmp(argv[1], "--physical-compare");
    const unsigned int submissions = reset_small || mixed ? 7 : 6;
    /* Four MiB at a nonzero offset spans three two-MiB layout regions. */
    const UINT32 width = (large ? 1024 : wide ? 16 : 2) * PAGE, first_offset = wide ? 16 : 0;
    const UINT32 overlap_offset = (wide ? 4 : 1) * PAGE;
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    HANDLE finished = CreateEventW(NULL, FALSE, FALSE, NULL);
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_HEAP_PROPERTIES read_heap = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };
    const D3D12_RESOURCE_DESC read_desc = { .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
            .Width = width + PAGE + (mixed ? PAGE : 0),
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE handle;
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_desc_heap *heap;
    struct xs_resource *views[2], *placed[PLACED], *extra = NULL;
    BYTE *pool = NULL;
    struct xs_cmd_list *list;
    ID3D12Resource *readback;
    ID3D12Fence *fence;
    BYTE *data = VirtualAlloc(NULL, width + PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    BYTE *read;
    void *allocator;
    const char *watch = getenv("XS_STATIC_PRIVATE_WATCH");
    bool refreshed_pages = false;
    unsigned int pass;

    EXPECT(dll && finished && data);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    if (argc > 1 && (!strcmp(argv[1], "--raw-keys") || !strcmp(argv[1], "--physical")
            || !strcmp(argv[1], "--physical-mirrors") || !strcmp(argv[1], "--physical-growth")
            || !strcmp(argv[1], "--physical-regions") || compare))
    {
        int result = !strcmp(argv[1], "--raw-keys") ? test_raw_keys(dll, device, data)
                : test_physical(dll, device, finished, !strcmp(argv[1], "--physical-mirrors"),
                        !strcmp(argv[1], "--physical-growth"), !strcmp(argv[1], "--physical-regions") || compare, compare);

        IUnknown_Release((IUnknown *)device);
        CloseHandle(finished);
        VirtualFree(data, 0, MEM_RELEASE);
        return result;
    }
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &read_heap, 0, &read_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&read));

    srv.Format = DXGI_FORMAT_R16_UINT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.NumElements = width / 2;
    srv.ResourceLocation = (UINT_PTR)data + first_offset;
    handle.ptr = (UINT_PTR)heap->shadow_cpu;
    METHOD(device, 46, srv_fn)(device, NULL, &srv, handle);
    views[0] = heap->entries[0].res;
    srv.ResourceLocation = (UINT_PTR)data + overlap_offset;
    srv.Buffer.NumElements = PAGE / 2;
    handle.ptr += heap->xbox_inc;
    METHOD(device, 46, srv_fn)(device, NULL, &srv, handle);
    views[1] = heap->entries[1].res;
    EXPECT(views[0] && views[1] && views[0] != views[1]);
    EXPECT(views[0]->static_upload_watch == (!watch || strcmp(watch, "0")));
    EXPECT(views[1]->static_upload_watch == views[0]->static_upload_watch);

    if (mixed)
    {
        D3D12_RESOURCE_DESC desc = read_desc;
        unsigned int i;

        desc.Width = STRIDE;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        EXPECT((pool = VirtualAlloc(NULL, PLACED * STRIDE,
                MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)));
        for (i = 0; i < PLACED; ++i)
            CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(pool + i * STRIDE), &desc,
                    D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&placed[i]));
    }

    for (pass = 1; pass <= submissions; ++pass)
    {
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList),
                (void **)&list));
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, 0, views[0]->host_res,
                views[0]->host_pool_idx == XS_MEM_POOL_RAW_SRV ? views[0]->host_pool_off : 0, width);
        ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, width, views[1]->host_res,
                views[1]->host_pool_idx == XS_MEM_POOL_RAW_SRV ? views[1]->host_pool_off : 0, PAGE);
        /* Grow the private suffix after one warm scan. */
        if (mixed && pass == 3)
        {
            srv.ResourceLocation = (UINT_PTR)data + 2 * PAGE;
            handle.ptr += heap->xbox_inc;
            METHOD(device, 46, srv_fn)(device, NULL, &srv, handle);
            EXPECT((extra = heap->entries[2].res) && extra != views[0] && extra != views[1]);
        }
        if (extra)
            ID3D12GraphicsCommandList6_CopyBufferRegion(list->host_cl, readback, width + PAGE, extra->host_res,
                    extra->host_pool_idx == XS_MEM_POOL_RAW_SRV ? extra->host_pool_off : 0, PAGE);
        CHECK(METHOD(list, 9, close_fn)(list));
        if (extra && pass != 4) data[2 * PAGE + 9] = 13 * pass;
        /* First a swap-delete, then a cold scan below the update threshold. */
        if (mixed && (pass == 5 || pass == 6))
        {
            IUnknown_Release((IUnknown *)placed[pass]);
            placed[pass] = NULL;
        }
        if (pass != 4) data[overlap_offset + 13] = pass * 17;
        if (pass & 1) data[27] = pass * 13;
        if (wide)
        {
            if (pass == 2)
            {
                data[9 * PAGE + 3] = 0xff;
                data[10 * PAGE + 31] = 0xed;
                data[width + first_offset - 1] = 0xfe;
            }
        }
        if (pass == 4 && (wide || reset_small))
        {
            BYTE *page = data + (wide ? 9 : 1) * PAGE;

            EXPECT(VirtualFree(page, PAGE, MEM_DECOMMIT));
            EXPECT(VirtualAlloc(page, PAGE, MEM_COMMIT, PAGE_READWRITE) == page);
        }
        if (pass == 6 && reset_small)
            EXPECT(VirtualAlloc(data, PAGE, MEM_RESET, PAGE_READWRITE) == data);
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass, finished));
        EXPECT(WaitForSingleObject(finished, 15000) == WAIT_OBJECT_0);
        if (mixed && pass > 1)
        {
            EXPECT(device->wbuf_count == PLACED - (pass >= 5) - (pass >= 6));
            EXPECT(!device->placed_watch_snapshot_active);
            if (extra) EXPECT(!memcmp(read + width + PAGE, data + 2 * PAGE, PAGE));
            if (views[0]->static_upload_watch && pass != 6)
            {
                struct xs_resource **suffix = device->wbuf_cache + device->wbuf_count;

                EXPECT(device->wbuf_private_count == 2u + !!extra);
                if (extra) EXPECT(*suffix++ == extra);
                EXPECT(suffix[0] == views[1] && suffix[1] == views[0]);
            }
            else EXPECT(!device->wbuf_private_count);
        }
        if (large && pass == 2) refreshed_pages = views[0]->static_upload_partial;
        if (memcmp(read, data + first_offset, width) || memcmp(read + width, data + overlap_offset, PAGE))
        {
            fprintf(stderr, "Fenced typed views differed from guest bytes on submission %u\n", pass);
            return 2;
        }
        IUnknown_Release((IUnknown *)list);
    }

    if (mixed)
    {
        unsigned int i;

        for (i = 0; i < PLACED; ++i)
            if (placed[i]) IUnknown_Release((IUnknown *)placed[i]);
    }
    if (large && views[0]->static_upload_watch && !getenv("XS_AUDIT_STATIC_PRIVATE_WATCH")
            && !getenv("XS_AUDIT_TYPED_UPLOAD"))
        EXPECT(refreshed_pages);

    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(readback);
    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    CloseHandle(finished);
    VirtualFree(data, 0, MEM_RELEASE);
    if (pool) VirtualFree(pool, 0, MEM_RELEASE);
    printf("Fenced GPU readback matched both overlapping typed views on all %u submissions\n", submissions);
    return 0;
}

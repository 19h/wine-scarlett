/* Lifecycle test: an occupied texture descriptor retains its old view until the replacement upload is safe. */
#include "d3d12_xs_private.h"

#include <stdio.h>

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "line %d: %s returned %#lx\n", __LINE__, #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef void (WINAPI *srv_fn)(void *, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *uav_fn)(void *, void *, void *, const D3D12_UNORDERED_ACCESS_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *copy_desc_fn)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
        D3D12_DESCRIPTOR_HEAP_TYPE);
typedef void (WINAPI *set_table_fn)(void *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
typedef HRESULT (WINAPI *root_fn)(void *, UINT, const void *, SIZE_T, REFIID, void **);
typedef void (WINAPI *set_heaps_fn)(void *, UINT, void *const *);
typedef void (WINAPI *set_root_fn)(void *, void *);
typedef HRESULT (CDECL *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
        ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef HRESULT (WINAPI *reset_fn)(void *, void *, void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);

static int create_texture_token(HMODULE dll, struct xs_device *device, struct xs_resource **texture, UINT32 *token)
{
    const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_SHADER_RESOURCE_VIEW_DESC view = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM,
            .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Texture2D.MipLevels = 1};
    static BYTE upload_marker;

    CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)texture));
    METHOD(device, 18, srv_fn)(device, *texture, &view, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)token});
    EXPECT(token[0] == XS_DESC_TOKEN_MAGIC && token[3]);

    /* Only the epoch and CPU-backed flags affect this lifecycle check. No upload is required to exercise them. */
    (*texture)->is_placed_x = true;
    (*texture)->cpu_ptr = &upload_marker;
    (*texture)->xg_comp = &upload_marker;
    (*texture)->last_scan_ms = 0;
    (*texture)->texture_upload_epoch = UINT64_MAX;
    return 0;
}

static void *host_view(const struct xs_desc_heap *heap)
{
    void *view;
    memcpy(&view, (const void *)heap->host_cpu_start.ptr, sizeof(view));
    return view;
}

enum { PUBLISHERS = 8, SLOTS = 1u << XS_DESC_PAGE_SHIFT, OWNERS = 160 };

struct publisher
{
    struct xs_device *device;
    struct xs_desc_heap *dst, *src;
    HANDLE start;
    UINT worker, odd_only;
};

static DWORD WINAPI publish_page(void *arg)
{
    struct publisher *p = arg;
    copy_desc_fn copy = METHOD(p->device, 24, copy_desc_fn);
    UINT count = p->dst->desc.NumDescriptors / PUBLISHERS;
    UINT first = p->worker * count, pass, i, base;

    if (WaitForSingleObject(p->start, 5000) != WAIT_OBJECT_0) return 1;
    for (pass = 0; pass < 16; ++pass)
    {
        for (base = first; base < first + count; base += SLOTS)
        {
            for (i = p->odd_only; i < SLOTS / 2; i += 1 + p->odd_only)
            {
                /* Mix hot chains, repeated copies and moves between buckets.
                 * The final pass restores the source order on every page. */
                UINT from = pass == 15 ? i : pass % 4 == 0 ? p->odd_only : (i + 14 * (pass / 2)) % (SLOTS / 2);
                D3D12_CPU_DESCRIPTOR_HANDLE dst = {(SIZE_T)p->dst->shadow_cpu + (base + 2 * i) * p->dst->xbox_inc};
                D3D12_CPU_DESCRIPTOR_HANDLE src = {(SIZE_T)p->src->shadow_cpu + (base + 2 * from) * p->src->xbox_inc};

                /* A single token can be deferred until the next bind or submit. */
                copy(p->device, 2, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
        }
    }
    return 0;
}

static int check_parallel_revocation(HMODULE dll, struct xs_device *device, BOOL wrap)
{
    const D3D12_DESCRIPTOR_HEAP_DESC visible = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            (PUBLISHERS + (wrap ? XS_DESC_STRIPE_COUNT : 0)) * SLOTS, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_DESCRIPTOR_HEAP_DESC cpu = {visible.Type, visible.NumDescriptors};
    const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    struct publisher jobs[PUBLISHERS];
    struct xs_resource *owners[OWNERS];
    struct xs_desc_heap *dst, *src;
    HANDLE threads[PUBLISHERS], start;
    UINT phase, i;
    DWORD result;

    CHECK(METHOD(device, 14, heap_fn)(device, &visible, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&dst));
    CHECK(METHOD(device, 14, heap_fn)(device, &cpu, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&src));
    /* In the small heap there are more owners than buckets. In the large
     * heap the first and last groups of pages share destination stripes. */
    for (i = 0; i < OWNERS; ++i)
        CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&owners[i]));
    for (i = 0; i < cpu.NumDescriptors; ++i)
        METHOD(device, 18, srv_fn)(device, owners[i / 2 % OWNERS], NULL,
                (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)src->shadow_cpu + i * src->xbox_inc});

    for (phase = 0; phase < 2; ++phase)
    {
        EXPECT((start = CreateEventW(NULL, TRUE, FALSE, NULL)));
        for (i = 0; i < PUBLISHERS; ++i)
        {
            jobs[i] = (struct publisher){device, dst, src, start, i, phase};
            EXPECT((threads[i] = CreateThread(NULL, 0, publish_page, &jobs[i], 0, NULL)));
        }
        EXPECT(SetEvent(start));
        /* Release even owners while the workers rewrite only odd pairs.
         * Publishers and release can share chains but never a live source. */
        if (phase)
            for (i = 0; i < OWNERS; i += 2)
            {
                EXPECT(!IUnknown_Release((IUnknown *)owners[i]));
                owners[i] = NULL;
            }
        EXPECT(WaitForMultipleObjects(PUBLISHERS, threads, TRUE, 10000) == WAIT_OBJECT_0);
        for (i = 0; i < PUBLISHERS; ++i)
        {
            EXPECT(GetExitCodeThread(threads[i], &result) && !result);
            CloseHandle(threads[i]);
        }
        CloseHandle(start);
        for (i = 0; i < visible.NumDescriptors; ++i)
        {
            if (dst->entries[i].res != owners[i / 2 % OWNERS] || src->entries[i].res != owners[i / 2 % OWNERS])
            {
                fprintf(stderr, "phase %u slot %u expected %p, source %p, destination %p\n",
                        phase, i, owners[i / 2 % OWNERS], src->entries[i].res, dst->entries[i].res);
                return 2;
            }
        }
    }
    for (i = 1; i < OWNERS; i += 2)
        EXPECT(!IUnknown_Release((IUnknown *)owners[i]));
    for (i = 0; i < visible.NumDescriptors; ++i)
    {
        EXPECT(!dst->entries[i].res && dst->entries[i].kind == XS_DESC_EMPTY);
        EXPECT(!src->entries[i].res && src->entries[i].kind == XS_DESC_EMPTY);
    }
    IUnknown_Release((IUnknown *)src);
    IUnknown_Release((IUnknown *)dst);
    puts("Parallel descriptor copies, collision handling and concurrent revocation passed.");
    return 0;
}

/* Rewrite the same watched pages after Close. First move all slots between
 * two hot owners, then distribute them and finally repeat identical bytes. */
static int check_watched_moves(HMODULE dll, struct xs_device *device)
{
    enum { TEXTURES = 128, PASSES = 9 };
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_DESCRIPTOR_HEAP_DESC visible = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            (XS_DESC_STRIPE_COUNT + PUBLISHERS) * SLOTS, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    UINT32 tokens[TEXTURES][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)] = {{0}};
    struct xs_resource *owners[TEXTURES];
    struct xs_cmd_alloc *allocator;
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list;
    struct xs_desc_heap *dst;
    ID3D12Fence *fence;
    UINT i, pass, offset;
    HANDLE done;

    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&allocator));
    CHECK(METHOD(device, 14, heap_fn)(device, &visible, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&dst));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, D3D12_FENCE_FLAG_NONE, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&dst);
    CHECK(METHOD(list, 9, close_fn)(list));
    EXPECT((done = CreateEventW(NULL, FALSE, FALSE, NULL)));
    EXPECT(dst->shadow_watch_active && dst->watch_pages && dst->xbox_inc == sizeof(tokens[0]));
    for (i = 0; i < TEXTURES; ++i)
    {
        CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&owners[i]));
        METHOD(device, 18, srv_fn)(device, owners[i], NULL, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)tokens[i]});
        EXPECT(tokens[i][0] == XS_DESC_TOKEN_MAGIC && tokens[i][3]);
    }

    for (pass = 0; pass < PASSES; ++pass)
    {
        offset = min(pass, PASSES - 2);
        for (i = 0; i < visible.NumDescriptors; ++i)
        {
            UINT k = pass < 4 ? pass & 1 : (i + offset) % TEXTURES;
            memcpy(dst->shadow_cpu + i * dst->xbox_inc, tokens[k], sizeof(tokens[k]));
        }
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        for (i = 0; i < visible.NumDescriptors; ++i)
        {
            const struct xs_desc_entry *entry = &dst->entries[i];
            UINT k = pass < 4 ? pass & 1 : (i + offset) % TEXTURES;
            if (entry->res != owners[k]
                    || entry->mirrored_src_heap_id != tokens[k][1] || entry->mirrored_src_idx != tokens[k][2]
                    || entry->mirrored_src_gen != tokens[k][3])
            {
                fprintf(stderr, "pass %u slot %u expected %p gen %u, got %p gen %u\n",
                        pass, i, owners[k], tokens[k][3], entry->res, entry->mirrored_src_gen);
                return 2;
            }
        }
    }
    for (i = 0; i < TEXTURES; ++i)
        EXPECT(!IUnknown_Release((IUnknown *)owners[i]));
    for (i = 0; i < visible.NumDescriptors; ++i)
    {
        UINT k = (i + offset) % TEXTURES;
        EXPECT(!dst->entries[i].res && dst->entries[i].kind == XS_DESC_EMPTY);
        EXPECT(!memcmp(dst->shadow_cpu + i * dst->xbox_inc, tokens[k], sizeof(tokens[k])));
    }
    CloseHandle(done);
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)dst);
    IUnknown_Release((IUnknown *)queue);
    puts("Watched descriptor moves, generations and revocation passed.");
    return 0;
}

static int check_revocation(HMODULE dll, struct xs_device *device, bool paged)
{
    const UINT32 step = 1u << XS_DESC_PAGE_SHIFT, base = XS_DESC_STATIC_END;
    const D3D12_DESCRIPTOR_HEAP_DESC visible = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            paged ? base + (XS_DESC_POOL_PAGES + 1) * step : 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_DESCRIPTOR_HEAP_DESC cpu = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
    const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    const D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {.Format = desc.Format, .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D};
    struct xs_desc_heap *heap, *source;
    struct xs_resource *first, *second;
    D3D12_CPU_DESCRIPTOR_HANDLE dst, src;
    copy_desc_fn copy = METHOD(device, 24, copy_desc_fn);
    UINT32 i, page = 0, pending, last = base + XS_DESC_POOL_PAGES * step;
    void *old, *replacement = NULL, *current;

    CHECK(METHOD(device, 14, heap_fn)(device, &visible, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    CHECK(METHOD(device, 14, heap_fn)(device, &cpu, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&source));
    CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&first));
    CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&second));
    src.ptr = (UINT_PTR)source->shadow_cpu;
    dst.ptr = (UINT_PTR)heap->shadow_cpu;
    METHOD(device, 18, srv_fn)(device, first, NULL, src);
    METHOD(device, 19, uav_fn)(device, first, NULL, &uav, (D3D12_CPU_DESCRIPTOR_HANDLE){src.ptr + source->xbox_inc});
    copy(device, 2, dst, src, visible.Type);
    copy(device, 2, (D3D12_CPU_DESCRIPTOR_HANDLE){dst.ptr + 2 * heap->xbox_inc}, src, visible.Type);
    EXPECT(heap->entries[0].res == first && heap->entries[1].res == first && heap->entries[1].kind == XS_DESC_UAV);
    old = host_view(heap);
    if (paged)
    {
        copy(device, 2, (D3D12_CPU_DESCRIPTOR_HANDLE){dst.ptr + (SIZE_T)base * heap->xbox_inc}, src, visible.Type);
        EXPECT(heap->ring_pt && (page = heap->ring_pt[base >> XS_DESC_PAGE_SHIFT]));
        device->dbg_present_count += 64;
        device->submit_epoch += 2;
    }
    METHOD(device, 18, srv_fn)(device, second, NULL, src);
    METHOD(device, 18, srv_fn)(device, second, NULL, (D3D12_CPU_DESCRIPTOR_HANDLE){src.ptr + source->xbox_inc});
    copy(device, 2, (D3D12_CPU_DESCRIPTOR_HANDLE){dst.ptr + 2 * heap->xbox_inc}, src, visible.Type);
    if (paged)
    {
        for (i = base + step; i <= last; i += step)
            copy(device, 2, (D3D12_CPU_DESCRIPTOR_HANDLE){dst.ptr + (SIZE_T)i * heap->xbox_inc}, src, visible.Type);
        EXPECT(!heap->ring_pt[base >> XS_DESC_PAGE_SHIFT] && heap->ring_pt[last >> XS_DESC_PAGE_SHIFT] == page);
        memcpy(&replacement, (void *)(heap->host_cpu_start.ptr + (SIZE_T)page * step * heap->host_inc), sizeof(replacement));
        EXPECT(replacement && replacement != old);
    }
    /* A fresh guest write need not have reached the host at the time of Release. */
    memcpy(heap->shadow_cpu, source->shadow_cpu, source->xbox_inc);
    pending = heap->pending_count;
    EXPECT(!IUnknown_Release((IUnknown *)first));
    EXPECT(old && old != host_view(heap) && !heap->entries[0].res && !heap->entries[1].res);
    EXPECT(heap->entries[2].res == second && heap->entries[3].res == second);
    EXPECT(!memcmp(heap->shadow_cpu, source->shadow_cpu, source->xbox_inc));
    if (paged)
    {
        EXPECT(!heap->ring_pt[base >> XS_DESC_PAGE_SHIFT] && heap->pending_count == pending);
        EXPECT(!heap->entries[base].res && !heap->entries[base + 1].res);
        memcpy(&current, (void *)(heap->host_cpu_start.ptr + (SIZE_T)page * step * heap->host_inc), sizeof(current));
        EXPECT(current == replacement && heap->entries[last].res == second);
    }
    EXPECT(!IUnknown_Release((IUnknown *)second));
    EXPECT(!heap->entries[2].res && !source->entries[0].res);
    if (!paged)
    {
        const D3D12_RESOURCE_DESC buf_desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1,
                DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        const D3D12_SHADER_RESOURCE_VIEW_DESC buf_srv = {.Format = DXGI_FORMAT_R32_TYPELESS,
                .ViewDimension = D3D12_SRV_DIMENSION_BUFFER,
                .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                .Buffer = {.NumElements = 16, .Flags = D3D12_BUFFER_SRV_FLAG_RAW}};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC buf_uav = {.Format = DXGI_FORMAT_R32_TYPELESS,
                .ViewDimension = D3D12_UAV_DIMENSION_BUFFER,
                .Buffer = {.NumElements = 16, .Flags = D3D12_BUFFER_UAV_FLAG_RAW}};
        struct xs_resource *buf1, *buf2;
        struct xs_cmd_alloc *alloc;
        struct xs_cmd_list *list;
        const D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
        const D3D12_ROOT_PARAMETER param = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
                .DescriptorTable = {1, &range}};
        const D3D12_ROOT_SIGNATURE_DESC rs_desc = {1, &param};
        serialize_fn serialize = (serialize_fn)GetProcAddress(GetModuleHandleA("wined3d.dll"), "vkd3d_serialize_root_signature");
        ID3DBlob *blob;
        void *root;
        UINT32 inline_vsharp[4];
        void *old_buf_srv, *old_buf_uav, *old_inline;

        CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &buf_desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&buf1));
        CHECK(METHOD(device, 27, committed_fn)(device, &props, 0, &buf_desc, D3D12_RESOURCE_STATE_COMMON,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&buf2));
        METHOD(device, 18, srv_fn)(device, buf1, &buf_srv, src);
        METHOD(device, 19, uav_fn)(device, buf1, NULL, &buf_uav, (D3D12_CPU_DESCRIPTOR_HANDLE){src.ptr + source->xbox_inc});
        copy(device, 2, dst, src, visible.Type);
        EXPECT(heap->entries[0].res == buf1 && heap->entries[0].explicit_owner == buf1
                && heap->entries[1].res == buf1 && heap->entries[1].kind == XS_DESC_UAV);
        old_buf_srv = host_view(heap);
        memcpy(&old_buf_uav, (const void *)(heap->host_cpu_start.ptr + heap->host_inc), sizeof(old_buf_uav));

        inline_vsharp[0] = (UINT32)buf1->xbox_va;
        inline_vsharp[1] = (UINT32)(buf1->xbox_va >> 32);
        inline_vsharp[2] = 64;
        inline_vsharp[3] = 0x31014204u;
        memcpy(heap->shadow_cpu + 2 * heap->xbox_inc, inline_vsharp, sizeof(inline_vsharp));
        METHOD(device, 18, srv_fn)(device, buf2, &buf_srv, (D3D12_CPU_DESCRIPTOR_HANDLE){dst.ptr + 3 * heap->xbox_inc});

        EXPECT(serialize);
        CHECK(serialize(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
        CHECK(METHOD(device, 16, root_fn)(device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                GUID_EXPORT(IID_ID3D12RootSignature), &root));
        ID3D10Blob_Release(blob);
        CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&alloc));
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, alloc, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
        METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
        METHOD(list, 33, set_root_fn)(list, root);
        METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
        METHOD(list, 14, void (WINAPI *)(void *, UINT, UINT, UINT))(list, 0, 1, 1);
        CHECK(METHOD(list, 9, close_fn)(list));
        EXPECT(!heap->entries[2].res && heap->entries[2].explicit_owner == buf1 && heap->entries[2].is_buf_srv);
        memcpy(&old_inline, (const void *)(heap->host_cpu_start.ptr + 2 * heap->host_inc), sizeof(old_inline));

        EXPECT(!IUnknown_Release((IUnknown *)buf1));
        EXPECT(!heap->entries[0].res && !heap->entries[1].res && !heap->entries[2].explicit_owner
                && heap->entries[2].kind == XS_DESC_EMPTY);
        EXPECT(!source->entries[0].res && !source->entries[1].res);
        EXPECT(heap->entries[3].res == buf2);
        EXPECT(old_buf_srv != host_view(heap));
        memcpy(&current, (const void *)(heap->host_cpu_start.ptr + heap->host_inc), sizeof(current));
        EXPECT(current != old_buf_uav);
        memcpy(&current, (const void *)(heap->host_cpu_start.ptr + 2 * heap->host_inc), sizeof(current));
        EXPECT(current != old_inline);
        EXPECT(!memcmp(heap->shadow_cpu + 2 * heap->xbox_inc, inline_vsharp, sizeof(inline_vsharp)));

        EXPECT(!IUnknown_Release((IUnknown *)buf2));
        EXPECT(!heap->entries[3].res);
        IUnknown_Release((IUnknown *)list);
        IUnknown_Release((IUnknown *)alloc);
        IUnknown_Release((IUnknown *)root);
    }
    IUnknown_Release((IUnknown *)source);
    IUnknown_Release((IUnknown *)heap);
    puts("Released texture and buffer copies revoked without a rebind. Replacement views and guest bytes survived.");
    return 0;
}

int main(int argc, char **argv)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC source_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, 0, 0};
    const BOOL hold = argc == 2 && !strcmp(argv[1], "--hold");
    const BOOL paged = argc == 2 && !strcmp(argv[1], "--revoke-paged");
    const BOOL revoke = paged || (argc == 2 && !strcmp(argv[1], "--revoke"));
    const BOOL watch = argc == 2 && !strcmp(argv[1], "--watch-moves");
    const BOOL wrap = argc == 2 && !strcmp(argv[1], "--parallel-wrap");
    const BOOL parallel = wrap || (argc == 2 && !strcmp(argv[1], "--parallel-revoke"));
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_cmd_alloc *allocator;
    struct xs_cmd_list *list;
    struct xs_desc_heap *heap, *source;
    struct xs_resource *textures[3];
    UINT32 tokens[3][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)] = {{0}};
    const D3D12_DESCRIPTOR_RANGE root_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    const D3D12_ROOT_PARAMETER root_param = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
            .DescriptorTable = {1, &root_range}};
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {1, &root_param};
    ID3DBlob *blob;
    void *root;
    ID3D12Fence *fence;
    HANDLE done;
    void *old_view;
    UINT i;

    EXPECT((argc == 1 || hold || revoke || parallel || watch) && dll);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    if (revoke || parallel || watch)
    {
        int status;

        if (watch) status = check_watched_moves(dll, device);
        else if (parallel) status = check_parallel_revocation(dll, device, wrap);
        else status = check_revocation(dll, device, paged);
        IUnknown_Release((IUnknown *)device);
        return status;
    }
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&allocator));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    CHECK(METHOD(device, 14, heap_fn)(device, &source_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&source));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, D3D12_FENCE_FLAG_NONE, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    done = CreateEventW(NULL, FALSE, FALSE, NULL);
    EXPECT(done);
    {
        serialize_fn serialize = (serialize_fn)GetProcAddress(GetModuleHandleA("wined3d.dll"), "vkd3d_serialize_root_signature");
        EXPECT(serialize);
        CHECK(serialize(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
        CHECK(METHOD(device, 16, root_fn)(device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                GUID_EXPORT(IID_ID3D12RootSignature), &root));
        ID3D10Blob_Release(blob);
    }
    METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
    METHOD(list, 33, set_root_fn)(list, root);
    for (i = 0; i < 3; ++i)
        EXPECT(!create_texture_token(dll, device, &textures[i], tokens[i]));

    /* Install the original texture, then request a compatible replacement through CopyDescriptorsSimple. */
    METHOD(device, 18, srv_fn)(device, textures[0], NULL,
            (D3D12_CPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    old_view = host_view(heap);
    EXPECT(old_view && heap->entries[0].res == textures[0]);
    memcpy(source->shadow_cpu, tokens[1], sizeof(tokens[1]));
    memcpy(source->shadow_cpu + source->xbox_inc, tokens[0], sizeof(tokens[0]));
    METHOD(device, 24, copy_desc_fn)(device, 2,
            (D3D12_CPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu},
            (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)source->shadow_cpu}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    if (hold)
        EXPECT(heap->pending_textures && heap->entries[0].res == textures[0] && host_view(heap) == old_view);
    else
        EXPECT(heap->entries[0].res == textures[1] && host_view(heap) != old_view);

    /* Supersede the pending request with a raw placement before its first dirty scan creates an XG layout. */
    textures[2]->is_raw_placed = true;
    textures[2]->xg_comp = NULL;
    textures[2]->texture_upload_epoch = 0;
    memcpy(source->shadow_cpu, tokens[2], sizeof(tokens[2]));
    METHOD(device, 24, copy_desc_fn)(device, 2,
            (D3D12_CPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu},
            (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)source->shadow_cpu}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    if (hold)
        EXPECT(heap->pending_textures && heap->pending_textures->src_gen == tokens[2][3]
                && heap->entries[0].res == textures[0] && host_view(heap) == old_view);
    else
        EXPECT(heap->entries[0].res == textures[2] && host_view(heap) != old_view);

    /* The guest token remains the pending request. It cannot publish while its submission is incomplete. */
    textures[2]->texture_upload_epoch = UINT64_MAX;
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    if (hold)
        EXPECT(heap->pending_textures && heap->entries[0].res == textures[0] && host_view(heap) == old_view);
    else
        EXPECT(heap->entries[0].res == textures[2] && host_view(heap) != old_view);

    for (i = 0; i < 3; ++i)
    {
        textures[i]->is_raw_placed = false;
        textures[i]->is_placed_x = false;
        textures[i]->cpu_ptr = NULL;
        textures[i]->xg_comp = NULL;
    }
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);

    /* Once the upload is ready, the same guest token promotes through the normal publication path. */
    textures[2]->texture_upload_epoch = 1;
    CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    METHOD(list, 32, set_heaps_fn)(list, 1, (void *const *)&heap);
    METHOD(list, 33, set_root_fn)(list, root);
    METHOD(list, 35, set_table_fn)(list, 0, (D3D12_GPU_DESCRIPTOR_HANDLE){(UINT_PTR)heap->shadow_cpu});
    EXPECT(!heap->pending_textures && heap->entries[0].res == textures[2] && host_view(heap) != old_view);

    CHECK(METHOD(list, 9, close_fn)(list));
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)source);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)root);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    CloseHandle(done);
    for (i = 0; i < 3; ++i) IUnknown_Release((IUnknown *)textures[i]);
    printf("%s: texture descriptor lifecycle matched\n", hold ? "Hold" : "Immediate");
    return 0;
}

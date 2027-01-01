#include "d3d12_xs_private.h"
#include "wine/gameos_memory.h"
#include "../xg_xs/xg_xs_private.h"

#include <stdio.h>

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE, ULONG_PTR *, ULONG_PTR *);

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(dll, #name))
#define CHECK(call) do { if (FAILED(hr = (call))) { \
    fprintf(stderr, "%s failed with %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef void (WINAPI *raw_srv_fn)(void *, const D3D12_RESOURCE_DESC *, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *,
        D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *copy_fn)(void *, const D3D12_TEXTURE_COPY_LOCATION *, UINT, UINT, UINT,
        const D3D12_TEXTURE_COPY_LOCATION *, const D3D12_BOX *);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef HRESULT (WINAPI *reset_fn)(void *, void *, void *);
typedef HRESULT (WINAPI *present_fn)(void *, UINT, const void *, const void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void *const *);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, ID3D12Fence *, UINT64);
typedef HRESULT (__cdecl *create_comp_fn)(const void *, void **);
typedef ULONG (__cdecl *release_comp_fn)(void *);
typedef HRESULT (__cdecl *layout_fn)(void *, XG_RESOURCE_LAYOUT *);
typedef HRESULT (__cdecl *tile_fn)(void *, void *, UINT32, UINT32, const void *, UINT32, UINT32);
typedef UINT64 (__cdecl *texel_offset_fn)(void *, UINT32, UINT32, UINT64, UINT32, UINT32, UINT32, UINT32 *);

static int initialize_placed_images(struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        struct xs_cmd_alloc *allocator, ID3D12Fence *fence, HANDLE finished)
{
    HRESULT hr;

    /* Establish initial layouts through the real upload path before
     * recording the consumer list. */
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, finished));
    if (WaitForSingleObject(finished, 5000) != WAIT_OBJECT_0) return 5;
    CHECK(ID3D12CommandAllocator_Reset(allocator->host_alloc));
    CHECK(METHOD(list, 10, reset_fn)(list, allocator, NULL));
    return 0;
}

struct texture_slot_probe
{
    ID3D12Fence *fence;
    HANDLE release;
    BYTE *texel;
    LONG released;
};

static DWORD WINAPI release_texture_slot(void *arg)
{
    struct texture_slot_probe *probe = arg;

    WaitForSingleObject(probe->release, 125);
    if (probe->texel) *probe->texel ^= 0x37;
    InterlockedExchange(&probe->released, 1);
    return FAILED(ID3D12Fence_Signal(probe->fence, 1));
}

static int submit_with_busy_texture_slot(HMODULE dll, struct xs_cmd_queue *queue, struct xs_cmd_list *list,
        ID3D12Fence *fence, UINT64 value, HANDLE finished, BYTE *late_texel, bool expect_wait)
{
    struct texture_slot_probe probe = {.texel = late_texel};
    ID3D12Fence *saved_fence = queue->upload_fence;
    UINT32 slot = queue->upload_slot, saved_epoch = queue->upload_epoch_slots & (1u << slot);
    UINT64 saved_value = queue->upload_slot_fence_val[slot], saved_next = queue->upload_fence_val;
    LARGE_INTEGER before, after, frequency;
    HANDLE thread;
    DWORD status;
    bool waited;
    HRESULT hr;

    CHECK(ID3D12Device2_CreateFence(queue->dev->host_dev, 0,
            D3D12_FENCE_FLAG_NONE, GUID_EXPORT(IID_ID3D12Fence), (void **)&probe.fence));
    if (!(probe.release = CreateEventW(NULL, FALSE, FALSE, NULL))) return 5;
    queue->upload_fence = probe.fence;
    queue->upload_fence_val = 1;
    queue->upload_slot_fence_val[slot] = 1;
    queue->upload_epoch_slots &= ~(1u << slot);
    QueryPerformanceFrequency(&frequency);
    if (!(thread = CreateThread(NULL, 0, release_texture_slot, &probe, 0, NULL))) return 5;
    QueryPerformanceCounter(&before);
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    QueryPerformanceCounter(&after);
    waited = InterlockedCompareExchange(&probe.released, 0, 0) != 0;
    if (!SetEvent(probe.release) || WaitForSingleObject(thread, 1000) != WAIT_OBJECT_0
            || !GetExitCodeThread(thread, &status) || status) return 5;
    CloseHandle(thread);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, finished));
    if (WaitForSingleObject(finished, 5000) != WAIT_OBJECT_0) return 5;
    queue->upload_fence = saved_fence;
    queue->upload_fence_val = saved_next;
    queue->upload_slot_fence_val[slot] = saved_value;
    queue->upload_epoch_slots = (queue->upload_epoch_slots & ~(1u << slot)) | saved_epoch;
    CloseHandle(probe.release);
    ID3D12Fence_Release(probe.fence);
    printf("%s texture CPU submit took %.3f ms, waited for the upload slot: %u.\n",
            late_texel ? "Dirty" : "Clean", 1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart, waited);
    return waited == expect_wait ? 0 : 7;
}

struct plane_aliases
{
    BYTE *reservation, *writer, *second;
    ULONG_PTR *pfns;
};

static BYTE *map_plane(struct plane_aliases *a, SIZE_T size)
{
    ULONG_PTR frames = size / 65536, count = frames + 1;
    BYTE *base;

    if (!(a->pfns = HeapAlloc(GetProcessHeap(), 0, count * sizeof(*a->pfns)))
            || !AllocateUserPhysicalPages(GetCurrentProcess(), &count, a->pfns) || count != frames + 1) return NULL;
    /* Keep the reader within two adjacent layout regions. The writer also
     * maps a spare frame for replacing one tile underneath the reader. */
    if (!(a->reservation = VirtualAlloc(NULL, size + 0x200000, MEM_RESERVE, PAGE_READWRITE))
            || !(a->writer = VirtualAlloc(NULL, size + 65536, MEM_RESERVE, PAGE_READWRITE))
            || !(a->second = VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_READWRITE))) return NULL;
    base = (BYTE *)(((UINT_PTR)a->reservation + 0x1fffff) & ~0x1fffffull);
    if (!MapUserPhysicalPages(base, frames, a->pfns) || !MapUserPhysicalPages(a->writer, count, a->pfns)
            || !MapUserPhysicalPages(a->second, frames, a->pfns)) return NULL;
    return base;
}

static int batch_parity(HMODULE dll, HMODULE xg, HANDLE finished, const char *mode)
{
    enum { TEXTURES = 16, SMALL_TEXTURES = 128, STREAM_TEXTURES = 311,
            MIPS = 5, SLICES = 2, PASSES = 16, WARMUP = 4, BURST = 4 };
    static const D3D12_RESOURCE_STATES states[] = {D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
    const bool linear_planes = !strncmp(mode, "--linear-planes", 15);
    const bool half_planes = !strcmp(mode, "--linear-planes-half");
    const bool static_planes = !strcmp(mode, "--linear-planes-clean");
    const bool physical_planes = !strcmp(mode, "--linear-planes-physical");
    const bool alpha_planes = !strcmp(mode, "--linear-planes-alpha");
    const bool mip_updates = !strcmp(mode, "--resident-mips");
    const bool stream = !strcmp(mode, "--stream-recheck");
    const bool tail_stream = !strcmp(mode, "--raw-tail-stream");
    const bool tail_batch = tail_stream || !strcmp(mode, "--raw-tail-batch");
    const bool tail = tail_batch || !strcmp(mode, "--raw-tail");
    const bool eager_slot = !strcmp(mode, "--raw-upload-slot-eager");
    const bool busy_slot = eager_slot || !strcmp(mode, "--raw-upload-slot");
    const bool first_refresh = !strcmp(mode, "--raw-first-refresh");
    const bool raw_bands = busy_slot || first_refresh || !strncmp(mode, "--raw-band-", 11);
    const bool shifting_bands = !strcmp(mode, "--raw-band-large-switch");
    const bool small_band_span = !strcmp(mode, "--raw-band-span") || !strcmp(mode, "--raw-band-xor-span")
            || !strcmp(mode, "--raw-band-bc3-span");
    const bool wide_band_span = small_band_span || !strcmp(mode, "--raw-band-large-span");
    const bool large_mip_rewrite = !strcmp(mode, "--raw-large-mip-rewrites");
    const bool large_raw = !strncmp(mode, "--raw-band-large", 16) || !strcmp(mode, "--raw-large-all-mips")
            || large_mip_rewrite;
    const bool burst = !strcmp(mode, "--raw-upload-burst") || !strcmp(mode, "--raw-band-burst");
    const bool raw_partial = raw_bands || burst || !strcmp(mode, "--raw-mip-updates")
            || !strcmp(mode, "--raw-xor-updates") || large_mip_rewrite;
    const bool raw = raw_partial || large_raw || tail || !strcmp(mode, "--raw-all-mips");
    const bool small_mips = !strcmp(mode, "--small-mips");
    const bool mixed_states = !strcmp(mode, "--mixed-mips");
    const bool large = large_raw || !strncmp(mode, "--large-", 8);
    const bool bc1 = !strcmp(mode, "--raw-band-large-bc1");
    const bool bc3 = !strcmp(mode, "--large-bc3") || !strcmp(mode, "--raw-band-bc3") || !strcmp(mode, "--raw-band-bc3-span")
            || !strcmp(mode, "--raw-band-large-bc3");
    const bool bc7 = !strcmp(mode, "--raw-band-large-bc7");
    const bool compressed = bc1 || bc3 || bc7;
    const UINT texture_count = linear_planes ? (half_planes ? 4 : 2)
            : large || busy_slot || stream ? 1 : tail_stream ? STREAM_TEXTURES
            : small_mips || tail_batch ? SMALL_TEXTURES : bc3 ? 4 : TEXTURES;
    const UINT list_count = burst ? BURST : 1;
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };
    const D3D12_RESOURCE_DESC guest = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
            .Width = linear_planes ? (half_planes ? 960 : 1920 - alpha_planes)
                    : compressed ? (large ? 4093 : 509) : large ? 2047 : small_mips ? 63 : tail ? 127 : 511,
            .Height = linear_planes ? (half_planes ? 544 : 1088 - alpha_planes)
                    : compressed ? (large ? 2051 : 1027) : large ? 1031 : small_mips ? 33 : tail ? 65 : 257,
            .DepthOrArraySize = (mip_updates || raw) && !busy_slot ? SLICES : 1,
            .MipLevels = linear_planes || busy_slot ? 1 : MIPS,
            .Format = linear_planes ? (alpha_planes ? DXGI_FORMAT_A8_UNORM : DXGI_FORMAT_R8_UNORM)
                    : bc1 ? DXGI_FORMAT_BC1_UNORM : bc3 ? DXGI_FORMAT_BC3_UNORM
                    : bc7 ? DXGI_FORMAT_BC7_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc.Count = 1,
            .Layout = linear_planes ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                    : !strcmp(mode, "--large-xor") || !strcmp(mode, "--raw-xor-updates")
                    || !strcmp(mode, "--raw-band-xor") || !strcmp(mode, "--raw-band-xor-span")
                    || !strcmp(mode, "--raw-band-large-xor") ? 0x119 : 0x105};
    D3D12_RESOURCE_DESC host = guest, buffer = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Height = 1,
            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[MIPS * SLICES];
    UINT rows[MIPS * SLICES], i, sub, pass, row, byte, slot, sub_count = guest.MipLevels * guest.DepthOrArraySize;
    UINT64 row_size[MIPS * SLICES], size, stride, guest_size, pass_stride;
    LONG (WINAPI *notify)(ULONG, void *, ULONG, void *, ULONG) = tail_stream
            ? (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall") : NULL;
    struct xs_resource *textures[STREAM_TEXTURES], *readback;
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list, *lists[BURST];
    struct xs_desc_heap *views = NULL;
    BYTE *tiled[STREAM_TEXTURES], *linear, *output;
    struct plane_aliases planes[2];
    XG_RESOURCE_LAYOUT layout;
    void *allocator, *computer;
    LARGE_INTEGER before, after, frequency;
    LONGLONG ticks = 0, fenced_ticks = 0;
    UINT64 uploaded = 0, reserved = 0;
    DWORD old_protection;
    ID3D12Fence *fence;
    HRESULT hr;

    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, D3D12_FENCE_FLAG_NONE, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(((create_comp_fn)GetProcAddress(xg, "XGCreateTextureComputer"))(&guest, &computer));
    CHECK(METHOD(computer, 2, layout_fn)(computer, &layout));
    if (tail && (!layout.Plane[0].MipLayout[MIPS - 2].IsMipTail || layout.Plane[0].MipLayout[0].IsMipTail))
        return 8;
    guest_size = (layout.SizeBytes + 65535) & ~65535ull;
    host.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ID3D12Device2_GetCopyableFootprints(device->host_dev, &host, 0, sub_count, 0, footprints, rows, row_size, &size);
    if (!size) return 2;
    stride = (size + 511) & ~511ull;
    pass_stride = stride * texture_count;
    buffer.Width = pass_stride * list_count;
    if (!(linear = VirtualAlloc(NULL, pass_stride, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) return 3;
    CHECK(METHOD(device, 27, committed_fn)(device, &heap, 0, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    if (raw)
    {
        const D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, texture_count,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};

        CHECK(METHOD(device, 14, heap_fn)(device, &desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&views));
    }

    for (i = 0; i < texture_count; ++i)
    {
        D3D12_RESOURCE_STATES state = states[mixed_states ? i % ARRAYSIZE(states) : 0];

        if (physical_planes)
        {
            if (i >= ARRAYSIZE(planes) || !(tiled[i] = map_plane(&planes[i], guest_size))) return 3;
        }
        else if (!(tiled[i] = VirtualAlloc(NULL, guest_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) return 3;
        if (first_refresh)
        {
            memset(tiled[i], i + 1, guest_size);
            memset(linear + i * stride, i + 1, stride);
        }
        if (raw)
        {
            const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv = {.Format = guest.Format,
                    .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
                    .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                    .Texture2DArray = {0, guest.MipLevels, 0, guest.DepthOrArraySize}, .ResourceLocation = (UINT_PTR)tiled[i]};
            D3D12_CPU_DESCRIPTOR_HANDLE handle = {(UINT_PTR)views->shadow_cpu + (SIZE_T)i * views->xbox_inc};

            METHOD(device, 70, raw_srv_fn)(device, &guest, &srv, handle);
            if (!(textures[i] = views->entries[i].res) || !textures[i]->is_raw_placed) return 4;
            IUnknown_AddRef((IUnknown *)textures[i]);
        }
        else
            CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)tiled[i], &guest, state,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&textures[i]));
        if (!textures[i]->host_res || textures[i]->is_tiled == linear_planes) return 4;
    }
    if (mip_updates) queue->detile_failed_recording = true;
    if (initialize_placed_images(queue, list, allocator, fence, finished)) return 5;
    if (raw_bands)
    {
        xg_get_texture_band_layout_fn get_bands = (void *)GetProcAddress(xg, "XGWineGetTextureBandLayout");
        const XG_PLANE_LAYOUT *plane = &layout.Plane[0];
        const XG_MIPLEVEL_LAYOUT *mip = &plane->MipLayout[0];
        UINT32 band_rows = 0, block_height = 0;
        UINT64 band_bytes = 0;

        if (get_bands && SUCCEEDED(get_bands(computer, 0, plane->BaseOffsetBytes + mip->OffsetBytes,
                mip->Slice2DSizeBytes, rows[0], &band_rows, &block_height, &band_bytes)))
            printf("Mip zero has %u block rows, %u rows per band, %u texels per block row and %I64u bytes per band.\n",
                    rows[0], band_rows, block_height, band_bytes);
    }
    lists[0] = list;
    for (slot = 0; slot < list_count; ++slot)
    {
        if (slot) CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&lists[slot]));
        list = lists[slot];
        for (i = 0; i < texture_count; ++i)
        {
            D3D12_RESOURCE_STATES state = raw ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE
                    : states[mixed_states ? i % ARRAYSIZE(states) : 0];
            D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                    .Transition = {textures[i]->host_res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            state, D3D12_RESOURCE_STATE_COPY_SOURCE}};

            if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
                ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
            for (sub = 0; sub < sub_count; ++sub)
            {
                D3D12_TEXTURE_COPY_LOCATION src = {.pResource = (ID3D12Resource *)textures[i],
                        .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = sub};
                D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = (ID3D12Resource *)readback,
                        .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = footprints[sub]};

                dst.PlacedFootprint.Offset += slot * pass_stride + i * stride;
                METHOD(list, 16, copy_fn)(list, &dst, 0, 0, 0, &src, NULL);
            }
            if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
            {
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                barrier.Transition.StateAfter = state;
                ID3D12GraphicsCommandList6_ResourceBarrier(list->host_cl, 1, &barrier);
            }
        }
        CHECK(METHOD(list, 9, close_fn)(list));
    }
    CHECK(ID3D12Resource_Map(readback->host_res, 0, NULL, (void **)&output));
    QueryPerformanceFrequency(&frequency);
    for (pass = 0; pass < PASSES + 2; ++pass)
    {
        UINT64 bytes_before = device->upload_tex_bytes;
        UINT64 reserved_before = device->upload_bytes;
        BYTE update = burst && pass ? (BYTE)(pass ^ (pass - 1)) : 0x71;
        UINT first_check, check;
        bool timed = pass >= WARMUP && pass < PASSES;
        bool unchanged = static_planes && pass;

        if (physical_planes)
        {
            if (pass == 1) Sleep(3100); /* Let the first upload leave the hot window. */
            unchanged = pass && pass != 10 && pass != 12 && pass != 14 && pass != PASSES + 1;
        }

        if (pass == PASSES && !VirtualProtect(tiled[0], guest_size, PAGE_NOACCESS, &old_protection)) return 4;
        if (pass == PASSES + 1 && !VirtualProtect(tiled[0], guest_size, PAGE_READWRITE, &old_protection)) return 4;
        if (mip_updates && (pass == 1 || pass == PASSES + 1))
        {
            const XG_PLANE_LAYOUT *plane = &layout.Plane[0];
            UINT64 len = plane->MipLayout[0].Slice2DSizeBytes;
            UINT slice;

            for (i = 0; i < (pass == 1 ? texture_count : 1); ++i)
                for (slice = 0; slice < SLICES; ++slice)
                {
                    UINT64 off = plane->BaseOffsetBytes + slice * plane->SliceSizeBytes + plane->MipLayout[0].OffsetBytes;

                    if (!len || ((off | len) & 4095) || !VirtualProtect(tiled[i] + off, len, PAGE_NOACCESS, &old_protection))
                        return 4;
                }
        }
        for (i = 0; i < texture_count; ++i)
        {
            if (pass == PASSES && !i) continue;
            if (static_planes && pass) continue;
            if (physical_planes && pass)
            {
                const XG_PLANE_LAYOUT *pl = &layout.Plane[0];
                BYTE *base = linear + i * stride + footprints[0].Offset;
                UINT dst_pitch = footprints[0].Footprint.RowPitch, pitch = pl->MipLayout[0].PitchBytes;
                struct plane_aliases *a = &planes[i];

                if (pl->BaseOffsetBytes || pl->MipLayout[0].OffsetBytes || !pitch || 131072 % pitch
                        || 131072 / pitch >= rows[0] || row_size[0] <= 113) return 4;
                if (pass == 10)
                {
                    const char *watch = getenv("XS_STATIC_PHYSICAL_WATCH");

                    if ((!watch || strcmp(watch, "0")) && !textures[i]->linear_upload_watch)
                    {
                        fprintf(stderr, "Physical plane %u never acquired its content stamps.\n", i);
                        return 7;
                    }
                }
                /* Write outside the probe through either alias after Close.
                 * The second reader is remapped while its proof is live. */
                if ((!i && pass == 10) || (i && pass == 14))
                {
                    UINT64 row = i ? rows[0] - 1 : 0, col = i ? row_size[0] - 1 : 11;

                    (i ? a->second : a->writer)[row * pitch + col] ^= update;
                    base[row * dst_pitch + col] ^= update;
                }
                if (i && (pass == 10 || pass == 12))
                {
                    if (pass == 10)
                    {
                        memcpy(a->writer + guest_size, a->writer + 131072, 65536);
                        a->writer[guest_size + 113] ^= update;
                    }
                    if (!MapUserPhysicalPages(tiled[i] + 131072, 1, a->pfns + (pass == 10 ? guest_size / 65536 : 2)))
                        return 4;
                    base[131072 / pitch * dst_pitch + 113] ^= update;
                }
                if (!i && pass == PASSES + 1)
                {
                    a->second[19] ^= update;
                    base[19] ^= update;
                }
                continue;
            }
            if (stream && pass && pass <= 4)
            {
                /* An event changes an unsampled texel. An ordinary upload restores
                 * its old value, then another event repeats the first change. */
                UINT64 offset = METHOD(computer, 6, texel_offset_fn)(computer, 0, 0, 6, 0, 0, 0, NULL);

                if (offset < 8 || offset >= guest_size) return 4;
                if (pass == 4)
                    memset(tiled[i], 0, guest_size);
                else
                {
                    linear[footprints[0].Offset + 6 * 4] ^= update;
                    tiled[i][offset] ^= update;
                }
                textures[i]->stream_dirty = pass != 2;
                textures[i]->cpu_dirty = pass == 2;
                continue;
            }
            if (first_refresh && !pass)
            {
                /* Force a refresh without modifying the initial upload. */
                textures[i]->cpu_dirty = true;
                continue;
            }
            for (sub = 0; sub < sub_count && !(busy_slot && (pass == 1 || pass == 3)); ++sub)
            {
                BYTE *base = linear + i * stride + footprints[sub].Offset;
                UINT pitch = footprints[sub].Footprint.RowPitch;

                if (linear_planes && pass == PASSES - 1)
                {
                    /* The probe's first 64-bit load does not cover this byte. */
                    base[11] ^= update;
                    tiled[i][layout.Plane[0].BaseOffsetBytes + layout.Plane[0].MipLayout[0].OffsetBytes + 11] ^= update;
                    continue;
                }
                if ((mip_updates || raw_partial) && pass && sub % MIPS != (raw_bands || large_mip_rewrite ? 0 : 1)) continue;
                if (tail && pass && sub % MIPS != (pass & 1 ? MIPS - 1 : 0)) continue;
                if (raw_bands && pass)
                {
                    UINT64 offset;
                    UINT patch, patches = wide_band_span ? 2 : 1;

                    for (patch = 0; patch < patches; ++patch)
                    {
                        row = wide_band_span ? rows[sub] * (patch ? 3 : 1) / 4
                                : (i + (large_raw ? sub / MIPS : 0)) % 2 ? rows[sub] - 1 : rows[sub] / 2;
                        if (small_band_span && (pass & 1)) row = patch ? rows[sub] - 1 : 0;
                        if (shifting_bands) row = (pass / 4) & 1 ? rows[sub] - 1 : 0;
                        offset = METHOD(computer, 6, texel_offset_fn)(computer, 0, sub % MIPS,
                                0, row, sub / MIPS, 0, NULL);
                        if (offset >= guest_size) return 4;
                        base[row * pitch] ^= update;
                        tiled[i][offset] ^= update;
                    }
                    continue;
                }
                for (row = 0; row < rows[sub]; ++row)
                {
                    if (pass) base[row * pitch] ^= update;
                    else for (byte = 0; byte < row_size[sub]; ++byte)
                        base[row * pitch + byte] = (i * 43 + sub * 29 + row * 13 + byte * 7) ^ (byte >> 3);
                }
                CHECK(METHOD(computer, 8, tile_fn)(computer, tiled[i], 0, sub, base, pitch, 0));
            }
            if (tail_stream)
            {
                UINT64 notice[3] = {(UINT_PTR)tiled[i], guest_size, 0};

                if (!notify || notify(GAMEOS_NOTIFY_STORAGE_WRITE, notice, sizeof(notice), NULL, 0)) return 4;
            }
            else if (stream && pass && pass < PASSES) textures[i]->stream_dirty = true;
            else if (!linear_planes || pass == PASSES + 1) textures[i]->cpu_dirty = true;
        }
        if (tail_stream)
        {
            /* The burst exceeds the cold-scan window. Drain real storage
             * notifications before submitting the unchanged command list. */
            CHECK(METHOD(queue, 32, present_fn)(queue, 0, NULL, NULL));
            bytes_before = device->upload_tex_bytes;
            reserved_before = device->upload_bytes;
        }
        if (busy_slot && (pass == 1 || pass == 2))
        {
            UINT64 offset = METHOD(computer, 6, texel_offset_fn)(computer, 0, 0, 0, rows[0] / 2, 0, 0, NULL);
            int result = submit_with_busy_texture_slot(dll, queue, list, fence, pass + 2, finished,
                    pass == 2 ? tiled[0] + offset : NULL, pass == 2 || eager_slot);

            if (result) return result;
            if (pass == 2) linear[footprints[0].Offset + rows[0] / 2 * footprints[0].Footprint.RowPitch] ^= 0x37;
            goto check_output;
        }
        slot = queue->upload_slot;
        QueryPerformanceCounter(&before);
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&lists[pass % list_count]);
        QueryPerformanceCounter(&after);
        if (busy_slot && pass == 3 && !!queue->upload_alloc[slot] != eager_slot) return 7;
        if (first_refresh && !pass && (device->upload_tex_bytes != bytes_before || device->upload_bytes != reserved_before))
        {
            fprintf(stderr, "Unchanged initial refresh used staging memory.\n");
            return 9;
        }
        if (timed)
        {
            ticks += after.QuadPart - before.QuadPart;
            uploaded += device->upload_tex_bytes - bytes_before;
            reserved += device->upload_bytes - reserved_before;
        }
        if (linear_planes && (pass < PASSES || physical_planes) && (device->upload_tex_bytes == bytes_before) != unchanged)
            return 7;
        if (tail && timed && !(pass & 1) && device->upload_tex_bytes - bytes_before
                != texture_count * SLICES * ((rows[0] - 1) * footprints[0].Footprint.RowPitch + row_size[0]))
        {
            fprintf(stderr, "Pass %u staged %I64u bytes for a base-level rewrite.\n", pass,
                    device->upload_tex_bytes - bytes_before);
            return 9;
        }
        if (burst && pass < PASSES && (pass + 1) % list_count) continue;
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, pass + 2));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 2, finished));
        if (WaitForSingleObject(finished, 5000) != WAIT_OBJECT_0) return 5;
        if (timed && !burst)
        {
            QueryPerformanceCounter(&after);
            fenced_ticks += after.QuadPart - before.QuadPart;
        }
check_output:
        if (mip_updates && !pass) queue->detile_failed_recording = false;
        if (!linear_planes && !burst && !small_band_span && !shifting_bands && !busy_slot && !stream && !tail
                && !first_refresh && pass < PASSES - 1) continue;
        first_check = pass < PASSES ? pass + 1 - list_count : pass;
        for (check = first_check; check <= pass; ++check)
        {
            BYTE delta = (BYTE)(check ^ pass);

            for (i = 0; i < texture_count; ++i)
                for (sub = 0; sub < sub_count; ++sub)
                    for (row = 0; row < rows[sub]; ++row)
                    {
                        UINT64 offset = i * stride + footprints[sub].Offset + row * footprints[sub].Footprint.RowPitch;
                        const BYTE *expected = linear + offset;
                        const BYTE *actual = output + check % list_count * pass_stride + offset;
                        bool different;

                        /* Each queued pass tags either one row in mip zero or every row in mip one. */
                        if (delta && sub % MIPS == (raw_bands ? 0 : 1)
                                && (!raw_bands || row == (i % 2 ? rows[sub] - 1 : rows[sub] / 2)))
                            different = actual[0] != (expected[0] ^ delta)
                                    || memcmp(expected + 1, actual + 1, row_size[sub] - 1);
                        else
                            different = memcmp(expected, actual, row_size[sub]) != 0;
                        if (!different) continue;
                        fprintf(stderr, "Pass %u, texture %u, subresource %u, row %u differ.\n", check, i, sub, row);
                        return 6;
                    }
        }
    }

    printf("%u textures and %u %s matched through loss and return of CPU access, %.3f ms per CPU submit",
            texture_count, sub_count, mip_updates ? "subresources" : "mips",
            1000.0 * ticks / frequency.QuadPart / (PASSES - WARMUP));
    if (burst) printf(" with %u submissions per fence", BURST);
    else printf(" and %.3f ms through the fence", 1000.0 * fenced_ticks / frequency.QuadPart / (PASSES - WARMUP));
    printf(" over %u updates\n", PASSES - WARMUP);
    if (raw || linear_planes)
    {
        printf("%I64u uploaded bytes per update\n", uploaded / (PASSES - WARMUP));
        printf("%I64u reserved staging bytes per update\n", reserved / (PASSES - WARMUP));
    }
    ID3D12Resource_Unmap(readback->host_res, 0, NULL);
    ID3D12Fence_Release(fence);
    for (slot = 0; slot < list_count; ++slot) IUnknown_Release((IUnknown *)lists[slot]);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)readback);
    for (i = 0; i < texture_count; ++i)
    {
        IUnknown_Release((IUnknown *)textures[i]);
        if (physical_planes)
        {
            ULONG_PTR count = guest_size / 65536 + 1;

            if (!VirtualFree(planes[i].reservation, 0, MEM_RELEASE) || !VirtualFree(planes[i].writer, 0, MEM_RELEASE)
                    || !VirtualFree(planes[i].second, 0, MEM_RELEASE)
                    || !FreeUserPhysicalPages(GetCurrentProcess(), &count, planes[i].pfns)) return 4;
            HeapFree(GetProcessHeap(), 0, planes[i].pfns);
        }
        else VirtualFree(tiled[i], 0, MEM_RELEASE);
    }
    if (views) IUnknown_Release((IUnknown *)views);
    METHOD(computer, 1, release_comp_fn)(computer);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    VirtualFree(linear, 0, MEM_RELEASE);
    return 0;
}

/* Check the CPU upload path against individual element addresses. In
 * particular, a worker's band may start at a nonzero tile row and may
 * have neither the first slice nor the start of the mip mapped. */
static int check_cpu_rows(HMODULE xg)
{
    static const DXGI_FORMAT formats[] = {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC7_UNORM,
            DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT};
    static const UINT layouts[] = {0x105, 0x106, 0x109, 0x10a, 0x119};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
            .Height = 531, .DepthOrArraySize = 2, .MipLevels = 6, .SampleDesc.Count = 1};
    create_comp_fn create = (void *)GetProcAddress(xg, "XGCreateTextureComputer");
    xg_copy_texture_rows_fn rows = (void *)GetProcAddress(xg, "XGWineCopyTextureRows");
    xg_copy_texture_band_fn band = (void *)GetProcAddress(xg, "XGWineCopyTextureBand");
    xg_get_texture_band_layout_fn bands = (void *)GetProcAddress(xg, "XGWineGetTextureBandLayout");
    UINT f, l, w, mip, checked = 0, strips = 0;
    UINT32 seed = 1531;
    HRESULT hr;

    if (!create || !rows || !band || !bands) return 2;
    for (f = 0; f < ARRAYSIZE(formats); ++f)
    for (l = 0; l < ARRAYSIZE(layouts); ++l)
    for (w = 512; w <= 513; ++w)
    {
        XG_RESOURCE_LAYOUT layout;
        const XG_PLANE_LAYOUT *p = &layout.Plane[0];
        void *computer;
        BYTE *tiled;
        UINT64 i;

        desc.Width = w;
        desc.Format = formats[f];
        desc.Layout = layouts[l];
        CHECK(create(&desc, &computer));
        CHECK(METHOD(computer, 2, layout_fn)(computer, &layout));
        if (!(tiled = malloc(layout.SizeBytes))) return 2;
        for (i = 0; i < layout.SizeBytes; ++i)
        {
            seed = seed * 1664525u + 1013904223u;
            tiled[i] = seed >> 24;
        }
        for (mip = 0; mip < desc.MipLevels; ++mip)
        {
            const XG_MIPLEVEL_LAYOUT *m = &p->MipLayout[mip];
            UINT sub = mip + desc.MipLevels, n = m->HeightElements, bpe = p->BytesPerElement;
            UINT x, y, pitch = m->WidthElements * bpe + 13, bytes = n * pitch + 16;
            BYTE *actual = malloc(bytes), *expected = malloc(bytes);

            if (!actual || !expected || n < 3) return 2;
            memset(actual, 0xcd, bytes);
            memset(expected, 0xcd, bytes);
            for (y = 0; y < n; ++y)
            for (x = 0; x < m->WidthElements; ++x)
            {
                UINT64 off = METHOD(computer, 6, texel_offset_fn)(computer, 0, mip, x, y, 1, 0, NULL);

                if (off + bpe > layout.SizeBytes) return 3;
                memcpy(expected + 3 + pitch * y + x * bpe, tiled + off, bpe);
            }
            CHECK(rows(computer, actual + 3, sub, tiled, pitch, n, 1, n - 1));
            for (x = 0; x < pitch; ++x)
                if (actual[3 + x] != 0xcd || actual[3 + pitch * (n - 1) + x] != 0xcd) goto failed;
            CHECK(rows(computer, actual + 3, sub, tiled, pitch, n, 0, 1));
            CHECK(rows(computer, actual + 3, sub, tiled, pitch, n, n - 1, n));
            if (memcmp(actual, expected, bytes)) goto failed;
            if (!m->IsMipTail)
            {
                UINT64 base = p->BaseOffsetBytes + p->SliceSizeBytes + m->OffsetBytes, stride;
                UINT height, block;

                CHECK(bands(computer, sub, base, m->Slice2DSizeBytes, n, &height, &block, &stride));
                if (!height || !stride) return 3;
                memset(actual, 0xcd, bytes);
                for (y = 0; y < n; y += height)
                {
                    UINT64 off = base + (y / height) * stride;

                    if (off + stride > layout.SizeBytes) return 3;
                    CHECK(band(computer, actual + 3 + pitch * y, sub, tiled + off, off, stride,
                            pitch, y, min(y + height, n)));
                    ++strips;
                }
                if (memcmp(actual, expected, bytes)) goto failed;
            }
            free(actual);
            free(expected);
            ++checked;
            continue;
failed:
            fprintf(stderr, "CPU detile mismatch format %u layout %#x width %u mip %u.\n",
                    desc.Format, desc.Layout, w, mip);
            return 3;
        }
        free(tiled);
        METHOD(computer, 1, release_comp_fn)(computer);
    }
    printf("CPU detile matched %u subresources and %u bands.\n", checked, strips);
    return 0;
}

int main(int argc, char **argv)
{
    HMODULE dll, xg = LoadLibraryA("xg_xs.dll");
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list;
    struct xs_resource *texture;
    void *allocator, *computer;
    ID3D12Fence *fence;
    struct xs_resource *readback;
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };
    D3D12_RESOURCE_DESC guest = {0}, host, buffer = {0};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    XG_RESOURCE_LAYOUT layout;
    struct xg_detile_params params;
    BOOL (__cdecl *get_params)(void *, struct xg_detile_params *);
    UINT rows, i, j;
    UINT64 row_size, size;
    BYTE *tiled, *linear, *output;
    BOOL expect_gpu;
    HANDLE finished;
    HRESULT hr;

    if (argc == 2 && !strcmp(argv[1], "--cpu-rows")) return xg ? check_cpu_rows(xg) : 2;
    dll = LoadLibraryA("d3d12_xs.dll");
    finished = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!dll || !xg || !finished) return 2;
    if (argc == 2 && (!strncmp(argv[1], "--linear-planes", 15) || !strcmp(argv[1], "--batch")
            || !strcmp(argv[1], "--resident-mips") || !strcmp(argv[1], "--small-mips") || !strcmp(argv[1], "--raw-tail")
            || !strcmp(argv[1], "--raw-tail-batch") || !strcmp(argv[1], "--raw-tail-stream")
            || !strcmp(argv[1], "--raw-first-refresh")
            || !strcmp(argv[1], "--raw-mip-updates") || !strcmp(argv[1], "--raw-xor-updates") || !strcmp(argv[1], "--raw-all-mips")
            || !strcmp(argv[1], "--raw-upload-burst") || !strcmp(argv[1], "--raw-band-updates")
            || !strcmp(argv[1], "--raw-upload-slot") || !strcmp(argv[1], "--raw-upload-slot-eager")
            || !strcmp(argv[1], "--raw-band-burst") || !strcmp(argv[1], "--raw-band-xor") || !strcmp(argv[1], "--raw-band-bc3")
            || !strcmp(argv[1], "--raw-band-span") || !strcmp(argv[1], "--raw-band-xor-span") || !strcmp(argv[1], "--raw-band-bc3-span")
            || !strcmp(argv[1], "--raw-band-large-switch")
            || !strcmp(argv[1], "--raw-band-large") || !strcmp(argv[1], "--raw-band-large-span")
            || !strcmp(argv[1], "--raw-band-large-xor") || !strcmp(argv[1], "--raw-band-large-bc3")
            || !strcmp(argv[1], "--raw-band-large-bc1") || !strcmp(argv[1], "--raw-band-large-bc7")
            || !strcmp(argv[1], "--raw-large-all-mips") || !strcmp(argv[1], "--raw-large-mip-rewrites")
            || !strcmp(argv[1], "--mixed-mips") || !strcmp(argv[1], "--stream-recheck")
            || !strcmp(argv[1], "--large-rgba8") || !strcmp(argv[1], "--large-xor") || !strcmp(argv[1], "--large-bc3")))
    {
        int result = batch_parity(dll, xg, finished, argv[1]);

        CloseHandle(finished);
        return result;
    }
    if (argc != 4) return 2;
    expect_gpu = atoi(argv[3]) != 0;
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));

    guest.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    guest.Width = 511;
    guest.Height = 257;
    guest.DepthOrArraySize = guest.MipLevels = guest.SampleDesc.Count = 1;
    guest.Format = strtoul(argv[1], NULL, 0);
    guest.Layout = strtoul(argv[2], NULL, 0);
    host = guest;
    host.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    CHECK(((create_comp_fn)GetProcAddress(xg, "XGCreateTextureComputer"))(&guest, &computer));
    CHECK(METHOD(computer, 2, layout_fn)(computer, &layout));
    get_params = (void *)GetProcAddress(xg, "XGWineGetDetileParams");
    printf("computed swizzle %#x, export %p, eligible %d.\n", layout.Plane[0].MipLayout[0].SwizzleMode,
            get_params, get_params ? get_params(computer, &params) : -1);
    tiled = VirtualAlloc(NULL, layout.SizeBytes + 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!tiled) return 3;
    ID3D12Device2_GetCopyableFootprints(device->host_dev, &host, 0, 1, 0, &dst.PlacedFootprint, &rows, &row_size, &size);
    if (!size) return 4;
    linear = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!linear) return 5;
    for (i = 0; i < rows; ++i)
        for (j = 0; j < row_size; ++j)
            linear[i * dst.PlacedFootprint.Footprint.RowPitch + j] = ((i * 13 + j * 7) ^ (j >> 3) ^ (i >> 2)) & 0xff;
    CHECK(METHOD(computer, 8, tile_fn)(computer, tiled, 0, 0, linear, dst.PlacedFootprint.Footprint.RowPitch, 0));
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)tiled, &guest, D3D12_RESOURCE_STATE_COPY_SOURCE,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&texture));
    if (!texture->host_res || !texture->is_tiled) return 6;
    CHECK(METHOD(device, 36, fence_fn)(device, 0, D3D12_FENCE_FLAG_NONE,
            GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    if (getenv("XS_TEST_DETILE_RETRY")) queue->detile_failed_recording = true;
    if (initialize_placed_images(queue, list, allocator, fence, finished)) return 7;

    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = size;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    CHECK(METHOD(device, 27, committed_fn)(device, &heap, 0, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    src.pResource = (ID3D12Resource *)texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = (ID3D12Resource *)readback;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    METHOD(list, 16, copy_fn)(list, &dst, 0, 0, 0, &src, NULL);
    CHECK(METHOD(list, 9, close_fn)(list));
    printf("guest size %llu, resource size %llu, VA count %u, dirty %d, queue type %u\n",
            (unsigned long long)layout.SizeBytes, (unsigned long long)texture->size_bytes,
            device->va_count, texture->cpu_dirty, queue->m_Type);
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 2));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 2, finished));
    if (WaitForSingleObject(finished, 15000) != WAIT_OBJECT_0) return 7;
    CHECK(ID3D12Resource_Map(readback->host_res, 0, NULL, (void **)&output));
    for (i = 0; i < rows; ++i)
    {
        j = i * dst.PlacedFootprint.Footprint.RowPitch;
        if (memcmp(linear + j, output + j, row_size))
        {
            fprintf(stderr, "Readback row %u differs, scratch %p, uploaded %u, subresources %u, dirty %d.\n",
                    i, queue->detile_scratch, texture->uploaded_subres_count,
                    texture->xg_sub_count, texture->cpu_dirty);
            return 8;
        }
    }
    CHECK(METHOD(texture->xg_comp, 2, layout_fn)(texture->xg_comp, &layout));
    printf("resource swizzle %#x, eligible %d, dev pso %p, scratch %p.\n", layout.Plane[0].MipLayout[0].SwizzleMode,
            get_params ? get_params(texture->xg_comp, &params) : -1, device->detile_pso, queue->detile_scratch);
    printf("format %u layout %#x, %llu matching bytes, detiled by %s\n", guest.Format, guest.Layout,
            (unsigned long long)rows * row_size, queue->detile_scratch ? "GPU" : "CPU");
    hr = !!queue->detile_scratch == expect_gpu ? 0 : 9;
    ID3D12Resource_Unmap(readback->host_res, 0, NULL);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)readback);
    IUnknown_Release((IUnknown *)texture);
    METHOD(computer, 1, release_comp_fn)(computer);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    VirtualFree(linear, 0, MEM_RELEASE);
    VirtualFree(tiled, 0, MEM_RELEASE);
    CloseHandle(finished);
    return hr;
}

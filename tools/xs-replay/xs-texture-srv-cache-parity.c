/* Exercise cached texture SRVs and transient buffer SRV ownership. */
#include <initguid.h>
#include "d3d12_xs_private.h"
#include <d3dcompiler.h>
#include <stdio.h>

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    fprintf(stderr, "%s failed with %#lx\n", #expr, (unsigned long)hr_); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])
#define GUID_EXPORT(dll, name) ((const GUID *)GetProcAddress(dll, #name))

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *srv_fn)(void *, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *raw_srv_fn)(void *, const D3D12_RESOURCE_DESC *,
        const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef void (WINAPI *copy_fn)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
        D3D12_DESCRIPTOR_HEAP_TYPE);

static void write_raw_srv(struct xs_device *device, const D3D12_RESOURCE_DESC *image, UINT64 address,
        unsigned int slice, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC desc = {0};

    desc.Format = DXGI_FORMAT_R32_UINT;
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.Texture2DArray.MipLevels = 1;
    desc.Texture2DArray.FirstArraySlice = slice;
    desc.Texture2DArray.ArraySize = 1;
    desc.ResourceLocation = address;
    METHOD(device, 70, raw_srv_fn)(device, image, &desc, dst);
}

static void write_srv(struct xs_device *device, struct xs_resource *image, unsigned int slice,
        D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC desc = {0};

    if (image->is_raw_placed)
    {
        write_raw_srv(device, &image->desc, image->xbox_va, slice, dst);
        return;
    }
    desc.Format = DXGI_FORMAT_R32_UINT;
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.Texture2DArray.MipLevels = 1;
    desc.Texture2DArray.FirstArraySlice = slice;
    desc.Texture2DArray.ArraySize = 1;
    METHOD(device, 18, srv_fn)(device, image, &desc, dst);
}

enum { WORKERS = 4, WRITES = 8192, COPY_SLOTS = 512 };

struct srv_worker
{
    HANDLE start;
    struct xs_device *device;
    struct xs_resource *image;
    D3D12_CPU_DESCRIPTOR_HANDLE guest_slot;
    D3D12_CPU_DESCRIPTOR_HANDLE host_slot;
    void *first[6];
    unsigned int slices, changed;
};

static DWORD WINAPI run_srv_worker(void *arg)
{
    struct srv_worker *worker = arg;
    unsigned int i;

    if (WaitForSingleObject(worker->start, 5000) != WAIT_OBJECT_0) return 1;
    for (i = 0; i < WRITES; ++i)
    {
        unsigned int slice = i % worker->slices;
        void *object;

        write_srv(worker->device, worker->image, slice, worker->guest_slot);
        /* vkd3d's CPU descriptor begins with the reference to its view. */
        memcpy(&object, (const void *)worker->host_slot.ptr, sizeof(object));
        if (!object) return 2;
        if (worker->first[slice]) worker->changed += object != worker->first[slice];
        else worker->first[slice] = object;
    }
    return 0;
}

static int benchmark_srvs(struct xs_device *device, struct xs_resource *image, struct xs_desc_heap *heap,
        bool expect_reuse, unsigned int count, unsigned int slices)
{
    HANDLE start = CreateEventW(NULL, TRUE, FALSE, NULL), threads[WORKERS];
    struct srv_worker workers[WORKERS] = {0};
    LARGE_INTEGER before, after, frequency;
    unsigned int i, j, changed = 0;
    DWORD result;

    EXPECT(start && count <= WORKERS);
    for (i = 0; i < count; ++i)
    {
        struct srv_worker *worker = &workers[i];

        worker->start = start;
        worker->device = device;
        worker->image = image;
        worker->slices = slices;
        worker->guest_slot.ptr = (UINT_PTR)heap->shadow_cpu + (i + 2) * heap->xbox_inc;
        worker->host_slot.ptr = heap->host_cpu_start.ptr + (i + 2) * heap->host_inc;
        EXPECT((threads[i] = CreateThread(NULL, 0, run_srv_worker, worker, 0, NULL)));
    }
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&before);
    SetEvent(start);
    EXPECT(WaitForMultipleObjects(count, threads, TRUE, 10000) == WAIT_OBJECT_0);
    QueryPerformanceCounter(&after);
    for (i = 0; i < count; ++i)
    {
        EXPECT(GetExitCodeThread(threads[i], &result) && !result);
        CloseHandle(threads[i]);
        changed += workers[i].changed;
        if (expect_reuse && i)
            for (j = 0; j < slices; ++j)
                EXPECT(workers[i].first[j] == workers[0].first[j]);
    }
    CloseHandle(start);
    EXPECT(!expect_reuse || !changed);
    printf("%u writes across %u threads and %u slices, %.3f ms, %u changed view objects after warmup\n",
            count * WRITES, count, slices, 1000.0 * (after.QuadPart - before.QuadPart) / frequency.QuadPart, changed);
    return 0;
}

struct descriptor_worker
{
    HANDLE start;
    struct xs_device *device;
    D3D12_CPU_DESCRIPTOR_HANDLE dst, src[2];
    unsigned int inc, count, pass;
    struct xs_resource *texture;
};

static DWORD WINAPI run_descriptor_worker(void *arg)
{
    const struct descriptor_worker *worker = arg;
    unsigned int i;

    if (WaitForSingleObject(worker->start, 5000) != WAIT_OBJECT_0) return 1;
    for (i = 0; i < worker->count; ++i)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {worker->dst.ptr + (i % COPY_SLOTS) * worker->inc};

        unsigned int slice = (i / COPY_SLOTS + worker->pass) % 2;

        if (worker->texture)
            write_srv(worker->device, worker->texture, slice, dst);
        else
            METHOD(worker->device, 24, copy_fn)(worker->device, 1, dst,
                    worker->src[slice], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    return 0;
}

static int benchmark_descriptor_writes(HMODULE dll, struct xs_device *device, struct xs_cmd_queue *queue,
        struct xs_cmd_alloc *allocator, ID3D12Fence *fence, HANDLE done, struct xs_desc_heap *heap,
        struct xs_resource *texture, unsigned int first_slot, unsigned int threads, bool dense, bool check_deferred,
        bool write, UINT64 *fence_value)
{
    static const unsigned int passes = 12;
    BYTE tokens[2][XS_DESC_INC_CBV_SRV_UAV] = {0};
    struct xs_cmd_list *list;
    LARGE_INTEGER before, written, queued, frequency;
    LONGLONG write_ticks = 0, submit_ticks = 0;
    unsigned int pass, i, j;

    EXPECT(heap->shadow_watch_active && QueryPerformanceFrequency(&frequency));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(dll, IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(list, 9, close_fn)(list));
    for (i = 0; i < 2; ++i) write_srv(device, texture, i, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)tokens[i]});

    for (pass = 0; pass < passes; ++pass)
    {
        struct descriptor_worker workers[WORKERS];
        HANDLE start = CreateEventW(NULL, TRUE, FALSE, NULL), tasks[WORKERS];
        const unsigned int count = dense ? COPY_SLOTS : WRITES;
        const unsigned int expected = (pass + count / COPY_SLOTS - 1) % 2;

        EXPECT(start);
        for (i = 0; i < threads; ++i)
        {
            const UINT32 slot = first_slot + 2 + i * COPY_SLOTS;

            workers[i] = (struct descriptor_worker){start, device, {(SIZE_T)heap->shadow_cpu + slot * heap->xbox_inc},
                    {{(SIZE_T)tokens[0]}, {(SIZE_T)tokens[1]}}, heap->xbox_inc, count, pass, write ? texture : NULL};
            EXPECT((tasks[i] = CreateThread(NULL, 0, run_descriptor_worker, &workers[i], 0, NULL)));
        }
        QueryPerformanceCounter(&before);
        SetEvent(start);
        EXPECT(WaitForMultipleObjects(threads, tasks, TRUE, 10000) == WAIT_OBJECT_0);
        QueryPerformanceCounter(&written);
        if (check_deferred && !pass) EXPECT(heap->entries[first_slot + 2].kind == XS_DESC_EMPTY);
        METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
        QueryPerformanceCounter(&queued);
        if (pass >= 4)
        {
            write_ticks += written.QuadPart - before.QuadPart;
            submit_ticks += queued.QuadPart - written.QuadPart;
        }
        ++*fence_value;
        CHECK(METHOD(queue, 16, signal_fn)(queue, fence, *fence_value));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, *fence_value, done));
        EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
        for (i = 0; i < threads; ++i)
        {
            const UINT32 *token = (const UINT32 *)tokens[expected];
            DWORD status;

            EXPECT(GetExitCodeThread(tasks[i], &status) && !status);
            CloseHandle(tasks[i]);
            for (j = 0; j < COPY_SLOTS; ++j)
            {
                const struct xs_desc_entry *entry = &heap->entries[first_slot + 2 + i * COPY_SLOTS + j];

                EXPECT(entry->res == texture && entry->mirrored_src_heap_id == token[1]
                        && entry->mirrored_src_idx == token[2] && entry->mirrored_src_gen == token[3]);
            }
        }
        CloseHandle(start);
    }
    printf("%u descriptor %s across %u threads, %.3f ms for writes and %.3f ms for CPU submit\n",
            threads * (dense ? COPY_SLOTS : WRITES), write ? "creations" : "copies", threads,
            1000.0 * write_ticks / frequency.QuadPart / (passes - 4),
            1000.0 * submit_ticks / frequency.QuadPart / (passes - 4));
    IUnknown_Release((IUnknown *)list);
    return 0;
}

static D3D12_RESOURCE_DESC buffer_desc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC desc = {0};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return desc;
}

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {0};
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

enum { BUFFER_CACHE_SPAN = 16 * 1024 * 1024 };

static int prepare_buffer_views(ID3D12Device *device, struct xs_desc_heap *heap, ID3D12Resource *buffer,
        bool expect_cache)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC desc = {.Format = DXGI_FORMAT_R32_TYPELESS,
            .ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Buffer = {.NumElements = 4, .Flags = D3D12_BUFFER_SRV_FLAG_RAW}};
    void (CDECL *enable_cache)(ID3D12Resource *);
    D3D12_CPU_DESCRIPTOR_HANDLE dst = {heap->host_cpu_start.ptr + 2 * heap->host_inc};
    void *first, *shorter, *distant;

    enable_cache = (void *)GetProcAddress(GetModuleHandleA("wined3d.dll"), "vkd3d_enable_transient_buffer_srv_cache");
    EXPECT(!expect_cache || enable_cache);
    if (enable_cache) enable_cache(buffer);
    ID3D12Device_CreateShaderResourceView(device, buffer, &desc, dst);
    memcpy(&first, (const void *)dst.ptr, sizeof(first));

    /* A second size at the same offset and a second offset with the same
     * cache index both evict the earlier entry. Its descriptor owns a ref. */
    dst.ptr += heap->host_inc;
    desc.Buffer.NumElements = 1;
    ID3D12Device_CreateShaderResourceView(device, buffer, &desc, dst);
    memcpy(&shorter, (const void *)dst.ptr, sizeof(shorter));
    dst.ptr += heap->host_inc;
    desc.Buffer.NumElements = 4;
    desc.Buffer.FirstElement = BUFFER_CACHE_SPAN / sizeof(UINT32);
    ID3D12Device_CreateShaderResourceView(device, buffer, &desc, dst);
    memcpy(&distant, (const void *)dst.ptr, sizeof(distant));
    EXPECT(first && shorter && distant && first != shorter && first != distant && shorter != distant);
    return 0;
}

static int prepare_retained_buffer_views(ID3D12Device *device, struct xs_desc_heap *heap, ID3D12Resource *buffer)
{
    /* With buffer, format and extent fixed, these offsets hash to
     * the same bucket as zero in the retained view table. */
    static const unsigned int offsets[] =
    {
        0x5a0000, 0x9bd500, 0xf5d500, 0x137aa00, 0x191aa00, 0x1d37f00, 0x26f5400, 0x30b2900, 0x3a6fe00,
    };
    D3D12_SHADER_RESOURCE_VIEW_DESC desc = {.Format = DXGI_FORMAT_R32_TYPELESS,
            .ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Buffer = {.NumElements = 4, .Flags = D3D12_BUFFER_SRV_FLAG_RAW}};
    D3D12_CPU_DESCRIPTOR_HANDLE pinned = {heap->host_cpu_start.ptr + 2 * heap->host_inc};
    D3D12_CPU_DESCRIPTOR_HANDLE temp = {pinned.ptr + heap->host_inc};
    D3D12_CPU_DESCRIPTOR_HANDLE distant = {temp.ptr + heap->host_inc};
    void *first, *reused, *next;
    unsigned int i;

    for (i = 0; i < 2048; ++i)
    {
        desc.Buffer.FirstElement = (0x400000 + i * 256) / sizeof(UINT32);
        ID3D12Device_CreateShaderResourceView(device, buffer, &desc, temp);
    }

    desc.Buffer.FirstElement = 0;
    ID3D12Device_CreateShaderResourceView(device, buffer, &desc, temp);
    memcpy(&first, (const void *)temp.ptr, sizeof(first));
    EXPECT(first);
    desc.Buffer.FirstElement = BUFFER_CACHE_SPAN / sizeof(UINT32);
    ID3D12Device_CreateShaderResourceView(device, buffer, &desc, temp);
    ID3D12Device_CopyDescriptorsSimple(device, 1, distant, temp, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    desc.Buffer.FirstElement = 0;
    ID3D12Device_CreateShaderResourceView(device, buffer, &desc, pinned);
    memcpy(&reused, (const void *)pinned.ptr, sizeof(reused));
    EXPECT(reused == first);

    for (i = 0; i < ARRAYSIZE(offsets); ++i)
    {
        desc.Buffer.FirstElement = offsets[i] / sizeof(UINT32);
        ID3D12Device_CreateShaderResourceView(device, buffer, &desc, temp);
    }
    desc.Buffer.FirstElement = 0;
    ID3D12Device_CreateShaderResourceView(device, buffer, &desc, temp);
    memcpy(&next, (const void *)temp.ptr, sizeof(next));
    EXPECT(next && next != first);
    return 0;
}

int main(int argc, char **argv)
{
    static const char texture_source[] = "Texture2DArray<uint> image : register(t0); RWBuffer<uint> output : register(u0); "
            "[numthreads(1,1,1)] void main() { output[0] = image.Load(int4(0,0,0,0)); }";
    static const char buffer_source[] = "ByteAddressBuffer stage : register(t0); RWBuffer<uint> output : register(u0); "
            "[numthreads(1,1,1)] void main() { output[0] = stage.Load(12); }";
    const bool alias = argc > 3 && !strcmp(argv[3], "--buffer-alias");
    const bool storage = alias && argc > 4;
    const bool retained = argc > 3 && !strcmp(argv[3], "--retained-buffer");
    const bool buffer = alias || retained || (argc > 3 && !strcmp(argv[3], "--buffer"));
    const bool copy_dense = argc > 3 && !strcmp(argv[3], "--copy-dense");
    const bool copy_paged = argc > 3 && !strcmp(argv[3], "--copy-paged");
    const bool copy_cap = argc > 3 && !strcmp(argv[3], "--copy-cap");
    const bool copy = copy_dense || copy_paged || copy_cap || (argc > 3 && !strcmp(argv[3], "--copy"));
    const bool write_dense = argc > 3 && !strcmp(argv[3], "--write-dense");
    const bool write_paged = argc > 3 && !strcmp(argv[3], "--write-paged");
    const bool write = write_dense || write_paged || (argc > 3 && !strcmp(argv[3], "--write"));
    const bool paged = copy_paged || write_paged;
    const bool submit_xs = alias || copy || write;
    const UINT32 first_slot = paged ? XS_DESC_RING_BASE : 0;
    const char *source = buffer ? buffer_source : texture_source;
    const UINT32 pattern[] = {0x1234cafe, 0x8765beef, 0x13572468, 0xfedcba98, 0x65431111, 0xabbb342d};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            paged ? XS_DESC_HEAP_HOST_MAX + 1 : 2 + WORKERS * (submit_xs ? COPY_SLOTS : 1),
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_HEAP_PROPERTIES gpu_heap = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES read_heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES upload_heap = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    const D3D12_RESOURCE_DESC tex_desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1, 1, ARRAYSIZE(pattern), 1,
            DXGI_FORMAT_R32_UINT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
    const D3D12_RESOURCE_DESC gpu_desc = buffer_desc(4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const D3D12_RESOURCE_DESC read_desc = buffer_desc(4, 0);
    const D3D12_RESOURCE_DESC upload_desc = buffer_desc(retained ? 64 * 1024 * 1024
            : buffer ? BUFFER_CACHE_SPAN + 16 : ARRAYSIZE(pattern) * 512, 0);
    D3D12_ROOT_PARAMETER param = {0};
    D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc = {0};
    D3D12_UNORDERED_ACCESS_VIEW_DESC view_desc = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE srv, uav;
    D3D12_GPU_DESCRIPTOR_HANDLE table;
    ID3D12Device *device;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12DescriptorHeap *heap;
    struct xs_device *xs_device;
    struct xs_cmd_queue *xs_queue = NULL;
    struct xs_cmd_alloc *xs_allocator = NULL;
    UINT64 fence_value = 0;
    struct xs_resource *xs_image = NULL;
    struct xs_desc_heap *xs_heap, *watched_heap = NULL, *scratch = NULL;
    struct xs_desc_heap *sampler_heaps[16] = {0};
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    ID3D12RootSignature *root;
    ID3D12PipelineState *pipeline;
    ID3D12Resource *tex = NULL, *gpu, *readback, *upload;
    ID3D12Fence *fence;
    ID3DBlob *root_blob, *shader;
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    bool expect_cache = argc > 1 && atoi(argv[1]);
    unsigned int count = argc > 2 ? atoi(argv[2]) : WORKERS, pass, i;
    unsigned int slices = argc > 3 && !strcmp(argv[3], "--churn") ? ARRAYSIZE(pattern) : 4;
    const bool raw_scratch = argc > 3 && !strcmp(argv[3], "--raw-scratch");
    bool raw = raw_scratch || (argc > 3 && !strcmp(argv[3], "--raw"));
    BYTE saved_token[XS_DESC_INC_CBV_SRV_UAV];
    void *guest_storage = NULL;
    BYTE alias_views[6][XS_DESC_INC_CBV_SRV_UAV];
    UINT32 *values;

    EXPECT(dll && event && count && count <= WORKERS);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(dll, IID_ID3D12Device), (void **)&xs_device));
    device = xs_device->host_dev0;
    /* DXBC ByteAddressBuffer expects a texel buffer. Pass the compiled
     * xs-buffer-alias.comp path for the native XS storage buffer layout. */
    if (alias && (storage ? !xs_device->create_ssbo_srv || !xs_device->create_ssbo_uav
            : !!xs_device->create_ssbo_srv))
    {
        fprintf(stderr, "Expected %s. Use --buffer-alias file.spv for SSBOs or XS_SSBO_BUF_SRV=0 for DXBC.\n",
                storage ? "mutable storage buffers" : "texel buffers");
        return 2;
    }
    if (submit_xs)
    {
        CHECK(METHOD(xs_device, 8, queue_fn)(xs_device, &queue_desc,
                GUID_EXPORT(dll, IID_ID3D12CommandQueue), (void **)&xs_queue));
        CHECK(METHOD(xs_device, 9, allocator_fn)(xs_device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                GUID_EXPORT(dll, IID_ID3D12CommandAllocator), (void **)&xs_allocator));
        CHECK(METHOD(xs_device, 36, fence_fn)(xs_device, 0, 0, GUID_EXPORT(dll, IID_ID3D12Fence), (void **)&fence));
        allocator = xs_allocator->host_alloc;
    }
    else
    {
        const D3D12_DESCRIPTOR_HEAP_DESC watched_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};

        /* Reserve deferred publication for another heap. This control uses
         * the host queue directly and exercises the eager fallback. */
        CHECK(METHOD(xs_device, 14, heap_fn)(xs_device, &watched_desc,
                GUID_EXPORT(dll, IID_ID3D12DescriptorHeap), (void **)&watched_heap));
        CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
        CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void **)&allocator));
        CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    }
    if (copy_cap)
    {
        const D3D12_DESCRIPTOR_HEAP_DESC samplers = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};

        for (i = 0; i < ARRAYSIZE(sampler_heaps); ++i)
            CHECK(METHOD(xs_device, 14, heap_fn)(xs_device, &samplers,
                    GUID_EXPORT(dll, IID_ID3D12DescriptorHeap), (void **)&sampler_heaps[i]));
    }
    CHECK(METHOD(xs_device, 14, heap_fn)(xs_device, &heap_desc,
            GUID_EXPORT(dll, IID_ID3D12DescriptorHeap), (void **)&xs_heap));
    heap = xs_heap->host_heap;

    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable.NumDescriptorRanges = ARRAYSIZE(ranges);
    param.DescriptorTable.pDescriptorRanges = ranges;
    root_desc.NumParameters = 1;
    root_desc.pParameters = &param;
    CHECK(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_blob, NULL));
    CHECK(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(root_blob),
            ID3D10Blob_GetBufferSize(root_blob), &IID_ID3D12RootSignature, (void **)&root));
    if (storage)
    {
        WCHAR path[MAX_PATH];

        EXPECT(MultiByteToWideChar(CP_ACP, 0, argv[4], -1, path, ARRAYSIZE(path)));
        CHECK(D3DReadFileToBlob(path, &shader));
    }
    else CHECK(D3DCompile(source, strlen(source), NULL, NULL, NULL, "main", "cs_5_0", 0, 0, &shader, NULL));
    pipeline_desc.pRootSignature = root;
    pipeline_desc.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(shader);
    pipeline_desc.CS.BytecodeLength = ID3D10Blob_GetBufferSize(shader);
    CHECK(ID3D12Device_CreateComputePipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&pipeline));
    ID3D10Blob_Release(shader);
    ID3D10Blob_Release(root_blob);

    srv.ptr = (UINT_PTR)xs_heap->shadow_cpu + first_slot * xs_heap->xbox_inc;
    if (alias)
    {
        const D3D12_RESOURCE_DESC image = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 128, 128, 1, 1,
                DXGI_FORMAT_R32_UINT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0};
        const D3D12_RESOURCE_DESC linear = buffer_desc(256, 0);
        D3D12XBOX_SHADER_RESOURCE_VIEW_DESC view = {0};

        EXPECT((guest_storage = VirtualAlloc(NULL, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
        CHECK(METHOD(xs_device, 44, placed_fn)(xs_device, (UINT_PTR)guest_storage, &image,
                D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(dll, IID_ID3D12Resource), (void **)&xs_image));
        EXPECT(xs_image->va_registry_slot && xs_image->size_bytes >= 4096);
        view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Buffer.FirstElement = 4;
        view.Buffer.NumElements = 16;
        for (i = 0; i < ARRAYSIZE(alias_views); ++i)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE dst = {srv.ptr + (2 + i) * xs_heap->xbox_inc};

            /* Equal shapes at different addresses must remain distinct after
             * a byte copy, even when the covering image has been released. */
            view.Format = i < 3 ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
            view.Buffer.Flags = i < 3 ? D3D12_BUFFER_SRV_FLAG_RAW : 0;
            view.Buffer.StructureByteStride = i < 3 ? 0 : 4;
            view.ResourceLocation = (UINT_PTR)guest_storage + (i + 1) * 256;
            *(UINT32 *)(UINT_PTR)(view.ResourceLocation + 28) = pattern[i];
            METHOD(xs_device, 70, raw_srv_fn)(xs_device, &linear, &view, dst);
            memcpy(alias_views[i], (const void *)dst.ptr, sizeof(alias_views[i]));
        }
    }
    else if (buffer)
    {
        CHECK(ID3D12Device_CreateCommittedResource(device, &upload_heap, 0, &upload_desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                NULL, &IID_ID3D12Resource, (void **)&upload));
        CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&values));
        values[3] = pattern[0];
        values[BUFFER_CACHE_SPAN / sizeof(*values) + 3] = pattern[1];
        ID3D12Resource_Unmap(upload, 0, NULL);
        if (retained ? prepare_retained_buffer_views(device, xs_heap, upload)
                : prepare_buffer_views(device, xs_heap, upload, expect_cache)) return 2;
    }
    else if (raw)
    {
        EXPECT((guest_storage = VirtualAlloc(NULL, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
        write_raw_srv(xs_device, &tex_desc, (UINT_PTR)guest_storage, 0, srv);
        EXPECT(xs_heap->entries[0].raw_copy && (xs_image = xs_heap->entries[0].res));
        IUnknown_AddRef((IUnknown *)xs_image);
    }
    else
        CHECK(METHOD(xs_device, 27, committed_fn)(xs_device, &gpu_heap, 0, &tex_desc,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(dll, IID_ID3D12Resource), (void **)&xs_image));
    if (!buffer)
    {
        tex = xs_image->host_res;
        if (raw_scratch)
        {
            const D3D12_DESCRIPTOR_HEAP_DESC scratch_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                    2 + WORKERS, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            struct xs_desc_heap *detached;
            BYTE *slot;

            CHECK(METHOD(xs_device, 14, heap_fn)(xs_device, &scratch_desc,
                    GUID_EXPORT(dll, IID_ID3D12DescriptorHeap), (void **)&scratch));
            if (benchmark_srvs(xs_device, xs_image, scratch, true, count, slices)) return 2;
            detached = xs_device->detached_heaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV];
            EXPECT(detached && detached->next_detached_slot > 0);
            printf("%ld detached snapshots after the scratch writes\n", (long)detached->next_detached_slot);
            EXPECT(expect_cache ? detached->next_detached_slot <= count * slices
                    : detached->next_detached_slot == count * WRITES);
            slot = scratch->shadow_cpu + 2 * scratch->xbox_inc;
            memcpy(saved_token, slot, sizeof(saved_token));
            write_srv(xs_device, xs_image, 0, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)slot});
        }
        else if (submit_xs)
        {
            if (benchmark_descriptor_writes(dll, xs_device, xs_queue, xs_allocator, fence, event, xs_heap,
                    xs_image, first_slot, count, copy_dense || write_dense, copy_cap, write, &fence_value)) return 2;
        }
        else if (benchmark_srvs(xs_device, xs_image, xs_heap, expect_cache && slices == 4, count, slices)) return 2;
        CHECK(ID3D12Device_CreateCommittedResource(device, &upload_heap, 0, &upload_desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                NULL, &IID_ID3D12Resource, (void **)&upload));
        CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&values));
        for (i = 0; i < ARRAYSIZE(pattern); ++i) values[128 * i] = pattern[i];
        ID3D12Resource_Unmap(upload, 0, NULL);
    }
    CHECK(ID3D12Device_CreateCommittedResource(device, &gpu_heap, 0, &gpu_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            NULL, &IID_ID3D12Resource, (void **)&gpu));
    CHECK(ID3D12Device_CreateCommittedResource(device, &read_heap, 0, &read_desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&readback));
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&values));
    uav = xs_heap->host_cpu_start;
    uav.ptr += ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    table = xs_heap->host_gpu_start;
    if (paged)
    {
        UINT32 host_page;

        EXPECT(xs_heap->ring_pt && (host_page = xs_heap->ring_pt[first_slot >> XS_DESC_PAGE_SHIFT]));
        uav.ptr += (SIZE_T)(host_page << XS_DESC_PAGE_SHIFT) * xs_heap->host_inc;
        table.ptr += (UINT64)(host_page << XS_DESC_PAGE_SHIFT) * xs_heap->host_inc;
    }
    view_desc.Format = DXGI_FORMAT_R32_UINT;
    view_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    view_desc.Buffer.NumElements = 1;
    if (storage) EXPECT(xs_device->create_ssbo_uav(device, gpu, 0, gpu_desc.Width, uav));
    else ID3D12Device_CreateUnorderedAccessView(device, gpu, NULL, &view_desc, uav);
    if (!buffer) write_srv(xs_device, xs_image, 0, (D3D12_CPU_DESCRIPTOR_HANDLE){0});

    for (pass = 0; pass <= (alias ? ARRAYSIZE(alias_views) - 1 : buffer ? 2 : raw_scratch ? 17 : 16); ++pass)
    {
        unsigned int target = pass % ARRAYSIZE(pattern);
        struct xs_cmd_list *xs_list = NULL;

        if (alias && pass + 1 == ARRAYSIZE(alias_views))
        {
            IUnknown_Release((IUnknown *)xs_image);
            xs_image = NULL;
        }
        else if (!alias && buffer && pass == 2)
        {
            const D3D12_SHADER_RESOURCE_VIEW_DESC replacement = {.Format = DXGI_FORMAT_R32_TYPELESS,
                    .ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                    .Buffer = {.NumElements = 4, .Flags = D3D12_BUFFER_SRV_FLAG_RAW}};
            D3D12_CPU_DESCRIPTOR_HANDLE held = {xs_heap->host_cpu_start.ptr + 2 * xs_heap->host_inc};
            UINT32 *replacement_data;

            /* The previous readback fence completed. Keep descriptors to
             * the old buffer alive while replacing the first exact view. */
            ID3D12Resource_Release(upload);
            CHECK(ID3D12Device_CreateCommittedResource(device, &upload_heap, 0, &upload_desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                    NULL, &IID_ID3D12Resource, (void **)&upload));
            CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&replacement_data));
            replacement_data[3] = pattern[target];
            ID3D12Resource_Unmap(upload, 0, NULL);
            ID3D12Device_CreateShaderResourceView(device, upload, &replacement, held);
        }
        if (!buffer) write_srv(xs_device, xs_image, (target + 1) % ARRAYSIZE(pattern), srv);
        if (submit_xs)
        {
            CHECK(METHOD(xs_device, 12, list_fn)(xs_device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                    xs_allocator, NULL, GUID_EXPORT(dll, IID_ID3D12GraphicsCommandList), (void **)&xs_list));
            list = (ID3D12GraphicsCommandList *)xs_list->host_cl;
            ID3D12GraphicsCommandList_SetPipelineState(list, pipeline);
        }
        else
            CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                    allocator, pipeline, &IID_ID3D12GraphicsCommandList, (void **)&list));
        if (!pass && !buffer)
        {
            if (raw) transition(list, tex, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            for (i = 0; i < ARRAYSIZE(pattern); ++i)
            {
                D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = tex, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                D3D12_TEXTURE_COPY_LOCATION src = {.pResource = upload, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                dst.SubresourceIndex = i;
                src.PlacedFootprint = (D3D12_PLACED_SUBRESOURCE_FOOTPRINT){i * 512, {DXGI_FORMAT_R32_UINT, 1, 1, 1, 256}};
                ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
            }
            transition(list, tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &heap);
        ID3D12GraphicsCommandList_SetComputeRootSignature(list, root);
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 0, table);
        ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
        transition(list, gpu, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, gpu, 0, 4);
        transition(list, gpu, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (submit_xs)
        {
            BYTE token[XS_DESC_INC_CBV_SRV_UAV];
            D3D12_CPU_DESCRIPTOR_HANDLE source = {(SIZE_T)token};
            D3D12_CPU_DESCRIPTOR_HANDLE intermediate = {srv.ptr + 2 * xs_heap->xbox_inc};

            CHECK(METHOD(xs_list, 9, close_fn)(xs_list));
            if (alias)
                METHOD(xs_device, 24, copy_fn)(xs_device, 1, srv,
                        (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)alias_views[pass]}, heap_desc.Type);
            else if (write)
                write_srv(xs_device, xs_image, target, srv);
            else
            {
                write_srv(xs_device, xs_image, target, source);
                METHOD(xs_device, 24, copy_fn)(xs_device, 1, intermediate, source, heap_desc.Type);
                METHOD(xs_device, 24, copy_fn)(xs_device, 1, srv, intermediate, heap_desc.Type);
                write_srv(xs_device, xs_image, (target + 1) % ARRAYSIZE(pattern), intermediate);
            }
            METHOD(xs_queue, 10, submit_fn)(xs_queue, 1, (void **)&xs_list);
            CHECK(METHOD(xs_queue, 16, signal_fn)(xs_queue, fence, ++fence_value));
        }
        else
        {
            CHECK(ID3D12GraphicsCommandList_Close(list));
            if (buffer)
            {
                D3D12_CPU_DESCRIPTOR_HANDLE held = {xs_heap->host_cpu_start.ptr + (pass == 1 ? 4 : 2) * xs_heap->host_inc};

                ID3D12Device_CopyDescriptorsSimple(device, 1, xs_heap->host_cpu_start, held, heap_desc.Type);
            }
            else if (raw_scratch && pass == 16)
            {
                METHOD(xs_device, 24, copy_fn)(xs_device, 1, srv,
                        (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)saved_token}, heap_desc.Type);
                target = (WRITES - 1) % slices;
            }
            else if (raw_scratch && pass == 17)
            {
                struct xs_desc_heap *detached = xs_device->detached_heaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV];
                const UINT32 capacity = detached->desc.NumDescriptors;
                BYTE *slot = scratch->shadow_cpu + 2 * scratch->xbox_inc;
                BYTE replacement[XS_DESC_INC_CBV_SRV_UAV];
                struct xs_desc_token old, overwritten, refreshed;

                memcpy(&old, slot, sizeof(old));
                for (i = 1; i < capacity; ++i)
                    write_srv(xs_device, xs_image, 1, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)replacement});
                EXPECT(detached->entries[old.index].gen == old.gen);
                write_srv(xs_device, xs_image, 1, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)replacement});
                memcpy(&overwritten, replacement, sizeof(overwritten));
                EXPECT(old.index == overwritten.index && old.gen != overwritten.gen);
                write_srv(xs_device, xs_image, 0, (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)slot});
                memcpy(&refreshed, slot, sizeof(refreshed));
                EXPECT(refreshed.index != old.index || refreshed.gen != old.gen);
                memcpy(saved_token, slot, sizeof(saved_token));
                METHOD(xs_device, 24, copy_fn)(xs_device, 1, srv,
                        (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)saved_token}, heap_desc.Type);
                target = 0;
            }
            else if (pass == 16)
            {
                /* The first worker left its last slice in slot two. Use that
                 * descriptor after the cache has cycled through six slices. */
                D3D12_CPU_DESCRIPTOR_HANDLE held = {xs_heap->host_cpu_start.ptr + 2 * xs_heap->host_inc};

                ID3D12Device_CopyDescriptorsSimple(device, 1, xs_heap->host_cpu_start, held, heap_desc.Type);
                target = (WRITES - 1) % slices;
            }
            else if (raw && !raw_scratch)
            {
                D3D12_CPU_DESCRIPTOR_HANDLE origin = {srv.ptr + 3 * xs_heap->xbox_inc};

                /* Inline guest copies must keep the original slice after an
                 * API write replaces the source, including raw placed views. */
                write_srv(xs_device, xs_image, target, origin);
                memcpy(saved_token, (const void *)origin.ptr, sizeof(saved_token));
                write_srv(xs_device, xs_image, (target + 1) % ARRAYSIZE(pattern), origin);
                METHOD(xs_device, 24, copy_fn)(xs_device, 1, srv,
                        (D3D12_CPU_DESCRIPTOR_HANDLE){(SIZE_T)saved_token}, heap_desc.Type);
            }
            else write_srv(xs_device, xs_image, target, srv);
            ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list);
            CHECK(ID3D12CommandQueue_Signal(queue, fence, ++fence_value));
        }
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, fence_value, event));
        EXPECT(WaitForSingleObject(event, 15000) == WAIT_OBJECT_0);
        if (alias) printf("alias pass=%u result=%#x expected=%#x\n", pass, values[0], pattern[target]);
        EXPECT(values[0] == pattern[target]);
        if (xs_list) IUnknown_Release((IUnknown *)xs_list);
        else ID3D12GraphicsCommandList_Release(list);
        CHECK(ID3D12CommandAllocator_Reset(allocator));
    }

    ID3D12Resource_Unmap(readback, 0, NULL);
    IUnknown_Release((IUnknown *)xs_heap);
    if (scratch) IUnknown_Release((IUnknown *)scratch);
    if (watched_heap) IUnknown_Release((IUnknown *)watched_heap);
    if (copy_cap)
        for (i = 0; i < ARRAYSIZE(sampler_heaps); ++i) IUnknown_Release((IUnknown *)sampler_heaps[i]);
    ID3D12Resource_Release(readback);
    if (!alias) ID3D12Resource_Release(upload);
    if (xs_image) IUnknown_Release((IUnknown *)xs_image);
    ID3D12Resource_Release(gpu);
    ID3D12PipelineState_Release(pipeline);
    ID3D12RootSignature_Release(root);
    ID3D12Fence_Release(fence);
    if (submit_xs)
    {
        IUnknown_Release((IUnknown *)xs_allocator);
        IUnknown_Release((IUnknown *)xs_queue);
    }
    else
    {
        ID3D12CommandAllocator_Release(allocator);
        ID3D12CommandQueue_Release(queue);
    }
    IUnknown_Release((IUnknown *)xs_device);
    if (guest_storage) VirtualFree(guest_storage, 0, MEM_RELEASE);
    CloseHandle(event);
    if (alias) puts("Placed raw and structured buffer views matched six readbacks across overlapping texture release.");
    else if (write) puts("Texture SRVs created after Close matched all 17 fenced shader readbacks.");
    else if (copy) puts("Texture SRVs copied after Close matched all 17 fenced shader readbacks after source replacement.");
    else if (retained) puts("Reused an unbound buffer view and matched fenced readbacks after cache eviction and resource replacement.");
    else if (buffer) puts("Buffer descriptors kept through size and offset eviction matched fenced readbacks after resource replacement.");
    else if (raw_scratch) puts("All 18 fenced readbacks matched through scratch overwrite and detached ring reuse.");
    else puts("Six texture slices overwritten after Close and a descriptor kept through cache eviction matched all 17 fenced readbacks.");
    return 0;
}

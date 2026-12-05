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
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *srv_fn)(void *, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *raw_srv_fn)(void *, const D3D12_RESOURCE_DESC *,
        const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);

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

enum { WORKERS = 4, WRITES = 8192 };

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

int main(int argc, char **argv)
{
    static const char texture_source[] = "Texture2DArray<uint> image : register(t0); RWBuffer<uint> output : register(u0); "
            "[numthreads(1,1,1)] void main() { output[0] = image.Load(int4(0,0,0,0)); }";
    static const char buffer_source[] = "ByteAddressBuffer stage : register(t0); RWBuffer<uint> output : register(u0); "
            "[numthreads(1,1,1)] void main() { output[0] = stage.Load(12); }";
    const bool buffer = argc > 3 && !strcmp(argv[3], "--buffer");
    const char *source = buffer ? buffer_source : texture_source;
    const UINT32 pattern[] = {0x1234cafe, 0x8765beef, 0x13572468, 0xfedcba98, 0x65431111, 0xabbb342d};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 + WORKERS,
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
    const D3D12_RESOURCE_DESC upload_desc = buffer_desc(buffer ? BUFFER_CACHE_SPAN + 16 : ARRAYSIZE(pattern) * 512, 0);
    D3D12_ROOT_PARAMETER param = {0};
    D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc = {0};
    D3D12_UNORDERED_ACCESS_VIEW_DESC view_desc = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE srv, uav;
    D3D12_GPU_DESCRIPTOR_HANDLE table;
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12DescriptorHeap *heap;
    struct xs_device *xs_device;
    struct xs_resource *xs_image = NULL;
    struct xs_desc_heap *xs_heap;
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
    bool raw = argc > 3 && !strcmp(argv[3], "--raw");
    void *guest_storage = NULL;
    UINT32 *values;

    EXPECT(dll && event && count && count <= WORKERS);
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(dll, IID_ID3D12Device), (void **)&xs_device));
    device = xs_device->host_dev0;
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(METHOD(xs_device, 14, heap_fn)(xs_device, &heap_desc,
            GUID_EXPORT(dll, IID_ID3D12DescriptorHeap), (void **)&xs_heap));
    heap = xs_heap->host_heap;
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));

    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable.NumDescriptorRanges = ARRAYSIZE(ranges);
    param.DescriptorTable.pDescriptorRanges = ranges;
    root_desc.NumParameters = 1;
    root_desc.pParameters = &param;
    CHECK(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_blob, NULL));
    CHECK(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(root_blob),
            ID3D10Blob_GetBufferSize(root_blob), &IID_ID3D12RootSignature, (void **)&root));
    CHECK(D3DCompile(source, strlen(source), NULL, NULL, NULL, "main", "cs_5_0", 0, 0, &shader, NULL));
    pipeline_desc.pRootSignature = root;
    pipeline_desc.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(shader);
    pipeline_desc.CS.BytecodeLength = ID3D10Blob_GetBufferSize(shader);
    CHECK(ID3D12Device_CreateComputePipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&pipeline));
    ID3D10Blob_Release(shader);
    ID3D10Blob_Release(root_blob);

    srv.ptr = (UINT_PTR)xs_heap->shadow_cpu;
    if (buffer)
    {
        CHECK(ID3D12Device_CreateCommittedResource(device, &upload_heap, 0, &upload_desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                NULL, &IID_ID3D12Resource, (void **)&upload));
        CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&values));
        values[3] = pattern[0];
        values[BUFFER_CACHE_SPAN / sizeof(*values) + 3] = pattern[1];
        ID3D12Resource_Unmap(upload, 0, NULL);
        if (prepare_buffer_views(device, xs_heap, upload, expect_cache)) return 2;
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
        if (benchmark_srvs(xs_device, xs_image, xs_heap, expect_cache && slices == 4, count, slices)) return 2;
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
    view_desc.Format = DXGI_FORMAT_R32_UINT;
    view_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    view_desc.Buffer.NumElements = 1;
    ID3D12Device_CreateUnorderedAccessView(device, gpu, NULL, &view_desc, uav);
    if (!buffer) write_srv(xs_device, xs_image, 0, (D3D12_CPU_DESCRIPTOR_HANDLE){0});

    for (pass = 0; pass <= (buffer ? 1 : 16); ++pass)
    {
        unsigned int target = pass % ARRAYSIZE(pattern);
        if (!buffer) write_srv(xs_device, xs_image, (target + 1) % ARRAYSIZE(pattern), srv);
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
        CHECK(ID3D12GraphicsCommandList_Close(list));
        if (buffer)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE held = {xs_heap->host_cpu_start.ptr + (2 + 2 * pass) * xs_heap->host_inc};

            ID3D12Device_CopyDescriptorsSimple(device, 1, xs_heap->host_cpu_start, held, heap_desc.Type);
        }
        else if (pass == 16)
        {
            /* The first worker left its last slice in slot two. Use that
             * descriptor after the cache has cycled through six slices. */
            D3D12_CPU_DESCRIPTOR_HANDLE held = {xs_heap->host_cpu_start.ptr + 2 * xs_heap->host_inc};

            ID3D12Device_CopyDescriptorsSimple(device, 1, xs_heap->host_cpu_start, held, heap_desc.Type);
            target = (WRITES - 1) % slices;
        }
        else write_srv(xs_device, xs_image, target, srv);
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list);
        CHECK(ID3D12CommandQueue_Signal(queue, fence, pass + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, event));
        EXPECT(WaitForSingleObject(event, 15000) == WAIT_OBJECT_0);
        EXPECT(values[0] == pattern[target]);
        ID3D12GraphicsCommandList_Release(list);
        CHECK(ID3D12CommandAllocator_Reset(allocator));
    }

    ID3D12Resource_Unmap(readback, 0, NULL);
    IUnknown_Release((IUnknown *)xs_heap);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(upload);
    if (xs_image) IUnknown_Release((IUnknown *)xs_image);
    ID3D12Resource_Release(gpu);
    ID3D12PipelineState_Release(pipeline);
    ID3D12RootSignature_Release(root);
    ID3D12Fence_Release(fence);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12CommandQueue_Release(queue);
    IUnknown_Release((IUnknown *)xs_device);
    if (guest_storage) VirtualFree(guest_storage, 0, MEM_RELEASE);
    CloseHandle(event);
    if (buffer) puts("Buffer descriptors kept through size and offset eviction matched both fenced readbacks.");
    else puts("Six texture slices overwritten after Close and a descriptor kept through cache eviction matched all 17 fenced readbacks.");
    return 0;
}

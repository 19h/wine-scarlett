/* Exercise a crossing XS buffer SRV with a shader, including descriptor copies and late CPU writes. */
#include "d3d12_xs_private.h"
#include "d3dcompiler.h"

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
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *srv_fn)(void *, void *, const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *copy_fn)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, UINT);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef HRESULT (CDECL *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
        ID3DBlob **, ID3DBlob **);

static int submit(struct xs_cmd_queue *queue, struct xs_cmd_list *list, ID3D12Fence *fence, HANDLE done, UINT64 value)
{
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, value));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, value, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
    return 0;
}

enum { PAGE = 65536, PLACED = 12288, OFFSET = 10480, VIEW = 1936, WORDS = 5, SLOTS = 5, PASSES = 3 };
enum { STATIC_START = PAGE - 4096, STATIC_NEXT = STATIC_START + 16, STATIC_PASSES = 2 };

static const char code[] =
        "ByteAddressBuffer src : register(t0);\n"
        "RWByteAddressBuffer dst : register(u0);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    dst.Store(0, src.Load(0));\n"
        "    dst.Store(4, src.Load(1800));\n"
        "    dst.Store(8, src.Load(1804));\n"
        "    dst.Store(12, src.Load(1808));\n"
        "    dst.Store(16, src.Load(1932));\n"
        "}\n";

static const char typed_code[] =
        "Buffer<uint> src : register(t0);\n"
        "RWByteAddressBuffer dst : register(u0);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    dst.Store(0, src[0]);\n"
        "    dst.Store(4, src[900]);\n"
        "    dst.Store(8, src[902]);\n"
        "    dst.Store(12, src[904]);\n"
        "    dst.Store(16, src[966]);\n"
        "}\n";

int main(int argc, char **argv)
{
    bool typed = argc == 2 && !strcmp(argv[1], "--typed");
    UINT32 total_passes = PASSES + STATIC_PASSES + typed;
    HMODULE dll = LoadLibraryA("d3d12_xs.dll"), compiler = LoadLibraryA("d3dcompiler_47.dll");
    HANDLE finished = CreateEventW(NULL, FALSE, FALSE, NULL);
    const D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    const D3D12_ROOT_PARAMETER params[] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &range}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV, .Descriptor = {0, 0}},
    };
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {ARRAYSIZE(params), params};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SLOTS,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC static_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, XS_DESC_HEAP_HOST_MAX + 1,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC cpu_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
    const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES gpu = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = PLACED,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC srv = {.Format = DXGI_FORMAT_R32_TYPELESS,
            .ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Buffer = {.FirstElement = OFFSET / 4, .NumElements = VIEW / 4, .Flags = D3D12_BUFFER_SRV_FLAG_RAW}};
    D3D12XBOX_SHADER_RESOURCE_VIEW_DESC static_srv = {.Format = DXGI_FORMAT_UNKNOWN,
            .ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Buffer = {.FirstElement = STATIC_START / 4, .NumElements = VIEW / 4, .StructureByteStride = 4}};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc = {0};
    ID3D12Resource *upload, *readback, *result;
    ID3D12RootSignature *root;
    ID3D12PipelineState *pso, *typed_pso = NULL;
    ID3D12Fence *fence;
    struct xs_device *device;
    struct xs_cmd_queue *queue;
    struct xs_cmd_list *list;
    struct xs_desc_heap *heap, *static_heap, *cpu_heap = NULL;
    struct xs_resource *placed, *view, *static_view, *ordinary, *late = NULL;
    void *allocator;
    D3D12_CPU_DESCRIPTOR_HANDLE slots[SLOTS], static_slots[4];
    ID3DBlob *blob, *shader;
    UINT32 *data;
    ULONG_PTR count = 3, frames[3];
    BYTE *guest, *writer, *static_alias;
    unsigned int pass, slot;
    serialize_fn serialize;
    pD3DCompile compile;

    EXPECT((argc == 1 || typed) && dll && compiler && finished);
    EXPECT((compile = (pD3DCompile)GetProcAddress(compiler, "D3DCompile")));
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&device));
    EXPECT(device->sparse);
    CHECK(METHOD(device, 8, queue_fn)(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(METHOD(device, 9, allocator_fn)(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), &allocator));
    CHECK(METHOD(device, 14, heap_fn)(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&heap));
    CHECK(METHOD(device, 14, heap_fn)(device, &static_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&static_heap));
    if (typed)
        CHECK(METHOD(device, 14, heap_fn)(device, &cpu_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&cpu_heap));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    EXPECT((serialize = (serialize_fn)GetProcAddress(GetModuleHandleA("wined3d.dll"), "vkd3d_serialize_root_signature")));
    CHECK(serialize(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
    CHECK(ID3D12Device2_CreateRootSignature(device->host_dev, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), GUID_EXPORT(IID_ID3D12RootSignature), (void **)&root));
    ID3D10Blob_Release(blob);
    CHECK(compile(code, sizeof(code) - 1, NULL, NULL, NULL, "main", "cs_5_0", 0, 0, &shader, NULL));
    pso_desc.pRootSignature = root;
    pso_desc.CS = (D3D12_SHADER_BYTECODE){ID3D10Blob_GetBufferPointer(shader), ID3D10Blob_GetBufferSize(shader)};
    CHECK(ID3D12Device2_CreateComputePipelineState(device->host_dev, &pso_desc,
            GUID_EXPORT(IID_ID3D12PipelineState), (void **)&pso));
    ID3D10Blob_Release(shader);
    if (typed)
    {
        CHECK(compile(typed_code, sizeof(typed_code) - 1, NULL, NULL, NULL, "main", "cs_5_0", 0, 0, &shader, NULL));
        pso_desc.CS = (D3D12_SHADER_BYTECODE){ID3D10Blob_GetBufferPointer(shader), ID3D10Blob_GetBufferSize(shader)};
        CHECK(ID3D12Device2_CreateComputePipelineState(device->host_dev, &pso_desc,
                GUID_EXPORT(IID_ID3D12PipelineState), (void **)&typed_pso));
        ID3D10Blob_Release(shader);
    }

    EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 3);
    EXPECT((guest = VirtualAlloc(NULL, 2 * PAGE, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    EXPECT((writer = VirtualAlloc(NULL, PAGE, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    EXPECT((static_alias = VirtualAlloc(NULL, PAGE, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    EXPECT(MapUserPhysicalPages(guest, 2, frames) && MapUserPhysicalPages(writer, 1, frames));
    EXPECT(MapUserPhysicalPages(static_alias, 1, frames));
    memset(guest, 0x11, PAGE);
    memset(guest + PAGE, 0x22, PAGE);
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(guest + PAGE - PLACED), &desc,
            D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&placed));
    EXPECT(placed->sparse);
    srv.ResourceLocation = placed->xbox_va;
    for (slot = 0; slot < SLOTS; ++slot) slots[slot].ptr = (UINT_PTR)(heap->shadow_cpu + slot * heap->xbox_inc);
    for (slot = 0; slot < ARRAYSIZE(static_slots); ++slot)
        static_slots[slot].ptr = (UINT_PTR)(static_heap->shadow_cpu + slot * static_heap->xbox_inc);
    METHOD(device, 46, srv_fn)(device, NULL, &srv, slots[0]);
    METHOD(device, 24, copy_fn)(device, 1, slots[1], slots[0], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    static_srv.ResourceLocation = (UINT_PTR)static_alias;
    if (typed)
    {
        static_srv.Format = DXGI_FORMAT_R16_UINT;
        static_srv.Buffer.FirstElement = STATIC_START / 2;
        static_srv.Buffer.NumElements = VIEW / 2;
        static_srv.Buffer.StructureByteStride = 0;
    }
    METHOD(device, 46, srv_fn)(device, NULL, &static_srv, static_slots[0]);
    static_srv.Buffer.FirstElement = STATIC_NEXT / (typed ? 2 : 4);
    METHOD(device, 46, srv_fn)(device, NULL, &static_srv, static_slots[1]);
    if (typed)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE cpu_slot = {(UINT_PTR)cpu_heap->shadow_cpu};

        METHOD(device, 46, srv_fn)(device, NULL, &static_srv, cpu_slot);
        memcpy((void *)static_slots[2].ptr, cpu_heap->shadow_cpu, static_heap->xbox_inc);
        /* Recycle the CPU slot before its copied snapshot is published. */
        ++static_srv.Buffer.FirstElement;
        METHOD(device, 46, srv_fn)(device, NULL, &static_srv, cpu_slot);
        METHOD(device, 46, srv_fn)(device, NULL, &static_srv, static_slots[3]);
    }
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(list, 9, close_fn)(list));
    if (submit(queue, list, fence, finished, 1)) return 2;
    IUnknown_Release((IUnknown *)list);
    view = heap->entries[0].res;
    EXPECT(view && view->sparse && !view->mapped_upload_ptr);
    EXPECT(view == heap->entries[1].res);
    EXPECT(heap->entries[0].staged_host_sz == VIEW && heap->entries[1].staged_host_sz == VIEW);
    EXPECT(heap->entries[0].staged_host_va == view->host_va + placed->xbox_va + OFFSET - view->xbox_va);
    static_view = static_heap->entries[0].res;
    EXPECT(static_view && static_view->sparse && !static_view->mapped_upload_ptr && static_view == static_heap->entries[1].res);
    EXPECT(static_heap->entries[0].staged_host_va == static_view->host_va + STATIC_START);
    EXPECT(static_heap->entries[1].staged_host_va == static_view->host_va + STATIC_NEXT);
    if (typed)
    {
        EXPECT(static_heap->entries[2].res == static_view && static_heap->entries[2].staged_host_va == static_view->host_va + STATIC_NEXT);
        EXPECT(static_heap->entries[2].typed_view.format == DXGI_FORMAT_R16_UINT
                && static_heap->entries[2].typed_view.first_element == STATIC_NEXT / 2 && static_heap->typed_twin_slot[2]);
        EXPECT(static_heap->entries[3].res && !static_heap->entries[3].res->sparse
                && static_heap->entries[3].res->mapped_upload_ptr);
    }

    desc.Width = 4;
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &up, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&upload));
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&data));
    *data = 0xdeadbeef;
    ID3D12Resource_Unmap(upload, 0, NULL);
    desc.Width = WORDS * sizeof(UINT32);
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &gpu, 0, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&result));
    desc.Flags = 0;
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data));

    for (pass = 0; pass < total_passes; ++pass)
    {
        ID3D12GraphicsCommandList6 *host;
        struct xs_resource *dst = placed;
        struct xs_desc_heap *bound_heap = pass >= PASSES ? static_heap : heap;
        UINT32 bound_slot = pass >= PASSES ? 2 : pass;
        UINT64 dst_offset = PLACED - 4;
        bool use_twin = typed && pass > PASSES;
        bool remap = pass + 1 == total_passes;

        if (use_twin) bound_slot = XS_DESC_TYPED_BASE + static_heap->typed_twin_slot[2] - 1;

        if (pass == 1)
        {
            D3D12_RESOURCE_DESC late_desc = desc;

            /* Attach a view after the initial binding set has been cached. */
            late_desc.Width = 512;
            CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(guest + PAGE), &late_desc,
                    D3D12_RESOURCE_STATE_COMMON, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&late));
            EXPECT(late->sparse);
            dst = late;
            dst_offset = 0;
        }
        else if (pass == 2)
            IUnknown_Release((IUnknown *)late);
        CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
        host = list->host_cl;
        if (pass < 2)
        {
            ID3D12GraphicsCommandList6_CopyBufferRegion(host, dst->host_res, dst_offset, upload, 0, 4);
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            barrier.Aliasing = (D3D12_RESOURCE_ALIASING_BARRIER){dst->host_res, view->host_res};
            ID3D12GraphicsCommandList6_ResourceBarrier(host, 1, &barrier);
        }
        if (!pass)
        {
            ID3D12GraphicsCommandList6_CopyBufferRegion(host, placed->host_res, STATIC_NEXT - (PAGE - PLACED),
                    upload, 0, 4);
            barrier.Aliasing = (D3D12_RESOURCE_ALIASING_BARRIER){placed->host_res, static_view->host_res};
            ID3D12GraphicsCommandList6_ResourceBarrier(host, 1, &barrier);
        }
        ID3D12GraphicsCommandList6_SetPipelineState(host, use_twin ? typed_pso : pso);
        ID3D12GraphicsCommandList6_SetComputeRootSignature(host, root);
        ID3D12GraphicsCommandList6_SetDescriptorHeaps(host, 1, &bound_heap->host_heap);
        ID3D12GraphicsCommandList6_SetComputeRootDescriptorTable(host, 0,
                (D3D12_GPU_DESCRIPTOR_HANDLE){bound_heap->host_gpu_start.ptr + bound_slot * bound_heap->host_inc});
        ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(host, 1, ID3D12Resource_GetGPUVirtualAddress(result));
        ID3D12GraphicsCommandList6_Dispatch(host, 1, 1, 1);
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = (D3D12_RESOURCE_TRANSITION_BARRIER){result, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COPY_SOURCE};
        ID3D12GraphicsCommandList6_ResourceBarrier(host, 1, &barrier);
        ID3D12GraphicsCommandList6_CopyBufferRegion(host, readback, 0, result, 0, desc.Width);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ID3D12GraphicsCommandList6_ResourceBarrier(host, 1, &barrier);
        CHECK(METHOD(list, 9, close_fn)(list));
        if (pass == 1) writer[PAGE - 8] = 0x8e;
        if (pass == 2)
        {
            D3D12XBOX_SHADER_RESOURCE_VIEW_DESC structured = srv;

            EXPECT(MapUserPhysicalPages(guest + PAGE, 1, frames + 2));
            memset(guest + PAGE, 0x33, PAGE);
            structured.Format = DXGI_FORMAT_UNKNOWN;
            structured.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
            structured.Buffer.StructureByteStride = 4;
            METHOD(device, 46, srv_fn)(device, NULL, &structured, slots[4]);
            METHOD(device, 24, copy_fn)(device, 1, slots[2], slots[4], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            METHOD(device, 46, srv_fn)(device, NULL, &srv, slots[4]);
        }
        if (pass == PASSES)
        {
            writer[STATIC_NEXT + 1800] = 0x5c;
            if (!typed)
                METHOD(device, 24, copy_fn)(device, 1, static_slots[2], static_slots[1], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        else if (remap)
            EXPECT(MapUserPhysicalPages(static_alias, 1, frames + 2));
        if (submit(queue, list, fence, finished, pass + 2)) return 2;
        printf("submit %u: %08x %08x %08x %08x %08x\n", pass, data[0], data[1], data[2], data[3], data[4]);
        if (pass >= PASSES)
        {
            EXPECT(static_heap->entries[2].res == static_view);
            if (!remap)
            {
                EXPECT(data[0] == (use_twin ? 0xbeef : 0xdeadbeef) && data[1] == (use_twin ? 0x115c : 0x1111115c));
                EXPECT(data[2] == (use_twin ? 0x1111 : 0x11111111) && data[3] == data[2] && data[4] == data[2]);
            }
            else
            {
                for (slot = 0; slot < WORDS; ++slot) EXPECT(data[slot] == (use_twin ? 0x3333 : 0x33333333));
            }
            IUnknown_Release((IUnknown *)list);
            continue;
        }
        EXPECT(data[0] == 0x11111111 && data[1] == (pass ? 0x1111118e : 0x11111111) && data[2] == 0xdeadbeef);
        EXPECT(data[4] == (pass == 2 ? 0x33333333 : 0x22222222));
        EXPECT(data[3] == (pass == 1 ? 0xdeadbeef : data[4]));
        if (pass == 2) EXPECT(view == heap->entries[2].res && heap->entries[2].srv_stride == 4);
        EXPECT(*(UINT32 *)(writer + PAGE - 4) == 0x11111111);
        IUnknown_Release((IUnknown *)list);
    }

    /* A legacy placed buffer overlaps only the tail, so looking up the
     * first byte alone cannot establish that the sparse bank owns the view. */
    desc.Width = 512;
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)(guest + PAGE), &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&ordinary));
    EXPECT(!ordinary->sparse && ordinary->host_res);
    METHOD(device, 46, srv_fn)(device, NULL, &srv, slots[3]);
    METHOD(device, 24, copy_fn)(device, 1, slots[2], slots[3], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(METHOD(list, 9, close_fn)(list));
    if (submit(queue, list, fence, finished, total_passes + 2)) return 2;
    EXPECT(!heap->entries[2].res && heap->entries[2].staged_host_sz == VIEW);
    EXPECT(!heap->entries[3].res && heap->entries[3].staged_host_sz == VIEW);
    IUnknown_Release((IUnknown *)list);

    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(result);
    ID3D12Resource_Release(upload);
    ID3D12PipelineState_Release(pso);
    if (typed_pso) ID3D12PipelineState_Release(typed_pso);
    ID3D12RootSignature_Release(root);
    IUnknown_Release((IUnknown *)ordinary);
    IUnknown_Release((IUnknown *)placed);
    IUnknown_Release((IUnknown *)fence);
    IUnknown_Release((IUnknown *)heap);
    IUnknown_Release((IUnknown *)static_heap);
    if (cpu_heap) IUnknown_Release((IUnknown *)cpu_heap);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    EXPECT(MapUserPhysicalPages(guest, 2, NULL) && MapUserPhysicalPages(writer, 1, NULL));
    EXPECT(MapUserPhysicalPages(static_alias, 1, NULL));
    EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, frames) && count == 3);
    VirtualFree(guest, 0, MEM_RELEASE);
    VirtualFree(writer, 0, MEM_RELEASE);
    VirtualFree(static_alias, 0, MEM_RELEASE);
    CloseHandle(finished);
    return 0;
}

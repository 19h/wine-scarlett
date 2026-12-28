/* Exercise the XS vtables for the AS operations and submit. The query
 * itself is a raw SPIR-V compute PSO on that same host list and device. */
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include "d3d12_xs_private.h"
#include <stdio.h>
#include "rt.h"

#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { \
    fprintf(stderr, "line %d: %s failed %#lx\n", __LINE__, #call, hr_); exit(1); } } while (0)
#define VA(r) ID3D12Resource_GetGPUVirtualAddress(r)
#define AS_STATE D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE
#define UAV_STATE D3D12_RESOURCE_STATE_UNORDERED_ACCESS

static HMODULE dll;
static struct xs_device *xs;
static struct xs_cmd_list *cl;
#define METHOD(o, n, t) ((t)(*(void ***)(o))[n])
#define IID_XS(name) ((const GUID *)GetProcAddress(dll, "IID_ID3D12" #name))
typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *alloc_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *size_fn)(void *, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *);
typedef void (WINAPI *build_fn)(void *, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *,
        UINT, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *);
typedef void (WINAPI *copy_fn)(void *, UINT64, UINT64, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
static ID3D12Device5 *device;
static ID3D12GraphicsCommandList4 *list;
static ID3D12Resource *buffers[16];
static unsigned int used;
#define TEST_INSTANCES 32

static ID3D12Resource *make_buffer(UINT64 size, D3D12_RESOURCE_STATES state, const void *src, bool host)
{
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1,0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *r;
    void *p;

    if (src) heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    else if (state == D3D12_RESOURCE_STATE_COPY_DEST) heap.Type = D3D12_HEAP_TYPE_READBACK;
    else desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (host)
        CHECK(ID3D12Device5_CreateCommittedResource(device, &heap, 0, &desc, state, NULL,
                &IID_ID3D12Resource, (void **)&r));
    else
        CHECK(METHOD(xs, 27, committed_fn)(xs, &heap, 0, &desc, state, NULL, IID_XS(Resource), (void **)&r));
    buffers[used++] = r;
    if (src)
    {
        CHECK(ID3D12Resource_Map(r, 0, NULL, &p));
        memcpy(p, src, size);
        ID3D12Resource_Unmap(r, 0, NULL);
    }
    return r;
}

static ID3D12Resource *buffer(UINT64 size, D3D12_RESOURCE_STATES state, const void *src)
{
    return make_buffer(size, state, src, false);
}

static UINT64 build(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in, UINT64 updated_instances)
{
    HRESULT (CDECL *record)(ID3D12GraphicsCommandList6 *,
            const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *, UINT64);
    HRESULT (CDECL *copy)(ID3D12GraphicsCommandList6 *, UINT64, UINT64);
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes = {0};
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc = {0};
    ID3D12Resource *as, *scratch, *clone;
    UINT64 capacity, scratch_size;

    in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
    METHOD(xs, 102, size_fn)(xs, &in, &sizes);
    printf("AS type %u size %llu scratch %llu\n", in.Type, sizes.ResultDataMaxSizeInBytes, sizes.ScratchDataSizeInBytes);
    if (!xs_hw_rt_requested())
    {
        if (sizes.ResultDataMaxSizeInBytes != 65536) exit(2);
        ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(device, &in, &sizes);
        if (sizes.ResultDataMaxSizeInBytes) exit(2);
        puts("disabled path PASS");
        exit(0);
    }
    if (!sizes.ResultDataMaxSizeInBytes) exit(2);
    record = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_build_as_sized");
    copy = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_clone_as");
    if (!record || !copy) exit(6);
    capacity = sizes.ResultDataMaxSizeInBytes;
    scratch_size = max(sizes.ScratchDataSizeInBytes, sizes.UpdateScratchDataSizeInBytes);
    if (updated_instances)
    {
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO large = {0};
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS group = in;

        group.NumDescs = TEST_INSTANCES;
        METHOD(xs, 102, size_fn)(xs, &group, &large);
        if (!large.ResultDataMaxSizeInBytes) exit(2);
        capacity = max(capacity, large.ResultDataMaxSizeInBytes);
        scratch_size = max(scratch_size, large.ScratchDataSizeInBytes);
    }
    as = buffer(capacity, AS_STATE, NULL);
    scratch = buffer(scratch_size + 255, UAV_STATE, NULL);
    desc.Inputs = in;
    desc.DestAccelerationStructureData = VA(as);
    desc.ScratchAccelerationStructureData = (VA(scratch) + 255) & ~255ull;
    if (updated_instances)
    {
        /* Grow and shrink the instance count on one reserved view. Multiple
         * views at the same address would make an update or clone ambiguous. */
        if (SUCCEEDED(record(cl->host_cl, &desc, capacity + 1))
                || SUCCEEDED(record(cl->host_cl, &desc, sizes.ResultDataMaxSizeInBytes - 1))) exit(6);
        CHECK(record(cl->host_cl, &desc, capacity));
        desc.Inputs.NumDescs = TEST_INSTANCES;
        METHOD(cl, 119, build_fn)(cl, &desc, 0, NULL);
        desc.Inputs = in;
        METHOD(cl, 119, build_fn)(cl, &desc, 0, NULL);
        desc.Inputs.InstanceDescs = updated_instances;
        desc.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        desc.SourceAccelerationStructureData = VA(as);
        METHOD(cl, 119, build_fn)(cl, &desc, 0, NULL);
        clone = buffer(capacity, AS_STATE, NULL);
        CHECK(copy(cl->host_cl, VA(clone), VA(as)));
        return VA(clone);
    }
    METHOD(cl, 119, build_fn)(cl, &desc, 0, NULL);
    clone = buffer(sizes.ResultDataMaxSizeInBytes, AS_STATE, NULL);
    METHOD(cl, 121, copy_fn)(cl, VA(clone), VA(as),
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
    {
        HRESULT (CDECL *refit)(ID3D12GraphicsCommandList6 *, UINT,
                const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC updates[2];
        D3D12_RAYTRACING_GEOMETRY_DESC geo = *in.pGeometryDescs;
        const float moved[] = {0,0,0, 1,0,0, 0,1,0};
        ID3D12Resource *v = buffer(sizeof(moved), D3D12_RESOURCE_STATE_GENERIC_READ, moved);
        ID3D12Resource *temp = buffer(sizes.UpdateScratchDataSizeInBytes + 255, UAV_STATE, NULL);

        /* Rejected private recordings must leave this list usable. An
         * invalid destination or overlapping clone must not execute. */
        updates[0] = desc;
        updates[0].DestAccelerationStructureData++;
        if (SUCCEEDED(record(cl->host_cl, &updates[0], 0))
                || SUCCEEDED(copy(cl->host_cl, VA(as), VA(as)))
                || SUCCEEDED(copy(cl->host_cl, VA(clone), 0))) exit(6);
        CHECK(record(cl->host_cl, &desc, 0));
        CHECK(copy(cl->host_cl, VA(clone), VA(as)));
        geo.Triangles.VertexBuffer.StartAddress = VA(v);
        desc.Inputs.pGeometryDescs = &geo;
        desc.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        desc.SourceAccelerationStructureData = VA(as);
        updates[0] = updates[1] = desc;
        updates[1].SourceAccelerationStructureData = updates[1].DestAccelerationStructureData = VA(clone);
        updates[1].ScratchAccelerationStructureData = (VA(temp) + 255) & ~255ull;
        refit = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_refit_batch");
        if (!refit || SUCCEEDED(refit(cl->host_cl, 0, updates))) exit(5);
        CHECK(refit(cl->host_cl, 2, updates));
    }
    return VA(clone);
}

int main(void)
{
    float vertices[] = {0,0,2, 1,0,2, 0,1,2};
    UINT16 indices[] = {0,1,2};
    D3D12_RAYTRACING_GEOMETRY_DESC geo = {0};
    D3D12_RAYTRACING_INSTANCE_DESC inst = {0}, group[TEST_INSTANCES] = {0};
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in = {0};
    D3D12_COMMAND_QUEUE_DESC qd = {0};
    D3D12_ROOT_PARAMETER params[2] = {0};
    D3D12_ROOT_SIGNATURE_DESC rd = {2, params};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {0};
    D3D12_RESOURCE_BARRIER barrier = {0};
    ID3D12Resource *v, *idx, *instances, *out, *readback;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *alloc;
    ID3D12Fence *fence;
    ID3D12PipelineState *pipeline;
    ID3DBlob *blob;
    UINT64 tlas;
    UINT *words;
    unsigned int i;
    int failed;
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);

    if (!(dll = LoadLibraryA("d3d12_xs.dll"))) return 4;
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(NULL, NULL, IID_XS(Device), (void **)&xs));
    CHECK(METHOD(xs, 8, queue_fn)(xs, &qd, IID_XS(CommandQueue), (void **)&queue));
    CHECK(METHOD(xs, 9, alloc_fn)(xs, 0, IID_XS(CommandAllocator), (void **)&alloc));
    CHECK(METHOD(xs, 12, list_fn)(xs, 0, 0, alloc, NULL, IID_XS(GraphicsCommandList), (void **)&cl));
    CHECK(ID3D12Device2_QueryInterface(xs->host_dev, &IID_ID3D12Device5, (void **)&device));
    list = (ID3D12GraphicsCommandList4 *)cl->host_cl;
    v = buffer(sizeof(vertices), D3D12_RESOURCE_STATE_GENERIC_READ, vertices);
    idx = buffer(sizeof(indices), D3D12_RESOURCE_STATE_GENERIC_READ, indices);
    geo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    geo.Triangles.VertexCount = geo.Triangles.IndexCount = 3;
    geo.Triangles.VertexBuffer.StartAddress = VA(v);
    geo.Triangles.VertexBuffer.StrideInBytes = 12;
    geo.Triangles.IndexFormat = DXGI_FORMAT_R16_UINT;
    geo.Triangles.IndexBuffer = VA(idx);
    in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    in.NumDescs = 1;
    in.pGeometryDescs = &geo;
    inst.AccelerationStructure = build(in, 0);
    inst.Transform[0][0] = inst.Transform[1][1] = inst.Transform[2][2] = 1;
    inst.Transform[2][3] = 8;
    inst.InstanceMask = 1;
    inst.InstanceID = 37;
    group[0] = inst;
    instances = buffer(sizeof(group), D3D12_RESOURCE_STATE_GENERIC_READ, group);
    in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    in.InstanceDescs = VA(instances);
    inst.Transform[2][3] = 3;
    instances = buffer(sizeof(inst), D3D12_RESOURCE_STATE_GENERIC_READ, &inst);
    tlas = build(in, VA(instances));
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 2;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    CHECK(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
    CHECK(ID3D12Device5_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&pd.pRootSignature));
    pd.CS.pShaderBytecode = rt_spv;
    pd.CS.BytecodeLength = rt_spv_len;
    CHECK(ID3D12Device5_CreateComputePipelineState(device, &pd, &IID_ID3D12PipelineState, (void **)&pipeline));
    out = make_buffer(36, UAV_STATE, NULL, true);
    readback = make_buffer(36, D3D12_RESOURCE_STATE_COPY_DEST, NULL, true);
    ID3D12GraphicsCommandList4_SetComputeRootSignature(list, pd.pRootSignature);
    ID3D12GraphicsCommandList4_SetPipelineState(list, pipeline);
    ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(list, 0, 2, &tlas, 0);
    ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(list, 1, VA(out));
    ID3D12GraphicsCommandList4_Dispatch(list, 1, 1, 1);
    barrier.Transition.pResource = out;
    barrier.Transition.StateBefore = UAV_STATE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList4_ResourceBarrier(list, 1, &barrier);
    ID3D12GraphicsCommandList4_CopyBufferRegion(list, readback, 0, out, 0, 36);
    CHECK(METHOD(cl, 9, close_fn)(cl));
    CHECK(METHOD(xs, 36, fence_fn)(xs, 0, 0, IID_XS(Fence), (void **)&fence));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&cl);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    if (WaitForSingleObject(event, 5000) != WAIT_OBJECT_0) return 3;
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&words));
    for (i = 0; i < 9; ++i) printf("%08x ", words[i]);
    failed = words[0] != 37 || words[1] != 0xdeadbeef || words[2] != 0xdeadbeef
            || words[3] != 0xdeadbeef || words[4] != 0x40400000 || words[5] != 0x3e800000
            || words[6] != 0x3f800000 || words[7] != 0x3f800000 || words[8] != 0x40400000;
    puts(failed ? "FAIL" : "PASS");
    ID3D12Resource_Unmap(readback, 0, NULL);
    IUnknown_Release((IUnknown *)cl);
    ID3D12CommandAllocator_Release(alloc);
    ID3D12PipelineState_Release(pipeline);
    ID3D12RootSignature_Release(pd.pRootSignature);
    ID3D10Blob_Release(blob);
    while (used)
    {
        --used;
        ID3D12Resource_Release(buffers[used]);
    }
    ID3D12Fence_Release(fence);
    CloseHandle(event);
    ID3D12CommandQueue_Release(queue);
    ID3D12Device5_Release(device);
    IUnknown_Release((IUnknown *)xs);
    return failed;
}

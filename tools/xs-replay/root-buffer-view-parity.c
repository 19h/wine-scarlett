/* Verify root SRV/UAV views through allocator reuse and recycled GPU VAs.
 * The first pass exceeds the allocator's view-cache capacity. The second
 * uses the same allocator and GPU VA with a different source resource.
 * Build with x86_64-w64-mingw32-gcc -O2 root-buffer-view-parity.c
 * -o root-buffer-view-parity.exe -ld3d12 -ld3dcompiler.
 * Pass the compiled root-buffer-bias.comp.spv to exercise the private
 * Scarlett storage buffer layout with independently displaced views. */

#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdio.h>

#define CHECK(call) do { HRESULT hr = (call); if (FAILED(hr)) { \
    fprintf(stderr, "%s returned %#lx\n", #call, (unsigned long)hr); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    const D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}};

    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

typedef HRESULT (CDECL *create_ssbo_fn)(ID3D12Device *, const void *, SIZE_T, REFIID, void **);

int main(int argc, char **argv)
{
    enum { STRIDE = 256, VIEWS = 192 };
    static const char code[] = "ByteAddressBuffer src : register(t0); "
            "RWByteAddressBuffer dst : register(u0); "
            "[numthreads(1,1,1)] void main() { dst.Store(0, src.Load(0)); }";
    const D3D12_HEAP_PROPERTIES gpu = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES readback = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    const D3D12_ROOT_PARAMETER parameters[] =
    {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV},
    };
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {.NumParameters = ARRAYSIZE(parameters), .pParameters = parameters};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = STRIDE * VIEWS,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc = {0};
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    ID3D12GraphicsCommandList *list;
    ID3D12CommandAllocator *allocator;
    ID3D12PipelineState *pipeline;
    ID3D12CommandQueue *queue;
    ID3D12RootSignature *root;
    ID3D12Resource *input = NULL, *output, *result;
    ID3D12Fence *fence;
    ID3D12Device *device;
    ID3DBlob *blob, *shader = NULL;
    UINT32 spirv[2048];
    BOOL ssbo = argc == 2;
    UINT64 va = 0, input_va, output_va;
    UINT32 *values;
    UINT i, pass;

    EXPECT(event);
    CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&fence));
    CHECK(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
    if (ssbo)
    {
        create_ssbo_fn create = (create_ssbo_fn)GetProcAddress(GetModuleHandleA("wined3d.dll"),
                "vkd3d_scarlett_create_biased_ssbo_root_signature");
        FILE *file;

        EXPECT(create);
        CHECK(create(device, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                &IID_ID3D12RootSignature, (void **)&root));
        EXPECT((file = fopen(argv[1], "rb")));
        pipeline_desc.CS.BytecodeLength = fread(spirv, 1, sizeof(spirv), file);
        EXPECT(feof(file) && !ferror(file) && pipeline_desc.CS.BytecodeLength > 20);
        fclose(file);
        pipeline_desc.CS.pShaderBytecode = spirv;
    }
    else
    {
        CHECK(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob),
                ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&root));
        CHECK(D3DCompile(code, sizeof(code), NULL, NULL, NULL, "main", "cs_5_0", 0, 0, &shader, NULL));
        pipeline_desc.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(shader);
        pipeline_desc.CS.BytecodeLength = ID3D10Blob_GetBufferSize(shader);
    }
    pipeline_desc.pRootSignature = root;
    CHECK(ID3D12Device_CreateComputePipelineState(device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)&pipeline));
    if (shader) ID3D10Blob_Release(shader);
    ID3D10Blob_Release(blob);

    CHECK(ID3D12Device_CreateCommittedResource(device, &readback, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&result));
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK(ID3D12Device_CreateCommittedResource(device, &gpu, 0, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            NULL, &IID_ID3D12Resource, (void **)&output));
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    output_va = ID3D12Resource_GetGPUVirtualAddress(output);

    for (pass = 0; pass < 3; ++pass)
    {
        if (pass == 2) CHECK(ID3D12CommandAllocator_Reset(allocator));
        if (pass < 2)
        {
            if (input) ID3D12Resource_Release(input);
            CHECK(ID3D12Device_CreateCommittedResource(device, &upload, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                    NULL, &IID_ID3D12Resource, (void **)&input));
            input_va = ID3D12Resource_GetGPUVirtualAddress(input);
            if (pass) EXPECT(input_va == va);
            va = input_va;
        }
        CHECK(ID3D12Resource_Map(input, 0, NULL, (void **)&values));
        memset(values, 0xcd, desc.Width);
        for (i = 0; i < VIEWS; ++i)
            values[i * STRIDE / sizeof(*values) + (ssbo ? i % 4 : 0)] = (pass + 1) * 0x10000u + i;
        ID3D12Resource_Unmap(input, 0, NULL);

        CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                allocator, pipeline, &IID_ID3D12GraphicsCommandList, (void **)&list));
        ID3D12GraphicsCommandList_SetComputeRootSignature(list, root);
        if (ssbo) ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, root);
        for (i = 0; i < VIEWS; ++i)
        {
            ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(list, 0, va + i * STRIDE);
            ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(list, 0,
                    va + i * STRIDE + (ssbo ? 4 * (i % 4) : 0));
            ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 1,
                    output_va + i * STRIDE + (ssbo ? 4 * (i / 4 % 4) : 0));
            /* Graphics binds can be interleaved with compute setup. They must
             * not change the root descriptor seen by the next dispatch. */
            if (ssbo && pass)
                ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(list, 0,
                        va + i * STRIDE + 4 * ((i + pass) % 4));
            ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
        }
        transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        ID3D12GraphicsCommandList_CopyBufferRegion(list, result, 0, output, 0, desc.Width);
        transition(list, output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        CHECK(ID3D12GraphicsCommandList_Close(list));
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list);
        CHECK(ID3D12CommandQueue_Signal(queue, fence, pass + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, pass + 1, event));
        EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
        CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&values));
        for (i = 0; i < VIEWS; ++i)
            EXPECT(values[i * STRIDE / sizeof(*values) + (ssbo ? i / 4 % 4 : 0)] == (pass + 1) * 0x10000u + i);
        ID3D12Resource_Unmap(result, 0, NULL);
        ID3D12GraphicsCommandList_Release(list);
    }

    CHECK(ID3D12CommandAllocator_Reset(allocator));
    ID3D12Resource_Release(result);
    ID3D12Resource_Release(output);
    ID3D12Resource_Release(input);
    ID3D12PipelineState_Release(pipeline);
    ID3D12RootSignature_Release(root);
    ID3D12Fence_Release(fence);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12CommandQueue_Release(queue);
    ID3D12Device_Release(device);
    CloseHandle(event);
    printf("%u root views passed through a recycled VA and allocator reset\n", 3u * VIEWS);
    return 0;
}

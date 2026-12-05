/* Exercise immutable sampler sets across root switches, replay and allocator reset. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdio.h>

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    fprintf(stderr, "%s failed with %#lx\n", #expr, (unsigned long)hr_); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

static const char code[] =
        "Texture2D<float4> image : register(t0);\n"
        "SamplerState sampler0 : register(s0);\n"
        "#ifdef MIXED\nSamplerState dynamic_sampler : register(s22);\n#endif\n"
        "RWBuffer<float> output : register(u0);\n"
        "cbuffer constants : register(b0) { uint index; };\n"
        "[numthreads(1,1,1)] void main() {\n"
        "    float value = image.SampleLevel(sampler0, float2(-1, 0.5), 0).r;\n"
        "#ifdef MIXED\n    value += image.SampleLevel(dynamic_sampler, float2(-1, 0.5), 0).r;\n#endif\n"
        "    output[index] = value;\n"
        "}\n";

static int submit(ID3D12CommandQueue *queue, ID3D12GraphicsCommandList *list,
        ID3D12Fence *fence, HANDLE done, UINT64 epoch)
{
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list);
    CHECK(ID3D12CommandQueue_Signal(queue, fence, epoch));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, epoch, done));
    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
    return 0;
}

int main(int argc, char **argv)
{
    enum { WARMUP = 3, PASSES = 12, SAMPLERS = 22 };
    const BOOL timing = argc > 1 && !strcmp(argv[1], "--timing");
    const BOOL release_early = argc > 1 && !strcmp(argv[1], "--release");
    const BOOL mixed = argc > 1 && !strcmp(argv[1], "--mixed");
    const UINT dispatches = argc > 2 ? atoi(argv[2]) : timing ? 1024 : 16;
    const UINT passes = timing ? PASSES : 2;
    const D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1},
    };
    const D3D12_DESCRIPTOR_RANGE sampler_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, SAMPLERS, 0, 0};
    const D3D12_ROOT_PARAMETER params[] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {2, ranges}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = {0, 0, 1}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &sampler_range}},
    };
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_DESCRIPTOR_HEAP_DESC sampler_heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_SAMPLER_DESC dynamic_sampler = {.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT,
            .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP, .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP, .MaxAnisotropy = 1,
            .ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS, .MaxLOD = D3D12_FLOAT32_MAX};
    const D3D_SHADER_MACRO macros[] = {{"MIXED", "1"}, {NULL, NULL}};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC view = {.Format = DXGI_FORMAT_R32_FLOAT,
            .ViewDimension = D3D12_UAV_DIMENSION_BUFFER, .Buffer.NumElements = dispatches};
    const D3D12_HEAP_PROPERTIES local = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES down = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_RESOURCE_DESC tex = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1, 1, 1, 1,
            DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN};
    D3D12_RESOURCE_DESC buffer = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT,
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_STATIC_SAMPLER_DESC samplers[SAMPLERS];
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {mixed ? 3 : 2, params, SAMPLERS, samplers};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc = {0};
    D3D12_TEXTURE_COPY_LOCATION src = {.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            .PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
    D3D12_TEXTURE_COPY_LOCATION dst = {.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    ID3D12CommandAllocator *allocators[2];
    ID3D12GraphicsCommandList *list;
    ID3D12CommandQueue *queue;
    ID3D12Device *device;
    ID3D12Resource *texture, *upload, *result, *readback;
    ID3D12DescriptorHeap *heaps[2] = {0};
    ID3D12RootSignature *roots[2];
    ID3D12PipelineState *psos[2];
    ID3D12Fence *fence;
    ID3DBlob *shader, *blob;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
    D3D12_GPU_DESCRIPTOR_HANDLE table, sampler_table;
    LARGE_INTEGER before, recorded, finished, frequency;
    LONGLONG record_ticks = 0, fenced_ticks = 0;
    HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);
    float *data;
    UINT i, j, pass;
    UINT64 epoch = 0;

    EXPECT(done && dispatches && dispatches <= 8192 && QueryPerformanceFrequency(&frequency));
    CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    for (i = 0; i < 2; ++i)
        CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void **)&allocators[i]));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0],
            NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&fence));
    CHECK(ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heaps[0]));
    if (mixed)
    {
        CHECK(ID3D12Device_CreateDescriptorHeap(device, &sampler_heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heaps[1]));
        ID3D12Device_CreateSampler(device, &dynamic_sampler, ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heaps[1]));
        sampler_table = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heaps[1]);
    }
    CHECK(ID3D12Device_CreateCommittedResource(device, &local, 0, &tex, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&texture));
    CHECK(ID3D12Device_CreateCommittedResource(device, &up, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, &IID_ID3D12Resource, (void **)&upload));
    buffer.Width = dispatches * sizeof(float);
    CHECK(ID3D12Device_CreateCommittedResource(device, &down, 0, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&readback));
    buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK(ID3D12Device_CreateCommittedResource(device, &local, 0, &buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            NULL, &IID_ID3D12Resource, (void **)&result));

    CHECK(D3DCompile(code, sizeof(code), NULL, mixed ? macros : NULL, NULL, "main", "cs_5_0", 0, 0, &shader, NULL));
    pso_desc.CS = (D3D12_SHADER_BYTECODE){ID3D10Blob_GetBufferPointer(shader), ID3D10Blob_GetBufferSize(shader)};
    for (i = 0; i < 2; ++i)
    {
        D3D12_TEXTURE_ADDRESS_MODE address = i ? D3D12_TEXTURE_ADDRESS_MODE_BORDER : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;

        for (j = 0; j < SAMPLERS; ++j)
            samplers[j] = (D3D12_STATIC_SAMPLER_DESC){.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT,
                    .AddressU = address, .AddressV = address, .AddressW = address, .MaxAnisotropy = 1,
                    .ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS, .MaxLOD = D3D12_FLOAT32_MAX,
                    .ShaderRegister = j, .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL};
        CHECK(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
        CHECK(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                &IID_ID3D12RootSignature, (void **)&roots[i]));
        ID3D10Blob_Release(blob);
        pso_desc.pRootSignature = roots[i];
        CHECK(ID3D12Device_CreateComputePipelineState(device, &pso_desc, &IID_ID3D12PipelineState, (void **)&psos[i]));
    }
    ID3D10Blob_Release(shader);

    cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heaps[0]);
    table = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heaps[0]);
    ID3D12Device_CreateShaderResourceView(device, texture, NULL, cpu);
    cpu.ptr += ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ID3D12Device_CreateUnorderedAccessView(device, result, NULL, &view, cpu);
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&data));
    *data = 0.5f;
    ID3D12Resource_Unmap(upload, 0, NULL);
    src.pResource = upload;
    dst.pResource = texture;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    barrier.Transition = (D3D12_RESOURCE_TRANSITION_BARRIER){texture, 0,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    if (submit(queue, list, fence, done, ++epoch)) return 2;

    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data));
    for (pass = 0; pass < passes; ++pass)
    {
        ID3D12CommandAllocator *allocator = allocators[pass % 2];
        const BOOL replay = release_early && pass + 1 == passes;

        CHECK(ID3D12CommandAllocator_Reset(allocator));
        CHECK(ID3D12GraphicsCommandList_Reset(list, allocator, NULL));
        ID3D12GraphicsCommandList_SetDescriptorHeaps(list, mixed ? 2 : 1, heaps);
        QueryPerformanceCounter(&before);
        for (i = 0; i < dispatches; ++i)
        {
            ID3D12GraphicsCommandList_SetPipelineState(list, psos[i % 2]);
            ID3D12GraphicsCommandList_SetComputeRootSignature(list, roots[i % 2]);
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 0, table);
            ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(list, 1, i, 0);
            if (mixed) ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 2, sampler_table);
            ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
        }
        QueryPerformanceCounter(&recorded);
        barrier.Transition = (D3D12_RESOURCE_TRANSITION_BARRIER){result, 0,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, result, 0, buffer.Width);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
        CHECK(ID3D12GraphicsCommandList_Close(list));
        if (replay)
        {
            /* The replay allocator must keep the sets alive on its own. */
            CHECK(ID3D12CommandAllocator_Reset(allocators[(pass + 1) % 2]));
            for (i = 0; i < 2; ++i)
                EXPECT(!ID3D12RootSignature_Release(roots[i]));
        }
        for (j = 0; j < (replay ? 2 : 1); ++j)
        {
            if (submit(queue, list, fence, done, ++epoch)) return 2;
            QueryPerformanceCounter(&finished);
            for (i = 0; i < dispatches; ++i) EXPECT(data[i] == (i % 2 ? 0.0f : 0.5f) + (mixed ? 0.5f : 0.0f));
        }
        if (pass >= WARMUP)
        {
            record_ticks += recorded.QuadPart - before.QuadPart;
            fenced_ticks += finished.QuadPart - before.QuadPart;
        }
    }

    printf("%u sampler results per pass matched after the fence%s.\n", dispatches,
            release_early ? " and after replay with released root signatures" : "");
    if (timing)
        printf("%.3f ms record, %.3f ms through fence per warm pass.\n",
                1000.0 * record_ticks / frequency.QuadPart / (passes - WARMUP),
                1000.0 * fenced_ticks / frequency.QuadPart / (passes - WARMUP));

    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12GraphicsCommandList_Release(list);
    for (i = 0; i < 2; ++i)
    {
        if (!release_early) ID3D12RootSignature_Release(roots[i]);
        ID3D12PipelineState_Release(psos[i]);
        ID3D12CommandAllocator_Release(allocators[i]);
    }
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(result);
    ID3D12Resource_Release(upload);
    ID3D12Resource_Release(texture);
    if (heaps[1]) ID3D12DescriptorHeap_Release(heaps[1]);
    ID3D12DescriptorHeap_Release(heaps[0]);
    ID3D12Fence_Release(fence);
    ID3D12CommandQueue_Release(queue);
    ID3D12Device_Release(device);
    CloseHandle(done);
    return 0;
}

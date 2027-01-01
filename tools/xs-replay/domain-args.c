/* Exercise the domain mesh indirect conversion on the host's D3D12 backend.
 * Build with the offline shader objects as for mesh-record-translate.c. */
#include <stdio.h>
#define INITGUID
#include "shader_private.h"

#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    fprintf(stderr, "line %d: %s returned %#lx\n", __LINE__, #expr, (unsigned long)hr_); return 1; } } while (0)

static int test_container(const char *path, bool domain)
{
    FILE *f = fopen(path, "rb");
    BYTE *data;
    long size;

    EXPECT(f && !fseek(f, 0, SEEK_END) && (size = ftell(f)) > 0 && !fseek(f, 0, SEEK_SET));
    EXPECT((data = malloc(size)) && fread(data, 1, size, f) == size);
    fclose(f);
    EXPECT(xs_dxbc_is_domain_mesh(data, size) == domain);
    EXPECT(!xs_dxbc_is_domain_mesh(data, size / 2));
    free(data);
    return 0;
}

static int test_entry(void)
{
    /* A mesh has one resource, a string table and no dependency on the
     * program payload. The entry may point past other names in the table. */
    static const char names[] = "\0MS_Other\0MST_DS_Test\0";
    UINT data[40] = {0};
    UINT *psv = data + 11;

    memcpy(data, "DXBC", 4);
    data[6] = sizeof(data);
    data[7] = 1;
    data[8] = 36;
    memcpy(data + 9, "PSV0", 4);
    data[10] = sizeof(data) - 44;
    psv[0] = 52;
    psv[7] = 13;
    psv[13] = 10;
    psv[14] = 1;
    psv[15] = 24;
    psv[22] = sizeof(names);
    memcpy(psv + 23, names, sizeof(names));
    EXPECT(xs_dxbc_is_domain_mesh(data, sizeof(data)));
    psv[13] = 1;
    EXPECT(!xs_dxbc_is_domain_mesh(data, sizeof(data)));
    psv[13] = 10;
    psv[7] = 5;
    EXPECT(!xs_dxbc_is_domain_mesh(data, sizeof(data)));
    psv[7] = 13;
    psv[22] = 18;
    EXPECT(!xs_dxbc_is_domain_mesh(data, sizeof(data)));
    psv[22] = sizeof(names);
    psv[14] = ~0u;
    EXPECT(!xs_dxbc_is_domain_mesh(data, sizeof(data)));
    data[8] = ~0u;
    EXPECT(!xs_dxbc_is_domain_mesh(data, sizeof(data)));
    return 0;
}

static int test_dispatch(struct xs_spirv_result *shader)
{
    static const UINT records[][3] = {{5,0,0}, {0,0,0}, {2,3,4}, {8,0,1}, {9,1,0}, {65536,0,0}, {7,0,0}};
    const D3D12_ROOT_PARAMETER params[] =
    {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants.Num32BitValues = 8},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV, .Descriptor.ShaderRegister = 1},
    };
    const D3D12_ROOT_SIGNATURE_DESC signature = {ARRAY_SIZE(params), params};
    const D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipe = {0};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 256,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    UINT input[64], expected[64], *mapped, i, pc[8] = {XS_INDIRECT_DOMAIN_MESH, 8, ARRAY_SIZE(records), 4, 4, 1, 0, 65535};
    HMODULE dll = LoadLibraryA("d3d12.dll");
    PFN_D3D12_CREATE_DEVICE create;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize;
    ID3D12Device *dev;
    ID3D12CommandQueue *queue;
    ID3D12GraphicsCommandList *list;
    ID3D12CommandAllocator *alloc;
    ID3D12Resource *upload, *dst, *readback;
    ID3D12PipelineState *pso;
    ID3D12Fence *fence;
    ID3DBlob *blob;
    HANDLE event;

    EXPECT(dll && (create = (void *)GetProcAddress(dll, "D3D12CreateDevice")));
    EXPECT((serialize = (void *)GetProcAddress(dll, "D3D12SerializeRootSignature")));
    CHECK(create(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev));
    CHECK(serialize(&signature, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, NULL));
    CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&pipe.pRootSignature));
    ID3D10Blob_Release(blob);
    pipe.CS = (D3D12_SHADER_BYTECODE){shader->words, shader->word_count * sizeof(UINT)};
    CHECK(ID3D12Device_CreateComputePipelineState(dev, &pipe, &IID_ID3D12PipelineState, (void **)&pso));
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&alloc));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, qd.Type, alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(dev, 0, 0, &IID_ID3D12Fence, (void **)&fence));
    EXPECT((event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(ID3D12Device_CreateCommittedResource(dev, &heap, 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, &IID_ID3D12Resource, (void **)&upload));
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &heap, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&readback));
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &heap, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&dst));

    memset(input, 0xcd, sizeof(input));
    input[0] = ARRAY_SIZE(records) - 1;
    for (i = 0; i < ARRAY_SIZE(records); ++i) memcpy(input + 4 + 8 * i, records[i], sizeof(records[i]));
    memcpy(expected, input, sizeof(input));
    expected[5] = expected[6] = 1;
    expected[4 + 5 * 8] = 0;
    expected[60] = 7;
    expected[61] = expected[62] = 1;
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&mapped));
    memcpy(mapped, input, sizeof(input));
    ID3D12Resource_Unmap(upload, 0, NULL);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, dst, 0, upload, 0, sizeof(input));
    barrier.Transition.pResource = dst;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, pipe.pRootSignature);
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, ARRAY_SIZE(pc), pc, 0);
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(list, 1, ID3D12Resource_GetGPUVirtualAddress(upload));
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 2, ID3D12Resource_GetGPUVirtualAddress(dst));
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(list, 3, ID3D12Resource_GetGPUVirtualAddress(upload));
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    /* The common call pattern is a separate single execute at a nonzero
     * offset with a 12-byte signature and no count buffer. Reuse the
     * excluded record, writing a different region of the scratch buffer. */
    pc[1] = 3;
    pc[2] = 1;
    pc[3] = 4 + 6 * 8;
    pc[4] = 60;
    pc[5] = 0;
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, ARRAY_SIZE(pc), pc, 0);
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, dst, 0, sizeof(input));
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    EXPECT(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0);
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&mapped));
    for (i = 0; i < ARRAY_SIZE(expected); ++i)
    {
        if (mapped[i] != expected[i])
        {
            fprintf(stderr, "word %u expected %u got %u\n", i, expected[i], mapped[i]);
            return 1;
        }
    }
    ID3D12Resource_Unmap(readback, 0, NULL);
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&mapped));
    EXPECT(!memcmp(input, mapped, sizeof(input)));
    ID3D12Resource_Unmap(upload, 0, NULL);
    CloseHandle(event);
    ID3D12Fence_Release(fence);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(alloc);
    ID3D12CommandQueue_Release(queue);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(upload);
    ID3D12Resource_Release(dst);
    ID3D12PipelineState_Release(pso);
    ID3D12RootSignature_Release(pipe.pRootSignature);
    ID3D12Device_Release(dev);
    FreeLibrary(dll);
    puts("PASS compact domain mesh, inactive and multidimensional counts, limit, padding, count and source");
    return 0;
}

int __cdecl main(int argc, char **argv)
{
    struct xs_spirv_result shader = {0};
    int i, ret;

    EXPECT(!test_entry());
    for (i = 1; i < argc; ++i)
    {
        EXPECT(argv[i][0] == '+' || argv[i][0] == '-');
        EXPECT(!test_container(argv[i] + 1, argv[i][0] == '+'));
    }
    printf("Checked %d containers\n", argc - 1);
    /* This kernel declares four root constants without a translated guest stage. */
    EXPECT(xs_spirv_build_indirect_initializer_cs(&shader));
    EXPECT(shader.words && shader.word_count > 5);
    HeapFree(GetProcessHeap(), 0, shader.words);
    memset(&shader, 0, sizeof(shader));
    EXPECT(xs_spirv_build_indirect_clamp_cs(&shader));
    ret = test_dispatch(&shader);
    HeapFree(GetProcessHeap(), 0, shader.words);
    return ret;
}

/* Publish shuffled texture and sampler updates after closing the consumer list. */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include "wine/d3d12_private.h"

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { \
    fprintf(stderr, "%s failed with %#lx\n", #expr, (unsigned long)hr_); return 1; } } while (0)
#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 2; } } while (0)

enum { SLOTS = 97, RETAIN_SLOT = 32, NULL_SLOT = 66 };

struct descriptor_write_batch
{
    ID3D12Device *device;
    struct descriptor_write_batch *previous;
    BOOL pending;
};

struct test_device
{
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    HANDLE event;
    UINT64 fence_value;
    UINT view_inc, sampler_inc;
    void (__cdecl *begin_batch)(ID3D12Device *, struct descriptor_write_batch *);
    void (__cdecl *end_batch)(struct descriptor_write_batch *);
    void (__cdecl *set_group_batch)(ID3D12DescriptorHeap *);
};

static int finish_submit(struct test_device *d)
{
    CHECK(ID3D12CommandQueue_Signal(d->queue, d->fence, ++d->fence_value));
    CHECK(ID3D12Fence_SetEventOnCompletion(d->fence, d->fence_value, d->event));
    EXPECT(WaitForSingleObject(d->event, 5000) == WAIT_OBJECT_0);
    return 0;
}

static int create_pipeline(struct test_device *d, const D3D12_ROOT_SIGNATURE_DESC *desc, const char *code,
        ID3D12RootSignature **root, ID3D12PipelineState **pipeline)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc = {0};
    ID3DBlob *blob, *shader;

    CHECK(D3D12SerializeRootSignature(desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
    CHECK(ID3D12Device_CreateRootSignature(d->device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
            &IID_ID3D12RootSignature, (void **)root));
    ID3D10Blob_Release(blob);
    CHECK(D3DCompile(code, strlen(code), NULL, NULL, NULL, "main", "cs_5_0", 0, 0, &shader, NULL));
    pipeline_desc.pRootSignature = *root;
    pipeline_desc.CS = (D3D12_SHADER_BYTECODE){ID3D10Blob_GetBufferPointer(shader), ID3D10Blob_GetBufferSize(shader)};
    CHECK(ID3D12Device_CreateComputePipelineState(d->device, &pipeline_desc, &IID_ID3D12PipelineState, (void **)pipeline));
    ID3D10Blob_Release(shader);
    return 0;
}

static UINT heap_slot(UINT i)
{
    /* Exercise boundaries between 32-slot groups and between locks.
     * The last slot and slot zero share a lock. Keep the packed CBVs
     * at [SLOTS, 2 * SLOTS) separate from the texture descriptors. */
    if (i < 24) return i;
    if (i < 56) return 256 + i - 32;
    if (i < 88) return 1024 + i - 64;
    return 8192 + i - 96;
}

struct writer
{
    struct test_device *d;
    ID3D12DescriptorHeap *heap;
    D3D12_CPU_DESCRIPTOR_HANDLE dst_view, dst_sampler, views[3], samplers[2];
    D3D12_GPU_VIRTUAL_ADDRESS constants;
    UINT pass, first, stride;
    BOOL ordered;
};

static DWORD WINAPI write_descriptors(void *arg)
{
    const struct writer *w = arg;
    UINT i;

    /* Exercise both explicit group publication and ordinary writes with
     * sequential and interleaved producers. Leave the sampler heap unbatched. */
    if (w->pass & 2) w->d->set_group_batch(w->heap);
    for (i = w->first; i < SLOTS; i += w->stride)
    {
        UINT logical = w->ordered ? i : (41 * i) % SLOTS, slot = heap_slot(logical);
        D3D12_CPU_DESCRIPTOR_HANDLE view = {w->dst_view.ptr + slot * w->d->view_inc};
        D3D12_CPU_DESCRIPTOR_HANDLE sampler = {w->dst_sampler.ptr + logical * w->d->sampler_inc};
        D3D12_CPU_DESCRIPTOR_HANDLE cbv = {w->dst_view.ptr + (SLOTS + logical) * w->d->view_inc};
        D3D12_CONSTANT_BUFFER_VIEW_DESC desc = {w->constants + 256 * ((logical + w->pass) % 4), 256};
        struct descriptor_write_batch batch;
        UINT variant = (logical / 4 + w->pass) % 2, filter = (logical + w->pass) % 2;

        if (w->pass && logical == RETAIN_SLOT) continue;
        /* Nested on ordered passes and independent on shuffled passes. */
        w->d->begin_batch(w->d->device, &batch);
        ID3D12Device_CreateConstantBufferView(w->d->device, &desc, cbv);
        w->d->end_batch(&batch);
        if (logical == NULL_SLOT) variant = 2;
        ID3D12Device_CopyDescriptorsSimple(w->d->device, 1, view, w->views[variant], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ID3D12Device_CopyDescriptorsSimple(w->d->device, 1, sampler, w->samplers[filter], D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    }
    if (w->pass & 2) w->d->set_group_batch(NULL);
    return 0;
}

static int publish_views(struct writer *writers, UINT pass)
{
    HANDLE worker;

    writers[0].pass = writers[1].pass = pass;
    if (!(pass % 2))
    {
        struct writer ordered = writers[0];
        struct descriptor_write_batch batch;

        ordered.ordered = TRUE;
        ordered.stride = 1;
        ordered.d->begin_batch(ordered.d->device, &batch);
        write_descriptors(&ordered);
        ordered.d->end_batch(&batch);
        return 0;
    }
    EXPECT((worker = CreateThread(NULL, 0, write_descriptors, &writers[1], 0, NULL)));
    write_descriptors(&writers[0]);
    EXPECT(WaitForSingleObject(worker, 5000) == WAIT_OBJECT_0);
    CloseHandle(worker);
    return 0;
}

static int test_publication(struct test_device *d, ID3D12Resource *const *textures,
        ID3D12Resource *upload, BOOL before_recording)
{
    static const char code[] = "Texture2D<float> tex : register(t0); SamplerState s : register(s0);\n"
            "cbuffer Params : register(b0) { uint index; }; RWByteAddressBuffer result : register(u0);\n"
            "cbuffer Marker : register(b1) { float tag; };\n"
            "[numthreads(1,1,1)] void main() { result.Store(index * 4, asuint(tag + tex.SampleLevel(s, float2(-1, .5), 0))); }\n";
    const D3D12_SHADER_RESOURCE_VIEW_DESC view = {.Format = DXGI_FORMAT_R32_FLOAT,
            .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Texture2D.MipLevels = 1};
    const D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1, 0, 0}};
    const D3D12_ROOT_PARAMETER params[] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &ranges[0]}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &ranges[1]}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = {0, 0, 1}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV, .Descriptor = {0, 0}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &ranges[2]}},
    };
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {ARRAYSIZE(params), params};
    const D3D12_HEAP_PROPERTIES local = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES down = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC buffer = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, SLOTS * sizeof(float),
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_SAMPLER_DESC sampler = {.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT,
            .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP, .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .MaxAnisotropy = 1, .ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS, .MaxLOD = D3D12_FLOAT32_MAX};
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3};
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    ID3D12DescriptorHeap *src[2], *heaps[2];
    ID3D12Resource *output, *readback;
    ID3D12RootSignature *root;
    ID3D12PipelineState *pipeline;
    D3D12_GPU_DESCRIPTOR_HANDLE table, table_sampler;
    struct writer writers[2] = {{.d = d, .stride = 2}, {.d = d, .stride = 2, .first = 1}};
    UINT i, pass;
    float *result;

    CHECK(ID3D12Device_CreateDescriptorHeap(d->device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&src[0]));
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    heap_desc.NumDescriptors = 2;
    CHECK(ID3D12Device_CreateDescriptorHeap(d->device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&src[1]));
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    heap_desc.NumDescriptors = SLOTS;
    CHECK(ID3D12Device_CreateDescriptorHeap(d->device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heaps[1]));
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = heap_slot(SLOTS - 1) + 1;
    CHECK(ID3D12Device_CreateDescriptorHeap(d->device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heaps[0]));

    table = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heaps[0]);
    table_sampler = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heaps[1]);
    writers[0].heap = heaps[0];
    writers[0].dst_view = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heaps[0]);
    writers[0].dst_sampler = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heaps[1]);
    writers[0].views[0] = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(src[0]);
    writers[0].samplers[0] = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(src[1]);
    for (i = 0; i < 3; ++i)
    {
        writers[0].views[i].ptr = writers[0].views[0].ptr + i * d->view_inc;
        ID3D12Device_CreateShaderResourceView(d->device, i < 2 ? textures[i] : NULL, &view, writers[0].views[i]);
    }
    for (i = 0; i < 2; ++i)
    {
        writers[0].samplers[i].ptr = writers[0].samplers[0].ptr + i * d->sampler_inc;
        sampler.AddressU = i ? D3D12_TEXTURE_ADDRESS_MODE_BORDER : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ID3D12Device_CreateSampler(d->device, &sampler, writers[0].samplers[i]);
    }
    /* The texture uploads have completed. Reuse their buffer as four CBVs. */
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&result));
    for (i = 0; i < 4; ++i) result[i * 256 / sizeof(float)] = i + 1;
    ID3D12Resource_Unmap(upload, 0, NULL);
    writers[0].constants = ID3D12Resource_GetGPUVirtualAddress(upload);
    writers[1] = writers[0];
    writers[1].first = 1;

    CHECK(ID3D12Device_CreateCommittedResource(d->device, &local, 0, &buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            NULL, &IID_ID3D12Resource, (void **)&output));
    buffer.Flags = 0;
    CHECK(ID3D12Device_CreateCommittedResource(d->device, &down, 0, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&readback));
    if (create_pipeline(d, &root_desc, code, &root, &pipeline)) return 3;

    for (pass = 0; pass < 16; ++pass)
    {
        if (before_recording && publish_views(writers, pass)) return 3;
        CHECK(ID3D12CommandAllocator_Reset(d->allocator));
        CHECK(ID3D12GraphicsCommandList_Reset(d->list, d->allocator, pipeline));
        ID3D12GraphicsCommandList_SetDescriptorHeaps(d->list, 2, heaps);
        ID3D12GraphicsCommandList_SetComputeRootSignature(d->list, root);
        ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(d->list, 3, ID3D12Resource_GetGPUVirtualAddress(output));
        for (i = 0; i < SLOTS; ++i)
        {
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(d->list, 0,
                    (D3D12_GPU_DESCRIPTOR_HANDLE){table.ptr + heap_slot(i) * d->view_inc});
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(d->list, 1,
                    (D3D12_GPU_DESCRIPTOR_HANDLE){table_sampler.ptr + i * d->sampler_inc});
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(d->list, 4,
                    (D3D12_GPU_DESCRIPTOR_HANDLE){table.ptr + (SLOTS + i) * d->view_inc});
            ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(d->list, 2, i, 0);
            ID3D12GraphicsCommandList_Dispatch(d->list, 1, 1, 1);
        }
        barrier.Transition = (D3D12_RESOURCE_TRANSITION_BARRIER){output, 0,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        ID3D12GraphicsCommandList_ResourceBarrier(d->list, 1, &barrier);
        ID3D12GraphicsCommandList_CopyBufferRegion(d->list, readback, 0, output, 0, buffer.Width);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ID3D12GraphicsCommandList_ResourceBarrier(d->list, 1, &barrier);
        CHECK(ID3D12GraphicsCommandList_Close(d->list));
        if (!before_recording && publish_views(writers, pass)) return 3;
        ID3D12CommandQueue_ExecuteCommandLists(d->queue, 1, (ID3D12CommandList *const *)&d->list);
        if (finish_submit(d)) return 3;
        CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&result));
        for (i = 0; i < SLOTS; ++i)
        {
            UINT version = i == RETAIN_SLOT ? 0 : pass;
            float expected = i == NULL_SLOT || (i + version) % 2 ? 0.0f : (i / 4 + version) % 2 ? 0.25f : 0.5f;

            expected += 1 + (i + version) % 4;
            if (result[i] != expected)
            {
                fprintf(stderr, "Pass %u slot %u returned %f, expected %f\n", pass, i, result[i], expected);
                return 3;
            }
        }
        ID3D12Resource_Unmap(readback, 0, NULL);
    }

    printf("%u image, sampler and CBV slots matched across %u ordered and shuffled fenced updates, including a null and an untouched slot.\n",
            SLOTS, pass);
    ID3D12PipelineState_Release(pipeline);
    ID3D12RootSignature_Release(root);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(output);
    for (i = 0; i < 2; ++i)
    {
        ID3D12DescriptorHeap_Release(heaps[i]);
        ID3D12DescriptorHeap_Release(src[i]);
    }
    return 0;
}

static float texel_value(UINT bank, UINT slot)
{
    return (bank ? 1.0f : 0.5f) + (slot % 4) * 0.125f;
}

static int time_publication(struct test_device *d, ID3D12Resource *const *resources, const char *mode, UINT count)
{
    enum { WARMUP = 4, PASSES = 16 };
    static const char code[] = "Texture2D<float> tex : register(t0); RWByteAddressBuffer result : register(u0);\n"
            "[numthreads(1,1,1)] void main() { result.Store(0, asuint(tex.Load(int3(0, 0, 0)))); }\n";
    static const char storage_code[] = "RWTexture2D<float> tex : register(u1); RWByteAddressBuffer result : register(u0);\n"
            "[numthreads(1,1,1)] void main() { result.Store(0, asuint(tex[uint2(0, 0)])); }\n";
    static const char texel_code[] = "RWBuffer<float> tex : register(u1); RWByteAddressBuffer result : register(u0);\n"
            "[numthreads(1,1,1)] void main() { result.Store(0, asuint(tex[0])); }\n";
    static const char cbv_code[] = "cbuffer Marker : register(b0) { float tag; }; RWByteAddressBuffer result : register(u0);\n"
            "[numthreads(1,1,1)] void main() { result.Store(0, asuint(tag)); }\n";
    const BOOL cbv = !strcmp(mode, "--cbv-group");
    const BOOL group = cbv || !strcmp(mode, "--group");
    const BOOL texel = !strncmp(mode, "--texel-uav", sizeof("--texel-uav") - 1);
    const BOOL storage = texel || !strcmp(mode, "--storage");
    const BOOL bulk = !strcmp(mode, "--storage") || !strcmp(mode, "--bulk") || !strcmp(mode, "--texel-uav");
    const UINT stride = !strcmp(mode, "--spread") ? 32 : 1;
    const BOOL sparse = !strcmp(mode, "--sparse");
    const D3D12_DESCRIPTOR_RANGE range = {cbv ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
            : storage ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
            1, storage ? 1 : 0, 0, 0};
    const D3D12_ROOT_PARAMETER params[] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &range}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV, .Descriptor = {0, 0}},
    };
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {ARRAYSIZE(params), params};
    const D3D12_HEAP_PROPERTIES local = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES down = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC buffer = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, sizeof(float),
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * count};
    D3D12_CPU_DESCRIPTOR_HANDLE first_src, first_dst;
    ID3D12DescriptorHeap *src, *dst;
    ID3D12Resource *constants = NULL;
    D3D12_GPU_VIRTUAL_ADDRESS address = 0;
    ID3D12Resource *output, *readback;
    ID3D12RootSignature *root;
    ID3D12PipelineState *pipeline;
    struct descriptor_write_batch batch;
    LARGE_INTEGER before, written, submitted, frequency;
    LONGLONG write_ticks = 0, submit_ticks = 0;
    UINT i, pass;
    float *result;

    EXPECT(count && !(count & (count - 1)) && count <= 32768 && QueryPerformanceFrequency(&frequency));
    if (cbv)
    {
        const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
        D3D12_RESOURCE_DESC data = buffer;

        data.Width = 2 * count * D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
        data.Flags = 0;
        CHECK(ID3D12Device_CreateCommittedResource(d->device, &up, 0, &data, D3D12_RESOURCE_STATE_GENERIC_READ,
                NULL, &IID_ID3D12Resource, (void **)&constants));
        CHECK(ID3D12Resource_Map(constants, 0, NULL, (void **)&result));
        for (i = 0; i < 2 * count; ++i)
            result[i * D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT / sizeof(float)] = (float)(i + 1);
        ID3D12Resource_Unmap(constants, 0, NULL);
        address = ID3D12Resource_GetGPUVirtualAddress(constants);
        desc.NumDescriptors = 1;
    }
    CHECK(ID3D12Device_CreateDescriptorHeap(d->device, &desc, &IID_ID3D12DescriptorHeap, (void **)&src));
    desc.NumDescriptors = sparse ? 999936 : count * stride;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CHECK(ID3D12Device_CreateDescriptorHeap(d->device, &desc, &IID_ID3D12DescriptorHeap, (void **)&dst));
    first_src = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(src);
    first_dst = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(dst);
    for (i = 0; !cbv && i < 2 * count; ++i)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = {first_src.ptr + i * d->view_inc};

        if (texel)
        {
            const D3D12_UNORDERED_ACCESS_VIEW_DESC view = {.Format = DXGI_FORMAT_R32_FLOAT,
                    .ViewDimension = D3D12_UAV_DIMENSION_BUFFER, .Buffer = {(i % count % 4) * 64, 1}};

            ID3D12Device_CreateUnorderedAccessView(d->device, resources[i / count], NULL, &view, handle);
        }
        else if (storage) ID3D12Device_CreateUnorderedAccessView(d->device, resources[i / count], NULL, NULL, handle);
        else ID3D12Device_CreateShaderResourceView(d->device, resources[i / count], NULL, handle);
    }

    CHECK(ID3D12Device_CreateCommittedResource(d->device, &local, 0, &buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            NULL, &IID_ID3D12Resource, (void **)&output));
    buffer.Flags = 0;
    CHECK(ID3D12Device_CreateCommittedResource(d->device, &down, 0, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&readback));
    if (create_pipeline(d, &root_desc, cbv ? cbv_code : texel ? texel_code : storage ? storage_code : code, &root, &pipeline))
        return 3;
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&result));

    d->begin_batch(d->device, &batch);
    for (pass = 0; pass < PASSES; ++pass)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE bank = {first_src.ptr + (pass % 2) * count * d->view_inc};
        D3D12_GPU_DESCRIPTOR_HANDLE table = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(dst);
        const UINT slot = texel || cbv ? (97 * pass) & (count - 1) : 0;
        const UINT first = (pass % 2) * count;
        const float expected = cbv ? (float)(first + ((193 * slot) & (count - 1)) + 1)
                : texel ? texel_value(pass % 2, slot) : pass % 2 ? 0.25f : 0.5f;

        table.ptr += slot * d->view_inc;
        CHECK(ID3D12CommandAllocator_Reset(d->allocator));
        CHECK(ID3D12GraphicsCommandList_Reset(d->list, d->allocator, pipeline));
        ID3D12GraphicsCommandList_SetDescriptorHeaps(d->list, 1, &dst);
        ID3D12GraphicsCommandList_SetComputeRootSignature(d->list, root);
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(d->list, 0, table);
        ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(d->list, 1, ID3D12Resource_GetGPUVirtualAddress(output));
        ID3D12GraphicsCommandList_Dispatch(d->list, 1, 1, 1);
        barrier.Transition = (D3D12_RESOURCE_TRANSITION_BARRIER){output, 0,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        ID3D12GraphicsCommandList_ResourceBarrier(d->list, 1, &barrier);
        ID3D12GraphicsCommandList_CopyBufferRegion(d->list, readback, 0, output, 0, buffer.Width);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ID3D12GraphicsCommandList_ResourceBarrier(d->list, 1, &barrier);
        CHECK(ID3D12GraphicsCommandList_Close(d->list));
        QueryPerformanceCounter(&before);
        if (group) d->set_group_batch(dst);
        if (cbv)
        {
            /* New immutable payloads for all slots, including after the first
             * bank and its displaced descriptors have been recycled. */
            for (i = 0; i < count; ++i)
            {
                UINT row = first + ((193 * i) & (count - 1));
                D3D12_CONSTANT_BUFFER_VIEW_DESC view = {address + 256 * row, 256};
                D3D12_CPU_DESCRIPTOR_HANDLE to = {first_dst.ptr + i * d->view_inc};

                ID3D12Device_CreateConstantBufferView(d->device, &view, to);
            }
        }
        else if (bulk) ID3D12Device_CopyDescriptorsSimple(d->device, count, first_dst, bank, desc.Type);
        else for (i = 0; i < count; ++i)
        {
            UINT slot = (193 * i) & (count - 1);
            D3D12_CPU_DESCRIPTOR_HANDLE from = {bank.ptr + i * d->view_inc};
            D3D12_CPU_DESCRIPTOR_HANDLE to = {first_dst.ptr + slot * stride * d->view_inc};

            ID3D12Device_CopyDescriptorsSimple(d->device, 1, to, from, desc.Type);
        }
        if (group) d->set_group_batch(NULL);
        QueryPerformanceCounter(&written);
        ID3D12CommandQueue_ExecuteCommandLists(d->queue, 1, (ID3D12CommandList *const *)&d->list);
        QueryPerformanceCounter(&submitted);
        if (finish_submit(d)) return 3;
        if (*result != expected)
        {
            fprintf(stderr, "Pass %u, slot %u: expected %f, got %f.\n", pass, slot, expected, *result);
            return 2;
        }
        if (pass >= WARMUP)
        {
            write_ticks += written.QuadPart - before.QuadPart;
            submit_ticks += submitted.QuadPart - written.QuadPart;
        }
    }
    d->end_batch(&batch);
    printf("%u %s slots, %.3f ms CPU write and %.3f ms CPU submit over %u warm passes.\n", count,
            cbv ? "CBV" : texel ? "storage texel" : "image",
            1000.0 * write_ticks / (frequency.QuadPart * (PASSES - WARMUP)),
            1000.0 * submit_ticks / (frequency.QuadPart * (PASSES - WARMUP)), PASSES - WARMUP);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(output);
    ID3D12PipelineState_Release(pipeline);
    ID3D12RootSignature_Release(root);
    ID3D12DescriptorHeap_Release(dst);
    ID3D12DescriptorHeap_Release(src);
    if (constants) ID3D12Resource_Release(constants);
    return 0;
}

int main(int argc, char **argv)
{
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_HEAP_PROPERTIES local = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC tex = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1, 1, 1, 1,
            DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN};
    D3D12_RESOURCE_DESC buffer = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1024,
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_TEXTURE_COPY_LOCATION src = {.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            .PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
    D3D12_TEXTURE_COPY_LOCATION dst = {.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    ID3D12Resource *textures[2], *upload;
    struct test_device d = {0};
    float *map;
    BOOL before_recording, texel, storage;
    UINT i;
    int status;

    EXPECT((d.event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&d.device));
    if (argc > 1 && !strcmp(argv[1], "--scarlett"))
    {
        wine_d3d12_set_scarlett_descriptor_table set_table = NULL;

        CHECK(ID3D12Device_CheckFeatureSupport(d.device, WINE_D3D12_FEATURE_SCARLETT_DESCRIPTOR_TABLES,
                &set_table, sizeof(set_table)));
        EXPECT(set_table);
        --argc;
        ++argv;
    }
    before_recording = argc > 1 && !strcmp(argv[1], "--before-recording");
    texel = argc > 1 && !strncmp(argv[1], "--texel-uav", sizeof("--texel-uav") - 1);
    storage = texel || (argc > 1 && !strcmp(argv[1], "--storage"));
    d.begin_batch = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_begin_descriptor_write_batch");
    d.end_batch = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_end_descriptor_write_batch");
    d.set_group_batch = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_set_descriptor_group_batch");
    EXPECT(d.begin_batch && d.end_batch && d.set_group_batch);
    CHECK(ID3D12Device_CreateCommandQueue(d.device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&d.queue));
    CHECK(ID3D12Device_CreateCommandAllocator(d.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&d.allocator));
    CHECK(ID3D12Device_CreateCommandList(d.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, d.allocator,
            NULL, &IID_ID3D12GraphicsCommandList, (void **)&d.list));
    CHECK(ID3D12Device_CreateFence(d.device, 0, 0, &IID_ID3D12Fence, (void **)&d.fence));
    d.view_inc = ID3D12Device_GetDescriptorHandleIncrementSize(d.device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    d.sampler_inc = ID3D12Device_GetDescriptorHandleIncrementSize(d.device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    if (texel) buffer.Width = 2048;
    CHECK(ID3D12Device_CreateCommittedResource(d.device, &up, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, &IID_ID3D12Resource, (void **)&upload));
    CHECK(ID3D12Resource_Map(upload, 0, NULL, (void **)&map));
    if (storage) tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for (i = 0; i < 2; ++i)
    {
        if (texel)
        {
            D3D12_RESOURCE_DESC texels = buffer;
            UINT j;

            texels.Width = 1024;
            texels.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            for (j = 0; j < 4; ++j) map[256 * i + 64 * j] = texel_value(i, j);
            CHECK(ID3D12Device_CreateCommittedResource(d.device, &local, 0, &texels, D3D12_RESOURCE_STATE_COPY_DEST,
                    NULL, &IID_ID3D12Resource, (void **)&textures[i]));
            ID3D12GraphicsCommandList_CopyBufferRegion(d.list, textures[i], 0, upload, 1024 * i, texels.Width);
        }
        else
        {
            src.pResource = upload;
            src.PlacedFootprint.Offset = i * D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
            map[src.PlacedFootprint.Offset / sizeof(*map)] = i ? 0.25f : 0.5f;
            CHECK(ID3D12Device_CreateCommittedResource(d.device, &local, 0, &tex, D3D12_RESOURCE_STATE_COPY_DEST,
                    NULL, &IID_ID3D12Resource, (void **)&textures[i]));
            dst.pResource = textures[i];
            ID3D12GraphicsCommandList_CopyTextureRegion(d.list, &dst, 0, 0, 0, &src, NULL);
        }
        barrier.Transition = (D3D12_RESOURCE_TRANSITION_BARRIER){textures[i], 0,
                D3D12_RESOURCE_STATE_COPY_DEST, storage ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        ID3D12GraphicsCommandList_ResourceBarrier(d.list, 1, &barrier);
    }
    ID3D12Resource_Unmap(upload, 0, NULL);
    CHECK(ID3D12GraphicsCommandList_Close(d.list));
    ID3D12CommandQueue_ExecuteCommandLists(d.queue, 1, (ID3D12CommandList *const *)&d.list);
    if (finish_submit(&d)) return 3;
    status = argc > 1 && !before_recording ? time_publication(&d, textures, argv[1], argc > 2 ? atoi(argv[2]) : 8192)
            : test_publication(&d, textures, upload, before_recording);
    ID3D12GraphicsCommandList_Release(d.list);
    ID3D12CommandAllocator_Release(d.allocator);
    ID3D12Resource_Release(upload);
    for (i = 0; i < 2; ++i) ID3D12Resource_Release(textures[i]);
    ID3D12Fence_Release(d.fence);
    ID3D12CommandQueue_Release(d.queue);
    ID3D12Device_Release(d.device);
    CloseHandle(d.event);
    return status;
}

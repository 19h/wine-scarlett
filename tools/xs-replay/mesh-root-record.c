#include "d3d12_xs_private.h"
#include <stdio.h>

#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define CHECK(expr) do { HRESULT hr = (expr); if (FAILED(hr)) { \
    fprintf(stderr, "line %d: %s returned %#lx\n", __LINE__, #expr, (unsigned long)hr); return 1; } } while (0)
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(xs, #name))
#define MEMBER(type, field) struct { UINT kind; type value; } field __attribute__((aligned(sizeof(void *))))

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (CDECL *create_batch_root_fn)(ID3D12Device *, const D3D12_ROOT_SIGNATURE_DESC *,
        ID3D12RootSignature **, UINT *);
typedef HRESULT (CDECL *bind_batch_fn)(ID3D12GraphicsCommandList *, UINT64, UINT64 *);
typedef HRESULT (CDECL *set_view_fn)(ID3D12GraphicsCommandList *, UINT64, UINT, UINT64);

static D3D12_SHADER_BYTECODE read_shader(const char *path, UINT set)
{
    D3D12_SHADER_BYTECODE shader = {0};
    UINT32 *words;
    long length;
    FILE *f;

    if (!(f = fopen(path, "rb"))) return shader;
    if (!fseek(f, 0, SEEK_END) && (length = ftell(f)) > 20 && !(length % 4) && !fseek(f, 0, SEEK_SET)
            && (words = malloc(length)))
    {
        if (fread(words, 1, length, f) == (size_t)length && words[0] == 0x07230203)
        {
            words[2] = 0x58534331;
            for (UINT i = 5; i < length / 4; i += words[i] >> 16)
            {
                if (!(words[i] >> 16) || (words[i] >> 16) > length / 4 - i) break;
                if (words[i] == 0x00040047 && words[i + 2] == 34 && words[i + 3] == 31)
                    words[i + 3] = set;
            }
            shader = (D3D12_SHADER_BYTECODE){words, length};
        }
        else free(words);
    }
    fclose(f);
    return shader;
}

int main(int argc, char **argv)
{
    const UINT32 colours[] = {0xff0000ff, 0xff00ff00};
    const D3D12_STATIC_SAMPLER_DESC sampler = {D3D12_FILTER_MIN_MAG_MIP_POINT,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        0.0f, 1, D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK,
        0.0f, 1000.0f, 0, 0, D3D12_SHADER_VISIBILITY_PIXEL};
    const D3D12_ROOT_PARAMETER params[] = {{.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = {0, 0, 2}}};
    const bool translated = argc == 4 && !strcmp(argv[3], "--translated");
    const bool unsupported = argc == 4 && !strcmp(argv[3], "--unsupported");
    const D3D12_ROOT_SIGNATURE_DESC sig = {translated ? ARRAYSIZE(params) : 0, params, 1, &sampler};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    const D3D12_INDIRECT_ARGUMENT_DESC mesh_arg = {.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH};
    const D3D12_COMMAND_SIGNATURE_DESC indirect_desc = {12, 1, &mesh_arg};
    const GUID signature_iid = {0xc36a797c, 0xec80, 0x4f0a, {0x89, 0x85, 0xa7, 0xb2, 0x47, 0x50, 0x82, 0xd1}};
    const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES gpu = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC buffer = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1024, 1, 1, 1, 0, {1, 0},
        D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    const D3D12_RESOURCE_DESC image = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 2, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
        {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    struct
    {
        MEMBER(ID3D12RootSignature *, root);
        MEMBER(D3D12_SHADER_BYTECODE, mesh);
        MEMBER(D3D12_SHADER_BYTECODE, pixel);
        MEMBER(struct D3D12_RT_FORMAT_ARRAY, formats);
        MEMBER(D3D12_RASTERIZER_DESC, rasterizer);
        MEMBER(D3D12_BLEND_DESC, blend);
        MEMBER(DXGI_SAMPLE_DESC, sample);
        MEMBER(UINT, mask);
    } stream =
    {
        .root = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE},
        .mesh = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS},
        .pixel = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS},
        .formats = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, {{DXGI_FORMAT_R8G8B8A8_UNORM}, 1}},
        .rasterizer = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE}},
        .blend = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND},
        .sample = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, {1, 0}},
        .mask = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT_MAX},
    };
    const D3D12_PIPELINE_STATE_STREAM_DESC stream_desc = {sizeof(stream), &stream};
    const D3D12_VIEWPORT viewport = {0.0f, 0.0f, 4.0f, 2.0f, 0.0f, 1.0f};
    const D3D12_RECT rect = {0, 0, 4, 2};
    const FLOAT zero[4] = {0};
    D3D12_RESOURCE_BARRIER transition = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {NULL, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    D3D12_TEXTURE_COPY_LOCATION src = {.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst = {.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
        .PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 2, 1, 256}};
    HMODULE xs = LoadLibraryA("d3d12_xs.dll"), backend;
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    struct xs_device *scarlett;
    ID3D12Device2 *device;
    ID3D12RootSignature *root;
    ID3D12PipelineState *pso;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList6 *list;
    ID3D12DescriptorHeap *rtv_heap;
    ID3D12Resource *records, *root_buffers[2], *target, *readback;
    ID3D12CommandSignature *indirect;
    ID3D12Fence *fence;
    create_batch_root_fn create_batch_root;
    bind_batch_fn bind_batch;
    set_view_fn set_view;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    UINT64 va, token, replacement;
    UINT set;
    UINT32 *words, *mapped;

    EXPECT((argc == 3 || translated || unsupported) && xs && event);
    CHECK(((device_fn)GetProcAddress(xs, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&scarlett));
    device = scarlett->host_dev;
    EXPECT((backend = GetModuleHandleA("wined3d.dll")));
    EXPECT((create_batch_root = (void *)GetProcAddress(backend, "vkd3d_create_mesh_batch_root_signature")));
    EXPECT((bind_batch = (void *)GetProcAddress(backend, "vkd3d_bind_mesh_batch")));
    EXPECT((set_view = (void *)GetProcAddress(backend, "vkd3d_set_mesh_batch_view")));
    if (unsupported)
    {
        EXPECT(create_batch_root((ID3D12Device *)device, &sig, &root, &set) == E_NOTIMPL);
        puts("Private mesh layout declined without host support");
        return 0;
    }
    CHECK(create_batch_root((ID3D12Device *)device, &sig, &root, &set));
    stream.root.value = root;
    stream.mesh.value = read_shader(argv[1], set);
    stream.pixel.value = read_shader(argv[2], set);
    stream.blend.value.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    EXPECT(stream.mesh.value.pShaderBytecode && stream.pixel.value.pShaderBytecode);
    CHECK(ID3D12Device2_CreatePipelineState(device, &stream_desc, GUID_EXPORT(IID_ID3D12PipelineState), (void **)&pso));
    CHECK(ID3D12Device2_CreateCommandQueue(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
    CHECK(ID3D12Device2_CreateCommandAllocator(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&allocator));
    CHECK(ID3D12Device2_CreateCommandList(device, 0, 0, allocator, pso,
            GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
    CHECK(ID3D12Device2_CreateFence(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    CHECK(ID3D12Device2_CreateCommittedResource(device, &gpu, 0, &image, D3D12_RESOURCE_STATE_RENDER_TARGET,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&target));
    CHECK(ID3D12Device2_CreateCommittedResource(device, &rb, 0, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
    CHECK(ID3D12Device2_CreateCommittedResource(device, &up, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&records));
    CHECK(ID3D12Resource_Map(records, 0, NULL, (void **)&mapped));
    memset(mapped, 0, buffer.Width);
    if (translated)
    {
        mapped[1] = 4;
        mapped[4] = 1;
        mapped[5] = 20;
    }
    else mapped[2] = 1;
    mapped[64] = mapped[65] = mapped[66] = 1;
    mapped[70] = mapped[71] = mapped[72] = 1;
    mapped[128] = 1;
    for (unsigned i = 0; i < 2; ++i)
    {
        CHECK(ID3D12Device2_CreateCommittedResource(device, &up, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&root_buffers[i]));
        CHECK(ID3D12Resource_Map(root_buffers[i], 0, NULL, (void **)&words));
        words[64] = 0x12340000 + i;
        words[65] = colours[i];
        if (translated)
        {
            words[65 + 4 * i] = i == 0 ? 0x3f800000 : 0;
            words[66 + 4 * i] = i == 1 ? 0x3f800000 : 0;
            words[67 + 4 * i] = 0;
            words[68 + 4 * i] = 0x3f800000;
        }
        ID3D12Resource_Unmap(root_buffers[i], 0, NULL);
    }
    CHECK(ID3D12Device2_CreateDescriptorHeap(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&rtv_heap));
    CHECK(ID3D12Device2_CreateCommandSignature(device, &indirect_desc, NULL,
            &signature_iid, (void **)&indirect));
    rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(rtv_heap, &rtv);
    ID3D12Device2_CreateRenderTargetView(device, target, NULL, rtv);
    ID3D12GraphicsCommandList6_SetGraphicsRootSignature(list, root);
    ID3D12GraphicsCommandList6_RSSetViewports(list, 1, &viewport);
    ID3D12GraphicsCommandList6_RSSetScissorRects(list, 1, &rect);
    ID3D12GraphicsCommandList6_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
    ID3D12GraphicsCommandList6_ClearRenderTargetView(list, rtv, zero, 0, NULL);
    va = ID3D12Resource_GetGPUVirtualAddress(records);
    CHECK(bind_batch((ID3D12GraphicsCommandList *)list, va, &token));
    ID3D12GraphicsCommandList6_ExecuteIndirect(list, indirect, 3, records, 256, records, 512);
    for (unsigned i = 0; i < 2; ++i)
        CHECK(set_view((ID3D12GraphicsCommandList *)list, token, 2 * i,
                ID3D12Resource_GetGPUVirtualAddress(root_buffers[i]) + 256));
    EXPECT(set_view((ID3D12GraphicsCommandList *)list, token, 64, va) == E_INVALIDARG);
    EXPECT(set_view((ID3D12GraphicsCommandList *)list, token, 1, va + 1) == E_INVALIDARG);
    for (unsigned i = 0; i < 17; ++i)
        CHECK(bind_batch((ID3D12GraphicsCommandList *)list, va, &replacement));
    EXPECT(replacement != token);
    EXPECT(set_view((ID3D12GraphicsCommandList *)list, token, 0, va) == E_INVALIDARG);
    transition.Transition.pResource = target;
    ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &transition);
    src.pResource = target;
    dst.pResource = readback;
    ID3D12GraphicsCommandList6_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    transition.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    transition.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &transition);
    CHECK(ID3D12GraphicsCommandList6_Close(list));
    EXPECT(set_view((ID3D12GraphicsCommandList *)list, replacement, 0, va) == E_INVALIDARG);
    for (unsigned i = 0; i < (translated ? 3u : 2u); ++i)
    {
        mapped[128] = i == 1 ? 1 : 3;
        if (i == 2) mapped[5] = 1024;
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list);
        CHECK(ID3D12CommandQueue_Signal(queue, fence, i + 1));
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, i + 1, event));
        EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
        CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&words));
        printf("Mesh draw count %u yielded %#x and %#x\n", mapped[128], words[0], words[3]);
        EXPECT(words[0] == colours[0] && words[3] == (i ? 0 : colours[1]));
        ID3D12Resource_Unmap(readback, 0, NULL);
    }
    CHECK(ID3D12CommandAllocator_Reset(allocator));
    return 0;
}

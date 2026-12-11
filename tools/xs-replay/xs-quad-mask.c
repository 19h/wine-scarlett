/* Exercise OMSetSampleMaskX through XS translation and host draw submission. */
#define WIDL_C_INLINE_WRAPPERS
#include <initguid.h>
#include "d3d12_xs_private.h"
#include <stdio.h>

#define METHOD(o, n, t) ((t)(*(void ***)(o))[n])
#define IID_XS(name) ((const GUID *)GetProcAddress(dll, "IID_ID3D12" #name))
#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { fprintf(stderr, "%s: %#lx\n", #x, hr_); return 1; } } while (0)
#define EXPECT(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 2; } } while (0)

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *alloc_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *root_fn)(void *, UINT, const void *, SIZE_T, REFIID, void **);
typedef HRESULT (WINAPI *graphics_fn)(void *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **);
typedef HRESULT (CDECL *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef void (WINAPI *submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *signal_fn)(void *, void *, UINT64);
typedef void (WINAPI *bind_fn)(void *, void *);
typedef void (WINAPI *topology_fn)(void *, D3D12_PRIMITIVE_TOPOLOGY);
typedef void (WINAPI *constant_fn)(void *, UINT, UINT, UINT);
typedef void (WINAPI *mask_fn)(void *, UINT64);
typedef void (WINAPI *draw_fn)(void *, UINT, UINT, UINT, UINT);
typedef HRESULT (WINAPI *signature_fn)(void *, const D3D12_COMMAND_SIGNATURE_DESC *, void *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *indirect_fn)(void *, void *, UINT, void *, UINT64, void *, UINT64);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef void (WINAPI *heaps_fn)(void *, UINT, void *const *);
typedef void (WINAPI *table_fn)(void *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);

static void draw(struct xs_cmd_list *list, UINT mask, struct xs_cmd_sig *sig, struct xs_resource *args)
{
    UINT64 bits = 0;
    UINT i;

    for (i = 0; i < 4; ++i)
        if (mask & (1u << i)) bits |= (UINT64)0xffff << (16 * i);
    METHOD(list, 142, mask_fn)(list, bits);
    if (sig)
        METHOD(list, 61, indirect_fn)(list, sig, 1, args, mask * sizeof(D3D12_DRAW_ARGUMENTS), NULL, 0);
    else
        METHOD(list, 12, draw_fn)(list, 3, 1, 0, 0);
}

int main(int argc, char **argv)
{
    /* Raw FSSM, wave32 PS. Copy root constant s0 to all four output channels. */
    static const UINT32 ps[96] =
    {
        [0] = 0x4d535346, [1] = 6, [4 + 0x30 / 4] = 0x80,
        [4 + 0x80 / 4] = 0x100, 0, 7 * 4, 0, 0, 32,
        [4 + 0xa8 / 4] = 0xe0, 0, 0, 0, 1,
        [4 + 0xe0 / 4] = 0, 0, 1, 0, 0,
        [4 + 0x100 / 4] = 0x7e000200, 0x7e020200, 0x7e040200, 0x7e060200,
        0xf800080f, 0x03020100, 0xbf810000,
    };
    D3D12_ROOT_PARAMETER params[4] = {{.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
            .Constants = {0, 0, 1}, .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL}};
    D3D12_ROOT_SIGNATURE_DESC root_desc = {1, params};
    D3D12_DESCRIPTOR_RANGE ranges[3];
    D3D12_DESCRIPTOR_HEAP_DESC tables = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    struct xs_desc_heap *views = NULL;
    const D3D12_INDIRECT_ARGUMENT_DESC arg = {.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
    const D3D12_COMMAND_SIGNATURE_DESC sd = {sizeof(D3D12_DRAW_ARGUMENTS), 1, &arg};
    D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    struct xs_cmd_sig *sig;
    struct xs_resource *args;
    D3D12_DRAW_ARGUMENTS *records;
    D3D12_COMMAND_QUEUE_DESC qd = {0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {0};
    D3D12_HEAP_PROPERTIES gpu = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1}, rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC image = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 64, .Height = 4,
            .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1},
            .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_RESOURCE_DESC buffer = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 1024, .Height = 1,
            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    D3D12_VIEWPORT vp = {0, 0, 64, 4, 0, 1};
    D3D12_RECT rect = {0, 0, 64, 4};
    D3D12_RESOURCE_BARRIER barrier = {0};
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    const FLOAT zero[4] = {0};
    HMODULE dll = LoadLibraryA("d3d12_xs.dll");
    struct xs_device *device;
    struct xs_root_sig *rs;
    struct xs_cmd_list *list;
    struct xs_pso *pso;
    ID3D12GraphicsCommandList6 *host;
    ID3D12DescriptorHeap *heap;
    ID3D12Resource *target, *readback;
    ID3D12Fence *fence;
    ID3DBlob *blob;
    void *allocator, *queue;
    serialize_fn serialize;
    UINT32 vs[1024];
    UINT i, j, x, y, dynamic;
    BYTE *data;
    HANDLE event;
    FILE *f;

    EXPECT((argc == 3 || (argc == 4 && (!strcmp(argv[3], "--tables") || !strcmp(argv[3], "--full"))))
            && dll && (f = fopen(argv[1], "rb")));
    dynamic = atoi(argv[2]);
    gd.VS.BytecodeLength = fread(vs, 1, sizeof(vs), f);
    EXPECT(feof(f) && gd.VS.BytecodeLength);
    fclose(f);
    gd.VS.pShaderBytecode = vs;
    gd.PS = (D3D12_SHADER_BYTECODE){ps, sizeof(ps)};
    CHECK(((device_fn)GetProcAddress(dll, "D3D12XboxCreateDevice"))(NULL, NULL, IID_XS(Device), (void **)&device));
    CHECK(METHOD(device, 8, queue_fn)(device, &qd, IID_XS(CommandQueue), &queue));
    CHECK(METHOD(device, 9, alloc_fn)(device, 0, IID_XS(CommandAllocator), &allocator));
    CHECK(METHOD(device, 12, list_fn)(device, 0, 0, allocator, NULL, IID_XS(GraphicsCommandList), (void **)&list));
    CHECK(METHOD(device, 36, fence_fn)(device, 0, 0, IID_XS(Fence), (void **)&fence));
    if (argc == 4)
    {
        params[0].Constants.Num32BitValues = !strcmp(argv[3], "--full") ? 4 : 2;
        CHECK(METHOD(device, 14, heap_fn)(device, &tables, IID_XS(DescriptorHeap), (void **)&views));
        root_desc.NumParameters = 4;
        for (i = 0; i < 3; ++i)
        {
            ranges[i] = (D3D12_DESCRIPTOR_RANGE){D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, i, 0, 0};
            params[i + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[i + 1].DescriptorTable = (D3D12_ROOT_DESCRIPTOR_TABLE){1, &ranges[i]};
        }
    }
    EXPECT((serialize = (serialize_fn)GetProcAddress(GetModuleHandleA("wined3d.dll"), "vkd3d_serialize_root_signature")));
    CHECK(serialize(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL));
    CHECK(METHOD(device, 16, root_fn)(device, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), IID_XS(RootSignature), (void **)&rs));
    ID3D10Blob_Release(blob);
    EXPECT(!rs->quad_rs);
    gd.pRootSignature = (ID3D12RootSignature *)rs;
    gd.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
    gd.SampleMask = UINT_MAX;
    gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gd.RasterizerState.DepthClipEnable = TRUE;
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gd.NumRenderTargets = 1;
    gd.RTVFormats[0] = image.Format;
    gd.SampleDesc.Count = 1;
    CHECK(METHOD(device, 10, graphics_fn)(device, &gd, IID_XS(PipelineState), (void **)&pso));
    CHECK(METHOD(device, 41, signature_fn)(device, &sd, NULL, &IID_ID3D12CommandSignature, (void **)&sig));
    CHECK(METHOD(device, 27, committed_fn)(device, &up, 0, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, IID_XS(Resource), (void **)&args));
    CHECK(ID3D12Resource_Map(args->host_res, 0, NULL, (void **)&records));
    for (i = 0; i < 16; ++i) records[i] = (D3D12_DRAW_ARGUMENTS){3, 1, 0, 0};
    ID3D12Resource_Unmap(args->host_res, 0, NULL);
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &gpu, 0, &image,
            D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&target));
    CHECK(ID3D12Device2_CreateCommittedResource(device->host_dev, &rb, 0, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&readback));
    CHECK(ID3D12Device2_CreateDescriptorHeap(device->host_dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap));
    rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
    ID3D12Device2_CreateRenderTargetView(device->host_dev, target, NULL, rtv);
    host = list->host_cl;
    ID3D12GraphicsCommandList6_OMSetRenderTargets(host, 1, &rtv, FALSE, NULL);
    ID3D12GraphicsCommandList6_RSSetViewports(host, 1, &vp);
    ID3D12GraphicsCommandList6_RSSetScissorRects(host, 1, &rect);
    METHOD(list, 20, topology_fn)(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (views) METHOD(list, 32, heaps_fn)(list, 1, (void *const *)&views);
    METHOD(list, 34, bind_fn)(list, rs);
    if (views)
        for (i = 1; i < 4; ++i)
            METHOD(list, 36, table_fn)(list, i, (D3D12_GPU_DESCRIPTOR_HANDLE){
                    (UINT_PTR)(views->shadow_cpu + i * views->xbox_inc)});
    METHOD(list, 25, bind_fn)(list, pso);
    METHOD(list, 38, constant_fn)(list, 0, 0x3f800000, 0);
    for (i = 1; i < 15; ++i) draw(list, i, NULL, NULL);
    EXPECT(!!rs->quad_rs == dynamic);
    if (dynamic) EXPECT((rs->host_rs == rs->quad_rs) == (params[0].Constants.Num32BitValues < 4));
    for (i = 0; i < ARRAYSIZE(pso->quad_variants); ++i)
    {
        struct xs_pso *v = pso->quad_variants[i];
        if ((i == XS_QUAD_MASK_DYNAMIC - 1) != dynamic) { EXPECT(!v); continue; }
        EXPECT(v);
        for (j = 0; j < 5000 && !ReadPointerAcquire((void *const volatile *)&v->host_pso); ++j) Sleep(1);
        EXPECT(v->host_pso);
    }
    ID3D12GraphicsCommandList6_ClearRenderTargetView(host, rtv, zero, 0, NULL);
    for (i = 0; i < 32; ++i)
    {
        rect.left = 4 * (i % 16);
        rect.right = rect.left + 4;
        rect.top = i / 16 * 2;
        rect.bottom = rect.top + 2;
        ID3D12GraphicsCommandList6_RSSetScissorRects(host, 1, &rect);
        if (!(i % 8)) METHOD(list, 38, constant_fn)(list, 0, i & 8 ? 0x3f000000 : 0x3f800000, 0);
        draw(list, i % 16, i < 16 ? NULL : sig, args);
    }
    barrier.Transition.pResource = target;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList6_ResourceBarrier(host, 1, &barrier);
    src.pResource = target;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = readback;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = (D3D12_SUBRESOURCE_FOOTPRINT){image.Format, 64, 4, 1, 256};
    ID3D12GraphicsCommandList6_CopyTextureRegion(host, &dst, 0, 0, 0, &src, NULL);
    CHECK(METHOD(list, 9, close_fn)(list));
    METHOD(queue, 10, submit_fn)(queue, 1, (void **)&list);
    CHECK(METHOD(queue, 16, signal_fn)(queue, fence, 1));
    EXPECT((event = CreateEventW(NULL, FALSE, FALSE, NULL)));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    CloseHandle(event);
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data));
    for (y = 0; y < 4; ++y)
        for (x = 0; x < 64; ++x)
        {
            UINT mask = x / 4, pixel = 2 * (y & 1) + (x & 1);
            UINT expected = mask & (1u << pixel) ? (mask < 8 ? 255 : 128) : 0;
            UINT actual = data[y * 256 + x * 4];

            if (actual != expected)
            {
                fprintf(stderr, "mask %u pixel %u expected %u got %u at %u,%u\n", mask, pixel, expected, actual, x, y);
                return 3;
            }
        }
    ID3D12Resource_Unmap(readback, 0, NULL);
    IUnknown_Release((IUnknown *)list);
    IUnknown_Release((IUnknown *)allocator);
    IUnknown_Release((IUnknown *)pso);
    IUnknown_Release((IUnknown *)args);
    IUnknown_Release((IUnknown *)sig);
    IUnknown_Release((IUnknown *)rs);
    if (views) IUnknown_Release((IUnknown *)views);
    ID3D12DescriptorHeap_Release(heap);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(target);
    ID3D12Fence_Release(fence);
    IUnknown_Release((IUnknown *)queue);
    IUnknown_Release((IUnknown *)device);
    printf("16 direct and indirect quad masks passed, masked PSO count %u\n", dynamic ? 1 : 14);
    return 0;
}

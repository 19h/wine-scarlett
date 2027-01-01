#include "d3d12_xs_private.h"
#include <stdio.h>

DECLSPEC_IMPORT BOOL WINAPI AllocateUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);
DECLSPEC_IMPORT BOOL WINAPI FreeUserPhysicalPages(HANDLE process, ULONG_PTR *count, ULONG_PTR *pages);

#define EXPECT(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define CHECK(expr) do { HRESULT hr = (expr); if (FAILED(hr)) { \
    fprintf(stderr, "line %d: %s returned %#lx\n", __LINE__, #expr, (unsigned long)hr); return 1; } } while (0)
#define GUID_EXPORT(name) ((const GUID *)GetProcAddress(xs, #name))
#define MEMBER(type, field) struct { UINT kind; type value; } field __attribute__((aligned(sizeof(void *))))
#define METHOD(object, slot, type) ((type)(*(void ***)(object))[slot])

typedef HRESULT (WINAPI *device_fn)(void *, void *, REFIID, void **);
typedef HRESULT (CDECL *create_batch_root_fn)(ID3D12Device *, const D3D12_ROOT_SIGNATURE_DESC *,
        ID3D12RootSignature **, UINT *);
typedef HRESULT (CDECL *bind_batch_fn)(ID3D12GraphicsCommandList *, UINT64, UINT64 *);
typedef HRESULT (CDECL *set_view_fn)(ID3D12GraphicsCommandList *, UINT64, UINT, UINT64);
typedef HRESULT (CDECL *get_mesh_address_fn)(ID3D12GraphicsCommandList *, UINT64, UINT *);
typedef HRESULT (WINAPI *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
        ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *root_fn)(void *, UINT, const void *, SIZE_T, REFIID, void **);
typedef HRESULT (WINAPI *allocator_fn)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
typedef HRESULT (WINAPI *heap_fn)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *list_fn)(void *, UINT, D3D12_COMMAND_LIST_TYPE, void *, void *, REFIID, void **);
typedef HRESULT (WINAPI *close_fn)(void *);
typedef HRESULT (WINAPI *signature_fn)(void *, const D3D12_COMMAND_SIGNATURE_DESC *, void *, REFIID, void **);
typedef HRESULT (WINAPI *stream_pso_fn)(void *, const D3D12_PIPELINE_STATE_STREAM_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *committed_fn)(void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
typedef void (WINAPI *set_root_fn)(void *, void *);
typedef void (WINAPI *set_heaps_fn)(void *, UINT, void *const *);
typedef void (WINAPI *set_table_fn)(void *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *create_cbv_fn)(void *, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void (WINAPI *set_constant_fn)(void *, UINT, UINT, UINT);
typedef void (WINAPI *set_constants_fn)(void *, UINT, UINT, const void *, UINT);
typedef void (WINAPI *set_srv_fn)(void *, UINT, UINT64);
typedef void (WINAPI *set_scissor_fn)(void *, UINT, const D3D12_RECT *);
typedef void (WINAPI *indirect_fn)(void *, void *, UINT, void *, UINT64, void *, UINT64);
typedef void (WINAPI *dispatch_mesh_fn)(void *, UINT, UINT, UINT);
typedef HRESULT (WINAPI *guest_queue_fn)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
typedef HRESULT (WINAPI *guest_fence_fn)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);
typedef void (WINAPI *guest_submit_fn)(void *, UINT, void **);
typedef HRESULT (WINAPI *guest_signal_fn)(void *, void *, UINT64);
typedef HRESULT (WINAPI *placed_fn)(void *, UINT64, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);

enum { SPARSE_TILE_BYTES = 65536, SPARSE_MESH_DRAWS = 66 };

struct sparse_mesh_root
{
    struct xs_resource *resource;
    ULONG_PTR frames[2];
    BYTE *data, *alias;
};

static int init_sparse_mesh_root(HMODULE xs, struct xs_device *device, struct sparse_mesh_root *root)
{
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = SPARSE_TILE_BYTES,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ULONG_PTR count = ARRAYSIZE(root->frames);

    EXPECT(AllocateUserPhysicalPages(GetCurrentProcess(), &count, root->frames) && count == ARRAYSIZE(root->frames));
    EXPECT((root->data = VirtualAlloc(NULL, SPARSE_TILE_BYTES, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE)));
    EXPECT((root->alias = VirtualAlloc(NULL, count * SPARSE_TILE_BYTES, MEM_RESERVE, PAGE_READWRITE)));
    EXPECT(MapUserPhysicalPages(root->alias, count, root->frames));
    EXPECT(MapUserPhysicalPages(root->data, 1, root->frames));
    for (unsigned int i = 0; i < count; ++i)
    {
        UINT32 *colour = (UINT32 *)(root->alias + i * SPARSE_TILE_BYTES + 256 + 20);

        colour[0] = 0;
        colour[1] = i ? 0 : 0x3f800000;
        colour[2] = i ? 0x3f800000 : 0;
        colour[3] = 0x3f800000;
    }
    CHECK(METHOD(device, 44, placed_fn)(device, (UINT_PTR)root->data, &desc, D3D12_RESOURCE_STATE_COMMON,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&root->resource));
    EXPECT(root->resource->sparse);
    return 0;
}

static D3D12_SHADER_BYTECODE read_blob(const char *path)
{
    D3D12_SHADER_BYTECODE shader = {0};
    UINT32 *words;
    long length;
    FILE *f;

    if (!(f = fopen(path, "rb"))) return shader;
    if (!fseek(f, 0, SEEK_END) && (length = ftell(f)) > 20 && !(length % 4) && !fseek(f, 0, SEEK_SET)
            && (words = malloc(length)))
    {
        if (fread(words, 1, length, f) == (size_t)length)
            shader = (D3D12_SHADER_BYTECODE){words, length};
        else free(words);
    }
    fclose(f);
    return shader;
}

static D3D12_SHADER_BYTECODE read_shader(const char *path, UINT set)
{
    D3D12_SHADER_BYTECODE shader = read_blob(path);
    UINT32 *words = (UINT32 *)shader.pShaderBytecode;
    SIZE_T length = shader.BytecodeLength / sizeof(*words);

    if (!words) return shader;
    if (words[0] != 0x07230203)
    {
        free(words);
        return (D3D12_SHADER_BYTECODE){0};
    }
    if (set != UINT_MAX)
    {
        words[2] = 0x58534331;
        for (SIZE_T i = 5; i < length; i += words[i] >> 16)
        {
            if (!(words[i] >> 16) || (words[i] >> 16) > length - i) break;
            if (words[i] == 0x00040047 && words[i + 2] == 34 && words[i + 3] == 31)
                words[i + 3] = set;
        }
    }
    return shader;
}

static int time_view_recording(ID3D12GraphicsCommandList6 *list, ID3D12CommandAllocator *allocator,
        ID3D12RootSignature *root, bind_batch_fn bind_batch, set_view_fn set_view,
        ID3D12Resource *records, ID3D12Resource *const *root_buffers)
{
    const UINT batch_count = 64, passes = 128, warmup = 4;
    UINT64 va = ID3D12Resource_GetGPUVirtualAddress(records), views[2];
    LARGE_INTEGER start, end, frequency;
    LONGLONG ticks = 0;
    UINT64 token;

    for (unsigned i = 0; i < ARRAYSIZE(views); ++i)
        views[i] = ID3D12Resource_GetGPUVirtualAddress(root_buffers[i]) + 256;
    EXPECT(QueryPerformanceFrequency(&frequency));
    for (unsigned pass = 0; pass < warmup + passes; ++pass)
    {
        ID3D12GraphicsCommandList6_SetGraphicsRootSignature(list, root);
        QueryPerformanceCounter(&start);
        for (unsigned i = 0; i < batch_count; ++i)
        {
            CHECK(bind_batch((ID3D12GraphicsCommandList *)list, va, &token));
            for (unsigned slot = 0; slot < WINE_D3D12_MESH_BATCH_VIEW_COUNT; ++slot)
                CHECK(set_view((ID3D12GraphicsCommandList *)list, token, slot, views[slot % ARRAYSIZE(views)]));
        }
        CHECK(ID3D12GraphicsCommandList6_Close(list));
        QueryPerformanceCounter(&end);
        if (pass >= warmup) ticks += end.QuadPart - start.QuadPart;
        CHECK(ID3D12CommandAllocator_Reset(allocator));
        CHECK(ID3D12GraphicsCommandList6_Reset(list, allocator, NULL));
    }
    printf("Recorded and closed %u batches of %u views in %.3f ms\n", passes * batch_count,
            WINE_D3D12_MESH_BATCH_VIEW_COUNT, (double)ticks * 1000 / frequency.QuadPart);
    return 0;
}

static ID3D12Device9Vtbl *host_vtable;
static ID3D12RootSignature *paused_root;
static HANDLE compile_entered, compile_continue, compile_returning;
static bool fail_counted_pipeline;

static HRESULT CDECL reject_mesh_address(ID3D12GraphicsCommandList *list, UINT64 va, UINT *record)
{
    return E_INVALIDARG;
}

static HRESULT WINAPI pause_counted_pipeline(ID3D12Device9 *device,
        const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID iid, void **out)
{
    ID3D12RootSignature *root = NULL;
    HRESULT hr;

    if (desc && desc->SizeInBytes >= 2 * sizeof(void *))
        memcpy(&root, (const BYTE *)desc->pPipelineStateSubobjectStream + sizeof(void *), sizeof(root));
    if (root != paused_root) return host_vtable->CreatePipelineState(device, desc, iid, out);

    SetEvent(compile_entered);
    if (WaitForSingleObject(compile_continue, 8000) != WAIT_OBJECT_0)
        hr = E_ABORT;
    else if (fail_counted_pipeline)
        hr = E_FAIL;
    else
        hr = host_vtable->CreatePipelineState(device, desc, iid, out);
    SetEvent(compile_returning);
    return hr;
}

static DWORD WINAPI bind_ordinary_mesh(void *context)
{
    struct xs_cmd_list *list = context;

    METHOD(list, 61, indirect_fn)(list, NULL, 0, NULL, 0, NULL, 0);
    return 0;
}

static int check_mesh_pipeline_readiness(ID3D12Device9 *device, struct xs_cmd_list *list,
        struct xs_pso *pipeline, bool fail)
{
    static ID3D12Device9Vtbl vtable;
    ULONGLONG deadline;
    bool ordinary_ready, entered;
    HANDLE recorder;

    EXPECT((compile_entered = CreateEventW(NULL, TRUE, FALSE, NULL)));
    EXPECT((compile_continue = CreateEventW(NULL, TRUE, FALSE, NULL)));
    EXPECT((compile_returning = CreateEventW(NULL, TRUE, FALSE, NULL)));
    host_vtable = device->lpVtbl;
    vtable = *host_vtable;
    vtable.CreatePipelineState = pause_counted_pipeline;
    paused_root = pipeline->rs->mesh_merge.host_rs;
    fail_counted_pipeline = fail;
    device->lpVtbl = &vtable;
    METHOD(list, 25, set_root_fn)(list, pipeline);
    EXPECT((recorder = CreateThread(NULL, 0, bind_ordinary_mesh, list, 0, NULL)));
    entered = WaitForSingleObject(compile_entered, 8000) == WAIT_OBJECT_0;
    ordinary_ready = entered && WaitForSingleObject(recorder, 1000) == WAIT_OBJECT_0
            && list->bound_host_pso && list->bound_host_pso == pipeline->host_pso && pipeline->indirect_read_only
            && !ReadPointerAcquire((void *const volatile *)&pipeline->mesh_merge_pso);
    if (pipeline->rs->mesh_merge_texel.host_rs)
        ordinary_ready = ordinary_ready && !!ReadPointerAcquire((void *const volatile *)&pipeline->mesh_merge_texel_pso);
    SetEvent(compile_continue);
    EXPECT(WaitForSingleObject(recorder, 5000) == WAIT_OBJECT_0);
    EXPECT(entered && WaitForSingleObject(compile_returning, 5000) == WAIT_OBJECT_0);
    device->lpVtbl = host_vtable;
    EXPECT(ordinary_ready);
    puts("Ordinary mesh pipeline bound while the counted pipeline was held in host creation.");
    if (fail)
    {
        bind_ordinary_mesh(list);
        EXPECT(list->bound_host_pso && list->bound_host_pso == pipeline->host_pso
                && !ReadPointerAcquire((void *const volatile *)&pipeline->mesh_merge_pso));
        puts("Ordinary mesh pipeline remained available after counted pipeline creation failed.");
    }
    else
    {
        deadline = GetTickCount64() + 5000;
        while (!ReadPointerAcquire((void *const volatile *)&pipeline->mesh_merge_pso) && GetTickCount64() < deadline)
            Sleep(1);
        EXPECT(ReadPointerAcquire((void *const volatile *)&pipeline->mesh_merge_pso));
        puts("Published the counted mesh pipeline after releasing host creation.");
    }
    CloseHandle(recorder);
    CloseHandle(compile_entered);
    CloseHandle(compile_continue);
    CloseHandle(compile_returning);
    return 0;
}

/* Exercise the Scarlett command-list slots with a mock domain PSO. A
 * descriptor-free host shader pair also checks for actual raster output.
 * The closed list must read the current source on every submission. */
#define DOMAIN_RECORDS 75
static UINT domain_offset(UINT i)
{
    return i < 70 ? 260 + 32 * i : 65536 - 12 - (DOMAIN_RECORDS - i - 1) * 32;
}

static int record_domain(struct xs_cmd_list *cl, struct xs_pso *pso, struct xs_cmd_sig *sig,
        struct xs_resource *records, ID3D12Resource *readback, UINT *offsets, bool batch)
{
    typedef UINT32 (WINAPI *barrier_fn)(void *, UINT, const D3D12_RESOURCE_BARRIER *);
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    UINT groups = 0, i;

    pso->domain_mesh_1d = true;
    METHOD(cl, 25, set_root_fn)(cl, pso);
    for (i = 0; i < DOMAIN_RECORDS; ++i)
    {
        UINT64 old = cl->indirect_scratch_used;

        if (i == 67) METHOD(cl, 26, barrier_fn)(cl, 0, NULL);
        pso->indirect_read_only = i != 68;
        METHOD(cl, 61, indirect_fn)(cl, sig, 1, records, domain_offset(i), NULL, 0);
        EXPECT(cl->indirect_scratch);
        if (old != cl->indirect_scratch_used)
        {
            offsets[i] = old;
            ++groups;
        }
        else
        {
            EXPECT(batch && cl->ei_batch.jobs > 1);
            offsets[i] = cl->ei_batch.scratch_offset + XS_INDIRECT_BATCH_STRIDE * (cl->ei_batch.jobs - 1);
        }
    }
    METHOD(cl, 26, barrier_fn)(cl, 0, NULL);
    EXPECT(!cl->ei_batch.table);
    /* Full group, remainder, barrier, writer, single, distant tail. */
    EXPECT(groups == (batch ? 6 : DOMAIN_RECORDS));
    EXPECT(cl->dev->ei_clamped[3] == groups);
    EXPECT(cl->indirect_scratch_used <= 65536 - 512);
    barrier.Transition.pResource = cl->indirect_scratch;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &barrier);
    ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, readback, 512, cl->indirect_scratch, 0, cl->indirect_scratch_used);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &barrier);
    printf("Domain calls %u groups %u\n", DOMAIN_RECORDS, groups);
    return 0;
}

int main(int argc, char **argv)
{
    const UINT32 colours[] = {0xff0000ff, 0xff00ff00, 0xffff0000};
    const D3D12_STATIC_SAMPLER_DESC sampler = {D3D12_FILTER_MIN_MAG_MIP_POINT,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        0.0f, 1, D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK,
        0.0f, 1000.0f, 0, 0, D3D12_SHADER_VISIBILITY_PIXEL};
    const D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1};
    const D3D12_ROOT_PARAMETER params[] = {{.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = {0, 0, 2}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &range}}};
    static const UINT indices[] = {0, 1, 3, 5, 7, 2, 2, 4, 6, 9, 10};
    const bool irregular = argc == 6 && !strcmp(argv[3], "--guest-strides");
    const bool two_sources = argc == 6 && !strcmp(argv[3], "--guest-two-sources");
    const bool wide = two_sources || (argc == 6 && !strcmp(argv[3], "--guest-wide"));
    const bool unique = argc == 6 && !strcmp(argv[3], "--guest-unique-views");
    const bool full = irregular || wide || unique || (argc == 6 && !strcmp(argv[3], "--guest-full"));
    const unsigned full_draws = irregular ? ARRAY_SIZE(indices) : wide ? 257 : 65;
    const bool paged_split = argc == 6 && !strcmp(argv[3], "--guest-paged-table-split");
    const bool paged = paged_split || (argc == 6 && !strcmp(argv[3], "--guest-paged-table"));
    const bool table = paged || (argc == 6 && !strcmp(argv[3], "--guest-table"));
    const bool fallback = table || (argc == 6 && !strcmp(argv[3], "--guest-fallback"));
    const bool time_rate = argc == 6 && !strcmp(argv[3], "--time-guest-rate");
    const bool short_fence_control = argc == 6 && !strcmp(argv[3], "--time-guest-short-fence-control");
    const bool short_fence = short_fence_control || (argc == 6 && !strcmp(argv[3], "--time-guest-short-fence"));
    const bool offset_fence = argc == 6 && !strcmp(argv[3], "--time-guest-offset-fence");
    const bool time_fence = short_fence || offset_fence;
    const bool time_offsets = offset_fence || (argc == 6 && !strcmp(argv[3], "--time-guest-offset-views"));
    const bool shared_oob = argc == 6 && !strcmp(argv[3], "--guest-offset-view-oob");
    const bool null_root = argc == 6 && !strcmp(argv[3], "--guest-null-root");
    const bool reject_address = argc == 6 && !strcmp(argv[3], "--guest-address-fallback");
    const bool ssbo = argc == 6 && !strcmp(argv[3], "--guest-ssbo");
    const bool sparse_control = argc == 8 && !strcmp(argv[3], "--guest-sparse-mix-control");
    const bool sparse_mix = sparse_control || (argc == 8 && !strcmp(argv[3], "--guest-sparse-mix"));
    const bool shared_view = shared_oob || (argc == 6 && !strcmp(argv[3], "--guest-offset-views"));
    const bool short_control = short_fence_control || (argc == 6 && !strcmp(argv[3], "--time-guest-short-control"));
    const bool short_groups = short_control || short_fence || (argc == 6 && !strcmp(argv[3], "--time-guest-short-groups"));
    const bool time_guest = time_rate || time_offsets || short_groups || (argc == 6 && !strcmp(argv[3], "--time-guest"));
    const bool forward_rate = argc == 6 && !strcmp(argv[3], "--guest-rate-forward");
    const bool default_rate = time_rate || forward_rate || (argc == 6 && !strcmp(argv[3], "--guest-rate-default"));
    const bool coarse_rate = argc == 6 && !strcmp(argv[3], "--guest-rate-coarse");
    const bool rate_combiner = argc == 6 && !strcmp(argv[3], "--guest-rate-combiner");
    const bool domain_batch = argc == 4 && !strcmp(argv[3], "--domain-batch");
    const bool domain = domain_batch || (argc == 4 && !strcmp(argv[3], "--domain-control"));
    const bool guest = domain || full || fallback || time_guest || shared_view || null_root || reject_address || sparse_mix || ssbo
            || default_rate || coarse_rate || rate_combiner
            || (argc == 6 && (!strcmp(argv[3], "--guest") || !strcmp(argv[3], "--guest-split")
            || !strcmp(argv[3], "--guest-control")));
    const bool split = paged_split || (guest && !strcmp(argv[3], "--guest-split"));
    const bool control = domain || short_control || (guest && !strcmp(argv[3], "--guest-control"));
    const bool fail_pipeline = argc == 5 && !strcmp(argv[4], "--materialize-fallback");
    const bool address_pipeline = argc == 5 && !strcmp(argv[4], "--materialize-address");
    const bool captured = address_pipeline || fail_pipeline || (argc == 5 && !strcmp(argv[4], "--materialize"));
    const bool translated = guest || (argc == 4 && !strcmp(argv[3], "--translated"));
    const bool unsupported = argc == 4 && !strcmp(argv[3], "--unsupported");
    const bool time_views = argc == 4 && !strcmp(argv[3], "--time-views");
    const D3D12_ROOT_SIGNATURE_DESC sig = {translated && !domain ? ARRAYSIZE(params) - !table : 0, params, !domain, &sampler};
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    const D3D12_INDIRECT_ARGUMENT_DESC mesh_arg = {.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH};
    const D3D12_COMMAND_SIGNATURE_DESC indirect_desc = {12, 1, &mesh_arg};
    const GUID signature_iid = {0xc36a797c, 0xec80, 0x4f0a, {0x89, 0x85, 0xa7, 0xb2, 0x47, 0x50, 0x82, 0xd1}};
    const D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES gpu = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
    const D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC buffer = {D3D12_RESOURCE_DIMENSION_BUFFER, 0,
        domain ? 65536 : time_offsets ? 32768 : wide ? 8192 : sparse_mix ? 4096 : full || time_guest ? 2048 : 1024,
        1, 1, 1, 0, {1, 0},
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
    const D3D12_RECT rect = {0, 0, 4, 2}, half = {2, 0, 4, 1}, bottom = {2, 1, 4, 2};
    const FLOAT zero[4] = {0};
    D3D12_RESOURCE_BARRIER transition = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {NULL, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    D3D12_TEXTURE_COPY_LOCATION src = {.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst = {.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
        .PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 2, 1, 256}};
    HMODULE xs = LoadLibraryA("d3d12_xs.dll"), backend;
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    struct xs_device *scarlett;
    struct xs_root_sig *guest_root = NULL;
    struct xs_pso guest_pso = {.is_mesh = true, .indirect_read_only = true};
    struct xs_cmd_alloc *guest_allocator;
    struct xs_cmd_list *guest_list = NULL;
    struct xs_cmd_queue *guest_queue = NULL;
    struct sparse_mesh_root sparse_root = {0};
    struct xs_desc_heap *guest_heap = NULL;
    struct xs_cmd_sig *guest_indirect;
    struct xs_resource *guest_records, *alternate_records = NULL, *guest_buffers[2];
    struct xs_resource *unique_buffers[WINE_D3D12_MESH_BATCH_VIEW_COUNT + 1];
    ID3D12Device2 *device;
    ID3D12RootSignature *root;
    ID3D12PipelineState *pso;
    ID3D12CommandQueue *queue = NULL;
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
    D3D12_GPU_DESCRIPTOR_HANDLE tables[ARRAYSIZE(colours)];
    UINT64 va, token, replacement;
    UINT set, last_count = 0;
    UINT32 *words, *mapped, *alternate_mapped = NULL, *published_count = NULL;
    static const UINT32 domain_args[][3] = {{1,0,0}, {0,0,0}, {3,0,1}, {2,3,0}, {1,2,1}, {0,1,1}, {2,1,3}, {65536,0,0}, {2,0,0}};
    UINT domain_offsets[DOMAIN_RECORDS];
    bool rate_boundary, source_pinned = false;
    get_mesh_address_fn get_mesh_address;

    EXPECT((argc == 3 || translated || unsupported || captured || time_views) && xs && event);
    CHECK(((device_fn)GetProcAddress(xs, "D3D12XboxCreateDevice"))(
            NULL, NULL, GUID_EXPORT(IID_ID3D12Device), (void **)&scarlett));
    device = scarlett->host_dev;
    get_mesh_address = scarlett->get_mesh_address;
    /* Exercise forwarding when the capability check did not establish
     * that the host lacks variable-rate shading. */
    if (forward_rate) scarlett->host_vrs_unsupported = false;
    rate_boundary = coarse_rate || rate_combiner || (default_rate && !scarlett->host_vrs_unsupported);
    if (captured)
    {
        const D3D12_SHADER_BYTECODE root_blob = read_blob(argv[1]);
        struct xs_pso *pipeline;

        stream.mesh.kind = 24; /* Scarlett mesh subobject */
        stream.mesh.value = read_blob(argv[2]);
        stream.pixel.value = read_blob(argv[3]);
        stream.blend.value.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        EXPECT(root_blob.pShaderBytecode && stream.mesh.value.pShaderBytecode && stream.pixel.value.pShaderBytecode);
        CHECK(METHOD(scarlett, 16, root_fn)(scarlett, 0, root_blob.pShaderBytecode, root_blob.BytecodeLength,
                GUID_EXPORT(IID_ID3D12RootSignature), (void **)&guest_root));
        EXPECT(guest_root->mesh_merge.host_rs);
        if (address_pipeline) EXPECT(guest_root->mesh_merge.addresses);
        stream.root.value = (ID3D12RootSignature *)guest_root;
        CHECK(METHOD(scarlett, 86, stream_pso_fn)(scarlett, &stream_desc, GUID_EXPORT(IID_ID3D12PipelineState),
                (void **)&pipeline));
        CHECK(METHOD(scarlett, 9, allocator_fn)(scarlett, 0, GUID_EXPORT(IID_ID3D12CommandAllocator),
                (void **)&guest_allocator));
        CHECK(METHOD(scarlett, 12, list_fn)(scarlett, 0, 0, guest_allocator, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&guest_list));
        return check_mesh_pipeline_readiness((ID3D12Device9 *)device, guest_list, pipeline, fail_pipeline);
    }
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
    stream.blend.value.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (guest)
    {
        ID3DBlob *blob;
        serialize_fn serialize = (void *)GetProcAddress(GetModuleHandleA("d3d12.dll"), "D3D12SerializeRootSignature");

        EXPECT(serialize);
        CHECK(serialize(&sig, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, NULL));
        CHECK(METHOD(scarlett, 16, root_fn)(scarlett, 0, ID3D10Blob_GetBufferPointer(blob),
                ID3D10Blob_GetBufferSize(blob), GUID_EXPORT(IID_ID3D12RootSignature), (void **)&guest_root));
        ID3D10Blob_Release(blob);
        guest_pso.dev = scarlett;
        guest_pso.rs = guest_root;
        EXPECT(!!guest_root->mesh_merge.host_rs == !control);
        if (reject_address || ssbo) EXPECT(guest_root->mesh_merge.addresses && get_mesh_address);
        if (ssbo) EXPECT(guest_root->ssbo_root_srv && !guest_root->mesh_merge_texel.host_rs);
        if (sparse_mix) EXPECT(guest_root->mesh_merge.addresses && guest_root->mesh_merge_texel.host_rs);
    }
    if (!control)
    {
        if (guest)
        {
            root = guest_root->mesh_merge.host_rs;
            set = guest_root->mesh_merge.descriptor_set;
        }
        else CHECK(create_batch_root((ID3D12Device *)device, &sig, &root, &set));
        stream.root.value = root;
        stream.mesh.value = read_shader(argv[1], set);
        stream.pixel.value = read_shader(argv[2], set);
        EXPECT(stream.mesh.value.pShaderBytecode && stream.pixel.value.pShaderBytecode);
        CHECK(ID3D12Device2_CreatePipelineState(device, &stream_desc, GUID_EXPORT(IID_ID3D12PipelineState), (void **)&pso));
    }
    if (guest)
    {
        if (!control) guest_pso.mesh_merge_pso = pso;
        if (sparse_mix && !sparse_control)
        {
            stream.root.value = guest_root->mesh_merge_texel.host_rs;
            set = guest_root->mesh_merge_texel.descriptor_set;
            stream.mesh.value = read_shader(argv[6], set);
            stream.pixel.value = read_shader(argv[7], set);
            EXPECT(stream.mesh.value.pShaderBytecode && stream.pixel.value.pShaderBytecode);
            CHECK(ID3D12Device2_CreatePipelineState(device, &stream_desc, GUID_EXPORT(IID_ID3D12PipelineState),
                    (void **)&guest_pso.mesh_merge_texel_pso));
        }
        stream.root.value = guest_root->host_rs;
        stream.mesh.value = domain ? read_blob(argv[1]) : read_shader(argv[4], UINT_MAX);
        stream.pixel.value = domain ? read_blob(argv[2]) : read_shader(argv[5], UINT_MAX);
        EXPECT(stream.mesh.value.pShaderBytecode && stream.pixel.value.pShaderBytecode);
        if (table) ((UINT32 *)stream.pixel.value.pShaderBytecode)[2] = WINE_D3D12_SCARLETT_SPIRV_GENERATOR;
        CHECK(ID3D12Device2_CreatePipelineState(device, &stream_desc, GUID_EXPORT(IID_ID3D12PipelineState), (void **)&pso));
        guest_pso.host_pso = pso;
    }
    if (sparse_mix)
    {
        CHECK(METHOD(scarlett, 8, guest_queue_fn)(scarlett, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue),
                (void **)&guest_queue));
        CHECK(METHOD(scarlett, 36, guest_fence_fn)(scarlett, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
        if (init_sparse_mesh_root(xs, scarlett, &sparse_root)) return 1;
    }
    else
    {
        CHECK(ID3D12Device2_CreateCommandQueue(device, &queue_desc, GUID_EXPORT(IID_ID3D12CommandQueue), (void **)&queue));
        CHECK(ID3D12Device2_CreateFence(device, 0, 0, GUID_EXPORT(IID_ID3D12Fence), (void **)&fence));
    }
    if (guest)
    {
        CHECK(METHOD(scarlett, 9, allocator_fn)(scarlett, 0, GUID_EXPORT(IID_ID3D12CommandAllocator),
                (void **)&guest_allocator));
        CHECK(METHOD(scarlett, 12, list_fn)(scarlett, 0, 0, guest_allocator, NULL,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&guest_list));
        list = guest_list->host_cl;
        allocator = guest_allocator->host_alloc;
        CHECK(METHOD(scarlett, 27, committed_fn)(scarlett, &up, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&guest_records));
        records = guest_records->host_res;
        if (two_sources)
        {
            CHECK(METHOD(scarlett, 27, committed_fn)(scarlett, &up, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&alternate_records));
            CHECK(ID3D12Resource_Map(alternate_records->host_res, 0, NULL, (void **)&alternate_mapped));
            memset(alternate_mapped, 0, buffer.Width);
        }
        CHECK(METHOD(scarlett, 41, signature_fn)(scarlett, &indirect_desc, NULL, &signature_iid, (void **)&guest_indirect));
    }
    else
    {
        CHECK(ID3D12Device2_CreateCommandAllocator(device, 0, GUID_EXPORT(IID_ID3D12CommandAllocator), (void **)&allocator));
        CHECK(ID3D12Device2_CreateCommandList(device, 0, 0, allocator, pso,
                GUID_EXPORT(IID_ID3D12GraphicsCommandList), (void **)&list));
        CHECK(ID3D12Device2_CreateCommittedResource(device, &up, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&records));
    }
    CHECK(ID3D12Device2_CreateCommittedResource(device, &gpu, 0, &image, D3D12_RESOURCE_STATE_RENDER_TARGET,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&target));
    CHECK(ID3D12Device2_CreateCommittedResource(device, &rb, 0, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&readback));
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
    if (full)
    {
        /* Activate the records on either side of the final group boundary. */
        for (unsigned i = 1; i < full_draws; ++i)
        {
            UINT32 *source = two_sources && (i & 1) ? alternate_mapped : mapped;

            source[64 + 6 * i] = i >= full_draws - 2;
            source[65 + 6 * i] = source[66 + 6 * i] = 1;
        }
    }
    else
    {
        mapped[70] = mapped[71] = mapped[72] = 1;
        mapped[128] = 1;
    }
    if (time_fence)
        for (unsigned i = 0; i < WINE_D3D12_MESH_BATCH_VIEW_COUNT; ++i)
            mapped[64 + 6 * i] = mapped[65 + 6 * i] = mapped[66 + 6 * i] = 1;
    if (sparse_mix)
        for (unsigned int i = 0; i < SPARSE_MESH_DRAWS; ++i)
            mapped[64 + 6 * i] = mapped[65 + 6 * i] = mapped[66 + 6 * i] = 1;
    if (table) mapped[76] = mapped[77] = mapped[78] = 1;
    for (unsigned i = 0; i < 2; ++i)
    {
        if (guest)
        {
            CHECK(METHOD(scarlett, 27, committed_fn)(scarlett, &up, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&guest_buffers[i]));
            root_buffers[i] = guest_buffers[i]->host_res;
        }
        else CHECK(ID3D12Device2_CreateCommittedResource(device, &up, 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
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
        if ((full && i == 1) || (fallback && !i))
        {
            words[73] = words[74] = 0;
            words[75] = words[76] = 0x3f800000;
        }
        ID3D12Resource_Unmap(root_buffers[i], 0, NULL);
    }
    if (ssbo)
    {
        UINT64 base = ID3D12Resource_GetGPUVirtualAddress(root_buffers[0]);
        UINT record[WINE_D3D12_MESH_BATCH_ADDRESS_DWORDS];
        ID3D12GraphicsCommandList *host = (ID3D12GraphicsCommandList *)list;

        CHECK(get_mesh_address(host, base + 256, record));
        EXPECT((record[0] || record[1]) && record[2] == (buffer.Width - 256) / 4);
        EXPECT(get_mesh_address(host, base + 260, record) == E_INVALIDARG);
        CHECK(get_mesh_address(host, 0, record));
        EXPECT(!record[0] && !record[1] && !record[2]);
    }
    if (time_views) return time_view_recording(list, allocator, root, bind_batch, set_view, records, root_buffers);
    if (shared_view)
    {
        CHECK(ID3D12Resource_Map(root_buffers[0], 0, NULL, (void **)&words));
        words[133] = words[135] = 0;
        words[134] = words[136] = 0x3f800000;
        ID3D12Resource_Unmap(root_buffers[0], 0, NULL);
    }
    if (unique)
    {
        D3D12_RESOURCE_DESC view_buffer = buffer;

        view_buffer.Width = 512;
        EXPECT(full_draws == ARRAYSIZE(unique_buffers));
        for (unsigned i = 0; i < full_draws; ++i)
        {
            CHECK(METHOD(scarlett, 27, committed_fn)(scarlett, &up, 0, &view_buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                    NULL, GUID_EXPORT(IID_ID3D12Resource), (void **)&unique_buffers[i]));
            CHECK(ID3D12Resource_Map(unique_buffers[i]->host_res, 0, NULL, (void **)&words));
            for (unsigned component = 0; component < 3; ++component)
            {
                UINT32 *colour = &words[65 + 4 * component];

                memset(colour, 0, 3 * sizeof(*colour));
                colour[component] = colour[3] = 0x3f800000;
            }
            ID3D12Resource_Unmap(unique_buffers[i]->host_res, 0, NULL);
        }
    }
    if (table)
    {
        const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                paged ? XS_DESC_HEAP_HOST_MAX + 1 : 16,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};

        CHECK(METHOD(scarlett, 14, heap_fn)(scarlett, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&guest_heap));
        EXPECT(!!guest_heap->ring_pt == paged);
        CHECK(ID3D12Resource_Map(root_buffers[0], 0, NULL, (void **)&words));
        for (unsigned i = 0; i < ARRAYSIZE(colours); ++i)
        {
            unsigned index = paged ? XS_DESC_RING_BASE + ((2 - i) << XS_DESC_PAGE_SHIFT) + 1 : 1 + 4 * i;
            D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = {guest_buffers[0]->xbox_va + 256 * i, 256};
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = {(UINT_PTR)(guest_heap->shadow_cpu + index * guest_heap->xbox_inc)};

            words[64 * i] = colours[i];
            METHOD(scarlett, 17, create_cbv_fn)(scarlett, &cbv, cpu);
            tables[i].ptr = cpu.ptr;
        }
        ID3D12Resource_Unmap(root_buffers[0], 0, NULL);
        METHOD(guest_list, 32, set_heaps_fn)(guest_list, 1, (void *const *)&guest_heap);
    }
    CHECK(ID3D12Device2_CreateDescriptorHeap(device, &heap_desc, GUID_EXPORT(IID_ID3D12DescriptorHeap), (void **)&rtv_heap));
    CHECK(ID3D12Device2_CreateCommandSignature(device, &indirect_desc, NULL,
            &signature_iid, (void **)&indirect));
    rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(rtv_heap, &rtv);
    ID3D12Device2_CreateRenderTargetView(device, target, NULL, rtv);
    if (guest) METHOD(guest_list, 34, set_root_fn)(guest_list, guest_root);
    else ID3D12GraphicsCommandList6_SetGraphicsRootSignature(list, root);
    ID3D12GraphicsCommandList6_RSSetViewports(list, 1, &viewport);
    ID3D12GraphicsCommandList6_RSSetScissorRects(list, 1, &rect);
    ID3D12GraphicsCommandList6_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
    ID3D12GraphicsCommandList6_ClearRenderTargetView(list, rtv, zero, 0, NULL);
    va = ID3D12Resource_GetGPUVirtualAddress(records);
    if (domain)
    {
        if (record_domain(guest_list, &guest_pso, guest_indirect, guest_records, readback, domain_offsets, domain_batch))
            return 1;
    }
    else if (guest)
    {
        static const UINT32 constants[][2] = {{0, 4}, {1, 20}, {1, 36}};
        static const UINT32 out_of_bounds[] = {1, 512};
        typedef void (WINAPI *set_rate_fn)(void *, D3D12_SHADING_RATE, const D3D12_SHADING_RATE_COMBINER *);
        UINT (CDECL *query_draw_limit)(ID3D12Device *);
        const D3D12_SHADING_RATE_COMBINER combiners[] = {D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
                rate_combiner ? D3D12_SHADING_RATE_COMBINER_MAX : D3D12_SHADING_RATE_COMBINER_PASSTHROUGH};
        const unsigned warmup = 8 * WINE_D3D12_MESH_BATCH_VIEW_COUNT;
        const unsigned timed = (time_rate || time_fence ? 32 : 256) * WINE_D3D12_MESH_BATCH_VIEW_COUNT;
        const unsigned draws = time_guest ? warmup + timed : full ? full_draws : sparse_mix ? SPARSE_MESH_DRAWS : 2;
        unsigned limit = WINE_D3D12_MESH_BATCH_VIEW_COUNT, group_size, full_groups;
        LARGE_INTEGER start, end, frequency;

        query_draw_limit = (void *)GetProcAddress(backend, "vkd3d_get_mesh_batch_draw_limit");
        if ((guest_root->mesh_merge.addresses || (guest_root->mesh_merge.shared_srv && !unique)) && query_draw_limit)
            limit = min(XS_INDIRECT_BATCH_RECORDS, query_draw_limit((ID3D12Device *)device));
        EXPECT(limit);
        group_size = rate_boundary ? 1 : short_groups ? 4 : limit;
        full_groups = (full_draws + limit - 1) / limit;
        METHOD(guest_list, 25, set_root_fn)(guest_list, &guest_pso);
        if (time_guest) EXPECT(QueryPerformanceFrequency(&frequency));
        for (unsigned i = 0; i < draws; ++i)
        {
            bool sparse_draw = sparse_mix && i && i < draws - 1;
            unsigned colour = full ? (i == full_draws - 1 ? 2 : i == full_draws - 2 ? 1 : 0)
                    : sparse_mix ? sparse_draw : (i & 1);
            unsigned arg = time_guest ? i % WINE_D3D12_MESH_BATCH_VIEW_COUNT : irregular ? indices[i] : i;

            if (time_guest && i == warmup) QueryPerformanceCounter(&start);
            if (split && i) METHOD(guest_list, 22, set_scissor_fn)(guest_list, 1, &half);
            if (short_groups && !(i % group_size))
                METHOD(guest_list, 22, set_scissor_fn)(guest_list, 1, (i / group_size) % 2 ? &half : &rect);
            if (default_rate || coarse_rate || rate_combiner)
                METHOD(guest_list, 126, set_rate_fn)(guest_list, coarse_rate ? D3D12_SHADING_RATE_2X2 : D3D12_SHADING_RATE_1X1,
                        i & 1 ? combiners : NULL);
            METHOD(guest_list, 40, set_constants_fn)(guest_list, 1, 2,
                    shared_oob && colour == 1 ? out_of_bounds : constants[colour], 0);
            METHOD(guest_list, 44, set_srv_fn)(guest_list, 0,
                    null_root && colour == 1 ? 0
                    : sparse_draw ? sparse_root.resource->xbox_va + 256
                    : unique ? unique_buffers[i]->xbox_va + 256
                    : time_offsets ? guest_buffers[0]->xbox_va + 256 * (arg + 1)
                    : shared_view ? guest_buffers[0]->xbox_va + 256 * (colour + 1)
                    : guest_buffers[!!colour]->xbox_va + 256);
            if (table) METHOD(guest_list, 36, set_table_fn)(guest_list, 2, tables[colour]);
            if (reject_address && i == 1)
            {
                EXPECT((published_count = guest_list->mesh_merge.count));
                scarlett->get_mesh_address = reject_mesh_address;
            }
            METHOD(guest_list, 61, indirect_fn)(guest_list, guest_indirect, 1,
                    two_sources && (i & 1) ? alternate_records : guest_records, 256 + arg * 24, NULL, 0);
            if (reject_address) scarlett->get_mesh_address = get_mesh_address;
            if (sparse_mix)
                EXPECT(guest_list->gfx_counted_root == (sparse_draw
                        ? sparse_control ? NULL : guest_root->mesh_merge_texel.host_rs : guest_root->mesh_merge.host_rs));
        }
        if (time_guest)
        {
            CHECK(METHOD(guest_list, 9, close_fn)(guest_list));
            QueryPerformanceCounter(&end);
            if (short_control)
            {
                EXPECT(!guest_list->mesh_merge_runs && !guest_list->mesh_merge_appended && !scarlett->ei_clamped[3]);
            }
            else
            {
                EXPECT(guest_list->mesh_merge_runs >= (draws + group_size - 1) / group_size);
                if (rate_boundary || short_groups) EXPECT(guest_list->mesh_merge_runs == draws / group_size);
                EXPECT(guest_list->mesh_merge_appended == draws - guest_list->mesh_merge_runs);
            }
            printf("Recorded and closed %u guest mesh draws in %.3f ms (%u batches including warmup)\n", timed,
                    (double)(end.QuadPart - start.QuadPart) * 1000 / frequency.QuadPart, guest_list->mesh_merge_runs);
            if (time_fence)
            {
                HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);

                EXPECT(done);
                for (unsigned i = 1; i <= 5; ++i)
                {
                    QueryPerformanceCounter(&start);
                    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list);
                    CHECK(ID3D12CommandQueue_Signal(queue, fence, i));
                    CHECK(ID3D12Fence_SetEventOnCompletion(fence, i, done));
                    EXPECT(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
                    QueryPerformanceCounter(&end);
                    printf("Submitted %u mesh draws through fence %u in %.3f ms\n", draws, i,
                            (double)(end.QuadPart - start.QuadPart) * 1000 / frequency.QuadPart);
                }
                CloseHandle(done);
            }
            return 0;
        }
        printf("Scarlett recorded %u %s draws and %u appends\n", guest_list->mesh_merge_runs,
                scarlett->mesh_merge_direct ? "direct" : "counted", guest_list->mesh_merge_appended);
        if (sparse_mix)
        {
            EXPECT(guest_list->mesh_merge_runs == (sparse_control ? 2 : 3));
            EXPECT(guest_list->mesh_merge_appended == (sparse_control ? 0 : SPARSE_MESH_DRAWS - 3));
        }
        else if (irregular)
        {
            /* 0,1 | 3,5,7 | 2 | 2,4,6 | 9,10. The guest signature's stride is 12. */
            EXPECT(scarlett->mesh_merge_direct && guest_list->mesh_merge_runs == 5);
            EXPECT(guest_list->mesh_merge_appended == full_draws - 5);
        }
        else if (two_sources)
        {
            if (scarlett->mesh_merge_direct) EXPECT(guest_list->mesh_merge_runs == full_draws);
            EXPECT(guest_list->mesh_merge_runs >= full_groups);
            EXPECT(guest_list->mesh_merge_runs + guest_list->mesh_merge_appended == full_draws);
        }
        else
        {
            EXPECT(guest_list->mesh_merge_runs == (control ? 0 : full ? full_groups : split || rate_boundary ? 2 : 1));
            EXPECT(guest_list->mesh_merge_appended == (full ? full_draws - full_groups
                    : (!control && !split && !rate_boundary && !reject_address)));
        }
        if (wide) printf("%ld clamp passes served %u counted mesh draws\n", scarlett->ei_clamped[3], full_draws);
        if (reject_address) EXPECT(!guest_list->mesh_merge.count && !guest_list->gfx_roots_clobbered);
        else if (!control) EXPECT((published_count = guest_list->mesh_merge.count));
        last_count = irregular ? 2 : full ? (full_draws - 1) % limit + 1
                : split || rate_boundary || reject_address || sparse_mix ? 1 : 2;
        if (two_sources)
        {
            /* The second source may start a new clamp table at any draw.
             * Address records do not consume per-draw texel view slots. */
            last_count = guest_list->mesh_merge.draws;
            EXPECT(last_count && last_count <= limit);
        }
        if (fallback)
        {
            METHOD(guest_list, 34, set_root_fn)(guest_list, guest_root);
            METHOD(guest_list, 38, set_constant_fn)(guest_list, 1, 1, 0);
            METHOD(guest_list, 38, set_constant_fn)(guest_list, 1, 36, 1);
            METHOD(guest_list, 44, set_srv_fn)(guest_list, 0, guest_buffers[0]->xbox_va + 256);
            if (table)
            {
                METHOD(guest_list, 36, set_table_fn)(guest_list, 2, tables[2]);
                METHOD(guest_list, 22, set_scissor_fn)(guest_list, 1, &bottom);
                METHOD(guest_list, 61, indirect_fn)(guest_list, guest_indirect, 2, guest_records, 304, NULL, 0);
            }
            else METHOD(guest_list, 129, dispatch_mesh_fn)(guest_list, 1, 1, 1);
            EXPECT(!guest_list->mesh_merge.count && !guest_list->gfx_roots_clobbered);
            if (paged) EXPECT(guest_heap->ring_pt[XS_DESC_RING_PAGE0 + 2] != XS_DESC_RING_PAGE0 + 2);
        }
        if (scarlett->mesh_merge_direct)
        {
            typedef UINT32 (WINAPI *barrier_fn)(void *, UINT, const D3D12_RESOURCE_BARRIER *);

            /* End the guest run before using the underlying host list for readback. */
            METHOD(guest_list, 26, barrier_fn)(guest_list, 0, NULL);
            EXPECT(!guest_list->mesh_merge.count && !guest_list->indirect_scratch && !scarlett->ei_clamped[3]);
        }
        else
        {
            transition.Transition.pResource = guest_list->indirect_scratch;
            transition.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            transition.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
            ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &transition);
            guest_list->indirect_scratch_state = transition.Transition.StateAfter;
            ID3D12GraphicsCommandList6_CopyBufferRegion(list, readback, 512, guest_list->indirect_scratch, 0, 64);
            transition.Transition.Subresource = 0;
        }
        transition.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    else
    {
        CHECK(bind_batch((ID3D12GraphicsCommandList *)list, va, &token));
        ID3D12GraphicsCommandList6_ExecuteIndirect(list, indirect, 3, records, 256, records, 512);
        CHECK(set_view((ID3D12GraphicsCommandList *)list, token, 2, va));
        EXPECT(bind_batch((ID3D12GraphicsCommandList *)list, va + 1, &replacement) == E_INVALIDARG && !replacement);
        for (unsigned i = 0; i < 2; ++i)
            CHECK(set_view((ID3D12GraphicsCommandList *)list, token, 2 * i,
                    ID3D12Resource_GetGPUVirtualAddress(root_buffers[i]) + 256));
        EXPECT(set_view((ID3D12GraphicsCommandList *)list, token, 64, va) == E_INVALIDARG);
        EXPECT(set_view((ID3D12GraphicsCommandList *)list, token, 1, va + 1) == E_INVALIDARG);
        for (unsigned i = 0; i < 17; ++i)
            CHECK(bind_batch((ID3D12GraphicsCommandList *)list, va, &replacement));
        EXPECT(replacement != token);
        EXPECT(set_view((ID3D12GraphicsCommandList *)list, token, 0, va) == E_INVALIDARG);
    }
    transition.Transition.pResource = target;
    ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &transition);
    src.pResource = target;
    dst.pResource = readback;
    ID3D12GraphicsCommandList6_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    transition.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    transition.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ID3D12GraphicsCommandList6_ResourceBarrier(list, 1, &transition);
    if (guest) CHECK(METHOD(guest_list, 9, close_fn)(guest_list));
    else CHECK(ID3D12GraphicsCommandList6_Close(list));
    if (published_count) EXPECT(*published_count == last_count);
    if (two_sources && scarlett->ei_clamped[3] < full_draws)
    {
        /* A closed two-source list can keep reading the source through
         * replay even after the caller releases it. */
        EXPECT(IUnknown_Release((IUnknown *)alternate_records));
        source_pinned = true;
    }
    if (!guest) EXPECT(set_view((ID3D12GraphicsCommandList *)list, replacement, 0, va) == E_INVALIDARG);
    for (unsigned i = 0; i < ((full || (translated && !guest)) ? 3u : 2u); ++i)
    {
        UINT32 right = full ? (i == 2 ? 0 : colours[2 - i]) : fallback && !table ? colours[2]
                : i || shared_oob || null_root ? 0 : colours[1];

        if (domain)
        {
            for (unsigned j = 0; j < DOMAIN_RECORDS; ++j)
                memcpy(mapped + domain_offset(j) / 4, domain_args[(i + j) % ARRAY_SIZE(domain_args)], 12);
        }
        else if (sparse_mix)
        {
            if (i) EXPECT(MapUserPhysicalPages(sparse_root.data, 1, sparse_root.frames + 1));
            right = colours[1 + i];
        }
        else if (full)
        {
            (two_sources ? alternate_mapped : mapped)[64 + 6 * (full_draws - 2)] = i < 2;
            mapped[64 + 6 * (full_draws - 1)] = !i;
        }
        else
        {
            mapped[128] = i == 1 ? 1 : 3;
            if (guest) mapped[70] = !i;
            if (i == 2) mapped[5] = 1024;
        }
        if (guest_queue)
        {
            METHOD(guest_queue, 10, guest_submit_fn)(guest_queue, 1, (void **)&guest_list);
            CHECK(METHOD(guest_queue, 16, guest_signal_fn)(guest_queue, fence, i + 1));
        }
        else
        {
            ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list);
            CHECK(ID3D12CommandQueue_Signal(queue, fence, i + 1));
        }
        CHECK(ID3D12Fence_SetEventOnCompletion(fence, i + 1, event));
        EXPECT(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
        CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&words));
        printf("Mesh submission %u yielded %#x and %#x\n", i + 1, words[0], words[3]);
        if (domain)
        {
            for (unsigned j = 0; j < DOMAIN_RECORDS; ++j)
            {
                const UINT32 *arg = domain_args[(i + j) % ARRAY_SIZE(domain_args)];
                UINT32 expected[3];

                EXPECT(!memcmp(mapped + domain_offset(j) / 4, arg, 12));
                memcpy(expected, arg, 12);
                if (expected[0] > 65535) memset(expected, 0, 12);
                if (expected[0] && !expected[1] && !expected[2]) expected[1] = expected[2] = 1;
                EXPECT(!memcmp(words + 128 + domain_offsets[j] / 4, expected, 12));
            }
            for (unsigned j = 0; j < 8; ++j) EXPECT(words[(j >> 2) * 64 + (j & 3)] == colours[1]);
            ID3D12Resource_Unmap(readback, 0, NULL);
            printf("Verified %u records including replay %u\n", DOMAIN_RECORDS, i);
            continue;
        }
        if (guest && !scarlett->mesh_merge_direct && !two_sources)
            EXPECT(words[128] == 1 && words[129] == 1 && words[130] == 1
                && words[136] == (sparse_mix || (!i && !full)));
        EXPECT(words[0] == colours[0] && words[3] == right);
        if (guest) EXPECT(words[64] == colours[0] && words[67] == (table ? colours[2] : split ? 0 : right));
        ID3D12Resource_Unmap(readback, 0, NULL);
    }
    if (domain || two_sources)
    {
        typedef HRESULT (WINAPI *reset_allocator_fn)(void *);

        if (two_sources) ID3D12Resource_Unmap(alternate_records->host_res, 0, NULL);
        CHECK(METHOD(guest_allocator, 8, reset_allocator_fn)(guest_allocator));
        if (two_sources && !source_pinned) EXPECT(!IUnknown_Release((IUnknown *)alternate_records));
    }
    else CHECK(ID3D12CommandAllocator_Reset(allocator));
    if (sparse_mix)
    {
        ULONG_PTR count = ARRAYSIZE(sparse_root.frames);

        IUnknown_Release((IUnknown *)sparse_root.resource);
        EXPECT(MapUserPhysicalPages(sparse_root.data, 1, NULL) && MapUserPhysicalPages(sparse_root.alias, count, NULL));
        EXPECT(FreeUserPhysicalPages(GetCurrentProcess(), &count, sparse_root.frames));
        EXPECT(VirtualFree(sparse_root.alias, 0, MEM_RELEASE) && VirtualFree(sparse_root.data, 0, MEM_RELEASE));
    }
    if (unique)
        for (unsigned i = 0; i < full_draws; ++i) IUnknown_Release((IUnknown *)unique_buffers[i]);
    return 0;
}

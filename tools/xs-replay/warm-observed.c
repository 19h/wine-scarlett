/* Build compute and mesh pipelines dumped by XS_CORPUS_DIR, without the title. */
#define COBJMACROS
#include <initguid.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "d3d12_xs_private.h"

#define XS_PSO_SUBOBJECT_MS 24u

typedef HRESULT (WINAPI *create_device_fn)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
typedef HRESULT (WINAPI *xs_create_pipeline_fn)(ID3D12Device *, const D3D12_PIPELINE_STATE_STREAM_DESC *,
        REFIID, void **);

static void *read_blob(const char *path, size_t *size)
{
    struct _stat64 st;
    void *data = NULL;
    FILE *file;

    if (!(file = fopen(path, "rb"))) return NULL;
    if (!_fstat64(_fileno(file), &st) && st.st_size > 0 && (UINT64)st.st_size <= SIZE_MAX)
    {
        *size = st.st_size;
        if ((data = malloc(*size)) && fread(data, 1, *size, file) != *size)
        {
            free(data);
            data = NULL;
        }
    }
    fclose(file);
    return data;
}

static BOOL wait_ready(struct xs_device *xs, struct xs_pso *pipeline, const char *path, ULONGLONG timeout,
        ULONGLONG start)
{
    ULONGLONG last_report = 0, elapsed;
    BOOL ready;

    EnterCriticalSection(&xs->precompile_lock);
    WakeAllConditionVariable(&xs->precompile_cv);
    LeaveCriticalSection(&xs->precompile_lock);
    for (;;)
    {
        ready = InterlockedCompareExchange(&pipeline->compile_done, 0, 0)
                && InterlockedCompareExchange(&pipeline->hdr.m_RefCount, 0, 0) == 1;
        elapsed = GetTickCount64() - start;
        if (ready || (timeout && elapsed >= timeout))
            break;
        if (elapsed - last_report >= 30000)
        {
            fprintf(stderr, "%s still compiling after %llu ms\n", path, elapsed);
            last_report = elapsed;
        }
        Sleep(25);
    }
    ready = ready && pipeline->host_pso != NULL;
    printf("%s %llu ms %s\n", path, GetTickCount64() - start, ready ? "ready" : "failed");
    ID3D12PipelineState_Release((ID3D12PipelineState *)pipeline);
    return ready;
}

static BOOL warm_compute(ID3D12Device *device, ID3D12RootSignature *signature, const char *path,
        UINT node_mask, UINT flags, ULONGLONG timeout)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc;
    struct xs_device *xs = (struct xs_device *)device;
    struct xs_pso *pipeline;
    ULONGLONG start;
    void *data;
    size_t size;
    HRESULT hr;

    memset(&desc, 0, sizeof(desc));
    if (!(data = read_blob(path, &size)))
    {
        fprintf(stderr, "Could not read shader %s\n", path);
        return FALSE;
    }
    desc.pRootSignature = signature;
    desc.CS.pShaderBytecode = data;
    desc.CS.BytecodeLength = size;
    desc.NodeMask = node_mask;
    desc.Flags = flags;
    start = GetTickCount64();
    hr = ID3D12Device_CreateComputePipelineState(device, &desc, &IID_ID3D12PipelineState, (void **)&pipeline);
    free(data);
    if (FAILED(hr))
    {
        fprintf(stderr, "Could not create compute pipeline for %s, HRESULT %#lx\n", path, (unsigned long)hr);
        return FALSE;
    }
    return wait_ready(xs, pipeline, path, timeout, start);
}

static void *stream_push(BYTE *stream, SIZE_T cap, SIZE_T *pos, UINT32 type, const void *value, SIZE_T value_size,
        SIZE_T align)
{
    SIZE_T start, packet;

    start = (sizeof(type) + align - 1u) & ~(align - 1u);
    packet = (start + value_size + sizeof(void *) - 1u) & ~(sizeof(void *) - 1u);
    if (*pos + packet > cap) return NULL;
    memcpy(stream + *pos, &type, sizeof(type));
    memcpy(stream + *pos + start, value, value_size);
    *pos += packet;
    return stream + *pos - packet + start;
}

static BOOL warm_mesh(ID3D12Device *device, ID3D12RootSignature *signature, const char *state_path,
        const char *mesh_path, const char *pixel_path, ULONGLONG timeout)
{
    BYTE stream[2048];
    D3D12_PIPELINE_STATE_STREAM_DESC sdesc;
    struct xs_observed_gfx_state *saved;
    struct D3D12_RT_FORMAT_ARRAY formats;
    D3D12_DEPTH_STENCIL_DESC1 depth1;
    D3D12_SHADER_BYTECODE mesh_bc, pixel_bc;
    DXGI_SAMPLE_DESC sample;
    struct xs_device *xs = (struct xs_device *)device;
    struct xs_pso *pipeline = NULL;
    xs_create_pipeline_fn create_pipeline;
    void **vtbl;
    ULONGLONG start;
    void *mesh = NULL, *pixel = NULL, *state = NULL;
    size_t mesh_size = 0, pixel_size = 0, state_size = 0, pos = 0;
    UINT32 type;
    HRESULT hr;
    BOOL ok = FALSE;

    if (!(state = read_blob(state_path, &state_size)) || state_size != sizeof(*saved))
    {
        fprintf(stderr, "Could not read graphics state %s\n", state_path);
        goto done;
    }
    saved = state;
    if (saved->version != XS_OBSERVED_GFX_VERSION)
    {
        fprintf(stderr, "Graphics state %s has version %u\n", state_path, saved->version);
        goto done;
    }
    if (!(mesh = read_blob(mesh_path, &mesh_size)))
    {
        fprintf(stderr, "Could not read mesh shader %s\n", mesh_path);
        goto done;
    }
    if (pixel_path && !(pixel = read_blob(pixel_path, &pixel_size)))
    {
        fprintf(stderr, "Could not read pixel shader %s\n", pixel_path);
        goto done;
    }

    memset(stream, 0, sizeof(stream));
    memset(&formats, 0, sizeof(formats));
    formats.NumRenderTargets = saved->num_render_targets > 8 ? 8 : saved->num_render_targets;
    memcpy(formats.RTFormats, saved->rtv_formats, sizeof(formats.RTFormats));
    sample.Count = saved->sample_count ? saved->sample_count : 1u;
    sample.Quality = saved->sample_quality;
    mesh_bc.pShaderBytecode = mesh;
    mesh_bc.BytecodeLength = mesh_size;
    type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
    if (!stream_push(stream, sizeof(stream), &pos, type, &signature, sizeof(signature), __alignof__(signature)))
        goto done;
    type = XS_PSO_SUBOBJECT_MS;
    if (!stream_push(stream, sizeof(stream), &pos, type, &mesh_bc, sizeof(mesh_bc), __alignof__(mesh_bc)))
        goto done;
    if (pixel)
    {
        pixel_bc.pShaderBytecode = pixel;
        pixel_bc.BytecodeLength = pixel_size;
        type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS;
        if (!stream_push(stream, sizeof(stream), &pos, type, &pixel_bc, sizeof(pixel_bc), __alignof__(pixel_bc)))
            goto done;
    }
    type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND;
    if (!stream_push(stream, sizeof(stream), &pos, type, &saved->blend, sizeof(saved->blend), __alignof__(saved->blend)))
        goto done;
    type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK;
    if (!stream_push(stream, sizeof(stream), &pos, type, &saved->sample_mask, sizeof(saved->sample_mask),
                __alignof__(saved->sample_mask)))
        goto done;
    type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER;
    if (!stream_push(stream, sizeof(stream), &pos, type, &saved->rasterizer, sizeof(saved->rasterizer),
                __alignof__(saved->rasterizer)))
        goto done;
    if (saved->depth_bounds)
    {
        memset(&depth1, 0, sizeof(depth1));
        memcpy(&depth1, &saved->depth, sizeof(saved->depth));
        depth1.DepthBoundsTestEnable = TRUE;
        type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1;
        if (!stream_push(stream, sizeof(stream), &pos, type, &depth1, sizeof(depth1), __alignof__(depth1)))
            goto done;
    }
    else
    {
        type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL;
        if (!stream_push(stream, sizeof(stream), &pos, type, &saved->depth, sizeof(saved->depth),
                    __alignof__(saved->depth)))
            goto done;
    }
    type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE;
    if (!stream_push(stream, sizeof(stream), &pos, type, &saved->ib_strip_cut, sizeof(saved->ib_strip_cut),
                __alignof__(saved->ib_strip_cut)))
        goto done;
    type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY;
    if (!stream_push(stream, sizeof(stream), &pos, type, &saved->topology, sizeof(saved->topology),
                __alignof__(saved->topology)))
        goto done;
    type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
    if (!stream_push(stream, sizeof(stream), &pos, type, &formats, sizeof(formats), __alignof__(formats)))
        goto done;
    if (saved->dsv_format != DXGI_FORMAT_UNKNOWN)
    {
        type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT;
        if (!stream_push(stream, sizeof(stream), &pos, type, &saved->dsv_format, sizeof(saved->dsv_format),
                    __alignof__(saved->dsv_format)))
            goto done;
    }
    type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC;
    if (!stream_push(stream, sizeof(stream), &pos, type, &sample, sizeof(sample), __alignof__(sample)))
        goto done;

    vtbl = *(void ***)device;
    create_pipeline = (xs_create_pipeline_fn)vtbl[86]; /* xs_dev_CreatePipelineState */
    sdesc.SizeInBytes = pos;
    sdesc.pPipelineStateSubobjectStream = stream;
    start = GetTickCount64();
    hr = create_pipeline(device, &sdesc, &IID_ID3D12PipelineState, (void **)&pipeline);
    if (FAILED(hr) || !pipeline)
    {
        fprintf(stderr, "Could not create mesh pipeline for %s, HRESULT %#lx\n", mesh_path, (unsigned long)hr);
        goto done;
    }
    ok = wait_ready((struct xs_device *)device, pipeline, mesh_path, timeout, start);
    pipeline = NULL;

done:
    free(state);
    free(mesh);
    free(pixel);
    return ok;
}

static BOOL read_option(const char *name, ULONGLONG max, ULONGLONG *value)
{
    const char *arg = getenv(name);
    char *end;
    ULONGLONG parsed;

    if (!arg) return TRUE;
    errno = 0;
    parsed = strtoull(arg, &end, 10);
    if (*arg < '0' || *arg > '9' || *end || errno == ERANGE || parsed > max)
    {
        fprintf(stderr, "%s must be an unsigned integer in range\n", name);
        return FALSE;
    }
    *value = parsed;
    return TRUE;
}

int main(int argc, char **argv)
{
    ULONGLONG timeout = 180000, node_mask = 0, flags = 0;
    ID3D12RootSignature *signature = NULL;
    create_device_fn create_device;
    ID3D12Device *device;
    HMODULE module;
    void *blob;
    size_t size;
    int status = 0;
    HRESULT hr;
    int i;

    if (argc < 4 || !getenv("XS_PRECOMPILE")
            || (strcmp(argv[1], "cs") && strcmp(argv[1], "mesh") && strcmp(argv[1], "mesh-batch"))
            || (!strcmp(argv[1], "mesh") && argc < 5)
            || (!strcmp(argv[1], "mesh-batch") && (argc - 3) % 3))
    {
        fprintf(stderr, "Usage: XS_PRECOMPILE=1 %s cs ROOT COMPUTE...\n"
                "       XS_PRECOMPILE=1 %s mesh ROOT STATE MESH [PIXEL]\n"
                "       XS_PRECOMPILE=1 %s mesh-batch ROOT (STATE MESH PIXEL_OR_DASH)...\n",
                argv[0], argv[0], argv[0]);
        return 2;
    }
    if (!read_option("XS_WARM_COMPUTE_TIMEOUT_MS", UINT64_MAX, &timeout)
            || !read_option("XS_WARM_COMPUTE_NODE_MASK", UINT32_MAX, &node_mask)
            || !read_option("XS_WARM_COMPUTE_FLAGS", UINT32_MAX, &flags))
        return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!(module = LoadLibraryW(L"d3d12_xs.dll"))
            || !(create_device = (void *)GetProcAddress(module, "D3D12CreateDevice")))
    {
        fprintf(stderr, "Could not load Wine's XS device\n");
        return 1;
    }
    hr = create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device);
    if (FAILED(hr))
    {
        fprintf(stderr, "XS device creation returned %#lx\n", (unsigned long)hr);
        return 1;
    }
    if (strcmp(argv[2], "-"))
    {
        if (!(blob = read_blob(argv[2], &size)))
        {
            fprintf(stderr, "Could not read root signature %s\n", argv[2]);
            ID3D12Device_Release(device);
            return 1;
        }
        hr = ID3D12Device_CreateRootSignature(device, 0, blob, size, &IID_ID3D12RootSignature, (void **)&signature);
        free(blob);
        if (FAILED(hr))
        {
            fprintf(stderr, "XS root signature creation returned %#lx\n", (unsigned long)hr);
            ID3D12Device_Release(device);
            return 1;
        }
    }
    if (!strcmp(argv[1], "cs"))
    {
        for (i = 3; i < argc; ++i)
            if (!warm_compute(device, signature, argv[i], (UINT)node_mask, (UINT)flags, timeout))
                status = 1;
    }
    else if (!strcmp(argv[1], "mesh-batch"))
    {
        for (i = 3; i < argc; i += 3)
            if (!warm_mesh(device, signature, argv[i], argv[i + 1],
                    strcmp(argv[i + 2], "-") ? argv[i + 2] : NULL, timeout))
                status = 1;
    }
    else if (!warm_mesh(device, signature, argv[3], argv[4], argc > 5 ? argv[5] : NULL, timeout))
        status = 1;
    if (signature) ID3D12RootSignature_Release(signature);
    ID3D12Device_Release(device);
    return status;
}

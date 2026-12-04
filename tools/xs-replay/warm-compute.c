/* Build captured Scarlett compute pipelines through Wine's XS device without the title. */
#define COBJMACROS
#include <initguid.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "d3d12_xs_private.h"

typedef HRESULT (WINAPI *create_device_fn)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);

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

static BOOL warm_pipeline(ID3D12Device *device, ID3D12RootSignature *signature, const char *path,
        UINT node_mask, UINT flags, ULONGLONG timeout)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {0};
    struct xs_device *xs = (struct xs_device *)device;
    struct xs_pso *pipeline;
    ULONGLONG start, last_report, elapsed;
    void *data;
    size_t size;
    BOOL ready;
    HRESULT hr;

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
        fprintf(stderr, "Could not create pipeline for %s, HRESULT %#lx\n", path, (unsigned long)hr);
        return FALSE;
    }

    /* A wake from the speculative queue may reach a worker assigned to a
     * different queue. Wake the eligible workers before waiting here. */
    EnterCriticalSection(&xs->precompile_lock);
    WakeAllConditionVariable(&xs->precompile_cv);
    LeaveCriticalSection(&xs->precompile_lock);
    last_report = 0;
    for (;;)
    {
        /* Let the worker release its reference before destroying the device
         * so destruction can flush the Vulkan pipeline cache. */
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

    if (argc < 3 || !getenv("XS_PRECOMPILE"))
    {
        fprintf(stderr, "Usage: XS_PRECOMPILE=1 %s ROOT_SIGNATURE COMPUTE_SHADER...\n", argv[0]);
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
    if (strcmp(argv[1], "-"))
    {
        if (!(blob = read_blob(argv[1], &size)))
        {
            fprintf(stderr, "Could not read root signature %s\n", argv[1]);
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
    for (i = 2; i < argc; ++i)
    {
        if (warm_pipeline(device, signature, argv[i], node_mask, flags, timeout)) continue;
        status = 1;
        break;
    }
    if (signature) ID3D12RootSignature_Release(signature);
    ID3D12Device_Release(device);
    return status;
}

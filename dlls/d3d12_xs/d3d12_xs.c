/*
 * Xbox Series X|S Direct3D 12 Monolithic 2.4 Runtime (d3d12_xs.dll) - Exports & Entrypoints
 *
 * Copyright 2026 Wine GameOS contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "initguid.h"
#include "d3d12_xs_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

/* ============================================================================
 * Exported & Internal Scarlett GUIDs (Verified against GDKX d3d12_xs.h)
 * ============================================================================ */

const GUID IID_IGraphicsUnknown =
    { 0xaceeea63, 0xe0a9, 0x4a1c, { 0xbb,0xec,0x71,0xb2,0xf4,0x85,0xf7,0x58 } };
const GUID XS_IID_IGraphicsUnknown =
    { 0xaceeea63, 0xe0a9, 0x4a1c, { 0xbb,0xec,0x71,0xb2,0xf4,0x85,0xf7,0x58 } };

const GUID IID_ID3D12XboxDmaCommandList =
    { 0x30bc77b9, 0x8379, 0x4b25, { 0x95,0xde,0xb8,0x58,0x8c,0x42,0x27,0x5d } };
const GUID XS_IID_ID3D12XboxDmaCommandList =
    { 0x30bc77b9, 0x8379, 0x4b25, { 0x95,0xde,0xb8,0x58,0x8c,0x42,0x27,0x5d } };

const GUID WKPDID_D3DDebugObjectNameW =
    { 0x4cca5fd8, 0x921f, 0x42c8, { 0x85,0x66,0x70,0xca,0xf2,0xa9,0xb7,0x41 } };

const GUID XS_IID_ID3D12Device10 =
    { 0x517f8718, 0xaa66, 0x49f9, { 0xb0,0x2b,0xa7,0xab,0x89,0xc0,0x60,0x31 } };
const GUID XS_IID_ID3D12Device11 =
    { 0x5405c344, 0xd457, 0x444e, { 0xb4,0xdd,0x23,0x66,0xe4,0x5a,0xee,0x39 } };
const GUID XS_IID_ID3D12Resource1 =
    { 0x9d5e227a, 0x4430, 0x4161, { 0x88,0xb3,0x3e,0xca,0x6b,0xb1,0x6e,0x19 } };
const GUID XS_IID_ID3D12Resource2 =
    { 0xbe36ec3b, 0xea85, 0x4aeb, { 0xa4,0x5a,0xe9,0xd7,0x64,0x04,0xa4,0x95 } };
const GUID XS_IID_ID3D12Heap1 =
    { 0x572f7389, 0x2168, 0x49e3, { 0x96,0x93,0xd6,0xdf,0x58,0x71,0xbf,0x6d } };
const GUID XS_IID_ID3D12Fence1 =
    { 0x433685fe, 0xe22b, 0x4ca0, { 0xa8,0xdb,0xb5,0xb4,0xf4,0xdd,0x0e,0x4a } };
const GUID XS_IID_ID3D12GraphicsCommandList7 =
    { 0xdd171223, 0x8b61, 0x4769, { 0x90,0xe3,0x16,0x0c,0xcd,0xe4,0xe2,0xc1 } };
const GUID XS_IID_ID3D12GraphicsCommandList8 =
    { 0xee936ef9, 0x599d, 0x4d28, { 0x93,0x8e,0x23,0xc4,0xad,0x05,0xce,0x51 } };
const GUID XS_IID_ID3D12StateObject =
    { 0x47016943, 0xfca8, 0x4594, { 0x93,0xea,0xaf,0x25,0x8b,0x55,0x34,0x6d } };
const GUID XS_IID_ID3D12StateObjectProperties =
    { 0xde5fa827, 0x9bf9, 0x4f26, { 0x89,0xff,0xd7,0xf5,0x6f,0xde,0x38,0x60 } };

/* ============================================================================
 * Dynamic Host d3d12.dll Loader (avoids symbol collision with our exports)
 * ============================================================================ */

typedef HRESULT (WINAPI *PFN_D3D12CreateDevice)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
typedef HRESULT (WINAPI *PFN_D3D12SerializeRootSignature)(const D3D12_ROOT_SIGNATURE_DESC *,
        D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *PFN_D3D12SerializeVersionedRootSignature)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *,
        ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *PFN_D3D12CreateRootSignatureDeserializer)(const void *, SIZE_T, REFIID, void **);
typedef HRESULT (WINAPI *PFN_D3D12CreateVersionedRootSignatureDeserializer)(const void *, SIZE_T, REFIID, void **);
typedef HRESULT (WINAPI *PFN_D3D12GetDebugInterface)(REFIID, void **);

static HMODULE g_host_d3d12;
static DWORD   g_process_debug_flags;

static HMODULE get_host_d3d12(void)
{
    HMODULE m = (HMODULE)InterlockedCompareExchangePointer((void *volatile *)&g_host_d3d12, NULL, NULL);
    if (!m)
    {
        m = LoadLibraryW(L"d3d12.dll");
        if (m) InterlockedCompareExchangePointer((void *volatile *)&g_host_d3d12, m, NULL);
    }
    return m;
}

HRESULT xs_host_D3D12CreateDevice(IUnknown *adapter, D3D_FEATURE_LEVEL level, REFIID riid, void **out)
{
    HMODULE m = get_host_d3d12();
    PFN_D3D12CreateDevice fn = m ? (PFN_D3D12CreateDevice)GetProcAddress(m, "D3D12CreateDevice") : NULL;
    return fn ? fn(adapter, level, riid, out) : E_FAIL;
}

HRESULT xs_host_D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC *desc,
        D3D_ROOT_SIGNATURE_VERSION ver, ID3DBlob **blob, ID3DBlob **err)
{
    HMODULE m = get_host_d3d12();
    PFN_D3D12SerializeRootSignature fn =
            m ? (PFN_D3D12SerializeRootSignature)GetProcAddress(m, "D3D12SerializeRootSignature") : NULL;
    return fn ? fn(desc, ver, blob, err) : E_FAIL;
}

HRESULT xs_host_D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc,
        ID3DBlob **blob, ID3DBlob **err)
{
    HMODULE m = get_host_d3d12();
    PFN_D3D12SerializeVersionedRootSignature fn =
            m ? (PFN_D3D12SerializeVersionedRootSignature)GetProcAddress(m, "D3D12SerializeVersionedRootSignature") : NULL;
    return fn ? fn(desc, blob, err) : E_FAIL;
}

HRESULT xs_host_D3D12CreateRootSignatureDeserializer(const void *src, SIZE_T size, REFIID riid, void **out)
{
    HMODULE m = get_host_d3d12();
    PFN_D3D12CreateRootSignatureDeserializer fn =
            m ? (PFN_D3D12CreateRootSignatureDeserializer)GetProcAddress(m, "D3D12CreateRootSignatureDeserializer") : NULL;
    return fn ? fn(src, size, riid, out) : E_FAIL;
}

HRESULT xs_host_D3D12CreateVersionedRootSignatureDeserializer(const void *src, SIZE_T size, REFIID riid, void **out)
{
    HMODULE m = get_host_d3d12();
    PFN_D3D12CreateVersionedRootSignatureDeserializer fn =
            m ? (PFN_D3D12CreateVersionedRootSignatureDeserializer)GetProcAddress(m, "D3D12CreateVersionedRootSignatureDeserializer") : NULL;
    return fn ? fn(src, size, riid, out) : E_FAIL;
}

HRESULT xs_host_D3D12GetDebugInterface(REFIID riid, void **out)
{
    HMODULE m = get_host_d3d12();
    PFN_D3D12GetDebugInterface fn =
            m ? (PFN_D3D12GetDebugInterface)GetProcAddress(m, "D3D12GetDebugInterface") : NULL;
    return fn ? fn(riid, out) : E_NOINTERFACE;
}

/* ============================================================================
 * Root Signature Deserializer Wrappers (4-slot & 5-slot Scarlett Tables)
 * ============================================================================ */

struct xs_rs_deser
{
    struct xs_unknown_hdr            hdr;
    ID3D12RootSignatureDeserializer *host;
};

static HRESULT WINAPI xs_rsd_QI(struct xs_rs_deser *d, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    InterlockedIncrement(&d->hdr.m_RefCount);
    *out = d;
    return S_OK;
}
static ULONG WINAPI xs_rsd_AddRef(struct xs_rs_deser *d) { return (ULONG)InterlockedIncrement(&d->hdr.m_RefCount); }
static ULONG WINAPI xs_rsd_Release(struct xs_rs_deser *d)
{
    ULONG r = (ULONG)InterlockedDecrement(&d->hdr.m_RefCount);
    if (!r)
    {
        if (d->host) ID3D12RootSignatureDeserializer_Release(d->host);
        HeapFree(GetProcessHeap(), 0, d);
    }
    return r;
}
static const D3D12_ROOT_SIGNATURE_DESC * WINAPI xs_rsd_GetRootSignature(struct xs_rs_deser *d)
{
    return d->host ? ID3D12RootSignatureDeserializer_GetRootSignatureDesc(d->host) : NULL;
}
static const void * const g_xs_rsd_vtbl[4] =
{
    xs_rsd_QI, xs_rsd_AddRef, xs_rsd_Release, xs_rsd_GetRootSignature,
};

struct xs_vrs_deser
{
    struct xs_unknown_hdr                     hdr;
    ID3D12VersionedRootSignatureDeserializer *host;
};

static HRESULT WINAPI xs_vrsd_QI(struct xs_vrs_deser *d, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    InterlockedIncrement(&d->hdr.m_RefCount);
    *out = d;
    return S_OK;
}
static ULONG WINAPI xs_vrsd_AddRef(struct xs_vrs_deser *d) { return (ULONG)InterlockedIncrement(&d->hdr.m_RefCount); }
static ULONG WINAPI xs_vrsd_Release(struct xs_vrs_deser *d)
{
    ULONG r = (ULONG)InterlockedDecrement(&d->hdr.m_RefCount);
    if (!r)
    {
        if (d->host) ID3D12VersionedRootSignatureDeserializer_Release(d->host);
        HeapFree(GetProcessHeap(), 0, d);
    }
    return r;
}
static HRESULT WINAPI xs_vrsd_GetAtVersion(struct xs_vrs_deser *d, D3D_ROOT_SIGNATURE_VERSION ver,
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC **out)
{
    return d->host ? ID3D12VersionedRootSignatureDeserializer_GetRootSignatureDescAtVersion(d->host, ver, out) : E_FAIL;
}
static const D3D12_VERSIONED_ROOT_SIGNATURE_DESC * WINAPI xs_vrsd_GetUnconverted(struct xs_vrs_deser *d)
{
    return d->host ? ID3D12VersionedRootSignatureDeserializer_GetUnconvertedRootSignatureDesc(d->host) : NULL;
}
static const void * const g_xs_vrsd_vtbl[5] =
{
    xs_vrsd_QI, xs_vrsd_AddRef, xs_vrsd_Release, xs_vrsd_GetAtVersion, xs_vrsd_GetUnconverted,
};

static void strip_rts0_xbox_flags(BYTE *buf, SIZE_T size)
{
    UINT32 num_chunks, i;
    if (size < 32 || memcmp(buf, "DXBC", 4) != 0) return;
    num_chunks = *(const UINT32 *)(buf + 28);
    if (32 + (SIZE_T)num_chunks * 4 > size) return;
    for (i = 0; i < num_chunks; ++i)
    {
        UINT32 off = *(const UINT32 *)(buf + 32 + i * 4);
        if (off + 32 <= size && memcmp(buf + off, "RTS0", 4) == 0)
        {
            *(UINT32 *)(buf + off + 8 + 20) &= ~XS_ROOT_SIG_XBOX_FLAG_MASK;
            break;
        }
    }
}

static HRESULT wrap_host_blob(ID3DBlob *host_blob, ID3DBlob **out)
{
    HRESULT hr;
    if (!out) { if (host_blob) ID3D10Blob_Release(host_blob); return S_OK; }
    if (!host_blob) { *out = NULL; return S_OK; }
    hr = xs_blob_create(ID3D10Blob_GetBufferSize(host_blob),
            ID3D10Blob_GetBufferPointer(host_blob), (void **)out);
    ID3D10Blob_Release(host_blob);
    return hr;
}

static D3D12_STATIC_SAMPLER_DESC *sanitize_static_samplers(const D3D12_STATIC_SAMPLER_DESC *src, UINT count)
{
    D3D12_STATIC_SAMPLER_DESC *dst;
    UINT i;
    if (!src || !count) return NULL;
    dst = HeapAlloc(GetProcessHeap(), 0, count * sizeof(*dst));
    if (!dst) return NULL;
    memcpy(dst, src, count * sizeof(*dst));
    for (i = 0; i < count; ++i)
    {
        if ((UINT)dst[i].BorderColor > D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE)
            dst[i].BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        if ((UINT)dst[i].AddressU == 0 || (UINT)dst[i].AddressU > D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE)
            dst[i].AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        if ((UINT)dst[i].AddressV == 0 || (UINT)dst[i].AddressV > D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE)
            dst[i].AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        if ((UINT)dst[i].AddressW == 0 || (UINT)dst[i].AddressW > D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE)
            dst[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    }
    return dst;
}

/* ============================================================================
 * Exported DLL Entrypoints
 * ============================================================================ */

HRESULT WINAPI D3D10CreateBlob(SIZE_T num_bytes, ID3DBlob **out)
{
    return xs_blob_create(num_bytes, NULL, (void **)out);
}

HRESULT WINAPI D3D12ConfigureVirtualMemoryX(D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION *cfg)
{
    TRACE("(%p)\n", cfg);
    if (!cfg) return E_INVALIDARG;
    if (!cfg->MinimumValidGraphicsAddress)
        cfg->MinimumValidGraphicsAddress = XS_GPU_VA_MIN;
    if (!cfg->MaximumValidGraphicsAddress)
        cfg->MaximumValidGraphicsAddress = XS_GPU_VA_MAX;
    TRACE("Configured VM range [%#I64x .. %#I64x], Flags=%#x, 4MBPages=%u\n",
            cfg->MinimumValidGraphicsAddress, cfg->MaximumValidGraphicsAddress,
            cfg->Flags, cfg->PageTableMemory4MBPageCount);
    return S_OK;
}

HRESULT WINAPI D3D12XboxCreateDevice(void *adapter, const D3D12XBOX_CREATE_DEVICE_PARAMETERS *params,
        REFIID riid, void **out)
{
    TRACE("(adapter=%p, params=%p, riid=%s, out=%p)\n", adapter, params, debugstr_guid(riid), out);
    return xs_device_create(params, riid, out);
}

HRESULT WINAPI D3D12CreateDevice(IUnknown *adapter, D3D_FEATURE_LEVEL level, REFIID riid, void **out)
{
    TRACE("(adapter=%p, level=%#x, riid=%s, out=%p)\n", adapter, level, debugstr_guid(riid), out);
    return xs_device_create(NULL, riid, out);
}

HRESULT WINAPI D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC *desc,
        D3D_ROOT_SIGNATURE_VERSION ver, ID3DBlob **blob, ID3DBlob **err_blob)
{
    D3D12_ROOT_SIGNATURE_DESC clean;
    D3D12_STATIC_SAMPLER_DESC *samplers = NULL;
    ID3DBlob *host_blob = NULL, *host_err = NULL;
    HRESULT hr;

    TRACE("(%p, ver=%u, %p, %p)\n", desc, ver, blob, err_blob);
    if (!desc || !blob) return E_INVALIDARG;
    *blob = NULL;
    if (err_blob) *err_blob = NULL;

    clean = *desc;
    clean.Flags &= ~XS_ROOT_SIG_XBOX_FLAG_MASK;
    if (clean.NumStaticSamplers && clean.pStaticSamplers)
    {
        samplers = sanitize_static_samplers(clean.pStaticSamplers, clean.NumStaticSamplers);
        if (samplers) clean.pStaticSamplers = samplers;
    }

    hr = xs_host_D3D12SerializeRootSignature(&clean, ver, &host_blob, err_blob ? &host_err : NULL);
    if (samplers) HeapFree(GetProcessHeap(), 0, samplers);

    if (host_err) wrap_host_blob(host_err, err_blob);
    if (SUCCEEDED(hr) && host_blob)
        return wrap_host_blob(host_blob, blob);

    if (host_blob) ID3D10Blob_Release(host_blob);
    WARN("Host D3D12SerializeRootSignature failed hr=%#x\n", (unsigned)hr);
    return hr;
}

HRESULT WINAPI D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc,
        ID3DBlob **blob, ID3DBlob **err_blob)
{
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC clean;
    D3D12_STATIC_SAMPLER_DESC *samplers = NULL;
    ID3DBlob *host_blob = NULL, *host_err = NULL;
    HRESULT hr;

    TRACE("(%p, ver=%u, %p, %p)\n", desc, desc ? desc->Version : 0, blob, err_blob);
    if (!desc || !blob) return E_INVALIDARG;
    *blob = NULL;
    if (err_blob) *err_blob = NULL;

    clean = *desc;
    if (clean.Version == D3D_ROOT_SIGNATURE_VERSION_1_0)
    {
        clean.Desc_1_0.Flags &= ~XS_ROOT_SIG_XBOX_FLAG_MASK;
        if (clean.Desc_1_0.NumStaticSamplers && clean.Desc_1_0.pStaticSamplers)
        {
            samplers = sanitize_static_samplers(clean.Desc_1_0.pStaticSamplers, clean.Desc_1_0.NumStaticSamplers);
            if (samplers) clean.Desc_1_0.pStaticSamplers = samplers;
        }
    }
    else if (clean.Version == D3D_ROOT_SIGNATURE_VERSION_1_1)
    {
        clean.Desc_1_1.Flags &= ~XS_ROOT_SIG_XBOX_FLAG_MASK;
        if (clean.Desc_1_1.NumStaticSamplers && clean.Desc_1_1.pStaticSamplers)
        {
            samplers = sanitize_static_samplers(clean.Desc_1_1.pStaticSamplers, clean.Desc_1_1.NumStaticSamplers);
            if (samplers) clean.Desc_1_1.pStaticSamplers = samplers;
        }
    }

    hr = xs_host_D3D12SerializeVersionedRootSignature(&clean, &host_blob, err_blob ? &host_err : NULL);
    if (samplers) HeapFree(GetProcessHeap(), 0, samplers);

    if (host_err) wrap_host_blob(host_err, err_blob);
    if (SUCCEEDED(hr) && host_blob)
        return wrap_host_blob(host_blob, blob);

    if (host_blob) ID3D10Blob_Release(host_blob);
    WARN("Host D3D12SerializeVersionedRootSignature failed hr=%#x\n", (unsigned)hr);
    return hr;
}

HRESULT WINAPI D3D12CreateRootSignatureDeserializer(const void *src, SIZE_T size, REFIID riid, void **out)
{
    BYTE *copy;
    ID3D12RootSignatureDeserializer *host = NULL;
    struct xs_rs_deser *d;
    HRESULT hr;

    if (!src || !size || !out) return E_INVALIDARG;
    *out = NULL;

    copy = HeapAlloc(GetProcessHeap(), 0, size);
    if (!copy) return E_OUTOFMEMORY;
    memcpy(copy, src, size);
    strip_rts0_xbox_flags(copy, size);

    hr = xs_host_D3D12CreateRootSignatureDeserializer(copy, size,
            &IID_ID3D12RootSignatureDeserializer, (void **)&host);
    HeapFree(GetProcessHeap(), 0, copy);
    if (FAILED(hr) || !host) return hr;

    d = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*d));
    if (!d) { ID3D12RootSignatureDeserializer_Release(host); return E_OUTOFMEMORY; }
    d->hdr.m_pFunction = g_xs_rsd_vtbl;
    d->hdr.m_RefCount = 1;
    d->host = host;
    *out = d;
    return S_OK;
}

HRESULT WINAPI D3D12CreateVersionedRootSignatureDeserializer(const void *src, SIZE_T size, REFIID riid, void **out)
{
    BYTE *copy;
    ID3D12VersionedRootSignatureDeserializer *host = NULL;
    struct xs_vrs_deser *d;
    HRESULT hr;

    if (!src || !size || !out) return E_INVALIDARG;
    *out = NULL;

    copy = HeapAlloc(GetProcessHeap(), 0, size);
    if (!copy) return E_OUTOFMEMORY;
    memcpy(copy, src, size);
    strip_rts0_xbox_flags(copy, size);

    hr = xs_host_D3D12CreateVersionedRootSignatureDeserializer(copy, size,
            &IID_ID3D12VersionedRootSignatureDeserializer, (void **)&host);
    HeapFree(GetProcessHeap(), 0, copy);
    if (FAILED(hr) || !host) return hr;

    d = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*d));
    if (!d) { ID3D12VersionedRootSignatureDeserializer_Release(host); return E_OUTOFMEMORY; }
    d->hdr.m_pFunction = g_xs_vrsd_vtbl;
    d->hdr.m_RefCount = 1;
    d->host = host;
    *out = d;
    return S_OK;
}

HRESULT WINAPI D3D12ZeroMemoryX(UINT range_count, const D3D12XBOX_ZERO_MEMORY_RANGE *ranges,
        const void *title_mem, UINT flags)
{
    UINT i;
    TRACE("(count=%u, ranges=%p, flags=%#x)\n", range_count, ranges, flags);
    if (range_count && !ranges) return E_INVALIDARG;
    for (i = 0; i < range_count; ++i)
    {
        if (ranges[i].pBaseAddress && ranges[i].SizeBytes)
            memset(ranges[i].pBaseAddress, 0, ranges[i].SizeBytes);
    }
    return S_OK;
}

HRESULT WINAPI D3D12GetDebugInterface(REFIID riid, void **out)
{
    TRACE("(%s, %p)\n", debugstr_guid(riid), out);
    if (!out) return E_POINTER;
    *out = NULL;
    return E_NOINTERFACE;
}

HRESULT WINAPI D3D12EnableExperimentalFeatures(UINT num, const IID *iids, void *params, UINT *sizes)
{
    return S_OK;
}

void WINAPI D3D12XboxUnloadDriverModule(void) {}

SIZE_T WINAPI GetFrameBufferPreserveMemorySizeBytes(void) { return 0; }
HRESULT WINAPI PixGetPixieEntryPoints(void *out) { return E_NOTIMPL; }
HRESULT WINAPI D3D12UploadCustomMicrocodeX(const void *data, SIZE_T size) { return S_OK; }
HRESULT WINAPI D3D12XboxEnableMemoryProfiling(UINT64 *idx, UINT64 count, UINT64 *buf) { return S_OK; }
DWORD WINAPI D3D12XboxGetProcessDebugFlags(void) { return g_process_debug_flags; }
HRESULT WINAPI D3D12XboxSetProcessDebugFlags(DWORD flags) { g_process_debug_flags = flags; return S_OK; }
void WINAPI D3DFlushEntireCpuCache(void) { MemoryBarrier(); }
HRESULT WINAPI DXGIXGetFrameStatistics(UINT count, void *stats) { if (stats && count) memset(stats, 0, count * 64); return S_OK; }
HRESULT WINAPI DXGIXPresentArray(UINT sync, UINT token, UINT flags, UINT count, const void *params, const void *rects) { return S_OK; }
HRESULT WINAPI DXGIXSetFrameNotification(UINT flags, HANDLE ev) { return S_OK; }
HRESULT WINAPI DXGIXSetVLineNotification(UINT flags, UINT vline, HANDLE ev) { return S_OK; }
HRESULT WINAPI InternalDriverCallX(ULONG code, void *in_buf, ULONG in_len, void *out_buf, ULONG out_len) { return S_OK; }

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(inst);
    return TRUE;
}

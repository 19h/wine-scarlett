/*
 * Xbox Series X|S Direct3D 12 Runtime - Shadow Descriptor Heaps & Views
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

#include "d3d12_xs_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

static UINT32 xbox_inc_for_type(D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    switch (type)
    {
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: return XS_DESC_INC_CBV_SRV_UAV;
    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER:     return XS_DESC_INC_SAMPLER;
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:         return XS_DESC_INC_RTV;
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:         return XS_DESC_INC_DSV;
    default:                                     return XS_DESC_INC_CBV_SRV_UAV;
    }
}

static void desc_heap_register(struct xs_device *dev, struct xs_desc_heap *h)
{
    EnterCriticalSection(&dev->lock);
    if (dev->desc_heap_count == dev->desc_heap_cap)
    {
        UINT32 nc = dev->desc_heap_cap ? dev->desc_heap_cap * 2 : 32;
        struct xs_desc_heap **arr = dev->desc_heaps
                ? HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, dev->desc_heaps, nc * sizeof(*arr))
                : HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, nc * sizeof(*arr));
        if (arr)
        {
            dev->desc_heaps = arr;
            dev->desc_heap_cap = nc;
        }
    }
    if (dev->desc_heap_count < dev->desc_heap_cap)
        dev->desc_heaps[dev->desc_heap_count++] = h;
    LeaveCriticalSection(&dev->lock);
}

static void desc_heap_unregister(struct xs_device *dev, struct xs_desc_heap *h)
{
    UINT32 i;
    EnterCriticalSection(&dev->lock);
    for (i = 0; i < dev->desc_heap_count; ++i)
    {
        if (dev->desc_heaps[i] == h)
        {
            dev->desc_heaps[i] = dev->desc_heaps[--dev->desc_heap_count];
            break;
        }
    }
    LeaveCriticalSection(&dev->lock);
}

bool xs_desc_resolve_cpu(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE handle,
        struct xs_desc_heap **heap_out, UINT32 *idx_out, D3D12_CPU_DESCRIPTOR_HANDLE *host_out)
{
    UINT64 ptr = (UINT64)handle.ptr;
    UINT32 i;
    bool found = false;

    if (!dev || !ptr) return false;

    EnterCriticalSection(&dev->lock);
    for (i = 0; i < dev->desc_heap_count; ++i)
    {
        struct xs_desc_heap *h = dev->desc_heaps[i];
        UINT64 base = (UINT64)(uintptr_t)h->shadow_cpu;
        UINT64 len = (UINT64)h->desc.NumDescriptors * h->xbox_inc;
        if (ptr >= base && ptr < base + len)
        {
            UINT32 idx = (UINT32)((ptr - base) / h->xbox_inc);
            if (heap_out) *heap_out = h;
            if (idx_out) *idx_out = idx;
            if (host_out)
                host_out->ptr = h->host_cpu_start.ptr + (SIZE_T)idx * h->host_inc;
            found = true;
            break;
        }
    }
    LeaveCriticalSection(&dev->lock);
    return found;
}

bool xs_desc_resolve_gpu(struct xs_device *dev, D3D12_GPU_DESCRIPTOR_HANDLE handle,
        struct xs_desc_heap **heap_out, UINT32 *idx_out, D3D12_GPU_DESCRIPTOR_HANDLE *host_out)
{
    UINT64 ptr = handle.ptr;
    UINT32 i;
    bool found = false;

    if (!dev || !ptr) return false;

    EnterCriticalSection(&dev->lock);
    for (i = 0; i < dev->desc_heap_count; ++i)
    {
        struct xs_desc_heap *h = dev->desc_heaps[i];
        UINT64 base = (UINT64)(uintptr_t)h->shadow_cpu;
        UINT64 len = (UINT64)h->desc.NumDescriptors * h->xbox_inc;
        if (ptr >= base && ptr < base + len)
        {
            UINT32 idx = (UINT32)((ptr - base) / h->xbox_inc);
            if (heap_out) *heap_out = h;
            if (idx_out) *idx_out = idx;
            if (host_out)
                host_out->ptr = h->host_gpu_start.ptr + (UINT64)idx * h->host_inc;
            found = true;
            break;
        }
    }
    LeaveCriticalSection(&dev->lock);
    return found;
}

/* ============================================================================
 * ID3D12DescriptorHeap Function Table (12 slots, 0x60 bytes)
 * ============================================================================ */

static HRESULT WINAPI xs_dh_QueryInterface(struct xs_desc_heap *h, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &XS_IID_IGraphicsUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object) || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Pageable) || IsEqualGUID(riid, &IID_ID3D12DescriptorHeap))
    {
        InterlockedIncrement(&h->hdr.m_RefCount);
        *out = h;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI xs_dh_AddRef(struct xs_desc_heap *h) { return (ULONG)InterlockedIncrement(&h->hdr.m_RefCount); }
static ULONG WINAPI xs_dh_Release(struct xs_desc_heap *h)
{
    ULONG ref = (ULONG)InterlockedDecrement(&h->hdr.m_RefCount);
    if (!ref)
    {
        desc_heap_unregister(h->dev, h);
        if (h->host_heap) ID3D12DescriptorHeap_Release(h->host_heap);
        if (h->shadow_cpu) VirtualFree(h->shadow_cpu, 0, MEM_RELEASE);
        if (h->entries) HeapFree(GetProcessHeap(), 0, h->entries);
        xs_priv_destroy(&h->priv);
        xs_device_release(h->dev);
        HeapFree(GetProcessHeap(), 0, h);
    }
    return ref;
}

static HRESULT WINAPI xs_dh_GetPrivateData(struct xs_desc_heap *h, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&h->priv, g, sz, d); }
static HRESULT WINAPI xs_dh_SetPrivateData(struct xs_desc_heap *h, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&h->priv, g, sz, d); }
static HRESULT WINAPI xs_dh_SetPrivateDataInterface(struct xs_desc_heap *h, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&h->priv, g, d); }
static HRESULT WINAPI xs_dh_SetName(struct xs_desc_heap *h, LPCWSTR n) { if (h->host_heap && n) ID3D12DescriptorHeap_SetName(h->host_heap, n); return S_OK; }
static void WINAPI xs_dh_GetDevice(struct xs_desc_heap *h, REFIID riid, void **out) { if (out) { xs_device_addref(h->dev); *out = h->dev; } }
static void WINAPI xs_dh_GetDesc(struct xs_desc_heap *h, D3D12_DESCRIPTOR_HEAP_DESC *out) { if (out) *out = h->desc; }

/* 8-byte struct returns -> Xbox Monolithic C ABI returns directly in RAX! */
static D3D12_CPU_DESCRIPTOR_HANDLE WINAPI xs_dh_GetCPUStart(struct xs_desc_heap *h)
{
    D3D12_CPU_DESCRIPTOR_HANDLE ret;
    ret.ptr = (SIZE_T)h->shadow_cpu;
    return ret;
}

static D3D12_GPU_DESCRIPTOR_HANDLE WINAPI xs_dh_GetGPUStart(struct xs_desc_heap *h)
{
    D3D12_GPU_DESCRIPTOR_HANDLE ret;
    ret.ptr = (UINT64)(uintptr_t)h->shadow_cpu;
    return ret;
}

static UINT64 WINAPI xs_dh_GetSamplerBorderColorTableX(struct xs_desc_heap *h)
{
    return (UINT64)(uintptr_t)h->border_color_table;
}

static const void * const g_xs_desc_heap_vtbl[12] =
{
    xs_dh_QueryInterface,
    xs_dh_AddRef,
    xs_dh_Release,
    xs_dh_GetPrivateData,
    xs_dh_SetPrivateData,
    xs_dh_SetPrivateDataInterface,
    xs_dh_SetName,
    xs_dh_GetDevice,
    xs_dh_GetDesc,
    xs_dh_GetCPUStart,
    xs_dh_GetGPUStart,
    xs_dh_GetSamplerBorderColorTableX,
};

HRESULT xs_desc_heap_create(struct xs_device *dev, const D3D12_DESCRIPTOR_HEAP_DESC *desc,
        REFIID riid, void **out)
{
    struct xs_desc_heap *h;
    D3D12_DESCRIPTOR_HEAP_DESC host_desc;
    SIZE_T shadow_bytes;
    HRESULT hr;

    if (!desc || !out) return E_INVALIDARG;

    h = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*h));
    if (!h) return E_OUTOFMEMORY;

    h->hdr.m_pFunction = g_xs_desc_heap_vtbl;
    h->hdr.m_RefCount = 1;
    xs_priv_init(&h->priv);
    h->dev = dev;
    xs_device_addref(dev);
    h->desc = *desc;
    h->xbox_inc = xbox_inc_for_type(desc->Type);
    h->host_inc = ID3D12Device2_GetDescriptorHandleIncrementSize(dev->host_dev, desc->Type);

    host_desc = *desc;
    if (host_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || host_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
        host_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    /* Clamp huge Scarlett heap sizes safely to host limits if needed */
    if (host_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && host_desc.NumDescriptors > 2048)
        host_desc.NumDescriptors = 2048;
    if (host_desc.NumDescriptors == 0)
        host_desc.NumDescriptors = 1;

    hr = ID3D12Device2_CreateDescriptorHeap(dev->host_dev, &host_desc, &IID_ID3D12DescriptorHeap, (void **)&h->host_heap);
    if (FAILED(hr))
    {
        WARN("host CreateDescriptorHeap(type=%u, count=%u, flags=%#x) failed hr=%#x\n",
                host_desc.Type, host_desc.NumDescriptors, host_desc.Flags, (unsigned)hr);
        xs_dh_Release(h);
        return hr;
    }

    h->host_cpu_start = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(h->host_heap);
    if (host_desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
        h->host_gpu_start = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(h->host_heap);

    shadow_bytes = (SIZE_T)(desc->NumDescriptors ? desc->NumDescriptors : 1u) * h->xbox_inc;
    h->shadow_cpu = VirtualAlloc(NULL, shadow_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    h->entries = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
            (SIZE_T)(desc->NumDescriptors ? desc->NumDescriptors : 1u) * sizeof(*h->entries));
    if (!h->shadow_cpu || !h->entries)
    {
        xs_dh_Release(h);
        return E_OUTOFMEMORY;
    }

    desc_heap_register(dev, h);
    *out = h;
    return S_OK;
}

/* ============================================================================
 * View Creation & Descriptor Copy Bridging
 * ============================================================================ */

void xs_desc_create_cbv(struct xs_device *dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    D3D12_CONSTANT_BUFFER_VIEW_DESC host_desc;

    if (!xs_desc_resolve_cpu(dev, dst, &h, &idx, &host_dst))
        return;

    if (desc && desc->BufferLocation)
    {
        UINT64 off = 0;
        struct xs_resource *r = xs_va_lookup(dev, desc->BufferLocation, &off);
        host_desc = *desc;
        host_desc.BufferLocation = (r && r->host_va) ? (r->host_va + off) : desc->BufferLocation;
        ID3D12Device2_CreateConstantBufferView(dev->host_dev, &host_desc, host_dst);
        h->entries[idx].kind = XS_DESC_CBV;
        h->entries[idx].res = r;
        h->entries[idx].gpu_va = desc->BufferLocation;
        h->entries[idx].size_bytes = desc->SizeInBytes;
    }
    else
    {
        ID3D12Device2_CreateConstantBufferView(dev->host_dev, NULL, host_dst);
        h->entries[idx].kind = XS_DESC_CBV;
        h->entries[idx].res = NULL;
    }
}

void xs_desc_create_srv(struct xs_device *dev, struct xs_resource *res,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    D3D12_SHADER_RESOURCE_VIEW_DESC clean;
    const D3D12_SHADER_RESOURCE_VIEW_DESC *pdesc = NULL;

    if (!xs_desc_resolve_cpu(dev, dst, &h, &idx, &host_dst))
        return;

    if (desc)
    {
        clean = *desc;
        clean.Format = xs_sanitize_format(desc->Format);
        pdesc = &clean;
    }

    if ((res && res->host_res) || pdesc)
        ID3D12Device2_CreateShaderResourceView(dev->host_dev, res ? res->host_res : NULL, pdesc, host_dst);

    h->entries[idx].kind = XS_DESC_SRV;
    h->entries[idx].res = res;
    h->entries[idx].format = pdesc ? pdesc->Format : (res ? res->desc.Format : DXGI_FORMAT_UNKNOWN);
}

void xs_desc_create_placed_srv_x(struct xs_device *dev, struct xs_resource *res,
        const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC std_desc;
    if (!desc)
    {
        xs_desc_create_srv(dev, res, NULL, dst);
        return;
    }
    if (!res && desc->ResourceLocation)
        res = xs_va_lookup(dev, desc->ResourceLocation, NULL);

    memset(&std_desc, 0, sizeof(std_desc));
    std_desc.Format = xs_sanitize_format(desc->Format);
    std_desc.ViewDimension = desc->ViewDimension;
    std_desc.Shader4ComponentMapping = desc->Shader4ComponentMapping;
    memcpy(&std_desc.Buffer, &desc->Buffer, sizeof(std_desc) - offsetof(D3D12_SHADER_RESOURCE_VIEW_DESC, Buffer));
    xs_desc_create_srv(dev, res, &std_desc, dst);
}

void xs_desc_create_uav(struct xs_device *dev, struct xs_resource *res, struct xs_resource *counter,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    D3D12_UNORDERED_ACCESS_VIEW_DESC clean;
    const D3D12_UNORDERED_ACCESS_VIEW_DESC *pdesc = NULL;

    if (!xs_desc_resolve_cpu(dev, dst, &h, &idx, &host_dst))
        return;

    if (desc)
    {
        clean = *desc;
        clean.Format = xs_sanitize_format(desc->Format);
        pdesc = &clean;
    }

    if ((res && res->host_res) || pdesc)
        ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, res ? res->host_res : NULL,
                counter ? counter->host_res : NULL, pdesc, host_dst);

    h->entries[idx].kind = XS_DESC_UAV;
    h->entries[idx].res = res;
    h->entries[idx].format = pdesc ? pdesc->Format : (res ? res->desc.Format : DXGI_FORMAT_UNKNOWN);
}

void xs_desc_create_placed_uav_x(struct xs_device *dev, struct xs_resource *res,
        const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC std_desc;
    struct xs_resource *counter = NULL;
    if (!desc)
    {
        xs_desc_create_uav(dev, res, NULL, NULL, dst);
        return;
    }
    if (!res && desc->ResourceLocation)
        res = xs_va_lookup(dev, desc->ResourceLocation, NULL);
    if (desc->CounterResourceLocation)
        counter = xs_va_lookup(dev, desc->CounterResourceLocation, NULL);

    memset(&std_desc, 0, sizeof(std_desc));
    std_desc.Format = xs_sanitize_format(desc->Format);
    std_desc.ViewDimension = desc->ViewDimension;
    memcpy(&std_desc.Buffer, &desc->Buffer, sizeof(std_desc) - offsetof(D3D12_UNORDERED_ACCESS_VIEW_DESC, Buffer));
    xs_desc_create_uav(dev, res, counter, &std_desc, dst);
}

void xs_desc_create_rtv(struct xs_device *dev, struct xs_resource *res,
        const D3D12_RENDER_TARGET_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    D3D12_RENDER_TARGET_VIEW_DESC clean;
    const D3D12_RENDER_TARGET_VIEW_DESC *pdesc = NULL;

    if (!xs_desc_resolve_cpu(dev, dst, &h, &idx, &host_dst))
        return;

    if (desc)
    {
        clean = *desc;
        clean.Format = xs_sanitize_format(desc->Format);
        pdesc = &clean;
    }

    if ((res && res->host_res) || pdesc)
        ID3D12Device2_CreateRenderTargetView(dev->host_dev, res ? res->host_res : NULL, pdesc, host_dst);

    h->entries[idx].kind = XS_DESC_RTV;
    h->entries[idx].res = res;
    h->entries[idx].format = pdesc ? pdesc->Format : (res ? res->desc.Format : DXGI_FORMAT_UNKNOWN);
}

void xs_desc_create_dsv(struct xs_device *dev, struct xs_resource *res,
        const D3D12_DEPTH_STENCIL_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    D3D12_DEPTH_STENCIL_VIEW_DESC clean;
    const D3D12_DEPTH_STENCIL_VIEW_DESC *pdesc = NULL;

    if (!xs_desc_resolve_cpu(dev, dst, &h, &idx, &host_dst))
        return;

    if (desc)
    {
        clean = *desc;
        clean.Format = xs_sanitize_format(desc->Format);
        pdesc = &clean;
    }

    if ((res && res->host_res) || pdesc)
        ID3D12Device2_CreateDepthStencilView(dev->host_dev, res ? res->host_res : NULL, pdesc, host_dst);

    h->entries[idx].kind = XS_DESC_DSV;
    h->entries[idx].res = res;
    h->entries[idx].format = pdesc ? pdesc->Format : (res ? res->desc.Format : DXGI_FORMAT_UNKNOWN);
}

void xs_desc_create_sampler(struct xs_device *dev, const D3D12_SAMPLER_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};

    if (!desc || !xs_desc_resolve_cpu(dev, dst, &h, &idx, &host_dst))
        return;

    ID3D12Device2_CreateSampler(dev->host_dev, desc, host_dst);
    h->entries[idx].kind = XS_DESC_SAMPLER;
}

void xs_desc_create_sampler_x(struct xs_device *dev, const D3D12XBOX_SAMPLER_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_SAMPLER_DESC s;
    if (!desc) return;
    memset(&s, 0, sizeof(s));
    if (desc->MaxAnisotropy > 1)
        s.Filter = (desc->FilterMode == 1) ? D3D12_FILTER_COMPARISON_ANISOTROPIC : D3D12_FILTER_ANISOTROPIC;
    else
        s.Filter = (desc->FilterMode == 1) ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    s.AddressU = desc->AddressU ? desc->AddressU : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    s.AddressV = desc->AddressV ? desc->AddressV : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    s.AddressW = desc->AddressW ? desc->AddressW : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    s.MipLODBias = desc->MipLODBias;
    s.MaxAnisotropy = desc->MaxAnisotropy ? desc->MaxAnisotropy : 1;
    s.ComparisonFunc = desc->ComparisonFunc ? desc->ComparisonFunc : D3D12_COMPARISON_FUNC_NEVER;
    memcpy(s.BorderColor, desc->BorderColor, sizeof(s.BorderColor));
    s.MinLOD = desc->MinLOD;
    s.MaxLOD = desc->MaxLOD;
    xs_desc_create_sampler(dev, &s, dst);
}

void xs_desc_copy_simple(struct xs_device *dev, UINT count,
        D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src,
        D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    struct xs_desc_heap *dh = NULL, *sh = NULL;
    UINT32 di = 0, si = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0}, host_src = {0};

    if (!count) return;
    if (!xs_desc_resolve_cpu(dev, dst, &dh, &di, &host_dst)) return;
    if (!xs_desc_resolve_cpu(dev, src, &sh, &si, &host_src)) return;

    if (di + count > dh->desc.NumDescriptors) count = dh->desc.NumDescriptors - di;
    if (si + count > sh->desc.NumDescriptors) count = sh->desc.NumDescriptors - si;

    ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, count, host_dst, host_src, type);
    memcpy(&dh->entries[di], &sh->entries[si], count * sizeof(struct xs_desc_entry));
    memcpy(dh->shadow_cpu + (SIZE_T)di * dh->xbox_inc,
           sh->shadow_cpu + (SIZE_T)si * sh->xbox_inc,
           (SIZE_T)count * dh->xbox_inc);
}

void xs_desc_copy(struct xs_device *dev,
        UINT num_dst, const D3D12_CPU_DESCRIPTOR_HANDLE *dst_starts, const UINT *dst_sizes,
        UINT num_src, const D3D12_CPU_DESCRIPTOR_HANDLE *src_starts, const UINT *src_sizes,
        D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    UINT di_r = 0, si_r = 0;
    UINT d_off = 0, s_off = 0;
    UINT32 inc = xbox_inc_for_type(type);

    while (di_r < num_dst && si_r < num_src)
    {
        UINT d_rem = (dst_sizes ? dst_sizes[di_r] : 1u) - d_off;
        UINT s_rem = (src_sizes ? src_sizes[si_r] : 1u) - s_off;
        UINT n = (d_rem < s_rem) ? d_rem : s_rem;
        if (n)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE dh, sh;
            dh.ptr = dst_starts[di_r].ptr + (SIZE_T)d_off * inc;
            sh.ptr = src_starts[si_r].ptr + (SIZE_T)s_off * inc;
            xs_desc_copy_simple(dev, n, dh, sh, type);
        }
        d_off += n;
        s_off += n;
        if (d_off >= (dst_sizes ? dst_sizes[di_r] : 1u)) { di_r++; d_off = 0; }
        if (s_off >= (src_sizes ? src_sizes[si_r] : 1u)) { si_r++; s_off = 0; }
    }
}

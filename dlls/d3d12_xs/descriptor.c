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

typedef void *(WINAPI *PFN_XS_XMEM_ALLOC)(SIZE_T size, ULONGLONG attributes);
typedef void  (WINAPI *PFN_XS_XMEM_FREE)(void *addr, ULONGLONG attributes);

/* XALLOC_ATTRIBUTES for D3D12 descriptor heap backing:
 * BYTE2 (bits [23:16]) = 0x80 (eXALLOCAllocatorId_D3D = 128), low bits [13:0] = 4 (descriptor heap). */
#define XS_XMEM_DESC_HEAP_ATTR 0x00800004ull

static void *xs_alloc_desc_heap_mem(SIZE_T bytes, bool *from_xmem)
{
    HMODULE xmem = GetModuleHandleW(L"xmem.dll");
    if (xmem)
    {
        PFN_XS_XMEM_ALLOC fn = (PFN_XS_XMEM_ALLOC)GetProcAddress(xmem, "XMemAlloc");
        if (fn)
        {
            void *p = fn(bytes, XS_XMEM_DESC_HEAP_ATTR);
            if (p)
            {
                *from_xmem = true;
                return p;
            }
        }
    }
    *from_xmem = false;
    return VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

static void xs_free_desc_heap_mem(void *ptr, bool from_xmem)
{
    if (!ptr) return;
    if (from_xmem)
    {
        HMODULE xmem = GetModuleHandleW(L"xmem.dll");
        if (xmem)
        {
            PFN_XS_XMEM_FREE fn = (PFN_XS_XMEM_FREE)GetProcAddress(xmem, "XMemFree");
            if (fn) { fn(ptr, XS_XMEM_DESC_HEAP_ATTR); return; }
        }
        return;
    }
    VirtualFree(ptr, 0, MEM_RELEASE);
}

static LONG g_next_heap_id = 0;

static void stamp_shadow_token(struct xs_desc_heap *h, UINT32 idx)
{
    struct xs_desc_token tok;
    UINT32 gen;
    if (!h || !h->shadow_cpu || idx >= h->desc.NumDescriptors) return;
    gen = ++h->entries[idx].gen;
    if (!gen) gen = ++h->entries[idx].gen;
    tok.magic   = XS_DESC_TOKEN_MAGIC;
    tok.heap_id = h->heap_id;
    tok.index   = idx;
    tok.gen     = gen;
    memcpy(h->shadow_cpu + (SIZE_T)idx * h->xbox_inc, &tok, sizeof(tok));
    h->entries[idx].mirrored_src_heap_id = h->heap_id;
    h->entries[idx].mirrored_src_idx = idx;
    h->entries[idx].mirrored_src_gen = gen;
}

static struct xs_desc_heap *find_heap_by_id(struct xs_device *dev, UINT32 heap_id)
{
    UINT32 i;
    struct xs_desc_heap *found = NULL;
    EnterCriticalSection(&dev->lock);
    for (i = 0; i < dev->desc_heap_count; ++i)
    {
        if (dev->desc_heaps[i]->heap_id == heap_id)
        {
            found = dev->desc_heaps[i];
            break;
        }
    }
    LeaveCriticalSection(&dev->lock);
    return found;
}

static UINT32 xs_dxgi_format_bytes(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:     return 16;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:        return 12;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:           return 8;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:             return 2;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:              return 1;
    default:                                return 4;
    }
}

/* Stage live CPU bytes of an unmapped CreatePlacedResourceX / CreatePlacedShaderResourceViewX
 * buffer SRV at exact Scarlett VA `src_va` into the 64MB host UMA transient ring and bind a VkBufferView. */
static bool xs_create_staged_buf_srv(struct xs_device *dev, UINT64 src_va, UINT64 byte_len,
        DXGI_FORMAT fmt, UINT32 stride, UINT32 buf_flags,
        UINT32 comp_map, D3D12_CPU_DESCRIPTOR_HANDLE host_dst)
{
    UINT32 elem_bytes;
    bool is_raw_or_struct = false;
    UINT64 staged_off;
    D3D12_GPU_VIRTUAL_ADDRESS staged_va;
    D3D12_SHADER_RESOURCE_VIEW_DESC sdesc;

    if (!dev || !src_va || !byte_len)
        return false;

    if (stride)
    {
        elem_bytes = stride;
        is_raw_or_struct = true;
    }
    else if (buf_flags & D3D12_BUFFER_SRV_FLAG_RAW)
    {
        elem_bytes = 4;
        is_raw_or_struct = true;
    }
    else
    {
        elem_bytes = xs_dxgi_format_bytes(fmt);
        if (!elem_bytes) elem_bytes = 4;
    }

    if (byte_len > 4ull * 1024 * 1024) byte_len = 4ull * 1024 * 1024;

    staged_va = xs_va_to_host_sized(dev, src_va, byte_len);
    if (!dev->transient_buf || !staged_va || staged_va < dev->transient_gpu_va
            || staged_va >= dev->transient_gpu_va + dev->transient_size)
        return false;

    staged_off = staged_va - dev->transient_gpu_va;
    memset(&sdesc, 0, sizeof(sdesc));
    sdesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sdesc.Shader4ComponentMapping = comp_map ? comp_map : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (is_raw_or_struct || (staged_off % elem_bytes) != 0)
    {
        sdesc.Format = DXGI_FORMAT_R32_TYPELESS;
        sdesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        sdesc.Buffer.StructureByteStride = 0;
        sdesc.Buffer.FirstElement = staged_off / 4;
        sdesc.Buffer.NumElements = (UINT)((byte_len + 3) / 4);
    }
    else
    {
        sdesc.Format = fmt;
        sdesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        sdesc.Buffer.StructureByteStride = 0;
        sdesc.Buffer.FirstElement = staged_off / elem_bytes;
        sdesc.Buffer.NumElements = (UINT)(byte_len / elem_bytes);
    }
    ID3D12Device2_CreateShaderResourceView(dev->host_dev, dev->transient_buf, &sdesc, host_dst);
    return true;
}

/* Map an Xbox descriptor index into the bounded host Vulkan descriptor heap.
 * When a Scarlett shader-visible heap exceeds Vulkan's 1M descriptor set limit
 * (e.g. 1,245,184 > 983,040), fold upper transient ring indices into the upper
 * half [491,520 .. 983,039] (both 4096-aligned) so low persistent static slots
 * are never clobbered and no frames are dropped when the ring crosses 1M. */
static UINT32 xs_desc_host_index(const struct xs_desc_heap *h, UINT32 xbox_idx)
{
    if (!h || !h->host_num_descs) return 0;
    if (xbox_idx < h->host_num_descs) return xbox_idx;
    if (h->host_num_descs > 491520u)
    {
        UINT32 win = h->host_num_descs - 491520u;
        return 491520u + ((xbox_idx - h->host_num_descs) % win);
    }
    return xbox_idx % h->host_num_descs;
}

/* Mirror any CPU-memcpy'd Scarlett descriptors (or raw AMD V# buffer descriptors)
 * from shadow_cpu into the host Vulkan descriptor heap before GPU draw/dispatch! */
void xs_desc_sync_range(struct xs_device *dev, struct xs_desc_heap *dst_heap, UINT32 start_idx, UINT32 count)
{
    UINT32 k;
    if (!dev || !dst_heap || !dst_heap->shadow_cpu || !dst_heap->host_heap) return;
    if (start_idx >= dst_heap->desc.NumDescriptors) return;
    if (start_idx + count > dst_heap->desc.NumDescriptors)
        count = dst_heap->desc.NumDescriptors - start_idx;

    for (k = 0; k < count; ++k)
    {
        UINT32 idx = start_idx + k;
        UINT32 host_idx = xs_desc_host_index(dst_heap, idx);
        bool folded = (host_idx != idx);
        const UINT32 *dw = (const UINT32 *)(dst_heap->shadow_cpu + (SIZE_T)idx * dst_heap->xbox_inc);
        if (dw[0] == XS_DESC_TOKEN_MAGIC)
        {
            UINT32 src_hid = dw[1], src_idx = dw[2], src_gen = dw[3];
            struct xs_desc_entry *de = &dst_heap->entries[idx];
            bool same_tok = (!folded && de->mirrored_src_heap_id == src_hid && de->mirrored_src_idx == src_idx
                    && de->mirrored_src_gen == src_gen);
            if (same_tok && de->kind != XS_DESC_CBV && !de->is_buf_srv)
                continue;
            {
                struct xs_desc_heap *sh = (src_hid == dst_heap->heap_id) ? dst_heap : find_heap_by_id(dev, src_hid);
                if (sh && sh->host_heap && src_idx < sh->desc.NumDescriptors
                        && sh->desc.Type == dst_heap->desc.Type)
                {
                    const struct xs_desc_entry *se = &sh->entries[src_idx];
                    D3D12_CPU_DESCRIPTOR_HANDLE hdst, hsrc;
                    hdst.ptr = dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc;
                    if (se->kind == XS_DESC_CBV && se->gpu_va && se->size_bytes)
                    {
                        /* Re-stage live CPU CBV bytes on bind so post-creation CPU writes are always visible */
                        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
                        cbv.SizeInBytes = (se->size_bytes + 255u) & ~255u;
                        cbv.BufferLocation = xs_va_to_host_sized(dev, se->gpu_va, cbv.SizeInBytes);
                        ID3D12Device2_CreateConstantBufferView(dev->host_dev, &cbv, hdst);
                    }
                    else if (se->kind == XS_DESC_SRV && se->is_buf_srv && se->gpu_va && se->size_bytes
                            && xs_create_staged_buf_srv(dev, se->gpu_va, se->size_bytes, se->format,
                                    se->srv_stride, se->srv_buf_flags, se->srv_comp_map, hdst))
                    {
                        /* Live CPU bytes of placed buffer SRV freshly staged */
                    }
                    else if (!same_tok)
                    {
                        UINT32 src_host_idx = xs_desc_host_index(sh, src_idx);
                        hsrc.ptr = sh->host_cpu_start.ptr + (SIZE_T)src_host_idx * sh->host_inc;
                        ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, 1, hdst, hsrc, dst_heap->desc.Type);
                    }
                    if (!same_tok)
                    {
                        de->kind = se->kind;
                        de->res = se->res;
                        de->gpu_va = se->gpu_va;
                        de->size_bytes = se->size_bytes;
                        de->format = se->format;
                        de->is_buf_srv = se->is_buf_srv;
                        de->srv_first_elem = se->srv_first_elem;
                        de->srv_num_elems = se->srv_num_elems;
                        de->srv_stride = se->srv_stride;
                        de->srv_buf_flags = se->srv_buf_flags;
                        de->srv_comp_map = se->srv_comp_map;
                        de->mirrored_src_heap_id = src_hid;
                        de->mirrored_src_idx = src_idx;
                        de->mirrored_src_gen = src_gen;
                    }
                }
            }
        }
        else if (dst_heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
                && (dw[0] || dw[1] || dw[2] || dw[3]))
        {
            /* Raw inline RDNA2 V# 4-dword buffer descriptor written directly by title CPU:
             * dw[0] = base_lo, dw[1] = base_hi[15:0] | stride[29:16], dw[2] = num_records (bytes when stride=0) */
            UINT64 raw_va = (UINT64)dw[0] | (((UINT64)(dw[1] & 0xffffu)) << 32);
            UINT32 num_rec = dw[2];
            UINT32 stride = (dw[1] >> 16) & 0x3fffu;
            UINT32 byte_sz = stride ? (num_rec * stride) : num_rec;
            if (raw_va >= 0x10000ull && raw_va < 0x0000800000000000ull && byte_sz > 0 && byte_sz <= 65536u
                    && (dw[4] == 0 && dw[5] == 0 && dw[6] == 0 && dw[7] == 0))
            {
                D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
                D3D12_CPU_DESCRIPTOR_HANDLE hdst;
                UINT32 aligned_sz = (byte_sz + 255u) & ~255u;
                cbv.BufferLocation = xs_va_to_host_sized(dev, raw_va, aligned_sz);
                cbv.SizeInBytes = aligned_sz;
                hdst.ptr = dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc;
                ID3D12Device2_CreateConstantBufferView(dev->host_dev, &cbv, hdst);
                dst_heap->entries[idx].kind = XS_DESC_CBV;
                dst_heap->entries[idx].gpu_va = raw_va;
                dst_heap->entries[idx].size_bytes = aligned_sz;
            }
        }
    }
}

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
            UINT32 host_idx = xs_desc_host_index(h, idx);
            if (heap_out) *heap_out = h;
            if (idx_out) *idx_out = idx;
            if (host_out)
                host_out->ptr = h->host_cpu_start.ptr + (SIZE_T)host_idx * h->host_inc;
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
            UINT32 host_idx = xs_desc_host_index(h, idx);
            if (heap_out) *heap_out = h;
            if (idx_out) *idx_out = idx;
            if (host_out)
                host_out->ptr = h->host_gpu_start.ptr + (UINT64)host_idx * h->host_inc;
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
        if (h->shadow_cpu) xs_free_desc_heap_mem(h->shadow_cpu, h->shadow_from_xmem);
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
    h->heap_id = (UINT32)InterlockedIncrement(&g_next_heap_id);
    h->xbox_inc = xbox_inc_for_type(desc->Type);
    h->host_inc = ID3D12Device2_GetDescriptorHandleIncrementSize(dev->host_dev, desc->Type);

    host_desc = *desc;
    if (host_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || host_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
        host_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    /* Clamp huge Scarlett heap sizes safely to host Vulkan descriptor set limits */
    if (host_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && host_desc.NumDescriptors > 2048)
        host_desc.NumDescriptors = 2048;
    if (host_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && (host_desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            && host_desc.NumDescriptors > 983040u)
        host_desc.NumDescriptors = 983040u;
    if (host_desc.NumDescriptors == 0)
        host_desc.NumDescriptors = 1;
    h->host_num_descs = host_desc.NumDescriptors;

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
    h->shadow_cpu = (BYTE *)xs_alloc_desc_heap_mem(shadow_bytes, &h->shadow_from_xmem);
    h->entries = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
            (SIZE_T)(desc->NumDescriptors ? desc->NumDescriptors : 1u) * sizeof(*h->entries));
    if (!h->shadow_cpu || !h->entries)
    {
        xs_dh_Release(h);
        return E_OUTOFMEMORY;
    }

    /* Pre-seed slot 0 of shader-visible sampler heaps with a valid default linear clamp sampler
     * so inline Scarlett static-sampler shaders always sample through a valid Vulkan sampler! */
    if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
    {
        D3D12_SAMPLER_DESC def_s;
        memset(&def_s, 0, sizeof(def_s));
        def_s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        def_s.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        def_s.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        def_s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        def_s.MaxAnisotropy = 1;
        def_s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        def_s.MinLOD = 0.0f;
        def_s.MaxLOD = 3.402823466e+38f;
        ID3D12Device2_CreateSampler(dev->host_dev, &def_s, h->host_cpu_start);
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
        UINT32 aligned_sz = desc->SizeInBytes ? ((desc->SizeInBytes + 255u) & ~255u) : 256u;
        struct xs_resource *r = xs_va_lookup(dev, desc->BufferLocation, &off);
        host_desc = *desc;
        host_desc.SizeInBytes = aligned_sz;
        host_desc.BufferLocation = xs_va_to_host_sized(dev, desc->BufferLocation, aligned_sz);
        ID3D12Device2_CreateConstantBufferView(dev->host_dev, &host_desc, host_dst);
        h->entries[idx].kind = XS_DESC_CBV;
        h->entries[idx].res = r;
        h->entries[idx].gpu_va = desc->BufferLocation;
        h->entries[idx].size_bytes = desc->SizeInBytes;
        h->entries[idx].is_buf_srv = false;
    }
    else
    {
        ID3D12Device2_CreateConstantBufferView(dev->host_dev, NULL, host_dst);
        h->entries[idx].kind = XS_DESC_CBV;
        h->entries[idx].res = NULL;
        h->entries[idx].gpu_va = 0;
        h->entries[idx].size_bytes = 0;
        h->entries[idx].is_buf_srv = false;
    }
    stamp_shadow_token(h, idx);
}

static void xs_desc_create_srv_ex(struct xs_device *dev, struct xs_resource *res,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, UINT64 placed_va, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    D3D12_SHADER_RESOURCE_VIEW_DESC clean;
    const D3D12_SHADER_RESOURCE_VIEW_DESC *pdesc = NULL;
    bool staged = false;
    UINT64 buf_src_va = 0, buf_byte_len = 0;

    if (!xs_desc_resolve_cpu(dev, dst, &h, &idx, &host_dst))
        return;

    if (desc)
    {
        clean = *desc;
        clean.Format = xs_sanitize_format(desc->Format);
        pdesc = &clean;
    }

    h->entries[idx].is_buf_srv = false;
    h->entries[idx].gpu_va = 0;
    h->entries[idx].size_bytes = 0;
    if (pdesc && pdesc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER && pdesc->Buffer.NumElements)
    {
        UINT64 base_va = placed_va;
        if (!base_va && res && res->is_placed_x && res->cpu_ptr && !res->mapped_upload_ptr
                && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
            base_va = res->xbox_va;
        if (base_va)
        {
            UINT32 elem_bytes = pdesc->Buffer.StructureByteStride;
            if (!elem_bytes)
                elem_bytes = (pdesc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? 4u : xs_dxgi_format_bytes(pdesc->Format);
            if (!elem_bytes) elem_bytes = 4;
            buf_src_va = base_va + pdesc->Buffer.FirstElement * (UINT64)elem_bytes;
            buf_byte_len = (UINT64)pdesc->Buffer.NumElements * (UINT64)elem_bytes;
            if (buf_byte_len > 4ull * 1024 * 1024) buf_byte_len = 4ull * 1024 * 1024;
            h->entries[idx].is_buf_srv = true;
            h->entries[idx].gpu_va = buf_src_va;
            h->entries[idx].size_bytes = (UINT32)buf_byte_len;
            h->entries[idx].srv_first_elem = pdesc->Buffer.FirstElement;
            h->entries[idx].srv_num_elems = pdesc->Buffer.NumElements;
            h->entries[idx].srv_stride = pdesc->Buffer.StructureByteStride;
            h->entries[idx].srv_buf_flags = pdesc->Buffer.Flags;
            h->entries[idx].srv_comp_map = pdesc->Shader4ComponentMapping;
            staged = xs_create_staged_buf_srv(dev, buf_src_va, buf_byte_len, pdesc->Format,
                    pdesc->Buffer.StructureByteStride, pdesc->Buffer.Flags,
                    pdesc->Shader4ComponentMapping, host_dst);
        }
    }
    if (!staged && ((res && res->host_res) || pdesc))
        ID3D12Device2_CreateShaderResourceView(dev->host_dev, res ? res->host_res : NULL, pdesc, host_dst);

    h->entries[idx].kind = XS_DESC_SRV;
    h->entries[idx].res = res;
    h->entries[idx].format = pdesc ? pdesc->Format : (res ? res->desc.Format : DXGI_FORMAT_UNKNOWN);
    stamp_shadow_token(h, idx);
}

void xs_desc_create_srv(struct xs_device *dev, struct xs_resource *res,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_srv_ex(dev, res, desc, 0, dst);
}

void xs_desc_create_placed_srv_x(struct xs_device *dev, struct xs_resource *res,
        const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC std_desc;
    UINT64 placed_va = 0;
    if (!desc)
    {
        xs_desc_create_srv_ex(dev, res, NULL, 0, dst);
        return;
    }
    placed_va = desc->ResourceLocation;
    if (!res && placed_va)
        res = xs_va_lookup(dev, placed_va, NULL);

    memset(&std_desc, 0, sizeof(std_desc));
    std_desc.Format = xs_sanitize_format(desc->Format);
    std_desc.ViewDimension = desc->ViewDimension;
    std_desc.Shader4ComponentMapping = desc->Shader4ComponentMapping;
    memcpy(&std_desc.Buffer, &desc->Buffer, sizeof(std_desc) - offsetof(D3D12_SHADER_RESOURCE_VIEW_DESC, Buffer));
    xs_desc_create_srv_ex(dev, res, &std_desc, placed_va, dst);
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
    h->entries[idx].is_buf_srv = false;
    h->entries[idx].format = pdesc ? pdesc->Format : (res ? res->desc.Format : DXGI_FORMAT_UNKNOWN);
    stamp_shadow_token(h, idx);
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
    h->entries[idx].is_buf_srv = false;
    stamp_shadow_token(h, idx);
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

    if (di + count <= dh->host_num_descs && si + count <= sh->host_num_descs)
    {
        ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, count, host_dst, host_src, type);
    }
    else
    {
        UINT k;
        for (k = 0; k < count; ++k)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE hd, hs;
            hd.ptr = dh->host_cpu_start.ptr + (SIZE_T)xs_desc_host_index(dh, di + k) * dh->host_inc;
            hs.ptr = sh->host_cpu_start.ptr + (SIZE_T)xs_desc_host_index(sh, si + k) * sh->host_inc;
            ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, 1, hd, hs, type);
        }
    }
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

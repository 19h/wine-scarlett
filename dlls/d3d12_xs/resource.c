/*
 * Xbox Series X|S Direct3D 12 Runtime - Resources, Heaps & Unified XMem VA Registry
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

/* ============================================================================
 * Format & Resource Desc Sanitization (Xbox Scarlett -> Host D3D12/Vulkan)
 * ============================================================================ */

DXGI_FORMAT xs_sanitize_format(DXGI_FORMAT fmt)
{
    switch ((UINT32)fmt)
    {
    case 116: /* XG_FORMAT_R10G10B10_7E3_A2_FLOAT */
    case 117: /* XG_FORMAT_R10G10B10_6E4_A2_FLOAT */
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case 118: /* XG_FORMAT_D16_UNORM_S8_UINT */
        return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case 119: /* XG_FORMAT_R16_UNORM_X8_TYPELESS */
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case 120: /* XG_FORMAT_X16_TYPELESS_G8_UINT */
        return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    case 189: /* XG_FORMAT_R10G10B10_SNORM_A2_UNORM */
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case 190: /* XG_FORMAT_R4G4_UNORM */
        return DXGI_FORMAT_R8_UNORM;
    case 191: /* XG_FORMAT_R24G8_UNORM */
        return DXGI_FORMAT_R24G8_TYPELESS;
    default:
        return fmt;
    }
}

void xs_sanitize_resource_desc(const D3D12_RESOURCE_DESC *src, D3D12_RESOURCE_DESC *dst,
        UINT32 *xg_layout_out, bool *is_tiled_out)
{
    UINT32 raw_layout = (UINT32)src->Layout;
    *dst = *src;
    dst->Format = xs_sanitize_format(src->Format);
    dst->Flags = (D3D12_RESOURCE_FLAGS)((UINT32)src->Flags & 0x000000ffu);

    if (xg_layout_out) *xg_layout_out = raw_layout;

    if (dst->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        dst->Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        dst->Alignment = 0;
        dst->Height = 1;
        dst->DepthOrArraySize = 1;
        dst->MipLevels = 1;
        dst->SampleDesc.Count = 1;
        dst->SampleDesc.Quality = 0;
        if (is_tiled_out) *is_tiled_out = false;
    }
    else
    {
        if (is_tiled_out)
            *is_tiled_out = (raw_layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR && raw_layout != 0x100u);
        dst->Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        dst->Alignment = 0;
        if (!dst->SampleDesc.Count) dst->SampleDesc.Count = 1;
        if (!dst->DepthOrArraySize) dst->DepthOrArraySize = 1;
        if (!dst->Height) dst->Height = 1;
    }
}

static UINT64 estimate_resource_bytes(struct xs_device *dev, const D3D12_RESOURCE_DESC *desc)
{
    D3D12_RESOURCE_DESC clean;
    D3D12_RESOURCE_ALLOCATION_INFO info;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        return (desc->Width + 255ull) & ~255ull;
    {
        void *comp = NULL;
        if (SUCCEEDED(XGCreateTextureComputer(desc, &comp)) && comp)
        {
            void *const *vt = *(void *const *const *)comp;
            UINT64 sz = ((UINT64 (__cdecl *)(void *))vt[3])(comp); /* GetResourceSizeBytes */
            ((ULONG (__cdecl *)(void *))vt[1])(comp);              /* Release */
            if (sz) return sz;
        }
    }
    xs_sanitize_resource_desc(desc, &clean, NULL, NULL);
    if (dev && dev->host_dev)
    {
        info = ID3D12Device2_GetResourceAllocationInfo(dev->host_dev, 0, 1, &clean);
        if (info.SizeInBytes)
            return info.SizeInBytes;
    }
    return ((desc->Width * (UINT64)(desc->Height ? desc->Height : 1) * 4ull) + 65535ull) & ~65535ull;
}

/* ============================================================================
 * Unified VA Registry (Scarlett CPU/GPU VA <-> xs_resource)
 * ============================================================================ */

static void xs_va_register(struct xs_device *dev, struct xs_resource *res)
{
    if (!dev || !res || !res->xbox_va || !res->size_bytes)
        return;

    EnterCriticalSection(&dev->lock);
    if (dev->va_count == dev->va_cap)
    {
        UINT32 new_cap = dev->va_cap ? dev->va_cap * 2 : 256;
        struct xs_va_node *n = HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, dev->va_nodes,
                new_cap * sizeof(*n));
        if (!n && !dev->va_nodes)
            n = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, new_cap * sizeof(*n));
        if (n)
        {
            dev->va_nodes = n;
            dev->va_cap = new_cap;
        }
    }
    if (dev->va_count < dev->va_cap)
    {
        dev->va_nodes[dev->va_count].base = res->xbox_va;
        dev->va_nodes[dev->va_count].size = res->size_bytes;
        dev->va_nodes[dev->va_count].res = res;
        dev->va_count++;
    }
    LeaveCriticalSection(&dev->lock);
}

static void xs_va_unregister(struct xs_device *dev, struct xs_resource *res)
{
    UINT32 i;
    if (!dev || !res) return;

    EnterCriticalSection(&dev->lock);
    for (i = 0; i < dev->va_count; ++i)
    {
        if (dev->va_nodes[i].res == res)
        {
            dev->va_nodes[i] = dev->va_nodes[--dev->va_count];
            break;
        }
    }
    LeaveCriticalSection(&dev->lock);
}

struct xs_resource *xs_va_lookup(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 *offset_out)
{
    struct xs_resource *found = NULL;
    UINT32 i;
    if (!dev || !va) return NULL;

    EnterCriticalSection(&dev->lock);
    /* Search newest-first so aliased placed resources resolve to the most recently created view */
    for (i = dev->va_count; i > 0; --i)
    {
        const struct xs_va_node *n = &dev->va_nodes[i - 1];
        if (va >= n->base && va < n->base + n->size)
        {
            found = n->res;
            if (offset_out) *offset_out = va - n->base;
            break;
        }
    }
    LeaveCriticalSection(&dev->lock);
    return found;
}

/* Return number of contiguous committed CPU-readable bytes starting at ptr (up to max_bytes). */
static UINT64 readable_bytes_at(const void *ptr, UINT64 max_bytes)
{
    const BYTE *cur = (const BYTE *)ptr;
    UINT64 total = 0;
    MEMORY_BASIC_INFORMATION mbi;

    if (!ptr || !max_bytes) return 0;
    while (total < max_bytes)
    {
        SIZE_T q = VirtualQuery(cur, &mbi, sizeof(mbi));
        DWORD p;
        UINT64 avail;
        if (!q || mbi.State != MEM_COMMIT || !mbi.RegionSize)
            break;
        p = mbi.Protect;
        if ((p & (PAGE_GUARD | PAGE_NOACCESS)) ||
            !(p & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                   PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
            break;
        if ((const BYTE *)mbi.BaseAddress + mbi.RegionSize <= cur)
            break;
        avail = (UINT64)(((const BYTE *)mbi.BaseAddress + mbi.RegionSize) - cur);
        if (avail >= max_bytes - total)
            return max_bytes;
        total += avail;
        cur += avail;
    }
    return total;
}

/* Verify every page of [ptr, ptr + size) is currently committed & CPU-readable
 * (Scarlett TileHeap frequently unmaps physical tiles via XMemMapPhysicalPagesScatter
 * while placed ID3D12Resource wrappers remain alive). */
static bool is_memory_readable(const void *ptr, UINT64 size)
{
    return size && readable_bytes_at(ptr, size) >= size;
}

static bool ensure_transient_ring_locked(struct xs_device *dev)
{
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC rd;
    void *mapped = NULL;
    HRESULT hr;

    if (dev->transient_buf) return true;
    if (!dev->host_dev) return false;

    memset(&hp, 0, sizeof(hp));
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;

    memset(&rd, 0, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Alignment = 0;
    rd.Width = 64ull * 1024 * 1024;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    hr = ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&dev->transient_buf);
    if (FAILED(hr) || !dev->transient_buf)
    {
        WARN("Failed to create 64MB transient UMA staging buffer hr=%#x\n", (unsigned)hr);
        return false;
    }

    if (FAILED(ID3D12Resource_Map(dev->transient_buf, 0, NULL, &mapped)) || !mapped)
    {
        ID3D12Resource_Release(dev->transient_buf);
        dev->transient_buf = NULL;
        return false;
    }

    dev->transient_ptr = (BYTE *)mapped;
    dev->transient_gpu_va = ID3D12Resource_GetGPUVirtualAddress(dev->transient_buf);
    dev->transient_size = rd.Width;
    dev->transient_head = 4096;
    memset(dev->transient_ptr, 0, 4096); /* offset 0..4095 reserved as valid zeroed scratch page */
    TRACE("Allocated 64MB Scarlett UMA transient staging ring host_va=%#I64x\n", dev->transient_gpu_va);
    return true;
}

D3D12_GPU_VIRTUAL_ADDRESS xs_stage_cpu_bytes(struct xs_device *dev, const void *src, UINT64 byte_size)
{
    UINT64 alloc_sz, dst_off;
    D3D12_GPU_VIRTUAL_ADDRESS out_va;
    if (!dev || !src || !byte_size) return 0;

    EnterCriticalSection(&dev->lock);
    if (!ensure_transient_ring_locked(dev))
    {
        LeaveCriticalSection(&dev->lock);
        return 0;
    }
    alloc_sz = (byte_size + 255ull) & ~255ull;
    if (alloc_sz > dev->transient_size - 4096) alloc_sz = dev->transient_size - 4096;
    if (dev->transient_head + alloc_sz > dev->transient_size)
        dev->transient_head = 4096;
    dst_off = dev->transient_head;
    dev->transient_head += alloc_sz;
    if (byte_size > alloc_sz) byte_size = alloc_sz;
    memcpy(dev->transient_ptr + dst_off, src, (SIZE_T)byte_size);
    out_va = dev->transient_gpu_va + dst_off;
    LeaveCriticalSection(&dev->lock);
    return out_va;
}

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_sized(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, UINT64 byte_size)
{
    UINT64 off = 0, copy_sz, avail, alloc_sz, dst_off;
    struct xs_resource *res;
    if (!xbox_va || !dev) return 0;

    if (dev->m_NullConstantBufferAddress && xbox_va == dev->m_NullConstantBufferAddress)
        return xbox_va;

    res = xs_va_lookup(dev, xbox_va, &off);
    if (res && res->host_va)
    {
        /* If this is a CreatePlacedResourceX buffer backed by a DEFAULT heap (e.g. UAV-capable global
         * ring buffer with mapped_upload_ptr == NULL), CPU writes live in res->cpu_ptr and are NOT
         * in res->host_res! Stage the live CPU slice through our 64MB upload ring for VB/IB/CBV/SRV reads. */
        if (res->is_placed_x && res->cpu_ptr && !res->mapped_upload_ptr
                && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            /* Fall through to transient staging ring below */
        }
        else
        {
            if (res->is_placed_x && res->mapped_upload_ptr && res->cpu_ptr
                    && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && off < res->desc.Width)
            {
                UINT64 rem = res->desc.Width - off;
                UINT64 sync_sz = byte_size ? byte_size : 65536;
                if (sync_sz > rem) sync_sz = rem;
                if (sync_sz > 8ull * 1024 * 1024) sync_sz = 8ull * 1024 * 1024;
                avail = readable_bytes_at((const BYTE *)res->cpu_ptr + off, sync_sz);
                if (avail)
                    memcpy((BYTE *)res->mapped_upload_ptr + off, (const BYTE *)res->cpu_ptr + off, (SIZE_T)avail);
            }
            return res->host_va + off;
        }
    }

    /* Raw Scarlett UMA XMem virtual address (or DEFAULT-heap UAV placed buffer read):
     * stage live CPU bytes into the host Vulkan upload ring so vkd3d receives a valid GPU VA. */
    copy_sz = byte_size ? byte_size : 65536;
    if (copy_sz > 8ull * 1024 * 1024) copy_sz = 8ull * 1024 * 1024;
    avail = readable_bytes_at((const void *)(ULONG_PTR)xbox_va, copy_sz);

    EnterCriticalSection(&dev->lock);
    if (!ensure_transient_ring_locked(dev))
    {
        LeaveCriticalSection(&dev->lock);
        return dev->m_NullConstantBufferAddress ? dev->m_NullConstantBufferAddress : 0;
    }
    if (!avail)
    {
        D3D12_GPU_VIRTUAL_ADDRESS zero_va = dev->transient_gpu_va;
        LeaveCriticalSection(&dev->lock);
        return zero_va;
    }
    alloc_sz = (copy_sz + 255ull) & ~255ull;
    if (alloc_sz > dev->transient_size - 4096) alloc_sz = dev->transient_size - 4096;
    if (dev->transient_head + alloc_sz > dev->transient_size)
        dev->transient_head = 4096;
    dst_off = dev->transient_head;
    dev->transient_head += alloc_sz;
    if (avail > alloc_sz) avail = alloc_sz;
    memcpy(dev->transient_ptr + dst_off, (const void *)(ULONG_PTR)xbox_va, (SIZE_T)avail);
    if (avail < copy_sz && copy_sz <= alloc_sz)
        memset(dev->transient_ptr + dst_off + avail, 0, (SIZE_T)(copy_sz - avail));
    {
        D3D12_GPU_VIRTUAL_ADDRESS out_va = dev->transient_gpu_va + dst_off;
        LeaveCriticalSection(&dev->lock);
        return out_va;
    }
}

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va)
{
    return xs_va_to_host_sized(dev, xbox_va, 0);
}

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_uav(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va)
{
    UINT64 off = 0;
    struct xs_resource *res;
    if (!xbox_va || !dev) return 0;
    res = xs_va_lookup(dev, xbox_va, &off);
    if (res && res->host_va)
        return res->host_va + off;
    return xs_va_to_host_sized(dev, xbox_va, 65536);
}

/* Quick FNV-1a sample checksum over placed CPU memory to detect CPU writes cheaply */
static UINT64 quick_mem_checksum(const void *ptr, UINT64 size)
{
    const BYTE *b = (const BYTE *)ptr;
    UINT64 h = 14695981039346656037ull;
    UINT64 step = (size > 4096) ? (size / 512) : 8;
    UINT64 i;
    if (!ptr || !size) return 0;
    if (step < 1) step = 1;
    for (i = 0; i < size; i += step)
    {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    h ^= b[size - 1];
    h *= 1099511628211ull;
    return h;
}

/* Upload modified CPU-backed CreatePlacedResourceX buffers/textures to host Vulkan resources.
 * When host_cl == NULL: syncs CPU-mapped buffers immediately and returns true iff any texture needs GPU copy.
 * When host_cl != NULL: also records CopyTextureRegion for dirty textures and returns true iff GPU commands recorded. */
bool xs_device_flush_dirty_placed_resources(struct xs_device *dev, ID3D12GraphicsCommandList *host_cl)
{
    UINT32 i;
    bool gpu_work = false;
    if (!dev) return false;

    EnterCriticalSection(&dev->lock);
    for (i = 0; i < dev->va_count; ++i)
    {
        struct xs_resource *res = dev->va_nodes[i].res;
        UINT64 csum, check_bytes;
        if (!res || !res->is_placed_x || !res->cpu_ptr || !res->host_res)
            continue;
        if (res->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
            continue;

        check_bytes = (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                ? res->desc.Width : res->size_bytes;
        if (!check_bytes || !is_memory_readable(res->cpu_ptr, check_bytes))
            continue;

        csum = quick_mem_checksum(res->cpu_ptr, check_bytes);
        if (!res->cpu_dirty && csum == res->last_upload_checksum)
            continue;

        if (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            if (res->mapped_upload_ptr)
            {
                memcpy(res->mapped_upload_ptr, res->cpu_ptr, (SIZE_T)res->desc.Width);
                res->last_upload_checksum = csum;
                res->cpu_dirty = false;
            }
        }
        else if (res->upload_res && res->mapped_upload_ptr)
        {
            D3D12_RESOURCE_DESC clean;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {0};
            UINT num_rows = 0;
            UINT64 row_size = 0, total_bytes = 0;
            if (!host_cl)
            {
                gpu_work = true;
                continue;
            }
            /* Detile via xg_xs if tiled, or copy rows if linear, then CopyTextureRegion into host texture */
            xs_sanitize_resource_desc(&res->desc, &clean, NULL, NULL);
            ID3D12Device2_GetCopyableFootprints(dev->host_dev, &clean, 0, 1, 0, &fp, &num_rows, &row_size, &total_bytes);

            if (total_bytes && total_bytes <= res->size_bytes * 2)
            {
                bool copied = false;
                if (res->is_tiled)
                {
                    typedef HRESULT (__cdecl *PFN_CopyFrom)(void *, void *, UINT32, UINT32, UINT32, const void *, UINT32, UINT32);
                    typedef ULONG (__cdecl *PFN_Release)(void *);
                    void *comp = NULL;
                    if (SUCCEEDED(XGCreateTextureComputer(&res->desc, &comp)) && comp)
                    {
                        void **vtbl = *(void ***)comp;
                        PFN_CopyFrom pCopyFrom = (PFN_CopyFrom)vtbl[9];
                        PFN_Release pRelease = (PFN_Release)vtbl[1];
                        if (SUCCEEDED(pCopyFrom(comp, res->mapped_upload_ptr, 0, 0, 0,
                                res->cpu_ptr, fp.Footprint.RowPitch, fp.Footprint.RowPitch * num_rows)))
                            copied = true;
                        pRelease(comp);
                    }
                }
                if (!copied)
                {
                    SIZE_T copy_sz = (SIZE_T)(total_bytes < res->size_bytes ? total_bytes : res->size_bytes);
                    memcpy(res->mapped_upload_ptr, res->cpu_ptr, copy_sz);
                }

                {
                    D3D12_RESOURCE_BARRIER b = {0};
                    D3D12_TEXTURE_COPY_LOCATION dst_loc = {0}, src_loc = {0};

                    if (res->current_state != D3D12_RESOURCE_STATE_COPY_DEST)
                    {
                        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        b.Transition.pResource = res->host_res;
                        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        b.Transition.StateBefore = res->current_state;
                        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                        ID3D12GraphicsCommandList_ResourceBarrier(host_cl, 1, &b);
                    }

                    dst_loc.pResource = res->host_res;
                    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    dst_loc.SubresourceIndex = 0;

                    src_loc.pResource = res->upload_res;
                    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    src_loc.PlacedFootprint = fp;

                    ID3D12GraphicsCommandList_CopyTextureRegion(host_cl, &dst_loc, 0, 0, 0, &src_loc, NULL);

                    if (res->current_state != D3D12_RESOURCE_STATE_COPY_DEST)
                    {
                        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                        b.Transition.StateAfter = res->current_state;
                        ID3D12GraphicsCommandList_ResourceBarrier(host_cl, 1, &b);
                    }
                    gpu_work = true;
                }
                res->last_upload_checksum = csum;
                res->cpu_dirty = false;
            }
        }
    }
    LeaveCriticalSection(&dev->lock);
    return gpu_work;
}

/* ============================================================================
 * ID3D12Resource2 Function Table (20 slots, 0xA0 bytes)
 * ============================================================================ */

static HRESULT WINAPI xs_res_QueryInterface(struct xs_resource *r, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &XS_IID_IGraphicsUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object) || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Pageable) || IsEqualGUID(riid, &IID_ID3D12Resource)
            || IsEqualGUID(riid, &XS_IID_ID3D12Resource1) || IsEqualGUID(riid, &XS_IID_ID3D12Resource2))
    {
        InterlockedIncrement(&r->hdr.m_RefCount);
        *out = r;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI xs_res_AddRef(struct xs_resource *r)
{
    return (ULONG)InterlockedIncrement(&r->hdr.m_RefCount);
}

static ULONG WINAPI xs_res_Release(struct xs_resource *r)
{
    ULONG ref = (ULONG)InterlockedDecrement(&r->hdr.m_RefCount);
    if (!ref)
    {
        xs_va_unregister(r->dev, r);
        if (r->upload_res)
        {
            if (r->mapped_upload_ptr)
                ID3D12Resource_Unmap(r->upload_res, 0, NULL);
            ID3D12Resource_Release(r->upload_res);
        }
        if (r->host_res)
            ID3D12Resource_Release(r->host_res);
        if (r->xmem_committed_ptr)
        {
            HMODULE xmem = GetModuleHandleW(L"xmem.dll");
            if (xmem)
            {
                void (WINAPI *pXMemFree)(void *, ULONGLONG) = (void *)GetProcAddress(xmem, "XMemFree");
                if (pXMemFree) pXMemFree(r->xmem_committed_ptr, 0x00808000ull);
            }
        }
        if (r->owns_cpu_mem && r->cpu_ptr)
            VirtualFree(r->cpu_ptr, 0, MEM_RELEASE);
        xs_priv_destroy(&r->priv);
        xs_device_release(r->dev);
        HeapFree(GetProcessHeap(), 0, r);
    }
    return ref;
}

static HRESULT WINAPI xs_res_GetPrivateData(struct xs_resource *r, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&r->priv, g, sz, d); }
static HRESULT WINAPI xs_res_SetPrivateData(struct xs_resource *r, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&r->priv, g, sz, d); }
static HRESULT WINAPI xs_res_SetPrivateDataInterface(struct xs_resource *r, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&r->priv, g, d); }
static HRESULT WINAPI xs_res_SetName(struct xs_resource *r, LPCWSTR name)
{
    if (r->host_res && name) ID3D12Resource_SetName(r->host_res, name);
    return S_OK;
}
static void WINAPI xs_res_GetDevice(struct xs_resource *r, REFIID riid, void **out)
{
    if (out)
    {
        xs_device_addref(r->dev);
        *out = r->dev;
    }
}

static HRESULT WINAPI xs_res_Map(struct xs_resource *r, UINT subres, const D3D12_RANGE *read_range, void **ppData)
{
    if (!ppData) return E_POINTER;
    if (r->is_placed_x && r->cpu_ptr)
    {
        r->cpu_dirty = true;
        *ppData = r->cpu_ptr;
        return S_OK;
    }
    if (r->host_res)
    {
        HRESULT hr = ID3D12Resource_Map(r->host_res, subres, read_range, ppData);
        if (SUCCEEDED(hr)) return hr;
    }
    if (!r->cpu_ptr)
    {
        r->cpu_ptr = VirtualAlloc(NULL, (SIZE_T)(r->size_bytes ? r->size_bytes : 65536),
                MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        r->owns_cpu_mem = true;
    }
    if (!r->cpu_ptr) return E_OUTOFMEMORY;
    r->cpu_dirty = true;
    *ppData = r->cpu_ptr;
    return S_OK;
}

static void WINAPI xs_res_Unmap(struct xs_resource *r, UINT subres, const D3D12_RANGE *written_range)
{
    if (r->is_placed_x)
    {
        r->cpu_dirty = true;
        return;
    }
    if (r->host_res && !r->owns_cpu_mem)
        ID3D12Resource_Unmap(r->host_res, subres, written_range);
}

static void WINAPI xs_res_GetDesc(struct xs_resource *r, D3D12_RESOURCE_DESC *out)
{
    if (out) *out = r->desc;
}

static D3D12_GPU_VIRTUAL_ADDRESS WINAPI xs_res_GetGPUVirtualAddress(struct xs_resource *r)
{
    return r->xbox_va ? r->xbox_va : r->host_va;
}

static HRESULT WINAPI xs_res_WriteToSubresource(struct xs_resource *r, UINT dst_sub,
        const D3D12_BOX *dst_box, const void *src_data, UINT src_row_pitch, UINT src_depth_pitch)
{
    if (r->host_res)
        return ID3D12Resource_WriteToSubresource(r->host_res, dst_sub, dst_box, src_data, src_row_pitch, src_depth_pitch);
    return S_OK;
}

static HRESULT WINAPI xs_res_ReadFromSubresource(struct xs_resource *r, void *dst_data,
        UINT dst_row_pitch, UINT dst_depth_pitch, UINT src_sub, const D3D12_BOX *src_box)
{
    if (r->host_res)
        return ID3D12Resource_ReadFromSubresource(r->host_res, dst_data, dst_row_pitch, dst_depth_pitch, src_sub, src_box);
    return S_OK;
}

static HRESULT WINAPI xs_res_GetHeapProperties(struct xs_resource *r,
        D3D12_HEAP_PROPERTIES *props, D3D12_HEAP_FLAGS *flags)
{
    if (props) *props = r->heap_props;
    if (flags) *flags = r->heap_flags;
    return S_OK;
}

/* Struct return > 8B -> Xbox Monolithic C ABI: RCX = &ret, RDX = r */
static D3D12_RESOURCE_DESC WINAPI xs_res_GetPlacementDescX(struct xs_resource *r)
{
    return r->desc;
}

static UINT WINAPI xs_res_GetValidationFlagsX(struct xs_resource *r) { return r->validation_flags; }
static void WINAPI xs_res_SetValidationFlagsX(struct xs_resource *r, UINT flags) { r->validation_flags = flags; }
static HRESULT WINAPI xs_res_GetProtectedResourceSession(struct xs_resource *r, REFIID riid, void **out)
{
    if (out) *out = NULL;
    return DXGI_ERROR_NOT_FOUND;
}

static D3D12_RESOURCE_DESC1 WINAPI xs_res_GetDesc1(struct xs_resource *r)
{
    return r->desc1;
}

static const void * const g_xs_resource_vtbl[20] =
{
    xs_res_QueryInterface,              /* [0]  +0x00 */
    xs_res_AddRef,                      /* [1]  +0x08 */
    xs_res_Release,                     /* [2]  +0x10 */
    xs_res_GetPrivateData,              /* [3]  +0x18 */
    xs_res_SetPrivateData,              /* [4]  +0x20 */
    xs_res_SetPrivateDataInterface,     /* [5]  +0x28 */
    xs_res_SetName,                     /* [6]  +0x30 */
    xs_res_GetDevice,                   /* [7]  +0x38 */
    xs_res_Map,                         /* [8]  +0x40 */
    xs_res_Unmap,                       /* [9]  +0x48 */
    xs_res_GetDesc,                     /* [10] +0x50 */
    xs_res_GetGPUVirtualAddress,        /* [11] +0x58 */
    xs_res_WriteToSubresource,          /* [12] +0x60 */
    xs_res_ReadFromSubresource,         /* [13] +0x68 */
    xs_res_GetHeapProperties,           /* [14] +0x70 */
    xs_res_GetPlacementDescX,           /* [15] +0x78 */
    xs_res_GetValidationFlagsX,         /* [16] +0x80 */
    xs_res_SetValidationFlagsX,         /* [17] +0x88 */
    xs_res_GetProtectedResourceSession, /* [18] +0x90 */
    xs_res_GetDesc1,                    /* [19] +0x98 */
};

static struct xs_resource *alloc_xs_resource(struct xs_device *dev, const D3D12_RESOURCE_DESC *desc,
        D3D12_RESOURCE_STATES init_state)
{
    struct xs_resource *r = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*r));
    if (!r) return NULL;
    r->hdr.m_pFunction = g_xs_resource_vtbl;
    r->hdr.m_RefCount = 1;
    xs_priv_init(&r->priv);
    r->dev = dev;
    xs_device_addref(dev);
    r->desc = *desc;
    memcpy(&r->desc1, desc, sizeof(*desc));
    r->current_state = init_state;
    return r;
}

static D3D12_CLEAR_VALUE *sanitize_clear_value(const D3D12_RESOURCE_DESC *clean_desc,
        const D3D12_CLEAR_VALUE *in, D3D12_CLEAR_VALUE *tmp)
{
    if (!in || clean_desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        return NULL;
    if (!(clean_desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
        return NULL;
    *tmp = *in;
    tmp->Format = xs_sanitize_format(in->Format);
    return tmp;
}

HRESULT xs_resource_create_committed(struct xs_device *dev, const D3D12_HEAP_PROPERTIES *heap_props,
        D3D12_HEAP_FLAGS heap_flags, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES init_state,
        const D3D12_CLEAR_VALUE *clear_val, REFIID riid, void **out)
{
    struct xs_resource *r;
    D3D12_RESOURCE_DESC clean;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_CLEAR_VALUE cv_tmp, *cv_ptr;
    HRESULT hr;

    if (!desc || !heap_props) return E_INVALIDARG;
    r = alloc_xs_resource(dev, desc, init_state);
    if (!r) return E_OUTOFMEMORY;

    r->heap_props = *heap_props;
    r->heap_flags = heap_flags;
    xs_sanitize_resource_desc(desc, &clean, &r->xg_layout, &r->is_tiled);
    r->size_bytes = estimate_resource_bytes(dev, desc);

    hp = *heap_props;
    if (hp.Type == D3D12_HEAP_TYPE_CUSTOM)
    {
        if (hp.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE)
        {
            hp.Type = D3D12_HEAP_TYPE_UPLOAD;
            hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            if (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                init_state = D3D12_RESOURCE_STATE_GENERIC_READ;
            else
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        }
        else if (hp.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)
        {
            hp.Type = (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                    ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_DEFAULT;
            hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            if (hp.Type == D3D12_HEAP_TYPE_READBACK)
                init_state = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        else
        {
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        }
    }
    if (hp.Type == D3D12_HEAP_TYPE_UPLOAD)
        init_state = D3D12_RESOURCE_STATE_GENERIC_READ;
    else if (hp.Type == D3D12_HEAP_TYPE_READBACK)
        init_state = D3D12_RESOURCE_STATE_COPY_DEST;

    cv_ptr = sanitize_clear_value(&clean, clear_val, &cv_tmp);
    hr = ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp,
            heap_flags & ~(D3D12_HEAP_FLAG_ALLOW_DISPLAY | 0xffff0000u),
            &clean, init_state, cv_ptr, &IID_ID3D12Resource, (void **)&r->host_res);
    if (FAILED(hr))
    {
        WARN("host CreateCommittedResource(dim=%u, fmt=%u, w=%llu, h=%u, flags=%#x) failed hr=%#x\n",
                clean.Dimension, clean.Format, (unsigned long long)clean.Width, clean.Height,
                clean.Flags, (unsigned)hr);
    }
    else if (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        r->host_va = ID3D12Resource_GetGPUVirtualAddress(r->host_res);
        r->xbox_va = r->host_va;
        xs_va_register(dev, r);
    }
    /* Honor title __XMemAllocationHooks__ for Scarlett displayable committed resources (e.g. swapchain pools) */
    if ((heap_flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) && r->size_bytes)
    {
        HMODULE xmem = GetModuleHandleW(L"xmem.dll");
        if (xmem)
        {
            void *(WINAPI *pXMemAlloc)(SIZE_T, ULONGLONG) = (void *)GetProcAddress(xmem, "XMemAlloc");
            if (pXMemAlloc)
            {
                /* BYTE2 = 0x80 (eXALLOCAllocatorId_D3D), bits [15:14] = 2 (0x8000 = graphics physical) */
                r->xmem_committed_ptr = pXMemAlloc((SIZE_T)r->size_bytes, 0x00808000ull);
                TRACE("Display committed resource (%ux%u fmt=%u) XMemAlloc(%#llx) -> %p\n",
                        (UINT32)desc->Width, desc->Height, desc->Format,
                        (unsigned long long)r->size_bytes, r->xmem_committed_ptr);
                if (r->xmem_committed_ptr && !r->xbox_va)
                {
                    r->xbox_va = (D3D12_GPU_VIRTUAL_ADDRESS)(uintptr_t)r->xmem_committed_ptr;
                    xs_va_register(dev, r);
                }
            }
        }
    }

    r->current_state = init_state;

    if (out) *out = r;
    else xs_res_Release(r);
    return S_OK;
}

HRESULT xs_resource_create_placed_x(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES init_state,
        const D3D12_CLEAR_VALUE *clear_val, REFIID riid, void **out)
{
    struct xs_resource *r;
    D3D12_RESOURCE_DESC clean;
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    D3D12_CLEAR_VALUE cv_tmp, *cv_ptr;
    HRESULT hr;

    if (!desc) return E_INVALIDARG;
    r = alloc_xs_resource(dev, desc, init_state);
    if (!r) return E_OUTOFMEMORY;

    r->is_placed_x = true;
    r->xbox_va = va;
    r->cpu_ptr = (void *)(uintptr_t)va;
    r->heap_props = hp;
    xs_sanitize_resource_desc(desc, &clean, &r->xg_layout, &r->is_tiled);
    r->size_bytes = estimate_resource_bytes(dev, desc);

    /* For buffers placed on CPU/XMem unified memory without UAV flag, back directly on UPLOAD heap
     * so CPU writes sync cleanly; if UAV is needed, back on DEFAULT + shadow upload staging. */
    if (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !(clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
    {
        D3D12_HEAP_PROPERTIES up = { D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1 };
        hr = ID3D12Device2_CreateCommittedResource(dev->host_dev, &up, D3D12_HEAP_FLAG_NONE,
                &clean, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&r->host_res);
        if (SUCCEEDED(hr) && r->host_res)
        {
            r->host_va = ID3D12Resource_GetGPUVirtualAddress(r->host_res);
            r->current_state = D3D12_RESOURCE_STATE_GENERIC_READ;
            if (SUCCEEDED(ID3D12Resource_Map(r->host_res, 0, NULL, &r->mapped_upload_ptr)) && r->cpu_ptr)
            {
                memcpy(r->mapped_upload_ptr, r->cpu_ptr, (SIZE_T)clean.Width);
                r->last_upload_checksum = quick_mem_checksum(r->cpu_ptr, r->size_bytes);
            }
            r->upload_res = r->host_res;
            ID3D12Resource_AddRef(r->upload_res);
        }
    }
    else
    {
        cv_ptr = sanitize_clear_value(&clean, clear_val, &cv_tmp);
        hr = ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE,
                &clean, init_state, cv_ptr, &IID_ID3D12Resource, (void **)&r->host_res);
        if (FAILED(hr))
        {
            WARN("CreatePlacedResourceX host backing failed (dim=%u, fmt=%u, w=%llu, h=%u, va=%#llx) hr=%#x\n",
                    clean.Dimension, clean.Format, (unsigned long long)clean.Width, clean.Height,
                    (unsigned long long)va, (unsigned)hr);
        }
        else
        {
            if (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                r->host_va = ID3D12Resource_GetGPUVirtualAddress(r->host_res);
            else if (r->cpu_ptr && !(clean.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
            {
                /* Create staging upload buffer so CPU-written textures upload on first GPU use */
                D3D12_RESOURCE_DESC stage_desc = {0};
                D3D12_HEAP_PROPERTIES up = { D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1 };
                UINT64 total = 0;
                ID3D12Device2_GetCopyableFootprints(dev->host_dev, &clean, 0, 1, 0, NULL, NULL, NULL, &total);
                if (total > 0 && total <= 64 * 1024 * 1024)
                {
                    stage_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    stage_desc.Width = (total + 255ull) & ~255ull;
                    stage_desc.Height = 1;
                    stage_desc.DepthOrArraySize = 1;
                    stage_desc.MipLevels = 1;
                    stage_desc.SampleDesc.Count = 1;
                    stage_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    if (SUCCEEDED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &up, D3D12_HEAP_FLAG_NONE,
                            &stage_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource,
                            (void **)&r->upload_res)))
                    {
                        ID3D12Resource_Map(r->upload_res, 0, NULL, &r->mapped_upload_ptr);
                        r->cpu_dirty = true;
                    }
                }
            }
        }
    }

    xs_va_register(dev, r);
    if (out) *out = r;
    else xs_res_Release(r);
    return S_OK;
}

HRESULT xs_resource_create_placed(struct xs_device *dev, struct xs_heap *heap, UINT64 offset,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES init_state,
        const D3D12_CLEAR_VALUE *clear_val, REFIID riid, void **out)
{
    if (heap && heap->cpu_base)
        return xs_resource_create_placed_x(dev, (UINT64)(uintptr_t)((BYTE *)heap->cpu_base + offset),
                desc, init_state, clear_val, riid, out);
    if (heap)
        return xs_resource_create_committed(dev, &heap->desc.Properties, heap->desc.Flags,
                desc, init_state, clear_val, riid, out);
    return E_INVALIDARG;
}

/* ============================================================================
 * ID3D12Heap1 Function Table (11 slots, 0x58 bytes)
 * ============================================================================ */

static HRESULT WINAPI xs_heap_QueryInterface(struct xs_heap *h, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &XS_IID_IGraphicsUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object) || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Pageable) || IsEqualGUID(riid, &IID_ID3D12Heap)
            || IsEqualGUID(riid, &XS_IID_ID3D12Heap1))
    {
        InterlockedIncrement(&h->hdr.m_RefCount);
        *out = h;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI xs_heap_AddRef(struct xs_heap *h) { return (ULONG)InterlockedIncrement(&h->hdr.m_RefCount); }
static ULONG WINAPI xs_heap_Release(struct xs_heap *h)
{
    ULONG ref = (ULONG)InterlockedDecrement(&h->hdr.m_RefCount);
    if (!ref)
    {
        if (h->host_heap) ID3D12Heap_Release(h->host_heap);
        if (h->owns_cpu_mem && h->cpu_base) VirtualFree(h->cpu_base, 0, MEM_RELEASE);
        xs_priv_destroy(&h->priv);
        xs_device_release(h->dev);
        HeapFree(GetProcessHeap(), 0, h);
    }
    return ref;
}
static HRESULT WINAPI xs_heap_GetPrivateData(struct xs_heap *h, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&h->priv, g, sz, d); }
static HRESULT WINAPI xs_heap_SetPrivateData(struct xs_heap *h, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&h->priv, g, sz, d); }
static HRESULT WINAPI xs_heap_SetPrivateDataInterface(struct xs_heap *h, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&h->priv, g, d); }
static HRESULT WINAPI xs_heap_SetName(struct xs_heap *h, LPCWSTR n) { return S_OK; }
static void WINAPI xs_heap_GetDevice(struct xs_heap *h, REFIID riid, void **out) { if (out) { xs_device_addref(h->dev); *out = h->dev; } }
static void WINAPI xs_heap_GetDesc(struct xs_heap *h, D3D12_HEAP_DESC *out) { if (out) *out = h->desc; }
static HRESULT WINAPI xs_heap_GetProtectedResourceSession(struct xs_heap *h, REFIID riid, void **out) { if (out) *out = NULL; return DXGI_ERROR_NOT_FOUND; }
static D3D12_GPU_VIRTUAL_ADDRESS WINAPI xs_heap_GetGpuAddressX(struct xs_heap *h) { return h->gpu_va; }

static const void * const g_xs_heap_vtbl[11] =
{
    xs_heap_QueryInterface,
    xs_heap_AddRef,
    xs_heap_Release,
    xs_heap_GetPrivateData,
    xs_heap_SetPrivateData,
    xs_heap_SetPrivateDataInterface,
    xs_heap_SetName,
    xs_heap_GetDevice,
    xs_heap_GetDesc,
    xs_heap_GetProtectedResourceSession,
    xs_heap_GetGpuAddressX,
};

HRESULT xs_heap_create(struct xs_device *dev, const D3D12_HEAP_DESC *desc, REFIID riid, void **out)
{
    struct xs_heap *h;
    if (!desc) return E_INVALIDARG;
    h = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*h));
    if (!h) return E_OUTOFMEMORY;
    h->hdr.m_pFunction = g_xs_heap_vtbl;
    h->hdr.m_RefCount = 1;
    xs_priv_init(&h->priv);
    h->dev = dev;
    xs_device_addref(dev);
    h->desc = *desc;
    if (desc->SizeInBytes)
    {
        h->cpu_base = VirtualAlloc(NULL, (SIZE_T)desc->SizeInBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        h->owns_cpu_mem = true;
        h->gpu_va = (UINT64)(uintptr_t)h->cpu_base;
    }
    if (out) *out = h;
    else xs_heap_Release(h);
    return S_OK;
}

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
#include "../xg_xs/xg_xs_private.h"
#include "wine/exception.h"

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
        if (dst->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
            dst->Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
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


/* VRAM accounting (debug): bytes allocated per call site, printed by xs_dbg_alloc_dump() */
static LONG64 xs_alloc_bytes[4096];
static HRESULT xs_dbg_ccr(int line, struct xs_device *dev, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS fl,
        const D3D12_RESOURCE_DESC *rd, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    HRESULT hr = ID3D12Device2_CreateCommittedResource(dev->host_dev, hp, fl, rd, st, cv, riid, out);
    if (SUCCEEDED(hr) && line < 4096)
    {
        D3D12_RESOURCE_ALLOCATION_INFO ai;
        ai = ID3D12Device2_GetResourceAllocationInfo(dev->host_dev, 0, 1, rd);
        InterlockedAdd64(&xs_alloc_bytes[line], (LONG64)ai.SizeInBytes * (hp->Type == D3D12_HEAP_TYPE_DEFAULT ? 1 : 1));
    }
    return hr;
}
static HRESULT xs_dbg_ch(int line, struct xs_device *dev, const D3D12_HEAP_DESC *hd, REFIID riid, void **out)
{
    HRESULT hr = ID3D12Device2_CreateHeap(dev->host_dev, hd, riid, out);
    if (SUCCEEDED(hr) && line < 4096) InterlockedAdd64(&xs_alloc_bytes[line], (LONG64)hd->SizeInBytes);
    return hr;
}
void xs_dbg_alloc_dump(void)
{
    int i;
    char buf[900]; int o = 0;
    for (i = 0; i < 4096 && o < 860; ++i)
        if (xs_alloc_bytes[i] >> 20) o += snprintf(buf + o, sizeof(buf) - o, " L%d=%I64dM", i, xs_alloc_bytes[i] >> 20);
    if (o) WARN("ALLOC_BYTES (cumulative):%s\n", buf);
}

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

static void xs_hash_mem_128(const void *ptr, UINT64 len, UINT64 *out_lo, UINT64 *out_hi)
{
    const BYTE *b = (const BYTE *)ptr;
    UINT64 h0 = 14695981039346656037ull ^ len;
    UINT64 h1 = 0x9e3779b97f4a7c15ull ^ (len * 0x517cc1b727220a95ull);
    UINT64 i = 0;

    while (i + 16 <= len)
    {
        UINT64 w0, w1;
        memcpy(&w0, b + i, 8);
        memcpy(&w1, b + i + 8, 8);
        h0 ^= w0;
        h0 *= 1099511628211ull;
        h1 ^= w1;
        h1 *= 0xbf58476d1ce4e5b9ull;
        i += 16;
    }
    while (i + 8 <= len)
    {
        UINT64 w0;
        memcpy(&w0, b + i, 8);
        h0 ^= w0;
        h0 *= 1099511628211ull;
        i += 8;
    }
    while (i < len)
    {
        h1 ^= b[i++];
        h1 *= 1099511628211ull;
    }
    h0 ^= h1 >> 29;
    h1 ^= h0 >> 31;
    *out_lo = h0;
    *out_hi = h1;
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
    rd.Width = 512ull * 1024 * 1024;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    hr = xs_dbg_ccr(__LINE__, dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&dev->transient_buf);
    if (FAILED(hr) || !dev->transient_buf)
    {
        /* Fallback to 256 MiB then 64 MiB if 512 MiB upload allocation is declined */
        rd.Width = 256ull * 1024 * 1024;
        hr = xs_dbg_ccr(__LINE__, dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&dev->transient_buf);
    }
    if (FAILED(hr) || !dev->transient_buf)
    {
        rd.Width = 64ull * 1024 * 1024;
        hr = xs_dbg_ccr(__LINE__, dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&dev->transient_buf);
        if (FAILED(hr) || !dev->transient_buf)
        {
            WARN("Failed to create transient UMA staging buffer hr=%#x\n", (unsigned)hr);
            return false;
        }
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
    dev->transient_wrap_gen = 1;
    dev->transient_fence_seq = 0;
    dev->transient_q_dirty = 0;
    {
        UINT qi;
        for (qi = 0; qi < 4; ++qi)
        {
            dev->transient_q_fence[qi] = 0;
            dev->transient_q_gen[qi] = 1;
        }
    }
    if (!dev->transient_fence)
        ID3D12Device2_CreateFence(dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                &IID_ID3D12Fence, (void **)&dev->transient_fence);
    memset(dev->stage_cache, 0, sizeof(dev->stage_cache));
    memset(dev->transient_ptr, 0, 4096); /* offset 0..4095 reserved as valid zeroed scratch page */
    TRACE("Allocated %I64uMB Scarlett UMA transient staging ring host_va=%#I64x\n",
            dev->transient_size >> 20, dev->transient_gpu_va);
    return true;
}

void xs_device_mark_transient_submitted(struct xs_device *dev, ID3D12CommandQueue *host_queue)
{
    UINT32 dirty, qi;
    UINT64 seq = 0;
    ID3D12Fence *fence = NULL;

    if (!dev || !host_queue) return;
    EnterCriticalSection(&dev->lock);
    dirty = dev->transient_q_dirty;
    if (dirty && dev->transient_fence)
    {
        dev->transient_q_dirty = 0;
        seq = ++dev->transient_fence_seq;
        for (qi = 0; qi < 4; ++qi)
            if (dirty & (1u << qi))
                dev->transient_q_fence[qi] = seq;
        fence = dev->transient_fence;
        ID3D12Fence_AddRef(fence);
    }
    LeaveCriticalSection(&dev->lock);

    if (fence)
    {
        ID3D12CommandQueue_Signal(host_queue, fence, seq);
        ID3D12Fence_Release(fence);
    }
}

static void transient_alloc_locked(struct xs_device *dev, UINT64 alloc_sz,
        UINT64 *out_off, UINT32 *out_q, UINT32 *out_q_gen)
{
    UINT64 q_sz = dev->transient_size >> 2;
    int retries = 0;

    if (alloc_sz > q_sz - 4096) alloc_sz = q_sz - 4096;

    for (;;)
    {
        UINT32 cur_q = (UINT32)(dev->transient_head / q_sz);
        UINT64 q_end;
        if (cur_q >= 4) cur_q = 0;
        q_end = (UINT64)(cur_q + 1) * q_sz;
        if (dev->transient_head + alloc_sz <= q_end)
        {
            *out_off = dev->transient_head;
            dev->transient_head += alloc_sz;
            dev->transient_q_dirty |= (1u << cur_q);
            *out_q = cur_q;
            *out_q_gen = dev->transient_q_gen[cur_q];
            return;
        }
        {
            UINT32 next_q = (cur_q + 1u) & 3u;
            UINT64 need = dev->transient_q_fence[next_q];
            if (need && dev->transient_fence && retries < 1
                    && ID3D12Fence_GetCompletedValue(dev->transient_fence) < need)
            {
                ID3D12Fence *fence = dev->transient_fence;
                HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
                DWORD wr = WAIT_OBJECT_0;
                ID3D12Fence_AddRef(fence);
                LeaveCriticalSection(&dev->lock);
                if (ev)
                {
                    if (SUCCEEDED(ID3D12Fence_SetEventOnCompletion(fence, need, ev)))
                        wr = WaitForSingleObject(ev, 100);
                    CloseHandle(ev);
                }
                ID3D12Fence_Release(fence);
                EnterCriticalSection(&dev->lock);
                if (wr != WAIT_OBJECT_0)
                    WARN("TRANSIENT_WRAP_TIMEOUT q=%u need=%I64u done=%I64u\n",
                            next_q, need, ID3D12Fence_GetCompletedValue(dev->transient_fence));
                retries++;
                continue;
            }
            dev->transient_head = (next_q == 0) ? 4096 : ((UINT64)next_q * q_sz);
            if (++dev->transient_q_gen[next_q] == 0) dev->transient_q_gen[next_q] = 1;
            dev->transient_q_fence[next_q] = 0;
            if (next_q == 0 && ++dev->transient_wrap_gen == 0) dev->transient_wrap_gen = 1;
            retries = 0;
        }
    }
}

D3D12_GPU_VIRTUAL_ADDRESS xs_stage_cpu_bytes(struct xs_device *dev, const void *src, UINT64 byte_size)
{
    UINT64 alloc_sz, dst_off = 0;
    UINT32 q = 0, q_gen = 0;
    D3D12_GPU_VIRTUAL_ADDRESS out_va;
    if (!dev || !src || !byte_size) return 0;

    EnterCriticalSection(&dev->lock);
    if (!ensure_transient_ring_locked(dev))
    {
        LeaveCriticalSection(&dev->lock);
        return 0;
    }
    alloc_sz = (byte_size + 255ull) & ~255ull;
    if (alloc_sz > (dev->transient_size >> 2) - 4096) alloc_sz = (dev->transient_size >> 2) - 4096;
    transient_alloc_locked(dev, alloc_sz, &dst_off, &q, &q_gen);
    if (byte_size > alloc_sz) byte_size = alloc_sz;
    memcpy(dev->transient_ptr + dst_off, src, (SIZE_T)byte_size);
    out_va = dev->transient_gpu_va + dst_off;
    LeaveCriticalSection(&dev->lock);
    return out_va;
}


__thread struct xs_cmd_list *xs_rec_cl;
bool xs_stage_check_mode(void)
{
    static int on = -1;
    if (on < 0) on = getenv("XS_STAGE_CHECK") ? 1 : 0;
    return on;
}
static void xs_stage_note(UINT64 ring_off, const void *src, UINT64 size)
{
    struct xs_cmd_list *cl = xs_rec_cl;
    if (!cl || !xs_stage_check_mode() || !size) return;
    if (cl->stg_count == cl->stg_cap)
    {
        UINT32 nc = cl->stg_cap ? cl->stg_cap * 2 : 256;
        struct xs_stg_rec *n = cl->stg ? HeapReAlloc(GetProcessHeap(), 0, cl->stg, nc * sizeof(*n)) : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*n));
        if (!n) return;
        cl->stg = n; cl->stg_cap = nc;
    }
    cl->stg[cl->stg_count].ring_off = ring_off;
    cl->stg[cl->stg_count].src = src;
    cl->stg[cl->stg_count].size = (UINT32)(size > 65536 ? 65536 : size);
    cl->stg_count++;
}

/* XS_STAGE_CHECK: at submission, compare every staged snapshot recorded by these lists with the current title memory */
void xs_queue_stage_check(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count)
{
    static LONG64 n_total, n_diff, b_diff;
    static LONG n_log;
    UINT i, j;
    if (!xs_stage_check_mode() || !lists) return;
    for (i = 0; i < count; ++i)
    {
        struct xs_cmd_list *cl = lists[i];
        if (!cl) continue;
        for (j = 0; j < cl->stg_count; ++j)
        {
            const struct xs_stg_rec *r = &cl->stg[j];
            InterlockedIncrement64(&n_total);
            if (readable_bytes_at(r->src, r->size) >= r->size && memcmp(dev->transient_ptr + r->ring_off, r->src, r->size))
            {
                InterlockedIncrement64(&n_diff);
                InterlockedAdd64(&b_diff, r->size);
            }
        }
    }
    if (n_total && InterlockedIncrement(&n_log) % 200 == 1)
        WARN("STAGE_CHECK snapshots=%I64d changed_before_submit=%I64d (%I64d KiB)\n", n_total, n_diff, b_diff >> 10);
}

static D3D12_GPU_VIRTUAL_ADDRESS xs_stage_va_to_transient_ring(struct xs_device *dev,
        D3D12_GPU_VIRTUAL_ADDRESS key_va, const void *src_ptr, UINT64 byte_size)
{
    UINT64 copy_sz, avail, alloc_sz, dst_off = 0;
    UINT64 h_lo = 0, h_hi = 0;
    UINT32 cache_slot, q = 0, q_gen = 0;

    copy_sz = byte_size ? byte_size : 65536;
    if (copy_sz > 8ull * 1024 * 1024) copy_sz = 8ull * 1024 * 1024;
    avail = readable_bytes_at(src_ptr, copy_sz);

    if (avail)
    {
        xs_hash_mem_128(src_ptr, avail, &h_lo, &h_hi);
        h_lo ^= avail * 0x517cc1b727220a95ull;
        h_hi ^= copy_sz * 0x9e3779b97f4a7c15ull;
    }

    cache_slot = (UINT32)((((key_va >> 6) ^ (key_va >> 16) ^ (copy_sz >> 4)) & ((XS_STAGE_CACHE_SIZE / 4u) - 1u)) * 4u);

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
    {
        UINT32 w;
        for (w = 0; w < 4u; ++w)
        {
            struct xs_stage_cache_entry *ce = &dev->stage_cache[cache_slot + w];
            if (ce->quarter < 4 && ce->wrap_gen == dev->transient_q_gen[ce->quarter]
                    && ce->xbox_va == key_va && ce->byte_size == copy_sz
                    && ce->hash_lo == h_lo && ce->hash_hi == h_hi)
            {
                D3D12_GPU_VIRTUAL_ADDRESS hit_va = ce->host_va;
                dev->transient_q_dirty |= (1u << ce->quarter);
                LeaveCriticalSection(&dev->lock);
                xs_stage_note(hit_va - dev->transient_gpu_va, src_ptr, avail);
                return hit_va;
            }
        }
    }
    alloc_sz = (copy_sz + 255ull) & ~255ull;
    if (alloc_sz > (dev->transient_size >> 2) - 4096) alloc_sz = (dev->transient_size >> 2) - 4096;
    if (alloc_sz >= 262144ull)
    {
        static LONG s_big_cnt = 0;
        LONG n = InterlockedIncrement(&s_big_cnt);
        if (n <= 20 || (n % 500 == 0))
            WARN("TRANSIENT_BIG #%ld va=%#I64x sz=%I64u avail=%I64u head=%I64uMB\n",
                    (long)n, key_va, alloc_sz, avail, dev->transient_head >> 20);
    }
    transient_alloc_locked(dev, alloc_sz, &dst_off, &q, &q_gen);
    if (avail > alloc_sz) avail = alloc_sz;
    memcpy(dev->transient_ptr + dst_off, src_ptr, (SIZE_T)avail);
    if (avail < copy_sz && copy_sz <= alloc_sz)
        memset(dev->transient_ptr + dst_off + avail, 0, (SIZE_T)(copy_sz - avail));
    {
        D3D12_GPU_VIRTUAL_ADDRESS out_va = dev->transient_gpu_va + dst_off;
        UINT32 w, victim = cache_slot;
        for (w = 0; w < 4u; ++w)
        {
            struct xs_stage_cache_entry *cand = &dev->stage_cache[cache_slot + w];
            if (!cand->xbox_va || cand->quarter >= 4
                    || cand->wrap_gen != dev->transient_q_gen[cand->quarter]
                    || (cand->xbox_va == key_va && cand->byte_size == copy_sz))
            {
                victim = cache_slot + w;
                break;
            }
        }
        if (w == 4u)
            victim = cache_slot + ((UINT32)(dst_off >> 8) & 3u);
        {
            struct xs_stage_cache_entry *ce = &dev->stage_cache[victim];
            ce->xbox_va = key_va;
            ce->byte_size = copy_sz;
            ce->hash_lo = h_lo;
            ce->hash_hi = h_hi;
            ce->host_va = out_va;
            ce->wrap_gen = q_gen;
            ce->quarter = q;
        }
        LeaveCriticalSection(&dev->lock);
        xs_stage_note(dst_off, src_ptr, avail);
        return out_va;
    }
}


/* Raw title memory used by GPU address without a resource object (root SRV/UAV straight at an XMem VA, as Scarlett
 * titles do): snapshotting it into the transient ring loses GPU writes (a compute pass writing counts that a later
 * mesh shader reads) and reads stale CPU memory instead. Back such ranges with an implicit placed UAV buffer so GPU
 * writes persist in its host copy and CPU writes are synced through the usual write-watched shadow. */
void xs_raw_va_mirror(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    static LONG n_mirrors;
    MEMORY_BASIC_INFORMATION mbi;
    D3D12_RESOURCE_DESC rd;
    UINT64 base, end, next = ~0ull;
    struct xs_resource *r = NULL;
    UINT32 i;
    static int off = -1;
    if (off < 0) off = getenv("XS_NO_RAW_MIRROR") ? 1 : 0;
    if (off || !dev || va < 0x10000ull || va >= 0x0000800000000000ull) return;
    if (xs_va_lookup(dev, va, NULL)) return;
    if (VirtualQuery((LPCVOID)(uintptr_t)va, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT
            || !(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)) || (mbi.Protect & PAGE_GUARD))
        return;
    base = va & ~0xffffull;
    if (base < (UINT64)(uintptr_t)mbi.BaseAddress) base = (UINT64)(uintptr_t)mbi.BaseAddress;
    end = (UINT64)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    if (end > base + (16ull << 20)) end = base + (16ull << 20);
    EnterCriticalSection(&dev->lock);
    for (i = 0; i < dev->va_count; ++i)
    {
        const struct xs_va_node *n = &dev->va_nodes[i];
        if (n->base > va && n->base < next) next = n->base;
        if (n->base <= base && n->base + n->size > base) base = n->base + n->size; /* do not shadow lower resources */
    }
    LeaveCriticalSection(&dev->lock);
    if (end > next) end = next;
    if (base > va || end <= va || end - base < 256) return;
    memset(&rd, 0, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = end - base;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (SUCCEEDED(xs_resource_create_placed_x(dev, base, &rd, D3D12_RESOURCE_STATE_COMMON, NULL,
            &IID_ID3D12Resource, (void **)&r)) && r)
    {
        LONG n = InterlockedIncrement(&n_mirrors);
        if (n <= 20 || !(n & (n - 1)))
            WARN("RAW_MIRROR #%ld va=%#I64x window=[%#I64x,%#I64x) (%I64u KiB)\n", (long)n, va, base, end, (end - base) >> 10);
        /* the device keeps the implicit resource alive for the rest of its lifetime */
    }
}

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_sized(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, UINT64 byte_size)
{
    UINT64 off = 0, avail;
    struct xs_resource *res;
    if (!xbox_va || !dev) return 0;

    if (dev->m_NullConstantBufferAddress && xbox_va == dev->m_NullConstantBufferAddress)
        return xbox_va;

    res = xs_va_lookup(dev, xbox_va, &off);
    if (res && res->host_va)
    {
        /* Placed DEFAULT/UAV buffers with uav_buf_shadow are synced directly into res->host_res
         * at 64B cache-line granularity before every GPU submit (preserving GPU UAV writes!). */
        if (res->is_placed_x && res->cpu_ptr && !res->mapped_upload_ptr && !res->uav_buf_shadow
                && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            return xs_stage_va_to_transient_ring(dev, xbox_va, (const BYTE *)res->cpu_ptr + off, byte_size);
        }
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

    return xs_stage_va_to_transient_ring(dev, xbox_va, (const void *)(ULONG_PTR)xbox_va, byte_size);
}

/* Constant buffer VA translation: Xbox Scarlett only requires 16-byte CBV alignment, whereas
 * PC D3D12/Vulkan requires 256-byte alignment (NVIDIA truncates low offset bits!). Always stage
 * non-256-byte-aligned CBVs into the 256-byte-aligned transient ring buffer! */
D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_cbv(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, UINT64 byte_size)
{
    UINT64 off = 0, avail;
    struct xs_resource *res;
    if (!xbox_va || !dev) return 0;

    if (dev->m_NullConstantBufferAddress && xbox_va == dev->m_NullConstantBufferAddress)
        return xbox_va;

    res = xs_va_lookup(dev, xbox_va, &off);
    if (res && res->host_va)
    {
        D3D12_GPU_VIRTUAL_ADDRESS host_addr = res->host_va + off;
        bool unaligned = (host_addr & 255ull) != 0;
        if (unaligned)
        {
            static LONG s_unaligned_cbv = 0;
            if (InterlockedIncrement(&s_unaligned_cbv) <= 5)
                TRACE("Unaligned Scarlett CBV #%ld va=%#I64x off=%#I64x host=%#I64x sz=%I64u -> staging 256B-aligned\n",
                        (long)s_unaligned_cbv, xbox_va, off, host_addr, byte_size);
        }
        if (!unaligned && !(res->is_placed_x && res->cpu_ptr && !res->mapped_upload_ptr && !res->uav_buf_shadow
                && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER))
        {
            if (res->is_placed_x && res->mapped_upload_ptr && res->cpu_ptr
                    && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && off < res->desc.Width)
            {
                UINT64 rem = res->desc.Width - off;
                UINT64 sync_sz = byte_size ? byte_size : 65536;
                if (sync_sz > rem) sync_sz = rem;
                if (sync_sz > 65536) sync_sz = 65536;
                avail = readable_bytes_at((const BYTE *)res->cpu_ptr + off, sync_sz);
                if (avail)
                    memcpy((BYTE *)res->mapped_upload_ptr + off, (const BYTE *)res->cpu_ptr + off, (SIZE_T)avail);
            }
            return host_addr;
        }
        if (res->cpu_ptr)
        {
            UINT64 rem = (off < res->size_bytes) ? (res->size_bytes - off) : 0;
            UINT64 sz = byte_size ? byte_size : 65536;
            if (rem && sz > rem) sz = rem;
            if (sz > 65536) sz = 65536;
            return xs_stage_va_to_transient_ring(dev, xbox_va, (const BYTE *)res->cpu_ptr + off, sz);
        }
        if (res->mapped_upload_ptr && off < res->desc.Width)
        {
            UINT64 rem = res->desc.Width - off;
            UINT64 sz = byte_size ? byte_size : 65536;
            if (sz > rem) sz = rem;
            if (sz > 65536) sz = 65536;
            return xs_stage_va_to_transient_ring(dev, xbox_va, (const BYTE *)res->mapped_upload_ptr + off, sz);
        }
    }

    if (xbox_va & 255ull)
    {
        static LONG s_unaligned_raw_cbv = 0;
        if (InterlockedIncrement(&s_unaligned_raw_cbv) <= 5)
            TRACE("Unaligned raw Scarlett CBV #%ld va=%#I64x sz=%I64u -> staging 256B-aligned\n",
                    (long)s_unaligned_raw_cbv, xbox_va, byte_size);
    }
    return xs_stage_va_to_transient_ring(dev, xbox_va, (const void *)(ULONG_PTR)xbox_va, byte_size ? byte_size : 65536);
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

/* Fast collision-free 64-bit checksum over placed CPU memory:
 * - For <= 512 KiB: hashes every 8-byte word (100% exact).
 * - For <= 8 MiB (font atlases, dynamic UI VBs/IBs, Bink2 planes): hashes 8 bytes every 64-byte cache line
 *   (hits every single row and every 64-byte glyph/vertex strip, < 0.05 ms for 4 MiB).
 * - For > 8 MiB: hashes 4096 scattered 8-byte words at an ODD coprime stride (never aliases power-of-2 pitches!). */
static UINT64 quick_mem_checksum(const void *ptr, UINT64 size)
{
    const BYTE *b = (const BYTE *)ptr;
    UINT64 h0 = 0x9e3779b97f4a7c15ull ^ size;
    UINT64 h1 = 0xbf58476d1ce4e5b9ull;
    UINT64 i = 0;

    if (!ptr || !size) return 0;

    if (size <= 512ull * 1024)
    {
        while (i + 16 <= size)
        {
            UINT64 w0, w1;
            memcpy(&w0, b + i, 8);
            memcpy(&w1, b + i + 8, 8);
            h0 = (h0 ^ w0) * 0x9e3779b185ebca87ull;
            h1 = (h1 ^ w1) * 0xc2b2ae3d27d4eb4full;
            i += 16;
        }
        while (i < size) { h0 = (h0 ^ b[i++]) * 1099511628211ull; }
    }
    else if (size <= 8ull * 1024 * 1024)
    {
        /* Odd-offset cache-line sweep (61-byte prime stride -> visits all 64 alignments & every row) */
        for (i = 0; i + 8 <= size; i += 61)
        {
            UINT64 w;
            memcpy(&w, b + i, 8);
            h0 = (h0 ^ w) * 0x9e3779b185ebca87ull;
        }
        {
            UINT64 w;
            memcpy(&w, b + size - 8, 8);
            h1 = (h1 ^ w) * 0xc2b2ae3d27d4eb4full;
        }
    }
    else
    {
        UINT64 step = ((size - 8) / 4096) | 1ull;
        if (step < 61) step = 61;
        for (i = 0; i + 8 <= size; i += step)
        {
            UINT64 w;
            memcpy(&w, b + i, 8);
            h0 = (h0 ^ w) * 0x9e3779b185ebca87ull;
        }
        {
            UINT64 w;
            memcpy(&w, b + size - 8, 8);
            h1 = (h1 ^ w) * 0xc2b2ae3d27d4eb4full;
        }
    }

    h0 ^= (h1 >> 17) ^ (h1 << 13);
    h0 ^= h0 >> 33;
    h0 *= 0xff51afd7ed558ccdull;
    h0 ^= h0 >> 33;
    return h0;
}

/* Fast sampled 64-bit checksum for tiled BC/GPU texture mips (at most 64 word reads per mip -> < 2 us/texture). */
static UINT64 quick_tiled_mip_checksum(const void *ptr, UINT64 size)
{
    const BYTE *b = (const BYTE *)ptr;
    UINT64 h0 = 0x9e3779b97f4a7c15ull ^ size;
    UINT64 h1 = 0xbf58476d1ce4e5b9ull;
    UINT64 i = 0;

    if (!ptr || !size) return 0;

    if (size <= 512)
    {
        while (i + 8 <= size)
        {
            UINT64 w;
            memcpy(&w, b + i, 8);
            h0 = (h0 ^ w) * 0x9e3779b185ebca87ull;
            i += 8;
        }
        while (i < size) { h0 = (h0 ^ b[i++]) * 1099511628211ull; }
    }
    else
    {
        UINT64 step = ((size - 8) / 64) | 1ull;
        for (i = 0; i + 8 <= size; i += step)
        {
            UINT64 w;
            memcpy(&w, b + i, 8);
            h0 = (h0 ^ w) * 0x9e3779b185ebca87ull;
        }
        {
            UINT64 w;
            memcpy(&w, b + size - 8, 8);
            h1 = (h1 ^ w) * 0xc2b2ae3d27d4eb4full;
        }
    }

    h0 ^= (h1 >> 17) ^ (h1 << 13);
    h0 ^= h0 >> 33;
    h0 *= 0xff51afd7ed558ccdull;
    h0 ^= h0 >> 33;
    return h0;
}

/* Fast sampled 64-bit checksum for placed buffers (exact <= 64 KiB, 512 odd-stride samples > 64 KiB). */
static UINT64 quick_buf_checksum(const void *ptr, UINT64 size)
{
    const BYTE *b = (const BYTE *)ptr;
    UINT64 h0 = 0x9e3779b97f4a7c15ull ^ size;
    UINT64 h1 = 0xbf58476d1ce4e5b9ull;
    UINT64 i = 0;

    if (!ptr || !size) return 0;
    if (size <= 64ull * 1024)
        return quick_mem_checksum(ptr, size);

    {
        UINT64 step = ((size - 8) / 512) | 1ull;
        for (i = 0; i + 8 <= size; i += step)
        {
            UINT64 w;
            memcpy(&w, b + i, 8);
            h0 = (h0 ^ w) * 0x9e3779b185ebca87ull;
        }
        {
            UINT64 w;
            memcpy(&w, b + size - 8, 8);
            h1 = (h1 ^ w) * 0xc2b2ae3d27d4eb4full;
        }
    }
    h0 ^= (h1 >> 17) ^ (h1 << 13);
    h0 ^= h0 >> 33;
    h0 *= 0xff51afd7ed558ccdull;
    h0 ^= h0 >> 33;
    return h0;
}

/* Ensure a shared 128 MiB UPLOAD staging ring for detiling placed textures into host Vulkan images */
static bool ensure_tex_upload_ring_locked(struct xs_device *dev, UINT64 min_bytes)
{
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC rd;
    void *mapped = NULL;
    UINT64 want = 128ull * 1024 * 1024;
    HRESULT hr;

    if (dev->tex_upload_buf && dev->tex_upload_size >= min_bytes)
        return true;
    if (!dev->host_dev)
        return false;

    if (min_bytes > want)
        want = (min_bytes + 65535ull) & ~65535ull;

    if (dev->tex_upload_buf)
    {
        if (dev->tex_upload_ptr) ID3D12Resource_Unmap(dev->tex_upload_buf, 0, NULL);
        ID3D12Resource_Release(dev->tex_upload_buf);
        dev->tex_upload_buf = NULL;
        dev->tex_upload_ptr = NULL;
        dev->tex_upload_size = 0;
        dev->tex_upload_head = 0;
    }

    memset(&hp, 0, sizeof(hp));
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;

    memset(&rd, 0, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = want;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    hr = xs_dbg_ccr(__LINE__, dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&dev->tex_upload_buf);
    if (FAILED(hr) || !dev->tex_upload_buf)
    {
        WARN("Failed to create %I64u-byte texture upload staging ring hr=%#x\n", want, (unsigned)hr);
        return false;
    }
    if (FAILED(ID3D12Resource_Map(dev->tex_upload_buf, 0, NULL, &mapped)) || !mapped)
    {
        ID3D12Resource_Release(dev->tex_upload_buf);
        dev->tex_upload_buf = NULL;
        return false;
    }
    dev->tex_upload_ptr = (BYTE *)mapped;
    dev->tex_upload_size = want;
    dev->tex_upload_head = 0;
    TRACE("Allocated %I64u MB shared Scarlett texture detile/upload ring\n", want >> 20);
    return true;
}

/* Lazily create and cache XGTextureAddressComputer + exact per-subresource byte ranges on a placed texture */
static bool ensure_resource_xg_layout(struct xs_resource *res)
{
    typedef HRESULT (__cdecl *PFN_GetLayout)(void *, XG_RESOURCE_LAYOUT *);
    void *const *vt;
    XG_RESOURCE_LAYOUT *layout;
    const XG_PLANE_LAYOUT *pl;
    UINT32 mips, slices, sub_cnt, sub;
    bool is_3d;

    if (res->xg_comp && res->xg_sub_count)
        return true;
    if (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        return false;

    if (!res->xg_comp)
    {
        if (FAILED(XGCreateTextureComputer(&res->desc, &res->xg_comp)) || !res->xg_comp)
            return false;
    }

    layout = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*layout));
    if (!layout) return false;

    vt = *(void *const *const *)res->xg_comp;
    if (FAILED(((PFN_GetLayout)vt[2])(res->xg_comp, layout)) || !layout->Planes)
    {
        HeapFree(GetProcessHeap(), 0, layout);
        return false;
    }

    pl = &layout->Plane[0];
    mips = layout->MipLevels ? layout->MipLevels : 1u;
    if (mips > XG_MAX_MIPS) mips = XG_MAX_MIPS;
    is_3d = (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    slices = is_3d ? 1u : (res->desc.DepthOrArraySize ? res->desc.DepthOrArraySize : 1u);
    sub_cnt = mips * slices;

    res->xg_sub_off = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sub_cnt * sizeof(UINT64));
    res->xg_sub_len = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sub_cnt * sizeof(UINT64));
    if (!res->xg_sub_off || !res->xg_sub_len)
    {
        if (res->xg_sub_off) { HeapFree(GetProcessHeap(), 0, res->xg_sub_off); res->xg_sub_off = NULL; }
        if (res->xg_sub_len) { HeapFree(GetProcessHeap(), 0, res->xg_sub_len); res->xg_sub_len = NULL; }
        HeapFree(GetProcessHeap(), 0, layout);
        return false;
    }

    res->xg_mips = mips;
    res->xg_slices = slices;
    res->xg_sub_count = sub_cnt;
    if (layout->SizeBytes > res->size_bytes)
        res->size_bytes = layout->SizeBytes;

    for (sub = 0; sub < sub_cnt; ++sub)
    {
        UINT32 mip = is_3d ? sub : (sub % mips);
        UINT32 slice = is_3d ? 0u : (sub / mips);
        const XG_MIPLEVEL_LAYOUT *ml = &pl->MipLayout[mip];
        UINT64 off, len;

        if (ml->IsMipTail)
        {
            off = pl->BaseOffsetBytes + (UINT64)slice * pl->SliceSizeBytes;
            len = pl->BaseAlignmentBytes ? pl->BaseAlignmentBytes : 65536ull;
            if (is_3d && ml->SizeBytes > len) len = ml->SizeBytes;
        }
        else
        {
            off = pl->BaseOffsetBytes + (UINT64)slice * pl->SliceSizeBytes + ml->OffsetBytes;
            len = is_3d ? ml->SizeBytes : (ml->Slice2DSizeBytes ? ml->Slice2DSizeBytes : ml->SizeBytes);
            if (!len) len = pl->BaseAlignmentBytes ? pl->BaseAlignmentBytes : 256ull;
        }
        if (off >= pl->BaseOffsetBytes + pl->SizeBytes)
        {
            off = 0;
            len = 0;
        }
        else if (off + len > pl->BaseOffsetBytes + pl->SizeBytes)
        {
            len = (pl->BaseOffsetBytes + pl->SizeBytes) - off;
        }
        res->xg_sub_off[sub] = off;
        res->xg_sub_len[sub] = len;
    }

    HeapFree(GetProcessHeap(), 0, layout);
    return true;
}

static bool is_mem_all_zero(const void *ptr, UINT64 len)
{
    const BYTE *p = (const BYTE *)ptr;
    UINT64 i = 0;
    while (i + 8 <= len)
    {
        UINT64 v;
        memcpy(&v, p + i, 8);
        if (v) return false;
        i += 8;
    }
    while (i < len)
    {
        if (p[i]) return false;
        ++i;
    }
    return true;
}

#define XS_RAW_HASH_BUCKETS 65536u

static UINT32 xs_raw_va_hash(UINT64 va)
{
    UINT64 x = va >> 12;
    x ^= x >> 17;
    x *= 0xbf58476d1ce4e5b9ull;
    return (UINT32)(x ^ (x >> 31)) & (XS_RAW_HASH_BUCKETS - 1u);
}

static void xs_raw_enqueue_dirty_locked(struct xs_device *dev, struct xs_resource *res)
{
    if (!dev || !res || !res->is_raw_placed || res->in_raw_dirty_list) return;
    if (dev->raw_dirty_count == dev->raw_dirty_cap)
    {
        UINT32 nc = dev->raw_dirty_cap ? dev->raw_dirty_cap * 2u : 256u;
        struct xs_resource **arr = dev->raw_dirty_list
                ? HeapReAlloc(GetProcessHeap(), 0, dev->raw_dirty_list, nc * sizeof(*arr))
                : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*arr));
        if (!arr) return;
        dev->raw_dirty_list = arr;
        dev->raw_dirty_cap = nc;
    }
    dev->raw_dirty_list[dev->raw_dirty_count++] = res;
    res->in_raw_dirty_list = true;
}

void xs_device_mark_va_range_dirty(struct xs_device *dev, UINT64 dst_va, UINT64 len_bytes)
{
    UINT32 i;
    UINT64 dst_end;
    ULONGLONG now_ms;

    if (!dev || !dst_va || !len_bytes) return;
    dst_end = dst_va + len_bytes;
    now_ms = GetTickCount64();

    EnterCriticalSection(&dev->lock);
    for (i = 0; i < dev->va_count; ++i)
    {
        struct xs_resource *res = dev->va_nodes[i].res;
        UINT64 rbase = dev->va_nodes[i].base;
        UINT64 rend = rbase + dev->va_nodes[i].size;
        if (res && rbase < dst_end && rend > dst_va)
        {
            res->cpu_dirty = true;
            res->last_scan_ms = 0;
            res->last_change_ms = now_ms;
        }
    }
    if (dev->raw_placed_count && dst_end > dev->raw_va_min && dst_va < dev->raw_va_max)
    {
        for (i = 0; i < dev->raw_placed_count; ++i)
        {
            struct xs_resource *res = dev->raw_placed_res[i];
            if (!res) continue;
            if (res->xbox_va < dst_end && res->xbox_va + res->size_bytes > dst_va)
            {
                res->cpu_dirty = true;
                res->last_scan_ms = 0;
                res->last_change_ms = now_ms;
                xs_raw_enqueue_dirty_locked(dev, res);
            }
        }
    }
    LeaveCriticalSection(&dev->lock);
}

static void xs_check_dirty_placed_tex_locked(struct xs_resource *res, ULONGLONG now_ms,
        bool is_hot, bool in_cold_win, struct xs_dirty_tex_item *out_texs, UINT32 *n_dirty, UINT32 cap)
{
    UINT32 start_sub;
    bool whole_readable;
    UINT64 readable_mask = 0;
    UINT32 readable_count = 0;
    UINT64 combined_csum = 14695981039346656037ull;
    UINT32 sub;

    if (!res || !res->is_placed_x || !res->cpu_ptr || !res->host_res) return;
    if (res->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        return;
    if (!out_texs || *n_dirty >= cap) return;

    /* Placed texture: Bink2 1-mip linear video planes always check immediately;
     * other hot textures throttle to 16ms (linear) / 64ms (tiled); cold textures run in the round-robin sweep. */
    {
        bool is_video_plane = (!res->is_tiled && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
                && res->desc.MipLevels == 1 && res->desc.DepthOrArraySize == 1
                && (res->desc.Format == DXGI_FORMAT_R8_UNORM || res->desc.Format == DXGI_FORMAT_A8_UNORM));
        if (!is_video_plane && !res->cpu_dirty)
        {
            if (!is_hot)
            {
                if (!in_cold_win) return;
            }
            else
            {
                UINT32 scan_ms = res->is_tiled ? 64u : 16u;
                if (res->last_scan_ms && (now_ms - res->last_scan_ms) < scan_ms)
                    return;
            }
        }
    }

    if (!ensure_resource_xg_layout(res))
        return;

    start_sub = res->host_base_mip;
    whole_readable = (!start_sub && res->size_bytes && is_memory_readable(res->cpu_ptr, res->size_bytes));

    if (whole_readable)
    {
        readable_count = res->xg_sub_count;
        readable_mask = (res->xg_sub_count >= 64) ? ~0ull : ((1ull << res->xg_sub_count) - 1ull);
        for (sub = 0; sub < res->xg_sub_count; ++sub)
        {
            if (res->xg_sub_len[sub])
            {
                const BYTE *sp = (const BYTE *)res->cpu_ptr + res->xg_sub_off[sub];
                UINT64 h = res->is_tiled
                        ? quick_tiled_mip_checksum(sp, res->xg_sub_len[sub])
                        : quick_mem_checksum(sp, res->xg_sub_len[sub]);
                combined_csum ^= h + 0x9e3779b97f4a7c15ull + (combined_csum << 6) + (combined_csum >> 2);
            }
        }
    }
    else
    {
        for (sub = start_sub; sub < res->xg_sub_count; ++sub)
        {
            UINT64 soff = res->xg_sub_off[sub], slen = res->xg_sub_len[sub];
            if (slen && is_memory_readable((const BYTE *)res->cpu_ptr + soff, slen))
            {
                const BYTE *sp = (const BYTE *)res->cpu_ptr + soff;
                UINT64 h = res->is_tiled
                        ? quick_tiled_mip_checksum(sp, slen)
                        : quick_mem_checksum(sp, slen);
                if (sub < 64) readable_mask |= (1ull << sub);
                readable_count++;
                combined_csum ^= h + 0x9e3779b97f4a7c15ull + (combined_csum << 6) + (combined_csum >> 2);
            }
        }
    }

    if (!readable_count)
    {
        res->last_scan_ms = now_ms;
        return;
    }

    combined_csum ^= readable_mask * 0x517cc1b727220a95ull ^ ((UINT64)readable_count << 48);
    if (!res->cpu_dirty && combined_csum == res->last_upload_checksum
            && readable_mask == res->uploaded_subres_mask
            && readable_count == res->uploaded_subres_count)
    {
        res->last_scan_ms = now_ms;
        return;
    }

    /* Never upload all-zero CPU memory over GPU-written UAV textures (checked ONLY when dirty/changed!) */
    if (res->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
    {
        bool any_nonzero = false;
        for (sub = start_sub; sub < res->xg_sub_count && !any_nonzero; ++sub)
        {
            UINT64 soff = res->xg_sub_off[sub], slen = res->xg_sub_len[sub];
            if (!slen) continue;
            if (!whole_readable)
            {
                if (sub < 64) { if (!(readable_mask & (1ull << sub))) continue; }
                else if (!is_memory_readable((const BYTE *)res->cpu_ptr + soff, slen)) continue;
            }
            if (!is_mem_all_zero((const BYTE *)res->cpu_ptr + soff, slen))
                any_nonzero = true;
        }
        if (!any_nonzero)
        {
            res->last_upload_checksum = combined_csum;
            res->uploaded_subres_mask = readable_mask;
            res->uploaded_subres_count = readable_count;
            res->cpu_dirty = false;
            res->last_scan_ms = now_ms;
            return;
        }
    }

    if (!res->is_raw_placed)
        InterlockedIncrement(&res->hdr.m_RefCount);
    out_texs[*n_dirty].res = res;
    out_texs[*n_dirty].csum = combined_csum;
    out_texs[*n_dirty].readable_mask = readable_mask;
    out_texs[*n_dirty].readable_count = readable_count;
    out_texs[*n_dirty].whole_readable = whole_readable;
    (*n_dirty)++;
}

/* Single-pass adaptive flush for CPU-backed CreatePlacedResourceX / CreatePlacedRawSRV/UAVX resources:
 * - Syncs modified CPU-mapped placed buffers immediately.
 * - Collects dirty placed textures (up to cap) with pre-computed checksums & subresource residency masks
 *   into out_texs (taking a temporary ref on non-raw resources so caller can upload safely outside dev->lock).
 * - Hot resources (dirty, never uploaded, linear video planes, or modified within 3s) are checked immediately;
 *   cold static resources are swept round-robin (128 slots/submit) so 40k+ loaded 3D assets stay O(1) fast! */
UINT32 xs_device_collect_dirty_placed_resources(struct xs_device *dev, struct xs_dirty_tex_item *out_texs, UINT32 cap)
{
    UINT32 i, n_dirty = 0;
    UINT32 va_n, cold_start;
    ULONGLONG now_ms;

    if (!dev) return 0;
    now_ms = GetTickCount64();

    EnterCriticalSection(&dev->lock);
    va_n = dev->va_count;
    cold_start = va_n ? (dev->placed_cold_cursor % va_n) : 0;

    for (i = 0; i < va_n; ++i)
    {
        struct xs_resource *res = dev->va_nodes[i].res;
        bool is_hot, in_cold_win;

        if (!res || !res->is_placed_x || !res->cpu_ptr || !res->host_res)
            continue;
        if (res->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
            continue;

        is_hot = res->cpu_dirty || !res->last_upload_checksum
                || (res->last_change_ms && (now_ms - res->last_change_ms) < 3000ull);
        in_cold_win = !is_hot && (((i + va_n - cold_start) % va_n) < 128u);

        if (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            UINT64 check_bytes = res->desc.Width;
            UINT64 avail, csum;
            if (!res->mapped_upload_ptr || !check_bytes)
                continue;
            if (!is_hot && !in_cold_win)
                continue;
            avail = readable_bytes_at(res->cpu_ptr, check_bytes);
            if (!avail)
                continue;
            csum = quick_buf_checksum(res->cpu_ptr, avail) ^ (avail * 0x517cc1b727220a95ull);
            if (!res->cpu_dirty && csum == res->last_upload_checksum)
                continue;
            memcpy(res->mapped_upload_ptr, res->cpu_ptr, (SIZE_T)avail);
            res->last_upload_checksum = csum;
            res->cpu_dirty = false;
            res->last_change_ms = now_ms;
            continue;
        }

        xs_check_dirty_placed_tex_locked(res, now_ms, is_hot, in_cold_win, out_texs, &n_dirty, cap);
    }

    if (va_n)
        dev->placed_cold_cursor = (cold_start + 128u) % va_n;

    /* Drain newly created / remapped raw placed textures in O(dirty) instead of scanning all 40k+ entries! */
    if (out_texs && n_dirty < cap && dev->raw_dirty_count)
    {
        UINT32 consumed = 0, limit = dev->raw_dirty_count;
        if (limit > 512u) limit = 512u;
        for (i = 0; i < limit && n_dirty < cap; ++i)
        {
            struct xs_resource *res = dev->raw_dirty_list[i];
            consumed = i + 1u;
            if (!res) continue;
            res->in_raw_dirty_list = false;
            xs_check_dirty_placed_tex_locked(res, now_ms, true, true, out_texs, &n_dirty, cap);
        }
        if (consumed < dev->raw_dirty_count)
            memmove(&dev->raw_dirty_list[0], &dev->raw_dirty_list[consumed],
                    (dev->raw_dirty_count - consumed) * sizeof(dev->raw_dirty_list[0]));
        dev->raw_dirty_count -= consumed;
    }

    /* Background round-robin sweep over raw_placed_res (256 slots/submit) to catch late-mapped textures */
    if (out_texs && n_dirty < cap && dev->raw_placed_count)
    {
        UINT32 rn = dev->raw_placed_count;
        UINT32 rstart = dev->raw_cold_cursor % rn;
        UINT32 rsweep = (rn < 256u) ? rn : 256u;
        for (i = 0; i < rsweep && n_dirty < cap; ++i)
        {
            struct xs_resource *res = dev->raw_placed_res[(rstart + i) % rn];
            if (!res) continue;
            xs_check_dirty_placed_tex_locked(res, now_ms, false, true, out_texs, &n_dirty, cap);
        }
        dev->raw_cold_cursor = (rstart + rsweep) % rn;
    }

    LeaveCriticalSection(&dev->lock);
    return n_dirty;
}

static void xs_try_enable_uav_write_watch(struct xs_resource *r)
{
    typedef LONG (WINAPI *PFN_NtDirectGraphicsCall)(ULONG, void *, ULONG, void *, ULONG);
    static PFN_NtDirectGraphicsCall pNtDirectGraphicsCall = NULL;
    static bool s_resolved = false;
    MEMORY_BASIC_INFORMATION mbi;
    UINT64 args[2];

    if (!r || !r->cpu_ptr || !r->desc.Width) return;
    if (getenv("XS_NO_UAV_WW")) return;
    if (!s_resolved)
    {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll)
            pNtDirectGraphicsCall = (PFN_NtDirectGraphicsCall)GetProcAddress(ntdll, "NtDirectGraphicsCall");
        s_resolved = true;
    }
    if (!pNtDirectGraphicsCall) return;
    if (VirtualQuery(r->cpu_ptr, &mbi, sizeof(mbi)) != sizeof(mbi) || !mbi.AllocationBase)
        return;

    args[0] = (UINT64)(ULONG_PTR)r->cpu_ptr;
    args[1] = r->desc.Width;
    if (pNtDirectGraphicsCall(0x001500C4u, args, sizeof(args), NULL, 0) == 0)
    {
        r->uav_watch_alloc_base = mbi.AllocationBase;
        r->uav_watch_active = true;
        r->uav_watch_initial = true;
    }
}

static void xs_uav_emit_run(struct xs_device *dev, ID3D12GraphicsCommandList *host_cl,
        struct xs_resource *res, UINT64 run_start, UINT64 run_end, bool *buf_dirty, bool *gpu_work)
{
    UINT64 rlen = run_end - run_start;
    UINT64 need = (rlen + 15ull) & ~15ull;
    UINT64 aligned;
    if (!rlen) return;
    if (!dev->tex_upload_buf && !ensure_tex_upload_ring_locked(dev, need))
        return;
    aligned = (dev->tex_upload_head + 15ull) & ~15ull;
    if (aligned + need > dev->tex_upload_size)
    {
        if (need <= dev->tex_upload_size)
            aligned = 0;
        else
        {
            static LONG s_full = 0;
            if (InterlockedIncrement(&s_full) <= 10)
                WARN("UAV_BUF_RING_FULL #%ld need=%I64u head=%I64u size=%I64u\n",
                        (long)s_full, need, dev->tex_upload_head, dev->tex_upload_size);
            return;
        }
    }
    memcpy(dev->tex_upload_ptr + aligned, (const BYTE *)res->cpu_ptr + run_start, (SIZE_T)rlen);
    memcpy(res->uav_buf_shadow + run_start, (const BYTE *)res->cpu_ptr + run_start, (SIZE_T)rlen);
    dev->tex_upload_head = aligned + need;
    if (getenv("XS_DUMP_FRAME") && dev->dbg_present_count >= 798 && dev->dbg_present_count <= 812 && res->desc.Width > 100000000ull)
        WARN("UAV_EMIT f=%I64u res=%p [%#I64x..%#I64x) len=%I64u aligned=%#I64x\n",
                dev->dbg_present_count, res, run_start, run_end, rlen, aligned);
    ID3D12GraphicsCommandList_CopyBufferRegion(host_cl,
            res->host_res, run_start, dev->tex_upload_buf, aligned, rlen);
    *buf_dirty = true;
    *gpu_work = true;
}

static void xs_uav_diff_and_upload_slice(struct xs_device *dev, ID3D12GraphicsCommandList *host_cl,
        struct xs_resource *res, UINT64 slice_start, UINT64 slice_end, bool *buf_dirty, bool *gpu_work)
{
    const BYTE *cpu = (const BYTE *)res->cpu_ptr;
    BYTE *shd = res->uav_buf_shadow;
    UINT64 cur = slice_start;
    UINT64 run_start = ~0ull, run_end = 0;

    if (slice_end > res->desc.Width) slice_end = res->desc.Width;
    if (slice_start >= slice_end) return;
    if (memcmp(cpu + slice_start, shd + slice_start, (SIZE_T)(slice_end - slice_start)) == 0)
        return;

    while (cur < slice_end)
    {
        UINT64 clen = slice_end - cur;
        if (clen > 64ull) clen = 64ull;
        if (memcmp(cpu + cur, shd + cur, (SIZE_T)clen) != 0)
        {
            if (run_start == ~0ull) run_start = cur;
            run_end = cur + clen;
            if (run_end - run_start >= 4ull * 1024 * 1024)
            {
                xs_uav_emit_run(dev, host_cl, res, run_start, run_end, buf_dirty, gpu_work);
                run_start = ~0ull;
            }
        }
        else if (run_start != ~0ull)
        {
            xs_uav_emit_run(dev, host_cl, res, run_start, run_end, buf_dirty, gpu_work);
            run_start = ~0ull;
        }
        cur += clen;
    }
    if (run_start != ~0ull)
        xs_uav_emit_run(dev, host_cl, res, run_start, run_end, buf_dirty, gpu_work);
}

static void xs_uav_full_scan_buf(struct xs_device *dev, ID3D12GraphicsCommandList *host_cl,
        struct xs_resource *res, bool *buf_dirty, bool *gpu_work)
{
    const BYTE *cpu = (const BYTE *)res->cpu_ptr;
    BYTE *shd = res->uav_buf_shadow;
    UINT64 total = res->desc.Width;
    UINT64 off = 0;
    MEMORY_BASIC_INFORMATION mbi;

    while (off < total)
    {
        UINT64 reg_end, cur;
        if (VirtualQuery(cpu + off, &mbi, sizeof(mbi)) != sizeof(mbi) || !mbi.RegionSize)
            break;
        reg_end = (UINT64)((const BYTE *)mbi.BaseAddress - cpu) + (UINT64)mbi.RegionSize;
        if (reg_end <= off) break;
        if (reg_end > total) reg_end = total;

        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        {
            UINT64 run_start = ~0ull, run_end = 0;
            for (cur = off; cur < reg_end; )
            {
                UINT64 plen = reg_end - cur;
                if (plen > 4096ull) plen = 4096ull;
                if (memcmp(cpu + cur, shd + cur, (SIZE_T)plen) == 0)
                {
                    if (run_start != ~0ull)
                    {
                        xs_uav_emit_run(dev, host_cl, res, run_start, run_end, buf_dirty, gpu_work);
                        run_start = ~0ull;
                    }
                    cur += plen;
                    continue;
                }
                {
                    UINT64 p_off = 0;
                    while (p_off < plen)
                    {
                        UINT64 clen = plen - p_off;
                        if (clen > 64ull) clen = 64ull;
                        if (memcmp(cpu + cur + p_off, shd + cur + p_off, (SIZE_T)clen) != 0)
                        {
                            if (run_start == ~0ull) run_start = cur + p_off;
                            run_end = cur + p_off + clen;
                            if (run_end - run_start >= 4ull * 1024 * 1024)
                            {
                                xs_uav_emit_run(dev, host_cl, res, run_start, run_end, buf_dirty, gpu_work);
                                run_start = ~0ull;
                            }
                        }
                        else if (run_start != ~0ull)
                        {
                            xs_uav_emit_run(dev, host_cl, res, run_start, run_end, buf_dirty, gpu_work);
                            run_start = ~0ull;
                        }
                        p_off += clen;
                    }
                }
                cur += plen;
            }
            if (run_start != ~0ull)
                xs_uav_emit_run(dev, host_cl, res, run_start, run_end, buf_dirty, gpu_work);
        }
        off = reg_end;
    }
}

struct xs_watched_item
{
    UINT64 pstart;
    UINT64 pend;
    UINT64 alloc_base;
    UINT32 item_idx;
    bool   is_heap;
};

static int __cdecl cmp_watched_item(const void *a, const void *b)
{
    const struct xs_watched_item *ia = (const struct xs_watched_item *)a;
    const struct xs_watched_item *ib = (const struct xs_watched_item *)b;
    if (ia->alloc_base != ib->alloc_base) return (ia->alloc_base < ib->alloc_base) ? -1 : 1;
    if (ia->pstart != ib->pstart) return (ia->pstart < ib->pstart) ? -1 : 1;
    if (ia->pend != ib->pend) return (ia->pend < ib->pend) ? -1 : 1;
    if (ia->is_heap != ib->is_heap) return ia->is_heap ? -1 : 1;
    return (ia->item_idx < ib->item_idx) ? -1 : (ia->item_idx > ib->item_idx ? 1 : 0);
}

static bool append_watched_slices(struct xs_watched_item **arr, UINT32 *count, UINT32 *cap,
        struct xs_watched_item *stack_buf, const void *base_ptr, UINT64 byte_len,
        UINT32 item_idx, bool is_heap)
{
    UINT64 cur = (UINT64)(ULONG_PTR)base_ptr;
    UINT64 end = cur + byte_len;
    MEMORY_BASIC_INFORMATION mbi;
    bool added = false;

    while (cur < end)
    {
        UINT64 reg_end, ab, p0, p1;
        if (VirtualQuery((const void *)(ULONG_PTR)cur, &mbi, sizeof(mbi)) != sizeof(mbi) || !mbi.RegionSize)
            break;
        reg_end = (UINT64)(ULONG_PTR)mbi.BaseAddress + (UINT64)mbi.RegionSize;
        if (reg_end <= cur) break;
        if (reg_end > end) reg_end = end;

        ab = (UINT64)(ULONG_PTR)mbi.AllocationBase;
        if (ab && mbi.State == MEM_COMMIT)
        {
            p0 = cur & ~4095ull;
            p1 = (reg_end + 4095ull) & ~4095ull;
            if (*count > 0 && (*arr)[*count - 1].is_heap == is_heap
                    && (*arr)[*count - 1].item_idx == item_idx
                    && (*arr)[*count - 1].alloc_base == ab
                    && (*arr)[*count - 1].pend >= p0)
            {
                if (p1 > (*arr)[*count - 1].pend)
                    (*arr)[*count - 1].pend = p1;
                added = true;
            }
            else
            {
                if (*count == *cap)
                {
                    UINT32 nc = (*cap) * 2u;
                    struct xs_watched_item *na;
                    if (*arr == stack_buf)
                    {
                        na = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)nc * sizeof(*na));
                        if (na) memcpy(na, stack_buf, (SIZE_T)(*count) * sizeof(*na));
                    }
                    else
                        na = HeapReAlloc(GetProcessHeap(), 0, *arr, (SIZE_T)nc * sizeof(*na));
                    if (!na) break;
                    *arr = na;
                    *cap = nc;
                }
                (*arr)[*count].pstart = p0;
                (*arr)[*count].pend = p1;
                (*arr)[*count].alloc_base = ab;
                (*arr)[*count].item_idx = item_idx;
                (*arr)[*count].is_heap = is_heap;
                (*count)++;
                added = true;
            }
        }
        cur = reg_end;
    }
    return added;
}

/* Unified kernel write-watch pass for BOTH shader-visible descriptor heaps AND placed UAV/VB/CBV
 * buffers! On Scarlett UMA, titles commonly place their shader-visible descriptor heap inside the
 * same transient GPU ring buffer as dynamic vertex/constant buffers; running ONE merged
 * GetWriteWatch(WRITE_WATCH_FLAG_RESET) per overlapping interval guarantees dirty pages are
 * dispatched to BOTH subsystems and never stolen by one from the other. */
static void xs_enqueue_zero_buf(struct xs_device *dev, ID3D12Resource *host_res, UINT64 size)
{
    if (!dev || !host_res || !size) return;
    EnterCriticalSection(&dev->lock);
    if (dev->pending_zero_count >= dev->pending_zero_cap)
    {
        UINT32 nc = dev->pending_zero_cap ? dev->pending_zero_cap * 2u : 64u;
        void *np = dev->pending_zero
                ? HeapReAlloc(GetProcessHeap(), 0, dev->pending_zero, nc * sizeof(dev->pending_zero[0]))
                : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(dev->pending_zero[0]));
        if (!np)
        {
            LeaveCriticalSection(&dev->lock);
            return;
        }
        dev->pending_zero = np;
        dev->pending_zero_cap = nc;
    }
    ID3D12Resource_AddRef(host_res);
    dev->pending_zero[dev->pending_zero_count].host_res = host_res;
    dev->pending_zero[dev->pending_zero_count].size = size;
    dev->pending_zero_count++;
    LeaveCriticalSection(&dev->lock);
}

static bool xs_drain_pending_zero_bufs(struct xs_device *dev, ID3D12GraphicsCommandList *host_cl)
{
    static const UINT64 ZERO_CHUNK = 16ull * 1024 * 1024;
    struct {
        ID3D12Resource *host_res;
        UINT64          size;
    } *list = NULL;
    UINT32 count = 0, i;

    if (!dev || !host_cl) return false;
    EnterCriticalSection(&dev->lock);
    if (dev->pending_zero_count)
    {
        count = dev->pending_zero_count;
        list = (void *)dev->pending_zero;
        dev->pending_zero = NULL;
        dev->pending_zero_count = 0;
        dev->pending_zero_cap = 0;
    }
    LeaveCriticalSection(&dev->lock);

    if (!count || !list) return false;

    if (!dev->zero_gpu_buf)
    {
        D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1 };
        D3D12_RESOURCE_DESC zd;
        memset(&zd, 0, sizeof(zd));
        zd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        zd.Width = ZERO_CHUNK;
        zd.Height = 1;
        zd.DepthOrArraySize = 1;
        zd.MipLevels = 1;
        zd.SampleDesc.Count = 1;
        zd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (ensure_tex_upload_ring_locked(dev, ZERO_CHUNK)
                && SUCCEEDED(xs_dbg_ccr(__LINE__, dev, &hp, D3D12_HEAP_FLAG_NONE,
                        &zd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&dev->zero_gpu_buf))
                && dev->zero_gpu_buf)
        {
            D3D12_RESOURCE_BARRIER zb;
            UINT64 aligned = (dev->tex_upload_head + 15ull) & ~15ull;
            if (aligned + ZERO_CHUNK > dev->tex_upload_size) aligned = 0;
            memset(dev->tex_upload_ptr + aligned, 0, (SIZE_T)ZERO_CHUNK);
            ID3D12GraphicsCommandList_CopyBufferRegion(host_cl,
                    dev->zero_gpu_buf, 0, dev->tex_upload_buf, aligned, ZERO_CHUNK);
            dev->tex_upload_head = aligned + ZERO_CHUNK;
            memset(&zb, 0, sizeof(zb));
            zb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            zb.Transition.pResource = dev->zero_gpu_buf;
            zb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            zb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            zb.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            ID3D12GraphicsCommandList_ResourceBarrier(host_cl, 1, &zb);
        }
    }

    if (dev->zero_gpu_buf)
    {
        for (i = 0; i < count; ++i)
        {
            UINT64 off;
            D3D12_RESOURCE_BARRIER b;
            for (off = 0; off < list[i].size; )
            {
                UINT64 chunk = list[i].size - off;
                if (chunk > ZERO_CHUNK) chunk = ZERO_CHUNK;
                ID3D12GraphicsCommandList_CopyBufferRegion(host_cl,
                        list[i].host_res, off, dev->zero_gpu_buf, 0, chunk);
                off += chunk;
            }
            memset(&b, 0, sizeof(b));
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = list[i].host_res;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            ID3D12GraphicsCommandList_ResourceBarrier(host_cl, 1, &b);
            ID3D12Resource_Release(list[i].host_res);
        }
        HeapFree(GetProcessHeap(), 0, list);
        return true;
    }

    for (i = 0; i < count; ++i)
        ID3D12Resource_Release(list[i].host_res);
    HeapFree(GetProcessHeap(), 0, list);
    return false;
}

bool xs_device_sync_watched_gpu_memory(struct xs_device *dev, ID3D12GraphicsCommandList *host_cl,
        D3D12_COMMAND_LIST_TYPE cl_type)
{
    struct xs_desc_heap *heaps[16];
    struct xs_resource *stack_bufs[256];
    bool stack_dirty[256];
    struct xs_watched_item stack_watched[384];
    struct xs_resource **bufs = stack_bufs;
    bool *dirty_flags = stack_dirty;
    struct xs_watched_item *watched = stack_watched;
    UINT32 cap = ARRAY_SIZE(stack_bufs);
    UINT32 wcap = ARRAY_SIZE(stack_watched);
    UINT32 nheaps = 0, nbufs = 0, nwatched = 0, i;
    bool gpu_work = false;
    bool sync_bufs = (host_cl != NULL && dev && dev->placed_uav_buf_count > 0);

    if (!dev)
        return false;

    /* Zero-initialize newly created DEFAULT GPU buffers on-device (matches Xbox zeroed UMA memory)
     * BEFORE uploading non-zero CPU slices, so indirect arg buffers and counters never hold stale VRAM. */
    if (host_cl && xs_drain_pending_zero_bufs(dev, host_cl))
        gpu_work = true;

    EnterCriticalSection(&dev->lock);
    for (i = 0; i < dev->desc_heap_count && nheaps < ARRAY_SIZE(heaps); ++i)
    {
        struct xs_desc_heap *h = dev->desc_heaps[i];
        if (!h || !h->shadow_cpu || !h->host_heap || !h->desc.NumDescriptors) continue;
        if (!(h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) continue;
        if (h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
                && h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
            continue;
        InterlockedIncrement(&h->hdr.m_RefCount);
        heaps[nheaps++] = h;
    }
    if (sync_bufs)
    {
        if (dev->va_count > cap)
        {
            struct xs_resource **dyn = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)dev->va_count * sizeof(*dyn));
            bool *ddir = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)dev->va_count * sizeof(*ddir));
            if (dyn && ddir)
            {
                bufs = dyn;
                dirty_flags = ddir;
                cap = dev->va_count;
            }
            else
            {
                if (dyn) HeapFree(GetProcessHeap(), 0, dyn);
                if (ddir) HeapFree(GetProcessHeap(), 0, ddir);
            }
        }
        for (i = 0; i < dev->va_count && nbufs < cap; ++i)
        {
            struct xs_resource *res = dev->va_nodes[i].res;
            if (!res || !res->is_placed_x || res->mapped_upload_ptr || !res->uav_buf_shadow
                    || !res->cpu_ptr || !res->host_res
                    || res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !res->desc.Width)
                continue;
            if (!res->is_raw_placed)
                InterlockedIncrement(&res->hdr.m_RefCount);
            dirty_flags[nbufs] = false;
            bufs[nbufs++] = res;
        }
    }
    LeaveCriticalSection(&dev->lock);

    if (!nheaps && !nbufs)
    {
        if (bufs != stack_bufs)
        {
            HeapFree(GetProcessHeap(), 0, bufs);
            HeapFree(GetProcessHeap(), 0, dirty_flags);
        }
        return gpu_work;
    }

    for (i = 0; i < nheaps; ++i)
    {
        struct xs_desc_heap *h = heaps[i];
        UINT64 shadow_bytes = (UINT64)h->desc.NumDescriptors * h->xbox_inc;
        xs_desc_flush_pending_pages(dev, h);
        if (!h->shadow_watch_active)
        {
            xs_desc_sync_heap_full(dev, h);
        }
        else
        {
            if (h->shadow_watch_initial)
            {
                h->shadow_watch_initial = false;
                xs_desc_sync_heap_full(dev, h);
            }
            if (!append_watched_slices(&watched, &nwatched, &wcap, stack_watched,
                    h->shadow_cpu, shadow_bytes, i, true))
            {
                h->shadow_watch_active = false;
                xs_desc_sync_heap_full(dev, h);
            }
        }
    }

    for (i = 0; i < nbufs; ++i)
    {
        struct xs_resource *res = bufs[i];
        if (!res->uav_watch_active)
        {
            xs_uav_full_scan_buf(dev, host_cl, res, &dirty_flags[i], &gpu_work);
        }
        else
        {
            if (res->uav_watch_initial)
            {
                res->uav_watch_initial = false;
                xs_uav_full_scan_buf(dev, host_cl, res, &dirty_flags[i], &gpu_work);
            }
            if (!append_watched_slices(&watched, &nwatched, &wcap, stack_watched,
                    res->cpu_ptr, res->desc.Width, i, false))
            {
                res->uav_watch_active = false;
                xs_uav_full_scan_buf(dev, host_cl, res, &dirty_flags[i], &gpu_work);
            }
        }
    }

    if (nbufs)
    {
        static UINT32 s_max_nbufs = 0;
        if (nbufs > s_max_nbufs)
        {
            UINT64 tot = 0;
            UINT32 k;
            s_max_nbufs = nbufs;
            for (k = 0; k < nbufs; ++k) tot += bufs[k]->desc.Width;
            WARN("UAV_BUFS_COUNT n=%u watched=%u heaps=%u total=%I64u MiB\n",
                    nbufs, nwatched, nheaps, tot >> 20);
        }
    }

    if (nwatched)
    {
        UINT32 wi = 0;
        void *dirty_pages[2048];
        if (nwatched > 1)
            qsort(watched, nwatched, sizeof(watched[0]), cmp_watched_item);

        while (wi < nwatched)
        {
            UINT32 w_lo = wi;
            UINT64 ab = watched[wi].alloc_base;
            UINT64 iv_start = watched[wi].pstart;
            UINT64 iv_end = watched[wi].pend;
            UINT64 q_start;
            bool ok = true;

            wi++;
            while (wi < nwatched && watched[wi].alloc_base == ab && watched[wi].pstart <= iv_end)
            {
                if (watched[wi].pend > iv_end) iv_end = watched[wi].pend;
                wi++;
            }

            q_start = iv_start;
            while (q_start < iv_end)
            {
                ULONG_PTR cnt = ARRAY_SIZE(dirty_pages);
                DWORD gran = 0;
                if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, (void *)(ULONG_PTR)q_start,
                        (SIZE_T)(iv_end - q_start), dirty_pages, &cnt, &gran) != 0)
                {
                    ok = false;
                    break;
                }
                if (!cnt) break;
                {
                    ULONG_PTR d;
                    UINT32 k;
                    if (!gran) gran = 4096u;

                    /* 1) Sync any watched shader-visible descriptor heaps overlapping this batch */
                    for (k = w_lo; k < wi; ++k)
                    {
                        if (watched[k].is_heap)
                            xs_desc_sync_heap_page_list(dev, heaps[watched[k].item_idx], dirty_pages, cnt, gran);
                    }

                    /* 2) Diff & upload any watched placed UAV/VB/CBV buffers overlapping these dirty pages */
                    if (host_cl)
                    {
                        for (d = 0; d < cnt; ++d)
                        {
                            UINT64 p0 = (UINT64)(ULONG_PTR)dirty_pages[d];
                            UINT64 p1 = p0 + (UINT64)gran;
                            for (k = w_lo; k < wi; ++k)
                            {
                                struct xs_resource *res;
                                UINT64 b0, b1, s0, s1;
                                if (watched[k].pstart >= p1) break;
                                if (watched[k].is_heap || watched[k].pend <= p0) continue;
                                res = bufs[watched[k].item_idx];
                                b0 = (UINT64)(ULONG_PTR)res->cpu_ptr;
                                b1 = b0 + res->desc.Width;
                                if (p1 <= b0 || p0 >= b1) continue;
                                s0 = (p0 > b0) ? (p0 - b0) : 0ull;
                                s1 = (p1 < b1) ? (p1 - b0) : res->desc.Width;
                                xs_uav_diff_and_upload_slice(dev, host_cl, res, s0, s1,
                                        &dirty_flags[watched[k].item_idx], &gpu_work);
                            }
                        }
                    }

                    if (cnt < ARRAY_SIZE(dirty_pages)) break;
                    q_start = (UINT64)(ULONG_PTR)dirty_pages[cnt - 1] + (UINT64)gran;
                }
            }

            if (!ok)
            {
                UINT32 k;
                for (k = w_lo; k < wi; ++k)
                {
                    if (watched[k].is_heap)
                    {
                        struct xs_desc_heap *h = heaps[watched[k].item_idx];
                        if (h->shadow_watch_active)
                        {
                            h->shadow_watch_active = false;
                            xs_desc_sync_heap_full(dev, h);
                        }
                    }
                    else if (host_cl)
                    {
                        struct xs_resource *res = bufs[watched[k].item_idx];
                        if (res->uav_watch_active)
                        {
                            res->uav_watch_active = false;
                            xs_uav_full_scan_buf(dev, host_cl, res, &dirty_flags[watched[k].item_idx], &gpu_work);
                        }
                    }
                }
            }
        }
    }

    for (i = 0; i < nbufs; ++i)
    {
        if (dirty_flags[i])
        {
            struct xs_resource *res = bufs[i];
            static LONG s_uav_up = 0, s_uav_up_q2 = 0;
            if (cl_type == D3D12_COMMAND_LIST_TYPE_COMPUTE && InterlockedIncrement(&s_uav_up_q2) <= 15)
                WARN("UAV_BUF_UPLOAD_Q2 #%ld res=%p w=%I64u ring_used=%I64u/%I64u\n",
                        (long)s_uav_up_q2, res, res->desc.Width, dev->tex_upload_head, dev->tex_upload_size);
            else if (dev->tex_upload_head > 4096ull && InterlockedIncrement(&s_uav_up) <= 20)
                WARN("UAV_BUF_UPLOAD #%ld cl_type=%u res=%p w=%I64u ring_used=%I64u/%I64u\n",
                        (long)s_uav_up, (UINT)cl_type, res, res->desc.Width, dev->tex_upload_head, dev->tex_upload_size);
            {
                D3D12_RESOURCE_BARRIER b[2];
                memset(b, 0, sizeof(b));
                b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b[0].Transition.pResource = res->host_res;
                b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                if (cl_type == D3D12_COMMAND_LIST_TYPE_COPY)
                {
                    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    ID3D12GraphicsCommandList_ResourceBarrier(host_cl, 1, &b[0]);
                }
                else if (cl_type == D3D12_COMMAND_LIST_TYPE_COMPUTE)
                {
                    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    ID3D12GraphicsCommandList_ResourceBarrier(host_cl, 1, &b[0]);
                }
                else
                {
                    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
                    b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    b[1].UAV.pResource = res->host_res;
                    ID3D12GraphicsCommandList_ResourceBarrier(host_cl, 2, b);
                }
            }
        }
    }

    for (i = 0; i < nheaps; ++i)
        xs_desc_heap_release(heaps[i]);
    for (i = 0; i < nbufs; ++i)
    {
        if (!bufs[i]->is_raw_placed)
            IUnknown_Release((IUnknown *)bufs[i]);
    }
    if (bufs != stack_bufs)
    {
        HeapFree(GetProcessHeap(), 0, bufs);
        HeapFree(GetProcessHeap(), 0, dirty_flags);
    }
    if (watched != stack_watched)
        HeapFree(GetProcessHeap(), 0, watched);
    return gpu_work;
}

typedef HRESULT (__cdecl *PFN_XS_XG_COPY_FROM)(void *, void *, UINT32, UINT32, UINT32, const void *, UINT32, UINT32);

/* Guard placed-texture CPU detiling against concurrent NtMapUserPhysicalPages unmaps
 * or partially mapped sparse mip tails from the title's streaming threads. */
static bool xs_safe_copy_placed_subresource(PFN_XS_XG_COPY_FROM pCopyFrom, void *xg_comp,
        BYTE *dst, UINT32 sub, const BYTE *src_base, UINT64 soff, UINT64 slen,
        UINT64 sub_bytes, UINT32 row_pitch, UINT32 slice_pitch)
{
    volatile bool ok = true;
    __TRY
    {
        HRESULT cphr = pCopyFrom(xg_comp, dst, 0, sub, 0, src_base, row_pitch, slice_pitch);
        if (FAILED(cphr))
        {
            SIZE_T copy_sz = (SIZE_T)(sub_bytes < slen ? sub_bytes : slen);
            if (copy_sz) memcpy(dst, src_base + soff, copy_sz);
        }
    }
    __EXCEPT_PAGE_FAULT
    {
        ok = false;
    }
    __ENDTRY
    return ok;
}

bool xs_device_upload_placed_textures(struct xs_device *dev, ID3D12GraphicsCommandList *host_cl,
        const struct xs_dirty_tex_item *texs, UINT32 count)
{
    UINT32 ti;
    bool gpu_work = false;
    ULONGLONG now_ms;

    if (!dev || !host_cl || !texs || !count) return false;
    now_ms = GetTickCount64();

    for (ti = 0; ti < count; ++ti)
    {
        struct xs_resource *res = texs[ti].res;
        bool whole_readable = texs[ti].whole_readable;
        UINT64 readable_mask = texs[ti].readable_mask;
        UINT32 readable_count = texs[ti].readable_count;
        UINT64 combined_csum = texs[ti].csum;
        D3D12_RESOURCE_DESC clean;
        D3D12_RESOURCE_BARRIER b = {0};
        void *const *vt;
        PFN_XS_XG_COPY_FROM pCopyFrom;
        bool transitioned = false;
        bool all_uploaded = true;
        UINT32 uploaded_now = 0, sub;

        if (!res || !res->host_res || !res->cpu_ptr || !res->xg_comp)
            continue;

        vt = *(void *const *const *)res->xg_comp;
        pCopyFrom = (PFN_XS_XG_COPY_FROM)vt[9];
        if (res->host_base_mip > 0 && res->host_desc.Width)
        {
            clean = res->host_desc;
        }
        else
        {
            xs_sanitize_resource_desc(&res->desc, &clean, NULL, NULL);
            if (!clean.MipLevels) clean.MipLevels = (UINT16)res->xg_mips;
        }

        for (sub = res->host_base_mip; sub < res->xg_sub_count; ++sub)
        {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {0};
            UINT num_rows = 0;
            UINT64 row_size = 0, sub_bytes = 0, aligned_off, need_bytes;
            UINT64 soff = res->xg_sub_off[sub], slen = res->xg_sub_len[sub];
            D3D12_TEXTURE_COPY_LOCATION dst_loc = {0}, src_loc = {0};
            UINT32 slice_pitch, host_sub = sub - res->host_base_mip;

            if (!whole_readable)
            {
                if (sub < 64)
                {
                    if (!(readable_mask & (1ull << sub))) continue;
                }
            }
            if (!slen || !is_memory_readable((const BYTE *)res->cpu_ptr + soff, slen))
                continue;

            ID3D12Device2_GetCopyableFootprints(dev->host_dev, &clean, host_sub, 1, 0,
                    &fp, &num_rows, &row_size, &sub_bytes);
            if (!sub_bytes) continue;

            need_bytes = (sub_bytes + 511ull) & ~511ull;
            if (!ensure_tex_upload_ring_locked(dev, need_bytes))
            {
                all_uploaded = false;
                break;
            }

            aligned_off = (dev->tex_upload_head + 511ull) & ~511ull;
            if (aligned_off + need_bytes > dev->tex_upload_size)
            {
                if (gpu_work && need_bytes <= dev->tex_upload_size)
                {
                    all_uploaded = false;
                    break;
                }
                aligned_off = 0;
            }

            fp.Offset = aligned_off;
            slice_pitch = fp.Footprint.RowPitch * num_rows;

            if (!xs_safe_copy_placed_subresource(pCopyFrom, res->xg_comp,
                    dev->tex_upload_ptr + aligned_off, sub, (const BYTE *)res->cpu_ptr,
                    soff, slen, sub_bytes, fp.Footprint.RowPitch, slice_pitch))
            {
                all_uploaded = false;
                continue;
            }

            dev->tex_upload_head = aligned_off + need_bytes;

            if (!transitioned && res->current_state != D3D12_RESOURCE_STATE_COPY_DEST)
            {
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = res->host_res;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = res->current_state;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                ID3D12GraphicsCommandList_ResourceBarrier(host_cl, 1, &b);
                transitioned = true;
            }

            dst_loc.pResource = res->host_res;
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_loc.SubresourceIndex = host_sub;

            src_loc.pResource = dev->tex_upload_buf;
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint = fp;

            ID3D12GraphicsCommandList_CopyTextureRegion(host_cl, &dst_loc, 0, 0, 0, &src_loc, NULL);
            if (getenv("XS_DUMP_FRAME") && dev->dbg_present_count >= 798 && dev->dbg_present_count <= 812)
                WARN("TEX_EMIT f=%I64u res=%p %I64ux%u fmt=%u sub=%u\n",
                        dev->dbg_present_count, res, res->desc.Width, res->desc.Height, (UINT)res->desc.Format, sub);
            gpu_work = true;
            uploaded_now++;
        }

        if (transitioned)
        {
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = res->current_state;
            ID3D12GraphicsCommandList_ResourceBarrier(host_cl, 1, &b);
        }

        if (all_uploaded && uploaded_now)
        {
            res->last_upload_checksum = combined_csum;
            res->uploaded_subres_mask = readable_mask;
            res->uploaded_subres_count = readable_count;
            res->cpu_dirty = false;
            res->last_scan_ms = now_ms;
            res->last_change_ms = now_ms;
        }
        else if (!all_uploaded && res->is_raw_placed)
        {
            EnterCriticalSection(&dev->lock);
            xs_raw_enqueue_dirty_locked(dev, res);
            LeaveCriticalSection(&dev->lock);
        }
    }

    return gpu_work;
}

void xs_device_release_dirty_tex_refs(const struct xs_dirty_tex_item *texs, UINT32 count)
{
    UINT32 i;
    for (i = 0; i < count; ++i)
    {
        if (texs[i].res && !texs[i].res->is_raw_placed)
            IUnknown_Release((IUnknown *)texs[i].res);
    }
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

/* ============================================================================
 * 64 MiB ID3D12Heap Slab Suballocator (eliminates per-texture vkAllocateMemory)
 * ============================================================================ */

#define XS_POOL_BLOCK_SIZE     (64ull * 1024 * 1024)
#define XS_POOL_MAX_TEX_ALLOC  (32ull * 1024 * 1024)
#define XS_POOL_MAX_BUF_ALLOC  (16ull * 1024 * 1024)


static int __cdecl va_node_cmp(const void *a, const void *b)
{
    const struct xs_va_node *x = a, *y = b;
    return x->base < y->base ? -1 : x->base > y->base ? 1 : 0;
}

/* Diagnostic: sum of live registered resource sizes vs. union of their Xbox VA ranges (aliasing duplication) */
static void xs_va_overlap_stats(struct xs_device *dev)
{
    struct xs_va_node *copy;
    UINT32 n, i;
    UINT64 sum = 0, uni = 0, cur_end = 0, overl = 0, overl_n = 0;
    EnterCriticalSection(&dev->lock);
    n = dev->va_count;
    copy = n ? HeapAlloc(GetProcessHeap(), 0, n * sizeof(*copy)) : NULL;
    if (copy) memcpy(copy, dev->va_nodes, n * sizeof(*copy));
    LeaveCriticalSection(&dev->lock);
    if (!copy) return;
    qsort(copy, n, sizeof(*copy), va_node_cmp);
    for (i = 0; i < n; ++i)
    {
        UINT64 b = copy[i].base, e = b + copy[i].size;
        sum += copy[i].size;
        if (b < cur_end)
        {
            overl_n++;
            overl += copy[i].size;
            if (e > cur_end) { uni += e - cur_end; cur_end = e; }
        }
        else { uni += e - b; cur_end = e; }
    }
    WARN("VA_STATS nodes=%u sum=%I64u MiB union=%I64u MiB overlapping=%I64u nodes (%I64u MiB)\n",
            n, sum >> 20, uni >> 20, overl_n, overl >> 20);
    HeapFree(GetProcessHeap(), 0, copy);
}

static void xs_pool_free_slice(struct xs_device *dev, UINT8 pool_idx, UINT32 blk_idx,
        UINT64 off, UINT64 size)
{
    struct xs_mem_pool *pool;
    struct xs_pool_block *blk;
    ID3D12Heap *heap_to_release = NULL;
    UINT32 i;

    if (!dev || pool_idx >= XS_MEM_POOL_COUNT || !size) return;

    EnterCriticalSection(&dev->pool_lock);
    pool = &dev->mem_pools[pool_idx];
    if (blk_idx >= pool->block_count || !pool->blocks[blk_idx].heap)
    {
        LeaveCriticalSection(&dev->pool_lock);
        return;
    }
    blk = &pool->blocks[blk_idx];

    /* Find sorted insertion position */
    for (i = 0; i < blk->free_count; ++i)
        if (blk->free_ranges[i].off > off) break;

    /* Coalesce with previous and/or next range */
    {
        bool merge_prev = (i > 0 && blk->free_ranges[i - 1].off + blk->free_ranges[i - 1].size == off);
        bool merge_next = (i < blk->free_count && off + size == blk->free_ranges[i].off);
        if (merge_prev && merge_next)
        {
            blk->free_ranges[i - 1].size += size + blk->free_ranges[i].size;
            memmove(&blk->free_ranges[i], &blk->free_ranges[i + 1],
                    (blk->free_count - i - 1u) * sizeof(blk->free_ranges[0]));
            blk->free_count--;
        }
        else if (merge_prev)
        {
            blk->free_ranges[i - 1].size += size;
        }
        else if (merge_next)
        {
            blk->free_ranges[i].off = off;
            blk->free_ranges[i].size += size;
        }
        else
        {
            if (blk->free_count == blk->free_cap)
            {
                UINT32 nc = blk->free_cap ? blk->free_cap * 2u : 16u;
                struct xs_pool_range *nr = blk->free_ranges
                        ? HeapReAlloc(GetProcessHeap(), 0, blk->free_ranges, nc * sizeof(*nr))
                        : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*nr));
                if (nr) { blk->free_ranges = nr; blk->free_cap = nc; }
            }
            if (blk->free_count < blk->free_cap)
            {
                if (i < blk->free_count)
                    memmove(&blk->free_ranges[i + 1], &blk->free_ranges[i],
                            (blk->free_count - i) * sizeof(blk->free_ranges[0]));
                blk->free_ranges[i].off = off;
                blk->free_ranges[i].size = size;
                blk->free_count++;
            }
        }
    }

    if (blk->used >= size) blk->used -= size;
    else blk->used = 0;
    if (pool->live_bytes >= size) pool->live_bytes -= size;
    else pool->live_bytes = 0;

    if (blk->used == 0)
    {
        UINT32 empty_cnt = 0, k;
        for (k = 0; k < pool->block_count; ++k)
            if (pool->blocks[k].heap && pool->blocks[k].used == 0) empty_cnt++;
        if (empty_cnt > 2u)
        {
            heap_to_release = blk->heap;
            InterlockedAdd64(&dev->vram_placed_bytes, -(LONG64)XS_POOL_BLOCK_SIZE);
            blk->heap = NULL;
            if (blk->free_ranges) HeapFree(GetProcessHeap(), 0, blk->free_ranges);
            blk->free_ranges = NULL;
            blk->free_count = 0;
            blk->free_cap = 0;
        }
    }
    LeaveCriticalSection(&dev->pool_lock);

    if (heap_to_release)
        ID3D12Heap_Release(heap_to_release);
}

void xs_device_destroy_mem_pools(struct xs_device *dev)
{
    UINT32 pi, bi;
    if (!dev) return;
    EnterCriticalSection(&dev->pool_lock);
    for (pi = 0; pi < XS_MEM_POOL_COUNT; ++pi)
    {
        struct xs_mem_pool *pool = &dev->mem_pools[pi];
        for (bi = 0; bi < pool->block_count; ++bi)
        {
            if (pool->blocks[bi].heap) ID3D12Heap_Release(pool->blocks[bi].heap);
            if (pool->blocks[bi].free_ranges) HeapFree(GetProcessHeap(), 0, pool->blocks[bi].free_ranges);
        }
        if (pool->blocks) HeapFree(GetProcessHeap(), 0, pool->blocks);
        pool->blocks = NULL;
        pool->block_count = 0;
        pool->block_cap = 0;
        pool->live_bytes = 0;
    }
    LeaveCriticalSection(&dev->pool_lock);
}

static HRESULT xs_pool_alloc_placed(struct xs_device *dev, struct xs_resource *r,
        const D3D12_RESOURCE_DESC *clean, D3D12_RESOURCE_STATES init_state,
        const D3D12_CLEAR_VALUE *cv_ptr)
{
    D3D12_RESOURCE_DESC placed_desc;
    D3D12_RESOURCE_ALLOCATION_INFO info;
    struct xs_mem_pool *pool;
    ID3D12Heap *heap = NULL;
    UINT8 pool_idx;
    UINT32 blk_idx = 0, bi, ri;
    UINT64 max_alloc, align, size, aligned_off = 0;
    bool found = false, stats_due = false;
    HRESULT hr;

    if (!dev || !dev->host_dev || !r || !clean) return E_INVALIDARG;

    if (clean->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        pool_idx = 1u;
        max_alloc = XS_POOL_MAX_BUF_ALLOC;
        if (clean->Width > max_alloc) return E_NOINTERFACE;
    }
    else if (!(clean->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
    {
        pool_idx = 0u;
        max_alloc = XS_POOL_MAX_TEX_ALLOC;
    }
    else
    {
        return E_NOINTERFACE;
    }

    placed_desc = *clean;
    if (pool_idx == 0u && placed_desc.SampleDesc.Count <= 1u
            && placed_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
            && placed_desc.Width <= 256u && placed_desc.Height <= 256u)
    {
        placed_desc.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
        info = ID3D12Device2_GetResourceAllocationInfo(dev->host_dev, 0, 1, &placed_desc);
        if (info.SizeInBytes == ~0ull || !info.SizeInBytes)
        {
            placed_desc.Alignment = 0;
            info = ID3D12Device2_GetResourceAllocationInfo(dev->host_dev, 0, 1, &placed_desc);
        }
    }
    else
    {
        placed_desc.Alignment = 0;
        info = ID3D12Device2_GetResourceAllocationInfo(dev->host_dev, 0, 1, &placed_desc);
    }

    if (!info.SizeInBytes || info.SizeInBytes == ~0ull || info.SizeInBytes > max_alloc)
        return E_NOINTERFACE;

    size = info.SizeInBytes;
    align = info.Alignment ? info.Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    pool = &dev->mem_pools[pool_idx];

    EnterCriticalSection(&dev->pool_lock);
    for (bi = 0; bi < pool->block_count && !found; ++bi)
    {
        struct xs_pool_block *blk = &pool->blocks[bi];
        if (!blk->heap || blk->size - blk->used < size) continue;
        for (ri = 0; ri < blk->free_count; ++ri)
        {
            UINT64 r0 = blk->free_ranges[ri].off;
            UINT64 r1 = r0 + blk->free_ranges[ri].size;
            UINT64 a0 = (r0 + align - 1ull) & ~(align - 1ull);
            if (a0 + size <= r1)
            {
                UINT64 pre = a0 - r0;
                UINT64 suf = r1 - (a0 + size);
                if (pre && suf)
                {
                    if (blk->free_count == blk->free_cap)
                    {
                        UINT32 nc = blk->free_cap ? blk->free_cap * 2u : 16u;
                        struct xs_pool_range *nr = HeapReAlloc(GetProcessHeap(), 0, blk->free_ranges, nc * sizeof(*nr));
                        if (!nr) continue;
                        blk->free_ranges = nr;
                        blk->free_cap = nc;
                    }
                    memmove(&blk->free_ranges[ri + 2], &blk->free_ranges[ri + 1],
                            (blk->free_count - ri - 1u) * sizeof(blk->free_ranges[0]));
                    blk->free_ranges[ri].off = r0;
                    blk->free_ranges[ri].size = pre;
                    blk->free_ranges[ri + 1].off = a0 + size;
                    blk->free_ranges[ri + 1].size = suf;
                    blk->free_count++;
                }
                else if (pre)
                {
                    blk->free_ranges[ri].size = pre;
                }
                else if (suf)
                {
                    blk->free_ranges[ri].off = a0 + size;
                    blk->free_ranges[ri].size = suf;
                }
                else
                {
                    memmove(&blk->free_ranges[ri], &blk->free_ranges[ri + 1],
                            (blk->free_count - ri - 1u) * sizeof(blk->free_ranges[0]));
                    blk->free_count--;
                }
                blk->used += size;
                pool->live_bytes += size;
                pool->total_allocs++;
                blk_idx = bi;
                aligned_off = a0;
                heap = blk->heap;
                ID3D12Heap_AddRef(heap);
                found = true;
                break;
            }
        }
    }
    LeaveCriticalSection(&dev->pool_lock);

    if (!found)
    {
        D3D12_HEAP_DESC hd;
        ID3D12Heap *new_heap = NULL;
        memset(&hd, 0, sizeof(hd));
        hd.SizeInBytes = XS_POOL_BLOCK_SIZE;
        hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Properties.CreationNodeMask = 1;
        hd.Properties.VisibleNodeMask = 1;
        hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.Flags = pool->heap_flags;

        hr = xs_dbg_ch(__LINE__, dev, &hd, &IID_ID3D12Heap, (void **)&new_heap);
        if (FAILED(hr) || !new_heap)
            return hr;

        EnterCriticalSection(&dev->pool_lock);
        blk_idx = pool->block_count;
        for (bi = 0; bi < pool->block_count; ++bi)
            if (!pool->blocks[bi].heap) { blk_idx = bi; break; }
        if (blk_idx == pool->block_count)
        {
            if (pool->block_count == pool->block_cap)
            {
                UINT32 nc = pool->block_cap ? pool->block_cap * 2u : 16u;
                struct xs_pool_block *nb = pool->blocks
                        ? HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, pool->blocks, nc * sizeof(*nb))
                        : HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, nc * sizeof(*nb));
                if (!nb)
                {
                    LeaveCriticalSection(&dev->pool_lock);
                    ID3D12Heap_Release(new_heap);
                    return E_OUTOFMEMORY;
                }
                pool->blocks = nb;
                pool->block_cap = nc;
            }
            pool->block_count++;
        }
        {
            struct xs_pool_block *blk = &pool->blocks[blk_idx];
            UINT32 live_blocks = 0;
            blk->heap = new_heap;
            InterlockedAdd64(&dev->vram_placed_bytes, (LONG64)XS_POOL_BLOCK_SIZE); /* budget counts pool capacity */
            blk->size = XS_POOL_BLOCK_SIZE;
            blk->used = size;
            blk->free_ranges = HeapAlloc(GetProcessHeap(), 0, 16u * sizeof(*blk->free_ranges));
            if (blk->free_ranges)
            {
                blk->free_cap = 16u;
                if (size < XS_POOL_BLOCK_SIZE)
                {
                    blk->free_ranges[0].off = size;
                    blk->free_ranges[0].size = XS_POOL_BLOCK_SIZE - size;
                    blk->free_count = 1u;
                }
                else
                    blk->free_count = 0;
            }
            pool->live_bytes += size;
            pool->total_allocs++;
            aligned_off = 0;
            heap = new_heap;
            ID3D12Heap_AddRef(heap);
            for (bi = 0; bi < pool->block_count; ++bi)
                if (pool->blocks[bi].heap) live_blocks++;
            if (live_blocks <= 8u || (live_blocks % 8u) == 0u)
                WARN("MEM_POOL[%u] blocks=%u (%I64u MiB cap, %I64u MiB live) allocs=%I64u\n",
                        (UINT)pool_idx, live_blocks, (UINT64)live_blocks * 64ull,
                        pool->live_bytes >> 20, pool->total_allocs);
            if ((live_blocks % 32u) == 0u) stats_due = true;
        }
        LeaveCriticalSection(&dev->pool_lock);
        if (stats_due) xs_va_overlap_stats(dev);
    }

    hr = ID3D12Device2_CreatePlacedResource(dev->host_dev, heap, aligned_off, &placed_desc,
            init_state, cv_ptr, &IID_ID3D12Resource, (void **)&r->host_res);
    ID3D12Heap_Release(heap);
    if (FAILED(hr) || !r->host_res)
    {
        xs_pool_free_slice(dev, pool_idx, blk_idx, aligned_off, size);
        return FAILED(hr) ? hr : E_FAIL;
    }

    r->host_is_pooled = true;
    r->host_pool_idx = pool_idx;
    r->host_pool_block = blk_idx;
    r->host_pool_off = aligned_off;
    r->host_pool_size = size;
    return S_OK;
}

static void xs_device_defer_release_host_res_ex(struct xs_device *dev, ID3D12Resource *res, bool unmap,
        bool is_pooled, UINT8 pool_idx, UINT32 pool_block, UINT64 pool_off, UINT64 pool_size)
{
    struct xs_retired_host_res *arr;
    UINT32 nc;

    if (!res) return;
    if (!dev)
    {
        if (unmap) ID3D12Resource_Unmap(res, 0, NULL);
        ID3D12Resource_Release(res);
        return;
    }

    EnterCriticalSection(&dev->lock);
    if (dev->retired_count == dev->retired_cap)
    {
        nc = dev->retired_cap ? dev->retired_cap * 2u : 128u;
        arr = dev->retired_res
                ? HeapReAlloc(GetProcessHeap(), 0, dev->retired_res, nc * sizeof(*arr))
                : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*arr));
        if (!arr)
        {
            LeaveCriticalSection(&dev->lock);
            if (unmap) ID3D12Resource_Unmap(res, 0, NULL);
            ID3D12Resource_Release(res);
            if (is_pooled) xs_pool_free_slice(dev, pool_idx, pool_block, pool_off, pool_size);
            return;
        }
        dev->retired_res = arr;
        dev->retired_cap = nc;
    }
    dev->retired_res[dev->retired_count].res = res;
    dev->retired_res[dev->retired_count].unmap = unmap;
    dev->retired_res[dev->retired_count].is_pooled = is_pooled;
    dev->retired_res[dev->retired_count].pool_idx = pool_idx;
    dev->retired_res[dev->retired_count].pool_block = pool_block;
    dev->retired_res[dev->retired_count].pool_off = pool_off;
    dev->retired_res[dev->retired_count].pool_size = pool_size;
    dev->retired_res[dev->retired_count].retire_ms = GetTickCount64();
    dev->retired_res[dev->retired_count].retire_frame = dev->dbg_present_count;
    dev->retired_res[dev->retired_count].retire_epoch = (UINT64)dev->submit_epoch;
    dev->retired_count++;
    LeaveCriticalSection(&dev->lock);
}

static void xs_device_defer_release_host_res(struct xs_device *dev, ID3D12Resource *res, bool unmap)
{
    xs_device_defer_release_host_res_ex(dev, res, unmap, false, 0, 0, 0, 0);
}

void xs_device_retire_host_res(struct xs_device *dev, ID3D12Resource *res)
{
    xs_device_defer_release_host_res(dev, res, false);
}

void xs_device_drain_retired_resources(struct xs_device *dev, bool force_all)
{
    struct xs_retired_host_res stack_due[64];
    struct xs_retired_host_res *due = stack_due;
    UINT32 due_cap = ARRAY_SIZE(stack_due), due_cnt = 0;
    UINT32 i, keep = 0;
    ULONGLONG now_ms;

    UINT64 safe_epoch, now_frame;
    static UINT64 grace_frames = ~0ull;
    if (!dev) return;
    now_ms = force_all ? 0 : GetTickCount64();
    /* Free host memory only after the GPU has completed everything submitted before the title released the
     * resource AND a grace period: Scarlett keeps freed memory mapped, so stale descriptors left in heaps merely
     * read old data there, whereas a destroyed VkBuffer/VkImage faults the GPU (MMU / Xid 31). */
    if (grace_frames == ~0ull) { const char *e = getenv("XS_RELEASE_FRAMES"); grace_frames = (e && *e) ? strtoull(e, NULL, 0) : 240; }
    safe_epoch = xs_device_gpu_safe_epoch(dev);
    now_frame = dev->dbg_present_count;

    EnterCriticalSection(&dev->lock);
    for (i = 0; i < dev->retired_count; ++i)
    {
        struct xs_retired_host_res entry = dev->retired_res[i];
        if (force_all || (now_ms >= entry.retire_ms && (now_ms - entry.retire_ms) >= 3000ull
                && entry.retire_epoch <= safe_epoch && now_frame >= entry.retire_frame + grace_frames))
        {
            if (due_cnt == due_cap)
            {
                UINT32 nc = due_cap * 2u;
                struct xs_retired_host_res *narr = (due == stack_due)
                        ? HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*narr))
                        : HeapReAlloc(GetProcessHeap(), 0, due, nc * sizeof(*narr));
                if (narr)
                {
                    if (due == stack_due)
                        memcpy(narr, stack_due, due_cnt * sizeof(*narr));
                    due = narr;
                    due_cap = nc;
                }
            }
            if (due_cnt < due_cap)
                due[due_cnt++] = entry;
            else
                dev->retired_res[keep++] = entry;
        }
        else
        {
            dev->retired_res[keep++] = entry;
        }
    }
    dev->retired_count = keep;
    if (force_all && !keep && dev->retired_res)
    {
        HeapFree(GetProcessHeap(), 0, dev->retired_res);
        dev->retired_res = NULL;
        dev->retired_cap = 0;
    }
    LeaveCriticalSection(&dev->lock);

    for (i = 0; i < due_cnt; ++i)
    {
        if (due[i].unmap)
            ID3D12Resource_Unmap(due[i].res, 0, NULL);
        ID3D12Resource_Release(due[i].res);
        if (due[i].is_pooled)
            xs_pool_free_slice(dev, due[i].pool_idx, due[i].pool_block, due[i].pool_off, due[i].pool_size);
    }
    if (due != stack_due)
        HeapFree(GetProcessHeap(), 0, due);
}


/* VRAM budget for title resources (XS_VRAM_BUDGET_MB, default 11000): Scarlett titles size their streaming pools for
 * 13.5 GB of unified memory and the host also needs render targets, rings and other processes' VRAM. On NVIDIA/Linux
 * exhausting VRAM leaves allocations failing or unbacked (GPU faults / hangs), so beyond the budget title resources
 * are placed in system memory (memory type without host access, usable for optimal images; slower but valid). */
static UINT64 xs_vram_budget(void)
{
    static UINT64 budget;
    if (!budget)
    {
        const char *e = getenv("XS_VRAM_BUDGET_MB");
        budget = ((e && atoi(e) > 0) ? (UINT64)atoi(e) : 11000ull) << 20;
    }
    return budget;
}

static HRESULT xs_alloc_title_resource(struct xs_device *dev, struct xs_resource *r, const D3D12_HEAP_PROPERTIES *hp,
        D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC *clean, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE *cv, bool try_pool)
{
    D3D12_RESOURCE_ALLOCATION_INFO ai = ID3D12Device2_GetResourceAllocationInfo(dev->host_dev, 0, 1, clean);
    HRESULT hr = E_NOINTERFACE;
    bool device_local = hp->Type == D3D12_HEAP_TYPE_DEFAULT;

    if (device_local && (UINT64)dev->vram_placed_bytes + ai.SizeInBytes > xs_vram_budget())
    {
        static LONG n_log;
        D3D12_HEAP_PROPERTIES sys = { D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE, D3D12_MEMORY_POOL_L0, 1, 1 };
        hr = xs_dbg_ccr(__LINE__, dev, &sys, flags, clean, state, cv, &IID_ID3D12Resource, (void **)&r->host_res);
        if (SUCCEEDED(hr) && r->host_res)
        {
            r->host_in_sysmem = true;
            if (InterlockedIncrement(&n_log) <= 5 || !(n_log & 1023))
                WARN("VRAM budget (%I64u MiB) reached: resource #%ld (%I64u KiB, dim %u) in system memory\n",
                        xs_vram_budget() >> 20, (long)n_log, (UINT64)ai.SizeInBytes >> 10, (UINT)clean->Dimension);
            return hr;
        }
        r->host_res = NULL;
    }
    if (try_pool && device_local)
        hr = xs_pool_alloc_placed(dev, r, clean, state, cv);
    if (FAILED(hr) || !r->host_res)
        hr = xs_dbg_ccr(__LINE__, dev, hp, flags, clean, state, cv, &IID_ID3D12Resource, (void **)&r->host_res);
    if (SUCCEEDED(hr) && r->host_res && device_local && !r->host_is_pooled)
    {
        r->vram_bytes = ai.SizeInBytes;
        InterlockedAdd64(&dev->vram_placed_bytes, (LONG64)ai.SizeInBytes);
    }
    return hr;
}

static void xs_resource_free_body(struct xs_resource *r, bool release_dev)
{
    if (r->vram_bytes && r->dev) { InterlockedAdd64(&r->dev->vram_placed_bytes, -(LONG64)r->vram_bytes); r->vram_bytes = 0; }
    xs_va_unregister(r->dev, r);
    if (r->xg_comp)
    {
        void *const *vt = *(void *const *const *)r->xg_comp;
        ((ULONG (__cdecl *)(void *))vt[1])(r->xg_comp);
        r->xg_comp = NULL;
    }
    if (r->xg_sub_off) HeapFree(GetProcessHeap(), 0, r->xg_sub_off);
    if (r->xg_sub_len) HeapFree(GetProcessHeap(), 0, r->xg_sub_len);
    if (r->upload_res)
    {
        if (release_dev && r->dev)
            xs_device_defer_release_host_res(r->dev, r->upload_res, r->mapped_upload_ptr != NULL);
        else
        {
            if (r->mapped_upload_ptr)
                ID3D12Resource_Unmap(r->upload_res, 0, NULL);
            ID3D12Resource_Release(r->upload_res);
        }
    }
    if (r->host_res && r->host_res != r->upload_res)
    {
        if (release_dev && r->dev)
            xs_device_defer_release_host_res_ex(r->dev, r->host_res, false,
                    r->host_is_pooled, r->host_pool_idx, r->host_pool_block,
                    r->host_pool_off, r->host_pool_size);
        else
        {
            ID3D12Resource_Release(r->host_res);
            if (r->host_is_pooled && r->dev)
                xs_pool_free_slice(r->dev, r->host_pool_idx, r->host_pool_block,
                        r->host_pool_off, r->host_pool_size);
        }
    }
    if (r->uav_depth_twin || r->uav_stencil_twin)
    {
        if (r->dev)
        {
            UINT32 ti;
            EnterCriticalSection(&r->dev->desc_lock);
            for (ti = 0; ti < r->dev->depth_twin_count; ++ti)
            {
                if (r->dev->depth_twins[ti] == r)
                {
                    r->dev->depth_twins[ti] = r->dev->depth_twins[--r->dev->depth_twin_count];
                    break;
                }
            }
            LeaveCriticalSection(&r->dev->desc_lock);
        }
    }
    if (r->uav_depth_twin_srv_heap)
    {
        ID3D12DescriptorHeap_Release(r->uav_depth_twin_srv_heap);
        r->uav_depth_twin_srv_heap = NULL;
    }
    if (r->uav_depth_dsv_heap)
    {
        ID3D12DescriptorHeap_Release(r->uav_depth_dsv_heap);
        r->uav_depth_dsv_heap = NULL;
    }
    if (r->uav_depth_twin)
    {
        if (release_dev && r->dev)
            xs_device_defer_release_host_res(r->dev, r->uav_depth_twin, false);
        else
            ID3D12Resource_Release(r->uav_depth_twin);
        r->uav_depth_twin = NULL;
    }
    if (r->uav_stencil_twin)
    {
        if (release_dev && r->dev)
            xs_device_defer_release_host_res(r->dev, r->uav_stencil_twin, false);
        else
            ID3D12Resource_Release(r->uav_stencil_twin);
        r->uav_stencil_twin = NULL;
    }
    if (r->xmem_committed_ptr)
    {
        HMODULE xmem = GetModuleHandleW(L"xmem.dll");
        if (xmem)
        {
            void (WINAPI *pXMemFree)(void *, ULONGLONG) = (void *)GetProcAddress(xmem, "XMemFree");
            if (pXMemFree) pXMemFree(r->xmem_committed_ptr, 0x00808000ull);
        }
    }
    if (r->uav_buf_shadow)
    {
        VirtualFree(r->uav_buf_shadow, 0, MEM_RELEASE);
        r->uav_buf_shadow = NULL;
        if (r->dev) InterlockedDecrement(&r->dev->placed_uav_buf_count);
    }
    if (r->owns_cpu_mem && r->cpu_ptr)
        VirtualFree(r->cpu_ptr, 0, MEM_RELEASE);
    xs_priv_destroy(&r->priv);
    if (release_dev)
        xs_device_release(r->dev);
    HeapFree(GetProcessHeap(), 0, r);
}

static ULONG WINAPI xs_res_Release(struct xs_resource *r)
{
    ULONG ref = (ULONG)InterlockedDecrement(&r->hdr.m_RefCount);
    if (!ref)
        xs_resource_free_body(r, !r->is_raw_placed);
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
    if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        TRACE("Map TEXTURE %p sub=%u (%llux%u fmt=%u placed=%u)\n",
                r, subres, (unsigned long long)r->desc.Width, r->desc.Height, (UINT)r->desc.Format, r->is_placed_x ? 1u : 0u);
    if (r->is_placed_x && r->cpu_ptr)
    {
        r->cpu_dirty = true;
        r->last_change_ms = GetTickCount64();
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
        r->last_change_ms = GetTickCount64();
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
    hr = xs_alloc_title_resource(dev, r, &hp, heap_flags & ~(D3D12_HEAP_FLAG_ALLOW_DISPLAY | 0xffff0000u),
            &clean, init_state, cv_ptr, !(heap_flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY));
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
        if (hp.Type == D3D12_HEAP_TYPE_DEFAULT && clean.Width > 0)
            xs_enqueue_zero_buf(dev, r->host_res, clean.Width);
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

    if (clean.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        TRACE("CreateCommittedResource tex %p heap=%u/%u (%llux%ux%u mips=%u fmt=%u layout=%#x flags=%#x)\n",
                r, (UINT)heap_props->Type, (UINT)heap_props->CPUPageProperty,
                (unsigned long long)desc->Width, desc->Height, desc->DepthOrArraySize,
                desc->MipLevels, (UINT)desc->Format, (UINT)desc->Layout, (UINT)desc->Flags);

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
    r->last_change_ms = GetTickCount64();
    r->heap_props = hp;
    xs_sanitize_resource_desc(desc, &clean, &r->xg_layout, &r->is_tiled);
    r->size_bytes = estimate_resource_bytes(dev, desc);

    /* For buffers placed on CPU/XMem unified memory without UAV flag, back directly on UPLOAD heap
     * so CPU writes sync cleanly; if UAV is needed, back on DEFAULT + shadow upload staging. */
    if (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !(clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
    {
        D3D12_HEAP_PROPERTIES up = { D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1 };
        hr = xs_dbg_ccr(__LINE__, dev, &up, D3D12_HEAP_FLAG_NONE,
                &clean, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&r->host_res);
        if (SUCCEEDED(hr) && r->host_res)
        {
            r->host_va = ID3D12Resource_GetGPUVirtualAddress(r->host_res);
            r->current_state = D3D12_RESOURCE_STATE_GENERIC_READ;
            if (SUCCEEDED(ID3D12Resource_Map(r->host_res, 0, NULL, &r->mapped_upload_ptr)) && r->cpu_ptr)
            {
                if (is_memory_readable(r->cpu_ptr, clean.Width))
                {
                    memcpy(r->mapped_upload_ptr, r->cpu_ptr, (SIZE_T)clean.Width);
                    r->last_upload_checksum = quick_mem_checksum(r->cpu_ptr, clean.Width);
                }
                else
                {
                    r->cpu_dirty = true;
                }
            }
            r->upload_res = r->host_res;
            ID3D12Resource_AddRef(r->upload_res);
        }
    }
    else
    {
        cv_ptr = sanitize_clear_value(&clean, clear_val, &cv_tmp);
        hr = xs_alloc_title_resource(dev, r, &hp, D3D12_HEAP_FLAG_NONE, &clean, init_state, cv_ptr, true);
        if (FAILED(hr))
        {
            WARN("CreatePlacedResourceX host backing failed (dim=%u, fmt=%u, w=%llu, h=%u, va=%#llx) hr=%#x\n",
                    clean.Dimension, clean.Format, (unsigned long long)clean.Width, clean.Height,
                    (unsigned long long)va, (unsigned)hr);
        }
        else
        {
            if (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
            {
                r->host_va = ID3D12Resource_GetGPUVirtualAddress(r->host_res);
                if (clean.Width > 0)
                    xs_enqueue_zero_buf(dev, r->host_res, clean.Width);
                if (r->cpu_ptr && clean.Width > 0)
                {
                    r->uav_buf_shadow = (BYTE *)VirtualAlloc(NULL, (SIZE_T)clean.Width,
                            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                    if (r->uav_buf_shadow)
                    {
                        xs_try_enable_uav_write_watch(r);
                        InterlockedIncrement(&dev->placed_uav_buf_count);
                        r->cpu_dirty = true;
                    }
                }
            }
            else if (r->cpu_ptr && !(clean.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
            {
                /* Multi-mip sparse uploads use dev->tex_upload_buf lazily in xs_device_flush_dirty_placed_resources */
                r->cpu_dirty = true;
            }
        }
    }

    if (clean.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        TRACE("CreatePlacedResourceX tex %p va=%#llx (%llux%ux%u mips=%u fmt=%u layout=%#x flags=%#x tiled=%u)\n",
                r, (unsigned long long)va,
                (unsigned long long)desc->Width, desc->Height, desc->DepthOrArraySize,
                desc->MipLevels, (UINT)desc->Format, (UINT)desc->Layout, (UINT)desc->Flags, r->is_tiled ? 1u : 0u);

    xs_va_register(dev, r);
    if (out) *out = r;
    else xs_res_Release(r);
    return S_OK;
}

static DXGI_FORMAT xs_format_to_typeless(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:    return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:       return DXGI_FORMAT_R32G32B32_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:    return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:          return DXGI_FORMAT_R32G32_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:     return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:  return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:  return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:          return DXGI_FORMAT_R16G16_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:   return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:            return DXGI_FORMAT_R8G8_TYPELESS;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:             return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:              return DXGI_FORMAT_R8_TYPELESS;
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:       return DXGI_FORMAT_BC1_TYPELESS;
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:       return DXGI_FORMAT_BC2_TYPELESS;
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:       return DXGI_FORMAT_BC3_TYPELESS;
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:            return DXGI_FORMAT_BC4_TYPELESS;
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:            return DXGI_FORMAT_BC5_TYPELESS;
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:            return DXGI_FORMAT_BC6H_TYPELESS;
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:       return DXGI_FORMAT_BC7_TYPELESS;
    default:                               return fmt;
    }
}

static bool xs_formats_compatible(DXGI_FORMAT res_fmt, DXGI_FORMAT view_fmt)
{
    DXGI_FORMAT rf = xs_sanitize_format(res_fmt);
    DXGI_FORMAT vf = xs_sanitize_format(view_fmt);
    if (vf == DXGI_FORMAT_UNKNOWN || rf == vf) return true;
    return xs_format_to_typeless(rf) == xs_format_to_typeless(vf);
}

/* Lazily resolve or create a host Vulkan texture backing for CreatePlacedRawShaderResourceViewX / UAVX.
 * First reuses any title-created placed texture at exact VA (so GPU-written RTs/copies are sampled directly!),
 * then reuses a cached raw-placed texture for (va, normalized rdesc), otherwise creates & caches one. */
struct xs_resource *xs_resource_get_or_create_raw(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va,
        const D3D12_RESOURCE_DESC *rdesc, DXGI_FORMAT view_fmt, UINT32 req_base_mip)
{
    D3D12_RESOURCE_DESC norm, clean;
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    struct xs_resource *r = NULL;
    UINT32 i;
    HRESULT hr;

    if (!dev || !va || !rdesc || rdesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        return NULL;

    /* Normalize rdesc (zero uninitialized stack padding words, canonicalize defaults) */
    memset(&norm, 0, sizeof(norm));
    norm.Dimension        = rdesc->Dimension;
    norm.Alignment        = 0;
    norm.Width            = rdesc->Width;
    norm.Height           = rdesc->Height ? rdesc->Height : 1u;
    norm.DepthOrArraySize = rdesc->DepthOrArraySize ? rdesc->DepthOrArraySize : 1u;
    norm.MipLevels        = rdesc->MipLevels;
    norm.Format           = rdesc->Format;
    norm.SampleDesc.Count = rdesc->SampleDesc.Count ? rdesc->SampleDesc.Count : 1u;
    norm.SampleDesc.Quality = rdesc->SampleDesc.Quality;
    norm.Layout           = rdesc->Layout;
    norm.Flags            = rdesc->Flags;

    EnterCriticalSection(&dev->lock);

    /* 1. Reuse any existing placed/committed texture at exact VA with matching geometry & compatible format
     *    (critical when the GPU rendered to or copied into a placed texture and a raw SRV aliases it!) */
    for (i = dev->va_count; i > 0; --i)
    {
        struct xs_resource *cand = dev->va_nodes[i - 1].res;
        if (!cand || cand->xbox_va != va || cand->desc.Dimension != norm.Dimension || !cand->host_res)
            continue;
        if (cand->host_base_mip > req_base_mip)
            continue;
        if (cand->desc.Width == norm.Width
                && (cand->desc.Height ? cand->desc.Height : 1u) == norm.Height
                && (cand->desc.DepthOrArraySize ? cand->desc.DepthOrArraySize : 1u) == norm.DepthOrArraySize
                && cand->desc.SampleDesc.Count == norm.SampleDesc.Count
                && (norm.MipLevels == 0 || cand->desc.MipLevels == 0 || cand->desc.MipLevels == norm.MipLevels)
                && xs_formats_compatible(cand->desc.Format, view_fmt))
        {
            /* If UAV is requested, ensure candidate supports UAV */
            if ((norm.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                    && !(cand->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                continue;
            /* If non-raw title resource has exact concrete format mismatch with view_fmt,
             * only reuse if typeless or ALLOW_UNORDERED_ACCESS (vkd3d sets MUTABLE_FORMAT_BIT). */
            if (!cand->is_raw_placed && view_fmt != DXGI_FORMAT_UNKNOWN
                    && xs_sanitize_format(cand->desc.Format) != xs_sanitize_format(view_fmt)
                    && !(cand->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                    && xs_sanitize_format(cand->desc.Format) != xs_format_to_typeless(xs_sanitize_format(cand->desc.Format)))
                continue;
            LeaveCriticalSection(&dev->lock);
            return cand;
        }
    }

    /* 2. Check O(1) exact-VA hash table of previously created raw placed textures */
    if (dev->raw_va_buckets)
    {
        struct xs_resource *cand;
        for (cand = dev->raw_va_buckets[xs_raw_va_hash(va)]; cand; cand = cand->raw_hash_next)
        {
            if (cand->xbox_va != va) continue;
            if (cand->host_base_mip > req_base_mip) continue;
            if (cand->desc.Dimension == norm.Dimension
                    && cand->desc.Width == norm.Width
                    && cand->desc.Height == norm.Height
                    && cand->desc.DepthOrArraySize == norm.DepthOrArraySize
                    && cand->desc.MipLevels == norm.MipLevels
                    && cand->desc.Format == norm.Format
                    && cand->desc.SampleDesc.Count == norm.SampleDesc.Count
                    && cand->desc.Layout == norm.Layout
                    && ((cand->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                        == (norm.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
            {
                LeaveCriticalSection(&dev->lock);
                return cand;
            }
        }
    }

    LeaveCriticalSection(&dev->lock);

    /* 3. Lazily allocate a new host Vulkan texture backed by Scarlett unified XMem at `va` */
    r = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*r));
    if (!r) return NULL;
    r->hdr.m_pFunction = g_xs_resource_vtbl;
    r->hdr.m_RefCount = 1;
    xs_priv_init(&r->priv);
    r->dev = dev; /* Device-owned raw placed resource: intentionally does NOT addref dev to avoid cycle */
    r->desc = norm;
    memcpy(&r->desc1, &norm, sizeof(norm));
    r->heap_props = hp;
    r->current_state = (norm.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
            : D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    r->is_placed_x = true;
    r->is_raw_placed = true;
    r->xbox_va = va;
    r->cpu_ptr = (void *)(uintptr_t)va;
    r->cpu_dirty = true;
    r->last_change_ms = GetTickCount64();

    xs_sanitize_resource_desc(&norm, &clean, &r->xg_layout, &r->is_tiled);
    /* Raw placed SRV/UAV textures should not advertise RT/DS flags on host */
    clean.Flags &= ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    r->desc.Flags &= ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if (req_base_mip > 0 && clean.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
            && clean.DepthOrArraySize == 1u && clean.SampleDesc.Count == 1u
            && clean.MipLevels > req_base_mip)
    {
        clean.Width  = clean.Width >> req_base_mip;
        clean.Height = clean.Height >> req_base_mip;
        clean.MipLevels = (UINT16)(clean.MipLevels - req_base_mip);
        r->host_base_mip = req_base_mip;
    }
    /* Use typeless host format so SRGB/UNORM/UINT/FLOAT views of the same texture all succeed on Vulkan */
    if (view_fmt != DXGI_FORMAT_UNKNOWN && xs_sanitize_format(view_fmt) != clean.Format)
        clean.Format = xs_format_to_typeless(clean.Format);
    r->host_desc = clean;

    r->size_bytes = estimate_resource_bytes(dev, &r->desc);

    hr = xs_pool_alloc_placed(dev, r, &clean, r->current_state, NULL);
    if (FAILED(hr) || !r->host_res)
        hr = xs_dbg_ccr(__LINE__, dev, &hp, D3D12_HEAP_FLAG_NONE,
                &clean, r->current_state, NULL, &IID_ID3D12Resource, (void **)&r->host_res);
    if ((FAILED(hr) || !r->host_res) && clean.Format != xs_sanitize_format(norm.Format))
    {
        clean.Format = xs_sanitize_format(norm.Format);
        r->host_desc = clean;
        hr = xs_pool_alloc_placed(dev, r, &clean, r->current_state, NULL);
        if (FAILED(hr) || !r->host_res)
            hr = xs_dbg_ccr(__LINE__, dev, &hp, D3D12_HEAP_FLAG_NONE,
                    &clean, r->current_state, NULL, &IID_ID3D12Resource, (void **)&r->host_res);
    }
    if (FAILED(hr) || !r->host_res)
    {
        WARN("Raw placed texture host backing failed (dim=%u fmt=%u view_fmt=%u %llux%ux%u mips=%u layout=%#x va=%#llx) hr=%#x\n",
                clean.Dimension, clean.Format, view_fmt, (unsigned long long)clean.Width, clean.Height,
                clean.DepthOrArraySize, clean.MipLevels, (unsigned)norm.Layout, (unsigned long long)va, (unsigned)hr);
        xs_resource_free_body(r, false);
        return NULL;
    }

    EnterCriticalSection(&dev->lock);
    if (!dev->raw_va_buckets)
        dev->raw_va_buckets = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                XS_RAW_HASH_BUCKETS * sizeof(dev->raw_va_buckets[0]));
    if (dev->raw_placed_count == dev->raw_placed_cap)
    {
        UINT32 nc = dev->raw_placed_cap ? dev->raw_placed_cap * 2u : 128u;
        struct xs_resource **arr = dev->raw_placed_res
                ? HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, dev->raw_placed_res, nc * sizeof(*arr))
                : HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, nc * sizeof(*arr));
        if (arr)
        {
            dev->raw_placed_res = arr;
            dev->raw_placed_cap = nc;
        }
    }
    if (dev->raw_placed_count < dev->raw_placed_cap)
        dev->raw_placed_res[dev->raw_placed_count++] = r;
    if (dev->raw_va_buckets)
    {
        UINT32 h = xs_raw_va_hash(va);
        r->raw_hash_next = dev->raw_va_buckets[h];
        dev->raw_va_buckets[h] = r;
    }
    if (!dev->raw_va_min || va < dev->raw_va_min) dev->raw_va_min = va;
    if (va + r->size_bytes > dev->raw_va_max) dev->raw_va_max = va + r->size_bytes;
    xs_raw_enqueue_dirty_locked(dev, r);
    LeaveCriticalSection(&dev->lock);

    TRACE("Created raw placed texture %p va=%#llx (%ux%ux%u mips=%u fmt=%u layout=%#x size=%#llx)\n",
            r, (unsigned long long)va, (UINT32)norm.Width, norm.Height, norm.DepthOrArraySize,
            norm.MipLevels, norm.Format, (unsigned)norm.Layout, (unsigned long long)r->size_bytes);
    return r;
}

void xs_device_release_raw_placed_resources(struct xs_device *dev)
{
    UINT32 i;
    if (!dev) return;
    if (dev->raw_placed_res)
    {
        for (i = 0; i < dev->raw_placed_count; ++i)
        {
            if (dev->raw_placed_res[i])
                xs_resource_free_body(dev->raw_placed_res[i], false);
        }
        HeapFree(GetProcessHeap(), 0, dev->raw_placed_res);
        dev->raw_placed_res = NULL;
    }
    if (dev->raw_va_buckets)
    {
        HeapFree(GetProcessHeap(), 0, dev->raw_va_buckets);
        dev->raw_va_buckets = NULL;
    }
    if (dev->raw_dirty_list)
    {
        HeapFree(GetProcessHeap(), 0, dev->raw_dirty_list);
        dev->raw_dirty_list = NULL;
    }
    dev->raw_placed_count = 0;
    dev->raw_placed_cap = 0;
    dev->raw_dirty_count = 0;
    dev->raw_dirty_cap = 0;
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

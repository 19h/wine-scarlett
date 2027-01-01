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
#include "shader_private.h"
#include "pool.h"
#include "../xg_xs/xg_xs_private.h"
#include "ntstatus.h"
#include "vkd3d.h"
#include "wine/exception.h"
#include "wine/gameos_memory.h"
#include "wine/vulkan.h"
#ifdef __x86_64__
#include <immintrin.h> /* AES rounds of xs_hash128 */
#endif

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

/* ---- VA index (see struct xs_va_index) ---- */
static inline UINT32 xs_vai_hash(UINT64 page, UINT32 bits)
{
    return (UINT32)((page * 0x9e3779b97f4a7c15ull) >> (64u - bits));
}

static bool xs_vai_ensure(struct xs_va_index *ix)
{
    UINT32 *small_heads, *large_heads;

    if (ix->small_heads) return true;
    small_heads = VirtualAlloc(NULL, sizeof(UINT32) << XS_VAI_SMALL_BITS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    large_heads = VirtualAlloc(NULL, sizeof(UINT32) << XS_VAI_LARGE_BITS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!small_heads || !large_heads)
    {
        if (small_heads) VirtualFree(small_heads, 0, MEM_RELEASE);
        if (large_heads) VirtualFree(large_heads, 0, MEM_RELEASE);
        return false;
    }
    ix->large_heads = large_heads;
    __atomic_store_n(&ix->small_heads, small_heads, __ATOMIC_RELEASE);
    return true;
}

static UINT32 xs_vai_alloc_ent(struct xs_va_index *ix)
{
    UINT32 e;
    if ((e = ix->free_head))
    {
        ix->free_head = ix->ents[e].next;
        return e;
    }
    if (ix->ent_count + 1 >= ix->ent_cap)
    {
        UINT32 nc = ix->ent_cap ? ix->ent_cap * 2 : 65536;
        struct xs_va_index_ent *n = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)nc * sizeof(*n));
        if (!n) return 0;
        /* The old array stays allocated: a lockless reader may still be walking it. The growth doubles, so
         * what is kept is less than the live array. */
        if (ix->ents) memcpy(n, ix->ents, (SIZE_T)ix->ent_count * sizeof(*n));
        /* Readers take capacity first. An old capacity also bounds the
         * new array, whose initialized prefix is published with it. */
        __atomic_store_n(&ix->ents, n, __ATOMIC_RELEASE);
        __atomic_store_n(&ix->ent_cap, nc, __ATOMIC_RELEASE);
        if (!ix->ent_count) ix->ent_count = 1; /* slot 0 is the chain terminator */
    }
    return ix->ent_count++;
}

/* Calls fn(head) for the head slot of every bucket the range [base, base + size) belongs to. */
#define XS_VAI_FOR_BUCKETS(ix, base, size, HEAD) \
    for (UINT64 _lvl = ((size) <= (8ull << 20)) ? 0 : ((size) <= (1ull << 30)) ? 1 : 2, \
            _sh = _lvl ? 24 : 16, _p = (base) >> _sh, _pe = ((base) + (size) - 1) >> _sh, _once = 1; \
            (_lvl == 2 ? _once : _p <= _pe) \
            && ((HEAD) = _lvl == 2 ? &(ix)->huge_head : _lvl ? &(ix)->large_heads[xs_vai_hash(_p, XS_VAI_LARGE_BITS)] \
                    : &(ix)->small_heads[xs_vai_hash(_p, XS_VAI_SMALL_BITS)], 1); \
            ++_p, _once = 0)

static void xs_vai_begin_change(struct xs_va_index *ix, struct xs_va_history *history, UINT64 base, UINT64 size)
{
    UINT64 generation = (UINT64)InterlockedIncrement64(&ix->change) + 1;

    /* A reader that sees any rewritten chain field must also see that
     * the sequence advanced before the write. */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (history)
    {
        struct xs_va_range *range = &history->recent[(generation / 2) % XS_VA_HISTORY_SIZE];
        bool wraps = size - 1 > ~(UINT64)0 - base;
        UINT64 end = wraps ? ~(UINT64)0 : base + (size - 1);
        UINT64 first = base >> XS_VA_REGION_SHIFT, last = end >> XS_VA_REGION_SHIFT;

        /* A wrapped interval has two pieces. Invalidate conservatively
         * for consumers that represent one mutation with one interval. */
        __atomic_store_n(&range->first, wraps ? 0 : base, __ATOMIC_RELAXED);
        __atomic_store_n(&range->last, end, __ATOMIC_RELAXED);
        if (wraps || last - first >= XS_VA_REGION_LIMIT)
            __atomic_store_n(&history->wide_change, generation, __ATOMIC_RELAXED);
        else for (; first <= last; ++first)
            __atomic_store_n(&history->regions[first % XS_VA_REGION_COUNT], generation, __ATOMIC_RELAXED);
    }
}

static bool xs_vai_insert(struct xs_va_index *ix, UINT64 base, UINT64 size, struct xs_resource *res, UINT64 seq,
        struct xs_va_history *history, UINT32 *raw_head)
{
    UINT32 *head, last = 0;
    bool ok = true;
    if (!size || !xs_vai_ensure(ix)) return false;
    xs_vai_begin_change(ix, history, base, size);
    XS_VAI_FOR_BUCKETS(ix, base, size, head)
    {
        UINT32 e = xs_vai_alloc_ent(ix);
        if (!e)
        {
            ok = false;
            break;
        }
        __atomic_store_n(&ix->ents[e].base, base, __ATOMIC_RELAXED);
        __atomic_store_n(&ix->ents[e].size, size, __ATOMIC_RELAXED);
        __atomic_store_n(&ix->ents[e].res, res, __ATOMIC_RELAXED);
        if (raw_head)
        {
            /* The raw index is entirely under dev->lock. Keep its membership
             * in bucket order, including a partial insertion on allocation
             * failure. Only indices survive growth of the entry array. */
            ix->ents[e].raw.prev = 0;
            ix->ents[e].raw.next_page = 0;
            if (*head) ix->ents[*head].raw.prev = e;
            if (last) ix->ents[last].raw.next_page = e;
            else *raw_head = e;
            last = e;
        }
        else
            __atomic_store_n(&ix->ents[e].seq, seq, __ATOMIC_RELAXED);
        __atomic_store_n(&ix->ents[e].next, *head, __ATOMIC_RELAXED);
        __atomic_store_n(head, e, __ATOMIC_RELAXED);
    }
    InterlockedIncrement64(&ix->change);
    return ok;
}

/* dev->lock held. The sweep may remove an old view after new aliases have
 * been inserted. Unlink only this copy's entries, independent of bucket depth. */
static void xs_raw_index_remove(struct xs_device *dev, struct xs_resource *res)
{
    struct xs_va_index *ix = &dev->raw_range_index;
    UINT32 *head, e = res->raw_range_head;
    UINT64 base, size;

    if (!e) return;
    base = ix->ents[e].base;
    size = ix->ents[e].size;
    xs_vai_begin_change(ix, NULL, base, size);
    XS_VAI_FOR_BUCKETS(ix, base, size, head)
    {
        struct xs_va_index_ent *entry = &ix->ents[e];
        UINT32 prev = entry->raw.prev, next = entry->next;

        if (prev) ix->ents[prev].next = next;
        else *head = next;
        if (next) ix->ents[next].raw.prev = prev;
        entry->res = NULL;
        entry->next = ix->free_head;
        ix->free_head = e;
        if (!(e = entry->raw.next_page)) break;
    }
    res->raw_range_head = 0;
    InterlockedIncrement64(&ix->change);
}

static void xs_vai_remove(struct xs_va_index *ix, UINT64 base, UINT64 size, struct xs_resource *res, UINT64 seq,
        struct xs_va_history *history)
{
    UINT32 *head;
    if (!size || !ix->small_heads) return;
    xs_vai_begin_change(ix, history, base, size);
    XS_VAI_FOR_BUCKETS(ix, base, size, head)
    {
        UINT32 *link = head, e;
        while ((e = *link))
        {
            if (ix->ents[e].res == res && ix->ents[e].seq == seq)
            {
                __atomic_store_n(link, ix->ents[e].next, __ATOMIC_RELAXED);
                __atomic_store_n(&ix->ents[e].next, ix->free_head, __ATOMIC_RELAXED);
                __atomic_store_n(&ix->ents[e].res, NULL, __ATOMIC_RELAXED);
                ix->free_head = e;
                break;
            }
            link = &ix->ents[e].next;
        }
    }
    InterlockedIncrement64(&ix->change);
}

/* A reader may see a journal slot that is being reused. A stable end
 * sequence certifies that none of the entries changed while being read. */
bool xs_va_compare_history(const struct xs_device *dev, const struct xs_va_range *range,
        UINT64 previous, UINT64 current)
{
    const struct xs_va_history *history = &dev->va_history;

    if (!previous || (previous & 1) || previous > current) return false;
    if (current - previous <= 2 * XS_VA_HISTORY_SIZE)
    {
        UINT64 mutation;

        for (mutation = previous / 2 + 1; mutation <= current / 2; ++mutation)
        {
            const struct xs_va_range *changed = &history->recent[mutation % XS_VA_HISTORY_SIZE];

            if (__atomic_load_n(&changed->first, __ATOMIC_RELAXED) <= range->last
                    && __atomic_load_n(&changed->last, __ATOMIC_RELAXED) >= range->first)
                return false;
        }
    }
    else
    {
        UINT64 first = range->first >> XS_VA_REGION_SHIFT, last = range->last >> XS_VA_REGION_SHIFT;

        /* Hashed region stamps outlive the exact change records. Collisions
         * conservatively expire the old proof. The wide stamp bounds both walks. */
        if (last - first >= XS_VA_REGION_LIMIT
                || __atomic_load_n(&history->wide_change, __ATOMIC_RELAXED) > previous)
            return false;
        for (; first <= last; ++first)
            if (__atomic_load_n(&history->regions[first % XS_VA_REGION_COUNT], __ATOMIC_RELAXED) > previous)
                return false;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return current == ReadAcquire64(&dev->va_index.change);
}

/* Newest registered range containing va, without the lock: a seqlock read. A walk that raced a writer may follow
 * stale links, so every index is bounded and the walk length is capped; such a walk is retried, and after a few
 * the lock is taken. ents is never freed while the index lives (see xs_vai_alloc_ent). */
/* All addresses in a 64 KiB cell search the same three chains. The nearest
 * range boundaries delimit the part of the cell with the same winners,
 * including holes. The per-region history can extend that proof across
 * index changes outside the region containing the cell. */
C_ASSERT(XS_VA_REGION_SHIFT >= 16);
struct xs_vai_cache_ent
{
    UINT64 device_id;
    LONG64 change;
    UINT64 first, last, base;
    struct xs_resource *res;
};
static __thread struct xs_vai_cache_ent xs_vai_cache[64];

static bool xs_vai_find_lockless(const struct xs_device *dev, UINT64 va, UINT64 *offset_out, struct xs_resource **out)
{
    const struct xs_va_index *ix = &dev->va_index;
    UINT64 cell = va >> 16;
    struct xs_vai_cache_ent *ce = &xs_vai_cache[xs_vai_hash(cell, 6)];
    UINT32 attempt;

    if (ce->device_id == dev->stage_device_id && va >= ce->first && va <= ce->last)
    {
        UINT64 current = ReadAcquire64(&ix->change);
        bool valid = current == (UINT64)ce->change;

        if (!valid && xs_va_region_unchanged(dev, va, ce->change, current))
        {
            ce->change = current;
            valid = true;
        }
        if (valid)
        {
            if (ce->res && offset_out) *offset_out = va - ce->base;
            *out = ce->res;
            return true;
        }
    }

    for (attempt = 0; attempt < 4; ++attempt)
    {
        const struct xs_va_index_ent *ents;
        const UINT32 *small_heads;
        UINT32 heads[3], k, e, cap, steps = 0;
        UINT64 first = cell << 16, last = first | 0xffff, best_base = 0, best_seq = 0;
        struct xs_resource *res = NULL;
        LONG64 before = ReadAcquire64(&ix->change);
        bool torn = false;

        if (before & 1) { YieldProcessor(); continue; }
        if (!(small_heads = __atomic_load_n(&ix->small_heads, __ATOMIC_ACQUIRE))) return false;
        heads[0] = ReadNoFence((const LONG *)&small_heads[xs_vai_hash(cell, XS_VAI_SMALL_BITS)]);
        heads[1] = ReadNoFence((const LONG *)&ix->large_heads[xs_vai_hash(va >> 24, XS_VAI_LARGE_BITS)]);
        heads[2] = ReadNoFence((const LONG *)&ix->huge_head);
        /* An empty lookup does not need the backing array. The capacity
         * and pointer each acquire their publication on the nonempty path. */
        cap = (heads[0] || heads[1] || heads[2]) ? __atomic_load_n(&ix->ent_cap, __ATOMIC_ACQUIRE) : 0;
        ents = cap ? __atomic_load_n(&ix->ents, __ATOMIC_ACQUIRE) : NULL;
        for (k = 0; k < 3 && !torn; ++k)
            for (e = heads[k]; e; e = __atomic_load_n(&ents[e].next, __ATOMIC_RELAXED))
            {
                const struct xs_va_index_ent *n;
                UINT64 base, size, end;
                if (e >= cap || ++steps > 65536) { torn = true; break; }
                n = &ents[e];
                base = __atomic_load_n(&n->base, __ATOMIC_RELAXED);
                size = __atomic_load_n(&n->size, __ATOMIC_RELAXED);
                end = base + size - 1;
                if (va - base < size)
                {
                    UINT64 seq = __atomic_load_n(&n->seq, __ATOMIC_RELAXED);

                    if (base <= va) first = max(first, base);
                    if (end >= va) last = min(last, end);
                    if (!res || seq > best_seq)
                    {
                        res = __atomic_load_n(&n->res, __ATOMIC_RELAXED);
                        best_seq = seq;
                        best_base = base;
                    }
                }
                else
                {
                    if (end < va) first = max(first, end + 1);
                    if (base > va) last = min(last, base - 1);
                }
            }
        /* All chain loads must precede the final sequence load. */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (torn || ReadNoFence64(&ix->change) != before) continue;
        if (res && offset_out) *offset_out = va - best_base;
        *out = res;
        ce->device_id = dev->stage_device_id;
        ce->change = before;
        ce->first = first;
        ce->last = last;
        ce->base = best_base;
        ce->res = res;
        return true;
    }
    return false;
}

/* Caller holds dev->lock. A newer alias may lie entirely inside the
 * destination. Walk the intervals certified by each lookup, including
 * boundaries within a bucket. Never dereference a saved weak pointer. */
bool xs_va_owns_range_locked(struct xs_device *dev, const struct xs_va_range *range,
        const struct xs_resource *owner, ID3D12Resource *image)
{
    UINT64 va = range->first;

    if (dev->va_range_incomplete || va > range->last) return false;
    for (;;)
    {
        const struct xs_vai_cache_ent *ce = &xs_vai_cache[xs_vai_hash(va >> 16, 6)];
        struct xs_resource *res;

        if (!xs_vai_find_lockless(dev, va, NULL, &res) || !res || res != owner
                || !ReadAcquire(&res->hdr.m_RefCount) || res->host_res != image)
            return false;
        if (ce->last >= range->last) return true;
        va = ce->last + 1;
    }
}

/* Newest registered range containing va (shared lock only). */
static struct xs_resource *xs_vai_find(struct xs_device *dev, UINT64 va, UINT64 *offset_out)
{
    struct xs_va_index *ix = &dev->va_index;
    const struct xs_va_index_ent *best = NULL;
    struct xs_resource *res = NULL;
    UINT32 heads[3], k, e;

    if (xs_vai_find_lockless(dev, va, offset_out, &res)) return res;
    AcquireSRWLockShared(&ix->lock);
    if (ix->small_heads)
    {
        heads[0] = ix->small_heads[xs_vai_hash(va >> 16, XS_VAI_SMALL_BITS)];
        heads[1] = ix->large_heads[xs_vai_hash(va >> 24, XS_VAI_LARGE_BITS)];
        heads[2] = ix->huge_head;
        for (k = 0; k < 3; ++k)
            for (e = heads[k]; e; e = ix->ents[e].next)
            {
                const struct xs_va_index_ent *n = &ix->ents[e];
                if (va - n->base < n->size && (!best || n->seq > best->seq)) best = n;
            }
        if (best)
        {
            res = best->res;
            if (offset_out) *offset_out = va - best->base;
        }
    }
    ReleaseSRWLockShared(&ix->lock);
    return res;
}

/* All registered resources whose range starts exactly at va, newest first (shared lock only). */
UINT32 xs_va_lookup_exact(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va, struct xs_resource **out, UINT32 cap)
{
    struct xs_va_index *ix = &dev->va_index;
    UINT64 seqs[64];
    UINT32 heads[3], k, e, n = 0, i;

    if (cap > ARRAY_SIZE(seqs)) cap = ARRAY_SIZE(seqs);
    AcquireSRWLockShared(&ix->lock);
    if (ix->small_heads)
    {
        heads[0] = ix->small_heads[xs_vai_hash(va >> 16, XS_VAI_SMALL_BITS)];
        heads[1] = ix->large_heads[xs_vai_hash(va >> 24, XS_VAI_LARGE_BITS)];
        heads[2] = ix->huge_head;
        for (k = 0; k < 3; ++k)
            for (e = heads[k]; e; e = ix->ents[e].next)
            {
                const struct xs_va_index_ent *c = &ix->ents[e];
                if (c->base != va) continue;
                /* insertion sort by seq, descending; the oldest drop out when full */
                for (i = n; i > 0 && seqs[i - 1] < c->seq; --i)
                    if (i < cap) { seqs[i] = seqs[i - 1]; out[i] = out[i - 1]; }
                if (i < cap) { seqs[i] = c->seq; out[i] = c->res; }
                if (n < cap) n++;
            }
    }
    ReleaseSRWLockShared(&ix->lock);
    return n;
}

/* Membership stays fixed from VA registration until removal. Watch arming
 * and CPU readability can change while a buffer remains in this set. */
static bool xs_needs_placed_watch(const struct xs_resource *res)
{
    return res->is_placed_x && !res->mapped_upload_ptr && res->uav_buf_shadow && res->cpu_ptr
            && res->host_res && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && res->desc.Width;
}

#define XS_PLACED_WATCH_SORT_MIN (4 * GAMEOS_WATCH_GROUP_SIZE)

/* The borrowed array only changes by append and swap-delete. Mark its
 * affected positions, including a replacement at a recycled address.
 * Large arrays alias bits and only make us recheck more groups. */
static UINT64 xs_watch_slot_group(UINT32 slot)
{
    return 1ull << ((slot / GAMEOS_WATCH_GROUP_SIZE) & 63);
}

static bool xs_update_placed_watch_order(struct xs_device *dev, struct xs_resource *res, bool add)
{
    struct xs_resource **bufs = dev->wbuf_cache;
    UINT32 count = dev->wbuf_count;

    if (count < XS_PLACED_WATCH_SORT_MIN + !add || (add && count == dev->wbuf_cap))
        return false;

    dev->wbuf_private_count = 0;
    /* O(1) append / swap-with-last keeps untouched indices stable so creating or
     * freeing one placed buffer invalidates only 1-2 watch groups instead of
     * shifting thousands of entries and blowing away plan->prepared. */
    if (add)
    {
        dev->wbuf_changed_groups |= xs_watch_slot_group(count);
        bufs[count] = res;
        res->wbuf_idx = count;
        ++dev->wbuf_count;
    }
    else
    {
        UINT32 idx = res->wbuf_idx;
        if (idx >= count || bufs[idx] != res)
        {
            for (idx = 0; idx < count && bufs[idx] != res; ++idx) ;
            if (idx == count) return false;
        }
        dev->wbuf_changed_groups |= xs_watch_slot_group(idx);
        --dev->wbuf_count;
        if (idx < dev->wbuf_count)
        {
            struct xs_resource *last = bufs[dev->wbuf_count];
            bufs[idx] = last;
            last->wbuf_idx = idx;
        }
        res->wbuf_idx = ~0u;
    }
    return true;
}

static void xs_change_placed_watch_membership(struct xs_device *dev, struct xs_resource *res, bool add)
{
    UINT64 previous = dev->placed_watch_generation++;

    if (dev->wbuf_count < XS_PLACED_WATCH_SORT_MIN) return;
    if (dev->placed_watch_snapshot_active)
    {
        UINT32 i = dev->placed_watch_change_count;

        /* A last release keeps the wrapper alive until the scan returns.
         * If the log fills, the generation forces a fresh snapshot. */
        if (i < ARRAY_SIZE(dev->placed_watch_changes) && previous - dev->wbuf_generation == i)
        {
            dev->placed_watch_changes[i].resource = res;
            dev->placed_watch_changes[i].add = add;
            ++dev->placed_watch_change_count;
        }
    }
    else if (dev->wbuf_generation == previous && xs_update_placed_watch_order(dev, res, add))
        dev->wbuf_generation = dev->placed_watch_generation;
}

/* The bitmap follows the VA slots in the same allocation. Keeping the
 * original slot numbers preserves the collector's cold-scan window. */
static UINT64 *xs_va_upload_mask(const struct xs_device *dev)
{
    return (UINT64 *)(dev->va_nodes + dev->va_cap);
}

static void xs_va_set_upload_candidate(struct xs_device *dev, UINT32 index, bool candidate)
{
    UINT64 *word = &xs_va_upload_mask(dev)[index / 64];
    UINT64 bit = UINT64_C(1) << (index % 64);

    *word = (*word & ~bit) | (candidate ? bit : 0);
}

/* XS_TRACE_OVERLAP=1 (debug): a new registration takes over addresses an older, GPU-writable resource covers.
 * Lookups by address then resolve to the new resource and its own host copy (seeded from title memory), while on
 * the console the bytes the GPU wrote stay. One line per case in the world (first 4000). */
static void xs_trace_registration_overlap(struct xs_device *dev, const struct xs_resource *res, UINT64 size)
{
    static int on = -1;
    static LONG n;
    const struct xs_resource *old;
    UINT64 probes[3], off = 0;
    UINT32 i;

    if (on < 0) on = XS_GETENV("XS_TRACE_OVERLAP") ? 1 : 0;
    if (!on || dev->in_3d_world < 2) return;
    probes[0] = res->xbox_va;
    probes[1] = res->xbox_va + size / 2;
    probes[2] = res->xbox_va + size - 1;
    for (i = 0; i < ARRAY_SIZE(probes); ++i)
    {
        if (!(old = xs_vai_find(dev, probes[i], &off)) || old == res) continue;
        if (!(old->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) continue;
        if (InterlockedIncrement(&n) > 4000) return;
        WARN("VA_OVERLAP f=%I64u new=%#I64x+%I64u dim=%u flags=%#x fmt=%u old=%#I64x+%I64u dim=%u flags=%#x fmt=%u "
                "at=%#I64x\n", dev->dbg_present_count, res->xbox_va, size, res->desc.Dimension, res->desc.Flags,
                res->desc.Format, old->xbox_va, old->size_bytes, old->desc.Dimension, old->desc.Flags,
                old->desc.Format, probes[i]);
        return;
    }
}

static void xs_va_register(struct xs_device *dev, struct xs_resource *res)
{
    UINT64 size;
    if (!dev || !res || !res->xbox_va) return;
    /* A title can pack several 16-byte buffers inside the allocation alignment.
     * Only the bytes exposed by the resource name its host copy. */
    size = res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? res->desc.Width : res->size_bytes;
    if (!size) return;

    xs_trace_registration_overlap(dev, res, size);
    xs_dev_lock_enter(&dev->lock);
    if (dev->va_count == dev->va_cap)
    {
        UINT32 old_cap = dev->va_cap, new_cap = old_cap ? old_cap * 2 : 256;
        SIZE_T bytes = new_cap * sizeof(*dev->va_nodes) + (new_cap / 64) * sizeof(UINT64);
        struct xs_va_node *n = dev->va_nodes
                ? HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, dev->va_nodes, bytes)
                : HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes);
        if (n)
        {
            if (old_cap) memcpy(n + new_cap, n + old_cap, (old_cap / 64) * sizeof(UINT64));
            dev->va_nodes = n;
            dev->va_cap = new_cap;
        }
    }
    if (dev->va_count < dev->va_cap)
    {
        UINT64 seq;
        AcquireSRWLockExclusive(&dev->va_index.lock);
        seq = ++dev->va_index.seq;
        if (!xs_vai_insert(&dev->va_index, res->xbox_va, size, res, seq, &dev->va_history, NULL))
            dev->va_range_incomplete = true;
        ReleaseSRWLockExclusive(&dev->va_index.lock);
        xs_linear_invalidate_locked(dev, res->xbox_va, size);
        dev->va_nodes[dev->va_count].base = res->xbox_va;
        dev->va_nodes[dev->va_count].size = size;
        dev->va_nodes[dev->va_count].res = res;
        dev->va_nodes[dev->va_count].seq = seq;
        /* Registration follows backing creation. Device-local buffers
         * upload through the separate placed-buffer watch plan. */
        xs_va_set_upload_candidate(dev, dev->va_count, res->is_placed_x && res->cpu_ptr && res->host_res
                && !(res->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
                && (res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || res->mapped_upload_ptr));
        res->va_registry_slot = ++dev->va_count;
        if ((res->placed_watch_registered = xs_needs_placed_watch(res)))
            xs_change_placed_watch_membership(dev, res, true);
    }
    LeaveCriticalSection(&dev->lock);
}

static void xs_va_unregister_locked(struct xs_device *dev, struct xs_resource *res)
{
    UINT32 i = res->va_registry_slot - 1, last;
    struct xs_va_node *node;

    if (!res->va_registry_slot) return;
    node = &dev->va_nodes[i];
    AcquireSRWLockExclusive(&dev->va_index.lock);
    xs_vai_remove(&dev->va_index, node->base, node->size, res, node->seq, &dev->va_history);
    ReleaseSRWLockExclusive(&dev->va_index.lock);
    xs_linear_invalidate_locked(dev, node->base, node->size);
    last = --dev->va_count;
    if (i != last)
    {
        bool candidate = (xs_va_upload_mask(dev)[last / 64] >> (last % 64)) & 1;

        *node = dev->va_nodes[last];
        node->res->va_registry_slot = i + 1;
        xs_va_set_upload_candidate(dev, i, candidate);
    }
    xs_va_set_upload_candidate(dev, last, false);
    res->va_registry_slot = 0;
    if (res->placed_watch_registered)
    {
        xs_change_placed_watch_membership(dev, res, false);
        res->placed_watch_registered = false;
    }
}

static void xs_va_unregister(struct xs_device *dev, struct xs_resource *res)
{
    if (!dev || !res) return;

    xs_dev_lock_enter(&dev->lock);
    xs_va_unregister_locked(dev, res);
    LeaveCriticalSection(&dev->lock);
}

struct xs_resource *xs_va_lookup(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 *offset_out)
{
    if (!dev || !va) return NULL;
    /* Newest registration wins, so aliased placed resources resolve to the most recently created view */
    return xs_vai_find(dev, va, offset_out);
}

static bool xs_resource_try_addref(struct xs_resource *res)
{
    LONG refs;

    for (refs = ReadAcquire(&res->hdr.m_RefCount); refs > 0; refs = ReadAcquire(&res->hdr.m_RefCount))
        if (InterlockedCompareExchange(&res->hdr.m_RefCount, refs + 1, refs) == refs)
            return true;
    return false;
}

/* Resolve a guest VA to a live resource and pin a COM reference while holding
 * va_index.lock so concurrent ID3D12Resource::Release cannot finish revocation
 * or free the wrapper before a placed SRV/UAV creator publishes its slot. */
struct xs_resource *xs_va_lookup_addref(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 *offset_out)
{
    struct xs_va_index *ix;
    const struct xs_va_index_ent *best = NULL;
    struct xs_resource *res = NULL;
    UINT32 heads[3], k, e;

    if (!dev || !va) return NULL;
    ix = &dev->va_index;
    AcquireSRWLockShared(&ix->lock);
    if (ix->small_heads)
    {
        heads[0] = ix->small_heads[xs_vai_hash(va >> 16, XS_VAI_SMALL_BITS)];
        heads[1] = ix->large_heads[xs_vai_hash(va >> 24, XS_VAI_LARGE_BITS)];
        heads[2] = ix->huge_head;
        for (k = 0; k < 3; ++k)
            for (e = heads[k]; e; e = ix->ents[e].next)
            {
                const struct xs_va_index_ent *n = &ix->ents[e];
                if (va - n->base < n->size && (!best || n->seq > best->seq)
                        && ReadAcquire(&n->res->hdr.m_RefCount) > 0)
                    best = n;
            }
        if (best && xs_resource_try_addref(best->res))
        {
            res = best->res;
            if (offset_out) *offset_out = va - best->base;
        }
    }
    ReleaseSRWLockShared(&ix->lock);
    return res;
}

typedef LONG (WINAPI *xs_direct_graphics_call)(ULONG, void *, ULONG, void *, ULONG);
static xs_direct_graphics_call xs_watch_graphics_call(void);

static bool xs_region_readable(const MEMORY_BASIC_INFORMATION *mbi)
{
    return mbi->State == MEM_COMMIT && !(mbi->Protect & (PAGE_GUARD | PAGE_NOACCESS))
            && (mbi->Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
            | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}

static UINT64 xs_virtual_readable_bytes_at(const void *ptr, UINT64 max_bytes)
{
    const BYTE *cur = (const BYTE *)ptr;
    UINT64 total = 0;
    MEMORY_BASIC_INFORMATION mbi;

    while (total < max_bytes)
    {
        UINT64 avail;
        if (!VirtualQuery(cur, &mbi, sizeof(mbi)) || !xs_region_readable(&mbi)) break;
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

/* Bound the query to the requested bytes. VirtualQuery can walk the entire
 * protection run, which can span gigabytes in a title allocation. */
static UINT64 xs_readable_bytes_at(const void *ptr, UINT64 max_bytes, struct gameos_read_epoch *epoch)
{
    xs_direct_graphics_call call;

    if (epoch) epoch->sequence = 0;
    if (!ptr || !max_bytes) return 0;
    if ((call = xs_watch_graphics_call()))
    {
        struct gameos_read_range range = {(UINT_PTR)ptr, max_bytes, ~0ull};

        if (!call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), epoch, epoch ? sizeof(*epoch) : 0)
                && range.readable != ~0ull)
            return min(range.readable, max_bytes);
    }
    if (epoch) epoch->sequence = 0;
    return xs_virtual_readable_bytes_at(ptr, max_bytes);
}

static UINT64 readable_bytes_at(const void *ptr, UINT64 max_bytes)
{
    return xs_readable_bytes_at(ptr, max_bytes, NULL);
}

/* Verify every page of [ptr, ptr + size) is currently committed & CPU-readable
 * (Scarlett TileHeap frequently unmaps physical tiles via XMemMapPhysicalPagesScatter
 * while placed ID3D12Resource wrappers remain alive). */
static bool is_memory_readable(const void *ptr, UINT64 size)
{
    return size && readable_bytes_at(ptr, size) >= size;
}

bool xs_read_epoch_current(const struct gameos_read_epoch *epoch)
{
    UINT64 region, global;

    if (!epoch->sequence) return false;
    region = __atomic_load_n((const UINT64 *)(UINT_PTR)epoch->region_address, __ATOMIC_ACQUIRE);
    global = __atomic_load_n((const UINT64 *)(UINT_PTR)epoch->global_address, __ATOMIC_ACQUIRE);
    return max(region, global) == epoch->sequence;
}

/* Cache layout only. Guest data is still read at the ordinary staging and
 * submission points, under their existing fault handling. */
struct xs_readable_entry
{
    struct gameos_read_range range;
    struct gameos_read_epoch epoch;
};

static bool xs_readable_match(const struct xs_readable_entry *entry, UINT64 first, UINT64 size)
{
    return entry->range.address == first && entry->range.size == size && xs_read_epoch_current(&entry->epoch);
}

/* Different workers scan neighboring heap pages and stage the same source
 * ranges. Share NTDLL's layout proof on a local miss. Never wait for another
 * worker or hold a bucket while entering NTDLL. */
static bool xs_readable_query(struct xs_readable_entry *entry, UINT64 first, UINT64 size, xs_direct_graphics_call call)
{
    enum { cache_bits = 13 };
    static struct DECLSPEC_ALIGN(64) xs_layout_bucket
    {
        SRWLOCK lock;
        struct xs_readable_entry entry;
    } shared[1u << cache_bits];
    struct xs_layout_bucket *bucket = &shared[xs_vai_hash((first >> 12) ^ (size << 8), cache_bits)];
    bool hit;

    if (TryAcquireSRWLockExclusive(&bucket->lock))
    {
        hit = xs_readable_match(&bucket->entry, first, size);
        if (hit) *entry = bucket->entry;
        ReleaseSRWLockExclusive(&bucket->lock);
        if (hit) return true;
    }

    entry->range = (struct gameos_read_range){first, size, ~0ull};
    entry->epoch = (struct gameos_read_epoch){0};
    if (call(GAMEOS_QUERY_STAGE_RANGES, &entry->range, sizeof(entry->range), &entry->epoch, sizeof(entry->epoch))
            || entry->range.readable > size)
    {
        entry->epoch.sequence = 0;
        return false;
    }

    if (entry->epoch.sequence && TryAcquireSRWLockExclusive(&bucket->lock))
    {
        bucket->entry = *entry;
        ReleaseSRWLockExclusive(&bucket->lock);
    }
    return true;
}

static UINT64 xs_mirror_readable_bytes_at(const void *ptr, UINT64 size, struct gameos_read_epoch *epoch)
{
    static __thread struct xs_readable_entry cache[64];
    UINT64 address = (UINT_PTR)ptr, first = address & ~4095ull, end;
    xs_direct_graphics_call call = xs_watch_graphics_call();
    struct xs_readable_entry *entry;
    UINT64 limit;

    if (epoch) epoch->sequence = 0;
    if (!call || !ptr || !size || address > UINT64_MAX - 4095u || size > UINT64_MAX - address - 4095u)
        return readable_bytes_at(ptr, size);

    end = (address + size + 4095u) & ~4095ull;
    entry = &cache[(first >> 12 ^ end >> 16) % ARRAY_SIZE(cache)];
    if (!xs_readable_match(entry, first, end - first) && !xs_readable_query(entry, first, end - first, call))
        return readable_bytes_at(ptr, size);
    if (epoch) *epoch = entry->epoch;
    limit = first + entry->range.readable;
    return limit > address ? min(limit - address, size) : 0;
}

/* A guest may protect individual pages even in a Wine-allocated heap.
 * Amortize layout queries across adjacent descriptors, without treating
 * the layout stamp as a proof of the contents. */
bool xs_desc_memory_readable(const void *ptr, SIZE_T size)
{
    UINT_PTR address = (UINT_PTR)ptr, base = address & ~(UINT_PTR)65535;
    UINT32 offset = address - base;

    if (!size) return true;
    if (size <= 65536 - offset && xs_mirror_readable_bytes_at((const void *)base, 65536, NULL) >= offset + size)
        return true;
    return xs_mirror_readable_bytes_at(ptr, size, NULL) == size;
}

static void xs_query_read_ranges_at(struct gameos_read_range *ranges, UINT32 count, struct gameos_read_epoch *epochs)
{
    xs_direct_graphics_call call = xs_watch_graphics_call();
    UINT32 i;
    UINT32 bytes = epochs ? count * sizeof(*epochs) : 0;

    if (epochs) memset(epochs, 0, bytes);
    if (call && !call(GAMEOS_QUERY_READABLE_RANGES, ranges, count * sizeof(*ranges), epochs, bytes)) return;
    for (i = 0; i < count; ++i) ranges[i].readable = ~0ull;
}

static void xs_query_read_ranges(struct gameos_read_range *ranges, UINT32 count)
{
    xs_query_read_ranges_at(ranges, count, NULL);
}

/* [stage-shared-begin] Content hash of staged title memory. The parts of this file between these marks are also
 * compiled by the native test of the staging code (runtime/harvest/proto/stage/build.sh cuts them out by the marks
 * and supplies stand-ins for what they call). */

/* 128-bit content hash that can store the bytes it hashes. Four independent AES lanes, 64 bytes per step:
 * lane = AESENC(lane ^ block, key). A step is a bijection of the lane for a fixed block and injective in the block,
 * so a difference does not cancel the way it does in a xor-multiply hash, where the same bit flipped twice in one
 * lane gives the old value again (a matrix with one column negated: sign bits 16 bytes apart). Six more rounds fold
 * the lanes. The length is part of the start value, so the zero padding of the tail is unambiguous. Not meant to
 * resist an attacker. */
struct xs_h128 { UINT64 lo, hi; };

static const UINT64 xs_hk[8][2] =
{
    { 0x243f6a8885a308d3ull, 0x13198a2e03707344ull }, { 0xa4093822299f31d0ull, 0x082efa98ec4e6c89ull },
    { 0x452821e638d01377ull, 0xbe5466cf34e90c6cull }, { 0xc0ac29b7c97c50ddull, 0x3f84d5b5b5470917ull },
    { 0x9216d5d98979fb1bull, 0xd1310ba698dfb5acull }, { 0x2ffd72dbd01adfb7ull, 0xb8e1afed6a267e96ull },
    { 0xba7c9045f12c7f99ull, 0x24a19947b3916cf7ull }, { 0x0801f2e2858efc16ull, 0x636920d871574e69ull },
};

#ifdef __x86_64__
__attribute__((target("aes,sse4.1")))
static struct xs_h128 xs_hash128_aes(BYTE *dst, const BYTE *src, UINT64 len)
{
    __m128i s0 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)xs_hk[0]), _mm_set_epi64x(0, (long long)len));
    __m128i s1 = _mm_loadu_si128((const __m128i *)xs_hk[1]);
    __m128i s2 = _mm_loadu_si128((const __m128i *)xs_hk[2]);
    __m128i s3 = _mm_xor_si128(_mm_loadu_si128((const __m128i *)xs_hk[3]), _mm_set_epi64x((long long)len, 0));
    const __m128i k0 = _mm_loadu_si128((const __m128i *)xs_hk[4]), k1 = _mm_loadu_si128((const __m128i *)xs_hk[5]);
    const __m128i k2 = _mm_loadu_si128((const __m128i *)xs_hk[6]), k3 = _mm_loadu_si128((const __m128i *)xs_hk[7]);
    struct xs_h128 r;
    __m128i t0, t1;

    while (len >= 64)
    {
        __m128i m0 = _mm_loadu_si128((const __m128i *)(src +  0)), m1 = _mm_loadu_si128((const __m128i *)(src + 16));
        __m128i m2 = _mm_loadu_si128((const __m128i *)(src + 32)), m3 = _mm_loadu_si128((const __m128i *)(src + 48));
        /* The source may be written by another thread during the call. What is stored and what is hashed must be
         * the same bytes, so the values just loaded are pinned to registers: the compiler cannot load them again. */
        __asm__ __volatile__("" : "+x"(m0), "+x"(m1), "+x"(m2), "+x"(m3));
        if (dst)
        {
            _mm_storeu_si128((__m128i *)(dst +  0), m0); _mm_storeu_si128((__m128i *)(dst + 16), m1);
            _mm_storeu_si128((__m128i *)(dst + 32), m2); _mm_storeu_si128((__m128i *)(dst + 48), m3);
            dst += 64;
        }
        s0 = _mm_aesenc_si128(_mm_xor_si128(s0, m0), k0);
        s1 = _mm_aesenc_si128(_mm_xor_si128(s1, m1), k1);
        s2 = _mm_aesenc_si128(_mm_xor_si128(s2, m2), k2);
        s3 = _mm_aesenc_si128(_mm_xor_si128(s3, m3), k3);
        src += 64;
        len -= 64;
    }
    if (len)
    {
        BYTE tail[64];
        __m128i m0, m1, m2, m3;
        memset(tail, 0, sizeof(tail));
        memcpy(tail, src, (size_t)len);          /* the only read of the source tail */
        __asm__ __volatile__("" : : "r"(tail) : "memory"); /* ... and the copy in tail is what gets used below */
        if (dst) memcpy(dst, tail, (size_t)len);
        m0 = _mm_loadu_si128((const __m128i *)(tail +  0)); m1 = _mm_loadu_si128((const __m128i *)(tail + 16));
        m2 = _mm_loadu_si128((const __m128i *)(tail + 32)); m3 = _mm_loadu_si128((const __m128i *)(tail + 48));
        s0 = _mm_aesenc_si128(_mm_xor_si128(s0, m0), k0);
        s1 = _mm_aesenc_si128(_mm_xor_si128(s1, m1), k1);
        s2 = _mm_aesenc_si128(_mm_xor_si128(s2, m2), k2);
        s3 = _mm_aesenc_si128(_mm_xor_si128(s3, m3), k3);
    }
    t0 = _mm_aesenc_si128(s0, s1);
    t1 = _mm_aesenc_si128(s2, s3);
    t0 = _mm_aesenc_si128(t0, t1);
    t0 = _mm_aesenc_si128(t0, k0);
    t0 = _mm_aesenc_si128(t0, k1);
    t0 = _mm_aesenc_si128(t0, k2);
    _mm_storeu_si128((__m128i *)&r, t0);
    return r;
}
#endif

/* CPUs without AES instructions: two 64x64->128 multiply-fold lanes with independent secrets */
static inline UINT64 xs_mum(UINT64 a, UINT64 b)
{
    unsigned __int128 p = (unsigned __int128)a * b;
    return (UINT64)p ^ (UINT64)(p >> 64);
}

static struct xs_h128 xs_hash128_generic(BYTE *dst, const BYTE *src, UINT64 len)
{
    UINT64 h0 = xs_hk[0][0] ^ len, h1 = xs_hk[0][1] ^ (len * xs_hk[1][0]);
    struct xs_h128 r;

    while (len >= 16)
    {
        UINT64 w0, w1;
        memcpy(&w0, src, 8);
        memcpy(&w1, src + 8, 8);
        __asm__ __volatile__("" : "+r"(w0), "+r"(w1)); /* loaded once, see xs_hash128_aes */
        if (dst) { memcpy(dst, &w0, 8); memcpy(dst + 8, &w1, 8); dst += 16; }
        h0 = xs_mum(w0 ^ h0 ^ xs_hk[2][0], w1 ^ xs_hk[2][1]);
        h1 = xs_mum(w1 ^ h1 ^ xs_hk[3][0], w0 ^ xs_hk[3][1]);
        src += 16;
        len -= 16;
    }
    if (len)
    {
        BYTE tail[16];
        UINT64 w0, w1;
        memset(tail, 0, sizeof(tail));
        memcpy(tail, src, (size_t)len);
        __asm__ __volatile__("" : : "r"(tail) : "memory");
        if (dst) memcpy(dst, tail, (size_t)len);
        memcpy(&w0, tail, 8);
        memcpy(&w1, tail + 8, 8);
        h0 = xs_mum(w0 ^ h0 ^ xs_hk[2][0], w1 ^ xs_hk[2][1]);
        h1 = xs_mum(w1 ^ h1 ^ xs_hk[3][0], w0 ^ xs_hk[3][1]);
    }
    r.lo = xs_mum(h0 ^ xs_hk[4][0], h1 ^ xs_hk[4][1]) ^ h1;
    r.hi = xs_mum(h1 ^ xs_hk[5][0], h0 ^ xs_hk[5][1]) ^ h0;
    return r;
}

/* Hash len bytes at src. With dst != NULL the bytes that were hashed are also stored to dst: the result then
 * describes the bytes at dst exactly, even when another thread writes to src during the call. */
static struct xs_h128 xs_hash128(void *dst, const void *src, UINT64 len)
{
#ifdef __x86_64__
    static int have_aes = -1;
    int have = __atomic_load_n(&have_aes, __ATOMIC_RELAXED);
    if (have < 0)
    {
        unsigned int a = 1, b, c = 0, d;
        __asm__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d)); /* leaf 1: ECX bit 25 = AES, bit 19 = SSE4.1 */
        (void)b; (void)d;
        have = ((c >> 25) & (c >> 19) & 1u) ? 1 : 0;
        __atomic_store_n(&have_aes, have, __ATOMIC_RELAXED);
    }
    if (have) return xs_hash128_aes(dst, src, len);
#endif
    return xs_hash128_generic(dst, src, len);
}
/* [stage-shared-end] */

bool xs_create_shader_upload(struct xs_device *dev, const D3D12_RESOURCE_DESC *desc, bool device_local,
        ID3D12Resource **buffer, void **mapped)
{
    static const D3D12_HEAP_PROPERTIES system = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    static const D3D12_HEAP_PROPERTIES local = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE,
            D3D12_MEMORY_POOL_L1, 1, 1};
    ID3D12Resource *resource = NULL;
    void *ptr = NULL;
    HRESULT hr = xs_dbg_ccr(__LINE__, dev, device_local ? &local : &system, D3D12_HEAP_FLAG_NONE, desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&resource);

    if (FAILED(hr)) return false;
    if (FAILED(ID3D12Resource_Map(resource, 0, NULL, &ptr)) || !ptr)
    {
        ID3D12Resource_Release(resource);
        return false;
    }
    *buffer = resource;
    *mapped = ptr;
    return true;
}

#define XS_SPILL_HASH_BITS 12u

struct xs_spill_page
{
    struct xs_spill_page *next;
    struct xs_mirror_spill *spill;
};

struct xs_mirror_block
{
    struct xs_mirror_block *next;
    ID3D12Resource *buffer;
    BYTE *data;
    UINT64 va, size, used;
};

struct xs_mirror_spill
{
    struct xs_mirror_spill *next;
    struct xs_mirror_block *block;
    BYTE *data;
    UINT64 va, offset, capacity;
    UINT64 pending_signal;
    UINT users;
    bool occupied;
    struct xs_spill_page pages[];
};

struct xs_mirror_spill_ref
{
    struct xs_mirror_spill_ref *next;
    struct xs_mirror_spill *spill;
};

struct xs_mirror_pages
{
    LONG users[12288];
    BYTE reserved[12288];
    UINT64 pending_signal[12288];
    SRWLOCK spill_lock;
    struct xs_mirror_spill *spills;
    struct xs_mirror_block *blocks;
    struct xs_spill_page *buckets[1u << XS_SPILL_HASH_BITS];
};

/* stage_lock serializes insertions. Publish immutable links for every
 * intersected 64 KiB page before returning the address to a recording.
 * The backing survives reuse, so readers never need the allocation lock. */
static void xs_index_mirror_spill(struct xs_mirror_pages *map, struct xs_mirror_spill *spill)
{
    UINT64 page = spill->va >> 16;
    UINT64 count = ((spill->va & 65535) + spill->capacity + 65535) >> 16;
    UINT i;

    for (i = 0; i < count; ++i)
    {
        struct xs_spill_page **head = &map->buckets[xs_vai_hash(page + i, XS_SPILL_HASH_BITS)];
        struct xs_spill_page *link = &spill->pages[i];

        link->spill = spill;
        link->next = __atomic_load_n(head, __ATOMIC_RELAXED);
        __atomic_store_n(head, link, __ATOMIC_RELEASE);
    }
}

ID3D12Resource *xs_mirror_spill_backing(const struct xs_device *dev, UINT64 va, UINT64 *offset, UINT64 *available)
{
    const struct xs_spill_page *link;
    UINT bucket = xs_vai_hash(va >> 16, XS_SPILL_HASH_BITS);

    if (!dev->mirror_map) return NULL;
    for (link = __atomic_load_n(&dev->mirror_map->buckets[bucket], __ATOMIC_ACQUIRE); link; link = link->next)
    {
        const struct xs_mirror_spill *p = link->spill;

        if (va >= p->va && va - p->va < p->capacity)
        {
            if (offset) *offset = p->offset + (va - p->va);
            if (available) *available = p->capacity - (va - p->va);
            return p->block->buffer;
        }
    }
    return NULL;
}

static struct xs_mirror_block *xs_add_mirror_block(struct xs_device *dev, UINT64 size)
{
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1,
            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_mirror_block *block;
    void *data;

    if (!(block = calloc(1, sizeof(*block)))) return NULL;
    if (!xs_create_shader_upload(dev, &desc, false, &block->buffer, &data))
    {
        free(block);
        return NULL;
    }
    block->data = data;
    block->va = ID3D12Resource_GetGPUVirtualAddress(block->buffer);
    block->size = size;
    block->next = dev->mirror_map->blocks;
    dev->mirror_map->blocks = block;
    return block;
}

/* Creating mapped buffers while holding stage_lock can stall both recording
 * and submission. Optionally prepare backing with the ring. No guest range
 * or page is assigned until the usual overflow path needs it. */
static void xs_reserve_mirror_blocks(struct xs_device *dev)
{
    const char *option = XS_GETENV("XS_MIRROR_RESERVE_MB");
    MEMORYSTATUSEX status = {sizeof(status)};
    UINT mb, reserved = 0;
    char *end;

    if (!option || *option < '0' || *option > '9') return;
    mb = strtoul(option, &end, 10);
    if (*end || mb < 16 || mb > 1024 || !GlobalMemoryStatusEx(&status)) return;
    mb = min(mb, status.ullAvailPhys >> 24); /* At most 1/16 of available RAM. */
    while (reserved + 16 <= mb && xs_add_mirror_block(dev, 16u << 20))
        reserved += 16;
    WARN("Reserved %u MiB of shader mirror storage.\n", reserved);
}

/* Each mirror keeps its own fence, users and byte bounds. Only the backing
 * allocation is shared. The stage lock serializes carving out fresh slices.
 * The blocks and their mappings live as long as the immutable VA index. */
static bool xs_back_mirror_spill(struct xs_device *dev, struct xs_mirror_spill *spill)
{
    const UINT64 alignment = 3 * XS_STAGE_ALIGNMENT; /* Includes 12-byte typed views. */
    const UINT64 block_size = 2u << 20;
    struct xs_mirror_block *block;
    UINT64 offset;

    for (block = dev->mirror_map->blocks; block; block = block->next)
    {
        offset = (block->used + alignment - 1) / alignment * alignment;
        if (offset + spill->capacity <= block->size) break;
    }
    if (!block)
    {
        if (spill->capacity <= block_size / 2) block = xs_add_mirror_block(dev, block_size);
        if (!block && !(block = xs_add_mirror_block(dev, spill->capacity))) return false;
        offset = 0;
    }
    block->used = offset + spill->capacity;
    spill->block = block;
    spill->offset = offset;
    spill->data = block->data + offset;
    spill->va = block->va + offset;
    return true;
}

static struct xs_mirror_spill *xs_allocate_mirror_spill(struct xs_device *dev, UINT size)
{
    struct xs_mirror_spill *p, *best = NULL;
    UINT64 capacity;

    for (p = dev->mirror_map->spills; p; p = p->next)
        if (!p->occupied && p->capacity >= size && (!best || p->capacity < best->capacity)) best = p;
    if (!best)
    {
        capacity = ((UINT64)size + 65535) & ~65535ull;
        /* Reserve one extra link for a base that is not page aligned. */
        if (!(best = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                sizeof(*best) + ((capacity >> 16) + 1) * sizeof(*best->pages)))) return NULL;
        best->capacity = capacity;
        if (!xs_back_mirror_spill(dev, best))
        {
            HeapFree(GetProcessHeap(), 0, best);
            return NULL;
        }
        best->next = dev->mirror_map->spills;
        dev->mirror_map->spills = best;
        xs_index_mirror_spill(dev->mirror_map, best);
    }
    best->occupied = true;
    return best;
}

void xs_mirror_pages_destroy(struct xs_device *dev)
{
    struct xs_mirror_spill *p, *next;
    struct xs_mirror_block *block;
    if (!dev->mirror_map) return;
    for (p = dev->mirror_map->spills; p; p = next)
    {
        next = p->next;
        HeapFree(GetProcessHeap(), 0, p);
    }
    while ((block = dev->mirror_map->blocks))
    {
        dev->mirror_map->blocks = block->next;
        ID3D12Resource_Unmap(block->buffer, 0, NULL);
        ID3D12Resource_Release(block->buffer);
        free(block);
    }
    HeapFree(GetProcessHeap(), 0, dev->mirror_map);
    dev->mirror_map = NULL;
}

#define XS_STAGE_MAX_BYTES (8u * 1024 * 1024)

static bool ensure_transient_ring_locked(struct xs_device *dev)
{
    static const UINT sizes_mib[] = {512, 256, 64};
    void (CDECL *enable_srv_cache)(ID3D12Resource *);
    D3D12_RESOURCE_DESC rd = {0};
    HMODULE wined3d;
    void *mapped = NULL;
    const char *local_ring;
    bool device_local = false;
    UINT i;

    if (dev->transient_buf) return true;
    if (!dev->host_dev) return false;

    local_ring = XS_GETENV("XS_LOCAL_SHADER_RING");
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (UINT64)sizes_mib[0] << 20;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    /* Root buffers backed by the ring can be read on the card after one CPU
     * write through ReBAR. Guest memory, queue epochs, and the sfence before
     * ExecuteCommandLists order writes before GPU consumption. Default ON;
     * set XS_LOCAL_SHADER_RING=0 to force system UPLOAD memory. */
    if (!local_ring || strcmp(local_ring, "0"))
    {
        if (xs_vram_budget() >= (14000ull << 20))
        {
            rd.Width = 768ull << 20;
            device_local = xs_create_shader_upload(dev, &rd, true, &dev->transient_buf, &mapped);
        }
        if (!device_local)
        {
            rd.Width = (UINT64)sizes_mib[0] << 20;
            device_local = xs_create_shader_upload(dev, &rd, true, &dev->transient_buf, &mapped);
        }
    }
    if (!device_local)
    {
        for (i = 0; i < ARRAY_SIZE(sizes_mib); ++i)
        {
            rd.Width = (UINT64)sizes_mib[i] << 20;
            if (xs_create_shader_upload(dev, &rd, false, &dev->transient_buf, &mapped)) break;
        }
        if (i == ARRAY_SIZE(sizes_mib))
        {
            WARN("Failed to create transient shader ring.\n");
            return false;
        }
    }

    WARN("Transient shader ring uses %s memory (%u MiB).\n",
            device_local ? "CPU-mapped device-local" : "system", (UINT)(rd.Width >> 20));

    if ((wined3d = GetModuleHandleA("wined3d.dll"))
            && (enable_srv_cache = (void *)GetProcAddress(wined3d, "vkd3d_enable_transient_buffer_srv_cache")))
        enable_srv_cache(dev->transient_buf);
    dev->transient_ptr = (BYTE *)mapped;
    dev->transient_gpu_va = ID3D12Resource_GetGPUVirtualAddress(dev->transient_buf);
    dev->transient_size = rd.Width;
    /* A submitted fence cannot protect a list still being recorded. Keep
     * the pages used by each allocator until it is reset or released. */
    if (!(dev->mirror_map = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*dev->mirror_map))))
    {
        ID3D12Resource_Unmap(dev->transient_buf, 0, NULL);
        ID3D12Resource_Release(dev->transient_buf);
        dev->transient_buf = NULL;
        dev->transient_ptr = NULL;
        dev->transient_gpu_va = dev->transient_size = 0;
        return false;
    }
    dev->transient_head = XS_STAGE_MAX_BYTES;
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
    /* A missing source may be bound with the full staging range. Keep
     * those bytes zero and outside every allocation, including wraps. */
    memset(dev->transient_ptr, 0, XS_STAGE_MAX_BYTES);
    xs_reserve_mirror_blocks(dev);
    TRACE("Allocated %I64uMB Scarlett UMA transient staging ring host_va=%#I64x\n",
            dev->transient_size >> 20, dev->transient_gpu_va);
    return true;
}

/* The transient ring and its mirror slots have their own lock: every recording thread stages title memory at
 * nearly every bind, and dev->lock serialized that with all other device work. Order: dev->lock, then this. */
/* A mirror lookup or reservation usually holds stage_lock for less than a
 * scheduler handoff. Parking a writer also queues all arriving readers.
 * Space out attempts to avoid bouncing the SRW word, then block normally
 * for a preempted owner or a longer operation such as a ring rollover. */
static inline bool xs_stage_retry(struct xs_device *dev, bool exclusive)
{
    unsigned int i, j;

    for (i = 0; i < 10; ++i)
    {
        for (j = 0; j < 4; ++j) YieldProcessor();
        if (exclusive ? TryAcquireSRWLockExclusive(&dev->stage_lock) : TryAcquireSRWLockShared(&dev->stage_lock))
            return true;
    }
    return false;
}

static inline void xs_stage_read_lock(struct xs_device *dev)
{
    if (!TryAcquireSRWLockShared(&dev->stage_lock) && !xs_stage_retry(dev, false))
        AcquireSRWLockShared(&dev->stage_lock);
}

static inline void xs_stage_lock(struct xs_device *dev)
{
    if (!TryAcquireSRWLockExclusive(&dev->stage_lock))
    {
        LONG64 t0 = xs_ft_now();
        if (!xs_stage_retry(dev, true)) AcquireSRWLockExclusive(&dev->stage_lock);
        xs_ft_add(XS_FT_DEVLOCK_WAIT, t0);
    }
}

static inline void xs_stage_unlock(struct xs_device *dev)
{
    ReleaseSRWLockExclusive(&dev->stage_lock);
}

static inline void xs_transient_touch_mask(struct xs_device *dev, UINT32 mask)
{
    UINT32 dirty = __atomic_load_n(&dev->transient_q_dirty, __ATOMIC_RELAXED);

    if (mask & ~dirty) __atomic_fetch_or(&dev->transient_q_dirty, mask, __ATOMIC_RELAXED);
}

static inline void xs_transient_touch(struct xs_device *dev, UINT32 quarter)
{
    xs_transient_touch_mask(dev, 1u << quarter);
}

/* A descriptor scan has no command allocator to pin its mirrors. The
 * previous quarter fence may already be complete, but another allocation
 * can wrap the ring before this scan even finishes. Bridge that interval
 * to xs_device_prepare_transient_signal(), which installs the new fence
 * under the same lock. Shared readers all publish the same sequence. */
static void xs_stage_hold_for_submit(struct xs_device *dev, UINT64 offset, UINT64 size, struct xs_mirror_spill *spill)
{
    UINT64 signal = dev->transient_fence_seq + 1;
    UINT32 i, end;

    if (spill)
    {
        __atomic_store_n(&spill->pending_signal, signal, __ATOMIC_RELAXED);
        return;
    }

    end = (offset + size + 65535) >> 16;
    for (i = offset >> 16; i < end; ++i)
    {
        UINT64 *pending = &dev->mirror_map->pending_signal[i];
        if (__atomic_load_n(pending, __ATOMIC_RELAXED) != signal)
            __atomic_store_n(pending, signal, __ATOMIC_RELAXED);
    }
}

ID3D12Fence *xs_device_prepare_transient_signal(struct xs_device *dev, UINT64 *value)
{
    UINT32 dirty, qi;
    ID3D12Fence *fence = NULL;

    xs_stage_lock(dev);
    if (dev->transient_fence && (dirty = __atomic_exchange_n(&dev->transient_q_dirty, 0, __ATOMIC_RELAXED)))
    {
        *value = ++dev->transient_fence_seq;
        for (qi = 0; qi < 4; ++qi)
            if (dirty & (1u << qi))
                dev->transient_q_fence[qi] = *value;
        fence = dev->transient_fence;
        ID3D12Fence_AddRef(fence);
    }
    xs_stage_unlock(dev);
    return fence;
}

void xs_device_mark_transient_submitted(struct xs_device *dev, ID3D12CommandQueue *host_queue)
{
    ID3D12Fence *fence;
    UINT64 value;

    if (!dev || !host_queue) return;
    fence = xs_device_prepare_transient_signal(dev, &value);
    if (fence)
    {
        ID3D12CommandQueue_Signal(host_queue, fence, value);
        ID3D12Fence_Release(fence);
    }
}

/* [stage-shared-begin] Table of the mirror slots (see "Mirror slots" below) and the ring allocator. */

static inline UINT32 xs_stage_bucket(UINT64 key_va, UINT32 size, UINT32 bits)
{
    return (UINT32)(((key_va ^ ((UINT64)size << 40)) * 0x9e3779b97f4a7c15ull) >> (64u - bits));
}

/* dev->stage_lock held. Entries that can be found here are always live: xs_stage_drop_quarter_locked() unlinks them
 * before their ring quarter is used again. */
static UINT32 xs_stage_find_locked(struct xs_device *dev, UINT64 key_va, const BYTE *src, UINT32 size)
{
    UINT32 e;
    if (!dev->stage_heads) return 0;
    for (e = dev->stage_heads[xs_stage_bucket(key_va, size, dev->stage_hash_bits)]; e; e = dev->stage_ents[e].hash_next)
    {
        const struct xs_stage_ent *s = &dev->stage_ents[e];
        if (s->key_va == key_va && s->size == size && s->src == src) return e;
    }
    return 0;
}

/* dev->stage_lock held. Returns 0 when no entry can be had. */
static UINT32 xs_stage_insert_locked(struct xs_device *dev, UINT64 key_va, const BYTE *src, UINT32 size,
        UINT64 ring_off, UINT32 quarter, UINT32 q_gen)
{
    struct xs_stage_ent *s;
    UINT32 e, b;

    if (!dev->stage_ents)
    {
        UINT32 bits = XS_STAGE_MIN_BITS, *heads;
        struct xs_stage_ent *ents;

        /* Reserve one entry per minimum-sized ring allocation, plus the
         * null index. Round up for spills and retain the old minimum for
         * small rings. Fix the bucket count here so a busy recording
         * never needs to rehash the live mirrors under stage_lock. */
        while ((1ull << bits) <= dev->transient_size / XS_STAGE_ALIGNMENT) ++bits;
        heads = VirtualAlloc(NULL, sizeof(*heads) << bits, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        ents = VirtualAlloc(NULL, sizeof(*ents) << bits, MEM_RESERVE, PAGE_READWRITE);
        if (!heads || !ents)
        {
            if (heads) VirtualFree(heads, 0, MEM_RELEASE);
            if (ents) VirtualFree(ents, 0, MEM_RELEASE);
            return 0;
        }
        dev->stage_heads = heads;
        dev->stage_hash_bits = bits;
        dev->stage_ents = ents;
        dev->stage_ent_count = 1; /* index 0 ends the chains */
        dev->stage_ent_commit = 0;
        dev->stage_free = 0;
    }
    if ((e = dev->stage_free))
        dev->stage_free = dev->stage_ents[e].hash_next;
    else
    {
        if (dev->stage_ent_count >= (1u << dev->stage_hash_bits)) return 0;
        if (dev->stage_ent_count >= dev->stage_ent_commit)
        {
            if (!VirtualAlloc(dev->stage_ents + dev->stage_ent_commit, 4096 * sizeof(*dev->stage_ents),
                    MEM_COMMIT, PAGE_READWRITE))
                return 0;
            dev->stage_ent_commit += 4096;
        }
        e = dev->stage_ent_count++;
    }
    s = &dev->stage_ents[e];
    memset(s, 0, sizeof(*s));
    s->key_va = key_va;
    s->src = src;
    s->size = size;
    s->ring_off = ring_off;
    s->quarter = quarter;
    s->q_gen = q_gen;
    b = xs_stage_bucket(key_va, size, dev->stage_hash_bits);
    s->hash_next = dev->stage_heads[b];
    dev->stage_heads[b] = e;
    s->q_next = dev->stage_q_head[quarter];
    dev->stage_q_head[quarter] = e;
    return e;
}

static bool xs_mirror_fully_reserved(const struct xs_device *dev, UINT64 off, UINT32 size)
{
    UINT32 i = off >> 16, end = (off + size + 65535) >> 16;
    for (; i < end; ++i) if (!dev->mirror_map->reserved[i]) return false;
    return true;
}

static void xs_pin_transient_range(struct xs_cmd_alloc *alloc, UINT64 offset, UINT64 size)
{
    UINT32 i = offset >> 16, end = (offset + size + 65535) >> 16;
    struct xs_mirror_pages *map;

    if (!alloc || !(map = alloc->dev->mirror_map)) return;
    for (; i < end; ++i)
    {
        UINT64 bit = (UINT64)1 << (i % 64);
        UINT64 *word = &alloc->mirror_pages[i / 64];
        if (!(__atomic_load_n(word, __ATOMIC_RELAXED) & bit)
                && !(__atomic_fetch_or(word, bit, __ATOMIC_RELAXED) & bit))
            InterlockedIncrement(&map->users[i]);
    }
}

static bool xs_snapshot_live(const struct xs_cmd_list *cl, const struct xs_stg_rec *r)
{
    UINT32 i, end;

    if (__atomic_load_n(&cl->dev->transient_q_gen[r->quarter], __ATOMIC_RELAXED) == r->q_gen) return true;
    if (!cl->alloc || !cl->dev->mirror_map) return false;
    end = (r->ring_off + r->copy_sz + 65535) >> 16;
    for (i = r->ring_off >> 16; i < end; ++i)
        if (!(__atomic_load_n(&cl->alloc->mirror_pages[i / 64], __ATOMIC_RELAXED) & ((UINT64)1 << (i % 64))))
            return false;
    return true;
}

/* Under stage_lock, recycle only the slots no recording still owns. */
static void xs_stage_drop_quarter_locked(struct xs_device *dev, UINT32 q)
{
    UINT32 e, next, retained = 0;

    InterlockedIncrement(&dev->stage_n_recycle);
    for (e = dev->stage_q_head[q]; e; e = next)
    {
        struct xs_stage_ent *s = &dev->stage_ents[e];
        UINT32 *link = &dev->stage_heads[xs_stage_bucket(s->key_va, s->size, dev->stage_hash_bits)];
        next = s->q_next;
        if (dev->mirror_map && (s->spill
                ? s->spill->users || s->spill->pending_signal > dev->transient_fence_seq
                    || (s->sync_epoch && s->sync_epoch > xs_device_gpu_safe_epoch(dev))
                    || (s->gpu_copy_batch && dev->stage_gpu_copy_batch == s->gpu_copy_batch)
                : xs_mirror_fully_reserved(dev, s->ring_off, s->size)))
        {
            s->q_next = retained;
            retained = e;
            continue;
        }
        while (*link && *link != e) link = &dev->stage_ents[*link].hash_next;
        if (*link == e) *link = s->hash_next;
        if (s->spill) s->spill->occupied = false;
        memset(s, 0, sizeof(*s)); /* q_gen 0 is never a live generation: notes in command lists see the entry gone */
        s->hash_next = dev->stage_free;
        dev->stage_free = e;
    }
    dev->stage_q_head[q] = retained;
}

static bool transient_alloc_locked(struct xs_device *dev, UINT64 alloc_sz,
        UINT64 *out_off, UINT32 *out_q, UINT32 *out_q_gen)
{
    UINT64 q_sz = dev->transient_size >> 2;
    UINT searched = 0;

    if (!alloc_sz || alloc_sz > q_sz - 4096) return false;

    for (;;)
    {
        UINT32 cur_q = (UINT32)(dev->transient_head / q_sz);
        UINT64 q_end;
        if (cur_q >= 4) cur_q = 0;
        q_end = (UINT64)(cur_q + 1) * q_sz;
        if (dev->mirror_map)
        {
            while (dev->transient_head + alloc_sz < q_end)
            {
                UINT32 page = dev->transient_head >> 16;
                UINT32 end = (dev->transient_head + alloc_sz + 65535) >> 16;
                while (page < end && !dev->mirror_map->reserved[page]) ++page;
                if (page == end) break;
                if (((UINT64)page + 1) * 65536 >= q_end) break;
                dev->transient_head = ((UINT64)page + 1) * 65536;
            }
        }
        /* '<', not '<=': the head must stay inside the quarter it was recycled for. An allocation ending exactly on
         * the boundary would leave the head in the next quarter, and the next allocation would be made there with
         * neither the wait for the GPU nor the new generation that tells cached slots their bytes are gone. */
        if (dev->transient_head + alloc_sz < q_end
                && (!dev->mirror_map || !dev->mirror_map->reserved[(dev->transient_head + alloc_sz - 1) >> 16]))
        {
            *out_off = dev->transient_head;
            dev->transient_head += alloc_sz;
            xs_transient_touch(dev, cur_q);
            *out_q = cur_q;
            *out_q_gen = dev->transient_q_gen[cur_q];
            return true;
        }
        {
            UINT32 next_q = (cur_q + 1u) & 3u;
            UINT64 need = dev->transient_q_fence[next_q];

            if (dev->transient_writes[next_q])
            {
                LONG64 ft0 = xs_ft_now();
                SleepConditionVariableSRW(&dev->transient_write_idle, &dev->stage_lock, INFINITE, 0);
                xs_ft_add(XS_FT_TRANSIENT_WAIT, ft0);
                continue;
            }
            /* An incomplete submission is another form of ring pressure.
             * Use overflow storage until its bytes are safe to recycle. */
            if (need && (!dev->transient_fence || ID3D12Fence_GetCompletedValue(dev->transient_fence) < need))
                return false;
            if (dev->mirror_map)
            {
                UINT32 pages = q_sz >> 16, p;

                if (searched++ == 4) return false;
                for (p = next_q * pages; p < (next_q + 1) * pages; ++p)
                    dev->mirror_map->reserved[p] = ReadAcquire(&dev->mirror_map->users[p])
                            || dev->mirror_map->pending_signal[p] > dev->transient_fence_seq;
            }
            dev->transient_head = next_q ? (UINT64)next_q * q_sz : XS_STAGE_MAX_BYTES;
            {
                /* one atomic store: xs_stage_mirror() reads the generation without the lock */
                UINT32 gen = dev->transient_q_gen[next_q] + 1u;
                __atomic_store_n(&dev->transient_q_gen[next_q], gen ? gen : 1u, __ATOMIC_RELAXED);
            }
            xs_stage_drop_quarter_locked(dev, next_q);
            dev->transient_q_fence[next_q] = 0;
            if (next_q == 0 && ++dev->transient_wrap_gen == 0) dev->transient_wrap_gen = 1;
        }
    }
}
/* [stage-shared-end] */

ID3D12Resource *xs_stage_cpu_bytes(struct xs_cmd_list *cl, const void *src, UINT size, UINT *offset)
{
    struct xs_device *dev = cl->dev;
    UINT64 alloc_sz = ((UINT64)size + 255) & ~255ull, dst_off, va;
    UINT32 q = 0, q_gen = 0;
    ID3D12Resource *buffer;
    BYTE *dst;

    if (!src || !size) return NULL;
    xs_stage_lock(dev);
    if (ensure_transient_ring_locked(dev) && transient_alloc_locked(dev, alloc_sz, &dst_off, &q, &q_gen))
    {
        xs_pin_transient_range(cl->alloc, dst_off, alloc_sz);
        memcpy(dev->transient_ptr + dst_off, src, size);
        *offset = dst_off;
        xs_stage_unlock(dev);
        return dev->transient_buf;
    }
    xs_stage_unlock(dev);

    if (!cl->alloc || !(dst = xs_cmd_alloc_indirect_upload(cl->alloc, size, 0, &va, &buffer, offset))) return NULL;
    memcpy(dst, src, size);
    return buffer;
}


bool xs_stage_check_mode(void)
{
    static int on = -1;
    if (on < 0) on = XS_GETENV("XS_STAGE_CHECK") ? 1 : 0;
    return on;
}
/* Record-time snapshots are refreshed when the title hands the lists over (XS_STAGE_REFRESH=0 disables). The console
 * GPU reads such memory when the list executes, and the title may write it after recording a list that reads it:
 * observed, last frame's constants in some of the lists recorded on worker threads (a G-buffer pass whose geometry
 * no longer matched the depth prepass, 2026-12-07). */
bool xs_stage_refresh_enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *option = XS_GETENV("XS_STAGE_REFRESH");
        on = !option || strcmp(option, "0");
    }
    return on;
}

static inline struct xs_h128 xs_stage_snapshot_key(struct xs_h128 hash, UINT64 avail, UINT64 size);
static bool xs_hash128_guarded(void *dst, const void *src, UINT64 len, struct xs_h128 *out);

static void xs_stage_note(struct xs_cmd_list *cl, UINT64 ring_off, const void *src, UINT64 size, UINT64 key_va, UINT64 copy_sz,
        UINT32 quarter, UINT32 q_gen, struct xs_h128 hash, BYTE *overflow)
{
    struct xs_stg_rec *r;
    UINT32 i, recent;
    if (!cl || !size || (!xs_stage_check_mode() && !xs_stage_refresh_enabled())) return;
    recent = cl->stg_count > 16 ? cl->stg_count - 16 : 0;
    for (i = cl->stg_count; i > recent; --i)
    {
        r = &cl->stg[i - 1];
        if (r->ring_off == ring_off && r->q_gen == q_gen && r->src == src && r->size == (UINT32)size)
            return;
    }
    if (cl->stg_count == cl->stg_cap)
    {
        UINT32 nc = cl->stg_cap ? cl->stg_cap * 2 : 256;
        struct xs_stg_rec *n = cl->stg ? HeapReAlloc(GetProcessHeap(), 0, cl->stg, nc * sizeof(*n)) : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*n));
        if (!n) return;
        cl->stg = n; cl->stg_cap = nc;
    }
    r = &cl->stg[cl->stg_count++];
    r->ring_off = ring_off;
    r->key_va = key_va;
    r->hash_lo = hash.lo;
    r->hash_hi = hash.hi;
    r->src = src;
    r->size = (UINT32)size;
    r->copy_sz = (UINT32)copy_sz;
    r->overflow = overflow;
    r->quarter = quarter;
    r->q_gen = q_gen;
}

/* Copy title memory over a snapshot (write-only into WC transient memory). False: the memory went away. */
static bool xs_stage_copy_guarded(BYTE *dst, const void *src, UINT32 size)
{
    volatile bool ok = true;
    __TRY
    {
        memcpy(dst, src, size);
    }
    __EXCEPT_PAGE_FAULT
    {
        ok = false;
    }
    __ENDTRY
    return ok;
}

/* At ExecuteCommandLists: bring the record-time snapshots of these lists up to date with title memory.
 * Compare cached guest RAM via 128-bit hash instead of reading back from write-combined transient_ptr! */
/* A readable prefix says nothing about the bytes beyond the first
 * inaccessible page. Gather disjoint runs from the same reservation,
 * allocating a zero-filled image only when there is a readable suffix.
 * Never follow an invalid descriptor into an unrelated allocation. */
static BYTE *xs_stage_gather(const BYTE *src, UINT32 size, UINT32 prefix)
{
    MEMORY_BASIC_INFORMATION mbi;
    const void *base;
    UINT32 off = prefix;
    BYTE *image = NULL;

    if (size - off <= 4096 - (((UINT_PTR)src + off) & 4095)
            || (UINT_PTR)src > UINTPTR_MAX - size
            || !VirtualQuery(src, &mbi, sizeof(mbi)) || !(base = mbi.AllocationBase))
        return NULL;

    while (off < size)
    {
        UINT_PTR address = (UINT_PTR)src + off, end;
        UINT32 len;

        if (off && (!VirtualQuery((const void *)address, &mbi, sizeof(mbi))
                || mbi.AllocationBase != base)) break;
        end = (UINT_PTR)mbi.BaseAddress + mbi.RegionSize;
        if (end <= address) break;
        len = min(end - address, size - off);
        if (xs_region_readable(&mbi))
        {
            if (!image)
            {
                if (!(image = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size))) return NULL;
                if (prefix && !xs_stage_copy_guarded(image, src, prefix)) goto failed;
            }
            if (!xs_stage_copy_guarded(image + off, src + off, len)) goto failed;
        }
        off += len;
    }
    return image;

failed:
    HeapFree(GetProcessHeap(), 0, image);
    return NULL;
}

static bool xs_stage_sample_snapshot(const struct xs_stg_rec *r, struct xs_h128 *hash, BYTE **image)
{
    UINT64 avail = xs_mirror_readable_bytes_at(r->src, r->size, NULL);

    *image = NULL;
    if (avail == r->size)
    {
        if (hash && !xs_hash128_guarded(NULL, r->src, r->size, hash)) return false;
    }
    else
    {
        if (!(*image = xs_stage_gather(r->src, r->size, avail)))
        {
            if (!avail || !(*image = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, r->size))) return false;
            if (!xs_stage_copy_guarded(*image, r->src, avail))
            {
                HeapFree(GetProcessHeap(), 0, *image);
                return false;
            }
        }
        if (hash) *hash = xs_hash128(NULL, *image, r->size);
    }
    if (hash) *hash = xs_stage_snapshot_key(*hash, r->size, r->copy_sz);
    return true;
}

/* A snapshot may have been refreshed through another list sharing its
 * bytes. Only the live cache entry still certifies the recorded hash. */
static bool xs_stage_refresh_snapshot(struct xs_device *dev, const struct xs_cmd_list *cl,
        const struct xs_stg_rec *r, const BYTE *source, const struct xs_h128 *hash)
{
    UINT32 slot, w;
    bool stored = false;

    /* Overflow bytes have no shared cache entry to certify them. The
     * recording itself must stay immutable across queue submissions. */
    if (r->overflow)
    {
        xs_stage_lock(dev);
        stored = xs_stage_copy_guarded(r->overflow, source, r->size);
        xs_stage_unlock(dev);
        return stored;
    }

    slot = (UINT32)((((r->key_va >> 6) ^ (r->key_va >> 16) ^ (r->copy_sz >> 4))
            & ((XS_STAGE_CACHE_SIZE / 4u) - 1u)) * 4u);
    if (hash->lo == r->hash_lo && hash->hi == r->hash_hi)
    {
        xs_stage_read_lock(dev);
        for (w = 0; w < 4u; ++w)
        {
            const struct xs_stage_cache_entry *ce = &dev->stage_cache[slot + w];
            if (ce->host_va == dev->transient_gpu_va + r->ring_off && ce->quarter == r->quarter
                    && ce->wrap_gen == r->q_gen && ce->hash_lo == hash->lo && ce->hash_hi == hash->hi)
                break;
        }
        ReleaseSRWLockShared(&dev->stage_lock);
        if (w != 4u) return false;
    }

    xs_stage_lock(dev);
    if (xs_snapshot_live(cl, r))
    {
        /* Even a faulting copy may have overwritten part of the slot. */
        for (w = 0; w < 4u; ++w)
        {
            struct xs_stage_cache_entry *ce = &dev->stage_cache[slot + w];
            if (ce->host_va == dev->transient_gpu_va + r->ring_off) ce->quarter = 4;
        }
        stored = xs_stage_copy_guarded(dev->transient_ptr + r->ring_off, source, r->size);
        xs_transient_touch(dev, r->quarter);
    }
    xs_stage_unlock(dev);
    return stored;
}

void xs_stage_refresh_snapshots(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count)
{
    LONG refreshed = 0;
    UINT i, j;
    UINT64 seen_off[32];
    UINT32 seen_gen[32], seen_n = 0;

    if (!dev || !lists || !xs_stage_refresh_enabled() || !dev->transient_ptr) return;
    for (i = 0; i < count; ++i)
    {
        const struct xs_cmd_list *cl = lists[i];
        if (!cl) continue;
        for (j = 0; j < cl->stg_count; ++j)
        {
            const struct xs_stg_rec *r = &cl->stg[j];
            struct xs_h128 cur_hash;
            UINT32 s;
            bool already = false;
            BYTE *image;

            if (!r->overflow && (r->quarter >= 4 || !xs_snapshot_live(cl, r))) continue;
            for (s = 0; s < seen_n; ++s)
                if (seen_off[s] == r->ring_off && seen_gen[s] == r->q_gen) { already = true; break; }
            if (already) continue;
            if (seen_n < ARRAY_SIZE(seen_off))
            {
                seen_off[seen_n] = r->ring_off;
                seen_gen[seen_n] = r->q_gen;
                ++seen_n;
            }
            if (!xs_stage_sample_snapshot(r, r->overflow ? NULL : &cur_hash, &image)) continue;
            if (xs_stage_refresh_snapshot(dev, cl, r, image ? image : r->src, r->overflow ? NULL : &cur_hash))
                ++refreshed;
            if (image) HeapFree(GetProcessHeap(), 0, image);
        }
    }
    if (refreshed) InterlockedExchangeAdd(&dev->stage_n_refresh, refreshed);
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
            if (readable_bytes_at(r->src, r->size) >= r->size
                    && memcmp(r->overflow ? r->overflow : dev->transient_ptr + r->ring_off, r->src, r->size))
            {
                InterlockedIncrement64(&n_diff);
                InterlockedAdd64(&b_diff, r->size);
            }
        }
    }
    if (n_total && InterlockedIncrement(&n_log) % 200 == 1)
        WARN("STAGE_CHECK snapshots=%I64d changed_before_submit=%I64d (%I64d KiB)\n", n_total, n_diff, b_diff >> 10);
}

/* [stage-shared-begin] Staging of raw title memory: a snapshot per call (addresses that are baked into a host list),
 * and the mirror slots (descriptor heap slots). */
static D3D12_GPU_VIRTUAL_ADDRESS xs_stage_mirror_for_list(struct xs_device *dev, struct xs_cmd_list *cl,
        D3D12_GPU_VIRTUAL_ADDRESS key_va, const void *src_ptr, UINT64 byte_size);
static D3D12_GPU_VIRTUAL_ADDRESS xs_stage_va_to_transient_ring_i(struct xs_device *dev, struct xs_cmd_list *cl,
        D3D12_GPU_VIRTUAL_ADDRESS key_va, const void *src_ptr, UINT64 byte_size);
static inline LONG64 xs_stage_timing_begin(void)
{
    static __thread struct xs_ft_sampler timing;

    return xs_ft_sample_begin(XS_FT_STAGE, &timing);
}

static D3D12_GPU_VIRTUAL_ADDRESS xs_stage_va_to_transient_ring(struct xs_device *dev, struct xs_cmd_list *cl,
        D3D12_GPU_VIRTUAL_ADDRESS key_va, const void *src_ptr, UINT64 byte_size)
{
    LONG64 ft0 = xs_stage_timing_begin();
    D3D12_GPU_VIRTUAL_ADDRESS r = xs_stage_va_to_transient_ring_i(dev, cl, key_va, src_ptr, byte_size);
    xs_ft_sample_end(XS_FT_STAGE, ft0);
    return r;
}

#define XS_STAGE_LARGE_SNAPSHOT (256u * 1024u)

static inline struct xs_h128 xs_stage_snapshot_key(struct xs_h128 hash, UINT64 avail, UINT64 size)
{
    hash.lo ^= avail * 0x517cc1b727220a95ull;
    hash.hi ^= size * 0x9e3779b97f4a7c15ull;
    return hash;
}

static D3D12_GPU_VIRTUAL_ADDRESS xs_stage_va_to_transient_ring_i(struct xs_device *dev, struct xs_cmd_list *cl,
        D3D12_GPU_VIRTUAL_ADDRESS key_va, const void *src_ptr, UINT64 byte_size)
{
    UINT64 copy_sz, avail, alloc_sz, dst_off = 0;
    struct xs_h128 hash = {0};
    UINT32 cache_slot, q = 0, q_gen = 0;
    bool large, hashed = false;

    copy_sz = byte_size ? byte_size : 65536;
    copy_sz = min(copy_sz, XS_STAGE_MAX_BYTES);
    large = copy_sz >= XS_STAGE_LARGE_SNAPSHOT;
    cache_slot = (UINT32)((((key_va >> 6) ^ (key_va >> 16) ^ (copy_sz >> 4)) & ((XS_STAGE_CACHE_SIZE / 4u) - 1u)) * 4u);

    /* XS_STAGE_FAST=1 (experiment, OFF by default): reuse the snapshot of a range that was already hashed since the
     * last submission, skipping the VirtualQuery and the hash. NOT safe in general: a title may bind a buffer first
     * and fill it afterwards (the console GPU reads the memory when the list executes), and the snapshot taken at the
     * bind is then stale at the draw. scen382 ran with it: 98 % of binds were served from it, compute queues ran for
     * 9 s, the frame showed garbage and the GPU faulted. Kept only to measure what an exact scheme could save. */
    {
        static int s_fast = -1;
        LONG epoch = dev->stage_epoch;
        UINT32 w;
        if (s_fast < 0) s_fast = XS_GETENV("XS_STAGE_FAST") ? 1 : 0;
        if (s_fast)
        {
            xs_stage_lock(dev);
            for (w = 0; dev->transient_ptr && w < 4u; ++w)
            {
                struct xs_stage_cache_entry *ce = &dev->stage_cache[cache_slot + w];
                if (ce->epoch == epoch && ce->xbox_va == key_va && ce->byte_size == copy_sz
                        && ce->quarter < 4 && ce->wrap_gen == dev->transient_q_gen[ce->quarter])
                {
                    D3D12_GPU_VIRTUAL_ADDRESS hit_va = ce->host_va;
                    if (cl) xs_pin_transient_range(cl->alloc, hit_va - dev->transient_gpu_va, copy_sz);
                    else xs_stage_hold_for_submit(dev, hit_va - dev->transient_gpu_va, copy_sz, NULL);
                    xs_transient_touch(dev, ce->quarter);
                    xs_stage_unlock(dev);
                    InterlockedIncrement(&dev->stage_hits_fast);
                    return hit_va;
                }
            }
            xs_stage_unlock(dev);
        }
    }

    avail = readable_bytes_at(src_ptr, copy_sz);
    /* A prefix snapshot cannot track a hole which becomes readable
     * before ExecuteCommandLists. Use the list's pinned mirror instead. */
    if (avail != copy_sz) return xs_stage_mirror_for_list(dev, cl, key_va, src_ptr, copy_sz);

    if (!large)
    {
        if (!xs_hash128_guarded(NULL, src_ptr, avail, &hash))
            return xs_stage_mirror_for_list(dev, cl, key_va, src_ptr, copy_sz);
        hash = xs_stage_snapshot_key(hash, avail, copy_sz);
        hashed = true;
    }

    xs_stage_lock(dev);
    if (!ensure_transient_ring_locked(dev))
    {
        xs_stage_unlock(dev);
        return dev->m_NullConstantBufferAddress ? dev->m_NullConstantBufferAddress : 0;
    }
    if (large)
    {
        UINT32 w;

        /* There is no reason to read a new source twice. Compare its hash
         * before allocation only when the address and extent may hit. */
        for (w = 0; w < 4u; ++w)
        {
            const struct xs_stage_cache_entry *ce = &dev->stage_cache[cache_slot + w];

            if (ce->xbox_va != key_va || ce->byte_size != copy_sz || ce->quarter >= 4
                    || ce->wrap_gen != dev->transient_q_gen[ce->quarter]) continue;
            xs_stage_unlock(dev);
            if ((hashed = xs_hash128_guarded(NULL, src_ptr, avail, &hash)))
                hash = xs_stage_snapshot_key(hash, avail, copy_sz);
            xs_stage_lock(dev);
            break;
        }
    }
    if (hashed)
    {
        UINT32 w;
        for (w = 0; w < 4u; ++w)
        {
            struct xs_stage_cache_entry *ce = &dev->stage_cache[cache_slot + w];
            if (ce->quarter < 4 && ce->wrap_gen == dev->transient_q_gen[ce->quarter]
                    && ce->xbox_va == key_va && ce->byte_size == copy_sz
                    && ce->hash_lo == hash.lo && ce->hash_hi == hash.hi)
            {
                D3D12_GPU_VIRTUAL_ADDRESS hit_va = ce->host_va;
                UINT32 hit_quarter = ce->quarter, hit_gen = ce->wrap_gen;
                if (cl) xs_pin_transient_range(cl->alloc, hit_va - dev->transient_gpu_va, copy_sz);
                else xs_stage_hold_for_submit(dev, hit_va - dev->transient_gpu_va, copy_sz, NULL);
                xs_transient_touch(dev, ce->quarter);
                ce->epoch = dev->stage_epoch;
                xs_stage_unlock(dev);
                InterlockedIncrement(&dev->stage_hits_hash);
                xs_stage_note(cl, hit_va - dev->transient_gpu_va, src_ptr, avail, key_va, copy_sz, hit_quarter, hit_gen, hash, NULL);
                return hit_va;
            }
        }
    }
    alloc_sz = (copy_sz + 255ull) & ~255ull;
    if (alloc_sz >= XS_STAGE_LARGE_SNAPSHOT)
    {
        static LONG s_big_cnt = 0;
        LONG n = InterlockedIncrement(&s_big_cnt);
        if (n <= 20 || (n % 500 == 0))
            WARN("TRANSIENT_BIG #%ld va=%#I64x sz=%I64u avail=%I64u head=%I64uMB\n",
                    (long)n, key_va, alloc_sz, avail, dev->transient_head >> 20);
    }
    if (!transient_alloc_locked(dev, alloc_sz, &dst_off, &q, &q_gen))
    {
        BYTE *dst;
        UINT64 va;

        /* A snapshot belongs to one recording, unlike a shared mirror.
         * Keep its overflow space on that allocator and still refresh it
         * when the guest hands the list to the queue. */
        xs_stage_unlock(dev);
        if (!cl || !cl->alloc || !(dst = xs_cmd_alloc_indirect_upload(cl->alloc, alloc_sz, 0, &va, NULL, NULL)))
            return 0;
        if (!xs_hash128_guarded(dst, src_ptr, avail, &hash))
        {
            memset(dst, 0, alloc_sz);
            InterlockedIncrement(&dev->stage_n_fault);
            return va;
        }
        if (avail < copy_sz) memset(dst + avail, 0, copy_sz - avail);
        xs_stage_note(cl, va - dev->transient_gpu_va, src_ptr, avail, key_va, copy_sz, 4, 0,
                xs_stage_snapshot_key(hash, avail, copy_sz), dst);
        return va;
    }
    if (avail > alloc_sz) avail = alloc_sz;
    if (cl) xs_pin_transient_range(cl->alloc, dst_off, alloc_sz);
    else xs_stage_hold_for_submit(dev, dst_off, alloc_sz, NULL);
    {
        BYTE *dst = dev->transient_ptr + dst_off;
        bool copied;

        /* On a miss publish the hash of the actual copy. The guest may
         * have rewritten or unmapped the source since the lookup. Large
         * copies can drop the lock while a writer pin prevents wrap. */
        if (large)
        {
            ++dev->transient_writes[q];
            xs_stage_unlock(dev);
        }
        copied = xs_hash128_guarded(dst, src_ptr, avail, &hash);
        if (!copied) memset(dst, 0, (SIZE_T)alloc_sz);
        else if (avail < copy_sz && copy_sz <= alloc_sz)
            memset(dst + avail, 0, (SIZE_T)(copy_sz - avail));
        if (large)
        {
            xs_stage_lock(dev);
            xs_transient_touch(dev, q);
            if (!--dev->transient_writes[q]) WakeAllConditionVariable(&dev->transient_write_idle);
        }
        if (!copied)
        {
            InterlockedIncrement(&dev->stage_n_fault);
            xs_stage_unlock(dev);
            return dev->transient_gpu_va + dst_off;
        }
        hash = xs_stage_snapshot_key(hash, avail, copy_sz);
    }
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
            ce->hash_lo = hash.lo;
            ce->hash_hi = hash.hi;
            ce->host_va = out_va;
            ce->wrap_gen = q_gen;
            ce->quarter = q;
            ce->epoch = dev->stage_epoch;
        }
        xs_stage_unlock(dev);
        InterlockedIncrement(&dev->stage_misses);
        __atomic_fetch_add(&dev->stage_miss_bytes, (LONG64)alloc_sz, __ATOMIC_SEQ_CST);
        xs_stage_note(cl, dst_off, src_ptr, avail, key_va, copy_sz, q, q_gen, hash, NULL);
        return out_va;
    }
}

/* ---- Mirror slots ------------------------------------------------------------------------------------------------
 * A descriptor heap slot that points at title memory is staged again at every table bind that covers it, and nearly
 * all of those binds find the bytes unchanged. Instead of a snapshot chosen by content at every bind, such a range
 * gets one slot chosen by (address, size): its host address is stable, every list that binds the range gets the
 * same one and notes it (struct xs_stage_ref), and a repeated bind inside one list is answered from that note
 * without a lock and without a look at the memory. When lists are given to a queue, xs_stage_sync_lists() brings
 * every slot they noted up to date in place, once per call however many lists and binds use it: compare by hash,
 * copy when different. That is also what the console does: a bind stores the address, the GPU reads the memory when
 * the list runs.
 * A list pins each noted slot until the allocator is reset or released. A wrap may retain slots from several
 * generations. A reference cached outside the list has to acquire its own pin before another recording can use it.
 * Title memory is read under a page fault guard (the title unmaps pages while their addresses are still bound), and
 * the compare is done without the device lock.
 * XS_STAGE_LEGACY=1 turns all of this off: descriptor heap slots get a snapshot per bind as before. */

__thread struct xs_stage_context xs_stage_context;

/* A recording thread often binds the same mirror ranges on successive
 * command lists. The references contain no ownership of an entry or device. */
static __thread struct
{
    UINT64 device_id;
    struct xs_stage_ref refs[4096][4];
    UINT8 victim[4096];
} xs_stage_record_cache;

struct xs_stage_sync_stats
{
    LONG shared, created, same, copied, pending, stale, fault;
    LONG64 bytes;
    bool queued_copy;
};

/* One watch pass can dispatch multiple heap scans. Helpers share only
 * completed large mirrors, for which a second comparison can cost more
 * than the rest of the page scan. Entries are immutable until all callbacks
 * have joined. A collision or concurrent fill follows the normal path. */
struct xs_stage_watch_entry
{
    struct xs_stage_ref ref;
    struct gameos_read_epoch epoch;
    UINT32 gen;
};

#define XS_STAGE_WATCH_BITS 7u
#define XS_STAGE_SHARE_MIN_BYTES 8192u
enum xs_stage_watch_state { XS_STAGE_EMPTY, XS_STAGE_FILLING, XS_STAGE_READY };

struct xs_stage_watch_group
{
    BYTE state[1u << XS_STAGE_WATCH_BITS];
    struct xs_stage_watch_entry entries[1u << XS_STAGE_WATCH_BITS];
};

struct xs_stage_watch_cache
{
    struct xs_device *device;
    struct xs_stage_sync_stats stats;
    struct xs_stage_watch_group *group;
    UINT32 pass_gen;
    struct xs_stage_watch_entry entries[4096];
    UINT64 lookup_hint; /* low VA bits and next mirror entry */
};

static bool xs_stage_legacy(void)
{
    static int legacy = -1;
    if (legacy < 0)
    {
        const char *e = XS_GETENV("XS_STAGE_LEGACY");
        legacy = (e && e[0] && strcmp(e, "0")) ? 1 : 0;
    }
    return legacy != 0;
}

/* The notes of one command list, found by (address, source, size) through an open addressing table. Only the
 * thread that records the list touches them until the list is given to a queue. */
static inline UINT32 xs_sref_slot(UINT64 key_va, UINT32 size)
{
    return (UINT32)(((key_va ^ ((UINT64)size << 40)) * 0x9e3779b97f4a7c15ull) >> 32);
}

static struct xs_stage_ref *xs_cl_sref_find(const struct xs_cmd_list *cl, UINT64 key_va, const BYTE *src, UINT32 size)
{
    UINT32 mask, i, v;
    if (!cl->sref_count) return NULL;
    mask = cl->sref_idx_cap - 1u;
    for (i = xs_sref_slot(key_va, size) & mask; (v = cl->sref_idx[i]); i = (i + 1u) & mask)
    {
        struct xs_stage_ref *r = &cl->sref[v - 1u];
        if (r->key_va == key_va && r->size == size && r->src == src) return r;
    }
    return NULL;
}

/* A cached reference may outlive its recording. Validate the full entry
 * under the recycling lock before pinning it for a new allocator. */
static bool xs_mirror_pages_note(struct xs_cmd_alloc *a, const struct xs_stage_ref *r, bool locked)
{
    const struct xs_stage_ent *s;
    struct xs_device *dev;
    bool live;
    if (!a || !(dev = a->dev)->mirror_map) return false;
    if (!locked) xs_stage_read_lock(dev);
    s = dev->stage_ents + r->ent;
    live = s->key_va == r->key_va && s->src == r->src && s->size == r->size
            && s->quarter == r->quarter && s->q_gen == r->q_gen && s->ring_off == r->ring_off;
    if (live && s->spill)
    {
        struct xs_mirror_spill_ref *ref;
        AcquireSRWLockExclusive(&dev->mirror_map->spill_lock);
        for (ref = a->mirror_spills; ref && ref->spill != s->spill; ref = ref->next) ;
        if (!ref)
        {
            if ((ref = HeapAlloc(GetProcessHeap(), 0, sizeof(*ref))))
            {
                ref->spill = s->spill;
                ++ref->spill->users;
                ref->next = a->mirror_spills;
                a->mirror_spills = ref;
            }
            else live = false;
        }
        ReleaseSRWLockExclusive(&dev->mirror_map->spill_lock);
        if (!locked) ReleaseSRWLockShared(&dev->stage_lock);
        return live;
    }
    if (live) xs_pin_transient_range(a, r->ring_off, r->size);
    if (!locked) ReleaseSRWLockShared(&dev->stage_lock);
    return live;
}

void xs_mirror_pages_release(struct xs_device *dev, UINT64 mirror_pages[192],
        struct xs_mirror_spill_ref **mirror_spills)
{
    UINT i;
    if (!dev || !dev->mirror_map) return;
    xs_stage_read_lock(dev);
    AcquireSRWLockExclusive(&dev->mirror_map->spill_lock);
    while (mirror_spills && *mirror_spills)
    {
        struct xs_mirror_spill_ref *r = *mirror_spills;
        *mirror_spills = r->next;
        --r->spill->users;
        HeapFree(GetProcessHeap(), 0, r);
    }
    ReleaseSRWLockExclusive(&dev->mirror_map->spill_lock);
    for (i = 0; i < 192; ++i)
    {
        UINT64 mask = __atomic_exchange_n(&mirror_pages[i], 0, __ATOMIC_RELAXED);
        for (; mask; mask &= mask - 1) InterlockedDecrement(&dev->mirror_map->users[i * 64 + __builtin_ctzll(mask)]);
    }
    ReleaseSRWLockShared(&dev->stage_lock);
}

void xs_mirror_pages_handoff(struct xs_device *dev, struct xs_cmd_alloc *src,
        UINT64 dst_pages[192], struct xs_mirror_spill_ref **dst_spills)
{
    UINT i;
    if (!dev || !src || !dev->mirror_map) return;
    xs_stage_read_lock(dev);
    AcquireSRWLockExclusive(&dev->mirror_map->spill_lock);
    if (src->mirror_spills && dst_spills)
    {
        struct xs_mirror_spill_ref *tail = src->mirror_spills;
        while (tail->next) tail = tail->next;
        tail->next = *dst_spills;
        *dst_spills = src->mirror_spills;
        src->mirror_spills = NULL;
    }
    ReleaseSRWLockExclusive(&dev->mirror_map->spill_lock);
    for (i = 0; i < 192; ++i)
    {
        UINT64 mask = __atomic_exchange_n(&src->mirror_pages[i], 0, __ATOMIC_RELAXED);
        UINT64 dup = dst_pages[i] & mask;
        for (; dup; dup &= dup - 1) InterlockedDecrement(&dev->mirror_map->users[i * 64 + __builtin_ctzll(dup)]);
        dst_pages[i] |= mask;
    }
    ReleaseSRWLockShared(&dev->stage_lock);
}

void xs_mirror_pages_reset(struct xs_cmd_alloc *a)
{
    if (!a) return;
    xs_mirror_pages_release(a->dev, a->mirror_pages, &a->mirror_spills);
}

static bool xs_cl_sref_add(struct xs_cmd_list *cl, const struct xs_stage_ref *ref)
{
    UINT32 mask, i;

    if (cl->sref_count == cl->sref_cap)
    {
        UINT32 nc = cl->sref_cap ? cl->sref_cap * 2u : 256u;
        struct xs_stage_ref *n = cl->sref ? HeapReAlloc(GetProcessHeap(), 0, cl->sref, (SIZE_T)nc * sizeof(*n))
                : HeapAlloc(GetProcessHeap(), 0, (SIZE_T)nc * sizeof(*n));
        if (!n) return false;
        cl->sref = n;
        cl->sref_cap = nc;
    }
    if ((cl->sref_count + 1u) * 2u > cl->sref_idx_cap)
    {
        UINT32 nc = cl->sref_idx_cap ? cl->sref_idx_cap * 2u : 512u, k;
        UINT32 *n = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)nc * sizeof(*n));
        if (!n) return false;
        for (k = 0; k < cl->sref_count; ++k)
        {
            for (i = xs_sref_slot(cl->sref[k].key_va, cl->sref[k].size) & (nc - 1u); n[i]; i = (i + 1u) & (nc - 1u)) ;
            n[i] = k + 1u;
        }
        if (cl->sref_idx) HeapFree(GetProcessHeap(), 0, cl->sref_idx);
        cl->sref_idx = n;
        cl->sref_idx_cap = nc;
    }
    cl->sref[cl->sref_count] = *ref;
    mask = cl->sref_idx_cap - 1u;
    for (i = xs_sref_slot(ref->key_va, ref->size) & mask; cl->sref_idx[i]; i = (i + 1u) & mask) ;
    cl->sref_idx[i] = ++cl->sref_count;
    return true;
}

static bool xs_cl_sref_note(struct xs_cmd_list *cl, const struct xs_stage_ref *ref, bool locked)
{
    return xs_mirror_pages_note(cl->alloc, ref, locked) && xs_cl_sref_add(cl, ref);
}

/* A published inline view can use a different CPU alias or a clamped size.
 * Require the exact list note for the guest address and published extent. */
bool xs_stage_capture_view(struct xs_cmd_list *cl, UINT64 va, UINT32 size, UINT64 host_va,
        struct xs_stage_ref *ref, struct gameos_read_epoch *epoch)
{
    const struct xs_stage_ref *note = xs_cl_sref_find(cl, va, (const BYTE *)(UINT_PTR)va, size);

    if (!note || cl->dev->transient_gpu_va + note->ring_off != host_va) return false;
    if (epoch)
    {
        *epoch = (struct gameos_read_epoch){0};
        if (xs_mirror_readable_bytes_at(note->src, size, epoch) != size || !xs_read_epoch_current(epoch)) return false;
    }
    *ref = *note;
    return true;
}

bool xs_stage_reuse_view(struct xs_cmd_list *cl, const struct xs_stage_ref *ref)
{
    struct xs_device *dev = cl->dev;
    struct xs_stage_ref *note;

    note = xs_cl_sref_find(cl, ref->key_va, ref->src, ref->size);
    if (note)
    {
        if (note->ring_off != ref->ring_off) return false;
    }
    else
    {
        if (!xs_cl_sref_note(cl, ref, false)) return false;
        xs_transient_touch(dev, ref->quarter);
    }
    ++cl->sref_hits;
    return true;
}

/* The list starts a new recording: it binds nothing yet. */
void xs_cl_sref_reset(struct xs_cmd_list *cl)
{
    if (cl->sref_count && cl->sref_idx) memset(cl->sref_idx, 0, (SIZE_T)cl->sref_idx_cap * sizeof(*cl->sref_idx));
    if (cl->sref_hits && cl->dev) InterlockedExchangeAdd(&cl->dev->stage_n_memo, (LONG)cl->sref_hits);
    cl->sref_count = 0;
    cl->sref_hits = 0;
    memset(cl->noted_mirror_tables, 0, sizeof(cl->noted_mirror_tables));
}

/* A bundle is run inside cl: what the bundle bound is read when cl runs. */
void xs_cl_sref_merge(struct xs_cmd_list *cl, const struct xs_cmd_list *bundle)
{
    UINT32 j;
    for (j = 0; j < bundle->sref_count; ++j)
        if (!xs_cl_sref_find(cl, bundle->sref[j].key_va, bundle->sref[j].src, bundle->sref[j].size))
            xs_cl_sref_note(cl, &bundle->sref[j], false);
}

static inline UINT32 xs_stage_size(UINT64 byte_size)
{
    if (!byte_size) return 65536u;
    return min(byte_size, XS_STAGE_MAX_BYTES);
}

/* Hash (with dst: and copy) title memory that can go away during the read. False: it did, and *out is not set. */
static bool xs_hash128_guarded(void *dst, const void *src, UINT64 len, struct xs_h128 *out)
{
    volatile bool ok = true;
    __TRY
    {
        *out = xs_hash128(dst, src, len);
    }
    __EXCEPT_PAGE_FAULT
    {
        ok = false;
    }
    __ENDTRY
    return ok;
}

/* A large transient SRV often covers a small working set in a much
 * larger allocation. Keep the digest of each part so a write at one end
 * need not reread the rest. The cache describes guest memory only. Ring
 * ownership, pending GPU copies and publication still use the full key.
 * A real copy always reads and hashes every byte it stores. */
#define XS_STAGE_DIGEST_PARTS 64u
struct xs_stage_digest
{
    const BYTE *src;
    UINT32 size;
    UINT64 sequence;
    struct xs_h128 parts[XS_STAGE_DIGEST_PARTS];
};

static void xs_stage_note_comparison(UINT32 size, UINT32 scanned, bool watched)
{
    static __thread UINT64 checks, proven, bytes, compared;

    ++checks;
    proven += watched;
    bytes += size;
    compared += scanned;
    if (checks <= 8 || !(checks % 256))
        WARN("STAGE_PRIVATE checks=%I64u watched=%I64u bytes=%I64u compared=%I64u\n",
                checks, proven, bytes, compared);
}

static struct xs_h128 xs_stage_large_content(BYTE *dst, const BYTE *src, UINT32 len)
{
    static __thread struct xs_stage_digest cache[16];
    static __thread UINT32 victim;
    struct gameos_private_delta delta = {(UINT_PTR)src, len};
    struct xs_h128 parts[XS_STAGE_DIGEST_PARTS];
    UINT32 stride = len > XS_STAGE_DIGEST_PARTS * 65536u ? 131072u : 65536u;
    UINT32 i, n = (len + stride - 1) / stride, first = 0, end = n;
    struct xs_stage_digest *entry = NULL;
    xs_direct_graphics_call call;

    if (!dst && (call = xs_watch_graphics_call()))
    {
        /* Adjacent equal-sized views can have identical bucket indices.
         * Probe the small working set before admitting another range. */
        for (i = 0; i < ARRAY_SIZE(cache); ++i)
            if (cache[i].src == src && cache[i].size == len)
            {
                delta.sequence = cache[i].sequence;
                break;
            }
        if (!call(GAMEOS_QUERY_PRIVATE_DELTA, &delta, sizeof(delta), NULL, 0) && delta.sequence)
        {
            if (i == ARRAY_SIZE(cache))
                entry = &cache[victim++ % ARRAY_SIZE(cache)];
            else
            {
                entry = &cache[i];
                if (!delta.end)
                {
                    if (XS_GETENV("XS_WATCH_TIMING")) xs_stage_note_comparison(len, 0, true);
                    return xs_hash128(NULL, entry->parts, n * sizeof(*parts));
                }
                first = delta.first / stride;
                end = (delta.end + stride - 1) / stride;
                if (first || end < n) memcpy(parts, entry->parts, n * sizeof(*parts));
            }
        }
    }
    for (i = first; i < end; ++i)
    {
        UINT32 off = i * stride;

        parts[i] = xs_hash128(dst ? dst + off : NULL, src + off, min(stride, len - off));
    }
    /* No cache mutation before all guarded guest reads have succeeded. */
    if (entry)
    {
        memcpy(entry->parts, parts, n * sizeof(*parts));
        entry->src = src;
        entry->size = len;
        entry->sequence = delta.sequence;
    }
    if (!dst && XS_GETENV("XS_WATCH_TIMING"))
        xs_stage_note_comparison(len, min(len, end * stride) - first * stride, !!entry);
    return xs_hash128(NULL, parts, n * sizeof(*parts));
}

/* Mirror comparisons already require matching readable lengths. Keep the
 * exact bytes when they fit in the entry's 128-bit comparison value. */
static struct xs_h128 xs_stage_content(void *dst, const void *src, UINT64 len)
{
    struct xs_h128 content = {0};

    if (len >= 256u * 1024 && len <= XS_STAGE_MAX_BYTES)
    {
        const char *watch = XS_GETENV("XS_STAGE_PRIVATE_WATCH");
        if (!watch || strcmp(watch, "0")) return xs_stage_large_content(dst, src, len);
    }
    if (len == sizeof(content))
        memcpy(&content, src, sizeof(content));
    else if (len < sizeof(content))
        memcpy(&content, src, (SIZE_T)len);
    else
        return xs_hash128(dst, src, len);

    /* Store the same observation even if another thread writes to src. */
    __asm__ __volatile__("" : : "r"(&content) : "memory");
    if (dst)
    {
        if (len == sizeof(content))
            memcpy(dst, &content, sizeof(content));
        else
            memcpy(dst, &content, (SIZE_T)len);
    }
    return content;
}

static bool xs_stage_content_guarded(void *dst, const void *src, UINT64 len, struct xs_h128 *out)
{
    volatile bool ok = true;
    __TRY
    {
        *out = xs_stage_content(dst, src, len);
    }
    __EXCEPT_PAGE_FAULT
    {
        ok = false;
    }
    __ENDTRY
    return ok;
}

static void xs_stage_add_sync_stats(struct xs_device *dev, const struct xs_stage_sync_stats *stats)
{
    if (stats->shared) InterlockedExchangeAdd(&dev->stage_n_shared, stats->shared);
    if (stats->created) InterlockedExchangeAdd(&dev->stage_n_new, stats->created);
    if (stats->same) InterlockedExchangeAdd(&dev->stage_n_same, stats->same);
    if (stats->copied) InterlockedExchangeAdd(&dev->stage_n_copy, stats->copied);
    if (stats->pending) InterlockedExchangeAdd(&dev->stage_n_pending, stats->pending);
    if (stats->stale) InterlockedExchangeAdd(&dev->stage_n_stale, stats->stale);
    if (stats->fault) InterlockedExchangeAdd(&dev->stage_n_fault, stats->fault);
    if (stats->bytes) __atomic_fetch_add(&dev->stage_copy_bytes, stats->bytes, __ATOMIC_SEQ_CST);
}

static inline void xs_stage_set_contents(struct xs_stage_ent *s, UINT32 avail, const struct xs_h128 *hash)
{
    s->h_lo = hash->lo;
    s->h_hi = hash->hi;
    s->avail = avail;
    s->hashed = 1;
    s->content_generation += s->content_generation != UINT32_MAX;
}

/* dev->stage_lock held. While s->hashed, the digest describes the first s->avail bytes and the tail is zero.
 * A fresh slot starts with ring garbage and leaves here fully initialized. */
static void xs_stage_store_locked(struct xs_device *dev, struct xs_stage_ent *s, const BYTE *src, UINT64 avail, bool fresh,
        struct xs_stage_sync_stats *stats)
{
    BYTE *dst = s->spill ? s->spill->data : dev->transient_ptr + s->ring_off;
    struct xs_h128 h;

    if (avail > s->size) avail = s->size;
    if (avail && xs_stage_content_guarded(dst, src, avail, &h))
    {
        if (avail < s->size && !(s->hashed && s->avail == (UINT32)avail))
            memset(dst + avail, 0, (SIZE_T)(s->size - avail));
        xs_stage_set_contents(s, avail, &h);
        if (!fresh) ++stats->copied;
        stats->bytes += avail;
        return;
    }
    if (avail)
    {
        /* the memory went away while it was copied: the slot is part new, part old, and no hash describes it */
        s->hashed = 0;
        s->content_generation += s->content_generation != UINT32_MAX;
        ++stats->fault;
    }
    /* nothing readable: a slot that was filled before keeps what the GPU last saw, a fresh one reads as zero */
    if (fresh)
    {
        memset(dst, 0, s->size);
        s->avail = 0;
    }
}

/* Queue a GPU-ordered CopyBufferRegion update for an in-flight transient mirror slot
 * instead of overwriting WC transient_ptr in place while prior GPU work is still reading it.
 * Caller holds dev->stage_lock. Returns false only on OOM (caller falls back to direct copy). */
static bool xs_stage_queue_gpu_copy_locked(struct xs_device *dev, struct xs_stage_ent *s, UINT64 avail,
        const BYTE *snapshot, const struct xs_h128 *observed, UINT64 copy_seq,
        struct xs_stage_sync_stats *stats)
{
    struct xs_h128 h = {0, 0};
    BYTE *copy_buf = NULL;
    UINT32 batch;

    if (avail > s->size) avail = s->size;
    if (avail)
    {
        if (!(copy_buf = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)avail))) return false;
        if (snapshot && observed)
        {
            memcpy(copy_buf, snapshot, (SIZE_T)avail);
            h = *observed;
        }
        else if (!xs_stage_content_guarded(copy_buf, s->src, avail, &h))
        {
            HeapFree(GetProcessHeap(), 0, copy_buf);
            s->hashed = 0;
            s->content_generation += s->content_generation != UINT32_MAX;
            ++stats->fault;
            return true; /* guest memory vanished mid-read; slot stays as GPU last saw it */
        }
    }
    if (dev->stage_gpu_copy_count == dev->stage_gpu_copy_cap)
    {
        UINT32 nc = dev->stage_gpu_copy_cap ? dev->stage_gpu_copy_cap * 2u : 32u;
        struct xs_stage_gpu_copy *arr = dev->stage_gpu_copies
                ? HeapReAlloc(GetProcessHeap(), 0, dev->stage_gpu_copies, (SIZE_T)nc * sizeof(*arr))
                : HeapAlloc(GetProcessHeap(), 0, (SIZE_T)nc * sizeof(*arr));
        if (!arr)
        {
            if (copy_buf) HeapFree(GetProcessHeap(), 0, copy_buf);
            return false;
        }
        dev->stage_gpu_copies = arr;
        dev->stage_gpu_copy_cap = nc;
    }
    if (!dev->stage_gpu_copy_batch) dev->stage_gpu_copy_batch = 1u;
    batch = dev->stage_gpu_copy_batch;
    dev->stage_gpu_copies[dev->stage_gpu_copy_count++] = (struct xs_stage_gpu_copy){
        .dst_off = s->ring_off,
        .seq = copy_seq,
        .size = s->size,
        .avail = (UINT32)avail,
        .data = copy_buf,
        .quarter = s->quarter,
        .q_gen = s->q_gen,
        .ent = s - dev->stage_ents,
        .spill = s->spill,
    };
    s->gpu_copy_batch = batch;
    stats->queued_copy = true;
    xs_stage_set_contents(s, (UINT32)avail, &h);
    ++stats->copied;
    stats->bytes += avail;
    __atomic_store_n(&dev->stage_gpu_copy_pending, 1, __ATOMIC_RELEASE);
    return true;
}

/* What the compare outside the device lock needs to know about an entry. */
struct xs_stage_view
{
    UINT64      key_va;
    const BYTE *src;
    UINT64      ring_off, h_lo, h_hi, sync_epoch;
    UINT32      size, avail, q_gen, ent, hashed, content_generation;
    LONG        sync_serial;
    struct gameos_read_epoch read_epoch;
    UINT64      readable;
};

static inline void xs_stage_view_locked(const struct xs_stage_ent *s, UINT32 e, struct xs_stage_view *v)
{
    v->key_va = s->key_va;
    v->src = s->src;
    v->ring_off = s->ring_off;
    v->h_lo = s->h_lo;
    v->h_hi = s->h_hi;
    v->sync_epoch = s->sync_epoch;
    v->sync_serial = s->sync_serial;
    v->size = s->size;
    v->avail = s->avail;
    v->q_gen = s->q_gen;
    v->ent = e;
    v->hashed = s->hashed;
    v->content_generation = s->content_generation;
    v->read_epoch = s->read_epoch;
    v->readable = s->readable;
}

static inline bool xs_stage_view_matches(const struct xs_stage_view *v, const struct xs_stage_ent *s)
{
    return s->key_va == v->key_va && s->src == v->src && s->size == v->size
            && s->ring_off == v->ring_off && s->q_gen == v->q_gen;
}

static bool xs_stage_publish_locked(struct xs_device *dev, const struct xs_stage_view *v, UINT64 safe_epoch,
        UINT64 avail, const struct xs_h128 *observed, const BYTE *snapshot,
        const struct gameos_read_epoch *epoch, UINT64 copy_seq, struct xs_stage_sync_stats *stats)
{
    struct xs_stage_ent *s = &dev->stage_ents[v->ent];
    struct xs_h128 content;
    BYTE *image = NULL;
    bool partial = avail < v->size;

    if (!xs_stage_view_matches(v, s)) return false;
    /* A copy made outside the lock must not replace a newer publication
     * or use the bytes of a mapping whose readability has since changed. */
    if (snapshot && (s->content_generation != v->content_generation
            || s->content_generation == UINT32_MAX || !xs_read_epoch_current(epoch)))
    {
        snapshot = NULL;
        observed = NULL;
    }
    if (partial && (!epoch || !xs_read_epoch_current(epoch)))
    {
        /* No contiguous layout proof covers the suffix. Sample the live
         * reservation after rechecking the mirror generation, and use the
         * same ordered publication path as for a contiguous change. */
        if ((image = xs_stage_gather(v->src, v->size, avail)))
        {
            avail = v->size;
            snapshot = image;
            content = xs_stage_content(NULL, image, avail);
            observed = &content;
        }
    }
    if (!avail) return false; /* Wholly hidden: keep the previous GPU contents. */
    if (observed && s->hashed && s->avail == avail && s->h_lo == observed->lo && s->h_hi == observed->hi)
        ++stats->same; /* another thread already published these bytes */
    else
    {
        /* A list captures the previous reader's epoch just before reserving
         * its own. Another handoff can reserve the slot while we compare
         * unlocked, even if it did not change the bytes or the hash. */
        bool in_flight = v->sync_epoch > safe_epoch
                || (s->sync_serial != v->sync_serial && s->sync_epoch > safe_epoch);
        bool defer_gpu = in_flight || (dev->stage_gpu_copy_batch && s->gpu_copy_batch == dev->stage_gpu_copy_batch);

        stats->pending += in_flight;
        if (defer_gpu && xs_stage_queue_gpu_copy_locked(dev, s, avail, snapshot, observed, copy_seq, stats))
        {
            /* Ordered via GPU CopyBufferRegion in pre-submit upload_cl after xs_upload_pre_barrier. */
        }
        else if (snapshot)
        {
            memcpy(s->spill ? s->spill->data : dev->transient_ptr + s->ring_off, snapshot, avail);
            xs_stage_set_contents(s, avail, observed);
            ++stats->copied;
            stats->bytes += avail;
        }
        else xs_stage_store_locked(dev, s, s->src, avail, false, stats);
    }
    if (image) HeapFree(GetProcessHeap(), 0, image);
    return !partial && s->hashed && s->avail == s->size;
}

/* dev->lock NOT held. Make the slot of the entry seen as v equal to title memory.
 * The memory is probed and compared by hash without the device lock: that is the usual outcome, and it must neither
 * hold up the recording threads nor be able to fault with the lock held. Only when the bytes differ is the lock
 * taken again and, if the entry still owns its slot, the slot rewritten in place. Bytes the title did not change are
 * stored with the value they had, so a list that still reads the slot sees those as before.
 * safe_epoch: xs_device_gpu_safe_epoch() read by the caller, or NULL to read it when it is needed. */
static bool xs_stage_refresh(struct xs_device *dev, const struct xs_stage_view *v, const UINT64 *safe_epoch, UINT64 avail,
        const struct xs_h128 *observed, struct gameos_read_epoch *epoch, UINT64 copy_seq,
        struct xs_stage_sync_stats *stats)
{
    struct gameos_read_epoch local = {0};
    BYTE snapshot[2048], *capture = NULL;
    bool queried_layout = avail == ~0ull;
    struct xs_h128 h;
    bool have_h = false, complete;
    UINT64 safe;

    if (!epoch)
    {
        if (!queried_layout && v->readable == avail) local = v->read_epoch;
        epoch = &local;
    }
    if (queried_layout) avail = xs_mirror_readable_bytes_at(v->src, v->size, epoch);
    if (!avail && epoch->sequence) return false;
    if (v->hashed && avail == v->avail && (avail == v->size || epoch->sequence))
    {
        if (observed)
        {
            h = *observed;
            have_h = true;
        }
        else
        {
            if (epoch->sequence && avail == v->size && avail <= sizeof(snapshot)
                    && v->content_generation != UINT32_MAX)
                capture = snapshot;
            have_h = xs_stage_content_guarded(capture, v->src, avail, &h);
        }
        if (have_h && h.lo == v->h_lo && h.hi == v->h_hi)
        {
            ++stats->same;
            return avail == v->size;
        }
    }
    /* A list this slot was brought up to date for may not have run yet (its submit epoch is not below sync_epoch):
     * it will read the new bytes. Counted, to tell whether addresses baked into host lists could share slots too. */
    safe = safe_epoch ? *safe_epoch : v->sync_epoch ? xs_device_gpu_safe_epoch(dev) : 0;
    xs_stage_lock(dev);
    complete = xs_stage_publish_locked(dev, v, safe, avail, have_h ? &h : NULL,
            have_h ? capture : NULL, epoch, copy_seq, stats);
    /* A changed range already owns the publish lock. Retain its new
     * layout proof so the next view lookup can use the bounded read. */
    if (complete && queried_layout && avail == v->size && xs_read_epoch_current(epoch))
    {
        struct xs_stage_ent *s = &dev->stage_ents[v->ent];

        s->read_epoch = *epoch;
        s->readable = avail;
    }
    xs_stage_unlock(dev);
    return complete;
}

/* Find or make the slot under the device lock and note it in the list. */
static D3D12_GPU_VIRTUAL_ADDRESS xs_stage_mirror_slow(struct xs_device *dev, struct xs_cmd_list *cl,
        struct xs_stage_ref *cached, struct xs_stage_watch_entry *watched,
        struct xs_stage_watch_cache *watch, D3D12_GPU_VIRTUAL_ADDRESS key_va, const BYTE *src, UINT32 size,
        BYTE **image)
{
    enum { WATCH_CAPTURE_LIMIT = 1024 };
    D3D12_GPU_VIRTUAL_ADDRESS out_va, zero_va = 0;
    const BYTE *bytes = src;
    struct gameos_read_epoch epoch = {0};
    struct xs_stage_view v;
    struct xs_stage_ent *s;
    UINT64 avail = 0, dst_off = 0, hint;
    UINT32 e, q = 0, q_gen = 0;
    bool created = false, noted = false, pre_filled = false, pre_copied = false;
    UINT64 pre_avail = 0;
    struct xs_h128 pre_h = {0, 0};
    struct xs_stage_sync_stats local_stats = {0};
    struct xs_stage_sync_stats *stats = watch ? &watch->stats : &local_stats;

    /* Fast shared-read path for recording threads: ~98% of slow-path misses hit an
     * existing mirror entry and only need to record a CL sref note + touch quarter. */
    if (cl && dev->transient_gpu_va)
    {
        xs_stage_read_lock(dev);
        if (dev->transient_gpu_va && (e = xs_stage_find_locked(dev, key_va, src, size)))
        {
            struct xs_stage_ref ref;
            s = &dev->stage_ents[e];
            out_va = dev->transient_gpu_va + s->ring_off;
            xs_transient_touch(dev, s->quarter);
            ref.key_va = key_va;
            ref.src = src;
            ref.ring_off = s->ring_off;
            ref.size = size;
            ref.ent = e;
            ref.q_gen = s->q_gen;
            ref.quarter = s->quarter;
            *cached = ref;
            noted = xs_cl_sref_note(cl, &ref, true);
            ReleaseSRWLockShared(&dev->stage_lock);
            if (noted)
            {
                InterlockedIncrement(&dev->stage_n_shared);
                return out_va;
            }
        }
        else
        {
            zero_va = dev->transient_gpu_va;
            ReleaseSRWLockShared(&dev->stage_lock);
        }
    }
    /* Fast shared-read path for watch-scan workers (cl == NULL, watch != NULL) and page-flush workers
     * (cl == NULL, watch == NULL): ~95% of entries already exist and have unchanged hashes, so look up
     * under shared stage_lock and hash/verify completely outside the lock via xs_stage_refresh(). */
    else if (!cl && dev->transient_gpu_va)
    {
        xs_stage_read_lock(dev);
        if (dev->transient_gpu_va)
        {
            e = 0;
            if (watch && (hint = watch->lookup_hint) && (UINT32)key_va - (UINT32)(hint >> 32) <= 4096
                    && (UINT32)hint < dev->stage_ent_count)
            {
                s = &dev->stage_ents[(UINT32)hint];
                if (s->key_va == key_va && s->src == src && s->size == size) e = (UINT32)hint;
            }
            if (!e) e = xs_stage_find_locked(dev, key_va, src, size);
            if (e)
            {
                s = &dev->stage_ents[e];
                if (watch) watch->lookup_hint = (key_va << 32) | (e + 1);
                out_va = dev->transient_gpu_va + s->ring_off;
                xs_stage_hold_for_submit(dev, s->ring_off, s->size, s->spill);
                xs_transient_touch(dev, s->quarter);
                if (watched)
                {
                    watched->ref.key_va = key_va;
                    watched->ref.src = src;
                    watched->ref.ring_off = s->ring_off;
                    watched->ref.size = size;
                    watched->ref.ent = e;
                    watched->ref.q_gen = s->q_gen;
                    watched->ref.quarter = s->quarter;
                    watched->epoch.sequence = 0;
                    watched->gen = watch->pass_gen;
                }
                xs_stage_view_locked(s, e, &v);
                ReleaseSRWLockShared(&dev->stage_lock);
                if (watched) ++stats->shared;
                else InterlockedIncrement(&dev->stage_n_shared);
                if (xs_read_epoch_current(&v.read_epoch))
                {
                    epoch = v.read_epoch;
                    avail = v.readable;
                }
                else
                {
                    epoch.sequence = 0;
                    avail = ~0ull;
                }
                if (xs_stage_refresh(dev, &v, NULL, avail, NULL, &epoch, 0, stats) && watched)
                    watched->epoch = epoch;
                if (!watched) xs_stage_add_sync_stats(dev, stats);
                return out_va;
            }
        }
        zero_va = dev->transient_gpu_va;
        ReleaseSRWLockShared(&dev->stage_lock);
    }

    /* A miss in the shared lookup needs no writer lock for the VM
     * probe. A heap walk may immediately use the immutable zero range,
     * but a recorded reference needs its own slot for post-bind writes. */
    if (!zero_va)
    {
        xs_stage_lock(dev);
        if (!ensure_transient_ring_locked(dev))
        {
            xs_stage_unlock(dev);
            return dev->m_NullConstantBufferAddress ? dev->m_NullConstantBufferAddress : 0;
        }
        zero_va = dev->transient_gpu_va;
        if ((e = xs_stage_find_locked(dev, key_va, src, size))) goto found;
        xs_stage_unlock(dev);
    }

    avail = xs_mirror_readable_bytes_at(src, size, &epoch);
    if (avail < size && !epoch.sequence && (*image = xs_stage_gather(src, size, avail)))
        bytes = *image;
    else if (!cl && !avail)
        return zero_va;

    xs_stage_lock(dev);
    if (!(e = xs_stage_find_locked(dev, key_va, src, size)))
    {
        static int s_stage_unlock = -1;
        if (s_stage_unlock < 0)
        {
            const char *env = XS_GETENV("XS_STAGE_UNLOCK");
            s_stage_unlock = !(env && env[0] == '0' && !env[1]);
        }
        /* The allocation can drop the lock while it waits for a writer. */
        if (!transient_alloc_locked(dev, ((UINT64)size + XS_STAGE_ALIGNMENT - 1) & ~(XS_STAGE_ALIGNMENT - 1),
                &dst_off, &q, &q_gen))
        {
            /* The wait in the ring allocator can admit a concurrent
             * creation of the same view. Recheck before taking storage. */
            if (!(e = xs_stage_find_locked(dev, key_va, src, size)))
            {
                struct xs_mirror_spill *spill = xs_allocate_mirror_spill(dev, size);
                q = dev->transient_head / (dev->transient_size >> 2);
                q_gen = dev->transient_q_gen[q];
                if (!spill || !(e = xs_stage_insert_locked(dev, key_va, src, size,
                        spill->va - dev->transient_gpu_va, q, q_gen)))
                {
                    if (spill) spill->occupied = false;
                    xs_stage_unlock(dev);
                    return 0;
                }
                dev->stage_ents[e].spill = spill;
                created = true;
            }
        }
        if (!(e = xs_stage_find_locked(dev, key_va, src, size)))
        {
            if (s_stage_unlock)
            {
                /* Pin quarter q via transient_writes[q], then copy & hash outside stage_lock so
                 * cold guest page touches and large memcpys never stall sibling recording threads. */
                BYTE *dst = dev->transient_ptr + dst_off;
                pre_avail = *image ? size : avail;
                ++dev->transient_writes[q];
                xs_stage_unlock(dev);
                pre_copied = pre_avail && xs_stage_content_guarded(dst, bytes, pre_avail, &pre_h);
                if (pre_copied)
                {
                    if (pre_avail < size) memset(dst + pre_avail, 0, (SIZE_T)(size - pre_avail));
                }
                else
                    memset(dst, 0, size);
                xs_stage_lock(dev);
                xs_transient_touch(dev, q);
                if (!--dev->transient_writes[q]) WakeAllConditionVariable(&dev->transient_write_idle);
                pre_filled = true;
            }
            if (!(e = xs_stage_find_locked(dev, key_va, src, size)))
            {
                if (!(e = xs_stage_insert_locked(dev, key_va, src, size, dst_off, q, q_gen)))
                {
                    /* no entry to be had: a copy of this moment that nobody shares or follows up */
                    static LONG s_full;
                    LONG n = InterlockedIncrement(&s_full);
                    if (n <= 8 || !(n & (n - 1)))
                        WARN("STAGE_MIRROR_FULL #%ld va=%#I64x size=%u entries=%u\n", (long)n, key_va, size,
                                dev->stage_ent_count);
                    if (!pre_filled)
                    {
                        BYTE *dst = dev->transient_ptr + dst_off;
                        struct xs_h128 h;
                        if (*image) avail = size;
                        if (!xs_hash128_guarded(dst, bytes, avail, &h)) avail = 0;
                        if (avail < size) memset(dst + avail, 0, (SIZE_T)(size - avail));
                    }
                    out_va = dev->transient_gpu_va + dst_off;
                    if (cl) xs_pin_transient_range(cl->alloc, dst_off, size);
                    else xs_stage_hold_for_submit(dev, dst_off, size, NULL);
                    xs_stage_unlock(dev);
                    return out_va;
                }
                created = true;
            }
        }
    }

found:
    s = &dev->stage_ents[e];
    if (watch) watch->lookup_hint = (key_va << 32) | (e + 1);
    out_va = dev->transient_gpu_va + s->ring_off;
    if (!cl) xs_stage_hold_for_submit(dev, s->ring_off, s->size, s->spill);
    xs_transient_touch(dev, s->quarter);
    if (cl || watched)
    {
        struct xs_stage_ref ref;
        ref.key_va = key_va;
        ref.src = src;
        ref.ring_off = s->ring_off;
        ref.size = size;
        ref.ent = e;
        ref.q_gen = s->q_gen;
        ref.quarter = s->quarter;
        if (cl)
        {
            *cached = ref;
            noted = xs_cl_sref_note(cl, &ref, true);
        }
        else
        {
            watched->ref = ref;
            watched->epoch.sequence = 0;
            watched->gen = watch->pass_gen;
        }
    }
    if (created)
    {
        /* filled before the lock is released: a slot never shows ring garbage to anyone */
        if (pre_filled)
        {
            if (pre_copied)
            {
                xs_stage_set_contents(s, pre_avail, &pre_h);
                stats->bytes += pre_avail;
            }
            else
            {
                if (pre_avail)
                {
                    s->hashed = 0;
                    s->content_generation += s->content_generation != UINT32_MAX;
                    ++stats->fault;
                }
                s->avail = 0;
            }
        }
        else
            xs_stage_store_locked(dev, s, bytes, *image ? size : avail, true, stats);
        s->read_epoch = epoch;
        s->readable = avail;
        if (watched && avail == size && s->hashed && s->avail == size) watched->epoch = epoch;
        if (watched) ++stats->created;
        else InterlockedIncrement(&dev->stage_n_new);
        xs_stage_unlock(dev);
        if (!watched) xs_stage_add_sync_stats(dev, stats);
        return out_va;
    }
    if (watched) ++stats->shared;
    else InterlockedIncrement(&dev->stage_n_shared);
    if (noted)
    {
        /* the list brings the slot up to date when it is given to a queue (xs_stage_sync_lists) */
        xs_stage_unlock(dev);
        return out_va;
    }
    /* A watched view with a current layout proof only needs a bounded
     * read. Capture the bytes and their comparison value together while
     * the entry still owns the ring slot. Longer reads use the unlocked path. */
    if (watched && size <= WATCH_CAPTURE_LIMIT && s->readable == size && xs_read_epoch_current(&s->read_epoch))
    {
        BYTE snapshot[WATCH_CAPTURE_LIMIT];
        struct xs_h128 content;
        BYTE *capture = size > sizeof(content) ? snapshot : NULL;

        if (xs_stage_content_guarded(capture, src, size, &content))
        {
            watched->epoch = s->read_epoch;
            if (s->hashed && s->avail == size && s->h_lo == content.lo && s->h_hi == content.hi)
                ++stats->same;
            else
            {
                UINT64 safe = s->sync_epoch ? xs_device_gpu_safe_epoch(dev) : 0;
                bool in_flight = s->sync_epoch > safe;
                bool defer_gpu = in_flight
                        || (dev->stage_gpu_copy_batch && s->gpu_copy_batch == dev->stage_gpu_copy_batch);
                const BYTE *src_bytes = capture ? capture : (const BYTE *)&content;

                if (in_flight) ++stats->pending;
                if (!defer_gpu || !xs_stage_queue_gpu_copy_locked(dev, s, size, src_bytes, &content, 0, stats))
                {
                    memcpy(s->spill ? s->spill->data : dev->transient_ptr + s->ring_off, src_bytes, size);
                    xs_stage_set_contents(s, size, &content);
                    ++stats->copied;
                    stats->bytes += size;
                }
            }
            xs_stage_unlock(dev);
            return out_va;
        }
    }
    /* No list follows this up (descriptor creation and copy, heap sync before a submission, a note that could not
     * be stored): the bytes of this moment, like the snapshot this replaces. */
    xs_stage_view_locked(s, e, &v);
    xs_stage_unlock(dev);
    /* A current layout stamp covers the same address and extent. The
     * refresh still reads the guest bytes under its usual fault guard. */
    if (xs_read_epoch_current(&v.read_epoch))
    {
        epoch = v.read_epoch;
        avail = v.readable;
    }
    else
    {
        epoch.sequence = 0;
        avail = ~0ull;
    }
    if (xs_stage_refresh(dev, &v, NULL, avail, NULL, watched ? &epoch : NULL, 0, stats) && watched) watched->epoch = epoch;
    if (!watched) xs_stage_add_sync_stats(dev, stats);
    return out_va;
}

static bool xs_stage_watch_hit(struct xs_device *dev, const struct xs_stage_watch_entry *entry,
        UINT64 key_va, const void *src, UINT32 size)
{
    const struct xs_stage_ref *ref = &entry->ref;

    if (ref->key_va != key_va || ref->src != src || ref->size != size
            || !xs_read_epoch_current(&entry->epoch)
            || ref->q_gen != __atomic_load_n(&dev->transient_q_gen[ref->quarter], __ATOMIC_RELAXED))
        return false;
    xs_transient_touch(dev, ref->quarter);
    return ref->q_gen == __atomic_load_n(&dev->transient_q_gen[ref->quarter], __ATOMIC_RELAXED);
}

/* Host address of the mirror slot of byte_size bytes of title memory at src_ptr, used through Xbox address key_va.
 * A descriptor table bind notes the slot in its list; other callers bring it up to date before returning. */
static D3D12_GPU_VIRTUAL_ADDRESS xs_stage_mirror_for_list(struct xs_device *dev, struct xs_cmd_list *cl,
        D3D12_GPU_VIRTUAL_ADDRESS key_va, const void *src_ptr, UINT64 byte_size)
{
    struct xs_stage_ref *ref = NULL, *cached = NULL;
    struct xs_stage_watch_entry *watched = NULL, *publish = NULL;
    BYTE *shared_state = NULL;
    struct xs_stage_context *context;
    struct xs_stage_watch_cache *watch = NULL;
    BYTE *image = NULL;
    D3D12_GPU_VIRTUAL_ADDRESS r;
    UINT32 size;
    LONG64 ft0;

    size = xs_stage_size(byte_size);
    context = &xs_stage_context;
    if (cl)
    {
        /* This recording owns a pin. Other pages of the same quarter can
         * be recycled without invalidating the list's address. */
        ref = xs_cl_sref_find(cl, key_va, src_ptr, size);
        if (ref)
        {
            cl->sref_hits++;
            return dev->transient_gpu_va + ref->ring_off;
        }
        if (xs_stage_record_cache.device_id != dev->stage_device_id)
        {
            xs_stage_record_cache.device_id = dev->stage_device_id;
            memset(xs_stage_record_cache.refs, 0, sizeof(xs_stage_record_cache.refs));
            memset(xs_stage_record_cache.victim, 0, sizeof(xs_stage_record_cache.victim));
        }
        {
            UINT32 set = xs_sref_slot(key_va, size) & (ARRAY_SIZE(xs_stage_record_cache.refs) - 1u);
            struct xs_stage_ref *ways = xs_stage_record_cache.refs[set];
            UINT32 w, free_w = ~0u;
            for (w = 0; w < 4u; ++w)
            {
                struct xs_stage_ref *c = &ways[w];
                if (c->key_va == key_va && c->src == src_ptr && c->size == size && c->q_gen)
                {
                    if (xs_cl_sref_note(cl, c, false))
                    {
                        xs_transient_touch(dev, c->quarter);
                        ++cl->sref_hits;
                        return dev->transient_gpu_va + c->ring_off;
                    }
                    free_w = w;
                    break;
                }
                if (free_w == ~0u && (!c->q_gen
                        || c->q_gen != __atomic_load_n(&dev->transient_q_gen[c->quarter], __ATOMIC_RELAXED)))
                    free_w = w;
            }
            if (free_w == ~0u)
                free_w = xs_stage_record_cache.victim[set]++ & 3u;
            cached = &ways[free_w];
        }
    }
    else if ((watch = context->watch) && watch->device == dev)
    {
        UINT32 slot = xs_sref_slot(key_va, size) & (ARRAY_SIZE(watch->entries) - 1);
        /* The first complete snapshot is pinned through the next submit
         * signal. Reuse it only within this pass and the same VA layout. */
        watched = &watch->entries[slot];
        if (watched->gen == watch->pass_gen && xs_stage_watch_hit(dev, watched, key_va, src_ptr, size))
            return dev->transient_gpu_va + watched->ref.ring_off;
        if (size >= XS_STAGE_SHARE_MIN_BYTES && watch->group)
        {
            UINT32 index = xs_stage_bucket(key_va, size, XS_STAGE_WATCH_BITS);
            BYTE state = __atomic_load_n(&watch->group->state[index], __ATOMIC_ACQUIRE);

            if (state == XS_STAGE_EMPTY)
            {
                publish = &watch->group->entries[index];
                shared_state = &watch->group->state[index];
            }
            else if (state == XS_STAGE_READY
                    && xs_stage_watch_hit(dev, &watch->group->entries[index], key_va, src_ptr, size))
            {
                *watched = watch->group->entries[index];
                watched->gen = watch->pass_gen;
                return dev->transient_gpu_va + watched->ref.ring_off;
            }
        }
    }
    ft0 = xs_stage_timing_begin();
    r = xs_stage_mirror_slow(dev, cl, cached, watched, watched ? watch : NULL, key_va, src_ptr, size, &image);
    if (publish && r && watched->gen == watch->pass_gen && watched->epoch.sequence
            && watched->ref.key_va == key_va && watched->ref.src == src_ptr && watched->ref.size == size
            && r == dev->transient_gpu_va + watched->ref.ring_off)
    {
        BYTE empty = XS_STAGE_EMPTY;

        if (__atomic_compare_exchange_n(shared_state, &empty, XS_STAGE_FILLING, false,
                __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        {
            *publish = *watched;
            __atomic_store_n(shared_state, XS_STAGE_READY, __ATOMIC_RELEASE);
        }
    }
    if (image) HeapFree(GetProcessHeap(), 0, image);
    xs_ft_sample_end(XS_FT_STAGE, ft0);
    return r;
}

static D3D12_GPU_VIRTUAL_ADDRESS xs_stage_mirror(struct xs_device *dev,
        D3D12_GPU_VIRTUAL_ADDRESS key_va, const void *src_ptr, UINT64 byte_size)
{
    if (xs_stage_legacy()) return xs_stage_va_to_transient_ring(dev, xs_stage_context.list, key_va, src_ptr, byte_size);
    return xs_stage_mirror_for_list(dev, xs_stage_context.list, key_va, src_ptr, byte_size);
}

#define XS_STAGE_SYNC_BATCH 64u

struct xs_stage_read
{
    UINT64 avail;
    struct xs_h128 hash;
};

static UINT64 xs_stage_view_readable(const struct xs_stage_view *view)
{
    return !view->read_epoch.sequence || xs_read_epoch_current(&view->read_epoch) ? view->readable : ~0ull;
}

static FORCEINLINE bool xs_stage_read_matches(const struct xs_stage_view *view, struct xs_stage_read *read, UINT64 avail)
{
    read->avail = avail;
    if (!view->hashed || !avail || avail != view->avail
            || (avail != view->size && !view->read_epoch.sequence)) return false;
    read->hash = xs_stage_content(NULL, view->src, avail);
    return read->hash.lo == view->h_lo && read->hash.hi == view->h_hi;
}

/* Compare the ranges with a current layout proof before querying the VM.
 * The retry covers only ranges whose proof was missing or expired. */
static bool xs_stage_compare_views(const struct xs_stage_view *views, UINT64 pending,
        struct xs_stage_read *reads, UINT64 *same, UINT64 *unproved)
{
    volatile bool ok = true;

    __TRY
    {
        UINT64 matched = *same;

        if (unproved)
        {
            UINT32 i, count = 64 - __builtin_clzll(pending);

            for (i = 0; i < count; ++i)
            {
                const struct xs_stage_view *view = &views[i];

                if (!xs_read_epoch_current(&view->read_epoch)) *unproved |= (UINT64)1 << i;
                else if (xs_stage_read_matches(view, &reads[i], view->readable)) matched |= (UINT64)1 << i;
            }
        }
        else
            for (; pending; pending &= pending - 1)
            {
                UINT32 i = __builtin_ctzll(pending);
                const struct xs_stage_view *view = &views[i];

                if (xs_stage_read_matches(view, &reads[i], xs_stage_view_readable(view))) matched |= (UINT64)1 << i;
            }
        *same = matched;
    }
    __EXCEPT_PAGE_FAULT
    {
        ok = false;
    }
    __ENDTRY
    return ok;
}

static void xs_stage_publish_views(struct xs_device *dev, const struct xs_stage_view *views,
        const struct xs_stage_read *reads, UINT64 pending, UINT64 safe_epoch, UINT64 copy_seq,
        struct xs_stage_sync_stats *stats)
{
    const UINT32 byte_limit = 16 * 1024, view_limit = 8;
    UINT32 bytes = 0, count = 0;

    for (; pending; pending &= pending - 1)
    {
        UINT32 i = __builtin_ctzll(pending);
        const struct xs_stage_view *view = &views[i];
        UINT64 avail = reads ? reads[i].avail : xs_stage_view_readable(view);

        if (!reads || avail != view->size || view->size > byte_limit)
        {
            if (count) xs_stage_unlock(dev);
            count = bytes = 0;
            xs_stage_refresh(dev, view, &safe_epoch, avail,
                    reads && view->hashed && avail == view->size && avail == view->avail
                    ? &reads[i].hash : NULL, NULL, copy_seq, stats);
            continue;
        }
        /* Bound the lock hold by the whole slot, including any tail that
         * needs clearing. The guest read still has a per-slot fault guard. */
        if (count == view_limit || bytes + view->size > byte_limit)
        {
            xs_stage_unlock(dev);
            count = bytes = 0;
        }
        if (!count) xs_stage_lock(dev);
        xs_stage_publish_locked(dev, view, safe_epoch, avail,
                view->hashed && avail == view->avail ? &reads[i].hash : NULL, NULL, NULL, copy_seq, stats);
        bytes += view->size;
        ++count;
    }
    if (count) xs_stage_unlock(dev);
}

/* Cache layout only. A matching epoch still requires comparing the title's
 * bytes at submission, including writes through a different VA. */
static void xs_stage_query_layout(struct xs_device *dev, struct xs_stage_view *views, UINT64 pending)
{
    struct gameos_read_range ranges[XS_STAGE_SYNC_BATCH];
    struct gameos_read_epoch epochs[XS_STAGE_SYNC_BATCH];
    UINT32 indices[XS_STAGE_SYNC_BATCH], needed = 0, i;
    xs_direct_graphics_call call;
    static LONG batch_unavailable;
    LONG status = STATUS_NOT_SUPPORTED;

    for (; pending; pending &= pending - 1)
    {
        i = __builtin_ctzll(pending);
        ranges[needed] = (struct gameos_read_range){(UINT_PTR)views[i].src, views[i].size};
        indices[needed++] = i;
    }

    if ((needed == 1 || !ReadAcquire(&batch_unavailable)) && (call = xs_watch_graphics_call()))
    {
        status = call(GAMEOS_QUERY_STAGE_RANGES, ranges, needed * sizeof(*ranges), epochs, needed * sizeof(*epochs));
        if (needed > 1 && (status == STATUS_INVALID_PARAMETER || status == STATUS_NOT_SUPPORTED
                || status == STATUS_NOT_IMPLEMENTED)) InterlockedExchange(&batch_unavailable, 1);
    }
    if (!status)
    {
        xs_stage_lock(dev);
        for (i = 0; i < needed; ++i)
        {
            struct xs_stage_view *v = &views[indices[i]];
            struct xs_stage_ent *s = &dev->stage_ents[v->ent];

            v->readable = ranges[i].readable;
            v->read_epoch = epochs[i];
            if (v->read_epoch.sequence && v->readable <= v->size && xs_stage_view_matches(v, s))
            {
                s->read_epoch = v->read_epoch;
                s->readable = v->readable;
            }
        }
        xs_stage_unlock(dev);
    }
    else
    {
        xs_query_read_ranges(ranges, needed);
        for (i = 0; i < needed; ++i)
        {
            views[indices[i]].readable = ranges[i].readable;
            views[indices[i]].read_epoch.sequence = 0;
        }
    }
}

/* Bring every mirror slot noted by these lists up to date with title memory. Called at the start of
 * ExecuteCommandLists, when the title hands the lists over: from then on the console GPU could read the memory, so
 * the title must have finished writing whatever these lists read. */
UINT64 xs_stage_sync_lists(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count, bool *queued_copy)
{
    struct xs_stage_sync_stats stats = {0};
    UINT64 safe_epoch, pass_epoch, sync_seq;
    bool have_refs = false;
    LONG serial, hits = 0;
    UINT32 j;
    LONG64 ft0;
    UINT i;

    if (!dev || !lists) return 0;
    for (i = 0; i < count; ++i)
    {
        if (!lists[i]) continue;
        have_refs |= lists[i]->sref_count != 0;
        hits += (LONG)lists[i]->sref_hits;
        lists[i]->sref_hits = 0;
    }
    if (hits) InterlockedExchangeAdd(&dev->stage_n_memo, hits);
    if (!have_refs) return 0;

    ft0 = xs_ft_now();
    safe_epoch = xs_device_gpu_safe_epoch(dev);
    sync_seq = (UINT64)__atomic_add_fetch(&dev->stage_gpu_copy_seq, 1, __ATOMIC_ACQ_REL);
    {
        LONG held = __atomic_load_n(&dev->sched_held, __ATOMIC_ACQUIRE);
        /* The lists get a submit epoch above the current one (and any currently held lists)
         * when they reach the host queue. */
        pass_epoch = (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_RELAXED) + 1u
                + (held > 0 ? (UINT64)held : 0ull);
    }
    serial = InterlockedIncrement(&dev->stage_sync_serial);
    if (!serial) serial = InterlockedIncrement(&dev->stage_sync_serial); /* 0 means never looked at */
    /* A submission can contain many short lists. Fill each bounded refresh
     * window in submission order, including across command-list boundaries. */
    for (i = 0, j = 0; i < count; )
    {
        struct xs_stage_view views[XS_STAGE_SYNC_BATCH];
        struct xs_stage_read reads[XS_STAGE_SYNC_BATCH];
        UINT32 budget = ARRAY_SIZE(views), used = 0;
        UINT32 quarters = 0;
        UINT64 pending, same = 0, unproved = 0;
        bool compared;

        xs_stage_lock(dev);
        while (budget && i < count)
        {
            const struct xs_cmd_list *cl = lists[i];
            UINT32 end;

            if (!cl || !cl->sref_count)
            {
                ++i;
                j = 0;
                --budget;
                continue;
            }
            end = j + min(cl->sref_count - j, budget);
            budget -= end - j;
            for (; j < end; ++j)
            {
                const struct xs_stage_ref *r = &cl->sref[j];
                UINT32 e = r->ent;
                struct xs_stage_ent *s = &dev->stage_ents[e];
                if (s->key_va != r->key_va || s->src != r->src || s->size != r->size
                        || s->ring_off != r->ring_off || s->q_gen != r->q_gen)
                {
                    /* A recycled slot can still be named through a later bind in another list. */
                    ++stats.stale;
                    e = xs_stage_find_locked(dev, r->key_va, r->src, r->size);
                    s = e ? &dev->stage_ents[e] : NULL;
                }
                if (!s || s->sync_serial == serial) continue;
                s->sync_serial = serial;
                quarters |= 1u << s->quarter;
                xs_stage_view_locked(s, e, &views[used++]);
                s->sync_epoch = pass_epoch;
            }
            if (j == cl->sref_count)
            {
                ++i;
                j = 0;
            }
        }
        /* The fence collector takes the same lock before consuming the mask. */
        xs_transient_touch_mask(dev, quarters);
        xs_stage_unlock(dev);
        if (!used) continue;
        pending = UINT64_MAX >> (64u - used);
        compared = xs_stage_compare_views(views, pending, reads, &same, &unproved);
        if (!compared)
        {
            UINT32 k;

            /* The fault may have interrupted the layout checks. Complete
             * them before the guarded per-range fallback. */
            for (k = 0; k < used; ++k)
                if (!xs_read_epoch_current(&views[k].read_epoch)) unproved |= (UINT64)1 << k;
        }
        if (unproved)
        {
            xs_stage_query_layout(dev, views, unproved);
            if (compared) compared = xs_stage_compare_views(views, unproved, reads, &same, NULL);
        }
        /* Discard the whole window after a fault in either comparison. */
        if (!compared) same = 0;
        stats.same += __builtin_popcountll(same);
        xs_stage_publish_views(dev, views, compared ? reads : NULL, pending & ~same, safe_epoch, sync_seq, &stats);
    }
    xs_stage_add_sync_stats(dev, &stats);
    xs_ft_add(XS_FT_STAGE_SYNC, ft0);
    *queued_copy = stats.queued_copy;
    return sync_seq;
}
/* [stage-shared-end] */

/* ---- Late writes (XS_STAGE_LATE, off by default) ---------------------------------------------------------------
 * Mirror slots and snapshots are brought up to date when the title hands a list over, but the scheduler may hold
 * the list after that: behind a wait the title recorded, or for the coalescing window. The console GPU reads the
 * memory when the list runs, so what the title writes in between still belongs to the list. The notes of the lists
 * of one ExecuteCommandLists call are kept with the held pieces (they do not survive the title's Reset of the
 * list) and looked at again when the pieces reach the host queue.
 * XS_STAGE_LATE=1 counts the slots and snapshots whose title memory changed in between (STAGE_LATE lines) and
 * changes nothing; =2 also brings them up to date again in front of the submission. */
struct xs_stage_late
{
    LONG                refcount;
    UINT32              sref_count, stg_count;
    ULONGLONG           tick;
    struct xs_stg_rec  *stg;
    struct xs_stage_ref sref[1];
};

static struct
{
    LONG   checks, slots, changed, snaps, snap_changed, max_age, detail;
    LONG64 bytes;
} xs_stage_late_stats;

int xs_stage_late_mode(void)
{
    static int mode = -1;
    if (mode < 0)
    {
        const char *option = XS_GETENV("XS_STAGE_LATE");
        mode = option ? atoi(option) : 0;
        if (mode < 0 || mode > 2) mode = 0;
    }
    return mode;
}

struct xs_stage_late *xs_stage_late_capture(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count)
{
    struct xs_stage_late *late;
    UINT32 nsref = 0, nstg = 0, j;
    UINT i;

    if (!dev || !lists) return NULL;
    for (i = 0; i < count; ++i)
    {
        if (!lists[i]) continue;
        nsref += lists[i]->sref_count;
        nstg += lists[i]->stg_count;
    }
    if (!nsref && !nstg) return NULL;
    if (!(late = HeapAlloc(GetProcessHeap(), 0, sizeof(*late) + nsref * sizeof(*late->sref) + nstg * sizeof(*late->stg))))
        return NULL;
    late->refcount = 1;
    late->tick = GetTickCount64();
    late->sref_count = late->stg_count = 0;
    late->stg = (struct xs_stg_rec *)(late->sref + nsref + 1);
    for (i = 0; i < count; ++i)
    {
        const struct xs_cmd_list *cl = lists[i];

        if (!cl) continue;
        if (cl->sref_count)
        {
            memcpy(late->sref + late->sref_count, cl->sref, cl->sref_count * sizeof(*late->sref));
            late->sref_count += cl->sref_count;
        }
        for (j = 0; j < cl->stg_count; ++j)
        {
            struct xs_stg_rec *r = &late->stg[late->stg_count];
            struct xs_h128 h;
            BYTE *image;

            *r = cl->stg[j];
            if (r->quarter >= 4 || !r->size || !xs_stage_sample_snapshot(r, &h, &image)) continue;
            if (image) HeapFree(GetProcessHeap(), 0, image);
            r->hash_lo = h.lo;
            r->hash_hi = h.hi;
            ++late->stg_count;
        }
    }
    return late;
}

void xs_stage_late_addref(struct xs_stage_late *late)
{
    if (late) InterlockedIncrement(&late->refcount);
}

void xs_stage_late_release(struct xs_stage_late *late)
{
    if (late && !InterlockedDecrement(&late->refcount)) HeapFree(GetProcessHeap(), 0, late);
}

/* The pieces these notes belong to reach the host queue now. Returns the sequence of the copies queued for them
 * (0: none), which the submission's upload list must flush in front of the pieces. dev->submit_lock is held. */
UINT64 xs_stage_late_sync(struct xs_device *dev, struct xs_stage_late *const *lates, UINT count, UINT queue_type,
        UINT32 waits)
{
    const bool resync = xs_stage_late_mode() >= 2;
    struct xs_stage_sync_stats stats = {0};
    UINT64 safe_epoch, pass_epoch, sync_seq = 0, bytes = 0, first_va = 0;
    UINT32 slots = 0, changed = 0, snaps = 0, snap_changed = 0, first_size = 0, j;
    ULONGLONG now = GetTickCount64(), age = 0;
    LONG serial;
    UINT i;

    if (!dev || !lates || !count) return 0;
    /* What is written here must land after everything already on the host queues and in front of these pieces:
     * an ordered copy for every slot, whatever the epoch estimate of the hand-over says about lists in flight. */
    safe_epoch = 0;
    pass_epoch = (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_RELAXED) + 1u;
    serial = InterlockedIncrement(&dev->stage_sync_serial);
    if (!serial) serial = InterlockedIncrement(&dev->stage_sync_serial);
    for (i = 0; i < count; ++i)
    {
        struct xs_stage_late *late = lates[i];

        if (!late) continue;
        if (now > late->tick && now - late->tick > age) age = now - late->tick;
        for (j = 0; j < late->sref_count; )
        {
            struct xs_stage_view views[XS_STAGE_SYNC_BATCH];
            struct xs_stage_read reads[XS_STAGE_SYNC_BATCH];
            UINT32 index[XS_STAGE_SYNC_BATCH], used = 0, quarters = 0;
            UINT64 pending, same = 0, unproved = 0, late_mask;
            bool compared;

            xs_stage_lock(dev);
            for (; j < late->sref_count && used < ARRAY_SIZE(views); ++j)
            {
                const struct xs_stage_ref *r = &late->sref[j];
                UINT32 e = r->ent;
                struct xs_stage_ent *s = &dev->stage_ents[e];

                if (!r->key_va) continue; /* reported before */
                if (s->key_va != r->key_va || s->src != r->src || s->size != r->size
                        || s->ring_off != r->ring_off || s->q_gen != r->q_gen)
                {
                    e = xs_stage_find_locked(dev, r->key_va, r->src, r->size);
                    s = e ? &dev->stage_ents[e] : NULL;
                }
                if (!s || s->sync_serial == serial) continue;
                s->sync_serial = serial;
                index[used] = j;
                xs_stage_view_locked(s, e, &views[used++]);
                if (resync)
                {
                    quarters |= 1u << s->quarter;
                    s->sync_epoch = pass_epoch;
                }
            }
            if (quarters) xs_transient_touch_mask(dev, quarters);
            xs_stage_unlock(dev);
            if (!used) continue;
            slots += used;
            pending = UINT64_MAX >> (64u - used);
            compared = xs_stage_compare_views(views, pending, reads, &same, &unproved);
            if (!compared)
            {
                UINT32 k;

                for (k = 0; k < used; ++k)
                    if (!xs_read_epoch_current(&views[k].read_epoch)) unproved |= (UINT64)1 << k;
            }
            if (unproved)
            {
                xs_stage_query_layout(dev, views, unproved);
                if (compared) compared = xs_stage_compare_views(views, unproved, reads, &same, NULL);
            }
            if (!compared)
            {
                /* a fault says nothing about the bytes: leave the window to the next hand-over unless asked to sync */
                if (resync) xs_stage_publish_views(dev, views, NULL, pending, safe_epoch,
                        sync_seq ? sync_seq : (sync_seq = (UINT64)__atomic_add_fetch(&dev->stage_gpu_copy_seq, 1,
                        __ATOMIC_ACQ_REL)), &stats);
                continue;
            }
            for (late_mask = pending & ~same; late_mask; late_mask &= late_mask - 1)
            {
                UINT32 k = __builtin_ctzll(late_mask);

                /* a slot that never had its contents hashed, or whose memory is not there, proves nothing */
                if (!views[k].hashed || !reads[k].avail || reads[k].avail == ~0ull) continue;
                ++changed;
                bytes += views[k].size;
                if (!first_va)
                {
                    first_va = views[k].key_va;
                    first_size = views[k].size;
                }
                late->sref[index[k]].key_va = 0;
            }
            if (resync && (pending & ~same))
            {
                if (!sync_seq)
                    sync_seq = (UINT64)__atomic_add_fetch(&dev->stage_gpu_copy_seq, 1, __ATOMIC_ACQ_REL);
                xs_stage_publish_views(dev, views, reads, pending & ~same, safe_epoch, sync_seq, &stats);
            }
        }
        for (j = 0; j < late->stg_count; ++j)
        {
            struct xs_stg_rec *r = &late->stg[j];
            struct xs_h128 h;
            BYTE *image;

            if (!r->size || dev->transient_q_gen[r->quarter] != r->q_gen) continue;
            ++snaps;
            if (!xs_stage_sample_snapshot(r, &h, &image)) continue;
            if (h.lo == r->hash_lo && h.hi == r->hash_hi)
            {
                if (image) HeapFree(GetProcessHeap(), 0, image);
                continue;
            }
            ++snap_changed;
            bytes += r->size;
            if (!first_va)
            {
                first_va = r->key_va;
                first_size = r->size;
            }
            r->hash_lo = h.lo;
            r->hash_hi = h.hi;
            if (resync && dev->transient_ptr)
            {
                xs_stage_lock(dev);
                if (dev->transient_q_gen[r->quarter] == r->q_gen
                        && xs_stage_copy_guarded(dev->transient_ptr + r->ring_off, image ? image : r->src, r->size))
                    xs_transient_touch(dev, r->quarter);
                xs_stage_unlock(dev);
            }
            if (image) HeapFree(GetProcessHeap(), 0, image);
        }
    }
    if (resync) xs_stage_add_sync_stats(dev, &stats);
    InterlockedIncrement(&xs_stage_late_stats.checks);
    InterlockedExchangeAdd(&xs_stage_late_stats.slots, (LONG)slots);
    InterlockedExchangeAdd(&xs_stage_late_stats.snaps, (LONG)snaps);
    if (changed || snap_changed)
    {
        LONG seen;

        InterlockedExchangeAdd(&xs_stage_late_stats.changed, (LONG)changed);
        InterlockedExchangeAdd(&xs_stage_late_stats.snap_changed, (LONG)snap_changed);
        __atomic_fetch_add(&xs_stage_late_stats.bytes, (LONG64)bytes, __ATOMIC_RELAXED);
        do seen = ReadAcquire(&xs_stage_late_stats.max_age);
        while ((LONG)age > seen && InterlockedCompareExchange(&xs_stage_late_stats.max_age, (LONG)age, seen) != seen);
        if (InterlockedIncrement(&xs_stage_late_stats.detail) <= 12)
            WARN("STAGE_LATE_D f=%I64u queue type %u waits=%u held %I64u ms: slots %u snapshots %u changed"
                    " (%I64u bytes), first %#I64x+%#x%s\n", dev->dbg_present_count, queue_type, waits, age,
                    changed, snap_changed, bytes, first_va, first_size, resync ? ", synced" : "");
    }
    return sync_seq;
}

/* One line per frame, at the present. */
void xs_stage_late_frame(struct xs_device *dev, UINT64 frame)
{
    LONG checks, slots, changed, snaps, snap_changed, max_age;
    LONG64 bytes;

    if (!xs_stage_late_mode()) return;
    checks = InterlockedExchange(&xs_stage_late_stats.checks, 0);
    slots = InterlockedExchange(&xs_stage_late_stats.slots, 0);
    changed = InterlockedExchange(&xs_stage_late_stats.changed, 0);
    snaps = InterlockedExchange(&xs_stage_late_stats.snaps, 0);
    snap_changed = InterlockedExchange(&xs_stage_late_stats.snap_changed, 0);
    max_age = InterlockedExchange(&xs_stage_late_stats.max_age, 0);
    bytes = __atomic_exchange_n(&xs_stage_late_stats.bytes, 0, __ATOMIC_RELAXED);
    InterlockedExchange(&xs_stage_late_stats.detail, 0);
    if (dev && dev->in_3d_world >= 2)
        WARN("STAGE_LATE f=%I64u mode=%d checks=%ld slots=%ld changed=%ld snapshots=%ld changed=%ld bytes=%I64d"
                " max_held=%ld ms\n", frame, xs_stage_late_mode(), (long)checks, (long)slots, (long)changed,
                (long)snaps, (long)snap_changed, bytes, (long)max_age);
}


#define XS_RAW_MIRROR_LIMIT (16ull << 20)

/* VirtualQuery reports a suffix starting at the queried page. If a high
 * address is bound first, using that page as the base cuts off later root
 * SRVs below it at an arbitrary point in their vertex or index streams.
 * Find the start of the same committed run on a cold miss. Earlier queries
 * either cover our page and end at the same address, or stop before it.
 * Never probe the contents of a guard page or cross a reservation. */
static UINT64 xs_raw_mirror_base(const MEMORY_BASIC_INFORMATION *region, UINT64 end)
{
    UINT64 base = (UINT_PTR)region->BaseAddress, alloc = (UINT_PTR)region->AllocationBase;
    UINT64 frame = base & ~0xffffull;
    UINT64 first = end - alloc > XS_RAW_MIRROR_LIMIT ? end - XS_RAW_MIRROR_LIMIT : alloc;
    UINT64 lo = min(first, max(alloc, frame)), probe = lo;
    MEMORY_BASIC_INFORMATION mbi;

    while (lo < base)
    {
        UINT64 start, stop;

        if (VirtualQuery((const void *)(UINT_PTR)probe, &mbi, sizeof(mbi)) != sizeof(mbi)) break;
        start = (UINT_PTR)mbi.BaseAddress;
        stop = start + mbi.RegionSize;
        if (start < lo || start >= base || stop <= probe) break;
        if (stop <= base) lo = stop;
        else if (stop == end && mbi.AllocationBase == region->AllocationBase
                && mbi.State == MEM_COMMIT && mbi.Protect == region->Protect)
            base = start;
        else break; /* The mapping changed while querying it. */
        probe = lo + (base - lo) / 2;
    }

    /* If the run is larger than a mirror, keep forward coverage from
     * the requested Scarlett frame instead of allocating its whole prefix. */
    if (base == first && first > alloc && first < frame
            && VirtualQuery((const void *)(UINT_PTR)(first - 1), &mbi, sizeof(mbi)) == sizeof(mbi)
            && (UINT_PTR)mbi.BaseAddress + mbi.RegionSize == end)
        base = frame;
    return base;
}

/* Raw title memory used by GPU address without a resource object (root SRV/UAV straight at an XMem VA, as Scarlett
 * titles do): snapshotting it into the transient ring loses GPU writes (a compute pass writing counts that a later
 * mesh shader reads) and reads stale CPU memory instead. Back such ranges with an implicit placed UAV buffer so GPU
 * writes persist in its host copy and CPU writes are synced through the usual write-watched shadow. */
static struct xs_resource *xs_create_raw_mirror(struct xs_device *dev,
        D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 *offset)
{
    static LONG n_mirrors;
    MEMORY_BASIC_INFORMATION mbi;
    D3D12_RESOURCE_DESC rd;
    UINT64 base, end, next = ~0ull;
    struct xs_resource *r = NULL;
    UINT32 i;

    if (VirtualQuery((LPCVOID)(uintptr_t)va, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT
            || !(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)) || (mbi.Protect & PAGE_GUARD))
        return xs_va_lookup(dev, va, offset);
    end = (UINT64)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    base = xs_raw_mirror_base(&mbi, end);
    if (end > base + XS_RAW_MIRROR_LIMIT) end = base + XS_RAW_MIRROR_LIMIT;
    xs_dev_lock_enter(&dev->lock);
    for (i = 0; i < dev->va_count; ++i)
    {
        const struct xs_va_node *n = &dev->va_nodes[i];
        if (n->base > va && n->base < next) next = n->base;
        if (n->base <= va && n->base + n->size > base) base = n->base + n->size;
    }
    LeaveCriticalSection(&dev->lock);
    if (end > next) end = next;
    if (base > va || end <= va) return xs_va_lookup(dev, va, offset);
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
        __atomic_store_n(&r->is_implicit_raw_va, true, __ATOMIC_RELEASE);
        if (n <= 20 || !(n & (n - 1)))
            WARN("RAW_MIRROR #%ld va=%#I64x window=[%#I64x,%#I64x) (%I64u KiB)\n", (long)n, va, base, end, (end - base) >> 10);
        /* the device keeps the implicit resource alive for the rest of its lifetime */
    }
    /* A newer alias may have registered while the mirror was prepared. */
    return xs_va_lookup(dev, va, offset);
}

static struct xs_resource *xs_find_or_create_raw_va(struct xs_device *dev,
        D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 *offset)
{
    struct xs_resource *r;

    if ((r = xs_va_lookup(dev, va, offset))) return r;
    if (va < 0x10000ull || va >= 0x0000800000000000ull || XS_GETENV("XS_NO_RAW_MIRROR")) return NULL;

    /* Two recording threads may be the first users of different addresses
     * in the same window. Publish one GPU backing and one write watch.
     * Keep the device lock out of host allocation and the hit path. */
    AcquireSRWLockExclusive(&dev->raw_mirror_lock);
    if (!(r = xs_va_lookup(dev, va, offset)))
        r = xs_create_raw_mirror(dev, va, offset);
    ReleaseSRWLockExclusive(&dev->raw_mirror_lock);
    return r;
}

typedef SIZE_T (*xs_uav_clean_prefix_fn)(const BYTE *, const BYTE *, SIZE_T);
static xs_uav_clean_prefix_fn xs_uav_full_scan_prefix(void);
static inline bool xs_shadow_equal(const BYTE *a, const BYTE *b, SIZE_T size, SIZE_T *prefix);

/* A raw IA view records an immutable snapshot. Keep the upload
 * with the allocator across list cuts, delayed submits and replay. */
static D3D12_GPU_VIRTUAL_ADDRESS xs_stage_ia_bytes(struct xs_cmd_alloc *alloc, const void *src, UINT size)
{
    struct xs_ia_snapshot *snapshot = &alloc->ia_snapshot;
    UINT_PTR delta = (UINT_PTR)src - snapshot->source;
    UINT readable = readable_bytes_at(src, size);
    D3D12_GPU_VIRTUAL_ADDRESS va;
    volatile bool copied = true;
    BYTE *upload, *data;

    /* Check overlapping views against a CPU copy. Reading mapped upload
     * memory can be expensive on discrete GPUs. Preserve IA alignment and
     * require the same readable prefix and zero tail for a shared slice. */
    if (delta < snapshot->size && !(delta & 15) && size <= snapshot->size - delta
            && readable == (delta < snapshot->readable ? min(size, snapshot->readable - delta) : 0))
    {
        xs_uav_clean_prefix_fn clean_prefix = xs_uav_full_scan_prefix();
        volatile bool equal = false;

        __TRY
        {
            if (!readable) equal = true;
            else if (clean_prefix) equal = clean_prefix(src, snapshot->data + delta, readable) == readable;
            else equal = xs_shadow_equal(src, snapshot->data + delta, readable, NULL);
        }
        __EXCEPT_PAGE_FAULT
        {
        }
        __ENDTRY
        if (equal) return snapshot->va + delta;
    }

    if (readable > snapshot->capacity)
    {
        UINT capacity = (readable + 65535) & ~65535u;

        if (snapshot->data)
            data = HeapReAlloc(GetProcessHeap(), 0, snapshot->data, capacity);
        else
            data = HeapAlloc(GetProcessHeap(), 0, capacity);
        if (!data) return 0;
        snapshot->data = data;
        snapshot->capacity = capacity;
    }
    if (!(upload = xs_cmd_alloc_indirect_upload(alloc, size, 1024 * 1024, &va, NULL, NULL))) return 0;

    __TRY
    {
        if (readable) memcpy(snapshot->data, src, readable);
    }
    __EXCEPT_PAGE_FAULT
    {
        copied = false;
    }
    __ENDTRY
    if (!copied)
    {
        snapshot->size = 0;
        memset(upload, 0, size);
        return va;
    }
    /* Publish the same bytes used to certify future overlaps. */
    if (readable) memcpy(upload, snapshot->data, readable);
    if (readable < size) memset(upload + readable, 0, size - readable);
    snapshot->source = (UINT_PTR)src;
    snapshot->va = va;
    snapshot->size = size;
    snapshot->readable = readable;
    return va;
}

struct xs_ia_binding
{
    struct xs_cmd_alloc *alloc;
    const BYTE *source;
};

/* Raw memory can need an immutable IA snapshot, a transient root binding,
 * or a mirror behind a descriptor slot. */
static D3D12_GPU_VIRTUAL_ADDRESS xs_stage_title_bytes(struct xs_device *dev, struct xs_cmd_list *cl, struct xs_ia_binding *ia, bool mirror,
        D3D12_GPU_VIRTUAL_ADDRESS key_va, const void *src_ptr, UINT64 byte_size)
{
    if (ia && ia->alloc && byte_size >= XS_STAGE_LARGE_SNAPSHOT && byte_size <= 8 * 1024 * 1024 && !xs_stage_check_mode())
    {
        LONG64 ft0 = xs_stage_timing_begin();
        D3D12_GPU_VIRTUAL_ADDRESS va = xs_stage_ia_bytes(ia->alloc, src_ptr, byte_size);

        xs_ft_sample_end(XS_FT_STAGE, ft0);
        if (va)
        {
            ia->source = src_ptr;
            return va;
        }
    }
    return mirror ? xs_stage_mirror(dev, key_va, src_ptr, byte_size)
            : xs_stage_va_to_transient_ring(dev, cl, key_va, src_ptr, byte_size);
}

static D3D12_GPU_VIRTUAL_ADDRESS xs_resolve_buffer_va(struct xs_device *dev, struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        struct xs_resource *res, UINT64 off, UINT64 byte_size, struct xs_ia_binding *ia, bool mirror,
        struct xs_resource **native_res, UINT64 *native_offset);

static D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_sized_i(struct xs_device *dev, struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size, struct xs_ia_binding *ia, bool mirror, struct xs_resource **native_res, UINT64 *native_offset)
{
    struct xs_resource *res;
    UINT64 off = 0;

    if (!xbox_va || !dev) return 0;
    if (xbox_va == dev->m_NullConstantBufferAddress) return xbox_va;
    res = xs_va_lookup(dev, xbox_va, &off);
    return xs_resolve_buffer_va(dev, cl, xbox_va, res, off, byte_size, ia, mirror, native_res, native_offset);
}

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_ia(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size, const BYTE **snapshot_source)
{
    struct xs_ia_binding ia = {.alloc = cl->alloc};
    UINT64 va = xs_va_to_host_sized_i(cl->dev, cl, xbox_va, byte_size, &ia, false, NULL, NULL);
    if (snapshot_source) *snapshot_source = ia.source;
    return va;
}

/* The title can append indices to a CPU arena after binding the whole arena.
 * Snapshot the range of this draw after the title has produced its indices.
 * Only allocator-backed CPU snapshots come here. Native device buffers can
 * have newer GPU contents and keep their original binding. */
bool xs_stage_draw_indices(struct xs_cmd_list *cl, UINT count, UINT first, D3D12_INDEX_BUFFER_VIEW *view)
{
    UINT width = cl->cur_ib_fmt == DXGI_FORMAT_R16_UINT ? 2 : 4;
    UINT64 offset = (UINT64)first * width, size = (UINT64)count * width;
    UINT readable;
    const BYTE *src;
    BYTE *dst;

    if (!count || offset + size > cl->cur_ib_view.SizeInBytes) return false;
    src = cl->ib_snapshot_source + offset;
    readable = readable_bytes_at(src, size);
    if (!(dst = xs_cmd_alloc_indirect_upload(cl->alloc, size, 0, &view->BufferLocation, NULL, NULL)))
        return false;
    if (readable && !xs_stage_copy_guarded(dst, src, readable)) readable = 0;
    if (readable < size) memset(dst + readable, 0, size - readable);
    view->Format = cl->cur_ib_fmt;
    view->SizeInBytes = size;
    return true;
}

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_sized_mirror(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size, struct xs_resource **native_res, UINT64 *native_offset)
{
    *native_res = NULL;
    return xs_va_to_host_sized_i(dev, xs_stage_context.list, xbox_va, byte_size, NULL, true, native_res, native_offset);
}

bool xs_placed_buffer_needs_mirror(const struct xs_resource *res,
        D3D12_GPU_VIRTUAL_ADDRESS xbox_va, UINT64 byte_size)
{
    UINT64 offset;

    if (!res || !res->is_placed_x || !res->cpu_ptr || res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        return false;
    offset = xbox_va - res->xbox_va;
    return offset < res->desc.Width && byte_size > res->desc.Width - offset
            && xs_mirror_readable_bytes_at((const BYTE *)res->cpu_ptr + offset, byte_size, NULL) == byte_size;
}

static D3D12_GPU_VIRTUAL_ADDRESS xs_resolve_buffer_va(struct xs_device *dev, struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        struct xs_resource *res, UINT64 off, UINT64 byte_size, struct xs_ia_binding *ia, bool mirror,
        struct xs_resource **native_res, UINT64 *native_offset)
{
    /* The host buffer stands for the first desc.Width bytes of the resource's address range only. An address past
     * it has no host bytes: host_va + off would point outside the buffer (an index buffer bound that way made the
     * driver compute a negative size: Xid 69, SET_INDEX_BUFFER_SIZE_A = 0xffffffff). The console reads the memory
     * at the address, so do that. */
    if (res && res->host_va && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && off >= res->desc.Width)
    {
        static LONG s_logs;
        LONG n = InterlockedIncrement(&s_logs);
        if (n <= 8 || !(n & (n - 1)))
            WARN("VA_PAST_BUFFER #%ld va=%#I64x res=%p base=%#I64x width=%I64u range=%I64u off=%I64u size=%I64u placed=%u\n",
                    (long)n, xbox_va, res, res->xbox_va, res->desc.Width, res->size_bytes, off, byte_size, (UINT)res->is_placed_x);
        res = NULL;
    }
    if (res && res->host_va)
    {
        /* An address-based SRV can extend across the end of an overlapping placed buffer.
         * Mirror its complete readable XMem range when the host buffer cannot contain it. */
        if (mirror && xs_placed_buffer_needs_mirror(res, xbox_va, byte_size))
            return xs_stage_mirror(dev, xbox_va, (const BYTE *)res->cpu_ptr + off, byte_size);
        /* Placed DEFAULT/UAV buffers with uav_buf_shadow are synced directly into res->host_res
         * at 64B cache-line granularity before every GPU submit (preserving GPU UAV writes!). */
        if (res->is_placed_x && res->cpu_ptr && !res->mapped_upload_ptr && !res->uav_buf_shadow && !res->sparse
                && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            return xs_stage_title_bytes(dev, cl, ia, mirror, xbox_va, (const BYTE *)res->cpu_ptr + off, byte_size);
        }
        if (res->is_placed_x && res->mapped_upload_ptr && res->cpu_ptr
                && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && off < res->desc.Width)
        {
            UINT64 rem = res->desc.Width - off;
            UINT64 sync_sz = byte_size ? byte_size : 65536;
            UINT64 avail;
            if (sync_sz > rem) sync_sz = rem;
            if (sync_sz > 8ull * 1024 * 1024) sync_sz = 8ull * 1024 * 1024;
            avail = readable_bytes_at((const BYTE *)res->cpu_ptr + off, sync_sz);
            if (avail)
                memcpy((BYTE *)res->mapped_upload_ptr + off, (const BYTE *)res->cpu_ptr + off, (SIZE_T)avail);
        }
        if (native_res)
        {
            *native_res = res;
            *native_offset = off;
        }
        return res->host_va + off;
    }

    return xs_stage_title_bytes(dev, cl, ia, mirror, xbox_va, (const void *)(ULONG_PTR)xbox_va, byte_size);
}

/* A Scarlett CBV is 16-byte aligned. Use a host buffer at its supported
 * Vulkan offset when it already holds all the bytes of the requested view. */
static D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_cbv_i(struct xs_device *dev, struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size, bool mirror, UINT32 *out_va_generation, struct xs_resource **out_resource);

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_cbv(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, UINT64 byte_size)
{
    return xs_va_to_host_cbv_i(cl->dev, cl, xbox_va, byte_size, false, NULL, NULL);
}

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_cbv_mirror(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size)
{
    return xs_va_to_host_cbv_i(dev, xs_stage_context.list, xbox_va, byte_size, true, NULL, NULL);
}

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_cbv_descriptor(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size, UINT32 *out_va_generation, struct xs_resource **out_resource)
{
    return xs_va_to_host_cbv_i(dev, xs_stage_context.list, xbox_va, byte_size, true, out_va_generation, out_resource);
}

static D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_cbv_i(struct xs_device *dev, struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
        UINT64 byte_size, bool mirror, UINT32 *out_va_generation, struct xs_resource **out_resource)
{
    UINT64 off = 0, avail, generation;
    struct xs_resource *res;

    if (out_va_generation) *out_va_generation = 0;
    if (out_resource) *out_resource = NULL;
    if (!xbox_va || !dev) return 0;

    if (dev->m_NullConstantBufferAddress && xbox_va == dev->m_NullConstantBufferAddress)
        return xbox_va;

    generation = out_va_generation ? ReadAcquire64(&dev->va_index.change) : 0;
    res = xs_va_lookup(dev, xbox_va, &off);
    /* past the host buffer: no host bytes there, read title memory at the address (see xs_va_to_host_sized) */
    if (res && res->host_va && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && off >= res->desc.Width)
        res = NULL;
    if (res && res->host_va)
    {
        D3D12_GPU_VIRTUAL_ADDRESS host_addr = res->host_va + off;
        bool unaligned = (host_addr & 255ull) != 0;
        bool device_backed = xs_buffer_has_current_host_backing(res);

        if (unaligned && device_backed && dev->host_uniform_buffer_limits.offset_alignment)
        {
            UINT32 alignment = max(16u, dev->host_uniform_buffer_limits.offset_alignment);
            UINT64 size = byte_size ? byte_size : 65536;

            if (!mirror && off < res->size_bytes) size = min(size, res->size_bytes - off);
            /* A sparse buffer's prefix was checked against the same host
             * alignment when its Vulkan buffer was created. */
            if (alignment < 256 && !(alignment & (alignment - 1)) && !((host_addr | off) & (alignment - 1))
                    && size <= res->desc.Width - off && size <= dev->host_uniform_buffer_limits.max_range)
                unaligned = false;
        }
        if (unaligned)
        {
            static LONG s_unaligned_cbv = 0;
            if (InterlockedIncrement(&s_unaligned_cbv) <= 5)
                TRACE("Unaligned Scarlett CBV #%ld va=%#I64x off=%#I64x host=%#I64x sz=%I64u -> staging 256B-aligned\n",
                        (long)s_unaligned_cbv, xbox_va, off, host_addr, byte_size);
        }
        if (!unaligned && !(res->is_placed_x && res->cpu_ptr && !res->mapped_upload_ptr
                && !res->uav_buf_shadow && !res->sparse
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
            else if (generation && device_backed && byte_size <= res->desc.Width - off)
                *out_va_generation = xs_native_buffer_va_generation(dev, generation);
            if (out_resource) *out_resource = res;
            return host_addr;
        }
        if (res->cpu_ptr)
        {
            UINT64 rem = (off < res->size_bytes) ? (res->size_bytes - off) : 0;
            UINT64 sz = byte_size ? byte_size : 65536;
            if (rem && sz > rem) sz = rem;
            if (sz > 65536) sz = 65536;
            return xs_stage_title_bytes(dev, cl, NULL, mirror, xbox_va, (const BYTE *)res->cpu_ptr + off, sz);
        }
        if (res->mapped_upload_ptr && off < res->desc.Width)
        {
            UINT64 rem = res->desc.Width - off;
            UINT64 sz = byte_size ? byte_size : 65536;
            if (sz > rem) sz = rem;
            if (sz > 65536) sz = 65536;
            return xs_stage_title_bytes(dev, cl, NULL, mirror, xbox_va, (const BYTE *)res->mapped_upload_ptr + off, sz);
        }
    }

    if (xbox_va & 255ull)
    {
        static LONG s_unaligned_raw_cbv = 0;
        if (InterlockedIncrement(&s_unaligned_raw_cbv) <= 5)
            TRACE("Unaligned raw Scarlett CBV #%ld va=%#I64x sz=%I64u -> staging 256B-aligned\n",
                    (long)s_unaligned_raw_cbv, xbox_va, byte_size);
    }
    return xs_stage_title_bytes(dev, cl, NULL, mirror, xbox_va, (const void *)(ULONG_PTR)xbox_va, byte_size ? byte_size : 65536);
}

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS xbox_va)
{
    return xs_va_to_host_sized_i(dev, NULL, xbox_va, 0, NULL, false, NULL, NULL);
}

D3D12_GPU_VIRTUAL_ADDRESS xs_va_to_host_root_view(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, bool writable)
{
    struct xs_device *dev = cl->dev;
    UINT64 off = 0;
    struct xs_resource *res;

    if (!xbox_va || !dev) return 0;
    res = xs_find_or_create_raw_va(dev, xbox_va, &off);
    if (writable && res && res->host_va
            && (res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || off < res->desc.Width))
        return res->host_va + off;
    if (xbox_va == dev->m_NullConstantBufferAddress) return xbox_va;
    return xs_resolve_buffer_va(dev, cl, xbox_va, res, off, writable ? 65536 : 0, NULL, false, NULL, NULL);
}

/* Sampled checksums miss isolated writes in vertex and index data. Hash every
 * byte, including the length; when copying, hash the snapshot actually stored. */
static bool xs_linear_checksum(void *dst, const void *src, UINT64 size, UINT64 *checksum)
{
    struct xs_h128 h;
    if (!xs_hash128_guarded(dst, src, size, &h)) return false;
    *checksum = h.lo ^ h.hi;
    return true;
}

/* Sample a large texture span without reading all of its cache lines. */
static UINT64 xs_sample_texture_checksum(const void *ptr, UINT64 size)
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

/* upload_lock serializes reservations through submission. Each chunk belongs to a
 * single batch until its queue signals completion, including chunks filled before
 * the end of the command list. */
struct xs_upload_chunk
{
    struct xs_upload_chunk *next;
    ID3D12Resource *buf;
    BYTE *ptr;
    UINT64 size, used, reserved;
    /* Only the first chunk of a submitted batch owns the fence reference. */
    struct
    {
        struct xs_upload_chunk *next, *tail;
        ID3D12Fence *fence;
        UINT64 value, max_size;
    } pending;
};

#define XS_WATCH_COPY_REGIONS 256u
#define XS_WATCH_SCATTER_REGIONS 4096u
#define XS_WATCH_SCATTER_MIN_RANGES 256u
#define XS_WATCH_SCATTER_BLOCK 64u
#define XS_WATCH_SCATTER_MAX_COPY (8 * XS_WATCH_SCATTER_BLOCK)
#define XS_WATCH_SCATTER_WINDOW (64ull << 20)

typedef HRESULT (CDECL *xs_dispatch_buffer_upload_fn)(ID3D12GraphicsCommandList *, ID3D12RootSignature *,
        ID3D12PipelineState *, unsigned int, const struct vkd3d_raw_buffer_range *);

struct xs_watch_scatter
{
    xs_dispatch_buffer_upload_fn dispatch, vector_dispatch;
    ID3D12RootSignature *root;
    ID3D12PipelineState *pipeline, *vector_pipeline;
    VkBufferCopy regions[XS_WATCH_SCATTER_REGIONS];
};

bool xs_record_linear_upload(struct xs_cmd_list *cl, ID3D12Resource *source, UINT offset,
        struct xs_resource *target, UINT size)
{
    static const D3D12_ROOT_PARAMETER parameters[] =
    {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants.Num32BitValues = 1},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV},
    };
    const D3D12_ROOT_SIGNATURE_DESC root = {.NumParameters = ARRAY_SIZE(parameters), .pParameters = parameters};
    struct vkd3d_raw_buffer_range views[] =
    {
        {source, offset, (UINT64)size + VKD3D_DEFERRED_COPY_HEADER_SIZE},
        {target->host_res, 0, target->desc.Width & ~(UINT64)3},
    };
    struct xs_device *dev = cl->dev;
    HMODULE backend = GetModuleHandleW(L"wined3d.dll");
    xs_dispatch_buffer_upload_fn dispatch;

    if (!backend || !(dispatch = (void *)GetProcAddress(backend, "vkd3d_dispatch_linear_buffer_upload")))
        return false;
    if (!__atomic_load_n(&dev->linear_upload_attempted, __ATOMIC_ACQUIRE))
    {
        xs_dev_lock_enter(&dev->lock);
        if (!dev->linear_upload_attempted)
        {
            HRESULT (CDECL *create_root)(ID3D12Device *, const D3D12_ROOT_SIGNATURE_DESC *, ID3D12RootSignature **);
            struct xs_spirv_result shader;

            create_root = (void *)GetProcAddress(backend, "vkd3d_create_compute_root_signature");
            if (create_root && SUCCEEDED(create_root(dev->host_dev0, &root, &dev->linear_upload_root))
                    && xs_spirv_build_linear_upload_cs(&shader))
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {.pRootSignature = dev->linear_upload_root,
                        .CS = {shader.words, shader.word_count * sizeof(*shader.words)}};
                ID3D12Device2_CreateComputePipelineState(dev->host_dev, &desc, &IID_ID3D12PipelineState,
                        (void **)&dev->linear_upload_pso);
                HeapFree(GetProcessHeap(), 0, shader.words);
            }
            __atomic_store_n(&dev->linear_upload_attempted, true, __ATOMIC_RELEASE);
        }
        LeaveCriticalSection(&dev->lock);
    }
    return dev->linear_upload_pso && xs_cmd_alloc_keep_indirect_source(cl->alloc, target)
            && SUCCEEDED(dispatch((ID3D12GraphicsCommandList *)cl->host_cl,
                    dev->linear_upload_root, dev->linear_upload_pso, size / 4, views));
}

static ID3D12PipelineState *xs_create_watch_scatter_pipeline(struct xs_device *dev, ID3D12RootSignature *root,
        bool vector, bool pairs)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {.pRootSignature = root};
    ID3D12PipelineState *pipeline = NULL;
    struct xs_spirv_result shader;
    HRESULT hr;

    if (!xs_spirv_build_watch_scatter_cs(&shader, vector, pairs)) return NULL;
    desc.CS = (D3D12_SHADER_BYTECODE){shader.words, shader.word_count * sizeof(*shader.words)};
    hr = ID3D12Device2_CreateComputePipelineState(dev->host_dev, &desc, &IID_ID3D12PipelineState, (void **)&pipeline);
    HeapFree(GetProcessHeap(), 0, shader.words);
    return SUCCEEDED(hr) ? pipeline : NULL;
}

void xs_device_init_watch_scatter(struct xs_device *dev)
{
    static const D3D12_ROOT_PARAMETER parameters[] =
    {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants.Num32BitValues = 1},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV, .Descriptor.ShaderRegister = 1},
    };
    const D3D12_ROOT_SIGNATURE_DESC root_desc = {.NumParameters = ARRAY_SIZE(parameters), .pParameters = parameters};
    HRESULT (CDECL *create_root)(ID3D12Device *, const D3D12_ROOT_SIGNATURE_DESC *, ID3D12RootSignature **);
    const char *option = XS_GETENV("XS_WATCH_SCATTER");
    struct xs_watch_scatter *scatter;
    HMODULE backend;

    if ((option && !strcmp(option, "0")) || !(backend = GetModuleHandleW(L"wined3d.dll"))
            || !(create_root = (void *)GetProcAddress(backend, "vkd3d_create_compute_root_signature"))
            || !(scatter = calloc(1, sizeof(*scatter))))
        return;
    if ((scatter->dispatch = (void *)GetProcAddress(backend, "vkd3d_dispatch_buffer_upload"))
            && SUCCEEDED(create_root(dev->host_dev0, &root_desc, &scatter->root))
            && (scatter->pipeline = xs_create_watch_scatter_pipeline(dev, scatter->root, false, false)))
    {
        scatter->vector_dispatch = (void *)GetProcAddress(backend, "vkd3d_dispatch_vector_buffer_upload_pairs");
        if (scatter->vector_dispatch)
        {
            scatter->vector_pipeline = xs_create_watch_scatter_pipeline(dev, scatter->root, true, true);
            if (scatter->vector_pipeline) TRACE("Enabled paired indices for vector upload scatter.\n");
        }
        if (!scatter->vector_pipeline && (scatter->vector_dispatch = (void *)GetProcAddress(backend,
                "vkd3d_dispatch_vector_buffer_upload")))
            scatter->vector_pipeline = xs_create_watch_scatter_pipeline(dev, scatter->root, true, false);
        dev->watch_scatter = scatter;
        return;
    }
    if (scatter->root) ID3D12RootSignature_Release(scatter->root);
    free(scatter);
}

static struct xs_upload_chunk *xs_create_upload_chunk(struct xs_device *dev, UINT64 size)
{
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1 };
    D3D12_RESOURCE_DESC rd = {0};
    struct xs_upload_chunk *chunk;
    void *ptr;

    if (!(chunk = calloc(1, sizeof(*chunk)))) return NULL;
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(xs_dbg_ccr(__LINE__, dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&chunk->buf))
            || FAILED(ID3D12Resource_Map(chunk->buf, 0, NULL, &ptr)) || !ptr)
    {
        if (chunk->buf) ID3D12Resource_Release(chunk->buf);
        free(chunk);
        return NULL;
    }
    chunk->ptr = ptr;
    chunk->size = size;
    return chunk;
}

static struct xs_upload_chunk *xs_take_free_upload(struct xs_device *dev, UINT64 size)
{
    struct xs_upload_chunk **link, *chunk;

    for (link = &dev->upload_pool; (chunk = *link); link = &chunk->next)
    {
        if (chunk->size < size) continue;
        *link = chunk->next;
        return chunk;
    }
    return NULL;
}

static bool xs_reclaim_upload_batch(struct xs_device *dev, UINT64 size)
{
    struct xs_upload_chunk **link, *batch;

    for (link = &dev->upload_pending; (batch = *link); link = &batch->pending.next)
    {
        /* Submissions on different queues can retire out of order. */
        if (batch->pending.max_size < size
                || ID3D12Fence_GetCompletedValue(batch->pending.fence) < batch->pending.value) continue;
        *link = batch->pending.next;
        ID3D12Fence_Release(batch->pending.fence);
        batch->pending.fence = NULL;
        batch->pending.tail->next = dev->upload_pool;
        dev->upload_pool = batch;
        return true;
    }
    return false;
}

static struct xs_upload_chunk *xs_reserve_upload(struct xs_device *dev, UINT64 size, UINT64 alignment,
        UINT64 *offset)
{
    struct xs_upload_chunk *chunk = dev->upload_recording;
    UINT64 start = chunk ? (chunk->used + alignment - 1) & ~(alignment - 1) : 0;

    if (!chunk || start > chunk->size || size > chunk->size - start)
    {
        /* Most submissions stage small buffer changes. Large detiled subresources
         * get dedicated, 64 KiB-aligned chunks. */
        UINT64 want = max(4ull << 20, (size + 65535) & ~65535ull);
        if (!(chunk = xs_take_free_upload(dev, want)) && xs_reclaim_upload_batch(dev, want))
            chunk = xs_take_free_upload(dev, want);
        if (!chunk && !(chunk = xs_create_upload_chunk(dev, want))) return NULL;
        chunk->next = dev->upload_recording;
        dev->upload_recording = chunk;
        start = 0;
    }
    *offset = start;
    chunk->used = start + size;
    chunk->reserved += size;
    return chunk;
}

void *xs_reserve_upload_address(struct xs_device *dev, UINT64 size, UINT64 alignment,
        struct xs_upload_address_span *span)
{
    struct xs_upload_chunk *chunk;
    UINT64 offset;

    if (!(chunk = xs_reserve_upload(dev, size, alignment, &offset))) return NULL;
    span->chunk = chunk;
    span->address = ID3D12Resource_GetGPUVirtualAddress(chunk->buf) + offset;
    span->offset = offset;
    span->size = size;
    return chunk->ptr + offset;
}

/* Resize only the last reservation in the current, locked recording. */
void *xs_resize_upload_address(struct xs_device *dev, struct xs_upload_address_span *span, UINT64 size)
{
    struct xs_upload_chunk *chunk = span->chunk;

    if (!chunk || chunk != dev->upload_recording || chunk->used != span->offset + span->size
            || size > chunk->size - span->offset) return NULL;
    chunk->used = span->offset + size;
    chunk->reserved = chunk->reserved - span->size + size;
    span->size = size;
    return chunk->ptr + span->offset;
}

void xs_device_retire_uploads(struct xs_device *dev, ID3D12Fence *fence, UINT64 value)
{
    struct xs_upload_chunk *chunk, *chunks = NULL, *tail = dev->upload_recording;
    UINT64 reserved = 0, max_size = 0;

    if (!tail) return;
    while ((chunk = dev->upload_recording))
    {
        dev->upload_recording = chunk->next;
        reserved += chunk->reserved;
        max_size = max(max_size, chunk->size);
        chunk->reserved = 0;
        chunk->next = chunks;
        chunks = chunk;
    }
    if (fence)
    {
        ID3D12Fence_AddRef(fence);
        chunks->pending.next = dev->upload_pending;
        chunks->pending.tail = tail;
        chunks->pending.fence = fence;
        chunks->pending.value = value;
        chunks->pending.max_size = max_size;
        dev->upload_pending = chunks;
    }
    else
    {
        tail->next = dev->upload_pool;
        dev->upload_pool = chunks;
    }
    if (reserved) __atomic_fetch_add(&dev->upload_bytes, (LONG64)reserved, __ATOMIC_RELAXED);
}

static void xs_destroy_upload_chunks(struct xs_upload_chunk *chunk)
{
    while (chunk)
    {
        struct xs_upload_chunk *next = chunk->next;

        ID3D12Resource_Unmap(chunk->buf, 0, NULL);
        ID3D12Resource_Release(chunk->buf);
        free(chunk);
        chunk = next;
    }
}

static void xs_watch_workers_cleanup(struct xs_device *dev);

void xs_device_destroy_uploads(struct xs_device *dev)
{
    struct xs_upload_chunk *batch;

    if (dev->linear_upload_pso) ID3D12PipelineState_Release(dev->linear_upload_pso);
    if (dev->linear_upload_root) ID3D12RootSignature_Release(dev->linear_upload_root);
    if (dev->watch_scatter)
    {
        ID3D12PipelineState_Release(dev->watch_scatter->pipeline);
        if (dev->watch_scatter->vector_pipeline) ID3D12PipelineState_Release(dev->watch_scatter->vector_pipeline);
        ID3D12RootSignature_Release(dev->watch_scatter->root);
        free(dev->watch_scatter);
    }
    xs_device_retire_uploads(dev, NULL, 0);
    while ((batch = dev->upload_pending))
    {
        dev->upload_pending = batch->pending.next;
        ID3D12Fence_Release(batch->pending.fence);
        xs_destroy_upload_chunks(batch);
    }
    xs_destroy_upload_chunks(dev->upload_pool);
    dev->upload_pool = NULL;
    if (dev->uav_upload_snapshot) VirtualFree(dev->uav_upload_snapshot, 0, MEM_RELEASE);
    xs_watch_workers_cleanup(dev);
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

    if (!res->is_tiled && layout->Planes == 1 && sub_cnt == 1 && !res->host_base_mip
            && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && res->desc.SampleDesc.Count == 1
            && !(res->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            && (res->desc.Format == DXGI_FORMAT_R8_UNORM || res->desc.Format == DXGI_FORMAT_A8_UNORM)
            && pl->MipLayout[0].WidthElements == res->desc.Width
            && pl->MipLayout[0].HeightElements == res->desc.Height
            && pl->MipLayout[0].PitchBytes == pl->MipLayout[0].PaddedWidthElements
            && (UINT64)pl->MipLayout[0].PitchBytes * res->desc.Height <= res->xg_sub_len[0])
        res->xg_linear_plane_pitch = pl->MipLayout[0].PitchBytes;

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

/* Exact mirrors can share a page, or even a base address with different
 * widths. Both lookups require the full VA and the guest width to match.
 * Overlap queries use raw_range_index independently. */
static UINT32 xs_raw_view_hash(UINT64 va, UINT64 width)
{
    UINT64 x = va ^ (width * 0x9e3779b97f4a7c15ull);

    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    return (UINT32)(x ^ (x >> 31)) & (XS_RAW_HASH_BUCKETS - 1u);
}

static void xs_raw_enqueue_dirty_locked(struct xs_device *dev, struct xs_resource *res)
{
    if (!dev || !res || !res->is_raw_placed || res->sparse || res->in_raw_dirty_list) return;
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
    dev->raw_dirty_list[dev->raw_dirty_count] = res;
    __atomic_store_n(&dev->raw_dirty_count, dev->raw_dirty_count + 1u, __ATOMIC_RELEASE);
    res->in_raw_dirty_list = true;
}

static void xs_mark_remapped_resource(struct xs_device *dev, struct xs_resource *res, ULONGLONG now_ms)
{
    if (res->is_raw_placed)
    {
        if (res->sparse) return;
        if (__atomic_load_n(&res->raw_idle, __ATOMIC_ACQUIRE))
        {
            /* Dead/unnamed raw copy: defer dirtying until/unless a view resurrects it. */
            __atomic_store_n(&res->raw_deferred_remap, true, __ATOMIC_RELEASE);
            return;
        }
    }
    xs_resource_mark_cpu_dirty(res);
    res->last_scan_ms = 0;
    res->last_change_ms = now_ms;
    __atomic_store_n(&res->texture_upload_epoch, 0, __ATOMIC_RELEASE);
    if (res->is_raw_placed) xs_raw_enqueue_dirty_locked(dev, res);
}

static bool xs_va_overlaps(UINT64 base, UINT64 size, UINT64 start, UINT64 end)
{
    return size && base < end && (base >= start || start - base < size);
}

static void xs_mark_remapped_bucket(struct xs_device *dev, const struct xs_va_index *ix, UINT32 head,
        UINT64 start, UINT64 end, UINT64 page, UINT32 shift, ULONGLONG now_ms)
{
    while (head)
    {
        const struct xs_va_index_ent *entry = &ix->ents[head];

        /* Each entry is present in every bucket touched by its range.
         * Mark it through the first page of the overlap, including aliases. */
        if (entry->res && (!entry->res->is_raw_placed || entry->res->raw_index != ~0u)
                && xs_va_overlaps(entry->base, entry->size, start, end)
                && (!shift || (max(entry->base, start) >> shift) == page))
            xs_mark_remapped_resource(dev, entry->res, now_ms);
        head = entry->next;
    }
}

/* The 8 MiB cutoff for inserting a resource in the small buckets need
 * not limit the span of a query. Keep the short walk for small spans.
 * For wider ones, budget one scattered bucket probe per cache line of
 * pointers a linear scan would read, at most one table's worth. */
static bool xs_va_use_range_index(const struct xs_device *dev, const struct xs_va_index *ix,
        UINT64 start, UINT64 end)
{
    UINT32 count = ix == &dev->raw_range_index ? dev->raw_placed_count : dev->va_count;
    UINT64 pages = ((end - 1) >> 16) - (start >> 16) + 1;

    return ix->small_heads && (end - start <= (8ull << 20)
            || (pages <= count / 8 && pages <= (1u << XS_VAI_SMALL_BITS)));
}

/* The device lock protects both indexes and the lifetime of their entries. */
static bool xs_mark_remapped_index(struct xs_device *dev, const struct xs_va_index *ix,
        UINT64 start, UINT64 end, ULONGLONG now_ms)
{
    UINT64 page;

    if (!xs_va_use_range_index(dev, ix, start, end)) return false;
    for (page = start >> 16; page <= (end - 1) >> 16; ++page)
        xs_mark_remapped_bucket(dev, ix, ix->small_heads[xs_vai_hash(page, XS_VAI_SMALL_BITS)], start, end, page, 16, now_ms);
    for (page = start >> 24; page <= (end - 1) >> 24; ++page)
        xs_mark_remapped_bucket(dev, ix, ix->large_heads[xs_vai_hash(page, XS_VAI_LARGE_BITS)], start, end, page, 24, now_ms);
    xs_mark_remapped_bucket(dev, ix, ix->huge_head, start, end, 0, 0, now_ms);
    return true;
}

/* XS_ALIAS_TRACE=1 (debug): name every placed texture whose title bytes a GPU-timeline write (fill, memory copy,
 * label) covers, and every GPU-writable texture uploaded from title memory. The GPU copy of such a write goes to
 * the newest resource at the address only, while every alias on the console sees it; another alias picks the
 * bytes up through a whole-texture upload of title memory at a later submission. One line per event, capped. */
bool xs_alias_trace_enabled(void)
{
    static int on = -1;
    if (on < 0) on = XS_GETENV("XS_ALIAS_TRACE") ? 1 : 0;
    return on;
}

static bool xs_alias_trace_take(void)
{
    static LONG lines;
    return InterlockedIncrement(&lines) <= 200000;
}

static void xs_alias_trace_bucket(struct xs_device *dev, const struct xs_va_index *ix, UINT32 head, UINT64 start,
        UINT64 end, UINT64 page, UINT32 shift, const struct xs_resource *target, const char *what)
{
    while (head)
    {
        const struct xs_va_index_ent *entry = &ix->ents[head];
        const struct xs_resource *res = entry->res;

        if (res && res != target && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
                && xs_va_overlaps(entry->base, entry->size, start, end)
                && (!shift || (max(entry->base, start) >> shift) == page) && xs_alias_trace_take())
            ERR("ALIAS_WRITE f=%I64u %s va=%#I64x size=%#I64x tex=%#I64x tex_size=%#I64x fmt=%u %I64ux%u mips=%u "
                    "flags=%#x covers=%u target=%s\n", dev->dbg_present_count, what, start, end - start,
                    entry->base, entry->size, res->desc.Format, res->desc.Width, res->desc.Height,
                    res->desc.MipLevels, res->desc.Flags, start <= entry->base && end - entry->base >= entry->size,
                    !target ? "none" : target->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? "buffer" : "texture");
        head = entry->next;
    }
}

void xs_trace_timeline_write(struct xs_device *dev, UINT64 va, UINT64 size, const struct xs_resource *target,
        const char *what)
{
    struct xs_va_index *ix;
    UINT64 page, end;

    if (!dev || !va || !size || size > UINT64_MAX - va || !xs_alias_trace_enabled()) return;
    ix = &dev->va_index;
    end = va + size;
    AcquireSRWLockShared(&ix->lock);
    if (ix->small_heads && size <= (8ull << 20))
    {
        for (page = va >> 16; page <= (end - 1) >> 16; ++page)
            xs_alias_trace_bucket(dev, ix, ix->small_heads[xs_vai_hash(page, XS_VAI_SMALL_BITS)], va, end, page, 16,
                    target, what);
        for (page = va >> 24; page <= (end - 1) >> 24; ++page)
            xs_alias_trace_bucket(dev, ix, ix->large_heads[xs_vai_hash(page, XS_VAI_LARGE_BITS)], va, end, page, 24,
                    target, what);
        xs_alias_trace_bucket(dev, ix, ix->huge_head, va, end, 0, 0, target, what);
    }
    ReleaseSRWLockShared(&ix->lock);
}

static bool xs_tex_is_gpu_owned(const struct xs_resource *res)
{
    if (!res || res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return true;
    if (res->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
            | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
            | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        return true;
    return __atomic_load_n(&res->gpu_written, __ATOMIC_ACQUIRE);
}

static bool xs_va_bucket_has_gpu_tex(const struct xs_va_index *ix, UINT32 head, UINT64 va)
{
    for (; head; head = ix->ents[head].next)
    {
        const struct xs_va_index_ent *e = &ix->ents[head];
        const struct xs_resource *r = e->res;
        if (r && r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
                && va >= e->base && va < e->base + e->size && xs_tex_is_gpu_owned(r))
            return true;
    }
    return false;
}

static bool xs_va_has_gpu_tex_locked(const struct xs_device *dev, UINT64 va)
{
    const struct xs_va_index *ix = &dev->va_index;
    UINT32 i;
    if (!va) return false;
    if (ix->small_heads && !dev->va_range_incomplete)
    {
        if (xs_va_bucket_has_gpu_tex(ix, ix->small_heads[xs_vai_hash(va >> 16, XS_VAI_SMALL_BITS)], va)) return true;
        if (xs_va_bucket_has_gpu_tex(ix, ix->large_heads[xs_vai_hash(va >> 24, XS_VAI_LARGE_BITS)], va)) return true;
        return xs_va_bucket_has_gpu_tex(ix, ix->huge_head, va);
    }
    for (i = 0; i < dev->va_count; ++i)
    {
        const struct xs_va_node *n = &dev->va_nodes[i];
        if (n->res && n->res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
                && va >= n->base && va < n->base + n->size && xs_tex_is_gpu_owned(n->res))
            return true;
    }
    return false;
}

static void xs_mark_stream_dirty_resource_locked(struct xs_device *dev, struct xs_resource *res, UINT32 kind)
{
    if (!res || res->sparse) return;
    if (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        if (kind == GAMEOS_TEX_EVENT_UNMAP)
        {
            if (res->static_upload_prev)
            {
                res->static_upload_read_epoch.sequence = 0;
                res->static_upload_watch_epoch.sequence = 0;
            }
            return;
        }
        xs_resource_mark_cpu_dirty(res);
        res->last_scan_ms = 0;
        if (res->static_upload_prev)
        {
            res->static_upload_initial = true;
            res->static_upload_clean_streak = 0;
            res->static_upload_read_epoch.sequence = 0;
        }
        else if (res->is_raw_placed)
        {
            if (__atomic_load_n(&res->raw_idle, __ATOMIC_ACQUIRE))
            {
                __atomic_store_n(&res->raw_deferred_dirty, true, __ATOMIC_RELEASE);
                return;
            }
            xs_raw_enqueue_dirty_locked(dev, res);
        }
        if (res->uav_buf_shadow)
        {
            /* Present can drain events while a submission is scanning its
             * snapshot. Leave uav_watch_initial to the upload thread. */
            if (res->wbuf_idx < dev->wbuf_count && dev->wbuf_cache[res->wbuf_idx] == res)
                dev->wbuf_changed_groups |= xs_watch_slot_group(res->wbuf_idx);
            else
                dev->wbuf_changed_groups = ~0ull;
            res->uav_watch_notified = true;
            dev->placed_watch_notified = true;
        }
        return;
    }
    if (kind == GAMEOS_TEX_EVENT_UNMAP || xs_tex_is_gpu_owned(res)) return;
    if (res->is_raw_placed && __atomic_load_n(&res->raw_idle, __ATOMIC_ACQUIRE))
    {
        /* Dead/unnamed raw copy: skip dirty enqueue unless a new view resurrects it. */
        __atomic_store_n(&res->raw_deferred_dirty, true, __ATOMIC_RELEASE);
        return;
    }
    if (kind == GAMEOS_TEX_EVENT_MAP && res->is_raw_placed && xs_va_has_gpu_tex_locked(dev, res->xbox_va))
        return;
    __atomic_store_n(&res->stream_dirty, true, __ATOMIC_RELEASE);
    res->last_scan_ms = 0;
    if (res->is_raw_placed) xs_raw_enqueue_dirty_locked(dev, res);
}

static void xs_mark_stream_dirty_bucket(struct xs_device *dev, const struct xs_va_index *ix, UINT32 head,
        UINT64 start, UINT64 end, UINT64 page, UINT32 shift, UINT32 kind)
{
    while (head)
    {
        const struct xs_va_index_ent *entry = &ix->ents[head];
        if (entry->res && (!entry->res->is_raw_placed || entry->res->raw_index != ~0u)
                && xs_va_overlaps(entry->base, entry->size, start, end)
                && (!shift || (max(entry->base, start) >> shift) == page))
            xs_mark_stream_dirty_resource_locked(dev, entry->res, kind);
        head = entry->next;
    }
}

static bool xs_mark_stream_dirty_index(struct xs_device *dev, const struct xs_va_index *ix,
        UINT64 start, UINT64 end, UINT32 kind)
{
    UINT64 page;
    if (!xs_va_use_range_index(dev, ix, start, end)) return false;
    for (page = start >> 16; page <= (end - 1) >> 16; ++page)
        xs_mark_stream_dirty_bucket(dev, ix, ix->small_heads[xs_vai_hash(page, XS_VAI_SMALL_BITS)], start, end, page, 16, kind);
    for (page = start >> 24; page <= (end - 1) >> 24; ++page)
        xs_mark_stream_dirty_bucket(dev, ix, ix->large_heads[xs_vai_hash(page, XS_VAI_LARGE_BITS)], start, end, page, 24, kind);
    xs_mark_stream_dirty_bucket(dev, ix, ix->huge_head, start, end, 0, 0, kind);
    return true;
}

static xs_direct_graphics_call xs_watch_graphics_call(void);

void xs_device_drain_texture_events(struct xs_device *dev)
{
    static int s_off = -1;
    struct
    {
        struct gameos_texture_event_batch hdr;
        struct gameos_texture_event events[GAMEOS_TEX_EVENT_CAPACITY];
    } *buf;
    xs_direct_graphics_call call;
    UINT32 e, i;

    if (!dev) return;
    if (s_off < 0) s_off = XS_GETENV("XS_NO_TEX_EVENTS") ? 1 : 0;
    if (s_off) return;
    call = xs_watch_graphics_call();
    if (!call) return;
    buf = HeapAlloc(GetProcessHeap(), 0, sizeof(*buf));
    if (!buf) return;
    buf->hdr.count = 0;
    buf->hdr.overflow = 0;
    if (call(GAMEOS_DRAIN_TEXTURE_EVENTS, NULL, 0, buf, sizeof(*buf)) != 0
            || (!buf->hdr.count && !buf->hdr.overflow))
    {
        HeapFree(GetProcessHeap(), 0, buf);
        return;
    }

    xs_dev_lock_enter(&dev->lock);
    for (e = 0; e < buf->hdr.count; ++e)
    {
        UINT64 start = buf->events[e].start, end = buf->events[e].end;
        UINT32 kind = buf->events[e].kind;
        if (end <= start) continue;
        if (dev->va_range_incomplete || !xs_mark_stream_dirty_index(dev, &dev->va_index, start, end, kind))
        {
            for (i = 0; i < dev->va_count; ++i)
            {
                const struct xs_va_node *node = &dev->va_nodes[i];
                if (node->res && xs_va_overlaps(node->base, node->size, start, end))
                    xs_mark_stream_dirty_resource_locked(dev, node->res, kind);
            }
        }
        if (dev->raw_placed_count && end > dev->raw_va_min && start < dev->raw_va_max
                && (dev->raw_range_incomplete || !xs_mark_stream_dirty_index(dev, &dev->raw_range_index, start, end, kind)))
        {
            for (i = 0; i < dev->raw_placed_count; ++i)
            {
                struct xs_resource *res = dev->raw_placed_res[i];
                if (res && xs_va_overlaps(res->xbox_va, res->size_bytes, start, end))
                    xs_mark_stream_dirty_resource_locked(dev, res, kind);
            }
        }
    }
    if (buf->hdr.overflow)
    {
        UINT32 lost = buf->hdr.overflow;
        UINT32 kind;

        /* A storage write through an alias can leave every watched PTE
         * clean. Once its address is lost, repair both registries before
         * the next submission. Use the normal ownership and idle checks.
         * Storage subsumes map, but an unmap also invalidates watch epochs.
         * A legacy producer only reports that some events were dropped. */
        if (lost & 1u)
            lost |= GAMEOS_TEX_EVENT_LOST(GAMEOS_TEX_EVENT_STORAGE) | GAMEOS_TEX_EVENT_LOST(GAMEOS_TEX_EVENT_UNMAP);
        if (lost & GAMEOS_TEX_EVENT_LOST(GAMEOS_TEX_EVENT_STORAGE))
            lost &= ~GAMEOS_TEX_EVENT_LOST(GAMEOS_TEX_EVENT_MAP);
        for (kind = GAMEOS_TEX_EVENT_STORAGE; kind <= GAMEOS_TEX_EVENT_UNMAP; ++kind)
        {
            if (!(lost & GAMEOS_TEX_EVENT_LOST(kind))) continue;
            for (i = 0; i < dev->va_count; ++i)
                xs_mark_stream_dirty_resource_locked(dev, dev->va_nodes[i].res, kind);
            for (i = 0; i < dev->raw_placed_count; ++i)
                xs_mark_stream_dirty_resource_locked(dev, dev->raw_placed_res[i], kind);
        }
    }
    LeaveCriticalSection(&dev->lock);
    HeapFree(GetProcessHeap(), 0, buf);
}

void xs_device_mark_va_range_dirty(struct xs_device *dev, UINT64 dst_va, UINT64 len_bytes)
{
    UINT32 i;
    UINT64 dst_end;
    ULONGLONG now_ms;

    if (!dev || !dst_va || !len_bytes || len_bytes > UINT64_MAX - dst_va) return;
    dst_end = dst_va + len_bytes;
    now_ms = GetTickCount64();

    xs_dev_lock_enter(&dev->lock);
    if (dev->va_range_incomplete || !xs_mark_remapped_index(dev, &dev->va_index, dst_va, dst_end, now_ms))
        for (i = 0; i < dev->va_count; ++i)
        {
            const struct xs_va_node *node = &dev->va_nodes[i];

            if (node->res && xs_va_overlaps(node->base, node->size, dst_va, dst_end))
                xs_mark_remapped_resource(dev, node->res, now_ms);
        }
    if (dev->raw_placed_count && dst_end > dev->raw_va_min && dst_va < dev->raw_va_max
            && (dev->raw_range_incomplete || !xs_mark_remapped_index(dev, &dev->raw_range_index, dst_va, dst_end, now_ms)))
        for (i = 0; i < dev->raw_placed_count; ++i)
        {
            struct xs_resource *res = dev->raw_placed_res[i];

            if (res && xs_va_overlaps(res->xbox_va, res->size_bytes, dst_va, dst_end))
                xs_mark_remapped_resource(dev, res, now_ms);
        }
    LeaveCriticalSection(&dev->lock);
}

/* Table membership protects the allocation under the device lock. The last
 * Release may already have started destruction and be waiting to unregister. */
static bool xs_try_addref_locked(struct xs_unknown_hdr *hdr)
{
    LONG refs;
    do
    {
        refs = hdr->m_RefCount;
        if (refs <= 0) return false;
    } while (InterlockedCompareExchange(&hdr->m_RefCount, refs + 1, refs) != refs);
    return true;
}

#define XS_TEXTURE_CHECKSUM_SEED 14695981039346656037ull

static UINT64 xs_texture_fold_checksum(UINT64 checksum, UINT64 span)
{
    return checksum ^ (span + 0x9e3779b97f4a7c15ull + (checksum << 6) + (checksum >> 2));
}

static UINT64 xs_texture_finish_checksum(UINT64 checksum, UINT64 mask, UINT32 count)
{
    return checksum ^ (mask * 0x517cc1b727220a95ull) ^ ((UINT64)count << 48);
}

static bool xs_probe_linear_texture(const struct xs_resource *res, UINT64 *probe)
{
    volatile bool complete = true;

    __TRY
    {
        *probe = xs_sample_texture_checksum((const BYTE *)res->cpu_ptr + res->xg_sub_off[0], res->xg_sub_len[0]);
    }
    __EXCEPT_PAGE_FAULT
    {
        complete = false;
    }
    __ENDTRY
    return complete;
}

/* Collection is serialized and each worker owns its current texture's scan
 * state. Guard the data reads even when the protection stamp is current. */
static bool xs_texture_scan_contents(const struct xs_resource *res, UINT32 start_sub, UINT64 readable_prefix,
        bool whole_readable, UINT64 *mask, UINT32 *count, UINT64 *checksum)
{
    UINT64 previous_offset = 0, previous_size = 0, span_checksum = 0;
    volatile bool complete = true;
    bool span_readable = false;
    UINT32 sub;

    __TRY
    {
        for (sub = start_sub; sub < res->xg_sub_count; ++sub)
        {
            UINT64 offset = res->xg_sub_off[sub], size = res->xg_sub_len[sub];

            if (!size) continue;
            /* Packed mips can name the same tiled span. Fold every logical mip. */
            if (offset != previous_offset || size != previous_size)
            {
                const BYTE *src = (const BYTE *)res->cpu_ptr + offset;

                previous_offset = offset;
                previous_size = size;
                span_readable = (offset <= readable_prefix && size <= readable_prefix - offset)
                        || is_memory_readable(src, size);
                if (span_readable)
                {
                    if (res->is_tiled) span_checksum = xs_sample_texture_checksum(src, size);
                    else if (!xs_linear_checksum(NULL, src, size, &span_checksum))
                    {
                        complete = false;
                        break;
                    }
                }
                else if (whole_readable)
                {
                    complete = false;
                    break;
                }
            }
            if (!span_readable) continue;
            if (!whole_readable)
            {
                if (sub < 64) *mask |= 1ull << sub;
                ++*count;
            }
            *checksum = xs_texture_fold_checksum(*checksum, span_checksum);
        }
    }
    __EXCEPT_PAGE_FAULT
    {
        complete = false;
    }
    __ENDTRY
    return complete;
}

/* A changed sample already requires packing. In that case only reject
 * unpopulated pages, without hashing the entire mip chain a second time. */
static bool xs_texture_check_stream(const struct xs_resource *res, UINT32 start_sub,
        bool whole_readable, UINT64 readable_mask, UINT64 *full_out, bool *all_zero_out)
{
    UINT64 previous_offset = 0, previous_size = 0, csum = XS_TEXTURE_CHECKSUM_SEED;
    volatile bool complete = true;
    bool all_zero = true;
    UINT32 sub;

    __TRY
    {
        for (sub = start_sub; sub < res->xg_sub_count; ++sub)
        {
            UINT64 offset = res->xg_sub_off[sub], size = res->xg_sub_len[sub], span_csum = 0;
            const BYTE *src;
            if (!size) continue;
            if (!whole_readable)
            {
                if (sub < 64) { if (!(readable_mask & (1ull << sub))) continue; }
                else if (!is_memory_readable((const BYTE *)res->cpu_ptr + offset, size)) continue;
            }
            if (offset == previous_offset && size == previous_size) continue;
            previous_offset = offset;
            previous_size = size;
            src = (const BYTE *)res->cpu_ptr + offset;
            if (all_zero && !is_mem_all_zero(src, size)) all_zero = false;
            if (!full_out)
            {
                if (!all_zero) break;
                continue;
            }
            if (!xs_linear_checksum(NULL, src, size, &span_csum))
            {
                complete = false;
                break;
            }
            csum = xs_texture_fold_checksum(csum, span_csum);
        }
    }
    __EXCEPT_PAGE_FAULT
    {
        complete = false;
    }
    __ENDTRY
    if (complete)
    {
        if (full_out) *full_out = csum;
        *all_zero_out = all_zero;
    }
    return complete;
}

/* A readable mapping and unchanged backing are independent requirements.
 * A physical stamp covers a piece only while every writable alias is
 * observed. NTDLL may arm only part of the range in one call. */
static bool xs_mirror_pieces_current(const struct gameos_read_epoch *epochs, UINT64 size)
{
    UINT64 off;

    for (off = 0; off < size; off += 65536)
        if (!xs_read_epoch_current(epochs++)) return false;
    return true;
}

static bool xs_query_mirror_pieces(const BYTE *src, UINT64 size, struct gameos_read_epoch *epochs)
{
    struct gameos_watch_range ranges[GAMEOS_WATCH_GROUP_SIZE];
    xs_direct_graphics_call call = xs_watch_graphics_call();
    UINT32 i, count;

    if (!call || !size || size > (UINT64)ARRAY_SIZE(ranges) * 65536) return false;
    count = 1 + (size - 1) / 65536;
    for (i = 0; i < count; ++i)
    {
        UINT64 off = (UINT64)i * 65536;
        ranges[i] = (struct gameos_watch_range){(UINT_PTR)(src + off), min(65536, size - off)};
    }
    return !call(GAMEOS_QUERY_PHYSICAL_MIRRORS, ranges, count * sizeof(*ranges), epochs, count * sizeof(*epochs));
}

struct xs_linear_upload_watch
{
    struct gameos_read_epoch layout;
    UINT64 checksum;
    struct gameos_read_epoch pieces[];
};

/* Linear planes are checked every collection, including dormant planes.
 * Use the existing hot window only to decide when to arm protection. After
 * any invalidation leave the frame writable until the next full comparison.
 * Only an unchanged full scan can confirm a newly observed plane. */
static bool xs_reuse_linear_upload(struct xs_resource *res, bool eligible, struct xs_linear_upload_watch **pending)
{
    const char *opt = XS_GETENV("XS_STATIC_PHYSICAL_WATCH");
    struct xs_linear_upload_watch *watch = res->linear_upload_watch;
    struct gameos_read_epoch epochs[GAMEOS_WATCH_GROUP_SIZE];
    UINT64 size = res->xg_sub_len[0], offset = res->xg_sub_off[0];
    SIZE_T bytes;

    if (!eligible || (opt && !strcmp(opt, "0")) || size < 65536 || size > (UINT64)ARRAY_SIZE(epochs) * 65536
            || offset > res->texture_readable || size > res->texture_readable - offset
            || !xs_read_epoch_current(&res->texture_read_epoch)
            || res->uploaded_subres_count != 1 || res->uploaded_subres_mask != 1
            || __atomic_load_n(&res->cpu_dirty, __ATOMIC_ACQUIRE))
    {
        if (watch) watch->layout.sequence = 0;
        return false;
    }
    if (watch && watch->layout.sequence)
    {
        if (watch->checksum == res->last_upload_checksum && xs_read_epoch_current(&watch->layout)
                && xs_mirror_pieces_current(watch->pieces, size)) return true;
        watch->layout.sequence = 0;
        return false;
    }
    if (!xs_query_mirror_pieces((const BYTE *)res->cpu_ptr + offset, size, epochs)
            || !xs_mirror_pieces_current(epochs, size)) return false;
    bytes = (1 + (size - 1) / 65536) * sizeof(*epochs);
    if (!watch)
    {
        if (!(watch = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*watch) + bytes))) return false;
        res->linear_upload_watch = watch;
    }
    memcpy(watch->pieces, epochs, bytes);
    *pending = watch;
    return false;
}

static void xs_check_dirty_placed_tex_locked(struct xs_resource *res, ULONGLONG now_ms,
        bool is_hot, bool in_cold_win, struct xs_dirty_tex_item *out_texs, UINT32 *n_dirty, UINT32 cap)
{
    UINT32 start_sub;
    struct xs_linear_upload_watch *pending = NULL;
    bool whole_readable, defer_checksum = false, stream_recheck = false;
    UINT64 readable_mask = 0;
    UINT32 readable_count = 0;
    UINT64 combined_csum = XS_TEXTURE_CHECKSUM_SEED, upload_probe = 0, full_csum = 0;
    UINT64 readable_prefix = 0;
    UINT32 sub;

    if (!res || !res->is_placed_x || !res->cpu_ptr || !res->host_res) return;
    if (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        UINT64 available, checksum;
        if (res->static_upload_prev || !res->mapped_upload_ptr || (!is_hot && !in_cold_win)) return;
        available = readable_bytes_at(res->cpu_ptr, res->desc.Width);
        if (!available) return;
        if (!res->cpu_dirty && xs_linear_checksum(NULL, res->cpu_ptr, available, &checksum)
                && checksum == res->last_upload_checksum) return;
        if (xs_linear_checksum(res->mapped_upload_ptr, res->cpu_ptr, available, &res->last_upload_checksum))
        {
            res->cpu_dirty = false;
            res->last_change_ms = now_ms;
        }
        else res->cpu_dirty = true;
        return;
    }
    if (res->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        return;
    if (__atomic_load_n(&res->gpu_written, __ATOMIC_ACQUIRE))
        return;
    if (!out_texs || *n_dirty >= cap) return;

    stream_recheck = __atomic_exchange_n(&res->stream_dirty, false, __ATOMIC_ACQ_REL);

    /* Placed texture: Bink2 1-mip linear video planes and frame-boundary streamed/remapped textures
     * check immediately; other hot textures throttle to 16ms (linear) / 64ms (tiled). */
    {
        bool is_video_plane = (!res->is_tiled && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
                && res->desc.MipLevels == 1 && res->desc.DepthOrArraySize == 1
                && (res->desc.Format == DXGI_FORMAT_R8_UNORM || res->desc.Format == DXGI_FORMAT_A8_UNORM));
        if (!is_video_plane && !stream_recheck && !__atomic_load_n(&res->cpu_dirty, __ATOMIC_ACQUIRE))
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
    if (!start_sub && res->size_bytes)
    {
        if (res->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            readable_prefix = readable_bytes_at(res->cpu_ptr, res->size_bytes);
        else
        {
            if (!xs_read_epoch_current(&res->texture_read_epoch))
                res->texture_readable = xs_readable_bytes_at(res->cpu_ptr, res->size_bytes, &res->texture_read_epoch);
            readable_prefix = res->texture_readable;
        }
    }
    whole_readable = readable_prefix && readable_prefix == res->size_bytes;
    if (res->xg_linear_plane_pitch && xs_reuse_linear_upload(res, !is_hot && !stream_recheck && whole_readable, &pending))
    {
        if (!(res->dev->dbg_present_count % 100) && XS_GETENV("XS_WATCH_TIMING"))
            WARN("LINEAR_UPLOAD_REUSE f=%I64u va=%#I64x bytes=%I64u\n", res->dev->dbg_present_count,
                    res->xbox_va, res->xg_sub_len[0]);
        res->last_scan_ms = now_ms;
        return;
    }

    if (whole_readable)
    {
        readable_count = res->xg_sub_count;
        readable_mask = (res->xg_sub_count >= 64) ? ~0ull : ((1ull << res->xg_sub_count) - 1ull);
    }
    /* A sampled difference only selects the packing path. A full
     * checksum remains necessary even when the probe matches. */
    if (whole_readable && res->xg_linear_plane_pitch && res->xg_sub_len[0] >= 65536
            && res->xg_sub_off[0] <= readable_prefix && res->xg_sub_len[0] <= readable_prefix - res->xg_sub_off[0]
            && xs_probe_linear_texture(res, &upload_probe))
        defer_checksum = __atomic_load_n(&res->cpu_dirty, __ATOMIC_ACQUIRE)
                || upload_probe != __atomic_load_n(&res->texture_upload_probe, __ATOMIC_RELAXED);
    if (!defer_checksum && !xs_texture_scan_contents(res, start_sub, readable_prefix, whole_readable,
            &readable_mask, &readable_count, &combined_csum)) return;

    if (!readable_count)
    {
        res->last_scan_ms = now_ms;
        return;
    }

    combined_csum = xs_texture_finish_checksum(combined_csum, readable_mask, readable_count);
    if (!defer_checksum && !__atomic_load_n(&res->cpu_dirty, __ATOMIC_ACQUIRE) && combined_csum == res->last_upload_checksum
            && readable_mask == res->uploaded_subres_mask
            && readable_count == res->uploaded_subres_count)
    {
        if (stream_recheck && res->is_tiled)
        {
            bool all_zero = false;
            if (!xs_texture_check_stream(res, start_sub, whole_readable,
                    readable_mask, &full_csum, &all_zero))
                return;
            if (all_zero && res->last_upload_checksum != 0)
            {
                res->last_scan_ms = now_ms;
                return;
            }
            if (full_csum && full_csum == res->last_full_checksum)
            {
                res->last_scan_ms = now_ms;
                return;
            }
        }
        else
        {
            if (pending)
            {
                pending->checksum = combined_csum;
                pending->layout = res->texture_read_epoch;
            }
            res->last_scan_ms = now_ms;
            return;
        }
    }
    else if (stream_recheck && res->last_upload_checksum != 0)
    {
        /* Guard against re-uploading freshly zeroed/unpopulated pages over a live texture. */
        bool all_zero = false;
        if (!xs_texture_check_stream(res, start_sub, whole_readable, readable_mask, NULL, &all_zero))
            return;
        if (all_zero)
        {
            res->last_scan_ms = now_ms;
            return;
        }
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
            res->last_full_checksum = 0;
            res->uploaded_subres_mask = readable_mask;
            res->uploaded_subres_count = readable_count;
            __atomic_store_n(&res->cpu_dirty, false, __ATOMIC_RELAXED);
            res->last_scan_ms = now_ms;
            return;
        }
    }

    if (xs_alias_trace_enabled() && (res->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            && xs_alias_trace_take())
        ERR("ALIAS_TEX_UPLOAD f=%I64u tex=%#I64x size=%#I64x fmt=%u %I64ux%u mips=%u tiled=%u cpu_dirty=%u count=%u\n",
                res->dev->dbg_present_count, res->xbox_va, res->size_bytes, res->desc.Format, res->desc.Width,
                res->desc.Height, res->desc.MipLevels, res->is_tiled, __atomic_load_n(&res->cpu_dirty, __ATOMIC_RELAXED),
                readable_count);

    /* host copies of raw views too: the sweep (xs_device_sweep_host_copies) drops none that an upload holds */
    if (!xs_try_addref_locked(&res->hdr)) return;
    out_texs[*n_dirty].res = res;
    out_texs[*n_dirty].csum = combined_csum;
    out_texs[*n_dirty].full_checksum = full_csum;
    out_texs[*n_dirty].readable_mask = readable_mask;
    out_texs[*n_dirty].readable_count = readable_count;
    out_texs[*n_dirty].whole_readable = whole_readable;
    out_texs[*n_dirty].defer_checksum = defer_checksum;
    out_texs[*n_dirty].upload_probe = upload_probe;
    out_texs[*n_dirty].read_epoch = whole_readable ? res->texture_read_epoch : (struct gameos_read_epoch){0};
    (*n_dirty)++;
}

void xs_diag_typed_upload(struct xs_resource *r, UINT32 index)
{
    UINT64 guest = 0, upload = 0;
    xs_dev_lock_enter(&r->dev->lock);
    if (r->mapped_upload_ptr && r->cpu_ptr)
    {
        bool readable = xs_linear_checksum(NULL, r->cpu_ptr, r->desc.Width, &guest)
                && xs_linear_checksum(NULL, r->mapped_upload_ptr, r->desc.Width, &upload);
        ERR("DIAG_BACKING f=%I64u index=%u va=%#I64x host=%#I64x tracked=%u width=%I64u"
                " readable=%u checksum=%#I64x guest_hash=%#I64x upload_hash=%#I64x\n",
                r->dev->dbg_present_count, index, r->xbox_va, r->host_va, !!r->static_upload_prev,
                r->desc.Width, readable, r->last_upload_checksum, guest, upload);
    }
    LeaveCriticalSection(&r->dev->lock);
}

static void xs_audit_typed_upload(const struct xs_resource *r, const char *point, bool initial)
{
    static int enabled = -1;
    static UINT64 target;
    static LONG mismatch;
    UINT64 checksum;
    if (enabled < 0)
    {
        const char *value = XS_GETENV("XS_AUDIT_TYPED_UPLOAD");
        target = value ? strtoull(value, NULL, 16) : 0;
        enabled = target != 0;
    }
    if (!enabled || r->last_upload_checksum != target || (!initial && mismatch)
            || !xs_linear_checksum(NULL, r->mapped_upload_ptr, r->desc.Width, &checksum))
        return;
    if (initial || checksum != target)
    {
        if (checksum != target) InterlockedExchange(&mismatch, 1);
        WARN("TYPED_AUDIT %s f=%I64u epoch=%I64u va=%#I64x host=%#I64x ptr=%p width=%I64u"
                " expected=%#I64x actual=%#I64x\n", point, r->dev->dbg_present_count, r->dev->submit_epoch,
                r->xbox_va, r->host_va, r->mapped_upload_ptr, r->desc.Width, target, checksum);
    }
}

/* Any range up to 2 MiB fits at most two adjacent NTDLL layout regions. */
#define XS_STATIC_REGION_LIMIT (2u * 1024 * 1024)

void xs_resource_track_static_upload(struct xs_resource *r)
{
    struct xs_device *dev = r->dev;

    if (!r->is_raw_placed || !r->mapped_upload_ptr) return;
    xs_dev_lock_enter(&dev->lock);
    if (!r->static_upload_prev)
    {
        const char *watch = XS_GETENV("XS_STATIC_PRIVATE_WATCH");
        xs_direct_graphics_call call = xs_watch_graphics_call();
        struct xs_resource **head;
        UINT64 range[2] = {(UINT_PTR)r->cpu_ptr, r->desc.Width};

        if ((!watch || strcmp(watch, "0")) && call
                && !call(GAMEOS_ENABLE_PRIVATE_WATCH, range, sizeof(range), NULL, 0))
        {
            if (!r->static_upload_watch && r->desc.Width > XS_STATIC_REGION_LIMIT && r->static_upload_regions)
            {
                HeapFree(GetProcessHeap(), 0, r->static_upload_regions);
                r->static_upload_regions = NULL;
            }
            r->static_upload_watch = true;
            r->static_upload_initial = true;
            ++dev->static_upload_watch_count;
            head = &dev->static_upload_watch_views;
        }
        else
        {
            if (XS_GETENV("XS_WATCH_TIMING"))
            {
                static LONG s_priv_fail;
                LONG n = InterlockedIncrement(&s_priv_fail);
                if (n <= 12)
                {
                    MEMORY_BASIC_INFORMATION mbi = {0};
                    VirtualQuery(r->cpu_ptr, &mbi, sizeof(mbi));
                    WARN("STATIC_PRIV_FAIL #%ld ptr=%p w=%I64u state=%#x prot=%#x type=%#x reg=%#Ix\n",
                            (long)n, r->cpu_ptr, r->desc.Width, (unsigned)mbi.State, (unsigned)mbi.Protect,
                            (unsigned)mbi.Type, mbi.RegionSize);
                }
            }
            dev->static_upload_bytes += r->desc.Width;
            ++dev->static_upload_count;
            head = &dev->static_upload_views;
        }
        r->static_upload_next = *head;
        if (r->static_upload_next) r->static_upload_next->static_upload_prev = &r->static_upload_next;
        *head = r;
        r->static_upload_prev = head;
        if (r->desc.Width > XS_STATIC_REGION_LIMIT && XS_GETENV("XS_WATCH_TIMING"))
            WARN("STATIC_WIDE f=%I64u va=%#I64x width=%I64u private=%u regions=%u\n",
                    dev->dbg_present_count, r->xbox_va, r->desc.Width, r->static_upload_watch,
                    !r->static_upload_watch && !!r->static_upload_regions);
    }
    LeaveCriticalSection(&dev->lock);
}

/* Bindless structured and typed views can be populated after descriptor creation, and
 * their consumer need never bind the individual slot on a command list. */
struct xs_static_upload_scan
{
    SRWLOCK lock;
    struct xs_resource **list; /* each holds a reference for the scan */
    UINT32 count, next, phase;
    UINT32 total, changed;
    UINT64 bytes, reused, copied;
    bool mirrors;
};

/* Layout and private ownership persist until NTDLL invalidates the epoch.
 * Dirty-page collection still runs for every included view. */
static void xs_query_static_upload_watches(struct xs_resource *const *views, UINT32 count)
{
    struct gameos_watch_range ranges[GAMEOS_WATCH_GROUP_SIZE];
    struct gameos_private_watch_epoch epochs[ARRAY_SIZE(ranges)];
    struct xs_resource *missing[ARRAY_SIZE(ranges)];
    UINT32 i, n = 0;
    xs_direct_graphics_call call;
    bool queried;

    for (i = 0; i < count; ++i)
    {
        struct xs_resource *view = views[i];

        if (xs_read_epoch_current(&view->static_upload_watch_epoch)) continue;
        missing[n] = view;
        ranges[n] = (struct gameos_watch_range){(UINT_PTR)view->cpu_ptr, view->desc.Width, view->static_upload_watch_base};
        epochs[n++] = (struct gameos_private_watch_epoch){.generation = view->static_upload_watch_generation};
    }
    if (!n) return;
    call = xs_watch_graphics_call();
    queried = call && !call(GAMEOS_QUERY_PRIVATE_WATCH, ranges, n * sizeof(*ranges), epochs, n * sizeof(*epochs));
    for (i = 0; i < n; ++i)
    {
        struct xs_resource *view = missing[i];

        /* A new committed page may have no writes since it replaced
         * the bytes in the last snapshot. */
        if (!queried || !epochs[i].unchanged)
            view->static_upload_initial = true;
        /* Only renew a previously complete copy when the journal rules
         * out changes since the last successful watch query. */
        else if (view->static_upload_read_epoch.sequence)
            view->static_upload_read_epoch = epochs[i].layout;
        view->static_upload_watch_base = queried ? ranges[i].allocation_base : 0;
        view->static_upload_watch_epoch = queried ? epochs[i].layout : (struct gameos_read_epoch){0};
        view->static_upload_watch_generation = queried && epochs[i].layout.sequence ? epochs[i].generation : 0;
    }
}

#define XS_STATIC_PAGE_UPLOAD_MIN_SIZE (16u * 1024)

static bool xs_sync_static_upload_view(struct xs_resource *view, UINT64 size)
{
    struct gameos_read_epoch epoch = {0};
    UINT64 checksum;
    bool copied = false;

    /* A current private watch certifies the entire readable range, even
     * when it is too large for a regular readable-prefix epoch. */
    if (size == ~0ull && view->static_upload_watch && xs_read_epoch_current(&view->static_upload_watch_epoch))
    {
        size = view->desc.Width;
        if (size >= XS_STATIC_PAGE_UPLOAD_MIN_SIZE) epoch = view->static_upload_watch_epoch;
    }
    else if (size == ~0ull)
        size = xs_readable_bytes_at(view->cpu_ptr, view->desc.Width,
                !view->static_upload_watch || view->desc.Width >= XS_STATIC_PAGE_UPLOAD_MIN_SIZE ? &epoch : NULL);
    if (view->static_upload_read_epoch.sequence && !xs_read_epoch_current(&view->static_upload_read_epoch))
        view->static_upload_read_epoch.sequence = 0;
    if (!size) return false;
    xs_audit_typed_upload(view, "submit", false);
    /* The upload heap may be write-combined BAR memory. Compare in ordinary
     * CPU memory and only write the upload on a change. */
    if (view->cpu_dirty || view->static_upload_partial
            || !xs_linear_checksum(NULL, view->cpu_ptr, size, &checksum) || checksum != view->last_upload_checksum)
    {
        copied = xs_linear_checksum(view->mapped_upload_ptr, view->cpu_ptr, size, &view->last_upload_checksum);
        view->cpu_dirty = !copied;
        if (copied) view->static_upload_partial = false;
    }
    if (!view->cpu_dirty && size == view->desc.Width && xs_read_epoch_current(&epoch))
        view->static_upload_read_epoch = epoch;
    return copied;
}

static bool xs_sync_static_upload_pages(struct xs_resource *view, void *const *pages,
        ULONG_PTR first, ULONG_PTR count, DWORD gran)
{
    const UINT64 base = (UINT_PTR)view->cpu_ptr, end = base + view->desc.Width;
    volatile bool copied = false;

    if (!xs_read_epoch_current(&view->static_upload_read_epoch)) return false;
    /* A complete mirror and a current layout proof make bytes outside the
     * reported pages reusable. Keep the final page within the view. */
    view->static_upload_partial = true;
    __TRY
    {
        ULONG_PTR i = first;
        while (i < count && (UINT_PTR)pages[i] < end)
        {
            UINT64 lo = max((UINT_PTR)pages[i], base), hi = (UINT_PTR)pages[i++] + gran;

            while (hi < end && i < count && (UINT_PTR)pages[i] == hi)
            {
                hi += gran;
                ++i;
            }
            memcpy((BYTE *)view->mapped_upload_ptr + (lo - base), (const void *)(UINT_PTR)lo, min(hi, end) - lo);
        }
        copied = true;
    }
    __EXCEPT_PAGE_FAULT
    {
        copied = false;
    }
    __ENDTRY
    return copied && xs_read_epoch_current(&view->static_upload_read_epoch);
}

/* The upload list could not be recorded. CPU-visible mirrors can still be
 * refreshed before executing the title lists, without consuming dirty pages
 * that a placed GPU buffer needs on the next successful upload. */
void xs_device_refresh_private_uploads(struct xs_device *dev)
{
    struct xs_resource *res;

    xs_dev_lock_enter(&dev->lock);
    for (res = dev->static_upload_watch_views; res; res = res->static_upload_next)
        xs_sync_static_upload_view(res, ~0ull);
    LeaveCriticalSection(&dev->lock);
}

/* The scan list contains only non-private views. Enroll a fraction of
 * settled chunks per sweep. Missing, busy and unsupported ranges always
 * take the regular checksum path. The returned indices are in scan order. */
static UINT32 xs_acquire_static_mirrors(struct xs_resource **views, UINT32 count,
        struct gameos_read_epoch *epochs, UINT8 *indices)
{
    struct gameos_watch_range ranges[128];
    xs_direct_graphics_call call;
    UINT32 i, n = 0;

    for (i = 0; i < count; ++i)
    {
        struct xs_resource *r = views[i];

        if (r->desc.Width > 65536 || r->static_upload_clean_streak < 8 || r->cpu_dirty
                || r->static_upload_partial || r->static_upload_readable != r->desc.Width
                || xs_read_epoch_current(&r->static_upload_mirror_epoch)) continue;
        indices[n] = i;
        ranges[n].address = (UINT_PTR)r->cpu_ptr;
        ranges[n].size = r->desc.Width;
        ranges[n++].allocation_base = 0;
    }
    if (!n || !(call = xs_watch_graphics_call())
            || call(GAMEOS_QUERY_PHYSICAL_MIRRORS, ranges, n * sizeof(*ranges), epochs, n * sizeof(*epochs)))
        return 0;
    return n;
}

/* A whole-view layout stamp cannot cover a buffer spanning three or
 * more VM regions. Keep the comparison and its two validity proofs at
 * the granularity of bounded runs of physical frames. A run of seven
 * unaligned pieces can touch at most eight frames, the query's budget. */
#define XS_STATIC_PIECE_BYTES 65536u
#define XS_STATIC_PIECE_COUNT 7u
#define XS_STATIC_REGION_BYTES (XS_STATIC_PIECE_BYTES * XS_STATIC_PIECE_COUNT)

struct xs_static_upload_piece
{
    struct gameos_read_epoch content;
    UINT64 checksum;
    UINT32 length;
    bool changed;
};

struct xs_static_upload_region
{
    struct gameos_read_epoch layout;
    UINT32 length;
    struct xs_static_upload_piece pieces[XS_STATIC_PIECE_COUNT];
};

/* When enrolling, observe before the whole-view comparison. Otherwise
 * update only stale pieces. A length of zero means no piece hash yet. */
static UINT32 xs_update_static_region(struct xs_resource *view, UINT64 off, UINT32 len,
        xs_direct_graphics_call call, bool initial, UINT64 *bytes, UINT64 *reused)
{
    struct xs_static_upload_region *region = &view->static_upload_regions[off / XS_STATIC_REGION_BYTES];
    struct gameos_watch_range ranges[XS_STATIC_PIECE_COUNT];
    struct gameos_read_epoch content[XS_STATIC_PIECE_COUNT];
    const BYTE *src = (const BYTE *)view->cpu_ptr + off;
    UINT32 count = (len + XS_STATIC_PIECE_BYTES - 1) / XS_STATIC_PIECE_BYTES;
    bool layout = region->length == len && xs_read_epoch_current(&region->layout);
    UINT32 pending[XS_STATIC_PIECE_COUNT], next = 0, n = 0, i;
    UINT32 copied = 0;

    if (!layout)
    {
        struct gameos_read_range range = {(UINT_PTR)src, len};
        region->length = len;
        for (i = 0; i < XS_STATIC_PIECE_COUNT; ++i) region->pieces[i].content.sequence = 0;
        xs_query_read_ranges_at(&range, 1, &region->layout);
        layout = range.readable == len && xs_read_epoch_current(&region->layout);
        if (!layout) region->layout.sequence = 0;
    }
    /* A store to a protected frame is expensive. Only rearm a
     * changed piece after one equal comparison. Keep comparing its
     * contents on every intervening submission. */
    for (i = 0; layout && call && i < count; ++i)
    {
        struct xs_static_upload_piece *piece = &region->pieces[i];
        UINT32 pos = i * XS_STATIC_PIECE_BYTES;

        if (piece->content.sequence || piece->changed) continue;
        ranges[n] = (struct gameos_watch_range){(UINT_PTR)(src + pos), min(XS_STATIC_PIECE_BYTES, len - pos)};
        pending[n++] = i;
    }
    if (n && call(GAMEOS_QUERY_PHYSICAL_MIRRORS, ranges, n * sizeof(*ranges), content, n * sizeof(*content)))
        n = 0;

    for (i = 0; i < count; ++i)
    {
        struct xs_static_upload_piece *piece = &region->pieces[i];
        UINT32 pos = i * XS_STATIC_PIECE_BYTES;
        UINT32 part = min(XS_STATIC_PIECE_BYTES, len - pos);
        UINT64 sum;

        if (layout && xs_read_epoch_current(&piece->content))
        {
            *reused += part;
            continue;
        }
        piece->content.sequence = 0;
        if (next < n && pending[next] == i) piece->content = content[next++];
        if (initial) continue;
        *bytes += part;
        if (piece->length == part && xs_linear_checksum(NULL, src + pos, part, &sum)
                && piece->checksum == sum)
        {
            piece->changed = false;
            continue;
        }
        view->static_upload_partial = true;
        if (!xs_linear_checksum((BYTE *)view->mapped_upload_ptr + off + pos, src + pos, part, &piece->checksum))
        {
            piece->content.sequence = 0;
            piece->length = 0;
            xs_resource_mark_cpu_dirty(view);
            continue;
        }
        piece->length = part;
        piece->changed = true;
        copied += part;
    }
    return copied;
}

/* At creation the view may still enter private write watch. Only
 * seed physical history if some piece is observable. After registration
 * on the non-private list, even a view with no observable pieces can
 * compare by piece and avoid copying unchanged bytes. These probes
 * establish eligibility only, never permission to skip a read. */
static bool xs_static_regions_supported(const BYTE *src, UINT64 size, bool seed)
{
    struct gameos_read_epoch epochs[GAMEOS_WATCH_GROUP_SIZE];
    const UINT32 batch = ARRAY_SIZE(epochs) * XS_STATIC_PIECE_BYTES;
    UINT64 off;

    for (off = 0; off < size; off += batch)
    {
        UINT32 len = min(size - off, batch), i;

        if (!xs_query_mirror_pieces(src + off, len, epochs)) return false;
        if (!seed) return true;
        for (i = 0; i * XS_STATIC_PIECE_BYTES < len; ++i)
            if (xs_read_epoch_current(&epochs[i])) return true;
    }
    return false;
}

static bool xs_alloc_static_regions(struct xs_resource *view, UINT64 size, bool seed)
{
    UINT64 groups = 1 + (view->desc.Width - 1) / XS_STATIC_REGION_BYTES;

    if (XS_GETENV("XS_AUDIT_TYPED_UPLOAD") || groups > ~(SIZE_T)0 / sizeof(*view->static_upload_regions)
            || !xs_static_regions_supported(view->cpu_ptr, size, seed)) return false;
    view->static_upload_regions = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
            (SIZE_T)groups * sizeof(*view->static_upload_regions));
    return !!view->static_upload_regions;
}

static UINT64 xs_scan_static_regions(struct xs_resource *view, UINT64 size, UINT64 *bytes, UINT64 *reused, bool seed)
{
    xs_direct_graphics_call call = xs_watch_graphics_call();
    bool initial = !view->static_upload_regions;
    UINT64 off, copied = 0;

    if (!size) return 0;
    if (initial)
    {
        if (!xs_alloc_static_regions(view, size, seed))
        {
            *bytes += size;
            return xs_sync_static_upload_view(view, size) ? size : 0;
        }
    }
    else if (__atomic_load_n(&view->cpu_dirty, __ATOMIC_ACQUIRE))
    {
        UINT64 groups = 1 + (view->desc.Width - 1) / XS_STATIC_REGION_BYTES;

        memset(view->static_upload_regions, 0, (SIZE_T)groups * sizeof(*view->static_upload_regions));
        initial = true;
    }

    for (off = 0; off < size; off += XS_STATIC_REGION_BYTES)
        copied += xs_update_static_region(view, off, min(XS_STATIC_REGION_BYTES, size - off),
                call, initial, bytes, reused);
    if (!initial) return copied;

    *bytes += size;
    return xs_sync_static_upload_view(view, size) ? size : 0;
}

/* Cover the creation copy too. Descriptor publication can be followed by a
 * large number of submissions before any other CPU write to the view. */
static bool xs_seed_raw_upload(struct xs_resource *view, UINT64 size)
{
    if (size > XS_STATIC_REGION_LIMIT && !view->desc.Flags)
    {
        const char *watch = XS_GETENV("XS_STATIC_PHYSICAL_WATCH");
        UINT64 bytes = 0, reused = 0;

        if (!watch || strcmp(watch, "0"))
            return xs_scan_static_regions(view, size, &bytes, &reused, true) != 0;
    }
    return xs_linear_checksum(view->mapped_upload_ptr, view->cpu_ptr, size, &view->last_upload_checksum);
}

/* Every byte of a wide mirror must have a current content stamp. A clean
 * history can predict when to enroll, never when to skip a comparison. */
static bool xs_static_mirror_current(const struct xs_resource *view)
{
    if (view->desc.Width <= 65536) return xs_read_epoch_current(&view->static_upload_mirror_epoch);
    if (view->desc.Width > XS_STATIC_REGION_LIMIT || !view->static_upload_wide_epochs) return false;
    return xs_mirror_pieces_current(view->static_upload_wide_epochs, view->desc.Width);
}

static bool xs_acquire_wide_mirror(struct xs_resource *view)
{
    struct gameos_read_epoch *epochs = view->static_upload_wide_epochs;
    UINT64 count = 1 + (view->desc.Width - 1) / 65536;

    /* This path needs a single layout stamp covering the entire view. */
    if (count > GAMEOS_WATCH_GROUP_SIZE || !xs_read_epoch_current(&view->static_upload_read_epoch)) return false;
    if (!epochs)
    {
        if (!(epochs = HeapAlloc(GetProcessHeap(), 0, count * sizeof(*epochs)))) return false;
        view->static_upload_wide_epochs = epochs;
    }
    return xs_query_mirror_pieces(view->cpu_ptr, view->desc.Width, epochs);
}

static UINT64 xs_scan_static_mirror(struct xs_resource *view, UINT64 size, bool mirrors,
        UINT64 *bytes, UINT64 *reused)
{
    bool acquired, copied;

    if (mirrors && view->desc.Width > XS_STATIC_REGION_LIMIT)
        return xs_scan_static_regions(view, size, bytes, reused, false);
    *bytes += size;
    if (!mirrors || view->desc.Width <= 65536) return xs_sync_static_upload_view(view, size) ? size : 0;
    acquired = size == view->desc.Width && view->static_upload_clean_streak >= 2
            && xs_acquire_wide_mirror(view);
    copied = xs_sync_static_upload_view(view, size);
    /* A query may cover only some of the pieces. Invalidate the first
     * stamp on any failure, including a write during the comparison. */
    if (view->static_upload_wide_epochs && (!acquired || view->cpu_dirty || view->static_upload_partial
            || !xs_static_mirror_current(view) || !xs_read_epoch_current(&view->static_upload_read_epoch)))
        view->static_upload_wide_epochs[0].sequence = 0;
    return copied ? size : 0;
}

static void CALLBACK xs_scan_static_upload_views(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    struct xs_static_upload_scan *scan = context;
    struct xs_resource *views[128];
    struct xs_resource *qviews[128];
    struct gameos_read_range ranges[ARRAY_SIZE(views)];
    struct gameos_read_epoch epochs[ARRAY_SIZE(views)];
    UINT8 indices[ARRAY_SIZE(views)];
    UINT32 count, qcount, i, pos, pending, total = 0, changed = 0;
    UINT64 bytes = 0, reused = 0, copied = 0, written;
    for (;;)
    {
        struct xs_resource *r;
        /* The collector pins the snapshot until all callbacks finish. Only
         * range allocation needs to be atomic. */
        UINT32 cur = __atomic_fetch_add(&scan->next, ARRAY_SIZE(views), __ATOMIC_RELAXED);
        UINT32 end = min(cur + ARRAY_SIZE(views), scan->count);

        if (cur >= scan->count) break;
        count = 0;
        qcount = 0;
        for (; cur < end; ++cur)
        {
            r = scan->list[cur];
            if (!xs_read_epoch_current(&r->static_upload_read_epoch))
            {
                qviews[qcount] = r;
                ranges[qcount].address = (UINT_PTR)r->cpu_ptr;
                ranges[qcount].size = r->desc.Width;
                ++qcount;
            }
            else views[count++] = r;
        }
        if (qcount)
        {
            /* Get the readable prefix and its layout stamp under the same VM
             * lock. This includes holes and zero-length prefixes. The stamp
             * says nothing about content, so still check the bytes below. */
            xs_query_read_ranges_at(ranges, qcount, epochs);
            for (i = 0; i < qcount; ++i)
            {
                UINT64 size = ranges[i].readable;
                struct xs_resource *view = qviews[i];
                view->static_upload_mirror_epoch.sequence = 0;
                if (size == ~0ull) size = xs_readable_bytes_at(view->cpu_ptr, view->desc.Width,
                        &view->static_upload_read_epoch);
                else view->static_upload_read_epoch = epochs[i];
                view->static_upload_readable = size;
                if ((written = xs_scan_static_mirror(view, size, scan->mirrors, &bytes, &reused)))
                {
                    copied += written;
                    view->static_upload_clean_streak = 0;
                    ++changed;
                }
                else if (view->static_upload_clean_streak < 255u)
                    ++view->static_upload_clean_streak;
            }
        }
        /* Use the same epoch storage after finishing the layout queries.
         * Observe before reading. A new stamp can only certify a complete
         * copy or comparison made after the last alias was protected. */
        pos = pending = 0;
        if (scan->mirrors && !((((end - 1) / ARRAY_SIZE(views)) ^ scan->phase) & 15u))
            pending = xs_acquire_static_mirrors(views, count, epochs, indices);
        for (i = 0; i < count; ++i)
        {
            struct xs_resource *view = views[i];
            bool acquired = pos < pending && indices[pos] == i;

            if (!acquired && xs_static_mirror_current(view)
                    && !view->cpu_dirty && !view->static_upload_partial
                    && view->static_upload_readable == view->desc.Width
                    && xs_read_epoch_current(&view->static_upload_read_epoch))
            {
                reused += view->desc.Width;
                continue;
            }
            view->static_upload_mirror_epoch.sequence = 0;
            if ((written = xs_scan_static_mirror(view, view->static_upload_readable, scan->mirrors, &bytes, &reused)))
            {
                copied += written;
                view->static_upload_clean_streak = 0;
                ++changed;
            }
            else if (view->static_upload_clean_streak < 255u)
                ++view->static_upload_clean_streak;
            if (acquired)
            {
                const struct gameos_read_epoch *epoch = &epochs[pos++];
                if (!view->cpu_dirty && !view->static_upload_partial && xs_read_epoch_current(epoch)
                        && xs_read_epoch_current(&view->static_upload_read_epoch))
                    view->static_upload_mirror_epoch = *epoch;
            }
        }
        total += count + qcount;
    }
    AcquireSRWLockExclusive(&scan->lock);
    scan->total += total;
    scan->bytes += bytes;
    scan->changed += changed;
    scan->reused += reused;
    scan->copied += copied;
    ReleaseSRWLockExclusive(&scan->lock);
}

/* dev->lock held. The collector serializes access to the borrowed array.
 * The raw cache keeps its reference to each view while the scan is active. */
static UINT32 xs_static_upload_snapshot_locked(struct xs_device *dev, struct xs_resource ***out, UINT64 *bytes,
        bool *borrowed)
{
    struct xs_resource *r, **list;
    UINT32 n = dev->static_upload_count, i = 0;

    *out = NULL;
    *bytes = dev->static_upload_bytes;
    *borrowed = false;
    if (n >= 64 && n > dev->static_upload_cache_capacity)
    {
        UINT32 capacity = max(n, dev->static_upload_cache_capacity * 2u);
        SIZE_T size = (SIZE_T)capacity * sizeof(*list);

        list = dev->static_upload_cache ? HeapReAlloc(GetProcessHeap(), 0, dev->static_upload_cache, size)
                : HeapAlloc(GetProcessHeap(), 0, size);
        if (list)
        {
            dev->static_upload_cache = list;
            dev->static_upload_cache_capacity = capacity;
            dev->static_upload_cache_count = 0;
        }
    }
    if (n >= 64 && n <= dev->static_upload_cache_capacity)
    {
        UINT32 prefix = n - dev->static_upload_cache_count;

        /* New views are linked at the head. Keep the cached list at the
         * end of the allocation so the old suffix stays in place. Unlink
         * and resize invalidate it. Only membership is cached here, the
         * collector still checks the contents of every view. */
        list = dev->static_upload_cache + (dev->static_upload_cache_capacity - n);
        for (r = dev->static_upload_views; i < prefix; r = r->static_upload_next) list[i++] = r;
        dev->static_upload_cache_count = n;
        *borrowed = dev->static_upload_snapshot_active = true;
        *out = list;
        return n;
    }
    if (!n || !(list = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)n * sizeof(*list)))) return 0;
    for (r = dev->static_upload_views; r; r = r->static_upload_next)
        if (xs_try_addref_locked(&r->hdr)) list[i++] = r;
    *out = list;
    return i;
}

static void xs_sync_static_upload_views(struct xs_device *dev, struct xs_resource **list, UINT32 n, UINT64 total_bytes)
{
    static volatile LONG s_phase;
    struct xs_static_upload_scan scan = { SRWLOCK_INIT, list, n, 0, (UINT32)(InterlockedIncrement(&s_phase) & 31) };
    PTP_WORK work = NULL;
    UINT32 helpers = 0, i;

    const char *watch = XS_GETENV("XS_STATIC_PHYSICAL_WATCH");
    const char *timing = XS_GETENV("XS_WATCH_TIMING");

    scan.mirrors = !watch || strcmp(watch, "0");
    /* Extra workers help large sets of small views with independent lookups.
     * Bound them by payload too, and keep the smaller pool for a few large
     * buffers. The caller also drains the list if workers are unavailable. */
    if (total_bytes >= 16 * 1024 * 1024)
    {
        UINT32 cap = n >= 4096 ? 8u : 2u;
        helpers = (UINT32)min(total_bytes / (32 * 1024 * 1024) + 1, cap);
        work = CreateThreadpoolWork(xs_scan_static_upload_views, &scan, NULL);
    }
    if (work)
        for (i = 0; i < helpers; ++i) SubmitThreadpoolWork(work);
    xs_scan_static_upload_views(NULL, &scan, NULL);
    if (work)
    {
        WaitForThreadpoolWorkCallbacks(work, TRUE);
        CloseThreadpoolWork(work);
    }
    if (scan.total && timing && (!(dev->dbg_present_count % 100) || !strcmp(timing, "all")))
        WARN("STATIC_VIEW_UPLOAD f=%I64u views=%u bytes=%I64u changed=%u reused=%I64u copied=%I64u\n",
                dev->dbg_present_count, scan.total, scan.bytes, scan.changed, scan.reused, scan.copied);
}

/* Single-pass adaptive flush for CPU-backed CreatePlacedResourceX / CreatePlacedRawSRV/UAVX resources:
 * - Syncs modified CPU-mapped placed buffers immediately.
 * - Collects dirty placed textures (up to cap) with pre-computed checksums & subresource residency masks
 *   into out_texs (taking a temporary ref on each so caller can upload safely outside dev->lock; the caller
 *   gives them back with xs_device_release_dirty_tex_refs once the submission carrying the upload has its epoch).
 * - Hot resources (dirty, never uploaded, linear video planes, or modified within 3s) are checked immediately;
 *   cold static resources are swept round-robin (128 slots/submit) so 40k+ loaded 3D assets stay O(1) fast! */
/* Whether xs_check_dirty_placed_tex_locked would look at the contents of this texture now: the same rules, minus
 * the work. */
static bool xs_texture_check_due(const struct xs_resource *res, ULONGLONG now_ms, bool is_hot, bool in_cold_win)
{
    if (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return false;
    if (__atomic_load_n(&res->gpu_written, __ATOMIC_ACQUIRE)) return false;
    if (!res->is_tiled && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && res->desc.MipLevels == 1
            && res->desc.DepthOrArraySize == 1
            && (res->desc.Format == DXGI_FORMAT_R8_UNORM || res->desc.Format == DXGI_FORMAT_A8_UNORM))
        return true;
    if (__atomic_load_n(&res->cpu_dirty, __ATOMIC_ACQUIRE)
            || __atomic_load_n(&res->stream_dirty, __ATOMIC_ACQUIRE))
        return true;
    if (!is_hot) return in_cold_win;
    return !res->last_scan_ms || now_ms - res->last_scan_ms >= (res->is_tiled ? 64u : 16u);
}

enum xs_texture_check_state { XS_CHECK_COLD, XS_CHECK_HOT, XS_CHECK_RETRY };

/* Texture contents are hashed outside dev->lock, on several threads: each candidate holds a reference, and only
 * the collect (serialized by xs_collect_lock) writes the scan state of a placed texture. */
struct xs_texture_check
{
    SRWLOCK lock;
    struct xs_resource **cand;
    BYTE *state;
    UINT32 count, next;
    ULONGLONG now_ms;
    struct xs_dirty_tex_item *out;
    UINT32 n_dirty, cap;
    bool retry;
};

static void CALLBACK xs_texture_check_proc(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    struct xs_texture_check *c = context;
    for (;;)
    {
        struct xs_dirty_tex_item item;
        struct xs_resource *res;
        UINT32 index, n = 0;
        bool hot;

        AcquireSRWLockExclusive(&c->lock);
        if (c->next >= c->count)
        {
            ReleaseSRWLockExclusive(&c->lock);
            break;
        }
        index = c->next++;
        res = c->cand[index];
        hot = c->state[index] == XS_CHECK_HOT;
        ReleaseSRWLockExclusive(&c->lock);
        xs_check_dirty_placed_tex_locked(res, c->now_ms, hot, !hot, &item, &n, 1);
        if (!n) continue;
        AcquireSRWLockExclusive(&c->lock);
        if (c->n_dirty < c->cap)
        {
            c->out[c->n_dirty++] = item;
            n = 0;
        }
        else
        {
            c->state[index] = XS_CHECK_RETRY;
            c->retry = true;
        }
        ReleaseSRWLockExclusive(&c->lock);
        if (n) IUnknown_Release((IUnknown *)item.res);
    }
}

/* Takes res as a candidate hashed outside dev->lock. False when the list is full: the caller checks it itself. */
static bool xs_collect_add_locked(struct xs_texture_check *c, UINT32 *n, UINT32 cap, struct xs_resource *res,
        bool hot, UINT32 gen)
{
    if (res->collect_gen == gen) return true;    /* already a candidate of this collection */
    /* A synchronous check also consumes the candidate. A cold scan later
     * in this collection must not enqueue the same upload a second time. */
    res->collect_gen = gen;
    if (*n >= cap) return false;
    if (!xs_try_addref_locked(&res->hdr)) return true;    /* being destroyed */
    c->cand[*n] = res;
    c->state[(*n)++] = hot ? XS_CHECK_HOT : XS_CHECK_COLD;
    return true;
}

struct xs_tex_check_pool_slot
{
    PTP_WORK work;
    struct xs_texture_check *cur;
    LONG in_use;
};

static struct xs_tex_check_pool_slot xs_tex_check_pool[2];

static void CALLBACK xs_tex_check_pool_proc(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    struct xs_tex_check_pool_slot *slot = context;
    struct xs_texture_check *chk = __atomic_load_n(&slot->cur, __ATOMIC_ACQUIRE);
    if (chk) xs_texture_check_proc(instance, chk, work);
}

static UINT32 xs_run_texture_checks(struct xs_device *dev, struct xs_texture_check *check, UINT32 count,
        UINT64 now_ms, struct xs_dirty_tex_item *out, UINT32 n_dirty, UINT32 cap)
{
    struct xs_tex_check_pool_slot *slot = NULL;
    PTP_WORK work = NULL;
    UINT32 i, s, helpers;

    if (!count) return n_dirty;
    helpers = min((count - 1u) / 2u, 7u);
    InitializeSRWLock(&check->lock);
    check->count = count;
    check->now_ms = now_ms;
    check->out = out;
    check->n_dirty = n_dirty;
    check->cap = cap;

    if (helpers)
    {
        for (s = 0; s < ARRAY_SIZE(xs_tex_check_pool); ++s)
        {
            if (InterlockedCompareExchange(&xs_tex_check_pool[s].in_use, 1, 0) == 0)
            {
                slot = &xs_tex_check_pool[s];
                if (!slot->work)
                    slot->work = CreateThreadpoolWork(xs_tex_check_pool_proc, slot, NULL);
                if (slot->work)
                {
                    __atomic_store_n(&slot->cur, check, __ATOMIC_RELEASE);
                    work = slot->work;
                }
                else
                {
                    InterlockedExchange(&slot->in_use, 0);
                    slot = NULL;
                }
                break;
            }
        }
        if (!work) work = CreateThreadpoolWork(xs_texture_check_proc, check, NULL);
        if (work)
            for (i = 0; i < helpers; ++i) SubmitThreadpoolWork(work);
    }
    xs_texture_check_proc(NULL, check, NULL);
    if (work)
    {
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        if (slot)
        {
            __atomic_store_n(&slot->cur, NULL, __ATOMIC_RELEASE);
            InterlockedExchange(&slot->in_use, 0);
        }
        else CloseThreadpoolWork(work);
    }
    /* More candidates can change than there are output slots. The scan
     * consumed their stream notifications. Re-arm every unsubmitted image
     * before giving up its candidate reference, including late raw views. */
    if (check->retry)
    {
        xs_dev_lock_enter(&dev->lock);
        for (i = 0; i < count; ++i)
        {
            struct xs_resource *r = check->cand[i];

            if (check->state[i] != XS_CHECK_RETRY) continue;
            __atomic_store_n(&r->stream_dirty, true, __ATOMIC_RELEASE);
            if (r->is_raw_placed && r->raw_index < dev->raw_placed_count
                    && dev->raw_placed_res[r->raw_index] == r)
                xs_raw_enqueue_dirty_locked(dev, r);
        }
        LeaveCriticalSection(&dev->lock);
    }
    for (i = 0; i < count; ++i) IUnknown_Release((IUnknown *)check->cand[i]);
    return check->n_dirty;
}

static SRWLOCK xs_collect_lock = SRWLOCK_INIT;

static UINT32 xs_device_collect_dirty_placed_resources_inner(struct xs_device *dev,
        struct xs_dirty_tex_item *out_texs, UINT32 cap);

UINT32 xs_device_collect_dirty_placed_resources(struct xs_device *dev, struct xs_dirty_tex_item *out_texs, UINT32 cap)
{
    UINT32 n;
    AcquireSRWLockExclusive(&xs_collect_lock);
    n = xs_device_collect_dirty_placed_resources_inner(dev, out_texs, cap);
    ReleaseSRWLockExclusive(&xs_collect_lock);
    return n;
}

static UINT32 xs_device_collect_dirty_placed_resources_inner(struct xs_device *dev,
        struct xs_dirty_tex_item *out_texs, UINT32 cap)
{
    struct xs_texture_check check;
    UINT32 i, n_dirty = 0, n_cand = 0, cand_cap = 0;
    UINT32 va_n, cold_start, gen, word;
    ULONGLONG now_ms;

    if (!dev) return 0;
    now_ms = GetTickCount64();
    memset(&check, 0, sizeof(check));

    /* Validate static views outside dev->lock, which every recording thread needs. */
    if (dev->static_upload_views)
    {
        struct xs_resource **list;
        UINT64 bytes;
        UINT32 i, n;
        bool borrowed;
        xs_dev_lock_enter(&dev->lock);
        n = xs_static_upload_snapshot_locked(dev, &list, &bytes, &borrowed);
        LeaveCriticalSection(&dev->lock);
        if (n) xs_sync_static_upload_views(dev, list, n, bytes);
        if (borrowed)
        {
            xs_dev_lock_enter(&dev->lock);
            dev->static_upload_snapshot_active = false;
            LeaveCriticalSection(&dev->lock);
        }
        else if (list)
        {
            for (i = 0; i < n; ++i) IUnknown_Release((IUnknown *)list[i]);
            HeapFree(GetProcessHeap(), 0, list);
        }
    }

    xs_dev_lock_enter(&dev->lock);
    gen = ++dev->collect_gen;
    va_n = dev->va_count;
    cold_start = va_n ? (dev->placed_cold_cursor % va_n) : 0;
    if (out_texs)
    {
        /* Reserve room for the dirty queue we can actually drain, plus the
         * rotating cold scan. A burst should be checked outside dev->lock. */
        UINT64 want = (UINT64)va_n + min(dev->raw_dirty_count, cap) + min(dev->raw_placed_count, 256u);

        if (want && want <= UINT32_MAX && want <= ~(SIZE_T)0 / (sizeof(*check.cand) + 1)
                && (check.cand = HeapAlloc(GetProcessHeap(), 0, want * (sizeof(*check.cand) + 1))))
        {
            check.state = (BYTE *)(check.cand + want);
            cand_cap = want;
        }
    }

    for (word = 0; word * 64 < va_n; ++word)
    {
        UINT64 candidates = xs_va_upload_mask(dev)[word];

        while (candidates)
        {
            struct xs_resource *res;
            bool is_hot, in_cold_win, due;

            i = word * 64 + __builtin_ctzll(candidates);
            candidates &= candidates - 1;
            res = dev->va_nodes[i].res;
            is_hot = __atomic_load_n(&res->cpu_dirty, __ATOMIC_ACQUIRE) || !res->last_upload_checksum
                    || (res->last_change_ms && (now_ms - res->last_change_ms) < 3000ull);
            in_cold_win = !is_hot && (i >= cold_start ? i - cold_start : i + va_n - cold_start) < 128u;

            /* Due resources are hashed below, without the lock. */
            if (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                due = !res->static_upload_prev && (is_hot || in_cold_win);
            else
                due = xs_texture_check_due(res, now_ms, is_hot, in_cold_win);
            if (due && xs_collect_add_locked(&check, &n_cand, cand_cap, res, is_hot, gen)) continue;
            xs_check_dirty_placed_tex_locked(res, now_ms, is_hot, in_cold_win, out_texs, &n_dirty, cap);
        }
    }

    if (va_n)
        dev->placed_cold_cursor = (cold_start + 128u) % va_n;

    /* Drain newly created / remapped raw placed textures in O(dirty) instead of scanning all 40k+ entries! */
    if (out_texs && n_dirty < cap && dev->raw_dirty_count)
    {
        UINT32 consumed = 0, limit = dev->raw_dirty_count;
        if (limit > cap - n_dirty)
        {
            InterlockedIncrement(&dev->raw_dirty_overflow_stat);
            limit = cap - n_dirty;
        }
        for (i = 0; i < limit && n_dirty < cap; ++i)
        {
            struct xs_resource *res = dev->raw_dirty_list[i];
            consumed = i + 1u;
            if (!res) continue;
            res->in_raw_dirty_list = false;
            if (res->collect_gen == gen) continue;
            if (!xs_collect_add_locked(&check, &n_cand, cand_cap, res, true, gen))
                xs_check_dirty_placed_tex_locked(res, now_ms, true, true, out_texs, &n_dirty, cap);
        }
        if (consumed < dev->raw_dirty_count)
            memmove(&dev->raw_dirty_list[0], &dev->raw_dirty_list[consumed],
                    (dev->raw_dirty_count - consumed) * sizeof(dev->raw_dirty_list[0]));
        __atomic_store_n(&dev->raw_dirty_count, dev->raw_dirty_count - consumed, __ATOMIC_RELEASE);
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
            if (!res || res->sparse || res->collect_gen == gen
                    || __atomic_load_n(&res->raw_idle, __ATOMIC_ACQUIRE)) continue;
            if (!xs_collect_add_locked(&check, &n_cand, cand_cap, res, false, gen))
                xs_check_dirty_placed_tex_locked(res, now_ms, false, true, out_texs, &n_dirty, cap);
        }
        dev->raw_cold_cursor = (rstart + rsweep) % rn;
    }

    LeaveCriticalSection(&dev->lock);

    n_dirty = xs_run_texture_checks(dev, &check, n_cand, now_ms, out_texs, n_dirty, cap);
    if (check.cand) HeapFree(GetProcessHeap(), 0, check.cand);
    return n_dirty;
}

/* Drain newly created raw placed textures (e.g. from descriptor watch sync, pending-page population,
 * or stride-buffer flush) that entered raw_dirty_list after the initial pre-submit collection. */
UINT32 xs_device_collect_raw_dirty_textures(struct xs_device *dev,
        struct xs_dirty_tex_item *out_texs, UINT32 start, UINT32 cap)
{
    struct xs_texture_check check;
    UINT64 now_ms;
    UINT32 i, n_dirty = start, n_cand = 0, cand_cap = 0, gen;

    struct xs_resource *stack_cand[128];
    BYTE stack_state[128];
    bool heap_cand = false;

    if (!dev || !out_texs || start >= cap
            || !__atomic_load_n(&dev->raw_dirty_count, __ATOMIC_ACQUIRE))
        return start;

    now_ms = GetTickCount64();
    memset(&check, 0, sizeof(check));

    xs_dev_lock_enter(&dev->lock);
    if (dev->raw_dirty_count)
    {
        UINT32 consumed = 0, limit = dev->raw_dirty_count;
        if (limit > cap - start)
        {
            InterlockedIncrement(&dev->raw_dirty_overflow_stat);
            limit = cap - start;
        }
        gen = ++dev->collect_gen;
        if (limit <= ARRAY_SIZE(stack_cand))
        {
            check.cand = stack_cand;
            check.state = stack_state;
            cand_cap = limit;
        }
        else if ((check.cand = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)limit * (sizeof(*check.cand) + 1))))
        {
            check.state = (BYTE *)(check.cand + limit);
            cand_cap = limit;
            heap_cand = true;
        }
        for (i = 0; i < limit && n_dirty < cap; ++i)
        {
            struct xs_resource *res = dev->raw_dirty_list[i];
            consumed = i + 1u;
            if (!res) continue;
            res->in_raw_dirty_list = false;
            if (res->collect_gen == gen) continue;
            if (!xs_collect_add_locked(&check, &n_cand, cand_cap, res, true, gen))
                xs_check_dirty_placed_tex_locked(res, now_ms, true, true, out_texs, &n_dirty, cap);
        }
        if (consumed < dev->raw_dirty_count)
            memmove(&dev->raw_dirty_list[0], &dev->raw_dirty_list[consumed],
                    (dev->raw_dirty_count - consumed) * sizeof(dev->raw_dirty_list[0]));
        __atomic_store_n(&dev->raw_dirty_count, dev->raw_dirty_count - consumed, __ATOMIC_RELEASE);
    }
    LeaveCriticalSection(&dev->lock);

    n_dirty = xs_run_texture_checks(dev, &check, n_cand, now_ms, out_texs, n_dirty, cap);
    if (heap_cand && check.cand) HeapFree(GetProcessHeap(), 0, check.cand);
    return n_dirty;
}

static xs_direct_graphics_call xs_watch_graphics_call(void)
{
    static xs_direct_graphics_call call;

    if (!call)
    {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll)
            call = (xs_direct_graphics_call)GetProcAddress(ntdll, "NtDirectGraphicsCall");
    }
    return call;
}

static void xs_try_enable_uav_write_watch(struct xs_resource *r)
{
    xs_direct_graphics_call call = xs_watch_graphics_call();
    MEMORY_BASIC_INFORMATION mbi;
    UINT64 args[2];

    if (!call || !r || !r->cpu_ptr || !r->desc.Width || XS_GETENV("XS_NO_UAV_WW")) return;
    if (VirtualQuery(r->cpu_ptr, &mbi, sizeof(mbi)) != sizeof(mbi) || !mbi.AllocationBase)
    {
        static LONG s_logs;
        if (InterlockedIncrement(&s_logs) <= 20)
            WARN("UAV_WATCH_FAIL no allocation at %p (w=%I64u state=%#x)\n", r->cpu_ptr, r->desc.Width, (unsigned)mbi.State);
        return;
    }

    args[0] = (UINT64)(ULONG_PTR)r->cpu_ptr;
    args[1] = r->desc.Width;
    {
        LONG st = call(0x001500C4u, args, sizeof(args), NULL, 0);
        if (st == 0)
        {
            r->uav_watch_alloc_base = mbi.AllocationBase;
            r->uav_watch_active = true;
            r->uav_watch_initial = true;
        }
        else
        {
            static LONG s_logs;
            if (InterlockedIncrement(&s_logs) <= 20)
                WARN("UAV_WATCH_FAIL status %#x at %p (w=%I64u alloc_base=%p type=%#x)\n", (unsigned)st, r->cpu_ptr,
                        r->desc.Width, mbi.AllocationBase, (unsigned)mbi.Type);
        }
    }
}

/* Watched buffers are processed under the device's upload lock. */
static __thread bool xs_watch_count_traffic;

typedef HRESULT (CDECL *xs_copy_regions_fn)(ID3D12GraphicsCommandList *, ID3D12Resource *,
        ID3D12Resource *, unsigned int, const VkBufferCopy *);

struct xs_watch_copy_batch
{
    xs_copy_regions_fn copy_regions;
    struct xs_device *device;
    ID3D12GraphicsCommandList *list;
    ID3D12Resource *dst, *src;
    UINT32 count, capacity, commands, regions_recorded, dispatches, blocks, eligible_64b;
    VkBufferCopy *regions;
    VkBufferCopy inline_regions[XS_WATCH_COPY_REGIONS];
};

static __thread struct xs_watch_copy_batch *xs_watch_copies;

static xs_copy_regions_fn xs_watch_copy_regions_fn(void)
{
    static int enabled = -1;
    static xs_copy_regions_fn fn;
    if (enabled < 0)
    {
        const char *option = XS_GETENV("XS_UPLOAD_BATCH");
        HMODULE module = (!option || strcmp(option, "0")) ? GetModuleHandleW(L"wined3d.dll") : NULL;
        if (module) fn = (xs_copy_regions_fn)GetProcAddress(module, "vkd3d_copy_buffer_regions");
        enabled = fn != NULL;
    }
    return fn;
}

static UINT32 xs_watch_scatter_min_ranges(void)
{
    static int val = -1;
    if (val < 0)
    {
        const char *e = XS_GETENV("XS_WATCH_SCATTER_MIN");
        int v = e ? atoi(e) : (int)XS_WATCH_SCATTER_MIN_RANGES;
        val = (v >= 1) ? v : (int)XS_WATCH_SCATTER_MIN_RANGES;
    }
    return (UINT32)val;
}

static UINT64 xs_watch_scatter_max_copy(void)
{
    static int val = -1;
    if (val < 0)
    {
        const char *e = XS_GETENV("XS_WATCH_SCATTER_MAX");
        int v = e ? atoi(e) : (int)XS_WATCH_SCATTER_MAX_COPY;
        if (v < (int)XS_WATCH_SCATTER_BLOCK) v = XS_WATCH_SCATTER_BLOCK;
        val = v & ~(int)(XS_WATCH_SCATTER_BLOCK - 1);
    }
    return (UINT64)val;
}

static bool xs_watch_scatter_range(const VkBufferCopy *region, bool vector)
{
    UINT64 max_copy = vector ? xs_watch_scatter_max_copy() : 2 * XS_WATCH_SCATTER_BLOCK;
    return region->size && region->size <= max_copy
            && !(region->size % XS_WATCH_SCATTER_BLOCK)
            && !((region->dstOffset | region->srcOffset) & (vector ? 15 : 3))
            && (region->dstOffset % XS_WATCH_SCATTER_WINDOW) + region->size <= XS_WATCH_SCATTER_WINDOW
            && (region->srcOffset % XS_WATCH_SCATTER_WINDOW) + region->size <= XS_WATCH_SCATTER_WINDOW;
}

static void xs_dispatch_watch_uploads(struct xs_watch_copy_batch *batch, bool vector)
{
    struct xs_watch_scatter *scatter = batch->device->watch_scatter;
    xs_dispatch_buffer_upload_fn dispatch = vector ? scatter->vector_dispatch : scatter->dispatch;
    ID3D12PipelineState *pipeline = vector ? scatter->vector_pipeline : scatter->pipeline;
    UINT32 min_ranges = xs_watch_scatter_min_ranges();
    UINT32 texel_shift = vector ? 4 : 2;
    UINT64 texel_mask = (1u << texel_shift) - 1;
    D3D12_RESOURCE_DESC src_desc, dst_desc;
    UINT32 first, end, i, out;

    if (!pipeline || batch->count < min_ranges) return;
    dst_desc = ID3D12Resource_GetDesc(batch->dst);
    if (!(dst_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return;
    src_desc = ID3D12Resource_GetDesc(batch->src);
    for (first = 0; first < batch->count; first = end)
    {
        const VkBufferCopy *region = &batch->regions[first];
        UINT64 dst = region->dstOffset & ~(XS_WATCH_SCATTER_WINDOW - 1);
        UINT64 src = region->srcOffset & ~(XS_WATCH_SCATTER_WINDOW - 1);
        struct vkd3d_raw_buffer_range views[3];
        UINT32 blocks = 0, eligible = 0, *index;
        struct xs_upload_chunk *table;
        UINT64 bytes, offset;

        for (end = first; end < batch->count; ++end)
        {
            UINT32 rblocks;
            region = &batch->regions[end];
            if (region->dstOffset - dst >= XS_WATCH_SCATTER_WINDOW
                    || region->srcOffset - src >= XS_WATCH_SCATTER_WINDOW)
                break;
            if (!xs_watch_scatter_range(region, vector)) continue;
            rblocks = (UINT32)(region->size / XS_WATCH_SCATTER_BLOCK);
            if (blocks && blocks + rblocks > 262144u) break;
            ++eligible;
            blocks += rblocks;
        }
        if (eligible < min_ranges)
        {
            if (end == first) end = first + 1;
            continue;
        }

        bytes = (UINT64)blocks * 2 * sizeof(*index);
        if (!(table = xs_reserve_upload(batch->device, bytes, 256, &offset))) continue;
        index = (UINT32 *)(table->ptr + offset);
        for (i = first; i < end; ++i)
        {
            UINT32 j;

            region = &batch->regions[i];
            if (!xs_watch_scatter_range(region, vector)) continue;
            for (j = 0; j < region->size; j += XS_WATCH_SCATTER_BLOCK)
            {
                *index++ = (region->srcOffset - src + j) >> texel_shift;
                *index++ = (region->dstOffset - dst + j) >> texel_shift;
            }
        }
        views[0] = (struct vkd3d_raw_buffer_range){batch->src, src,
                min(src_desc.Width - src, XS_WATCH_SCATTER_WINDOW) & ~texel_mask};
        views[1] = (struct vkd3d_raw_buffer_range){batch->dst, dst,
                min(dst_desc.Width - dst, XS_WATCH_SCATTER_WINDOW) & ~texel_mask};
        views[2] = (struct vkd3d_raw_buffer_range){table->buf, offset, bytes};
        /* The pending ranges are disjoint, so the remaining copies can
         * follow this dispatch without changing the last writer. */
        if (FAILED(dispatch(batch->list, scatter->root, pipeline, blocks, views))) continue;

        ++batch->dispatches;
        batch->blocks += blocks;
        for (i = first; i < end; ++i)
            if (xs_watch_scatter_range(&batch->regions[i], vector)) batch->regions[i].size = 0;
    }
    for (i = 0, out = 0; i < batch->count; ++i)
        if (batch->regions[i].size) batch->regions[out++] = batch->regions[i];
    batch->count = out;
}

static void xs_flush_watch_copies(struct xs_watch_copy_batch *batch)
{
    UINT32 first, n, i;

    if (!batch->count) return;
    batch->regions_recorded += batch->count;
    if (batch->device && batch->eligible_64b >= xs_watch_scatter_min_ranges())
    {
        xs_dispatch_watch_uploads(batch, true);
        xs_dispatch_watch_uploads(batch, false);
    }
    for (first = 0; first < batch->count; first += n)
    {
        n = min(batch->count - first, XS_WATCH_COPY_REGIONS);
        if (n > 1 && SUCCEEDED(batch->copy_regions(batch->list, batch->dst, batch->src, n, batch->regions + first)))
        {
            ++batch->commands;
            continue;
        }
        for (i = first; i < first + n; ++i)
        {
            const VkBufferCopy *region = &batch->regions[i];

            ID3D12GraphicsCommandList_CopyBufferRegion(batch->list, batch->dst, region->dstOffset,
                    batch->src, region->srcOffset, region->size);
        }
        batch->commands += n;
    }
    batch->count = 0;
    batch->eligible_64b = 0;
}

static void xs_record_watch_copy(ID3D12GraphicsCommandList *list, ID3D12Resource *dst, UINT64 dst_offset,
        ID3D12Resource *src, UINT64 src_offset, UINT64 size)
{
    struct xs_watch_copy_batch *batch = xs_watch_copies;
    if (batch)
    {
        if (batch->count)
        {
            VkBufferCopy *last = &batch->regions[batch->count - 1];

            if (batch->dst == dst && batch->src == src && last->dstOffset + last->size == dst_offset
                    && last->srcOffset + last->size == src_offset)
            {
                UINT64 max_copy = xs_watch_scatter_max_copy();
                bool was_el = (last->size >= XS_WATCH_SCATTER_BLOCK && last->size <= max_copy
                        && !(last->size % XS_WATCH_SCATTER_BLOCK));
                bool now_el;
                last->size += size;
                now_el = (last->size >= XS_WATCH_SCATTER_BLOCK && last->size <= max_copy
                        && !(last->size % XS_WATCH_SCATTER_BLOCK));
                if (!was_el && now_el) ++batch->eligible_64b;
                else if (was_el && !now_el && batch->eligible_64b) --batch->eligible_64b;
                return;
            }
            if (batch->dst != dst || batch->src != src || batch->count == batch->capacity
                    || last->dstOffset + last->size > dst_offset)
                xs_flush_watch_copies(batch);
        }
        if (!batch->count) batch->list = list;
        batch->dst = dst;
        batch->src = src;
        if (size >= XS_WATCH_SCATTER_BLOCK && size <= xs_watch_scatter_max_copy() && !(size % XS_WATCH_SCATTER_BLOCK))
            ++batch->eligible_64b;
        batch->regions[batch->count++] = (VkBufferCopy){src_offset, dst_offset, size};
    }
    else ID3D12GraphicsCommandList_CopyBufferRegion(list, dst, dst_offset, src, src_offset, size);
}

bool xs_stage_sparse_upload(struct xs_device *dev, ID3D12GraphicsCommandList *list, ID3D12Resource *dst,
        UINT64 offset, const void *data, SIZE_T size)
{
    struct xs_upload_chunk *chunk;
    UINT64 src_offset;

    if (!(chunk = xs_reserve_upload(dev, size, 16, &src_offset))) return false;
    memcpy(chunk->ptr + src_offset, data, size);
    xs_record_watch_copy(list, dst, offset, chunk->buf, src_offset, size);
    return true;
}

void xs_upload_batch_begin(void *storage, SIZE_T storage_size)
{
    struct xs_watch_copy_batch *batch = (struct xs_watch_copy_batch *)storage;
    if (!batch || storage_size < sizeof(*batch) || xs_watch_copies) return;
    memset(batch, 0, sizeof(*batch));
    batch->copy_regions = xs_watch_copy_regions_fn();
    batch->regions = batch->inline_regions;
    batch->capacity = ARRAY_SIZE(batch->inline_regions);
    if (batch->copy_regions) xs_watch_copies = batch;
}

void xs_upload_batch_end(void *storage)
{
    struct xs_watch_copy_batch *batch = (struct xs_watch_copy_batch *)storage;
    if (!batch || xs_watch_copies != batch) return;
    xs_flush_watch_copies(batch);
    xs_watch_copies = NULL;
}

bool xs_stage_sparse_upload_runs(struct xs_device *dev, ID3D12GraphicsCommandList *list, ID3D12Resource *dst,
        UINT64 offset, const BYTE *snapshot, SIZE_T size, const struct xs_sparse_upload_run *runs, UINT32 count)
{
    struct xs_watch_copy_batch *batch = xs_watch_copies;
    VkBufferCopy *next_region = NULL, *end_region = NULL;
    struct xs_upload_chunk *chunk;
    UINT64 src_offset;
    UINT32 i;

    if (!(chunk = xs_reserve_upload(dev, size, 16, &src_offset))) return false;
    for (i = 0; i < count; ++i)
    {
        const struct xs_sparse_upload_run *run = &runs[i];

        if (run->size == 1) chunk->ptr[src_offset] = snapshot[run->offset];
        else memcpy(chunk->ptr + src_offset, snapshot + run->offset, run->size);
        if (next_region != end_region)
            *next_region++ = (VkBufferCopy){src_offset, offset + run->offset, run->size};
        else
        {
            xs_record_watch_copy(list, dst, offset + run->offset, chunk->buf, src_offset, run->size);
            if (batch)
            {
                UINT32 n = min(count - i - 1, batch->capacity - batch->count);

                /* The first run goes through the normal merger. Within
                 * a tile the remaining ranges are ordered and separated. */
                next_region = batch->regions + batch->count;
                end_region = next_region + n;
                batch->count += n;
            }
        }
        src_offset += run->size;
    }
    return true;
}

bool xs_record_sparse_uploads(struct xs_upload_recording *upload, bool *recorded)
{
    struct xs_watch_copy_batch copies = {0};
    bool success;

    copies.copy_regions = xs_watch_copy_regions_fn();
    copies.regions = copies.inline_regions;
    copies.capacity = ARRAY_SIZE(copies.inline_regions);
    if (copies.copy_regions) xs_watch_copies = &copies;
    success = xs_sparse_prepare(upload, recorded);
    xs_watch_copies = NULL;
    return success;
}

void xs_flush_sparse_uploads(void)
{
    if (xs_watch_copies) xs_flush_watch_copies(xs_watch_copies);
}

#define XS_UAV_UPLOAD_RUN_MAX (4u * 1024 * 1024)

static void xs_invalidate_watch_items(struct xs_device *dev);

struct xs_uav_upload_run
{
    UINT64 start, size, offset;
};

struct xs_uav_upload_batch
{
    struct xs_uav_upload_run runs[64];
    UINT64 size;
    UINT32 count;
};

/* Default off (XS_UAV_DWORD_UPLOAD=1 enables per-dword uploads): uploading whole dirty 64-byte cache lines
 * avoids the 4-byte ABA hazard where a CPU reset writes the shadow's old value (e.g. 0) back over a GPU-written
 * dword in a double-buffered arena and per-dword diffing drops the write, leaving stale GPU state latched on one
 * frame parity. Whole-line uploads also cut up_ww CPU and copy-region overhead by ~30%. */
static bool xs_uav_dword_uploads(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *option = XS_GETENV("XS_UAV_DWORD_UPLOAD");
        on = option && !strcmp(option, "1");
    }
    return on;
}

static void xs_uav_record_changed_dwords(struct xs_device *dev, ID3D12GraphicsCommandList *host_cl,
        struct xs_resource *res, const struct xs_uav_upload_run *run, const BYTE *snapshot,
        BYTE *chunk_dst, ID3D12Resource *src, UINT64 aligned)
{
    const BYTE *cpu = snapshot + run->offset;
    BYTE *shadow = res->uav_buf_shadow + run->start;
    UINT64 pos = 0, size = run->size, aligned_end = size & ~3ull, start;

    while (pos < aligned_end)
    {
        /* Fast 64-bit skip over unchanged regions in cached system RAM */
        while (pos + 8 <= aligned_end
                && *(const UINT64 *)(cpu + pos) == *(const UINT64 *)(shadow + pos))
            pos += 8;
        if (pos + 4 <= aligned_end
                && *(const UINT32 *)(cpu + pos) == *(const UINT32 *)(shadow + pos))
        {
            pos += 4;
            continue;
        }
        if (pos >= aligned_end) break;
        start = pos;
        pos += 4;
        while (pos < aligned_end
                && *(const UINT32 *)(cpu + pos) != *(const UINT32 *)(shadow + pos))
            pos += 4;
        memcpy(shadow + start, cpu + start, (SIZE_T)(pos - start));
        if (chunk_dst)
            memcpy(chunk_dst + run->offset + start, cpu + start, (SIZE_T)(pos - start));
        xs_record_watch_copy(host_cl, res->host_res, run->start + start, src, aligned + run->offset + start,
                pos - start);
        if (xs_watch_count_traffic)
        {
            res->dbg_watch_uploaded += pos - start;
            ++res->dbg_watch_copies;
        }
    }
    if (aligned_end < size && memcmp(cpu + aligned_end, shadow + aligned_end, (SIZE_T)(size - aligned_end)))
    {
        SIZE_T rem = (SIZE_T)(size - aligned_end);
        memcpy(shadow + aligned_end, cpu + aligned_end, rem);
        if (chunk_dst)
            memcpy(chunk_dst + run->offset + aligned_end, cpu + aligned_end, rem);
        xs_record_watch_copy(host_cl, res->host_res, run->start + aligned_end, src,
                aligned + run->offset + aligned_end, rem);
        if (xs_watch_count_traffic)
        {
            res->dbg_watch_uploaded += rem;
            ++res->dbg_watch_copies;
        }
    }
}

static void xs_uav_flush_uploads(struct xs_device *dev, struct xs_upload_recording *upload,
        struct xs_resource *res, struct xs_uav_upload_batch *batch, bool *buf_dirty, bool *gpu_work,
        const BYTE *packed)
{
    ID3D12GraphicsCommandList *host_cl;
    struct xs_upload_chunk *chunk;
    UINT64 aligned;
    static int cpu_snapshot = -1;
    const BYTE *snapshot = packed;
    bool dword_mode = xs_uav_dword_uploads();
    UINT32 i;

    if (!batch->count) return;
    host_cl = upload->list;
    if (!host_cl) host_cl = xs_get_upload_list(upload);
    if (!host_cl || !(chunk = xs_reserve_upload(dev, batch->size, 16, &aligned)))
    {
        res->uav_watch_initial = true;
        xs_invalidate_watch_items(dev);
        batch->count = 0;
        batch->size = 0;
        return;
    }
    if (!snapshot)
    {
        BYTE *gather = chunk->ptr + aligned;

        if (cpu_snapshot < 0)
        {
            const char *option = XS_GETENV("XS_UPLOAD_CPU_SNAPSHOT");
            cpu_snapshot = !option || strcmp(option, "0");
        }
        if (cpu_snapshot)
        {
            if (!dev->uav_upload_snapshot)
                dev->uav_upload_snapshot = VirtualAlloc(NULL, XS_UAV_UPLOAD_RUN_MAX, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (dev->uav_upload_snapshot) gather = dev->uav_upload_snapshot;
        }

        /* Finish every guest read before updating the shadow or recording
         * copies. If a mapping faults, the next pass can retry the batch. */
        for (i = 0; i < batch->count; ++i)
        {
            const struct xs_uav_upload_run *run = &batch->runs[i];

            memcpy(gather + run->offset, (const BYTE *)res->cpu_ptr + run->start, (SIZE_T)run->size);
        }
        snapshot = gather;
    }
    res->uav_shadow_pristine = false;
    /* In dword mode, write only changed dword spans into WC chunk->ptr instead of copying unchanged bytes. */
    if (!dword_mode && snapshot != chunk->ptr + aligned)
        memcpy(chunk->ptr + aligned, snapshot, (SIZE_T)batch->size);
    for (i = 0; i < batch->count; ++i)
    {
        const struct xs_uav_upload_run *run = &batch->runs[i];

        if (dword_mode)
        {
            xs_uav_record_changed_dwords(dev, host_cl, res, run, snapshot,
                    snapshot != chunk->ptr + aligned ? chunk->ptr + aligned : NULL,
                    chunk->buf, aligned);
            continue;
        }
        /* Inline the common single-block shadow update. */
        if (run->size == 64)
            memcpy(res->uav_buf_shadow + run->start, snapshot + run->offset, 64);
        else
            memcpy(res->uav_buf_shadow + run->start, snapshot + run->offset, (SIZE_T)run->size);
        if (dev->dbg_present_count >= 798 && dev->dbg_present_count <= 812 && res->desc.Width > 100000000ull
                && XS_GETENV("XS_DUMP_FRAME"))
            WARN("UAV_EMIT f=%I64u res=%p [%#I64x..%#I64x) len=%I64u aligned=%#I64x\n", dev->dbg_present_count,
                    res, run->start, run->start + run->size, run->size, aligned + run->offset);
        xs_record_watch_copy(host_cl, res->host_res, run->start, chunk->buf, aligned + run->offset, run->size);
        if (xs_watch_count_traffic)
        {
            res->dbg_watch_uploaded += run->size;
            ++res->dbg_watch_copies;
        }
    }
    batch->count = 0;
    batch->size = 0;
    *buf_dirty = true;
    *gpu_work = true;
}

static void xs_uav_batch_run(struct xs_device *dev, struct xs_upload_recording *upload, struct xs_resource *res,
        struct xs_uav_upload_batch *batch, UINT64 start, UINT64 end, bool *buf_dirty, bool *gpu_work)
{
    UINT64 size = end - start;

    if (batch->count == ARRAY_SIZE(batch->runs) || batch->size + size > XS_UAV_UPLOAD_RUN_MAX)
        xs_uav_flush_uploads(dev, upload, res, batch, buf_dirty, gpu_work, NULL);

    /* Only the last comparison block in a slice can be shorter than 64 bytes. */
    batch->runs[batch->count++] = (struct xs_uav_upload_run){start, size, batch->size};
    batch->size += size;
}

/* Optionally retain the number of complete equal blocks before a mismatch. */
static inline bool xs_shadow_equal(const BYTE *a, const BYTE *b, SIZE_T size, SIZE_T *prefix)
{
    SIZE_T total = size;

#if defined(__x86_64__) && !defined(__arm64ec__)
    while (size >= 64)
    {
        __m128i m0 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)a), _mm_loadu_si128((const __m128i *)b));
        __m128i m1 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + 16)), _mm_loadu_si128((const __m128i *)(b + 16)));
        __m128i m2 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + 32)), _mm_loadu_si128((const __m128i *)(b + 32)));
        __m128i m3 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + 48)), _mm_loadu_si128((const __m128i *)(b + 48)));

        if (_mm_movemask_epi8(_mm_and_si128(_mm_and_si128(m0, m1), _mm_and_si128(m2, m3))) != 0xffff)
        {
            if (prefix) *prefix = total - size;
            return false;
        }
        a += 64;
        b += 64;
        size -= 64;
    }
#endif
    if (prefix) *prefix = total - size;
    return !size || !memcmp(a, b, size);
}

#if defined(__x86_64__) && !defined(__arm64ec__)
/* The full-scan path often compares several MiB with only a few dirty
 * pages. Skip complete clean pages before the 64-byte run builder. */
static SIZE_T __attribute__((target("avx2"))) xs_uav_clean_prefix_avx2(const BYTE *a, const BYTE *b, SIZE_T size)
{
    SIZE_T i = 0;

    while (size - i >= 128)
    {
        __m256i d0 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)(a + i)),
                _mm256_loadu_si256((const __m256i *)(b + i)));
        __m256i d1 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)(a + i + 32)),
                _mm256_loadu_si256((const __m256i *)(b + i + 32)));
        __m256i d2 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)(a + i + 64)),
                _mm256_loadu_si256((const __m256i *)(b + i + 64)));
        __m256i d3 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)(a + i + 96)),
                _mm256_loadu_si256((const __m256i *)(b + i + 96)));
        __m256i diff = _mm256_or_si256(_mm256_or_si256(d0, d1), _mm256_or_si256(d2, d3));

        if (!_mm256_testz_si256(diff, diff)) return i & ~(SIZE_T)4095;
        i += 128;
    }

    return i == size || !memcmp(a + i, b + i, size - i) ? size : i & ~(SIZE_T)4095;
}

/* Snapshot only the blocks that differ, using the bytes from the comparison. */
static UINT64 __attribute__((target("avx2"))) xs_uav_dirty_page_avx2(const BYTE *a, const BYTE *b, BYTE *snapshot)
{
    UINT64 mask = 0;
    UINT32 i;

    for (i = 0; i < 64; ++i)
    {
        SIZE_T offset = i * 64;
        __m256i first = _mm256_loadu_si256((const __m256i *)(a + offset));
        __m256i second = _mm256_loadu_si256((const __m256i *)(a + offset + 32));
        __m256i diff = _mm256_or_si256(_mm256_xor_si256(first, _mm256_loadu_si256((const __m256i *)(b + offset))),
                _mm256_xor_si256(second, _mm256_loadu_si256((const __m256i *)(b + offset + 32))));

        if (_mm256_testz_si256(diff, diff)) continue;
        mask |= 1ull << i;
        _mm256_storeu_si256((__m256i *)snapshot, first);
        _mm256_storeu_si256((__m256i *)(snapshot + 32), second);
        snapshot += 64;
    }
    return mask;
}

static bool xs_uav_has_avx2(void)
{
    static int avx2_available = -1;
    int available = __atomic_load_n(&avx2_available, __ATOMIC_RELAXED);

    if (available < 0)
    {
        available = IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE)
                && (GetEnabledXStateFeatures() & XSTATE_MASK_AVX);
        __atomic_store_n(&avx2_available, available, __ATOMIC_RELAXED);
    }
    return available;
}
#endif

static xs_uav_clean_prefix_fn xs_uav_full_scan_prefix(void)
{
#if defined(__x86_64__) && !defined(__arm64ec__)
    if (xs_uav_has_avx2()) return xs_uav_clean_prefix_avx2;
#endif
    return NULL;
}

static void xs_uav_compare_slice(struct xs_device *dev, struct xs_upload_recording *upload,
        struct xs_resource *res, UINT64 slice_start, UINT64 slice_end, bool *buf_dirty, bool *gpu_work,
        xs_uav_clean_prefix_fn clean_prefix)
{
    const BYTE *cpu = (const BYTE *)res->cpu_ptr;
    BYTE *shd = res->uav_buf_shadow;
    UINT64 cur = slice_start;
    UINT64 run_start = ~0ull, run_end = 0;
    struct xs_uav_upload_batch batch;

    if (slice_end > res->desc.Width) slice_end = res->desc.Width;
    if (slice_start >= slice_end) return;
    batch.count = 0;
    batch.size = 0;
    if (xs_watch_count_traffic) res->dbg_watch_compared += slice_end - slice_start;
#if defined(__x86_64__) && !defined(__arm64ec__)
    if (!clean_prefix && !((slice_end - slice_start) & 4095) && dev->uav_upload_snapshot && xs_uav_has_avx2())
    {
        /* upload_lock keeps the packed bytes live through the staging and shadow copies. */
        BYTE *snapshot = dev->uav_upload_snapshot;
        for (cur = slice_start; cur < slice_end; cur += 4096)
        {
            UINT64 dirty = xs_uav_dirty_page_avx2(cpu + cur, shd + cur, snapshot);
            if (!dirty) continue;
            batch.count = 0;
            batch.size = 0;
            while (dirty)
            {
                UINT32 first = __builtin_ctzll(dirty), end;
                UINT64 clean = ~dirty & (~0ull << first);

                end = clean ? __builtin_ctzll(clean) : 64;
                batch.runs[batch.count++] = (struct xs_uav_upload_run){cur + first * 64, (end - first) * 64, batch.size};
                batch.size += (end - first) * 64;
                dirty = end < 64 ? dirty & (~0ull << end) : 0;
            }
            xs_uav_flush_uploads(dev, upload, res, &batch, buf_dirty, gpu_work, snapshot);
        }
        return;
    }
#endif
    while (cur < slice_end)
    {
        UINT64 page_end;
        SIZE_T prefix;

        if (clean_prefix && run_start == ~0ull && slice_end - cur >= 16384)
        {
            cur += clean_prefix(cpu + cur, shd + cur, slice_end - cur);
            if (cur == slice_end) break;
        }
        page_end = cur + min(4096, slice_end - cur);
        if (xs_shadow_equal(cpu + cur, shd + cur, page_end - cur, &prefix))
        {
            if (run_start != ~0ull)
            {
                xs_uav_batch_run(dev, upload, res, &batch, run_start, run_end, buf_dirty, gpu_work);
                run_start = ~0ull;
            }
            cur = page_end;
            continue;
        }
        if (prefix && run_start != ~0ull)
        {
            xs_uav_batch_run(dev, upload, res, &batch, run_start, run_end, buf_dirty, gpu_work);
            run_start = ~0ull;
        }
        cur += prefix;
        while (cur < page_end)
        {
            UINT64 clen = min(64, page_end - cur);

            if (!xs_shadow_equal(cpu + cur, shd + cur, clen, NULL))
            {
                if (run_start == ~0ull) run_start = cur;
                run_end = cur + clen;
                if (run_end - run_start >= XS_UAV_UPLOAD_RUN_MAX)
                {
                    xs_uav_batch_run(dev, upload, res, &batch, run_start, run_end, buf_dirty, gpu_work);
                    run_start = ~0ull;
                }
            }
            else if (run_start != ~0ull)
            {
                xs_uav_batch_run(dev, upload, res, &batch, run_start, run_end, buf_dirty, gpu_work);
                run_start = ~0ull;
            }
            cur += clen;
        }
    }
    if (run_start != ~0ull)
        xs_uav_batch_run(dev, upload, res, &batch, run_start, run_end, buf_dirty, gpu_work);
    xs_uav_flush_uploads(dev, upload, res, &batch, buf_dirty, gpu_work, NULL);
}

static LONG xs_guest_read_fault(EXCEPTION_POINTERS *ep, void *ctx)
{
    const struct xs_resource *res = ctx;
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    return er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2
            && er->ExceptionInformation[0] == 0
            && er->ExceptionInformation[1] - (UINT_PTR)res->cpu_ptr < res->desc.Width
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

static void xs_uav_diff_and_upload_slice(struct xs_device *dev, struct xs_upload_recording *upload,
        struct xs_resource *res, UINT64 start, UINT64 end, bool *buf_dirty, bool *gpu_work,
        xs_uav_clean_prefix_fn clean_prefix)
{
    __TRY
    {
        xs_uav_compare_slice(dev, upload, res, start, end, buf_dirty, gpu_work, clean_prefix);
    }
    __EXCEPT_CTX(xs_guest_read_fault, res)
    {
        /* Physical pages can disappear after VirtualQuery or GetWriteWatch.
         * Retry after the mapping changes, including pages whose watch was reset. */
        res->uav_watch_initial = true;
        xs_invalidate_watch_items(dev);
    }
    __ENDTRY
}

static UINT64 xs_uav_scan_region(const BYTE *cpu, UINT64 offset, UINT64 size, bool *readable)
{
    MEMORY_BASIC_INFORMATION mbi;
    UINT64 end;

    if (VirtualQuery(cpu + offset, &mbi, sizeof(mbi)) != sizeof(mbi) || !mbi.RegionSize) return offset;
    end = (UINT64)((const BYTE *)mbi.BaseAddress - cpu) + (UINT64)mbi.RegionSize;
    *readable = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
    return min(end, size);
}

static void xs_uav_full_scan_buf(struct xs_device *dev, struct xs_upload_recording *upload,
        struct xs_resource *res, bool *buf_dirty, bool *gpu_work)
{
    xs_uav_clean_prefix_fn clean_prefix = xs_uav_full_scan_prefix();
    const BYTE *cpu = res->cpu_ptr;
    UINT64 off = 0;

    while (off < res->desc.Width)
    {
        UINT64 reg_end;
        bool readable;

        reg_end = xs_uav_scan_region(cpu, off, res->desc.Width, &readable);
        if (reg_end <= off) break;
        if (readable)
            xs_uav_diff_and_upload_slice(dev, upload, res, off, reg_end, buf_dirty, gpu_work, clean_prefix);
        off = reg_end;
    }
}

#define XS_UAV_FULL_SCAN_BATCH 128u
#define XS_UAV_FULL_SCAN_CHUNK (64u * 1024)
#define XS_FULL_SCAN_TASK_CHUNK (256u * 1024)
#define XS_FULL_SCAN_MAX_WORKERS 16u
#define XS_WW_DIFF_MAX_WORKERS 16u
#define XS_WW_DIFF_SLICE_CHUNK (256u << 10)
#define XS_WW_WORKER_SNAP_BYTES (16u * 1024u * 1024u)
#define XS_WW_WORKER_MAX_RUNS 65536u

struct xs_uav_full_scan_extent
{
    UINT64 offset, size;
    UINT32 first_task, task_count;
};

struct xs_uav_full_scan_job
{
    struct xs_resource *res;
    bool *dirty;
    const struct gameos_read_epoch *epoch;
    UINT32 epoch_count, tile_count;
    struct xs_uav_full_scan_extent extents[16];
    UINT32 extent_count;
    bool comparable;
    volatile LONG faulted;
};

struct xs_uav_full_scan_task
{
    UINT16 job_idx;
    UINT8  dirty_mask; /* 4 bits for four 64 KiB sub-chunks */
    UINT8  sub_count;
    UINT64 offset;
    UINT32 size;
};

struct xs_uav_full_scan_ctx
{
    struct xs_uav_full_scan_batch *batch;
    struct xs_uav_full_scan_task *tasks;
    UINT32 task_count;
    UINT32 task_cap;
    volatile LONG next_task;
};

struct xs_uav_full_scan_batch
{
    struct xs_uav_full_scan_job jobs[XS_UAV_FULL_SCAN_BATCH];
    xs_uav_clean_prefix_fn compare;
    UINT64 bytes;
    UINT32 count;
    LONG next;
};

struct xs_ww_diff_slice
{
    struct xs_resource *res;
    UINT32 buf_idx;
    UINT64 start;
    UINT64 end;
    UINT8  wid;
    bool   faulted;
    bool   overflow;
    UINT32 snap_base;
    UINT32 snap_bytes;
    UINT32 run_first;
    UINT32 run_count;
};

struct xs_ww_diff_worker
{
    BYTE *snap;
    struct xs_uav_upload_run *runs;
};

/* Only the backing arrays survive a batch. Keep the write cursor on
 * the callback stack so workers don't contend for one cache line. */
struct xs_ww_diff_cursor
{
    BYTE *snap;
    struct xs_uav_upload_run *runs;
    UINT32 run_used;
};

struct xs_ww_copy_job
{
    BYTE *dst;
    const struct xs_ww_diff_slice *slice;
};

#define XS_UAV_SCAN_SLICES 2048u

struct xs_ww_diff_ctx
{
    struct xs_ww_diff_slice *slices;
    /* The upload owner retains these proofs until all snapshot work joins. */
    DECLSPEC_ALIGN(8) BYTE scan_layout[2 * XS_UAV_FULL_SCAN_BATCH * sizeof(struct gameos_read_epoch)
            + XS_UAV_SCAN_SLICES * sizeof(struct gameos_watch_slice)];
    struct xs_uav_full_scan_job *full_scans;
    UINT32 slice_count;
    UINT32 slice_cap;
    struct xs_ww_copy_job *copy_jobs;
    UINT32 copy_job_count;
    UINT32 copy_job_cap;
    bool   dword_mode;
    UINT32 worker_count;
    volatile LONG next_wid;
    volatile LONG next_slice;
    volatile LONG next_copy_job;
    struct xs_ww_diff_worker workers[XS_WW_DIFF_MAX_WORKERS];
};

static bool xs_ww_reserve_slices(struct xs_ww_diff_ctx *ctx, UINT32 count)
{
    struct xs_ww_diff_slice *slices;
    UINT32 cap;

    if (count <= ctx->slice_cap) return true;
    cap = max(count, ctx->slice_cap ? 2 * ctx->slice_cap : 256u);
    if (!(slices = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)cap * sizeof(*slices)))) return false;
    if (ctx->slices)
    {
        memcpy(slices, ctx->slices, (SIZE_T)ctx->slice_count * sizeof(*slices));
        HeapFree(GetProcessHeap(), 0, ctx->slices);
    }
    ctx->slices = slices;
    ctx->slice_cap = cap;
    return true;
}

static void xs_watch_workers_cleanup(struct xs_device *dev)
{
    UINT32 i;
    if (dev->full_scan_work)
    {
        CloseThreadpoolWork(dev->full_scan_work);
        dev->full_scan_work = NULL;
    }
    if (dev->full_scan_ctx)
    {
        HeapFree(GetProcessHeap(), 0, dev->full_scan_ctx->tasks);
        HeapFree(GetProcessHeap(), 0, dev->full_scan_ctx);
        dev->full_scan_ctx = NULL;
    }
    if (dev->ww_diff_work)
    {
        CloseThreadpoolWork(dev->ww_diff_work);
        dev->ww_diff_work = NULL;
    }
    if (dev->ww_copy_work)
    {
        CloseThreadpoolWork(dev->ww_copy_work);
        dev->ww_copy_work = NULL;
    }
    if (dev->tex_detile_work)
    {
        CloseThreadpoolWork(dev->tex_detile_work);
        dev->tex_detile_work = NULL;
    }
    if (dev->tex_detile_pack)
    {
        HeapFree(GetProcessHeap(), 0, dev->tex_detile_pack);
        dev->tex_detile_pack = NULL;
    }
    if (dev->ww_diff_ctx)
    {
        for (i = 0; i < XS_WW_DIFF_MAX_WORKERS; ++i)
        {
            if (dev->ww_diff_ctx->workers[i].snap)
                VirtualFree(dev->ww_diff_ctx->workers[i].snap, 0, MEM_RELEASE);
            HeapFree(GetProcessHeap(), 0, dev->ww_diff_ctx->workers[i].runs);
        }
        HeapFree(GetProcessHeap(), 0, dev->ww_diff_ctx->copy_jobs);
        HeapFree(GetProcessHeap(), 0, dev->ww_diff_ctx->slices);
        HeapFree(GetProcessHeap(), 0, dev->ww_diff_ctx);
        dev->ww_diff_ctx = NULL;
    }
    if (dev->stage_watch_cache)
    {
        HeapFree(GetProcessHeap(), 0, dev->stage_watch_cache);
        dev->stage_watch_cache = NULL;
    }
    for (i = 0; i < ARRAY_SIZE(dev->desc_worker_watches); ++i)
    {
        if (dev->desc_worker_watches[i])
        {
            HeapFree(GetProcessHeap(), 0, dev->desc_worker_watches[i]);
            dev->desc_worker_watches[i] = NULL;
        }
    }
    if (dev->desc_scan_work)
    {
        CloseThreadpoolWork(dev->desc_scan_work);
        dev->desc_scan_work = NULL;
    }
    if (dev->desc_scan_job)
    {
        HeapFree(GetProcessHeap(), 0, dev->desc_scan_job);
        dev->desc_scan_job = NULL;
    }
}

struct xs_stage_watch_cache *xs_stage_watch_get_worker(struct xs_device *dev, UINT32 worker_idx)
{
    struct xs_stage_watch_cache *w;

    if (!dev || worker_idx >= ARRAY_SIZE(dev->desc_worker_watches)) return NULL;
    w = dev->desc_worker_watches[worker_idx];
    if (!w)
    {
        w = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*w));
        if (!w) return NULL;
        w->device = dev;
        dev->desc_worker_watches[worker_idx] = w;
    }
    /* The submitter installs the group before launching any helpers
     * and joins them all before starting the next pass. */
    w->group = dev->stage_watch_cache ? dev->stage_watch_cache->group : NULL;
    w->lookup_hint = 0;
    if (!++w->pass_gen)
    {
        memset(w->entries, 0, sizeof(w->entries));
        w->pass_gen = 1;
    }
    return w;
}

static bool xs_uav_find_scan_extents(struct xs_uav_full_scan_job *job)
{
    const struct xs_resource *res = job->res;
    UINT64 offset = 0;

    while (offset < res->desc.Width)
    {
        bool readable;
        UINT64 end = xs_uav_scan_region(res->cpu_ptr, offset, res->desc.Width, &readable);

        if (end <= offset) return false;
        if (readable)
        {
            if (job->extent_count == ARRAY_SIZE(job->extents)) return false;
            job->extents[job->extent_count++] = (struct xs_uav_full_scan_extent){.offset = offset, .size = end - offset};
        }
        offset = end;
    }
    return true;
}

static void CALLBACK xs_uav_compare_full_scan_tasks(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    struct xs_uav_full_scan_ctx *ctx = context;
    struct xs_uav_full_scan_batch *batch = ctx->batch;
    UINT32 t;

    (void)instance;
    (void)work;
    while ((t = (UINT32)(InterlockedIncrement(&ctx->next_task) - 1)) < ctx->task_count)
    {
        struct xs_uav_full_scan_task *task = &ctx->tasks[t];
        struct xs_uav_full_scan_job *job = &batch->jobs[task->job_idx];
        struct xs_resource *res = job->res;
        UINT8 mask = 0;

        if (__atomic_load_n(&job->faulted, __ATOMIC_ACQUIRE)) continue;
        __TRY
        {
            const BYTE *cpu = res->cpu_ptr;
            UINT32 sub;

            for (sub = 0; sub < task->sub_count; ++sub)
            {
                UINT64 start = task->offset + (UINT64)sub * XS_UAV_FULL_SCAN_CHUNK;
                SIZE_T len = (SIZE_T)min((UINT64)XS_UAV_FULL_SCAN_CHUNK, task->offset + task->size - start);

                if (batch->compare(cpu + start, res->uav_buf_shadow + start, len) != len)
                    mask |= (UINT8)(1u << sub);
            }
            task->dirty_mask = mask;
        }
        __EXCEPT_CTX(xs_guest_read_fault, res)
        {
            __atomic_store_n(&job->faulted, 1, __ATOMIC_RELEASE);
        }
        __ENDTRY
    }
}

#if defined(__x86_64__) && !defined(__arm64ec__)
static bool xs_ww_snapshot_full_scans(struct xs_device *dev, struct xs_upload_recording *upload,
        struct xs_uav_full_scan_batch *batch, xs_direct_graphics_call call, bool *gpu_work);
#endif

static void xs_uav_flush_full_scan_batch(struct xs_uav_full_scan_batch *batch, struct xs_device *dev,
        struct xs_upload_recording *upload, bool *gpu_work)
{
    struct gameos_read_range ranges[XS_UAV_FULL_SCAN_BATCH];
    struct gameos_read_epoch epochs[XS_UAV_FULL_SCAN_BATCH] = {0};
    struct xs_uav_full_scan_ctx *ctx;
    xs_direct_graphics_call call;
    UINT32 i, count = batch->count, ready = 0, total_tasks = 0, workers, w;

    if (!count) return;
#if defined(__x86_64__) && !defined(__arm64ec__)
    if (batch->compare && xs_ww_snapshot_full_scans(dev, upload, batch, xs_watch_graphics_call(), gpu_work))
    {
        batch->count = 0;
        batch->bytes = 0;
        return;
    }
#endif
    if (batch->compare && batch->bytes >= (256u << 10) && (call = xs_watch_graphics_call()))
    {
        for (i = 0; i < count; ++i)
        {
            struct xs_resource *res = batch->jobs[i].res;
            ranges[i] = (struct gameos_read_range){(UINT_PTR)res->cpu_ptr, res->desc.Width};
        }
        if (!call(GAMEOS_QUERY_READABLE_RANGES, ranges, count * sizeof(*ranges), epochs, count * sizeof(*epochs)))
        {
            for (i = 0; i < count; ++i)
            {
                struct xs_uav_full_scan_job *job = &batch->jobs[i];
                UINT32 e;

                job->faulted = 0;
                job->extent_count = 0;
                if (!xs_read_epoch_current(&epochs[i])) continue;
                if (ranges[i].size == ranges[i].readable)
                {
                    job->extents[0] = (struct xs_uav_full_scan_extent){.offset = 0, .size = ranges[i].size};
                    job->extent_count = 1;
                }
                else if (!xs_uav_find_scan_extents(job))
                    continue;
                job->comparable = true;
                ++ready;
                for (e = 0; e < job->extent_count; ++e)
                    total_tasks += (UINT32)((job->extents[e].size + XS_FULL_SCAN_TASK_CHUNK - 1u)
                            / XS_FULL_SCAN_TASK_CHUNK);
            }
        }
    }

    if (ready && total_tasks >= 2u)
    {
        if (!dev->full_scan_ctx)
            dev->full_scan_ctx = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*dev->full_scan_ctx));
        ctx = dev->full_scan_ctx;
        if (ctx && !dev->full_scan_work)
            dev->full_scan_work = CreateThreadpoolWork(xs_uav_compare_full_scan_tasks, ctx, NULL);
        if (ctx && dev->full_scan_work)
        {
            if (total_tasks > ctx->task_cap)
            {
                UINT32 ncap = max(total_tasks, ctx->task_cap ? ctx->task_cap * 2u : 256u);
                struct xs_uav_full_scan_task *nt = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)ncap * sizeof(*nt));
                if (nt)
                {
                    HeapFree(GetProcessHeap(), 0, ctx->tasks);
                    ctx->tasks = nt;
                    ctx->task_cap = ncap;
                }
            }
            if (total_tasks <= ctx->task_cap)
            {
                UINT32 ti = 0;
                for (i = 0; i < count; ++i)
                {
                    struct xs_uav_full_scan_job *job = &batch->jobs[i];
                    UINT32 e;

                    if (!job->comparable) continue;
                    for (e = 0; e < job->extent_count; ++e)
                    {
                        struct xs_uav_full_scan_extent *ext = &job->extents[e];
                        UINT64 off;

                        ext->first_task = ti;
                        for (off = 0; off < ext->size; off += XS_FULL_SCAN_TASK_CHUNK)
                        {
                            UINT32 tsz = (UINT32)min((UINT64)XS_FULL_SCAN_TASK_CHUNK, ext->size - off);
                            UINT8 subs = (UINT8)((tsz + XS_UAV_FULL_SCAN_CHUNK - 1u) / XS_UAV_FULL_SCAN_CHUNK);

                            ctx->tasks[ti++] = (struct xs_uav_full_scan_task){
                                .job_idx = (UINT16)i, .dirty_mask = 0, .sub_count = subs,
                                .offset = ext->offset + off, .size = tsz
                            };
                        }
                        ext->task_count = ti - ext->first_task;
                    }
                }
                ctx->batch = batch;
                ctx->task_count = ti;
                ctx->next_task = 0;
                if (ti >= 16u)
                {
                    workers = min(XS_FULL_SCAN_MAX_WORKERS, max(2u, ti / 8u));
                    for (w = 1; w < workers; ++w)
                        SubmitThreadpoolWork(dev->full_scan_work);
                    xs_uav_compare_full_scan_tasks(NULL, ctx, NULL);
                    WaitForThreadpoolWorkCallbacks(dev->full_scan_work, FALSE);
                }
                else
                {
                    xs_uav_compare_full_scan_tasks(NULL, ctx, NULL);
                }
            }
            else ready = 0;
        }
        else ready = 0;
    }
    else ready = 0;

    for (i = 0; i < count; ++i)
    {
        const struct xs_uav_full_scan_job *job = &batch->jobs[i];
        struct xs_resource *res = job->res;
        UINT32 e;

        if (!ready || !job->comparable || job->faulted || !xs_read_epoch_current(&epochs[i]))
        {
            xs_uav_full_scan_buf(dev, upload, res, job->dirty, gpu_work);
            continue;
        }

        ctx = dev->full_scan_ctx;
        for (e = 0; e < job->extent_count; ++e)
        {
            const struct xs_uav_full_scan_extent *ext = &job->extents[e];
            UINT64 clean = ext->size;
            UINT64 dirty_start = ~0ull, dirty_end = 0;
            UINT32 t;

            for (t = 0; t < ext->task_count; ++t)
            {
                const struct xs_uav_full_scan_task *task = &ctx->tasks[ext->first_task + t];
                UINT8 mask = task->dirty_mask;
                UINT32 sub;

                if (!mask)
                {
                    if (dirty_start != ~0ull)
                    {
                        xs_uav_diff_and_upload_slice(dev, upload, res, dirty_start, dirty_end,
                                job->dirty, gpu_work, batch->compare);
                        clean -= dirty_end - dirty_start;
                        dirty_start = ~0ull;
                    }
                    continue;
                }
                for (sub = 0; sub < task->sub_count; ++sub)
                {
                    UINT64 s0 = task->offset + (UINT64)sub * XS_UAV_FULL_SCAN_CHUNK;
                    UINT64 s1 = min(s0 + XS_UAV_FULL_SCAN_CHUNK, task->offset + task->size);
                    if (mask & (1u << sub))
                    {
                        if (dirty_start == ~0ull) dirty_start = s0;
                        dirty_end = s1;
                    }
                    else if (dirty_start != ~0ull)
                    {
                        xs_uav_diff_and_upload_slice(dev, upload, res, dirty_start, dirty_end,
                                job->dirty, gpu_work, batch->compare);
                        clean -= dirty_end - dirty_start;
                        dirty_start = ~0ull;
                    }
                }
            }
            if (dirty_start != ~0ull)
            {
                xs_uav_diff_and_upload_slice(dev, upload, res, dirty_start, dirty_end,
                        job->dirty, gpu_work, batch->compare);
                clean -= dirty_end - dirty_start;
            }
            if (xs_watch_count_traffic) res->dbg_watch_compared += clean;
        }
    }

    batch->count = 0;
    batch->bytes = 0;
}

/* A newly armed watch only covers future writes. Compare the current
 * contents just as for a new backing, before any overlapping watch can
 * reset its dirty bits. The batch joins before the ordinary page query. */
static void xs_uav_request_full_scan(struct xs_uav_full_scan_batch *batch, struct xs_device *dev,
        struct xs_upload_recording *upload, struct xs_resource *res, bool *dirty, bool *gpu_work, bool verify)
{
    if (!batch->compare || res->desc.Width < (256u << 10) || (verify && res->uav_watch_active))
    {
        xs_uav_full_scan_buf(dev, upload, res, dirty, gpu_work);
        return;
    }
    if (batch->count == ARRAY_SIZE(batch->jobs))
        xs_uav_flush_full_scan_batch(batch, dev, upload, gpu_work);
    batch->jobs[batch->count++] = (struct xs_uav_full_scan_job){.res = res, .dirty = dirty};
    batch->bytes += res->desc.Width;
}

#if defined(__x86_64__) && !defined(__arm64ec__)
static inline void xs_ww_append_run(struct xs_ww_diff_cursor *w, UINT32 run_first,
        UINT64 rstart, UINT64 rsize, UINT32 slice_snap)
{
    if (w->run_used > run_first
            && w->runs[w->run_used - 1].start + w->runs[w->run_used - 1].size == rstart
            && w->runs[w->run_used - 1].offset + w->runs[w->run_used - 1].size == slice_snap)
        w->runs[w->run_used - 1].size += rsize;
    else
        w->runs[w->run_used++] = (struct xs_uav_upload_run){rstart, rsize, slice_snap};
}

static bool xs_ww_diff_edge_bytes(struct xs_ww_diff_cursor *w, UINT32 snap_base, UINT32 run_first,
        UINT32 *slice_snap_io, const BYTE *cpu, const BYTE *shd, UINT64 pos, UINT64 end)
{
    UINT32 slice_snap = *slice_snap_io;
    UINT64 aligned_end = pos + ((end - pos) & ~3ull);

    while (pos < aligned_end)
    {
        UINT32 cv = *(const UINT32 *)(cpu + pos);
        UINT32 sv = *(const UINT32 *)(shd + pos);
        if (cv != sv)
        {
            if (snap_base + slice_snap + 4u > XS_WW_WORKER_SNAP_BYTES || w->run_used + 1u > XS_WW_WORKER_MAX_RUNS)
                return false;
            memcpy(w->snap + snap_base + slice_snap, &cv, 4);
            xs_ww_append_run(w, run_first, pos, 4u, slice_snap);
            slice_snap += 4u;
        }
        pos += 4u;
    }
    if (pos < end)
    {
        SIZE_T rem = (SIZE_T)(end - pos);
        BYTE tmp[4];
        memcpy(tmp, cpu + pos, rem);
        if (memcmp(tmp, shd + pos, rem))
        {
            if (snap_base + slice_snap + rem > XS_WW_WORKER_SNAP_BYTES || w->run_used + 1u > XS_WW_WORKER_MAX_RUNS)
                return false;
            memcpy(w->snap + snap_base + slice_snap, tmp, rem);
            xs_ww_append_run(w, run_first, pos, rem, slice_snap);
            slice_snap += (UINT32)rem;
        }
    }
    *slice_snap_io = slice_snap;
    return true;
}

static bool __attribute__((target("avx2"))) xs_ww_diff_slice_avx2(struct xs_ww_diff_cursor *w,
        UINT32 snap_base, UINT32 run_first, UINT32 *slice_snap_io,
        const BYTE *cpu, const BYTE *shd, UINT64 slice_start, UINT64 slice_end, bool dword_mode)
{
    UINT32 slice_snap = *slice_snap_io;
    UINT64 cur = slice_start;
    UINT64 avx_start = (cur + 63ull) & ~63ull;
    UINT64 avx_end = slice_end & ~63ull;

    if (avx_start > avx_end)
    {
        if (!xs_ww_diff_edge_bytes(w, snap_base, run_first, &slice_snap, cpu, shd, slice_start, slice_end))
            return false;
    }
    else
    {
        if (cur < avx_start
                && !xs_ww_diff_edge_bytes(w, snap_base, run_first, &slice_snap, cpu, shd, cur, avx_start))
            return false;

        if (!dword_mode)
        {
            /* Reserve each run at its first dirty line, but keep its end in
             * a register until the next gap. A leading partial line can
             * already have opened a run in this slice. Snapshot bytes are
             * packed without gaps, so only the resource offset can break it. */
            struct xs_uav_upload_run *run = w->run_used > run_first ? &w->runs[w->run_used - 1] : NULL;
            UINT64 run_end = run ? run->start + run->size : ~0ull;

            for (cur = avx_start; cur < avx_end; cur += 64)
            {
                __m256i a0 = _mm256_loadu_si256((const __m256i *)(cpu + cur));
                __m256i b0 = _mm256_loadu_si256((const __m256i *)(shd + cur));
                __m256i a1 = _mm256_loadu_si256((const __m256i *)(cpu + cur + 32));
                __m256i b1 = _mm256_loadu_si256((const __m256i *)(shd + cur + 32));
                __m256i diff = _mm256_or_si256(_mm256_xor_si256(a0, b0), _mm256_xor_si256(a1, b1));

                if (_mm256_testz_si256(diff, diff)) continue;
                if (snap_base + slice_snap + 64u > XS_WW_WORKER_SNAP_BYTES
                        || w->run_used + 8u > XS_WW_WORKER_MAX_RUNS)
                    return false;
                _mm256_storeu_si256((__m256i *)(w->snap + snap_base + slice_snap), a0);
                _mm256_storeu_si256((__m256i *)(w->snap + snap_base + slice_snap + 32), a1);
                if (cur != run_end)
                {
                    if (run) run->size = run_end - run->start;
                    run = &w->runs[w->run_used++];
                    run->start = cur;
                    run->offset = slice_snap;
                }
                run_end = cur + 64u;
                slice_snap += 64u;
            }
            if (run) run->size = run_end - run->start;
        }
        else
        for (cur = avx_start; cur < avx_end; cur += 64)
        {
            __m256i a0 = _mm256_loadu_si256((const __m256i *)(cpu + cur));
            __m256i b0 = _mm256_loadu_si256((const __m256i *)(shd + cur));
            __m256i a1 = _mm256_loadu_si256((const __m256i *)(cpu + cur + 32));
            __m256i b1 = _mm256_loadu_si256((const __m256i *)(shd + cur + 32));
            UINT32 eq0 = (UINT32)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(a0, b0)));
            UINT32 eq1 = (UINT32)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(a1, b1)));
            UINT32 dmask = (~(eq0 | (eq1 << 8))) & 0xffffu;

            if (!dmask) continue;
            if (snap_base + slice_snap + 64u > XS_WW_WORKER_SNAP_BYTES
                    || w->run_used + 8u > XS_WW_WORKER_MAX_RUNS)
                return false;
            if (dmask == 0xffffu)
            {
                _mm256_storeu_si256((__m256i *)(w->snap + snap_base + slice_snap), a0);
                _mm256_storeu_si256((__m256i *)(w->snap + snap_base + slice_snap + 32), a1);
                xs_ww_append_run(w, run_first, cur, 64u, slice_snap);
                slice_snap += 64u;
            }
            else
            {
                BYTE line[64];
                _mm256_storeu_si256((__m256i *)line, a0);
                _mm256_storeu_si256((__m256i *)(line + 32), a1);
                while (dmask)
                {
                    UINT32 first = (UINT32)__builtin_ctz(dmask);
                    UINT32 clean = (~dmask) & (~0u << first);
                    UINT32 end = clean ? (UINT32)__builtin_ctz(clean) : 16u;
                    UINT64 rstart, rsize;

                    if (end > 16u) end = 16u;
                    rstart = cur + (UINT64)first * 4u;
                    rsize = (UINT64)(end - first) * 4u;
                    memcpy(w->snap + snap_base + slice_snap, line + first * 4u, (SIZE_T)rsize);
                    xs_ww_append_run(w, run_first, rstart, rsize, slice_snap);
                    slice_snap += (UINT32)rsize;
                    dmask = (end < 16u) ? (dmask & (~0u << end)) : 0u;
                }
            }
        }

        if (avx_end < slice_end
                && !xs_ww_diff_edge_bytes(w, snap_base, run_first, &slice_snap, cpu, shd, avx_end, slice_end))
            return false;
    }
    *slice_snap_io = slice_snap;
    return true;
}

/* A read from a new anonymous page can install a shared zero page,
 * making the first write pay for a second fault and a TLB shootdown.
 * Compare against shared zeros until the first shadow write. This says
 * nothing about the GPU contents. Preserve the exact dirty runs. */
static bool xs_ww_diff_full_slice(struct xs_ww_diff_cursor *cursor, UINT32 snap_base, UINT32 run_first,
        UINT32 *slice_snap, const struct xs_resource *res, UINT64 start, UINT64 end)
{
    static BYTE zeros[XS_FULL_SCAN_TASK_CHUNK];
    const BYTE *cpu = res->cpu_ptr, *shadow = res->uav_buf_shadow;
    UINT64 base = 0;
    UINT32 i;

    /* Only rebase whole lines, keeping the diff's alignment unchanged. */
    if (res->uav_shadow_pristine && !(start & 63) && end - start <= sizeof(zeros))
    {
        base = start;
        cpu += base;
        shadow = zeros;
        end -= base;
        start = 0;
    }
    start += xs_uav_clean_prefix_avx2(cpu + start, shadow + start, end - start);
    if (!xs_ww_diff_slice_avx2(cursor, snap_base, run_first, slice_snap, cpu, shadow, start, end, false))
        return false;
    if (base)
        for (i = run_first; i < cursor->run_used; ++i)
            cursor->runs[i].start += base;
    return true;
}

static void xs_ww_commit_shadow(const struct xs_ww_diff_worker *worker, const struct xs_ww_diff_slice *slice)
{
    BYTE *shadow = slice->res->uav_buf_shadow;
    UINT32 i;

    for (i = 0; i < slice->run_count; ++i)
    {
        const struct xs_uav_upload_run *run = &worker->runs[slice->run_first + i];
        memcpy(shadow + run->start, worker->snap + slice->snap_base + run->offset, (SIZE_T)run->size);
    }
}

static void CALLBACK xs_ww_diff_worker_proc(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    struct xs_ww_diff_ctx *ctx = context;
    UINT32 wid = (UINT32)(InterlockedIncrement(&ctx->next_wid) - 1);
    struct xs_ww_diff_worker *w;
    struct xs_ww_diff_cursor cursor;
    UINT32 snap_used = 0;
    bool dword_mode = ctx->dword_mode;
    UINT32 s;

    (void)instance;
    (void)work;
    if (wid >= XS_WW_DIFF_MAX_WORKERS) return;
    w = &ctx->workers[wid];
    if (!w->snap)
        w->snap = VirtualAlloc(NULL, XS_WW_WORKER_SNAP_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!w->runs)
        w->runs = HeapAlloc(GetProcessHeap(), 0, XS_WW_WORKER_MAX_RUNS * sizeof(*w->runs));

    cursor.snap = w->snap;
    cursor.runs = w->runs;
    cursor.run_used = 0;
    /* Callbacks can start well after the submit thread has begun scanning.
     * Leave the next full-scan slice for another callback if this snapshot
     * cannot fit a worst-case slice. Otherwise one busy worker can overflow
     * every remaining resource and force serial retries. The last callback
     * must always drain the queue, including the normal overflow path. */
    while ((!ctx->full_scans || wid + 1 == ctx->worker_count
            || snap_used <= XS_WW_WORKER_SNAP_BYTES - XS_FULL_SCAN_TASK_CHUNK)
            && (s = (UINT32)(InterlockedIncrement(&ctx->next_slice) - 1)) < ctx->slice_count)
    {
        struct xs_ww_diff_slice *sl = &ctx->slices[s];
        struct xs_resource *res = sl->res;
        UINT64 slice_start = sl->start, slice_end = min(sl->end, res->desc.Width);
        UINT32 snap_base, run_first, slice_snap = 0;
        bool overflow = false;

        sl->wid = (UINT8)wid;
        sl->faulted = false;
        sl->overflow = false;
        sl->run_first = 0;
        sl->run_count = 0;
        sl->snap_bytes = 0;
        if (slice_start >= slice_end) continue;
        if (!w->snap || !w->runs)
        {
            sl->overflow = true;
            continue;
        }
        snap_base = snap_used;
        run_first = cursor.run_used;
        sl->snap_base = snap_base;
        sl->run_first = run_first;

        __TRY
        {
            if (ctx->full_scans)
                overflow = !xs_ww_diff_full_slice(&cursor, snap_base, run_first, &slice_snap,
                        res, slice_start, slice_end);
            else
                overflow = !xs_ww_diff_slice_avx2(&cursor, snap_base, run_first, &slice_snap,
                        (const BYTE *)res->cpu_ptr, res->uav_buf_shadow, slice_start, slice_end, dword_mode);
        }
        __EXCEPT_CTX(xs_guest_read_fault, res)
        {
            sl->faulted = true;
            cursor.run_used = run_first;
            slice_snap = 0;
        }
        __ENDTRY

        if (overflow)
        {
            sl->overflow = true;
            cursor.run_used = run_first;
        }
        else if (!sl->faulted)
        {
            sl->run_count = cursor.run_used - run_first;
            sl->snap_bytes = slice_snap;
            snap_used = snap_base + slice_snap;
        }
    }
}

static struct xs_ww_diff_ctx *xs_ww_begin_diff(struct xs_device *dev)
{
    struct xs_ww_diff_ctx *ctx = dev->ww_diff_ctx;

    if (!ctx)
    {
        if (!(ctx = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*ctx)))) return NULL;
        dev->ww_diff_ctx = ctx;
    }
    if (!dev->ww_diff_work && !(dev->ww_diff_work = CreateThreadpoolWork(xs_ww_diff_worker_proc, ctx, NULL)))
        return NULL;
    ctx->slice_count = 0;
    return ctx;
}

static void __attribute__((target("avx2"))) xs_memcpy_wc_avx2(BYTE *dst, const BYTE *src, UINT32 bytes)
{
    UINT32 pos = 0;

    if (bytes < 128u)
    {
        memcpy(dst, src, bytes);
        return;
    }
    /* Align dst to 32 bytes for non-temporal WC streaming stores */
    {
        UINT32 mis = (UINT32)((UINT_PTR)dst & 31u);
        if (mis)
        {
            UINT32 head = 32u - mis;
            memcpy(dst, src, head);
            pos = head;
        }
    }
    while (pos + 128u <= bytes)
    {
        __m256i v0 = _mm256_loadu_si256((const __m256i *)(src + pos));
        __m256i v1 = _mm256_loadu_si256((const __m256i *)(src + pos + 32u));
        __m256i v2 = _mm256_loadu_si256((const __m256i *)(src + pos + 64u));
        __m256i v3 = _mm256_loadu_si256((const __m256i *)(src + pos + 96u));
        _mm256_stream_si256((__m256i *)(dst + pos), v0);
        _mm256_stream_si256((__m256i *)(dst + pos + 32u), v1);
        _mm256_stream_si256((__m256i *)(dst + pos + 64u), v2);
        _mm256_stream_si256((__m256i *)(dst + pos + 96u), v3);
        pos += 128u;
    }
    while (pos + 32u <= bytes)
    {
        __m256i v0 = _mm256_loadu_si256((const __m256i *)(src + pos));
        _mm256_stream_si256((__m256i *)(dst + pos), v0);
        pos += 32u;
    }
    if (pos < bytes)
        memcpy(dst + pos, src + pos, bytes - pos);
    _mm_sfence();
}

static void xs_ww_copy_snapshot(const struct xs_ww_diff_ctx *ctx, const struct xs_ww_copy_job *job)
{
    const struct xs_ww_diff_slice *slice = job->slice;
    const struct xs_ww_diff_worker *worker = &ctx->workers[slice->wid];

    /* Only a reserved upload can advance the shadow. Leave the last
     * accepted bytes intact if the list or reservation failed. The owner
     * holds upload_lock until all copies and shadow updates have joined. */
    xs_memcpy_wc_avx2(job->dst, worker->snap + slice->snap_base, slice->snap_bytes);
    xs_ww_commit_shadow(worker, slice);
}

static void CALLBACK xs_ww_copy_worker_proc(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    struct xs_ww_diff_ctx *ctx = context;
    UINT32 j;

    (void)instance;
    (void)work;
    while ((j = (UINT32)(InterlockedIncrement(&ctx->next_copy_job) - 1)) < ctx->copy_job_count)
    {
        const struct xs_ww_copy_job *job = &ctx->copy_jobs[j];
        xs_ww_copy_snapshot(ctx, job);
    }
}

static bool xs_ww_append_copy_job(struct xs_ww_diff_ctx *wctx, const struct xs_ww_copy_job *job)
{
    if (wctx->copy_job_count >= wctx->copy_job_cap)
    {
        UINT32 ncap = wctx->copy_job_cap ? wctx->copy_job_cap * 2u : 512u;
        struct xs_ww_copy_job *nj = wctx->copy_jobs
                ? HeapReAlloc(GetProcessHeap(), 0, wctx->copy_jobs, ncap * sizeof(*nj))
                : HeapAlloc(GetProcessHeap(), 0, ncap * sizeof(*nj));
        if (!nj) return false;
        wctx->copy_jobs = nj;
        wctx->copy_job_cap = ncap;
    }
    wctx->copy_jobs[wctx->copy_job_count++] = *job;
    return true;
}

static void xs_ww_finish_copy_jobs(struct xs_device *dev, struct xs_ww_diff_ctx *ctx)
{
    xs_ww_copy_worker_proc(NULL, ctx, NULL);
    WaitForThreadpoolWorkCallbacks(dev->ww_copy_work, FALSE);
    ctx->copy_job_count = 0;
}

/* Return true if the caller must join the upload writes before reusing
 * the diff context or submitting the command list. */
static bool xs_ww_run_and_flush_par_slices(struct xs_device *dev, struct xs_upload_recording *upload,
        struct xs_ww_diff_ctx *wctx, UINT64 total_slice_bytes, bool *dirty_flags, bool *gpu_work, bool defer_copies)
{
    UINT32 s;

    if (!wctx || !wctx->slice_count) return false;
    if (wctx->full_scans || (total_slice_bytes >= (64u << 10) && wctx->slice_count >= 2u))
    {
        UINT32 workers = min(XS_WW_DIFF_MAX_WORKERS,
                min(wctx->slice_count, max(2u, (UINT32)(total_slice_bytes / (64u << 10)))));
        UINT32 wi_idx;
        UINT64 total_copy_bytes = 0;
        ID3D12GraphicsCommandList *host_cl = NULL;

        wctx->dword_mode = xs_uav_dword_uploads();
        wctx->worker_count = workers;
        wctx->next_wid = 0;
        wctx->next_slice = 0;
        wctx->copy_job_count = 0;
        for (wi_idx = 1; wi_idx < workers; ++wi_idx)
            SubmitThreadpoolWork(dev->ww_diff_work);
        xs_ww_diff_worker_proc(NULL, wctx, NULL);
        WaitForThreadpoolWorkCallbacks(dev->ww_diff_work, FALSE);

        s = 0;
        while (s < wctx->slice_count)
        {
            const struct xs_ww_diff_slice *sl = &wctx->slices[s];
            struct xs_resource *res = sl->res;
            bool *dirty = wctx->full_scans ? wctx->full_scans[sl->buf_idx].dirty : &dirty_flags[sl->buf_idx];

            if (wctx->full_scans && (!s || wctx->slices[s - 1].buf_idx != sl->buf_idx))
            {
                struct xs_uav_full_scan_job *job = &wctx->full_scans[sl->buf_idx];
                bool retry = !job->epoch_count;
                UINT32 e, end = s;

                while (end < wctx->slice_count && wctx->slices[end].buf_idx == sl->buf_idx)
                {
                    const struct xs_ww_diff_slice *part = &wctx->slices[end++];
                    if (part->faulted || part->overflow) retry = true;
                }
                for (e = 0; !retry && e < job->epoch_count; ++e)
                    retry = !xs_read_epoch_current(&job->epoch[e]);
                for (e = 0; !retry && e < job->tile_count; ++e)
                {
                    const struct xs_uav_tile *tile = res->uav_tiles + e;
                    if (tile->confirmed && !xs_read_epoch_current(&tile->epoch)) retry = true;
                }
                if (retry)
                {
                    job->tile_count = 0;
                    xs_uav_full_scan_buf(dev, upload, res, dirty, gpu_work);
                    s = end;
                    continue;
                }
            }

            if (sl->faulted)
            {
                res->uav_watch_initial = true;
                xs_invalidate_watch_items(dev);
                ++s;
                continue;
            }
            if (sl->overflow)
            {
                xs_uav_diff_and_upload_slice(dev, upload, res, sl->start, sl->end, dirty, gpu_work, NULL);
                ++s;
                continue;
            }
            if (xs_watch_count_traffic && sl->end > sl->start)
                res->dbg_watch_compared += min(sl->end, res->desc.Width) - sl->start;
            if (!sl->run_count)
            {
                ++s;
                continue;
            }
            /* Coalesce consecutive prepacked slices of the same resource into ONE
             * contiguous Write-Combining upload reservation, then bulk-copy in parallel. */
            {
                UINT32 grp_end = s + 1u;
                UINT64 grp_bytes = sl->snap_bytes;
                struct xs_upload_chunk *chunk;
                UINT64 aligned, dst_off = 0;
                UINT32 k;

                while (grp_end < wctx->slice_count)
                {
                    const struct xs_ww_diff_slice *nsl = &wctx->slices[grp_end];
                    if (nsl->res != res || nsl->faulted || nsl->overflow || !nsl->run_count) break;
                    if (grp_bytes + nsl->snap_bytes > XS_UAV_UPLOAD_RUN_MAX) break;
                    if (xs_watch_count_traffic && nsl->end > nsl->start)
                        res->dbg_watch_compared += min(nsl->end, res->desc.Width) - nsl->start;
                    grp_bytes += nsl->snap_bytes;
                    ++grp_end;
                }
                if (!host_cl) host_cl = upload->list ? upload->list : xs_get_upload_list(upload);
                if (!host_cl || !(chunk = xs_reserve_upload(dev, grp_bytes, 16, &aligned)))
                {
                    if (wctx->full_scans) wctx->full_scans[sl->buf_idx].tile_count = 0;
                    res->uav_watch_initial = true;
                    xs_invalidate_watch_items(dev);
                    s = grp_end;
                    continue;
                }
                /* All diff workers have joined. Revoke the zero proof before
                 * publishing any copy jobs, including deferred WW writes. */
                res->uav_shadow_pristine = false;
                for (k = s; k < grp_end; ++k)
                {
                    const struct xs_ww_diff_slice *ksl = &wctx->slices[k];
                    const struct xs_ww_diff_worker *wk = &wctx->workers[ksl->wid];
                    struct xs_ww_copy_job copy = {chunk->ptr + aligned + dst_off, ksl};
                    UINT32 r;

                    if (xs_ww_append_copy_job(wctx, &copy))
                        total_copy_bytes += ksl->snap_bytes;
                    else
                        xs_ww_copy_snapshot(wctx, &copy);
                    for (r = 0; r < ksl->run_count; ++r)
                    {
                        const struct xs_uav_upload_run *rn = &wk->runs[ksl->run_first + r];
                        xs_record_watch_copy(host_cl, res->host_res, rn->start, chunk->buf,
                                aligned + dst_off + rn->offset, rn->size);
                        if (xs_watch_count_traffic)
                        {
                            res->dbg_watch_uploaded += rn->size;
                            ++res->dbg_watch_copies;
                        }
                    }
                    dst_off += ksl->snap_bytes;
                }
                *dirty = true;
                *gpu_work = true;
                s = grp_end;
            }
        }
        if (wctx->copy_job_count)
        {
            if (total_copy_bytes >= (256u << 10) && wctx->copy_job_count >= 2u)
            {
                if (!dev->ww_copy_work)
                    dev->ww_copy_work = CreateThreadpoolWork(xs_ww_copy_worker_proc, wctx, NULL);
            }
            if (total_copy_bytes >= (256u << 10) && wctx->copy_job_count >= 2u && dev->ww_copy_work)
            {
                UINT32 cworkers = min(8u, min(wctx->copy_job_count, max(2u, (UINT32)(total_copy_bytes / (256u << 10)))));
                wctx->next_copy_job = 0;
                for (wi_idx = defer_copies ? 0 : 1; wi_idx < cworkers; ++wi_idx)
                    SubmitThreadpoolWork(dev->ww_copy_work);
                if (defer_copies)
                {
                    wctx->slice_count = 0;
                    return true;
                }
                xs_ww_finish_copy_jobs(dev, wctx);
            }
            else
            {
                UINT32 j;
                for (j = 0; j < wctx->copy_job_count; ++j)
                    xs_ww_copy_snapshot(wctx, &wctx->copy_jobs[j]);
                wctx->copy_job_count = 0;
            }
        }
    }
    else
    {
        for (s = 0; s < wctx->slice_count; ++s)
        {
            const struct xs_ww_diff_slice *sl = &wctx->slices[s];
            xs_uav_diff_and_upload_slice(dev, upload, sl->res, sl->start, sl->end,
                    &dirty_flags[sl->buf_idx], gpu_work, NULL);
        }
    }
    wctx->slice_count = 0;
    return false;
}

/* A storage notification is not a bound on the writes. Reuse an equal
 * portion of the shadow only while every physical alias stays protected.
 * Peek before the comparison, never consuming the ordinary write watch
 * or arming new protections on buffers the guest may be filling. */
static void xs_uav_peek_tiles(struct xs_uav_full_scan_job *job, xs_direct_graphics_call call)
{
    struct gameos_watch_range ranges[128];
    struct gameos_read_epoch epochs[ARRAY_SIZE(ranges)];
    UINT32 i = 0, j, count, indices[ARRAY_SIZE(ranges)];
    struct xs_resource *res = job->res;
    UINT64 width = res->desc.Width;
    UINT32 tiles = (width + 65535) >> 16;

    if (!res->uav_watch_active || width < 65536 || (width & 63)) return;
    if (!res->uav_tiles && !(res->uav_tiles = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
            tiles * sizeof(*res->uav_tiles)))) return;
    job->tile_count = tiles;
    while (i < tiles)
    {
        count = 0;
        for (; i < tiles && count < ARRAY_SIZE(ranges); ++i)
        {
            struct xs_uav_tile *tile = &res->uav_tiles[i];
            UINT64 offset = (UINT64)i << 16;

            if (tile->confirmed && xs_read_epoch_current(&tile->epoch)) continue;
            tile->confirmed = false;
            tile->epoch.sequence = 0;
            ranges[count] = (struct gameos_watch_range){(UINT_PTR)res->cpu_ptr + offset,
                    min(65536ull, width - offset)};
            indices[count++] = i;
        }
        if (!count || call(GAMEOS_PEEK_PHYSICAL_MIRRORS, ranges, count * sizeof(*ranges),
                epochs, count * sizeof(*epochs))) continue;
        for (j = 0; j < count; ++j)
            res->uav_tiles[indices[j]].epoch = epochs[j];
    }
}

/* Split large resources before asking for read epochs. A 2 MiB piece
 * touches at most two adjacent NTDLL layout regions even when unaligned.
 * The query covers the whole piece, including any inaccessible holes. */
static bool xs_ww_snapshot_full_scans(struct xs_device *dev, struct xs_upload_recording *upload,
        struct xs_uav_full_scan_batch *batch, xs_direct_graphics_call call, bool *gpu_work)
{
    enum { piece_size = 2u << 20 };
    struct gameos_watch_sliced_range ranges[2 * XS_UAV_FULL_SCAN_BATCH];
    struct gameos_read_epoch *epochs;
    struct gameos_watch_slice *slices;
    struct xs_ww_diff_ctx *ctx;
    UINT32 i, n = 0, q = 0, count = 0;
    UINT64 bytes = 0;

    if (!call || batch->bytes < (2u << 20) || xs_uav_dword_uploads()
            || batch->bytes > (UINT64)XS_WW_DIFF_MAX_WORKERS * XS_WW_WORKER_SNAP_BYTES) return false;
    for (i = 0; i < batch->count; ++i)
    {
        const struct xs_resource *res = batch->jobs[i].res;
        UINT64 pos, size;

        for (pos = 0; pos < res->desc.Width; pos += size)
        {
            if (count == ARRAY_SIZE(ranges)) return false;
            size = min((UINT64)piece_size, res->desc.Width - pos);
            ranges[count++] = (struct gameos_watch_sliced_range){(UINT_PTR)res->cpu_ptr + pos, size};
        }
    }
    if (!(ctx = xs_ww_begin_diff(dev)) || !xs_ww_reserve_slices(ctx, XS_UAV_SCAN_SLICES)) return false;
    epochs = (void *)ctx->scan_layout;
    slices = (void *)(epochs + count);
    if (call(GAMEOS_QUERY_SCAN_SLICES, ranges, count * sizeof(*ranges), epochs,
            count * sizeof(*epochs) + XS_UAV_SCAN_SLICES * sizeof(*slices)))
        return false;

    for (i = 0; i < batch->count; ++i)
    {
        struct xs_uav_full_scan_job *job = &batch->jobs[i];
        const struct xs_resource *res = job->res;
        UINT64 offset = 0, accepted = 0;
        UINT32 first = n, begin = q;
        bool valid = true;

        xs_uav_peek_tiles(job, call);
        while (offset < res->desc.Width)
        {
            struct gameos_watch_sliced_range *range = &ranges[q];
            UINT64 end = offset + range->size;

            if (!xs_read_epoch_current(&epochs[q++])) valid = false;
            while (valid && offset < end)
            {
                const struct gameos_watch_slice *slice = range->count ? &slices[range->first] : NULL;
                UINT64 base = (UINT_PTR)res->cpu_ptr, next;

                /* NTDLL returns whole pages. Clip both edges to this piece. */
                if (!slice || base + offset < slice->start)
                {
                    next = slice ? min(end, slice->start - base) : end;
                    /* A tile intersecting a hole has not been compared in full. */
                    if (job->tile_count) xs_uav_invalidate_tiles(job->res, offset, next - offset);
                    offset = next;
                    continue;
                }
                next = min(end, slice->end - base);
                ++range->first;
                --range->count;
                /* Preserve full-scan cache-line granularity. The WW edge
                 * path compares individual dwords on partial lines. */
                if (next <= offset || ((offset | next) & 63)) { valid = false; break; }
                while (offset < next)
                {
                    UINT64 stop = offset + min(next - offset, (UINT64)XS_FULL_SCAN_TASK_CHUNK);
                    if (job->tile_count)
                    {
                        UINT64 p = (offset | 65535ull) + 1;
                        UINT64 tile_end = min(p, res->desc.Width);

                        if (!(offset & 65535) && tile_end <= next && res->uav_tiles[offset >> 16].confirmed)
                        {
                            offset = tile_end;
                            continue;
                        }
                        for (; p < stop; p += 65536)
                            if (res->uav_tiles[p >> 16].confirmed) { stop = p; break; }
                    }
                    if (n == XS_UAV_SCAN_SLICES) return false;
                    ctx->slices[n++] = (struct xs_ww_diff_slice){.res = job->res, .buf_idx = i,
                            .start = offset, .end = stop};
                    accepted += stop - offset;
                    offset = stop;
                }
            }
            offset = end;
        }
        job->epoch = &epochs[begin];
        job->epoch_count = valid ? q - begin : 0;
        if (!valid) n = first;
        else bytes += accepted;
        /* Keep a place for a serial retry, even for an empty resource. */
        if (first == n)
        {
            if (n == XS_UAV_SCAN_SLICES) return false;
            ctx->slices[n++] = (struct xs_ww_diff_slice){.res = job->res, .buf_idx = i};
        }
    }

    /* Only the upload owner uses this context. Join shadow and WC writes
     * before the ordinary write-watch pass can reuse the same storage. */
    ctx->slice_count = n;
    ctx->full_scans = batch->jobs;
    xs_ww_run_and_flush_par_slices(dev, upload, ctx, bytes, NULL, gpu_work, false);
    ctx->full_scans = NULL;

    /* All snapshots and shadow copies have joined. A retry or failed
     * reservation cancels certification for the entire resource. */
    for (i = 0; i < batch->count; ++i)
    {
        const struct xs_uav_full_scan_job *job = &batch->jobs[i];
        UINT32 t;

        for (t = 0; t < job->tile_count; ++t)
        {
            struct xs_uav_tile *tile = job->res->uav_tiles + t;
            tile->confirmed = xs_read_epoch_current(&tile->epoch);
        }
    }
    return true;
}
#endif

struct xs_watched_item
{
    UINT64 pstart;
    UINT64 pend;
    UINT64 alloc_base;
    UINT32 item_idx;
    bool   is_heap;
};

struct xs_watch_run
{
    UINT32 item_end, heap_end;
};

#define XS_WATCH_BUFFER_BLOCK 32u

struct xs_watch_union
{
    UINT32 capacity, count, extra_count, interval_count;
    struct xs_watched_item *extra;
    struct gameos_watch_interval *intervals;
    UINT64 *block_ends;
    struct xs_watch_run *runs;
    UINT32 *heap_items;
    struct xs_watched_item items[];
};

struct xs_ww_page_set
{
    UINT64 *pages;
    UINT32 capacity;
};

struct xs_ww_storage
{
    struct xs_ww_page_set *sets;
    UINT32 capacity;
};

static void xs_ww_free_storage(struct xs_ww_storage *storage)
{
    UINT32 i;

    for (i = 0; i < storage->capacity; ++i)
        if (storage->sets[i].pages) HeapFree(GetProcessHeap(), 0, storage->sets[i].pages);
    if (storage->sets) HeapFree(GetProcessHeap(), 0, storage->sets);
}

/* The watch plan describes readable page runs. Dirty pages are collected
 * independently every submit. upload_lock protects the saved plan. */
struct xs_watch_plan
{
    UINT32 count, capacity;
    UINT64 buffer_generation;
    struct gameos_indexed_watch_plan *index;
    struct gameos_watch_plan *query;
    struct gameos_watch_span *spans;
    struct gameos_watch_slice *slices;
    struct xs_resource **resources;
    struct xs_watched_item *items;
    UINT32 *pending;
    struct xs_watch_union *combined;
    struct xs_ww_storage storage;
    struct xs_watched_item *order;
    UINT32 order_count;
    UINT32 item_count, pending_count;
    UINT32 replaced[128], replaced_count;
    bool retained, prepared, grouped;
};

static void xs_free_watch_plan(struct xs_watch_plan *plan)
{
    if (!plan) return;
    xs_ww_free_storage(&plan->storage);
    if (plan->combined) HeapFree(GetProcessHeap(), 0, plan->combined);
    if (plan->order) HeapFree(GetProcessHeap(), 0, plan->order);
    HeapFree(GetProcessHeap(), 0, plan);
}

static void xs_invalidate_watch_items(struct xs_device *dev)
{
    if (dev->watch_plan) dev->watch_plan->prepared = false;
}

static int __cdecl xs_compare_watch_span(const void *a, const void *b)
{
    const struct gameos_watch_span *left = a, *right = b;

    return (left->start > right->start) - (left->start < right->start);
}

static void xs_index_watch_plan(struct xs_watch_plan *plan)
{
    const UINT64 mask = 4095;
    struct gameos_watch_span *spans = plan->spans;
    UINT32 i, count = 0, merged = 0;

    for (i = 0; i < plan->count; ++i)
    {
        const struct gameos_watch_sliced_range *range = &plan->query->ranges[i];

        if (!range->size || range->address > ~(UINT_PTR)0 - mask
                || range->size > ~(UINT_PTR)0 - range->address - mask) continue;
        spans[count++] = (struct gameos_watch_span){range->address & ~mask,
                (range->address + range->size + mask) & ~mask};
    }
    qsort(spans, count, sizeof(*spans), xs_compare_watch_span);
    for (i = 0; i < count; ++i)
    {
        if (merged && spans[i].start <= spans[merged - 1].end)
            spans[merged - 1].end = max(spans[merged - 1].end, spans[i].end);
        else spans[merged++] = spans[i];
    }
    plan->index->range_count = plan->count;
    plan->index->span_count = merged;
}

static void xs_refresh_prepared_watch_groups(struct xs_watch_plan *plan,
        struct xs_resource *const *bufs, const struct gameos_watch_group *groups);

static inline struct gameos_watch_group *xs_watch_groups(struct xs_watch_plan *plan)
{
    return (struct gameos_watch_group *)(plan->slices + (SIZE_T)3 * plan->count);
}

/* A pending buffer can join the prepared set on the next submit. Keep
 * the current items intact until the last dirty query has consumed them. */
static void xs_recheck_watch_group(struct xs_watch_plan *plan, UINT32 index)
{
    if (plan->grouped) xs_watch_groups(plan)[index / GAMEOS_WATCH_GROUP_SIZE].changed = 1;
    else plan->prepared = false;
}

static struct xs_watch_plan *xs_query_watch_plan(struct xs_device *dev, xs_direct_graphics_call call,
        struct xs_resource **bufs, UINT32 count, UINT64 buffer_generation, bool notified,
        UINT64 changed_groups)
{
    static LONG unsupported, indexed_unsupported, grouped_unsupported;
    struct xs_watch_plan *plan = dev->watch_plan;
    const SIZE_T group_count = ((SIZE_T)count + GAMEOS_WATCH_GROUP_SIZE - 1) / GAMEOS_WATCH_GROUP_SIZE;
    const SIZE_T groups_size = (SIZE_T)group_count * sizeof(struct gameos_watch_group);
    struct gameos_watch_group *groups;
    UINT64 classified;
    bool changed, grouped, incremental;
    UINT32 i;
    LONG status;

    if (!call || !count || ReadAcquire(&unsupported)) return NULL;
    if (!plan || plan->capacity < count)
    {
        SIZE_T capacity = max(count, 128u), query_size, span_size, slice_size, group_size;
        SIZE_T item_size, resource_size, pending_size;

        if (count > UINT_MAX / (6 * sizeof(*plan->slices))) return NULL;
        if (plan) capacity = max(capacity, (SIZE_T)plan->capacity * 2);
        query_size = offsetof(struct gameos_watch_plan, ranges) + capacity * sizeof(plan->query->ranges[0]);
        span_size = capacity * sizeof(*plan->spans);
        slice_size = 3 * capacity * sizeof(*plan->slices);
        group_size = ((capacity + GAMEOS_WATCH_GROUP_SIZE - 1) / GAMEOS_WATCH_GROUP_SIZE) * sizeof(*groups);
        item_size = 3 * capacity * sizeof(*plan->items);
        resource_size = capacity * sizeof(*plan->resources);
        pending_size = capacity * sizeof(*plan->pending);
        if (slice_size + group_size > UINT_MAX) return NULL;
        if (!(plan = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                sizeof(*plan) + sizeof(*plan->index) + query_size + span_size
                + slice_size + group_size + item_size + resource_size + pending_size)))
            return NULL;
        plan->capacity = capacity;
        plan->index = (struct gameos_indexed_watch_plan *)(plan + 1);
        plan->index->span_offset = sizeof(*plan->index) + query_size;
        plan->query = (struct gameos_watch_plan *)(plan->index + 1);
        plan->spans = (struct gameos_watch_span *)((BYTE *)plan->index + plan->index->span_offset);
        plan->slices = (struct gameos_watch_slice *)((BYTE *)plan->spans + span_size);
        plan->items = (struct xs_watched_item *)((BYTE *)plan->slices + slice_size + group_size);
        plan->resources = (struct xs_resource **)((BYTE *)plan->items + item_size);
        plan->pending = (UINT32 *)((BYTE *)plan->resources + resource_size);
        xs_free_watch_plan(dev->watch_plan);
        dev->watch_plan = plan;
    }

    /* Group state follows the active slices. A count change moves that
     * boundary, but complete groups still have the same slice offsets. */
    groups = (struct gameos_watch_group *)(plan->slices + (SIZE_T)3 * count);
    grouped = count >= XS_PLACED_WATCH_SORT_MIN && !ReadAcquire(&grouped_unsupported);
    incremental = grouped && plan->grouped;
    changed = plan->count != count || plan->grouped != grouped;
    if (grouped && changed)
    {
        SIZE_T complete = plan->grouped ? min(count, plan->count) / GAMEOS_WATCH_GROUP_SIZE : 0;

        if (complete) memmove(groups, xs_watch_groups(plan), complete * sizeof(*groups));
        memset(groups + complete, 0, groups_size - complete * sizeof(*groups));
    }
    /* The generation catches resources replaced at the same address. The
     * snapshot can also skip an object whose last reference is being released. */
    plan->replaced_count = 0;
    if (changed || notified || plan->buffer_generation != buffer_generation
            || memcmp(plan->resources, bufs, count * sizeof(*bufs)))
    {
        UINT32 pending = 0;

        /* Only the borrowed slot order can certify stable inputs. The
         * grouped VM query below still checks every group's layout. */
        if (!incremental || !plan->prepared) changed_groups = ~0ull;
        for (i = 0; i < count; ++i)
        {
            struct gameos_watch_sliced_range *range = &plan->query->ranges[i];
            const struct xs_resource *res;
            UINT64 addr, size;

            if (!(i % GAMEOS_WATCH_GROUP_SIZE) && !(changed_groups & xs_watch_slot_group(i)))
            {
                UINT32 next = i + min(count - i, GAMEOS_WATCH_GROUP_SIZE);

                while (pending < plan->pending_count && plan->pending[pending] < next) ++pending;
                i = next - 1;
                continue;
            }
            res = bufs[i];
            addr = (UINT_PTR)res->cpu_ptr;
            size = res->desc.Width;

            if (range->address != addr || range->size != size)
            {
                range->address = addr;
                range->size = size;
                if (grouped) groups[i / GAMEOS_WATCH_GROUP_SIZE].validated_generation = 0;
                changed = true;
            }
            if (!plan->prepared || (changed && !incremental)) continue;
            if (pending < plan->pending_count && plan->pending[pending] == i)
            {
                ++pending;
                continue;
            }
            /* The grouped query below reports the return of a hidden range.
             * Until then there are no bytes to compare, even on notification. */
            if (incremental && !range->count) continue;
            /* The cached items name ranges and positions in bufs. A new
             * backing or a storage write through an alias can require a
             * full comparison even if the watched ranges are unchanged. */
            if (!res->uav_watch_active || (res->uav_watch_initial
                    && plan->replaced_count == ARRAY_SIZE(plan->replaced)))
            {
                if (incremental) groups[i / GAMEOS_WATCH_GROUP_SIZE].changed = 1;
                else plan->prepared = false;
            }
            else if (res->uav_watch_initial)
                plan->replaced[plan->replaced_count++] = i;
        }
        memcpy(plan->resources, bufs, count * sizeof(*bufs));
        plan->buffer_generation = buffer_generation;
    }
    if (changed)
    {
        plan->query->validated_generation = 0;
        plan->index->span_count = 0;
    }
    classified = plan->query->classified_generation;
    plan->count = count;
    plan->grouped = grouped;
    status = STATUS_NOT_SUPPORTED;
    if (grouped)
    {
        status = call(GAMEOS_QUERY_GROUPED_WATCH_PLAN, plan->query,
                offsetof(struct gameos_watch_plan, ranges) + count * sizeof(plan->query->ranges[0]),
                plan->slices, (SIZE_T)3 * count * sizeof(*plan->slices) + groups_size);
        if (status)
        {
            if (status == STATUS_NOT_SUPPORTED || status == STATUS_NOT_IMPLEMENTED)
                InterlockedExchange(&grouped_unsupported, 1);
            plan->query->validated_generation = 0;
            memset(groups, 0, groups_size);
            plan->grouped = plan->prepared = false;
            status = STATUS_NOT_SUPPORTED;
        }
    }
    else if (plan->query->validated_generation && !ReadAcquire(&indexed_unsupported))
    {
        /* Build the index only once a resource layout is actually reused. */
        if (!plan->index->span_count) xs_index_watch_plan(plan);
        if (plan->index->span_count)
        {
            status = call(GAMEOS_QUERY_INDEXED_WATCH_PLAN, plan->index,
                    plan->index->span_offset + plan->index->span_count * sizeof(*plan->spans),
                    plan->slices, 3 * plan->capacity * sizeof(*plan->slices));
            if (status == STATUS_NOT_SUPPORTED || status == STATUS_NOT_IMPLEMENTED)
                InterlockedExchange(&indexed_unsupported, 1);
        }
    }
    if (status == STATUS_NOT_SUPPORTED || status == STATUS_NOT_IMPLEMENTED)
        status = call(GAMEOS_QUERY_WATCH_PLAN, plan->query,
                offsetof(struct gameos_watch_plan, ranges) + count * sizeof(plan->query->ranges[0]),
                plan->slices, 3 * plan->capacity * sizeof(*plan->slices));
    if (!status)
    {
        plan->retained = !changed && classified == plan->query->classified_generation;
        if (plan->grouped)
        {
            /* The VM generation need not advance for a new buffer list,
             * a notification or a successful write-watch retry. A shrink
             * can also remove whole groups without changing any slice. */
            for (i = 0; i < group_count && !groups[i].changed; ++i) ;
            if (plan->prepared && incremental && (changed || i < group_count))
                xs_refresh_prepared_watch_groups(plan, bufs, groups);
            for (; i < group_count; ++i) groups[i].changed = 0;
        }
        if (!incremental && !plan->retained) plan->prepared = false;
        return plan;
    }

    if (status == STATUS_NOT_SUPPORTED || status == STATUS_NOT_IMPLEMENTED)
        InterlockedExchange(&unsupported, 1);
    plan->query->validated_generation = 0;
    plan->prepared = false;
    return NULL;
}

static inline int xs_cmp_watched_inline(const struct xs_watched_item *ia, const struct xs_watched_item *ib)
{
    if (ia->alloc_base != ib->alloc_base) return (ia->alloc_base < ib->alloc_base) ? -1 : 1;
    if (ia->pstart != ib->pstart) return (ia->pstart < ib->pstart) ? -1 : 1;
    if (ia->pend != ib->pend) return (ia->pend < ib->pend) ? -1 : 1;
    if (ia->is_heap != ib->is_heap) return ia->is_heap ? -1 : 1;
    return (ia->item_idx < ib->item_idx) ? -1 : (ia->item_idx > ib->item_idx ? 1 : 0);
}

static int __cdecl cmp_watched_item(const void *a, const void *b)
{
    return xs_cmp_watched_inline((const struct xs_watched_item *)a, (const struct xs_watched_item *)b);
}

/* Natural merge sort: O(n) on the typical 2-4 already-sorted runs (heaps + sorted placed buffers). */
static void xs_sort_watched_items(struct xs_watched_item *items, UINT32 n)
{
    struct xs_watched_item stack_tmp[256], *tmp = stack_tmp;
    struct xs_watched_item *src, *dst;
    UINT32 i;

    if (n <= 1) return;
    for (i = 1; i < n && xs_cmp_watched_inline(&items[i - 1], &items[i]) <= 0; ++i) ;
    if (i == n) return;
    if (n > ARRAY_SIZE(stack_tmp))
    {
        tmp = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)n * sizeof(*tmp));
        if (!tmp) { qsort(items, n, sizeof(*items), cmp_watched_item); return; }
    }
    src = items;
    dst = tmp;
    for (;;)
    {
        UINT32 pos = 0, merges = 0;
        while (pos < n)
        {
            UINT32 a = pos, b = a + 1, c;
            while (b < n && xs_cmp_watched_inline(&src[b - 1], &src[b]) <= 0) ++b;
            if (b == n)
            {
                if (merges) memcpy(dst + pos, src + a, (SIZE_T)(b - a) * sizeof(*src));
                break;
            }
            c = b + 1;
            while (c < n && xs_cmp_watched_inline(&src[c - 1], &src[c]) <= 0) ++c;
            {
                UINT32 p = a, q = b, out = a;
                while (p < b && q < c)
                    dst[out++] = (xs_cmp_watched_inline(&src[p], &src[q]) <= 0) ? src[p++] : src[q++];
                if (p < b) memcpy(dst + out, src + p, (SIZE_T)(b - p) * sizeof(*src));
                else if (q < c) memcpy(dst + out, src + q, (SIZE_T)(c - q) * sizeof(*src));
            }
            ++merges;
            pos = c;
        }
        if (!merges) break;
        {
            struct xs_watched_item *sw = src;
            src = dst;
            dst = sw;
        }
    }
    if (src != items) memcpy(items, src, (SIZE_T)n * sizeof(*items));
    if (tmp != stack_tmp) HeapFree(GetProcessHeap(), 0, tmp);
}

/* A membership change usually appends buffers or swaps a few indices with
 * the tail. Keep one sorted slice per placed buffer as a hint, private to
 * this device's upload_lock. Match the complete key against this submit.
 * Heaps, extra slices and changed ranges go through the ordinary sort. */
static void xs_order_watch_items(struct xs_watch_plan *plan, struct xs_watched_item *items, UINT32 count)
{
    struct xs_watched_item *order;
    UINT32 *rank, i, kept = 0, pending = 0, out = count;
    BYTE *matched;

    for (i = 1; i < count && xs_cmp_watched_inline(&items[i - 1], &items[i]) <= 0; ++i) ;
    if (i >= count) return;
    if (!plan || plan->count < XS_PLACED_WATCH_SORT_MIN || count < XS_PLACED_WATCH_SORT_MIN)
    {
        xs_sort_watched_items(items, count);
        return;
    }

    if (!plan->order && !(plan->order = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
            (SIZE_T)plan->capacity * (sizeof(*order) + sizeof(*rank) + sizeof(*matched)))))
    {
        xs_sort_watched_items(items, count);
        return;
    }
    order = plan->order;
    rank = (UINT32 *)(order + plan->capacity);
    matched = (BYTE *)(rank + plan->capacity);
    memset(matched, 0, plan->order_count);
    for (i = 0; i < count; ++i)
    {
        const struct xs_watched_item *item = &items[i];
        UINT32 pos;

        if (!item->is_heap && item->item_idx < plan->count
                && (pos = rank[item->item_idx]) < plan->order_count
                && !matched[pos] && !xs_cmp_watched_inline(item, &order[pos]))
            matched[pos] = 1;
        else
            items[pending++] = *item;
    }
    for (i = 0; i < plan->order_count; ++i)
        if (matched[i]) order[kept++] = order[i];

    xs_sort_watched_items(items, pending);
    while (kept)
    {
        if (pending && xs_cmp_watched_inline(&items[pending - 1], &order[kept - 1]) > 0)
            items[--out] = items[--pending];
        else
            items[--out] = order[--kept];
    }

    plan->order_count = 0;
    for (i = 0; i < count; ++i)
    {
        UINT32 idx = items[i].item_idx;

        if (items[i].is_heap || idx >= plan->count) continue;
        if (rank[idx] < plan->order_count && order[rank[idx]].item_idx == idx) continue;
        rank[idx] = plan->order_count;
        order[plan->order_count++] = items[i];
    }
}

/* An allocation can lose only part of its backing while the rest remains
 * watched. A page returning through another mapping need not carry a dirty
 * bit. Remember incomplete coverage by resource, independent of watch slot
 * order. A fully visible buffer needs no allocation. */
static void xs_uav_track_coverage(struct xs_resource *res, const struct xs_watched_item *items, UINT32 count)
{
    UINT64 base = (UINT_PTR)res->cpu_ptr;
    UINT32 i, old = res->uav_coverage_count;
    struct gameos_watch_slice *runs = res->uav_coverage;

    if (count == 1 && items->pstart <= base && items->pend >= base + res->desc.Width)
        count = 0;
    if (old == count)
    {
        for (i = 0; i < count; ++i)
            if (runs[i].start != items[i].pstart || runs[i].end != items[i].pend
                    || runs[i].allocation_base != items[i].alloc_base)
                break;
        if (i == count) return;
    }

    if (old)
    {
        res->uav_watch_initial = true;
        xs_uav_invalidate_tiles(res, 0, res->desc.Width);
    }
    if (old != count)
    {
        if (runs) HeapFree(GetProcessHeap(), 0, runs);
        res->uav_coverage = runs = count ? HeapAlloc(GetProcessHeap(), 0, (SIZE_T)count * sizeof(*runs)) : NULL;
        if (count && !runs)
        {
            res->uav_coverage_count = ~0u;
            res->uav_watch_initial = true;
            return;
        }
        res->uav_coverage_count = count;
    }
    for (i = 0; i < count; ++i)
        runs[i] = (struct gameos_watch_slice){items[i].pstart, items[i].pend, items[i].alloc_base};
}

static UINT32 xs_collect_prepared_watch_items(struct xs_watch_plan *plan, struct xs_resource *const *bufs,
        UINT32 first, UINT32 end, struct xs_watched_item *items, UINT32 *pending, UINT32 *pending_count)
{
    UINT32 i, item_count = 0;

    *pending_count = 0;
    for (i = first; i < end; ++i)
    {
        const struct gameos_watch_sliced_range *range = &plan->query->ranges[i];
        struct xs_resource *res = bufs[i];
        UINT32 j;

        if (plan->grouped && !range->count)
        {
            /* Removed from the per-submit walk until the VM reports a
             * layout change. Keep the GPU copy alive across the hole. */
            if (!res->uav_watch_initial) xs_uav_invalidate_tiles(res, 0, res->desc.Width);
            res->uav_watch_initial = true;
            continue;
        }
        if (!res->uav_watch_active || res->uav_watch_initial || !range->count || range->count == ~0u)
        {
            pending[(*pending_count)++] = i;
            continue;
        }
        for (j = 0; j < range->count; ++j)
        {
            const struct gameos_watch_slice *slice = &plan->slices[range->first + j];

            /* NTDLL has already rounded these slices to pages and joined
             * adjacent readable slices within the same allocation. */
            items[item_count++] = (struct xs_watched_item){slice->start, slice->end,
                    slice->allocation_base, i, false};
        }
        xs_uav_track_coverage(res, items + item_count - j, j);
        if (res->uav_watch_initial)
        {
            item_count -= j;
            pending[(*pending_count)++] = i;
        }
    }
    return item_count;
}

static void xs_prepare_watch_items(struct xs_watch_plan *plan, struct xs_resource **bufs)
{
    if (plan->combined) plan->combined->count = 0;
    plan->item_count = xs_collect_prepared_watch_items(plan, bufs, 0, plan->count,
            plan->items, plan->pending, &plan->pending_count);
    xs_order_watch_items(plan, plan->items, plan->item_count);
    plan->prepared = true;
}

/* Reclassify only the slots in changed groups. The address, index, size
 * and NTDLL layout of every surviving slot still describe this submit.
 * Do not consult a resource whose slot disappeared with a shrinking tail. */
static void xs_refresh_prepared_watch_groups(struct xs_watch_plan *plan,
        struct xs_resource *const *bufs, const struct gameos_watch_group *groups)
{
    UINT32 i, first, n, keep = 0, pending_start = 0;
    UINT32 pending[GAMEOS_WATCH_GROUP_SIZE];

    for (i = 0; i < plan->item_count; ++i)
    {
        const struct xs_watched_item *item = &plan->items[i];

        if (item->item_idx >= plan->count || groups[item->item_idx / GAMEOS_WATCH_GROUP_SIZE].changed)
            continue;
        if (keep != i) plan->items[keep] = *item;
        ++keep;
    }

    /* New or rewritten resources in rebuilt groups will be visited in
     * the pending walk. Leave the other storage notifications intact. */
    for (i = 0, n = 0; i < plan->replaced_count; ++i)
        if (!groups[plan->replaced[i] / GAMEOS_WATCH_GROUP_SIZE].changed)
            plan->replaced[n++] = plan->replaced[i];
    plan->replaced_count = n;
    while (plan->pending_count && plan->pending[plan->pending_count - 1] >= plan->count)
        --plan->pending_count;

    for (first = 0; first < plan->count; first += GAMEOS_WATCH_GROUP_SIZE)
    {
        UINT32 end = min(first + GAMEOS_WATCH_GROUP_SIZE, plan->count), pending_end;

        if (!groups[first / GAMEOS_WATCH_GROUP_SIZE].changed) continue;
        keep += xs_collect_prepared_watch_items(plan, bufs, first, end, plan->items + keep, pending, &n);

        while (pending_start < plan->pending_count && plan->pending[pending_start] < first) ++pending_start;
        pending_end = pending_start;
        while (pending_end < plan->pending_count && plan->pending[pending_end] < end) ++pending_end;
        if (pending_start + n != pending_end)
            memmove(plan->pending + pending_start + n, plan->pending + pending_end,
                    (plan->pending_count - pending_end) * sizeof(*pending));
        memcpy(plan->pending + pending_start, pending, n * sizeof(*pending));
        plan->pending_count = plan->pending_count - (pending_end - pending_start) + n;
        pending_start += n;
    }
    plan->item_count = keep;
    xs_order_watch_items(plan, plan->items, keep);
    if (plan->combined) plan->combined->count = 0;
}

/* The front of watched is reserved for the prepared items. Sort only the
 * per-submit entries, then merge into the space ahead of the unread suffix. */
static void xs_merge_watch_items(struct xs_watched_item *merged, struct xs_watched_item *watched,
        UINT32 count, const struct xs_watch_plan *plan)
{
    UINT32 ready = 0, pending = plan->item_count, out = 0;

    if (count - pending > 1) xs_sort_watched_items(watched + pending, count - pending);
    while (ready < plan->item_count && pending < count)
    {
        if (cmp_watched_item(&plan->items[ready], &watched[pending]) <= 0)
            merged[out++] = plan->items[ready++];
        else merged[out++] = watched[pending++];
    }
    if (ready < plan->item_count)
        memcpy(merged + out, plan->items + ready, (SIZE_T)(plan->item_count - ready) * sizeof(*watched));
    else if (merged != watched && pending < count)
        memcpy(merged + out, watched + pending, (SIZE_T)(count - pending) * sizeof(*watched));
}

static UINT32 xs_watch_interval_end(const struct xs_watched_item *items, UINT32 count,
        UINT32 first, UINT64 *end)
{
    UINT32 i = first + 1;
    *end = items[first].pend;
    while (i < count && items[i].alloc_base == items[first].alloc_base && items[i].pstart <= *end)
    {
        *end = max(*end, items[i].pend);
        ++i;
    }
    return i;
}

/* Heap and pending-buffer slices still come from this submit. A match with
 * the previous suffix lets the collector reuse the merged consumers and
 * the interval boundaries, with fresh dirty-page results for each query. */
static struct xs_watch_union *xs_get_watch_union(struct xs_watch_plan *plan,
        struct xs_watched_item *watched, UINT32 count)
{
    struct xs_watch_union *combined = plan->combined;
    const struct xs_watched_item *extra = watched + plan->item_count;
    UINT32 extra_count = count - plan->item_count, i, wi, heaps = 0;

    if (combined && combined->count == count && combined->extra_count == extra_count)
    {
        for (i = 0; i < extra_count; ++i)
            if (cmp_watched_item(&combined->extra[i], &extra[i])) break;
        if (i == extra_count) return combined;
    }
    if (!combined || count > combined->capacity)
    {
        SIZE_T capacity = max(count, 128u), blocks;
        SIZE_T stride = 2 * sizeof(*watched) + sizeof(*combined->intervals)
                + sizeof(*combined->runs) + sizeof(*combined->heap_items);
        struct xs_watch_union *grown;

        if (combined) capacity = max(capacity, (SIZE_T)combined->capacity * 2);
        if (capacity > UINT_MAX / (stride + sizeof(*combined->block_ends))) return NULL;
        blocks = (capacity + XS_WATCH_BUFFER_BLOCK - 1) / XS_WATCH_BUFFER_BLOCK;
        if (!(grown = HeapAlloc(GetProcessHeap(), 0, sizeof(*grown) + capacity * stride
                + blocks * sizeof(*combined->block_ends)))) return NULL;
        if (combined) HeapFree(GetProcessHeap(), 0, combined);
        plan->combined = combined = grown;
        combined->capacity = capacity;
        combined->extra = combined->items + capacity;
        combined->intervals = (struct gameos_watch_interval *)(combined->extra + capacity);
        combined->block_ends = (UINT64 *)(combined->intervals + capacity);
        combined->runs = (struct xs_watch_run *)(combined->block_ends + blocks);
        combined->heap_items = (UINT32 *)(combined->runs + capacity);
    }
    memcpy(combined->extra, extra, (SIZE_T)extra_count * sizeof(*extra));
    xs_merge_watch_items(combined->items, watched, count, plan);
    memset(combined->block_ends, 0, ((SIZE_T)count + XS_WATCH_BUFFER_BLOCK - 1) / XS_WATCH_BUFFER_BLOCK
            * sizeof(*combined->block_ends));
    for (wi = 0, i = 0; wi < count; ++i)
    {
        UINT32 j = wi;

        combined->intervals[i].start = combined->items[wi].pstart;
        wi = xs_watch_interval_end(combined->items, count, wi, &combined->intervals[i].end);
        for (; j < wi; ++j)
        {
            const struct xs_watched_item *item = &combined->items[j];
            UINT64 *end = &combined->block_ends[j / XS_WATCH_BUFFER_BLOCK];

            if (item->is_heap) combined->heap_items[heaps++] = j;
            else *end = max(*end, item->pend);
        }
        combined->runs[i] = (struct xs_watch_run){wi, heaps};
    }
    combined->interval_count = i;
    combined->extra_count = extra_count;
    combined->count = count;
    return combined;
}

/* Write-watch results for every interval of one pass. Each PAGEMAP_SCAN costs
 * microseconds even for a clean range, and a pass covers thousands of separate
 * allocations, so threads collect disjoint chunks of intervals at once. */
struct xs_ww_collect
{
    xs_direct_graphics_call call;
    struct gameos_watch_interval *iv; /* start/end in; first/count out, count ~0u on failure */
    UINT32 n, chunk_size;
    LONG next;
    struct xs_ww_storage temporary, *storage;
    bool journal_only, owns_intervals;
};

#define XS_WW_CHUNK 32u
#define XS_WW_LARGE_CHUNK 64u

static bool xs_ww_reserve(struct xs_ww_page_set *set, UINT32 need)
{
    UINT64 *grown;
    SIZE_T size;
    UINT32 n;

    if (need <= set->capacity) return true;
    n = max(need, max(set->capacity * 2u, 256u));
    size = (SIZE_T)n * sizeof(*grown);
    if (size / sizeof(*grown) != n) return false;
    grown = set->pages ? HeapReAlloc(GetProcessHeap(), 0, set->pages, size)
            : HeapAlloc(GetProcessHeap(), 0, size);
    if (!grown) return false;
    set->pages = grown;
    set->capacity = n;
    return true;
}

/* A chunk has a single writer until the callback join. Store page offsets
 * relative to that chunk, including when a scan resumes mid-interval. Both
 * consumers finish under upload_lock before the next collection starts. */
static void **xs_ww_interval_pages(const struct xs_ww_collect *c, const struct gameos_watch_interval *iv)
{
    const struct xs_ww_page_set *set = &c->storage->sets[(iv - c->iv) / c->chunk_size];

    return (void **)(set->pages + iv->first);
}

static void CALLBACK xs_ww_collect_proc(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    static LONG physical_probe_disabled;
    static LONG journal_probe_disabled;
    struct xs_ww_collect *c = context;
    struct gameos_watch_batch batch;
    bool probe = c->journal_only && !ReadAcquire(&physical_probe_disabled);
    bool journal_probe = c->journal_only && !ReadAcquire(&journal_probe_disabled);

    for (;;)
    {
        UINT32 chunk = (UINT32)InterlockedIncrement(&c->next) - 1u;
        UINT32 lo, hi, i, r, nlocal = 0;
        struct xs_ww_page_set *set;
        UINT64 cur;

        if ((UINT64)chunk * c->chunk_size >= c->n) break;
        lo = chunk * c->chunk_size;
        set = c->journal_only ? NULL : &c->storage->sets[chunk];
        hi = lo + min(c->n - lo, c->chunk_size);
        for (i = lo; i < hi; ++i) c->iv[i].first = c->iv[i].count = 0;
        i = lo;
        cur = c->iv[lo].start;
        while (i < hi)
        {
            bool resumed = false;
            LONG status;
            batch.requested = 0;
            for (r = i; r < hi; ++r, ++batch.requested)
            {
                batch.intervals[batch.requested].start = r == i ? cur : c->iv[r].start;
                batch.intervals[batch.requested].end = c->iv[r].end;
            }
            status = STATUS_NOT_SUPPORTED;
            if (journal_probe)
            {
                status = c->call(GAMEOS_COLLECT_PHYSICAL_WRITE_PROBES, &batch, sizeof(batch), NULL, 0);
                if (status == STATUS_NOT_SUPPORTED)
                {
                    InterlockedExchange(&journal_probe_disabled, 1);
                    journal_probe = false;
                }
            }
            if (status == STATUS_NOT_SUPPORTED && probe)
            {
                status = c->call(GAMEOS_COLLECT_PHYSICAL_WRITE_WATCH, &batch, sizeof(batch), NULL, 0);
                if (status == STATUS_NOT_SUPPORTED)
                {
                    InterlockedExchange(&physical_probe_disabled, 1);
                    probe = false;
                }
            }
            if (status == STATUS_NOT_SUPPORTED) status = c->call(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0);
            if (status || !batch.completed)
            {
                for (; i < hi; ++i) c->iv[i].count = ~0u;
                break;
            }
            for (r = 0; r < batch.completed; ++r)
            {
                const struct gameos_watch_interval *out = &batch.intervals[r];
                struct gameos_watch_interval *dst = &c->iv[i + r];
                if (dst->count == ~0u) continue;
                if (out->count == ~0u)
                {
                    dst->count = ~0u;
                    continue;
                }
                if (!c->journal_only && out->count)
                {
                    if (out->count > UINT_MAX - nlocal || !xs_ww_reserve(set, nlocal + out->count))
                    {
                        dst->count = ~0u;
                        continue;
                    }
                    if (!dst->count) dst->first = nlocal;
                    memcpy(set->pages + nlocal, &batch.pages[out->first], (SIZE_T)out->count * sizeof(*set->pages));
                    nlocal += out->count;
                    dst->count += out->count;
                }
                if (out->count && out->first + out->count == ARRAY_SIZE(batch.pages))
                {
                    /* The page buffer filled up: resume this interval after its last page. */
                    cur = batch.pages[out->first + out->count - 1] + 4096u;
                    i += r;
                    if (cur >= c->iv[i].end && ++i < hi) cur = c->iv[i].start;
                    resumed = true;
                    break;
                }
            }
            if (!resumed && (i += batch.completed) < hi) cur = c->iv[i].start;
        }
    }
}

bool xs_watch_parallel_enabled(void)
{
    static int enabled = -1;

    if (enabled == -1)
    {
        const char *option = XS_GETENV("XS_WATCH_PARALLEL");
        enabled = !option || strcmp(option, "0");
    }
    return enabled;
}

static bool xs_ww_dispatch(struct xs_ww_collect *c, bool parallel)
{
    struct xs_ww_storage *storage = c->storage;
    UINT32 chunks, i;
    PTP_WORK work = NULL;

    /* Amortize the GameOS call and VM lock on fragmented scans. Ordinary
     * scans keep smaller chunks until all workers can claim a full batch. */
    c->chunk_size = c->n >= (c->journal_only ? 256u : 512u) ? XS_WW_LARGE_CHUNK : XS_WW_CHUNK;
    chunks = c->n / c->chunk_size + !!(c->n % c->chunk_size);
    /* Reserve the index before resetting any write watches. Physical
     * probes only publish to the journal and need no page storage. */
    if (storage && chunks > storage->capacity)
    {
        SIZE_T size = (SIZE_T)chunks * sizeof(*storage->sets);
        struct xs_ww_page_set *sets;

        sets = storage->sets ? HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, storage->sets, size)
                : HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size);
        if (!sets) return false;
        storage->sets = sets;
        storage->capacity = chunks;
    }
    if (parallel && chunks > 1 && (work = CreateThreadpoolWork(xs_ww_collect_proc, c, NULL)))
        for (i = 1; i < min(chunks, 16u); ++i) SubmitThreadpoolWork(work);
    xs_ww_collect_proc(NULL, c, NULL);
    if (work)
    {
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        CloseThreadpoolWork(work);
    }
    return true;
}

bool xs_collect_physical_watches(struct gameos_watch_interval *intervals, UINT32 count)
{
    struct xs_ww_collect c = {.call = xs_watch_graphics_call(), .iv = intervals, .n = count, .journal_only = true};
    UINT32 i;

    if (!c.call) return false;
    if (!xs_ww_dispatch(&c, xs_watch_parallel_enabled())) return false;
    for (i = 0; i < count; ++i)
        if (intervals[i].count == ~0u) return false;
    return true;
}

/* False: collect the intervals serially. */
static bool xs_ww_collect_all(struct xs_ww_collect *c, xs_direct_graphics_call call,
        const struct xs_watched_item *watched, UINT32 nwatched, struct xs_watch_union *combined,
        struct xs_watch_plan *plan)
{
    UINT32 wi, n = 0, i;

    memset(c, 0, sizeof(*c));
    c->storage = plan ? &plan->storage : &c->temporary;
    c->call = call;
    if (combined)
    {
        c->iv = combined->intervals;
        c->n = combined->interval_count;
        return xs_ww_dispatch(c, true);
    }
    for (wi = 0; wi < nwatched; ++n)
    {
        UINT64 end;
        wi = xs_watch_interval_end(watched, nwatched, wi, &end);
    }
    if (!(c->iv = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)n * sizeof(*c->iv)))) return false;
    c->owns_intervals = true;
    for (wi = 0, i = 0; wi < nwatched; ++i)
    {
        c->iv[i].start = watched[wi].pstart;
        wi = xs_watch_interval_end(watched, nwatched, wi, &c->iv[i].end);
    }
    c->n = n;
    if (xs_ww_dispatch(c, true)) return true;
    HeapFree(GetProcessHeap(), 0, c->iv);
    return false;
}

static void xs_ww_collect_free(struct xs_ww_collect *c)
{
    const UINT32 budget = (512u << 10) / sizeof(UINT64);
    struct xs_ww_storage *storage = c->storage;
    UINT64 pages = 0;
    UINT32 i;

    if (c->owns_intervals) HeapFree(GetProcessHeap(), 0, c->iv);
    if (storage == &c->temporary)
    {
        xs_ww_free_storage(storage);
        return;
    }
    /* A large initial upload must not displace the small working sets of
     * later chunks indefinitely. Trim oversized sets only under pressure. */
    for (i = 0; i < storage->capacity; ++i) pages += storage->sets[i].capacity;
    if (pages <= budget) return;
    for (i = 0; i < storage->capacity; ++i)
    {
        struct xs_ww_page_set *set = &storage->sets[i];

        if (set->capacity > budget / storage->capacity)
        {
            HeapFree(GetProcessHeap(), 0, set->pages);
            *set = (struct xs_ww_page_set){0};
        }
    }
}

/* Sample CPU shadows before resetting write watch. Querying the PTE after the
 * comparison also catches writes during the comparison. Never reset it here. */
static void xs_audit_watched_pages(const struct xs_watched_item *items, UINT32 count,
        struct xs_resource **bufs, UINT32 nplaced)
{
    static LONG pass, total_missed, total_checked, total_changed, detail;
    static UINT64 detail_frame;
    UINT32 seq = InterlockedIncrement(&pass), seed = seq * 2654435761u;
    unsigned int i, checked = 0, changed = 0, missed = 0;
    for (i = 0; i < 128; ++i)
    {
        const struct xs_watched_item *item;
        const struct xs_resource *res;
        UINT64 page, base, lo, hi;
        ULONG_PTR found = 1;
        DWORD gran;
        void *dirty;
        volatile int differs = 0;

        seed = seed * 1664525u + 1013904223u;
        item = &items[((UINT64)seed * count) >> 32];
        if (item->is_heap || item->item_idx >= nplaced) continue;
        res = bufs[item->item_idx];
        seed = seed * 1664525u + 1013904223u;
        page = item->pstart + ((((UINT64)seed * ((item->pend - item->pstart) >> 12)) >> 32) << 12);
        base = (UINT_PTR)res->cpu_ptr;
        lo = max(page, base);
        hi = min(page + 4096, base + res->desc.Width);
        __TRY
        {
            differs = memcmp((const void *)(UINT_PTR)lo, res->uav_buf_shadow + (lo - base), hi - lo);
        }
        __EXCEPT_PAGE_FAULT
        {
            differs = 0;
        }
        __ENDTRY
        ++checked;
        if (!differs) continue;
        ++changed;
        if (GetWriteWatch(0, (void *)(UINT_PTR)page, 4096, &dirty, &found, &gran) || found) continue;
        if (res->dev && res->dev->dbg_present_count != detail_frame)
        {
            detail_frame = res->dev->dbg_present_count;
            detail = 0;
        }
        if (!missed++ && (seq < 128 || !(seq % 128) || InterlockedIncrement(&detail) <= 3))
        {
            /* where the bytes differ and how: a few label-sized words point at completion writes the shadow
             * took at record time, whole lines at writes the watch did not see */
            const BYTE *c = (const BYTE *)(UINT_PTR)lo, *s = res->uav_buf_shadow + (lo - base);
            UINT64 first = ~0ull, last = 0, cv = 0, sv = 0, k, ndiff = 0;
            const struct xs_resource *owner;
            __TRY
            {
                for (k = 0; k < hi - lo; ++k)
                {
                    if (c[k] == s[k]) continue;
                    if (first == ~0ull) first = k;
                    last = k;
                    ++ndiff;
                }
                if (first != ~0ull)
                {
                    memcpy(&cv, c + (first & ~7ull), min(8, hi - lo - (first & ~7ull)));
                    memcpy(&sv, s + (first & ~7ull), min(8, hi - lo - (first & ~7ull)));
                }
            }
            __EXCEPT_PAGE_FAULT
            {
            }
            __ENDTRY
            /* the newest registration at the page: another resource whose scan resets the shared watch */
            owner = res->dev ? xs_va_lookup(res->dev, res->xbox_va + (lo - base), NULL) : NULL;
            WARN("WATCH_MISS f=%I64u va=%#I64x offset=%#I64x width=%I64u flags=%#x diff=[%#I64x,%#I64x] n=%I64u "
                    "cpu=%#I64x shadow=%#I64x owner=%s:%#I64x+%I64u\n", res->dev ? res->dev->dbg_present_count : 0,
                    res->xbox_va, lo - base, res->desc.Width, res->desc.Flags, first, last, ndiff, cv, sv,
                    owner == res ? "self" : owner ? "other" : "none", owner ? owner->xbox_va : 0,
                    owner ? owner->desc.Width : 0);
        }
    }
    InterlockedExchangeAdd(&total_checked, checked);
    InterlockedExchangeAdd(&total_changed, changed);
    InterlockedExchangeAdd(&total_missed, missed);
    if (!(seq % 128))
        WARN("WATCH_AUDIT pass=%u total_checked=%ld total_changed=%ld total_missed=%ld\n",
                seq, total_checked, total_changed, total_missed);
}

static bool xs_reserve_watched_items(struct xs_watched_item **arr, UINT32 count, UINT32 *cap,
        struct xs_watched_item *stack_buf, UINT32 required)
{
    UINT32 nc;
    struct xs_watched_item *na;

    if (required <= *cap) return true;
    nc = max(required, *cap * 2u);
    if (*arr == stack_buf)
    {
        na = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)nc * sizeof(*na));
        if (na) memcpy(na, stack_buf, (SIZE_T)count * sizeof(*na));
    }
    else na = HeapReAlloc(GetProcessHeap(), 0, *arr, (SIZE_T)nc * sizeof(*na));
    if (!na) return false;
    *arr = na;
    *cap = nc;
    return true;
}

static bool append_watched_slice(struct xs_watched_item **arr, UINT32 *count, UINT32 *cap,
        struct xs_watched_item *stack_buf, UINT64 start, UINT64 end, UINT64 allocation_base,
        UINT32 item_idx, bool is_heap)
{
    UINT64 p0 = start & ~4095ull, p1 = (end + 4095ull) & ~4095ull;
    struct xs_watched_item *item;

    if (*count && (*arr)[*count - 1].is_heap == is_heap && (*arr)[*count - 1].item_idx == item_idx
            && (*arr)[*count - 1].alloc_base == allocation_base && (*arr)[*count - 1].pend >= p0)
    {
        item = &(*arr)[*count - 1];
        item->pend = max(item->pend, p1);
        return true;
    }
    if (!xs_reserve_watched_items(arr, *count, cap, stack_buf, *count + 1)) return false;
    item = &(*arr)[(*count)++];
    memset(item, 0, sizeof(*item)); /* padding too: passes compare these */
    item->pstart = p0;
    item->pend = p1;
    item->alloc_base = allocation_base;
    item->item_idx = item_idx;
    item->is_heap = is_heap;
    return true;
}

static bool append_watched_slices(struct xs_watched_item **arr, UINT32 *count, UINT32 *cap,
        struct xs_watched_item *stack_buf, const void *base_ptr, UINT64 byte_len,
        UINT32 item_idx, bool is_heap, UINT64 known_alloc)
{
    UINT64 cur = (UINT64)(ULONG_PTR)base_ptr;
    UINT64 end = cur + byte_len;
    MEMORY_BASIC_INFORMATION mbi;
    bool added = false;

    while (cur < end)
    {
        UINT64 reg_end, ab;
        if (known_alloc)
        {
            reg_end = end;
            ab = known_alloc;
        }
        else
        {
            if (VirtualQuery((const void *)(ULONG_PTR)cur, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
            reg_end = (UINT64)(ULONG_PTR)mbi.BaseAddress + mbi.RegionSize;
            if (reg_end <= cur) return false;
            if (reg_end > end) reg_end = end;
            ab = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
                    ? (UINT64)(ULONG_PTR)mbi.AllocationBase : 0;
        }
        if (ab)
        {
            if (!append_watched_slice(arr, count, cap, stack_buf, cur, reg_end, ab, item_idx, is_heap))
                return false;
            added = true;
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
void xs_enqueue_zero_buf(struct xs_device *dev, ID3D12Resource *host_res, UINT64 size)
{
    if (!dev || !host_res || !size) return;
    xs_dev_lock_enter(&dev->lock);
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
    dev->pending_zero[dev->pending_zero_count] = (struct vkd3d_buffer_zero_range){host_res, 0, size};
    ++dev->pending_zero_count;
    LeaveCriticalSection(&dev->lock);
}

bool xs_record_zero_buffer_ranges(struct xs_device *dev, ID3D12GraphicsCommandList *list,
        UINT32 count, const struct vkd3d_buffer_zero_range *ranges)
{
    static HRESULT (CDECL *zero_ranges)(ID3D12GraphicsCommandList *, unsigned int,
            const struct vkd3d_buffer_zero_range *, ID3D12Resource *, uint64_t);
    static INIT_ONCE init = INIT_ONCE_STATIC_INIT;
    ID3D12Resource *source = NULL;
    UINT64 offset = 0;
    BOOL pending;
    UINT32 i;

    if (!InitOnceBeginInitialize(&init, 0, &pending, NULL)) return false;
    if (pending)
    {
        zero_ranges = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_zero_buffer_ranges");
        InitOnceComplete(&init, 0, NULL);
    }
    if (!zero_ranges) return false;
    for (i = 0; i < count; ++i)
        if (ranges[i].size & 3)
        {
            struct xs_upload_chunk *chunk;

            if (!(chunk = xs_reserve_upload(dev, 4, 4, &offset))) return false;
            memset(chunk->ptr + offset, 0, 4);
            source = chunk->buf;
            break;
        }
    if (FAILED(zero_ranges(list, count, ranges, source, offset))) return false;
    TRACE("Zeroed %u GPU buffer ranges with %u staging bytes.\n", count, source ? 4 : 0);
    return true;
}

static UINT32 xs_record_indirect_zeros(struct xs_device *dev, ID3D12GraphicsCommandList *list,
        UINT32 count, const struct vkd3d_buffer_zero_range *ranges)
{
    static unsigned int (CDECL *arguments_size)(ID3D12GraphicsCommandList *, unsigned int);
    static HRESULT (CDECL *zero_indirect)(ID3D12GraphicsCommandList *, unsigned int,
            const struct vkd3d_buffer_zero_range *, ID3D12Resource *, uint64_t, unsigned int);
    static INIT_ONCE init = INIT_ONCE_STATIC_INIT;
    UINT32 recorded = 0;
    BOOL pending;

    if (count < 16 || !InitOnceBeginInitialize(&init, 0, &pending, NULL)) return 0;
    if (pending)
    {
        HMODULE backend = GetModuleHandleW(L"wined3d.dll");

        arguments_size = (void *)GetProcAddress(backend, "vkd3d_indirect_zero_buffer_arguments_size");
        zero_indirect = (void *)GetProcAddress(backend, "vkd3d_indirect_zero_buffer_ranges");
        InitOnceComplete(&init, 0, NULL);
    }
    if (!arguments_size || !zero_indirect) return 0;

    while (count - recorded >= 16)
    {
        UINT32 i, batch = min(count - recorded, VKD3D_INDIRECT_ZERO_MAX_RANGES);
        unsigned int bytes, zero_size = 0;
        struct xs_upload_chunk *chunk;
        UINT64 offset;

        if (!(bytes = arguments_size(list, batch))) break;
        for (i = 0; i < batch; ++i)
        {
            UINT64 size = ranges[recorded + i].size;

            if (!size || size > 65536 || (size & 3)) break;
            zero_size = max(zero_size, (unsigned int)size);
        }
        if (i != batch)
        {
            if (i < 16) break;
            batch = i;
            bytes = arguments_size(list, batch);
        }
        if (!(chunk = xs_reserve_upload(dev, bytes + zero_size, 8, &offset))
                || FAILED(zero_indirect(list, batch, ranges + recorded, chunk->buf, offset, zero_size)))
            break;
        recorded += batch;
    }
    return recorded;
}

static bool xs_drain_pending_zero_bufs(struct xs_device *dev, struct xs_upload_recording *upload)
{
    static const UINT64 ZERO_CHUNK = 16ull * 1024 * 1024;
    ID3D12GraphicsCommandList *host_cl;
    struct vkd3d_buffer_zero_range *list = NULL;
    UINT32 count = 0, first, i;
    bool recorded;

    xs_dev_lock_enter(&dev->lock);
    if (dev->pending_zero_count && !upload->list)
    {
        /* Only the upload-lock owner drains this array. Keep ranges queued
         * if the slot cannot be acquired, and never wait under dev->lock. */
        LeaveCriticalSection(&dev->lock);
        if (!xs_get_upload_list(upload)) return false;
        xs_dev_lock_enter(&dev->lock);
    }
    host_cl = upload->list;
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
    first = xs_record_indirect_zeros(dev, host_cl, count, list);
    if ((recorded = first == count
            || xs_record_zero_buffer_ranges(dev, host_cl, count - first, list + first))) goto done;
    recorded = first != 0;

    if (!dev->zero_gpu_buf)
    {
        D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1 };
        D3D12_RESOURCE_DESC zd;
        struct xs_upload_chunk *chunk;
        UINT64 aligned;
        memset(&zd, 0, sizeof(zd));
        zd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        zd.Width = ZERO_CHUNK;
        zd.Height = 1;
        zd.DepthOrArraySize = 1;
        zd.MipLevels = 1;
        zd.SampleDesc.Count = 1;
        zd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if ((chunk = xs_reserve_upload(dev, ZERO_CHUNK, 16, &aligned))
                && SUCCEEDED(xs_dbg_ccr(__LINE__, dev, &hp, D3D12_HEAP_FLAG_NONE,
                        &zd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&dev->zero_gpu_buf))
                && dev->zero_gpu_buf)
        {
            D3D12_RESOURCE_BARRIER zb;
            memset(chunk->ptr + aligned, 0, (SIZE_T)ZERO_CHUNK);
            ID3D12GraphicsCommandList_CopyBufferRegion(host_cl,
                    dev->zero_gpu_buf, 0, chunk->buf, aligned, ZERO_CHUNK);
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
        for (i = first; i < count; ++i)
        {
            UINT64 off;
            D3D12_RESOURCE_BARRIER b;
            for (off = 0; off < list[i].size; )
            {
                UINT64 chunk = list[i].size - off;
                if (chunk > ZERO_CHUNK) chunk = ZERO_CHUNK;
                ID3D12GraphicsCommandList_CopyBufferRegion(host_cl,
                        list[i].resource, off, dev->zero_gpu_buf, 0, chunk);
                off += chunk;
            }
            memset(&b, 0, sizeof(b));
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = list[i].resource;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            ID3D12GraphicsCommandList_ResourceBarrier(host_cl, 1, &b);
        }
        recorded = true;
    }

done:
    for (i = 0; i < count; ++i)
        ID3D12Resource_Release(list[i].resource);
    HeapFree(GetProcessHeap(), 0, list);
    return recorded;
}

static void xs_publish_buffer_uploads(ID3D12GraphicsCommandList *list, D3D12_COMMAND_LIST_TYPE type,
        UINT32 count, ID3D12Resource *const *buffers)
{
    static HRESULT (CDECL *publish)(ID3D12GraphicsCommandList *, unsigned int, ID3D12Resource *const *);
    static INIT_ONCE init = INIT_ONCE_STATIC_INIT;
    D3D12_RESOURCE_BARRIER barriers[2] = {0};
    BOOL pending;
    UINT32 i;

    if (InitOnceBeginInitialize(&init, 0, &pending, NULL))
    {
        if (pending)
        {
            publish = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_publish_buffer_uploads");
            InitOnceComplete(&init, 0, NULL);
        }
        if (publish && SUCCEEDED(publish(list, count, buffers))) return;
    }

    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[0].Transition.StateAfter = type == D3D12_COMMAND_LIST_TYPE_COPY ? D3D12_RESOURCE_STATE_COPY_SOURCE
            : type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
            : D3D12_RESOURCE_STATE_GENERIC_READ;
    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    for (i = 0; i < count; ++i)
    {
        barriers[0].Transition.pResource = buffers[i];
        barriers[1].UAV.pResource = buffers[i];
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1 + (type == D3D12_COMMAND_LIST_TYPE_DIRECT), barriers);
    }
}

/* Flush queued GPU-ordered transient mirror copies with seq <= max_stage_seq into upload_cl.
 * Copies tagged for later held submissions stay queued until their submission reaches the host queue.
 * Caller holds dev->upload_lock. */
static bool xs_stage_copy_live(struct xs_device *dev, const struct xs_stage_gpu_copy *copy)
{
    const struct xs_stage_ent *e;
    bool live;
    if (copy->q_gen == __atomic_load_n(&dev->transient_q_gen[copy->quarter], __ATOMIC_RELAXED)) return true;
    if (!dev->mirror_map) return false;
    xs_stage_read_lock(dev);
    e = dev->stage_ents + copy->ent;
    live = e->q_gen == copy->q_gen && e->ring_off == copy->dst_off && e->size == copy->size;
    ReleaseSRWLockShared(&dev->stage_lock);
    return live;
}

/* All eligible snapshots are installed before the first consumer in this
 * submission. Each covers the entire slot, including a zero-filled suffix.
 * Two copies to the same bytes would race, even in separate vkCmdCopyBuffer
 * commands. Pick the last publication under stage_lock, before building
 * regions or splitting at an upload chunk boundary. Do not touch copies
 * held for another submission. The emission loop frees skipped snapshots. */
static UINT32 xs_stage_select_copies(struct xs_stage_ent *entries, struct xs_stage_gpu_copy *ready, UINT32 count)
{
    UINT32 i, skipped = 0;

    if (count < 2) return 0;
    for (i = count; i; --i)
    {
        struct xs_stage_gpu_copy *copy = &ready[i - 1];
        struct xs_stage_ent *entry = &entries[copy->ent];

        if (entry->q_gen != copy->q_gen || entry->quarter != copy->quarter
                || entry->ring_off != copy->dst_off || entry->size != copy->size
                || entry->spill != copy->spill)
            continue;
        if (entry->copy_selected)
        {
            copy->size = 0;
            ++skipped;
        }
        entry->copy_selected = true;
    }
    for (i = 0; i < count; ++i)
        entries[ready[i].ent].copy_selected = false;
    return skipped;
}

bool xs_stage_flush_gpu_copies(struct xs_device *dev, struct xs_upload_recording *upload,
        bool *recorded, UINT64 max_stage_seq)
{
    struct xs_stage_gpu_copy stack_ready[64], *ready = stack_ready;
    UINT32 ready_count = 0, kept_count = 0, skipped = 0, i;
    ID3D12GraphicsCommandList *host_cl = NULL;
    bool any_gpu = false;

    if (!dev || !__atomic_load_n(&dev->stage_gpu_copy_pending, __ATOMIC_ACQUIRE))
        return true;

    xs_stage_lock(dev);
    if (dev->stage_gpu_copies && dev->stage_gpu_copy_count)
    {
        UINT32 n = dev->stage_gpu_copy_count, n_ready = 0;
        for (i = 0; i < n; ++i)
            if (dev->stage_gpu_copies[i].seq <= max_stage_seq) ++n_ready;
        if (n_ready)
        {
            if (n_ready > ARRAY_SIZE(stack_ready))
                ready = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)n_ready * sizeof(*ready));
            if (ready)
            {
                for (i = 0; i < n; ++i)
                {
                    const struct xs_stage_gpu_copy *copy = &dev->stage_gpu_copies[i];
                    struct xs_stage_ent *s = &dev->stage_ents[copy->ent];

                    if (copy->seq <= max_stage_seq)
                    {
                        /* A watch refresh can run ahead of an older copy held for
                         * another submission. That older copy will overwrite the
                         * bytes described by the last publication's hash. */
                        if (n_ready != n && s->copy_deferred && s->q_gen == copy->q_gen
                                && s->ring_off == copy->dst_off && s->hashed)
                        {
                            s->hashed = 0;
                            s->content_generation += s->content_generation != UINT32_MAX;
                        }
                        ready[ready_count++] = *copy;
                    }
                    else
                    {
                        if (s->q_gen == copy->q_gen && s->ring_off == copy->dst_off)
                            s->copy_deferred = true;
                        dev->stage_gpu_copies[kept_count++] = *copy;
                    }
                }
                for (i = 0; i < kept_count; ++i)
                    dev->stage_ents[dev->stage_gpu_copies[i].ent].copy_deferred = false;
                dev->stage_gpu_copy_count = kept_count;
                if (!kept_count)
                {
                    dev->stage_gpu_copy_batch = (dev->stage_gpu_copy_batch + 1u)
                            ? (dev->stage_gpu_copy_batch + 1u) : 1u;
                    __atomic_store_n(&dev->stage_gpu_copy_pending, 0, __ATOMIC_RELEASE);
                }
                skipped = xs_stage_select_copies(dev->stage_ents, ready, ready_count);
            }
        }
    }
    xs_stage_unlock(dev);

    if (!ready_count)
        return true;

    if (skipped && (dev->capture_present || XS_GETENV("XS_STAGE_TIMING")))
        WARN("STAGE_SUPERSEDED f=%I64u ready=%u skipped=%u held=%u\n",
                dev->dbg_present_count + 1, ready_count, skipped, kept_count);

    {
        static int batch_on = -1;
        xs_copy_regions_fn copy_regions;
        VkBufferCopy batch_regs[256];
        ID3D12Resource *batch_src = NULL;
        UINT32 batch_n = 0;

        if (batch_on < 0)
        {
            const char *e = XS_GETENV("XS_STAGE_COPY_BATCH");
            batch_on = (!e || strcmp(e, "0")) ? 1 : 0;
        }
        copy_regions = batch_on ? xs_watch_copy_regions_fn() : NULL;

        for (i = 0; i < ready_count; ++i)
        {
            const struct xs_stage_gpu_copy *c = &ready[i];
            if (dev->transient_buf && c->size && xs_stage_copy_live(dev,c))
            {
                struct xs_upload_chunk *chunk;
                UINT64 aligned = 0;

                if (!host_cl) host_cl = upload->list ? upload->list : xs_get_upload_list(upload);
                if (host_cl && (chunk = xs_reserve_upload(dev, c->size, 16, &aligned)))
                {
                    if (c->avail && c->data)
                        memcpy(chunk->ptr + aligned, c->data, c->avail);
                    if (c->avail < c->size)
                        memset(chunk->ptr + aligned + c->avail, 0, c->size - c->avail);
                    if (c->spill)
                    {
                        ID3D12GraphicsCommandList_CopyBufferRegion(host_cl, c->spill->block->buffer, c->spill->offset,
                                chunk->buf, aligned, c->size);
                        if (upload->type != D3D12_COMMAND_LIST_TYPE_COPY)
                            xs_publish_buffer_uploads(host_cl, upload->type, 1, &c->spill->block->buffer);
                    }
                    else if (copy_regions)
                    {
                        bool overlap = false;
                        UINT32 k;
                        if (batch_n && batch_src == chunk->buf)
                        {
                            VkBufferCopy *last = &batch_regs[batch_n - 1];
                            for (k = 0; k < batch_n; ++k)
                            {
                                if (c->dst_off < batch_regs[k].dstOffset + batch_regs[k].size
                                        && batch_regs[k].dstOffset < c->dst_off + c->size)
                                {
                                    overlap = true;
                                    break;
                                }
                            }
                            if (!overlap && last->srcOffset + last->size == aligned
                                    && last->dstOffset + last->size == c->dst_off)
                            {
                                last->size += c->size;
                                any_gpu = true;
                                goto free_c;
                            }
                        }
                        if (batch_n && (batch_src != chunk->buf || batch_n == ARRAY_SIZE(batch_regs) || overlap))
                        {
                            if (batch_n > 1 && SUCCEEDED(copy_regions(host_cl, dev->transient_buf, batch_src, batch_n, batch_regs)))
                                ;
                            else
                                for (k = 0; k < batch_n; ++k)
                                    ID3D12GraphicsCommandList_CopyBufferRegion(host_cl, dev->transient_buf,
                                            batch_regs[k].dstOffset, batch_src, batch_regs[k].srcOffset, batch_regs[k].size);
                            batch_n = 0;
                        }
                        batch_src = chunk->buf;
                        batch_regs[batch_n++] = (VkBufferCopy){aligned, c->dst_off, c->size};
                    }
                    else
                    {
                        ID3D12GraphicsCommandList_CopyBufferRegion(host_cl, dev->transient_buf, c->dst_off,
                                chunk->buf, aligned, c->size);
                    }
                    any_gpu = true;
                }
                else if (dev->transient_ptr)
                {
                    BYTE *dst = c->spill ? c->spill->data : dev->transient_ptr + c->dst_off;
                    if (c->avail && c->data)
                        memcpy(dst, c->data, c->avail);
                    if (c->avail < c->size)
                        memset(dst + c->avail, 0, c->size - c->avail);
                }
            }
free_c:
            if (c->data) HeapFree(GetProcessHeap(), 0, c->data);
        }
        if (batch_n && host_cl)
        {
            UINT32 k;
            if (batch_n > 1 && SUCCEEDED(copy_regions(host_cl, dev->transient_buf, batch_src, batch_n, batch_regs)))
                ;
            else
                for (k = 0; k < batch_n; ++k)
                    ID3D12GraphicsCommandList_CopyBufferRegion(host_cl, dev->transient_buf,
                            batch_regs[k].dstOffset, batch_src, batch_regs[k].srcOffset, batch_regs[k].size);
        }
    }
    if (ready != stack_ready) HeapFree(GetProcessHeap(), 0, ready);

    if (any_gpu && host_cl)
    {
        if (upload->type != D3D12_COMMAND_LIST_TYPE_COPY)
            xs_publish_buffer_uploads(host_cl, upload->type, 1, &dev->transient_buf);
        *recorded = true;
    }
    return true;
}

void xs_stage_free_gpu_copies(struct xs_device *dev)
{
    UINT32 i;
    if (!dev || !dev->stage_gpu_copies) return;
    for (i = 0; i < dev->stage_gpu_copy_count; ++i)
        if (dev->stage_gpu_copies[i].data) HeapFree(GetProcessHeap(), 0, dev->stage_gpu_copies[i].data);
    HeapFree(GetProcessHeap(), 0, dev->stage_gpu_copies);
    dev->stage_gpu_copies = NULL;
    dev->stage_gpu_copy_count = 0;
    dev->stage_gpu_copy_cap = 0;
    __atomic_store_n(&dev->stage_gpu_copy_pending, 0, __ATOMIC_RELEASE);
}

static int __cdecl xs_compare_placed_watch_address(const void *left, const void *right)
{
    const struct xs_resource *a = *(struct xs_resource *const *)left;
    const struct xs_resource *b = *(struct xs_resource *const *)right;
    UINT_PTR va = (UINT_PTR)a->cpu_ptr, vb = (UINT_PTR)b->cpu_ptr;

    return (va > vb) - (va < vb);
}

static void xs_resource_free_body(struct xs_resource *r, bool release_dev, bool unregistered);

static void xs_end_placed_watch_snapshot(struct xs_device *dev, bool queried)
{
    struct xs_resource *retired, *next;
    UINT32 i;

    xs_dev_lock_enter(&dev->lock);
    dev->placed_watch_snapshot_active = false;
    if (!queried) dev->wbuf_changed_groups = ~0ull;
    if (dev->placed_watch_generation - dev->wbuf_generation == dev->placed_watch_change_count)
    {
        for (i = 0; i < dev->placed_watch_change_count; ++i)
        {
            if (!xs_update_placed_watch_order(dev, dev->placed_watch_changes[i].resource,
                    dev->placed_watch_changes[i].add)) break;
            ++dev->wbuf_generation;
        }
    }
    dev->placed_watch_change_count = 0;
    retired = dev->placed_watch_retired;
    dev->placed_watch_retired = NULL;
    LeaveCriticalSection(&dev->lock);

    for (; retired; retired = next)
    {
        next = retired->placed_watch_retired_next;
        xs_resource_free_body(retired, true, true);
    }
}

static bool xs_reserve_placed_watch_cache(struct xs_device *dev, UINT32 needed)
{
    struct xs_resource **grown;
    UINT64 bytes = 2ull * needed * (sizeof(*grown) + sizeof(bool));

    if (needed <= dev->wbuf_cap) return true;
    if (needed > UINT_MAX / 2 || bytes != (SIZE_T)bytes) return false;
    grown = dev->wbuf_cache ? HeapReAlloc(GetProcessHeap(), 0, dev->wbuf_cache, (SIZE_T)bytes)
            : HeapAlloc(GetProcessHeap(), 0, (SIZE_T)bytes);
    if (!grown) return false;
    dev->wbuf_cache = grown;
    dev->wbuf_cap = needed * 2;
    return true;
}

static void xs_rebuild_placed_watch_cache(struct xs_device *dev, struct xs_resource **bufs, UINT32 count,
        UINT64 generation)
{
    UINT32 i;

    /* Group nearby addresses for layout validation. A change to one range
     * then disturbs fewer groups even if Wine created their views out of order. */
    if (count >= XS_PLACED_WATCH_SORT_MIN)
    {
        for (i = 1; i < count && (UINT_PTR)bufs[i - 1]->cpu_ptr <= (UINT_PTR)bufs[i]->cpu_ptr; ++i) ;
        if (i != count) qsort(bufs, count, sizeof(*bufs), xs_compare_placed_watch_address);
    }

    xs_dev_lock_enter(&dev->lock);
    if (!dev->placed_watch_snapshot_active && dev->placed_watch_generation == generation
            && xs_reserve_placed_watch_cache(dev, count))
    {
        if (count)
        {
            memcpy(dev->wbuf_cache, bufs, (SIZE_T)count * sizeof(*bufs));
            for (i = 0; i < count; ++i) bufs[i]->wbuf_idx = i;
        }
        dev->wbuf_count = count;
        dev->wbuf_private_count = 0;
        dev->wbuf_generation = generation;
        dev->wbuf_changed_groups = ~0ull;
    }
    LeaveCriticalSection(&dev->lock);
}

/* The reserved array has room for both lists. A private view belongs to
 * the raw cache, so the active snapshot can pin its membership against
 * the sweep under dev->lock. Keep the same list order as the AddRef path.
 * Prepending views preserves the old suffix. An unlink or change to the
 * placed prefix invalidates it. Page contents are checked every submit. */
static UINT32 xs_borrow_private_watches_locked(struct xs_device *dev)
{
    struct xs_resource **views = dev->wbuf_cache + dev->wbuf_count;
    UINT32 count = dev->static_upload_watch_count;
    UINT32 kept = dev->wbuf_private_count;
    struct xs_resource *r;
    UINT32 i;

    if (kept == count) return count;
    if (kept) memmove(views + count - kept, views, (SIZE_T)kept * sizeof(*views));
    for (r = dev->static_upload_watch_views, i = 0; i < count - kept; ++i, r = r->static_upload_next)
        views[i] = r;
    dev->wbuf_private_count = count;
    return count;
}

/* Count the current snapshot, not historical high-water marks. Keep player
 * captures bounded even when thousands of buffers change in one submit. */
static void xs_capture_buffer_watches(struct xs_resource *const *bufs, UINT32 count,
        const struct xs_watch_plan *plan, UINT64 frame, D3D12_COMMAND_LIST_TYPE type)
{
    UINT64 bytes = 0, implicit_bytes = 0, compared = 0, uploaded = 0, implicit_upload = 0;
    UINT32 i, implicit = 0, hidden = 0, partial = 0, unclassified = 0;

    for (i = 0; i < count; ++i)
    {
        const struct xs_resource *res = bufs[i];
        const struct gameos_watch_sliced_range *range = plan ? &plan->query->ranges[i] : NULL;

        bytes += res->desc.Width;
        compared += res->dbg_watch_compared;
        uploaded += res->dbg_watch_uploaded;
        if (__atomic_load_n(&res->is_implicit_raw_va, __ATOMIC_ACQUIRE))
        {
            ++implicit;
            implicit_bytes += res->desc.Width;
            implicit_upload += res->dbg_watch_uploaded;
        }
        if (!range || range->count == ~0u) ++unclassified;
        else if (!range->count) ++hidden;
        else if (res->uav_coverage_count) ++partial;
    }
    WARN("CAPTURE_WATCH f=%I64u qtype=%u placed=%u bytes=%I64u implicit=%u implicit_bytes=%I64u "
            "hidden=%u partial=%u unclassified=%u compared=%I64u uploaded=%I64u implicit_uploaded=%I64u\n",
            frame, type, count, bytes, implicit, implicit_bytes, hidden, partial, unclassified,
            compared, uploaded, implicit_upload);
}

bool xs_device_sync_watched_gpu_memory(struct xs_device *dev, struct xs_upload_recording *upload,
        D3D12_COMMAND_LIST_TYPE cl_type, bool sync_watches)
{
    static void (CDECL *begin_descriptor_batch)(ID3D12Device *, struct vkd3d_descriptor_write_batch *);
    static void (CDECL *end_descriptor_batch)(struct vkd3d_descriptor_write_batch *);
    static INIT_ONCE descriptor_batch_init = INIT_ONCE_STATIC_INIT;
    struct vkd3d_descriptor_write_batch descriptor_batch;
    struct xs_desc_heap *heaps[16], *deferred_heap;
    struct xs_resource *stack_bufs[256];
    bool stack_dirty[256];
    struct xs_watched_item stack_watched[384];
    struct gameos_watch_range ranges[GAMEOS_WATCH_GROUP_SIZE];
    struct gameos_watch_sliced_range sliced_ranges[ARRAY_SIZE(ranges)];
    struct gameos_watch_slice slices[3 * ARRAY_SIZE(ranges)];
    struct xs_watch_plan *watch_plan;
    struct xs_watch_copy_batch copies;
    struct xs_uav_full_scan_batch full_scans;
    xs_direct_graphics_call query_ranges = xs_watch_graphics_call();
    ULONG watch_query = GAMEOS_QUERY_WATCH_EXTENTS;
    struct xs_resource **bufs = stack_bufs;
    bool *dirty_flags = stack_dirty;
    struct xs_watched_item *watched = stack_watched;
    UINT32 cap = ARRAY_SIZE(stack_bufs);
    UINT32 wcap = ARRAY_SIZE(stack_watched);
    UINT32 nheaps = 0, nbufs = 0, nplaced, nwatched = 0, inaccessible = 0, i;
    UINT32 slot_count, placed_walk, walk, watch_intervals = 0;
    UINT64 buffer_generation, changed_groups = ~0ull;
    bool gpu_work = false;
    bool use_prepared, cached_placed, borrowed_placed = false, rebuild_placed_cache = false;
    bool sync_bufs = (upload && dev && dev->placed_uav_buf_count > 0);
    static int verify = -1;
    static int traffic = -1;
    static int profile = -1;
    static int audit_static = -1;
    static int audit_typed = -1;
    static LONG watch_slices_unsupported;
    bool queried_slices = false;
    bool batch_active = false;
    bool notified = false;
    bool log_traffic;
    UINT64 capture_frame;
    bool profile_scan;
    bool verify_frame;
    BOOL pending;
    LONG64 ft_sec;

    if (!dev)
        return false;
    if (traffic < 0) traffic = XS_GETENV("XS_WATCH_TRAFFIC") != NULL;
    if (profile < 0)
    {
        const char *opt = XS_GETENV("XS_WATCH_TIMING");
        profile = xs_upload_intervals_enabled() || (opt && !strcmp(opt, "all")) ? 2 : !!opt;
    }
    if (audit_static < 0) audit_static = XS_GETENV("XS_AUDIT_STATIC_PRIVATE_WATCH") != NULL;
    if (audit_typed < 0) audit_typed = XS_GETENV("XS_AUDIT_TYPED_UPLOAD") != NULL;
    profile_scan = profile && dev->in_3d_world >= 2 && !(dev->dbg_present_count % 50);
    if (verify == -1) verify = XS_GETENV("XS_VERIFY_UPLOAD_SHADOW") != NULL;
    verify_frame = verify && sync_bufs && dev->in_3d_world >= 2
            && dev->last_shadow_verify_frame != dev->dbg_present_count;
    if (verify_frame) dev->last_shadow_verify_frame = dev->dbg_present_count;

    /* Zero-initialize newly created DEFAULT GPU buffers on-device (matches Xbox zeroed UMA memory)
     * BEFORE uploading non-zero CPU slices, so indirect arg buffers and counters never hold stale VRAM. */
    if (upload)
    {
        gpu_work = xs_drain_pending_zero_bufs(dev, upload);
        if (upload->attempted && !upload->list) return false;
    }
    if (!sync_watches) return gpu_work;

    xs_dev_lock_enter(&dev->lock);
    deferred_heap = dev->deferred_view_heap;
    for (i = 0; i < dev->desc_heap_count && nheaps < ARRAY_SIZE(heaps); ++i)
    {
        struct xs_desc_heap *h = dev->desc_heaps[i];

        /* Reserve the last slot if the heap with deferred views is
         * still ahead, preserving the order of the heaps we collect. */
        if (h == deferred_heap) deferred_heap = NULL;
        else if (deferred_heap && nheaps == ARRAY_SIZE(heaps) - 1) continue;
        if (!h || !h->shadow_cpu || !h->host_heap || !h->desc.NumDescriptors) continue;
        if (!(h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) continue;
        if (h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
                && h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
            continue;
        if (!xs_try_addref_locked(&h->hdr)) continue;
        heaps[nheaps++] = h;
    }
    buffer_generation = dev->placed_watch_generation;
    cached_placed = sync_bufs && dev->wbuf_cache && dev->wbuf_generation == buffer_generation;
    slot_count = dev->static_upload_watch_count;
    if (sync_bufs) slot_count += cached_placed ? dev->wbuf_count : dev->va_count;
    if (cached_placed && dev->wbuf_count >= 64 && !dev->placed_watch_snapshot_active
            && slot_count >= dev->wbuf_count && xs_reserve_placed_watch_cache(dev, slot_count))
    {
        /* upload_lock keeps the array private to this scan. A last COM
         * Release unlinks the VA under dev->lock and retires the wrapper
         * here, without taking a temporary reference to every buffer. */
        borrowed_placed = dev->placed_watch_snapshot_active = true;
        bufs = dev->wbuf_cache;
        cap = dev->wbuf_cap;
        dirty_flags = (bool *)(bufs + cap);
        nbufs = dev->wbuf_count;
        memset(dirty_flags, 0, (SIZE_T)slot_count * sizeof(*dirty_flags));
    }
    else if (slot_count > cap)
    {
        struct xs_resource **dyn = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)slot_count * sizeof(*dyn));
        bool *ddir = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)slot_count * sizeof(*ddir));
        if (dyn && ddir)
        {
            bufs = dyn;
            dirty_flags = ddir;
            cap = slot_count;
        }
        else
        {
            if (dyn) HeapFree(GetProcessHeap(), 0, dyn);
            if (ddir) HeapFree(GetProcessHeap(), 0, ddir);
        }
    }
    if (sync_bufs && !borrowed_placed)
    {
        if (cached_placed && dev->wbuf_count <= cap)
        {
            for (i = 0; i < dev->wbuf_count; ++i)
            {
                struct xs_resource *res = dev->wbuf_cache[i];
                if (!res->is_raw_placed && !xs_try_addref_locked(&res->hdr)) continue;
                dirty_flags[nbufs] = false;
                bufs[nbufs++] = res;
            }
        }
        else
        {
            for (i = 0; i < dev->va_count && nbufs < cap; ++i)
            {
                struct xs_resource *res = dev->va_nodes[i].res;
                if (!res || !xs_needs_placed_watch(res)) continue;
                if (!res->is_raw_placed && !xs_try_addref_locked(&res->hdr)) continue;
                dirty_flags[nbufs] = false;
                bufs[nbufs++] = res;
            }
            /* Keep only a complete scan. Sort the referenced snapshot
             * outside dev->lock before trying to publish it. */
            rebuild_placed_cache = i == dev->va_count;
            dev->wbuf_generation = buffer_generation - 1;
        }
    }
    nplaced = nbufs;
    /* Take the mask under the same lock as the order and notifications.
     * Later writes and deferred swaps belong to the next snapshot. A
     * temporary array can omit retiring objects and shift every index. */
    if (borrowed_placed)
    {
        changed_groups = dev->wbuf_changed_groups;
        dev->wbuf_changed_groups = 0;
    }
    else if (sync_bufs)
        dev->wbuf_changed_groups = ~0ull;
    if (sync_bufs && dev->placed_watch_notified)
    {
        /* Do not drop notifications on descriptor-only submissions or
         * when allocation failure limited us to a partial snapshot. */
        for (i = 0; i < nplaced; ++i)
        {
            if (!(i % GAMEOS_WATCH_GROUP_SIZE) && !(changed_groups & xs_watch_slot_group(i)))
            {
                i += min(nplaced - i, GAMEOS_WATCH_GROUP_SIZE) - 1;
                continue;
            }
            if (!bufs[i]->uav_watch_notified) continue;
            bufs[i]->uav_watch_notified = false;
            bufs[i]->uav_watch_initial = true;
            notified = true;
        }
        if (borrowed_placed || (cached_placed && dev->wbuf_count <= cap) || rebuild_placed_cache)
            dev->placed_watch_notified = false;
    }
    if (borrowed_placed)
        nbufs += xs_borrow_private_watches_locked(dev);
    else if (dev->static_upload_watch_count)
    {
        struct xs_resource *res;
        for (res = dev->static_upload_watch_views; res; res = res->static_upload_next)
        {
            if (nbufs == cap)
            {
                /* Another watch user may consume these pages this pass.
                 * Refresh views that could not be included in the union. */
                xs_sync_static_upload_view(res, ~0ull);
                res->static_upload_initial = true;
                continue;
            }
            if (!xs_try_addref_locked(&res->hdr)) continue;
            dirty_flags[nbufs] = false;
            bufs[nbufs++] = res;
        }
    }
    LeaveCriticalSection(&dev->lock);

    if (rebuild_placed_cache) xs_rebuild_placed_watch_cache(dev, bufs, nplaced, buffer_generation);

    if (!nheaps && !nbufs)
    {
        if (dev->sparse) __atomic_store_n(&dev->sparse_legacy_watch_intervals, 0, __ATOMIC_RELEASE);
        if (bufs != stack_bufs)
        {
            HeapFree(GetProcessHeap(), 0, bufs);
            HeapFree(GetProcessHeap(), 0, dirty_flags);
        }
        return gpu_work;
    }

    capture_frame = nplaced && dev->capture_present ? dev->dbg_present_count + 1 : 0;
    log_traffic = traffic && nbufs && dev->in_3d_world >= 2 && !(dev->dbg_present_count % 50);
    xs_watch_count_traffic = log_traffic || capture_frame;
    copies.count = 0;
    copies.commands = copies.regions_recorded = copies.dispatches = copies.blocks = copies.eligible_64b = 0;
    copies.copy_regions = nbufs ? xs_watch_copy_regions_fn() : NULL;
    copies.device = sync_bufs && dev->watch_scatter
            && (cl_type == D3D12_COMMAND_LIST_TYPE_DIRECT || cl_type == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? dev : NULL;
    copies.regions = copies.device ? dev->watch_scatter->regions : copies.inline_regions;
    copies.capacity = copies.device ? ARRAY_SIZE(dev->watch_scatter->regions) : ARRAY_SIZE(copies.inline_regions);
    if (copies.copy_regions) xs_watch_copies = &copies;

    /* Publish the dirty pages as one batch. A per-page wake can make the worker
     * repeatedly drain a partially converted heap during this pre-submit scan. */
    if (nheaps && InitOnceBeginInitialize(&descriptor_batch_init, 0, &pending, NULL))
    {
        if (pending)
        {
            HMODULE module = GetModuleHandleW(L"wined3d.dll");

            begin_descriptor_batch = (void *)GetProcAddress(module, "vkd3d_begin_descriptor_write_batch");
            end_descriptor_batch = (void *)GetProcAddress(module, "vkd3d_end_descriptor_write_batch");
            InitOnceComplete(&descriptor_batch_init, 0, NULL);
        }
        if (begin_descriptor_batch && end_descriptor_batch)
        {
            begin_descriptor_batch((ID3D12Device *)dev->host_dev, &descriptor_batch);
            batch_active = true;
        }
    }

    ft_sec = xs_ft_now();
    for (i = 0; i < nheaps; ++i)
    {
        struct xs_desc_heap *h = heaps[i];
        UINT64 shadow_bytes = (UINT64)h->desc.NumDescriptors * h->xbox_inc;
        xs_desc_flush_pending_pages_batched(dev, h);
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
                    h->shadow_cpu, shadow_bytes, i, true, 0))
            {
                h->shadow_watch_active = false;
                xs_desc_sync_heap_full(dev, h);
            }
        }
    }

    if (nheaps) xs_ft_add_upload(XS_FT_UP_HEAPS, ft_sec);
    ft_sec = xs_ft_now();
    watch_plan = xs_query_watch_plan(dev, query_ranges, bufs, nplaced, buffer_generation,
            notified, changed_groups);
    full_scans.count = 0;
    full_scans.bytes = 0;
    full_scans.compare = sync_bufs && xs_watch_parallel_enabled() ? xs_uav_full_scan_prefix() : NULL;
    if (watch_plan && watch_plan->prepared && !verify_frame)
    {
        UINT32 j;

        for (j = 0; j < watch_plan->replaced_count; ++j)
        {
            UINT32 index = watch_plan->replaced[j];
            struct xs_resource *res = bufs[index];

            res->uav_watch_initial = false;
            xs_uav_request_full_scan(&full_scans, dev, upload, res, &dirty_flags[index], &gpu_work, verify_frame);
            if (!watch_plan->prepared) break;
        }
        xs_uav_flush_full_scan_batch(&full_scans, dev, upload, &gpu_work);
    }
    use_prepared = watch_plan && watch_plan->prepared && !verify_frame && watch_plan->item_count
            && xs_reserve_watched_items(&watched, nwatched, &wcap, stack_watched, nwatched + watch_plan->item_count);
    placed_walk = use_prepared ? watch_plan->pending_count : nplaced;
    if (use_prepared)
    {
        /* Reserve the front for the sorted merge. Prevent an append from
         * coalescing with the reserved area when there are no heap entries. */
        if (nwatched) memmove(watched + watch_plan->item_count, watched, (SIZE_T)nwatched * sizeof(*watched));
        else watched[watch_plan->item_count - 1] = (struct xs_watched_item){.item_idx = ~0u};
        nwatched += watch_plan->item_count;
    }
    for (walk = 0; walk < placed_walk + nbufs - nplaced; ++walk)
    {
        UINT32 i = walk < placed_walk ? (use_prepared ? watch_plan->pending[walk] : walk) : nplaced + walk - placed_walk;
        struct xs_resource *res = bufs[i];
        bool static_view = i >= nplaced;
        UINT32 index = (static_view ? i - nplaced : i) % ARRAY_SIZE(ranges);
        const struct gameos_watch_sliced_range *layout_range;

        if (static_view)
        {
            if (!index) xs_query_static_upload_watches(bufs + i, min(nbufs - i, ARRAY_SIZE(ranges)));
        }
        else if (!index && !watch_plan)
        {
            UINT32 j, count = min(nplaced - i, ARRAY_SIZE(ranges));

            queried_slices = false;
            if (query_ranges && !InterlockedCompareExchange(&watch_slices_unsupported, 0, 0))
            {
                LONG status;

                for (j = 0; j < count; ++j)
                    sliced_ranges[j] = (struct gameos_watch_sliced_range){(UINT_PTR)bufs[i + j]->cpu_ptr,
                            bufs[i + j]->desc.Width};
                status = query_ranges(GAMEOS_QUERY_WATCH_SLICES, sliced_ranges, count * sizeof(*sliced_ranges),
                        slices, sizeof(slices));
                if (status == STATUS_NOT_SUPPORTED) InterlockedExchange(&watch_slices_unsupported, 1);
                queried_slices = !status;
            }
            if (!queried_slices)
                for (j = 0; j < count; ++j)
                    ranges[j] = (struct gameos_watch_range){(UINT_PTR)bufs[i + j]->cpu_ptr,
                            bufs[i + j]->desc.Width};
            if (!queried_slices && query_ranges && query_ranges(watch_query, ranges, count * sizeof(*ranges), NULL, 0))
            {
                if (watch_query == GAMEOS_QUERY_WATCH_ALLOCATIONS || query_ranges(GAMEOS_QUERY_WATCH_ALLOCATIONS,
                        ranges, count * sizeof(*ranges), NULL, 0))
                    query_ranges = NULL;
                watch_query = GAMEOS_QUERY_WATCH_ALLOCATIONS;
            }
        }
        if (static_view)
        {
            UINT64 base = res->static_upload_watch_base;

            if (base == GAMEOS_WATCH_INACCESSIBLE)
            {
                res->static_upload_initial = true;
                continue;
            }
            if (!base || !append_watched_slices(&watched, &nwatched, &wcap, stack_watched,
                    res->cpu_ptr, res->desc.Width, i, false, base))
            {
                res->static_upload_initial = true;
                dirty_flags[i] = true;
                continue;
            }
            if (res->static_upload_initial || res->cpu_dirty || (res->static_upload_read_epoch.sequence
                    && !xs_read_epoch_current(&res->static_upload_read_epoch)))
            {
                res->static_upload_initial = false;
                dirty_flags[i] = true;
            }
            continue;
        }
        /* Reservations can acquire physical pages between submissions. Recheck
         * the entire extent next time and compare its initial contents on return. */
        layout_range = watch_plan ? &watch_plan->query->ranges[i] : queried_slices ? &sliced_ranges[index] : NULL;
        if (layout_range ? !layout_range->count
                : query_ranges && ranges[index].allocation_base == GAMEOS_WATCH_INACCESSIBLE)
        {
            ++inaccessible;
            if (!res->uav_watch_initial) xs_uav_invalidate_tiles(res, 0, res->desc.Width);
            res->uav_watch_initial = true;
            continue;
        }
        if (!res->uav_watch_active)
        {
            /* A buffer without a working write watch is compared in full against its shadow at every submission.
             * The watch is lost when a page range was not mapped at the time or a query over a merged interval
             * failed; that is rarely permanent (the title maps the pages later), so arm it again periodically
             * (before the scan, so that nothing written in between is missed). */
            if (!res->uav_watch_retry || ++res->uav_watch_retry >= 32)
            {
                /* Arming practically always succeeds, and every pass without a watch compares the whole buffer
                 * (up to 90 MB a frame): arm at once, and back off only after a failed attempt. */
                xs_try_enable_uav_write_watch(res);
                res->uav_watch_retry = res->uav_watch_active ? 0 : 1;
            }
            res->uav_watch_initial = false;
            xs_uav_request_full_scan(&full_scans, dev, upload, res, &dirty_flags[i], &gpu_work, verify_frame);
            if (use_prepared && res->uav_watch_active) xs_recheck_watch_group(watch_plan, i);
        }
        else
        {
            UINT32 first = nwatched;
            bool added;

            if (layout_range && layout_range->count != ~0u)
            {
                const struct gameos_watch_slice *layout_slices = watch_plan ? watch_plan->slices : slices;
                UINT32 j;

                for (j = 0; j < layout_range->count; ++j)
                {
                    const struct gameos_watch_slice *slice = &layout_slices[layout_range->first + j];

                    if (!append_watched_slice(&watched, &nwatched, &wcap, stack_watched,
                            slice->start, slice->end, slice->allocation_base, i, false)) break;
                }
                added = j == layout_range->count;
            }
            else
                added = append_watched_slices(&watched, &nwatched, &wcap, stack_watched,
                        res->cpu_ptr, res->desc.Width, i, false,
                        !layout_range && query_ranges ? ranges[index].allocation_base : 0);
            if (!added)
            {
                res->uav_watch_active = false;
                xs_invalidate_watch_items(dev);
                xs_uav_full_scan_buf(dev, upload, res, &dirty_flags[i], &gpu_work);
            }
            else
            {
                xs_uav_track_coverage(res, watched + first, nwatched - first);
                if (res->uav_watch_initial || verify_frame)
                {
                    res->uav_watch_initial = false;
                    xs_uav_request_full_scan(&full_scans, dev, upload, res, &dirty_flags[i], &gpu_work, verify_frame);
                }
                if (use_prepared && layout_range && layout_range->count != ~0u && !res->uav_watch_initial)
                    xs_recheck_watch_group(watch_plan, i);
            }
        }
    }
    xs_uav_flush_full_scan_batch(&full_scans, dev, upload, &gpu_work);
    /* A region can alternate residency every submit. Prepare once so
     * later queries can keep the unaffected groups through that churn. */
    if (!use_prepared && watch_plan && !watch_plan->prepared
            && (watch_plan->retained || watch_plan->grouped))
        xs_prepare_watch_items(watch_plan, bufs);

    if (nplaced)
    {
        static UINT32 s_max_nbufs = 0;
        if (nplaced > s_max_nbufs)
        {
            UINT64 tot = 0, unw = 0, big_w = 0, big_va = 0;
            UINT32 k, n_unw = 0;
            s_max_nbufs = nplaced;
            for (k = 0; k < nplaced; ++k)
            {
                tot += bufs[k]->desc.Width;
                if (!bufs[k]->uav_watch_active)
                {
                    /* these are compared in full against their shadow at every submission */
                    n_unw++;
                    unw += bufs[k]->desc.Width;
                    if (bufs[k]->desc.Width > big_w) { big_w = bufs[k]->desc.Width; big_va = bufs[k]->xbox_va; }
                }
            }
            WARN("UAV_BUFS_COUNT n=%u watched=%u heaps=%u total=%I64u MiB unwatched=%u (%I64u KiB, largest %I64u KiB at %#I64x)\n",
                    nplaced, nwatched, nheaps, tot >> 20, n_unw, unw >> 10, big_w >> 10, big_va);
        }
    }

    if (nbufs) xs_ft_add_upload(XS_FT_UP_FULLSCAN, ft_sec);
    ft_sec = xs_ft_now();
    if (nwatched)
    {
        static int audit = -1;
        struct xs_watch_union *combined = NULL;
        const struct xs_watched_item *items = watched;
        struct xs_stage_watch_cache *stage_watch = NULL;
        bool have_stage_watch = false;
        UINT32 wi = 0;
        struct gameos_watch_batch batch;
        UINT32 batch_index = 0;
        static int batching = -1;
        struct xs_ww_collect pre;
        bool use_batch, use_pre = false;
#if defined(__x86_64__) && !defined(__arm64ec__)
        struct xs_ww_diff_ctx *pending_copies = NULL;
#endif
        UINT32 calls = 0, pages = 0, failed = 0, iv_index = 0;
        LONG64 query_ticks = 0, desc_ticks = 0, buf_ticks = 0, sorted;
        void *local_pages[2048];
        if (audit == -1) audit = XS_GETENV("XS_AUDIT_WATCH") != NULL;
        if (batching == -1)
        {
            const char *option = XS_GETENV("XS_BATCH_WATCH");
            batching = !option || strcmp(option, "0");
        }
        use_batch = batching && query_ranges && sizeof(void *) == sizeof(UINT64);
        batch.completed = 0;
        if (use_prepared)
        {
            if (watch_plan->prepared) combined = xs_get_watch_union(watch_plan, watched, nwatched);
            if (combined) items = combined->items;
            else xs_merge_watch_items(watched, watched, nwatched, watch_plan);
            if (!watch_plan->prepared) xs_prepare_watch_items(watch_plan, bufs);
        }
        if (audit && nplaced) xs_audit_watched_pages(items, nwatched, bufs, nplaced);
        if (!use_prepared) xs_order_watch_items(watch_plan, watched, nwatched);
        sorted = profile ? xs_ft_now() : 0;
        if (query_ranges && sizeof(void *) == sizeof(UINT64) && xs_watch_parallel_enabled()
                && (!use_batch || nwatched >= 128u))
        {
            LONG64 start = profile ? xs_ft_now() : 0;
            use_pre = xs_ww_collect_all(&pre, query_ranges, items, nwatched, combined, watch_plan);
            if (use_pre) use_batch = false;
            if (profile)
            {
                query_ticks += xs_upload_ticks("XS_FT_WW_QUERY", start);
                calls += use_pre ? pre.n : 0;
            }
        }
        /* When pre-collected, diff & snapshot ALL dirty buffers across ALL intervals
         * BEFORE xs_desc_sync_heap_page_list runs. This minimizes the post-reset window
         * on dynamic CPU buffers (0 ms instead of waiting behind desc_ms) and pools all
         * buffer slices into one multi-core AVX2 pass. */
        if (use_pre && nbufs)
        {
            LONG64 buf_start = profile ? xs_ft_now() : 0;
            UINT32 pwi = 0, piv = 0;
            UINT64 total_slice_bytes = 0;
            bool collect_par = false;
            struct xs_ww_diff_ctx *wctx = NULL;
#if defined(__x86_64__) && !defined(__arm64ec__)
            if (xs_watch_parallel_enabled() && xs_uav_has_avx2())
                collect_par = !!(wctx = xs_ww_begin_diff(dev));
#endif
            while (pwi < nwatched && piv < pre.n)
            {
                UINT32 pw_lo = pwi;
                UINT64 piv_end;
                const struct gameos_watch_interval *col = &pre.iv[piv++];
                ULONG_PTR cnt = col->count;

                if (combined)
                {
                    pwi = combined->runs[piv - 1].item_end;
                    piv_end = combined->intervals[piv - 1].end;
                }
                else
                    pwi = xs_watch_interval_end(items, nwatched, pwi, &piv_end);
                (void)piv_end;
                if (!cnt || cnt == ~0u) continue;
                {
                    void **dirty_pages = xs_ww_interval_pages(&pre, col);
                    ULONG_PTR first = 0;
                    UINT32 k;
                    const DWORD gran = 4096u;

                    for (k = pw_lo; k < pwi && first < cnt; ++k)
                    {
                        const struct xs_watched_item *item = &items[k];
                        struct xs_resource *res;
                        UINT64 b0, b1;
                        ULONG_PTR d;

                        if (combined && !(k % XS_WATCH_BUFFER_BLOCK) && pwi - k >= XS_WATCH_BUFFER_BLOCK
                                && combined->block_ends[k / XS_WATCH_BUFFER_BLOCK] <= (UINT_PTR)dirty_pages[first])
                        {
                            k += XS_WATCH_BUFFER_BLOCK - 1;
                            continue;
                        }
                        if (item->is_heap) continue;
                        while (first < cnt && (UINT_PTR)dirty_pages[first] + (UINT64)gran <= item->pstart)
                            ++first;
                        if (first == cnt) break;
                        if ((UINT_PTR)dirty_pages[first] >= item->pend) continue;

                        res = bufs[item->item_idx];
                        if (item->item_idx >= nplaced)
                        {
                            if (!dirty_flags[item->item_idx] && (!res->static_upload_read_epoch.sequence
                                    || audit_static || audit_typed
                                    || !xs_sync_static_upload_pages(res, dirty_pages, first, cnt, gran)))
                                dirty_flags[item->item_idx] = true;
                            continue;
                        }
                        b0 = (UINT_PTR)res->cpu_ptr;
                        b1 = b0 + res->desc.Width;
                        for (d = first; d < cnt; ++d)
                        {
                            UINT64 p0 = (UINT_PTR)dirty_pages[d], p1 = p0 + gran;
                            UINT64 s0, s1;
                            if (p0 >= item->pend || p0 >= b1) break;
                            if (p1 <= b0) continue;
                            while (d + 1 < cnt && (UINT_PTR)dirty_pages[d + 1] == p1
                                    && p1 < item->pend && p1 < b1)
                            {
                                ++d;
                                p1 += gran;
                            }
                            s0 = max(p0, b0) - b0;
                            s1 = min(p1, b1) - b0;
                            if (collect_par)
                            {
                                UINT64 c0 = s0;
                                while (c0 < s1 && collect_par)
                                {
                                    UINT64 c1 = ((s1 - c0) > XS_WW_DIFF_SLICE_CHUNK)
                                            ? ((c0 + XS_WW_DIFF_SLICE_CHUNK) & ~4095ull) : s1;
                                    if (c1 <= c0) c1 = s1;
                                    collect_par = xs_ww_reserve_slices(wctx, wctx->slice_count + 1);
                                    if (collect_par)
                                    {
                                        wctx->slices[wctx->slice_count++] = (struct xs_ww_diff_slice){
                                            .res = res, .buf_idx = item->item_idx, .start = c0, .end = c1
                                        };
                                        total_slice_bytes += c1 - c0;
                                        c0 = c1;
                                    }
                                }
                                if (collect_par) continue;
                                s0 = c0;
                            }
                            xs_uav_diff_and_upload_slice(dev, upload, res, s0, s1,
                                    &dirty_flags[item->item_idx], &gpu_work, NULL);
                        }
                    }
                }
            }
#if defined(__x86_64__) && !defined(__arm64ec__)
            /* This is the only slice batch on the pre-collected path.
             * The workers now read immutable snapshots and write disjoint
             * upload reservations. The owner can scan descriptors while
             * upload_lock keeps both the context and the reservations live. */
            if (xs_ww_run_and_flush_par_slices(dev, upload, wctx, total_slice_bytes, dirty_flags, &gpu_work, true))
                pending_copies = wctx;
#endif
            if (buf_start) buf_ticks += xs_upload_ticks("XS_FT_WW_BUFFER", buf_start);
        }
        while (wi < nwatched)
        {
            UINT32 w_lo = wi;
            UINT64 iv_start = items[wi].pstart, iv_end;
            UINT64 q_start;
            bool ok = true;
            UINT32 heap_lo = 0, heap_hi;
            const struct gameos_watch_interval *cached = NULL;
            const struct gameos_watch_interval *collected = use_pre ? &pre.iv[iv_index] : NULL;

            if (use_batch && batch_index == batch.completed)
            {
                UINT32 next = wi;
                LONG64 start = profile ? xs_ft_now() : 0;
                batch_index = batch.requested = 0;
                while (next < nwatched && batch.requested < ARRAY_SIZE(batch.intervals))
                {
                    struct gameos_watch_interval *iv = &batch.intervals[batch.requested++];
                    iv->start = items[next].pstart;
                    next = xs_watch_interval_end(items, nwatched, next, &iv->end);
                }
                if (query_ranges(GAMEOS_COLLECT_WRITE_WATCH, &batch, sizeof(batch), NULL, 0) || !batch.completed)
                    use_batch = false;
                if (profile)
                {
                    query_ticks += xs_upload_ticks("XS_FT_WW_QUERY", start);
                    ++calls;
                }
            }
            if (use_batch) cached = &batch.intervals[batch_index++];
            if (combined)
            {
                if (iv_index) heap_lo = combined->runs[iv_index - 1].heap_end;
                heap_hi = combined->runs[iv_index].heap_end;
                wi = combined->runs[iv_index].item_end;
                iv_end = combined->intervals[iv_index].end;
            }
            else
            {
                wi = xs_watch_interval_end(items, nwatched, wi, &iv_end);
                heap_lo = w_lo;
                heap_hi = nheaps ? wi : w_lo;
            }
            ++iv_index;
            q_start = iv_start;
            while (q_start < iv_end)
            {
                ULONG_PTR capacity = ARRAY_SIZE(local_pages), cnt;
                DWORD gran = 4096;
                void **dirty_pages = local_pages;
                UINT status;
                if (collected)
                {
                    /* complete for the whole interval */
                    cnt = collected->count;
                    status = cnt == ~0u;
                    dirty_pages = status || !cnt ? local_pages : xs_ww_interval_pages(&pre, collected);
                    capacity = (ULONG_PTR)cnt + 1;
                    collected = NULL;
                }
                else if (cached)
                {
                    dirty_pages = (void **)&batch.pages[cached->first];
                    capacity = ARRAY_SIZE(batch.pages) - cached->first;
                    cnt = cached->count;
                    status = cnt == ~0u;
                    cached = NULL;
                }
                else
                {
                    LONG64 start = profile ? xs_ft_now() : 0;
                    cnt = capacity;
                    status = GetWriteWatch(WRITE_WATCH_FLAG_RESET, (void *)(ULONG_PTR)q_start,
                            (SIZE_T)(iv_end - q_start), dirty_pages, &cnt, &gran);
                    if (profile)
                    {
                        query_ticks += xs_upload_ticks("XS_FT_WW_QUERY", start);
                        ++calls;
                    }
                }
                if (profile)
                {
                    if (status) ++failed;
                    else pages += cnt;
                }
                if (status)
                {
                    ok = false;
                    break;
                }
                if (!cnt) break;
                {
                    UINT32 k;
                    if (!gran) gran = 4096u;

                    /* 1) Sync any watched shader-visible descriptor heaps overlapping this batch */
                    for (k = heap_lo; k < heap_hi; ++k)
                    {
                        const struct xs_watched_item *item = &items[combined ? combined->heap_items[k] : k];

                        if (item->is_heap)
                        {
                            struct xs_stage_watch_cache *previous = xs_stage_context.watch;
                            LONG64 start = profile_scan || profile == 2 ? xs_ft_now() : 0;

                            if (!have_stage_watch)
                            {
                                if (!dev->stage_watch_cache)
                                    dev->stage_watch_cache = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                            sizeof(*stage_watch) + sizeof(*stage_watch->group));
                                stage_watch = dev->stage_watch_cache;
                                if (stage_watch)
                                {
                                    stage_watch->device = dev;
                                    /* Only the submitter's cache owns the trailing group. */
                                    stage_watch->group = (struct xs_stage_watch_group *)(stage_watch + 1);
                                    memset(stage_watch->group->state, 0, sizeof(stage_watch->group->state));
                                    memset(&stage_watch->stats, 0, sizeof(stage_watch->stats));
                                    stage_watch->lookup_hint = 0;
                                    if (!++stage_watch->pass_gen)
                                    {
                                        memset(stage_watch->entries, 0, sizeof(stage_watch->entries));
                                        stage_watch->pass_gen = 1;
                                    }
                                    have_stage_watch = true;
                                }
                            }
                            if (stage_watch) xs_stage_context.watch = stage_watch;
                            xs_desc_sync_heap_page_list(dev, heaps[item->item_idx], dirty_pages, cnt, gran);
                            xs_stage_context.watch = previous;
                            if (start) desc_ticks += xs_upload_ticks("XS_FT_WW_DESC", start);
                        }
                    }

                    /* 2) Diff & upload any watched placed UAV/VB/CBV buffers overlapping these dirty pages */
                    if (nbufs && !use_pre)
                    {
                        ULONG_PTR first = 0;
                        UINT64 total_slice_bytes = 0;
                        bool collect_par = false;
                        struct xs_ww_diff_ctx *wctx = NULL;

#if defined(__x86_64__) && !defined(__arm64ec__)
                        if (cnt >= 16 && xs_watch_parallel_enabled() && xs_uav_has_avx2())
                            collect_par = !!(wctx = xs_ww_begin_diff(dev));
#endif
                        /* Both lists are sorted by VA. Walk to each buffer's first
                         * dirty page once. Keep the per-page slices so an upload
                         * cannot broaden a write into neighboring GPU-owned bytes. */
                        for (k = w_lo; k < wi && first < cnt; ++k)
                        {
                            const struct xs_watched_item *item = &items[k];
                            struct xs_resource *res;
                            UINT64 b0, b1;
                            ULONG_PTR d;

                            /* Bounds are local to the block, so a preceding
                             * long buffer does not keep short clean ones live. */
                            if (combined && !(k % XS_WATCH_BUFFER_BLOCK) && wi - k >= XS_WATCH_BUFFER_BLOCK
                                    && combined->block_ends[k / XS_WATCH_BUFFER_BLOCK] <= (UINT_PTR)dirty_pages[first])
                            {
                                k += XS_WATCH_BUFFER_BLOCK - 1;
                                continue;
                            }
                            if (item->is_heap) continue;
                            while (first < cnt && (UINT_PTR)dirty_pages[first] + (UINT64)gran <= item->pstart)
                                ++first;
                            if (first == cnt) break;
                            if ((UINT_PTR)dirty_pages[first] >= item->pend) continue;

                            res = bufs[item->item_idx];
                            if (item->item_idx >= nplaced)
                            {
                                if (!dirty_flags[item->item_idx] && (!res->static_upload_read_epoch.sequence
                                        || audit_static || audit_typed
                                        || !xs_sync_static_upload_pages(res, dirty_pages, first, cnt, gran)))
                                    dirty_flags[item->item_idx] = true;
                                continue;
                            }
                            b0 = (UINT_PTR)res->cpu_ptr;
                            b1 = b0 + res->desc.Width;
                            for (d = first; d < cnt; ++d)
                            {
                                UINT64 p0 = (UINT_PTR)dirty_pages[d], p1 = p0 + gran;
                                UINT64 s0, s1;
                                if (p0 >= item->pend || p0 >= b1) break;
                                if (p1 <= b0) continue;
                                while (d + 1 < cnt && (UINT_PTR)dirty_pages[d + 1] == p1
                                        && p1 < item->pend && p1 < b1)
                                {
                                    ++d;
                                    p1 += gran;
                                }
                                s0 = max(p0, b0) - b0;
                                s1 = min(p1, b1) - b0;
                                if (collect_par)
                                {
                                    collect_par = xs_ww_reserve_slices(wctx, wctx->slice_count + 1);
                                    if (collect_par)
                                    {
                                        wctx->slices[wctx->slice_count++] = (struct xs_ww_diff_slice){
                                            .res = res, .buf_idx = item->item_idx, .start = s0, .end = s1
                                        };
                                        total_slice_bytes += s1 - s0;
                                        continue;
                                    }
                                }
                                xs_uav_diff_and_upload_slice(dev, upload, res, s0, s1,
                                        &dirty_flags[item->item_idx], &gpu_work, NULL);
                            }
                        }

#if defined(__x86_64__) && !defined(__arm64ec__)
                        xs_ww_run_and_flush_par_slices(dev, upload, wctx, total_slice_bytes, dirty_flags, &gpu_work, false);
#endif
                    }

                    if (cnt < capacity) break;
                    q_start = (UINT64)(ULONG_PTR)dirty_pages[cnt - 1] + (UINT64)gran;
                }
            }

            if (!ok)
            {
                UINT32 k;
                for (k = w_lo; k < wi; ++k)
                {
                    if (items[k].is_heap)
                    {
                        struct xs_desc_heap *h = heaps[items[k].item_idx];
                        if (h->shadow_watch_active)
                        {
                            h->shadow_watch_active = false;
                            xs_desc_sync_heap_full(dev, h);
                        }
                    }
                    else if (items[k].item_idx >= nplaced)
                    {
                        struct xs_resource *res = bufs[items[k].item_idx];
                        dirty_flags[items[k].item_idx] = true;
                        res->static_upload_initial = true;
                    }
                    else if (upload)
                    {
                        struct xs_resource *res = bufs[items[k].item_idx];
                        if (res->uav_watch_active)
                        {
                            bool watch_broken = (wi - w_lo <= 1u);
                            if (!watch_broken && items[k].pend > items[k].pstart)
                            {
                                ULONG_PTR probe_cnt = ARRAY_SIZE(local_pages);
                                DWORD probe_gran = 4096u;
                                watch_broken = GetWriteWatch(WRITE_WATCH_FLAG_RESET,
                                        (void *)(ULONG_PTR)items[k].pstart,
                                        (SIZE_T)(items[k].pend - items[k].pstart),
                                        local_pages, &probe_cnt, &probe_gran) != 0;
                            }
                            if (watch_broken)
                            {
                                res->uav_watch_active = false;
                                xs_invalidate_watch_items(dev);
                            }
                            xs_uav_full_scan_buf(dev, upload, res, &dirty_flags[items[k].item_idx], &gpu_work);
                        }
                    }
                }
            }
        }
#if defined(__x86_64__) && !defined(__arm64ec__)
        if (pending_copies)
        {
            LONG64 start = profile ? xs_ft_now() : 0;

            xs_ww_finish_copy_jobs(dev, pending_copies);
            if (start) buf_ticks += xs_upload_ticks("XS_FT_WW_BUFFER", start);
        }
#endif
        watch_intervals = iv_index;
        if (use_pre)
        {
            /* Enroll only after the last parallel walk. The next collection
             * still has to observe clean pages under protection. */
            if (pre.n && pre.n <= 1000000)
                query_ranges(GAMEOS_PRIME_WATCH_SPANS, pre.iv, pre.n * sizeof(*pre.iv), NULL, 0);
            xs_ww_collect_free(&pre);
        }
        if (have_stage_watch && stage_watch)
        {
            stage_watch->group = NULL;
            xs_stage_add_sync_stats(dev, &stage_watch->stats);
        }
        if (profile == 2)
        {
            xs_ft_add_ticks(XS_FT_WW_QUERY, query_ticks);
            xs_ft_add_ticks(XS_FT_WW_BUFFER, buf_ticks);
            xs_ft_add_ticks(XS_FT_WW_DESC, desc_ticks);
        }
        if (profile_scan)
        {
            LARGE_INTEGER freq;
            LONG64 end = xs_ft_now();
            QueryPerformanceFrequency(&freq);
            WARN("WATCH_TIMING f=%I64u slices=%u queries=%u failed=%u dirty_pages=%u inaccessible=%u sort_ms=%.3f query_ms=%.3f dispatch_ms=%.3f buf_ms=%.3f desc_ms=%.3f\n",
                    dev->dbg_present_count, nwatched, calls, failed, pages, inaccessible,
                    (sorted - ft_sec) * 1000.0 / freq.QuadPart, query_ticks * 1000.0 / freq.QuadPart,
                    (end - sorted - query_ticks) * 1000.0 / freq.QuadPart,
                    buf_ticks * 1000.0 / freq.QuadPart, desc_ticks * 1000.0 / freq.QuadPart);
        }
    }

    if (dev->sparse) __atomic_store_n(&dev->sparse_legacy_watch_intervals, watch_intervals, __ATOMIC_RELEASE);
    xs_flush_watch_copies(&copies);
    xs_watch_copies = NULL;
    /* A scan can assign a new host page when a guest descriptor changed.
     * Publish the rest of that page before the queued work can read it. */
    for (i = 0; i < nheaps; ++i)
        xs_desc_flush_pending_pages_batched(dev, heaps[i]);
    if (batch_active)
        end_descriptor_batch(&descriptor_batch);
    {
        UINT32 checked = 0, missed = 0, raced = 0, refreshed = 0;
        bool audit = audit_static && dev->in_3d_world >= 2 && !(dev->dbg_present_count % 50);

        for (i = nplaced; i < nbufs; ++i)
        {
            struct xs_resource *res = bufs[i];

            if (res->static_upload_watch_epoch.sequence && !xs_read_epoch_current(&res->static_upload_watch_epoch))
            {
                /* A shared or evicted stamp may expire without a change
                 * to this view. Revalidate before trusting the dirty pages. */
                xs_query_static_upload_watches(&res, 1);
                if (res->static_upload_initial || !xs_read_epoch_current(&res->static_upload_watch_epoch))
                    dirty_flags[i] = true;
            }
            if (audit && !dirty_flags[i] && !res->static_upload_initial)
            {
                UINT64 sum;
                ++checked;
                if (xs_linear_checksum(NULL, res->cpu_ptr, res->desc.Width, &sum)
                        && res->last_upload_checksum != sum)
                {
                    ULONG_PTR count = 1;
                    void *page;
                    DWORD granularity;
                    if (!GetWriteWatch(0, res->cpu_ptr, res->desc.Width, &page, &count, &granularity) && count)
                        ++raced;
                    else
                    {
                        if (++missed <= 4)
                            WARN("STATIC_PRIVATE_MISS f=%I64u va=%p width=%I64u\n",
                                    dev->dbg_present_count, res->cpu_ptr, res->desc.Width);
                    }
                    dirty_flags[i] = true;
                }
            }
            if (!dirty_flags[i]) continue;
            xs_sync_static_upload_view(res, ~0ull);
            ++refreshed;
        }
        if ((profile_scan || audit) && nbufs != nplaced)
            WARN("STATIC_PRIVATE_WATCH f=%I64u watched=%u refresh=%u checked=%u missed=%u raced=%u\n",
                    dev->dbg_present_count, nbufs - nplaced, refreshed, checked, missed, raced);
    }
    if (nwatched) xs_ft_add_upload(XS_FT_UP_WW, ft_sec);
    if (capture_frame) xs_capture_buffer_watches(bufs, nplaced, watch_plan, capture_frame, cl_type);
    if (log_traffic && copies.regions_recorded)
        WARN("WATCH_COPY_BATCH f=%I64u qtype=%u regions=%u commands=%u\n", dev->dbg_present_count,
                cl_type, copies.regions_recorded, copies.commands);
    if (log_traffic && copies.dispatches)
        WARN("WATCH_SCATTER f=%I64u qtype=%u dispatches=%u blocks=%u\n",
                dev->dbg_present_count, cl_type, copies.dispatches, copies.blocks);
    {
        ID3D12Resource *buffers[VKD3D_BUFFER_UPLOAD_BATCH_SIZE];
        UINT32 count = 0;

        for (i = 0; i < nplaced; ++i)
        {
            if (!dirty_flags[i]) continue;
            buffers[count++] = bufs[i]->host_res;
            if (count < ARRAY_SIZE(buffers)) continue;
            xs_publish_buffer_uploads(upload->list, cl_type, count, buffers);
            count = 0;
        }
        if (count) xs_publish_buffer_uploads(upload->list, cl_type, count, buffers);
    }

    for (i = 0; i < nheaps; ++i)
        xs_desc_heap_release(heaps[i]);
    for (i = borrowed_placed && !xs_watch_count_traffic ? nbufs : 0; i < nbufs; ++i)
    {
        struct xs_resource *res = bufs[i];
        if (xs_watch_count_traffic && (res->dbg_watch_compared || res->dbg_watch_uploaded))
        {
            if (log_traffic)
                WARN("WATCH_TRAFFIC f=%I64u qtype=%u va=%#I64x width=%I64u watch=%u compared=%I64u uploaded=%I64u copies=%u\n",
                        dev->dbg_present_count, cl_type, res->xbox_va, res->desc.Width, res->uav_watch_active,
                        res->dbg_watch_compared, res->dbg_watch_uploaded, res->dbg_watch_copies);
            res->dbg_watch_compared = res->dbg_watch_uploaded = res->dbg_watch_copies = 0;
        }
        if (!borrowed_placed && (i >= nplaced || !res->is_raw_placed))
            IUnknown_Release((IUnknown *)res);
    }
    xs_watch_count_traffic = false;
    if (borrowed_placed)
        xs_end_placed_watch_snapshot(dev, watch_plan != NULL);
    else if (bufs != stack_bufs)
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

/* A queue reuses its own scratch in submission order. In between dispatches
 * the buffer is always left in UAV state, including across command lists. */
#define XS_GPU_DETILE_SCRATCH (8u * 1024u * 1024u)

struct xs_gpu_detile
{
    D3D12_GPU_VIRTUAL_ADDRESS input;
    UINT32 constants[8];
};

static bool xs_prepare_gpu_detile(struct xs_cmd_queue *q,
        const struct xs_resource *res, UINT64 offset, UINT64 length, UINT64 row_size,
        UINT64 footprint_size, UINT rows, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp,
        struct xs_gpu_detile *detile)
{
    typedef BOOL (__cdecl *get_params_fn)(void *, struct xg_detile_params *);
    D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1 };
    D3D12_RESOURCE_DESC desc = {0};
    struct xg_detile_params layout;
    struct xs_upload_chunk *input;
    struct xs_device *dev = q->dev;
    get_params_fn get_params;
    UINT32 *constants = detile->constants;
    UINT64 input_offset, input_bytes;
    LONG64 t0;
    HMODULE xg;
    volatile bool copied = true;

    if (q->detile_failed_recording || q->m_Type != D3D12_COMMAND_LIST_TYPE_DIRECT
            || !res->is_tiled || fp->Footprint.Depth != 1
            || footprint_size > XS_GPU_DETILE_SCRATCH || footprint_size < 65536)
        return false;

    xg = GetModuleHandleA("xg_xs.dll");
    if (!xg || !(get_params = (void *)GetProcAddress(xg, "XGWineGetDetileParams"))
            || !get_params(res->xg_comp, &layout) || layout.offset != offset || layout.bytes > length
            || layout.bytes > XS_GPU_DETILE_SCRATCH || layout.height != rows
            || (UINT64)layout.width * layout.bpe != row_size || row_size > fp->Footprint.RowPitch)
        return false;

    t0 = xs_ft_now();
    if (!xs_device_ensure_detile(dev)) return false;
    if (!q->detile_scratch)
    {
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = XS_GPU_DETILE_SCRATCH;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(xs_dbg_ccr(__LINE__, dev, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&q->detile_scratch)))
            return false;
    }

    input_bytes = sizeof(layout.offsets) + layout.bytes;
    if (!(input = xs_reserve_upload(dev, input_bytes, 512, &input_offset))) return false;
    memcpy(input->ptr + input_offset, layout.offsets, sizeof(layout.offsets));
    __TRY
    {
        memcpy(input->ptr + input_offset + sizeof(layout.offsets), (const BYTE *)res->cpu_ptr + offset, layout.bytes);
    }
    __EXCEPT_PAGE_FAULT
    {
        copied = false;
    }
    __ENDTRY
    if (!copied) return false;

    constants[0] = row_size / 4;
    constants[1] = rows;
    constants[2] = fp->Footprint.RowPitch / 4;
    constants[3] = __builtin_ctz(layout.bpe / 4);
    constants[4] = __builtin_ctz(layout.tile_w);
    constants[5] = __builtin_ctz(layout.tile_h);
    constants[6] = layout.tile_log2 - 2;
    constants[7] = layout.pitch_tiles;
    detile->input = ID3D12Resource_GetGPUVirtualAddress(input->buf) + input_offset;
    __atomic_fetch_add(&dev->upload_tex_bytes, (LONG64)input_bytes, __ATOMIC_RELAXED);
    xs_ft_add(XS_FT_UP_TEX_GPU, t0);
    return true;
}

struct xs_texture_upload_status
{
    UINT64 checksum;
    UINT32 hash_head, hash_next; /* One-based indices within this submission. */
    bool started, forced, refreshed, failed, compared, unchanged, base_ready, superseded;
};

#define XS_TEXTURE_MAX_BANDS 16u
#define XS_TEXTURE_SNAPSHOT_LIMIT (2u << 20)
#define XS_TEXTURE_PACK_BATCH_SIZE (12 * VKD3D_TEXTURE_UPLOAD_BATCH_SIZE)

struct xs_texture_band_history
{
    UINT64 pitch;
    UINT32 rows, block_height, count;
    UINT32 last_changed, capture_mask;
    bool captured, full_refresh, suspended;
    struct xs_h128 digests[XS_TEXTURE_MAX_BANDS];
};

struct xs_texture_band_span
{
    UINT64 offset;
    UINT32 first, end;
};

struct xs_texture_upload
{
    struct xs_resource *res;
    struct xs_texture_upload_status *status;
    ID3D12Resource *buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    struct xs_texture_footprint *source;
    struct xs_h128 digest;
    struct xs_h128 band_digests[XS_TEXTURE_MAX_BANDS];
    struct xs_gpu_detile detile;
    struct xs_texture_band_span band_spans[(XS_TEXTURE_MAX_BANDS + 1) / 2];
    BYTE *mapped;
    UINT64 src_offset, src_size, bytes, band_bytes;
    UINT32 sub, rows, band_span_count, changed_bands;
    LONG rows_failed;
    bool gpu_detile, copied, unchanged, captured, try_delta, try_bands, band_capture, partial;
    bool suspend_bands, defer_checksum, linear_copy, force_upload;
};

struct xs_texture_footprint
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
    UINT64 row_size, bytes;
    UINT32 rows;
    struct xs_h128 digest;
    struct xs_texture_band_history *bands;
    bool no_bands;
    bool captured, initial, unsupported;
};

/* Resource geometry stays fixed even as guest mips become readable or
 * inaccessible. Cache only the host footprint, with no staging offset. */
static UINT64 xs_get_texture_upload_footprint(struct xs_device *dev, const D3D12_RESOURCE_DESC *desc,
        struct xs_texture_upload *job)
{
    struct xs_resource *res = job->res;
    UINT32 sub = job->sub - res->host_base_mip;
    struct xs_texture_footprint local = {0}, *fp = &local;

    if (res->xg_host_footprints) fp = &res->xg_host_footprints[sub];
    if (!fp->bytes)
        ID3D12Device2_GetCopyableFootprints(dev->host_dev, desc, sub, 1, 0,
                &fp->layout, &fp->rows, &fp->row_size, &fp->bytes);
    job->footprint = fp->layout;
    job->rows = fp->rows;
    job->bytes = fp->bytes;
    return fp->row_size;
}

typedef HRESULT (__cdecl *xs_copy_texture_uploads_fn)(ID3D12GraphicsCommandList *, UINT,
        const struct vkd3d_texture_upload_region *);
typedef HRESULT (__cdecl *xs_copy_texture_upload_rows_fn)(ID3D12GraphicsCommandList *, UINT,
        const struct vkd3d_texture_upload_region *, const UINT *);
typedef HRESULT (__cdecl *xs_copy_texture_span_fn)(void *, void *, UINT32, const void *, UINT64, UINT64, UINT32, UINT32);

struct xs_texture_workset
{
    struct xs_texture_upload *jobs;
    struct xs_texture_pack_task *tasks;
    UINT32 count;
};

struct xs_texture_upload_batch
{
    struct xs_upload_recording *upload;
    ID3D12GraphicsCommandList *list;
    struct xs_resource *target;
    D3D12_RESOURCE_STATES target_state;
    xs_copy_texture_uploads_fn copy_uploads;
    xs_copy_texture_upload_rows_fn copy_upload_rows;
    xs_copy_texture_span_fn copy_span;
    xg_get_texture_band_layout_fn get_bands;
    xg_copy_texture_band_fn copy_band;
    xg_copy_texture_rows_fn copy_rows;
    struct xs_texture_workset current, pending;
    ID3D12Resource *detile_scratch;
    UINT64 cpu_bytes, detile_bytes;
    UINT32 capacity;
    bool recorded, check_only;
};

struct xs_texture_pack_task
{
    UINT16 job, mip_count;
    UINT32 first_row, end_row;
};
C_ASSERT(XS_TEXTURE_PACK_BATCH_SIZE <= UINT16_MAX);

/* One CPU worker join can cover many ordered host copy batches. Keep
 * the row tasks with their jobs so only the small fallback uses the stack. */
struct xs_texture_pack_buffer
{
    struct xs_texture_upload jobs[XS_TEXTURE_PACK_BATCH_SIZE];
    struct xs_texture_pack_task tasks[XS_TEXTURE_PACK_BATCH_SIZE * XS_TEXTURE_PACK_WORKERS];
};

struct xs_texture_upload_storage
{
    struct xs_texture_pack_buffer buffers[2]; /* One packing, one owned by the submitter. */
};

struct xs_texture_pack
{
    struct xs_device *dev;
    struct xs_texture_upload *jobs;
    struct xs_texture_pack_task *tasks;
    xg_copy_texture_rows_fn copy_rows;
    xs_copy_texture_span_fn copy_span;
    xg_get_texture_band_layout_fn get_bands;
    xg_copy_texture_band_fn copy_band;
    SRWLOCK reserve_lock;
    UINT32 count;
    LONG next, next_worker;
    bool check_only;
};

static bool xs_reserve_texture_upload(struct xs_device *dev, struct xs_texture_upload *job)
{
    struct xs_upload_chunk *chunk;
    UINT64 offset;

    if (!(chunk = xs_reserve_upload(dev, job->linear_copy ? job->src_size : job->bytes, 512, &offset))) return false;
    job->footprint.Offset = offset;
    job->mapped = chunk->ptr + offset;
    job->buffer = chunk->buf;
    return true;
}

static bool xs_pack_texture_subresource(struct xs_texture_upload *job)
{
    struct xs_resource *res = job->res;
    void *const *vt = *(void *const *const *)res->xg_comp;
    UINT32 pitch = job->footprint.Footprint.RowPitch;

    return xs_safe_copy_placed_subresource((PFN_XS_XG_COPY_FROM)vt[9], res->xg_comp, job->mapped,
            job->sub, res->cpu_ptr, job->src_offset, job->src_size, job->bytes, pitch, pitch * job->rows);
}

static bool xs_pack_texture_rows(xg_copy_texture_rows_fn copy_rows, struct xs_texture_upload *job,
        UINT32 first, UINT32 end)
{
    struct xs_resource *res = job->res;
    volatile bool copied = false;

    __TRY
    {
        copied = SUCCEEDED(copy_rows(res->xg_comp, job->mapped, job->sub, res->cpu_ptr,
                job->footprint.Footprint.RowPitch, job->rows, first, end));
    }
    __EXCEPT_PAGE_FAULT
    {
        copied = false;
    }
    __ENDTRY
    return copied;
}

static bool xs_reserve_texture_snapshot(struct xs_texture_snapshot *snapshot, SIZE_T bytes)
{
    if (snapshot->capacity < bytes)
    {
        BYTE *next = snapshot->data ? HeapReAlloc(GetProcessHeap(), 0, snapshot->data, bytes)
                : HeapAlloc(GetProcessHeap(), 0, bytes);

        if (!next) return false;
        snapshot->data = next;
        snapshot->capacity = bytes;
    }
    return true;
}

static bool xs_detile_texture_snapshot(xs_copy_texture_span_fn copy_span, struct xs_texture_upload *job,
        struct xs_texture_snapshot *snapshot)
{
    if (FAILED(copy_span(job->res->xg_comp, job->mapped, job->sub, snapshot->data, job->src_offset,
            job->src_size, job->footprint.Footprint.RowPitch, job->rows)))
    {
        job->source->unsupported = true;
        return false;
    }
    job->captured = true;
    return true;
}

static bool xs_pack_texture_span(xs_copy_texture_span_fn copy_span, struct xs_texture_upload *job,
        struct xs_texture_snapshot *snapshot)
{
    const BYTE *src = (const BYTE *)job->res->cpu_ptr + job->src_offset;

    /* Detile the same immutable bytes the digest describes. A later guest
     * write can only affect the next comparison, including through an alias. */
    return xs_reserve_texture_snapshot(snapshot, job->src_size)
            && xs_hash128_guarded(snapshot->data, src, job->src_size, &job->digest)
            && xs_detile_texture_snapshot(copy_span, job, snapshot);
}

static bool xs_ensure_texture_upload(struct xs_texture_pack *pack, struct xs_texture_upload *job)
{
    bool reserved;

    if (job->mapped) return true;
    /* The submit thread holds upload_lock and joins the workers before
     * using the staging pool again. Serialize only their reservations. */
    AcquireSRWLockExclusive(&pack->reserve_lock);
    reserved = xs_reserve_texture_upload(pack->dev, job);
    ReleaseSRWLockExclusive(&pack->reserve_lock);
    return reserved;
}

static struct xs_texture_band_history *xs_texture_bands(struct xs_texture_pack *pack, struct xs_texture_upload *job)
{
    struct xs_texture_footprint *source = job->source;
    struct xs_texture_band_history *bands;
    UINT32 rows, block_height, count, group;
    UINT64 pitch;

    if (source->bands || source->no_bands) return source->bands;
    if (FAILED(pack->get_bands(job->res->xg_comp, job->sub, job->src_offset, job->src_size, job->rows,
            &rows, &block_height, &pitch)) || !rows || !block_height || !pitch
            || job->footprint.Footprint.Height <= (UINT64)(job->rows - 1) * block_height
            || job->footprint.Footprint.Height > (UINT64)job->rows * block_height
            || (count = (job->rows - 1) / rows + 1) < 2)
    {
        source->no_bands = true;
        return NULL;
    }
    /* Combine neighboring tile rows on tall mips to bound the history. */
    group = (count - 1) / XS_TEXTURE_MAX_BANDS + 1;
    if (pitch > XS_TEXTURE_SNAPSHOT_LIMIT / group)
    {
        source->no_bands = true;
        return NULL;
    }
    if ((bands = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*bands))))
    {
        bands->pitch = pitch * group;
        bands->rows = rows * group;
        bands->block_height = block_height;
        bands->count = (count - 1) / group + 1;
        source->bands = bands;
    }
    return bands;
}

static bool xs_pack_texture_bands(struct xs_texture_pack *pack, struct xs_texture_upload *job,
        const struct xs_texture_band_history *bands, struct xs_texture_snapshot *snapshot)
{
    const BYTE *src = (const BYTE *)job->res->cpu_ptr + job->src_offset;
    UINT32 all_bands = (1u << bands->count) - 1, changed = all_bands;
    UINT32 i, per_snapshot, row_pitch = job->footprint.Footprint.RowPitch;
    UINT64 last_row_bytes = job->bytes - (UINT64)(job->rows - 1) * row_pitch;
    UINT32 captured = 0, capture_range = 0;
    UINT64 capture_origin = 0;

    if (bands->captured)
    {
        struct xs_h128 captured_digests[XS_TEXTURE_MAX_BANDS];

        /* Repeatedly changing bands can be captured during comparison.
         * The saved bytes and their digests come from the same guarded read. */
        if (!pack->check_only && bands->capture_mask)
        {
            UINT32 first = __builtin_ctz(bands->capture_mask), end = 32 - __builtin_clz(bands->capture_mask);
            UINT64 bytes;

            capture_origin = first * bands->pitch;
            bytes = min(end * bands->pitch, job->src_size) - capture_origin;
            if (bytes <= XS_TEXTURE_SNAPSHOT_LIMIT && xs_reserve_texture_snapshot(snapshot, bytes))
            {
                captured = bands->capture_mask;
                capture_range = (1u << end) - (1u << first);
            }
        }
        changed = 0;
        for (i = 0; i < bands->count; ++i)
        {
            struct xs_h128 digest;
            UINT64 offset = i * bands->pitch;
            BYTE *dst = captured & (1u << i) ? snapshot->data + (offset - capture_origin) : NULL;

            if (!xs_hash128_guarded(dst, src + offset, min(bands->pitch, job->src_size - offset), &digest))
                return false;
            if (digest.lo == bands->digests[i].lo && digest.hi == bands->digests[i].hi) continue;
            if (pack->check_only) return false;
            if (dst) captured_digests[i] = digest;
            changed |= 1u << i;
        }
        if (!changed)
        {
            job->unchanged = true;
            return true;
        }
        if (!job->try_delta && changed == all_bands && bands->full_refresh)
        {
            job->suspend_bands = true;
            return xs_ensure_texture_upload(pack, job) && xs_pack_texture_subresource(job);
        }
        /* A change beyond the reserved window needs the ordinary scratch
         * path. That path captures all dirty bands before detiling them. */
        if (captured && (changed & ~capture_range))
        {
            TRACE("Texture subresource %u changed outside its capture window.\n", job->sub);
            captured = 0;
        }
        memcpy(job->band_digests, bands->digests, bands->count * sizeof(bands->digests[0]));
        for (i = captured & changed; i; i &= i - 1)
        {
            UINT32 band = __builtin_ctz(i);

            job->band_digests[band] = captured_digests[band];
        }
    }

    /* Keep capture history for the large-mip path, where a second hash of
     * a band is more expensive. */
    if (!job->try_delta) job->changed_bands = changed;
    job->partial = changed != all_bands;
    job->bytes = 0;
    for (i = changed; i;)
    {
        struct xs_texture_band_span *span = &job->band_spans[job->band_span_count++];
        UINT32 first = __builtin_ctz(i), end = __builtin_ctz(~(i >> first)) + first;
        UINT64 bytes;

        span->offset = (job->bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1)
                & ~(UINT64)(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        span->first = first;
        span->end = end;
        bytes = (UINT64)(min(end * bands->rows, job->rows) - first * bands->rows - 1) * row_pitch + last_row_bytes;
        job->bytes = span->offset + bytes;
        job->band_bytes += bytes;
        i &= ~((1u << end) - 1);
    }

    /* Each span has an aligned footprint in the same fenced allocation.
     * Bound the CPU snapshot independently of the size sent to the GPU. */
    per_snapshot = XS_TEXTURE_SNAPSHOT_LIMIT / bands->pitch;
    for (i = 0; i < job->band_span_count; ++i)
    {
        const struct xs_texture_band_span *span = &job->band_spans[i];
        UINT32 first, next;

        for (first = span->first; first < span->end; first = next)
        {
            UINT64 offset = first * bands->pitch, bytes;
            UINT32 b, row = first * bands->rows;
            BYTE *data;

            next = min(span->end, first + per_snapshot);
            bytes = min(next * bands->pitch, job->src_size) - offset;
            if (!captured && !xs_reserve_texture_snapshot(snapshot, bytes)) return false;
            data = captured ? snapshot->data + (offset - capture_origin) : snapshot->data;
            for (b = first; b < next; ++b)
            {
                UINT64 band = b * bands->pitch;

                if (captured & (1u << b)) continue;
                if (!xs_hash128_guarded(data + (band - offset), src + band,
                        min(bands->pitch, job->src_size - band), &job->band_digests[b])) return false;
            }
            if (!xs_ensure_texture_upload(pack, job) || FAILED(pack->copy_band(job->res->xg_comp,
                    job->mapped + span->offset + (UINT64)(row - span->first * bands->rows) * row_pitch,
                    job->sub, data, job->src_offset + offset, bytes, row_pitch, row,
                    min(next * bands->rows, job->rows))))
                return false;
        }
    }
    if (captured & changed)
        TRACE("Reused %u captured texture bands in subresource %u.\n", __builtin_popcount(captured & changed), job->sub);
    job->band_capture = true;
    return true;
}

static bool xs_pack_texture(struct xs_texture_pack *pack, struct xs_texture_upload *job,
        struct xs_texture_snapshot *snapshot)
{
    struct xs_texture_band_history *bands = NULL;

    if (job->try_bands)
        bands = pack->check_only ? job->source->bands : xs_texture_bands(pack, job);

    if (job->defer_checksum)
    {
        const struct xs_resource *res = job->res;
        const BYTE *src = (const BYTE *)res->cpu_ptr + job->src_offset;
        UINT64 checksum;

        if (pack->check_only && job->force_upload) return false;
        /* Look at the same bytes we publish when the two layouts agree.
         * The staging chunk retains the snapshot through the queue fence. */
        if (!xs_linear_checksum(job->linear_copy ? job->mapped : NULL, src, job->src_size, &checksum))
            return false;
        job->status->checksum = xs_texture_finish_checksum(xs_texture_fold_checksum(XS_TEXTURE_CHECKSUM_SEED, checksum), 1, 1);
        job->unchanged = !job->force_upload && job->status->checksum == res->last_upload_checksum
                && res->uploaded_subres_mask == 1 && res->uploaded_subres_count == 1;
        if (pack->check_only) return job->unchanged;
        if (job->linear_copy)
        {
            TRACE("Packed linear texture span %#I64x into its upload footprint.\n", job->src_size);
            return true;
        }
        if (job->unchanged) return true;
    }

    if (bands && (!pack->check_only || bands->captured))
        return xs_pack_texture_bands(pack, job, bands, snapshot);
    if (!job->mapped)
    {
        const BYTE *src = (const BYTE *)job->res->cpu_ptr + job->src_offset;

        if (job->try_delta && (!job->source->bands || !job->source->bands->captured)
                && xs_hash128_guarded(NULL, src, job->src_size, &job->digest)
                && job->source->digest.lo == job->digest.lo && job->source->digest.hi == job->digest.hi)
        {
            job->unchanged = true;
            return true;
        }

        if (pack->check_only || !xs_ensure_texture_upload(pack, job)) return false;
    }

    return (job->try_delta && !job->source->unsupported
            && xs_pack_texture_span(pack->copy_span, job, snapshot)) || xs_pack_texture_subresource(job);
}

/* Several small mips can occupy the same tile in a slice. Capture the tile
 * once, but check each host mip against its own last successful copy. */
static void xs_pack_texture_mips(struct xs_texture_pack *pack, struct xs_texture_upload *job,
        UINT32 count, struct xs_texture_snapshot *snapshot)
{
    const BYTE *src = (const BYTE *)job->res->cpu_ptr + job->src_offset;
    struct xs_h128 digest;
    bool captured;

    captured = (pack->check_only || xs_reserve_texture_snapshot(snapshot, job->src_size))
            && xs_hash128_guarded(pack->check_only ? NULL : snapshot->data, src, job->src_size, &digest);
    for (; count; --count, ++job)
    {
        if (captured && job->source->captured && job->source->digest.lo == digest.lo
                && job->source->digest.hi == digest.hi)
        {
            job->copied = job->unchanged = true;
            continue;
        }
        if (pack->check_only || !xs_ensure_texture_upload(pack, job)) continue;
        if (captured)
        {
            job->digest = digest;
            if ((job->copied = xs_detile_texture_snapshot(pack->copy_span, job, snapshot))) continue;
        }
        job->copied = xs_pack_texture_subresource(job);
    }
}

static void CALLBACK xs_detile_uploads(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    struct xs_texture_pack *pack = context;
    struct xs_texture_snapshot *snapshot;
    UINT32 i;

    /* Each callback owns one scratch slot until the batch joins. Only
     * the detiled upload, never the scratch bytes, outlives a task. */
    snapshot = &pack->dev->texture_upload_snapshots[InterlockedIncrement(&pack->next_worker) - 1];
    while ((i = InterlockedIncrement(&pack->next) - 1) < pack->count)
    {
        const struct xs_texture_pack_task *task = &pack->tasks[i];
        struct xs_texture_upload *job = &pack->jobs[task->job];

        if (task->mip_count)
            xs_pack_texture_mips(pack, job, task->mip_count, snapshot);
        else if (!task->end_row)
            job->copied = xs_pack_texture(pack, job, snapshot);
        else if (!xs_pack_texture_rows(pack->copy_rows, job, task->first_row, task->end_row))
            InterlockedExchange(&job->rows_failed, 1);
    }
}

static void xs_texture_upload_target(struct xs_texture_upload_batch *batch, struct xs_resource *res)
{
    D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES};

    if (res == batch->target) return;
    if (batch->target && batch->target_state != D3D12_RESOURCE_STATE_COPY_DEST)
    {
        b.Transition.pResource = batch->target->host_res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = batch->target_state;
        ID3D12GraphicsCommandList_ResourceBarrier(batch->list, 1, &b);
    }
    batch->target = res;
    if (res && (batch->target_state = res->current_state) != D3D12_RESOURCE_STATE_COPY_DEST)
    {
        b.Transition.pResource = res->host_res;
        b.Transition.StateBefore = batch->target_state;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        ID3D12GraphicsCommandList_ResourceBarrier(batch->list, 1, &b);
    }
}

static D3D12_PLACED_SUBRESOURCE_FOOTPRINT xs_texture_span_footprint(const struct xs_texture_upload *job,
        UINT32 index, UINT32 *dst_y)
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = job->footprint;

    *dst_y = 0;
    if (job->partial)
    {
        const struct xs_texture_band_history *bands = job->source->bands;
        const struct xs_texture_band_span *span = &job->band_spans[index];
        UINT32 first = span->first * bands->rows;

        footprint.Offset += span->offset;
        footprint.Footprint.Height = (min(span->end * bands->rows, job->rows) - first) * bands->block_height;
        *dst_y = first * bands->block_height;
    }
    return footprint;
}

static bool xs_record_texture_regions(struct xs_texture_upload_batch *batch, UINT32 first, UINT32 *end)
{
    struct vkd3d_texture_upload_region regions[VKD3D_TEXTURE_UPLOAD_BATCH_SIZE];
    UINT32 dst_rows[VKD3D_TEXTURE_UPLOAD_BATCH_SIZE];
    bool partial = false;
    UINT32 i, count = 0;

    *end = batch->current.count;
    if (!batch->copy_uploads) return false;
    for (i = first; i < batch->current.count; ++i)
    {
        const struct xs_texture_upload *job = &batch->current.jobs[i];
        const struct xs_resource *res = job->res;
        UINT32 j, spans = max(job->band_span_count, 1);

        if (!job->copied || job->unchanged) continue;
        /* Bound the host batch by copies. A mip may contribute several
         * regions or none, and all its copies must precede the next mip. */
        if (spans > ARRAY_SIZE(regions) - count || (job->partial && !batch->copy_upload_rows))
        {
            *end = count ? i : i + 1;
            if (!count) return false;
            break;
        }
        partial |= job->partial;
        /* These images own distinct host allocations even when their guest
         * bytes alias. The collector groups each texture's mips together. */
        for (j = 0; j < spans; ++j, ++count)
            regions[count] = (struct vkd3d_texture_upload_region){res->host_res, job->buffer,
                    xs_texture_span_footprint(job, j, &dst_rows[count]), res->current_state, job->sub - res->host_base_mip};
    }
    if (count < 2) return false;
    xs_texture_upload_target(batch, NULL);
    return SUCCEEDED(partial ? batch->copy_upload_rows(batch->list, count, regions, dst_rows)
            : batch->copy_uploads(batch->list, count, regions));
}

static UINT32 xs_record_texture_uploads(struct xs_device *dev, struct xs_texture_upload_batch *batch,
        UINT32 first, bool dump)
{
    UINT32 i, end;
    bool batched = xs_record_texture_regions(batch, first, &end);

    for (i = first; i < end; ++i)
    {
        struct xs_texture_upload *job = &batch->current.jobs[i];
        struct xs_resource *res = job->res;

        if (!job->copied)
        {
            job->status->failed = true;
            continue;
        }
        job->status->refreshed = true;
        if (job->sub == res->host_base_mip) job->status->base_ready = true;
        if (job->unchanged)
        {
            job->status->unchanged = true;
            if (job->try_bands && !job->try_delta && job->source->bands)
                job->source->bands->capture_mask = job->source->bands->last_changed = 0;
            continue;
        }
        if (!batched)
        {
            D3D12_TEXTURE_COPY_LOCATION src = {.pResource = job->buffer,
                    .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = job->footprint};
            D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = res->host_res,
                    .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = job->sub - res->host_base_mip};
            UINT32 j, dst_y;

            xs_texture_upload_target(batch, res);
            for (j = 0; j < max(job->band_span_count, 1); ++j)
            {
                src.PlacedFootprint = xs_texture_span_footprint(job, j, &dst_y);
                ID3D12GraphicsCommandList_CopyTextureRegion(batch->list, &dst, 0, dst_y, 0, &src, NULL);
            }
        }
        if (job->source)
        {
            /* The first rewrite may replace every mip of a freshly allocated
             * image. Do not use it to predict subsequent full rewrites. */
            job->status->compared |= (job->captured || job->band_capture)
                    && job->source->captured && !job->source->initial;
            job->source->initial = !res->uploaded_subres_count;
            job->status->unchanged |= job->partial;
            job->source->captured = job->captured || job->band_capture;
            if (job->captured) job->source->digest = job->digest;
            if (job->source->bands)
            {
                struct xs_texture_band_history *bands = job->source->bands;
                UINT32 changed = bands->captured && job->band_capture ? job->changed_bands : 0;

                bands->full_refresh = bands->captured && job->band_capture && !job->partial;
                bands->suspended |= job->suspend_bands;
                bands->capture_mask = bands->last_changed & changed;
                bands->last_changed = changed;
                bands->captured = job->band_capture;
                if (job->band_capture) memcpy(bands->digests, job->band_digests,
                        bands->count * sizeof(job->band_digests[0]));
            }
        }
        if (!job->gpu_detile) __atomic_fetch_add(&dev->upload_tex_bytes,
                job->band_capture ? job->band_bytes : job->bytes, __ATOMIC_RELAXED);
        if (dump) WARN("TEX_EMIT f=%I64u res=%p %I64ux%u fmt=%u sub=%u\n",
                dev->dbg_present_count, res, res->desc.Width, res->desc.Height, (UINT)res->desc.Format, job->sub);
        batch->recorded = true;
    }
    return end;
}

static bool xs_start_texture_pack(struct xs_device *dev, struct xs_texture_upload_batch *batch)
{
    struct xs_texture_pack pack = {.dev = dev, .jobs = batch->current.jobs, .tasks = batch->current.tasks, .copy_span = batch->copy_span,
            .get_bands = batch->get_bands, .copy_band = batch->copy_band, .reserve_lock = SRWLOCK_INIT,
            .check_only = batch->check_only};
    UINT32 i;

    if (batch->cpu_bytes >= (256u << 10)) pack.copy_rows = batch->copy_rows;
    for (i = 0; i < batch->current.count; ++i)
    {
        struct xs_texture_upload *job = &batch->current.jobs[i];
        UINT32 part;

        if (job->gpu_detile) continue;
        if (job->try_delta && job->src_size < 65536 && !job->source->unsupported)
        {
            UINT32 first = i;

            while (i + 1 < batch->current.count)
            {
                const struct xs_texture_upload *next = &batch->current.jobs[i + 1];

                if (next->res != job->res || next->src_offset != job->src_offset || next->src_size != job->src_size
                        || next->gpu_detile || !next->try_delta || next->source->unsupported)
                    break;
                ++i;
            }
            pack.tasks[pack.count++] = (struct xs_texture_pack_task){.job = first, .mip_count = i - first + 1};
            continue;
        }
        if (!job->mapped || job->try_bands || !pack.copy_rows || !job->res->is_tiled
                || job->res->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
                || job->rows < 64 || job->bytes < (256u << 10))
        {
            pack.tasks[pack.count++] = (struct xs_texture_pack_task){.job = i};
            continue;
        }
        for (part = 0; part < XS_TEXTURE_PACK_WORKERS; ++part)
            pack.tasks[pack.count++] = (struct xs_texture_pack_task){i, 0,
                    part * job->rows / XS_TEXTURE_PACK_WORKERS, (part + 1) * job->rows / XS_TEXTURE_PACK_WORKERS};
        job->copied = true;
    }
    TRACE("Scheduled %u texture subresources in %u CPU tasks.\n", batch->current.count, pack.count);
    if (batch->cpu_bytes >= (64u << 10) && pack.count > 1)
    {
        struct xs_texture_pack *shared_pack = dev->tex_detile_pack;
        if (!shared_pack)
        {
            shared_pack = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*shared_pack));
            dev->tex_detile_pack = shared_pack;
        }
        if (shared_pack && !dev->tex_detile_work)
            dev->tex_detile_work = CreateThreadpoolWork(xs_detile_uploads, shared_pack, NULL);
        if (shared_pack && dev->tex_detile_work)
        {
            UINT32 nhelpers = min(pack.count, XS_TEXTURE_PACK_WORKERS);
            *shared_pack = pack;
            for (i = 1; i < nhelpers; ++i) SubmitThreadpoolWork(dev->tex_detile_work);
            return true;
        }
    }
    xs_detile_uploads(NULL, &pack, NULL);
    return false;
}

static void xs_join_texture_pack(struct xs_device *dev)
{
    xs_detile_uploads(NULL, dev->tex_detile_pack, NULL);
    WaitForThreadpoolWorkCallbacks(dev->tex_detile_work, FALSE);
}

static bool xs_finish_texture_uploads(struct xs_device *dev, struct xs_texture_upload_batch *batch)
{
    D3D12_RESOURCE_BARRIER scratch = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {batch->detile_scratch, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    UINT32 i;
    bool dump;

    for (i = 0; i < batch->current.count; ++i)
        if (batch->current.jobs[i].rows_failed)
            batch->current.jobs[i].copied = xs_pack_texture_subresource(&batch->current.jobs[i]);

    if (!batch->list)
        for (i = 0; i < batch->current.count; ++i)
        {
            const struct xs_texture_upload *job = &batch->current.jobs[i];

            if (batch->check_only)
            {
                if (!job->copied || !job->unchanged) return false;
            }
            else if (job->copied && !job->unchanged)
            {
                if (!(batch->list = xs_get_upload_list(batch->upload))) return false;
                break;
            }
        }

    dump = XS_GETENV("XS_DUMP_FRAME") && dev->dbg_present_count >= 798 && dev->dbg_present_count <= 812;
    if (batch->detile_bytes)
    {
        D3D12_GPU_VIRTUAL_ADDRESS output = ID3D12Resource_GetGPUVirtualAddress(batch->detile_scratch);
        LONG64 recorded_at = xs_ft_now();

        /* Dispatches read upload snapshots and write disjoint scratch ranges.
         * One transition makes every range visible to the ordered copies. */
        ID3D12GraphicsCommandList_SetComputeRootSignature(batch->list, dev->detile_rs);
        ID3D12GraphicsCommandList_SetPipelineState(batch->list, dev->detile_pso);
        for (i = 0; i < batch->current.count; ++i)
        {
            const struct xs_texture_upload *job = &batch->current.jobs[i];

            if (!job->gpu_detile) continue;
            ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(batch->list, 0,
                    ARRAY_SIZE(job->detile.constants), job->detile.constants, 0);
            ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(batch->list, 1, job->detile.input);
            ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(batch->list, 2, output + job->footprint.Offset);
            ID3D12GraphicsCommandList_Dispatch(batch->list, (job->detile.constants[0] + 15) / 16, (job->rows + 3) / 4, 1);
        }
        /* Preparation already counted these dispatches. Add only recording time. */
        __atomic_fetch_add(&xs_ft_ticks[XS_FT_UP_TEX_GPU], xs_ft_now() - recorded_at, __ATOMIC_RELAXED);
        ID3D12GraphicsCommandList_ResourceBarrier(batch->list, 1, &scratch);
    }
    for (i = 0; i < batch->current.count; )
        i = xs_record_texture_uploads(dev, batch, i, dump);
    if (batch->detile_bytes)
    {
        scratch.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        scratch.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ID3D12GraphicsCommandList_ResourceBarrier(batch->list, 1, &scratch);
        batch->detile_bytes = 0;
    }
    return true;
}

/* Dispatch at most one CPU pack at a time. While it runs the submitter
 * can record the preceding pack and lay out the next one. Both operations
 * stay on the original thread and all copies retain their input order. */
static bool xs_flush_texture_uploads(struct xs_device *dev, struct xs_texture_upload_batch *batch, bool last)
{
    bool pending = batch->pending.count != 0;
    bool running;

    if (pending) xs_join_texture_pack(dev);
    running = batch->current.count && xs_start_texture_pack(dev, batch);
    if (pending)
    {
        struct xs_texture_workset current = batch->current;
        bool ok;

        batch->current = batch->pending;
        ok = xs_finish_texture_uploads(dev, batch);
        batch->pending.count = 0;
        batch->current = current;
        if (!ok)
        {
            if (running) xs_join_texture_pack(dev);
            return false;
        }
    }

    batch->cpu_bytes = 0;
    if (running && !last && batch->pending.jobs)
    {
        struct xs_texture_workset spare = batch->pending;

        batch->pending = batch->current;
        batch->current = spare;
        return true;
    }
    if (running) xs_join_texture_pack(dev);
    if (batch->current.count && !xs_finish_texture_uploads(dev, batch)) return false;
    batch->current.count = 0;
    return true;
}

/* The late raw drain follows descriptor publication. It can observe a
 * different readable mip set for an image already returned by the first
 * collection. Keep its newest check, in order, and leave all references
 * with the submitter. No two CPU packs may update the same mip history. */
static void xs_plan_texture_checks(const struct xs_dirty_tex_item *texs,
        struct xs_texture_upload_status *status, UINT32 count)
{
    UINT32 i;

    for (i = 0; i < count; ++i)
    {
        UINT_PTR key = (UINT_PTR)texs[i].res >> 4;
        UINT32 slot = (key ^ (key >> 17)) % count;
        UINT32 link;

        for (link = status[slot].hash_head; link; link = status[link - 1].hash_next)
        {
            if (texs[link - 1].res != texs[i].res) continue;
            status[link - 1].superseded = true;
            break;
        }
        status[i].hash_next = status[slot].hash_head;
        status[slot].hash_head = i + 1;
    }
}

static bool xs_process_placed_textures(struct xs_upload_recording *upload,
        struct xs_dirty_tex_item *texs, UINT32 count, bool try_gpu, bool check_only, bool *recorded)
{
    struct xs_cmd_queue *q = upload->queue;
    struct xs_device *dev = q->dev;
    struct xs_texture_upload_status stack_status[256] = {0}, *status = stack_status;
    struct xs_texture_upload inline_jobs[VKD3D_TEXTURE_UPLOAD_BATCH_SIZE];
    struct xs_texture_pack_task inline_tasks[VKD3D_TEXTURE_UPLOAD_BATCH_SIZE * XS_TEXTURE_PACK_WORKERS];
    struct xs_texture_upload_batch batch = {.upload = upload, .list = upload->list,
            .current = {.jobs = inline_jobs, .tasks = inline_tasks},
            .capacity = ARRAY_SIZE(inline_jobs), .check_only = check_only};
    struct xs_texture_upload_storage *storage = dev->texture_upload_storage;
    bool grow = !storage;
    static xs_copy_texture_uploads_fn copy_uploads;
    static xs_copy_texture_upload_rows_fn copy_upload_rows;
    static xs_copy_texture_span_fn copy_span;
    static xg_copy_texture_rows_fn copy_rows;
    static xg_get_texture_band_layout_fn get_bands;
    static xg_copy_texture_band_fn copy_band;
    static INIT_ONCE copy_init = INIT_ONCE_STATIC_INIT;
    bool band_uploads;
    BOOL pending;
    UINT32 ti;
    ULONGLONG now_ms;

    if (storage)
    {
        batch.current.jobs = storage->buffers[0].jobs;
        batch.current.tasks = storage->buffers[0].tasks;
        batch.capacity = ARRAY_SIZE(storage->buffers[0].jobs);
    }

    if (count > ARRAY_SIZE(stack_status)
            && !(status = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)count * sizeof(*status))))
        return false;

    if (count > 1) xs_plan_texture_checks(texs, status, count);

    if (InitOnceBeginInitialize(&copy_init, 0, &pending, NULL) && pending)
    {
        HMODULE xg = GetModuleHandleA("xg_xs.dll");

        copy_uploads = (xs_copy_texture_uploads_fn)GetProcAddress(GetModuleHandleW(L"wined3d.dll"),
                "vkd3d_copy_texture_uploads");
        copy_upload_rows = (xs_copy_texture_upload_rows_fn)GetProcAddress(GetModuleHandleW(L"wined3d.dll"),
                "vkd3d_copy_texture_upload_rows");
        if (xg)
        {
            copy_span = (void *)GetProcAddress(xg, "XGWineCopyTextureSpan");
            copy_rows = (void *)GetProcAddress(xg, "XGWineCopyTextureRows");
            get_bands = (void *)GetProcAddress(xg, "XGWineGetTextureBandLayout");
            copy_band = (void *)GetProcAddress(xg, "XGWineCopyTextureBand");
        }
        InitOnceComplete(&copy_init, 0, NULL);
    }
    batch.copy_uploads = copy_uploads;
    batch.copy_upload_rows = copy_upload_rows;
    batch.copy_span = copy_span;
    batch.copy_rows = copy_rows;
    batch.get_bands = get_bands;
    batch.copy_band = copy_band;
    band_uploads = get_bands && copy_band && upload->type == D3D12_COMMAND_LIST_TYPE_DIRECT;
    now_ms = GetTickCount64();

    for (ti = 0; ti < count; ++ti)
    {
        struct xs_resource *res = texs[ti].res;
        struct gameos_read_range ranges[64];
        bool whole_readable = texs[ti].whole_readable;
        bool try_delta, readable_set_changed;
        D3D12_RESOURCE_DESC clean;
        UINT32 sub, first, end;

        if (status[ti].superseded || !res || !res->host_res || !res->cpu_ptr || !res->xg_comp)
            continue;
        readable_set_changed = res->uploaded_subres_mask != texs[ti].readable_mask
                || res->uploaded_subres_count != texs[ti].readable_count;
        if (check_only && readable_set_changed) goto retry;
        if (readable_set_changed)
            res->xg_upload_all_mips = false;
        try_delta = res->last_upload_checksum && !res->xg_upload_all_mips;
        end = first = res->host_base_mip;

        if (res->host_base_mip > 0 && res->host_desc.Width)
        {
            clean = res->host_desc;
        }
        else
        {
            xs_sanitize_resource_desc(&res->desc, &clean, NULL, NULL);
            if (!clean.MipLevels) clean.MipLevels = (UINT16)res->xg_mips;
        }
        if (!res->xg_host_footprints && (res->xg_sub_count > res->host_base_mip + 1
                || (res->xg_sub_count > res->host_base_mip && res->is_raw_placed && res->is_tiled && get_bands)))
            res->xg_host_footprints = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                    (res->xg_sub_count - res->host_base_mip) * sizeof(*res->xg_host_footprints));

        for (sub = first; sub < res->xg_sub_count; ++sub)
        {
            struct xs_texture_upload job = {.res = res, .status = &status[ti], .sub = sub,
                    .src_offset = res->xg_sub_off[sub], .src_size = res->xg_sub_len[sub]};
            bool small_snapshot;
            UINT64 readable, row_size;

            if (sub == end)
            {
                bool query = !xs_read_epoch_current(&texs[ti].read_epoch);
                UINT32 i;

                first = sub;
                end = min(res->xg_sub_count, sub + ARRAY_SIZE(ranges));
                for (i = first; i < end; ++i)
                {
                    UINT64 offset = res->xg_sub_off[i];
                    UINT64 size = whole_readable || i >= 64 || (texs[ti].readable_mask & (1ull << i))
                            ? res->xg_sub_len[i] : 0;

                    if (size && (offset > res->size_bytes || size > res->size_bytes - offset)) query = true;
                    ranges[i - first] = (struct gameos_read_range){(UINT_PTR)res->cpu_ptr + offset, size, size};
                }
                /* The collect already proved coverage for these mip spans.
                 * Layout changes retain the batch query and fault-guarded copies. */
                if (query) xs_query_read_ranges(ranges, end - first);
                else TRACE("Reused readable layout for %u texture subresources.\n", end - first);
            }
            if (!whole_readable && sub < 64 && !(texs[ti].readable_mask & (1ull << sub))) continue;
            if (!job.src_size) continue;
            readable = ranges[sub - first].readable;
            if (readable == ~0ull)
                readable = xs_virtual_readable_bytes_at((const BYTE *)res->cpu_ptr + job.src_offset, job.src_size);
            if (readable < job.src_size)
            {
                if (check_only) goto retry;
                if (whole_readable || sub < 64) status[ti].failed = true;
                continue;
            }

            row_size = xs_get_texture_upload_footprint(dev, &clean, &job);
            if (!job.bytes) continue;
            /* Arm before reading the backing. A remap during packing clears the arm, so
             * neither recording nor submission may recreate it for the old bytes. */
            if (sub == res->host_base_mip && !__atomic_load_n(&res->texture_upload_epoch, __ATOMIC_RELAXED))
                __atomic_store_n(&res->texture_upload_epoch, UINT64_MAX, __ATOMIC_RELEASE);
            job.defer_checksum = texs[ti].defer_checksum;
            job.linear_copy = job.defer_checksum && row_size == clean.Width && job.rows == clean.Height
                    && job.footprint.Footprint.RowPitch == res->xg_linear_plane_pitch && job.bytes <= job.src_size;

            /* Raw read-only views have no guest resource handle through
             * which a copy or render can replace these host image contents. */
            small_snapshot = job.src_size < XS_TEXTURE_SNAPSHOT_LIMIT && job.bytes < XS_TEXTURE_SNAPSHOT_LIMIT;
            if (batch.copy_span && res->is_raw_placed && res->is_tiled
                    && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
                    && !(res->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                    && res->xg_host_footprints && (job.src_size >= 65536 || res->xg_mips > 1)
                    && (small_snapshot || (band_uploads && job.src_size <= XS_TEXTURE_MAX_BANDS * XS_TEXTURE_SNAPSHOT_LIMIT)))
                job.source = &res->xg_host_footprints[sub - res->host_base_mip];
            if (job.source && readable_set_changed && job.source->bands)
            {
                job.source->bands->full_refresh = job.source->bands->suspended = false;
                job.source->bands->capture_mask = job.source->bands->last_changed = 0;
            }
            /* Capture bounded, read-only mips on their first upload so that
             * the next dirty notification can already compare against the
             * bytes actually detiled. Keep large first uploads split by row. */
            job.try_delta = job.source && small_snapshot && (try_delta || !res->uploaded_subres_count);
            job.try_bands = job.source && (try_delta || job.try_delta) && job.src_size >= 65536 && job.rows && band_uploads
                    && !job.source->no_bands && (!job.source->bands || !job.source->bands->suspended);

            /* Consume the dirty mark before any worker reads guest bytes.
             * A writer during packing can then request another upload. */
            if (!status[ti].started)
            {
                status[ti].forced = job.force_upload = __atomic_exchange_n(&res->cpu_dirty, false, __ATOMIC_ACQ_REL);
                status[ti].started = true;
            }

            /* Grow only on overflow. A failed allocation leaves both
             * inline arrays usable for the remainder of this upload. */
            if (batch.current.count == batch.capacity && grow)
            {
                grow = false;
                if ((storage = HeapAlloc(GetProcessHeap(), 0, sizeof(*storage))))
                {
                    dev->texture_upload_storage = storage;
                    memcpy(storage->buffers[0].jobs, inline_jobs, sizeof(inline_jobs));
                    batch.current.jobs = storage->buffers[0].jobs;
                    batch.current.tasks = storage->buffers[0].tasks;
                    batch.capacity = ARRAY_SIZE(storage->buffers[0].jobs);
                }
            }
            if (batch.current.count == batch.capacity)
            {
                if (storage && !check_only && !try_gpu && !batch.pending.jobs)
                {
                    batch.pending.jobs = storage->buffers[1].jobs;
                    batch.pending.tasks = storage->buffers[1].tasks;
                }
                if (!xs_flush_texture_uploads(dev, &batch, false)) goto retry;
            }
            if (check_only)
            {
                if (!job.defer_checksum && ((!job.try_delta || !job.source->captured || job.source->unsupported)
                        && (!job.try_bands || !job.source->bands || !job.source->bands->captured))) goto retry;
                batch.cpu_bytes += job.src_size;
            }
            else if (try_gpu && !sub && !res->host_base_mip && whole_readable
                    && xs_prepare_gpu_detile(q, res, job.src_offset, job.src_size, row_size, job.bytes,
                            job.rows, &job.footprint, &job.detile))
            {
                if (job.bytes > XS_GPU_DETILE_SCRATCH - batch.detile_bytes
                        && !xs_flush_texture_uploads(dev, &batch, true)) goto retry;
                job.footprint.Offset = batch.detile_bytes;
                batch.detile_bytes += (job.bytes + 511) & ~(UINT64)511;
                job.buffer = batch.detile_scratch = q->detile_scratch;
                job.gpu_detile = job.copied = true;
            }
            else
            {
                bool reserve = !((job.try_delta || job.try_bands) && job.source->captured && !job.source->unsupported);

                /* A previous pack can still be reserving changed spans from
                 * the same upload chunks. Share its reservation lock. */
                if (reserve && !(batch.pending.count ? xs_ensure_texture_upload(dev->tex_detile_pack, &job)
                        : xs_reserve_texture_upload(dev, &job)))
                {
                    status[ti].failed = true;
                    break;
                }
                batch.cpu_bytes += job.linear_copy ? job.src_size : job.bytes;
            }
            batch.current.jobs[batch.current.count++] = job;
        }
    }
    if (!xs_flush_texture_uploads(dev, &batch, true)) goto retry;
    xs_texture_upload_target(&batch, NULL);

    for (ti = 0; ti < count; ++ti)
    {
        struct xs_resource *res = texs[ti].res;

        /* A submission can contain a mix of successful, guarded and failed images.
         * Only a copied base (or a byte-identical resident base) proves visibility. */
        texs[ti].publish_epoch = status[ti].base_ready && !status[ti].failed;
        if (status[ti].failed)
            xs_device_retry_placed_textures(dev, &texs[ti], 1);
        else if (status[ti].refreshed)
        {
            /* A texture that keeps changing every eligible mip gets the
             * direct pack path until its readable mip set changes. */
            if (status[ti].compared && !status[ti].unchanged) res->xg_upload_all_mips = true;
            res->last_upload_checksum = texs[ti].defer_checksum ? status[ti].checksum : texs[ti].csum;
            /* The full digest belongs to the same upload as the sample.
             * An intervening ordinary upload can change unsampled bytes. */
            res->last_full_checksum = texs[ti].full_checksum;
            if (texs[ti].defer_checksum)
                __atomic_store_n(&res->texture_upload_probe, texs[ti].upload_probe, __ATOMIC_RELAXED);
            res->uploaded_subres_mask = texs[ti].readable_mask;
            res->uploaded_subres_count = texs[ti].readable_count;
            res->last_scan_ms = now_ms;
            res->last_change_ms = now_ms;
        }
    }

    *recorded |= batch.recorded;
    if (status != stack_status) HeapFree(GetProcessHeap(), 0, status);
    return true;

retry:
    for (ti = 0; ti < count; ++ti)
        if (status[ti].forced) xs_resource_mark_cpu_dirty(texs[ti].res);
    if (status != stack_status) HeapFree(GetProcessHeap(), 0, status);
    return false;
}

bool xs_device_upload_placed_textures(struct xs_upload_recording *upload,
        struct xs_dirty_tex_item *texs, UINT32 count, bool *recorded)
{
    const char *gpu_option = XS_GETENV("XS_GPU_DETILE");
    bool try_gpu = gpu_option && !strcmp(gpu_option, "1");

    if (!upload->list && !xs_upload_slot_ready(upload))
    {
        /* A busy slot is irrelevant if every selected mip is already
         * current. Any required copy reads guest memory again after the wait. */
        if (!try_gpu && xs_process_placed_textures(upload, texs, count, false, true, recorded)) return true;
        if (!xs_get_upload_list(upload)) return false;
    }
    return xs_process_placed_textures(upload, texs, count, try_gpu, false, recorded);
}

void xs_device_retry_placed_textures(struct xs_device *dev, const struct xs_dirty_tex_item *texs, UINT32 count)
{
    UINT32 i;

    if (!count) return;
    xs_dev_lock_enter(&dev->lock);
    for (i = 0; i < count; ++i)
    {
        struct xs_resource *res = texs[i].res;
        UINT32 sub;
        if (!res) continue;
        res->last_full_checksum = 0;
        if (res->xg_host_footprints)
            for (sub = res->host_base_mip; sub < res->xg_sub_count; ++sub)
            {
                struct xs_texture_footprint *source = &res->xg_host_footprints[sub - res->host_base_mip];

                source->captured = false;
                if (source->bands)
                    source->bands->captured = source->bands->full_refresh = source->bands->suspended = false;
            }
        xs_resource_mark_cpu_dirty(res);
        if (res->is_raw_placed) xs_raw_enqueue_dirty_locked(dev, res);
    }
    LeaveCriticalSection(&dev->lock);
}

void xs_texture_publish_epoch(const struct xs_dirty_tex_item *tex, UINT64 epoch)
{
    if (tex->publish_epoch && epoch)
        __atomic_compare_exchange_n(&tex->res->texture_upload_epoch, &(UINT64){UINT64_MAX}, epoch,
                false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

void xs_device_release_dirty_tex_refs(const struct xs_dirty_tex_item *texs, UINT32 count)
{
    UINT32 i;
    for (i = 0; i < count; ++i)
    {
        if (texs[i].res)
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
#define XS_POOL_SCAN_LIMIT     64u

C_ASSERT(XS_POOL_LARGE_ALIGNMENT == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);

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
    xs_dev_lock_enter(&dev->lock);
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

/* A successful DEFAULT allocation can be backed by system memory after
 * a failed device-local allocation. Keep the requested policy on UMA and
 * on backends without a physical memory query. */
static bool xs_host_in_sysmem(ID3D12Heap *heap, ID3D12Resource *resource, bool requested)
{
    static D3D12_MEMORY_POOL (CDECL *get_pool)(ID3D12Heap *, ID3D12Resource *);
    static INIT_ONCE init = INIT_ONCE_STATIC_INIT;
    D3D12_MEMORY_POOL pool;
    BOOL pending;

    if (!InitOnceBeginInitialize(&init, 0, &pending, NULL)) return requested;
    if (pending)
    {
        HMODULE module = GetModuleHandleW(L"wined3d.dll");

        if (module) get_pool = (void *)GetProcAddress(module, "vkd3d_get_memory_pool");
        InitOnceComplete(&init, 0, NULL);
    }
    if (!get_pool || (pool = get_pool(heap, resource)) == D3D12_MEMORY_POOL_UNKNOWN) return requested;
    return pool == D3D12_MEMORY_POOL_L0;
}

/* Reuse local capacity before a spilled DEFAULT heap, then explicit L0.
 * A spilled DEFAULT heap still accepts compact bindings. Upload blocks
 * have their own pools and remain in allocation order. */
enum xs_pool_class
{
    XS_POOL_LOCAL,
    XS_POOL_SPILLED,
    XS_POOL_OTHER,
    XS_POOL_CLASS_COUNT,
};

static enum xs_pool_class xs_pool_class(const struct xs_pool_block *blk)
{
    if (!blk->default_heap) return XS_POOL_OTHER;
    return blk->sysmem ? XS_POOL_SPILLED : XS_POOL_LOCAL;
}

static struct xs_pool_fit *xs_pool_class_fits(struct xs_pool_fit *fits, UINT32 capacity, enum xs_pool_class kind)
{
    return fits ? fits + (SIZE_T)kind * 2 * capacity : NULL;
}

static struct xs_pool_fit xs_pool_block_fit(const struct xs_pool_block *block)
{
    struct xs_pool_fit fit = {0};
    UINT32 i;

    for (i = 0; i < block->free_count; ++i)
        fit = xs_pool_combine_fits(fit, xs_pool_range_fit(block->free_ranges[i].off, block->free_ranges[i].size));
    return fit;
}

/* pool_lock held. The index is optional if its allocation fails. */
static struct xs_pool_fit *xs_pool_rebuild_fits(const struct xs_mem_pool *pool, struct xs_pool_fit *old)
{
    struct xs_pool_fit *fits = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
            (SIZE_T)pool->block_cap * 2 * XS_POOL_CLASS_COUNT * sizeof(*fits));
    UINT32 i;

    if (fits)
        for (i = 0; i < pool->block_count; ++i)
        {
            const struct xs_pool_block *blk = &pool->blocks[i];

            xs_pool_set_fit(xs_pool_class_fits(fits, pool->block_cap, xs_pool_class(blk)),
                    pool->block_cap, i, xs_pool_block_fit(blk));
        }
    if (old) HeapFree(GetProcessHeap(), 0, old);
    return fits;
}

static void xs_pool_free_slice(struct xs_device *dev, UINT8 pool_idx, UINT32 blk_idx,
        UINT64 off, UINT64 size)
{
    struct xs_mem_pool *pool;
    struct xs_pool_block *blk;
    struct xs_pool_fit *fits;
    ID3D12Heap *heap_to_release = NULL;
    ID3D12Resource *buffer_to_release = NULL;
    bool returned = true;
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
    fits = xs_pool_class_fits(dev->pool_fits[pool_idx], pool->block_cap, xs_pool_class(blk));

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
            --i;
        }
        else if (merge_prev)
        {
            blk->free_ranges[--i].size += size;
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
            else returned = false;
        }
    }

    if (blk->used >= size) blk->used -= size;
    else blk->used = 0;
    if (pool->live_bytes >= size) pool->live_bytes -= size;
    else pool->live_bytes = 0;

    if (blk->used == 0)
    {
        UINT32 empty_cnt = 0, keep_empty = (pool_idx == 0u && !blk->sysmem) ? 4u : 2u, k;
        for (k = 0; k < pool->block_count; ++k)
            if (pool->blocks[k].heap && pool->blocks[k].used == 0 && pool->blocks[k].sysmem == blk->sysmem)
                empty_cnt++;
        if (empty_cnt > keep_empty)
        {
            heap_to_release = blk->heap;
            buffer_to_release = blk->srv_buffer;
            blk->srv_buffer = NULL;
            if (!blk->sysmem)
            {
                if (pool_idx == XS_MEM_POOL_RAW_SRV) dev->local_raw_pool_bytes -= blk->size;
                else InterlockedAdd64(&dev->vram_placed_bytes, -(LONG64)blk->size);
            }
            blk->sysmem = false;
            blk->default_heap = false;
            blk->heap = NULL;
            if (blk->free_ranges) HeapFree(GetProcessHeap(), 0, blk->free_ranges);
            blk->free_ranges = NULL;
            blk->free_count = 0;
            blk->free_cap = 0;
        }
    }
    if (fits)
    {
        if (!blk->heap)
            xs_pool_set_fit(fits, pool->block_cap, blk_idx, (struct xs_pool_fit){0});
        else if (returned)
        {
            const struct xs_pool_range *range = &blk->free_ranges[i];
            struct xs_pool_fit fit = xs_pool_range_fit(range->off, range->size);

            xs_pool_set_fit(fits, pool->block_cap, blk_idx,
                    xs_pool_combine_fits(fits[pool->block_cap + blk_idx], fit));
        }
    }
    LeaveCriticalSection(&dev->pool_lock);

    /* Retire detached 64 MiB pool blocks through the fenced retire queue so an
     * unbind never races in-flight submissions or a concurrently replaced view. */
    if (buffer_to_release) xs_device_retire_host_res(dev, buffer_to_release);
    if (heap_to_release)
        xs_device_retire_host_object(dev, (IUnknown *)heap_to_release);
}

static void xs_pool_heap_desc(const struct xs_mem_pool *pool, bool upload, bool spill, D3D12_HEAP_DESC *hd)
{
    memset(hd, 0, sizeof(*hd));
    hd->SizeInBytes = XS_POOL_BLOCK_SIZE;
    hd->Properties.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : spill ? D3D12_HEAP_TYPE_CUSTOM : D3D12_HEAP_TYPE_DEFAULT;
    if (spill)
    {
        hd->Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
        hd->Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    }
    hd->Properties.CreationNodeMask = 1;
    hd->Properties.VisibleNodeMask = 1;
    hd->Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    hd->Flags = pool->heap_flags;
}

/* Creating a non-local heap can serialize even unrelated queue submissions.
 * Allow moving this cost to device creation. Keep empty heaps out of the
 * fit index until normal growth actually requires an explicit L0 block. */
static UINT xs_spill_reserve_count(const char *name)
{
    const char *option = getenv(name);
    char *end;
    UINT mb;

    if (!option || *option < '0' || *option > '9') return 0;
    mb = strtoul(option, &end, 10);
    if (*end || mb > 16384) return 0;
    return ((UINT64)mb << 20) / XS_POOL_BLOCK_SIZE;
}

static void xs_reserve_spill_pool(struct xs_device *dev, UINT idx, UINT count)
{
    struct xs_spill_reserve *reserve = &dev->spill[idx];
    D3D12_HEAP_DESC hd;
    ID3D12Heap *heap;

    if (!count || !(reserve->heaps = HeapAlloc(GetProcessHeap(), 0, count * sizeof(*reserve->heaps))))
        return;

    xs_pool_heap_desc(&dev->mem_pools[idx], false, true, &hd);
    while (reserve->count < count)
    {
        if (FAILED(xs_dbg_ch(__LINE__, dev, &hd, &IID_ID3D12Heap, (void **)&heap)) || !heap) break;
        if (!xs_host_in_sysmem(heap, NULL, true))
        {
            ID3D12Heap_Release(heap);
            break;
        }
        reserve->heaps[reserve->count++] = heap;
    }
    WARN("Reserved %I64u MiB of L0 %s heaps.\n",
            reserve->count * (XS_POOL_BLOCK_SIZE >> 20), idx ? "buffer" : "texture");
}

void xs_device_reserve_spill_heaps(struct xs_device *dev)
{
    UINT textures = xs_spill_reserve_count("XS_SPILL_HEAP_RESERVE_MB");
    UINT buffers = xs_spill_reserve_count("XS_SPILL_BUFFER_RESERVE_MB");
    MEMORYSTATUSEX status = {sizeof(status)};
    UINT cap;

    if (!(textures || buffers) || !GlobalMemoryStatusEx(&status)) return;
    /* Different D3D12 heap flags, one physical memory budget. */
    cap = min(16ull << 30, status.ullAvailPhys / 4) / XS_POOL_BLOCK_SIZE;
    xs_reserve_spill_pool(dev, 0, min(textures, cap));
    xs_reserve_spill_pool(dev, 1, min(buffers, cap - dev->spill[0].count));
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
            if (pool->blocks[bi].srv_buffer) ID3D12Resource_Release(pool->blocks[bi].srv_buffer);
            if (pool->blocks[bi].heap) ID3D12Heap_Release(pool->blocks[bi].heap);
            if (pool->blocks[bi].free_ranges) HeapFree(GetProcessHeap(), 0, pool->blocks[bi].free_ranges);
        }
        if (pool->blocks) HeapFree(GetProcessHeap(), 0, pool->blocks);
        if (dev->pool_fits[pi]) HeapFree(GetProcessHeap(), 0, dev->pool_fits[pi]);
        dev->pool_fits[pi] = NULL;
        pool->blocks = NULL;
        pool->block_count = 0;
        pool->block_cap = 0;
        pool->live_bytes = 0;
    }
    LeaveCriticalSection(&dev->pool_lock);
    for (pi = 0; pi < XS_MEM_POOL_COUNT; ++pi)
    {
        struct xs_spill_reserve *reserve = &dev->spill[pi];
        while (reserve->count)
            ID3D12Heap_Release(reserve->heaps[--reserve->count]);
        if (reserve->heaps) HeapFree(GetProcessHeap(), 0, reserve->heaps);
        reserve->heaps = NULL;
    }
    /* device teardown: the sync pass's list of watched buffers goes with the resources */
    if (dev->wbuf_cache) HeapFree(GetProcessHeap(), 0, dev->wbuf_cache);
    dev->wbuf_cache = NULL;
    xs_free_watch_plan(dev->watch_plan);
    dev->watch_plan = NULL;
    dev->wbuf_count = dev->wbuf_cap = 0;
}

/* pool_lock held. Prefer the earliest fitting block and range in this class. */
static ID3D12Heap *xs_pool_take_class_locked(struct xs_mem_pool *pool, struct xs_pool_fit *fits,
        enum xs_pool_class kind, UINT64 size, UINT64 align, UINT32 *block, UINT64 *offset)
{
    UINT32 bi, ri;

    for (bi = 0; bi < pool->block_count; ++bi)
    {
        struct xs_pool_block *blk;

        if (fits && (bi = xs_pool_find_fit(fits, pool->block_cap, bi, size, align)) >= pool->block_count)
            break;
        blk = &pool->blocks[bi];
        if (!blk->heap || xs_pool_class(blk) != kind || blk->size - blk->used < size) continue;
        for (ri = 0; ri < blk->free_count; ++ri)
        {
            UINT64 r0 = blk->free_ranges[ri].off;
            UINT64 r1 = r0 + blk->free_ranges[ri].size;
            UINT64 a0 = (r0 + align - 1ull) & ~(align - 1ull);
            if (a0 + size <= r1)
            {
                UINT64 pre = a0 - r0;
                UINT64 suf = r1 - (a0 + size);
                struct xs_pool_fit consumed = xs_pool_range_fit(r0, r1 - r0);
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
                if (fits)
                {
                    const struct xs_pool_fit *old = &fits[pool->block_cap + bi];

                    if (consumed.bytes[XS_POOL_FIT_ANY] == old->bytes[XS_POOL_FIT_ANY]
                            || (consumed.bytes[XS_POOL_FIT_ALIGNED]
                            && consumed.bytes[XS_POOL_FIT_ALIGNED] == old->bytes[XS_POOL_FIT_ALIGNED]))
                        xs_pool_set_fit(fits, pool->block_cap, bi, xs_pool_block_fit(blk));
                }
                blk->used += size;
                pool->live_bytes += size;
                pool->total_allocs++;
                *block = bi;
                *offset = a0;
                ID3D12Heap_AddRef(blk->heap);
                return blk->heap;
            }
        }
    }
    return NULL;
}

static ID3D12Heap *xs_pool_take_slice_locked(struct xs_device *dev, UINT8 pool_idx,
        UINT64 size, UINT64 align, enum xs_pool_class last, UINT32 *block, UINT64 *offset, bool *sysmem)
{
    struct xs_mem_pool *pool = &dev->mem_pools[pool_idx];
    enum xs_pool_class kind;
    ID3D12Heap *heap;

    for (kind = pool_idx >= XS_MEM_POOL_UPLOAD ? XS_POOL_OTHER : XS_POOL_LOCAL; kind <= last; ++kind)
    {
        struct xs_pool_fit *fits = xs_pool_class_fits(dev->pool_fits[pool_idx], pool->block_cap, kind);

        if ((heap = xs_pool_take_class_locked(pool, fits, kind, size, align, block, offset)))
        {
            *sysmem = pool->blocks[*block].sysmem;
            return heap;
        }
    }
    return NULL;
}

enum xs_pool_allocation
{
    XS_POOL_DEFAULT,
    XS_POOL_UPLOAD, /* CPU-mapped buffers share the host mapping of their heap. */
    XS_POOL_REUSE_LOCAL,
};

struct xs_compact_buffer
{
    ID3D12Resource *resource;
    D3D12_RESOURCE_ALLOCATION_INFO info;
    HRESULT (CDECL *bind)(ID3D12Resource *, ID3D12Heap *, UINT64, UINT64);
};

/* Sampled images can fill the local budget before the GPU-written buffer
 * pool reaches steady state. Reserve only the shortfall on new image
 * blocks. Existing local slices remain eligible in both pools. Count the
 * actual backing, including driver fallback, under pool_lock. */
static UINT64 xs_pool_growth_budget_locked(struct xs_device *dev, UINT pool_idx, UINT64 budget)
{
    const struct xs_mem_pool *buffers = &dev->mem_pools[1];
    const char *option = XS_GETENV("XS_LOCAL_BUFFER_POOL_MB");
    UINT64 target, local = 0;
    UINT i;

    if (pool_idx || !option || *option < '0' || *option > '9') return budget;
    target = min((UINT64)strtoul(option, NULL, 10) << 20, budget);
    for (i = 0; i < buffers->block_count && local < target; ++i)
        if (buffers->blocks[i].heap && !buffers->blocks[i].sysmem)
            local += buffers->blocks[i].size;
    return budget - (local < target ? target - local : 0);
}

static HRESULT xs_pool_alloc_placed(struct xs_device *dev, struct xs_resource *r,
        const D3D12_RESOURCE_DESC *clean, D3D12_RESOURCE_STATES init_state,
        const D3D12_CLEAR_VALUE *cv_ptr, enum xs_pool_allocation allocation, const struct xs_compact_buffer *compact)
{
    const bool upload = allocation == XS_POOL_UPLOAD;
    const bool reuse_local = allocation == XS_POOL_REUSE_LOCAL;
    const enum xs_pool_class last = reuse_local ? XS_POOL_LOCAL : compact ? XS_POOL_SPILLED : XS_POOL_OTHER;
    D3D12_RESOURCE_DESC placed_desc;
    D3D12_RESOURCE_ALLOCATION_INFO info;
    struct xs_mem_pool *pool;
    struct xs_pool_fit *fits;
    ID3D12Heap *heap;
    UINT8 pool_idx;
    UINT32 blk_idx = 0, bi;
    UINT64 max_alloc, align, size, aligned_off = 0;
    bool stats_due = false, sysmem;
    HRESULT hr;

    if (!dev || !dev->host_dev || !r || !clean) return E_INVALIDARG;

    if (upload)
    {
        if (clean->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return E_NOINTERFACE;
        pool_idx = r->is_raw_placed ? XS_MEM_POOL_RAW_SRV : XS_MEM_POOL_UPLOAD;
        max_alloc = XS_POOL_MAX_BUF_ALLOC;
        if (clean->Width > max_alloc) return E_NOINTERFACE;
    }
    else if (clean->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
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
    if (compact)
        info = compact->info;
    else if (pool_idx == XS_MEM_POOL_RAW_SRV)
    {
        info.Alignment = 256;
        info.SizeInBytes = (clean->Width + 255) & ~255ull;
        placed_desc.Width = XS_POOL_BLOCK_SIZE;
    }
    else if (pool_idx == 0u && placed_desc.SampleDesc.Count <= 1u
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
    heap = xs_pool_take_slice_locked(dev, pool_idx, size, align, last, &blk_idx, &aligned_off, &sysmem);
    LeaveCriticalSection(&dev->pool_lock);

    if (!heap)
    {
        D3D12_HEAP_DESC hd;
        ID3D12Heap *new_heap = NULL;
        UINT64 budget;
        bool spill, reserved, local_raw = false;

        if (reuse_local) return E_NOINTERFACE;
        budget = upload ? 0 : xs_vram_budget();

        /* Sleep outside pool_lock. While this thread grows the pool, other
         * callers can still take or return slices in existing blocks. */
        AcquireSRWLockExclusive(&dev->pool_growth[pool_idx]);
        EnterCriticalSection(&dev->pool_lock);
        heap = xs_pool_take_slice_locked(dev, pool_idx, size, align, last, &blk_idx, &aligned_off, &sysmem);
        if (!heap && !upload) budget = xs_pool_growth_budget_locked(dev, pool_idx, budget);
        LeaveCriticalSection(&dev->pool_lock);
        if (heap) goto growth_done;

        /* Pool blocks count against the video-memory budget like every other title resource: past it a new
         * block is created in system memory (lazily created textures of raw views all come through here and
         * used to fill the card to the last byte). */
        spill = !upload && (UINT64)dev->vram_placed_bytes + XS_POOL_BLOCK_SIZE > budget;
        if (spill && compact)
        {
            hr = E_NOINTERFACE;
            goto growth_done;
        }
        xs_pool_heap_desc(pool, upload, spill, &hd);

        if (pool_idx == XS_MEM_POOL_RAW_SRV)
        {
            const char *option = XS_GETENV("XS_LOCAL_RAW_SRV_MB");
            UINT64 limit = option ? (UINT64)min(strtoul(option, NULL, 10), 4096u) << 20 : 0;
            if (limit >= XS_POOL_BLOCK_SIZE)
            {
                D3D12_HEAP_DESC local = hd;
                EnterCriticalSection(&dev->pool_lock);
                if (dev->local_raw_pool_bytes + XS_POOL_BLOCK_SIZE <= limit)
                {
                    dev->local_raw_pool_bytes += XS_POOL_BLOCK_SIZE;
                    local_raw = true;
                }
                LeaveCriticalSection(&dev->pool_lock);
                if (local_raw)
                {
                    local.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
                    local.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
                    local.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L1;
                    if (FAILED(xs_dbg_ch(__LINE__, dev, &local, &IID_ID3D12Heap, (void **)&new_heap)))
                    {
                        EnterCriticalSection(&dev->pool_lock);
                        dev->local_raw_pool_bytes -= XS_POOL_BLOCK_SIZE;
                        LeaveCriticalSection(&dev->pool_lock);
                        local_raw = false;
                    }
                }
            }
        }
        /* Borrow under pool_growth[pool_idx]. Transfer ownership only on publication,
         * so a newly retired slice or metadata allocation failure costs nothing. */
        reserved = spill && dev->spill[pool_idx].count;
        if (reserved) new_heap = dev->spill[pool_idx].heaps[dev->spill[pool_idx].count - 1];
        hr = local_raw || reserved ? S_OK : xs_dbg_ch(__LINE__, dev, &hd, &IID_ID3D12Heap, (void **)&new_heap);
        if (SUCCEEDED(hr) && new_heap)
            sysmem = upload ? !local_raw : xs_host_in_sysmem(new_heap, NULL, spill);

        EnterCriticalSection(&dev->pool_lock);
        /* A retired slice may have become usable during heap creation. */
        heap = xs_pool_take_slice_locked(dev, pool_idx, size, align, last, &blk_idx, &aligned_off, &sysmem);
        if (heap || FAILED(hr) || !new_heap)
        {
            if (local_raw) dev->local_raw_pool_bytes -= XS_POOL_BLOCK_SIZE;
            LeaveCriticalSection(&dev->pool_lock);
            if (new_heap && !reserved) ID3D12Heap_Release(new_heap);
            goto growth_done;
        }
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
                    if (local_raw) dev->local_raw_pool_bytes -= XS_POOL_BLOCK_SIZE;
                    LeaveCriticalSection(&dev->pool_lock);
                    if (!reserved) ID3D12Heap_Release(new_heap);
                    hr = E_OUTOFMEMORY;
                    goto growth_done;
                }
                pool->blocks = nb;
                pool->block_cap = nc;
                /* Scanning small block tables costs less than maintaining the tree. */
                if (nc > XS_POOL_SCAN_LIMIT)
                    dev->pool_fits[pool_idx] = xs_pool_rebuild_fits(pool, dev->pool_fits[pool_idx]);
            }
            pool->block_count++;
        }
        {
            struct xs_pool_block *blk = &pool->blocks[blk_idx];
            UINT32 live_blocks = 0;
            if (reserved) --dev->spill[pool_idx].count;
            blk->heap = new_heap;
            blk->sysmem = sysmem;
            blk->default_heap = hd.Properties.Type == D3D12_HEAP_TYPE_DEFAULT;
            if (!upload && !sysmem)
                InterlockedAdd64(&dev->vram_placed_bytes, (LONG64)XS_POOL_BLOCK_SIZE);
            else if (!upload)
            {
                static LONG n_sys;
                LONG n = InterlockedIncrement(&n_sys);
                if (n <= 3 || !(n & (n - 1)))
                    WARN("MEM_POOL[%u] block #%ld in system memory (%s, budget %I64u MiB)\n",
                            (UINT)pool_idx, (long)n, spill ? "budget reached" : "DEFAULT fallback",
                            xs_vram_budget() >> 20);
            }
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
            if ((fits = xs_pool_class_fits(dev->pool_fits[pool_idx], pool->block_cap, xs_pool_class(blk))))
                xs_pool_set_fit(fits, pool->block_cap, blk_idx, xs_pool_block_fit(blk));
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
            if (local_raw)
                WARN("Raw shader resource pool has %I64u MiB of CPU-mapped device-local memory.\n",
                        dev->local_raw_pool_bytes >> 20);
            if ((live_blocks % 32u) == 0u) stats_due = true;
        }
        LeaveCriticalSection(&dev->pool_lock);

growth_done:
        ReleaseSRWLockExclusive(&dev->pool_growth[pool_idx]);
        if (!heap) return FAILED(hr) ? hr : E_FAIL;
        if (stats_due) xs_va_overlap_stats(dev);
    }

    if (compact)
    {
        hr = compact->bind(compact->resource, heap, aligned_off, size);
        if (SUCCEEDED(hr)) r->host_res = compact->resource;
    }
    else if (pool_idx == XS_MEM_POOL_RAW_SRV)
    {
        struct xs_pool_block *blk;
        EnterCriticalSection(&dev->pool_lock);
        blk = &pool->blocks[blk_idx];
        hr = S_OK;
        if (!blk->srv_buffer)
            hr = ID3D12Device2_CreatePlacedResource(dev->host_dev, heap, 0, &placed_desc,
                    init_state, NULL, &IID_ID3D12Resource, (void **)&blk->srv_buffer);
        if (SUCCEEDED(hr))
        {
            r->host_res = blk->srv_buffer;
            ID3D12Resource_AddRef(r->host_res);
        }
        LeaveCriticalSection(&dev->pool_lock);
    }
    else hr = ID3D12Device2_CreatePlacedResource(dev->host_dev, heap, aligned_off, &placed_desc,
            init_state, cv_ptr, &IID_ID3D12Resource, (void **)&r->host_res);
    ID3D12Heap_Release(heap);
    if (FAILED(hr) || !r->host_res)
    {
        xs_pool_free_slice(dev, pool_idx, blk_idx, aligned_off, size);
        return FAILED(hr) ? hr : E_FAIL;
    }

    r->host_is_pooled = true;
    r->host_in_sysmem = sysmem;
    r->host_pool_idx = pool_idx;
    r->host_pool_block = blk_idx;
    r->host_pool_off = aligned_off;
    r->host_pool_size = size;
    return S_OK;
}

static bool xs_retired_in_order(const struct xs_retired_host_res *prev, const struct xs_retired_host_res *next)
{
    return prev->swept_raw == next->swept_raw
            && prev->retire_ms <= next->retire_ms
            && prev->retire_frame <= next->retire_frame;
}

static void xs_device_defer_release_host_ex(struct xs_device *dev, ID3D12Resource *res, IUnknown *obj, bool unmap,
        bool is_pooled, bool swept_raw, UINT8 pool_idx, UINT32 pool_block, UINT64 pool_off, UINT64 pool_size,
        struct xs_sparse_view *sparse)
{
    struct xs_retired_host_res *entry, *arr;
    UINT32 nc, tail;

    if (!res && !obj) return;
    if (!dev)
    {
        if (res && unmap) ID3D12Resource_Unmap(res, 0, NULL);
        if (res) ID3D12Resource_Release(res);
        if (obj) IUnknown_Release(obj);
        return;
    }

    xs_dev_lock_enter(&dev->lock);
    tail = dev->retired_first + dev->retired_count;
    if (tail == dev->retired_cap)
    {
        /* Compact once enough front space is free to amortize moving the survivors. */
        arr = NULL;
        if (!dev->retired_first || dev->retired_first < dev->retired_cap / 2)
        {
            nc = dev->retired_cap ? dev->retired_cap * 2u : 128u;
            arr = dev->retired_res
                    ? HeapReAlloc(GetProcessHeap(), 0, dev->retired_res, nc * sizeof(*arr))
                    : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*arr));
            if (arr)
            {
                dev->retired_res = arr;
                dev->retired_cap = nc;
            }
        }
        if (!arr && dev->retired_first)
        {
            memmove(dev->retired_res, dev->retired_res + dev->retired_first, dev->retired_count * sizeof(*arr));
            dev->retired_first = 0;
            tail = dev->retired_count;
        }
        if (tail == dev->retired_cap)
        {
            LeaveCriticalSection(&dev->lock);
            if (sparse) return; /* XS still owns the detached view until device teardown. */
            /* Out of memory for the queue: keep a pipeline alive (a leak) rather than free code the GPU runs. */
            if (obj) return;
            if (unmap) ID3D12Resource_Unmap(res, 0, NULL);
            ID3D12Resource_Release(res);
            if (is_pooled) xs_pool_free_slice(dev, pool_idx, pool_block, pool_off, pool_size);
            return;
        }
    }
    entry = &dev->retired_res[tail];
    *entry = (struct xs_retired_host_res){.res = res, .obj = obj, .sparse = sparse,
            .unmap = unmap, .is_pooled = is_pooled, .swept_raw = swept_raw, .pool_idx = pool_idx, .pool_block = pool_block,
            .pool_off = pool_off, .pool_size = pool_size, .retire_ms = GetTickCount64(),
            .retire_frame = dev->dbg_present_count, .retire_epoch = __atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE)};
    if (dev->retired_count && !xs_retired_in_order(entry - 1, entry))
        dev->retired_unordered = true;
    dev->retired_count++;
    LeaveCriticalSection(&dev->lock);
}

static void xs_device_defer_release_host_res_ex(struct xs_device *dev, ID3D12Resource *res, bool unmap,
        bool is_pooled, bool swept_raw, UINT8 pool_idx, UINT32 pool_block, UINT64 pool_off, UINT64 pool_size,
        struct xs_sparse_view *sparse)
{
    if (!res) return;
    xs_device_defer_release_host_ex(dev, res, NULL, unmap, is_pooled, swept_raw, pool_idx, pool_block, pool_off, pool_size,
            sparse);
}

static void xs_device_defer_release_host_res(struct xs_device *dev, ID3D12Resource *res, bool unmap)
{
    xs_device_defer_release_host_res_ex(dev, res, unmap, false, false, 0, 0, 0, 0, NULL);
}

void xs_device_retire_host_res(struct xs_device *dev, ID3D12Resource *res)
{
    xs_device_defer_release_host_res(dev, res, false);
}

/* vkd3d destroys a VkPipeline as soon as its last reference goes, and the driver then unmaps its code and constant
 * banks. Guest work can still reach the host queue after the title releases a pipeline on its own timeline (held
 * pieces, re-executed lists), and a draw or dispatch using freed code faults the GPU's constant/instruction
 * cache (Xid 31 FAULT_PDE, GPCCLIENT_GCC, at a driver-internal VA). Release host pipelines like host resources:
 * after the GPU has completed everything submitted before the release, plus the retire grace. */
void xs_device_retire_host_object(struct xs_device *dev, IUnknown *obj)
{
    xs_device_defer_release_host_ex(dev, NULL, obj, false, false, false, 0, 0, 0, 0, NULL);
}

static bool xs_retired_settled(const struct xs_retired_host_res *entry, ULONGLONG now_ms,
        UINT64 now_frame, UINT64 grace_frames)
{
    if (entry->armed || entry->retire_serial) return true;
    if (entry->swept_raw)
        /* RAW_SWEEP already verified 0 descriptor references in all heaps across two sweeps.
         * Release after the GPU finishes all prior submissions plus a 2 s / 32-frame safety margin. */
        return now_ms >= entry->retire_ms && now_ms - entry->retire_ms >= 2000
                && now_frame >= entry->retire_frame + 32;
    /* A 15 s cap on the frame grace keeps slow presents from exhausting video memory. */
    return now_ms >= entry->retire_ms && now_ms - entry->retire_ms >= 3000
            && (now_frame >= entry->retire_frame + grace_frames || now_ms - entry->retire_ms >= 15000);
}

static void xs_retire_snapshot(struct xs_device *dev, struct xs_retire_window *window)
{
    struct xs_submission_ticket *ticket;

    AcquireSRWLockShared(&dev->ticket_lock);
    window->handed_off = window->serial = dev->ticket_serial;
    for (ticket = dev->tickets; ticket; ticket = ticket->next)
        if (ticket->serial <= window->handed_off) window->handed_off = ticket->serial - 1;
    window->submitted = __atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE);
    ReleaseSRWLockShared(&dev->ticket_lock);
    window->completed = xs_device_gpu_safe_epoch(dev);
}

/* A release-time fence misses work that reaches the queue through an old
 * binding during the grace period. Freeze the CPU cutoff once, let those
 * handoffs finish, then freeze the GPU cutoff. Never wait for newer work
 * on every present or a continuously busy queue would prevent retirement. */
static bool xs_retired_due(struct xs_retired_host_res *entry, struct xs_retire_window *window)
{
    if (!entry->armed)
    {
        if (!entry->retire_serial)
        {
            entry->retire_serial = window->serial;
            if (entry->retire_epoch <= window->completed && entry->retire_serial > window->handed_off)
                ++window->delayed_cpu;
        }
        if (entry->retire_serial > window->handed_off) return false;
        if (entry->retire_epoch <= window->completed && window->submitted > window->completed)
            ++window->delayed_gpu;
        entry->retire_epoch = max(entry->retire_epoch, window->submitted);
        entry->armed = true;
    }
    return entry->retire_epoch <= window->completed;
}

void xs_device_drain_retired_resources(struct xs_device *dev, bool force_all)
{
    struct xs_retire_window window = {0};
    struct xs_retired_host_res stack_due[64];
    struct xs_retired_host_res *due = stack_due, *allocated = NULL, *entries;
    UINT32 due_cap = ARRAY_SIZE(stack_due), due_cnt = 0;
    UINT32 i, keep = 0;
    ULONGLONG now_ms;
    UINT64 now_frame;
    static UINT64 grace_frames = ~0ull;
    if (!dev) return;
    now_ms = force_all ? 0 : GetTickCount64();
    /* Free host memory only after the GPU has completed everything submitted before the title released the
     * resource AND a grace period: Scarlett keeps freed memory mapped, so stale descriptors left in heaps merely
     * read old data there, whereas a destroyed VkBuffer/VkImage faults the GPU (MMU / Xid 31). */
    if (grace_frames == ~0ull) { const char *e = XS_GETENV("XS_RELEASE_FRAMES"); grace_frames = (e && *e) ? strtoull(e, NULL, 0) : 240; }
    now_frame = dev->dbg_present_count;
    if (!force_all)
    {
        xs_retire_snapshot(dev, &window);
        xs_rt_retire(dev, &window);
    }

    xs_dev_lock_enter(&dev->lock);
    if (!dev->retired_res)
    {
        LeaveCriticalSection(&dev->lock);
        return;
    }
    entries = dev->retired_res + dev->retired_first;
    if (force_all)
    {
        allocated = dev->retired_res;
        due = entries;
        due_cnt = dev->retired_count;
        dev->retired_res = NULL;
        dev->retired_first = dev->retired_count = dev->retired_cap = 0;
    }
    else if (dev->retired_count && !dev->retired_unordered
            && entries[dev->retired_count - 1].retire_frame <= UINT64_MAX - grace_frames)
    {
        /* Arm a bounded batch together even if the first entry still waits
         * on its fence. The first unexpired entry protects the suffix. */
        UINT32 limit = min(dev->retired_count, dev->retired_count > 4096u ? 2048u : 1024u);

        for (i = 0; i < limit; ++i)
        {
            if (!xs_retired_settled(&entries[i], now_ms, now_frame, grace_frames)) break;
            if (xs_retired_due(&entries[i], &window) && i == due_cnt) ++due_cnt;
        }
        if (due_cnt)
        {
            if (due_cnt > due_cap && (allocated = HeapAlloc(GetProcessHeap(), 0, due_cnt * sizeof(*due))))
            {
                due = allocated;
                due_cap = due_cnt;
            }
            due_cnt = min(due_cnt, due_cap);
            memcpy(due, entries, due_cnt * sizeof(*due));
            dev->retired_first += due_cnt;
            dev->retired_count -= due_cnt;
        }
    }
    else
    {
        /* Present counts can go backwards when a different queue presents. */
        dev->retired_unordered = false;
        {
            UINT32 max_drain = dev->retired_count > 4096u ? 2048u : 1024u;
            for (i = 0; i < dev->retired_count; ++i)
            {
                struct xs_retired_host_res *entry = &entries[i];

                if (due_cnt < max_drain && xs_retired_settled(entry, now_ms, now_frame, grace_frames)
                        && xs_retired_due(entry, &window))
                {
                    if (due_cnt == due_cap)
                    {
                        UINT32 nc = min(due_cap * 2u, max_drain);
                        struct xs_retired_host_res *arr = allocated
                                ? HeapReAlloc(GetProcessHeap(), 0, allocated, nc * sizeof(*arr))
                                : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*arr));

                        if (arr)
                        {
                            if (!allocated) memcpy(arr, stack_due, due_cnt * sizeof(*arr));
                            due = allocated = arr;
                            due_cap = nc;
                        }
                    }
                    if (due_cnt < due_cap)
                    {
                        due[due_cnt++] = *entry;
                        continue;
                    }
                }
                if (keep && !xs_retired_in_order(&entries[keep - 1], entry))
                    dev->retired_unordered = true;
                if (keep != i) entries[keep] = *entry;
                ++keep;
            }
        }
        dev->retired_count = keep;
    }
    if (!dev->retired_count)
    {
        dev->retired_first = 0;
        dev->retired_unordered = false;
    }
    LeaveCriticalSection(&dev->lock);

    if (window.delayed_cpu || window.delayed_gpu)
        WARN("RETIRE_WINDOW f=%I64u cpu=%u gpu=%u handed=%I64u/%I64u completed=%I64u/%I64u drain=%u\n",
                now_frame, window.delayed_cpu, window.delayed_gpu, window.handed_off, window.serial,
                window.completed, window.submitted, due_cnt);
    for (i = 0; i < due_cnt; ++i)
    {
        if (due[i].obj)
            IUnknown_Release(due[i].obj);
        if (!due[i].res)
            continue;
        if (due[i].unmap)
            ID3D12Resource_Unmap(due[i].res, 0, NULL);
        ID3D12Resource_Release(due[i].res);
        if (due[i].sparse) xs_sparse_release(dev, due[i].sparse);
        if (due[i].is_pooled)
            xs_pool_free_slice(dev, due[i].pool_idx, due[i].pool_block, due[i].pool_off, due[i].pool_size);
    }
    if (allocated)
        HeapFree(GetProcessHeap(), 0, allocated);
}


/* VRAM budget for title resources (XS_VRAM_BUDGET_MB, default 11000): Scarlett titles size their streaming pools for
 * 13.5 GB of unified memory and the host also needs render targets, rings and other processes' VRAM. On NVIDIA/Linux
 * exhausting VRAM leaves allocations failing or unbacked (GPU faults / hangs), so beyond the budget title resources
 * are placed in system memory (memory type without host access, usable for optimal images; slower but valid). */
UINT64 xs_vram_budget(void)
{
    static UINT64 budget;
    if (!budget)
    {
        const char *e = XS_GETENV("XS_VRAM_BUDGET_MB");
        UINT64 mb = (e && atoi(e) > 0) ? (UINT64)atoi(e) : 0;
        UINT64 adapter_mb = 0;

        if (!mb)
        {
            IDXGIFactory4 *factory = NULL;
            if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&factory)) && factory)
            {
                IDXGIAdapter1 *adapter = NULL;
                if (SUCCEEDED(IDXGIFactory4_EnumAdapters1(factory, 0, &adapter)) && adapter)
                {
                    DXGI_ADAPTER_DESC1 desc;
                    if (SUCCEEDED(IDXGIAdapter1_GetDesc1(adapter, &desc)))
                        adapter_mb = (UINT64)desc.DedicatedVideoMemory >> 20;
                    IDXGIAdapter1_Release(adapter);
                }
                IDXGIFactory4_Release(factory);
            }
            if (adapter_mb >= 23000)
                mb = min(adapter_mb - 5000, 19500ull);
            else if (adapter_mb >= 20000)
                mb = min(adapter_mb - 5000, 17500ull);
            else
                mb = 11000ull;
            if (xs_dlssg_enabled() && mb > 1300ull)
                mb -= 1300ull;
            WARN("VRAM_BUDGET %I64u MiB (adapter %I64u MiB%s)\n", mb, adapter_mb,
                    xs_dlssg_enabled() ? ", DLSS-G headroom -1300 MiB" : "");
        }
        budget = mb << 20;
    }
    return budget;
}

static HRESULT xs_alloc_compact_placed_buffer(struct xs_device *dev, struct xs_resource *res,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state)
{
    static HRESULT (CDECL *prepare)(ID3D12Device *, const D3D12_RESOURCE_DESC *,
            D3D12_RESOURCE_STATES, D3D12_RESOURCE_ALLOCATION_INFO *, ID3D12Resource **);
    static HRESULT (CDECL *bind)(ID3D12Resource *, ID3D12Heap *, UINT64, UINT64);
    static INIT_ONCE init = INIT_ONCE_STATIC_INIT;
    struct xs_compact_buffer compact;
    BOOL pending;
    HRESULT hr;

    if (!InitOnceBeginInitialize(&init, 0, &pending, NULL)) return E_NOINTERFACE;
    if (pending)
    {
        const char *option = XS_GETENV("XS_COMPACT_PLACED_BUFFERS");
        HMODULE module = GetModuleHandleW(L"wined3d.dll");

        if ((!option || strcmp(option, "0")) && module)
        {
            prepare = (void *)GetProcAddress(module, "vkd3d_prepare_compact_buffer");
            bind = (void *)GetProcAddress(module, "vkd3d_bind_compact_buffer");
        }
        InitOnceComplete(&init, 0, NULL);
    }
    if (!prepare || !bind) return E_NOINTERFACE;
    if (FAILED(hr = prepare(dev->host_dev0, desc, state, &compact.info, &compact.resource))) return hr;
    compact.bind = bind;
    hr = E_NOINTERFACE;
    if (compact.info.Alignment < D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT
            && compact.info.SizeInBytes < D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
        hr = xs_pool_alloc_placed(dev, res, desc, state, NULL, XS_POOL_DEFAULT, &compact);
    if (FAILED(hr)) ID3D12Resource_Release(compact.resource);
    return hr;
}

static HRESULT xs_alloc_title_resource(struct xs_device *dev, struct xs_resource *r, const D3D12_HEAP_PROPERTIES *hp,
        D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC *clean, D3D12_RESOURCE_STATES state,
        const D3D12_CLEAR_VALUE *cv, bool try_pool)
{
    D3D12_RESOURCE_ALLOCATION_INFO ai;
    HRESULT hr = E_NOINTERFACE;
    bool device_local = hp->Type == D3D12_HEAP_TYPE_DEFAULT;

    if (try_pool && device_local && r->is_placed_x && !flags && !cv && !clean->Alignment
            && clean->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && clean->Width <= 32 * 1024
            && SUCCEEDED(xs_alloc_compact_placed_buffer(dev, r, clean, state)))
        return S_OK;

    ai = ID3D12Device2_GetResourceAllocationInfo(dev->host_dev, 0, 1, clean);
    if (device_local && (UINT64)dev->vram_placed_bytes + ai.SizeInBytes > xs_vram_budget())
    {
        static LONG n_log;
        D3D12_HEAP_PROPERTIES sys = { D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE, D3D12_MEMORY_POOL_L0, 1, 1 };

        /* Existing device-local blocks have already been charged to the budget. Reuse an ordinary
         * pool block only when the caller does not need specific heap flags. */
        if (try_pool && !flags && SUCCEEDED(xs_pool_alloc_placed(dev, r, clean, state, cv, XS_POOL_REUSE_LOCAL, NULL)))
            return S_OK;

        hr = xs_dbg_ccr(__LINE__, dev, &sys, flags, clean, state, cv, &IID_ID3D12Resource, (void **)&r->host_res);
        if (SUCCEEDED(hr) && r->host_res)
        {
            if (!xs_host_in_sysmem(NULL, r->host_res, true))
                goto charge_local;
            r->host_in_sysmem = true;
            if (InterlockedIncrement(&n_log) <= 5 || !(n_log & 1023))
                WARN("VRAM budget (%I64u MiB) reached: resource #%ld (%I64u KiB, dim %u) in system memory\n",
                        xs_vram_budget() >> 20, (long)n_log, (UINT64)ai.SizeInBytes >> 10, (UINT)clean->Dimension);
            return hr;
        }
        r->host_res = NULL;
    }
    if (try_pool && device_local)
        hr = xs_pool_alloc_placed(dev, r, clean, state, cv, XS_POOL_DEFAULT, NULL);
    if (FAILED(hr) || !r->host_res)
        hr = xs_dbg_ccr(__LINE__, dev, hp, flags, clean, state, cv, &IID_ID3D12Resource, (void **)&r->host_res);
    if (FAILED(hr) || !r->host_res || !device_local || r->host_is_pooled) return hr;
    if ((r->host_in_sysmem = xs_host_in_sysmem(NULL, r->host_res, false))) return hr;

charge_local:
    r->vram_bytes = ai.SizeInBytes;
    InterlockedAdd64(&dev->vram_placed_bytes, (LONG64)ai.SizeInBytes);
    return hr;
}

static void xs_resource_free_body(struct xs_resource *r, bool release_dev, bool unregistered)
{
    if (!unregistered && !r->is_raw_placed)
    {
        xs_va_unregister(r->dev, r);
        unregistered = true;
    }
    /* Explicit title textures and buffers (including CPU-only views, inline
     * native buffer views, and token copies) can have published host slots
     * without an immutable source record. Revoke them after VA unregistration
     * so concurrent syncs cannot rebind the retiring resource. */
    if (r->dev && (r->texture_views || !r->is_raw_placed))
    {
        xs_desc_lock_global(r->dev);
        xs_release_texture_views_locked(r);
        xs_desc_unlock_global(r->dev);
    }
    if (r->light_views) xs_release_light_views(r);
    if (r->vram_bytes && r->dev) { InterlockedAdd64(&r->dev->vram_placed_bytes, -(LONG64)r->vram_bytes); r->vram_bytes = 0; }
    if (!unregistered && !r->is_raw_placed) xs_va_unregister(r->dev, r);
    if (r->xg_comp)
    {
        void *const *vt = *(void *const *const *)r->xg_comp;
        ((ULONG (__cdecl *)(void *))vt[1])(r->xg_comp);
        r->xg_comp = NULL;
    }
    if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        if (r->linear_upload_watch) HeapFree(GetProcessHeap(), 0, r->linear_upload_watch);
    }
    else if (r->is_raw_placed && !r->static_upload_watch && r->desc.Width > 65536)
    {
        if (r->desc.Width > XS_STATIC_REGION_LIMIT)
            HeapFree(GetProcessHeap(), 0, r->static_upload_regions);
        else
            HeapFree(GetProcessHeap(), 0, r->static_upload_wide_epochs);
    }
    if (r->xg_sub_off) HeapFree(GetProcessHeap(), 0, r->xg_sub_off);
    if (r->xg_sub_len) HeapFree(GetProcessHeap(), 0, r->xg_sub_len);
    if (r->xg_host_footprints)
    {
        UINT32 sub;

        for (sub = r->host_base_mip; sub < r->xg_sub_count; ++sub)
        {
            struct xs_texture_band_history *bands = r->xg_host_footprints[sub - r->host_base_mip].bands;

            if (bands) HeapFree(GetProcessHeap(), 0, bands);
        }
        HeapFree(GetProcessHeap(), 0, r->xg_host_footprints);
    }
    if (r->sparse) xs_sparse_detach(r->dev, r->sparse);
    if (r->upload_res)
    {
        /* an upload-backed placed buffer (host_res == upload_res) may live in the upload pool */
        bool pooled = r->host_is_pooled && r->host_res == r->upload_res;
        if ((release_dev || r->defer_host_release) && r->dev)
            xs_device_defer_release_host_res_ex(r->dev, r->upload_res, r->mapped_upload_ptr != NULL,
                    pooled, r->swept_raw_release, r->host_pool_idx, r->host_pool_block, r->host_pool_off, r->host_pool_size, NULL);
        else
        {
            if (r->mapped_upload_ptr)
                ID3D12Resource_Unmap(r->upload_res, 0, NULL);
            ID3D12Resource_Release(r->upload_res);
            if (pooled && r->dev)
                xs_pool_free_slice(r->dev, r->host_pool_idx, r->host_pool_block, r->host_pool_off, r->host_pool_size);
        }
    }
    if (r->host_res && r->host_res != r->upload_res)
    {
        /* also the image of a host copy the sweep dropped (xs_device_sweep_host_copies): work in flight may read it */
        if ((release_dev || r->defer_host_release || r->sparse) && r->dev)
            xs_device_defer_release_host_res_ex(r->dev, r->host_res, false,
                    r->host_is_pooled, r->swept_raw_release, r->host_pool_idx, r->host_pool_block,
                    r->host_pool_off, r->host_pool_size, r->sparse);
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
            xs_desc_lock_global(r->dev);
            for (ti = 0; ti < r->dev->depth_twin_count; ++ti)
            {
                if (r->dev->depth_twins[ti] == r)
                {
                    r->dev->depth_twins[ti] = r->dev->depth_twins[--r->dev->depth_twin_count];
                    break;
                }
            }
            xs_desc_unlock_global(r->dev);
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
        if ((release_dev || r->defer_host_release) && r->dev)
            xs_device_defer_release_host_res(r->dev, r->uav_depth_twin, false);
        else
            ID3D12Resource_Release(r->uav_depth_twin);
        r->uav_depth_twin = NULL;
    }
    if (r->uav_stencil_twin)
    {
        if ((release_dev || r->defer_host_release) && r->dev)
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
    if (r->uav_coverage) HeapFree(GetProcessHeap(), 0, r->uav_coverage);
    if (r->uav_tiles) HeapFree(GetProcessHeap(), 0, r->uav_tiles);
    if (r->uav_buf_shadow)
    {
        if (r->uav_shadow_on_heap)
            HeapFree(GetProcessHeap(), 0, r->uav_buf_shadow);
        else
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
    struct xs_device *dev = r->dev;
    LONG refs;
    bool retired;

    if (!r->placed_watch_registered)
    {
        refs = InterlockedDecrement(&r->hdr.m_RefCount);
        if (!refs) xs_resource_free_body(r, !r->is_raw_placed, false);
        return refs;
    }

    /* A last release and borrowing a cache generation serialize with VA
     * registration. Keep ordinary releases off the device lock. */
    for (refs = ReadAcquire(&r->hdr.m_RefCount); refs > 1; refs = ReadAcquire(&r->hdr.m_RefCount))
        if (InterlockedCompareExchange(&r->hdr.m_RefCount, refs - 1, refs) == refs) return refs - 1;
    xs_dev_lock_enter(&dev->lock);
    refs = InterlockedDecrement(&r->hdr.m_RefCount);
    retired = false;
    if (!refs)
    {
        xs_va_unregister_locked(dev, r);
        if ((retired = dev->placed_watch_snapshot_active))
        {
            r->placed_watch_retired_next = dev->placed_watch_retired;
            dev->placed_watch_retired = r;
        }
    }
    LeaveCriticalSection(&dev->lock);
    if (!refs && !retired) xs_resource_free_body(r, true, true);
    return refs;
}

/* ---- Host copies of raw title textures: when they go again -----------------------------------------------------
 * CreatePlacedRawShaderResourceViewX / CreatePlacedRawUnorderedAccessViewX name title memory, not a resource. The
 * host texture behind such a view (xs_resource_get_or_create_raw) belongs to the device, and the title never says
 * when it is done with one: on the console there is nothing to free. Its streaming asks for new ones all the time
 * (another address, a lower top mip, another description of the same memory), so without a rule the copies fill
 * video memory and then system memory.
 *
 * The rule: a copy can only be sampled through a descriptor heap slot, and every slot has an entry that names what
 * it shows (struct xs_desc_entry, written together with the host slot under dev->desc_lock). A copy that no entry
 * names cannot be reached any more. A present starts a scan about once a second. XS_RAW_SWEEP_ASYNC=1 runs the
 * scan on the device's worker and lets a later present apply its findings.
 *
 * Who holds a reference on a copy (hdr.m_RefCount), each taken under dev->lock:
 *   - the cache (raw_placed_res[] and the address hash): one, from creation until the sweep takes the copy out;
 *   - a view being created: xs_resource_get_or_create_raw() returns the copy with a reference, which its caller
 *     gives back after the descriptor entry is written;
 *   - an upload: the dirty-texture batch of a submission, until that submission has its epoch (queue.c).
 * A copy is dropped when the reference of the cache is the only one, two sweeps in a row found no entry that names
 * it, nobody asked for it in between nor during the last XS_RAW_IDLE_MS and, if the GPU writes it, the title
 * cannot address its memory any more. Dropping takes it out of the cache. Its host image is not destroyed then: it
 * leaves through the retire queue (xs_device_drain_retired_resources), which waits until the GPU has finished all
 * that was submitted before the drop, and for the grace time. Work in flight that sampled the copy through a slot
 * that has been rewritten since is covered by that; work submitted later finds no slot that shows it.
 * XS_RAW_SWEEP=0: nothing is dropped, as before. */

/* Can the title still read any byte of the range? What cannot be told counts as readable. */
static bool xs_range_any_readable(const void *ptr, UINT64 size)
{
    const BYTE *cur = ptr, *end = cur + size;
    MEMORY_BASIC_INFORMATION mbi;

    if (!ptr || !size) return true;
    while (cur < end)
    {
        const BYTE *next;
        if (VirtualQuery(cur, &mbi, sizeof(mbi)) != sizeof(mbi) || !mbi.RegionSize) return true;
        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return true;
        next = (const BYTE *)mbi.BaseAddress + mbi.RegionSize;
        if (next <= cur) return true;
        cur = next;
    }
    return false;
}

/* Does the copy hold what only the GPU wrote, so that it has to stay although no entry names it? dev->lock is held. */
static bool xs_raw_copy_holds_gpu_data(struct xs_device *dev, const struct xs_resource *r)
{
    /* the depth/stencil twin code keeps pointers of its own to a resource that has twins */
    if (r->uav_depth_twin || r->uav_stencil_twin) return true;
    if (!(r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return false;
    /* What the GPU wrote exists nowhere else: the copy stays while the title can address the memory behind it. And
     * while a queue holds work it was given but has not sent ("Queue order" in queue.c): a list can write such a
     * copy without a descriptor (xs_cl_ambient_stand_in), and the retire queue only waits for what was sent. */
    return dev->sched_held || xs_range_any_readable(r->cpu_ptr, r->size_bytes);
}

/* [rawsweep-shared-begin] The table of a sweep, the scan of the descriptor entries, the rules and the sweep. The
 * parts of this file between these marks are also compiled by the native test of this code
 * (runtime/harvest/proto/rawtex/build.sh cuts them out by the marks and supplies stand-ins for what they call). */
#define XS_RAW_SWEEP_MS 1000u   /* shortest time between two sweeps */
#define XS_RAW_IDLE_MS  2000u   /* a copy that was made or asked for this recently stays */

/* The note of a sweep on one copy. */
struct xs_sweep_mark
{
    struct xs_resource *res;                 /* a copy of the cache (NULL = free slot) */
    UINT32              n[XS_RAW_AT_COUNT];  /* descriptor entries that name it and can show it, by place */
    UINT32              cand;                /* the sweep before this one found none */
    UINT64              use_generation;      /* most recent cache use when this snapshot started */
};

/* Open addressing by the address of the copy; mask + 1 slots, at most half of them taken. Returns the slot of p,
 * or the free slot where p would go. */
static struct xs_sweep_mark *xs_sweep_slot(struct xs_sweep_mark *tab, UINT32 mask, const struct xs_resource *p)
{
    UINT32 i = (UINT32)((((UINT64)(uintptr_t)p >> 4) * 0x9e3779b97f4a7c15ull) >> 32) & mask;
    while (tab[i].res && tab[i].res != p) i = (i + 1u) & mask;
    return &tab[i];
}

struct xs_sweep_count
{
    UINT64 looked_up;                /* SRV / UAV entries that name a resource */
    UINT64 named[XS_RAW_AT_COUNT];   /* ... a copy, and can show it, by place */
    UINT64 ghosts, cleared;          /* ... a copy, in a ring page that is not mapped / of those, pointers cleared */
};

/* Count the entries of one heap that name a copy of the table. dev->desc_lock is held: no entry changes.
 * Only SRV and UAV entries count. The copies are textures, which only the SRV and UAV create paths and copies of
 * their entries store; entries of other kinds keep pointers of resources freed long ago, whose address a copy may
 * have got since.
 * ring_pt: the page table of a paged heap (Xbox page -> host page, 0 = not mapped), NULL for any other heap. A slot
 * at or above XS_DESC_RING_BASE of a paged heap exists on the host only while its page is mapped, and a page is
 * filled with null descriptors when it is mapped. So an entry of a page that is not mapped shows nothing: it does
 * not count, and once the copy is up for dropping its pointer is cleared, so that no entry names a copy that is
 * gone. (The page table is read without the heap's page lock. A page mapped meanwhile was just null-filled and is
 * populated under dev->desc_lock, after this scan; a page unmapped meanwhile was counted, which only keeps a copy
 * one sweep longer.) */
static void xs_sweep_scan_heap_chunk(struct xs_sweep_mark *tab, UINT32 mask, struct xs_desc_heap *heap,
        UINT32 base, UINT32 end, struct xs_sweep_count *c)
{
    UINT64 *raw_slots = heap->raw_copy_slots;
    const UINT16 *ring_pt = heap->ring_pt;
    struct xs_desc_entry *e = heap->entries;

    for (; base < end; )
    {
        UINT32 width = min(end - base, 64u);
        UINT64 slots = raw_slots ? raw_slots[base / 64] : UINT64_MAX >> (64 - width);

        while (slots)
        {
            UINT32 bit = __builtin_ctzll(slots), i = base + bit;
            struct xs_resource *p;
            struct xs_sweep_mark *m;
            enum xs_raw_at at;

            slots &= slots - 1;
            if (!raw_slots && e[i].kind != XS_DESC_SRV && e[i].kind != XS_DESC_UAV) continue;
            if (!(p = e[i].res)) continue;
            c->looked_up++;
            m = xs_sweep_slot(tab, mask, p);
            if (!m->res) continue;   /* not a copy; the pointer is never followed */
            if (heap->is_detached)
                at = XS_RAW_AT_DETACHED;
            else if (ring_pt && i >= XS_DESC_RING_BASE)
            {
                UINT32 page = i >> XS_DESC_PAGE_SHIFT;

                if (page >= XS_DESC_MAX_XBOX_PAGES || !__atomic_load_n(&ring_pt[page], __ATOMIC_ACQUIRE))
                {
                    c->ghosts++;
                    if (m->cand)
                    {
                        e[i].res = NULL;
                        e[i].raw_copy = false;
                        if (raw_slots) raw_slots[base / 64] &= ~(1ull << bit);
                        c->cleared++;
                    }
                    continue;
                }
                at = XS_RAW_AT_RING;
            }
            else
                at = XS_RAW_AT_STATIC;
            m->n[at]++;
            c->named[at]++;
        }
        base += width;
    }
}

static void __attribute__((unused)) xs_sweep_scan_heap(struct xs_sweep_mark *tab, UINT32 mask,
        struct xs_desc_heap *heap, struct xs_sweep_count *c)
{
    xs_sweep_scan_heap_chunk(tab, mask, heap, 0, heap->desc.NumDescriptors, c);
}

enum xs_sweep_verdict
{
    XS_SWEEP_NAMED,    /* an entry names it */
    XS_SWEEP_BUSY,     /* a view of it is being created, an upload holds it, or it was asked for during the sweep */
    XS_SWEEP_FIRST,    /* no entry, for the first time: the next sweep confirms */
    XS_SWEEP_RECENT,   /* confirmed, but made or asked for a moment ago */
    XS_SWEEP_DROP,     /* confirmed: it can go */
};

/* What a sweep makes of one copy. m: its row of the table, with cand as noted before the scan. refs and
 * unnamed: the reference count and whether the copy is still unnamed under dev->lock. idle_ms: time since it
 * was made or asked for.
 * Asking for a copy (xs_raw_ref_locked) clears raw_idle. So "noted before the scan and still set" says that
 * nobody has asked since the sweep before, and with the single reference of the cache that no view of the copy is
 * being created: every entry that names it was there for the scan to see. */
static enum xs_sweep_verdict xs_sweep_judge(const struct xs_sweep_mark *m, LONG refs, bool unnamed,
        ULONGLONG idle_ms)
{
    if (m->n[XS_RAW_AT_STATIC] || m->n[XS_RAW_AT_RING] || m->n[XS_RAW_AT_DETACHED])
        return XS_SWEEP_NAMED;
    if (refs != 1 || (m->cand && !unnamed))
        return XS_SWEEP_BUSY;
    if (!m->cand)
        return XS_SWEEP_FIRST;
    return idle_ms < XS_RAW_IDLE_MS ? XS_SWEEP_RECENT : XS_SWEEP_DROP;
}

/* Serialize the entire idle-to-active transition with stream and mapping events.
 * Publish active only after any writes deferred while idle have been queued. */
static void xs_raw_touch_locked(struct xs_device *dev, struct xs_resource *r, ULONGLONG now_ms)
{
    __atomic_store_n(&r->raw_touch_ms, now_ms, __ATOMIC_RELAXED);
    if (!r->raw_idle) return;
    if (__atomic_exchange_n(&r->raw_deferred_remap, false, __ATOMIC_ACQ_REL))
    {
        __atomic_store_n(&r->raw_deferred_dirty, false, __ATOMIC_RELEASE);
        xs_resource_mark_cpu_dirty(r);
        r->last_scan_ms = 0;
        r->last_change_ms = now_ms;
        __atomic_store_n(&r->texture_upload_epoch, 0, __ATOMIC_RELEASE);
        xs_raw_enqueue_dirty_locked(dev, r);
    }
    else if (__atomic_exchange_n(&r->raw_deferred_dirty, false, __ATOMIC_ACQ_REL))
    {
        __atomic_store_n(&r->stream_dirty, true, __ATOMIC_RELEASE);
        r->last_scan_ms = 0;
        xs_raw_enqueue_dirty_locked(dev, r);
    }
    __atomic_store_n(&r->raw_idle, XS_RAW_ACTIVE, __ATOMIC_RELEASE);
}

/* A shared raw_va_lock lookup (dev == NULL) only accepts active copies.
 * The sweep needs that lock exclusively to make them idle. */
static void xs_raw_ref_locked(struct xs_device *dev, struct xs_resource *r, ULONGLONG now_ms)
{
    if (dev) xs_raw_touch_locked(dev, r, now_ms);
    else __atomic_store_n(&r->raw_touch_ms, now_ms, __ATOMIC_RELAXED);
    __atomic_fetch_add(&r->raw_use_generation, 1, __ATOMIC_RELEASE);
    InterlockedIncrement(&r->hdr.m_RefCount);
}

void xs_raw_reactivate(struct xs_device *dev, struct xs_resource *r)
{
    if (!dev || !r || !r->is_raw_placed) return;
    xs_dev_lock_enter(&dev->lock);
    xs_raw_touch_locked(dev, r, GetTickCount64());
    LeaveCriticalSection(&dev->lock);
}

/* The collector and the upload owner independently borrow disjoint lists.
 * Test the matching owner under dev->lock, including at the final unlink. */
static bool xs_static_upload_borrowed(const struct xs_device *dev, const struct xs_resource *r)
{
    return r->static_upload_prev && (r->static_upload_watch
            ? dev->placed_watch_snapshot_active : dev->static_upload_snapshot_active);
}

/* Fast phase of cache unlink: dev->lock AND dev->raw_va_lock (exclusive) are held.
 * Removes r from the VA hash and placed list so no lookup can find it. */
static bool xs_raw_unlink_fast_locked(struct xs_device *dev, struct xs_resource *r, UINT64 expected_use_gen)
{
    UINT32 i;

    if (__atomic_load_n(&r->raw_use_generation, __ATOMIC_ACQUIRE) != expected_use_gen
            || ReadAcquire(&r->hdr.m_RefCount) > 1 || xs_static_upload_borrowed(dev, r))
        return false;
    if (r->raw_hash_prev)
    {
        *r->raw_hash_prev = r->raw_hash_next;
        if (r->raw_hash_next) r->raw_hash_next->raw_hash_prev = r->raw_hash_prev;
        r->raw_hash_prev = NULL;
        r->raw_hash_next = NULL;
    }

    i = r->raw_index;
    if (i < dev->raw_placed_count && dev->raw_placed_res[i] == r)
    {
        /* the last one of the list takes the place */
        struct xs_resource *last = dev->raw_placed_res[--dev->raw_placed_count];
        dev->raw_placed_res[i] = last;
        last->raw_index = i;
        dev->raw_placed_res[dev->raw_placed_count] = NULL;
        i = r->raw_host_sysmem ? 1u : 0u;
        dev->raw_host_bytes[i] -= dev->raw_host_bytes[i] < r->raw_host_bytes ? dev->raw_host_bytes[i] : r->raw_host_bytes;
        if (r->raw_host_sysmem && r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
            dev->raw_tex_sysmem_bytes -= dev->raw_tex_sysmem_bytes < r->raw_host_bytes
                    ? dev->raw_tex_sysmem_bytes : r->raw_host_bytes;
    }
    r->raw_index = ~0u;
    return true;
}

/* Fast list cleanup (O(1) for static_upload, almost always empty for raw_dirty_list): dev->lock held. */
static void xs_raw_unlink_lists_locked(struct xs_device *dev, struct xs_resource *r)
{
    UINT32 i;

    if (r->static_upload_prev)
    {
        *r->static_upload_prev = r->static_upload_next;
        if (r->static_upload_next) r->static_upload_next->static_upload_prev = r->static_upload_prev;
        r->static_upload_prev = NULL;
        r->static_upload_next = NULL;
        if (r->static_upload_watch)
        {
            --dev->static_upload_watch_count;
            dev->wbuf_private_count = 0;
        }
        else
        {
            dev->static_upload_bytes -= r->desc.Width;
            --dev->static_upload_count;
            dev->static_upload_cache_count = 0;
        }
    }

    if (r->in_raw_dirty_list)
    {
        for (i = 0; i < dev->raw_dirty_count; ++i)
            if (dev->raw_dirty_list[i] == r)
            {
                memmove(&dev->raw_dirty_list[i], &dev->raw_dirty_list[i + 1],
                        (dev->raw_dirty_count - i - 1u) * sizeof(dev->raw_dirty_list[0]));
                __atomic_store_n(&dev->raw_dirty_count, dev->raw_dirty_count - 1u, __ATOMIC_RELEASE);
                break;
            }
        r->in_raw_dirty_list = false;
    }
}

/* Tail phase of cache unlink: only dev->lock is held (desc_global_lock already released). */
static void xs_raw_unlink_tail_locked(struct xs_device *dev, struct xs_resource *r)
{
    xs_raw_unlink_lists_locked(dev, r);
    xs_raw_index_remove(dev, r);
}

/* Take a copy out of the cache: the address hash, the list, and the list of copies that wait for an upload.
 * dev->lock is held. */
static inline bool xs_raw_unlink_locked(struct xs_device *dev, struct xs_resource *r, UINT64 expected_use_gen)
{
    bool ok;

    AcquireSRWLockExclusive(&dev->raw_va_lock);
    ok = xs_raw_unlink_fast_locked(dev, r, expected_use_gen);
    ReleaseSRWLockExclusive(&dev->raw_va_lock);
    if (!ok) return false;
    xs_raw_unlink_tail_locked(dev, r);
    return true;
}

/* What one sweep found, for its RAW_SWEEP line. */
struct xs_sweep_stat
{
    struct xs_sweep_count scan;
    UINT32 heaps, copies;                   /* heaps read, copies in the table */
    UINT32 named[XS_RAW_AT_COUNT];          /* copies an entry names; one with entries in several places counts once: */
    UINT64 named_bytes[XS_RAW_AT_COUNT];    /* static before detached before ring */
    UINT32 first, recent, busy, kept_gpu, dropped;
    UINT64 dropped_bytes[2];                /* video, system memory */
    LONG64 scan_ticks, scan_desc_wait_ticks, apply_desc_wait_ticks;
};
/* [rawsweep-shared-end] */

/* One RAW_SWEEP line per sweep for the first 64 sweeps, then for every 8th. The dropped totals run from the start;
 * made / found / views by place run from one printed line to the next. */
static void xs_raw_sweep_log(struct xs_device *dev, const struct xs_sweep_stat *st, LONG64 apply_ticks)
{
    const struct xs_desc_heap *det = dev->detached_heaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV];
    LONG det_evict = 0, det_remat = 0, det_hold_clear = 0;
    const UINT32 n = ++dev->raw_sweep_count;
    UINT64 used[2] = {0, 0};
    UINT32 blocks[2] = {0, 0}, i;
    LARGE_INTEGER fq;

    xs_desc_get_detached_sweep_stats(dev, &det_evict, &det_remat, &det_hold_clear);

    /* pool 0 holds the copies (and the title's own sampled textures); its blocks past the video-memory budget are in
     * system memory and not part of vram_placed_bytes */
    EnterCriticalSection(&dev->pool_lock);
    for (i = 0; i < dev->mem_pools[0].block_count; ++i)
    {
        const struct xs_pool_block *b = &dev->mem_pools[0].blocks[i];
        if (!b->heap) continue;
        blocks[b->sysmem ? 1 : 0]++;
        used[b->sysmem ? 1 : 0] += b->used;
    }
    LeaveCriticalSection(&dev->pool_lock);
    {
        UINT64 cap0 = (UINT64)blocks[0] * XS_POOL_BLOCK_SIZE;
        __atomic_store_n(&dev->pool0_video_free_bytes, cap0 > used[0] ? cap0 - used[0] : 0, __ATOMIC_RELAXED);
    }
    if (n > 64u && (n & 7u)) return;
    QueryPerformanceFrequency(&fq);
    WARN("RAW_SWEEP #%u f=%I64u apply=%.3fms scan=%.3fms desc_wait=%.3fms (scan=%.3fms apply=%.3fms):"
            " copies=%u (%I64u+%I64u MiB video+system) named static/detached/ring=%u/%u/%u"
            " (%I64u/%I64u/%I64u MiB) first=%u recent=%u busy=%u kept_gpu=%u dropped=%u (%I64u+%I64u MiB)"
            " dropped_total=%I64u (%I64u+%I64u MiB) | entries static/ring/detached=%I64u/%I64u/%I64u ghosts=%I64u"
            " cleared=%I64u of %I64u in %u heaps | since last line: made=%ld found=%ld views static/ring/detached="
            "%ld/%ld/%ld detached_next=%ld det_fenced=%ld/%ld/%ld | texture pool video %I64u/%I64u MiB in %u blocks, system %I64u/%I64u MiB"
            " in %u blocks, vram_placed=%I64u MiB, retired=%u\n",
            n, dev->dbg_present_count, (double)apply_ticks * 1000.0 / (double)fq.QuadPart,
            (double)st->scan_ticks * 1000.0 / (double)fq.QuadPart,
            (double)(st->scan_desc_wait_ticks + st->apply_desc_wait_ticks) * 1000.0 / (double)fq.QuadPart,
            (double)st->scan_desc_wait_ticks * 1000.0 / (double)fq.QuadPart,
            (double)st->apply_desc_wait_ticks * 1000.0 / (double)fq.QuadPart,
            st->copies, dev->raw_host_bytes[0] >> 20, dev->raw_host_bytes[1] >> 20,
            st->named[XS_RAW_AT_STATIC], st->named[XS_RAW_AT_DETACHED], st->named[XS_RAW_AT_RING],
            st->named_bytes[XS_RAW_AT_STATIC] >> 20, st->named_bytes[XS_RAW_AT_DETACHED] >> 20,
            st->named_bytes[XS_RAW_AT_RING] >> 20, st->first, st->recent, st->busy, st->kept_gpu,
            st->dropped, st->dropped_bytes[0] >> 20, st->dropped_bytes[1] >> 20,
            dev->raw_dropped, dev->raw_dropped_bytes[0] >> 20, dev->raw_dropped_bytes[1] >> 20,
            st->scan.named[XS_RAW_AT_STATIC], st->scan.named[XS_RAW_AT_RING], st->scan.named[XS_RAW_AT_DETACHED],
            st->scan.ghosts, st->scan.cleared, st->scan.looked_up, st->heaps,
            (long)InterlockedExchange(&dev->raw_stat_new, 0), (long)InterlockedExchange(&dev->raw_stat_hit, 0),
            (long)InterlockedExchange(&dev->raw_stat_views[XS_RAW_AT_STATIC], 0),
            (long)InterlockedExchange(&dev->raw_stat_views[XS_RAW_AT_RING], 0),
            (long)InterlockedExchange(&dev->raw_stat_views[XS_RAW_AT_DETACHED], 0),
            det ? (long)det->next_detached_slot : 0l,
            (long)det_evict, (long)det_remat, (long)det_hold_clear,
            used[0] >> 20, (UINT64)blocks[0] * (XS_POOL_BLOCK_SIZE >> 20), blocks[0],
            used[1] >> 20, (UINT64)blocks[1] * (XS_POOL_BLOCK_SIZE >> 20), blocks[1],
            (UINT64)dev->vram_placed_bytes >> 20, dev->retired_count);
}

#define XS_RAW_SWEEP_TOPK 2560u

struct xs_sweep_drop_cand
{
    struct xs_resource *res;
    UINT64              use_generation;
    ULONGLONG           touch_ms;
};

struct xs_raw_sweep
{
    struct xs_device *dev;
    struct xs_sweep_mark *tab;
    struct xs_sweep_drop_cand *cands;
    struct xs_resource **drop;
    struct xs_sweep_stat st;
    UINT32 count;
    UINT32 cand_count;
    UINT32 cursor;
    LONG64 apply_ticks;
    UINT32 n_drop;
    ULONGLONG now;
};

static inline void xs_cand_heap_sift_down(struct xs_sweep_drop_cand *h, UINT32 n, UINT32 i)
{
    struct xs_sweep_drop_cand v = h[i];
    for (;;)
    {
        UINT32 l = (i << 1) + 1u, r = l + 1u, big = i;
        if (l < n && h[l].touch_ms > v.touch_ms) big = l;
        if (r < n && h[r].touch_ms > (big == i ? v.touch_ms : h[big].touch_ms)) big = r;
        if (big == i) break;
        h[i] = h[big];
        i = big;
    }
    h[i] = v;
}

static inline void xs_cand_heap_push(struct xs_sweep_drop_cand *h, UINT32 *n, UINT32 capacity,
        struct xs_sweep_drop_cand item, UINT32 *displaced_recent)
{
    UINT32 i;
    if (*n < capacity)
    {
        i = (*n)++;
        while (i > 0)
        {
            UINT32 p = (i - 1u) >> 1;
            if (h[p].touch_ms >= item.touch_ms) break;
            h[i] = h[p];
            i = p;
        }
        h[i] = item;
    }
    else if (item.touch_ms < h[0].touch_ms)
    {
        (*displaced_recent)++;
        h[0] = item;
        xs_cand_heap_sift_down(h, *n, 0);
    }
    else
    {
        (*displaced_recent)++;
    }
}

static enum xs_raw_at xs_sweep_named_at(const struct xs_sweep_mark *mark)
{
    if (mark->n[XS_RAW_AT_STATIC]) return XS_RAW_AT_STATIC;
    if (mark->n[XS_RAW_AT_DETACHED]) return XS_RAW_AT_DETACHED;
    if (mark->n[XS_RAW_AT_RING]) return XS_RAW_AT_RING;
    return XS_RAW_AT_COUNT;
}

/* Detached descriptors are CPU copies. They keep the image alive so that it
 * can be copied into a real heap later. Static and mapped ring slots can
 * independently name the same image, including while a detached copy exists. */
static bool xs_sweep_detached_only(const struct xs_sweep_mark *mark)
{
    const struct xs_resource *r = mark->res;

    return mark->n[XS_RAW_AT_DETACHED] && !mark->n[XS_RAW_AT_STATIC] && !mark->n[XS_RAW_AT_RING]
            && !r->sparse && r->is_tiled && !r->uav_depth_twin && !r->uav_stencil_twin
            && !xs_tex_is_gpu_owned(r);
}

static void xs_free_raw_sweep(struct xs_raw_sweep *sweep)
{
    if (!sweep) return;
    if (sweep->tab) HeapFree(GetProcessHeap(), 0, sweep->tab);
    if (sweep->cands) HeapFree(GetProcessHeap(), 0, sweep->cands);
    if (sweep->drop) HeapFree(GetProcessHeap(), 0, sweep->drop);
    HeapFree(GetProcessHeap(), 0, sweep);
}

static ULONGLONG xs_raw_idle_ms(const struct xs_device *dev)
{
    static LONG env_ms = -1;
    UINT64 raw_vid, raw_sys, raw_tot;

    if (env_ms < 0)
    {
        const char *e = XS_GETENV("XS_RAW_IDLE_MS");
        env_ms = (e && *e) ? max(atoi(e), (int)XS_RAW_IDLE_MS) : 0;
    }
    if (env_ms > 0) return (ULONGLONG)env_ms;
    if (!dev) return XS_RAW_IDLE_MS;
    raw_vid = dev->raw_host_bytes[0];
    raw_sys = dev->raw_host_bytes[1];
    raw_tot = raw_vid + raw_sys;
    /* Scale idle grace to the device VRAM budget (+64 MiB block headroom because pool allocation
     * spills to sysmem whenever vram_placed + 64 MiB > budget). Only count actual spilled textures
     * (raw_tex_sysmem_bytes), not normal raw buffers which always live in system memory. */
    {
        UINT64 pool0_free = __atomic_load_n(&dev->pool0_video_free_bytes, __ATOMIC_RELAXED);
        UINT64 placed = (UINT64)dev->vram_placed_bytes;
        UINT64 eff_vram = (placed > pool0_free ? placed - pool0_free : 0) + (64ull << 20);
        UINT64 budget = xs_vram_budget();
        UINT64 tex_sys = dev->raw_tex_sysmem_bytes;
        if (tex_sys == 0 && pool0_free >= (512ull << 20))
            return 15000ull;
        if (tex_sys < (128ull << 20) && (eff_vram < (budget * 94u) / 100u || pool0_free >= (256ull << 20)))
            return 12000ull;
        if (tex_sys < (256ull << 20) && eff_vram < (budget * 97u) / 100u)
            return 6000ull;
    }
    if (raw_tot < (4608ull << 20) && raw_sys < (1536ull << 20))
        return 10000ull;
    if (raw_tot < (6144ull << 20) && raw_sys < (2048ull << 20))
        return 4000ull;
    return XS_RAW_IDLE_MS;
}

static ULONGLONG xs_raw_sweep_interval_ms(const struct xs_device *dev)
{
    static LONG env_ms = -1;
    UINT64 raw_vid, raw_sys, raw_tot;

    if (env_ms < 0)
    {
        const char *e = XS_GETENV("XS_RAW_SWEEP_MS");
        env_ms = (e && *e) ? max(atoi(e), 250) : 0;
    }
    if (env_ms > 0) return (ULONGLONG)env_ms;
    if (!dev) return XS_RAW_SWEEP_MS;
    raw_vid = dev->raw_host_bytes[0];
    raw_sys = dev->raw_host_bytes[1];
    raw_tot = raw_vid + raw_sys;
    {
        UINT64 pool0_free = __atomic_load_n(&dev->pool0_video_free_bytes, __ATOMIC_RELAXED);
        UINT64 placed = (UINT64)dev->vram_placed_bytes;
        UINT64 eff_vram = (placed > pool0_free ? placed - pool0_free : 0) + (64ull << 20);
        UINT64 budget = xs_vram_budget();
        UINT64 tex_sys = dev->raw_tex_sysmem_bytes;
        if (tex_sys == 0 && pool0_free >= (512ull << 20))
            return 3000ull;
        if (tex_sys < (128ull << 20) && (eff_vram < (budget * 94u) / 100u || pool0_free >= (256ull << 20)))
            return 2500ull;
        if (tex_sys < (256ull << 20) && eff_vram < (budget * 98u) / 100u)
            return 2000ull;
    }
    if (raw_tot < (4608ull << 20) && raw_sys < (1536ull << 20))
        return 3000ull;
    if (raw_tot < (6144ull << 20) && raw_sys < (2048ull << 20))
        return 2000ull;
    return XS_RAW_SWEEP_MS;
}

static bool xs_raw_sweep_under_pressure(const struct xs_device *dev)
{
    return (UINT64)dev->vram_placed_bytes + (512ull << 20) >= xs_vram_budget()
            || dev->raw_tex_sysmem_bytes > (128ull << 20);
}

/* raw_sweep_busy serializes collection and application. Only application unlinks raw copies, and device
 * destruction joins the worker before freeing them, so the snapshot keeps valid identities across presents. */
static struct xs_raw_sweep *xs_collect_raw_sweep(struct xs_device *dev)
{
    struct xs_desc_heap **heaps = NULL;
    struct xs_raw_sweep *sweep;
    UINT32 n_raw, n_heaps = 0, cap = 1024, mask, i, capacity;
    LONG64 scan_start = xs_ft_now(), wait_start;
    bool under_pressure;

    if (!(sweep = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*sweep)))) return NULL;
    sweep->now = GetTickCount64();
    xs_dev_lock_enter(&dev->lock);
    n_raw = dev->raw_placed_count;
    under_pressure = xs_raw_sweep_under_pressure(dev);
    capacity = n_raw && under_pressure ? n_raw : XS_RAW_SWEEP_TOPK;
    LeaveCriticalSection(&dev->lock);
    if (!n_raw || n_raw > UINT32_MAX / 4u) goto fail;
    while (cap / 2 < n_raw) cap <<= 1;
    mask = cap - 1u;
    sweep->tab = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)cap * sizeof(*sweep->tab));
    sweep->cands = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)capacity * sizeof(*sweep->cands));
    sweep->drop = HeapAlloc(GetProcessHeap(), 0, XS_RAW_SWEEP_TOPK * sizeof(*sweep->drop));
    if (!sweep->tab || !sweep->cands || !sweep->drop) goto fail;
    {
        struct xs_resource **snap = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)n_raw * sizeof(*snap));
        UINT32 n_snap = 0;
        if (!snap) goto fail;
        xs_dev_lock_enter(&dev->lock);
        n_snap = min(dev->raw_placed_count, n_raw);
        if (n_snap) memcpy(snap, dev->raw_placed_res, (SIZE_T)n_snap * sizeof(*snap));
        LeaveCriticalSection(&dev->lock);
        for (i = 0; i < n_snap; ++i)
        {
            struct xs_resource *r = snap[i];
            struct xs_sweep_mark *m;
            if (!r) continue;
            m = xs_sweep_slot(sweep->tab, mask, r);
            m->res = r;
            m->cand = __atomic_load_n(&r->raw_idle, __ATOMIC_ACQUIRE) == XS_RAW_UNNAMED;
            m->use_generation = __atomic_load_n(&r->raw_use_generation, __ATOMIC_ACQUIRE);
        }
        HeapFree(GetProcessHeap(), 0, snap);
    }

    /* 2. Snapshot live CBV_SRV_UAV heaps with a reference under desc_lock+dev->lock, then scan in short
     * chunks so render/recording threads never block for 15+ ms on the global descriptor lock. Concurrent
     * descriptor writes/copies of raw_copy slots bump r->raw_use_generation (checked in xs_apply_raw_sweep). */
    wait_start = xs_ft_now();
    xs_desc_lock_global(dev);
    sweep->st.scan_desc_wait_ticks += xs_ft_now() - wait_start;
    xs_ft_add(XS_FT_SWEEP_DESC_WAIT, wait_start);
    xs_dev_lock_enter(&dev->lock);
    heaps = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)(dev->desc_heap_count ? dev->desc_heap_count : 1u) * sizeof(*heaps));
    if (heaps)
    {
        for (i = 0; i < dev->desc_heap_count; ++i)
        {
            struct xs_desc_heap *h = dev->desc_heaps[i];
            LONG refs;
            if (!h || h->immutable_views || !h->entries || h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) continue;
            do
            {
                if ((refs = ReadAcquire(&h->hdr.m_RefCount)) <= 0) break;
            } while (InterlockedCompareExchange(&h->hdr.m_RefCount, refs + 1, refs) != refs);
            if (refs > 0) heaps[n_heaps++] = h;
        }
    }
    LeaveCriticalSection(&dev->lock);
    xs_desc_unlock_global(dev);
    if (!heaps) goto fail;

    for (i = 0; i < n_heaps; ++i)
    {
        struct xs_desc_heap *h = heaps[i];
        UINT32 base, count = h->desc.NumDescriptors;
        const UINT32 chunk = 16384u;

        for (base = 0; base < count; base += chunk)
        {
            UINT32 end = min(base + chunk, count);
            wait_start = xs_ft_now();
            xs_desc_lock_global(dev);
            sweep->st.scan_desc_wait_ticks += xs_ft_now() - wait_start;
            xs_ft_add(XS_FT_SWEEP_DESC_WAIT, wait_start);
            if (h->is_detached && h->detached_ring)
                sweep->st.scan.cleared += xs_desc_sweep_detached_fenced_chunk_locked(
                        dev, h, base, end, sweep->now, under_pressure);
            xs_sweep_scan_heap_chunk(sweep->tab, mask, h, base, end, &sweep->st.scan);
            xs_desc_unlock_global(dev);
        }
        xs_desc_heap_release(h);
    }
    HeapFree(GetProcessHeap(), 0, heaps);

    /* Partition on the background worker. Under pressure keep the entire
     * eligible set, but inspect only a bounded slice at each present.
     * Keep raw_touch_ms current while a copy is still named by any descriptor so
     * its idle timer only begins after its last descriptor disappears. */
    {
        ULONGLONG eff_idle = xs_raw_idle_ms(dev);
        for (i = 0; i < cap; ++i)
        {
            const struct xs_sweep_mark *mark = &sweep->tab[i];
            struct xs_resource *r = mark->res;
            enum xs_raw_at at;

            if (!r) continue;
            at = xs_sweep_named_at(mark);
            if (!mark->cand && at != XS_RAW_AT_COUNT
                    && xs_sweep_detached_only(mark) == (__atomic_load_n(&r->raw_idle, __ATOMIC_ACQUIRE) == XS_RAW_DETACHED_ONLY))
            {
                __atomic_store_n(&r->raw_touch_ms, sweep->now, __ATOMIC_RELAXED);
                sweep->st.named[at]++;
                sweep->st.named_bytes[at] += r->raw_host_bytes;
            }
            else if (mark->cand && at == XS_RAW_AT_COUNT
                    && !(r->uav_depth_twin || r->uav_stencil_twin
                         || (r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                    && ReadAcquire(&r->hdr.m_RefCount) == 1
                    && __atomic_load_n(&r->raw_idle, __ATOMIC_ACQUIRE) == XS_RAW_UNNAMED
                    && __atomic_load_n(&r->raw_use_generation, __ATOMIC_ACQUIRE) == mark->use_generation)
            {
                ULONGLONG touch_ms = __atomic_load_n(&r->raw_touch_ms, __ATOMIC_RELAXED);
                ULONGLONG age = sweep->now > touch_ms ? sweep->now - touch_ms : 0;
                if (age < eff_idle)
                {
                    sweep->st.recent++;
                }
                else
                {
                    struct xs_sweep_drop_cand cand;
                    cand.res = r;
                    cand.use_generation = mark->use_generation;
                    cand.touch_ms = touch_ms;
                    xs_cand_heap_push(sweep->cands, &sweep->cand_count, capacity, cand, &sweep->st.recent);
                }
            }
            else
            {
                sweep->tab[sweep->count++] = *mark;
            }
        }
    }
    /* Sort the top-K max-heap into ascending touch_ms order (oldest first) via in-place heapsort. */
    if (sweep->cand_count > 1u)
    {
        UINT32 end;
        for (end = sweep->cand_count - 1u; end > 0; --end)
        {
            struct xs_sweep_drop_cand tmp = sweep->cands[0];
            sweep->cands[0] = sweep->cands[end];
            sweep->cands[end] = tmp;
            xs_cand_heap_sift_down(sweep->cands, end, 0);
        }
    }

    sweep->st.heaps = n_heaps;
    sweep->st.scan_ticks = xs_ft_now() - scan_start;
    xs_ft_add(XS_FT_SWEEP_SCAN, scan_start);
    return sweep;

fail:
    xs_free_raw_sweep(sweep);
    return NULL;
}

static void CALLBACK xs_raw_sweep_release_cb(PTP_CALLBACK_INSTANCE instance, void *context)
{
    struct xs_raw_sweep *sweep = context;
    struct xs_device *dev = sweep->dev;
    UINT32 i, j;

    /* Bound each critical section even when many copies span multiple pages. */
    if (dev)
    {
        for (i = 0; i < sweep->n_drop; i += 32u)
        {
            UINT32 end = min(i + 32u, sweep->n_drop);
            EnterCriticalSection(&dev->lock);
            for (j = i; j < end; ++j)
                xs_raw_index_remove(dev, sweep->drop[j]);
            LeaveCriticalSection(&dev->lock);
            SwitchToThread();
        }
    }
    for (i = 0; i < sweep->n_drop; ++i)
    {
        sweep->drop[i]->defer_host_release = true;   /* the host image leaves through the retire queue */
        sweep->drop[i]->swept_raw_release = true;
        xs_res_Release(sweep->drop[i]);
    }
    xs_free_raw_sweep(sweep);
    if (dev) xs_device_release(dev);
}

static struct xs_raw_sweep *xs_apply_raw_sweep(struct xs_device *dev, struct xs_raw_sweep *sweep, LONG64 t0)
{
    struct xs_sweep_stat *st = &sweep->st;
    struct xs_raw_sweep *next = NULL;
    UINT64 previous[2] = {st->dropped_bytes[0], st->dropped_bytes[1]};
    struct xs_sweep_mark *tab = sweep->tab;
    ULONGLONG now = sweep->now, eff_idle;
    UINT32 i, n_drop = 0;
    LONG64 wait_start, t_dl0, t_p1_0, t_tail0, t_dl_ticks, t_p1_ticks, t_tail_ticks;
    bool under_pressure;
    UINT32 drop_cap, end;

    /* Phase 1 (desc_global_lock + dev->lock): apply only state-changing entries (~1.7K)
     * and fast-unlink up to drop_cap oldest candidates from the worker's top-K heap. */
    wait_start = xs_ft_now();
    xs_desc_lock_global(dev);
    st->apply_desc_wait_ticks += xs_ft_now() - wait_start;
    xs_ft_add(XS_FT_SWEEP_DESC_WAIT, wait_start);
    t_dl0 = xs_ft_now();
    xs_dev_lock_enter(&dev->lock);
    t_p1_0 = xs_ft_now();
    t_dl_ticks = t_p1_0 - t_dl0;
    eff_idle = xs_raw_idle_ms(dev);
    under_pressure = xs_raw_sweep_under_pressure(dev);
    drop_cap = under_pressure ? 2048u : 1024u;
    if (drop_cap > XS_RAW_SWEEP_TOPK) drop_cap = XS_RAW_SWEEP_TOPK;

    AcquireSRWLockExclusive(&dev->raw_va_lock);
    for (i = 0; i < sweep->count; ++i)
    {
        struct xs_resource *r = tab[i].res;
        enum xs_raw_at at;
        LONG refs;
        ULONGLONG age, adj_idle;
        if (r->raw_index >= dev->raw_placed_count || dev->raw_placed_res[r->raw_index] != r
                || __atomic_load_n(&r->raw_use_generation, __ATOMIC_ACQUIRE) != tab[i].use_generation)
        {
            st->busy++;
            continue;
        }
        refs = r->hdr.m_RefCount;
        if (xs_static_upload_borrowed(dev, r)) refs = max(refs, 2);
        age = now > r->raw_touch_ms ? now - r->raw_touch_ms : 0;
        adj_idle = age >= eff_idle ? XS_RAW_IDLE_MS : 0;
        switch (xs_sweep_judge(&tab[i], refs, r->raw_idle == XS_RAW_UNNAMED, adj_idle))
        {
        case XS_SWEEP_NAMED:
            if (refs == 1 && !r->in_raw_dirty_list && xs_sweep_detached_only(&tab[i]))
            {
                /* Skip polling too. Recheck even unannounced CPU writes when a
                 * descriptor or cache lookup next makes the image reachable. */
                __atomic_store_n(&r->raw_deferred_dirty, true, __ATOMIC_RELEASE);
                __atomic_store_n(&r->raw_touch_ms, now, __ATOMIC_RELAXED);
                __atomic_store_n(&r->raw_idle, XS_RAW_DETACHED_ONLY, __ATOMIC_RELEASE);
            }
            else
                xs_raw_touch_locked(dev, r, now);
            at = xs_sweep_named_at(&tab[i]);
            st->named[at]++;
            st->named_bytes[at] += r->raw_host_bytes;
            break;
        case XS_SWEEP_BUSY:
            xs_raw_touch_locked(dev, r, now);
            st->busy++;
            break;
        case XS_SWEEP_FIRST:
            /* Start idle grace timer from the first sweep that observes zero descriptor refs. */
            __atomic_store_n(&r->raw_idle, XS_RAW_UNNAMED, __ATOMIC_RELEASE);
            __atomic_store_n(&r->raw_touch_ms, now, __ATOMIC_RELAXED);
            st->first++;
            break;
        case XS_SWEEP_RECENT:
            st->recent++;
            break;
        case XS_SWEEP_DROP:
            if (xs_raw_copy_holds_gpu_data(dev, r))
            {
                st->kept_gpu++;
                break;
            }
            if (n_drop >= drop_cap)
            {
                st->recent++;
                break;
            }
            if (!xs_raw_unlink_fast_locked(dev, r, tab[i].use_generation))
            {
                st->busy++;
                break;
            }
            st->dropped_bytes[r->raw_host_sysmem ? 1 : 0] += r->raw_host_bytes;
            sweep->drop[n_drop++] = r;
            break;
        }
    }
    end = min(sweep->cand_count, sweep->cursor + XS_RAW_SWEEP_TOPK);
    for (i = sweep->cursor; i < end && n_drop < drop_cap; ++i)
    {
        struct xs_resource *r = sweep->cands[i].res;
        UINT64 use_gen = sweep->cands[i].use_generation;
        ULONGLONG age;

        if (r->raw_index >= dev->raw_placed_count || dev->raw_placed_res[r->raw_index] != r
                || __atomic_load_n(&r->raw_use_generation, __ATOMIC_ACQUIRE) != use_gen
                || ReadAcquire(&r->hdr.m_RefCount) != 1
                || r->raw_idle != XS_RAW_UNNAMED
                || xs_static_upload_borrowed(dev, r))
        {
            st->busy++;
            continue;
        }
        age = now > r->raw_touch_ms ? now - r->raw_touch_ms : 0;
        if (age < eff_idle)
        {
            st->recent++;
            continue;
        }
        if (xs_raw_copy_holds_gpu_data(dev, r))
        {
            st->kept_gpu++;
            continue;
        }
        if (!xs_raw_unlink_fast_locked(dev, r, use_gen))
        {
            st->busy++;
            continue;
        }
        st->dropped_bytes[r->raw_host_sysmem ? 1 : 0] += r->raw_host_bytes;
        sweep->drop[n_drop++] = r;
    }
    ReleaseSRWLockExclusive(&dev->raw_va_lock);
    sweep->cursor = i;
    st->copies = dev->raw_placed_count;
    st->dropped += n_drop;
    dev->raw_dropped += n_drop;
    dev->raw_dropped_bytes[0] += st->dropped_bytes[0] - previous[0];
    dev->raw_dropped_bytes[1] += st->dropped_bytes[1] - previous[1];

    /* Weak view tokens must be invalid before another scanner can resolve
     * an evicted source, even if its final host release runs asynchronously. */
    for (i = 0; i < n_drop; ++i)
        if (sweep->drop[i]->texture_views)
            xs_release_texture_views_locked(sweep->drop[i]);

    /* Release desc_global_lock before Phase 2. Unlink static_upload and raw_dirty_list
     * synchronously under dev->lock. The release worker removes the range entries. */
    xs_desc_unlock_global(dev);
    t_tail0 = xs_ft_now();
    t_p1_ticks = t_tail0 - t_p1_0;
    for (i = 0; i < n_drop; ++i)
        xs_raw_unlink_lists_locked(dev, sweep->drop[i]);
    t_tail_ticks = xs_ft_now() - t_tail0;
    LeaveCriticalSection(&dev->lock);

    xs_ft_add(XS_FT_SWEEP, t0);
    {
        LARGE_INTEGER fq;
        double tot_ms;
        QueryPerformanceFrequency(&fq);
        tot_ms = fq.QuadPart ? 1000.0 * (double)(xs_ft_now() - t0) / (double)fq.QuadPart : 0.0;
        if (tot_ms > 10.0)
            WARN("RAW_SWEEP_SLOW f=%I64u total=%.1fms devlock=%.1fms p1=%.1fms tail=%.1fms n_drop=%u count=%u cand=%u\n",
                    dev->dbg_present_count, tot_ms,
                    1000.0 * (double)t_dl_ticks / (double)fq.QuadPart,
                    1000.0 * (double)t_p1_ticks / (double)fq.QuadPart,
                    1000.0 * (double)t_tail_ticks / (double)fq.QuadPart, n_drop, sweep->count, sweep->cand_count);
    }
    /* Only the unexamined suffix survives. Its cache references stay live
     * while raw_sweep_busy excludes a second collection. Recheck identity,
     * generation, ownership and age under the same locks on every slice.
     * The release callback exclusively owns this slice's drop array. */
    if (under_pressure && sweep->cursor < sweep->cand_count
            && (next = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*next))))
    {
        if ((next->drop = HeapAlloc(GetProcessHeap(), 0, XS_RAW_SWEEP_TOPK * sizeof(*next->drop))))
        {
            next->now = sweep->now;
            next->cands = sweep->cands;
            next->cand_count = sweep->cand_count;
            next->cursor = sweep->cursor;
            next->st = *st;
            next->apply_ticks = sweep->apply_ticks + xs_ft_now() - t0;
            sweep->cands = NULL;
        }
        else
        {
            HeapFree(GetProcessHeap(), 0, next);
            next = NULL;
        }
    }
    if (!next)
    {
        st->recent += sweep->cand_count - sweep->cursor;
        xs_raw_sweep_log(dev, st, sweep->apply_ticks + xs_ft_now() - t0);
    }

    /* Nobody else can find the dropped copies any more, and the reference of the cache is their last.
     * Offload raw_range_index removal + xs_res_Release() + sweep free to a threadpool worker. */
    sweep->dev = dev;
    sweep->n_drop = n_drop;
    if (n_drop)
    {
        xs_device_addref(dev);
        if (TrySubmitThreadpoolCallback(xs_raw_sweep_release_cb, sweep, NULL))
            return next;
        xs_device_release(dev);
        EnterCriticalSection(&dev->lock);
        for (i = 0; i < n_drop; ++i)
            xs_raw_index_remove(dev, sweep->drop[i]);
        LeaveCriticalSection(&dev->lock);
    }
    for (i = 0; i < n_drop; ++i)
    {
        sweep->drop[i]->defer_host_release = true;   /* the host image leaves through the retire queue */
        sweep->drop[i]->swept_raw_release = true;
        xs_res_Release(sweep->drop[i]);
    }
    xs_free_raw_sweep(sweep);
    return next;
}

static void CALLBACK xs_collect_raw_sweep_worker(TP_CALLBACK_INSTANCE *instance, void *context, TP_WORK *work)
{
    struct xs_device *dev = context;
    struct xs_raw_sweep *sweep = xs_collect_raw_sweep(dev);

    if (sweep)
        InterlockedExchangePointer((void **)&dev->raw_sweep_result, sweep);
    else
        InterlockedExchange(&dev->raw_sweep_busy, 0);
}

void xs_device_sweep_host_copies(struct xs_device *dev)
{
    const char *on = XS_GETENV("XS_RAW_SWEEP");
    const char *async = XS_GETENV("XS_RAW_SWEEP_ASYNC");
    struct xs_raw_sweep *sweep;
    ULONGLONG now;
    LONG64 t0;

    if (!dev || (on && !strcmp(on, "0")) || dev->dump_collect) return;
    if ((sweep = InterlockedExchangePointer((void **)&dev->raw_sweep_result, NULL)))
    {
        if ((sweep = xs_apply_raw_sweep(dev, sweep, xs_ft_now())))
            InterlockedExchangePointer((void **)&dev->raw_sweep_result, sweep);
        else
            InterlockedExchange(&dev->raw_sweep_busy, 0);
        return;
    }

    if (!dev->raw_placed_count || InterlockedCompareExchange(&dev->raw_sweep_busy, 1, 0)) return;
    now = GetTickCount64();
    if (now - dev->raw_sweep_ms < xs_raw_sweep_interval_ms(dev))
        goto done;
    dev->raw_sweep_ms = now;
    if (!async || strcmp(async, "0"))
    {
        if (!dev->raw_sweep_work)
            dev->raw_sweep_work = CreateThreadpoolWork(xs_collect_raw_sweep_worker, dev, NULL);
        if (dev->raw_sweep_work)
        {
            SubmitThreadpoolWork(dev->raw_sweep_work);
            return;
        }
    }
    if ((sweep = xs_collect_raw_sweep(dev)))
    {
        t0 = xs_ft_now();
        if ((sweep = xs_apply_raw_sweep(dev, sweep, t0)))
        {
            InterlockedExchangePointer((void **)&dev->raw_sweep_result, sweep);
            return;
        }
    }
done:
    InterlockedExchange(&dev->raw_sweep_busy, 0);
}

void xs_device_stop_host_sweep(struct xs_device *dev)
{
    if (dev->raw_sweep_work)
    {
        WaitForThreadpoolWorkCallbacks(dev->raw_sweep_work, TRUE);
        CloseThreadpoolWork(dev->raw_sweep_work);
    }
    xs_free_raw_sweep(dev->raw_sweep_result);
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

typedef HRESULT (__cdecl *PFN_XS_XG_COPY_INTO)(void *, void *, UINT32, UINT32, const void *, UINT32, UINT32);

bool xs_resource_tile_into_cpu(struct xs_device *dev, UINT64 src_va, UINT64 res_cookie,
        const void *linear_src, UINT32 row_pitch, UINT32 slice_pitch,
        UINT32 copy_off, void *extra_dst, UINT32 extra_bytes)
{
    struct xs_resource *res = NULL;
    volatile bool ok = false;

    if (!dev || !res_cookie || !linear_src || !row_pitch) return false;

    xs_dev_lock_enter(&dev->lock);
    if (src_va && dev->va_index.small_heads)
    {
        const struct xs_va_index *ix = &dev->va_index;
        UINT32 heads[3] = {
            ix->small_heads[xs_vai_hash(src_va >> 16, XS_VAI_SMALL_BITS)],
            ix->large_heads[xs_vai_hash(src_va >> 24, XS_VAI_LARGE_BITS)],
            ix->huge_head,
        };
        UINT32 k, e;
        for (k = 0; k < 3 && !res; ++k)
        {
            for (e = heads[k]; e; e = ix->ents[e].next)
            {
                struct xs_resource *cand = ix->ents[e].res;
                if ((UINT64)(UINT_PTR)cand == res_cookie && cand && xs_try_addref_locked(&cand->hdr))
                {
                    res = cand;
                    break;
                }
            }
        }
    }
    else if (!src_va)
    {
        UINT32 i;
        for (i = 0; i < dev->va_count; ++i)
        {
            struct xs_resource *cand = dev->va_nodes[i].res;
            if ((UINT64)(UINT_PTR)cand == res_cookie && cand && xs_try_addref_locked(&cand->hdr))
            {
                res = cand;
                break;
            }
        }
    }
    LeaveCriticalSection(&dev->lock);

    if (!res) return false;
    if (!slice_pitch)
        slice_pitch = row_pitch * (res->desc.Height ? res->desc.Height : 1u);
    if (res->cpu_ptr && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        bool have_xg = (res->xg_comp && res->xg_sub_count);
        if (!have_xg)
        {
            EnterCriticalSection(&dev->upload_lock);
            have_xg = ensure_resource_xg_layout(res);
            LeaveCriticalSection(&dev->upload_lock);
        }
        if (have_xg && res->xg_comp && !IsBadWritePtr(res->cpu_ptr,
                (SIZE_T)(res->size_bytes ? min(res->size_bytes, (UINT64)(1u << 20)) : 4096u)))
        {
            void *const *vt = *(void *const *const *)res->xg_comp;
            PFN_XS_XG_COPY_INTO pCopyInto = (PFN_XS_XG_COPY_INTO)vt[8];
            __TRY
            {
                HRESULT hr = pCopyInto(res->xg_comp, res->cpu_ptr, 0, 0, linear_src, row_pitch, slice_pitch);
                if (SUCCEEDED(hr))
                {
                    ok = true;
                    if (extra_dst && extra_bytes && (UINT64)copy_off + extra_bytes <= res->size_bytes)
                        memcpy(extra_dst, (const BYTE *)res->cpu_ptr + copy_off, extra_bytes);
                }
            }
            __EXCEPT_PAGE_FAULT
            {
                ok = false;
            }
            __ENDTRY
        }
    }
    ID3D12Resource_Release((ID3D12Resource *)res);
    return ok;
}

static HRESULT WINAPI xs_res_Map(struct xs_resource *r, UINT subres, const D3D12_RANGE *read_range, void **ppData)
{
    if (!ppData) return E_POINTER;
    if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        TRACE("Map TEXTURE %p sub=%u (%llux%u fmt=%u placed=%u)\n",
                r, subres, (unsigned long long)r->desc.Width, r->desc.Height, (UINT)r->desc.Format, r->is_placed_x ? 1u : 0u);
    if (r->is_placed_x && r->cpu_ptr)
    {
        if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
                && __atomic_load_n(&r->gpu_written, __ATOMIC_ACQUIRE))
        {
            __atomic_store_n(&r->cpu_read_mapped, true, __ATOMIC_RELEASE);
        }
        else if (!read_range || read_range->End <= read_range->Begin)
        {
            r->cpu_dirty = true;
            r->last_change_ms = GetTickCount64();
        }
        *ppData = r->cpu_ptr;
        return S_OK;
    }
    if (r->host_res)
    {
        HRESULT hr = ID3D12Resource_Map(r->host_res, subres, read_range, ppData);
        UINT64 info = __atomic_load_n(&r->dbg_meter_copy, __ATOMIC_RELAXED);
        if (info)
        {
            UINT64 offset = info >> 8;
            UINT bytes = info & 0xff;
            UINT32 data[20] = {0};
            bool sampled = SUCCEEDED(hr) && *ppData && !subres && bytes <= sizeof(data)
                    && (!read_range || (read_range->Begin <= offset && read_range->End >= offset + bytes));
            if (sampled) memcpy(data, (const BYTE *)*ppData + offset, bytes);
            WARN("METER_MAP f=%I64u va=%#I64x sub=%u hr=%#x offset=%I64u bytes=%u sampled=%u"
                    " words=[%08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x"
                    " | %08x %08x %08x %08x | %08x %08x %08x %08x]\n",
                    r->dev->dbg_present_count, r->xbox_va, subres, (unsigned)hr, offset, bytes, sampled,
                    data[0], data[1], data[2], data[3], data[4], data[5], data[6], data[7],
                    data[8], data[9], data[10], data[11], data[12], data[13], data[14], data[15],
                    data[16], data[17], data[18], data[19]);
        }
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
        if ((written_range && written_range->End <= written_range->Begin)
                || (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
                    && __atomic_load_n(&r->gpu_written, __ATOMIC_ACQUIRE)))
            return;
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
            &clean, init_state, cv_ptr, !(heap_flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY)
            && !(xs_hw_rt_requested() && init_state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE));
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
        if (hp.Type == D3D12_HEAP_TYPE_DEFAULT && clean.Width > 0
                && !(xs_hw_rt_requested() && init_state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE))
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

    /* A placed buffer can be written by a GPU copy even without ALLOW_UNORDERED_ACCESS.
     * Use the CPU shadow to upload only changed title bytes and keep shader bindings on the
     * same backing that the copy writes. Refreshing a mapped upload during a bind can race
     * the copy and put old title bytes over the GPU's result. */
    cv_ptr = sanitize_clear_value(&clean, clear_val, &cv_tmp);
    if (init_state == D3D12_RESOURCE_STATE_COMMON && xs_sparse_create_buffer(r, &clean))
        hr = S_OK;
    else
        hr = xs_alloc_title_resource(dev, r, &hp, D3D12_HEAP_FLAG_NONE, &clean, init_state, cv_ptr, true);
    if (FAILED(hr))
    {
        WARN("CreatePlacedResourceX host backing failed (dim=%u, fmt=%u, w=%llu, h=%u, va=%#llx) hr=%#x\n",
                clean.Dimension, clean.Format, (unsigned long long)clean.Width, clean.Height,
                (unsigned long long)va, (unsigned)hr);
    }
    else if (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        r->host_va = ID3D12Resource_GetGPUVirtualAddress(r->host_res);
        if (clean.Width && !r->sparse)
            xs_enqueue_zero_buf(dev, r->host_res, clean.Width);
        if (r->cpu_ptr && clean.Width && !r->sparse)
        {
            /* Keep small CPU-only shadows off the virtual allocation path.
             * Large shadows benefit from lazily committed zero pages. */
            if (clean.Width <= 4096)
            {
                r->uav_buf_shadow = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, clean.Width);
                r->uav_shadow_on_heap = !!r->uav_buf_shadow;
            }
            if (!r->uav_buf_shadow)
                r->uav_buf_shadow = VirtualAlloc(NULL, (SIZE_T)clean.Width, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (r->uav_buf_shadow)
            {
                r->uav_shadow_pristine = !r->uav_shadow_on_heap;
                xs_try_enable_uav_write_watch(r);
                InterlockedIncrement(&dev->placed_uav_buf_count);
                r->cpu_dirty = true;
            }
        }
    }
    else if (r->cpu_ptr && !(clean.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
    {
        /* The pre-submit pass stages each resident mip. */
        r->cpu_dirty = true;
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

#define XS_STATIC_UPLOAD_WINDOW_SIZE 4096u

/* A scattered workload keeps its narrow mirrors. Admit a full page only
 * once several distinct static views already use it. The raw cache lock
 * protects the index and the views' upload registration. */
static bool xs_admit_static_upload_window_locked(const struct xs_device *dev, UINT64 base)
{
    const struct xs_va_index *ix = &dev->raw_range_index;
    UINT32 i, views = 0, bytes = 0;
    UINT64 end = base + XS_STATIC_UPLOAD_WINDOW_SIZE;

    if (!ix->small_heads) return false;
    i = ix->small_heads[xs_vai_hash(base >> 16, XS_VAI_SMALL_BITS)];
    for (; i; i = ix->ents[i].next)
    {
        const struct xs_va_index_ent *entry = &ix->ents[i];

        if (entry->base < base || entry->base >= end || entry->size > end - entry->base
                || !entry->res->static_upload_prev) continue;
        bytes += entry->size;
        if (++views >= 3 && bytes >= 256) return true;
    }
    return false;
}

enum xs_raw_view_kind
{
    XS_RAW_VIEW,
    XS_RAW_SPARSE_VIEW,
    XS_RAW_STATIC_UPLOAD_WINDOW,
};

/* Caller holds dev->lock or raw_va_lock shared. Take a reference before
 * releasing either lock. Replaying a deferred upload requires dev->lock. */
static struct xs_resource *xs_acquire_cached_raw_view(struct xs_device *dev, UINT32 bucket, UINT64 va,
        const D3D12_RESOURCE_DESC *desc, UINT32 req_base_mip, enum xs_raw_view_kind kind, bool shared)
{
    struct xs_resource *r;

    if (!dev->raw_va_buckets) return NULL;
    for (r = dev->raw_va_buckets[bucket]; r; r = r->raw_hash_next)
    {
        if (r->xbox_va != va || !!r->sparse != (kind == XS_RAW_SPARSE_VIEW)
                || r->static_upload_window != (kind == XS_RAW_STATIC_UPLOAD_WINDOW)
                || r->host_base_mip > req_base_mip)
            continue;
        if (r->desc.Dimension != desc->Dimension || r->desc.Width != desc->Width
                || r->desc.Height != desc->Height || r->desc.DepthOrArraySize != desc->DepthOrArraySize
                || r->desc.MipLevels != desc->MipLevels || r->desc.Format != desc->Format
                || r->desc.SampleDesc.Count != desc->SampleDesc.Count || r->desc.Layout != desc->Layout
                || ((r->desc.Flags ^ desc->Flags) & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
            continue;

        if (shared && __atomic_load_n(&r->raw_idle, __ATOMIC_ACQUIRE))
            return NULL;
        xs_raw_ref_locked(shared ? NULL : dev, r, GetTickCount64());
        InterlockedIncrement(&dev->raw_stat_hit);
        return r;
    }
    return NULL;
}

/* dev->lock held. Prefer a compatible title resource, which may contain
 * newer GPU writes than a host copy at the same address. */
static struct xs_resource *xs_acquire_raw_view_locked(struct xs_device *dev, UINT32 bucket, UINT64 va,
        const D3D12_RESOURCE_DESC *desc, DXGI_FORMAT view_fmt, UINT32 req_base_mip, enum xs_raw_view_kind kind)
{
    struct xs_resource *exact[32];
    UINT32 i, n_exact;

    n_exact = kind == XS_RAW_VIEW ? xs_va_lookup_exact(dev, va, exact, ARRAY_SIZE(exact)) : 0;
    for (i = 0; i < n_exact; ++i)
    {
        struct xs_resource *cand = exact[i];
        if (!cand || cand->xbox_va != va || cand->desc.Dimension != desc->Dimension || !cand->host_res)
            continue;
        if (cand->host_base_mip > req_base_mip)
            continue;
        if (cand->desc.Width == desc->Width
                && (cand->desc.Height ? cand->desc.Height : 1u) == desc->Height
                && (cand->desc.DepthOrArraySize ? cand->desc.DepthOrArraySize : 1u) == desc->DepthOrArraySize
                && cand->desc.SampleDesc.Count == desc->SampleDesc.Count
                && (desc->MipLevels == 0 || cand->desc.MipLevels == 0 || cand->desc.MipLevels == desc->MipLevels)
                && xs_formats_compatible(cand->desc.Format, view_fmt))
        {
            /* If UAV is requested, ensure candidate supports UAV */
            if ((desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                    && !(cand->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                continue;
            /* If non-raw title resource has exact concrete format mismatch with view_fmt,
             * only reuse if typeless or ALLOW_UNORDERED_ACCESS (vkd3d sets MUTABLE_FORMAT_BIT). */
            if (!cand->is_raw_placed && view_fmt != DXGI_FORMAT_UNKNOWN
                    && xs_sanitize_format(cand->desc.Format) != xs_sanitize_format(view_fmt)
                    && !(cand->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                    && xs_sanitize_format(cand->desc.Format) != xs_format_to_typeless(xs_sanitize_format(cand->desc.Format)))
                continue;
            if (cand->is_raw_placed)
            {
                xs_raw_ref_locked(dev, cand, GetTickCount64());
                InterlockedIncrement(&dev->raw_stat_hit);
            }
            else
            {
                if (!xs_try_addref_locked(&cand->hdr)) continue;
            }
            return cand;
        }
    }

    return xs_acquire_cached_raw_view(dev, bucket, va, desc, req_base_mip, kind, false);
}

/* Lazily resolve or create a host Vulkan texture backing for CreatePlacedRawShaderResourceViewX / UAVX.
 * First reuses any title-created placed texture at exact VA (so GPU-written RTs/copies are sampled directly!),
 * then reuses a cached raw-placed texture for (va, normalized rdesc), otherwise creates & caches one. */
static struct xs_resource *xs_resource_get_or_create_raw_view(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va,
        const D3D12_RESOURCE_DESC *rdesc, DXGI_FORMAT view_fmt, UINT32 req_base_mip, enum xs_raw_view_kind kind)
{
    const bool sparse_srv = kind == XS_RAW_SPARSE_VIEW, upload_window = kind == XS_RAW_STATIC_UPLOAD_WINDOW;
    D3D12_RESOURCE_DESC norm, clean;
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    struct xs_resource *r, *existing;
    struct xs_resource *exact[32];
    UINT32 n_exact, bucket;
    HRESULT hr;

    if (!dev || !va || !rdesc)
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
    bucket = xs_raw_view_hash(va, norm.Width);

    /* Most streamed texture lookups need only the shared cache lock. */
    n_exact = kind == XS_RAW_VIEW ? xs_va_lookup_exact(dev, va, exact, ARRAY_SIZE(exact)) : 0;
    if (!n_exact && __atomic_load_n(&dev->raw_va_buckets, __ATOMIC_ACQUIRE))
    {
        AcquireSRWLockShared(&dev->raw_va_lock);
        existing = xs_acquire_cached_raw_view(dev, bucket, va, &norm, req_base_mip, kind, true);
        ReleaseSRWLockShared(&dev->raw_va_lock);
        if (existing) return existing;
    }

    xs_dev_lock_enter(&dev->lock);
    existing = xs_acquire_raw_view_locked(dev, bucket, va, &norm, view_fmt, req_base_mip, kind);
    if (existing || (upload_window && !xs_admit_static_upload_window_locked(dev, va)))
    {
        LeaveCriticalSection(&dev->lock);
        return existing;
    }
    LeaveCriticalSection(&dev->lock);

    /* Allocation and the initial upload can block. Keep them outside dev->lock. */
    r = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*r));
    if (!r) return NULL;
    r->hdr.m_pFunction = g_xs_resource_vtbl;
    r->hdr.m_RefCount = 1;
    r->raw_index = ~0u;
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
    r->static_upload_window = upload_window;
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

    r->size_bytes = clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? norm.Width
            : estimate_resource_bytes(dev, &r->desc);

    if (sparse_srv)
    {
        if (!xs_sparse_create_buffer(r, &clean))
        {
            xs_resource_free_body(r, false, false);
            return NULL;
        }
        r->current_state = D3D12_RESOURCE_STATE_COMMON;
        r->host_va = ID3D12Resource_GetGPUVirtualAddress(r->host_res);
        r->cpu_dirty = false;
        hr = S_OK;
    }
    else if (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        UINT64 available = readable_bytes_at(r->cpu_ptr, norm.Width);
        if (available < norm.Width)
        {
            xs_resource_free_body(r, false, false);
            return NULL;
        }
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        r->heap_props = hp;
        r->current_state = D3D12_RESOURCE_STATE_GENERIC_READ;
        hr = xs_pool_alloc_placed(dev, r, &clean, r->current_state, NULL, XS_POOL_UPLOAD, NULL);
        if (FAILED(hr))
            hr = xs_dbg_ccr(__LINE__, dev, &hp, D3D12_HEAP_FLAG_NONE, &clean, r->current_state,
                    NULL, &IID_ID3D12Resource, (void **)&r->host_res);
        if (SUCCEEDED(hr))
        {
            r->upload_res = r->host_res;
            r->host_va = ID3D12Resource_GetGPUVirtualAddress(r->host_res);
            hr = ID3D12Resource_Map(r->host_res, 0, NULL, &r->mapped_upload_ptr);
            if (SUCCEEDED(hr) && r->host_pool_idx == XS_MEM_POOL_RAW_SRV)
            {
                r->host_va += r->host_pool_off;
                r->mapped_upload_ptr = (BYTE *)r->mapped_upload_ptr + r->host_pool_off;
            }
        }
        if (SUCCEEDED(hr))
        {
            if (!xs_seed_raw_upload(r, available))
                hr = E_FAIL;
            else
            {
                r->cpu_dirty = false;
                xs_audit_typed_upload(r, "create", true);
            }
        }
        if (FAILED(hr)) { xs_resource_free_body(r, false, false); return NULL; }
    }
    else hr = xs_pool_alloc_placed(dev, r, &clean, r->current_state, NULL, XS_POOL_DEFAULT, NULL);
    if (FAILED(hr) || !r->host_res)
        hr = xs_alloc_title_resource(dev, r, &hp, D3D12_HEAP_FLAG_NONE, &clean, r->current_state, NULL, false);
    if ((FAILED(hr) || !r->host_res) && clean.Format != xs_sanitize_format(norm.Format))
    {
        clean.Format = xs_sanitize_format(norm.Format);
        r->host_desc = clean;
        hr = xs_pool_alloc_placed(dev, r, &clean, r->current_state, NULL, XS_POOL_DEFAULT, NULL);
        if (FAILED(hr) || !r->host_res)
            hr = xs_alloc_title_resource(dev, r, &hp, D3D12_HEAP_FLAG_NONE, &clean, r->current_state, NULL, false);
    }
    if (FAILED(hr) || !r->host_res)
    {
        WARN("Raw placed texture host backing failed (dim=%u fmt=%u view_fmt=%u %llux%ux%u mips=%u layout=%#x va=%#llx) hr=%#x\n",
                clean.Dimension, clean.Format, view_fmt, (unsigned long long)clean.Width, clean.Height,
                clean.DepthOrArraySize, clean.MipLevels, (unsigned)norm.Layout, (unsigned long long)va, (unsigned)hr);
        xs_resource_free_body(r, false, false);
        return NULL;
    }

    /* Physical banks account for sparse backing independently of view count. */
    if (!r->sparse)
    {
        r->raw_host_bytes = r->host_is_pooled ? r->host_pool_size : estimate_resource_bytes(dev, &r->host_desc);
        r->raw_host_sysmem = r->host_in_sysmem
                || (!r->host_is_pooled && clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    }

    xs_dev_lock_enter(&dev->lock);
    /* A concurrent creator may have published while we were allocating.
     * Recheck under the insertion lock before exposing a second backing
     * for the same view. No descriptor has seen our private copy yet. */
    existing = xs_acquire_raw_view_locked(dev, bucket, va, &norm, view_fmt, req_base_mip, kind);
    if (existing)
    {
        LeaveCriticalSection(&dev->lock);
        xs_resource_free_body(r, false, false);
        return existing;
    }
    if (!dev->raw_va_buckets)
    {
        struct xs_resource **buckets = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                XS_RAW_HASH_BUCKETS * sizeof(dev->raw_va_buckets[0]));
        if (!buckets)
        {
            LeaveCriticalSection(&dev->lock);
            xs_resource_free_body(r, false, false);
            return NULL;
        }
        AcquireSRWLockExclusive(&dev->raw_va_lock);
        __atomic_store_n(&dev->raw_va_buckets, buckets, __ATOMIC_RELEASE);
        ReleaseSRWLockExclusive(&dev->raw_va_lock);
    }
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
    if (dev->raw_placed_count == dev->raw_placed_cap)
    {
        LeaveCriticalSection(&dev->lock);
        xs_resource_free_body(r, false, false);
        return NULL;
    }
    r->raw_index = dev->raw_placed_count;
    dev->raw_placed_res[dev->raw_placed_count++] = r;
    if (!xs_vai_insert(&dev->raw_range_index, va, r->size_bytes, r, 0, NULL, &r->raw_range_head))
        dev->raw_range_incomplete = true;
    dev->raw_host_bytes[r->raw_host_sysmem ? 1u : 0u] += r->raw_host_bytes;
    if (r->raw_host_sysmem && r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        dev->raw_tex_sysmem_bytes += r->raw_host_bytes;
    if (!dev->raw_va_min || va < dev->raw_va_min) dev->raw_va_min = va;
    if (va + r->size_bytes > dev->raw_va_max) dev->raw_va_max = va + r->size_bytes;
    xs_raw_enqueue_dirty_locked(dev, r);
    xs_raw_ref_locked(dev, r, GetTickCount64());
    InterlockedIncrement(&dev->raw_stat_new);

    /* Publish to shared-lock readers only after all bookkeeping is ready. */
    AcquireSRWLockExclusive(&dev->raw_va_lock);
    r->raw_hash_next = dev->raw_va_buckets[bucket];
    r->raw_hash_prev = &dev->raw_va_buckets[bucket];
    if (r->raw_hash_next) r->raw_hash_next->raw_hash_prev = &r->raw_hash_next;
    dev->raw_va_buckets[bucket] = r;
    ReleaseSRWLockExclusive(&dev->raw_va_lock);
    LeaveCriticalSection(&dev->lock);

    TRACE("Created raw placed resource %p va=%#llx (%ux%ux%u mips=%u fmt=%u layout=%#x size=%#llx)\n",
            r, (unsigned long long)va, (UINT32)norm.Width, norm.Height, norm.DepthOrArraySize,
            norm.MipLevels, norm.Format, (unsigned)norm.Layout, (unsigned long long)r->size_bytes);
    return r;
}

struct xs_resource *xs_resource_get_or_create_raw(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va,
        const D3D12_RESOURCE_DESC *rdesc, DXGI_FORMAT view_fmt, UINT32 req_base_mip)
{
    return xs_resource_get_or_create_raw_view(dev, va, rdesc, view_fmt, req_base_mip, XS_RAW_VIEW);
}

static bool xs_has_private_placed_buffer(const struct xs_resource *res)
{
    return res && !res->sparse && res->is_placed_x && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
}

static bool xs_va_bucket_has_private_buffer(const struct xs_va_index *ix, UINT32 head, UINT64 start, UINT64 end)
{
    for (; head; head = ix->ents[head].next)
    {
        const struct xs_va_index_ent *entry = &ix->ents[head];

        if (xs_va_overlaps(entry->base, entry->size, start, end) && xs_has_private_placed_buffer(entry->res))
            return true;
    }
    return false;
}

/* dev->lock held. Keep the wide and incomplete cases on the canonical registry. */
static bool xs_va_has_private_buffer_overlap(const struct xs_device *dev, UINT64 start, UINT64 end)
{
    const struct xs_va_index *ix = &dev->va_index;
    UINT64 page;
    UINT32 i;

    if (!dev->va_range_incomplete && ix->small_heads && end - start <= (8ull << 20))
    {
        for (page = start >> 16; page <= (end - 1) >> 16; ++page)
            if (xs_va_bucket_has_private_buffer(ix, ix->small_heads[xs_vai_hash(page, XS_VAI_SMALL_BITS)], start, end))
                return true;
        for (page = start >> 24; page <= (end - 1) >> 24; ++page)
            if (xs_va_bucket_has_private_buffer(ix, ix->large_heads[xs_vai_hash(page, XS_VAI_LARGE_BITS)], start, end))
                return true;
        return xs_va_bucket_has_private_buffer(ix, ix->huge_head, start, end);
    }

    for (i = 0; i < dev->va_count; ++i)
    {
        const struct xs_va_node *node = &dev->va_nodes[i];

        if (xs_va_overlaps(node->base, node->size, start, end) && xs_has_private_placed_buffer(node->res))
            return true;
    }
    return false;
}

struct xs_resource *xs_resource_get_or_create_static_upload_window(struct xs_device *dev, UINT64 va, UINT32 size)
{
    const UINT64 prefix = va % XS_STATIC_UPLOAD_WINDOW_SIZE, base = va - prefix;
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = XS_STATIC_UPLOAD_WINDOW_SIZE,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_resource *res;
    bool overlap;

    if (!dev->supports_static_upload_srv_range || !base || base > UINT64_MAX - XS_STATIC_UPLOAD_WINDOW_SIZE
            || !size || size >= XS_STATIC_UPLOAD_WINDOW_SIZE || size > XS_STATIC_UPLOAD_WINDOW_SIZE - prefix
            || (va & 15) || !dev->supports_static_upload_srv_range(dev->host_dev0, prefix, size))
        return NULL;

    /* A registered placed buffer can own newer GPU bytes for this range. */
    xs_dev_lock_enter(&dev->lock);
    overlap = xs_va_has_private_buffer_overlap(dev, va, va + size);
    LeaveCriticalSection(&dev->lock);
    if (overlap || !(res = xs_resource_get_or_create_raw_view(dev, base, &desc, DXGI_FORMAT_UNKNOWN, 0,
            XS_RAW_STATIC_UPLOAD_WINDOW))) return NULL;

    if (readable_bytes_at((const void *)(UINT_PTR)base, XS_STATIC_UPLOAD_WINDOW_SIZE) != XS_STATIC_UPLOAD_WINDOW_SIZE)
    {
        IUnknown_Release((IUnknown *)res);
        return NULL;
    }
    return res;
}

struct xs_resource *xs_resource_get_or_create_sparse_srv(struct xs_device *dev, UINT64 va, UINT64 size, bool whole_tiles)
{
    const UINT64 alignment = whole_tiles ? D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT
            : D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    const UINT64 prefix = va % alignment;
    D3D12_RESOURCE_DESC desc = {0};
    UINT64 end;
    bool overlap;

    if (!size || size > UINT64_MAX - va
            || !xs_sparse_supports_srv_range(dev, prefix, size)) return NULL;

    /* A placed buffer with its own backing can hold GPU writes outside the physical bank. */
    xs_dev_lock_enter(&dev->lock);
    overlap = xs_va_has_private_buffer_overlap(dev, va, va + size);
    LeaveCriticalSection(&dev->lock);
    if (overlap) return NULL;

    end = va + size;
    if (whole_tiles)
    {
        /* Static descriptors covering the same guest tiles share one
         * sparse buffer. Each still exposes only its own byte range. */
        if (end > UINT64_MAX - (alignment - 1)) return NULL;
        end = (end + alignment - 1) & ~(alignment - 1);
    }

    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = end - (va - prefix);
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return xs_resource_get_or_create_raw_view(dev, va - prefix, &desc, DXGI_FORMAT_UNKNOWN, 0, XS_RAW_SPARSE_VIEW);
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
                xs_resource_free_body(dev->raw_placed_res[i], false, false);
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
    dev->static_upload_views = NULL;
    dev->static_upload_watch_views = NULL;
    dev->static_upload_bytes = 0;
    dev->static_upload_count = 0;
    dev->static_upload_watch_count = 0;
    dev->wbuf_private_count = 0;
    if (dev->static_upload_cache) HeapFree(GetProcessHeap(), 0, dev->static_upload_cache);
    dev->static_upload_cache = NULL;
    dev->static_upload_cache_capacity = 0;
    dev->static_upload_cache_count = 0;
    if (dev->raw_range_index.ents) HeapFree(GetProcessHeap(), 0, dev->raw_range_index.ents);
    if (dev->raw_range_index.small_heads) VirtualFree(dev->raw_range_index.small_heads, 0, MEM_RELEASE);
    if (dev->raw_range_index.large_heads) VirtualFree(dev->raw_range_index.large_heads, 0, MEM_RELEASE);
    memset(&dev->raw_range_index, 0, sizeof(dev->raw_range_index));
    dev->raw_range_incomplete = false;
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

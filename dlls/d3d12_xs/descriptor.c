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
#include "vkd3d.h"
#include "wine/exception.h"
#include "wine/gameos_memory.h"
#if defined(__x86_64__) && !defined(__arm64ec__)
#include <immintrin.h>
#endif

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

#define XS_DESC_WATCH_SLOTS 128u
#define XS_DESC_WATCH_INITIAL_PAGES 16384u
#define XS_DESC_WATCH_BASE_PAGES 8192u
#define XS_DESC_WATCH_MAX_PAGES 16384u
/* watch_page_map uses zero for unseen blocks and one-based retained indices. */
#define XS_DESC_WATCH_EVICTED UINT16_MAX
#define XS_DESC_WATCH_RETRY 16u
#define XS_DESC_TABLE_CACHE_BITS 11u
#define XS_DESC_TABLE_INLINE_MIRRORS 8u
#define XS_DESC_TABLE_MIRRORS 128u

struct xs_desc_table_page
{
    UINT64 epoch;
    UINT32 host_index;
    UINT32 pool_generation;
};

struct xs_desc_table_mirror
{
    struct xs_stage_ref ref;
    struct gameos_read_epoch epoch;
};

struct xs_desc_va_regions
{
    UINT16 slots[16];
    UINT8 count;
};

struct xs_desc_va_dependency
{
    struct xs_va_range range;
    struct xs_desc_va_regions regions;
};

struct xs_desc_table_binding
{
    SRWLOCK lock;
    UINT32 first, count, live_count;
    bool certified;
    bool full_range;
    bool has_texture_epoch;
    LONG stage_epoch;
    LONG64 va_generation;
    UINT64 texture_epoch;
    struct xs_desc_va_dependency va;
    struct xs_desc_table_page pages[(XS_DESC_MAX_SYNC_SLOTS >> XS_DESC_PAGE_SHIFT) + 1];
    UINT64 synced_mask[(XS_DESC_MAX_SYNC_SLOTS + 63) / 64];
    UINT64 live_slots[(XS_DESC_MAX_SYNC_SLOTS + 63) / 64];
    UINT32 mirror_count;
    struct xs_desc_table_mirror mirrors[XS_DESC_TABLE_INLINE_MIRRORS];
    struct xs_desc_table_mirror *large_mirrors;
    UINT64 mirror_certificate;
    struct gameos_read_epoch mirror_epochs[4];
    UINT32 mirror_epoch_count;
    BYTE *records;
};

struct xs_desc_table_cache
{
    struct xs_desc_table_binding entries[1u << XS_DESC_TABLE_CACHE_BITS];
    UINT64 *published_slots;
    LONG64 epochs[];
};

/* desc_lock serializes publishers. An odd epoch means a table has been
 * certified on this page. End that epoch before changing any host slot. */
static inline void xs_desc_invalidate_table_slot(struct xs_desc_heap *h, UINT32 idx)
{
    LONG64 *epoch;

    if (!h->table_cache) return;
    epoch = &h->table_cache->epochs[idx >> XS_DESC_PAGE_SHIFT];
    if (ReadAcquire64(epoch) & 1) InterlockedIncrement64(epoch);
}

enum xs_desc_watch_state
{
    XS_DESC_WATCH_RECHECK,
    XS_DESC_WATCH_ACCEPTED,
    XS_DESC_WATCH_MAPPED,
};

/* A bounded history of records accepted by the watched-heap scan.
 * Protected by desc_lock, including invalidation by other publishers. */
struct xs_desc_watch_page
{
    UINT32 page_id;
    UINT16 bypass;
    bool primed;
    UINT32 host_page;
    UINT32 pool_generation;
    UINT64 va_generation;
    struct xs_va_range va_range;
    UINT64 accepted[XS_DESC_WATCH_SLOTS / 64];
    UINT64 mapped[XS_DESC_WATCH_SLOTS / 64];
    UINT32 records[XS_DESC_WATCH_SLOTS][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)];
    struct xs_desc_va_regions va_regions;
};

/* A byte copy of a texture token can be resident in many heaps. Index the
 * published slots, not the guest bytes (which may already have changed).
 * A slot belongs to at most one chain. All links are one-based and live in
 * the heap, so copying an entry never copies list membership. */
struct xs_texture_link
{
    UINT32 prev, next, bucket;
};

struct xs_texture_index
{
    struct { SRWLOCK lock; BYTE pad[64 - sizeof(SRWLOCK)]; } locks[XS_DESC_STRIPE_COUNT];
    UINT32 stripes, mask;
    UINT32 *heads;
    struct xs_texture_link slots[];
};

/* Group a cache line of bucket heads per stripe. Writers updating a hot
 * owner use independent lines, while revocation visits a compact run. */
#define XS_TEXTURE_HEADS_PER_LINE 16u
static inline UINT32 xs_texture_bucket(const struct xs_texture_index *index, const struct xs_resource *res)
{
    UINT_PTR key = (UINT_PTR)res >> 4;
    UINT32 hash = (key ^ (key >> 13) ^ (key >> 23)) & index->mask;
    UINT32 offset = hash % XS_TEXTURE_HEADS_PER_LINE;

    return (hash - offset) * index->stripes + offset + 1;
}

static void xs_unlink_texture_slot(struct xs_texture_index *index, struct xs_texture_link *slot)
{
    UINT32 prev = slot->prev;

    if (prev) index->slots[prev - 1].next = slot->next;
    else index->heads[slot->bucket - 1] = slot->next;
    if (slot->next) index->slots[slot->next - 1].prev = prev;
    slot->prev = slot->next = slot->bucket = 0;
}

static inline void xs_track_texture_slot(struct xs_desc_heap *h, UINT32 idx, const struct xs_desc_entry *entry)
{
    struct xs_texture_index *index = h->texture_index;
    struct xs_texture_link *slot;
    SRWLOCK *lock = NULL;
    UINT32 bucket;

    if (!index || h->immutable_views) return;
    slot = &index->slots[idx];
    bucket = entry->explicit_owner ? xs_texture_bucket(index, entry->explicit_owner) : 0;

    /* For a given heap, pages congruent modulo XS_DESC_STRIPE_COUNT
     * share a destination lock. Put their links in the same partition
     * so concurrent publishers never touch each other's neighbours.
     * Detached snapshots are written under the source lock instead and
     * still need a separate chain lock. Revocation owns all stripes. */
    if (bucket && index->stripes > 1)
        bucket += ((idx >> XS_DESC_PAGE_SHIFT) & XS_DESC_STRIPE_MASK) * XS_TEXTURE_HEADS_PER_LINE;
    if (slot->bucket == bucket) return;
    if (slot->bucket)
    {
        if (index->stripes == 1)
        {
            lock = &index->locks[slot->bucket & XS_DESC_STRIPE_MASK].lock;
            AcquireSRWLockExclusive(lock);
        }
        xs_unlink_texture_slot(index, slot);
        if (lock) ReleaseSRWLockExclusive(lock);
    }
    if (!bucket) return;
    if (index->stripes == 1)
    {
        lock = &index->locks[bucket & XS_DESC_STRIPE_MASK].lock;
        AcquireSRWLockExclusive(lock);
    }
    if (index->heads[bucket - 1] == idx + 1)
    {
        slot->prev = 0;
        slot->bucket = bucket;
        if (lock) ReleaseSRWLockExclusive(lock);
        return;
    }
    slot->prev = 0;
    slot->next = index->heads[bucket - 1];
    if (slot->next) index->slots[slot->next - 1].prev = idx + 1;
    slot->bucket = bucket;
    index->heads[bucket - 1] = idx + 1;
    if (lock) ReleaseSRWLockExclusive(lock);
}

static inline void xs_desc_track_sweep_slot(struct xs_desc_heap *h, UINT32 idx)
{
    const struct xs_desc_entry *entry;

    if (!h->entries || h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return;
    entry = &h->entries[idx];
    xs_track_texture_slot(h, idx, entry);
    if (h->raw_copy_slots)
    {
        UINT64 bit = 1ull << (idx % 64), *word = &h->raw_copy_slots[idx / 64];

        if (entry->raw_copy)
            __atomic_fetch_or(word, bit, __ATOMIC_RELAXED);
        else if (__atomic_load_n(word, __ATOMIC_RELAXED) & bit)
            __atomic_fetch_and(word, ~bit, __ATOMIC_RELAXED);
    }

    /* A descriptor copy or page population can expose a dormant image without
     * a cache lookup, even when allocation of the optional bitmap failed. */
    if (!h->immutable_views && entry->raw_copy && entry->res)
    {
        __atomic_fetch_add(&entry->res->raw_use_generation, 1, __ATOMIC_RELEASE);
        if (__atomic_load_n(&entry->res->raw_idle, __ATOMIC_ACQUIRE))
            xs_raw_reactivate(h->dev, entry->res);
    }
}

static inline struct xs_desc_watch_page *xs_desc_find_watch_page(struct xs_desc_heap *h, UINT32 block)
{
    UINT32 entry = h->watch_page_map ? h->watch_page_map[block] : block + 1;

    return entry - 1 < h->watch_page_count ? &h->watch_pages[entry - 1] : NULL;
}

static inline void xs_desc_invalidate_watch_slot(struct xs_desc_heap *h, UINT32 idx)
{
    struct xs_desc_watch_page *page;

    if (!h || !h->watch_pages || idx >= h->desc.NumDescriptors) return;
    page = xs_desc_find_watch_page(h, idx / XS_DESC_WATCH_SLOTS);
    if (page && !page->bypass)
        page->accepted[(idx % XS_DESC_WATCH_SLOTS) / 64] &= ~(1ull << (idx % 64));
}

static struct xs_desc_heap *xs_desc_get_detached_heap(struct xs_device *dev, D3D12_DESCRIPTOR_HEAP_TYPE type);
static UINT32 xs_compute_raw_base_mip(const D3D12_RESOURCE_DESC *rdesc,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *srv);
static void xs_adjust_raw_srv_base_mip(const struct xs_resource *res,
        D3D12_SHADER_RESOURCE_VIEW_DESC *std_desc);
static void xs_write_null_host_descriptor(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE dst,
        const struct xs_desc_entry *entry);

/* A Scarlett constant-buffer view is four dwords. The title can copy them or
 * inspect the address and record count before putting the view into a table. */
static bool xs_is_native_cbv(const UINT32 *dw)
{
    return dw[3] == 0x2403cu && (dw[1] >> 16) == 16u;
}

static bool xs_is_cbv(const UINT32 *dw)
{
    return xs_is_native_cbv(dw) || dw[0] == XS_DESC_CBV_MAGIC;
}

#define XS_BUFFER_SRV_RAW_WORD 0x31014204u
#define XS_BUFFER_SRV_STRUCTURED_WORD 0x11014facu
#define XS_BUFFER_SRV_STAGE_LIMIT (4u * 1024 * 1024)

static bool xs_is_buffer_srv(const UINT32 *dw)
{
    return (dw[3] == XS_BUFFER_SRV_RAW_WORD && !(dw[1] >> 16))
            || (dw[3] == XS_BUFFER_SRV_STRUCTURED_WORD && (dw[1] >> 16) && !(dw[1] >> 30));
}

static D3D12_CONSTANT_BUFFER_VIEW_DESC xs_decode_cbv(const UINT32 *dw)
{
    D3D12_CONSTANT_BUFFER_VIEW_DESC view;
    if (xs_is_native_cbv(dw))
    {
        view.BufferLocation = dw[0] | ((UINT64)(dw[1] & 0xffffu) << 32);
        view.SizeInBytes = min((UINT64)dw[2] * 16u, UINT_MAX);
    }
    else
    {
        view.BufferLocation = dw[1] | ((UINT64)dw[2] << 32);
        view.SizeInBytes = dw[3];
    }
    return view;
}

/* Inline SRVs encode a byte count for raw views and a record count for
 * structured views. Equal host extents do not imply equal shader metadata. */
static inline bool xs_desc_matches_inline_srv(const struct xs_desc_entry *entry, const UINT32 *dw)
{
    return entry->kind == XS_DESC_SRV && entry->is_buf_srv && !entry->mirrored_src_heap_id
            && entry->gpu_va == (dw[0] | ((UINT64)(dw[1] & 0xffffu) << 32))
            && entry->buffer_records == dw[2] && entry->srv_stride == dw[1] >> 16;
}

static inline bool xs_desc_matches_inline_cbv(const struct xs_desc_entry *entry, const UINT32 *dw)
{
    D3D12_CONSTANT_BUFFER_VIEW_DESC view = xs_decode_cbv(dw);

    return entry->kind == XS_DESC_CBV && !entry->mirrored_src_heap_id && entry->gpu_va == view.BufferLocation
            && entry->size_bytes == view.SizeInBytes && entry->buffer_records == dw[2];
}

#define XS_DET_META_CAN_REMAT      0x01u
#define XS_DET_META_EVICTED        0x02u
#define XS_DET_META_HOLD_TEMP      0x04u
#define XS_DET_META_HOLD_CANCELLED 0x08u

struct xs_detached_slot_meta
{
    UINT64                          fence_epoch;
    ULONGLONG                       touch_ms;
    UINT64                          placed_va;
    UINT32                          gen;
    UINT32                          hold_refs;
    UINT8                           flags;
    D3D12_RESOURCE_DESC             rdesc;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc;
};

struct xs_detached_node
{
    UINT32 prev, next, ticket;
};

struct xs_detached_ring
{
    SRWLOCK lock;
    SRWLOCK remat_locks[64];
    UINT32 head, tail;
    volatile LONG evict_count, remat_count, hold_clear_count;
    UINT64 *active_slots;
    struct xs_detached_slot_meta *meta;
    struct xs_detached_node nodes[];
};

/* The leaf lock covers reservation as well as reuse. Reservations can
 * precede publication under desc_lock. The ticket lets reuse reject a
 * slot already reserved by another writer. */
static void xs_detached_move_tail(struct xs_detached_ring *ring, UINT32 index)
{
    struct xs_detached_node *node = &ring->nodes[index];

    if (index == ring->tail) return;
    if (node->prev) ring->nodes[node->prev].next = node->next;
    else ring->head = node->next;
    ring->nodes[node->next].prev = node->prev;
    ring->nodes[ring->tail].next = index;
    node->prev = ring->tail;
    node->next = 0;
    ring->tail = index;
}

static UINT32 xs_detached_reserve(struct xs_desc_heap *heap, UINT32 *ticket)
{
    struct xs_detached_ring *ring = heap->detached_ring;
    UINT32 index, sequence, dslot;

    if (!ring)
    {
        *ticket = 0;
        sequence = InterlockedIncrement(&heap->next_detached_slot);
        return (sequence - 1) % heap->desc.NumDescriptors;
    }

    AcquireSRWLockExclusive(&ring->lock);
    index = ring->head;
    xs_detached_move_tail(ring, index);
    *ticket = ++ring->nodes[index].ticket;
    if (!*ticket) *ticket = ++ring->nodes[index].ticket;
    InterlockedIncrement(&heap->next_detached_slot);
    ReleaseSRWLockExclusive(&ring->lock);

    dslot = index - 1;
    if (ring->meta)
    {
        AcquireSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
        __atomic_store_n(&ring->meta[dslot].gen, 0u, __ATOMIC_RELEASE);
        ring->meta[dslot].hold_refs = 0;
        __atomic_store_n(&ring->meta[dslot].flags, 0u, __ATOMIC_RELEASE);
        if (ring->active_slots)
            __atomic_fetch_and(&ring->active_slots[dslot / 64u], ~(1ull << (dslot % 64u)), __ATOMIC_RELAXED);
        ReleaseSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
    }
    return dslot;
}

static UINT32 stamp_shadow_token_at(struct xs_desc_heap *h, UINT32 idx, BYTE *detached_cpu_ptr,
        struct xs_desc_heap *snapshot_heap, const struct xs_desc_token *immutable)
{
    struct xs_desc_token tok;
    UINT32 zeros[4] = {0, 0, 0, 0};
    UINT32 gen, ticket = 0;
    BYTE *slot_ptr;
    if (!h || !h->shadow_cpu || idx >= h->desc.NumDescriptors) return 0;
    gen = ++h->entries[idx].gen;
    if (!gen) gen = ++h->entries[idx].gen;
    slot_ptr = h->shadow_cpu + (SIZE_T)idx * h->xbox_inc;
    {
        static UINT32 watched = ~0u;
        if (watched == ~0u)
        {
            const char *e = XS_GETENV("XS_TRACE_VIEW");
            watched = e ? (UINT32)strtoul(e, NULL, 0) : ~1u;
        }
        if (idx == watched && !h->is_detached)
        {
            const struct xs_desc_entry *v = &h->entries[idx];
            const struct xs_resource *r = v->res;
            WARN("VIEW_VERSION f=%I64u heap=%u idx=%u gen=%u kind=%u format=%u va=%#I64x size=%u resource=%p base=%#I64x dim=%u width=%I64u height=%u\n",
                    h->dev->dbg_present_count, h->heap_id, idx, gen, (UINT)v->kind, (UINT)v->format,
                    v->gpu_va, v->size_bytes, r, r ? r->xbox_va : 0, r ? (UINT)r->desc.Dimension : 0,
                    r ? r->desc.Width : 0, r ? r->desc.Height : 0);
        }
    }

    /* For non-shader-visible CPU scratch heaps (SRV/UAV/Sampler), snapshot the host descriptor
     * into an immutable detached ring slot so memcpy'd tokens stay valid even if the title reuses
     * the same CPU heap slot before SetGraphicsRootDescriptorTable syncs it. */
    if (immutable)
        tok = *immutable;
    else if (snapshot_heap && snapshot_heap->host_heap && !h->is_detached
            && !(h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            && h->desc.Type == snapshot_heap->desc.Type)
    {
        UINT32 dslot = xs_detached_reserve(snapshot_heap, &ticket);
        UINT32 dgen = __atomic_load_n(&snapshot_heap->entries[dslot].gen, __ATOMIC_RELAXED) + 1u;
        struct xs_desc_entry snap_e;
        if (!dgen) dgen = 1u;
        {
            D3D12_CPU_DESCRIPTOR_HANDLE hsrc, hdst;
            UINT32 src_host_idx = xs_desc_host_index(h, idx);
            hsrc.ptr = h->host_cpu_start.ptr + (SIZE_T)src_host_idx * h->host_inc;
            hdst.ptr = snapshot_heap->host_cpu_start.ptr + (SIZE_T)dslot * snapshot_heap->host_inc;
            ID3D12Device2_CopyDescriptorsSimple(h->dev->host_dev, 1, hdst, hsrc, h->desc.Type);
        }
        snap_e = h->entries[idx];
        snap_e.gen = dgen;
        snapshot_heap->entries[dslot] = snap_e;
        __atomic_store_n(&snapshot_heap->entries[dslot].gen, dgen, __ATOMIC_RELEASE);
        xs_desc_track_sweep_slot(snapshot_heap, dslot);
        tok.magic   = XS_DESC_TOKEN_MAGIC;
        tok.heap_id = snapshot_heap->heap_id;
        tok.index   = dslot;
        tok.gen     = dgen;
    }
    else
    {
        tok.magic   = XS_DESC_TOKEN_MAGIC;
        tok.heap_id = h->heap_id;
        tok.index   = idx;
        tok.gen     = gen;
    }

    memcpy(slot_ptr, &tok, sizeof(tok));
    if (h->xbox_inc >= 32u)
        memcpy(slot_ptr + sizeof(tok), zeros, sizeof(zeros));
    if (detached_cpu_ptr)
    {
        memcpy(detached_cpu_ptr, &tok, sizeof(tok));
        if (h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
            memcpy(detached_cpu_ptr + sizeof(tok), zeros, sizeof(zeros));
    }
    h->entries[idx].mirrored_src_heap_id = tok.heap_id;
    h->entries[idx].mirrored_src_idx = tok.index;
    h->entries[idx].mirrored_src_gen = tok.gen;
    return ticket;
}

static struct xs_desc_heap *const *desc_heap_list(struct xs_device *dev, UINT32 *count, bool *locked);

static struct xs_desc_heap *find_heap_by_id(struct xs_device *dev, UINT32 heap_id)
{
    struct xs_desc_heap *const *heaps;
    struct xs_desc_heap *found = NULL;
    UINT32 i, n;
    bool locked;

    if (heap_id < ARRAY_SIZE(dev->desc_heap_by_id))
        return __atomic_load_n(&dev->desc_heap_by_id[heap_id], __ATOMIC_ACQUIRE);
    heaps = desc_heap_list(dev, &n, &locked);
    for (i = 0; i < n; ++i)
    {
        if (heaps[i]->heap_id == heap_id)
        {
            found = heaps[i];
            break;
        }
    }
    if (locked) LeaveCriticalSection(&dev->lock);
    return found;
}

static ULONGLONG xs_detached_idle_ms(bool under_pressure)
{
    static LONG env_ms = -1;

    if (env_ms < 0)
    {
        const char *e = XS_GETENV("XS_DETACHED_IDLE_MS");
        env_ms = (e && *e) ? max(atoi(e), 100) : 0;
    }
    if (env_ms > 0) return (ULONGLONG)env_ms;
    return under_pressure ? 1500ull : 4000ull;
}

static void xs_detached_record_slot_meta(struct xs_device *dev, struct xs_desc_heap *det,
        UINT32 dslot, UINT32 dgen, UINT8 flags, UINT64 epoch,
        UINT64 placed_va, const D3D12_RESOURCE_DESC *raw_rdesc,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *raw_orig_srv)
{
    struct xs_detached_ring *ring;
    struct xs_detached_slot_meta *meta;
    UINT64 next_epoch;

    if (!dev || !det || !det->is_detached || !(ring = det->detached_ring) || !ring->meta
            || !dgen || dslot >= det->desc.NumDescriptors)
        return;
    next_epoch = (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE) + 1u;
    if (epoch < next_epoch) epoch = next_epoch;

    AcquireSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
    meta = &ring->meta[dslot];
    meta->fence_epoch = epoch;
    meta->touch_ms = GetTickCount64();
    meta->placed_va = placed_va;
    meta->hold_refs = 0;
    if ((flags & XS_DET_META_CAN_REMAT) && placed_va && raw_rdesc && raw_orig_srv)
    {
        meta->rdesc = *raw_rdesc;
        meta->srv_desc = *raw_orig_srv;
    }
    else
        flags &= ~XS_DET_META_CAN_REMAT;
    __atomic_store_n(&meta->flags, flags, __ATOMIC_RELEASE);
    __atomic_store_n(&meta->gen, dgen, __ATOMIC_RELEASE);
    if (ring->active_slots && (flags & (XS_DET_META_CAN_REMAT | XS_DET_META_HOLD_TEMP)))
        __atomic_fetch_or(&ring->active_slots[dslot / 64u], 1ull << (dslot % 64u), __ATOMIC_RELAXED);
    ReleaseSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
}

static void xs_detached_clear_slot_meta(struct xs_desc_heap *det, UINT32 dslot)
{
    struct xs_detached_ring *ring;

    if (!det || !det->is_detached || !(ring = det->detached_ring) || !ring->meta
            || dslot >= det->desc.NumDescriptors)
        return;
    AcquireSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
    __atomic_store_n(&ring->meta[dslot].gen, 0u, __ATOMIC_RELEASE);
    ring->meta[dslot].hold_refs = 0;
    __atomic_store_n(&ring->meta[dslot].flags, 0u, __ATOMIC_RELEASE);
    if (ring->active_slots)
        __atomic_fetch_and(&ring->active_slots[dslot / 64u], ~(1ull << (dslot % 64u)), __ATOMIC_RELAXED);
    ReleaseSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
}

/* Caller holds at least one stripe of desc_lock (or desc_global_lock). */
static void xs_detached_touch_or_remat_locked(struct xs_device *dev, struct xs_desc_heap *sh,
        UINT32 src_idx, UINT32 src_gen)
{
    struct xs_detached_ring *ring;
    struct xs_detached_slot_meta *meta;
    D3D12_SHADER_RESOURCE_VIEW_DESC std_desc;
    D3D12_RESOURCE_DESC rdesc;
    struct xs_resource *raw_res;
    UINT64 placed_va;
    UINT32 req_base;
    UINT8 flags;

    if (!sh || !sh->is_detached || !(ring = sh->detached_ring) || !ring->meta
            || !src_gen || src_idx >= sh->desc.NumDescriptors)
        return;

    meta = &ring->meta[src_idx];
    if (__atomic_load_n(&meta->gen, __ATOMIC_ACQUIRE) != src_gen)
        return;

    flags = __atomic_load_n(&meta->flags, __ATOMIC_ACQUIRE);
    if (!(flags & XS_DET_META_EVICTED))
    {
        __atomic_store_n(&meta->fence_epoch,
                (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE) + 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&meta->touch_ms, GetTickCount64(), __ATOMIC_RELAXED);
        return;
    }

    AcquireSRWLockExclusive(&ring->remat_locks[src_idx & 63u]);
    if (meta->gen != src_gen || sh->entries[src_idx].gen != src_gen
            || (meta->flags & (XS_DET_META_EVICTED | XS_DET_META_CAN_REMAT))
                != (XS_DET_META_EVICTED | XS_DET_META_CAN_REMAT))
    {
        if (meta->gen == src_gen)
        {
            __atomic_store_n(&meta->fence_epoch,
                    (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE) + 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&meta->touch_ms, GetTickCount64(), __ATOMIC_RELAXED);
        }
        ReleaseSRWLockExclusive(&ring->remat_locks[src_idx & 63u]);
        return;
    }
    placed_va = meta->placed_va;
    rdesc = meta->rdesc;
    std_desc = meta->srv_desc;
    ReleaseSRWLockExclusive(&ring->remat_locks[src_idx & 63u]);

    req_base = xs_compute_raw_base_mip(&rdesc, &std_desc);
    raw_res = xs_resource_get_or_create_raw(dev, placed_va, &rdesc, std_desc.Format, req_base);

    AcquireSRWLockExclusive(&ring->remat_locks[src_idx & 63u]);
    if (meta->gen == src_gen && sh->entries[src_idx].gen == src_gen)
    {
        if ((meta->flags & (XS_DET_META_EVICTED | XS_DET_META_CAN_REMAT))
                == (XS_DET_META_EVICTED | XS_DET_META_CAN_REMAT)
                && raw_res && raw_res->host_res)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE hsrc = {sh->host_cpu_start.ptr + (SIZE_T)src_idx * sh->host_inc};
            struct xs_desc_entry *se_mut = &sh->entries[src_idx];

            xs_adjust_raw_srv_base_mip(raw_res, &std_desc);
            ID3D12Device2_CreateShaderResourceView(dev->host_dev, raw_res->host_res, &std_desc, hsrc);
            se_mut->res = raw_res;
            se_mut->raw_copy = raw_res->is_raw_placed;
            se_mut->explicit_owner = !raw_res->is_raw_placed ? raw_res : NULL;
            xs_track_texture_slot(sh, src_idx, se_mut);
            if (sh->raw_copy_slots)
            {
                UINT64 bit = 1ull << (src_idx % 64u), *word = &sh->raw_copy_slots[src_idx / 64u];
                if (se_mut->raw_copy) __atomic_fetch_or(word, bit, __ATOMIC_RELAXED);
                else __atomic_fetch_and(word, ~bit, __ATOMIC_RELAXED);
            }
            if (se_mut->raw_copy)
            {
                __atomic_fetch_add(&raw_res->raw_use_generation, 1, __ATOMIC_RELEASE);
                if (ring->active_slots)
                    __atomic_fetch_or(&ring->active_slots[src_idx / 64u], 1ull << (src_idx % 64u), __ATOMIC_RELAXED);
            }
            __atomic_store_n(&meta->flags, (UINT8)(meta->flags & ~XS_DET_META_EVICTED), __ATOMIC_RELEASE);
            InterlockedIncrement(&ring->remat_count);
        }
        __atomic_store_n(&meta->fence_epoch,
                (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE) + 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&meta->touch_ms, GetTickCount64(), __ATOMIC_RELAXED);
    }
    ReleaseSRWLockExclusive(&ring->remat_locks[src_idx & 63u]);

    if (raw_res)
        IUnknown_Release((IUnknown *)raw_res);
}

/* Called under xs_desc_lock_global(dev) from the raw-sweep worker chunk loop. */
UINT32 xs_desc_sweep_detached_fenced_chunk_locked(struct xs_device *dev, struct xs_desc_heap *det,
        UINT32 base, UINT32 end, ULONGLONG now_ms, bool under_pressure)
{
    struct xs_detached_ring *ring;
    UINT64 safe_epoch, submitted;
    ULONGLONG idle_ms, hold_idle_ms;
    UINT32 first_word, last_word, w, cleared = 0;
    UINT32 clear_cap = under_pressure ? 512u : 256u;

    if (!dev || !det || !det->is_detached || !(ring = det->detached_ring)
            || !ring->meta || !ring->active_slots || base >= end || base >= det->desc.NumDescriptors)
        return 0;
    if (end > det->desc.NumDescriptors) end = det->desc.NumDescriptors;

    safe_epoch = xs_device_gpu_safe_epoch(dev);
    submitted = (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE);
    idle_ms = xs_detached_idle_ms(under_pressure);
    hold_idle_ms = min(idle_ms, 1000ull);
    first_word = base / 64u;
    last_word = (end - 1u) / 64u;

    for (w = first_word; w <= last_word && cleared < clear_cap; ++w)
    {
        UINT64 bits = __atomic_load_n(&ring->active_slots[w], __ATOMIC_RELAXED);
        while (bits && cleared < clear_cap)
        {
            UINT32 bit = (UINT32)__builtin_ctzll(bits);
            UINT32 dslot = w * 64u + bit;
            struct xs_desc_entry *entry;
            struct xs_detached_slot_meta *meta;
            UINT64 wait_to;
            ULONGLONG touch, need_idle;

            bits &= bits - 1ull;
            if (dslot < base || dslot >= end) continue;
            entry = &det->entries[dslot];
            meta = &ring->meta[dslot];

            AcquireSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
            if (!meta->gen || meta->gen != entry->gen || (!entry->res && !entry->explicit_owner))
            {
                __atomic_fetch_and(&ring->active_slots[w], ~(1ull << bit), __ATOMIC_RELAXED);
                ReleaseSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
                continue;
            }
            if (meta->hold_refs != 0)
            {
                ReleaseSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
                continue;
            }
            wait_to = meta->fence_epoch <= submitted ? meta->fence_epoch : submitted;
            if (safe_epoch < wait_to)
            {
                ReleaseSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
                continue;
            }
            need_idle = (meta->flags & XS_DET_META_HOLD_TEMP) ? hold_idle_ms : idle_ms;
            touch = __atomic_load_n(&meta->touch_ms, __ATOMIC_RELAXED);
            if (now_ms < touch || (now_ms - touch) < need_idle)
            {
                ReleaseSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
                continue;
            }

            if (entry->kind == XS_DESC_SRV && !entry->is_buf_srv && entry->raw_copy
                    && !entry->typed_view.resource && (meta->flags & XS_DET_META_CAN_REMAT))
            {
                D3D12_CPU_DESCRIPTOR_HANDLE hdst = {det->host_cpu_start.ptr + (SIZE_T)dslot * det->host_inc};
                xs_write_null_host_descriptor(dev, hdst, entry);
                entry->res = NULL;
                entry->raw_copy = false;
                xs_desc_track_sweep_slot(det, dslot);
                __atomic_fetch_and(&ring->active_slots[w], ~(1ull << bit), __ATOMIC_RELAXED);
                __atomic_store_n(&meta->flags, (UINT8)(meta->flags | XS_DET_META_EVICTED), __ATOMIC_RELEASE);
                InterlockedIncrement(&ring->evict_count);
                cleared++;
            }
            else if ((meta->flags & (XS_DET_META_HOLD_TEMP | XS_DET_META_HOLD_CANCELLED))
                        == (XS_DET_META_HOLD_TEMP | XS_DET_META_HOLD_CANCELLED)
                    && !(meta->flags & XS_DET_META_CAN_REMAT))
            {
                D3D12_CPU_DESCRIPTOR_HANDLE hdst = {det->host_cpu_start.ptr + (SIZE_T)dslot * det->host_inc};
                UINT32 next_gen = entry->gen + 1u ? entry->gen + 1u : 1u;
                xs_write_null_host_descriptor(dev, hdst, entry);
                *entry = (struct xs_desc_entry){.gen = next_gen};
                xs_desc_track_sweep_slot(det, dslot);
                __atomic_fetch_and(&ring->active_slots[w], ~(1ull << bit), __ATOMIC_RELAXED);
                __atomic_store_n(&meta->gen, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&meta->flags, 0u, __ATOMIC_RELEASE);
                InterlockedIncrement(&ring->hold_clear_count);
                cleared++;
            }
            else
            {
                __atomic_fetch_and(&ring->active_slots[w], ~(1ull << bit), __ATOMIC_RELAXED);
            }
            ReleaseSRWLockExclusive(&ring->remat_locks[dslot & 63u]);
        }
    }
    return cleared;
}

void xs_desc_get_detached_sweep_stats(const struct xs_device *dev,
        LONG *evicted, LONG *remat, LONG *hold_cleared)
{
    const struct xs_desc_heap *det = dev
            ? __atomic_load_n(&dev->detached_heaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV], __ATOMIC_ACQUIRE)
            : NULL;
    const struct xs_detached_ring *ring = det ? det->detached_ring : NULL;

    if (evicted) *evicted = ring ? ReadAcquire(&ring->evict_count) : 0;
    if (remat) *remat = ring ? ReadAcquire(&ring->remat_count) : 0;
    if (hold_cleared) *hold_cleared = ring ? ReadAcquire(&ring->hold_clear_count) : 0;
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

static UINT8 xs_dxgi_to_tclass(DXGI_FORMAT fmt, bool is_uav)
{
    switch (fmt)
    {
    case DXGI_FORMAT_UNKNOWN:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R8_TYPELESS:
        return XS_TCLASS_RAW;
    /* SRV-only typed buffer formats (Vulkan STB=0, D3D12 forbids as UAV) */
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return is_uav ? XS_TCLASS_RAW : XS_TCLASS_FLOAT;
    case DXGI_FORMAT_R32G32B32_UINT:
        return is_uav ? XS_TCLASS_RAW : XS_TCLASS_UINT;
    case DXGI_FORMAT_R32G32B32_SINT:
        return is_uav ? XS_TCLASS_RAW : XS_TCLASS_SINT;
    /* FLOAT / UNORM / SNORM (read/written via OpTypeImage %float Buffer) */
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_A8_UNORM:
        return XS_TCLASS_FLOAT;
    /* UINT (read/written via OpTypeImage %uint Buffer) */
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R8_UINT:
        return XS_TCLASS_UINT;
    /* SINT (read/written via OpTypeImage %int Buffer) */
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_SINT:
        return XS_TCLASS_SINT;
    default:
    {
        static LONG s_unk_bfmt = 0;
        if (InterlockedIncrement(&s_unk_bfmt) <= 16)
            WARN("UNHANDLED typed buffer DXGI_FORMAT=%u (uav=%u)\n", (UINT)fmt, is_uav ? 1u : 0u);
        return XS_TCLASS_RAW;
    }
    }
}

static UINT8 xs_dxgi_tex_tclass(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R8_UINT:
        return XS_TCLASS_UINT;
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_SINT:
        return XS_TCLASS_SINT;
    default:
        return XS_TCLASS_RAW;
    }
}

enum { XS_TYPED_TWIN_BUCKETS = 1u << 17, XS_WIDE_TWIN_CACHE_SIZE = 32u };

static UINT32 xs_typed_view_hash(const struct xs_typed_view *view)
{
    UINT64 hash = (UINT_PTR)view->resource >> 4;
    hash = (hash ^ view->first_element) * 0x9e3779b185ebca87ull;
    hash = (hash ^ view->count) * 0x9e3779b185ebca87ull;
    hash = (hash ^ ((UINT64)view->format << 32) ^ view->component_mapping) * 0x9e3779b185ebca87ull;
    return (hash >> 47) & (XS_TYPED_TWIN_BUCKETS - 1u);
}

static bool xs_typed_view_equal(const struct xs_typed_view *a, const struct xs_typed_view *b)
{
    return a->resource == b->resource && a->first_element == b->first_element
            && a->count == b->count && a->format == b->format && a->component_mapping == b->component_mapping;
}

static bool xs_desc_wide_twin(const struct xs_desc_heap *h, UINT32 off)
{
    return (h->dev->create_wide_buffer_srv || h->dev->create_raw_window_srv) && off > XS_DESC_WIDE_BASE;
}

static inline struct xs_retired_wide_twin *xs_desc_wide_retirement(const struct xs_desc_heap *h, UINT32 off)
{
    return &h->retired_wide_twins[off - XS_DESC_WIDE_BASE - 1];
}

static void xs_desc_unlink_retired_wide_twin(struct xs_desc_heap *h, UINT32 off)
{
    const struct xs_retired_wide_twin *links = xs_desc_wide_retirement(h, off);
    struct xs_twin_range *range = &h->twin_range[1];

    if (links->prev) xs_desc_wide_retirement(h, links->prev)->next = links->next;
    else range->retired_head = links->next;
    if (links->next) xs_desc_wide_retirement(h, links->next)->prev = links->prev;
    else range->retired_tail = links->prev;
    --h->retired_wide_twin_count;
}

static void xs_desc_retire_twin(struct xs_desc_heap *h, UINT32 off)
{
    bool wide = xs_desc_wide_twin(h, off);
    struct xs_twin_range *range = &h->twin_range[wide];
    struct xs_typed_twin *twin = &h->typed_twins[off];
    LONG held = __atomic_load_n(&h->dev->sched_held, __ATOMIC_ACQUIRE);

    /* Held lists have not reserved a submit epoch yet; reserve margin above them so
     * a retired twin is never reclaimed while a deferred submission still references it. */
    twin->retire_epoch = (UINT64)__atomic_load_n(&h->dev->submit_epoch, __ATOMIC_ACQUIRE) + 1u
            + (held > 0 ? (UINT64)held : 0ull);
    if (wide)
    {
        /* Keep the same immutable view available through its hash key.
         * Only allocating the slot to another key requires a fence. */
        *xs_desc_wide_retirement(h, off) = (struct xs_retired_wide_twin){range->retired_tail, 0};
        if (range->retired_tail) xs_desc_wide_retirement(h, range->retired_tail)->next = off;
        ++h->retired_wide_twin_count;
    }
    else
    {
        twin->next = 0;
        if (range->retired_tail) h->typed_twins[range->retired_tail].next = off;
    }
    if (!range->retired_tail) range->retired_head = off;
    range->retired_tail = off;
}

static void xs_desc_unhash_twin(struct xs_desc_heap *h, UINT32 off)
{
    const struct xs_typed_twin *twin = &h->typed_twins[off];
    UINT32 *link = &h->typed_twin_buckets[xs_typed_view_hash(&twin->view)];

    while (*link != off)
        link = &h->typed_twins[*link].next;
    *link = twin->next;
}

/* A replaced record and its view can still be read by a submitted list. */
static void xs_desc_release_twin(struct xs_desc_heap *h, UINT32 off)
{
    struct xs_typed_twin *twin = &h->typed_twins[off];

    if (--twin->references) return;

    if (!xs_desc_wide_twin(h, off)) xs_desc_unhash_twin(h, off);
    xs_desc_retire_twin(h, off);
    if (twin->raw_window) xs_desc_release_twin(h, twin->raw_window);
    if (twin->raw_row_window) xs_desc_release_twin(h, twin->raw_row_window);
}

static void xs_desc_retain_twin(struct xs_desc_heap *h, UINT32 off, bool reused)
{
    struct xs_typed_twin *twin = &h->typed_twins[off];

    if (reused && !twin->references && xs_desc_wide_twin(h, off))
        xs_desc_unlink_retired_wide_twin(h, off);
    ++twin->references;
}

/* Called with twin_lock held. */
static void xs_desc_drop_twin(struct xs_desc_heap *h, UINT32 host_idx)
{
    UINT32 off = h->typed_twin_slot[host_idx];

    if (!off) return;
    __atomic_store_n(&h->typed_twin_slot[host_idx], 0, __ATOMIC_RELAXED);
    xs_desc_release_twin(h, off);
}

static UINT32 xs_desc_allocate_twin(struct xs_desc_heap *h, const struct xs_typed_view *view, bool wide, bool range_record)
{
    struct xs_twin_range *range = &h->twin_range[wide];
    UINT32 limit = wide ? XS_DESC_WIDE_SLOTS
            : xs_desc_wide_twin(h, XS_DESC_TYPED_SLOTS) ? XS_DESC_WIDE_BASE : XS_DESC_TYPED_SLOTS;
    UINT32 off = range->retired_head;

    /* Window traffic often rotates among a few views of one backing.
     * Prefer an unused slot while the small cache is under capacity.
     * A change of backing keeps the usual completed-slot reclamation. */
    if (off && !(wide && range->allocated < limit && h->retired_wide_twin_count < XS_WIDE_TWIN_CACHE_SIZE
            && h->typed_twins[off].view.resource == view->resource))
    {
        struct xs_typed_twin *twin = &h->typed_twins[off];
        if (twin->retire_epoch >= h->typed_twin_safe_epoch)
            h->typed_twin_safe_epoch = xs_device_gpu_safe_epoch(h->dev);
        if (twin->retire_epoch < h->typed_twin_safe_epoch)
        {
            if (wide)
            {
                xs_desc_unlink_retired_wide_twin(h, off);
                if (twin->view.resource) xs_desc_unhash_twin(h, off);
            }
            else
            {
                range->retired_head = twin->next;
                if (!range->retired_head) range->retired_tail = 0;
            }
            if (twin->view.resource)
            {
                if (range_record)
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE dst = {h->host_cpu_start.ptr
                            + (SIZE_T)(XS_DESC_TYPED_BASE + off - 1u) * h->host_inc};

                    /* A range record borrows a typed ID without occupying
                     * its descriptor, so clear the previous view. */
                    ID3D12Device2_CreateConstantBufferView(h->dev->host_dev, NULL, dst);
                }
                xs_device_retire_host_res(h->dev, twin->view.resource);
            }
            twin->view.resource = NULL;
            twin->raw_window = 0;
            twin->raw_row_window = 0;
            return off;
        }
    }

    if (range->allocated < limit)
        return (wide ? XS_DESC_WIDE_BASE : 0) + ++range->allocated;
    return 0;
}

static UINT32 xs_desc_twin_meta(UINT32 stride, UINT32 sub_off, UINT32 twin, UINT8 type)
{
    if (type == XS_TCLASS_RAW_WINDOW)
        return XS_SLOT_META_RAW_WINDOW(twin);
    if (type == XS_TCLASS_WIDE_RAW)
        return XS_SLOT_META_RAW(stride, sub_off, false) | ((twin - XS_DESC_WIDE_BASE) << XS_DESC_WIDE_SHIFT);
    return XS_SLOT_META_TYPED(stride, sub_off, twin, type);
}

static inline bool xs_desc_raw_window_meta(UINT32 meta)
{
    return (meta & XS_SLOT_META_RAW_WINDOW_MASK) == XS_SLOT_META_RAW_WINDOW_TAG;
}

static inline UINT32 xs_desc_extract_sub16(UINT32 slot_meta)
{
    UINT32 sub_b = (slot_meta >> 14) & 3u;
    UINT32 sub_dw = (!(slot_meta >> 30) && !(slot_meta & (3u << 16))) ? ((slot_meta >> 18) & 3u) : 0u;
    return sub_b | (sub_dw << 2);
}

/* Recording threads write unrelated tables covered by the same dirty
 * bitmap word. Spread their notifications over independent bitmaps. A
 * collision is harmless, and no thread owns a bitmap or has to flush it. */
static inline struct xs_stride_dirty *xs_stride_writer(struct xs_desc_heap *h)
{
    return &h->stride_dirty[(GetCurrentThreadId() >> 2) % ARRAY_SIZE(h->stride_dirty)];
}

static bool xs_stride_pending(const struct xs_desc_heap *h)
{
    UINT32 i;

    for (i = 0; i < ARRAY_SIZE(h->stride_dirty); ++i)
        if (__atomic_load_n(&h->stride_dirty[i].pending, __ATOMIC_ACQUIRE)) return true;
    return false;
}

static inline void xs_stride_mark_dirty(struct xs_desc_heap *h, UINT32 elem)
{
    if (!h->stride_vram) return;
    {
        UINT32 page = elem >> 10; /* 1024 UINT32s = 4096 bytes */
        UINT32 word = page >> 6;
        UINT64 bit = 1ull << (page & 63u);
        struct xs_stride_dirty *dirty = xs_stride_writer(h);
        if (word < ARRAY_SIZE(dirty->pages))
        {
            __atomic_fetch_or(&dirty->pages[word], bit, __ATOMIC_RELEASE);
            __atomic_store_n(&dirty->pending, 1, __ATOMIC_RELEASE);
        }
    }
}

static inline void xs_stride_mark_dirty_range(struct xs_desc_heap *h, UINT32 first, UINT32 count)
{
    struct xs_stride_dirty *dirty;
    UINT32 p0, p1, p;

    if (!h->stride_vram || !count) return;
    dirty = xs_stride_writer(h);
    p0 = first >> 10;
    p1 = (first + count - 1u) >> 10;
    for (p = p0; p <= p1; )
    {
        UINT32 word = p >> 6;
        UINT32 lo = p & 63u;
        UINT32 hi = (p1 >> 6) == word ? (p1 & 63u) : 63u;
        UINT64 mask = (~0ull >> (63u - (hi - lo))) << lo;
        if (word < ARRAY_SIZE(dirty->pages))
            __atomic_fetch_or(&dirty->pages[word], mask, __ATOMIC_RELEASE);
        p = (word + 1u) << 6;
    }
    __atomic_store_n(&dirty->pending, 1, __ATOMIC_RELEASE);
}

static void xs_desc_unpublish_raw_window(struct xs_desc_heap *h, UINT32 host_idx, UINT32 replacement)
{
    if (h->dev->create_raw_window_srv && xs_desc_raw_window_meta(h->stride_ptr[host_idx]))
    {
        /* Remove the selector before sampling the retirement epoch. */
        InterlockedExchange((LONG *)&h->stride_ptr[host_idx], replacement);
        xs_stride_mark_dirty(h, host_idx);
    }
}

static UINT32 xs_desc_find_twin(const struct xs_desc_heap *h, const struct xs_typed_view *view, bool wide, UINT32 bucket)
{
    UINT32 off = h->typed_twin_buckets[bucket];

    while (off && (xs_desc_wide_twin(h, off) != wide || !xs_typed_view_equal(view, &h->typed_twins[off].view)))
        off = h->typed_twins[off].next;
    return off;
}

static UINT32 xs_desc_acquire_raw_window(struct xs_desc_heap *h, const struct xs_typed_view *range, bool rows)
{
    UINT32 texel_size = rows ? 16 : 4;
    UINT64 offset = range->first_element / (XS_DESC_RAW_WINDOW_SIZE / 4) * XS_DESC_RAW_WINDOW_SIZE;
    struct xs_typed_view view = *range;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    struct xs_typed_twin *twin;
    UINT32 bucket, off;
    BOOL created;

    view.count = XS_DESC_RAW_WINDOW_SIZE / texel_size;
    view.first_element = offset / texel_size;
    if (rows) view.format = DXGI_FORMAT_R32G32B32A32_UINT;
    bucket = xs_typed_view_hash(&view);
    if ((off = xs_desc_find_twin(h, &view, true, bucket)))
    {
        xs_desc_retain_twin(h, off, true);
        return off;
    }
    if (!(off = xs_desc_allocate_twin(h, &view, true, false))) return 0;
    dst.ptr = h->host_cpu_start.ptr + (SIZE_T)(XS_DESC_TYPED_BASE + off - 1u) * h->host_inc;
    if (rows)
        created = h->dev->create_wide_buffer_srv(h->dev->host_dev0, view.resource, offset, XS_DESC_RAW_WINDOW_SIZE, dst);
    else
        created = h->dev->create_raw_window_srv(h->dev->host_dev0, view.resource, offset, XS_DESC_RAW_WINDOW_SIZE, dst);
    if (!created)
    {
        xs_desc_retire_twin(h, off);
        return 0;
    }
    twin = &h->typed_twins[off];
    ID3D12Resource_AddRef(view.resource);
    twin->view = view;
    twin->next = h->typed_twin_buckets[bucket];
    h->typed_twin_buckets[bucket] = off;
    xs_desc_retain_twin(h, off, false);
    return off;
}

/* A byte copy of a guest descriptor can outlive its original slot. Keep the alternate view
 * with the copied descriptor and install it only when a shader-visible slot needs it. */
static UINT32 xs_desc_install_twin_locked(struct xs_device *dev, struct xs_desc_heap *dst_heap,
        UINT32 host_idx, UINT32 elem_stride, UINT32 sub_off, const struct xs_typed_view *view, UINT8 typed_tclass)
{
    struct xs_typed_twin *twin;
    UINT32 bucket, twin_off, meta;
    UINT32 sub_b = sub_off & 3u;
    UINT32 sub_dw = dev->create_ssbo_srv ? ((sub_off >> 2) & 3u) : 0u;
    bool v4_safe = dev->create_ssbo_srv && ((sub_off & XS_SUB_OFF_V4_SAFE) != 0);
    bool wide = typed_tclass == XS_TCLASS_WIDE_RAW;
    bool raw_window = typed_tclass == XS_TCLASS_RAW_WINDOW, reused;

    if (typed_tclass == XS_TCLASS_PACKED_B5)
        return XS_SLOT_META_PACKED_B5;
    if (raw_window && (!dev->create_raw_window_srv || !dst_heap->stride_buf || !view->resource
            || (dev->create_raw_metadata_view && !dst_heap->raw_metadata_view)
            || elem_stride != 4 || sub_b))
        return XS_SLOT_META_RAW_SSBO_EX(elem_stride, sub_b, sub_dw, v4_safe);
    /* A wide slot lets the shader address 16-byte-aligned views as R32G32B32A32_UINT. */
    if (wide && (!dev->create_wide_buffer_srv || !view->resource || !dst_heap->stride_buf
            || !elem_stride || elem_stride > 0x3fff || sub_b))
        return XS_SLOT_META_RAW_SSBO_EX(elem_stride, sub_b, sub_dw, v4_safe);

    if (!dst_heap->stride_buf || !view->resource || !typed_tclass)
    {
        if (!view->resource && typed_tclass)
            return XS_SLOT_META_RAW(elem_stride, sub_b, false) | ((UINT32)(typed_tclass & 3u) << 30);
        return XS_SLOT_META_RAW_SSBO_EX(elem_stride, sub_b, sub_dw, v4_safe);
    }

    if (host_idx >= (XS_DESC_NULL_PAGE << XS_DESC_PAGE_SHIFT))
        return XS_SLOT_META_RAW_SSBO_EX(elem_stride, sub_b, sub_dw, v4_safe);

    /* The slot already names a twin of this view (the usual case: the same descriptor written again). A twin is
     * immutable while a slot names it, and only a write of this slot changes what it names, so no lock is
     * needed to see that nothing changes. */
    {
        UINT32 cur = __atomic_load_n(&dst_heap->typed_twin_slot[host_idx], __ATOMIC_ACQUIRE);
        if (cur && xs_desc_wide_twin(dst_heap, cur) == wide && xs_typed_view_equal(view, &dst_heap->typed_twins[cur].view))
            return xs_desc_twin_meta(elem_stride, sub_b, cur, typed_tclass);
    }

    bucket = xs_typed_view_hash(view);

    /* A shared twin is immutable until no primary names it and the GPU has finished with it. */
    AcquireSRWLockExclusive(&dst_heap->twin_lock);
    twin_off = xs_desc_find_twin(dst_heap, view, wide, bucket);
    reused = twin_off != 0;

    if (!twin_off)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst;
        twin_off = xs_desc_allocate_twin(dst_heap, view, wide, raw_window);
        if (!twin_off)
        {
            static LONG warned;
            ReleaseSRWLockExclusive(&dst_heap->twin_lock);
            if (!wide && InterlockedIncrement(&warned) <= 4)
                ERR("Typed descriptor pool exhausted on heap %u at host index %u\n", dst_heap->heap_id, host_idx);
            return XS_SLOT_META_RAW_SSBO(elem_stride, sub_b, sub_dw);
        }
        twin = &dst_heap->typed_twins[twin_off];
        dst.ptr = dst_heap->host_cpu_start.ptr + (SIZE_T)(XS_DESC_TYPED_BASE + twin_off - 1u) * dst_heap->host_inc;
        if (raw_window)
        {
            UINT32 first = view->first_element % (XS_DESC_RAW_WINDOW_SIZE / 4);
            UINT32 index = XS_DESC_RAW_RANGE_BASE + 2 * (twin_off - 1);
            UINT32 window;

            if (!(twin->raw_window = xs_desc_acquire_raw_window(dst_heap, view, false)))
            {
                xs_desc_retire_twin(dst_heap, twin_off);
                ReleaseSRWLockExclusive(&dst_heap->twin_lock);
                return XS_SLOT_META_RAW_SSBO(elem_stride, sub_b, sub_dw);
            }
            window = XS_DESC_TYPED_BASE + twin->raw_window - 1u;
            if (dev->wide_buffer_robust_reads && !((first | view->count) & 3))
            {
                twin->raw_row_window = xs_desc_acquire_raw_window(dst_heap, view, true);
                if (twin->raw_row_window)
                    window |= (twin->raw_row_window - XS_DESC_WIDE_BASE) << XS_DESC_RAW_WINDOW_SLOT_BITS;
            }
            dst_heap->stride_ptr[index] = window;
            dst_heap->stride_ptr[index + 1] = first | ((view->count - 1u) << 16);
            xs_stride_mark_dirty_range(dst_heap, index, 2u);
        }
        else if (wide)
        {
            if (!dev->create_wide_buffer_srv(dev->host_dev0, view->resource, view->first_element * 16,
                    (UINT64)view->count * 16, dst))
            {
                twin->view.resource = NULL;
                xs_desc_retire_twin(dst_heap, twin_off);
                ReleaseSRWLockExclusive(&dst_heap->twin_lock);
                return XS_SLOT_META_RAW_SSBO(elem_stride, sub_b, sub_dw);
            }
        }
        else if (view->component_mapping == UINT_MAX)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {0};
            desc.Format = view->format;
            if (view->format == WINE_DXGI_FORMAT_R64_UINT_UAV)
            {
                desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                desc.Texture2D.MipSlice = (UINT)view->first_element;
            }
            else
            {
                desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                desc.Buffer.FirstElement = view->first_element;
                desc.Buffer.NumElements = view->count;
            }
            ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, view->resource, NULL, &desc, dst);
        }
        else
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC desc = {0};
            desc.Format = view->format;
            desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            desc.Shader4ComponentMapping = view->component_mapping;
            desc.Buffer.FirstElement = view->first_element;
            desc.Buffer.NumElements = view->count;
            ID3D12Device2_CreateShaderResourceView(dev->host_dev, view->resource, &desc, dst);
        }
        ID3D12Resource_AddRef(view->resource);
        twin->view = *view;
        twin->next = dst_heap->typed_twin_buckets[bucket];
        dst_heap->typed_twin_buckets[bucket] = twin_off;
    }
    meta = xs_desc_twin_meta(elem_stride, sub_b, twin_off, typed_tclass);
    if (dst_heap->typed_twin_slot[host_idx] != twin_off)
    {
        xs_desc_retain_twin(dst_heap, twin_off, reused);
        xs_desc_unpublish_raw_window(dst_heap, host_idx, meta);
        xs_desc_drop_twin(dst_heap, host_idx);
        __atomic_store_n(&dst_heap->typed_twin_slot[host_idx], twin_off, __ATOMIC_RELAXED);
    }
    ReleaseSRWLockExclusive(&dst_heap->twin_lock);
    return meta;
}

static void xs_desc_init_wide_buffer_srv(const struct xs_device *dev, ID3D12Resource *resource, UINT64 offset,
        UINT64 bytes, UINT32 stride, UINT32 mapping, struct xs_typed_view *view, UINT8 *type)
{
    if (dev->create_wide_buffer_srv && stride && !(stride & 15) && stride <= 0x3fff
            && !(offset & 15) && bytes >= 16 && bytes / 16 <= UINT_MAX
            && (!dev->wide_buffer_robust_reads || !(bytes & 15))
            && mapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)
    {
        *view = (struct xs_typed_view){resource, offset / 16, bytes / 16, DXGI_FORMAT_R32G32B32A32_UINT, mapping};
        *type = XS_TCLASS_WIDE_RAW;
    }
}

static void xs_desc_init_raw_window(const struct xs_desc_heap *heap, ID3D12Resource *resource, UINT64 offset,
        UINT64 bytes, UINT32 flags, UINT32 mapping, struct xs_typed_view *view, UINT8 *type)
{
    if (heap->stride_buf && heap->dev->create_raw_window_srv && (flags & D3D12_BUFFER_SRV_FLAG_RAW)
            && mapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING && bytes && !((offset | bytes) & 3)
            && bytes <= XS_DESC_RAW_WINDOW_SIZE - (offset % XS_DESC_RAW_WINDOW_SIZE))
    {
        *view = (struct xs_typed_view){resource, offset / 4, bytes / 4, DXGI_FORMAT_R32_TYPELESS, mapping};
        *type = XS_TCLASS_RAW_WINDOW;
    }
}

static inline UINT32 xs_desc_host_pool_gen(const struct xs_desc_heap *h, UINT32 host_idx)
{
    if (!h) return 0u;
    if (h->pool_gen && host_idx >= XS_DESC_RING_BASE)
    {
        UINT32 pp = host_idx >> XS_DESC_PAGE_SHIFT;
        if (pp >= XS_DESC_RING_PAGE0 && pp < XS_DESC_RING_PAGE0 + XS_DESC_POOL_PAGES)
            return __atomic_load_n(&h->pool_gen[pp - XS_DESC_RING_PAGE0], __ATOMIC_ACQUIRE);
        return 0u;
    }
    return 1u;
}

static bool xs_create_staged_buf_srv(struct xs_desc_heap *heap, UINT32 idx, UINT64 src_va, UINT64 byte_len,
        DXGI_FORMAT fmt, UINT32 stride, UINT32 buf_flags,
        UINT32 comp_map, D3D12_CPU_DESCRIPTOR_HANDLE host_dst, UINT32 *out_sub_off,
        struct xs_typed_view *out_view, UINT8 *out_tclass,
        UINT64 prev_va, UINT32 prev_sz, bool *out_unchanged,
        UINT64 *out_staged_va, UINT32 *out_staged_sz, UINT32 *out_va_generation,
        struct xs_resource **out_native_res)
{
    struct xs_device *dev = heap->dev;
    struct xs_resource *res;
    UINT64 stage_bytes = min(byte_len, XS_BUFFER_SRV_STAGE_LIMIT);
    UINT64 staged_off;
    UINT32 sub_off;
    D3D12_GPU_VIRTUAL_ADDRESS staged_va;
    ID3D12Resource *backing;
    D3D12_SHADER_RESOURCE_VIEW_DESC sdesc;
    UINT8 tclass;
    UINT64 va_generation;
    UINT64 spill_bytes;
    bool transient = false;

    if (out_sub_off) *out_sub_off = 0;
    if (out_view) *out_view = (struct xs_typed_view){0};
    if (out_tclass) *out_tclass = XS_TCLASS_RAW;
    if (out_unchanged) *out_unchanged = false;
    if (out_staged_va) *out_staged_va = 0;
    if (out_staged_sz) *out_staged_sz = 0;
    if (out_va_generation) *out_va_generation = 0;
    if (out_native_res) *out_native_res = NULL;
    if (!dev || !src_va || !byte_len)
        return false;

    /* A transient mirror can only back the staged bytes. A native buffer can back the full view. */
    va_generation = ReadAcquire64(&dev->va_index.change);
    staged_va = xs_va_to_host_sized_mirror(dev, src_va, stage_bytes, &res, &staged_off);
    if (!staged_va) return false;
    if (dev->transient_buf && staged_va >= dev->transient_gpu_va
            && staged_va - dev->transient_gpu_va < dev->transient_size)
    {
        backing = dev->transient_buf;
        staged_off = staged_va - dev->transient_gpu_va;
        byte_len = min(stage_bytes, dev->transient_size - staged_off);
        transient = true;
    }
    else if (!res && (backing = xs_mirror_spill_backing(dev, staged_va, &staged_off, &spill_bytes)))
    {
        byte_len = min(stage_bytes, spill_bytes);
        transient = true;
    }
    else
    {
        /* Reuse the backing and offset from the same translation. An
         * overlapping registration can change which resource wins. */
        if (!res || va_generation != ReadAcquire64(&dev->va_index.change))
            res = xs_va_lookup(dev, src_va, &staged_off);
        if (!res || !res->host_res || res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
                || staged_off >= res->desc.Width || res->host_va + staged_off != staged_va)
            return false;
        backing = res->host_res;
        if (out_native_res) *out_native_res = res;
        /* Record the generation only if future visits have no CPU bytes to
         * restage and no tail whose guest readability can change. */
        if (out_va_generation && va_generation && byte_len <= res->desc.Width - staged_off
                && xs_buffer_has_current_host_backing(res))
            *out_va_generation = xs_native_buffer_va_generation(dev, va_generation);
        byte_len = min(byte_len, res->desc.Width - staged_off);
    }

    /* If the host descriptor already holds a VkBufferView for this exact transient mirror range,
     * do NOT recreate it in-place: destroying/overwriting a live VkBufferView while another queue
     * (e.g. async compute q=2) is executing reads from that slot corrupts in-flight shader loads! */
    if (out_unchanged && prev_va && staged_va == prev_va && (UINT32)byte_len == prev_sz)
    {
        *out_unchanged = true;
        if (out_staged_va) *out_staged_va = staged_va;
        if (out_staged_sz) *out_staged_sz = (UINT32)byte_len;
        return true;
    }

    sub_off = (UINT32)(staged_off & 3ull);

    tclass = (!stride && !(buf_flags & D3D12_BUFFER_SRV_FLAG_RAW)) ? xs_dxgi_to_tclass(fmt, false) : XS_TCLASS_RAW;

    /* Primary view is always raw R32_TYPELESS (SSBO when available, else VK_FORMAT_R32_UINT texel buffer). */
    {
        UINT64 aligned_off = staged_off & ~3ull;
        UINT32 num_dwords = (UINT32)((sub_off + byte_len + 3ull) / 4ull);
        int ssbo_res = 0;
        if (!num_dwords) num_dwords = 1u;
        memset(&sdesc, 0, sizeof(sdesc));
        sdesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sdesc.Shader4ComponentMapping = comp_map ? comp_map : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sdesc.Format = DXGI_FORMAT_R32_TYPELESS;
        sdesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        sdesc.Buffer.StructureByteStride = 0;
        sdesc.Buffer.FirstElement = aligned_off / 4ull;
        sdesc.Buffer.NumElements = num_dwords;
        xs_desc_invalidate_table_slot(heap, idx);
        if (dev->create_ssbo_srv)
            ssbo_res = dev->create_ssbo_srv(dev->host_dev0, backing, aligned_off, (UINT64)num_dwords * 4ull, host_dst);
        if (!ssbo_res)
            ID3D12Device2_CreateShaderResourceView(dev->host_dev, backing, &sdesc, host_dst);
        if (out_sub_off)
            *out_sub_off = dev->create_ssbo_srv
                    ? ((UINT32)(staged_off & 15ull) | (ssbo_res == 2 ? XS_SUB_OFF_V4_SAFE : 0u)) : sub_off;
    }
    if (out_staged_va) *out_staged_va = staged_va;
    if (out_staged_sz) *out_staged_sz = (UINT32)byte_len;

    /* Hardware typed twin for typed buffer formats (when staged_off satisfies Vulkan 16-byte texel buffer alignment). */
    if (fmt == DXGI_FORMAT_R32_UINT && tclass == XS_TCLASS_UINT && !sub_off && !(byte_len & 3)
            && (!dev->create_ssbo_srv || !(staged_off & 15ull)) && out_tclass)
        *out_tclass = XS_TCLASS_UINT;
    else if (tclass != XS_TCLASS_RAW && out_view && out_tclass)
    {
        UINT32 elem_bytes = xs_dxgi_format_bytes(fmt);
        if (elem_bytes && (staged_off % 16ull) == 0 && (staged_off % elem_bytes) == 0 && byte_len >= elem_bytes)
        {
            *out_view = (struct xs_typed_view){backing, staged_off / elem_bytes,
                    (UINT)(byte_len / elem_bytes), fmt, sdesc.Shader4ComponentMapping};
            *out_tclass = tclass;
        }
    }
    else if (out_view && out_tclass)
    {
        if (stride)
            xs_desc_init_wide_buffer_srv(dev, backing, staged_off, byte_len, stride, comp_map, out_view, out_tclass);
        /* Transient snapshots turn over at submission rate. Keep a single
         * exact publication for those slots while legacy loads need it. */
        else if (!transient && (!res || !res->sparse))
            xs_desc_init_raw_window(heap, backing, staged_off, byte_len, buf_flags,
                    sdesc.Shader4ComponentMapping, out_view, out_tclass);
    }
    return true;
}

struct xs_desc_watch_scan
{
    struct xs_desc_heap *heap;
    UINT32 idx;
    UINT64 dirty[ARRAY_SIZE(((struct xs_stride_dirty *)0)->pages)];
};

static __thread struct xs_desc_watch_scan *xs_desc_current_scan;

static inline void xs_desc_mark_slot_dirty(struct xs_desc_heap *h, UINT32 elem, struct xs_desc_watch_scan *scan)
{
    UINT32 page = elem >> 10;

    if (!scan)
        xs_stride_mark_dirty(h, elem);
    else if (h->stride_vram && page / 64 < ARRAY_SIZE(scan->dirty))
        scan->dirty[page / 64] |= 1ull << (page % 64);
}

static inline void xs_desc_set_slot_meta(struct xs_desc_heap *h, UINT32 idx, UINT32 host_idx,
        UINT32 meta, UINT32 records)
{
    struct xs_desc_watch_scan *scan = xs_desc_current_scan;

    h->entries[idx].needs_population = false;
    if (h->table_cache && h->table_cache->published_slots && idx >= XS_DESC_RING_BASE)
    {
        UINT32 slot = idx - XS_DESC_RING_BASE;
        UINT64 bit = 1ull << (slot % 64), *word = &h->table_cache->published_slots[slot / 64];

        /* Publishers and the page drain share desc_lock. Remember slots
         * whose host metadata may need reconciling even with zero guest bytes. */
        *word = (*word & ~bit) | (h->entries[idx].kind != XS_DESC_EMPTY ? bit : 0);
    }
    /* A zero epoch proves that no nonempty host descriptor has been
     * published for this guest page and no table has certified it. */
    if (h->table_cache && h->entries[idx].kind != XS_DESC_EMPTY)
    {
        LONG64 *epoch = &h->table_cache->epochs[idx >> XS_DESC_PAGE_SHIFT];

        if (!ReadAcquire64(epoch)) InterlockedAdd64(epoch, 2);
    }
    xs_desc_track_sweep_slot(h, idx);
    if (!scan || scan->heap != h || scan->idx != idx)
    {
        scan = NULL;
        xs_desc_invalidate_watch_slot(h, idx);
    }
    if (h && h->stride_ptr && host_idx < XS_DESC_STRIDE_SLOT)
    {
        if (!(meta & 0x3fffu) && !xs_desc_raw_window_meta(meta)) meta |= 4u;
        if (host_idx < (XS_DESC_NULL_PAGE << XS_DESC_PAGE_SHIFT)
                && !((meta >> 30) ? (meta & 0x3fff3800u) : (!h->dev->create_ssbo_srv && (meta & XS_DESC_WIDE_MASK)))
                && __atomic_load_n(&h->typed_twin_slot[host_idx], __ATOMIC_RELAXED))
        {
            AcquireSRWLockExclusive(&h->twin_lock);
            xs_desc_unpublish_raw_window(h, host_idx, meta);
            xs_desc_drop_twin(h, host_idx);
            ReleaseSRWLockExclusive(&h->twin_lock);
        }
        if (__atomic_load_n(&h->stride_ptr[host_idx], __ATOMIC_RELAXED) != meta)
        {
            __atomic_store_n(&h->stride_ptr[host_idx], meta, __ATOMIC_RELEASE);
            xs_desc_mark_slot_dirty(h, host_idx, scan);
        }
        if (host_idx < (XS_DESC_NULL_PAGE << XS_DESC_PAGE_SHIFT)
                && h->stride_ptr[XS_DESC_RECORDS_BASE + host_idx] != records)
        {
            h->stride_ptr[XS_DESC_RECORDS_BASE + host_idx] = records;
            xs_desc_mark_slot_dirty(h, XS_DESC_RECORDS_BASE + host_idx, scan);
        }
    }
}

/* Map an Xbox descriptor index into the bounded host Vulkan descriptor heap.
 * When a Scarlett shader-visible heap exceeds Vulkan's 1M descriptor set limit
 * (e.g. 1,245,184 > 999,935 usable slots; slot 999,935 is reserved for the runtime
 * buffer-stride table SRV), fold upper transient ring indices into [491,520 .. usable-1]
 * so low persistent static slots are never clobbered. */
static void xs_desc_sync_slot_locked(struct xs_device *dev, struct xs_desc_heap *dst_heap, UINT32 idx, bool restage_live);
static void xs_desc_sync_slot_at_locked(struct xs_device *dev, struct xs_desc_heap *dst_heap, UINT32 idx,
        const UINT32 *dw, bool restage_live, UINT32 host_idx, bool *immutable_texture);
static bool xs_desc_read_records(void *dst, const void *src, SIZE_T bytes);
static bool xs_ptr_is_readable(const void *ptr, SIZE_T len);

/* Map an Xbox page of a paged heap to a host pool page, evicting the least recently touched page that
 * has been idle for a few frames (ring descriptors of retired frames). Takes only the heap's leaf
 * page_lock (callers may hold desc_lock or device locks); the new page is populated from the shadow
 * by xs_desc_flush_pending_pages() before the next submission. */
static UINT32 xs_desc_evict_age(void)
{
    static int age = -1;
    if (age < 0) { const char *e = XS_GETENV("XS_DESC_EVICT_AGE"); age = (e && atoi(e) > 0) ? atoi(e) : 5; }
    return (UINT32)age;
}

static inline bool xs_desc_page_current(const struct xs_desc_heap *h, UINT32 page)
{
    UINT32 index = page - XS_DESC_RING_PAGE0;

    return __atomic_load_n(&h->pool_touch[index], __ATOMIC_ACQUIRE) == (UINT32)h->dev->dbg_present_count
            && __atomic_load_n(&h->pool_touch_epoch[index], __ATOMIC_ACQUIRE)
            >= (UINT64)__atomic_load_n(&h->dev->submit_epoch, __ATOMIC_ACQUIRE) + 1u;
}

static void xs_desc_touch_page_locked(struct xs_desc_heap *h, UINT32 page)
{
    UINT32 index = page - XS_DESC_RING_PAGE0, prev_frame, frame;
    UINT64 prev_epoch, epoch;

    /* page_lock keeps the owner stable, but other readers can advance both
     * stamps. Resample the frame on contention so its low word can wrap. */
    prev_frame = __atomic_load_n(&h->pool_touch[index], __ATOMIC_RELAXED);
    while (prev_frame != (frame = (UINT32)h->dev->dbg_present_count))
    {
        if (__atomic_compare_exchange_n(&h->pool_touch[index], &prev_frame, frame,
                false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            break;
    }

    /* Recording and pre-submit refresh precede reservation of the next
     * epoch. A delayed reader must never shorten the page's GPU lifetime. */
    epoch = (UINT64)__atomic_load_n(&h->dev->submit_epoch, __ATOMIC_ACQUIRE) + 1u;
    prev_epoch = __atomic_load_n(&h->pool_touch_epoch[index], __ATOMIC_RELAXED);
    while (prev_epoch < epoch)
    {
        if (__atomic_compare_exchange_n(&h->pool_touch_epoch[index], &prev_epoch, epoch,
                false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            break;
    }
}

static void xs_desc_unlink_pending_page(struct xs_desc_heap *h, struct xs_desc_pending_page *page)
{
    if (page->newer) h->pending_pages[page->newer - 1].older = page->older;
    else h->pending_head = page->older;
    if (page->older) h->pending_pages[page->older - 1].newer = page->newer;
    page->newer = page->older = 0;
}

static void xs_desc_queue_pending_page(struct xs_desc_heap *h, UINT32 pool)
{
    struct xs_desc_pending_page *page = &h->pending_pages[pool];

    /* A reused host slot supersedes any queued population for its old
     * owner. A job already taken by the drain will check its generation. */
    if (page->newer || page->older || h->pending_head == pool + 1)
        xs_desc_unlink_pending_page(h, page);
    else
        __atomic_store_n(&h->pending_count, h->pending_count + 1, __ATOMIC_RELEASE);
    page->generation = h->pool_gen[pool];
    page->older = h->pending_head;
    if (page->older) h->pending_pages[page->older - 1].newer = pool + 1;
    h->pending_head = pool + 1;
}

struct xs_desc_eviction
{
    UINT64 safe_epoch;
    UINT32 frame, touch_frame;
    UINT32 count, next;
    UINT16 slots[XS_DESC_POOL_PAGES];
};

static inline bool xs_desc_pool_is_pinned(const struct xs_desc_heap *h, UINT32 pool)
{
    return pool < XS_DESC_POOL_PAGES && h->pool_pins[pool];
}

static inline void xs_desc_pool_pin(struct xs_desc_heap *h, UINT32 pool)
{
    if (pool < XS_DESC_POOL_PAGES) ++h->pool_pins[pool];
}

static inline void xs_desc_pool_unpin(struct xs_desc_heap *h, UINT32 pool)
{
    if (xs_desc_pool_is_pinned(h, pool)) --h->pool_pins[pool];
}

/* A burst typically reuses many pages from the same old frame. Keep the
 * oldest eligible group in pool order, and check each page again before
 * reuse. A touch can remove a candidate without moving it into an older
 * group. A change to the frame, safe epoch or pending pin can admit pages. */
static bool xs_desc_mru_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = XS_GETENV("XS_DESC_MRU"); on = (e && e[0] == '0' && !e[1]) ? 0 : 1; }
    return on != 0;
}

static UINT32 xs_desc_choose_pool_page(struct xs_desc_heap *h, UINT32 frame, UINT64 safe_epoch)
{
    struct xs_desc_eviction *cache = h->eviction;
    UINT32 i, best_age = 0, age_limit;
    bool mru, have_cold = false;

    if (!h->pool_owner[h->pool_cursor] && !xs_desc_pool_is_pinned(h, h->pool_cursor)) return h->pool_cursor;
    if (cache->frame == frame && cache->safe_epoch == safe_epoch)
    {
        while (cache->next < cache->count)
        {
            UINT32 pool = cache->slots[cache->next++];

            if (!xs_desc_pool_is_pinned(h, pool)
                    && h->pool_touch[pool] == cache->touch_frame
                    && h->pool_touch_epoch[pool] < safe_epoch)
                return pool;
        }
    }
    cache->count = cache->next = 0;
    age_limit = xs_desc_evict_age();
    mru = xs_desc_mru_enabled();
    for (i = 0; i < XS_DESC_POOL_PAGES; ++i)
    {
        UINT32 pool = (h->pool_cursor + i) % XS_DESC_POOL_PAGES;
        UINT32 age = frame - h->pool_touch[pool];

        if (xs_desc_pool_is_pinned(h, pool)) continue;
        if (!h->pool_owner[pool])
        {
            cache->count = 0;
            return pool;
        }
        if ((h->pool_owner[pool] - 1u) < XS_DESC_STATIC_PAGES) continue;
        if (age < age_limit || h->pool_touch_epoch[pool] >= safe_epoch) continue;
        if (mru)
        {
            /* Reclaim truly cold pages (age >= 60) oldest-first; otherwise evict
             * the youngest GPU-safe page (MRU) to defeat Belady's cyclic-scan
             * thrashing on GTA VI's circular descriptor ring. */
            if (age >= 60u)
            {
                if (!have_cold || age > best_age)
                {
                    have_cold = true;
                    best_age = age;
                    cache->count = 0;
                }
                else if (age < best_age) continue;
            }
            else
            {
                if (have_cold) continue;
                if (!cache->count || age < best_age)
                {
                    best_age = age;
                    cache->count = 0;
                }
                else if (age > best_age) continue;
            }
        }
        else
        {
            if (age < best_age) continue;
            if (age > best_age)
            {
                best_age = age;
                cache->count = 0;
            }
        }
        cache->slots[cache->count++] = pool;
    }
    if (!cache->count) return ~0u;
    cache->safe_epoch = safe_epoch;
    cache->frame = frame;
    cache->touch_frame = frame - best_age;
    return cache->slots[cache->next++];
}

static UINT32 xs_desc_map_page(struct xs_desc_heap *h, UINT32 xpage)
{
    UINT32 frame, i, best, best_age, pp, generation;
    UINT64 safe_epoch;
    bool waited = false;

retry:
    safe_epoch = xs_device_gpu_safe_epoch(h->dev);
    AcquireSRWLockExclusive(&h->page_lock);
    if ((pp = h->ring_pt[xpage]))
    {
        xs_desc_touch_page_locked(h, pp);
        ReleaseSRWLockExclusive(&h->page_lock);
        return pp;
    }
    frame = (UINT32)h->dev->dbg_present_count;
    best = xs_desc_choose_pool_page(h, frame, safe_epoch);
    if (best == ~0u)
    {
        /* First prefer any non-pinned page whose GPU epoch has already completed, ignoring age_limit. */
        for (i = 0, best_age = 0; i < XS_DESC_POOL_PAGES; ++i)
            if (!xs_desc_pool_is_pinned(h, i)
                    && (!h->pool_owner[i] || (h->pool_owner[i] - 1u) >= XS_DESC_STATIC_PAGES)
                    && h->pool_touch_epoch[i] < safe_epoch
                    && (best == ~0u || frame - h->pool_touch[i] > best_age))
            {
                best = i;
                best_age = frame - h->pool_touch[i];
            }
        if (best == ~0u && !waited)
        {
            UINT64 min_epoch = ~0ull;
            for (i = 0; i < XS_DESC_POOL_PAGES; ++i)
                if (!xs_desc_pool_is_pinned(h, i)
                        && (!h->pool_owner[i] || (h->pool_owner[i] - 1u) >= XS_DESC_STATIC_PAGES)
                        && h->pool_touch_epoch[i] < min_epoch)
                    min_epoch = h->pool_touch_epoch[i];
            if (min_epoch != ~0ull)
            {
                LONG64 wt0 = xs_ft_now();
                ReleaseSRWLockExclusive(&h->page_lock);
                xs_device_wait_safe_epoch(h->dev, min_epoch, 500);
                xs_ft_add(XS_FT_FENCE_WAIT, wt0);
                waited = true;
                goto retry;
            }
        }
        if (best == ~0u)
        {
            static LONG warned;
            LONG w = InterlockedIncrement(&warned);
            if (w <= 32 || !(w & (w - 1)))
                ERR("descriptor page pool exhausted #%ld (heap %u, xbox page %u, f=%u, safe=%I64u); reusing oldest page\n",
                        (long)w, h->heap_id, xpage, frame, safe_epoch);
            for (i = 0, best_age = 0; i < XS_DESC_POOL_PAGES; ++i)
                if (!xs_desc_pool_is_pinned(h, i)
                        && (!h->pool_owner[i] || (h->pool_owner[i] - 1u) >= XS_DESC_STATIC_PAGES)
                        && (best == ~0u || frame - h->pool_touch[i] > best_age))
                {
                    best = i;
                    best_age = frame - h->pool_touch[i];
                }
        }
    }
    if (h->pool_owner[best])
    {
        UINT32 old = h->pool_owner[best] - 1u;
        InterlockedIncrement(&h->dev->desc_evictions);
        if (frame - h->pool_touch[best] > 60) InterlockedIncrement(&h->dev->desc_evictions_old);
        __atomic_store_n(&h->ring_pt[old], 0, __ATOMIC_RELEASE);
        h->stride_ptr[XS_DESC_STRIDE_SLOT + old] = XS_DESC_NULL_PAGE;
        xs_stride_mark_dirty(h, XS_DESC_STRIDE_SLOT + old);
    }
    pp = XS_DESC_RING_PAGE0 + best;
    /* Detach best from its old owner and pin it before releasing page_lock so the expensive
     * 256-slot host descriptor clear and twin teardown never stall concurrent readers! */
    h->pool_owner[best] = 0;
    xs_desc_pool_pin(h, best);
    h->pool_cursor = (best + 1u) % XS_DESC_POOL_PAGES;
    ReleaseSRWLockExclusive(&h->page_lock);

    /* Clear the host page now (before publishing ring_pt[xpage]): descriptors of the previous owner
     * must not leak, and later population must not clobber descriptors written by the caller. */
    if (h->null_page_src)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst, src = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(h->null_page_src);
        dst.ptr = h->host_cpu_start.ptr + ((SIZE_T)pp << XS_DESC_PAGE_SHIFT) * h->host_inc;
        ID3D12Device2_CopyDescriptorsSimple(h->dev->host_dev, 1u << XS_DESC_PAGE_SHIFT, dst, src,
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    if (h->stride_ptr)
    {
        UINT32 k, base = pp << XS_DESC_PAGE_SHIFT;
        bool has_twins = false;
        if (h->typed_twin_slot)
        {
            for (k = 0; k < (1u << XS_DESC_PAGE_SHIFT); ++k)
                if (__atomic_load_n(&h->typed_twin_slot[base + k], __ATOMIC_RELAXED)
                        || (h->dev->create_raw_window_srv && xs_desc_raw_window_meta(h->stride_ptr[base + k])))
                {
                    has_twins = true;
                    break;
                }
        }
        if (has_twins)
        {
            AcquireSRWLockExclusive(&h->twin_lock);
            for (k = 0; k < (1u << XS_DESC_PAGE_SHIFT); ++k)
            {
                if (h->typed_twin_slot[base + k])
                {
                    xs_desc_unpublish_raw_window(h, base + k, 4u);
                    xs_desc_drop_twin(h, base + k);
                }
                else if (h->dev->create_raw_window_srv && xs_desc_raw_window_meta(h->stride_ptr[base + k]))
                    xs_desc_unpublish_raw_window(h, base + k, 4u);
            }
            ReleaseSRWLockExclusive(&h->twin_lock);
        }
        for (k = 0; k < (1u << XS_DESC_PAGE_SHIFT); ++k)
        {
            h->stride_ptr[base + k] = 4u;
            h->stride_ptr[XS_DESC_RECORDS_BASE + base + k] = 0;
        }
        xs_stride_mark_dirty_range(h, base, 1u << XS_DESC_PAGE_SHIFT);
        xs_stride_mark_dirty_range(h, XS_DESC_RECORDS_BASE + base, 1u << XS_DESC_PAGE_SHIFT);
    }

    AcquireSRWLockExclusive(&h->page_lock);
    if (h->ring_pt[xpage])
    {
        /* Another thread mapped this xpage while we cleared best; return best to free pool. */
        UINT32 winner = h->ring_pt[xpage];
        h->pool_owner[best] = 0;
        __atomic_store_n(&h->pool_touch[best], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&h->pool_touch_epoch[best], 0, __ATOMIC_RELEASE);
        xs_desc_pool_unpin(h, best);
        xs_desc_touch_page_locked(h, winner);
        ReleaseSRWLockExclusive(&h->page_lock);
        return winner;
    }
    h->pool_owner[best] = (UINT16)(xpage + 1u);
    xs_desc_touch_page_locked(h, pp);
    generation = h->pool_gen[best] + 1u;
    __atomic_store_n(&h->pool_gen[best], generation ? generation : 1u, __ATOMIC_RELEASE);
    h->stride_ptr[XS_DESC_STRIDE_SLOT + xpage] = pp;
    h->stride_ptr[XS_DESC_REV_BASE + best] = xpage;
    xs_stride_mark_dirty(h, XS_DESC_STRIDE_SLOT + xpage);
    xs_stride_mark_dirty(h, XS_DESC_REV_BASE + best);
    xs_desc_queue_pending_page(h, best);
    __atomic_store_n(&h->ring_pt[xpage], (UINT16)pp, __ATOMIC_RELEASE);
    xs_desc_pool_unpin(h, best);
    ReleaseSRWLockExclusive(&h->page_lock);
    return pp;
}

static inline bool xs_is_raw_inline_vbuf(const UINT32 *dw)
{
    UINT64 raw_va;
    UINT32 stride, byte_sz;
    if (!dw[3] || !(dw[3] & 0xfffu) || dw[4] || dw[5] || dw[6] || dw[7]) return false;
    raw_va = (UINT64)dw[0] | (((UINT64)(dw[1] & 0xffffu)) << 32);
    if (raw_va < 0x10000ull || raw_va >= 0x0000800000000000ull || (raw_va & 3ull)) return false;
    stride = (dw[1] >> 16) & 0x3fffu;
    byte_sz = stride ? (dw[2] * stride) : dw[2];
    return byte_sz > 0 && byte_sz <= 65536u;
}

static inline UINT32 xs_desc_staged_q_gen(const struct xs_device *dev, UINT64 host_va)
{
    UINT64 base = dev->transient_gpu_va, sz = dev->transient_size;
    if (!host_va || !sz || host_va < base || host_va >= base + sz) return 0;
    return __atomic_load_n(&dev->transient_q_gen[(host_va - base) / (sz >> 2)], __ATOMIC_RELAXED);
}

static inline bool xs_desc_staged_va_live(const struct xs_device *dev, const struct xs_desc_entry *de)
{
    UINT64 base = dev->transient_gpu_va, sz = dev->transient_size;
    if (!de->staged_host_va) return false;
    if (!sz || de->staged_host_va < base || de->staged_host_va >= base + sz)
        return !xs_mirror_spill_backing(dev, de->staged_host_va, NULL, NULL);
    return de->staged_q_gen != 0
            && de->staged_q_gen == __atomic_load_n(&dev->transient_q_gen[(de->staged_host_va - base) / (sz >> 2)],
                    __ATOMIC_RELAXED);
}

/* A host page can span several guest VM regions. Read complete records
 * from the readable runs, without touching inaccessible or guarded pages. */
static void xs_desc_populate_page(struct xs_device *dev, struct xs_desc_heap *h,
        UINT32 first, UINT32 host_first, UINT32 pool_gen, MEMORY_BASIC_INFORMATION *layout)
{
    static const BYTE empty[(1u << XS_DESC_PAGE_SHIFT) * XS_DESC_INC_CBV_SRV_UAV];
    UINT32 records[1u << XS_DESC_PAGE_SHIFT][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)];
    const UINT64 *published = h->table_cache ? h->table_cache->published_slots : NULL;
    UINT32 count, k = 0;

    if (first >= h->desc.NumDescriptors) return;
    count = min(ARRAY_SIZE(records), h->desc.NumDescriptors - first);
    while (k < count)
    {
        const BYTE *src = h->shadow_cpu + (SIZE_T)(first + k) * h->xbox_inc;
        const BYTE *end;
        bool readable;
        UINT32 n, j;
        SIZE_T bytes;

        if (!h->shadow_external && xs_desc_memory_readable(src, (SIZE_T)(count - k) * h->xbox_inc))
        {
            readable = true;
            n = count - k;
        }
        else
        {
            end = layout->RegionSize ? (const BYTE *)layout->BaseAddress + layout->RegionSize : src;
            if (src < (const BYTE *)layout->BaseAddress || src >= end)
            {
                if (VirtualQuery(src, layout, sizeof(*layout)) != sizeof(*layout))
                {
                    layout->RegionSize = 0;
                    return;
                }
                end = (const BYTE *)layout->BaseAddress + layout->RegionSize;
            }
            readable = layout->State == MEM_COMMIT && !(layout->Protect & (PAGE_NOACCESS | PAGE_GUARD));
            n = min(count - k, (SIZE_T)(end - src) / h->xbox_inc);
            if (!n)
            {
                readable = readable && xs_ptr_is_readable(src + h->xbox_inc - 1, 1);
                n = 1;
            }
        }
        bytes = (SIZE_T)n * h->xbox_inc;
        if (readable && xs_desc_read_records(records, src, bytes))
        {
            /* The new host page was cleared at assignment. With no
             * guest records or metadata to reconcile, it is ready. */
            if (h->table_cache && !ReadAcquire64(&h->table_cache->epochs[first >> XS_DESC_PAGE_SHIFT])
                    && !memcmp(records, empty, bytes))
            {
                k += n;
                continue;
            }
            for (j = 0; j < n;)
            {
                UINT32 idx = first + k + j, slot = idx - XS_DESC_RING_BASE;
                UINT32 low = idx % 64, len = min(n - j, 64 - low), i;
                UINT64 selected = published ? published[slot / 64] >> low : 0;

                selected &= ~0ull >> (64 - len);
                if (!published || memcmp(records[j], empty, len * sizeof(records[0])))
                {
                    for (i = 0; i < len; ++i)
                    {
                        const UINT32 *dw = records[j + i];

                        if ((!published && h->entries[idx + i].kind != XS_DESC_EMPTY)
                                || xs_is_cbv(dw) || xs_is_buffer_srv(dw)
                                || dw[0] == XS_DESC_TOKEN_MAGIC || xs_is_raw_inline_vbuf(dw))
                            selected |= 1ull << i;
                    }
                }
                while (selected)
                {
                    UINT32 slot_idx, slot_host;
                    const UINT32 *dw;
                    const struct xs_desc_entry *de;

                    i = __builtin_ctzll(selected);
                    selected &= selected - 1;
                    slot_idx = idx + i;
                    slot_host = host_first + k + j + i;
                    dw = records[j + i];
                    de = &h->entries[slot_idx];
                    /* Recording threads may have already written fresh frame descriptors
                     * into this newly mapped page before submit-time pending flush runs. */
                    if (pool_gen && de->staged_host_idx == slot_host && de->staged_pool_gen == pool_gen
                            && de->kind != XS_DESC_EMPTY && !de->needs_population
                            && ((dw[0] == XS_DESC_TOKEN_MAGIC
                                    && ((dw[1] == h->heap_id && dw[2] == slot_idx && dw[3] == de->gen)
                                        || (dw[1] == de->mirrored_src_heap_id && dw[2] == de->mirrored_src_idx
                                            && dw[3] == de->mirrored_src_gen)))
                                || (xs_is_cbv(dw) && xs_desc_matches_inline_cbv(de, dw))
                                || (xs_is_buffer_srv(dw) && xs_desc_matches_inline_srv(de, dw)
                                    && de->format == (de->srv_stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS)
                                    && de->srv_buf_flags == (de->srv_stride ? 0u : D3D12_BUFFER_SRV_FLAG_RAW)
                                    && de->srv_comp_map == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING))
                            && (!de->staged_host_va || xs_desc_staged_va_live(dev, de)))
                        continue;
                    /* Use restage_live=false: missing/expired slots still get populated, while
                     * live mirrors avoid hammering dev->stage_lock (draw binds still restage live). */
                    xs_desc_sync_slot_at_locked(dev, h, slot_idx, dw, false, slot_host, NULL);
                }
                j += len;
            }
        }
        else
        {
            /* The new host page cannot inherit a view from an old
             * assignment. A later write of the same bytes must retry. */
            for (j = 0; j < n; ++j)
            {
                UINT32 idx = first + k + j;

                h->entries[idx].needs_population = true;
                xs_desc_invalidate_table_slot(h, idx);
                xs_desc_invalidate_watch_slot(h, idx);
            }
        }
        k += n;
    }
}

#define XS_DESC_FLUSH_HELPERS 3u

struct xs_desc_flush_item
{
    UINT32 pool, generation, first, host_first, xpage;
};

struct xs_desc_flush_pool
{
    SRWLOCK lock;
    CONDITION_VARIABLE start_cv, done_cv;
    HANDLE threads[XS_DESC_FLUSH_HELPERS];
    UINT32 thread_count;
    bool stop;
    UINT64 seq;
    struct xs_device *dev;
    struct xs_desc_heap *heap;
    const struct xs_desc_flush_item *items;
    UINT32 count;
    volatile LONG next_idx;
    UINT32 remaining_workers;
};

static void xs_desc_flush_run_items(struct xs_device *dev, struct xs_desc_heap *h,
        const struct xs_desc_flush_item *items, UINT32 count, volatile LONG *next_idx, bool open_write_batch)
{
    static void (CDECL *begin_write_batch)(ID3D12Device *, struct vkd3d_descriptor_write_batch *);
    static void (CDECL *end_write_batch)(struct vkd3d_descriptor_write_batch *);
    static void (CDECL *set_group_batch)(ID3D12DescriptorHeap *);
    static INIT_ONCE batch_init = INIT_ONCE_STATIC_INIT;
    struct vkd3d_descriptor_write_batch wb;
    MEMORY_BASIC_INFORMATION layout = {0};
    BOOL pending;
    bool wb_active = false;
    LONG idx;

    if (InitOnceBeginInitialize(&batch_init, 0, &pending, NULL) && pending)
    {
        HMODULE mod = GetModuleHandleW(L"wined3d.dll");
        if (mod)
        {
            begin_write_batch = (void *)GetProcAddress(mod, "vkd3d_begin_descriptor_write_batch");
            end_write_batch = (void *)GetProcAddress(mod, "vkd3d_end_descriptor_write_batch");
            set_group_batch = (void *)GetProcAddress(mod, "vkd3d_set_descriptor_group_batch");
        }
        InitOnceComplete(&batch_init, 0, NULL);
    }
    if (open_write_batch && begin_write_batch && end_write_batch)
    {
        begin_write_batch((ID3D12Device *)dev->host_dev, &wb);
        wb_active = true;
    }
    if (set_group_batch) set_group_batch(h->host_heap);

    while ((idx = InterlockedIncrement(next_idx) - 1) < (LONG)count)
    {
        const struct xs_desc_flush_item *it = &items[idx];
        struct xs_desc_lock_guard guard;

        xs_desc_lock_pages(dev, h->heap_id, it->xpage, it->xpage, &guard);
        xs_desc_populate_page(dev, h, it->first, it->host_first, it->generation, &layout);
        xs_desc_unlock_pages(dev, &guard);
    }

    if (set_group_batch) set_group_batch(NULL);
    if (wb_active) end_write_batch(&wb);
}

static DWORD WINAPI xs_desc_flush_worker_proc(void *param)
{
    struct xs_desc_flush_pool *p = param;
    UINT64 seen = 0;

    for (;;)
    {
        struct xs_device *dev;
        struct xs_desc_heap *h;
        const struct xs_desc_flush_item *items;
        UINT32 count;

        AcquireSRWLockExclusive(&p->lock);
        while (!p->stop && p->seq == seen)
            SleepConditionVariableSRW(&p->start_cv, &p->lock, INFINITE, 0);
        if (p->stop)
        {
            ReleaseSRWLockExclusive(&p->lock);
            return 0;
        }
        seen = p->seq;
        dev = p->dev;
        h = p->heap;
        items = p->items;
        count = p->count;
        ReleaseSRWLockExclusive(&p->lock);

        xs_desc_flush_run_items(dev, h, items, count, &p->next_idx, true);

        AcquireSRWLockExclusive(&p->lock);
        if (--p->remaining_workers == 0)
            WakeConditionVariable(&p->done_cv);
        ReleaseSRWLockExclusive(&p->lock);
    }
}

static struct xs_desc_flush_pool *xs_desc_flush_pool_get(struct xs_device *dev)
{
    static int s_par = -1;
    struct xs_desc_flush_pool *p;
    UINT32 i;

    if (s_par < 0)
    {
        const char *e = XS_GETENV("XS_DESC_PAR_FLUSH");
        s_par = (e && e[0] == '0' && !e[1]) ? 0 : 1;
    }
    if (!s_par) return NULL;
    if ((p = ReadPointerAcquire((void *const volatile *)&dev->desc_flush_pool))) return p;
    p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*p));
    if (!p) return NULL;
    InitializeSRWLock(&p->lock);
    InitializeConditionVariable(&p->start_cv);
    InitializeConditionVariable(&p->done_cv);
    for (i = 0; i < XS_DESC_FLUSH_HELPERS; ++i)
    {
        HANDLE t = CreateThread(NULL, 0, xs_desc_flush_worker_proc, p, 0, NULL);
        if (!t) break;
        p->threads[p->thread_count++] = t;
    }
    if (!p->thread_count)
    {
        HeapFree(GetProcessHeap(), 0, p);
        return NULL;
    }
    if (InterlockedCompareExchangePointer((void *volatile *)&dev->desc_flush_pool, p, NULL))
    {
        AcquireSRWLockExclusive(&p->lock);
        p->stop = true;
        WakeAllConditionVariable(&p->start_cv);
        ReleaseSRWLockExclusive(&p->lock);
        WaitForMultipleObjects(p->thread_count, p->threads, TRUE, INFINITE);
        for (i = 0; i < p->thread_count; ++i) CloseHandle(p->threads[i]);
        HeapFree(GetProcessHeap(), 0, p);
        return ReadPointerAcquire((void *const volatile *)&dev->desc_flush_pool);
    }
    return p;
}

void xs_desc_flush_pool_destroy(struct xs_device *dev)
{
    struct xs_desc_flush_pool *p = dev ? dev->desc_flush_pool : NULL;
    UINT32 i;

    if (!p) return;
    dev->desc_flush_pool = NULL;
    AcquireSRWLockExclusive(&p->lock);
    p->stop = true;
    WakeAllConditionVariable(&p->start_cv);
    ReleaseSRWLockExclusive(&p->lock);
    if (p->thread_count)
        WaitForMultipleObjects(p->thread_count, p->threads, TRUE, INFINITE);
    for (i = 0; i < p->thread_count; ++i) CloseHandle(p->threads[i]);
    HeapFree(GetProcessHeap(), 0, p);
}

void xs_desc_audit_heap_usage(struct xs_device *dev)
{
    UINT32 hi;

    if (!dev || !dev->desc_heaps) return;
    for (hi = 0; hi < dev->desc_heap_count; ++hi)
    {
        struct xs_desc_heap *h = dev->desc_heaps[hi];
        UINT32 static_used = 0, static_pages_used = 0, max_static = 0, ring_used = 0, ring_pages_used = 0, i, p;
        UINT32 static_buckets[6] = {0};
        if (!h || !h->ring_pt || !h->entries) continue;
        for (p = 0; p < XS_DESC_STATIC_PAGES && (p << XS_DESC_PAGE_SHIFT) < h->desc.NumDescriptors; ++p)
        {
            bool any = false;
            for (i = 0; i < (1u << XS_DESC_PAGE_SHIFT); ++i)
            {
                UINT32 idx = (p << XS_DESC_PAGE_SHIFT) + i;
                if (idx < h->desc.NumDescriptors && h->entries[idx].kind != XS_DESC_EMPTY)
                {
                    ++static_used;
                    max_static = idx;
                    any = true;
                }
            }
            if (any)
            {
                ++static_pages_used;
                if (p / 256u < 6u) ++static_buckets[p / 256u];
            }
        }
        for (p = XS_DESC_STATIC_PAGES; p < XS_DESC_MAX_XBOX_PAGES && (p << XS_DESC_PAGE_SHIFT) < h->desc.NumDescriptors; ++p)
        {
            bool any = false;
            for (i = 0; i < (1u << XS_DESC_PAGE_SHIFT); ++i)
            {
                UINT32 idx = (p << XS_DESC_PAGE_SHIFT) + i;
                if (idx < h->desc.NumDescriptors && h->entries[idx].kind != XS_DESC_EMPTY)
                {
                    ++ring_used;
                    any = true;
                }
            }
            if (any) ++ring_pages_used;
        }
        WARN("HEAP_AUDIT id=%u num=%u static_used=%u/%u(pages=%u/%u b=[%u,%u,%u,%u,%u,%u] max=%u) ring_used=%u ring_pages_touched=%u pool=%u twins=%u/%u wide=%u/%u\n",
                h->heap_id, h->desc.NumDescriptors, static_used, XS_DESC_STATIC_END,
                static_pages_used, XS_DESC_STATIC_PAGES,
                static_buckets[0], static_buckets[1], static_buckets[2],
                static_buckets[3], static_buckets[4], static_buckets[5],
                max_static, ring_used, ring_pages_used, XS_DESC_POOL_PAGES,
                h->twin_range[0].allocated, XS_DESC_WIDE_BASE,
                h->twin_range[1].allocated, XS_DESC_WIDE_SLOTS);
    }
}

/* Populate host pages mapped since the last call from the Xbox shadow.
 * Recording threads call with blocking=false so they never convoy behind another
 * thread's page population; submission paths call with blocking=true to ensure
 * every newly mapped page is populated before the GPU sees it. */
static void xs_desc_flush_pending_pages_impl(struct xs_device *dev, struct xs_desc_heap *h,
        bool blocking, bool caller_has_batch)
{
    struct { UINT32 pool, generation; } pending[256];
    struct xs_desc_flush_item work[256];
    UINT32 n, m, i;
    bool dp;
    LONG64 t_pf0, t_pf1;

    if (!h || !__atomic_load_n(&h->pending_count, __ATOMIC_ACQUIRE)) return;
    dp = xs_draw_prof_enabled();
    t_pf0 = dp ? xs_ft_now() : 0;
    if (blocking)
        AcquireSRWLockExclusive(&h->flush_lock);
    else if (!TryAcquireSRWLockExclusive(&h->flush_lock))
        return;
    t_pf1 = dp ? xs_ft_now() : 0;
    if (dp) { __atomic_fetch_add(&xs_dp_ticks[1], t_pf1 - t_pf0, __ATOMIC_RELAXED); __atomic_fetch_add(&xs_dp_calls[1], 1, __ATOMIC_RELAXED); }
    AcquireSRWLockExclusive(&h->page_lock);
    while (h->pending_head)
    {
        for (n = 0; n < ARRAY_SIZE(pending) && h->pending_head; ++n)
        {
            UINT32 pool = h->pending_head - 1;
            struct xs_desc_pending_page *page = &h->pending_pages[pool];

            pending[n].pool = pool;
            pending[n].generation = page->generation;
            xs_desc_unlink_pending_page(h, page);
        }
        /* Pin all live pages in the batch under page_lock once, then populate in parallel! */
        m = 0;
        for (i = n; i; --i)
        {
            UINT32 pool = pending[i - 1].pool, first, host_page, xpage;

            if (pending[i - 1].generation != h->pool_gen[pool] || !h->pool_owner[pool]) continue;
            first = ((UINT32)h->pool_owner[pool] - 1) << XS_DESC_PAGE_SHIFT;
            xpage = first >> XS_DESC_PAGE_SHIFT;
            host_page = XS_DESC_RING_PAGE0 + pool;
            xs_desc_pool_pin(h, pool);
            xs_desc_touch_page_locked(h, host_page);
            work[m].pool = pool;
            work[m].generation = pending[i - 1].generation;
            work[m].first = first;
            work[m].host_first = host_page << XS_DESC_PAGE_SHIFT;
            work[m].xpage = xpage;
            ++m;
        }
        if (m)
        {
            struct xs_desc_flush_pool *pool_thr = (m >= 2u) ? xs_desc_flush_pool_get(dev) : NULL;

            ReleaseSRWLockExclusive(&h->page_lock);
            if (pool_thr && pool_thr->thread_count)
            {
                AcquireSRWLockExclusive(&pool_thr->lock);
                pool_thr->dev = dev;
                pool_thr->heap = h;
                pool_thr->items = work;
                pool_thr->count = m;
                pool_thr->next_idx = 0;
                pool_thr->remaining_workers = pool_thr->thread_count;
                ++pool_thr->seq;
                WakeAllConditionVariable(&pool_thr->start_cv);
                ReleaseSRWLockExclusive(&pool_thr->lock);

                xs_desc_flush_run_items(dev, h, work, m, &pool_thr->next_idx, !caller_has_batch);

                AcquireSRWLockExclusive(&pool_thr->lock);
                while (pool_thr->remaining_workers > 0)
                    SleepConditionVariableSRW(&pool_thr->done_cv, &pool_thr->lock, INFINITE, 0);
                ReleaseSRWLockExclusive(&pool_thr->lock);
            }
            else
            {
                volatile LONG single_idx = 0;
                xs_desc_flush_run_items(dev, h, work, m, &single_idx, !caller_has_batch);
            }
            AcquireSRWLockExclusive(&h->page_lock);
            for (i = 0; i < m; ++i)
            {
                xs_desc_pool_unpin(h, work[i].pool);
                h->pending_pages[work[i].pool].generation = 0;
            }
        }
        /* A racing flush must wait while a batch is being processed. */
        __atomic_store_n(&h->pending_count, h->pending_count - n, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&h->page_lock);
    ReleaseSRWLockExclusive(&h->flush_lock);
    if (dp) { __atomic_fetch_add(&xs_dp_ticks[3], xs_ft_now() - t_pf1, __ATOMIC_RELAXED); __atomic_fetch_add(&xs_dp_calls[3], 1, __ATOMIC_RELAXED); }
}

void xs_desc_flush_pending_pages(struct xs_device *dev, struct xs_desc_heap *h)
{
    xs_desc_flush_pending_pages_impl(dev, h, true, false);
}

void xs_desc_flush_pending_pages_batched(struct xs_device *dev, struct xs_desc_heap *h)
{
    xs_desc_flush_pending_pages_impl(dev, h, true, true);
}

static inline void xs_desc_flush_pending_pages_try(struct xs_device *dev, struct xs_desc_heap *h)
{
    static int s_defer = -1;
    if (s_defer < 0)
    {
        const char *e = XS_GETENV("XS_DEFER_PEND_FLUSH");
        s_defer = (e && e[0] == '0' && !e[1]) ? 0 : 1;
    }
    if (s_defer) return;
    /* Batch at least 8 pending pages before opportunistically flushing on a recording thread
     * so the 4-worker parallel flush pool runs at full parallelism instead of 1-page serial calls. */
    if (!h || __atomic_load_n(&h->pending_count, __ATOMIC_ACQUIRE) < 8u) return;
    xs_desc_flush_pending_pages_impl(dev, h, false, false);
}

/* Map an Xbox descriptor index into the bounded host Vulkan descriptor heap (see XS_DESC_RING_BASE). */
static inline UINT32 xs_desc_identity_slots(const struct xs_desc_heap *h)
{
    /* Pair-lock, diag, and raw-metadata slots sit in [PAIR_LOCK, STRIDE). */
    return h->ring_pt ? XS_DESC_RING_BASE : h->stride_buf ? XS_DESC_PAIR_LOCK_SLOT : h->host_num_descs;
}

UINT32 xs_desc_host_index(struct xs_desc_heap *h, UINT32 xbox_idx)
{
    UINT32 usable, xpage, pp;
    if (!h || !h->host_num_descs) return 0;
    if (h->ring_pt && h->stride_ptr)
    {
        if (xbox_idx < XS_DESC_RING_BASE) return xbox_idx;
        xpage = xbox_idx >> XS_DESC_PAGE_SHIFT;
        if (xpage >= XS_DESC_MAX_XBOX_PAGES) return XS_DESC_NULL_PAGE << XS_DESC_PAGE_SHIFT;
        /* A hit already touched in this frame and submission has nothing to
         * update. Recheck ownership after reading the physical page's stamps:
         * eviction can transfer that page, and its stamps, to another owner. */
        pp = __atomic_load_n(&h->ring_pt[xpage], __ATOMIC_ACQUIRE);
        if (pp && xs_desc_page_current(h, pp)
                && pp == __atomic_load_n(&h->ring_pt[xpage], __ATOMIC_ACQUIRE))
            return (pp << XS_DESC_PAGE_SHIFT) | (xbox_idx & ((1u << XS_DESC_PAGE_SHIFT) - 1u));
        /* Shared lock protects ring_pt[xpage] from concurrent eviction while allowing
         * all recording threads to stamp pool_touch / pool_touch_epoch atomically in parallel. */
        AcquireSRWLockShared(&h->page_lock);
        pp = h->ring_pt[xpage];
        if (pp) xs_desc_touch_page_locked(h, pp);
        ReleaseSRWLockShared(&h->page_lock);
        if (!pp) pp = xs_desc_map_page(h, xpage);
        return (pp << XS_DESC_PAGE_SHIFT) | (xbox_idx & ((1u << XS_DESC_PAGE_SHIFT) - 1u));
    }
    usable = h->stride_buf ? XS_DESC_PAIR_LOCK_SLOT : h->host_num_descs;
    if (xbox_idx < usable) return xbox_idx;
    return xbox_idx % usable;
}

/* Diagnostic: detect two different Xbox descriptor slots landing on the same host slot within a few frames
 * (heap folding aliasing). Only tracks the shared region [491520, XS_DESC_STRIDE_SLOT). */
static void xs_dbg_alias_check(struct xs_device *dev, struct xs_desc_heap *h, UINT32 idx, UINT32 host_idx)
{
    static int s_alias_enabled = -1;
    static UINT32 *owner, *owner_frame;
    static LONG n_alias;
    UINT32 frame, rel;

    if (s_alias_enabled < 0)
    {
        const char *e = XS_GETENV("XS_DBG_DESC_ALIAS");
        s_alias_enabled = (e && !strcmp(e, "1")) ? 1 : 0;
    }
    if (!s_alias_enabled) return;
    frame = (UINT32)dev->dbg_present_count;
    if (h->desc.NumDescriptors <= XS_DESC_STRIDE_SLOT || host_idx < 491520u || host_idx >= XS_DESC_TYPED_BASE) return;
    if (!owner)
    {
        owner = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (XS_DESC_TYPED_BASE - 491520u) * sizeof(UINT32));
        owner_frame = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (XS_DESC_TYPED_BASE - 491520u) * sizeof(UINT32));
        if (!owner || !owner_frame) return;
    }
    rel = host_idx - 491520u;
    if (owner[rel] && owner[rel] != idx + 1 && frame - owner_frame[rel] <= 4)
    {
        LONG n = InterlockedIncrement(&n_alias);
        if (n <= 20 || !(n & (n - 1)))
            ERR("DESC_ALIAS #%ld f=%u host=%u xbox=%u previous xbox=%u (f=%u)\n", (long)n, frame, host_idx, idx,
                    owner[rel] - 1, owner_frame[rel]);
    }
    owner[rel] = idx + 1;
    owner_frame[rel] = frame;
}


/* Host CBV range for an Xbox CBV. Scarlett CBV descriptors are stride-16 V#s with num_records = size/16
 * (d3d12_xs.h CreateConstantBufferView): buffer_load with OFFEN and no IDXEN is only index-checked, so shaders
 * may legally read past SizeInBytes (meshlet data). XS_CBV_FULL=1 (experiment): expose up to 64 KiB. */
static UINT32 xs_cbv_host_size(struct xs_device *dev, UINT64 xbox_va, UINT32 size_bytes)
{
    static int full = -1;
    UINT32 sz = (size_bytes + 255u) & ~255u;
    if (full < 0) full = XS_GETENV("XS_CBV_FULL") ? 1 : 0;
    if (full)
    {
        UINT64 off = 0;
        struct xs_resource *res = xs_va_lookup(dev, xbox_va, &off);
        UINT64 rem = (res && off < res->size_bytes) ? res->size_bytes - off : 65536;
        UINT32 want = rem >= 65536 ? 65536u : (UINT32)((rem + 255u) & ~255ull);
        if (want > sz) sz = want;
    }
    return sz;
}

static struct xs_resource *xs_persistent_buffer_view(struct xs_device *dev, UINT64 va, UINT32 size)
{
    D3D12_RESOURCE_DESC rd = {0};
    if (!size || size > XS_BUFFER_SRV_STAGE_LIMIT) return NULL;
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return xs_resource_get_or_create_raw(dev, va, &rd, DXGI_FORMAT_UNKNOWN, 0);
}

static bool xs_sparse_srv_crosses_buffer(const struct xs_resource *res, UINT64 va, UINT64 size)
{
    UINT64 offset;

    if (!res || !res->sparse) return false;
    offset = va - res->xbox_va;
    return offset < res->desc.Width && size > res->desc.Width - offset;
}

static bool xs_desc_uses_persistent_srv(const struct xs_desc_heap *h, UINT32 idx, UINT32 size)
{
    const char *stable;

    if (!h->ring_pt || idx >= XS_DESC_STATIC_END || !size || (size & 3)) return false;
    stable = XS_GETENV("XS_STABLE_RAW_SRV");
    return !stable || strcmp(stable, "0");
}

static bool xs_desc_has_sparse_srv(const struct xs_desc_entry *entry)
{
    const struct xs_resource *res = entry->res;
    UINT64 offset;

    if (entry->kind != XS_DESC_SRV || !res || !res->sparse || !entry->staged_host_sz || entry->gpu_va < res->xbox_va)
        return false;
    offset = entry->gpu_va - res->xbox_va;
    return offset < res->desc.Width && entry->staged_host_sz <= res->desc.Width - offset
            && entry->staged_host_va == res->host_va + offset;
}

/* A certified inline descriptor occupies one registered host buffer and
 * needs no CPU staging. Its backing is selected at the first guest byte. */
static inline bool xs_desc_reuse_native_buffer(const struct xs_device *dev, struct xs_desc_entry *entry)
{
    UINT32 previous = entry->native_buffer_va_generation;
    UINT64 current = ReadAcquire64(&dev->va_index.change);

    if (previous == current) return true;
    if (current > UINT_MAX || current < previous || (current & 1)) return false;
    if (!xs_va_region_unchanged(dev, entry->gpu_va, previous, current))
    {
        const struct xs_va_range address = {entry->gpu_va, entry->gpu_va};

        /* Nearby allocations can share a region. Bound the exact test
         * to a single registration and removal before resolving again. */
        if (current - previous > 4 || !xs_va_compare_history(dev, &address, previous, current)) return false;
    }
    entry->native_buffer_va_generation = current;
    return true;
}

static bool xs_texture_hold_enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *e = XS_GETENV("XS_TEXTURE_PUBLISH_HOLD");
        on = (e && strcmp(e, "0")) ? 1 : 0;
    }
    return on != 0;
}

/* Texture replacements are rare, but every token sync and descriptor write checks for
 * one. Keep unrelated slots off the pending list lock, even during a streaming burst.
 * The bitmap lives until heap destruction. The destination stripe orders same-slot use. */
static bool xs_desc_has_pending_texture(const struct xs_desc_heap *heap, UINT32 idx)
{
    const UINT32 *bits;

    if (!__atomic_load_n(&heap->pending_tex_count, __ATOMIC_RELAXED)) return false;
    bits = __atomic_load_n(&heap->pending_tex_bits, __ATOMIC_ACQUIRE);
    return bits && (__atomic_load_n(&bits[idx >> 5], __ATOMIC_RELAXED) & (1u << (idx & 31)));
}

static bool xs_desc_pending_texture_range(const struct xs_desc_heap *heap, UINT32 first, UINT32 count)
{
    UINT32 i;

    if (!__atomic_load_n(&heap->pending_tex_count, __ATOMIC_RELAXED)) return false;
    for (i = 0; i < count; ++i)
        if (xs_desc_has_pending_texture(heap, first + i)) return true;
    return false;
}

static void xs_desc_unlink_texture_pending(struct xs_device *dev, struct xs_desc_heap *heap,
        struct xs_desc_texture_pending **link)
{
    struct xs_desc_texture_pending *pending = *link;

    *link = pending->next;
    __atomic_fetch_and(&heap->pending_tex_bits[pending->index >> 5], ~(1u << (pending->index & 31)), __ATOMIC_RELAXED);
    InterlockedDecrement(&heap->pending_tex_count);
    if (dev) InterlockedDecrement(&dev->pending_tex_total);
}

static void xs_desc_free_texture_pending(struct xs_device *dev,
        struct xs_desc_texture_pending *pending, bool cancelled)
{
    if (dev)
    {
        struct xs_desc_heap *source = find_heap_by_id(dev, pending->src_heap);
        if (source && source->is_detached && source->detached_ring && source->detached_ring->meta
                && pending->src_idx < source->desc.NumDescriptors)
        {
            struct xs_detached_ring *ring = source->detached_ring;
            struct xs_detached_slot_meta *meta = &ring->meta[pending->src_idx];
            AcquireSRWLockExclusive(&ring->remat_locks[pending->src_idx & 63u]);
            if (meta->gen == pending->src_gen)
            {
                if (meta->hold_refs > 0) meta->hold_refs--;
                __atomic_store_n(&meta->fence_epoch,
                        (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE) + 1u, __ATOMIC_RELAXED);
                __atomic_store_n(&meta->touch_ms, GetTickCount64(), __ATOMIC_RELAXED);
                if (cancelled && (meta->flags & XS_DET_META_HOLD_TEMP)
                        && !(meta->flags & XS_DET_META_CAN_REMAT) && meta->hold_refs == 0)
                {
                    __atomic_store_n(&meta->flags,
                            (UINT8)(meta->flags | XS_DET_META_HOLD_CANCELLED), __ATOMIC_RELEASE);
                    if (ring->active_slots)
                        __atomic_fetch_or(&ring->active_slots[pending->src_idx / 64u],
                                1ull << (pending->src_idx % 64u), __ATOMIC_RELAXED);
                }
            }
            ReleaseSRWLockExclusive(&ring->remat_locks[pending->src_idx & 63u]);
        }
    }
    if (pending->old_res) IUnknown_Release((IUnknown *)pending->old_res);
    if (pending->new_res) IUnknown_Release((IUnknown *)pending->new_res);
    HeapFree(GetProcessHeap(), 0, pending);
}

static void xs_desc_drop_texture_pending(struct xs_device *dev, struct xs_desc_heap *heap, UINT32 idx)
{
    struct xs_desc_texture_pending **link, *removed = NULL;

    if (!heap || !xs_desc_has_pending_texture(heap, idx)) return;
    AcquireSRWLockExclusive(&heap->pending_tex_lock);
    link = &heap->pending_textures;
    while (*link)
    {
        struct xs_desc_texture_pending *pending = *link;
        if (pending->index != idx)
        {
            link = &pending->next;
            continue;
        }
        removed = pending;
        xs_desc_unlink_texture_pending(dev, heap, link);
        break;
    }
    ReleaseSRWLockExclusive(&heap->pending_tex_lock);
    if (removed) xs_desc_free_texture_pending(dev, removed, true);
}

static UINT64 xs_desc_texture_epoch(const struct xs_resource *res)
{
    UINT64 epoch;

    /* A new raw image gets its XG layout at its first dirty scan. */
    if (!res || !(res->is_raw_placed || res->is_placed_x) || res->sparse
            || res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || !res->cpu_ptr
            || (!res->is_raw_placed && !res->xg_comp)) return 0;
    if ((res->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
            | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
            | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
            || __atomic_load_n(&res->gpu_written, __ATOMIC_ACQUIRE))
        return 0;
    epoch = __atomic_load_n(&res->texture_upload_epoch, __ATOMIC_ACQUIRE);
    /* Zero means that the first upload has not been selected yet. The epoch is armed before packing starts. */
    return epoch ? epoch : UINT64_MAX;
}

static bool xs_desc_same_texture_shape_res(const struct xs_desc_entry *old, const struct xs_resource *next_res,
        UINT8 next_tclass, UINT32 next_slot_meta)
{
    const D3D12_RESOURCE_DESC *a, *b;

    if (old->kind != XS_DESC_SRV || old->is_buf_srv || !old->res || !next_res || old->res == next_res
            || old->typed_tclass != next_tclass || old->slot_meta != next_slot_meta) return false;
    a = &old->res->desc;
    b = &next_res->desc;
    /* Allow Width/Height/MipLevels/Format changes across mip-streaming upgrades so the
     * previous uploaded mip stays bound while the new mip's CopyTextureRegion finishes. */
    return a->Dimension == b->Dimension && a->DepthOrArraySize == b->DepthOrArraySize
            && a->SampleDesc.Count == b->SampleDesc.Count && a->SampleDesc.Quality == b->SampleDesc.Quality;
}

/* A visible static slot can still be sampled by earlier submissions. A finer host
 * image for the same guest texture starts empty. Leave the last completed mip in
 * that slot until the replacement copy completes. Similar shape alone cannot
 * identify a texture, especially after VA reuse or a change of CPU ownership. */
static UINT64 xs_desc_texture_hold_epoch(struct xs_device *dev, const struct xs_desc_heap *heap, UINT32 idx,
        const struct xs_desc_entry *old, struct xs_resource *next, DXGI_FORMAT format,
        UINT8 tclass, UINT32 meta)
{
    const struct xs_resource *prev = old->res;
    UINT64 safe, epoch, previous = 0;

    if (heap->publishing_textures || heap->is_detached || heap->immutable_views
            || !(heap->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) return 0;
    if (!xs_texture_hold_enabled())
    {
        if (idx >= (heap->ring_pt ? XS_DESC_STATIC_END : heap->host_num_descs)
                || !old->raw_copy || old->kind != XS_DESC_SRV || old->is_buf_srv
                || !prev || !next || !next->is_raw_placed || !prev->is_raw_placed
                || prev->host_base_mip <= next->host_base_mip || !prev->host_res || !next->host_res
                || prev->host_res == next->host_res || !prev->xbox_va || prev->xbox_va != next->xbox_va
                || prev->cpu_ptr != next->cpu_ptr || prev->size_bytes != next->size_bytes
                || !prev->is_tiled || !next->is_tiled || prev->xg_layout != next->xg_layout
                || prev->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
                || prev->desc.SampleDesc.Count != 1 || prev->desc.DepthOrArraySize != 1
                || prev->desc.Width != next->desc.Width || prev->desc.Height != next->desc.Height
                || prev->desc.MipLevels != next->desc.MipLevels || prev->desc.Format != next->desc.Format
                || old->format != format || __atomic_load_n(&prev->cpu_dirty, __ATOMIC_ACQUIRE)
                || __atomic_load_n(&prev->raw_deferred_remap, __ATOMIC_ACQUIRE))
            return 0;
        previous = xs_desc_texture_epoch(prev);
        if (!previous || previous == UINT64_MAX) return 0;
    }
    if (!xs_desc_same_texture_shape_res(old, next, tclass, meta)) return 0;
    /* A deferred remap invalidates the epoch on reactivation. A pending
     * publication must wait for that upload even before slot metadata changes. */
    if (next && next->is_raw_placed && __atomic_load_n(&next->raw_idle, __ATOMIC_ACQUIRE))
        xs_raw_reactivate(dev, next);
    if (!(epoch = xs_desc_texture_epoch(next))) return 0;
    safe = xs_device_gpu_safe_epoch(dev);
    return previous <= safe && safe < epoch ? epoch : 0;
}

/* The caller still owns the destination stripe. Publish the detached or immutable
 * source generation only if both it and the guest token survive until completion. */
static bool xs_desc_hold_texture_locked(struct xs_device *dev, struct xs_desc_heap *heap, UINT32 idx,
        const struct xs_desc_entry *old, const struct xs_desc_entry *next,
        UINT32 src_hid, UINT32 src_idx, UINT32 src_gen, UINT64 epoch)
{
    struct xs_desc_texture_pending *node, *replaced = NULL;

    if (!__atomic_load_n(&heap->pending_tex_bits, __ATOMIC_ACQUIRE))
    {
        SIZE_T words = ((SIZE_T)heap->desc.NumDescriptors + 31) / 32;
        UINT32 *bits = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, words * sizeof(*bits));

        if (!bits) return false;
        if (InterlockedCompareExchangePointer((void **)&heap->pending_tex_bits, bits, NULL))
            HeapFree(GetProcessHeap(), 0, bits);
    }
    if (!(node = HeapAlloc(GetProcessHeap(), 0, sizeof(*node)))) return false;
    node->index = idx;
    node->src_heap = src_hid;
    node->src_idx = src_idx;
    node->src_gen = src_gen;
    node->epoch = epoch;
    node->old_res = old->res;
    node->new_res = next->res;
    IUnknown_AddRef((IUnknown *)node->old_res);
    IUnknown_AddRef((IUnknown *)node->new_res);
    {
        struct xs_desc_heap *source = find_heap_by_id(dev, src_hid);
        if (source && source->is_detached && source->detached_ring && source->detached_ring->meta
                && src_idx < source->desc.NumDescriptors)
        {
            struct xs_detached_ring *ring = source->detached_ring;
            AcquireSRWLockExclusive(&ring->remat_locks[src_idx & 63u]);
            if (ring->meta[src_idx].gen == src_gen)
                ring->meta[src_idx].hold_refs++;
            ReleaseSRWLockExclusive(&ring->remat_locks[src_idx & 63u]);
        }
    }

    AcquireSRWLockExclusive(&heap->pending_tex_lock);
    if (xs_desc_has_pending_texture(heap, idx))
    {
        struct xs_desc_texture_pending **link = &heap->pending_textures;

        while (*link && (*link)->index != idx) link = &(*link)->next;
        if ((replaced = *link)) xs_desc_unlink_texture_pending(dev, heap, link);
    }
    node->next = heap->pending_textures;
    heap->pending_textures = node;
    __atomic_fetch_or(&heap->pending_tex_bits[idx >> 5], 1u << (idx & 31), __ATOMIC_RELAXED);
    InterlockedIncrement(&heap->pending_tex_count);
    InterlockedIncrement(&dev->pending_tex_total);
    InterlockedIncrement(&dev->pending_tex_held_stat);
    ReleaseSRWLockExclusive(&heap->pending_tex_lock);
    if (replaced) xs_desc_free_texture_pending(dev, replaced, true);
    return true;
}

static bool xs_desc_texture_pending_matches(struct xs_desc_heap *heap, UINT32 idx,
        UINT32 src_hid, UINT32 src_idx, UINT32 src_gen)
{
    const struct xs_desc_texture_pending *pending;
    bool match = false;

    if (!xs_desc_has_pending_texture(heap, idx)) return false;
    AcquireSRWLockShared(&heap->pending_tex_lock);
    for (pending = heap->pending_textures; pending; pending = pending->next)
        if (pending->index == idx && pending->src_heap == src_hid && pending->src_idx == src_idx
                && pending->src_gen == src_gen)
        {
            match = true;
            break;
        }
    ReleaseSRWLockShared(&heap->pending_tex_lock);
    return match;
}

/* Called only under xs_desc_lock_global(dev). */
static void xs_desc_publish_textures_locked(struct xs_device *dev, struct xs_desc_heap *heap)
{
    struct xs_desc_texture_pending **link, *ready = NULL, *dropped = NULL, *cur;
    UINT64 safe;

    if (!__atomic_load_n(&heap->pending_tex_count, __ATOMIC_RELAXED) || heap->publishing_textures) return;
    heap->publishing_textures = true;
    safe = xs_device_gpu_safe_epoch(dev);
    AcquireSRWLockExclusive(&heap->pending_tex_lock);
    link = &heap->pending_textures;
    while (*link)
    {
        struct xs_desc_texture_pending *pending = *link;
        const UINT32 *guest = (const UINT32 *)(heap->shadow_cpu + (SIZE_T)pending->index * heap->xbox_inc);

        if (guest[0] != XS_DESC_TOKEN_MAGIC || guest[1] != pending->src_heap || guest[2] != pending->src_idx
                || guest[3] != pending->src_gen)
        {
            xs_desc_unlink_texture_pending(dev, heap, link);
            pending->next = dropped;
            dropped = pending;
            continue;
        }
        {
            struct xs_desc_heap *source = (pending->src_heap == heap->heap_id) ? heap
                    : find_heap_by_id(dev, pending->src_heap);

            if (source && pending->src_idx < source->desc.NumDescriptors
                    && source->entries[pending->src_idx].gen == pending->src_gen
                    && source->entries[pending->src_idx].res == pending->new_res)
                pending->epoch = xs_desc_texture_epoch(pending->new_res);
            else
            {
                /* Source generation expired while guest bytes still hold that token:
                 * run sync so STALE_SRC_GEN clears the slot instead of stranding old_res. */
                xs_desc_unlink_texture_pending(dev, heap, link);
                pending->next = ready;
                ready = pending;
                continue;
            }
        }
        if (!pending->epoch || safe >= pending->epoch)
        {
            xs_desc_unlink_texture_pending(dev, heap, link);
            pending->next = ready;
            ready = pending;
            continue;
        }
        link = &pending->next;
    }
    ReleaseSRWLockExclusive(&heap->pending_tex_lock);

    while ((cur = ready))
    {
        const UINT32 *guest = (const UINT32 *)(heap->shadow_cpu + (SIZE_T)cur->index * heap->xbox_inc);
        ready = cur->next;
        xs_desc_sync_slot_at_locked(dev, heap, cur->index, guest, false, ~0u, NULL);
        InterlockedIncrement(&dev->pending_tex_pub_stat);
        xs_desc_free_texture_pending(dev, cur, false);
    }
    while ((cur = dropped))
    {
        const UINT32 *guest = (const UINT32 *)(heap->shadow_cpu + (SIZE_T)cur->index * heap->xbox_inc);
        dropped = cur->next;
        xs_desc_invalidate_table_slot(heap, cur->index);
        xs_desc_invalidate_watch_slot(heap, cur->index);
        if (guest[0] == XS_DESC_TOKEN_MAGIC || xs_is_cbv(guest) || xs_is_buffer_srv(guest)
                || xs_is_raw_inline_vbuf(guest)
                || !(guest[0] || guest[1] || guest[2] || guest[3] || guest[4] || guest[5] || guest[6] || guest[7]))
            xs_desc_sync_slot_at_locked(dev, heap, cur->index, guest, false, ~0u, NULL);
        xs_desc_free_texture_pending(dev, cur, true);
    }
    heap->publishing_textures = false;
}

void xs_desc_publish_pending_textures(struct xs_device *dev)
{
    struct xs_desc_heap *const *heaps;
    UINT32 i, count;
    bool locked;

    if (!dev || !__atomic_load_n(&dev->pending_tex_total, __ATOMIC_RELAXED)) return;
    xs_desc_lock_global(dev);
    heaps = desc_heap_list(dev, &count, &locked);
    for (i = 0; i < count; ++i) xs_desc_publish_textures_locked(dev, heaps[i]);
    if (locked) LeaveCriticalSection(&dev->lock);
    xs_desc_unlock_global(dev);
}

static inline void xs_desc_add_va(struct xs_va_range *range, struct xs_desc_va_regions *regions, UINT64 va);

/* Only inline buffer SRVs and CBVs depend on a VA lookup in the
 * watch history. Their first 48 bits hold the guest VA except for
 * the legacy CBV token, whose address starts in the second word. */
static inline UINT64 xs_desc_watch_record_va(const UINT32 *dw)
{
    if (dw[0] == XS_DESC_CBV_MAGIC && !xs_is_buffer_srv(dw))
        return xs_decode_cbv(dw).BufferLocation;
    return dw[0] | ((UINT64)(dw[1] & 0xffffu) << 32);
}

static inline void xs_desc_watch_map_slot(struct xs_desc_watch_page *page, UINT32 slot, UINT64 va)
{
    UINT32 word = slot / 64;
    UINT64 bit = 1ull << (slot % 64);

    /* Retain a VA dependency only when the captured record is sufficient
     * to revalidate it without walking the descriptor heap again. */
    if (xs_desc_watch_record_va(page->records[slot]) != va)
    {
        page->accepted[word] &= ~bit;
        page->mapped[word] &= ~bit;
        return;
    }
    page->mapped[word] |= bit;
    xs_desc_add_va(&page->va_range, &page->va_regions, va);
}

static inline bool xs_desc_watch_accept_created(void)
{
    static int enabled = -1;
    if (enabled < 0)
    {
        const char *e = XS_GETENV("XS_DESC_WATCH_ACCEPT_CREATED");
        enabled = (!e || strcmp(e, "0")) ? 1 : 0;
    }
    return enabled != 0;
}

static inline void xs_desc_note_synced_watch_slot_locked(struct xs_device *dev, struct xs_desc_heap *h,
        UINT32 idx, const UINT32 *dw, UINT32 host_idx, UINT32 pool_gen)
{
    struct xs_desc_watch_page *page;
    UINT32 block, slot, word;
    UINT64 bit;
    const struct xs_desc_entry *de;
    bool mapped = false;

    if (!h || !h->watch_pages || !dw || idx >= h->desc.NumDescriptors) return;
    if (xs_desc_current_scan && xs_desc_current_scan->heap == h && xs_desc_current_scan->idx == idx) return;
    block = idx / XS_DESC_WATCH_SLOTS;
    page = xs_desc_find_watch_page(h, block);
    if (!page || page->page_id != block + 1 || page->bypass) return;
    if (h->ring_pt && idx >= XS_DESC_RING_BASE)
    {
        UINT32 hp = host_idx >> XS_DESC_PAGE_SHIFT;
        if (!pool_gen) return;
        if (page->host_page != hp || page->pool_generation != pool_gen)
        {
            page->host_page = hp;
            page->pool_generation = pool_gen;
            memset(page->accepted, 0, sizeof(page->accepted));
            memset(page->mapped, 0, sizeof(page->mapped));
            page->va_range = (struct xs_va_range){0};
            page->va_regions.count = 0;
            page->va_generation = ReadAcquire64(&dev->va_index.change);
        }
    }
    de = &h->entries[idx];
    if (de->kind == XS_DESC_CBV && de->native_buffer_va_generation) mapped = true;
    else if (de->kind == XS_DESC_SRV && de->is_buf_srv && !de->mirrored_src_heap_id)
    {
        if (de->native_buffer_va_generation || (de->res && (de->persistent_raw_srv || de->res->sparse))
                || (de->staged_host_va && !xs_desc_uses_persistent_srv(h, idx, de->size_bytes)))
            mapped = true;
        else return;
    }
    else if (de->kind != XS_DESC_CBV && de->kind != XS_DESC_EMPTY && !de->mirrored_src_heap_id)
        return;

    slot = idx % XS_DESC_WATCH_SLOTS;
    word = slot / 64;
    bit = 1ull << (slot % 64);
    memcpy(page->records[slot], dw, sizeof(page->records[0]));
    page->accepted[word] |= bit;
    if (mapped) xs_desc_watch_map_slot(page, slot, de->gpu_va);
    else page->mapped[word] &= ~bit;
}

/* XS_STALE_LOG=<first>-<last> (debug): log every stale copy token of these frames. */
static bool xs_desc_stale_log_frame(UINT64 frame)
{
    static UINT64 first, last;
    static int parsed;

    if (!parsed)
    {
        const char *e = XS_GETENV("XS_STALE_LOG");
        unsigned int a = 0, b = 0;

        if (e && sscanf(e, "%u-%u", &a, &b) == 2 && b >= a)
        {
            first = a;
            last = b;
        }
        else first = ~0ull;
        parsed = 1;
    }
    return frame >= first && frame <= last;
}

static void xs_desc_sync_slot_at_locked(struct xs_device *dev, struct xs_desc_heap *dst_heap, UINT32 idx,
        const UINT32 *dw, bool restage_live, UINT32 host_idx, bool *immutable_texture)
{
    struct xs_desc_entry *entry = &dst_heap->entries[idx];
    UINT32 cur_pool_gen;
    bool folded;

    if (entry->needs_population)
    {
        entry->needs_population = false;
        entry->mirrored_src_heap_id = 0;
        entry->staged_pool_gen = 0;
        entry->native_buffer_va_generation = 0;
        restage_live = true;
    }
    if (host_idx == ~0u) host_idx = xs_desc_host_index(dst_heap, idx);
    cur_pool_gen = xs_desc_host_pool_gen(dst_heap, host_idx);
    /* Only non-paged modulo-folded heaps alias distinct Xbox slots onto the same host_idx;
     * paged heaps assign each active xpage a dedicated host page tracked by cur_pool_gen. */
    folded = !dst_heap->ring_pt && host_idx != idx;
    xs_dbg_alias_check(dev, dst_heap, idx, host_idx);
    if (dst_heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && xs_is_buffer_srv(dw))
    {
        struct xs_desc_entry *de = &dst_heap->entries[idx];
        UINT64 va = dw[0] | ((UINT64)(dw[1] & 0xffffu) << 32);
        UINT32 stride = dw[1] >> 16;
        UINT32 size = min((UINT64)dw[2] * (stride ? stride : 1u), UINT_MAX);
        DXGI_FORMAT fmt = stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
        UINT32 flags = stride ? 0u : D3D12_BUFFER_SRV_FLAG_RAW;
        bool same = de->kind == XS_DESC_SRV && de->is_buf_srv && !de->mirrored_src_heap_id
                && de->gpu_va == va && de->size_bytes == size && de->srv_stride == stride
                && de->buffer_records == dw[2] && de->format == fmt && de->srv_buf_flags == flags
                && de->srv_comp_map == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
                && de->staged_host_idx == host_idx && de->staged_pool_gen == cur_pool_gen && cur_pool_gen;
        UINT64 staged = 0;

        xs_desc_drop_texture_pending(dev, dst_heap, idx);
        struct xs_resource *stable = NULL, *native_res = NULL, *registered;
        UINT32 staged_size = 0, native_va_generation = 0, sub = 0, gen = de->gen;
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc};
        struct xs_typed_view typed_view = {0};
        UINT8 tclass = XS_TCLASS_RAW;
        bool unchanged = false;
        bool persistent;
        /* Bindless slots can remain in use without a table bind that refreshes their
         * descriptors. Give these views backing that survives transient ring reuse. */
        persistent = xs_desc_uses_persistent_srv(dst_heap, idx, size);
        if (same)
        {
            if (de->native_buffer_va_generation)
            {
                if (xs_desc_reuse_native_buffer(dev, de)) return;
            }
            else if (!restage_live && !persistent && xs_desc_staged_va_live(dev, de)) return;
            if (de->res && de->res->sparse) return;
        }
        registered = (dev->sparse || persistent) ? xs_va_lookup(dev, va, NULL) : NULL;
        if (xs_sparse_srv_crosses_buffer(registered, va, size))
            stable = xs_resource_get_or_create_sparse_srv(dev, va, size, false);
        if (!stable && persistent)
        {
            if (!registered || (size <= XS_BUFFER_SRV_STAGE_LIMIT && xs_placed_buffer_needs_mirror(registered, va, size)))
            {
                /* A cached copy named by a static slot survives the raw-view sweep. */
                if (same && de->res && de->persistent_raw_srv)
                    return;
                /* Static views covering the same guest tiles can share
                 * a sparse buffer and keep their individual offsets. */
                if (!registered && dev->sparse)
                    stable = xs_resource_get_or_create_sparse_srv(dev, va, size, true);
                if (!stable && !registered)
                    stable = xs_resource_get_or_create_static_upload_window(dev, va, size);
                if (!stable && size <= XS_BUFFER_SRV_STAGE_LIMIT)
                    stable = xs_persistent_buffer_view(dev, va, size);
            }
        }
        if (stable)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC view = {0};
            UINT64 offset = va - stable->xbox_va;
            xs_resource_track_static_upload(stable);
            view.Format = DXGI_FORMAT_R32_TYPELESS;
            view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            view.Buffer.NumElements = size / 4;
            if (stable->host_pool_idx == XS_MEM_POOL_RAW_SRV)
                offset += stable->host_pool_off;
            view.Buffer.FirstElement = offset / 4;
            /* With the same backing, there is no publication for another
             * table sharing this descriptor page to observe. */
            {
                int ssbo_res = 0;
                if (!same || de->res != stable)
                {
                    xs_desc_invalidate_table_slot(dst_heap, idx);
                    if (dev->create_ssbo_srv)
                        ssbo_res = dev->create_ssbo_srv(dev->host_dev0, stable->host_res,
                                offset & ~3ull, (UINT64)(((offset & 3ull) + size + 3ull) & ~3ull), dst);
                    if (!ssbo_res)
                        ID3D12Device2_CreateShaderResourceView(dev->host_dev, stable->host_res, &view, dst);
                }
                else
                {
                    if (de->native_buffer_va_generation)
                        xs_desc_invalidate_table_slot(dst_heap, idx);
                    if (de->slot_meta & XS_SLOT_META_SSBO_V4_SAFE)
                        ssbo_res = 2;
                }
                sub = dev->create_ssbo_srv
                        ? ((UINT32)(offset & 15ull) | (ssbo_res == 2 ? XS_SUB_OFF_V4_SAFE : 0u)) : (UINT32)(offset & 3ull);
            }
            staged = stable->host_va + (va - stable->xbox_va);
            staged_size = size;
            if (!stride && !stable->sparse)
                xs_desc_init_raw_window(dst_heap, stable->host_res, offset, size, flags,
                        D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, &typed_view, &tclass);
            if (tclass == XS_TCLASS_RAW)
                xs_desc_init_wide_buffer_srv(dev, stable->host_res, offset, size, stride,
                        D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, &typed_view, &tclass);
        }
        else if (!xs_create_staged_buf_srv(dst_heap, idx, va, size, fmt, stride, flags,
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, dst, &sub, &typed_view, &tclass,
                same ? de->staged_host_va : 0, de->staged_host_sz,
                &unchanged, &staged, &staged_size, &native_va_generation, &native_res))
        {
            if (same && !de->res && !de->staged_host_va && !de->native_buffer_va_generation)
                return;
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC null_view = {0};
                null_view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                null_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                null_view.Format = DXGI_FORMAT_R32_TYPELESS;
                null_view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                null_view.Buffer.NumElements = 1;
                xs_desc_invalidate_table_slot(dst_heap, idx);
                if (!dev->create_ssbo_srv || !dev->create_ssbo_srv(dev->host_dev0, NULL, 0, 0, dst))
                    ID3D12Device2_CreateShaderResourceView(dev->host_dev, NULL, &null_view, dst);
            }
        }
        if (unchanged)
        {
            struct xs_resource *owner = stable ? stable : native_res;
            if (owner && owner->is_raw_placed) owner = NULL;
            if (de->res != stable || de->explicit_owner != owner)
            {
                de->res = stable;
                de->explicit_owner = owner;
                xs_desc_track_sweep_slot(dst_heap, idx);
            }
            if (de->native_buffer_va_generation != native_va_generation)
            {
                xs_desc_invalidate_table_slot(dst_heap, idx);
                xs_desc_invalidate_watch_slot(dst_heap, idx);
            }
            de->native_buffer_va_generation = native_va_generation;
            return;
        }
        memset(de, 0, sizeof(*de));
        de->gen = gen;
        de->kind = XS_DESC_SRV;
        de->is_buf_srv = true;
        de->res = stable;
        de->persistent_raw_srv = stable && stable->is_raw_placed;
        de->raw_copy = de->persistent_raw_srv;
        de->explicit_owner = (stable && !stable->is_raw_placed) ? stable
                : ((native_res && !native_res->is_raw_placed) ? native_res : NULL);
        de->gpu_va = va;
        de->size_bytes = size;
        de->srv_stride = stride;
        de->srv_num_elems = stride ? dw[2] : dw[2] / 4u;
        de->buffer_records = dw[2];
        de->format = fmt;
        de->srv_buf_flags = flags;
        de->srv_comp_map = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        de->elem_stride = stride ? stride : 4;
        de->typed_view = typed_view;
        de->typed_tclass = tclass;
        de->slot_meta = xs_desc_install_twin_locked(dev, dst_heap, host_idx, de->elem_stride, sub, &typed_view, tclass);
        de->staged_host_va = staged;
        de->staged_host_sz = staged_size;
        de->staged_host_idx = host_idx;
        de->staged_pool_gen = cur_pool_gen;
        de->staged_q_gen = xs_desc_staged_q_gen(dev, staged);
        de->native_buffer_va_generation = native_va_generation;
        xs_desc_set_slot_meta(dst_heap, idx, host_idx, de->slot_meta, de->buffer_records);
        xs_desc_note_synced_watch_slot_locked(dev, dst_heap, idx, dw, host_idx, cur_pool_gen);
        if (stable) IUnknown_Release((IUnknown *)stable);
        return;
    }
    if (dst_heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && xs_is_cbv(dw))
    {
        D3D12_CONSTANT_BUFFER_VIEW_DESC view = xs_decode_cbv(dw);
        UINT64 cbv_va = view.BufferLocation;
        UINT32 cbv_sz = view.SizeInBytes;
        struct xs_desc_entry *de = &dst_heap->entries[idx];
        bool same = de->kind == XS_DESC_CBV && !de->mirrored_src_heap_id && de->gpu_va == cbv_va
                && de->size_bytes == cbv_sz && de->buffer_records == dw[2];
        bool same_cbv = !folded && same
                && (!dst_heap->ring_pt || idx < XS_DESC_RING_BASE
                    || (cur_pool_gen != 0 && de->staged_host_idx == host_idx && de->staged_pool_gen == cur_pool_gen));

        if (same && de->native_buffer_va_generation && de->staged_host_idx == host_idx
                && cur_pool_gen && de->staged_pool_gen == cur_pool_gen
                && xs_desc_reuse_native_buffer(dev, de)) return;
        if (same_cbv && !restage_live && !de->native_buffer_va_generation
                && cur_pool_gen && de->staged_host_idx == host_idx && de->staged_pool_gen == cur_pool_gen
                && xs_desc_staged_va_live(dev, de))
            return;
        if (cbv_va && cbv_sz)
        {
            UINT64 generation = ReadAcquire64(&dev->va_index.change);
            struct xs_resource *resource;
            UINT32 native_va_generation;
            D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
            D3D12_CPU_DESCRIPTOR_HANDLE hdst;
            bool same_host;

            cbv.SizeInBytes = xs_cbv_host_size(dev, cbv_va, cbv_sz);
            cbv.BufferLocation = xs_va_to_host_cbv_descriptor(dev, cbv_va, cbv.SizeInBytes,
                    &native_va_generation, &resource);
            if (native_va_generation != generation) native_va_generation = 0;
            if (de->native_buffer_va_generation != native_va_generation)
            {
                xs_desc_invalidate_table_slot(dst_heap, idx);
                xs_desc_invalidate_watch_slot(dst_heap, idx);
            }
            de->native_buffer_va_generation = native_va_generation;
            same_host = (cur_pool_gen != 0 && de->kind == XS_DESC_CBV
                    && de->staged_host_va == cbv.BufferLocation && de->staged_host_sz == cbv.SizeInBytes
                    && de->staged_host_idx == host_idx && de->staged_pool_gen == cur_pool_gen
                    && de->staged_q_gen == xs_desc_staged_q_gen(dev, cbv.BufferLocation));
            if (same_cbv && same_host)
                return;
            xs_desc_invalidate_table_slot(dst_heap, idx);
            if (!same_host)
            {
                hdst.ptr = dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc;
                ID3D12Device2_CreateConstantBufferView(dev->host_dev, &cbv, hdst);
            }
            /* Keep the same lookup for metadata unless an alias changed
             * while the descriptor was being published, while recording the
             * exact resource backing hdst for release revocation. */
            de->res = generation == ReadAcquire64(&dev->va_index.change)
                    ? resource : xs_va_lookup(dev, cbv_va, NULL);
            de->raw_copy = false;
            de->explicit_owner = (resource && !resource->is_raw_placed) ? resource : NULL;
            if (!same_cbv)
            {
                de->kind = XS_DESC_CBV;
                de->gpu_va = cbv_va;
                de->size_bytes = cbv_sz;
                de->elem_stride = 16u;
                de->typed_view = (struct xs_typed_view){0};
                de->typed_tclass = XS_TCLASS_RAW;
                de->slot_meta = XS_SLOT_META_RAW(16u, 0u, true);
                de->is_buf_srv = false;
                de->mirrored_src_heap_id = 0;
                de->mirrored_src_idx = 0;
                de->mirrored_src_gen = 0;
            }
            de->staged_host_va = cbv.BufferLocation;
            de->staged_host_sz = cbv.SizeInBytes;
            de->staged_host_idx = host_idx;
            de->staged_pool_gen = cur_pool_gen;
            de->staged_q_gen = xs_desc_staged_q_gen(dev, cbv.BufferLocation);
            de->buffer_records = dw[2];
            xs_desc_set_slot_meta(dst_heap, idx, host_idx,
                    de->slot_meta ? de->slot_meta : XS_SLOT_META_RAW(16u, 0u, true), de->buffer_records);
            xs_desc_note_synced_watch_slot_locked(dev, dst_heap, idx, dw, host_idx, cur_pool_gen);
        }
        else
        {
            D3D12_CPU_DESCRIPTOR_HANDLE dst = { dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc };
            UINT32 gen = de->gen;
            xs_desc_invalidate_table_slot(dst_heap, idx);
            ID3D12Device2_CreateConstantBufferView(dev->host_dev, NULL, dst);
            memset(de, 0, sizeof(*de));
            de->gen = gen;
            de->kind = XS_DESC_CBV;
            de->gpu_va = cbv_va;
            de->size_bytes = cbv_sz;
            de->elem_stride = 16;
            de->slot_meta = XS_SLOT_META_RAW(16u, 0u, true);
            de->staged_host_idx = host_idx;
            de->staged_pool_gen = cur_pool_gen;
            xs_desc_set_slot_meta(dst_heap, idx, host_idx, de->slot_meta, 0);
        }
        return;
    }
    else if (dw[0] == XS_DESC_TOKEN_MAGIC)
    {
        UINT32 src_hid = dw[1], src_idx = dw[2], src_gen = dw[3];
        struct xs_desc_entry *de = &dst_heap->entries[idx];
        bool paged = dst_heap->ring_pt && idx >= XS_DESC_RING_BASE;
        bool same_tok;

        if (xs_desc_texture_pending_matches(dst_heap, idx, src_hid, src_idx, src_gen)) return;
        same_tok = (!folded
                && (!paged || (cur_pool_gen != 0 && de->staged_host_idx == host_idx && de->staged_pool_gen == cur_pool_gen))
                && ((src_hid == dst_heap->heap_id && src_idx == idx && src_gen == de->gen && de->kind != XS_DESC_EMPTY)
                    || (de->mirrored_src_heap_id == src_hid && de->mirrored_src_idx == src_idx
                        && de->mirrored_src_gen == src_gen)));

        if (same_tok)
        {
            if (xs_desc_watch_accept_created() && cur_pool_gen
                    && (de->staged_host_idx != host_idx || de->staged_pool_gen != cur_pool_gen))
            {
                de->staged_host_idx = host_idx;
                de->staged_pool_gen = cur_pool_gen;
            }
            if ((!restage_live && (!de->staged_host_va || xs_desc_staged_va_live(dev, de)))
                    || (de->kind != XS_DESC_CBV && !de->is_buf_srv) || xs_desc_has_sparse_srv(de))
                return;
            {
                D3D12_CPU_DESCRIPTOR_HANDLE hdst;
                hdst.ptr = dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc;
                if (de->kind == XS_DESC_CBV && de->gpu_va && de->size_bytes)
                {
                    struct xs_resource *cbv_res = NULL;
                    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
                    cbv.SizeInBytes = xs_cbv_host_size(dev, de->gpu_va, de->size_bytes);
                    cbv.BufferLocation = xs_va_to_host_cbv_descriptor(dev, de->gpu_va, cbv.SizeInBytes, NULL, &cbv_res);
                    if (cur_pool_gen != 0 && de->staged_host_va == cbv.BufferLocation
                            && de->staged_host_sz == cbv.SizeInBytes
                            && de->staged_host_idx == host_idx && de->staged_pool_gen == cur_pool_gen
                            && de->staged_q_gen == xs_desc_staged_q_gen(dev, cbv.BufferLocation))
                        return;
                    xs_desc_invalidate_table_slot(dst_heap, idx);
                    ID3D12Device2_CreateConstantBufferView(dev->host_dev, &cbv, hdst);
                    de->explicit_owner = (cbv_res && !cbv_res->is_raw_placed) ? cbv_res : NULL;
                    de->staged_host_va = cbv.BufferLocation;
                    de->staged_host_sz = cbv.SizeInBytes;
                    de->staged_host_idx = host_idx;
                    de->staged_pool_gen = cur_pool_gen;
                    de->staged_q_gen = xs_desc_staged_q_gen(dev, cbv.BufferLocation);
                    xs_desc_track_sweep_slot(dst_heap, idx);
                }
                else if (de->kind == XS_DESC_SRV && de->is_buf_srv && de->gpu_va && de->size_bytes)
                {
                    struct xs_resource *native_res = NULL;
                    UINT32 sub_off = 0, new_sz = 0;
                    struct xs_typed_view view;
                    UINT64 new_va = 0;
                    UINT64 prev_va = (cur_pool_gen != 0 && de->staged_host_idx == host_idx
                            && de->staged_pool_gen == cur_pool_gen && xs_desc_staged_va_live(dev, de))
                            ? de->staged_host_va : 0;
                    UINT8 tclass = XS_TCLASS_RAW;
                    bool unchanged = false;
                    if (xs_create_staged_buf_srv(dst_heap, idx, de->gpu_va, de->size_bytes, de->format,
                            de->srv_stride, de->srv_buf_flags, de->srv_comp_map, hdst, &sub_off,
                            &view, &tclass, prev_va, de->staged_host_sz,
                            &unchanged, &new_va, &new_sz, NULL, &native_res))
                    {
                        if (unchanged)
                            return;
                        de->explicit_owner = (native_res && !native_res->is_raw_placed) ? native_res : NULL;
                        de->staged_host_va = new_va;
                        de->staged_host_sz = new_sz;
                        de->staged_host_idx = host_idx;
                        de->staged_pool_gen = cur_pool_gen;
                        de->staged_q_gen = xs_desc_staged_q_gen(dev, new_va);
                        de->typed_view = view;
                        de->typed_tclass = tclass;
                        de->slot_meta = xs_desc_install_twin_locked(dev, dst_heap, host_idx,
                                de->elem_stride, sub_off, &de->typed_view, tclass);
                        xs_desc_set_slot_meta(dst_heap, idx, host_idx, de->slot_meta, de->buffer_records);
                    }
                }
            }
            return;
        }
        if (!src_gen)
        {
            /* On Scarlett/RDNA2, clearing dw[2..3] zeroes the descriptor TYPE/NUM_RECORDS words in place,
             * turning the slot into a hardware NULL descriptor while leaving dw[0..1] intact. Never bind
             * slot 0 of the source/detached heap for a cleared token. */
            D3D12_CPU_DESCRIPTOR_HANDLE hdst;
            UINT32 gen = de->gen;

            if (!folded && (!paged || (cur_pool_gen != 0 && de->staged_host_idx == host_idx
                    && de->staged_pool_gen == cur_pool_gen))
                    && de->kind == XS_DESC_EMPTY && de->mirrored_src_heap_id == src_hid
                    && de->mirrored_src_idx == src_idx && de->mirrored_src_gen == 0)
                return;
            xs_desc_drop_texture_pending(dev, dst_heap, idx);
            xs_desc_invalidate_table_slot(dst_heap, idx);
            hdst.ptr = dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc;
            if (dst_heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                ID3D12Device2_CreateConstantBufferView(dev->host_dev, NULL, hdst);
            memset(de, 0, sizeof(*de));
            de->gen = gen;
            de->mirrored_src_heap_id = src_hid;
            de->mirrored_src_idx = src_idx;
            de->mirrored_src_gen = 0;
            de->staged_host_idx = host_idx;
            de->staged_pool_gen = cur_pool_gen;
            xs_desc_set_slot_meta(dst_heap, idx, host_idx, 0, 0);
            xs_desc_note_synced_watch_slot_locked(dev, dst_heap, idx, dw, host_idx, cur_pool_gen);
            return;
        }
        {
            struct xs_desc_heap *sh = (src_hid == dst_heap->heap_id) ? dst_heap : find_heap_by_id(dev, src_hid);
            if (sh && sh->host_heap && src_idx < sh->desc.NumDescriptors
                    && sh->desc.Type == dst_heap->desc.Type)
            {
                const struct xs_desc_entry *se;
                struct xs_resource *copied_owner;
                bool copied_owner_override = false;
                D3D12_CPU_DESCRIPTOR_HANDLE hdst, hsrc;
                UINT32 restaged_sub_off = 0, new_staged_sz = 0;
                struct xs_typed_view restaged_view;
                UINT64 new_staged_va = 0;
                UINT8 restaged_tclass = XS_TCLASS_RAW;
                bool did_restage = false, unchanged = false;
                bool slot_host_valid = (cur_pool_gen != 0 && de->staged_host_idx == host_idx
                        && de->staged_pool_gen == cur_pool_gen);
                UINT32 se_gen;
                bool sparse_srv;

                if (sh->is_detached && sh->detached_ring)
                    xs_detached_touch_or_remat_locked(dev, sh, src_idx, src_gen);
                se = &sh->entries[src_idx];
                copied_owner = se->explicit_owner;
                se_gen = __atomic_load_n(&se->gen, __ATOMIC_ACQUIRE);

                if (src_gen && se_gen == src_gen && se->kind == XS_DESC_SRV && !se->is_buf_srv
                        && (se->raw_copy || xs_texture_hold_enabled()))
                {
                    UINT64 epoch = xs_desc_texture_hold_epoch(dev, dst_heap, idx, de, se->res,
                            se->format, se->typed_tclass, se->slot_meta);

                    if (epoch && xs_desc_hold_texture_locked(dev, dst_heap, idx, de, se, src_hid, src_idx, src_gen, epoch))
                        return;
                }
                xs_desc_drop_texture_pending(dev, dst_heap, idx);
                xs_desc_invalidate_table_slot(dst_heap, idx);
                if (se_gen != src_gen || (!src_gen && sh->immutable_views))
                {
                    static LONG s_stale_gen = 0, s_stale_3d = 0;
                    UINT32 gen = de->gen;
                    InterlockedIncrement(&dev->stale_gen_stat);
                    if (sh->immutable_views)
                    {
                        if (xs_desc_stale_log_frame(dev->dbg_present_count))
                            WARN("STALE_VIEW f=%I64u dst=%u[%u] src=%u[%u] tok_gen=%u cur_gen=%u had=%u/%u[%u]g%u\n",
                                    dev->dbg_present_count, dst_heap->heap_id, idx, src_hid, src_idx, src_gen, se_gen,
                                    (UINT)de->kind, de->mirrored_src_heap_id, de->mirrored_src_idx, de->mirrored_src_gen);
                    }
                    else if (InterlockedIncrement(&s_stale_gen) <= 10 || xs_desc_stale_log_frame(dev->dbg_present_count)
                            || (dev->dbg_present_count >= 700 && InterlockedIncrement(&s_stale_3d) <= 25))
                    {
                        WARN("STALE_SRC_GEN f=%I64u dst=%u[%u] src=%u[%u](det=%u) tok_gen=%u cur_gen=%u kind=%u res=%p(%I64ux%u)\n",
                                dev->dbg_present_count, dst_heap->heap_id, idx, src_hid, src_idx,
                                sh->is_detached ? 1u : 0u, src_gen, se_gen, (UINT)se->kind,
                                se->res, se->res ? se->res->desc.Width : 0ull, se->res ? se->res->desc.Height : 0u);
                    }
                    hdst.ptr = dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc;
                    if (dst_heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                        ID3D12Device2_CreateConstantBufferView(dev->host_dev, NULL, hdst);
                    memset(de, 0, sizeof(*de));
                    de->gen = gen;
                    de->mirrored_src_heap_id = src_hid;
                    de->mirrored_src_idx = src_idx;
                    de->mirrored_src_gen = src_gen;
                    de->staged_host_idx = host_idx;
                    de->staged_pool_gen = cur_pool_gen;
                    xs_desc_set_slot_meta(dst_heap, idx, host_idx, 0, 0);
                    return;
                }
                sparse_srv = xs_desc_has_sparse_srv(se);
                hdst.ptr = dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc;
                if (se->kind == XS_DESC_CBV && se->gpu_va && se->size_bytes)
                {
                    /* Live CPU CBV bytes: the mirror slot of the range (see "Mirror slots" in resource.c) */
                    struct xs_resource *cbv_res = NULL;
                    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
                    cbv.SizeInBytes = xs_cbv_host_size(dev, se->gpu_va, se->size_bytes);
                    cbv.BufferLocation = xs_va_to_host_cbv_descriptor(dev, se->gpu_va, cbv.SizeInBytes, NULL, &cbv_res);
                    if (!(slot_host_valid && de->kind == XS_DESC_CBV
                            && de->staged_host_va == cbv.BufferLocation && de->staged_host_sz == cbv.SizeInBytes
                            && de->staged_q_gen == xs_desc_staged_q_gen(dev, cbv.BufferLocation)))
                        ID3D12Device2_CreateConstantBufferView(dev->host_dev, &cbv, hdst);
                    copied_owner = (cbv_res && !cbv_res->is_raw_placed) ? cbv_res : NULL;
                    copied_owner_override = true;
                    new_staged_va = cbv.BufferLocation;
                    new_staged_sz = cbv.SizeInBytes;
                }
                else if (se->kind == XS_DESC_SRV && se->is_buf_srv && se->gpu_va && se->size_bytes && !sparse_srv)
                {
                    struct xs_resource *restaged_res = NULL;
                    bool can_reuse_srv = (slot_host_valid && de->kind == XS_DESC_SRV && de->is_buf_srv
                            && de->format == se->format && de->srv_stride == se->srv_stride
                            && de->srv_buf_flags == se->srv_buf_flags && de->srv_comp_map == se->srv_comp_map
                            && xs_desc_staged_va_live(dev, de));
                    if (xs_create_staged_buf_srv(dst_heap, idx, se->gpu_va, se->size_bytes, se->format,
                            se->srv_stride, se->srv_buf_flags, se->srv_comp_map, hdst, &restaged_sub_off,
                            &restaged_view, &restaged_tclass,
                            can_reuse_srv ? de->staged_host_va : 0, de->staged_host_sz,
                            &unchanged, &new_staged_va, &new_staged_sz, NULL, &restaged_res))
                    {
                        /* Live CPU bytes of placed buffer SRV freshly staged (or unchanged in-place) */
                        did_restage = !unchanged;
                        copied_owner = (restaged_res && !restaged_res->is_raw_placed) ? restaged_res : NULL;
                        copied_owner_override = true;
                    }
                    else
                    {
                        UINT32 src_host_idx = xs_desc_host_index(sh, src_idx);
                        hsrc.ptr = sh->host_cpu_start.ptr + (SIZE_T)src_host_idx * sh->host_inc;
                        ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, 1, hdst, hsrc, dst_heap->desc.Type);
                    }
                }
                else
                {
                    UINT32 src_host_idx = xs_desc_host_index(sh, src_idx);
                    hsrc.ptr = sh->host_cpu_start.ptr + (SIZE_T)src_host_idx * sh->host_inc;
                    ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, 1, hdst, hsrc, dst_heap->desc.Type);
                    if (sparse_srv)
                    {
                        new_staged_va = se->staged_host_va;
                        new_staged_sz = se->staged_host_sz;
                    }
                }
                if (unchanged)
                {
                    xs_desc_invalidate_watch_slot(dst_heap, idx);
                    de->mirrored_src_heap_id = src_hid;
                    de->mirrored_src_idx = src_idx;
                    de->mirrored_src_gen = src_gen;
                    return;
                }
                de->kind = se->kind;
                de->persistent_raw_srv = sparse_srv && se->persistent_raw_srv;
                de->raw_copy = se->raw_copy;
                de->explicit_owner = copied_owner_override ? copied_owner : se->explicit_owner;
                de->native_buffer_va_generation = 0;
                de->res = se->res;
                de->gpu_va = se->gpu_va;
                de->size_bytes = se->size_bytes;
                de->format = se->format;
                de->is_buf_srv = se->is_buf_srv;
                de->srv_first_elem = se->srv_first_elem;
                de->srv_num_elems = se->srv_num_elems;
                de->buffer_records = se->buffer_records;
                de->srv_stride = se->srv_stride;
                de->elem_stride = se->elem_stride;
                de->uav_twin_kind = se->kind == XS_DESC_UAV ? se->uav_twin_kind : 0;
                de->typed_view = did_restage ? restaged_view : se->typed_view;
                de->typed_tclass   = did_restage ? restaged_tclass : se->typed_tclass;
                if (se->kind == XS_DESC_CBV)
                {
                    UINT32 st = de->elem_stride ? de->elem_stride : 16u;
                    de->typed_view = (struct xs_typed_view){0};
                    de->typed_tclass = XS_TCLASS_RAW;
                    de->slot_meta = XS_SLOT_META_RAW(st, 0u, true);
                }
                else
                {
                    UINT32 sub_off = did_restage ? restaged_sub_off : xs_desc_extract_sub16(se->slot_meta);
                    de->slot_meta = xs_desc_install_twin_locked(dev, dst_heap, host_idx,
                            de->elem_stride, sub_off, &de->typed_view, de->typed_tclass);
                }
                de->srv_buf_flags = se->srv_buf_flags;
                de->srv_comp_map = se->srv_comp_map;
                de->mirrored_src_heap_id = src_hid;
                de->mirrored_src_idx = src_idx;
                de->mirrored_src_gen = src_gen;
                de->staged_host_va = new_staged_va;
                de->staged_host_sz = new_staged_sz;
                de->staged_host_idx = host_idx;
                de->staged_pool_gen = cur_pool_gen;
                de->staged_q_gen = xs_desc_staged_q_gen(dev, new_staged_va);
                xs_desc_set_slot_meta(dst_heap, idx, host_idx, de->slot_meta, de->buffer_records);
                xs_desc_note_synced_watch_slot_locked(dev, dst_heap, idx, dw, host_idx, cur_pool_gen);
                if (immutable_texture && paged && cur_pool_gen && sh->immutable_views && se->gen == src_gen
                        && !se->raw_copy && de->kind == XS_DESC_SRV && !de->is_buf_srv)
                    *immutable_texture = true;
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
        if (raw_va >= 0x10000ull && raw_va < 0x0000800000000000ull && (raw_va & 3ull) == 0
                && byte_sz > 0 && byte_sz <= 65536u
                && dw[3] != 0 && (dw[3] & 0xfffu) != 0
                && (dw[4] == 0 && dw[5] == 0 && dw[6] == 0 && dw[7] == 0))
        {
            UINT32 aligned_sz = (byte_sz + 255u) & ~255u;
            struct xs_desc_entry *de = &dst_heap->entries[idx];
            bool same = de->kind == XS_DESC_CBV && !de->mirrored_src_heap_id && de->gpu_va == raw_va
                    && de->size_bytes == aligned_sz && de->buffer_records == num_rec
                    && de->elem_stride == (stride ? stride : 16u);
            if (!restage_live && !folded && same
                    && cur_pool_gen && de->staged_host_idx == host_idx && de->staged_pool_gen == cur_pool_gen
                    && xs_desc_staged_va_live(dev, de))
                return;
            {
                struct xs_resource *cbv_res = NULL;
                D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
                D3D12_CPU_DESCRIPTOR_HANDLE hdst;
                cbv.BufferLocation = xs_va_to_host_cbv_descriptor(dev, raw_va, aligned_sz, NULL, &cbv_res);
                cbv.SizeInBytes = aligned_sz;
                if (cur_pool_gen != 0 && same
                        && de->staged_host_va == cbv.BufferLocation && de->staged_host_sz == aligned_sz
                        && de->staged_host_idx == host_idx && de->staged_pool_gen == cur_pool_gen
                        && de->staged_q_gen == xs_desc_staged_q_gen(dev, cbv.BufferLocation))
                    return;
                hdst.ptr = dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc;
                xs_desc_drop_texture_pending(dev, dst_heap, idx);
                xs_desc_invalidate_table_slot(dst_heap, idx);
                ID3D12Device2_CreateConstantBufferView(dev->host_dev, &cbv, hdst);
                /* The inline view replaces the entire descriptor. Keeping a previous
                 * token's identity here would suppress its restoration on a later bind. */
                *de = (struct xs_desc_entry){.kind = XS_DESC_CBV, .gen = de->gen,
                        .explicit_owner = (cbv_res && !cbv_res->is_raw_placed) ? cbv_res : NULL};
                de->gpu_va = raw_va;
                de->size_bytes = aligned_sz;
                de->elem_stride = stride ? stride : 16u;
                de->slot_meta = XS_SLOT_META_RAW(de->elem_stride, 0u, true);
                de->staged_host_va = cbv.BufferLocation;
                de->staged_host_sz = aligned_sz;
                de->staged_host_idx = host_idx;
                de->staged_pool_gen = cur_pool_gen;
                de->staged_q_gen = xs_desc_staged_q_gen(dev, cbv.BufferLocation);
                de->buffer_records = num_rec;
                xs_desc_set_slot_meta(dst_heap, idx, host_idx, de->slot_meta, de->buffer_records);
            }
        }
    }
    else if (dst_heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && !(dw[4] || dw[5] || dw[6] || dw[7]) && dst_heap->entries[idx].kind != XS_DESC_EMPTY)
    {
        struct xs_desc_entry *de = &dst_heap->entries[idx];
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {dst_heap->host_cpu_start.ptr + (SIZE_T)host_idx * dst_heap->host_inc};
        UINT32 gen = de->gen;

        xs_desc_drop_texture_pending(dev, dst_heap, idx);
        xs_desc_invalidate_table_slot(dst_heap, idx);
        ID3D12Device2_CreateConstantBufferView(dev->host_dev, NULL, dst);
        memset(de, 0, sizeof(*de));
        de->gen = gen;
        xs_desc_set_slot_meta(dst_heap, idx, host_idx, 0, 0);
    }
}

static void xs_desc_sync_slot_data_locked(struct xs_device *dev, struct xs_desc_heap *h, UINT32 idx,
        const UINT32 *dw, bool restage_live)
{
    xs_desc_sync_slot_at_locked(dev, h, idx, dw, restage_live, ~0u, NULL);
}

static void xs_desc_sync_slot_locked(struct xs_device *dev, struct xs_desc_heap *h, UINT32 idx, bool restage_live)
{
    xs_desc_sync_slot_data_locked(dev, h, idx, (const UINT32 *)(h->shadow_cpu + (SIZE_T)idx * h->xbox_inc),
            restage_live);
}

enum xs_desc_table_result
{
    XS_DESC_TABLE_MISS,
    XS_DESC_TABLE_REUSE,
    XS_DESC_TABLE_REFRESH,
    XS_DESC_TABLE_LIVE,
};

static bool xs_desc_table_records_equal(const BYTE *shadow, const BYTE *records, SIZE_T size)
{
    volatile bool equal = false;

    __TRY
    {
        equal = !memcmp(shadow, records, size);
    }
    __EXCEPT_PAGE_FAULT
    {
        equal = false;
    }
    __ENDTRY
    return equal;
}

static bool xs_desc_table_records_equal_mask(const BYTE *shadow, const BYTE *records,
        const UINT64 *mask, UINT32 limit, UINT32 xbox_inc)
{
    volatile bool equal = true;

    __TRY
    {
        UINT32 w;
        for (w = 0; w < XS_PSO_SLOT_WORDS && w * 64u < limit; ++w)
        {
            UINT64 bits = mask[w];
            UINT32 rem = limit - w * 64u;
            if (rem < 64u) bits &= (1ull << rem) - 1ull;
            while (bits)
            {
                UINT32 k = w * 64u + (UINT32)__builtin_ctzll(bits);
                SIZE_T off = (SIZE_T)k * xbox_inc;
                bits &= bits - 1ull;
                if (memcmp(shadow + off, records + off, xbox_inc))
                {
                    equal = false;
                    break;
                }
            }
            if (!equal) break;
        }
    }
    __EXCEPT_PAGE_FAULT
    {
        equal = false;
    }
    __ENDTRY
    return equal;
}

static bool xs_desc_read_records_mask(UINT32 (*records)[XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)],
        const BYTE *shadow, const UINT64 *mask, UINT32 limit, UINT32 xbox_inc)
{
    volatile bool ok = true;
    bool whole = xs_desc_memory_readable(shadow, (SIZE_T)limit * xbox_inc);

    __TRY
    {
        UINT32 w;
        for (w = 0; w < XS_PSO_SLOT_WORDS && w * 64u < limit; ++w)
        {
            UINT64 bits = mask[w];
            UINT32 rem = limit - w * 64u;
            if (rem < 64u) bits &= (1ull << rem) - 1ull;
            while (bits)
            {
                UINT32 k = w * 64u + (UINT32)__builtin_ctzll(bits);
                const BYTE *src = shadow + (SIZE_T)k * xbox_inc;
                bits &= bits - 1ull;
                if (!whole && !xs_desc_memory_readable(src, xbox_inc))
                {
                    ok = false;
                    break;
                }
                memcpy(records[k], src, xbox_inc);
            }
        }
    }
    __EXCEPT_PAGE_FAULT
    {
        ok = false;
    }
    __ENDTRY
    return ok;
}

static bool xs_desc_table_pages_match(struct xs_desc_heap *h, const struct xs_desc_table_page *pages,
        UINT32 first_page, UINT32 last_page)
{
    UINT32 page;

    if (!h->ring_pt) return true;
    for (page = max(first_page, XS_DESC_RING_PAGE0); page <= last_page; ++page)
    {
        const struct xs_desc_table_page *sample = &pages[page - first_page];
        UINT32 host_index = xs_desc_host_index(h, page << XS_DESC_PAGE_SHIFT);

        if (host_index != sample->host_index || xs_desc_host_pool_gen(h, host_index) != sample->pool_generation)
            return false;
    }
    return true;
}

/* A certified inline view fits in the buffer returned by the lookup at
 * its start address. A new range that starts inside the view cannot change
 * that lookup or change the backing of an already registered buffer. */
static inline void xs_desc_add_va(struct xs_va_range *range, struct xs_desc_va_regions *regions, UINT64 va)
{
    UINT32 slot = (va >> XS_VA_REGION_SHIFT) % XS_VA_REGION_COUNT;
    UINT32 i;

    range->first = range->first ? min(range->first, va) : va;
    range->last = max(range->last, va);
    if (regions->count > ARRAY_SIZE(regions->slots)) return;
    for (i = 0; i < regions->count; ++i)
        if (regions->slots[i] == slot) return;
    if (i < ARRAY_SIZE(regions->slots)) regions->slots[i] = slot;
    ++regions->count;
}

/* A VA span can contain gaps. The stamps can prove that a mutation inside
 * the span was outside every region that the cached descriptors use. */
static FORCEINLINE bool xs_desc_va_unchanged(const struct xs_device *dev, const struct xs_va_range *range,
        const struct xs_desc_va_regions *regions, UINT64 previous, UINT64 current)
{
    const struct xs_va_history *history = &dev->va_history;
    UINT32 i;

    if (xs_va_range_unchanged(dev, range, previous, current)) return true;
    if (regions->count < 2 || regions->count > ARRAY_SIZE(regions->slots)
            || !previous || ((previous | current) & 1) || previous > current
            || __atomic_load_n(&history->wide_change, __ATOMIC_RELAXED) > previous) return false;
    for (i = 0; i < regions->count; ++i)
        if (__atomic_load_n(&history->regions[regions->slots[i]], __ATOMIC_RELAXED) > previous) return false;
    /* A stable even sequence certifies that the stamps came from one registry state. */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return current == ReadAcquire64(&dev->va_index.change);
}

/* Each recording must pin the published mirrors. Check SRV readability
 * again even when this list already owns all the pins. */
static bool xs_desc_table_reuse_mirrors(const struct xs_desc_table_binding *binding)
{
    const struct xs_desc_table_mirror *mirrors = binding->mirror_count > ARRAY_SIZE(binding->mirrors)
            ? binding->large_mirrors : binding->mirrors;
    struct xs_cmd_list *cl = xs_stage_context.list;
    UINT64 certificate = binding->mirror_certificate;
    UINT64 *noted;
    UINT32 i;

    if (!cl || !binding->mirror_count) return false;
    noted = &cl->noted_mirror_tables[certificate & (ARRAY_SIZE(cl->noted_mirror_tables) - 1)];
    if (certificate && *noted == certificate)
    {
        if (binding->mirror_epoch_count <= ARRAY_SIZE(binding->mirror_epochs))
        {
            for (i = 0; i < binding->mirror_epoch_count; ++i)
                if (!xs_read_epoch_current(&binding->mirror_epochs[i])) return false;
        }
        else
        {
            for (i = 0; i < binding->mirror_count; ++i)
                if (mirrors[i].epoch.sequence && !xs_read_epoch_current(&mirrors[i].epoch)) return false;
        }
        cl->sref_hits += binding->mirror_count;
        return true;
    }
    for (i = 0; i < binding->mirror_count; ++i)
    {
        const struct xs_desc_table_mirror *mirror = &mirrors[i];

        if ((mirror->epoch.sequence && !xs_read_epoch_current(&mirror->epoch))
                || !xs_stage_reuse_view(cl, &mirror->ref)) return false;
    }
    if (certificate) *noted = certificate;
    return true;
}

static bool xs_desc_table_matches(struct xs_desc_heap *h, struct xs_desc_table_binding *binding,
        UINT32 first_page, UINT32 last_page, bool reuse_mirrors)
{
    UINT64 previous = ReadAcquire64(&binding->va_generation), generation, current;
    UINT32 page;

    if (binding->has_texture_epoch && binding->texture_epoch != ReadAcquire64(&h->dev->texture_view_epoch))
        return false;
    for (page = first_page; page <= last_page; ++page)
        if (binding->pages[page - first_page].epoch != ReadAcquire64(&h->table_cache->epochs[page])) return false;
    generation = previous ? ReadAcquire64(&h->dev->va_index.change) : 0;
    if (!xs_desc_va_unchanged(h->dev, &binding->va.range, &binding->va.regions, previous, generation)) return false;
    if (!xs_desc_table_records_equal(h->shadow_cpu + (SIZE_T)binding->first * h->xbox_inc, binding->records,
            binding->count * h->xbox_inc)) return false;
    if (!xs_desc_table_pages_match(h, binding->pages, first_page, last_page)) return false;
    if (reuse_mirrors && !xs_desc_table_reuse_mirrors(binding)) return false;
    /* A publisher that ran during the comparison ends its old page epoch
     * before changing the host view. Validate after reading the guest data. */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    for (page = first_page; page <= last_page; ++page)
        if (binding->pages[page - first_page].epoch != ReadAcquire64(&h->table_cache->epochs[page])) return false;
    if (binding->has_texture_epoch && binding->texture_epoch != ReadAcquire64(&h->dev->texture_view_epoch))
        return false;
    if (!previous) return true;
    current = ReadAcquire64(&h->dev->va_index.change);
    if (!xs_desc_va_unchanged(h->dev, &binding->va.range, &binding->va.regions, generation, current)) return false;
    if (previous != current) InterlockedCompareExchange64(&binding->va_generation, current, previous);
    return true;
}

static bool xs_desc_table_matches_mask(struct xs_desc_heap *h, struct xs_desc_table_binding *binding,
        UINT32 first_page, UINT32 last_page, const UINT64 *mask, UINT32 limit, bool reuse_mirrors)
{
    UINT64 previous = ReadAcquire64(&binding->va_generation), generation, current;
    UINT32 page;

    if (binding->has_texture_epoch && binding->texture_epoch != ReadAcquire64(&h->dev->texture_view_epoch))
        return false;
    for (page = first_page; page <= last_page; ++page)
        if (binding->pages[page - first_page].epoch != ReadAcquire64(&h->table_cache->epochs[page])) return false;
    generation = previous ? ReadAcquire64(&h->dev->va_index.change) : 0;
    if (!xs_desc_va_unchanged(h->dev, &binding->va.range, &binding->va.regions, previous, generation)) return false;
    if (!xs_desc_table_records_equal_mask(h->shadow_cpu + (SIZE_T)binding->first * h->xbox_inc,
            binding->records, mask, limit, h->xbox_inc)) return false;
    if (!xs_desc_table_pages_match(h, binding->pages, first_page, last_page)) return false;
    if (reuse_mirrors && !xs_desc_table_reuse_mirrors(binding)) return false;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    for (page = first_page; page <= last_page; ++page)
        if (binding->pages[page - first_page].epoch != ReadAcquire64(&h->table_cache->epochs[page])) return false;
    if (binding->has_texture_epoch && binding->texture_epoch != ReadAcquire64(&h->dev->texture_view_epoch))
        return false;
    if (!previous) return true;
    current = ReadAcquire64(&h->dev->va_index.change);
    if (!xs_desc_va_unchanged(h->dev, &binding->va.range, &binding->va.regions, generation, current)) return false;
    if (previous != current) InterlockedCompareExchange64(&binding->va_generation, current, previous);
    return true;
}

static enum xs_desc_table_result xs_desc_table_reuse(struct xs_desc_heap *h, struct xs_desc_table_binding *binding,
        UINT32 first, UINT32 count)
{
    enum xs_desc_table_result result = XS_DESC_TABLE_MISS;

    if (!TryAcquireSRWLockShared(&binding->lock)) return result;
    if (binding->first == first && binding->count == count && binding->full_range)
    {
        if (!binding->certified)
        {
            if (binding->stage_epoch == ReadAcquire(&h->dev->stage_epoch)) result = XS_DESC_TABLE_LIVE;
        }
        else if (binding->live_count)
        {
            result = XS_DESC_TABLE_REFRESH;
            if (binding->mirror_count && xs_stage_context.list && xs_desc_table_matches(h, binding,
                    first >> XS_DESC_PAGE_SHIFT, (first + count - 1) >> XS_DESC_PAGE_SHIFT, true))
                result = XS_DESC_TABLE_REUSE;
        }
        else if (xs_desc_table_matches(h, binding, first >> XS_DESC_PAGE_SHIFT,
                (first + count - 1) >> XS_DESC_PAGE_SHIFT, false))
            result = XS_DESC_TABLE_REUSE;
    }
    ReleaseSRWLockShared(&binding->lock);
    return result;
}

static enum xs_desc_table_result xs_desc_table_reuse_mask(struct xs_desc_heap *h,
        struct xs_desc_table_binding *binding, UINT32 first, const UINT64 *mask, UINT32 limit)
{
    enum xs_desc_table_result result = XS_DESC_TABLE_MISS;

    if (!TryAcquireSRWLockShared(&binding->lock)) return result;
    if (binding->first == first && binding->count >= limit)
    {
        UINT32 w;
        bool subset = true;
        for (w = 0; w < XS_PSO_SLOT_WORDS && w * 64u < limit; ++w)
        {
            UINT64 bits = mask[w];
            UINT32 rem = limit - w * 64u;
            if (rem < 64u) bits &= (1ull << rem) - 1ull;
            if (bits & ~binding->synced_mask[w]) { subset = false; break; }
        }
        if (subset)
        {
            if (!binding->certified)
            {
                if (binding->stage_epoch == ReadAcquire(&h->dev->stage_epoch)) result = XS_DESC_TABLE_LIVE;
            }
            else if (binding->live_count)
            {
                bool touches_live = false;
                for (w = 0; w < XS_PSO_SLOT_WORDS && w * 64u < limit; ++w)
                {
                    UINT64 bits = mask[w];
                    UINT32 rem = limit - w * 64u;
                    if (rem < 64u) bits &= (1ull << rem) - 1ull;
                    if (bits & binding->live_slots[w]) { touches_live = true; break; }
                }
                if (!touches_live)
                {
                    if (xs_desc_table_matches_mask(h, binding, first >> XS_DESC_PAGE_SHIFT,
                            (first + binding->count - 1) >> XS_DESC_PAGE_SHIFT, mask, limit, false))
                        result = XS_DESC_TABLE_REUSE;
                }
                else
                {
                    result = XS_DESC_TABLE_REFRESH;
                    if (binding->mirror_count && xs_stage_context.list && xs_desc_table_matches_mask(h, binding,
                            first >> XS_DESC_PAGE_SHIFT, (first + binding->count - 1) >> XS_DESC_PAGE_SHIFT,
                            mask, limit, true))
                        result = XS_DESC_TABLE_REUSE;
                }
            }
            else if (xs_desc_table_matches_mask(h, binding, first >> XS_DESC_PAGE_SHIFT,
                    (first + binding->count - 1) >> XS_DESC_PAGE_SHIFT, mask, limit, false))
                result = XS_DESC_TABLE_REUSE;
        }
    }
    ReleaseSRWLockShared(&binding->lock);
    return result;
}

static bool xs_desc_table_slot_reusable(const struct xs_desc_entry *entry, const UINT32 *dw,
        UINT32 idx, UINT32 host_index, UINT32 pool_generation, UINT64 generation, struct xs_desc_va_dependency *va)
{
    if (!(dw[0] || dw[1] || dw[2] || dw[3] || dw[4] || dw[5] || dw[6] || dw[7]))
        return entry->kind == XS_DESC_EMPTY;
    /* A matching inline view only skips the slow path if it already names
     * the full live host buffer. Transient and mirror-ring views are live. */
    if (entry->native_buffer_va_generation && entry->native_buffer_va_generation == generation
            && entry->staged_host_idx == host_index && entry->staged_pool_gen == pool_generation
            && ((xs_is_cbv(dw) && xs_desc_matches_inline_cbv(entry, dw))
                || (xs_is_buffer_srv(dw) && xs_desc_matches_inline_srv(entry, dw))))
    {
        xs_desc_add_va(&va->range, &va->regions, entry->gpu_va);
        return true;
    }
    /* A sparse or persistent raw inline SRV keeps its host view across binds. */
    if (pool_generation && entry->staged_host_idx == host_index && entry->staged_pool_gen == pool_generation
            && xs_is_buffer_srv(dw) && xs_desc_matches_inline_srv(entry, dw))
    {
        if (xs_desc_has_sparse_srv(entry))
            return true;
        if (entry->res && entry->persistent_raw_srv)
        {
            xs_desc_add_va(&va->range, &va->regions, entry->gpu_va);
            return true;
        }
    }

    if (dw[0] == XS_DESC_TOKEN_MAGIC && entry->kind != XS_DESC_CBV && !entry->is_buf_srv
            && entry->mirrored_src_heap_id == dw[1] && entry->mirrored_src_idx == dw[2]
            && entry->mirrored_src_gen == dw[3])
    {
        if (host_index == idx || (pool_generation && entry->staged_host_idx == host_index
                && entry->staged_pool_gen == pool_generation))
            return true;
    }

    /* Non-inline, non-token slots (directly created texture SRVs, UAVs, samplers) are
     * untouched by xs_desc_sync_slot_at_locked as long as shadow bytes and page mapping match. */
    if (dw[0] != XS_DESC_TOKEN_MAGIC && !xs_is_cbv(dw) && !xs_is_buffer_srv(dw) && !xs_is_raw_inline_vbuf(dw))
        return true;

    return false;
}

/* desc_lock held. Only inline views with exact backing notes can skip a
 * refresh. An SRV spanning a placed buffer may switch to clamped native
 * backing if part of the range becomes unreadable. */
static UINT32 xs_desc_table_capture_mirrors(struct xs_desc_heap *h, UINT32 first, UINT32 count,
        const BYTE *records, const UINT64 *live_slots, struct xs_desc_table_mirror *mirrors, struct xs_desc_va_dependency *va)
{
    struct xs_desc_va_dependency dependency = *va;
    struct xs_cmd_list *cl = xs_stage_context.list;
    UINT8 index[2 * XS_DESC_TABLE_MIRRORS] = {0};
    UINT32 word, mirror_count = 0;

    if (!cl) return 0;
    for (word = 0; word <= (count - 1) / 64; ++word)
    {
        UINT64 mask = live_slots[word];

        while (mask)
        {
            UINT32 k = word * 64 + __builtin_ctzll(mask), slot;
            const struct xs_desc_entry *entry = &h->entries[first + k];
            const UINT32 *dw = (const UINT32 *)(records + (SIZE_T)k * h->xbox_inc);
            bool tok = (dw[0] == XS_DESC_TOKEN_MAGIC && (!h->ring_pt || first + k < XS_DESC_RING_BASE)
                    && entry->mirrored_src_heap_id == dw[1] && entry->mirrored_src_idx == dw[2]
                    && entry->mirrored_src_gen == dw[3]);
            bool srv = tok ? (entry->kind == XS_DESC_SRV && entry->is_buf_srv) : xs_is_buffer_srv(dw);

            if (!entry->staged_host_va || !entry->staged_host_sz || entry->persistent_raw_srv
                    || (!tok && entry->mirrored_src_heap_id)
                    || !(srv ? entry->kind == XS_DESC_SRV && entry->is_buf_srv
                             : (tok ? entry->kind == XS_DESC_CBV : xs_is_cbv(dw) && entry->kind == XS_DESC_CBV)))
                return 0;
            /* A temporary fallback to ring backing still needs to retry
             * allocating the persistent or sparse view on the next bind. */
            if (srv && (xs_desc_uses_persistent_srv(h, first + k, entry->size_bytes)
                    || (h->dev->sparse && xs_sparse_srv_crosses_buffer(xs_va_lookup(h->dev, entry->gpu_va, NULL),
                            entry->gpu_va, entry->size_bytes)))) return 0;
            slot = ((UINT32)(entry->staged_host_va >> 8) * 0x9e3779b9u >> 24) & (ARRAY_SIZE(index) - 1);
            while (index[slot])
            {
                const struct xs_desc_table_mirror *mirror = &mirrors[index[slot] - 1];

                if (mirror->ref.key_va == entry->gpu_va && mirror->ref.size == entry->staged_host_sz
                        && h->dev->transient_gpu_va + mirror->ref.ring_off == entry->staged_host_va
                        && (!srv || mirror->epoch.sequence)) break;
                slot = (slot + 1) & (ARRAY_SIZE(index) - 1);
            }
            if (!index[slot])
            {
                if (mirror_count == XS_DESC_TABLE_MIRRORS) return 0;
                mirrors[mirror_count].epoch = (struct gameos_read_epoch){0};
                if (!xs_stage_capture_view(cl, entry->gpu_va, entry->staged_host_sz, entry->staged_host_va,
                        &mirrors[mirror_count].ref, srv ? &mirrors[mirror_count].epoch : NULL)) return 0;
                xs_desc_add_va(&dependency.range, &dependency.regions, entry->gpu_va);
                index[slot] = ++mirror_count;
            }
            mask &= mask - 1;
        }
    }
    *va = dependency;
    return mirror_count;
}

/* Most tables need only the inline records. Retain the larger allocation
 * once a cache entry encounters a table with many distinct live views. */
static void xs_desc_table_store_mirrors(struct xs_desc_table_binding *binding,
        const struct xs_desc_table_mirror *mirrors, UINT32 count)
{
    static LONG64 next_certificate;
    struct xs_desc_table_mirror *dst = binding->mirrors;
    UINT32 i, epoch_count = 0;

    if (count > ARRAY_SIZE(binding->mirrors))
    {
        if (!binding->large_mirrors)
            binding->large_mirrors = HeapAlloc(GetProcessHeap(), 0, XS_DESC_TABLE_MIRRORS * sizeof(*dst));
        if (!(dst = binding->large_mirrors)) count = 0;
    }
    binding->mirror_count = count;
    if (count) memcpy(dst, mirrors, count * sizeof(*dst));

    binding->mirror_certificate = 0;
    if (count <= ARRAY_SIZE(binding->mirrors)) return;

    for (i = 0; i < count; ++i)
    {
        const struct xs_desc_table_mirror *mirror = &mirrors[i];
        UINT32 j;

        if (!mirror->epoch.sequence || epoch_count > ARRAY_SIZE(binding->mirror_epochs)) continue;
        for (j = 0; j < epoch_count; ++j)
        {
            const struct gameos_read_epoch *epoch = &binding->mirror_epochs[j];

            if (epoch->sequence == mirror->epoch.sequence && epoch->region_address == mirror->epoch.region_address
                    && epoch->global_address == mirror->epoch.global_address) break;
        }
        if (j == epoch_count)
        {
            if (j < ARRAY_SIZE(binding->mirror_epochs)) binding->mirror_epochs[j] = mirror->epoch;
            ++epoch_count;
        }
    }
    binding->mirror_epoch_count = epoch_count;
    binding->mirror_certificate = InterlockedIncrement64(&next_certificate);
}

/* desc_lock held. Writers invalidate the old epochs even if they only
 * refresh a live slot next to a reusable one. */
static void xs_desc_table_capture_epochs(struct xs_desc_heap *h, struct xs_desc_table_page *pages,
        UINT32 first_page, UINT32 last_page)
{
    UINT32 page;

    for (page = first_page; page <= last_page; ++page)
    {
        LONG64 *epoch = &h->table_cache->epochs[page], current = ReadAcquire64(epoch);

        pages[page - first_page].epoch = (current & 1) ? current : InterlockedIncrement64(epoch);
    }
}

/* desc_lock held. The snapshot still matches the guest table. Revisit only
 * the live views so their list-specific staging notes are recorded again. */
static bool xs_desc_refresh_table_locked(struct xs_desc_heap *h, struct xs_desc_table_binding *binding,
        UINT32 first, UINT32 count, bool restage)
{
    struct xs_desc_table_mirror mirrors[XS_DESC_TABLE_MIRRORS];
    UINT32 first_page = first >> XS_DESC_PAGE_SHIFT, last_page = (first + count - 1) >> XS_DESC_PAGE_SHIFT, word;
    struct xs_desc_va_dependency va;
    UINT32 mirror_count;
    UINT64 generation;
    bool refreshed = false;

    if (!TryAcquireSRWLockExclusive(&binding->lock)) return false;
    generation = ReadAcquire64(&h->dev->va_index.change);
    if (!binding->certified || binding->first != first || binding->count != count
            || !xs_desc_table_matches(h, binding, first_page, last_page, false)) goto done;

    va = binding->va;
    for (word = 0; word <= (count - 1) / 64 && binding->live_count; ++word)
    {
        UINT64 mask = binding->live_slots[word];

        while (mask)
        {
            UINT32 bit = __builtin_ctzll(mask), k = word * 64 + bit, idx = first + k;
            const struct xs_desc_table_page *sample = &binding->pages[(idx >> XS_DESC_PAGE_SHIFT) - first_page];
            const UINT32 *dw = (const UINT32 *)(binding->records + (SIZE_T)k * h->xbox_inc);
            bool immutable_texture = false;

            xs_desc_sync_slot_at_locked(h->dev, h, idx, dw, restage, ~0u, &immutable_texture);
            if (immutable_texture && !binding->has_texture_epoch)
            {
                binding->has_texture_epoch = true;
                binding->texture_epoch = ReadAcquire64(&h->dev->texture_view_epoch);
            }
            if (immutable_texture || xs_desc_table_slot_reusable(&h->entries[idx], dw, idx,
                    sample->host_index + (idx & ((1u << XS_DESC_PAGE_SHIFT) - 1)), sample->pool_generation,
                    generation, &va))
            {
                binding->live_slots[word] &= ~(1ull << bit);
                --binding->live_count;
            }
            mask &= mask - 1;
        }
    }
    mirror_count = binding->live_count && restage ? xs_desc_table_capture_mirrors(h, first, count,
            binding->records, binding->live_slots, mirrors, &va) : 0;
    if (!xs_desc_va_unchanged(h->dev, &va.range, &va.regions, generation, ReadAcquire64(&h->dev->va_index.change))
            || !xs_desc_table_pages_match(h, binding->pages, first_page, last_page))
    {
        binding->count = 0;
        goto done;
    }
    binding->va = va;
    binding->va_generation = va.range.first ? generation : 0;
    xs_desc_table_store_mirrors(binding, mirrors, mirror_count);
    xs_desc_table_capture_epochs(h, binding->pages, first_page, last_page);
    refreshed = true;

done:
    ReleaseSRWLockExclusive(&binding->lock);
    return refreshed;
}

/* desc_lock held. Use the same records for publication and for the table
 * certificate, even if a guest write races this snapshot. */
static bool xs_desc_sync_table_locked(struct xs_desc_heap *h, struct xs_desc_table_binding *binding,
        UINT32 first, UINT32 count, bool restage)
{
    UINT32 records[XS_DESC_MAX_SYNC_SLOTS][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)];
    struct xs_desc_table_page pages[ARRAY_SIZE(binding->pages)];
    struct xs_desc_table_mirror mirrors[XS_DESC_TABLE_MIRRORS];
    UINT64 live_slots[ARRAY_SIZE(binding->live_slots)] = {0};
    UINT32 first_page = first >> XS_DESC_PAGE_SHIFT, last_page = (first + count - 1) >> XS_DESC_PAGE_SHIFT, page, k;
    UINT64 generation = ReadAcquire64(&h->dev->va_index.change);
    struct xs_desc_va_dependency va = {0};
    UINT32 live_count = 0, mirror_count = 0;
    bool has_immutable_texture = false;
    SIZE_T size = count * h->xbox_inc;

    if (!xs_desc_read_records(records, h->shadow_cpu + (SIZE_T)first * h->xbox_inc, size)) return false;
    for (page = first_page; page <= last_page; ++page)
    {
        struct xs_desc_table_page *sample = &pages[page - first_page];

        sample->host_index = xs_desc_host_index(h, page << XS_DESC_PAGE_SHIFT);
        sample->pool_generation = xs_desc_host_pool_gen(h, sample->host_index);
    }
    for (k = 0; k < count; ++k)
    {
        UINT32 idx = first + k;
        const struct xs_desc_table_page *sample = &pages[(idx >> XS_DESC_PAGE_SHIFT) - first_page];
        bool immutable_texture = false;

        xs_desc_sync_slot_at_locked(h->dev, h, idx, records[k], restage, ~0u, &immutable_texture);
        has_immutable_texture |= immutable_texture;
        if (!immutable_texture && !xs_desc_table_slot_reusable(&h->entries[idx], records[k], idx,
                    sample->host_index + (idx & ((1u << XS_DESC_PAGE_SHIFT) - 1)), sample->pool_generation,
                    generation, &va))
        {
            live_slots[k / 64] |= 1ull << (k % 64);
            ++live_count;
        }
    }
    if (live_count && restage)
        mirror_count = xs_desc_table_capture_mirrors(h, first, count, (const BYTE *)records, live_slots, mirrors, &va);
    if (live_count && !mirror_count && (live_count > count / 2 || count - live_count < 8))
    {
        /* Repeated live tables should only pay for their normal staging.
         * Reconsider them after the next submission. */
        if (TryAcquireSRWLockExclusive(&binding->lock))
        {
            binding->first = first;
            binding->count = count;
            binding->full_range = true;
            memset(binding->synced_mask, 0, sizeof(binding->synced_mask));
            for (k = 0; k < count; ++k) binding->synced_mask[k / 64] |= 1ull << (k % 64);
            binding->certified = false;
            binding->stage_epoch = ReadAcquire(&h->dev->stage_epoch);
            ReleaseSRWLockExclusive(&binding->lock);
        }
        return true;
    }
    if (!xs_desc_va_unchanged(h->dev, &va.range, &va.regions, generation, ReadAcquire64(&h->dev->va_index.change))) return true;
    if (!xs_desc_table_pages_match(h, pages, first_page, last_page)) return true;
    if (TryAcquireSRWLockExclusive(&binding->lock))
    {
        xs_desc_table_capture_epochs(h, pages, first_page, last_page);
        memcpy(binding->records, records, size);
        memcpy(binding->pages, pages, (last_page - first_page + 1) * sizeof(*pages));
        memset(binding->synced_mask, 0, sizeof(binding->synced_mask));
        for (k = 0; k < count; ++k) binding->synced_mask[k / 64] |= 1ull << (k % 64);
        memcpy(binding->live_slots, live_slots, sizeof(live_slots));
        binding->first = first;
        binding->count = count;
        binding->full_range = true;
        binding->live_count = live_count;
        xs_desc_table_store_mirrors(binding, mirrors, mirror_count);
        binding->certified = true;
        binding->va = va;
        binding->va_generation = va.range.first ? generation : 0;
        binding->has_texture_epoch = has_immutable_texture;
        if (has_immutable_texture) binding->texture_epoch = ReadAcquire64(&h->dev->texture_view_epoch);
        ReleaseSRWLockExclusive(&binding->lock);
    }
    return true;
}

/* desc_lock held. Sparse-mask counterpart of xs_desc_sync_table_locked: unions
 * previously certified bits at the same start_idx so all PSOs sharing a global
 * table (e.g. t0) converge to a single lock-free certified entry. */
static bool xs_desc_sync_table_mask_locked(struct xs_desc_heap *h, struct xs_desc_table_binding *binding,
        UINT32 first, const UINT64 *req_mask, UINT32 req_limit, UINT32 locked_last_page, bool restage)
{
    UINT32 records[XS_DESC_MAX_SYNC_SLOTS][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)];
    struct xs_desc_table_page pages[ARRAY_SIZE(binding->pages)];
    struct xs_desc_table_mirror mirrors[XS_DESC_TABLE_MIRRORS];
    UINT64 union_mask[XS_PSO_SLOT_WORDS] = {0};
    UINT64 live_slots[ARRAY_SIZE(binding->live_slots)] = {0};
    UINT32 union_limit = req_limit, first_page, last_page, page, w, total_bits = 0;
    UINT64 generation = ReadAcquire64(&h->dev->va_index.change);
    struct xs_desc_va_dependency va = {0};
    UINT32 live_count = 0, mirror_count = 0;
    UINT32 table_limit = h->ring_pt ? (XS_DESC_MAX_XBOX_PAGES << XS_DESC_PAGE_SHIFT)
            : h->stride_buf ? XS_DESC_STRIDE_SLOT : h->host_num_descs;
    bool has_immutable_texture = false;

    if (table_limit > h->desc.NumDescriptors) table_limit = h->desc.NumDescriptors;
    if (first >= table_limit) return false;

    for (w = 0; w < XS_PSO_SLOT_WORDS && w * 64u < req_limit; ++w)
    {
        UINT64 bits = req_mask[w];
        UINT32 rem = req_limit - w * 64u;
        if (rem < 64u) bits &= (1ull << rem) - 1ull;
        union_mask[w] = bits;
    }
    if (TryAcquireSRWLockShared(&binding->lock))
    {
        if (binding->first == first && binding->certified && binding->count <= XS_DESC_MAX_SYNC_SLOTS)
        {
            if (binding->count > union_limit) union_limit = binding->count;
            for (w = 0; w < XS_PSO_SLOT_WORDS; ++w)
                union_mask[w] |= binding->synced_mask[w];
        }
        ReleaseSRWLockShared(&binding->lock);
    }
    if (union_limit > table_limit - first) union_limit = table_limit - first;
    if (union_limit > XS_DESC_MAX_SYNC_SLOTS) union_limit = XS_DESC_MAX_SYNC_SLOTS;
    if (locked_last_page != ~0u)
    {
        UINT64 locked_end = ((UINT64)locked_last_page + 1ull) << XS_DESC_PAGE_SHIFT;
        if (locked_end <= first) return false;
        if ((UINT64)first + union_limit > locked_end)
            union_limit = (UINT32)(locked_end - first);
    }
    for (w = 0; w < XS_PSO_SLOT_WORDS; ++w)
    {
        if (w * 64u >= union_limit) { union_mask[w] = 0; continue; }
        if (union_limit - w * 64u < 64u)
            union_mask[w] &= (1ull << (union_limit - w * 64u)) - 1ull;
        total_bits += (UINT32)__builtin_popcountll(union_mask[w]);
    }
    if (!total_bits) return false;

    if (!xs_desc_read_records_mask(records, h->shadow_cpu + (SIZE_T)first * h->xbox_inc,
            union_mask, union_limit, h->xbox_inc))
        return false;

    first_page = first >> XS_DESC_PAGE_SHIFT;
    last_page = (first + union_limit - 1) >> XS_DESC_PAGE_SHIFT;
    for (page = first_page; page <= last_page; ++page)
    {
        struct xs_desc_table_page *sample = &pages[page - first_page];
        sample->host_index = xs_desc_host_index(h, page << XS_DESC_PAGE_SHIFT);
        sample->pool_generation = xs_desc_host_pool_gen(h, sample->host_index);
    }

    for (w = 0; w < XS_PSO_SLOT_WORDS && w * 64u < union_limit; ++w)
    {
        UINT64 bits = union_mask[w];
        while (bits)
        {
            UINT32 bit = (UINT32)__builtin_ctzll(bits);
            UINT32 k = w * 64u + bit, idx = first + k;
            const struct xs_desc_table_page *sample = &pages[(idx >> XS_DESC_PAGE_SHIFT) - first_page];
            bool immutable_texture = false;

            bits &= bits - 1ull;
            xs_desc_sync_slot_at_locked(h->dev, h, idx, records[k], restage, ~0u, &immutable_texture);
            has_immutable_texture |= immutable_texture;
            if (!immutable_texture && !xs_desc_table_slot_reusable(&h->entries[idx], records[k], idx,
                        sample->host_index + (idx & ((1u << XS_DESC_PAGE_SHIFT) - 1)), sample->pool_generation,
                        generation, &va))
            {
                live_slots[w] |= 1ull << bit;
                ++live_count;
            }
        }
    }

    if (live_count && restage)
        mirror_count = xs_desc_table_capture_mirrors(h, first, union_limit, (const BYTE *)records,
                live_slots, mirrors, &va);
    if (live_count && !mirror_count && (live_count > total_bits / 2 || total_bits - live_count < 4))
    {
        if (TryAcquireSRWLockExclusive(&binding->lock))
        {
            binding->first = first;
            binding->count = union_limit;
            binding->full_range = false;
            memcpy(binding->synced_mask, union_mask, sizeof(union_mask));
            binding->certified = false;
            binding->stage_epoch = ReadAcquire(&h->dev->stage_epoch);
            ReleaseSRWLockExclusive(&binding->lock);
        }
        return true;
    }
    if (!xs_desc_va_unchanged(h->dev, &va.range, &va.regions, generation, ReadAcquire64(&h->dev->va_index.change)))
        return true;
    if (!xs_desc_table_pages_match(h, pages, first_page, last_page)) return true;
    if (TryAcquireSRWLockExclusive(&binding->lock))
    {
        xs_desc_table_capture_epochs(h, pages, first_page, last_page);
        for (w = 0; w < XS_PSO_SLOT_WORDS && w * 64u < union_limit; ++w)
        {
            UINT64 bits = union_mask[w];
            while (bits)
            {
                UINT32 k = w * 64u + (UINT32)__builtin_ctzll(bits);
                bits &= bits - 1ull;
                memcpy(binding->records + (SIZE_T)k * h->xbox_inc, records[k], h->xbox_inc);
            }
        }
        memcpy(binding->pages, pages, (last_page - first_page + 1) * sizeof(*pages));
        memcpy(binding->synced_mask, union_mask, sizeof(union_mask));
        memcpy(binding->live_slots, live_slots, sizeof(live_slots));
        binding->first = first;
        binding->count = union_limit;
        binding->full_range = false;
        binding->live_count = live_count;
        xs_desc_table_store_mirrors(binding, mirrors, mirror_count);
        binding->certified = true;
        binding->va = va;
        binding->va_generation = va.range.first ? generation : 0;
        binding->has_texture_epoch = has_immutable_texture;
        if (has_immutable_texture) binding->texture_epoch = ReadAcquire64(&h->dev->texture_view_epoch);
        ReleaseSRWLockExclusive(&binding->lock);
    }
    return true;
}

static bool xs_desc_refresh_table_mask_locked(struct xs_desc_heap *h, struct xs_desc_table_binding *binding,
        UINT32 first, const UINT64 *mask, UINT32 limit, UINT32 locked_last_page, bool restage)
{
    struct xs_desc_table_mirror mirrors[XS_DESC_TABLE_MIRRORS];
    UINT32 first_page, last_page, word;
    struct xs_desc_va_dependency va;
    UINT32 mirror_count;
    UINT64 generation;
    bool refreshed = false;

    if (!TryAcquireSRWLockExclusive(&binding->lock)) return false;
    if (!binding->certified || binding->first != first || binding->count < limit) goto done;
    for (word = 0; word < XS_PSO_SLOT_WORDS && word * 64u < limit; ++word)
    {
        UINT64 bits = mask[word];
        UINT32 rem = limit - word * 64u;
        if (rem < 64u) bits &= (1ull << rem) - 1ull;
        if (bits & ~binding->synced_mask[word]) goto done;
    }
    first_page = first >> XS_DESC_PAGE_SHIFT;
    last_page = (first + binding->count - 1) >> XS_DESC_PAGE_SHIFT;
    if (last_page > locked_last_page) goto done;
    generation = ReadAcquire64(&h->dev->va_index.change);
    if (!xs_desc_table_matches_mask(h, binding, first_page, last_page, mask, limit, false)) goto done;

    va = binding->va;
    for (word = 0; word <= (binding->count - 1) / 64 && binding->live_count; ++word)
    {
        UINT64 lmask = binding->live_slots[word];
        while (lmask)
        {
            UINT32 bit = (UINT32)__builtin_ctzll(lmask), k = word * 64 + bit, idx = first + k;
            const struct xs_desc_table_page *sample = &binding->pages[(idx >> XS_DESC_PAGE_SHIFT) - first_page];
            const UINT32 *dw = (const UINT32 *)(binding->records + (SIZE_T)k * h->xbox_inc);
            bool immutable_texture = false;

            xs_desc_sync_slot_at_locked(h->dev, h, idx, dw, restage, ~0u, &immutable_texture);
            if (immutable_texture && !binding->has_texture_epoch)
            {
                binding->has_texture_epoch = true;
                binding->texture_epoch = ReadAcquire64(&h->dev->texture_view_epoch);
            }
            if (immutable_texture || xs_desc_table_slot_reusable(&h->entries[idx], dw, idx,
                    sample->host_index + (idx & ((1u << XS_DESC_PAGE_SHIFT) - 1)), sample->pool_generation,
                    generation, &va))
            {
                binding->live_slots[word] &= ~(1ull << bit);
                --binding->live_count;
            }
            lmask &= lmask - 1;
        }
    }
    mirror_count = binding->live_count && restage ? xs_desc_table_capture_mirrors(h, first, binding->count,
            binding->records, binding->live_slots, mirrors, &va) : 0;
    if (!xs_desc_va_unchanged(h->dev, &va.range, &va.regions, generation, ReadAcquire64(&h->dev->va_index.change))
            || !xs_desc_table_pages_match(h, binding->pages, first_page, last_page))
    {
        binding->count = 0;
        goto done;
    }
    binding->va = va;
    binding->va_generation = va.range.first ? generation : 0;
    xs_desc_table_store_mirrors(binding, mirrors, mirror_count);
    xs_desc_table_capture_epochs(h, binding->pages, first_page, last_page);
    refreshed = true;

done:
    ReleaseSRWLockExclusive(&binding->lock);
    return refreshed;
}

/* Mirror any CPU-memcpy'd Scarlett descriptors (or raw AMD V# buffer descriptors)
 * from shadow_cpu into the host Vulkan descriptor heap before GPU draw/dispatch! */
/* Returns false when the range was found unchanged since its last sync (or there is nothing to sync). */
/* Lock-free fast check: true iff slot idx is already materialized at its current host slot
 * and needs no restaging or command-list staging reference tracking. */
static inline bool xs_desc_slot_synced_lockless(struct xs_device *dev, struct xs_desc_heap *h,
        UINT32 idx, bool restage_live)
{
    const UINT32 *dw = (const UINT32 *)(h->shadow_cpu + (SIZE_T)idx * h->xbox_inc);
    const struct xs_desc_entry *de = &h->entries[idx];
    bool paged = h->ring_pt && idx >= XS_DESC_RING_BASE;
    UINT32 host_idx = idx, cur_pool_gen = 0;

    if (paged)
    {
        UINT32 xpage = idx >> XS_DESC_PAGE_SHIFT, pp;
        if (xpage >= XS_DESC_MAX_XBOX_PAGES) return false;
        pp = __atomic_load_n(&h->ring_pt[xpage], __ATOMIC_ACQUIRE);
        if (!pp) return false;
        host_idx = (pp << XS_DESC_PAGE_SHIFT) | (idx & 255u);
        cur_pool_gen = __atomic_load_n(&h->pool_gen[pp - XS_DESC_RING_PAGE0], __ATOMIC_ACQUIRE);
        if (!cur_pool_gen || de->staged_host_idx != host_idx || de->staged_pool_gen != cur_pool_gen)
            return false;
    }
    if (de->needs_population) return false;
    if (dw[0] == XS_DESC_TOKEN_MAGIC)
    {
        UINT32 src_hid = dw[1], src_idx = dw[2], src_gen = dw[3];
        bool match = (src_hid == h->heap_id && src_idx == idx && src_gen == de->gen)
                || (de->mirrored_src_heap_id == src_hid && de->mirrored_src_idx == src_idx
                    && de->mirrored_src_gen == src_gen);
        if (!match) return false;
        if (de->kind == XS_DESC_SRV && !de->is_buf_srv) return true;
        if (de->kind == XS_DESC_UAV && !de->is_buf_srv) return true;
        if (xs_desc_has_sparse_srv(de)) return true;
        if (!restage_live && (!de->staged_host_va || xs_desc_staged_va_live(dev, de))) return true;
        return false;
    }
    if ((xs_is_cbv(dw) && xs_desc_matches_inline_cbv(de, dw))
            || (xs_is_buffer_srv(dw) && xs_desc_matches_inline_srv(de, dw)))
        return de->staged_host_va && !de->staged_q_gen && de->native_buffer_va_generation
                && de->native_buffer_va_generation == ReadAcquire64(&dev->va_index.change);
    if (!(dw[0] | dw[1] | dw[2] | dw[3]) && de->kind == XS_DESC_EMPTY)
        return true;
    return false;
}

bool xs_desc_sync_range(struct xs_device *dev, struct xs_desc_heap *dst_heap, UINT32 start_idx, UINT32 count)
{
    static int restage = -1, s_lockless = -1;
    static void (CDECL *begin_descriptor_batch)(ID3D12Device *, struct vkd3d_descriptor_write_batch *);
    static void (CDECL *end_descriptor_batch)(struct vkd3d_descriptor_write_batch *);
    static void (CDECL *set_group_batch)(ID3D12DescriptorHeap *);
    static INIT_ONCE desc_batch_init = INIT_ONCE_STATIC_INIT;
    struct vkd3d_descriptor_write_batch desc_batch;
    bool desc_batch_active = false;
    BOOL pending;
    struct xs_desc_table_binding *binding = NULL;
    enum xs_desc_table_result result = XS_DESC_TABLE_MISS;
    UINT32 k;
    if (!dev || !dst_heap || !dst_heap->shadow_cpu || !dst_heap->host_heap) return false;
    if (start_idx >= dst_heap->desc.NumDescriptors) return false;
    count = min(count, dst_heap->desc.NumDescriptors - start_idx);
    if (restage < 0)
        restage = XS_GETENV("XS_NO_RESTAGE") ? 0 : 1;
    if (s_lockless < 0)
    {
        const char *e = XS_GETENV("XS_DESC_LOCKLESS_SYNC");
        s_lockless = !(e && e[0] == '0' && !e[1]);
    }
    if (dst_heap->table_cache && count && count <= XS_DESC_MAX_SYNC_SLOTS
            && !(dst_heap->ring_pt && start_idx >= XS_DESC_RING_BASE && count <= 16u)
            && start_idx + count <= (dst_heap->ring_pt ? XS_DESC_MAX_XBOX_PAGES << XS_DESC_PAGE_SHIFT
                : dst_heap->stride_buf ? XS_DESC_STRIDE_SLOT : dst_heap->host_num_descs))
    {
        UINT32 hash = start_idx * 0x9e3779b9u;
        binding = &dst_heap->table_cache->entries[hash >> (32 - XS_DESC_TABLE_CACHE_BITS)];
        result = xs_desc_table_reuse(dst_heap, binding, start_idx, count);
        if (result == XS_DESC_TABLE_REUSE)
        {
            if (xs_draw_prof_enabled()) __atomic_fetch_add(&xs_dp_calls[6], 1, __ATOMIC_RELAXED);
            xs_desc_flush_pending_pages_try(dev, dst_heap);
            return false;
        }
        if (result == XS_DESC_TABLE_LIVE) binding = NULL;
    }
    if (s_lockless && count && count <= 64u)
    {
        for (k = 0; k < count; ++k)
            if (!xs_desc_slot_synced_lockless(dev, dst_heap, start_idx + k, restage != 0))
                break;
        if (k == count)
        {
            if (xs_draw_prof_enabled()) __atomic_fetch_add(&xs_dp_calls[6], 1, __ATOMIC_RELAXED);
            return false;
        }
    }
    if (xs_draw_prof_enabled()) __atomic_fetch_add(&xs_dp_calls[9], 1, __ATOMIC_RELAXED);
    if (InitOnceBeginInitialize(&desc_batch_init, 0, &pending, NULL) && pending)
    {
        HMODULE module = GetModuleHandleW(L"wined3d.dll");
        if (module)
        {
            begin_descriptor_batch = (void *)GetProcAddress(module, "vkd3d_begin_descriptor_write_batch");
            end_descriptor_batch = (void *)GetProcAddress(module, "vkd3d_end_descriptor_write_batch");
            set_group_batch = (void *)GetProcAddress(module, "vkd3d_set_descriptor_group_batch");
        }
        InitOnceComplete(&desc_batch_init, 0, NULL);
    }
    if (begin_descriptor_batch && end_descriptor_batch)
    {
        begin_descriptor_batch((ID3D12Device *)dev->host_dev, &desc_batch);
        desc_batch_active = true;
    }
    {
        bool dp = xs_draw_prof_enabled();
        LONG64 t_lw0 = dp ? xs_ft_now() : 0, t_lh0;
        struct xs_desc_lock_guard guard;
        UINT32 first_page = start_idx >> XS_DESC_PAGE_SHIFT;
        UINT32 last_page = (count ? start_idx + count - 1u : start_idx) >> XS_DESC_PAGE_SHIFT;
        xs_desc_lock_pages(dev, dst_heap->heap_id, first_page, last_page, &guard);
        t_lh0 = dp ? xs_ft_now() : 0;
        if (dp)
        {
            LONG64 wt = t_lh0 - t_lw0;
            __atomic_fetch_add(&xs_dp_ticks[1], wt, __ATOMIC_RELAXED);
            __atomic_fetch_add(&xs_dp_calls[1], 1, __ATOMIC_RELAXED);
            if (guard.global) __atomic_fetch_add(&xs_dp_calls[14], 1, __ATOMIC_RELAXED);
            if (!dst_heap->table_cache) __atomic_fetch_add(&xs_dp_calls[15], 1, __ATOMIC_RELAXED);
            if (wt > 5000 && dev->in_3d_world >= 2)
            {
                static LONG s_samp;
                if (InterlockedIncrement(&s_samp) <= 20)
                    WARN("DLOCK_SLOW range wt=%I64d ht=%u start=%u cnt=%u pg=%u..%u res=%d glob=%d tc=%d\n",
                            wt, (UINT)dst_heap->desc.Type, start_idx, count, first_page, last_page,
                            (int)result, guard.global ? 1 : 0, dst_heap->table_cache ? 1 : 0);
            }
        }
        if (set_group_batch) set_group_batch(dst_heap->host_heap);
        if ((result != XS_DESC_TABLE_REFRESH || !xs_desc_refresh_table_locked(dst_heap, binding, start_idx, count, restage != 0))
                && (!binding || !xs_desc_sync_table_locked(dst_heap, binding, start_idx, count, restage != 0)))
            for (k = 0; k < count; ++k)
                xs_desc_sync_slot_locked(dev, dst_heap, start_idx + k, restage != 0);
        if (set_group_batch) set_group_batch(NULL);
        if (dp) __atomic_fetch_add(&xs_dp_ticks[2], xs_ft_now() - t_lh0, __ATOMIC_RELAXED);
        xs_desc_unlock_pages(dev, &guard);
    }
    if (desc_batch_active) end_descriptor_batch(&desc_batch);
    /* Pages first mapped by this table bind are populated opportunistically here and guaranteed before submit */
    xs_desc_flush_pending_pages_try(dev, dst_heap);
    return true;
}

bool xs_desc_sync_mask(struct xs_device *dev, struct xs_desc_heap *dst_heap, UINT32 start_idx,
        const UINT64 *mask, UINT32 max_slot)
{
    static int restage = -1, mask_cache = -1;
    static void (CDECL *begin_descriptor_batch)(ID3D12Device *, struct vkd3d_descriptor_write_batch *);
    static void (CDECL *end_descriptor_batch)(struct vkd3d_descriptor_write_batch *);
    static void (CDECL *set_group_batch)(ID3D12DescriptorHeap *);
    static INIT_ONCE desc_batch_init = INIT_ONCE_STATIC_INIT;
    struct vkd3d_descriptor_write_batch desc_batch;
    struct xs_desc_table_binding *binding = NULL;
    enum xs_desc_table_result result = XS_DESC_TABLE_MISS;
    bool desc_batch_active = false;
    BOOL pending;
    UINT32 limit, w, first_slot = ~0u, last_slot = 0, n_bits = 0;

    if (!dev || !dst_heap || !dst_heap->shadow_cpu || !dst_heap->host_heap || !mask || !max_slot)
        return false;
    if (start_idx >= dst_heap->desc.NumDescriptors) return false;
    limit = min(max_slot, dst_heap->desc.NumDescriptors - start_idx);
    if (limit > XS_PSO_SLOT_WORDS * 64u) limit = XS_PSO_SLOT_WORDS * 64u;

    for (w = 0; w < XS_PSO_SLOT_WORDS && w * 64u < limit; ++w)
    {
        UINT64 bits = mask[w];
        UINT32 rem = limit - w * 64u;
        if (rem < 64u) bits &= (1ull << rem) - 1ull;
        if (!bits) continue;
        if (first_slot == ~0u) first_slot = w * 64u + (UINT32)__builtin_ctzll(bits);
        last_slot = w * 64u + (63u - (UINT32)__builtin_clzll(bits));
        n_bits += (UINT32)__builtin_popcountll(bits);
    }
    if (!n_bits) return false;

    /* Single contiguous span: delegate to xs_desc_sync_range for lock-free table_cache reuse. */
    if (last_slot - first_slot + 1u == n_bits)
        return xs_desc_sync_range(dev, dst_heap, start_idx + first_slot, n_bits);

    if (mask_cache < 0)
    {
        const char *e = XS_GETENV("XS_DESC_MASK_CACHE");
        mask_cache = (e && e[0] == '0' && !e[1]) ? 0 : 1;
    }
    if (mask_cache && dst_heap->table_cache && last_slot + 1u <= XS_DESC_MAX_SYNC_SLOTS
            && start_idx + last_slot + 1u <= (dst_heap->ring_pt ? XS_DESC_MAX_XBOX_PAGES << XS_DESC_PAGE_SHIFT
                : dst_heap->stride_buf ? XS_DESC_STRIDE_SLOT : dst_heap->host_num_descs))
    {
        UINT32 hash = start_idx * 0x9e3779b9u;
        binding = &dst_heap->table_cache->entries[hash >> (32 - XS_DESC_TABLE_CACHE_BITS)];
        result = xs_desc_table_reuse_mask(dst_heap, binding, start_idx, mask, last_slot + 1u);
        if (result == XS_DESC_TABLE_REUSE)
        {
            if (xs_draw_prof_enabled()) __atomic_fetch_add(&xs_dp_calls[5], 1, __ATOMIC_RELAXED);
            xs_desc_flush_pending_pages_try(dev, dst_heap);
            return false;
        }
        if (result == XS_DESC_TABLE_LIVE) binding = NULL;
    }
    if (restage < 0)
        restage = XS_GETENV("XS_NO_RESTAGE") ? 0 : 1;
    {
        static int s_mask_lockless = -1;
        if (s_mask_lockless < 0)
        {
            const char *e = XS_GETENV("XS_DESC_LOCKLESS_SYNC");
            s_mask_lockless = !(e && e[0] == '0' && !e[1]);
        }
        if (s_mask_lockless)
        {
            bool all_synced = true;
            for (w = 0; all_synced && w < XS_PSO_SLOT_WORDS && w * 64u < limit; ++w)
            {
                UINT64 bits = mask[w];
                UINT32 rem = limit - w * 64u;
                if (rem < 64u) bits &= (1ull << rem) - 1ull;
                while (bits)
                {
                    UINT32 slot = w * 64u + (UINT32)__builtin_ctzll(bits);
                    bits &= bits - 1ull;
                    if (!xs_desc_slot_synced_lockless(dev, dst_heap, start_idx + slot, restage != 0))
                    {
                        all_synced = false;
                        break;
                    }
                }
            }
            if (all_synced)
            {
                if (xs_draw_prof_enabled()) __atomic_fetch_add(&xs_dp_calls[5], 1, __ATOMIC_RELAXED);
                return false;
            }
        }
    }
    if (xs_draw_prof_enabled()) __atomic_fetch_add(&xs_dp_calls[8], 1, __ATOMIC_RELAXED);
    if (InitOnceBeginInitialize(&desc_batch_init, 0, &pending, NULL) && pending)
    {
        HMODULE module = GetModuleHandleW(L"wined3d.dll");
        if (module)
        {
            begin_descriptor_batch = (void *)GetProcAddress(module, "vkd3d_begin_descriptor_write_batch");
            end_descriptor_batch = (void *)GetProcAddress(module, "vkd3d_end_descriptor_write_batch");
            set_group_batch = (void *)GetProcAddress(module, "vkd3d_set_descriptor_group_batch");
        }
        InitOnceComplete(&desc_batch_init, 0, NULL);
    }
    if (begin_descriptor_batch && end_descriptor_batch)
    {
        begin_descriptor_batch((ID3D12Device *)dev->host_dev, &desc_batch);
        desc_batch_active = true;
    }
    {
        bool dp = xs_draw_prof_enabled();
        LONG64 t_lw0 = dp ? xs_ft_now() : 0, t_lh0;
        struct xs_desc_lock_guard guard;
        UINT32 lock_last_slot = last_slot;
        UINT32 first_page, last_page, locked_last_page;
        if (binding)
        {
            UINT32 table_limit = dst_heap->ring_pt ? (XS_DESC_MAX_XBOX_PAGES << XS_DESC_PAGE_SHIFT)
                    : dst_heap->stride_buf ? XS_DESC_STRIDE_SLOT : dst_heap->host_num_descs;
            UINT32 b_first = __atomic_load_n(&binding->first, __ATOMIC_RELAXED);
            UINT32 b_count = __atomic_load_n(&binding->count, __ATOMIC_ACQUIRE);
            if (table_limit > dst_heap->desc.NumDescriptors) table_limit = dst_heap->desc.NumDescriptors;
            if (b_first == start_idx && b_count > 0 && b_count <= XS_DESC_MAX_SYNC_SLOTS
                    && start_idx + b_count <= table_limit
                    && b_count - 1u > lock_last_slot)
                lock_last_slot = b_count - 1u;
        }
        first_page = (binding ? start_idx : start_idx + first_slot) >> XS_DESC_PAGE_SHIFT;
        last_page = (start_idx + lock_last_slot) >> XS_DESC_PAGE_SHIFT;
        xs_desc_lock_pages(dev, dst_heap->heap_id, first_page, last_page, &guard);
        locked_last_page = guard.global ? ~0u : last_page;
        t_lh0 = dp ? xs_ft_now() : 0;
        if (dp)
        {
            LONG64 wt = t_lh0 - t_lw0;
            __atomic_fetch_add(&xs_dp_ticks[1], wt, __ATOMIC_RELAXED);
            __atomic_fetch_add(&xs_dp_calls[1], 1, __ATOMIC_RELAXED);
            if (guard.global) __atomic_fetch_add(&xs_dp_calls[14], 1, __ATOMIC_RELAXED);
            if (!dst_heap->table_cache) __atomic_fetch_add(&xs_dp_calls[15], 1, __ATOMIC_RELAXED);
            if (wt > 5000 && dev->in_3d_world >= 2)
            {
                static LONG s_samp;
                if (InterlockedIncrement(&s_samp) <= 20)
                    WARN("DLOCK_SLOW mask wt=%I64d ht=%u start=%u slots=%u..%u pg=%u..%u res=%d glob=%d\n",
                            wt, (UINT)dst_heap->desc.Type, start_idx, first_slot, last_slot, first_page, last_page,
                            (int)result, guard.global ? 1 : 0);
            }
        }
        if (set_group_batch) set_group_batch(dst_heap->host_heap);
        if ((result != XS_DESC_TABLE_REFRESH
                    || !xs_desc_refresh_table_mask_locked(dst_heap, binding, start_idx, mask, last_slot + 1u,
                        locked_last_page, restage != 0))
                && (!binding
                    || !xs_desc_sync_table_mask_locked(dst_heap, binding, start_idx, mask, last_slot + 1u,
                        locked_last_page, restage != 0)))
        {
            for (w = 0; w < XS_PSO_SLOT_WORDS && w * 64u < limit; ++w)
            {
                UINT64 bits = mask[w];
                UINT32 rem = limit - w * 64u;
                if (rem < 64u) bits &= (1ull << rem) - 1ull;
                while (bits)
                {
                    UINT32 slot = w * 64u + (UINT32)__builtin_ctzll(bits);
                    bits &= bits - 1ull;
                    xs_desc_sync_slot_locked(dev, dst_heap, start_idx + slot, restage != 0);
                }
            }
        }
        if (set_group_batch) set_group_batch(NULL);
        if (dp) __atomic_fetch_add(&xs_dp_ticks[2], xs_ft_now() - t_lh0, __ATOMIC_RELAXED);
        xs_desc_unlock_pages(dev, &guard);
    }
    if (desc_batch_active) end_descriptor_batch(&desc_batch);
    xs_desc_flush_pending_pages_try(dev, dst_heap);
    return true;
}

static bool xs_desc_commit_watch_pages(struct xs_desc_heap *h, UINT32 count)
{
    if (!VirtualAlloc(h->watch_pages + h->watch_page_count,
            (count - h->watch_page_count) * sizeof(*h->watch_pages), MEM_COMMIT, PAGE_READWRITE))
        return false;
    h->watch_page_count = count;
    return true;
}

static void xs_desc_init_watch_history(struct xs_desc_heap *h)
{
    UINT32 blocks = (h->desc.NumDescriptors - 1) / XS_DESC_WATCH_SLOTS + 1;

    if (blocks <= XS_DESC_WATCH_INITIAL_PAGES)
    {
        h->watch_page_count = blocks;
        h->watch_pages = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, blocks * sizeof(*h->watch_pages));
        return;
    }

    /* Commit storage in place so growing the history preserves guest-block
     * indices and takes no copy of the records under the descriptor lock. */
    h->watch_page_limit = min(blocks, XS_DESC_WATCH_MAX_PAGES);
    h->watch_page_map = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, blocks * sizeof(*h->watch_page_map));
    if (!h->watch_page_map) return;
    h->watch_pages = VirtualAlloc(NULL, h->watch_page_limit * sizeof(*h->watch_pages), MEM_RESERVE, PAGE_READWRITE);
    if (h->watch_pages && xs_desc_commit_watch_pages(h, XS_DESC_WATCH_INITIAL_PAGES)) return;

    if (h->watch_pages) VirtualFree(h->watch_pages, 0, MEM_RELEASE);
    HeapFree(GetProcessHeap(), 0, h->watch_page_map);
    h->watch_pages = NULL;
    h->watch_page_map = NULL;
}

static void xs_try_enable_heap_write_watch(struct xs_desc_heap *h, SIZE_T shadow_bytes)
{
    typedef LONG (WINAPI *PFN_NtDirectGraphicsCall)(ULONG, void *, ULONG, void *, ULONG);
    static PFN_NtDirectGraphicsCall pNtDirectGraphicsCall = NULL;
    static bool s_resolved = false;
    UINT64 args[2];

    if (!h || !h->shadow_cpu || !shadow_bytes) return;
    if (!(h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) return;
    if (h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
        return;

    if (!s_resolved)
    {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll)
            pNtDirectGraphicsCall = (PFN_NtDirectGraphicsCall)GetProcAddress(ntdll, "NtDirectGraphicsCall");
        s_resolved = true;
    }
    if (!pNtDirectGraphicsCall) return;

    args[0] = (UINT64)(ULONG_PTR)h->shadow_cpu;
    args[1] = (UINT64)shadow_bytes;
    if (pNtDirectGraphicsCall(0x001500C4u, args, sizeof(args), NULL, 0) == 0)
    {
        h->shadow_watch_active = true;
        h->shadow_watch_initial = true;
        if (h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && h->desc.NumDescriptors
                && !(args[0] % h->xbox_inc))
            xs_desc_init_watch_history(h);
    }
}

static FORCEINLINE enum xs_desc_watch_state xs_desc_scan_slot_locked(struct xs_device *dev, struct xs_desc_heap *h,
        UINT32 idx, const UINT32 *dw, UINT64 generation, bool track, UINT32 host_idx, UINT32 pool_generation)
{
    const struct xs_desc_entry *de = &h->entries[idx];
    bool views = h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    /* A tracked page only has a snapshot of the assignment. An untracked
     * page with a known generation is pinned by the dense scan. */
    UINT32 target = !track && pool_generation ? host_idx : ~0u;

    if (de->needs_population) xs_desc_sync_slot_at_locked(dev, h, idx, dw, false, target, NULL);
    if (views && xs_is_cbv(dw))
    {
        D3D12_CONSTANT_BUFFER_VIEW_DESC view = xs_decode_cbv(dw);
        bool host_ok = !pool_generation || (de->staged_host_idx == host_idx && de->staged_pool_gen == pool_generation);
        bool backing_ok;

        if (!track && de->native_buffer_va_generation) generation = ReadAcquire64(&dev->va_index.change);
        backing_ok = de->native_buffer_va_generation
                ? (de->native_buffer_va_generation == generation)
                : (!view.BufferLocation || !view.SizeInBytes || xs_desc_staged_va_live(dev, de));
        if (de->kind != XS_DESC_CBV || de->gpu_va != view.BufferLocation || de->size_bytes != view.SizeInBytes
                || de->buffer_records != dw[2] || !host_ok || !backing_ok)
            xs_desc_sync_slot_at_locked(dev, h, idx, dw, false, target, NULL);
        if (track && de->kind == XS_DESC_CBV && de->gpu_va == view.BufferLocation
                && de->size_bytes == view.SizeInBytes && de->buffer_records == dw[2]
                && (!pool_generation || (de->staged_host_idx == host_idx && de->staged_pool_gen == pool_generation)))
        {
            if (!de->native_buffer_va_generation)
                return (!view.BufferLocation || !view.SizeInBytes || xs_desc_staged_va_live(dev, de))
                        ? XS_DESC_WATCH_ACCEPTED : XS_DESC_WATCH_RECHECK;
            if (de->native_buffer_va_generation == generation && pool_generation)
                return XS_DESC_WATCH_MAPPED;
        }
    }
    else if (dw[0] == XS_DESC_TOKEN_MAGIC)
    {
        bool host_ok = !pool_generation || (de->staged_host_idx == host_idx && de->staged_pool_gen == pool_generation);
        bool backing_ok = !de->staged_host_va || xs_desc_staged_va_live(dev, de);
        bool tok_match = (dw[1] == h->heap_id && dw[2] == idx && dw[3] == de->gen && de->kind != XS_DESC_EMPTY)
                || (de->mirrored_src_heap_id == dw[1] && de->mirrored_src_idx == dw[2]
                    && de->mirrored_src_gen == dw[3]);

        if (!tok_match || !host_ok || !backing_ok)
        {
            xs_desc_sync_slot_at_locked(dev, h, idx, dw, false, target, NULL);
            tok_match = (dw[1] == h->heap_id && dw[2] == idx && dw[3] == de->gen && de->kind != XS_DESC_EMPTY)
                    || (de->mirrored_src_heap_id == dw[1] && de->mirrored_src_idx == dw[2]
                        && de->mirrored_src_gen == dw[3]);
        }
        if (track && tok_match
                && (!pool_generation || (de->staged_host_idx == host_idx && de->staged_pool_gen == pool_generation))
                && (!de->staged_host_va || xs_desc_staged_va_live(dev, de)))
            return XS_DESC_WATCH_ACCEPTED;
    }
    else if (views && xs_is_buffer_srv(dw))
    {
        UINT64 va = dw[0] | ((UINT64)(dw[1] & 0xffffu) << 32);
        UINT32 stride = dw[1] >> 16;
        UINT32 size = min((UINT64)dw[2] * (stride ? stride : 1u), UINT_MAX);
        DXGI_FORMAT fmt = stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
        UINT32 flags = stride ? 0u : D3D12_BUFFER_SRV_FLAG_RAW;
        bool persistent = xs_desc_uses_persistent_srv(h, idx, size);
        bool same = de->kind == XS_DESC_SRV && de->is_buf_srv && !de->mirrored_src_heap_id
                && de->gpu_va == va && de->size_bytes == size && de->srv_stride == stride
                && de->buffer_records == dw[2] && de->format == fmt && de->srv_buf_flags == flags
                && de->srv_comp_map == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
                && pool_generation && de->staged_host_idx == host_idx && de->staged_pool_gen == pool_generation;
        bool skip_sync = false;

        if (same)
        {
            if (de->native_buffer_va_generation)
            {
                if (!track && !generation) generation = ReadAcquire64(&dev->va_index.change);
                if (de->native_buffer_va_generation == generation) skip_sync = true;
            }
            else if (!persistent && de->staged_host_va && xs_desc_staged_va_live(dev, de)) skip_sync = true;
            else if (de->res && de->res->sparse) skip_sync = true;
        }
        if (!skip_sync)
            xs_desc_sync_slot_at_locked(dev, h, idx, dw, false, target, NULL);
        if (track && pool_generation && de->staged_host_idx == host_idx && de->staged_pool_gen == pool_generation)
        {
            if (de->native_buffer_va_generation)
            {
                if (de->native_buffer_va_generation == generation) return XS_DESC_WATCH_MAPPED;
            }
            /* Persistent raw SRVs and sparse SRVs survive the raw-view sweep and only need
             * rechecking if va_index.change modifies their VA region (tracked via WATCH_MAPPED). */
            else if (de->res && (de->persistent_raw_srv || de->res->sparse))
                return XS_DESC_WATCH_MAPPED;
            /* Sync either kept a matching view or installed these words.
             * Watch scans leave an unchanged temporary view in place. A
             * table bind still refreshes it and adds the list's reference. */
            else if (de->staged_host_va && !persistent && xs_desc_staged_va_live(dev, de))
                return XS_DESC_WATCH_MAPPED;
        }
    }
    else if (views && xs_is_raw_inline_vbuf(dw))
    {
        UINT64 raw_va = (UINT64)dw[0] | (((UINT64)(dw[1] & 0xffffu)) << 32);
        UINT32 stride = (dw[1] >> 16) & 0x3fffu;
        UINT32 aligned_sz = ((stride ? (dw[2] * stride) : dw[2]) + 255u) & ~255u;
        bool host_ok = !pool_generation || (de->staged_host_idx == host_idx && de->staged_pool_gen == pool_generation);

        if (de->kind != XS_DESC_CBV || de->mirrored_src_heap_id || de->gpu_va != raw_va
                || de->size_bytes != aligned_sz || de->buffer_records != dw[2]
                || de->elem_stride != (stride ? stride : 16u)
                || !host_ok || !xs_desc_staged_va_live(dev, de))
            xs_desc_sync_slot_at_locked(dev, h, idx, dw, false, target, NULL);
        if (track && de->kind == XS_DESC_CBV && de->gpu_va == raw_va && de->size_bytes == aligned_sz
                && (!pool_generation || (de->staged_host_idx == host_idx && de->staged_pool_gen == pool_generation))
                && xs_desc_staged_va_live(dev, de))
            return XS_DESC_WATCH_ACCEPTED;
    }
    else if (views && !(dw[0] || dw[1] || dw[2] || dw[3] || dw[4] || dw[5] || dw[6] || dw[7]))
    {
        if (de->kind != XS_DESC_EMPTY)
            xs_desc_sync_slot_at_locked(dev, h, idx, dw, false, target, NULL);
        if (track && de->kind == XS_DESC_EMPTY) return XS_DESC_WATCH_ACCEPTED;
    }
    else if (track)
    {
        /* Non-convertible descriptor words (e.g. raw T# or padding) are a no-op in watch scans;
         * accept their 32-byte snapshot so unchanged slots skip page->bypass thrashing while any
         * subsequent overwrite still fails memcmp and gets synced. */
        return XS_DESC_WATCH_ACCEPTED;
    }
    return XS_DESC_WATCH_RECHECK;
}

static void xs_desc_scan_slot_range_locked(struct xs_device *dev, struct xs_desc_heap *h,
        UINT32 idx, UINT32 end_idx)
{
    const BYTE *base = h->shadow_cpu;
    UINT32 inc = h->xbox_inc;

    for (; idx < end_idx; ++idx)
    {
        const UINT32 *dw = (const UINT32 *)(base + (SIZE_T)idx * inc);
        xs_desc_scan_slot_locked(dev, h, idx, dw, 0, false, 0, 0);
    }
}

static bool xs_desc_read_records(void *dst, const void *src, SIZE_T bytes)
{
    volatile bool readable = true;

    if (!xs_desc_memory_readable(src, bytes)) return false;

    __TRY
    {
        memcpy(dst, src, bytes);
    }
    __EXCEPT_PAGE_FAULT
    {
        readable = false;
    }
    __ENDTRY
    return readable;
}

/* desc_lock held. Dense writes can use the pending-population pin. Cold
 * pages are still mapped only when a slot needs publication. */
static UINT32 xs_desc_watch_host_page(struct xs_desc_heap *h, UINT32 xpage, bool touch, bool pin, UINT32 *generation)
{
    UINT32 host_page = 0;

    *generation = 0;
    if (xpage >= XS_DESC_MAX_XBOX_PAGES) return 0;
    if (!pin)
    {
        /* Only observe a mapping optimistically. If it needs a new stamp,
         * re-read it under page_lock before writing to its physical page. */
        UINT32 p0 = __atomic_load_n(&h->ring_pt[xpage], __ATOMIC_ACQUIRE);
        if (p0 && (!touch || xs_desc_page_current(h, p0)))
        {
            UINT32 g0 = xs_desc_host_pool_gen(h, p0 << XS_DESC_PAGE_SHIFT);
            if (__atomic_load_n(&h->ring_pt[xpage], __ATOMIC_ACQUIRE) == p0)
            {
                *generation = g0;
                return p0;
            }
        }
        AcquireSRWLockShared(&h->page_lock);
        if ((host_page = h->ring_pt[xpage]))
        {
            *generation = xs_desc_host_pool_gen(h, host_page << XS_DESC_PAGE_SHIFT);
            if (touch) xs_desc_touch_page_locked(h, host_page);
        }
        ReleaseSRWLockShared(&h->page_lock);
        return host_page;
    }
    AcquireSRWLockExclusive(&h->page_lock);
    if ((host_page = h->ring_pt[xpage]))
    {
        *generation = xs_desc_host_pool_gen(h, host_page << XS_DESC_PAGE_SHIFT);
        if (touch) xs_desc_touch_page_locked(h, host_page);
        if (pin && host_page >= XS_DESC_RING_PAGE0) xs_desc_pool_pin(h, host_page - XS_DESC_RING_PAGE0);
    }
    ReleaseSRWLockExclusive(&h->page_lock);
    return host_page;
}

/* Preserve independently backed slots when part of a watched block changes.
 * Read the exact mutations for short histories, or use the conservative
 * per-region stamps once the exact lookup would dominate the scan. */
static DECLSPEC_NOINLINE bool xs_desc_keep_watch_mappings(struct xs_device *dev,
        struct xs_desc_watch_page *page, UINT64 current, const UINT64 *diff)
{
    const struct xs_va_history *history = &dev->va_history;
    UINT64 previous = page->va_generation, kept[ARRAY_SIZE(page->mapped)] = {0};
    struct xs_desc_va_regions regions = {0};
    struct xs_va_range recent[32], range = {0};
    UINT32 i, count = 0;

    if (!previous || previous >= current || ((previous | current) & 1)) return false;
    if (current - previous <= 2 * ARRAY_SIZE(recent))
    {
        count = (current - previous) / 2;
        for (i = 0; i < count; ++i)
        {
            const struct xs_va_range *change = &history->recent[(previous / 2 + i + 1) % XS_VA_HISTORY_SIZE];

            recent[i].first = __atomic_load_n(&change->first, __ATOMIC_RELAXED);
            recent[i].last = __atomic_load_n(&change->last, __ATOMIC_RELAXED);
            if (recent[i].first <= page->va_range.first && recent[i].last >= page->va_range.last) return false;
        }
    }
    else if (__atomic_load_n(&history->wide_change, __ATOMIC_RELAXED) > previous) return false;

    for (i = 0; i < ARRAY_SIZE(kept); ++i)
    {
        /* Changed records are always translated below. Only validate
         * the old addresses of records we might actually retain. */
        UINT64 mapped = page->accepted[i] & page->mapped[i] & ~diff[i];

        while (mapped)
        {
            UINT32 slot = __builtin_ctzll(mapped), j;
            UINT64 va = xs_desc_watch_record_va(page->records[i * 64 + slot]);

            mapped &= mapped - 1;
            if (count)
            {
                for (j = 0; j < count; ++j)
                    if (va >= recent[j].first && va <= recent[j].last) break;
                if (j < count) continue;
            }
            else if (__atomic_load_n(&history->regions[(va >> XS_VA_REGION_SHIFT) % XS_VA_REGION_COUNT],
                    __ATOMIC_RELAXED) > previous) continue;

            kept[i] |= 1ull << slot;
            xs_desc_add_va(&range, &regions, va);
        }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (current != ReadAcquire64(&dev->va_index.change)) return false;

    for (i = 0; i < ARRAY_SIZE(kept); ++i)
    {
        page->accepted[i] &= ~page->mapped[i] | kept[i];
        page->mapped[i] = kept[i];
    }
    page->va_range = range;
    page->va_regions = regions;
    return true;
}

/* A guest block keeps its history regardless of the location of other
 * active blocks. Choose a dispersed victim once full so a scan larger
 * than the cache does not replace every entry in scan order. */
static DECLSPEC_NOINLINE struct xs_desc_watch_page *xs_desc_admit_watch_page(struct xs_device *dev,
        struct xs_desc_heap *h, UINT32 idx, UINT32 end,
        const UINT32 records[][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)])
{
    static const BYTE empty[XS_DESC_WATCH_SLOTS * XS_DESC_INC_CBV_SRV_UAV];
    UINT32 block = idx / XS_DESC_WATCH_SLOTS, n = end - idx, i;
    struct xs_desc_watch_page *page;
    UINT32 entry;

    /* Enabling the watch can report the entire zero-filled heap as
     * dirty. Clear live host views without admitting empty records. */
    if (!memcmp(records, empty, n * sizeof(records[0])))
    {
        for (i = 0; i < n; ++i)
        {
            const struct xs_desc_entry *entry = &h->entries[idx + i];

            if (entry->kind != XS_DESC_EMPTY || entry->needs_population)
                xs_desc_scan_slot_locked(dev, h, idx + i, records[i], 0, false, 0, 0);
        }
        return NULL;
    }
    if (h->watch_pages_used == h->watch_page_count && h->watch_page_count < h->watch_page_limit)
    {
        UINT32 count = h->watch_page_count;

        /* Grow past the base capacity only when a live block comes back
         * after eviction. A one-pass stream keeps the base footprint. */
        if (count < XS_DESC_WATCH_BASE_PAGES)
            count = min(count * 2u, XS_DESC_WATCH_BASE_PAGES);
        else if (h->watch_page_map[block] == XS_DESC_WATCH_EVICTED)
            count += XS_DESC_WATCH_INITIAL_PAGES;
        if (count != h->watch_page_count && !xs_desc_commit_watch_pages(h, min(count, h->watch_page_limit)))
            h->watch_page_limit = h->watch_page_count;
    }
    if (h->watch_pages_used < h->watch_page_count)
        entry = h->watch_pages_used++;
    else
    {
        h->watch_replace_seed = h->watch_replace_seed * 1664525u + 1013904223u;
        entry = (UINT64)h->watch_replace_seed * h->watch_page_count >> 32;
    }
    page = &h->watch_pages[entry];
    if (page->page_id) h->watch_page_map[page->page_id - 1] = XS_DESC_WATCH_EVICTED;
    h->watch_page_map[block] = entry + 1;
    return page;
}

#if defined(__x86_64__) && !defined(__arm64ec__)
static bool xs_desc_has_avx2(void)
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

/* A signed saturating pack preserves exactly the distinction between zero
 * and nonzero. After two levels, each dword describes one half of a record.
 * The lower and upper lanes of the vector always cover the same records. */
static inline __attribute__((target("avx2"))) __m256i xs_desc_diff_four_avx2(
        const UINT32 (*records)[XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)],
        const UINT32 (*cached)[XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)])
{
    __m256i a = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)records[0]),
            _mm256_loadu_si256((const __m256i *)cached[0]));
    __m256i b = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)records[1]),
            _mm256_loadu_si256((const __m256i *)cached[1]));
    __m256i c = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)records[2]),
            _mm256_loadu_si256((const __m256i *)cached[2]));
    __m256i d = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)records[3]),
            _mm256_loadu_si256((const __m256i *)cached[3]));

    return _mm256_packs_epi16(_mm256_packs_epi32(a, b), _mm256_packs_epi32(c, d));
}

static void __attribute__((target("avx2"))) xs_desc_diff_block_avx2(
        const UINT32 (*records)[XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)],
        const UINT32 (*cached)[XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)],
        UINT64 diff_out[2])
{
    unsigned int w, i;

    C_ASSERT(XS_DESC_WATCH_SLOTS == 128);
    C_ASSERT(XS_DESC_INC_CBV_SRV_UAV == sizeof(__m256i));
    for (w = 0; w < 2; ++w)
    {
        UINT64 mask = 0;

        for (i = 0; i < 64; i += 16)
        {
            unsigned int j = 64 * w + i;
            __m256i a = xs_desc_diff_four_avx2(records + j, cached + j);
            __m256i b = xs_desc_diff_four_avx2(records + j + 4, cached + j + 4);
            __m256i c = xs_desc_diff_four_avx2(records + j + 8, cached + j + 8);
            __m256i d = xs_desc_diff_four_avx2(records + j + 12, cached + j + 12);
            __m256i halves = _mm256_packs_epi16(_mm256_packs_epi32(a, b), _mm256_packs_epi32(c, d));
            UINT32 equal = _mm256_movemask_epi8(_mm256_cmpeq_epi8(halves, _mm256_setzero_si256()));

            mask |= (UINT64)(~(equal & (equal >> 16)) & 0xffffu) << i;
        }
        diff_out[w] = mask;
    }
}
#endif

struct xs_desc_page_scan_stats
{
    LONG skip_unmap, need_glob, admit_empty, admit_new, remapped, va_miss, va_drop;
    LONG slots_scanned, slots_diff, slots_recheck;
    LONG kind_cbv, kind_bsrv, kind_tok, kind_zero, kind_other;
};

/* Take the bytes once. A guest write after the snapshot remains armed for
 * the next write-watch collection, and the cache describes only the records
 * this scan has actually consumed. */
static void xs_desc_scan_watch_block_locked(struct xs_device *dev, struct xs_desc_heap *h,
        UINT32 idx, UINT32 end, struct xs_desc_page_scan_stats *st, struct xs_desc_watch_scan *scan)
{
    UINT32 records[XS_DESC_WATCH_SLOTS][XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)];
    UINT32 block = idx / XS_DESC_WATCH_SLOTS, first = block * XS_DESC_WATCH_SLOTS;
    struct xs_desc_watch_page *page = xs_desc_find_watch_page(h, block);
    UINT64 generation = ReadAcquire64(&dev->va_index.change);
    UINT32 n = end - idx, start = idx - first;
    UINT64 diff[ARRAY_SIZE(page->mapped)] = {0};
#if defined(__x86_64__) && !defined(__arm64ec__)
    bool full_block = n == XS_DESC_WATCH_SLOTS && xs_desc_has_avx2();
#endif
    UINT32 xpage = idx >> XS_DESC_PAGE_SHIFT, host_page = xpage, pool_generation = 1;
    bool paged = h->ring_pt && idx >= XS_DESC_RING_BASE, remapped = false, any_scanned = false;
    UINT32 i, host_first;
    static int skip_unmapped = -1;

    if (skip_unmapped == -1)
    {
        const char *opt = XS_GETENV("XS_DESC_WATCH_SCAN_UNMAPPED");
        skip_unmapped = !(opt && !strcmp(opt, "1"));
    }
    /* An unmapped ring page is not bound by any submitted table yet; when a table
     * later binds it, xs_desc_map_page + xs_desc_flush_pending_pages will populate
     * all 256 slots directly from shadow_cpu. Skipping it locklessly avoids both
     * page_lock contention and evicting live pool pages. */
    if (paged && skip_unmapped)
    {
        if (xpage >= XS_DESC_MAX_XBOX_PAGES || !__atomic_load_n(&h->ring_pt[xpage], __ATOMIC_ACQUIRE))
        {
            if (st) ++st->skip_unmap;
            return;
        }
    }
    if (!xs_desc_read_records(records, h->shadow_cpu + (SIZE_T)idx * h->xbox_inc, n * sizeof(records[0])))
    {
        if (page)
        {
            page->primed = false;
            memset(page->accepted, 0, sizeof(page->accepted));
            memset(page->mapped, 0, sizeof(page->mapped));
        }
        return;
    }
    if (!page && !(page = xs_desc_admit_watch_page(dev, h, idx, end, records)))
    {
        if (st) ++st->admit_empty;
        return;
    }
    if (page->page_id != block + 1)
    {
        if (st) ++st->admit_new;
        page->page_id = block + 1;
        page->bypass = 0;
        page->primed = false;
        page->va_range = (struct xs_va_range){0};
        page->va_regions.count = 0;
        memset(page->accepted, 0, sizeof(page->accepted));
        memset(page->mapped, 0, sizeof(page->mapped));
    }
    if (paged)
    {
        host_page = xs_desc_watch_host_page(h, xpage,
                (page->accepted[0] & page->mapped[0]) || (page->accepted[1] & page->mapped[1]), false, &pool_generation);
        remapped = page->host_page != host_page || page->pool_generation != pool_generation;
        page->host_page = host_page;
        page->pool_generation = pool_generation;
    }
    host_first = (host_page << XS_DESC_PAGE_SHIFT) + (idx & ((1u << XS_DESC_PAGE_SHIFT) - 1));
#if defined(__x86_64__) && !defined(__arm64ec__)
    if (full_block) xs_desc_diff_block_avx2(records, page->records, diff);
#endif
    if (remapped)
    {
        if (st) ++st->remapped;
        /* A remapped pool page was freshly zeroed on the host: every slot (buffer, texture
         * token, or sampler) must be re-mirrored, not only previously VA-mapped buffer slots. */
        memset(page->accepted, 0, sizeof(page->accepted));
        memset(page->mapped, 0, sizeof(page->mapped));
        page->va_range = (struct xs_va_range){0};
        page->va_regions.count = 0;
    }
    else if (!xs_desc_va_unchanged(dev, &page->va_range, &page->va_regions, page->va_generation, generation))
    {
        if (st) ++st->va_miss;
        if (!xs_desc_keep_watch_mappings(dev, page, generation, diff))
        {
            if (st) ++st->va_drop;
            for (i = 0; i < ARRAY_SIZE(page->mapped); ++i)
                page->accepted[i] &= ~page->mapped[i];
            memset(page->mapped, 0, sizeof(page->mapped));
            page->va_range = (struct xs_va_range){0};
            page->va_regions.count = 0;
        }
    }
    page->va_generation = generation;

#if defined(__x86_64__) && !defined(__arm64ec__)
    if (full_block)
    {
        UINT32 w;

        for (w = 0; w < 2u; ++w)
        {
            UINT64 todo = diff[w] | ~page->accepted[w];
            UINT64 skip = 0, pending = todo;

            /* Classify the immutable snapshot first so loads from the larger
             * host entries can overlap. Keep all slot updates in order below. */
            while (pending)
            {
                UINT32 bit_idx = __builtin_ctzll(pending);
                UINT32 slot = w * 64u + bit_idx;
                const UINT32 *dw = records[slot];
                const struct xs_desc_entry *entry = &h->entries[first + slot];

                pending &= pending - 1;
                if (dw[0] != XS_DESC_TOKEN_MAGIC && !xs_is_cbv(dw) && !xs_is_buffer_srv(dw)
                        && !xs_is_raw_inline_vbuf(dw)
                        && (dw[0] | dw[1] | dw[2] | dw[3] | dw[4] | dw[5] | dw[6] | dw[7]))
                    skip |= 1ull << bit_idx;
                else
                {
                    __builtin_prefetch(&entry->needs_population);
                    __builtin_prefetch(&entry->explicit_owner);
                }
            }

            while (todo)
            {
                UINT32 bit_idx = __builtin_ctzll(todo);
                UINT64 bit = 1ull << bit_idx;
                UINT32 slot = w * 64u + bit_idx;
                enum xs_desc_watch_state state;

                todo &= todo - 1;
                any_scanned = true;
                if (st)
                {
                    const UINT32 *dw = records[slot];
                    ++st->slots_scanned;
                    if (diff[w] & bit) ++st->slots_diff;
                    if (dw[0] == XS_DESC_TOKEN_MAGIC) ++st->kind_tok;
                    else if (xs_is_cbv(dw)) ++st->kind_cbv;
                    else if (xs_is_buffer_srv(dw)) ++st->kind_bsrv;
                    else if (!(dw[0]|dw[1]|dw[2]|dw[3]|dw[4]|dw[5]|dw[6]|dw[7])) ++st->kind_zero;
                    else ++st->kind_other;
                }
                if (skip & bit)
                {
                    memcpy(page->records[slot], records[slot], sizeof(records[0]));
                    page->accepted[w] |= bit;
                    page->mapped[w] &= ~bit;
                    continue;
                }
                scan->idx = first + slot;
                state = xs_desc_scan_slot_locked(dev, h, first + slot, records[slot], generation,
                        true, host_first + slot, pool_generation);
                scan->idx = ~0u;
                page->accepted[w] &= ~bit;
                page->mapped[w] &= ~bit;
                if (state != XS_DESC_WATCH_RECHECK)
                {
                    memcpy(page->records[slot], records[slot], sizeof(records[0]));
                    page->accepted[w] |= bit;
                    if (state == XS_DESC_WATCH_MAPPED)
                        xs_desc_watch_map_slot(page, slot, h->entries[first + slot].gpu_va);
                }
                else if (st)
                    ++st->slots_recheck;
            }
        }
    }
    else
#endif
    {
        for (i = 0; i < n; )
        {
            UINT32 slot = start + i, word = slot / 64;
            UINT64 bit = 1ull << (slot % 64);
            enum xs_desc_watch_state state;

            if (!(slot % 64) && n - i >= 64 && page->accepted[word] == ~0ull
                    && !memcmp(records[i], page->records[slot], 64 * sizeof(records[0])))
            {
                i += 64;
                continue;
            }
            if (!(slot % 8) && n - i >= 8 && ((page->accepted[word] >> (slot % 64)) & 0xff) == 0xff
                    && !memcmp(records[i], page->records[slot], 8 * sizeof(records[0])))
            {
                i += 8;
                continue;
            }
            if (!(page->accepted[word] & bit) || memcmp(records[i], page->records[slot], sizeof(records[0])))
            {
                any_scanned = true;
                scan->idx = idx + i;
                state = xs_desc_scan_slot_locked(dev, h, idx + i, records[i], generation, true, host_first + i, pool_generation);
                scan->idx = ~0u;
                page->accepted[word] &= ~bit;
                page->mapped[word] &= ~bit;
                if (state != XS_DESC_WATCH_RECHECK)
                {
                    memcpy(page->records[slot], records[i], sizeof(records[0]));
                    page->accepted[word] |= bit;
                    if (state == XS_DESC_WATCH_MAPPED)
                        xs_desc_watch_map_slot(page, slot, h->entries[first + slot].gpu_va);
                }
            }
            ++i;
        }
    }

    /* Resource registration and page assignment use their own locks.
     * Revisit any view whose backing or host page changed during the comparison.
     * When zero slots were scanned, no lock-dropped translation occurred. */
    if (!any_scanned) return;
    remapped = false;
    if (paged)
    {
        UINT32 actual_generation;
        UINT32 actual_page = xs_desc_watch_host_page(h, xpage, false, false, &actual_generation);

        remapped = actual_page != host_page || actual_generation != pool_generation;
        if (remapped)
        {
            page->host_page = actual_page;
            page->pool_generation = actual_generation;
            memset(page->accepted, 0, sizeof(page->accepted));
            memset(page->mapped, 0, sizeof(page->mapped));
            page->va_range = (struct xs_va_range){0};
            page->va_regions.count = 0;
            if (actual_page)
            {
                for (i = 0; i < n; ++i)
                    xs_desc_sync_slot_data_locked(dev, h, idx + i, records[i], false);
            }
            return;
        }
    }
    if (!xs_desc_va_unchanged(dev, &page->va_range, &page->va_regions,
            generation, ReadAcquire64(&dev->va_index.change)))
    {
        for (i = 0; i < n; ++i)
        {
            UINT32 slot = start + i, word = slot / 64;
            UINT64 bit = 1ull << (slot % 64);

            if (page->mapped[word] & bit)
            {
                xs_desc_sync_slot_data_locked(dev, h, idx + i, records[i], false);
                page->accepted[word] &= ~bit;
            }
        }
    }
}

static void xs_desc_full_scan_heap_locked(struct xs_device *dev, struct xs_desc_heap *h)
{
    UINT32 inc = h->xbox_inc;
    UINT32 total = h->desc.NumDescriptors;
    const BYTE *base = h->shadow_cpu;
    const BYTE *end = base + (SIZE_T)total * inc;
    const BYTE *cur = base;
    MEMORY_BASIC_INFORMATION mbi;

    while (cur < end)
    {
        const BYTE *reg_end;
        if (VirtualQuery(cur, &mbi, sizeof(mbi)) != sizeof(mbi) || !mbi.RegionSize)
            break;
        reg_end = (const BYTE *)mbi.BaseAddress + mbi.RegionSize;
        if (reg_end <= cur) break;
        if (reg_end > end) reg_end = end;

        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        {
            UINT32 idx = (UINT32)(((SIZE_T)(cur - base) + inc - 1u) / inc);
            UINT32 end_idx = (UINT32)((SIZE_T)(reg_end - base) / inc);
            if (end_idx > total) end_idx = total;
            xs_desc_scan_slot_range_locked(dev, h, idx, end_idx);
        }
        cur = reg_end;
    }
}

void xs_desc_sync_heap_full(struct xs_device *dev, struct xs_desc_heap *h)
{
    if (!dev || !h || !h->shadow_cpu || !h->host_heap) return;
    xs_desc_lock_global(dev);
    xs_desc_full_scan_heap_locked(dev, h);
    xs_desc_unlock_global(dev);
}

struct xs_desc_page_scan_job
{
    struct xs_device *dev;
    struct xs_desc_heap *h;
    void *const *pages;
    ULONG_PTR count;
    UINT64 gran, base_va, end_va;
    UINT32 inc, total;
    bool skip_unmapped;
    struct xs_desc_page_scan_stats *stats;
    void (CDECL *begin_write_batch)(ID3D12Device *, struct vkd3d_descriptor_write_batch *);
    void (CDECL *end_write_batch)(struct vkd3d_descriptor_write_batch *);
    void (CDECL *set_group_batch)(ID3D12DescriptorHeap *);
    UINT32 claim_size;
    volatile LONG next_idx;
    volatile LONG worker_seq;
};

static void xs_desc_sync_page_slice(const struct xs_desc_page_scan_job *job, ULONG_PTR d0, ULONG_PTR d1,
        struct xs_desc_page_scan_stats *st)
{
    struct xs_device *dev = job->dev;
    struct xs_desc_heap *h = job->h;
    UINT32 inc = job->inc, total = job->total;
    UINT64 base_va = job->base_va, end_va = job->end_va, gran = job->gran;
    struct xs_desc_watch_scan scan = {h, ~0u}, *prev = xs_desc_current_scan;
    struct xs_stride_dirty *dirty = xs_stride_writer(h);
    bool changed = false;
    UINT32 w;
    ULONG_PTR d;

    xs_desc_current_scan = &scan;
    for (d = d0; d < d1; ++d)
    {
        UINT64 p0 = (UINT64)(ULONG_PTR)job->pages[d];
        UINT64 p1 = p0 + gran;
        UINT32 idx_s, idx_e;
        if (p1 <= base_va) continue;
        if (p0 >= end_va) break;
        idx_s = (p0 > base_va) ? (UINT32)((p0 - base_va) / inc) : 0u;
        idx_e = (p1 < end_va) ? (UINT32)((p1 - base_va + inc - 1u) / inc) : total;
        if (idx_e > total) idx_e = total;
        if (h->watch_pages && gran == 4096 && !(p0 % gran))
        {
            while (idx_s < idx_e)
            {
                UINT32 next = min(idx_e, (idx_s / XS_DESC_WATCH_SLOTS + 1) * XS_DESC_WATCH_SLOTS);
                UINT32 xpage = idx_s >> XS_DESC_PAGE_SHIFT;
                UINT32 block = idx_s / XS_DESC_WATCH_SLOTS;
                struct xs_desc_lock_guard guard;
                bool need_global;

                if (h->ring_pt && idx_s >= XS_DESC_STATIC_END && job->skip_unmapped
                        && (xpage >= XS_DESC_MAX_XBOX_PAGES
                            || !__atomic_load_n(&h->ring_pt[xpage], __ATOMIC_ACQUIRE)))
                {
                    if (st) ++st->skip_unmap;
                    idx_s = next;
                    continue;
                }
                xs_desc_lock_pages(dev, h->heap_id, xpage, xpage, &guard);
                need_global = (!guard.global && !xs_desc_find_watch_page(h, block));
                if (!need_global)
                {
                    xs_desc_scan_watch_block_locked(dev, h, idx_s, next, st, &scan);
                    xs_desc_unlock_pages(dev, &guard);
                }
                else
                {
                    /* Fast non-evicting admission: when unused watch_pages slots remain,
                     * serialize only watch_admit_lock without stopping recording threads! */
                    AcquireSRWLockExclusive(&h->watch_admit_lock);
                    if (xs_desc_find_watch_page(h, block) || h->watch_pages_used < h->watch_page_count)
                    {
                        xs_desc_scan_watch_block_locked(dev, h, idx_s, next, st, &scan);
                        ReleaseSRWLockExclusive(&h->watch_admit_lock);
                        xs_desc_unlock_pages(dev, &guard);
                    }
                    else
                    {
                        ReleaseSRWLockExclusive(&h->watch_admit_lock);
                        if (st) ++st->need_glob;
                        xs_desc_unlock_pages(dev, &guard);
                        xs_desc_lock_global(dev);
                        xs_desc_scan_watch_block_locked(dev, h, idx_s, next, st, &scan);
                        xs_desc_unlock_global(dev);
                    }
                }
                idx_s = next;
            }
        }
        else
        {
            struct xs_desc_lock_guard guard;
            xs_desc_lock_pages(dev, h->heap_id, idx_s >> XS_DESC_PAGE_SHIFT,
                    (idx_e > idx_s ? idx_e - 1u : idx_s) >> XS_DESC_PAGE_SHIFT, &guard);
            xs_desc_scan_slot_range_locked(dev, h, idx_s, idx_e);
            xs_desc_unlock_pages(dev, &guard);
        }
    }
    xs_desc_current_scan = prev;

    /* Only the page notifications are batched. The submitter holds upload_lock
     * and joins every scan worker before draining the stride buffer. Other
     * publishers can still set bits in these same words while we scan. */
    for (w = 0; w < ARRAY_SIZE(scan.dirty); ++w)
    {
        if (!scan.dirty[w]) continue;
        __atomic_fetch_or(&dirty->pages[w], scan.dirty[w], __ATOMIC_RELEASE);
        changed = true;
    }
    if (changed) __atomic_store_n(&dirty->pending, 1, __ATOMIC_RELEASE);
}

/* Two 4 KiB watch blocks make up a view heap page. When a gap in
 * the sorted list puts the two halves on opposite sides of a claim,
 * move the shared boundary past the second half. Each worker computes
 * both cuts from the same immutable list, including at the odd tail. */
static inline ULONG_PTR xs_desc_scan_cut(const struct xs_desc_page_scan_job *job, ULONG_PTR pos)
{
    const UINT32 page_bytes = XS_DESC_INC_CBV_SRV_UAV << XS_DESC_PAGE_SHIFT;
    UINT64 va;

    if (!pos || pos >= job->count) return min(pos, job->count);
    va = (ULONG_PTR)job->pages[pos];
    if (job->inc == XS_DESC_INC_CBV_SRV_UAV && (va - job->base_va) % page_bytes == job->gran
            && va - (ULONG_PTR)job->pages[pos - 1] == job->gran)
        ++pos;
    return pos;
}

static void CALLBACK xs_desc_sync_page_worker(PTP_CALLBACK_INSTANCE inst, void *ctx, PTP_WORK work)
{
    struct xs_desc_page_scan_job *job = ctx;
    struct xs_desc_page_scan_stats local = {0};
    struct vkd3d_descriptor_write_batch wb;
    struct xs_stage_watch_cache *prev_watch = xs_stage_context.watch;
    bool wb_active = false;

    if (inst)
    {
        UINT32 wid = (UINT32)(InterlockedIncrement(&job->worker_seq) - 1);
        struct xs_stage_watch_cache *w = xs_stage_watch_get_worker(job->dev, wid);
        if (w) xs_stage_context.watch = w;
    }
    if (inst && job->begin_write_batch && job->end_write_batch)
    {
        job->begin_write_batch((ID3D12Device *)job->dev->host_dev, &wb);
        wb_active = true;
    }
    if (job->set_group_batch) job->set_group_batch(job->h->host_heap);
    for (;;)
    {
        LONG first = __atomic_fetch_add(&job->next_idx, job->claim_size, __ATOMIC_RELAXED);
        ULONG_PTR d0, d1;

        if (first < 0 || (ULONG_PTR)first >= job->count) break;
        d0 = (ULONG_PTR)first;
        d1 = min(d0 + job->claim_size, job->count);
        if (job->claim_size == 2)
        {
            d0 = xs_desc_scan_cut(job, d0);
            d1 = xs_desc_scan_cut(job, d1);
            if (d0 == d1) break;
        }
        xs_desc_sync_page_slice(job, d0, d1, job->stats ? &local : NULL);
    }
    if (job->set_group_batch) job->set_group_batch(NULL);
    if (wb_active) job->end_write_batch(&wb);
    xs_stage_context.watch = prev_watch;

    /* Count locally so profiling a large dirty heap does not serialize
     * the scan workers on the same cache line for every descriptor. */
    if (job->stats)
    {
#define ADD_STAT(field) __atomic_fetch_add(&job->stats->field, local.field, __ATOMIC_RELAXED)
        ADD_STAT(skip_unmap);
        ADD_STAT(admit_empty);
        ADD_STAT(admit_new);
        ADD_STAT(remapped);
        ADD_STAT(va_miss);
        ADD_STAT(va_drop);
        ADD_STAT(slots_scanned);
        ADD_STAT(slots_diff);
        ADD_STAT(kind_tok);
        ADD_STAT(kind_cbv);
        ADD_STAT(kind_bsrv);
        ADD_STAT(kind_zero);
        ADD_STAT(kind_other);
        ADD_STAT(slots_recheck);
        ADD_STAT(need_glob);
#undef ADD_STAT
    }
}

void xs_desc_sync_heap_page_list(struct xs_device *dev, struct xs_desc_heap *h,
        void *const *pages, ULONG_PTR count, UINT64 gran)
{
    static void (CDECL *begin_write_batch)(ID3D12Device *, struct vkd3d_descriptor_write_batch *);
    static void (CDECL *end_write_batch)(struct vkd3d_descriptor_write_batch *);
    static void (CDECL *set_group_batch)(ID3D12DescriptorHeap *);
    static INIT_ONCE group_batch_init = INIT_ONCE_STATIC_INIT;
    static int s_skip_unmapped = -1, s_par_scan = -1, s_desc_timing = -1;
    struct xs_desc_page_scan_stats stats = {0};
    struct xs_desc_page_scan_job job;
    UINT32 inc, total, helpers_used = 0;
    UINT64 base_va, end_va;
    ULONG_PTR lo = 0, hi = count;
    LONG64 t0 = 0;
    BOOL pending;
    bool prof;

    if (!dev || !h || !h->shadow_cpu || !h->host_heap || !pages || !count) return;
    inc = h->xbox_inc;
    total = h->desc.NumDescriptors;
    if (!inc || !total) return;
    if (!gran) gran = 4096u;
    base_va = (UINT64)(ULONG_PTR)h->shadow_cpu;
    end_va = base_va + (UINT64)total * inc;

    if (s_skip_unmapped == -1)
    {
        const char *opt = XS_GETENV("XS_DESC_WATCH_SCAN_UNMAPPED");
        s_skip_unmapped = !(opt && !strcmp(opt, "1"));
    }
    if (s_par_scan == -1)
    {
        const char *opt = XS_GETENV("XS_DESC_PAR_SCAN");
        s_par_scan = !(opt && opt[0] == '0' && !opt[1]);
    }
    if (s_desc_timing == -1)
    {
        const char *opt = XS_GETENV("XS_DESC_TIMING");
        s_desc_timing = (opt && opt[0] == '1') ? 1 : 0;
    }
    prof = s_desc_timing && dev->in_3d_world >= 2 && !(dev->dbg_present_count % 50);
    if (InitOnceBeginInitialize(&group_batch_init, 0, &pending, NULL) && pending)
    {
        HMODULE mod = GetModuleHandleW(L"wined3d.dll");
        if (mod)
        {
            begin_write_batch = (void *)GetProcAddress(mod, "vkd3d_begin_descriptor_write_batch");
            end_write_batch = (void *)GetProcAddress(mod, "vkd3d_end_descriptor_write_batch");
            set_group_batch = (void *)GetProcAddress(mod, "vkd3d_set_descriptor_group_batch");
        }
        InitOnceComplete(&group_batch_init, 0, NULL);
    }

    /* Trim sorted page list to entries overlapping [base_va, end_va). */
    {
        ULONG_PTR l = 0, r = count;
        while (l < r)
        {
            ULONG_PTR m = l + ((r - l) >> 1);
            if ((UINT64)(ULONG_PTR)pages[m] + gran <= base_va) l = m + 1;
            else r = m;
        }
        lo = l;
        r = count;
        while (l < r)
        {
            ULONG_PTR m = l + ((r - l) >> 1);
            if ((UINT64)(ULONG_PTR)pages[m] < end_va) l = m + 1;
            else r = m;
        }
        hi = l;
    }
    if (lo >= hi) return;

    job.dev = dev;
    job.h = h;
    job.pages = pages + lo;
    job.count = hi - lo;
    job.gran = gran;
    job.base_va = base_va;
    job.end_va = end_va;
    job.inc = inc;
    job.total = total;
    job.skip_unmapped = s_skip_unmapped != 0;
    job.stats = prof ? &stats : NULL;
    job.begin_write_batch = begin_write_batch;
    job.end_write_batch = end_write_batch;
    job.set_group_batch = set_group_batch;
    job.next_idx = 0;
    job.worker_seq = 0;
    if (prof) t0 = xs_ft_now();

    if (s_par_scan && dev->desc_stripe_enabled && h->watch_pages && gran == 4096 && job.count >= 4)
    {
        struct xs_desc_page_scan_job *pjob = (struct xs_desc_page_scan_job *)dev->desc_scan_job;
        UINT32 helpers, i;

        /* Dense rewrites benefit from adjacent descriptor and metadata
         * writes. Scattered pages have uneven work and can share lock
         * stripes, so split them more finely at logical page boundaries. */
        if ((ULONG_PTR)job.pages[job.count - 1] - (ULONG_PTR)job.pages[0] == (job.count - 1) * gran)
        {
            job.claim_size = 16;
            helpers = (UINT32)min(max(job.count / 16u, 1u), 12u);
        }
        else
        {
            job.claim_size = 2;
            helpers = (UINT32)min(job.count / 4u, 12u);
        }

        if (!pjob)
        {
            pjob = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*pjob));
            dev->desc_scan_job = pjob;
        }
        if (pjob && !dev->desc_scan_work)
            dev->desc_scan_work = CreateThreadpoolWork(xs_desc_sync_page_worker, pjob, NULL);
        if (pjob && dev->desc_scan_work)
        {
            helpers_used = helpers;
            *pjob = job;
            for (i = 0; i < helpers; ++i) SubmitThreadpoolWork(dev->desc_scan_work);
            xs_desc_sync_page_worker(NULL, pjob, NULL);
            WaitForThreadpoolWorkCallbacks(dev->desc_scan_work, FALSE);
            goto done;
        }
    }
    /* Single-threaded path for small dirty sets or fallback. */
    if (set_group_batch) set_group_batch(h->host_heap);
    xs_desc_sync_page_slice(&job, 0, job.count, job.stats);
    if (set_group_batch) set_group_batch(NULL);

done:
    if (prof)
    {
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        WARN("DESC_TIMING f=%I64u hid=%u type=%u wp=%d pages=%lu helpers=%u ms=%.3f skip=%ld glob=%ld a_emp=%ld a_new=%ld remap=%ld va_m=%ld va_d=%ld scan=%ld diff=%ld rech=%ld cbv=%ld bsrv=%ld tok=%ld z=%ld oth=%ld\n",
                dev->dbg_present_count, h->heap_id, (UINT)h->desc.Type, h->watch_pages ? 1 : 0,
                (unsigned long)job.count, helpers_used, (xs_ft_now() - t0) * 1000.0 / freq.QuadPart,
                (long)stats.skip_unmap, (long)stats.need_glob, (long)stats.admit_empty, (long)stats.admit_new,
                (long)stats.remapped, (long)stats.va_miss, (long)stats.va_drop,
                (long)stats.slots_scanned, (long)stats.slots_diff, (long)stats.slots_recheck,
                (long)stats.kind_cbv, (long)stats.kind_bsrv, (long)stats.kind_tok, (long)stats.kind_zero, (long)stats.kind_other);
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

/* Every bind, copy and view creation resolves a descriptor handle to its heap, from all recording threads at once,
 * while heaps come and go rarely. The registry is therefore also published as an immutable array: lookups read the
 * current one without dev->lock. Replaced arrays are kept (they are small and few), so a lookup that still reads one
 * never touches freed memory; the heaps themselves follow the same rules as before, when a lookup used the heap it
 * found after dropping the lock. */
struct xs_desc_heap_snap
{
    struct xs_desc_heap_snap *retired;
    UINT32 count;
    struct xs_desc_heap *heaps[1];
};

/* dev->lock held */
static void desc_heap_publish_locked(struct xs_device *dev)
{
    struct xs_desc_heap_snap *s = HeapAlloc(GetProcessHeap(), 0, offsetof(struct xs_desc_heap_snap, heaps[0])
            + (SIZE_T)max(dev->desc_heap_count, 1) * sizeof(s->heaps[0]));
    if (!s)
    {
        /* no array: lookups take the locked list (the old array is left to readers still on it) */
        __atomic_store_n(&dev->desc_heap_snap, NULL, __ATOMIC_RELEASE);
        return;
    }
    s->count = dev->desc_heap_count;
    if (s->count) memcpy(s->heaps, dev->desc_heaps, s->count * sizeof(s->heaps[0]));
    s->retired = dev->desc_heap_snap;
    __atomic_store_n(&dev->desc_heap_snap, s, __ATOMIC_RELEASE);
}

/* The heaps to look through: the published array, or (none published) the live list with dev->lock taken, which
 * *locked tells the caller to release. */
static struct xs_desc_heap *const *desc_heap_list(struct xs_device *dev, UINT32 *count, bool *locked)
{
    const struct xs_desc_heap_snap *s = __atomic_load_n(&dev->desc_heap_snap, __ATOMIC_ACQUIRE);
    if (s)
    {
        *locked = false;
        *count = s->count;
        return s->heaps;
    }
    xs_dev_lock_enter(&dev->lock);
    *locked = true;
    *count = dev->desc_heap_count;
    return dev->desc_heaps;
}

static void desc_heap_register(struct xs_device *dev, struct xs_desc_heap *h)
{
    xs_dev_lock_enter(&dev->lock);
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
    {
        dev->desc_heaps[dev->desc_heap_count++] = h;
        if (h->heap_id < ARRAY_SIZE(dev->desc_heap_by_id))
            __atomic_store_n(&dev->desc_heap_by_id[h->heap_id], h, __ATOMIC_RELEASE);
        /* Reserve one submit-scan slot for the first watched view heap.
         * Its deferred writes can rely on a scan even if other heaps fill the list. */
        if (!dev->deferred_view_heap && h->shadow_watch_active && h->host_heap && h->desc.NumDescriptors
                && h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
            __atomic_store_n(&dev->deferred_view_heap, h, __ATOMIC_RELEASE);
    }
    desc_heap_publish_locked(dev);
    LeaveCriticalSection(&dev->lock);
}

static void desc_heap_unregister(struct xs_device *dev, struct xs_desc_heap *h)
{
    UINT32 i;
    xs_dev_lock_enter(&dev->lock);
    if (dev->deferred_view_heap == h)
        __atomic_store_n(&dev->deferred_view_heap, NULL, __ATOMIC_RELEASE);
    if (h->heap_id < ARRAY_SIZE(dev->desc_heap_by_id) && dev->desc_heap_by_id[h->heap_id] == h)
        __atomic_store_n(&dev->desc_heap_by_id[h->heap_id], NULL, __ATOMIC_RELEASE);
    for (i = 0; i < dev->desc_heap_count; ++i)
    {
        if (dev->desc_heaps[i] == h)
        {
            dev->desc_heaps[i] = dev->desc_heaps[--dev->desc_heap_count];
            break;
        }
    }
    desc_heap_publish_locked(dev);
    LeaveCriticalSection(&dev->lock);
}

static bool xs_ptr_is_readable(const void *ptr, SIZE_T len)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!ptr || (uintptr_t)ptr < 0x10000u || !len) return false;
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    return (SIZE_T)(((const BYTE *)mbi.BaseAddress + mbi.RegionSize) - (const BYTE *)ptr) >= len;
}

static bool xs_ptr_is_writable(void *ptr, SIZE_T len)
{
    MEMORY_BASIC_INFORMATION mbi;
    DWORD prot;
    if (!ptr || (uintptr_t)ptr < 0x10000u || !len) return false;
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    prot = mbi.Protect & 0xffu;
    if (prot != PAGE_READWRITE && prot != PAGE_WRITECOPY
            && prot != PAGE_EXECUTE_READWRITE && prot != PAGE_EXECUTE_WRITECOPY)
        return false;
    return (SIZE_T)(((const BYTE *)mbi.BaseAddress + mbi.RegionSize) - (const BYTE *)ptr) >= len;
}

static bool xs_desc_resolve_cpu_in_heap(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE handle,
        struct xs_desc_heap **heap_out, UINT32 *idx_out, D3D12_CPU_DESCRIPTOR_HANDLE *host_out)
{
    UINT64 ptr = (UINT64)handle.ptr;
    struct xs_desc_heap *const *heaps;
    UINT32 i, n;
    bool found = false, locked;

    if (!dev || !ptr) return false;

    heaps = desc_heap_list(dev, &n, &locked);
    for (i = 0; i < n; ++i)
    {
        struct xs_desc_heap *h = heaps[i];
        UINT64 base, len;
        if (h->is_detached) continue;
        base = (UINT64)(uintptr_t)h->shadow_cpu;
        len = (UINT64)h->desc.NumDescriptors * h->xbox_inc;
        if (ptr >= base && ptr < base + len)
        {
            UINT32 idx = (UINT32)((ptr - base) / h->xbox_inc);
            if (heap_out) *heap_out = h;
            if (idx_out) *idx_out = idx;
            if (host_out)
                host_out->ptr = h->host_cpu_start.ptr + (SIZE_T)xs_desc_host_index(h, idx) * h->host_inc;
            found = true;
            break;
        }
    }
    if (locked) LeaveCriticalSection(&dev->lock);
    return found;
}

bool xs_desc_resolve_cpu(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE handle,
        struct xs_desc_heap **heap_out, UINT32 *idx_out, D3D12_CPU_DESCRIPTOR_HANDLE *host_out)
{
    if (!dev || !handle.ptr) return false;
    if (xs_desc_resolve_cpu_in_heap(dev, handle, heap_out, idx_out, host_out))
        return true;

    /* Support freestanding off-heap Scarlett CPU descriptors stamped with XS_DESC_TOKEN_MAGIC */
    if (xs_ptr_is_readable((const void *)(uintptr_t)handle.ptr, sizeof(struct xs_desc_token)))
    {
        struct xs_desc_token tok;
        memcpy(&tok, (const void *)(uintptr_t)handle.ptr, sizeof(tok));
        if (tok.magic == XS_DESC_TOKEN_MAGIC)
        {
            struct xs_desc_heap *sh = find_heap_by_id(dev, tok.heap_id);
            if (sh && sh->host_heap && tok.index < sh->desc.NumDescriptors
                    && sh->entries[tok.index].gen == tok.gen)
            {
                if (sh->is_detached && sh->detached_ring && sh->detached_ring->meta)
                {
                    struct xs_detached_slot_meta *meta = &sh->detached_ring->meta[tok.index];
                    if (__atomic_load_n(&meta->flags, __ATOMIC_ACQUIRE) & XS_DET_META_EVICTED)
                    {
                        struct xs_desc_lock_guard guard;
                        UINT32 xpage = tok.index >> XS_DESC_PAGE_SHIFT;
                        xs_desc_lock_pages(dev, sh->heap_id, xpage, xpage, &guard);
                        xs_detached_touch_or_remat_locked(dev, sh, tok.index, tok.gen);
                        xs_desc_unlock_pages(dev, &guard);
                    }
                    else if (__atomic_load_n(&meta->gen, __ATOMIC_ACQUIRE) == tok.gen)
                    {
                        __atomic_store_n(&meta->fence_epoch,
                                (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE) + 1u, __ATOMIC_RELAXED);
                        __atomic_store_n(&meta->touch_ms, GetTickCount64(), __ATOMIC_RELAXED);
                    }
                }
                {
                    UINT32 host_idx = xs_desc_host_index(sh, tok.index);
                    if (heap_out) *heap_out = sh;
                    if (idx_out) *idx_out = tok.index;
                    if (host_out)
                        host_out->ptr = sh->host_cpu_start.ptr + (SIZE_T)host_idx * sh->host_inc;
                    return true;
                }
            }
        }
    }
    return false;
}

bool xs_desc_resolve_gpu(struct xs_device *dev, D3D12_GPU_DESCRIPTOR_HANDLE handle,
        struct xs_desc_heap **heap_out, UINT32 *idx_out, D3D12_GPU_DESCRIPTOR_HANDLE *host_out)
{
    UINT64 ptr = handle.ptr;
    struct xs_desc_heap *const *heaps;
    UINT32 i, n;
    bool found = false, locked;

    if (!dev || !ptr) return false;

    heaps = desc_heap_list(dev, &n, &locked);
    for (i = 0; i < n; ++i)
    {
        struct xs_desc_heap *h = heaps[i];
        UINT64 base, len;
        if (h->is_detached) continue;
        base = (UINT64)(uintptr_t)h->shadow_cpu;
        len = (UINT64)h->desc.NumDescriptors * h->xbox_inc;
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
    if (locked) LeaveCriticalSection(&dev->lock);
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
        xs_desc_lock_global(h->dev);
        desc_heap_unregister(h->dev, h);
        xs_desc_unlock_global(h->dev);
        if (h->stride_buf)
        {
            if (h->stride_vram)
            {
                if (h->stride_ptr) VirtualFree(h->stride_ptr, 0, MEM_RELEASE);
                h->stride_ptr = NULL;
            }
            else
            {
                ID3D12Resource_Unmap(h->stride_buf, 0, NULL);
            }
            ID3D12Resource_Release(h->stride_buf);
        }
        if (h->host_heap) ID3D12DescriptorHeap_Release(h->host_heap);
        if (h->shadow_cpu && !h->shadow_external)
            xs_free_desc_heap_mem(h->shadow_cpu, h->shadow_from_xmem);
        if (h->entries) HeapFree(GetProcessHeap(), 0, h->entries);
        if (h->watch_page_map)
        {
            VirtualFree(h->watch_pages, 0, MEM_RELEASE);
            HeapFree(GetProcessHeap(), 0, h->watch_page_map);
        }
        else if (h->watch_pages) HeapFree(GetProcessHeap(), 0, h->watch_pages);
        if (h->table_cache)
        {
            UINT32 i;

            for (i = 0; i < ARRAY_SIZE(h->table_cache->entries); ++i)
                if (h->table_cache->entries[i].large_mirrors)
                    HeapFree(GetProcessHeap(), 0, h->table_cache->entries[i].large_mirrors);
            HeapFree(GetProcessHeap(), 0, h->table_cache);
        }
        if (h->ring_pt) HeapFree(GetProcessHeap(), 0, h->ring_pt);
        if (h->pool_owner) HeapFree(GetProcessHeap(), 0, h->pool_owner);
        if (h->pool_touch) HeapFree(GetProcessHeap(), 0, h->pool_touch);
        if (h->pending_pages) HeapFree(GetProcessHeap(), 0, h->pending_pages);
        while (h->pending_textures)
        {
            struct xs_desc_texture_pending *pending = h->pending_textures;
            h->pending_textures = pending->next;
            InterlockedDecrement(&h->pending_tex_count);
            if (h->dev) InterlockedDecrement(&h->dev->pending_tex_total);
            xs_desc_free_texture_pending(h->dev, pending, true);
        }
        HeapFree(GetProcessHeap(), 0, h->pending_tex_bits);
        if (h->eviction) HeapFree(GetProcessHeap(), 0, h->eviction);
        if (h->null_page_src) ID3D12DescriptorHeap_Release(h->null_page_src);
        if (h->pool_touch_epoch) HeapFree(GetProcessHeap(), 0, h->pool_touch_epoch);
        if (h->pool_gen) HeapFree(GetProcessHeap(), 0, h->pool_gen);
        if (h->typed_twin_slot) HeapFree(GetProcessHeap(), 0, h->typed_twin_slot);
        if (h->typed_twin_buckets) HeapFree(GetProcessHeap(), 0, h->typed_twin_buckets);
        if (h->retired_wide_twins) HeapFree(GetProcessHeap(), 0, h->retired_wide_twins);
        if (h->typed_twins)
        {
            UINT32 range, i;

            for (range = 0; range < ARRAY_SIZE(h->twin_range); ++range)
                for (i = 1; i <= h->twin_range[range].allocated; ++i)
                {
                    UINT32 off = (range ? XS_DESC_WIDE_BASE : 0) + i;
                    if (h->typed_twins[off].view.resource) ID3D12Resource_Release(h->typed_twins[off].view.resource);
                }
            HeapFree(GetProcessHeap(), 0, h->typed_twins);
        }
        xs_priv_destroy(&h->priv);
        xs_device_release(h->dev);
        HeapFree(GetProcessHeap(), 0, h);
    }
    return ref;
}

void xs_desc_heap_release(struct xs_desc_heap *h)
{
    if (h) xs_dh_Release(h);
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


/* Device-global R32 lock for buffer_atomic_*_x2. The mutable heap set already
 * in the pipeline layout carries this slot, and the dword is queued for the
 * same zero-fill as other cleared buffers before GPU use. */
static void xs_desc_pair_lock_attach(struct xs_device *dev, struct xs_desc_heap *h)
{
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav;

    if (!dev->host_dev || !h->host_heap || !h->host_cpu_start.ptr || h->host_num_descs <= XS_DESC_PAIR_LOCK_SLOT)
        return;
    if (!dev->pair_lock_buf)
    {
        D3D12_HEAP_PROPERTIES hp;
        D3D12_RESOURCE_DESC rd;

        memset(&hp, 0, sizeof(hp));
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        memset(&rd, 0, sizeof(rd));
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 256;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&dev->pair_lock_buf))
                || !dev->pair_lock_buf)
        {
            dev->pair_lock_buf = NULL;
            return;
        }
        xs_enqueue_zero_buf(dev, dev->pair_lock_buf, rd.Width);
    }
    memset(&uav, 0, sizeof(uav));
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.FirstElement = 0;
    uav.Buffer.NumElements = 1;
    dst.ptr = h->host_cpu_start.ptr + (SIZE_T)XS_DESC_PAIR_LOCK_SLOT * h->host_inc;
    ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, dev->pair_lock_buf, NULL, &uav, dst);
}

/* XS_DIAG_TAGS (debug): device-wide CPU-readable UAV ring written by instrumented shaders */
static void xs_desc_diag_attach(struct xs_device *dev, struct xs_desc_heap *h)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    UINT words = XS_DIAG_WORDS + (XS_GETENV("XS_CAPTURE_VERTICES") ? XS_VERTEX_WORDS : 0);
    if (!dev->diag_buf)
    {
        D3D12_HEAP_PROPERTIES hp;
        D3D12_RESOURCE_DESC rd;
        memset(&hp, 0, sizeof(hp));
        hp.Type = D3D12_HEAP_TYPE_CUSTOM;
        hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
        hp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
        memset(&rd, 0, sizeof(rd));
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (UINT64)words * 4u;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&dev->diag_buf)))
        {
            ERR("XS_DIAG: failed to create diagnostic buffer\n");
            return;
        }
        if (FAILED(ID3D12Resource_Map(dev->diag_buf, 0, NULL, (void **)&dev->diag_ptr))) dev->diag_ptr = NULL;
        if (dev->diag_ptr) memset(dev->diag_ptr, 0, (SIZE_T)words * 4u);
        if (words > XS_DIAG_WORDS && dev->diag_ptr)
        {
            UINT32 *data;
            hp = (D3D12_HEAP_PROPERTIES){D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
            rd.Width = 16;
            rd.Flags = 0;
            if (SUCCEEDED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, 0, &rd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&dev->capture_switch)))
            {
                if (SUCCEEDED(ID3D12Resource_Map(dev->capture_switch, 0, NULL, (void **)&data)))
                {
                    data[0] = 1;
                    data[1] = data[2] = data[3] = 0;
                    ID3D12Resource_Unmap(dev->capture_switch, 0, NULL);
                }
                else
                {
                    ID3D12Resource_Release(dev->capture_switch);
                    dev->capture_switch = NULL;
                }
            }
        }
    }
    memset(&uav, 0, sizeof(uav));
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = words;
    dst.ptr = h->host_cpu_start.ptr + (SIZE_T)XS_DESC_DIAG_SLOT * h->host_inc;
    ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, dev->diag_buf, NULL, &uav, dst);
}

/* Inspect the guest buffer named by a probed descriptor index at present time. */
static void xs_diag_view(struct xs_desc_heap *h, UINT32 index, UINT32 offset)
{
    struct xs_desc_entry entry;
    UINT32 descriptor[4], data[8] = {0}, mirror[8] = {0};
    UINT64 ring;
    SIZE_T length = 0;
    if (index >= h->desc.NumDescriptors || !h->entries || !h->shadow_cpu) return;
    xs_desc_lock_global(h->dev);
    entry = h->entries[index];
    memcpy(descriptor, h->shadow_cpu + (SIZE_T)index * h->xbox_inc, sizeof(descriptor));
    if (!offset && entry.persistent_raw_srv && entry.res)
        xs_diag_typed_upload(entry.res, index);
    if (entry.persistent_raw_srv && entry.res && entry.res->mapped_upload_ptr
            && entry.gpu_va >= entry.res->xbox_va && entry.gpu_va - entry.res->xbox_va <= entry.res->desc.Width
            && offset <= entry.res->desc.Width - (entry.gpu_va - entry.res->xbox_va)
            && sizeof(mirror) <= entry.res->desc.Width - (entry.gpu_va - entry.res->xbox_va) - offset)
        memcpy(mirror, (BYTE *)entry.res->mapped_upload_ptr + (entry.gpu_va - entry.res->xbox_va) + offset,
                sizeof(mirror));
    xs_desc_unlock_global(h->dev);
    if (entry.gpu_va && offset <= entry.size_bytes && sizeof(data) <= entry.size_bytes - offset)
        ReadProcessMemory(GetCurrentProcess(), (void *)(UINT_PTR)(entry.gpu_va + offset), data, sizeof(data), &length);
    ring = entry.staged_host_va - h->dev->transient_gpu_va;
    if (ring < h->dev->transient_size && offset <= h->dev->transient_size - ring
            && sizeof(mirror) <= h->dev->transient_size - ring - offset)
        memcpy(mirror, h->dev->transient_ptr + ring + offset, sizeof(mirror));
    ERR("DIAG_VIEW f=%I64u index=%u gen=%u va=%#I64x size=%u res=%p staged=%#I64x/%u"
            " desc=[%x %x %x %x] at=%u bytes=%Iu data=[%x %x %x %x %x %x %x %x] mirror=[%x %x %x %x %x %x %x %x]\n",
            h->dev->dbg_present_count, index, entry.gen, entry.gpu_va, entry.size_bytes,
            entry.res, entry.staged_host_va, entry.staged_host_sz, descriptor[0], descriptor[1],
            descriptor[2], descriptor[3], offset, length, data[0], data[1], data[2], data[3],
            data[4], data[5], data[6], data[7], mirror[0], mirror[1], mirror[2], mirror[3],
            mirror[4], mirror[5], mirror[6], mirror[7]);
}

/* Print new diagnostic records: GPU-computed host index vs. the CPU mapping for the same Xbox index */
void xs_diag_dump(struct xs_device *dev)
{
    enum { WINDOW = 4096, MAXP = 64 };
    const UINT32 cap = (XS_DIAG_WORDS - 4u) / 3u;
    static UINT64 seen[MAXP * 8];
    static UINT32 nseen;
    UINT32 n, i, printed = 0, start;
    struct xs_desc_heap *h = NULL;
    if (!dev->diag_ptr) return;
    if (!dev->diag_world_frame && dev->in_3d_world >= 2)
        dev->diag_world_frame = dev->dbg_present_count + 1;
    for (i = 0; i < dev->desc_heap_count; ++i)
        if (dev->desc_heaps[i]->ring_pt) { h = dev->desc_heaps[i]; break; }
    n = *(volatile UINT32 *)dev->diag_ptr;
    if (n == dev->diag_read || !h) return;
    if (XS_GETENV("XS_DIAG_VIEW") && !(dev->dbg_present_count % 100))
    {
        UINT64 bytes = 0, large_bytes = 0;
        UINT32 count = 0, large_count = 0;
        xs_desc_lock_global(dev);
        for (i = 0; i < min(XS_DESC_RING_BASE, h->desc.NumDescriptors); ++i)
        {
            const struct xs_desc_entry *e = &h->entries[i];
            if (e->kind != XS_DESC_SRV || !e->staged_host_va || !e->is_buf_srv) continue;
            ++count;
            bytes += e->size_bytes;
            if (e->size_bytes >= 4096) { ++large_count; large_bytes += e->size_bytes; }
        }
        xs_desc_unlock_global(dev);
        ERR("DIAG_STATIC_SRV f=%I64u staged=%u/%I64u large=%u/%I64u\n",
                dev->dbg_present_count, count, bytes, large_count, large_bytes);
    }
    if (XS_GETENV("XS_DIAG_TAIL"))
    {
        /* raw newest records (no dedupe): shows how far the most recent (possibly hung) draw got */
        const char *tail_spec = XS_GETENV("XS_DIAG_TAIL");
        UINT32 tl = (UINT32)atoi(tail_spec), first_frame, last_frame, j0, j;
        UINT64 frame = dev->dbg_present_count;
        const char *view = XS_GETENV("XS_DIAG_VIEW");
        const char *view_pc = XS_GETENV("XS_DIAG_VIEW_PC");
        UINT32 pc = view_pc ? strtoul(view_pc, NULL, 0) : ~0u;
        UINT32 view_reg, offset, keys[128], used = 0, blocks = 1;
        bool inspect = view && sscanf(view, "%u+%u/%u", &view_reg, &offset, &blocks) >= 2;
        if (tl < 20) tl = 60;
        if (sscanf(tail_spec, "%*u@%u-%u", &first_frame, &last_frame) == 2)
        {
            if (strstr(tail_spec, "@+"))
                frame = dev->diag_world_frame ? frame + 1 - dev->diag_world_frame : ~0ull;
            if (frame < first_frame || frame > last_frame)
                tl = 0;
            else tl = min(tl, n - dev->diag_read);
        }
        tl = min(tl, cap);
        j0 = n > tl ? n - tl : 0;
        for (j = j0; j < n; j += 20)
        {
            char line[400]; int o = 0;
            for (i = j; i < n && i < j + 20; ++i)
            {
                const volatile UINT32 *r = dev->diag_ptr + 1 + (i % cap) * 3;
                if (inspect && r[0] == (0xd1a90000u | view_reg) && (!view_pc || r[2] == pc)
                        && used < ARRAY_SIZE(keys))
                {
                    UINT32 k, x = r[1];
                    for (k = 0; k < used && keys[k] != x; ++k) {}
                    if (k == used)
                    {
                        UINT32 b;
                        keys[used++] = x;
                        for (b = 0; b < min(blocks, 256) && b <= (UINT_MAX - offset) / 32; ++b)
                            xs_diag_view(h, x, offset + 32 * b);
                    }
                }
                o += snprintf(line + o, sizeof(line) - o, " %x:%u=%x", r[0] & 0xffffu, r[2], r[1]);
                if (o >= (int)sizeof(line) - 1) break;
            }
            ERR("DIAG_TAIL f=%I64u n=%u @%u:%s\n", dev->dbg_present_count, n, j, line);
        }
        dev->diag_read = n;
        return;
    }
    if (XS_GETENV("XS_NULL_PAGE_PROBE"))
    {
        /* One line per frame with null-page lookups: how many, how many named a slot the title had filled,
         * and the shader tags and Xbox pages involved (first few). */
        struct { UINT32 tag, page, count, filled, mapped_now; } top[6];
        UINT32 ntop = 0, total = 0, filled = 0, lost = 0, j;
        char line[400];
        int o = 0;

        start = (n - dev->diag_read > cap) ? n - cap : dev->diag_read;
        lost = start - dev->diag_read;
        for (i = start; i != n; ++i)
        {
            const volatile UINT32 *r = dev->diag_ptr + 1 + (i % cap) * 3;
            UINT32 x = r[1], tag = r[2], page;
            bool full;

            if (r[0] != XS_NULL_PAGE_MARKER || x >= h->desc.NumDescriptors) continue;
            page = x >> XS_DESC_PAGE_SHIFT;
            full = h->entries[x].kind != XS_DESC_EMPTY;
            ++total;
            filled += full;
            for (j = 0; j < ntop && (top[j].tag != tag || top[j].page != page); ++j) {}
            if (j == ntop && ntop < ARRAY_SIZE(top))
            {
                top[ntop].tag = tag;
                top[ntop].page = page;
                top[ntop].count = top[ntop].filled = 0;
                top[ntop++].mapped_now = page < XS_DESC_MAX_XBOX_PAGES ? h->ring_pt[page] : 0;
            }
            if (j < ntop)
            {
                ++top[j].count;
                top[j].filled += full;
            }
        }
        for (j = 0; j < ntop && o < (int)sizeof(line) - 64; ++j)
            o += snprintf(line + o, sizeof(line) - o, " %08x:p%u:%u/%u:now%u", top[j].tag, top[j].page,
                    top[j].filled, top[j].count, top[j].mapped_now);
        if (total)
            ERR("NULL_PAGE f=%I64u lookups=%u filled=%u lost=%u%s\n", dev->dbg_present_count, total, filled,
                    lost, line);
        dev->diag_read = n;
        return;
    }
    start = (n - dev->diag_read > WINDOW) ? n - WINDOW : dev->diag_read;
    for (i = start; i != n && printed < MAXP; ++i)
    {
        const volatile UINT32 *r = dev->diag_ptr + 1 + (i % cap) * 3;
        UINT32 tag = r[0], x = r[1], gh = r[2], ch, page, k;
        UINT64 key;
        if ((tag >> 16) == 0x100Fu)
        {
            key = ((UINT64)tag << 32) ^ gh;
            for (k = 0; k < nseen; ++k) if (seen[k] == key) break;
            if (k < nseen) continue;
            if (nseen < ARRAY_SIZE(seen)) seen[nseen++] = key;
            ERR("LOOP_BUDGET_EXHAUSTED f=%I64u shader %08x span blocks %u..%u\n", dev->dbg_present_count,
                    x, gh & 0xffffu, gh >> 16);
            printed++;
            continue;
        }
        if ((tag >> 16) == 0xD1A9u)
        {
            key = ((UINT64)tag << 32) ^ x;
            for (k = 0; k < nseen; ++k) if (seen[k] == key) break;
            if (k < nseen) continue;
            if (nseen < ARRAY_SIZE(seen)) seen[nseen++] = key;
            ERR("PROBE f=%I64u off=%u %s%u = %#x (%d)\n", dev->dbg_present_count, gh,
                    (tag & 0xffffu) >= 256u ? "v" : "s", (tag & 0xffffu) >= 256u ? (tag & 0xffffu) - 256u : tag & 0xffffu, x, (int)x);
            printed++;
            continue;
        }
        if (!tag || x >= h->desc.NumDescriptors) continue; /* in flight or garbage */
        page = x >> XS_DESC_PAGE_SHIFT;
        ch = x < XS_DESC_RING_BASE ? x : h->ring_pt[page] ? ((UINT32)h->ring_pt[page] << XS_DESC_PAGE_SHIFT) | (x & 255u) : ~1u;
        if (gh == ch && !XS_GETENV("XS_DIAG_ALL")) continue;
        key = ((UINT64)tag << 32) ^ ((UINT64)x << 8) ^ gh;
        for (k = 0; k < nseen; ++k) if (seen[k] == key) break;
        if (k < nseen) continue;
        if (nseen < ARRAY_SIZE(seen)) seen[nseen++] = key;
        ERR("DIAG_%s f=%I64u tag=%08x xbox=%u gpu_host=%u cpu_host=%u page=%u kind=%u buf=%u sz=%u fmt=%u stride=%u res=%p kind[x+508415]=%u kind[x-508415]=%u\n",
                gh == ch ? "REC" : "MISMATCH", dev->dbg_present_count, tag, x, gh, ch, page, h->entries[x].kind,
                h->entries[x].is_buf_srv, h->entries[x].size_bytes, (UINT)h->entries[x].format, h->entries[x].elem_stride, h->entries[x].res,
                x + 508415u < h->desc.NumDescriptors ? h->entries[x + 508415u].kind : 99,
                x >= 508415u ? h->entries[x - 508415u].kind : 99);
        {
            const UINT32 *dw = (const UINT32 *)(h->shadow_cpu + (SIZE_T)x * h->xbox_inc);
            ERR("  DIAG_RAW xbox=%u dw=[%08x %08x %08x %08x %08x %08x %08x %08x] va=%#I64x\n", x, dw[0], dw[1], dw[2], dw[3],
                    dw[4], dw[5], dw[6], dw[7], h->entries[x].gpu_va);
        }
        printed++;
    }
    dev->diag_read = n;
}

static void xs_desc_heap_null_fill(struct xs_device *dev, struct xs_desc_heap *h)
{
    enum { CHUNK = 4096 };
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    ID3D12DescriptorHeap *staging = NULL;
    D3D12_CPU_DESCRIPTOR_HANDLE src, dst;
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
    UINT32 i, count, total = h->host_num_descs, done;
    ULONGLONG t0 = GetTickCount64();

    memset(&hd, 0, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = min(CHUNK, total);
    if (FAILED(ID3D12Device2_CreateDescriptorHeap(dev->host_dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&staging)))
        return;
    src = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(staging);
    count = min(hd.NumDescriptors, 1u << XS_DESC_PAGE_SHIFT);
    if (h->null_page_src)
    {
        /* Seed the heap with the same objects used to clear recycled
         * pages, so the host can skip slots still holding their defaults. */
        D3D12_CPU_DESCRIPTOR_HANDLE page = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(h->null_page_src);
        ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, count, src, page, hd.Type);
    }
    else
    {
        memset(&cbv, 0, sizeof(cbv));
        if (dev->m_NullConstantBufferAddress)
        {
            /* Real zeroed 64 KiB buffer: stray constant reads return zeros instead of faulting */
            cbv.BufferLocation = dev->m_NullConstantBufferAddress;
            cbv.SizeInBytes = 65536;
        }
        for (i = 0; i < count; ++i)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE d = {src.ptr + (SIZE_T)i * h->host_inc};
            ID3D12Device2_CreateConstantBufferView(dev->host_dev, &cbv, d);
        }
    }
    while (count < hd.NumDescriptors)
    {
        UINT32 n = min(count, hd.NumDescriptors - count);

        dst.ptr = src.ptr + (SIZE_T)count * h->host_inc;
        ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, n, dst, src, hd.Type);
        count += n;
    }
    for (done = 0; done < total; done += CHUNK)
    {
        UINT32 n = (total - done < CHUNK) ? total - done : CHUNK;
        /* Stop before the pair-lock UAV and the stride-table SRV. Both sit below
         * the heap end and are published after this fill. */
        if (h->stride_buf && done <= XS_DESC_PAIR_LOCK_SLOT && XS_DESC_PAIR_LOCK_SLOT < done + n)
            n = XS_DESC_PAIR_LOCK_SLOT - done;
        else if (h->stride_buf && done <= XS_DESC_STRIDE_SLOT && XS_DESC_STRIDE_SLOT < done + n)
            n = XS_DESC_STRIDE_SLOT - done;
        dst.ptr = h->host_cpu_start.ptr + (SIZE_T)done * h->host_inc;
        if (n) ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, n, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (n < CHUNK && done + n == XS_DESC_PAIR_LOCK_SLOT)
            done = XS_DESC_PAIR_LOCK_SLOT + 1 - CHUNK;
        else if (n < CHUNK && done + n == XS_DESC_STRIDE_SLOT)
            done = XS_DESC_STRIDE_SLOT + 1 - CHUNK;
    }
    ID3D12DescriptorHeap_Release(staging);
    TRACE("null-filled %u descriptors in %I64u ms\n", total, GetTickCount64() - t0);
}

static void xs_desc_create_inline_samplers(struct xs_desc_heap *heap)
{
    unsigned int i;

    for (i = 0; i < WINE_D3D12_SCARLETT_INLINE_SAMPLER_COUNT; ++i)
    {
        const struct xs_inline_sampler *state = &xs_inline_samplers[i];
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {heap->host_cpu_start.ptr
                + (SIZE_T)(WINE_D3D12_SCARLETT_INLINE_SAMPLER_BASE + i) * heap->host_inc};
        const unsigned int compare = (state->word0 >> 12) & 7u;
        const unsigned int min_filter = (state->word2 >> 22) & 3u;
        const unsigned int mag_filter = (state->word2 >> 20) & 3u;
        const unsigned int mip_filter = (state->word2 >> 26) & 3u;
        const D3D12_FILTER_REDUCTION_TYPE reduction = compare
                ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
        int lod_bias = state->word2 & 0x3fffu;
        D3D12_SAMPLER_DESC desc = {0};
        unsigned int j;

        desc.Filter = min_filter == 3u && mag_filter == 3u ? D3D12_FILTER_ANISOTROPIC
                : D3D12_ENCODE_BASIC_FILTER(min_filter, mag_filter, mip_filter == 2u, reduction);
        desc.AddressU = xs_gfx10_sampler_address_mode(state->word0);
        desc.AddressV = xs_gfx10_sampler_address_mode(state->word0 >> 3);
        desc.AddressW = xs_gfx10_sampler_address_mode(state->word0 >> 6);
        if (lod_bias & 0x2000) lod_bias -= 0x4000;
        desc.MipLODBias = lod_bias / 256.0f;
        desc.MaxAnisotropy = 1u << ((state->word0 >> 9) & 7u);
        desc.ComparisonFunc = compare + D3D12_COMPARISON_FUNC_NEVER;
        for (j = 0; j < ARRAY_SIZE(desc.BorderColor); ++j)
            desc.BorderColor[j] = state->word3 ? 1.0f : 0.0f;
        desc.MaxLOD = 12.0f;
        ID3D12Device2_CreateSampler(heap->dev->host_dev, &desc, dst);
    }
}

static void xs_desc_alloc_entries(struct xs_desc_heap *h)
{
    SIZE_T count = max(h->desc.NumDescriptors, 1u);
    SIZE_T entry_size = sizeof(*h->entries);
    SIZE_T bitmap_size = ((count - 1) / 64 + 1) * sizeof(*h->raw_copy_slots);
    SIZE_T extra, buckets = 1;

    if (h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
    {
        struct xs_texture_index *index;
        UINT32 stripes = 1;

        if (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            stripes = min(XS_DESC_STRIPE_COUNT, ((count - 1) >> XS_DESC_PAGE_SHIFT) + 1);
        if (stripes > 1) buckets = XS_TEXTURE_HEADS_PER_LINE;
        while (buckets < count / (stripes > 1 ? stripes * 8 : 16) && buckets < 16384) buckets *= 2;
        extra = bitmap_size + sizeof(*index) + stripes * buckets * sizeof(*index->heads);
        if (count > (~(SIZE_T)0 - extra) / (entry_size + sizeof(*index->slots))) return;
        h->entries = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                count * (entry_size + sizeof(*index->slots)) + extra);
        if (!h->entries) return;
        h->raw_copy_slots = (UINT64 *)(h->entries + count);
        index = h->texture_index = (struct xs_texture_index *)((BYTE *)h->raw_copy_slots + bitmap_size);
        index->heads = (UINT32 *)(index->slots + count);
        index->stripes = stripes;
        index->mask = buckets - 1;
        return;
    }
    if (count <= ~(SIZE_T)0 / entry_size)
        h->entries = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, count * entry_size);
}

HRESULT xs_desc_heap_create(struct xs_device *dev, const D3D12_DESCRIPTOR_HEAP_DESC *desc,
        REFIID riid, void **out)
{
    struct xs_desc_heap *h;
    D3D12_DESCRIPTOR_HEAP_DESC host_desc;
    bool inline_sampler_slots;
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
    if (host_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
            && host_desc.NumDescriptors > WINE_D3D12_SCARLETT_INLINE_SAMPLER_BASE)
        host_desc.NumDescriptors = WINE_D3D12_SCARLETT_INLINE_SAMPLER_BASE;
    if (host_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && (host_desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            && host_desc.NumDescriptors > XS_DESC_HEAP_HOST_MAX)
        host_desc.NumDescriptors = XS_DESC_HEAP_HOST_MAX;
    if (host_desc.NumDescriptors == 0)
        host_desc.NumDescriptors = 1;
    h->host_num_descs = host_desc.NumDescriptors;
    inline_sampler_slots = host_desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
            && (host_desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            && xs_host_has_inline_sampler_slots(dev->host_dev);
    /* The guest sees its original heap size and indices. Literal samplers use host-only descriptors. */
    if (inline_sampler_slots) host_desc.NumDescriptors = WINE_D3D12_SCARLETT_SAMPLER_HEAP_SIZE;

    hr = ID3D12Device2_CreateDescriptorHeap(dev->host_dev, &host_desc, &IID_ID3D12DescriptorHeap, (void **)&h->host_heap);
    if (host_desc.NumDescriptors >= 4096)
        WARN("HOST_HEAP type=%u count=%u (xbox %u) flags=%#x hr=%#x\n", (UINT)host_desc.Type, host_desc.NumDescriptors,
                desc->NumDescriptors, (UINT)host_desc.Flags, (UINT)hr);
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
    /* Detect Scarlett extended placed descriptor heap: { UINT64 address; UINT64 size; } immediately after *desc */
    {
        MEMORY_BASIC_INFORMATION mbi;
        const BYTE *ext_ptr = (const BYTE *)(desc + 1);
        if (VirtualQuery(ext_ptr, &mbi, sizeof(mbi)) == sizeof(mbi)
                && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
                && (SIZE_T)(((const BYTE *)mbi.BaseAddress + mbi.RegionSize) - ext_ptr) >= 16)
        {
            UINT64 place_addr = 0, place_size = 0;
            memcpy(&place_addr, ext_ptr, 8);
            memcpy(&place_size, ext_ptr + 8, 8);
            if (place_addr >= 0x10000ull && place_addr < 0x0000800000000000ull
                    && place_size == shadow_bytes)
            {
                MEMORY_BASIC_INFORMATION pmbi;
                if (VirtualQuery((LPCVOID)(uintptr_t)place_addr, &pmbi, sizeof(pmbi)) == sizeof(pmbi)
                        && pmbi.State == MEM_COMMIT && !(pmbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
                {
                    h->shadow_cpu = (BYTE *)(uintptr_t)place_addr;
                    h->shadow_external = true;
                    h->shadow_from_xmem = false;
                    TRACE("Using placed Scarlett descriptor heap type=%u count=%u flags=%#x at %p (%#Ix bytes)\n",
                            desc->Type, desc->NumDescriptors, desc->Flags, h->shadow_cpu, shadow_bytes);
                }
            }
        }
    }
    if (!h->shadow_cpu)
        h->shadow_cpu = (BYTE *)xs_alloc_desc_heap_mem(shadow_bytes, &h->shadow_from_xmem);
    xs_desc_alloc_entries(h);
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
    if (inline_sampler_slots) xs_desc_create_inline_samplers(h);

    /* For large shader-visible CBV/SRV/UAV heaps, reserve the final slot (XS_DESC_STRIDE_SLOT)
     * as an R32_UINT SRV lookup table holding the exact byte stride of every host slot so dynamic
     * bindless MUBUF idxen instructions always compute exact StructuredBuffer/Buffer<T> byte offsets. */
    if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            && h->host_num_descs == XS_DESC_HEAP_HOST_MAX)
    {
        const char *option = XS_GETENV("XS_LOCAL_DESC_METADATA");
        const char *vram_opt = XS_GETENV("XS_VRAM_STRIDE_BUF");
        /* Default to a D3D12_HEAP_TYPE_DEFAULT device-local VRAM buffer backed
         * by a cached host RAM mirror + 4 KiB dirty-page bitmap DMA-copied on
         * submit (937 GB/s GPU reads, cached CPU reads/writes, zero WC hazards).
         * Set XS_VRAM_STRIDE_BUF=0 to fall back to system UPLOAD memory, or
         * XS_LOCAL_DESC_METADATA=1 for direct ReBAR WC mapping. */
        bool try_local = option && !strcmp(option, "1");
        bool try_vram = !try_local && (!vram_opt || strcmp(vram_opt, "0"));
        UINT32 metadata_elems = dev->create_raw_window_srv ? XS_DESC_RAW_RANGE_ELEMS : XS_DESC_STRIDE_ELEMS;
        bool local = false, vram_ok = false;
        D3D12_RESOURCE_DESC rd = {0};
        void *mapped = NULL;
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        if (xs_hw_rt_requested()) metadata_elems = XS_RT_VIEW_END;
        rd.Width = (UINT64)metadata_elems * 4ull;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        /* Lookup results feed subsequent shader resource loads. Opt-in ReBAR
         * VRAM placement via XS_LOCAL_DESC_METADATA=1; default to system UPLOAD
         * memory for coherent CPU publication. */
        if (try_vram && (((metadata_elems + 1023u) >> 10) <= ARRAY_SIZE(h->stride_dirty[0].pages) * 64u))
        {
            static const D3D12_HEAP_PROPERTIES hp_def = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
            void *cpu_mirror = VirtualAlloc(NULL, (SIZE_T)rd.Width, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (cpu_mirror)
            {
                if (SUCCEEDED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp_def,
                        D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, NULL,
                        &IID_ID3D12Resource, (void **)&h->stride_buf))
                        && h->stride_buf)
                {
                    mapped = cpu_mirror;
                    vram_ok = true;
                    h->stride_vram = true;
                    h->stride_elems = metadata_elems;
                    dev->has_vram_stride_buf = true;
                }
                else
                {
                    VirtualFree(cpu_mirror, 0, MEM_RELEASE);
                }
            }
        }
        if (!vram_ok)
            local = try_local && xs_create_shader_upload(dev, &rd, true, &h->stride_buf, &mapped);
        if (vram_ok || local || xs_create_shader_upload(dev, &rd, false, &h->stride_buf, &mapped))
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC ssrv;
            D3D12_CPU_DESCRIPTOR_HANDLE shdst;
            UINT32 si;
            h->stride_ptr = mapped;
            h->stride_elems = metadata_elems;
            WARN("Shader descriptor metadata uses %s memory (%u KiB).\n",
                    vram_ok ? "device-local VRAM (DMA-updated)" : local ? "CPU-mapped device-local" : "system",
                    (UINT)(rd.Width >> 10));
            for (si = 0; si < XS_DESC_STRIDE_SLOT; ++si)
                h->stride_ptr[si] = 4u;
            for (si = 0; si < XS_DESC_MAX_XBOX_PAGES; ++si)
                h->stride_ptr[XS_DESC_STRIDE_SLOT + si] = (si < XS_DESC_RING_PAGE0) ? si : XS_DESC_NULL_PAGE;
            for (si = 0; si <= XS_DESC_POOL_PAGES; ++si)
                h->stride_ptr[XS_DESC_REV_BASE + si] = XS_DESC_MAX_XBOX_PAGES - 1u; /* -> NULL page */
            memset(h->stride_ptr + XS_DESC_RECORDS_BASE, 0, XS_DESC_TYPED_BASE * sizeof(*h->stride_ptr));
            if (metadata_elems == XS_RT_VIEW_END)
                memset(h->stride_ptr + XS_RT_VIEW_BASE, 0, XS_RT_VIEW_COUNT * sizeof(UINT64));
            if (vram_ok)
                xs_stride_mark_dirty_range(h, 0, metadata_elems);
            h->ring_pt = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, XS_DESC_MAX_XBOX_PAGES * sizeof(*h->ring_pt));
            h->pool_owner = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, XS_DESC_POOL_PAGES * sizeof(*h->pool_owner));
            h->pool_touch = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, XS_DESC_POOL_PAGES * sizeof(*h->pool_touch));
            h->pool_touch_epoch = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, XS_DESC_POOL_PAGES * sizeof(*h->pool_touch_epoch));
            h->pool_gen = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, XS_DESC_POOL_PAGES * sizeof(*h->pool_gen));
            h->pending_pages = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, XS_DESC_POOL_PAGES * sizeof(*h->pending_pages));
            h->eviction = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*h->eviction));
            h->typed_twin_slot = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                    (XS_DESC_NULL_PAGE << XS_DESC_PAGE_SHIFT) * sizeof(*h->typed_twin_slot));
            h->typed_twins = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                    (XS_DESC_TYPED_SLOTS + 1u) * sizeof(*h->typed_twins));
            h->typed_twin_buckets = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                    XS_TYPED_TWIN_BUCKETS * sizeof(*h->typed_twin_buckets));
            if (xs_desc_wide_twin(h, XS_DESC_TYPED_SLOTS)
                    && !(h->retired_wide_twins = HeapAlloc(GetProcessHeap(), 0,
                            XS_DESC_WIDE_SLOTS * sizeof(*h->retired_wide_twins))))
            {
                xs_dh_Release(h);
                return E_OUTOFMEMORY;
            }
            if (!h->ring_pt || !h->pool_owner || !h->pool_touch || !h->pool_touch_epoch || !h->pool_gen
                    || !h->pending_pages || !h->eviction || !h->typed_twin_slot || !h->typed_twins || !h->typed_twin_buckets)
            {
                xs_dh_Release(h);
                return E_OUTOFMEMORY;
            }
            {
                D3D12_DESCRIPTOR_HEAP_DESC nd;
                memset(&nd, 0, sizeof(nd));
                nd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                nd.NumDescriptors = 1u << XS_DESC_PAGE_SHIFT;
                if (SUCCEEDED(ID3D12Device2_CreateDescriptorHeap(dev->host_dev, &nd, &IID_ID3D12DescriptorHeap,
                        (void **)&h->null_page_src)))
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE n0 = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(h->null_page_src);
                    D3D12_CONSTANT_BUFFER_VIEW_DESC ncbv;
                    HMODULE wined3d = GetModuleHandleA("wined3d.dll");
                    void (__cdecl *mark_immortal)(uintptr_t) = wined3d
                            ? (void *)GetProcAddress(wined3d, "vkd3d_mark_descriptor_immortal") : NULL;
                    UINT32 done = 1;
                    memset(&ncbv, 0, sizeof(ncbv));
                    if (dev->m_NullConstantBufferAddress) { ncbv.BufferLocation = dev->m_NullConstantBufferAddress; ncbv.SizeInBytes = 65536; }
                    /* Share one immortal null CBV across all 256 slots so CopyDescriptorsSimple hits
                     * vkd3d's shared-group fast path with zero atomic refcount contention across threads. */
                    ID3D12Device2_CreateConstantBufferView(dev->host_dev, &ncbv, n0);
                    if (mark_immortal) mark_immortal(n0.ptr);
                    while (done < nd.NumDescriptors)
                    {
                        UINT32 n = min(done, nd.NumDescriptors - done);
                        D3D12_CPU_DESCRIPTOR_HANDLE d = { n0.ptr + (SIZE_T)done * h->host_inc };
                        ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, n, d, n0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        done += n;
                    }
                }
            }
            InitializeSRWLock(&h->page_lock);
            memset(&ssrv, 0, sizeof(ssrv));
            ssrv.Format = DXGI_FORMAT_R32_UINT;
            ssrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            ssrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            ssrv.Buffer.FirstElement = 0;
            ssrv.Buffer.NumElements = metadata_elems;
            shdst.ptr = h->host_cpu_start.ptr + (SIZE_T)XS_DESC_STRIDE_SLOT * h->host_inc;
            if (!dev->create_ssbo_srv || !dev->create_ssbo_srv(dev->host_dev0, h->stride_buf,
                    0, (UINT64)metadata_elems * 4ull, shdst))
                ID3D12Device2_CreateShaderResourceView(dev->host_dev, h->stride_buf, &ssrv, shdst);
        }
    }

    /* Robustness: Vulkan leaves unwritten descriptor slots undefined; an access through one faults
     * (Xid 31, e.g. constant-cache reads at small VAs). Prefill shader-visible CBV/SRV/UAV heaps with
     * null CBVs so stray reads return zeros, like vkd3d-proton's null-initialised heaps. */
    if (h->host_heap && h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && h->host_num_descs)
        xs_desc_heap_null_fill(dev, h);
    /* After the null fill, same as the raw-metadata and diag views. The fill
     * skips this slot; attaching first would let that copy replace the UAV. */
    if (h->stride_buf)
        xs_desc_pair_lock_attach(dev, h);
    if (h->stride_buf && dev->create_raw_metadata_view)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {h->host_cpu_start.ptr + (SIZE_T)XS_DESC_RAW_METADATA_SLOT * h->host_inc};

        h->raw_metadata_view = dev->create_raw_metadata_view(dev->host_dev0, h->stride_buf, 0,
                XS_DESC_RAW_RANGE_ELEMS * sizeof(UINT32), dst);
    }
    if (h->ring_pt && (XS_GETENV("XS_DIAG_TAGS") || XS_GETENV("XS_NULL_PAGE_PROBE")
            || XS_GETENV("XS_CAPTURE_VERTICES") || xs_rt_stats()))
        xs_desc_diag_attach(dev, h);

    if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && desc->NumDescriptors
            && (!h->ring_pt || h->pool_gen))
    {
        SIZE_T pages = ((desc->NumDescriptors - 1) >> XS_DESC_PAGE_SHIFT) + 1;
        SIZE_T max_records = min(desc->NumDescriptors, XS_DESC_MAX_SYNC_SLOTS) * h->xbox_inc;
        SIZE_T words = h->ring_pt ? ((SIZE_T)desc->NumDescriptors - XS_DESC_RING_BASE + 63) / 64 : 0;

        h->table_cache = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                sizeof(*h->table_cache) + pages * sizeof(h->table_cache->epochs[0])
                + words * sizeof(UINT64) + ARRAY_SIZE(h->table_cache->entries) * max_records);
        if (h->table_cache)
        {
            UINT64 *published = (UINT64 *)&h->table_cache->epochs[pages];
            BYTE *records = (BYTE *)(published + words);
            UINT32 i;

            if (words) h->table_cache->published_slots = published;
            for (i = 0; i < ARRAY_SIZE(h->table_cache->entries); ++i)
                h->table_cache->entries[i].records = records + i * max_records;
        }
    }
    xs_try_enable_heap_write_watch(h, shadow_bytes);
    desc_heap_register(dev, h);
    *out = h;
    return S_OK;
}

/* ============================================================================
 * Internal Detached CPU Descriptor Heaps (for off-heap Scarlett descriptors)
 * ============================================================================ */

static struct xs_desc_heap *xs_alloc_detached_heap(struct xs_device *dev, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT capacity)
{
    struct xs_desc_heap *h;
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    SIZE_T shadow_bytes;
    HRESULT hr;

    h = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*h));
    if (!h) return NULL;

    memset(&hd, 0, sizeof(hd));
    hd.Type = type;
    hd.NumDescriptors = capacity;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

    h->hdr.m_pFunction = g_xs_desc_heap_vtbl;
    h->hdr.m_RefCount = 1;
    xs_priv_init(&h->priv);
    h->dev = dev; /* Device-owned: intentionally does NOT addref dev to avoid cycle */
    h->desc = hd;
    h->heap_id = (UINT32)InterlockedIncrement(&g_next_heap_id);
    h->host_num_descs = hd.NumDescriptors;
    h->xbox_inc = xbox_inc_for_type(type);
    h->host_inc = ID3D12Device2_GetDescriptorHandleIncrementSize(dev->host_dev, type);
    h->is_detached = true;

    hr = ID3D12Device2_CreateDescriptorHeap(dev->host_dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&h->host_heap);
    if (FAILED(hr) || !h->host_heap)
    {
        WARN("Failed to create detached host heap type=%u count=%u hr=%#x\n", type, hd.NumDescriptors, (unsigned)hr);
        xs_priv_destroy(&h->priv);
        HeapFree(GetProcessHeap(), 0, h);
        return NULL;
    }

    h->host_cpu_start = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(h->host_heap);
    shadow_bytes = (SIZE_T)hd.NumDescriptors * h->xbox_inc;
    h->shadow_cpu = (BYTE *)VirtualAlloc(NULL, shadow_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    xs_desc_alloc_entries(h);
    if (!h->shadow_cpu || !h->entries)
    {
        if (h->shadow_cpu) VirtualFree(h->shadow_cpu, 0, MEM_RELEASE);
        if (h->entries) HeapFree(GetProcessHeap(), 0, h->entries);
        ID3D12DescriptorHeap_Release(h->host_heap);
        xs_priv_destroy(&h->priv);
        HeapFree(GetProcessHeap(), 0, h);
        return NULL;
    }

    desc_heap_register(dev, h);
    TRACE("Created detached CPU descriptor heap type=%u id=%u count=%u\n", type, h->heap_id, hd.NumDescriptors);
    return h;
}

static struct xs_desc_heap *xs_desc_get_detached_heap(struct xs_device *dev, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    static const UINT32 capacities[] = {524288, 2048, 4096, 1024};
    struct xs_desc_heap *h;
    if (!dev || (UINT)type >= ARRAY_SIZE(capacities)) return NULL;
    if ((h = __atomic_load_n(&dev->detached_heaps[type], __ATOMIC_ACQUIRE))) return h;
    xs_dev_lock_enter(&dev->lock);
    if (!(h = dev->detached_heaps[type]))
    {
        h = xs_alloc_detached_heap(dev, type, capacities[type]);
        if (h && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        {
            UINT32 i, n = h->desc.NumDescriptors;
            struct xs_detached_ring *ring;

            if ((ring = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                    sizeof(*ring) + (SIZE_T)(n + 1) * sizeof(*ring->nodes))))
            {
                ring->head = 1;
                ring->tail = n;
                for (i = 1; i <= n; ++i)
                {
                    ring->nodes[i].prev = i - 1;
                    ring->nodes[i].next = i == n ? 0 : i + 1;
                }
                ring->active_slots = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                        (((SIZE_T)n + 63u) / 64u) * sizeof(*ring->active_slots));
                ring->meta = (struct xs_detached_slot_meta *)VirtualAlloc(NULL,
                        (SIZE_T)n * sizeof(*ring->meta), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                if (!ring->active_slots || !ring->meta)
                {
                    if (ring->active_slots) HeapFree(GetProcessHeap(), 0, ring->active_slots);
                    if (ring->meta) VirtualFree(ring->meta, 0, MEM_RELEASE);
                    ring->active_slots = NULL;
                    ring->meta = NULL;
                }
                h->detached_ring = ring;
            }
        }
        __atomic_store_n(&dev->detached_heaps[type], h, __ATOMIC_RELEASE);
    }
    LeaveCriticalSection(&dev->lock);
    return h;
}

struct xs_texture_view
{
    struct xs_texture_view *next;
    struct xs_desc_heap *heap;
    UINT32 index;
    union
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
    } desc;
    UINT64 va;
    bool writable, default_view;
};

struct xs_texture_view_page
{
    struct xs_texture_view_page *next;
    struct xs_desc_heap *heap;
    struct xs_texture_view views[4096];
};

#define XS_RAW_SRV_SNAPSHOTS 256

struct xs_raw_srv_snapshot
{
    struct xs_resource *resource;
    ID3D12Resource *host;
    D3D12_SHADER_RESOURCE_VIEW_DESC view;
    struct xs_desc_token token;
    UINT32 ticket;
};

/* The detached ring owns the snapshot. Its generation must still match
 * before we copy its host view to another scratch descriptor. */
static struct xs_raw_srv_snapshot *xs_raw_srv_snapshot_slot(struct xs_desc_heap *heap,
        struct xs_resource *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *view, bool create)
{
    UINT32 key = (UINT_PTR)res >> 6;

    key ^= view->Format + 7u * view->Texture2DArray.FirstArraySlice + 19u * view->Texture2D.MostDetailedMip;
    if (create && !heap->raw_srv_snapshots)
        heap->raw_srv_snapshots = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                XS_RAW_SRV_SNAPSHOTS * sizeof(*heap->raw_srv_snapshots));
    return heap->raw_srv_snapshots ? &heap->raw_srv_snapshots[key % XS_RAW_SRV_SNAPSHOTS] : NULL;
}

static bool xs_raw_srv_snapshot_reuse(const struct xs_raw_srv_snapshot *snapshot, const struct xs_desc_heap *heap,
        const struct xs_resource *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *view)
{
    const struct xs_desc_entry *entry;
    struct xs_detached_ring *ring = heap->detached_ring;
    UINT32 index;
    bool reused;

    if (snapshot->resource != res || snapshot->host != res->host_res || memcmp(&snapshot->view, view, sizeof(*view)))
        return false;
    entry = &heap->entries[snapshot->token.index];
    if (entry->gen != snapshot->token.gen || entry->res != res || !entry->raw_copy || entry->kind != XS_DESC_SRV
            || entry->is_buf_srv) return false;

    index = snapshot->token.index + 1;
    AcquireSRWLockExclusive(&ring->lock);
    reused = ring->nodes[index].ticket == snapshot->ticket;
    /* A reused token receives the same protection from recycling as a
     * freshly allocated one. Its numeric slot stays fixed. */
    if (reused) xs_detached_move_tail(ring, index);
    ReleaseSRWLockExclusive(&ring->lock);
    if (reused && ring->meta && heap->dev)
    {
        struct xs_detached_slot_meta *meta = &ring->meta[snapshot->token.index];
        if (__atomic_load_n(&meta->gen, __ATOMIC_ACQUIRE) == snapshot->token.gen)
        {
            __atomic_store_n(&meta->fence_epoch,
                    (UINT64)__atomic_load_n(&heap->dev->submit_epoch, __ATOMIC_ACQUIRE) + 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&meta->touch_ms, GetTickCount64(), __ATOMIC_RELAXED);
        }
    }
    return reused;
}

static bool xs_texture_view_matches(const struct xs_texture_view *view, const void *desc, bool writable, UINT64 va)
{
    return view->writable == writable && view->va == va && view->default_view == !desc
            && (!desc || !memcmp(desc, &view->desc, writable ? sizeof(view->desc.uav) : sizeof(view->desc.srv)));
}

/* Guest copies carry a view by value. Neither a later API write to the source
 * nor scanning an inline descriptor over it can change an earlier copy. */
static struct xs_texture_view *xs_texture_view_locked(struct xs_resource *res,
        const void *desc, bool writable, UINT64 va, struct xs_desc_heap *src, UINT32 idx)
{
    struct xs_device *dev = src->dev;
    struct xs_texture_view **views = res ? &res->texture_views : &dev->null_texture_views;
    struct xs_texture_view *v;
    struct xs_texture_view_page *p;
    struct xs_desc_entry *entry;
    struct xs_desc_token tok;
    D3D12_CPU_DESCRIPTOR_HANDLE dst, from;
    UINT32 i, gen;
    for (v = *views; v; v = v->next)
        if (xs_texture_view_matches(v, desc, writable, va))
            return v;
    if (!dev->free_texture_views)
    {
        p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*p));
        if (!p) return NULL;
        if (!(p->heap = xs_alloc_detached_heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ARRAY_SIZE(p->views))))
        {
            HeapFree(GetProcessHeap(), 0, p);
            return NULL;
        }
        p->heap->immutable_views = true;
        p->next = dev->texture_view_pages;
        for (i = 0; i < ARRAY_SIZE(p->views); ++i)
        {
            p->views[i].heap = p->heap;
            p->views[i].index = i;
            p->views[i].next = dev->free_texture_views;
            dev->free_texture_views = &p->views[i];
        }
        __atomic_store_n(&dev->texture_view_pages, p, __ATOMIC_RELEASE);
    }
    v = dev->free_texture_views;
    dev->free_texture_views = v->next;
    v->next = *views;
    v->writable = writable;
    v->va = va;
    v->default_view = !desc;
    if (desc) memcpy(&v->desc, desc, writable ? sizeof(v->desc.uav) : sizeof(v->desc.srv));
    entry = &v->heap->entries[v->index];
    /* A stale token may be scanned while this slot is being recycled.
     * Never expose the source generation, even transiently. */
    gen = entry->gen + 1;
    memcpy(entry, &src->entries[idx], offsetof(struct xs_desc_entry, gen));
    memcpy(&entry->mirrored_src_heap_id, &src->entries[idx].mirrored_src_heap_id,
            sizeof(*entry) - offsetof(struct xs_desc_entry, mirrored_src_heap_id));
    xs_desc_track_sweep_slot(v->heap, v->index);
    dst.ptr = v->heap->host_cpu_start.ptr + (SIZE_T)v->index * v->heap->host_inc;
    from.ptr = src->host_cpu_start.ptr + (SIZE_T)xs_desc_host_index(src, idx) * src->host_inc;
    ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, 1, dst, from, src->desc.Type);
    tok.magic = XS_DESC_TOKEN_MAGIC;
    tok.heap_id = entry->mirrored_src_heap_id = v->heap->heap_id;
    tok.index = entry->mirrored_src_idx = v->index;
    tok.gen = entry->mirrored_src_gen = gen ? gen : 1;
    memcpy(v->heap->shadow_cpu + (SIZE_T)v->index * v->heap->xbox_inc, &tok, sizeof(tok));
    __atomic_store_n(&entry->gen, tok.gen, __ATOMIC_RELEASE);
    __atomic_store_n(views, v, __ATOMIC_RELEASE);
    return v;
}

static const struct xs_desc_token *xs_texture_token(struct xs_desc_heap *src, UINT32 idx,
        struct xs_resource *res, const void *desc, bool writable)
{
    struct xs_device *dev = src->dev;
    struct xs_texture_view *v;
    UINT64 va = writable ? src->entries[idx].gpu_va : 0;

    AcquireSRWLockShared(&dev->texture_view_lock);
    for (v = res ? res->texture_views : dev->null_texture_views; v; v = v->next)
        if (xs_texture_view_matches(v, desc, writable, va))
            break;
    ReleaseSRWLockShared(&dev->texture_view_lock);
    if (!v)
    {
        AcquireSRWLockExclusive(&dev->texture_view_lock);
        v = xs_texture_view_locked(res, desc, writable, va, src, idx);
        ReleaseSRWLockExclusive(&dev->texture_view_lock);
    }
    return v ? (const struct xs_desc_token *)(v->heap->shadow_cpu + (SIZE_T)v->index * v->heap->xbox_inc) : NULL;
}

static ID3D12Resource *xs_get_null_uav_buf(struct xs_device *dev)
{
    ID3D12Resource *buf = __atomic_load_n(&dev->null_uav_buf, __ATOMIC_ACQUIRE);

    if (!buf && dev->host_dev)
    {
        D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 256,
                .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ID3D12Resource *created = NULL;

        if (SUCCEEDED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE,
                &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&created)) && created)
        {
            ID3D12Resource *prev = InterlockedCompareExchangePointer((void *volatile *)&dev->null_uav_buf, created, NULL);
            if (prev)
            {
                ID3D12Resource_Release(created);
                buf = prev;
            }
            else
                buf = created;
        }
    }
    return buf;
}

static void xs_write_null_host_descriptor(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE dst,
        const struct xs_desc_entry *entry)
{
    const struct xs_resource *r = entry->res ? entry->res : entry->explicit_owner;
    bool is_buf = entry->is_buf_srv || (r && r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);

    if (entry->kind == XS_DESC_SRV)
    {
        if (is_buf)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC null_srv = {0};
            null_srv.Format = DXGI_FORMAT_R32_TYPELESS;
            null_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            null_srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            null_srv.Buffer.NumElements = 1;
            if (!dev->create_ssbo_srv || !dev->create_ssbo_srv(dev->host_dev0, NULL, 0, 0, dst))
                ID3D12Device2_CreateShaderResourceView(dev->host_dev, NULL, &null_srv, dst);
        }
        else
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC null_srv = {0};
            null_srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            null_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            null_srv.Texture2D.MipLevels = 1;
            ID3D12Device2_CreateShaderResourceView(dev->host_dev, NULL, &null_srv, dst);
        }
        return;
    }
    if (entry->kind == XS_DESC_UAV)
    {
        if (is_buf)
        {
            ID3D12Resource *null_buf = xs_get_null_uav_buf(dev);
            D3D12_UNORDERED_ACCESS_VIEW_DESC null_uav = {0};
            null_uav.Format = DXGI_FORMAT_R32_TYPELESS;
            null_uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            null_uav.Buffer.NumElements = 1;
            null_uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            if (null_buf)
            {
                if (!dev->create_ssbo_uav || !dev->create_ssbo_uav(dev->host_dev0, null_buf, 0, 256, dst))
                    ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, null_buf, NULL, &null_uav, dst);
            }
            else if (!dev->create_ssbo_uav || !dev->create_ssbo_uav(dev->host_dev0, NULL, 0, 0, dst))
                ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, NULL, NULL, &null_uav, dst);
        }
        else
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC null_uav = {0};
            null_uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            null_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, NULL, NULL, &null_uav, dst);
        }
        return;
    }
    ID3D12Device2_CreateConstantBufferView(dev->host_dev, NULL, dst);
}

/* Clearing just the immutable source is insufficient. A bindless access
 * need never bind the table again, and the watched bytes may be unchanged.
 * The global descriptor lock excludes publishers and heap destruction.
 * Page allocation also runs outside that lock, so pin the current mapping
 * without ever faulting an evicted guest page back into the host heap. */
static void xs_revoke_texture_copies(struct xs_resource *res)
{
    struct xs_device *dev = res->dev;
    struct xs_desc_heap *const *heaps;
    UINT32 i, count, visible = 0, unmapped = 0;
    bool locked;

    heaps = desc_heap_list(dev, &count, &locked);
    for (i = 0; i < count; ++i)
    {
        struct xs_desc_heap *h = heaps[i];
        struct xs_texture_index *index = h->texture_index;
        UINT32 stripe, bucket;

        if (!index || h->immutable_views) continue;
        bucket = xs_texture_bucket(index, res);
        for (stripe = 0; stripe < index->stripes; ++stripe, bucket += XS_TEXTURE_HEADS_PER_LINE)
        {
            UINT32 *link = &index->heads[bucket - 1];
            UINT32 steps = 0, max_steps = h->desc.NumDescriptors;

            while (*link)
            {
                UINT32 idx = *link - 1, host_idx = idx, page = 0, generation;
                struct xs_desc_entry *entry;
                struct xs_texture_link *slot;
                bool was_inline_buf, host_mapped;

                if (++steps > max_steps || idx >= h->desc.NumDescriptors)
                {
                    ERR("TEXTURE_INDEX_CYCLE heap=%u stripe=%u bucket=%u idx=%u steps=%u\n",
                            h->heap_id, stripe, bucket, idx, steps);
                    *link = 0;
                    break;
                }
                entry = &h->entries[idx];
                slot = &index->slots[idx];

                if (entry->explicit_owner != res)
                {
                    link = &slot->next;
                    continue;
                }
                was_inline_buf = !entry->mirrored_src_heap_id && (entry->is_buf_srv || entry->kind == XS_DESC_CBV);
                xs_unlink_texture_slot(index, slot);
                xs_desc_drop_texture_pending(dev, h, idx);
                xs_desc_invalidate_table_slot(h, idx);
                if (h->ring_pt && idx >= XS_DESC_RING_BASE)
                {
                    page = xs_desc_watch_host_page(h, idx >> XS_DESC_PAGE_SHIFT, false, true, &generation);
                    host_idx = page ? (page << XS_DESC_PAGE_SHIFT) | (idx & ((1u << XS_DESC_PAGE_SHIFT) - 1)) : ~0u;
                }
                else
                    host_idx = xs_desc_host_index(h, idx);
                host_mapped = host_idx < h->host_num_descs
                        && (h->ring_pt || host_idx == idx || entry->staged_host_idx == host_idx);
                if (host_mapped)
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE dst = {h->host_cpu_start.ptr + (SIZE_T)host_idx * h->host_inc};

                    xs_write_null_host_descriptor(dev, dst, entry);
                    if (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) ++visible;
                }
                else ++unmapped;
                /* Keep guest memory untouched. A newer token there must still
                 * publish, and a byte copy of the retired generation must fail.
                 * For inline V#/CBV buffer descriptors, touch the page in place so
                 * write-watch re-evaluates any replacement resource at that VA. */
                *entry = (struct xs_desc_entry){.gen = entry->gen + 1 ? entry->gen + 1 : 1};
                xs_desc_set_slot_meta(h, idx, host_mapped ? host_idx : ~0u, 0, 0);
                if (was_inline_buf && host_mapped && h->shadow_cpu
                        && (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
                    InterlockedOr((LONG *)(h->shadow_cpu + (SIZE_T)idx * h->xbox_inc), 0);
                if (page >= XS_DESC_RING_PAGE0)
                {
                    AcquireSRWLockExclusive(&h->page_lock);
                    xs_desc_pool_unpin(h, page - XS_DESC_RING_PAGE0);
                    ReleaseSRWLockExclusive(&h->page_lock);
                }
            }
        }
    }
    if (locked) LeaveCriticalSection(&dev->lock);
    if (visible) InterlockedAdd(&dev->retired_texture_slots, visible);
    if (unmapped) InterlockedAdd(&dev->retired_texture_unmapped, unmapped);
}

/* Called with all descriptor stripes held, before the resource can be retired. */
void xs_release_texture_views_locked(struct xs_resource *res)
{
    struct xs_device *dev = res->dev;
    struct xs_texture_view *v;

    if (res->texture_views) InterlockedIncrement64(&dev->texture_view_epoch);
    if (!res->is_raw_placed)
        xs_revoke_texture_copies(res);
    AcquireSRWLockExclusive(&dev->texture_view_lock);
    while ((v = res->texture_views))
    {
        struct xs_desc_entry *entry = &v->heap->entries[v->index];
        D3D12_CPU_DESCRIPTOR_HANDLE dst = {v->heap->host_cpu_start.ptr + (SIZE_T)v->index * v->heap->host_inc};
        UINT32 gen = entry->gen;
        xs_write_null_host_descriptor(dev, dst, entry);
        memset(entry, 0, sizeof(*entry));
        entry->gen = gen + 1 ? gen + 1 : 1;
        xs_desc_track_sweep_slot(v->heap, v->index);
        res->texture_views = v->next;
        v->next = dev->free_texture_views;
        dev->free_texture_views = v;
    }
    ReleaseSRWLockExclusive(&dev->texture_view_lock);
}

void xs_device_release_detached_heaps(struct xs_device *dev)
{
    UINT t;
    if (!dev) return;
    for (t = 0; t < 4u || dev->texture_view_pages; ++t)
    {
        struct xs_desc_heap *h;
        if (t < 4u)
        {
            h = dev->detached_heaps[t];
            dev->detached_heaps[t] = NULL;
        }
        else
        {
            struct xs_texture_view_page *p = dev->texture_view_pages;
            dev->texture_view_pages = p->next;
            h = p->heap;
            HeapFree(GetProcessHeap(), 0, p);
        }
        if (!h) continue;
        desc_heap_unregister(dev, h);
        if (h->host_heap) ID3D12DescriptorHeap_Release(h->host_heap);
        if (h->shadow_cpu) VirtualFree(h->shadow_cpu, 0, MEM_RELEASE);
        if (h->entries) HeapFree(GetProcessHeap(), 0, h->entries);
        if (h->raw_srv_snapshots) HeapFree(GetProcessHeap(), 0, h->raw_srv_snapshots);
        if (h->detached_ring)
        {
            if (h->detached_ring->active_slots) HeapFree(GetProcessHeap(), 0, h->detached_ring->active_slots);
            if (h->detached_ring->meta) VirtualFree(h->detached_ring->meta, 0, MEM_RELEASE);
            HeapFree(GetProcessHeap(), 0, h->detached_ring);
        }
        xs_priv_destroy(&h->priv);
        HeapFree(GetProcessHeap(), 0, h);
    }
}

static bool xs_desc_resolve_or_alloc_cpu(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE dst,
        D3D12_DESCRIPTOR_HEAP_TYPE type, struct xs_desc_heap **heap_out, UINT32 *idx_out,
        D3D12_CPU_DESCRIPTOR_HANDLE *host_out, BYTE **detached_ptr_out)
{
    struct xs_desc_heap *dh;
    UINT32 slot, ticket;
    SIZE_T need_bytes;

    *detached_ptr_out = NULL;
    if (!dev || !dst.ptr) return false;
    if (xs_desc_resolve_cpu_in_heap(dev, dst, heap_out, idx_out, host_out))
        return true;

    need_bytes = (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) ? 32u : sizeof(struct xs_desc_token);
    if (!xs_ptr_is_writable((void *)(uintptr_t)dst.ptr, need_bytes))
        return false;

    dh = xs_desc_get_detached_heap(dev, type);
    if (!dh) return false;

    /* Always allocate a fresh ring slot so any previously memcpy'd copy in a shader-visible heap stays valid */
    slot = xs_detached_reserve(dh, &ticket);
    *heap_out = dh;
    *idx_out = slot;
    host_out->ptr = dh->host_cpu_start.ptr + (SIZE_T)slot * dh->host_inc;
    *detached_ptr_out = (BYTE *)(uintptr_t)dst.ptr;
    return true;
}

static bool xs_reuse_texture_srv(struct xs_device *dev, struct xs_resource *res,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_texture_view *view;
    struct xs_desc_heap *heap;
    unsigned int i;
    UINT32 index;
    BYTE *data = (BYTE *)dst.ptr;

    /* A caller-owned texture keeps these entries alive. Writers only prepend
     * fully initialized views. Bound the speculative walk for uncommon views. */
    view = __atomic_load_n(&res->texture_views, __ATOMIC_ACQUIRE);
    for (i = 0; i < 8 && view; ++i, view = view->next)
        if (xs_texture_view_matches(view, desc, false, 0)) break;
    if (i == 8 || !view) return false;

    if (xs_desc_resolve_cpu_in_heap(dev, dst, &heap, &index, NULL))
    {
        if (heap != __atomic_load_n(&dev->deferred_view_heap, __ATOMIC_ACQUIRE)
                || data != heap->shadow_cpu + (SIZE_T)index * heap->xbox_inc
                || (index >= xs_desc_identity_slots(heap)
                    && (!heap->ring_pt || (index >> XS_DESC_PAGE_SHIFT) >= XS_DESC_MAX_XBOX_PAGES
                        || !__atomic_load_n(&heap->ring_pt[index >> XS_DESC_PAGE_SHIFT], __ATOMIC_ACQUIRE))))
            return false;
    }
    else if (!xs_ptr_is_writable(data, XS_DESC_INC_CBV_SRV_UAV))
        return false;

    /* The watched heap publishes these bytes at table bind or submit, just
     * as when the guest copies the immutable descriptor into the slot. */
    memcpy(data, view->heap->shadow_cpu + (SIZE_T)view->index * view->heap->xbox_inc, sizeof(struct xs_desc_token));
    memset(data + sizeof(struct xs_desc_token), 0, XS_DESC_INC_CBV_SRV_UAV - sizeof(struct xs_desc_token));
    return true;
}

/* ============================================================================
 * View Creation & Descriptor Copy Bridging
 * ============================================================================ */

static void xs_write_buffer_view(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE dst, const UINT32 words[4])
{
    struct xs_desc_heap *h;
    BYTE *slot;
    UINT32 idx;
    if (!dev || !dst.ptr) return;
    if (!xs_desc_resolve_cpu_in_heap(dev, dst, &h, &idx, NULL))
    {
        if (xs_ptr_is_writable((void *)dst.ptr, 16))
            memcpy((void *)dst.ptr, words, 16);
        return;
    }
    if (h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return;
    slot = h->shadow_cpu + (SIZE_T)idx * h->xbox_inc;
    if ((UINT_PTR)dst.ptr - (UINT_PTR)slot > h->xbox_inc - 16)
        return;
    if ((UINT_PTR)slot == dst.ptr && idx < xs_desc_identity_slots(h)
            && __atomic_load_n(&dev->deferred_view_heap, __ATOMIC_ACQUIRE) == h)
    {
        /* The guest can already write these inline records itself. Table
         * binds and the reserved submit scan publish the resulting view. */
        memcpy(slot, words, 16);
        return;
    }
    {
        struct xs_desc_lock_guard guard;
        UINT32 xpage = idx >> XS_DESC_PAGE_SHIFT;
        xs_desc_lock_pages(dev, h->heap_id, xpage, xpage, &guard);
        memcpy((void *)dst.ptr, words, 16);
        if (dst.ptr == (UINT_PTR)slot)
        {
            if (!++h->entries[idx].gen) ++h->entries[idx].gen;
            xs_desc_sync_slot_locked(dev, h, idx, true);
        }
        xs_desc_unlock_pages(dev, &guard);
    }
}

void xs_desc_create_cbv(struct xs_device *dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    UINT64 va;
    UINT32 words[4];
    if (!dev) return;
    va = desc ? desc->BufferLocation : dev->m_NullConstantBufferAddress;
    words[0] = va;
    words[1] = (UINT32)(va >> 32) + (16u << 16);
    words[2] = desc ? ((UINT64)desc->SizeInBytes + 15u) / 16u : 1u;
    words[3] = 0x2403cu;
    xs_write_buffer_view(dev, dst, words);
}

static INIT_ONCE texture_srv_once = INIT_ONCE_STATIC_INIT;
static void *(CDECL *prepare_texture_srv)(ID3D12Device *, ID3D12Resource *, const D3D12_SHADER_RESOURCE_VIEW_DESC *);
static void (CDECL *publish_texture_srv)(ID3D12Device *, void *, UINT_PTR);

static BOOL CALLBACK get_texture_srv_procs(INIT_ONCE *once, void *param, void **context)
{
    HMODULE module = GetModuleHandleW(L"wined3d.dll");

    if (module)
    {
        prepare_texture_srv = (void *)GetProcAddress(module, "vkd3d_prepare_cached_texture_srv");
        publish_texture_srv = (void *)GetProcAddress(module, "vkd3d_publish_texture_srv");
    }
    return TRUE;
}

static bool xs_reuse_raw_texture_srv(struct xs_desc_heap *snap_heap, struct xs_desc_heap *h,
        UINT32 idx, struct xs_resource *res,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_device *dev = h->dev;
    struct xs_raw_srv_snapshot *snapshot;
    struct xs_desc_entry *entry;

    if (h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            || (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            || dst.ptr != (UINT_PTR)h->shadow_cpu + (SIZE_T)idx * h->xbox_inc)
        return false;

    {
        struct xs_desc_lock_guard guard;
        UINT32 xpage = idx >> XS_DESC_PAGE_SHIFT;
        struct xs_desc_token tok;

        xs_desc_lock_pages(dev, h->heap_id, xpage, xpage, &guard);
        AcquireSRWLockShared(&snap_heap->raw_snap_lock);
        snapshot = xs_raw_srv_snapshot_slot(snap_heap, res, desc, false);
        if (!snapshot || !xs_raw_srv_snapshot_reuse(snapshot, snap_heap, res, desc))
        {
            ReleaseSRWLockShared(&snap_heap->raw_snap_lock);
            xs_desc_unlock_pages(dev, &guard);
            return false;
        }
        tok = snapshot->token;
        ReleaseSRWLockShared(&snap_heap->raw_snap_lock);

        entry = &h->entries[idx];
        if (entry->kind != XS_DESC_SRV || entry->is_buf_srv || entry->res != res
                || entry->mirrored_src_heap_id != tok.heap_id
                || entry->mirrored_src_idx != tok.index || entry->mirrored_src_gen != tok.gen)
        {
            const struct xs_desc_entry *source = &snap_heap->entries[tok.index];
            D3D12_CPU_DESCRIPTOR_HANDLE host_src = {snap_heap->host_cpu_start.ptr
                    + (SIZE_T)tok.index * snap_heap->host_inc};
            D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {h->host_cpu_start.ptr + (SIZE_T)idx * h->host_inc};
            UINT32 gen = entry->gen;

            ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, 1, host_dst, host_src, h->desc.Type);
            *entry = *source;
            entry->gen = gen;
            xs_desc_set_slot_meta(h, idx, idx, entry->slot_meta, entry->buffer_records);
        }
        if (xs_desc_watch_accept_created())
        {
            entry->staged_host_idx = idx;
            entry->staged_pool_gen = xs_desc_host_pool_gen(h, idx);
        }
        InterlockedIncrement(&dev->raw_stat_views[XS_RAW_AT_STATIC]);
        stamp_shadow_token_at(h, idx, NULL, NULL, &tok);
        if (xs_desc_watch_accept_created() && !entry->staged_host_va)
            xs_desc_note_synced_watch_slot_locked(dev, h, idx,
                    (const UINT32 *)(h->shadow_cpu + (SIZE_T)idx * h->xbox_inc),
                    idx, entry->staged_pool_gen);
        xs_desc_unlock_pages(dev, &guard);
    }
    return true;
}

static void xs_desc_create_srv_internal(struct xs_device *dev, struct xs_resource *res,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, UINT64 placed_va, D3D12_CPU_DESCRIPTOR_HANDLE dst,
        const D3D12_RESOURCE_DESC *raw_rdesc, const D3D12_SHADER_RESOURCE_VIEW_DESC *raw_orig_srv)
{
    struct xs_desc_heap *h = NULL, *snap_h = NULL;
    UINT32 idx = 0, host_idx, ticket;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    D3D12_SHADER_RESOURCE_VIEW_DESC clean;
    const D3D12_SHADER_RESOURCE_VIEW_DESC *pdesc = NULL;
    bool staged = false;
    UINT64 buf_src_va = 0, buf_byte_len = 0;
    UINT32 srv_sub_off = 0;
    struct xs_typed_view typed_view = {0};
    UINT8 srv_tclass = XS_TCLASS_RAW;
    DXGI_FORMAT orig_srv_fmt = DXGI_FORMAT_UNKNOWN;
    BYTE *detached_ptr = NULL;
    const struct xs_desc_token *immutable = NULL;
    struct xs_raw_srv_snapshot *raw_snapshot = NULL;
    struct xs_resource *stable = NULL;
    struct xs_desc_entry old_entry;
    struct xs_desc_heap *hold_snap = NULL;
    bool tried_snapshot = false;
    void *view = NULL;
    UINT rt_id = 0;

    if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE
            && xs_hw_rt_requested())
    {
        rt_id = xs_rt_view_id(dev, desc->RaytracingAccelerationStructure.Location);
        res = NULL;
        placed_va = 0;
        desc = NULL;
    }

    /* A placed buffer can overlap a registered image. The VA lookup
     * returns the newest allocation of any dimension. An image cannot
     * back a linear SRV, and its view cache has neither the buffer's
     * base address nor its lifetime. Resolve the bytes by VA instead. */
    if (placed_va && desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER
            && res && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        res = NULL;

    if (placed_va && desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER
            && desc->Buffer.NumElements != UINT_MAX
            && (desc->Buffer.Flags == D3D12_BUFFER_SRV_FLAG_RAW
                || (!desc->Buffer.Flags && desc->Buffer.StructureByteStride && desc->Buffer.StructureByteStride <= 0x3fffu)))
    {
        bool raw = desc->Buffer.Flags == D3D12_BUFFER_SRV_FLAG_RAW;
        UINT32 stride = raw ? 0u : desc->Buffer.StructureByteStride;
        UINT32 element_bytes = raw ? 4u : stride;
        UINT64 va = placed_va + desc->Buffer.FirstElement * element_bytes;
        UINT64 size = (UINT64)desc->Buffer.NumElements * element_bytes;
        if (!res || xs_sparse_srv_crosses_buffer(res, va, size)
                || (size <= XS_BUFFER_SRV_STAGE_LIMIT && xs_placed_buffer_needs_mirror(res, va, size)))
        {
            UINT32 words[4] = {(UINT32)va, ((va >> 32) & 0xffffu) | (stride << 16),
                    desc->Buffer.NumElements * (raw ? 4u : 1u), raw ? XS_BUFFER_SRV_RAW_WORD : XS_BUFFER_SRV_STRUCTURED_WORD};
            xs_write_buffer_view(dev, dst, words);
            return;
        }
    }

    if (desc)
    {
        clean = *desc;
        clean.Format = xs_sanitize_format(desc->Format);
        orig_srv_fmt = clean.Format;
        pdesc = &clean;
    }

    /* Prepare the immutable host view before selecting the destination.
     * Publish it together with the guest slot metadata under desc_lock. */
    if (res && res->host_res && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
            && (!pdesc || pdesc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER))
    {
        if (!placed_va && !res->is_raw_placed && xs_reuse_texture_srv(dev, res, pdesc, dst))
            return;
        if (res->is_raw_placed && pdesc)
        {
            struct xs_desc_heap *cache = __atomic_load_n(&dev->detached_heaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV],
                    __ATOMIC_ACQUIRE);

            if (cache && cache->detached_ring && xs_desc_resolve_cpu_in_heap(dev, dst, &h, &idx, NULL)
                    && xs_reuse_raw_texture_srv(cache, h, idx, res, pdesc, dst))
                return;
        }
        InitOnceExecuteOnce(&texture_srv_once, get_texture_srv_procs, NULL, NULL);
        if (prepare_texture_srv && publish_texture_srv)
            view = prepare_texture_srv(dev->host_dev0, res->host_res, pdesc);
    }
    if (h)
        host_dst.ptr = h->host_cpu_start.ptr + (SIZE_T)xs_desc_host_index(h, idx) * h->host_inc;
    else if (!xs_desc_resolve_or_alloc_cpu(dev, dst, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            &h, &idx, &host_dst, &detached_ptr))
    {
        if (view) publish_texture_srv(dev->host_dev0, view, 0);
        return;
    }
    host_idx = (host_dst.ptr - h->host_cpu_start.ptr) / h->host_inc;
    if (!h->is_detached && !(h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
        snap_h = xs_desc_get_detached_heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (xs_draw_prof_enabled()) __atomic_fetch_add(&xs_dp_calls[11], 1, __ATOMIC_RELAXED);
    {
        struct xs_desc_lock_guard guard;
        UINT32 xpage = idx >> XS_DESC_PAGE_SHIFT;
lock_slot:
        xs_desc_lock_pages(dev, h->heap_id, xpage, xpage, &guard);
    old_entry = h->entries[idx];
    if (!h->immutable_views && !h->is_detached
            && (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            && old_entry.kind == XS_DESC_SRV && !old_entry.is_buf_srv && old_entry.res
            && res && res->host_res && res != old_entry.res
            && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
            && (!pdesc || pdesc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER)
            && (old_entry.raw_copy || xs_texture_hold_enabled()))
    {
        DXGI_FORMAT eff_fmt = (pdesc && pdesc->Format != DXGI_FORMAT_UNKNOWN)
                ? pdesc->Format : xs_sanitize_format(res->desc.Format);
        UINT8 next_tclass = xs_dxgi_tex_tclass(eff_fmt);
        UINT32 next_meta = XS_SLOT_META_RAW(4u, 0u, false);
        UINT64 epoch = xs_desc_texture_hold_epoch(dev, h, idx, &old_entry, res,
                desc ? orig_srv_fmt : res->desc.Format, next_tclass, next_meta);

        if (epoch && !tried_snapshot)
        {
            hold_snap = __atomic_load_n(&dev->detached_heaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV], __ATOMIC_ACQUIRE);
            if (!hold_snap)
            {
                /* Heap creation takes the device lock. Drop the stripe and revalidate the destination. */
                xs_desc_unlock_pages(dev, &guard);
                hold_snap = xs_desc_get_detached_heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                tried_snapshot = true;
                goto lock_slot;
            }
        }
        if (epoch && hold_snap && hold_snap->host_heap)
        {
            UINT32 dslot = xs_detached_reserve(hold_snap, &ticket);
            UINT32 dgen = ++hold_snap->entries[dslot].gen;
            D3D12_CPU_DESCRIPTOR_HANDLE snap_dst;
            struct xs_desc_token tok;
            UINT32 zeros[4] = {0, 0, 0, 0};
            BYTE *slot_ptr = h->shadow_cpu + (SIZE_T)idx * h->xbox_inc;

            if (!dgen) dgen = ++hold_snap->entries[dslot].gen;
            snap_dst.ptr = hold_snap->host_cpu_start.ptr + (SIZE_T)dslot * hold_snap->host_inc;
            if (view)
            {
                publish_texture_srv(dev->host_dev0, view, snap_dst.ptr);
                view = NULL;
            }
            else
                ID3D12Device2_CreateShaderResourceView(dev->host_dev, res->host_res, pdesc, snap_dst);
            memset(&hold_snap->entries[dslot], 0, sizeof(hold_snap->entries[dslot]));
            hold_snap->entries[dslot].gen = dgen;
            hold_snap->entries[dslot].kind = XS_DESC_SRV;
            hold_snap->entries[dslot].res = res;
            hold_snap->entries[dslot].raw_copy = res->is_raw_placed;
            hold_snap->entries[dslot].explicit_owner = !res->is_raw_placed ? res : NULL;
            hold_snap->entries[dslot].format = desc ? orig_srv_fmt : res->desc.Format;
            hold_snap->entries[dslot].elem_stride = 4u;
            hold_snap->entries[dslot].typed_tclass = next_tclass;
            hold_snap->entries[dslot].slot_meta = next_meta;
            xs_desc_track_sweep_slot(hold_snap, dslot);
            {
                bool can_remat_raw = res && res->is_raw_placed
                        && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
                        && (!pdesc || pdesc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER)
                        && raw_rdesc && raw_orig_srv && placed_va != 0;
                UINT8 hold_flags = XS_DET_META_HOLD_TEMP | (can_remat_raw ? XS_DET_META_CAN_REMAT : 0u);
                xs_detached_record_slot_meta(dev, hold_snap, dslot, dgen, hold_flags, epoch,
                        placed_va, raw_rdesc, raw_orig_srv);
            }
            tok.magic = XS_DESC_TOKEN_MAGIC;
            tok.heap_id = hold_snap->heap_id;
            tok.index = dslot;
            tok.gen = dgen;
            if (xs_desc_hold_texture_locked(dev, h, idx, &old_entry, &hold_snap->entries[dslot],
                    hold_snap->heap_id, dslot, dgen, epoch))
            {
                memcpy(slot_ptr, &tok, sizeof(tok));
                if (h->xbox_inc >= 32u)
                    memcpy(slot_ptr + sizeof(tok), zeros, sizeof(zeros));
                xs_desc_invalidate_table_slot(h, idx);
                xs_desc_unlock_pages(dev, &guard);
                return;
            }
            xs_write_null_host_descriptor(dev, snap_dst, &hold_snap->entries[dslot]);
            hold_snap->entries[dslot] = (struct xs_desc_entry){.gen = dgen};
            xs_desc_track_sweep_slot(hold_snap, dslot);
            xs_detached_clear_slot_meta(hold_snap, dslot);
        }
    }
    xs_desc_drop_texture_pending(dev, h, idx);
    xs_desc_invalidate_table_slot(h, idx);
    h->entries[idx].is_buf_srv = false;
    h->entries[idx].persistent_raw_srv = false;
    h->entries[idx].gpu_va = 0;
    h->entries[idx].size_bytes = 0;
    h->entries[idx].buffer_records = 0;
    h->entries[idx].elem_stride = 4u;
    h->entries[idx].typed_view = (struct xs_typed_view){0};
    h->entries[idx].typed_tclass = XS_TCLASS_RAW;
    h->entries[idx].staged_host_va = 0;
    h->entries[idx].staged_host_sz = 0;
    h->entries[idx].staged_host_idx = 0;
    h->entries[idx].staged_pool_gen = 0;
    h->entries[idx].staged_q_gen = 0;
    h->entries[idx].native_buffer_va_generation = 0;
    h->entries[idx].explicit_owner = NULL;
    if (pdesc && pdesc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER)
    {
        UINT32 elem_bytes = pdesc->Buffer.StructureByteStride;
        UINT8 req_tclass = XS_TCLASS_RAW;
        if (!elem_bytes)
            elem_bytes = (pdesc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? 4u : xs_dxgi_format_bytes(pdesc->Format);
        if (!elem_bytes) elem_bytes = 4;
        h->entries[idx].elem_stride = elem_bytes;
        if (!pdesc->Buffer.StructureByteStride && !(pdesc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW))
            req_tclass = xs_dxgi_to_tclass(pdesc->Format, false);

        /* Static bindless views may never be rebound after the transient ring wraps.
         * Keep CPU-only sources stable too, since the title can copy them into static slots. */
        if (!res && placed_va && (!h->ring_pt || idx < XS_DESC_STATIC_END) && orig_srv_fmt == DXGI_FORMAT_R16_UINT
                && !pdesc->Buffer.Flags && !pdesc->Buffer.StructureByteStride && pdesc->Buffer.NumElements
                && pdesc->Buffer.NumElements <= (4u << 20) / elem_bytes)
        {
            static int enabled = -1;
            if (enabled < 0)
            {
                const char *value = XS_GETENV("XS_STABLE_TYPED_SRV");
                enabled = !value || strcmp(value, "0");
            }
            if (enabled)
            {
                UINT64 va = placed_va + pdesc->Buffer.FirstElement * (UINT64)elem_bytes;
                UINT32 size = pdesc->Buffer.NumElements * elem_bytes;

                /* The same range must support both the raw primary and the
                 * typed alternate. Other offsets use the aligned mirror. */
                if (dev->sparse && !(va & 15))
                    stable = xs_resource_get_or_create_sparse_srv(dev, va, size, true);
                if (!stable) stable = xs_resource_get_or_create_static_upload_window(dev, va, size);
                if (!stable) stable = xs_persistent_buffer_view(dev, va, size);
                if (stable)
                {
                    xs_resource_track_static_upload(stable);
                    res = stable;
                    placed_va = va;
                    clean.Buffer.FirstElement = 0;
                }
            }
        }

        if (pdesc->Buffer.NumElements && res && res->host_res && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                && (!placed_va || (res->xbox_va && placed_va >= res->xbox_va && placed_va < res->xbox_va + res->desc.Width)))
        {
            /* SMEM and untyped buffer loads use the raw R32_TYPELESS primary view. */
            UINT64 va_off = (placed_va && res->xbox_va) ? (placed_va - res->xbox_va) : 0;
            UINT64 byte_off = va_off + pdesc->Buffer.FirstElement * (UINT64)elem_bytes;
            UINT64 byte_len = (UINT64)pdesc->Buffer.NumElements * (UINT64)elem_bytes;
            D3D12_SHADER_RESOURCE_VIEW_DESC host_sdesc = *pdesc;

            if (byte_off >= res->desc.Width)
            {
                byte_off = 0;
                byte_len = res->desc.Width < 4 ? res->desc.Width : 4;
            }
            else if (byte_off + byte_len > res->desc.Width)
            {
                byte_len = res->desc.Width - byte_off;
            }
            if (res->host_pool_idx == XS_MEM_POOL_RAW_SRV)
                byte_off += res->host_pool_off;
            {
                UINT32 sub_b = (UINT32)(byte_off & 3ull);
                UINT64 aligned_off = byte_off & ~3ull;
                UINT32 num_dwords = (UINT32)((sub_b + byte_len + 3ull) / 4ull);
                int ssbo_res = 0;
                if (!num_dwords) num_dwords = 1u;

                host_sdesc.Format = DXGI_FORMAT_R32_TYPELESS;
                host_sdesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                host_sdesc.Buffer.StructureByteStride = 0;
                host_sdesc.Buffer.FirstElement = aligned_off / 4ull;
                host_sdesc.Buffer.NumElements = num_dwords;
                if (dev->create_ssbo_srv)
                    ssbo_res = dev->create_ssbo_srv(dev->host_dev0, res->host_res,
                            aligned_off, (UINT64)num_dwords * 4ull, host_dst);
                if (!ssbo_res)
                    ID3D12Device2_CreateShaderResourceView(dev->host_dev, res->host_res, &host_sdesc, host_dst);
                srv_sub_off = dev->create_ssbo_srv
                        ? ((UINT32)(byte_off & 15ull) | (ssbo_res == 2 ? XS_SUB_OFF_V4_SAFE : 0u)) : sub_b;

                if (orig_srv_fmt == DXGI_FORMAT_R32_UINT && req_tclass == XS_TCLASS_UINT
                        && !sub_b && byte_len && !(byte_len & 3)
                        && (!dev->create_ssbo_srv || !(byte_off & 15ull)))
                    srv_tclass = XS_TCLASS_UINT;
                else if (req_tclass != XS_TCLASS_RAW && (byte_off % 16ull) == 0 && (byte_off % elem_bytes) == 0
                        && byte_len >= elem_bytes)
                {
                    typed_view = (struct xs_typed_view){res->host_res, byte_off / elem_bytes,
                            (UINT)(byte_len / elem_bytes), orig_srv_fmt, pdesc->Shader4ComponentMapping};
                    srv_tclass = req_tclass;
                }
                else if (pdesc->Buffer.StructureByteStride)
                    xs_desc_init_wide_buffer_srv(dev, res->host_res, byte_off, byte_len,
                            pdesc->Buffer.StructureByteStride, pdesc->Shader4ComponentMapping, &typed_view, &srv_tclass);
                else
                {
                    if (!res->sparse)
                        xs_desc_init_raw_window(h, res->host_res, byte_off, byte_len, pdesc->Buffer.Flags,
                                pdesc->Shader4ComponentMapping, &typed_view, &srv_tclass);
                    if (srv_tclass == XS_TCLASS_RAW)
                        xs_desc_init_wide_buffer_srv(dev, res->host_res, byte_off, byte_len, 0,
                                pdesc->Shader4ComponentMapping, &typed_view, &srv_tclass);
                }
            }

            h->entries[idx].gpu_va = (placed_va ? placed_va : res->xbox_va) + pdesc->Buffer.FirstElement * (UINT64)elem_bytes;
            h->entries[idx].size_bytes = (byte_len > 0xffffffffull) ? 0xffffffffu : (UINT32)byte_len;
            h->entries[idx].srv_first_elem = desc->Buffer.FirstElement;
            h->entries[idx].srv_num_elems = pdesc->Buffer.NumElements;
            h->entries[idx].buffer_records = (pdesc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW)
                    ? min((UINT64)pdesc->Buffer.NumElements * 4u, UINT_MAX) : pdesc->Buffer.NumElements;
            h->entries[idx].srv_stride = pdesc->Buffer.StructureByteStride;
            h->entries[idx].srv_buf_flags = pdesc->Buffer.Flags;
            h->entries[idx].srv_comp_map = pdesc->Shader4ComponentMapping;
            if (stable)
            {
                h->entries[idx].persistent_raw_srv = stable->is_raw_placed;
                h->entries[idx].staged_host_va = stable->host_va + va_off;
                h->entries[idx].staged_host_sz = byte_len;
                h->entries[idx].staged_host_idx = host_idx;
                h->entries[idx].staged_pool_gen = xs_desc_host_pool_gen(h, host_idx);
                h->entries[idx].staged_q_gen = 0;
            }
            staged = true;
        }
        else if (pdesc->Buffer.NumElements && placed_va)
        {
            /* Raw freestanding Scarlett CPU VA with no backing xs_resource: stage into transient ring */
            struct xs_resource *native_res = NULL;
            UINT64 staged_va = 0;
            UINT32 staged_sz = 0;
            buf_src_va = placed_va + pdesc->Buffer.FirstElement * (UINT64)elem_bytes;
            buf_byte_len = (UINT64)pdesc->Buffer.NumElements * (UINT64)elem_bytes;
            if (buf_byte_len > 16ull * 1024 * 1024) buf_byte_len = 16ull * 1024 * 1024;
            h->entries[idx].is_buf_srv = true;
            h->entries[idx].gpu_va = buf_src_va;
            h->entries[idx].size_bytes = (UINT32)buf_byte_len;
            h->entries[idx].srv_first_elem = pdesc->Buffer.FirstElement;
            h->entries[idx].srv_num_elems = pdesc->Buffer.NumElements;
            h->entries[idx].buffer_records = (pdesc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW)
                    ? min((UINT64)pdesc->Buffer.NumElements * 4u, UINT_MAX) : pdesc->Buffer.NumElements;
            h->entries[idx].srv_stride = pdesc->Buffer.StructureByteStride;
            h->entries[idx].srv_buf_flags = pdesc->Buffer.Flags;
            h->entries[idx].srv_comp_map = pdesc->Shader4ComponentMapping;
            staged = xs_create_staged_buf_srv(h, idx, buf_src_va, buf_byte_len, pdesc->Format,
                    pdesc->Buffer.StructureByteStride, pdesc->Buffer.Flags,
                    pdesc->Shader4ComponentMapping, host_dst, &srv_sub_off,
                    &typed_view, &srv_tclass,
                    0, 0, NULL, &staged_va, &staged_sz, NULL, &native_res);
            if (staged && native_res && !native_res->is_raw_placed)
                h->entries[idx].explicit_owner = native_res;
            if (staged && staged_va)
            {
                h->entries[idx].staged_host_va = staged_va;
                h->entries[idx].staged_host_sz = staged_sz;
                h->entries[idx].staged_host_idx = host_idx;
                h->entries[idx].staged_pool_gen = xs_desc_host_pool_gen(h, host_idx);
                h->entries[idx].staged_q_gen = xs_desc_staged_q_gen(dev, staged_va);
            }
        }
        else
        {
            /* NULL or empty buffer SRV: still bind as raw R32_TYPELESS so host format matches SPIR-V */
            clean.Format = DXGI_FORMAT_R32_TYPELESS;
            clean.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            clean.Buffer.StructureByteStride = 0;
            clean.Buffer.FirstElement = 0;
            clean.Buffer.NumElements = 1;
        }
    }
    if (!staged && ((res && res->host_res) || pdesc))
    {
        if (res && res->desc.Format == DXGI_FORMAT_R8_UNORM && res->desc.Width >= 1920)
        {
            static LONG s_bsrv = 0;
            if (InterlockedIncrement(&s_bsrv) <= 20)
                TRACE("BINK SRV #%ld heap=%u idx=%u res=%p va=%#llx (%llux%u) pdesc=%p fmt=%u dim=%u\n",
                        (long)s_bsrv, h->heap_id, idx, res, (unsigned long long)res->xbox_va,
                        (unsigned long long)res->desc.Width, res->desc.Height,
                        pdesc, pdesc ? (UINT)pdesc->Format : 0u, pdesc ? (UINT)pdesc->ViewDimension : 0u);
        }
        if (view) publish_texture_srv(dev->host_dev0, view, host_dst.ptr);
        else if (dev->create_ssbo_srv && pdesc && pdesc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER
                && dev->create_ssbo_srv(dev->host_dev0, NULL, 0, 0, host_dst)) {}
        else ID3D12Device2_CreateShaderResourceView(dev->host_dev, res ? res->host_res : NULL, pdesc, host_dst);
    }
    else if (!staged)
    {
        ID3D12Device2_CreateConstantBufferView(dev->host_dev, NULL, host_dst);
    }

    if (srv_tclass == XS_TCLASS_RAW)
    {
        bool is_tex_srv = (pdesc && pdesc->ViewDimension != D3D12_SRV_DIMENSION_UNKNOWN
                && pdesc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER)
                || ((!pdesc || pdesc->ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN)
                    && res && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER);
        if (is_tex_srv)
        {
            DXGI_FORMAT eff_fmt = (pdesc && pdesc->Format != DXGI_FORMAT_UNKNOWN)
                    ? pdesc->Format
                    : (res ? xs_sanitize_format(res->desc.Format) : DXGI_FORMAT_UNKNOWN);
            srv_tclass = xs_dxgi_tex_tclass(eff_fmt);
        }
    }

    h->entries[idx].kind = XS_DESC_SRV;
    h->entries[idx].res = res;
    h->entries[idx].raw_copy = res && res->is_raw_placed;
    if (res) h->entries[idx].explicit_owner = !res->is_raw_placed ? res : NULL;
    h->entries[idx].format = desc ? orig_srv_fmt : (res ? res->desc.Format : DXGI_FORMAT_UNKNOWN);
    h->entries[idx].typed_view = typed_view;
    h->entries[idx].typed_tclass = srv_tclass;
    if (rt_id) h->entries[idx].buffer_records = XS_RT_VIEW_TAG | rt_id;
    h->entries[idx].slot_meta = xs_desc_install_twin_locked(dev, h, host_idx,
            h->entries[idx].elem_stride, srv_sub_off, &typed_view, srv_tclass);
    if (h->entries[idx].raw_copy)
    {
        enum xs_raw_at at = h->is_detached ? XS_RAW_AT_DETACHED
                : (h->ring_pt && idx >= XS_DESC_RING_BASE) ? XS_RAW_AT_RING : XS_RAW_AT_STATIC;
        InterlockedIncrement(&dev->raw_stat_views[at]);
    }
    xs_desc_set_slot_meta(h, idx, host_idx, h->entries[idx].slot_meta, h->entries[idx].buffer_records);
    if (xs_desc_watch_accept_created() && !h->entries[idx].staged_pool_gen)
    {
        h->entries[idx].staged_host_idx = host_idx;
        h->entries[idx].staged_pool_gen = xs_desc_host_pool_gen(h, host_idx);
    }
    if ((res && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
            && (!res->is_raw_placed || (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)))
            || (!res && pdesc && pdesc->ViewDimension >= D3D12_SRV_DIMENSION_TEXTURE1D
                && pdesc->ViewDimension <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY))
        immutable = xs_texture_token(h, idx, res, pdesc, false);
    ticket = stamp_shadow_token_at(h, idx, detached_ptr, snap_h, immutable);
    if (h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && res && res->is_raw_placed && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
            && (!pdesc || pdesc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER)
            && !h->entries[idx].typed_view.resource
            && raw_rdesc && raw_orig_srv && placed_va != 0)
    {
        if (h->is_detached && h->detached_ring)
            xs_detached_record_slot_meta(dev, h, idx, h->entries[idx].gen,
                    XS_DET_META_CAN_REMAT, 0, placed_va, raw_rdesc, raw_orig_srv);
        else if (!immutable && snap_h && snap_h->detached_ring)
        {
            const struct xs_desc_token *token = (const struct xs_desc_token *)(h->shadow_cpu + (SIZE_T)idx * h->xbox_inc);
            if (token->magic == XS_DESC_TOKEN_MAGIC && token->heap_id == snap_h->heap_id)
                xs_detached_record_slot_meta(dev, snap_h, token->index, token->gen,
                        XS_DET_META_CAN_REMAT, 0, placed_va, raw_rdesc, raw_orig_srv);
        }
    }
    if (!immutable && ticket && snap_h && snap_h->detached_ring
            && h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && res && res->is_raw_placed && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
            && pdesc && pdesc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER)
    {
        const struct xs_desc_token *token = (const struct xs_desc_token *)(h->shadow_cpu + (SIZE_T)idx * h->xbox_inc);
        AcquireSRWLockExclusive(&snap_h->raw_snap_lock);
        raw_snapshot = xs_raw_srv_snapshot_slot(snap_h, res, pdesc, true);
        if (raw_snapshot)
            *raw_snapshot = (struct xs_raw_srv_snapshot){res, res->host_res, *pdesc, *token, ticket};
        ReleaseSRWLockExclusive(&snap_h->raw_snap_lock);
    }
    {
        if (xs_desc_watch_accept_created() && !h->entries[idx].staged_host_va)
            xs_desc_note_synced_watch_slot_locked(dev, h, idx,
                    (const UINT32 *)(h->shadow_cpu + (SIZE_T)idx * h->xbox_inc),
                    host_idx, h->entries[idx].staged_pool_gen);
    }
    if (stable) IUnknown_Release((IUnknown *)stable);
        xs_desc_unlock_pages(dev, &guard);
    }
}

static void xs_desc_create_srv_ex(struct xs_device *dev, struct xs_resource *res,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, UINT64 placed_va, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_srv_internal(dev, res, desc, placed_va, dst, NULL, NULL);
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
    bool lookup_ref = false;
    if (!desc)
    {
        xs_desc_create_srv_ex(dev, res, NULL, 0, dst);
        return;
    }
    placed_va = desc->ResourceLocation;
    if (!res && placed_va)
    {
        res = xs_va_lookup_addref(dev, placed_va, NULL);
        lookup_ref = (res != NULL);
    }

    memset(&std_desc, 0, sizeof(std_desc));
    std_desc.Format = xs_sanitize_format(desc->Format);
    std_desc.ViewDimension = desc->ViewDimension;
    std_desc.Shader4ComponentMapping = desc->Shader4ComponentMapping;
    memcpy(&std_desc.Buffer, &desc->Buffer, sizeof(std_desc) - offsetof(D3D12_SHADER_RESOURCE_VIEW_DESC, Buffer));
    xs_desc_create_srv_ex(dev, res, &std_desc, placed_va, dst);
    if (lookup_ref) IUnknown_Release((IUnknown *)res);
}

static UINT32 xs_compute_raw_base_mip(const D3D12_RESOURCE_DESC *rdesc,
        const D3D12_SHADER_RESOURCE_VIEW_DESC *srv)
{
    UINT32 base, mips, block = 1u;
    DXGI_FORMAT fmt;
    if (!rdesc || !srv) return 0;
    if (rdesc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || rdesc->DepthOrArraySize > 1u
            || rdesc->SampleDesc.Count > 1u
            || rdesc->MipLevels <= 1u)
        return 0;
    if (srv->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D)
        return 0;
    base = srv->Texture2D.MostDetailedMip;
    if (srv->Texture2D.ResourceMinLODClamp >= 1.0f)
    {
        UINT32 clamp_mip = (UINT32)srv->Texture2D.ResourceMinLODClamp;
        if (clamp_mip > base) base = clamp_mip;
    }
    {
        /* Debug: XS_MIP_BIAS=N drops N extra top mips of large streamed textures (VRAM pressure test) */
        static int s_bias = -1;
        if (s_bias < 0) { const char *e = XS_GETENV("XS_MIP_BIAS"); s_bias = e ? atoi(e) : 0; if (s_bias < 0) s_bias = 0; }
        if (s_bias && rdesc->Width >= 512u && (rdesc->Width >> (base + s_bias)) >= 128u)
            base += s_bias;
    }
    if (!base) return 0;
    mips = rdesc->MipLevels;
    if (base >= mips) base = mips - 1u;
    fmt = xs_sanitize_format(rdesc->Format);
    if ((fmt >= DXGI_FORMAT_BC1_TYPELESS && fmt <= DXGI_FORMAT_BC5_SNORM)
            || (fmt >= DXGI_FORMAT_BC6H_TYPELESS && fmt <= DXGI_FORMAT_BC7_UNORM_SRGB))
        block = 4u;
    while (base > 0)
    {
        UINT64 mw = rdesc->Width >> base;
        UINT64 mh = (UINT64)rdesc->Height >> base;
        if (mw >= block && mh >= block && (mw % block) == 0 && (mh % block) == 0)
            break;
        base--;
    }
    return base;
}

/* The raw entry point receives a layout and an address, with no object
 * identity to retain. A CPU scratch slot can carry the guest V# itself.
 * The consuming table then resolves the current mapping at bind time. */
static bool xs_write_raw_scratch_srv(struct xs_device *dev, const D3D12_RESOURCE_DESC *rdesc,
        const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_lock_guard guard;
    struct xs_desc_heap *h;
    UINT32 idx, gen, page, words[4];
    UINT32 stride = desc->Buffer.StructureByteStride, n = desc->Buffer.NumElements;
    UINT32 unit = stride ? stride : 4;
    UINT64 va = desc->ResourceLocation, size = (UINT64)n * unit;

    if (!rdesc || rdesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
            || !n || n == UINT_MAX || stride > 0x3fff || stride % 4
            || desc->Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
            || desc->Format != (stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS)
            || desc->Buffer.Flags != (stride ? 0 : D3D12_BUFFER_SRV_FLAG_RAW)
            || !va || va >= (1ull << 48) || size > XS_BUFFER_SRV_STAGE_LIMIT
            || desc->Buffer.FirstElement > ((1ull << 48) - va - size) / unit
            || size > rdesc->Width || desc->Buffer.FirstElement > (rdesc->Width - size) / unit)
        return false;

    va += desc->Buffer.FirstElement * unit;
    if ((va & 3) || !xs_desc_resolve_cpu_in_heap(dev, dst, &h, &idx, NULL)
            || h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            || (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
            || h->immutable_views || h->xbox_inc < sizeof(words)
            || dst.ptr != (UINT_PTR)h->shadow_cpu + (SIZE_T)idx * h->xbox_inc)
        return false;

    words[0] = va;
    words[1] = (va >> 32) | (stride << 16);
    words[2] = stride ? n : size;
    words[3] = stride ? XS_BUFFER_SRV_STRUCTURED_WORD : XS_BUFFER_SRV_RAW_WORD;

    page = idx >> XS_DESC_PAGE_SHIFT;
    xs_desc_lock_pages(dev, h->heap_id, page, page, &guard);
    xs_desc_drop_texture_pending(dev, h, idx);
    if (h->entries[idx].kind != XS_DESC_EMPTY && h->host_heap)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {h->host_cpu_start.ptr + (SIZE_T)idx * h->host_inc};
        xs_write_null_host_descriptor(dev, host_dst, &h->entries[idx]);
    }
    gen = h->entries[idx].gen + 1;
    h->entries[idx] = (struct xs_desc_entry){.gen = gen ? gen : 1, .needs_population = true};
    xs_desc_track_sweep_slot(h, idx);
    memcpy((void *)dst.ptr, words, sizeof(words));
    xs_desc_unlock_pages(dev, &guard);
    return true;
}

static void xs_adjust_raw_srv_base_mip(const struct xs_resource *res,
        D3D12_SHADER_RESOURCE_VIEW_DESC *std_desc)
{
    if (res && res->host_base_mip > 0 && std_desc && std_desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D)
    {
        UINT32 base = res->host_base_mip;
        UINT32 lost = (base > std_desc->Texture2D.MostDetailedMip)
                ? (base - std_desc->Texture2D.MostDetailedMip) : 0u;
        std_desc->Texture2D.MostDetailedMip = (std_desc->Texture2D.MostDetailedMip > base)
                ? (std_desc->Texture2D.MostDetailedMip - base) : 0u;
        if (std_desc->Texture2D.MipLevels != ~0u)
        {
            std_desc->Texture2D.MipLevels = (std_desc->Texture2D.MipLevels > lost)
                    ? (std_desc->Texture2D.MipLevels - lost) : 1u;
            if (!std_desc->Texture2D.MipLevels) std_desc->Texture2D.MipLevels = 1u;
        }
        if (std_desc->Texture2D.ResourceMinLODClamp > (FLOAT)base)
            std_desc->Texture2D.ResourceMinLODClamp -= (FLOAT)base;
        else
            std_desc->Texture2D.ResourceMinLODClamp = 0.0f;
    }
}

void xs_desc_create_placed_raw_srv_x(struct xs_device *dev, const D3D12_RESOURCE_DESC *rdesc,
        const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC std_desc, orig_std_desc;
    const D3D12_RESOURCE_DESC *raw_tex_rdesc = NULL;
    struct xs_resource *res = NULL;
    UINT64 placed_va = 0;
    bool raw_ref = false;

    if (!desc)
    {
        xs_desc_create_srv_ex(dev, NULL, NULL, 0, dst);
        return;
    }
    if (desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER && xs_write_raw_scratch_srv(dev, rdesc, desc, dst))
        return;
    placed_va = desc->ResourceLocation;

    memset(&std_desc, 0, sizeof(std_desc));
    std_desc.Format = xs_sanitize_format(desc->Format);
    std_desc.ViewDimension = desc->ViewDimension;
    std_desc.Shader4ComponentMapping = desc->Shader4ComponentMapping;
    memcpy(&std_desc.Buffer, &desc->Buffer, sizeof(std_desc) - offsetof(D3D12_SHADER_RESOURCE_VIEW_DESC, Buffer));
    orig_std_desc = std_desc;

    if (placed_va)
    {
        if (rdesc && rdesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            UINT32 req_base = xs_compute_raw_base_mip(rdesc, &std_desc);
            res = xs_resource_get_or_create_raw(dev, placed_va, rdesc, std_desc.Format, req_base);
            raw_ref = (res != NULL);
            raw_tex_rdesc = rdesc;
            xs_adjust_raw_srv_base_mip(res, &std_desc);
        }
        else
        {
            res = xs_va_lookup_addref(dev, placed_va, NULL);
            raw_ref = (res != NULL);
        }
    }

    xs_desc_create_srv_internal(dev, res, &std_desc, placed_va, dst,
            raw_tex_rdesc, raw_tex_rdesc ? &orig_std_desc : NULL);
    if (raw_ref) IUnknown_Release((IUnknown *)res);
}

static bool xs_res_is_depth_stencil_tex(const struct xs_resource *res)
{
    DXGI_FORMAT fmt;
    if (!res || res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        return false;
    if (res->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
        return true;
    fmt = xs_sanitize_format(res->desc.Format);
    switch (fmt)
    {
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return true;
    default:
        return false;
    }
}

static bool xs_is_stencil_uav_fmt(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return true;
    default:
        return false;
    }
}

static bool xs_is_16bit_fmt(UINT32 fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case 118u: /* XG_FORMAT_D16_UNORM_S8_UINT */
    case 119u: /* XG_FORMAT_R16_UNORM_X8_TYPELESS */
        return true;
    default:
        return false;
    }
}

/* Lazily allocate a non-depth color UAV twin texture for Xbox Scarlett depth/stencil UAVs.
 * Vulkan/NVIDIA does not support VK_IMAGE_USAGE_STORAGE_BIT on depth/stencil formats and
 * hangs (Xid 109) on OpImageWrite to a depth VkImageView. */
static ID3D12Resource *xs_ensure_depth_uav_twin_locked(struct xs_device *dev, struct xs_resource *res,
        bool is_stencil, DXGI_FORMAT uav_fmt, DXGI_FORMAT *twin_fmt_out)
{
    ID3D12Resource **slot = is_stencil ? &res->uav_stencil_twin : &res->uav_depth_twin;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC rd;
    DXGI_FORMAT twin_fmt;
    HRESULT hr;

    if (*slot)
    {
        if (twin_fmt_out)
            *twin_fmt_out = is_stencil ? DXGI_FORMAT_R8_TYPELESS : res->uav_depth_twin_fmt;
        return *slot;
    }
    if (!dev || !dev->host_dev) return NULL;

    if (is_stencil)
        twin_fmt = DXGI_FORMAT_R8_TYPELESS;
    else if (xs_is_16bit_fmt((UINT32)res->desc.Format) || xs_is_16bit_fmt((UINT32)uav_fmt))
        twin_fmt = DXGI_FORMAT_R16_TYPELESS;
    else
        twin_fmt = DXGI_FORMAT_R32_TYPELESS;

    memset(&hp, 0, sizeof(hp));
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;

    memset(&rd, 0, sizeof(rd));
    rd.Dimension        = res->desc.Dimension;
    rd.Width            = res->desc.Width;
    rd.Height           = res->desc.Height ? res->desc.Height : 1u;
    rd.DepthOrArraySize = res->desc.DepthOrArraySize ? res->desc.DepthOrArraySize : 1u;
    rd.MipLevels        = res->desc.MipLevels ? res->desc.MipLevels : 1u;
    rd.Format           = twin_fmt;
    rd.SampleDesc.Count = 1u;
    rd.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags            = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    hr = ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE,
            &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)slot);
    if (FAILED(hr) || !*slot)
    {
        WARN("Failed to create depth/stencil UAV color twin (res=%p %I64ux%ux%u raw_fmt=%u twin_fmt=%u stencil=%u) hr=%#x\n",
                res, rd.Width, rd.Height, rd.DepthOrArraySize, (UINT)res->desc.Format,
                (UINT)twin_fmt, is_stencil ? 1u : 0u, (unsigned)hr);
        return NULL;
    }
    if (!is_stencil)
        res->uav_depth_twin_fmt = twin_fmt;
    {
        UINT32 ti;
        bool already = false;
        for (ti = 0; ti < dev->depth_twin_count; ++ti)
            if (dev->depth_twins[ti] == res) { already = true; break; }
        if (!already && dev->depth_twin_count < ARRAY_SIZE(dev->depth_twins))
            dev->depth_twins[dev->depth_twin_count++] = res;
    }
    if (twin_fmt_out)
        *twin_fmt_out = twin_fmt;
    TRACE("Created depth/stencil UAV color twin %p for res=%p (%I64ux%ux%u mips=%u raw_fmt=%u -> twin_fmt=%u stencil=%u)\n",
            *slot, res, rd.Width, rd.Height, rd.DepthOrArraySize, rd.MipLevels,
            (UINT)res->desc.Format, (UINT)twin_fmt, is_stencil ? 1u : 0u);
    return *slot;
}

static void xs_desc_get_atomic64_alias(struct xs_device *dev, struct xs_resource *res,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, struct xs_typed_view *view)
{
    D3D12_RESOURCE_DESC host_desc;
    UINT mip = 0;

    if (!res || !res->host_res || !xs_host_has_image_atomic64(dev->host_dev))
        return;
    if (desc && desc->ViewDimension != D3D12_UAV_DIMENSION_UNKNOWN
            && (desc->ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D || desc->Texture2D.PlaneSlice))
        return;

    host_desc = ID3D12Resource_GetDesc(res->host_res);
    if (host_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || host_desc.DepthOrArraySize != 1 || host_desc.SampleDesc.Count != 1
            || host_desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN
            || !(host_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            || (host_desc.Format != DXGI_FORMAT_R32G32_TYPELESS && host_desc.Format != DXGI_FORMAT_R32G32_UINT
                && host_desc.Format != DXGI_FORMAT_R32G32_SINT && host_desc.Format != DXGI_FORMAT_R32G32_FLOAT))
        return;

    if (desc && desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D)
        mip = desc->Texture2D.MipSlice;
    *view = (struct xs_typed_view){res->host_res, mip, 1, WINE_DXGI_FORMAT_R64_UINT_UAV, UINT_MAX};
}

static void xs_desc_create_uav_ex(struct xs_device *dev, struct xs_resource *res, struct xs_resource *counter,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, UINT64 placed_va, UINT64 counter_va,
        D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL, *snap_h = NULL;
    UINT32 idx = 0, host_idx;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    D3D12_UNORDERED_ACCESS_VIEW_DESC clean;
    const D3D12_UNORDERED_ACCESS_VIEW_DESC *pdesc = NULL;
    UINT32 uav_elem_stride = 4u, uav_sub_off = 0u;
    UINT64 uav_byte_off = 0, uav_byte_len = 0;
    UINT8 req_uav_tclass = XS_TCLASS_RAW;
    bool uav_has_buf_range = false;
    DXGI_FORMAT orig_uav_fmt = DXGI_FORMAT_UNKNOWN;
    BYTE *detached_ptr = NULL;

    if (!xs_desc_resolve_or_alloc_cpu(dev, dst, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            &h, &idx, &host_dst, &detached_ptr))
        return;
    host_idx = (host_dst.ptr - h->host_cpu_start.ptr) / h->host_inc;
    if (!h->is_detached && !(h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
        snap_h = xs_desc_get_detached_heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (res && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        __atomic_store_n(&res->gpu_written, true, __ATOMIC_RELEASE);

    if (desc)
    {
        clean = *desc;
        clean.Format = xs_sanitize_format(desc->Format);
        orig_uav_fmt = clean.Format;
        if (clean.ViewDimension == D3D12_UAV_DIMENSION_BUFFER)
        {
            uav_elem_stride = clean.Buffer.StructureByteStride;
            if (!uav_elem_stride)
                uav_elem_stride = (clean.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) ? 4u : xs_dxgi_format_bytes(clean.Format);
            if (!uav_elem_stride) uav_elem_stride = 4u;
            if (!clean.Buffer.StructureByteStride && !(clean.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) && !counter)
                req_uav_tclass = xs_dxgi_to_tclass(clean.Format, true);
        }
        if (clean.ViewDimension == D3D12_UAV_DIMENSION_BUFFER
                && res && res->host_res && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            UINT32 elem_bytes = uav_elem_stride;
            UINT64 va_off = 0, byte_off, byte_len;
            if (placed_va && res->xbox_va && placed_va >= res->xbox_va && placed_va < res->xbox_va + res->desc.Width)
                va_off = placed_va - res->xbox_va;
            if (counter && counter_va && counter->xbox_va && counter_va >= counter->xbox_va
                    && counter_va < counter->xbox_va + counter->desc.Width)
                clean.Buffer.CounterOffsetInBytes += counter_va - counter->xbox_va;

            byte_off = va_off + clean.Buffer.FirstElement * (UINT64)elem_bytes;
            byte_len = (UINT64)clean.Buffer.NumElements * (UINT64)elem_bytes;
            if (dev->dbg_present_count >= 792 && dev->dbg_present_count <= 835 && res->xbox_va == 0x80b00000
                    && XS_GETENV("XS_TRACE_COUNTER_VIEW") && byte_len && byte_len <= 131072
                    && byte_off < res->desc.Width && byte_len <= res->desc.Width - byte_off)
            {
                UINT64 va = res->xbox_va + byte_off;
                if ((va < 0x87900000 && va + byte_len > 0x87700000)
                        || (va < 0x86700000 && va + byte_len > 0x86500000))
                {
                    void *stack[14] = {0};
                    UINT32 header[4] = {0};
                    SIZE_T read = 0;
                    USHORT count = RtlCaptureStackBackTrace(0, ARRAY_SIZE(stack), stack, NULL);
                    void *base = GetModuleHandleW(NULL);
                    ReadProcessMemory(GetCurrentProcess(), (void *)(UINT_PTR)va, header, sizeof(header), &read);
                    WARN("COUNTER_VIEW f=%I64u va=%#I64x len=%I64u fmt=%u flags=%u base=%p read=%Iu first=%x,%x,%x,%x depth=%u stack=%p,%p,%p,%p,%p,%p,%p,%p,%p,%p,%p,%p,%p,%p\n",
                            dev->dbg_present_count + 1, va, byte_len, clean.Format, clean.Buffer.Flags, base, read,
                            header[0], header[1], header[2], header[3], count, stack[0], stack[1], stack[2], stack[3],
                            stack[4], stack[5], stack[6], stack[7], stack[8], stack[9], stack[10], stack[11], stack[12], stack[13]);
                }
            }
            if (!counter)
            {
                /* Bind every non-counter buffer UAV as raw R32_TYPELESS (VK_FORMAT_R32_UINT) to match SPIR-V. */
                if (byte_off >= res->desc.Width || !byte_len)
                {
                    byte_off = 0;
                    byte_len = res->desc.Width < 4 ? res->desc.Width : 4;
                }
                else if (byte_off + byte_len > res->desc.Width)
                {
                    byte_len = res->desc.Width - byte_off;
                }
                {
                    UINT32 sub_b = (UINT32)(byte_off & 3ull);
                    uav_byte_off = byte_off;
                    uav_byte_len = byte_len;
                    uav_has_buf_range = true;
                    uav_sub_off = dev->create_ssbo_uav ? (UINT32)(byte_off & 15ull) : sub_b;
                    clean.Format = DXGI_FORMAT_R32_TYPELESS;
                    clean.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    clean.Buffer.StructureByteStride = 0;
                    clean.Buffer.FirstElement = byte_off / 4;
                    clean.Buffer.NumElements = (UINT)((sub_b + byte_len + 3) / 4);
                    if (!clean.Buffer.NumElements) clean.Buffer.NumElements = 1;
                }
            }
            else if (byte_off < res->desc.Width && va_off)
            {
                if (byte_off + byte_len > res->desc.Width)
                    byte_len = res->desc.Width - byte_off;
                clean.Buffer.FirstElement = byte_off / elem_bytes;
                clean.Buffer.NumElements = (UINT)(byte_len / elem_bytes);
                if (!clean.Buffer.NumElements) clean.Buffer.NumElements = 1;
            }
        }
        pdesc = &clean;
    }

    if (xs_draw_prof_enabled()) __atomic_fetch_add(&xs_dp_calls[12], 1, __ATOMIC_RELAXED);
    {
        struct xs_desc_lock_guard guard;
        UINT32 xpage = idx >> XS_DESC_PAGE_SHIFT;
        xs_desc_lock_pages(dev, h->heap_id, xpage, xpage, &guard);
    xs_desc_drop_texture_pending(dev, h, idx);
    xs_desc_invalidate_table_slot(h, idx);
    {
        UINT8 uav_twin_kind = 0, uav_tclass = XS_TCLASS_RAW;
        const struct xs_desc_token *immutable = NULL;
        UINT32 records = 0u;
        struct xs_typed_view typed_view = {0};
        DXGI_FORMAT stored_fmt = desc ? orig_uav_fmt : (res ? res->desc.Format : DXGI_FORMAT_UNKNOWN);

        if (!res && pdesc)
            WARN("NULL_UAV h=%u idx=%u dim=%u fmt=%u\n", h->heap_id, idx, (UINT)pdesc->ViewDimension, (UINT)pdesc->Format);
        if ((!res || !res->host_res) && pdesc && (pdesc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER
                || pdesc->ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN))
        {
            /* NVIDIA Vulkan hangs (Xid 109) on OpImageTexelPointer + OpAtomic* against a
             * VK_EXT_robustness2 VK_NULL_HANDLE STORAGE_TEXEL_BUFFER! Back NULL buffer UAVs
             * with a tiny real 256-byte scratch DEFAULT buffer (NumElements=1, RAW R32). */
            ID3D12Resource *null_buf = xs_get_null_uav_buf(dev);
            if (null_buf)
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC nd;
                memset(&nd, 0, sizeof(nd));
                nd.Format = DXGI_FORMAT_R32_TYPELESS;
                nd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                nd.Buffer.FirstElement = 0;
                nd.Buffer.NumElements = 1;
                nd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                if (!dev->create_ssbo_uav || !dev->create_ssbo_uav(dev->host_dev0, null_buf, 0, 256, host_dst))
                    ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, null_buf, NULL, &nd, host_dst);
            }
            else
            {
                if (!dev->create_ssbo_uav || !dev->create_ssbo_uav(dev->host_dev0, NULL, 0, 0, host_dst))
                    ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, NULL, NULL, pdesc, host_dst);
            }
        }
        else if (res && res->host_res && xs_res_is_depth_stencil_tex(res))
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC td;
            DXGI_FORMAT twin_fmt = DXGI_FORMAT_UNKNOWN;
            UINT plane_slice = 0;
            bool is_stencil;
            ID3D12Resource *twin_res;

            if (pdesc)
            {
                td = *pdesc;
            }
            else
            {
                memset(&td, 0, sizeof(td));
                if (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
                {
                    if (res->desc.DepthOrArraySize > 1)
                    {
                        td.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
                        td.Texture1DArray.ArraySize = res->desc.DepthOrArraySize;
                    }
                    else
                        td.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
                }
                else if (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                {
                    td.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
                    td.Texture3D.WSize = res->desc.DepthOrArraySize ? res->desc.DepthOrArraySize : 1u;
                }
                else if (res->desc.DepthOrArraySize > 1)
                {
                    td.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                    td.Texture2DArray.ArraySize = res->desc.DepthOrArraySize;
                }
                else
                {
                    td.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                }
            }

            if (td.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D)
            {
                plane_slice = td.Texture2D.PlaneSlice;
                td.Texture2D.PlaneSlice = 0;
            }
            else if (td.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY)
            {
                plane_slice = td.Texture2DArray.PlaneSlice;
                td.Texture2DArray.PlaneSlice = 0;
            }

            is_stencil = (plane_slice == 1u) || xs_is_stencil_uav_fmt(td.Format);
            twin_res = xs_ensure_depth_uav_twin_locked(dev, res, is_stencil, td.Format, &twin_fmt);
            if (is_stencil)
            {
                if (td.Format != DXGI_FORMAT_R8_UNORM && td.Format != DXGI_FORMAT_R8_UINT
                        && td.Format != DXGI_FORMAT_R8_SNORM && td.Format != DXGI_FORMAT_R8_SINT)
                    td.Format = DXGI_FORMAT_R8_UINT;
            }
            else if (twin_fmt == DXGI_FORMAT_R16_TYPELESS)
            {
                if (td.Format != DXGI_FORMAT_R16_FLOAT && td.Format != DXGI_FORMAT_R16_UNORM
                        && td.Format != DXGI_FORMAT_R16_UINT && td.Format != DXGI_FORMAT_R16_SNORM
                        && td.Format != DXGI_FORMAT_R16_SINT)
                    td.Format = DXGI_FORMAT_R16_UNORM;
            }
            else
            {
                if (td.Format != DXGI_FORMAT_R32_FLOAT && td.Format != DXGI_FORMAT_R32_UINT
                        && td.Format != DXGI_FORMAT_R32_SINT)
                    td.Format = DXGI_FORMAT_R32_FLOAT;
            }

            if (twin_res)
            {
                ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, twin_res,
                        counter ? counter->host_res : NULL, &td, host_dst);
                uav_twin_kind = is_stencil ? 2u : 1u;
                stored_fmt = td.Format;
            }
            else
            {
                ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, NULL, NULL, &td, host_dst);
            }
        }
        else if ((res && res->host_res) || pdesc)
        {
            if (uav_has_buf_range && !counter && res && res->host_res && dev->create_ssbo_uav
                    && dev->create_ssbo_uav(dev->host_dev0, res->host_res, uav_byte_off & ~3ull,
                            (UINT64)clean.Buffer.NumElements * 4ull, host_dst)) {}
            else if (!pdesc && !counter && res && res->host_res
                    && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && dev->create_ssbo_uav
                    && dev->create_ssbo_uav(dev->host_dev0, res->host_res, 0, res->desc.Width, host_dst)) {}
            else
                ID3D12Device2_CreateUnorderedAccessView(dev->host_dev, res ? res->host_res : NULL,
                        counter ? counter->host_res : NULL, pdesc, host_dst);
            /* An aligned R32_UINT view is already installed in the primary slot. Keep its
             * typed semantics (one texel per formatted access) without a second descriptor. */
            if (uav_has_buf_range && orig_uav_fmt == DXGI_FORMAT_R32_UINT && req_uav_tclass == XS_TCLASS_UINT
                    && !uav_sub_off && uav_byte_len && !(uav_byte_len & 3))
                uav_tclass = XS_TCLASS_UINT;
            else if (uav_has_buf_range && req_uav_tclass != XS_TCLASS_RAW && res && res->host_res
                    && (uav_byte_off % 16ull) == 0 && (uav_byte_off % uav_elem_stride) == 0
                    && uav_byte_len >= uav_elem_stride)
            {
                typed_view = (struct xs_typed_view){res->host_res, uav_byte_off / uav_elem_stride,
                        (UINT)(uav_byte_len / uav_elem_stride), orig_uav_fmt, UINT_MAX};
                uav_tclass = req_uav_tclass;
            }
        }
        else
            ID3D12Device2_CreateConstantBufferView(dev->host_dev, NULL, host_dst);

        if (uav_tclass == XS_TCLASS_RAW)
        {
            bool is_tex_uav = (pdesc && pdesc->ViewDimension != D3D12_UAV_DIMENSION_UNKNOWN
                    && pdesc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER)
                    || ((!pdesc || pdesc->ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN)
                        && res && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER);
            if (is_tex_uav)
            {
                DXGI_FORMAT eff_fmt = (stored_fmt != DXGI_FORMAT_UNKNOWN)
                        ? stored_fmt
                        : (res ? xs_sanitize_format(res->desc.Format) : DXGI_FORMAT_UNKNOWN);
                uav_tclass = xs_dxgi_tex_tclass(eff_fmt);
                if (eff_fmt == DXGI_FORMAT_R32G32_UINT || eff_fmt == DXGI_FORMAT_R32G32_SINT
                        || eff_fmt == DXGI_FORMAT_R32G32_FLOAT)
                {
                    xs_desc_get_atomic64_alias(dev, res, pdesc, &typed_view);
                    if (typed_view.resource && eff_fmt == DXGI_FORMAT_R32G32_FLOAT)
                        uav_tclass = XS_TCLASS_FLOAT;
                }
                if (dev->packed_b5_uav && eff_fmt == DXGI_FORMAT_B5G5R5A1_UNORM && res && res->host_res)
                {
                    D3D12_RESOURCE_DESC host_desc = ID3D12Resource_GetDesc(res->host_res);
                    if (host_desc.Format == DXGI_FORMAT_B5G5R5A1_UNORM
                            && (host_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                        uav_tclass = XS_TCLASS_PACKED_B5;
                }
            }
        }

        h->entries[idx].kind = XS_DESC_UAV;
        h->entries[idx].res = res;
        h->entries[idx].raw_copy = res && res->is_raw_placed;
        h->entries[idx].explicit_owner = (res && !res->is_raw_placed) ? res : NULL;
        if (h->entries[idx].raw_copy)
        {
            enum xs_raw_at at = h->is_detached ? XS_RAW_AT_DETACHED
                    : (h->ring_pt && idx >= XS_DESC_RING_BASE) ? XS_RAW_AT_RING : XS_RAW_AT_STATIC;
            InterlockedIncrement(&dev->raw_stat_views[at]);
        }
        h->entries[idx].is_buf_srv = false;
        h->entries[idx].staged_host_va = 0;
        h->entries[idx].staged_host_sz = 0;
        h->entries[idx].staged_host_idx = xs_desc_watch_accept_created() ? host_idx : 0;
        h->entries[idx].staged_pool_gen = xs_desc_watch_accept_created() ? xs_desc_host_pool_gen(h, host_idx) : 0;
        h->entries[idx].uav_twin_kind = uav_twin_kind;
        h->entries[idx].elem_stride = uav_elem_stride;
        if (desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER && res && res->host_res)
            records = (desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW)
                    ? min((UINT64)desc->Buffer.NumElements * 4u, UINT_MAX) : desc->Buffer.NumElements;
        h->entries[idx].buffer_records = records;
        h->entries[idx].typed_view = typed_view;
        h->entries[idx].typed_tclass = uav_tclass;
        h->entries[idx].slot_meta = xs_desc_install_twin_locked(dev, h, host_idx,
                uav_elem_stride, uav_sub_off, &typed_view, uav_tclass);
        h->entries[idx].gpu_va = placed_va ? placed_va : (res ? res->xbox_va : 0);
        h->entries[idx].format = stored_fmt;
        xs_desc_set_slot_meta(h, idx, host_idx, h->entries[idx].slot_meta, h->entries[idx].buffer_records);
        if ((h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && !counter
                && ((res && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
                || (!res && pdesc && pdesc->ViewDimension >= D3D12_UAV_DIMENSION_TEXTURE1D
                    && pdesc->ViewDimension <= D3D12_UAV_DIMENSION_TEXTURE3D)))
            immutable = xs_texture_token(h, idx, res, pdesc, true);
        stamp_shadow_token_at(h, idx, detached_ptr, snap_h, immutable);
        if (xs_desc_watch_accept_created())
            xs_desc_note_synced_watch_slot_locked(dev, h, idx,
                    (const UINT32 *)(h->shadow_cpu + (SIZE_T)idx * h->xbox_inc),
                    host_idx, h->entries[idx].staged_pool_gen);
    }
        xs_desc_unlock_pages(dev, &guard);
    }
}

void xs_desc_create_uav(struct xs_device *dev, struct xs_resource *res, struct xs_resource *counter,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_uav_ex(dev, res, counter, desc, 0, 0, dst);
}

void xs_desc_create_placed_uav_x(struct xs_device *dev, struct xs_resource *res,
        const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC std_desc;
    struct xs_resource *counter = NULL;
    bool res_ref = false;
    if (!desc)
    {
        xs_desc_create_uav_ex(dev, res, NULL, NULL, 0, 0, dst);
        return;
    }
    if (!res && desc->ResourceLocation)
    {
        res = xs_va_lookup_addref(dev, desc->ResourceLocation, NULL);
        res_ref = (res != NULL);
    }
    if (desc->CounterResourceLocation)
        counter = xs_va_lookup_addref(dev, desc->CounterResourceLocation, NULL);

    memset(&std_desc, 0, sizeof(std_desc));
    std_desc.Format = xs_sanitize_format(desc->Format);
    std_desc.ViewDimension = desc->ViewDimension;
    memcpy(&std_desc.Buffer, &desc->Buffer, sizeof(std_desc) - offsetof(D3D12_UNORDERED_ACCESS_VIEW_DESC, Buffer));
    xs_desc_create_uav_ex(dev, res, counter, &std_desc, desc->ResourceLocation, desc->CounterResourceLocation, dst);
    if (counter) IUnknown_Release((IUnknown *)counter);
    if (res_ref) IUnknown_Release((IUnknown *)res);
}

void xs_desc_create_placed_raw_uav_x(struct xs_device *dev, const D3D12_RESOURCE_DESC *rdesc,
        const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC std_desc;
    struct xs_resource *res = NULL, *counter = NULL;
    bool raw_ref = false;
    if (!desc)
    {
        xs_desc_create_uav_ex(dev, NULL, NULL, NULL, 0, 0, dst);
        return;
    }

    memset(&std_desc, 0, sizeof(std_desc));
    std_desc.Format = xs_sanitize_format(desc->Format);
    std_desc.ViewDimension = desc->ViewDimension;
    memcpy(&std_desc.Buffer, &desc->Buffer, sizeof(std_desc) - offsetof(D3D12_UNORDERED_ACCESS_VIEW_DESC, Buffer));

    if (desc->ResourceLocation)
    {
        if (rdesc && rdesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            D3D12_RESOURCE_DESC uav_rdesc = *rdesc;
            uav_rdesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            res = xs_resource_get_or_create_raw(dev, desc->ResourceLocation, &uav_rdesc, std_desc.Format, 0);
            raw_ref = (res != NULL);
        }
        else
        {
            res = xs_va_lookup_addref(dev, desc->ResourceLocation, NULL);
            raw_ref = (res != NULL);
        }
    }
    if (desc->CounterResourceLocation)
        counter = xs_va_lookup_addref(dev, desc->CounterResourceLocation, NULL);

    xs_desc_create_uav_ex(dev, res, counter, &std_desc, desc->ResourceLocation, desc->CounterResourceLocation, dst);
    if (counter) IUnknown_Release((IUnknown *)counter);
    if (raw_ref) IUnknown_Release((IUnknown *)res);
}

void xs_desc_create_rtv(struct xs_device *dev, struct xs_resource *res,
        const D3D12_RENDER_TARGET_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    D3D12_RENDER_TARGET_VIEW_DESC clean;
    const D3D12_RENDER_TARGET_VIEW_DESC *pdesc = NULL;
    BYTE *detached_ptr = NULL;

    if (!xs_desc_resolve_or_alloc_cpu(dev, dst, D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
            &h, &idx, &host_dst, &detached_ptr))
        return;

    if (res && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        __atomic_store_n(&res->gpu_written, true, __ATOMIC_RELEASE);

    if (desc)
    {
        clean = *desc;
        clean.Format = xs_sanitize_format(desc->Format);
        pdesc = &clean;
    }

    {
        struct xs_desc_lock_guard guard;
        UINT32 xpage = idx >> XS_DESC_PAGE_SHIFT;
        xs_desc_lock_pages(dev, h->heap_id, xpage, xpage, &guard);
        if ((res && res->host_res) || pdesc)
            ID3D12Device2_CreateRenderTargetView(dev->host_dev, res ? res->host_res : NULL, pdesc, host_dst);

        h->entries[idx].kind = XS_DESC_RTV;
        h->entries[idx].res = res;
        h->entries[idx].format = pdesc ? pdesc->Format : (res ? res->desc.Format : DXGI_FORMAT_UNKNOWN);
        stamp_shadow_token_at(h, idx, detached_ptr, NULL, NULL);
        xs_desc_unlock_pages(dev, &guard);
    }
}

void xs_desc_create_dsv(struct xs_device *dev, struct xs_resource *res,
        const D3D12_DEPTH_STENCIL_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    D3D12_DEPTH_STENCIL_VIEW_DESC clean;
    const D3D12_DEPTH_STENCIL_VIEW_DESC *pdesc = NULL;
    BYTE *detached_ptr = NULL;

    if (!xs_desc_resolve_or_alloc_cpu(dev, dst, D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
            &h, &idx, &host_dst, &detached_ptr))
        return;

    if (res && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        __atomic_store_n(&res->gpu_written, true, __ATOMIC_RELEASE);

    if (desc)
    {
        clean = *desc;
        clean.Format = xs_sanitize_format(desc->Format);
        pdesc = &clean;
    }

    {
        struct xs_desc_lock_guard guard;
        UINT32 xpage = idx >> XS_DESC_PAGE_SHIFT;
        xs_desc_lock_pages(dev, h->heap_id, xpage, xpage, &guard);
        if ((res && res->host_res) || pdesc)
            ID3D12Device2_CreateDepthStencilView(dev->host_dev, res ? res->host_res : NULL, pdesc, host_dst);

        h->entries[idx].kind = XS_DESC_DSV;
        h->entries[idx].res = res;
        h->entries[idx].format = pdesc ? pdesc->Format : (res ? res->desc.Format : DXGI_FORMAT_UNKNOWN);
        stamp_shadow_token_at(h, idx, detached_ptr, NULL, NULL);
        xs_desc_unlock_pages(dev, &guard);
    }
}

void xs_desc_create_sampler(struct xs_device *dev, const D3D12_SAMPLER_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    struct xs_desc_heap *h = NULL, *snap_h = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0};
    BYTE *detached_ptr = NULL;

    if (!desc || !xs_desc_resolve_or_alloc_cpu(dev, dst, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
            &h, &idx, &host_dst, &detached_ptr))
        return;
    if (!h->is_detached && !(h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
        snap_h = xs_desc_get_detached_heap(dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

    {
        struct xs_desc_lock_guard guard;
        UINT32 xpage = idx >> XS_DESC_PAGE_SHIFT;
        xs_desc_lock_pages(dev, h->heap_id, xpage, xpage, &guard);
        ID3D12Device2_CreateSampler(dev->host_dev, desc, host_dst);
        h->entries[idx].kind = XS_DESC_SAMPLER;
        h->entries[idx].is_buf_srv = false;
        stamp_shadow_token_at(h, idx, detached_ptr, snap_h, NULL);
        xs_desc_unlock_pages(dev, &guard);
    }
}

void xs_desc_create_sampler_x(struct xs_device *dev, const D3D12XBOX_SAMPLER_DESC *desc,
        D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    /* D3D12XBOX_SAMPLER_DESC (GDK d3d12_xs.h): FilterMag/FilterMin are POINT 0, BILINEAR 1, ANISO_POINT 2,
     * ANISO_BILINEAR 3; FilterMip is NONE 0, POINT 1, LINEAR 2; FilterMode is LERP 0, MIN 1, MAX 2 (a reduction,
     * not a comparison). The console compares when the sampling instruction asks for it, with ComparisonFunc. */
    static LONG s_cls[6];
    D3D12_SAMPLER_DESC s;
    UINT min_lin, mag_lin, mip_lin, red, aniso;
    D3D12_TEXTURE_ADDRESS_MODE am[3];
    UINT k;
    if (!desc) return;
    memset(&s, 0, sizeof(s));
    aniso = desc->FilterMag >= 2 || desc->FilterMin >= 2;
    min_lin = desc->FilterMin & 1;
    mag_lin = desc->FilterMag & 1;
    mip_lin = desc->FilterMip == 2;
    if (desc->FilterMode == 1) red = D3D12_FILTER_REDUCTION_TYPE_MINIMUM;
    else if (desc->FilterMode == 2) red = D3D12_FILTER_REDUCTION_TYPE_MAXIMUM;
    else if (desc->ComparisonFunc >= D3D12_COMPARISON_FUNC_LESS && desc->ComparisonFunc <= D3D12_COMPARISON_FUNC_GREATER_EQUAL)
        red = D3D12_FILTER_REDUCTION_TYPE_COMPARISON;
    else red = D3D12_FILTER_REDUCTION_TYPE_STANDARD;
    s.Filter = aniso ? (D3D12_FILTER)(0x55u | (red << 7))
            : (D3D12_FILTER)((min_lin << 4) | (mag_lin << 2) | mip_lin | (red << 7));
    am[0] = desc->AddressU; am[1] = desc->AddressV; am[2] = desc->AddressW;
    for (k = 0; k < 3; ++k)
        if (am[k] < D3D12_TEXTURE_ADDRESS_MODE_WRAP || am[k] > D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE)
            am[k] = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.AddressU = am[0]; s.AddressV = am[1]; s.AddressW = am[2];
    s.MipLODBias = desc->MipLODBias == desc->MipLODBias ? desc->MipLODBias : 0.0f;   /* NaN -> 0 */
    s.MaxAnisotropy = !aniso ? 1 : desc->MaxAnisotropy < 1 ? 1 : desc->MaxAnisotropy > 16 ? 16 : desc->MaxAnisotropy;
    s.ComparisonFunc = red == D3D12_FILTER_REDUCTION_TYPE_COMPARISON ? desc->ComparisonFunc : D3D12_COMPARISON_FUNC_NEVER;
    memcpy(s.BorderColor, desc->BorderColor, sizeof(s.BorderColor));
    s.MinLOD = desc->MinLOD == desc->MinLOD ? desc->MinLOD : 0.0f;
    s.MaxLOD = desc->MaxLOD == desc->MaxLOD ? desc->MaxLOD : D3D12_FLOAT32_MAX;
    if (desc->FilterMip == 0) s.MaxLOD = s.MinLOD;                                   /* no mip filter: one level */
    k = aniso ? 0 : red == D3D12_FILTER_REDUCTION_TYPE_COMPARISON ? 1 : red >= D3D12_FILTER_REDUCTION_TYPE_MINIMUM ? 2
            : (min_lin && mag_lin) ? 3 : (!min_lin && !mag_lin) ? 4 : 5;
    if (InterlockedIncrement(&s_cls[k]) == 1)
        WARN("CreateSamplerX: first %s sampler (mag=%u min=%u mip=%u mode=%u cmp=%u aniso=%u lod=[%g,%g])\n",
                k == 0 ? "anisotropic" : k == 1 ? "comparison" : k == 2 ? "min/max" : k == 3 ? "linear" : k == 4 ? "point" : "mixed",
                desc->FilterMag, desc->FilterMin, desc->FilterMip, desc->FilterMode, (UINT)desc->ComparisonFunc,
                desc->MaxAnisotropy, desc->MinLOD, desc->MaxLOD);
    xs_desc_create_sampler(dev, &s, dst);
}

/* Copy self-contained buffer records and immutable texture tokens as guest
 * bytes. Table sync sees the copy at bind and the watch publishes late writes. */
static bool xs_desc_copy_watched_view(struct xs_device *dev, struct xs_desc_heap *dst_heap,
        UINT32 dst_index, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src)
{
    UINT32 words[XS_DESC_INC_CBV_SRV_UAV / sizeof(UINT32)];

    if (__atomic_load_n(&dev->deferred_view_heap, __ATOMIC_ACQUIRE) != dst_heap)
        return false;
    if (!xs_desc_read_records(words, (const void *)src.ptr, sizeof(words)))
        return false;
    if (words[0] == XS_DESC_TOKEN_MAGIC)
    {
        /* Immutable pages stay allocated through device teardown. */
        const struct xs_texture_view_page *page = __atomic_load_n(&dev->texture_view_pages, __ATOMIC_ACQUIRE);

        if (dst_index >= xs_desc_identity_slots(dst_heap)
                && (!dst_heap->ring_pt || (dst_index >> XS_DESC_PAGE_SHIFT) >= XS_DESC_MAX_XBOX_PAGES
                    || !__atomic_load_n(&dst_heap->ring_pt[dst_index >> XS_DESC_PAGE_SHIFT], __ATOMIC_ACQUIRE)))
            return false;
        while (page && page->heap->heap_id != words[1]) page = page->next;
        if (!page || words[2] >= ARRAY_SIZE(page->views)
                || words[3] != __atomic_load_n(&page->heap->entries[words[2]].gen, __ATOMIC_ACQUIRE)
                || __atomic_load_n(&page->heap->entries[words[2]].raw_copy, __ATOMIC_RELAXED))
            return false;
    }
    else
    {
        struct xs_desc_heap *src_heap;
        UINT32 src_index;

        if (dst_index >= xs_desc_identity_slots(dst_heap) || !(xs_is_native_cbv(words) || xs_is_buffer_srv(words)))
            return false;
        /* An interior handle exposes only the first 16 bytes. Keep the
         * eager publication side effect for other shader-visible heaps. */
        if (xs_desc_resolve_cpu_in_heap(dev, src, &src_heap, &src_index, NULL)
                && (src_heap->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
                    || src.ptr != (UINT_PTR)(src_heap->shadow_cpu + (SIZE_T)src_index * src_heap->xbox_inc)
                    || (src_heap != dst_heap && (src_heap->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))))
            return false;
    }

    memcpy((void *)dst.ptr, words, sizeof(words));
    return true;
}

void xs_desc_copy_simple(struct xs_device *dev, UINT count,
        D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src,
        D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    struct xs_desc_heap *dh = NULL, *sh = NULL;
    UINT32 di = 0, si = 0, inc = xbox_inc_for_type(type);
    D3D12_CPU_DESCRIPTOR_HANDLE host_dst = {0}, host_src = {0};
    bool in_dst, in_src;

    if (!count) return;
    in_dst = xs_desc_resolve_cpu_in_heap(dev, dst, &dh, &di, NULL);
    if (in_dst && count == 1 && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            && dst.ptr == (UINT_PTR)(dh->shadow_cpu + (SIZE_T)di * dh->xbox_inc)
            && xs_desc_copy_watched_view(dev, dh, di, dst, src))
        return;
    in_src = xs_desc_resolve_cpu_in_heap(dev, src, &sh, &si, &host_src);

    if (in_dst && in_src && dst.ptr == (UINT_PTR)(dh->shadow_cpu + (SIZE_T)di * dh->xbox_inc)
            && src.ptr == (UINT_PTR)(sh->shadow_cpu + (SIZE_T)si * sh->xbox_inc))
    {
        UINT k;
        if (di + count > dh->desc.NumDescriptors) count = dh->desc.NumDescriptors - di;
        if (si + count > sh->desc.NumDescriptors) count = sh->desc.NumDescriptors - si;

        if (xs_draw_prof_enabled()) __atomic_fetch_add(&xs_dp_calls[13], 1, __ATOMIC_RELAXED);
        {
            struct xs_desc_lock_guard guard;
            UINT32 s0 = si >> XS_DESC_PAGE_SHIFT, s1 = (count ? si + count - 1u : si) >> XS_DESC_PAGE_SHIFT;
            UINT32 d0 = di >> XS_DESC_PAGE_SHIFT, d1 = (count ? di + count - 1u : di) >> XS_DESC_PAGE_SHIFT;
            xs_desc_lock_two_ranges(dev, sh->heap_id, s0, s1, dh->heap_id, d0, d1, &guard);
        /* A CPU memcpy can update the guest slot just before CopyDescriptorsSimple.
         * Resolve those bytes before copying the host handle and its cached metadata. */
        xs_desc_scan_slot_range_locked(dev, sh, si, si + count);
        if (count && dh->table_cache)
        {
            UINT32 page, last_page = (di + count - 1) >> XS_DESC_PAGE_SHIFT;

            for (page = di >> XS_DESC_PAGE_SHIFT; page <= last_page; ++page)
                xs_desc_invalidate_table_slot(dh, page << XS_DESC_PAGE_SHIFT);
        }
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && (xs_texture_hold_enabled()
                || xs_desc_pending_texture_range(sh, si, count) || xs_desc_pending_texture_range(dh, di, count)))
        {
            memcpy(dh->shadow_cpu + (SIZE_T)di * dh->xbox_inc,
                    sh->shadow_cpu + (SIZE_T)si * sh->xbox_inc,
                    (SIZE_T)count * dh->xbox_inc);
            for (k = 0; k < count; ++k)
                xs_desc_sync_slot_at_locked(dev, dh, di + k,
                        (const UINT32 *)(dh->shadow_cpu + (SIZE_T)(di + k) * dh->xbox_inc), false, ~0u, NULL);
            xs_desc_unlock_pages(dev, &guard);
            return;
        }
        {
            /* Host slots are only contiguous below XS_DESC_RING_BASE in paged heaps */
            UINT32 d_usable = xs_desc_identity_slots(dh), s_usable = xs_desc_identity_slots(sh);
            if (di + count <= d_usable && si + count <= s_usable)
            {
                host_dst.ptr = dh->host_cpu_start.ptr + (SIZE_T)di * dh->host_inc;
                ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, count, host_dst, host_src, type);
            }
            else
            {
                for (k = 0; k < count; ++k)
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE hd, hs;
                    hd.ptr = dh->host_cpu_start.ptr + (SIZE_T)xs_desc_host_index(dh, di + k) * dh->host_inc;
                    hs.ptr = sh->host_cpu_start.ptr + (SIZE_T)xs_desc_host_index(sh, si + k) * sh->host_inc;
                    ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, 1, hd, hs, type);
                }
            }
        }
        for (k = 0; k < count; ++k)
        {
            UINT32 old_gen = dh->entries[di + k].gen;
            dh->entries[di + k] = sh->entries[si + k];
            dh->entries[di + k].gen = old_gen;
        }
        memcpy(dh->shadow_cpu + (SIZE_T)di * dh->xbox_inc,
               sh->shadow_cpu + (SIZE_T)si * sh->xbox_inc,
               (SIZE_T)count * dh->xbox_inc);
        for (k = 0; k < count; ++k)
        {
            const UINT32 *dw = (const UINT32 *)(dh->shadow_cpu + (SIZE_T)(di + k) * dh->xbox_inc);
            struct xs_desc_entry *de = &dh->entries[di + k];
            UINT32 host_idx = xs_desc_host_index(dh, di + k);
            if (de->kind == XS_DESC_CBV)
            {
                UINT32 st = de->elem_stride ? de->elem_stride : 16u;
                de->typed_view = (struct xs_typed_view){0};
                de->typed_tclass = XS_TCLASS_RAW;
                de->slot_meta = XS_SLOT_META_RAW(st, 0u, true);
            }
            else
            {
                UINT32 sub_off = xs_desc_extract_sub16(de->slot_meta);
                de->slot_meta = xs_desc_install_twin_locked(dev, dh, host_idx,
                        de->elem_stride, sub_off, &de->typed_view, de->typed_tclass);
            }
            xs_desc_set_slot_meta(dh, di + k, host_idx, de->slot_meta, de->buffer_records);
            de->staged_host_idx = host_idx;
            de->staged_pool_gen = xs_desc_host_pool_gen(dh, host_idx);
            de->staged_q_gen = xs_desc_staged_q_gen(dev, de->staged_host_va);
            if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && (xs_is_cbv(dw) || xs_is_buffer_srv(dw)))
            {
                /* The title may have written these four words directly into the source heap. */
                xs_desc_sync_slot_locked(dev, dh, di + k, false);
                de->mirrored_src_heap_id = 0;
                de->mirrored_src_idx = 0;
                de->mirrored_src_gen = 0;
            }
            else if (dw[0] == XS_DESC_TOKEN_MAGIC)
            {
                de->mirrored_src_heap_id = dw[1];
                de->mirrored_src_idx = dw[2];
                de->mirrored_src_gen = dw[3];
                if (xs_desc_watch_accept_created() && !de->staged_host_va)
                    xs_desc_note_synced_watch_slot_locked(dev, dh, di + k, dw, host_idx, de->staged_pool_gen);
            }
            else
            {
                de->mirrored_src_heap_id = sh->heap_id;
                de->mirrored_src_idx = si + k;
                de->mirrored_src_gen = sh->entries[si + k].gen;
            }
        }
        xs_desc_unlock_pages(dev, &guard);
        }
        return;
    }

    /* Per-descriptor path when src and/or dst refers to freestanding off-heap CPU descriptors */
    {
        UINT k;
        SIZE_T tok_copy_sz = (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) ? 32u : sizeof(struct xs_desc_token);
        for (k = 0; k < count; ++k)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE dk, sk, hd = {0}, hs = {0};
            struct xs_desc_heap *dkh = NULL, *skh = NULL;
            UINT32 dki = 0, ski = 0;

            dk.ptr = dst.ptr + (SIZE_T)k * inc;
            sk.ptr = src.ptr + (SIZE_T)k * inc;
            if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
                    && xs_ptr_is_readable((const void *)(uintptr_t)sk.ptr, 16u))
            {
                UINT32 sd[4];
                memcpy(sd, (const void *)(uintptr_t)sk.ptr, sizeof(sd));
                /* A standalone token is a value too. Resolve its generation while
                 * holding the destination stripe, excluding raw retirement. */
                if (xs_is_cbv(sd) || xs_is_buffer_srv(sd) || (!in_src && sd[0] == XS_DESC_TOKEN_MAGIC))
                {
                    SIZE_T bytes = xs_ptr_is_readable((const void *)sk.ptr, inc) ? inc : sizeof(sd);
                    if (in_src && src.ptr != (UINT_PTR)(sh->shadow_cpu + (SIZE_T)si * sh->xbox_inc))
                        bytes = sizeof(sd);
                    if (xs_desc_resolve_cpu_in_heap(dev, dk, &dkh, &dki, &hd))
                    {
                        UINT_PTR slot = (UINT_PTR)(dkh->shadow_cpu + (SIZE_T)dki * dkh->xbox_inc);
                        if (dk.ptr != slot)
                        {
                            if (dk.ptr - slot > dkh->xbox_inc - sizeof(sd)) continue;
                            bytes = sizeof(sd);
                        }
                        {
                            struct xs_desc_lock_guard guard;
                            UINT32 dp_page = dki >> XS_DESC_PAGE_SHIFT;
                            xs_desc_lock_pages(dev, dkh->heap_id, dp_page, dp_page, &guard);
                            memmove((void *)dk.ptr, (const void *)sk.ptr, bytes);
                            if (dk.ptr == slot) xs_desc_sync_slot_locked(dev, dkh, dki, true);
                            xs_desc_unlock_pages(dev, &guard);
                        }
                    }
                    else if (xs_ptr_is_writable((void *)dk.ptr, bytes))
                    {
                        memmove((void *)dk.ptr, (const void *)sk.ptr, bytes);
                    }
                    else if (bytes > sizeof(sd) && xs_ptr_is_writable((void *)dk.ptr, sizeof(sd)))
                        memcpy((void *)dk.ptr, sd, sizeof(sd));
                    continue;
                }
            }
            if (!xs_desc_resolve_cpu(dev, sk, &skh, &ski, &hs))
                continue;

            if (xs_desc_resolve_cpu_in_heap(dev, dk, &dkh, &dki, &hd))
            {
                UINT32 host_idx = (hd.ptr - dkh->host_cpu_start.ptr) / dkh->host_inc;
                struct xs_desc_lock_guard guard;
                xs_desc_lock_two_ranges(dev, skh->heap_id, ski >> XS_DESC_PAGE_SHIFT, ski >> XS_DESC_PAGE_SHIFT,
                        dkh->heap_id, dki >> XS_DESC_PAGE_SHIFT, dki >> XS_DESC_PAGE_SHIFT, &guard);
                if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                {
                    const UINT32 *sdw = (const UINT32 *)(skh->shadow_cpu + (SIZE_T)ski * skh->xbox_inc);
                    if (xs_texture_hold_enabled() || xs_is_cbv(sdw) || xs_is_buffer_srv(sdw)
                            || xs_desc_has_pending_texture(skh, ski) || xs_desc_has_pending_texture(dkh, dki))
                    {
                        memcpy(dkh->shadow_cpu + (SIZE_T)dki * dkh->xbox_inc, sdw, dkh->xbox_inc);
                        xs_desc_sync_slot_at_locked(dev, dkh, dki,
                                (const UINT32 *)(dkh->shadow_cpu + (SIZE_T)dki * dkh->xbox_inc),
                                false, host_idx, NULL);
                        xs_desc_unlock_pages(dev, &guard);
                        continue;
                    }
                }
                xs_desc_invalidate_table_slot(dkh, dki);
                ID3D12Device2_CopyDescriptorsSimple(dev->host_dev, 1, hd, hs, type);
                {
                    UINT32 old_gen = dkh->entries[dki].gen;
                    dkh->entries[dki] = skh->entries[ski];
                    dkh->entries[dki].gen = old_gen;
                }
                dkh->entries[dki].mirrored_src_heap_id = skh->heap_id;
                dkh->entries[dki].mirrored_src_idx = ski;
                dkh->entries[dki].mirrored_src_gen = skh->entries[ski].gen;
                if (dkh->entries[dki].kind == XS_DESC_CBV)
                {
                    UINT32 st = dkh->entries[dki].elem_stride ? dkh->entries[dki].elem_stride : 16u;
                    dkh->entries[dki].typed_view = (struct xs_typed_view){0};
                    dkh->entries[dki].typed_tclass = XS_TCLASS_RAW;
                    dkh->entries[dki].slot_meta = XS_SLOT_META_RAW(st, 0u, true);
                }
                else
                {
                    UINT32 sub_off = xs_desc_extract_sub16(dkh->entries[dki].slot_meta);
                    dkh->entries[dki].slot_meta = xs_desc_install_twin_locked(dev, dkh, host_idx,
                            dkh->entries[dki].elem_stride, sub_off,
                            &dkh->entries[dki].typed_view, dkh->entries[dki].typed_tclass);
                }
                xs_desc_set_slot_meta(dkh, dki, host_idx, dkh->entries[dki].slot_meta, dkh->entries[dki].buffer_records);
                dkh->entries[dki].staged_host_idx = host_idx;
                dkh->entries[dki].staged_pool_gen = xs_desc_host_pool_gen(dkh, host_idx);
                dkh->entries[dki].staged_q_gen = xs_desc_staged_q_gen(dev, dkh->entries[dki].staged_host_va);
                memcpy(dkh->shadow_cpu + (SIZE_T)dki * dkh->xbox_inc,
                       skh->shadow_cpu + (SIZE_T)ski * skh->xbox_inc,
                       dkh->xbox_inc);
                if (xs_desc_watch_accept_created() && !dkh->entries[dki].staged_host_va)
                    xs_desc_note_synced_watch_slot_locked(dev, dkh, dki,
                            (const UINT32 *)(dkh->shadow_cpu + (SIZE_T)dki * dkh->xbox_inc),
                            host_idx, dkh->entries[dki].staged_pool_gen);
                xs_desc_unlock_pages(dev, &guard);
            }
            else if (xs_ptr_is_writable((void *)(uintptr_t)dk.ptr, tok_copy_sz))
            {
                memcpy((void *)(uintptr_t)dk.ptr,
                       skh->shadow_cpu + (SIZE_T)ski * skh->xbox_inc,
                       tok_copy_sz);
            }
        }
    }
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

static void xs_desc_refresh_rt(struct xs_device *dev, struct xs_desc_heap *h)
{
    if (h && h->stride_ptr && h->stride_elems == XS_RT_VIEW_END)
    {
        UINT count = xs_rt_refresh_views(dev, h->stride_ptr + XS_RT_VIEW_BASE, &h->rt_generation);
        xs_stride_mark_dirty_range(h, XS_RT_VIEW_BASE, count);
    }
}

bool xs_desc_has_dirty_stride(struct xs_device *dev)
{
    struct xs_desc_heap *const *heaps;
    UINT32 i, count;
    bool locked, dirty = false;

    if (!dev || (!dev->has_vram_stride_buf && !xs_hw_rt_requested())) return false;
    heaps = desc_heap_list(dev, &count, &locked);
    for (i = 0; i < count; ++i)
    {
        struct xs_desc_heap *h = heaps[i];
        xs_desc_refresh_rt(dev, h);
        if (h && h->stride_vram && xs_stride_pending(h))
        {
            dirty = true;
            break;
        }
    }
    if (locked) LeaveCriticalSection(&dev->lock);
    return dirty;
}

bool xs_desc_flush_stride_bufs(struct xs_device *dev, struct xs_upload_recording *upload, bool *recorded)
{
    struct xs_desc_heap *dirty_heaps[16];
    struct xs_desc_heap *const *heaps;
    UINT32 i, count, n_dirty = 0;
    bool locked, ok = true;
    D3D12_RESOURCE_STATES shader_state;

    if (!dev || !dev->has_vram_stride_buf || !upload || upload->type == D3D12_COMMAND_LIST_TYPE_COPY)
        return true;

    AcquireSRWLockShared(&dev->desc_global_lock);
    heaps = desc_heap_list(dev, &count, &locked);
    for (i = 0; i < count && n_dirty < ARRAY_SIZE(dirty_heaps); ++i)
    {
        struct xs_desc_heap *h = heaps[i];
        xs_desc_refresh_rt(dev, h);
        if (h && h->stride_vram && h->stride_buf && h->stride_ptr
                && xs_stride_pending(h))
        {
            InterlockedIncrement(&h->hdr.m_RefCount);
            dirty_heaps[n_dirty++] = h;
        }
    }
    if (locked) LeaveCriticalSection(&dev->lock);
    ReleaseSRWLockShared(&dev->desc_global_lock);

    if (!n_dirty) return true;

    shader_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
            | (upload->type == D3D12_COMMAND_LIST_TYPE_DIRECT ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : 0);

    for (i = 0; i < n_dirty; ++i)
    {
        struct xs_desc_heap *h = dirty_heaps[i];
        UINT32 n_pages = (h->stride_elems + 1023u) >> 10;
        UINT32 n_words = (n_pages + 63u) >> 6;
        UINT64 total_bytes = (UINT64)h->stride_elems * sizeof(UINT32);
        UINT64 masks[ARRAY_SIZE(h->stride_dirty[0].pages)] = {0};
        UINT32 j, w, any = 0;
        ID3D12GraphicsCommandList *list;
        D3D12_RESOURCE_BARRIER b = {0};

        if (n_words > ARRAY_SIZE(masks)) n_words = ARRAY_SIZE(masks);
        if (!ok)
        {
            xs_dh_Release(h);
            continue;
        }
        list = xs_get_upload_list(upload);
        if (!list)
        {
            ok = false;
            xs_dh_Release(h);
            continue;
        }
        /* Populate any newly mapped pages before publishing stride_ptr's page table
         * to the GPU so shaders never observe a mapping to a still-null host page.
         * Holding h->page_lock shared prevents xs_desc_map_page from mutating the page
         * table without blocking recording threads on desc_global_lock. */
        for (;;)
        {
            if (__atomic_load_n(&h->pending_count, __ATOMIC_ACQUIRE))
                xs_desc_flush_pending_pages(dev, h);
            AcquireSRWLockShared(&h->page_lock);
            if (!h->pending_head) break;
            ReleaseSRWLockShared(&h->page_lock);
        }
        if (h->stride_vram && h->stride_buf && h->stride_ptr)
        {
            /* Claim the notification before draining the pages. A writer
             * racing a page exchange is either included or leaves a new
             * notification for the next submit. Merge before copying. */
            for (j = 0; j < ARRAY_SIZE(h->stride_dirty); ++j)
            {
                struct xs_stride_dirty *dirty = &h->stride_dirty[j];

                if (!__atomic_exchange_n(&dirty->pending, 0, __ATOMIC_ACQUIRE)) continue;
                for (w = 0; w < n_words; ++w)
                {
                    masks[w] |= __atomic_exchange_n(&dirty->pages[w], 0, __ATOMIC_ACQUIRE);
                    if (masks[w]) any = 1;
                }
            }
        }
        if (!any)
        {
            ReleaseSRWLockShared(&h->page_lock);
            xs_dh_Release(h);
            continue;
        }
        {
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = h->stride_buf;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = h->stride_gpu_init ? shader_state : D3D12_RESOURCE_STATE_COMMON;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);

            {
                UINT64 batch_storage[1024]; /* >= sizeof(struct xs_watch_copy_batch) */
                UINT32 p = 0;
                xs_upload_batch_begin(batch_storage, sizeof(batch_storage));
                while (p < n_pages)
                {
                    UINT32 run_start, run_end;
                    UINT64 byte_off, byte_len;

                    while (p < n_pages && !(masks[p >> 6] & (1ull << (p & 63u))))
                    {
                        if ((p & 63u) == 0 && !masks[p >> 6]) p += 64u;
                        else ++p;
                    }
                    if (p >= n_pages) break;
                    run_start = p;
                    while (p < n_pages && (p - run_start) < 256u && (masks[p >> 6] & (1ull << (p & 63u))))
                        ++p;
                    run_end = p;
                    byte_off = (UINT64)run_start * 4096ull;
                    byte_len = (UINT64)(run_end - run_start) * 4096ull;
                    if (byte_off >= total_bytes) break;
                    if (byte_off + byte_len > total_bytes) byte_len = total_bytes - byte_off;
                    if (!xs_stage_sparse_upload(dev, list, h->stride_buf, byte_off,
                            (const BYTE *)h->stride_ptr + byte_off, (SIZE_T)byte_len))
                    {
                        UINT32 rp;
                        for (rp = run_start; rp < n_pages; ++rp)
                            if (masks[rp >> 6] & (1ull << (rp & 63u)))
                                xs_stride_mark_dirty(h, rp << 10);
                        ok = false;
                        break;
                    }
                }
                xs_upload_batch_end(batch_storage);
            }
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = shader_state;
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
            if (ok)
            {
                h->stride_gpu_init = true;
                *recorded = true;
            }
        }
        ReleaseSRWLockShared(&h->page_lock);
        xs_dh_Release(h);
    }
    return ok;
}

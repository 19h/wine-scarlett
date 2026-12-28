/* Scarlett acceleration structure builder integration.
 * The builder ABI is separate from ID3D12GraphicsCommandList4. */
#include "d3d12_xs_private.h"
#include "wine/exception.h"
#include "wine/rbtree.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

typedef D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC xs_build;
typedef D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS xs_inputs;
typedef D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO xs_sizes;
typedef D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE xs_copy_mode;

struct xs_rt_stream
{
    SIZE_T size;
    const void *data;
};

struct xs_rt_batch
{
    xs_build desc;
    UINT count;
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *post;
    struct xs_rt_stream stream;
};

C_ASSERT(sizeof(struct xs_rt_batch) == 80);
C_ASSERT(sizeof(xs_build) == 48);
C_ASSERT(sizeof(D3D12_RAYTRACING_GEOMETRY_DESC) == 56);

static void (WINAPI *original_sizes)(void *, const xs_inputs *, const struct xs_rt_stream *, xs_sizes *);
static void (WINAPI *original_build)(void *, struct xs_cmd_list *, UINT, const struct xs_rt_batch *);
static HRESULT (WINAPI *original_rehydrate)(void *, struct xs_cmd_list *, UINT, const xs_build *, const UINT64 *);
static void (WINAPI *original_copy)(void *, struct xs_cmd_list *, UINT64, UINT64, xs_copy_mode);

static void WINAPI rt_sizes(void *builder, const xs_inputs *in, const struct xs_rt_stream *stream, xs_sizes *out)
{
    static LONG calls;

    original_sizes(builder, in, stream, out);
    if (InterlockedIncrement(&calls) <= 8)
        WARN("RT_SIZE type=%u flags=%x n=%u layout=%u stream=%Iu result=%I64u scratch=%I64u update=%I64u\n",
                in->Type, in->Flags, in->NumDescs, in->DescsLayout, stream ? stream->size : 0,
                out->ResultDataMaxSizeInBytes, out->ScratchDataSizeInBytes, out->UpdateScratchDataSizeInBytes);
}

static void rt_inspect(struct xs_cmd_list *cl, const xs_build *d, BOOL rehydrate, UINT post)
{
    const xs_inputs *in = &d->Inputs;
    static LONG calls[3], formats[128][128];
    unsigned int kind = !in->Type ? 0 : rehydrate ? 2 : 1;
    LONG n = InterlockedIncrement(&calls[kind]);
    UINT i;

    if (n <= 8 || !(n & (n - 1)))
        WARN("RT_BATCH kind=%u n=%ld f=%I64u queue=%u dst=%I64x src=%I64x scratch=%I64x flags=%x count=%u layout=%u data=%I64x post=%u\n",
                kind, n, cl->dev->dbg_present_count, cl->m_Type, d->DestAccelerationStructureData,
                d->SourceAccelerationStructureData, d->ScratchAccelerationStructureData,
                in->Flags, in->NumDescs, in->DescsLayout, in->InstanceDescs, post);
    if (!in->Type || in->DescsLayout || !in->pGeometryDescs) return;
    for (i = 0; i < in->NumDescs; ++i)
    {
        const D3D12_RAYTRACING_GEOMETRY_DESC *g = &in->pGeometryDescs[i];
        const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC *t = &g->Triangles;
        if (g->Type || (UINT)t->IndexFormat >= 128 || (UINT)t->VertexFormat >= 128) continue;
        if (InterlockedIncrement(&formats[t->IndexFormat][t->VertexFormat]) <= 3)
            WARN("RT_GEOM kind=%u flags=%x ib=%I64x fmt=%u ni=%u vb=%I64x vfmt=%u nv=%u stride=%I64x matrix=%I64x\n",
                    kind, g->Flags, t->IndexBuffer, t->IndexFormat, t->IndexCount, t->VertexBuffer.StartAddress,
                    t->VertexFormat, t->VertexCount, t->VertexBuffer.StrideInBytes, t->Transform3x4);
    }
}

/* Xbox addresses belong to the title's arena. Keep separate storage for host
 * structures: Vulkan size and alignment need not fit the console allocation.
 * Never expose the host address to the guest allocator. */
struct rt_storage
{
    struct rt_storage *next;
    ID3D12Resource *resource;
    UINT64 va, used, capacity;
};

struct rt_blas_view
{
    UINT64 host, capacity;
};

/* A BLAS owns one immutable Vulkan view. A TLAS owns the views referenced
 * by its instance array, including masked instances. Cloning a TLAS shares
 * that array. Neither the backing buffer nor the view is destroyed here. */
struct rt_owner
{
    struct rb_entry idle;
    UINT64 host, capacity;
    UINT refs, count;
    bool published;
    struct rt_owner *children[];
};

/* A recording can change the name-to-view mapping before it reaches
 * the queue. Keep the previous definition available until submission,
 * so dropping a speculative list can roll back that change. */
struct rt_binding
{
    struct rt_binding *previous;
    struct rt_owner *owner;
    UINT refs;
    bool submitted, discarded;
    UINT64 host, capacity, extent;
    BOOL top;
    UINT build_flags, geometry_count;
    xs_sizes sizes;
    D3D12_RAYTRACING_GEOMETRY_DESC *layout;
};

struct rt_entry
{
    struct rt_entry *next;
    UINT64 guest, end;
    struct rt_blas_view *views;
    struct rt_binding *current, *submitted, *resident;
    UINT64 submitted_epoch, resident_epoch;
    struct rb_entry range;
    UINT view;
    bool displaced;
};

struct rt_use
{
    struct rt_entry *dst;
    struct rt_binding *binding;
};

struct xs_rt_work
{
    struct xs_rt_state *rt;
    struct rt_use *uses;
    UINT refs, count, capacity;
    bool submitted;
};

struct rt_submission
{
    struct rt_submission *next;
    struct xs_rt_work *work;
    UINT64 epoch, serial, wait;
    bool captured;
};

struct xs_rt_state
{
    ID3D12Device5 *device;
    HRESULT (CDECL *build)(ID3D12GraphicsCommandList6 *, const xs_build *, UINT64);
    HRESULT (CDECL *clone)(ID3D12GraphicsCommandList6 *, UINT64, UINT64);
    HRESULT (CDECL *refit_batch)(ID3D12GraphicsCommandList6 *, UINT, const xs_build *);
    SRWLOCK lock;
    struct rt_storage *storage;
    ID3D12Resource *scratch;
    UINT64 scratch_busy;
    struct rt_entry *buckets[16384];
    UINT64 allocated;
    UINT views;
    UINT64 generation;
    UINT64 addresses[XS_RT_VIEW_COUNT];
    struct rb_tree idle, ranges;
    struct rt_submission *head, *tail;
    UINT64 applied;
    bool recycle;
    UINT64 n_idle, n_reused, b_reused, b_idle, n_displaced, n_late, n_work, n_submit;
};

static int rt_compare_idle(const void *key, const struct rb_entry *node)
{
    const struct rt_owner *a = key, *b = RB_ENTRY_VALUE(node, struct rt_owner, idle);

    if (a->capacity != b->capacity) return a->capacity < b->capacity ? -1 : 1;
    return a->host == b->host ? 0 : a->host < b->host ? -1 : 1;
}

/* Only nonempty, disjoint, half-open guest intervals enter this tree.
 * The query is a new published range and can intersect multiple entries. */
static int rt_compare_range(const void *key, const struct rb_entry *node)
{
    const struct rt_entry *a = key, *b = RB_ENTRY_VALUE(node, struct rt_entry, range);

    if (a->end <= b->guest) return -1;
    if (a->guest >= b->end) return 1;
    return 0;
}

static void rt_free_tracking(struct xs_rt_state *rt);

static struct xs_rt_state *rt_get(struct xs_device *dev)
{
    struct xs_rt_state *rt, *old;
    HMODULE backend;

    if ((rt = __atomic_load_n(&dev->rt, __ATOMIC_ACQUIRE))) return rt;
    if (!(rt = calloc(1, sizeof(*rt)))) return NULL;
    if (FAILED(ID3D12Device2_QueryInterface(dev->host_dev, &IID_ID3D12Device5, (void **)&rt->device)))
    {
        free(rt);
        return NULL;
    }
    backend = GetModuleHandleW(L"wined3d.dll");
    rt->build = (void *)GetProcAddress(backend, "vkd3d_build_as_sized");
    rt->clone = (void *)GetProcAddress(backend, "vkd3d_clone_as");
    rt->refit_batch = (void *)GetProcAddress(backend, "vkd3d_refit_batch");
    rb_init(&rt->idle, rt_compare_idle);
    rb_init(&rt->ranges, rt_compare_range);
    rt->recycle = rt->build && rt->clone;
    if ((old = InterlockedCompareExchangePointer((void **)&dev->rt, rt, NULL)))
    {
        ID3D12Device5_Release(rt->device);
        free(rt);
        return old;
    }
    return rt;
}

void xs_rt_destroy(struct xs_device *dev)
{
    struct xs_rt_state *rt = dev->rt;
    struct rt_storage *block;
    struct rt_entry *e;
    UINT i;

    if (!rt) return;
    rt_free_tracking(rt);
    for (i = 0; i < ARRAY_SIZE(rt->buckets); ++i)
        while ((e = rt->buckets[i]))
        {
            rt->buckets[i] = e->next;
            free(e->views);
            free(e);
        }
    while ((block = rt->storage))
    {
        rt->storage = block->next;
        ID3D12Resource_Release(block->resource);
        free(block);
    }
    if (rt->scratch) ID3D12Resource_Release(rt->scratch);
    ID3D12Device5_Release(rt->device);
    free(rt);
    dev->rt = NULL;
}

/* Bound the resident scratch pool. Large builds and exhausted pools
 * continue to use individual allocator-backed reservations. */
#define RT_SCRATCH_SLICE (1ull << 20)

UINT64 xs_rt_borrow_scratch(struct xs_device *dev, UINT64 *lease)
{
    struct xs_rt_state *rt = dev->rt;
    UINT64 va = 0;
    DWORD slot;

    AcquireSRWLockExclusive(&rt->lock);
    if (!rt->scratch)
    {
        D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1};
        D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 64 * RT_SCRATCH_SLICE,
                .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};

        if (FAILED(ID3D12Device5_CreateCommittedResource(rt->device, &heap, 0, &desc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&rt->scratch)))
            goto done;
    }
    if (BitScanForward64(&slot, ~rt->scratch_busy))
    {
        rt->scratch_busy |= 1ull << slot;
        *lease |= 1ull << slot;
        va = ID3D12Resource_GetGPUVirtualAddress(rt->scratch) + slot * RT_SCRATCH_SLICE;
    }
done:
    ReleaseSRWLockExclusive(&rt->lock);
    return va;
}

void xs_rt_return_scratch(struct xs_device *dev, UINT64 *lease)
{
    struct xs_rt_state *rt = dev ? dev->rt : NULL;

    if (!rt) return;
    AcquireSRWLockExclusive(&rt->lock);
    rt->scratch_busy &= ~*lease;
    *lease = 0;
    ReleaseSRWLockExclusive(&rt->lock);
}

static struct rt_entry **rt_slot(struct xs_rt_state *rt, UINT64 guest)
{
    struct rt_entry **p = &rt->buckets[((guest >> 8) ^ (guest >> 22)) % ARRAY_SIZE(rt->buckets)];
    while (*p && (*p)->guest != guest) p = &(*p)->next;
    return p;
}

/* All ownership transitions use rt->lock. A command list can be held,
 * submitted repeatedly or discarded. Recording alone is never evidence
 * that the old contents of a guest range have been overwritten. */
static void rt_stop_reuse(struct xs_rt_state *rt)
{
    if (rt->recycle) WARN("Incomplete RT lifetime information, retaining all subsequent views.\n");
    rt->recycle = false;
}

static struct rt_owner *rt_retain(struct rt_owner *owner)
{
    if (owner) ++owner->refs;
    return owner;
}

static void rt_release(struct xs_rt_state *rt, struct rt_owner *owner)
{
    UINT i;

    if (!owner || --owner->refs) return;
    if (owner->host && owner->published && rt->recycle)
    {
        if (!rb_put(&rt->idle, owner, &owner->idle))
        {
            rt->n_idle++;
            rt->b_idle += owner->capacity;
            return;
        }
        rt_stop_reuse(rt);
    }
    for (i = 0; i < owner->count; ++i) rt_release(rt, owner->children[i]);
    free(owner);
}

static struct rt_owner *rt_new_owner(struct xs_rt_state *rt, UINT children)
{
    struct rt_owner *owner;

    if (!rt->recycle) return NULL;
    if (!(owner = calloc(1, sizeof(*owner) + (SIZE_T)children * sizeof(*owner->children))))
    {
        rt_stop_reuse(rt);
        return NULL;
    }
    owner->refs = 1;
    return owner;
}

static struct rt_binding *rt_binding_get(struct rt_binding *binding)
{
    if (binding) ++binding->refs;
    return binding;
}

static void rt_binding_put(struct xs_rt_state *rt, struct rt_binding *binding)
{
    while (binding && !--binding->refs)
    {
        struct rt_binding *previous = binding->previous;

        rt_release(rt, binding->owner);
        free(binding->layout);
        free(binding);
        binding = previous;
    }
}

static void rt_update_view(struct xs_rt_state *rt, struct rt_entry *e)
{
    UINT64 address = e->current && e->current->top ? e->current->host : 0;

    if (e->view && rt->addresses[e->view] != address)
    {
        rt->addresses[e->view] = address;
        ++rt->generation;
    }
}

static void rt_prune(struct xs_rt_state *rt, struct rt_entry *e)
{
    struct rt_binding *b = e->current;

    while (b && b->discarded) b = b->previous;
    if (!b || b->submitted) b = e->submitted;
    if (b != e->current)
    {
        rt_binding_get(b);
        rt_binding_put(rt, e->current);
        e->current = b;
    }
    rt_update_view(rt, e);
}

static void rt_note(struct xs_rt_state *rt, struct xs_cmd_list *cl, struct rt_entry *dst,
        struct rt_binding *binding)
{
    struct xs_host_list *rec = cl->host_recording;
    struct xs_rt_work *work;
    struct rt_use *use;

    if (!rt->recycle) return;
    if (!rec || !binding->owner) goto fail;
    if (!(work = rec->rt_work))
    {
        if (!(work = calloc(1, sizeof(*work)))) goto fail;
        work->rt = rt;
        work->refs = 1;
        rec->rt_work = work;
        ++rt->n_work;
    }
    if (work->count == work->capacity)
    {
        UINT capacity = work->capacity ? 2 * work->capacity : 8;
        struct rt_use *uses;

        if (capacity <= work->capacity || !(uses = realloc(work->uses, (SIZE_T)capacity * sizeof(*uses)))) goto fail;
        work->uses = uses;
        work->capacity = capacity;
    }
    use = &work->uses[work->count++];
    *use = (struct rt_use){.dst = dst, .binding = rt_binding_get(binding)};
    return;
fail:
    rt_stop_reuse(rt);
}

static void rt_drop_work(struct xs_rt_work *work)
{
    UINT i;

    if (--work->refs) return;
    for (i = 0; i < work->count; ++i)
    {
        const struct rt_use *use = &work->uses[i];

        if (use->dst && !work->submitted)
        {
            use->binding->discarded = true;
            rt_prune(work->rt, use->dst);
        }
        rt_binding_put(work->rt, use->binding);
    }
    --work->rt->n_work;
    free(work->uses);
    free(work);
}

void xs_rt_discard(struct xs_rt_work *work)
{
    struct xs_rt_state *rt = work->rt;

    AcquireSRWLockExclusive(&rt->lock);
    rt_drop_work(work);
    ReleaseSRWLockExclusive(&rt->lock);
}

void xs_rt_submit(struct xs_rt_work *work, UINT64 epoch)
{
    struct xs_rt_state *rt = work->rt;
    struct rt_submission *s, **link;
    UINT i;

    AcquireSRWLockExclusive(&rt->lock);
    work->submitted = true;
    for (i = 0; i < work->count; ++i)
    {
        const struct rt_use *use = &work->uses[i];
        struct rt_entry *dst = use->dst;

        if (!dst) continue;
        use->binding->submitted = true;
        rt_binding_put(rt, use->binding->previous);
        use->binding->previous = NULL;
        if (epoch >= dst->submitted_epoch)
        {
            rt_binding_put(rt, dst->submitted);
            dst->submitted = rt_binding_get(use->binding);
            dst->submitted_epoch = epoch;
            dst->displaced = false;
        }
        rt_prune(rt, dst);
    }
    if (!rt->recycle) goto done;
    if (!epoch || epoch <= rt->applied || !(s = calloc(1, sizeof(*s))))
    {
        rt_stop_reuse(rt);
        goto done;
    }
    ++work->refs;
    ++rt->n_submit;
    s->work = work;
    s->epoch = epoch;
    if (rt->tail && rt->tail->epoch > epoch)
    {
        for (link = &rt->head; *link && (*link)->epoch <= epoch; link = &(*link)->next) ;
        s->next = *link;
        *link = s;
    }
    else
    {
        if (rt->tail) rt->tail->next = s;
        else rt->head = s;
        rt->tail = s;
    }
done:
    ReleaseSRWLockExclusive(&rt->lock);
}

/* Retire the submitted generation only. A newer recording for the same
 * address, including an in-place rebuild, may already be visible to CPU
 * lookups. Its owner is independent of the retired generation. */
static void rt_complete_write(struct xs_rt_state *rt, const struct rt_use *use, UINT64 epoch)
{
    struct rt_entry *e = use->dst;
    struct rb_entry *node;

    if (e->end) rb_remove(&rt->ranges, &e->range);
    rt_binding_put(rt, e->resident);
    e->resident = rt_binding_get(use->binding);
    e->resident_epoch = epoch;
    e->end = e->resident->extent ? e->guest + e->resident->extent : 0;
    if (!e->end) return;
    while ((node = rb_get(&rt->ranges, e)))
    {
        struct rt_entry *old = RB_ENTRY_VALUE(node, struct rt_entry, range);

        rb_remove(&rt->ranges, node);
        old->end = 0;
        if (old->submitted == old->resident && old->submitted_epoch == old->resident_epoch)
        {
            rt_binding_put(rt, old->submitted);
            old->submitted = NULL;
            old->displaced = true;
            ++rt->n_displaced;
            rt_prune(rt, old);
        }
        rt_binding_put(rt, old->resident);
        old->resident = NULL;
    }
    rb_put(&rt->ranges, e, &e->range);
}

void xs_rt_retire(struct xs_device *dev, const struct xs_retire_window *window)
{
    struct xs_rt_state *rt = __atomic_load_n(&dev->rt, __ATOMIC_ACQUIRE);
    struct rt_submission *s;
    UINT i;

    if (!rt) return;
    AcquireSRWLockExclusive(&rt->lock);
    /* Freeze both cutoffs once. Let all older CPU handoffs reach their
     * queues, then wait for every such submission across the device. */
    for (s = rt->head; s; s = s->next)
    {
        if (!s->captured)
        {
            if (s->epoch > window->submitted) break;
            s->serial = window->serial;
            s->captured = true;
        }
        if (!s->wait && s->serial <= window->handed_off)
            s->wait = max(s->epoch, window->submitted);
    }
    while ((s = rt->head) && s->wait && s->wait <= window->completed)
    {
        if (rt->recycle)
            for (i = 0; i < s->work->count; ++i)
                if (s->work->uses[i].dst) rt_complete_write(rt, &s->work->uses[i], s->epoch);
        rt->applied = s->epoch;
        rt->head = s->next;
        if (!rt->head) rt->tail = NULL;
        rt_drop_work(s->work);
        free(s);
        --rt->n_submit;
    }
    if (XS_GETENV("XS_RT_ARENA_STATS") && !(dev->dbg_present_count % 128))
        WARN("RT_ARENA f=%I64u on=%d alloc=%I64u idle=%I64u/%I64u reused=%I64u/%I64u"
                " displaced=%I64u late=%I64u work=%I64u submit=%I64u applied=%I64u\n",
                dev->dbg_present_count, rt->recycle, rt->allocated, rt->n_idle, rt->b_idle, rt->n_reused,
                rt->b_reused, rt->n_displaced, rt->n_late, rt->n_work, rt->n_submit, rt->applied);
    ReleaseSRWLockExclusive(&rt->lock);
}

static void rt_free_tracking(struct xs_rt_state *rt)
{
    struct rt_submission *s;
    struct rb_entry *node;
    struct rt_entry *e;
    UINT i;

    rt->recycle = false;
    while ((s = rt->head))
    {
        rt->head = s->next;
        rt_drop_work(s->work);
        free(s);
    }
    for (i = 0; i < ARRAY_SIZE(rt->buckets); ++i)
        for (e = rt->buckets[i]; e; e = e->next)
        {
            rt_binding_put(rt, e->current);
            rt_binding_put(rt, e->submitted);
            rt_binding_put(rt, e->resident);
        }
    while ((node = rt->idle.root))
    {
        rb_remove(&rt->idle, node);
        free(RB_ENTRY_VALUE(node, struct rt_owner, idle));
    }
}

UINT xs_rt_view_id(struct xs_device *dev, UINT64 guest)
{
    struct xs_rt_state *rt;
    struct rt_entry **slot, *e;
    UINT id = 0;

    if (!guest || !(rt = rt_get(dev))) return 0;
    AcquireSRWLockExclusive(&rt->lock);
    slot = rt_slot(rt, guest);
    if (!(e = *slot) && (e = calloc(1, sizeof(*e))))
    {
        e->guest = guest;
        *slot = e;
    }
    if (e && !e->view && rt->views + 1 < XS_RT_VIEW_COUNT)
    {
        e->view = ++rt->views;
        rt->addresses[e->view] = e->current && e->current->top ? e->current->host : 0;
        ++rt->generation;
        if (e->view < 24) WARN("RT_VIEW id=%u guest=%I64x host=%I64x\n", e->view, guest, rt->addresses[e->view]);
    }
    if (e) id = e->view;
    ReleaseSRWLockExclusive(&rt->lock);
    return id;
}

UINT xs_rt_refresh_views(struct xs_device *dev, UINT32 *values, UINT64 *generation)
{
    struct xs_rt_state *rt = __atomic_load_n(&dev->rt, __ATOMIC_ACQUIRE);
    UINT words = 0;

    if (!rt) return 0;
    AcquireSRWLockExclusive(&rt->lock);
    if (*generation != rt->generation)
    {
        words = 2 * (rt->views + 1);
        memcpy(values, rt->addresses, words * sizeof(*values));
        *generation = rt->generation;
    }
    ReleaseSRWLockExclusive(&rt->lock);
    return words;
}

/* rt->lock is held. Only the next address is aligned. The padding
 * after the view cannot be used to grow an existing Vulkan object. */
static UINT64 rt_allocate(struct xs_rt_state *rt, UINT64 bytes)
{
    struct rt_storage *block;
    UINT64 va, allocation;

    allocation = (bytes + 255) & ~255ull;
    for (block = rt->storage; block; block = block->next)
        if (block->capacity - block->used >= allocation) break;
    if (!block)
    {
        D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1};
        D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = max(allocation, 16ull << 20),
                .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};

        if (!(block = calloc(1, sizeof(*block)))) return 0;
        if (FAILED(ID3D12Device5_CreateCommittedResource(rt->device, &heap, 0, &desc,
                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, NULL,
                &IID_ID3D12Resource, (void **)&block->resource)))
        {
            free(block);
            return 0;
        }
        block->capacity = desc.Width;
        block->va = ID3D12Resource_GetGPUVirtualAddress(block->resource);
        block->next = rt->storage;
        rt->storage = block;
        rt->allocated += block->capacity;
        TRACE("RT_STORAGE total=%I64u\n", rt->allocated);
    }
    va = block->va + block->used;
    block->used += allocation;
    return va;
}

/* Avoid passing an unrelated large allocation down a chain of clones.
 * Rebuilds can change class. Updates always keep the published view. */
static UINT rt_view_class(UINT size)
{
    return size > 1 ? 32 - __builtin_clz(size - 1) : 0;
}

/* Only take a whole, previously published view. Matching a larger class
 * would make subsequent clones inherit that class's high water mark. */
static struct rt_owner *rt_take_idle(struct xs_rt_state *rt, UINT64 bytes)
{
    struct rb_entry *n = rt->idle.root;
    struct rt_owner *best = NULL;

    while (n)
    {
        struct rt_owner *p = RB_ENTRY_VALUE(n, struct rt_owner, idle);

        if (p->capacity < bytes) n = n->right;
        else
        {
            best = p;
            n = n->left;
        }
    }
    if (!best || rt_view_class(bytes) != rt_view_class(best->capacity)) return NULL;
    rb_remove(&rt->idle, &best->idle);
    rt->n_idle--;
    rt->b_idle -= best->capacity;
    rt->n_reused++;
    rt->b_reused += best->capacity;
    return rt_retain(best);
}

/* Prepare a private definition. Never expose a failed reservation as a
 * valid instance or return an uncreated Vulkan view to the idle tree. */
static struct rt_binding *rt_reserve(struct xs_rt_state *rt, UINT64 guest, UINT64 bytes, BOOL top, bool grow)
{
    struct rt_entry **slot, *e;
    struct rt_binding *b, *old;
    struct rt_blas_view *view = NULL;
    UINT64 va = 0, capacity = bytes;

    if (!guest || !bytes || bytes > UINT_MAX || !(b = calloc(1, sizeof(*b)))) return NULL;
    b->refs = 1;
    b->top = top;
    AcquireSRWLockExclusive(&rt->lock);
    slot = rt_slot(rt, guest);
    if (!(e = *slot))
    {
        if (!(e = calloc(1, sizeof(*e)))) goto done;
        e->guest = guest;
        *slot = e;
    }
    old = e->current;
    if (old && old->top != top) old = NULL;
    if (old && old->capacity >= bytes && (top || rt_view_class(old->capacity) == rt_view_class(bytes)))
        goto inplace;
    if (!top && rt->recycle)
    {
        if ((b->owner = rt_take_idle(rt, bytes)))
        {
            va = b->owner->host;
            capacity = b->owner->capacity;
            goto done;
        }
    }
    else if (!top && old && rt_view_class(old->capacity) != rt_view_class(bytes))
    {
        /* Older backends cannot confirm view creation. Reuse only within
         * a guest name, as before. */
        if (!e->views) e->views = calloc(rt_view_class(UINT_MAX) + 1, sizeof(*e->views));
        if (e->views)
        {
            view = &e->views[rt_view_class(bytes)];
            if (view->capacity >= bytes)
            {
                va = view->host;
                capacity = view->capacity;
                goto replace;
            }
        }
        else if (old->capacity >= bytes) goto inplace;
    }

    /* A TLAS may add a few instances at a time. Only a sized build can
     * request extra space. Never treat suballocation padding as capacity. */
    if (top && grow && old && old->capacity <= UINT_MAX / 2)
        capacity = max(bytes, 2 * old->capacity);
    if (!(va = rt_allocate(rt, capacity)))
    {
        if (old && old->capacity >= bytes) goto inplace;
        if (capacity == bytes || !(va = rt_allocate(rt, bytes))) goto done;
        capacity = bytes;
    }
    if (!top && (b->owner = rt_new_owner(rt, 0)))
    {
        b->owner->host = va;
        b->owner->capacity = capacity;
    }
replace:
    if (view)
    {
        e->views[rt_view_class(old->capacity)] = (struct rt_blas_view){old->host, old->capacity};
        *view = (struct rt_blas_view){0};
    }
    goto done;

inplace:
    if (!top) b->owner = rt_retain(old->owner);
    va = old->host;
    capacity = old->capacity;
done:
    ReleaseSRWLockExclusive(&rt->lock);
    if (!va)
    {
        free(b);
        return NULL;
    }
    b->host = va;
    b->capacity = capacity;
    return b;
}

static void rt_publish(struct xs_cmd_list *cl, UINT64 guest, struct rt_binding *b, const xs_inputs *inputs,
        const xs_sizes *sizes, const struct rt_binding *clone, UINT64 extent)
{
    struct xs_rt_state *rt = cl->dev->rt;
    struct rt_entry *e;

    if (b)
    {
        const D3D12_RAYTRACING_GEOMETRY_DESC *layout = NULL;
        UINT count = 0;

        if (!b->top && inputs && (inputs->Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE))
        {
            b->build_flags = inputs->Flags & ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            count = inputs->NumDescs;
            layout = inputs->pGeometryDescs;
            b->sizes = *sizes;
        }
        else if (clone && clone->layout)
        {
            b->build_flags = clone->build_flags;
            count = clone->geometry_count;
            layout = clone->layout;
            b->sizes = clone->sizes;
        }
        if (count && (b->layout = malloc(count * sizeof(*layout))))
        {
            b->geometry_count = count;
            memcpy(b->layout, layout, count * sizeof(*layout));
        }
        b->extent = !b->top && extent <= ~guest ? extent : 0;
    }

    AcquireSRWLockExclusive(&rt->lock);
    if ((e = *rt_slot(rt, guest)))
    {
        if (b)
        {
            e->displaced = false;
            if (b->owner) b->owner->published = true;
            rt_note(rt, cl, e, b);
        }
        if (b && rt->recycle && e->current && !e->current->submitted) b->previous = e->current;
        else rt_binding_put(rt, e->current);
        e->current = b;
        rt_update_view(rt, e);
    }
    ReleaseSRWLockExclusive(&rt->lock);
}

static bool rt_snapshot(void *dst, UINT64 src, SIZE_T bytes)
{
    volatile bool ok = true;

    if (!src || bytes > UINT64_MAX - src || !xs_desc_memory_readable((void *)src, bytes)) return false;
    __TRY
    {
        memcpy(dst, (const void *)src, bytes);
    }
    __EXCEPT_PAGE_FAULT
    {
        ok = false;
    }
    __ENDTRY
    return ok;
}

static void *rt_upload(struct xs_cmd_list *cl, UINT64 size, UINT64 *va)
{
    if (!size || size > UINT_MAX - 255) return NULL;
    return xs_cmd_alloc_indirect_upload(cl->alloc, size, 0, va, NULL, NULL);
}

/* Positions are stored as three fixed point fields (24,24,16 bits) after
 * the bias, axis selection and scale. The split component spans two words. */
static bool rt_positions(struct xs_cmd_list *cl, D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC *t)
{
    struct { float bias[3]; UINT axes; float scale[3]; UINT padding; } header;
    UINT64 source = t->VertexBuffer.StartAddress;
    UINT stride = t->VertexBuffer.StrideInBytes;
    UINT64 bytes = (UINT64)(t->VertexCount - 1) * stride + 8;
    UINT32 *values;
    float *out;
    UINT i;

    /* StartAddress points to the first quantised vertex. The two
     * float3 records and axis selector immediately precede it. */
    if (stride < 8 || stride % 4 || bytes > UINT_MAX || source < sizeof(header)
            || !rt_snapshot(&header, source - sizeof(header), sizeof(header))) return false;
    if (!(out = rt_upload(cl, 12ull * t->VertexCount, &t->VertexBuffer.StartAddress))) return false;
    if (!(values = malloc(bytes))) return false;
    if (!rt_snapshot(values, source, bytes))
    {
        free(values);
        return false;
    }
    for (i = 0; i < t->VertexCount; ++i)
    {
        const UINT32 *pair = values + (SIZE_T)i * (stride / 4);
        float x = header.bias[0] + header.scale[0] * (pair[0] >> 8);
        float y = header.bias[1] + header.scale[1] * (((pair[1] & 65535) << 8) | (pair[0] & 255));
        float z = header.bias[2] + header.scale[2] * (pair[1] >> 16);
        *out++ = !header.axes ? z : header.axes == 1 ? y : x;
        *out++ = header.axes == 1 ? z : y;
        *out++ = header.axes < 2 ? x : z;
    }
    free(values);
    t->VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    t->VertexBuffer.StrideInBytes = 12;
    return true;
}

/* Packed IBs hold a block-local triplet in each triangle word. Stage the
 * referenced index prefix once. Validate offsets before dereferencing. */
static bool rt_indices(struct xs_cmd_list *cl, D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC *t, bool reverse)
{
    UINT header[3], records, triangles = t->IndexCount / 3;
    UINT64 src = t->IndexBuffer, bytes;
    UINT *data, *triangles_in, i, j, needed = 0;
    UINT16 *out, *indices;
    bool ok = false;

    if (!triangles || !rt_snapshot(header, src, sizeof(header))) return false;
    records = header[0] & 0x1ffff;
    if (!records || triangles > header[1] || header[1] > UINT_MAX / 4) return false;
    bytes = 16ull * records + 4ull * triangles;
    if (bytes > UINT_MAX || !(data = malloc(bytes))) return false;
    if (!rt_snapshot(data, src + sizeof(header), bytes)) goto done;
    triangles_in = data + 4 * records;
    for (i = 0; i < triangles; ++i)
    {
        UINT word = triangles_in[i], group = word >> 21, base;
        if (group >= records) goto done;
        base = ((data[4 * group] & 0x4000) << 2) | (data[4 * group + 1] & 65535);
        for (j = 0; j < 3; ++j)
            needed = max(needed, base + ((word >> (j * 7)) & 127) + 1);
    }
    if (!(indices = malloc(2ull * needed))) goto done;
    if (rt_snapshot(indices, src + sizeof(header) + 16ull * records + 4ull * header[1], 2ull * needed)
            && (out = rt_upload(cl, 6ull * triangles, &t->IndexBuffer)))
    {
        ok = true;
        for (i = 0; i < triangles; ++i)
        {
            UINT word = triangles_in[i], group = word >> 21;
            UINT base = ((data[4 * group] & 0x4000) << 2) | (data[4 * group + 1] & 65535);
            for (j = 0; j < 3; ++j)
            {
                UINT index = indices[base + ((word >> (j * 7)) & 127)];
                if (index >= t->VertexCount) ok = false;
                out[3 * i + (reverse ? 2 - j : j)] = index;
            }
        }
        t->IndexFormat = DXGI_FORMAT_R16_UINT;
        t->IndexCount = triangles * 3;
    }
    free(indices);
done:
    free(data);
    return ok;
}

static bool rt_geometry(struct xs_cmd_list *cl, D3D12_RAYTRACING_GEOMETRY_DESC *g)
{
    D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC *t = &g->Triangles;
    bool reverse = !!(t->VertexBuffer.StrideInBytes & 0x8000);
    UINT64 size;
    void *ptr;

    if (g->Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES || !t->VertexCount) return false;
    g->Flags &= 3;
    t->VertexBuffer.StrideInBytes &= 0x7fff;
    if (t->IndexFormat == DXGI_FORMAT_R16_TYPELESS)
    {
        if (!rt_indices(cl, t, reverse)) return false;
    }
    else if (t->IndexFormat != DXGI_FORMAT_UNKNOWN)
    {
        if (t->IndexFormat != DXGI_FORMAT_R16_UINT && t->IndexFormat != DXGI_FORMAT_R32_UINT) return false;
        size = (UINT64)t->IndexCount * (t->IndexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4);
        if (!(t->IndexBuffer = xs_va_to_host_ia(cl, t->IndexBuffer, size, NULL))) return false;
    }
    if (t->VertexFormat == DXGI_FORMAT_R32G32_FLOAT)
    {
        if (!rt_positions(cl, t)) return false;
    }
    else
    {
        size = (UINT64)(t->VertexCount - 1) * t->VertexBuffer.StrideInBytes
                + (t->VertexFormat == DXGI_FORMAT_R32G32B32_FLOAT ? 12 : 8);
        if (!(t->VertexBuffer.StartAddress = xs_va_to_host_ia(cl, t->VertexBuffer.StartAddress, size, NULL))) return false;
    }
    if (t->Transform3x4)
    {
        UINT64 matrix = t->Transform3x4;
        if (!(ptr = rt_upload(cl, 48, &t->Transform3x4)) || !rt_snapshot(ptr, matrix, 48)) return false;
    }
    return true;
}

static bool rt_instances(struct xs_rt_state *rt, struct xs_cmd_list *cl, xs_inputs *in, struct rt_owner **owner)
{
    D3D12_RAYTRACING_INSTANCE_DESC local[16], *instances = local;
    void *upload;
    UINT64 src = in->InstanceDescs, size = (UINT64)in->NumDescs * sizeof(*instances);
    UINT i, missing = 0, mapped = 0, active = 0;
    static LONG calls;
    LONG n;

    /* Upload pages may be write-combined. Translate and mask in cached
     * memory, then publish the whole array with a single forward copy. */
    if (!(upload = rt_upload(cl, size, &in->InstanceDescs))) return false;
    if (size > sizeof(local) && !(instances = malloc(size))) return false;
    if (!rt_snapshot(instances, src, size))
    {
        if (instances != local) free(instances);
        return false;
    }
    AcquireSRWLockExclusive(&rt->lock);
    *owner = rt_new_owner(rt, in->NumDescs);
    for (i = 0; i < in->NumDescs; ++i)
    {
        D3D12_RAYTRACING_INSTANCE_DESC *instance = &instances[i];
        struct rt_entry *e = *rt_slot(rt, instance->AccelerationStructure);

        instance->Flags &= 15;
        if (e && e->current && !e->current->top)
        {
            if (*owner) (*owner)->children[(*owner)->count++] = rt_retain(e->current->owner);
            instance->AccelerationStructure = e->current->host;
            ++mapped;
            active += !!instance->InstanceMask;
        }
        else
        {
            if (e && e->displaced && ++rt->n_late < 10)
                WARN("RT_DISPLACED instance %I64x\n", e->guest);
            missing += !!instance->AccelerationStructure;
            instance->AccelerationStructure = 0;
            instance->InstanceMask = 0;
        }
    }
    ReleaseSRWLockExclusive(&rt->lock);
    memcpy(upload, instances, size);
    if (instances != local) free(instances);
    n = InterlockedIncrement(&calls);
    if (n <= 12 || !(n & (n - 1)))
        WARN("RT_INST n=%ld f=%I64u total=%u mapped=%u active=%u missing=%u\n",
                n, cl->dev->dbg_present_count, in->NumDescs, mapped, active, missing);
    return true;
}

/* PERFORM_UPDATE promises unchanged index data and primitive activity.
 * The host still needs a compatible previous build. Upload addresses may
 * rotate, so compare the translated geometry layout, not its backing. */
static bool rt_prepare_refit(struct xs_rt_state *rt, struct xs_cmd_list *cl, xs_build *d, xs_sizes *sizes)
{
    const xs_inputs *in = &d->Inputs;
    const struct rt_entry *entry;
    struct rt_binding *e;
    UINT i;
    bool ok = false;

    AcquireSRWLockExclusive(&rt->lock);
    entry = *rt_slot(rt, d->SourceAccelerationStructureData);
    if (entry && entry->displaced && ++rt->n_late < 10) WARN("RT_DISPLACED refit %I64x\n", entry->guest);
    if (entry && (e = entry->current) && !e->top && e->layout
            && e->geometry_count == in->NumDescs && e->build_flags == in->Flags)
    {
        for (i = 0; i < in->NumDescs; ++i)
        {
            const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC *a = &e->layout[i].Triangles;
            const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC *b = &in->pGeometryDescs[i].Triangles;
            if (e->layout[i].Flags != in->pGeometryDescs[i].Flags || a->IndexFormat != b->IndexFormat
                    || a->VertexFormat != b->VertexFormat || a->VertexCount != b->VertexCount
                    || a->IndexCount != b->IndexCount || !!a->Transform3x4 != !!b->Transform3x4
                    || a->VertexBuffer.StrideInBytes != b->VertexBuffer.StrideInBytes)
                break;
        }
        /* Prebuild sizes depend on the layout above. Reuse the matching
         * reservation and its sizes under the same lock. The backend still
         * validates every input address and scratch range at recording. */
        if (i == in->NumDescs)
        {
            d->DestAccelerationStructureData = e->host;
            *sizes = e->sizes;
            rt_note(rt, cl, NULL, e);
            ok = true;
        }
    }
    ReleaseSRWLockExclusive(&rt->lock);
    return ok;
}

struct rt_refits
{
    xs_build builds[64];
    UINT64 guests[64];
    UINT count;
    UINT64 used;
};

static bool rt_record_build(struct xs_cmd_list *cl, const xs_build *build, UINT64 view_size)
{
    struct xs_rt_state *rt = cl->dev->rt;

    if (rt->build) return SUCCEEDED(rt->build(cl->host_cl, build, view_size));
    ID3D12GraphicsCommandList6_BuildRaytracingAccelerationStructure(cl->host_cl, build, 0, NULL);
    return true;
}

static void rt_flush_refits(struct xs_cmd_list *cl, struct rt_refits *pending)
{
    static LONG batches;
    UINT i;

    if (!pending || !pending->count) return;
    xs_cl_prepare_as(cl);
    if (pending->count == 1 || FAILED(cl->dev->rt->refit_batch(cl->host_cl, pending->count, pending->builds)))
    {
        for (i = 0; i < pending->count; ++i)
        {
            if (rt_record_build(cl, &pending->builds[i], 0)) continue;
            WARN("RT_REJECT refit va=%I64x host=%I64x\n", pending->guests[i],
                    pending->builds[i].DestAccelerationStructureData);
            rt_publish(cl, pending->guests[i], NULL, NULL, NULL, NULL, 0);
        }
    }
    else if (InterlockedIncrement(&batches) <= 4)
        WARN("RT_REFIT_BATCH count=%u scratch=%I64u\n", pending->count, pending->used);
    for (i = 0; i < pending->count; ++i)
        free((void *)pending->builds[i].Inputs.pGeometryDescs);
    pending->count = 0;
    pending->used = 0;
}

static bool rt_record(struct xs_cmd_list *cl, const xs_build *guest, struct rt_refits *pending, UINT64 extent)
{
    struct xs_rt_state *rt = rt_get(cl->dev);
    xs_build d = *guest;
    xs_inputs *in = &d.Inputs;
    xs_sizes sizes = {0};
    D3D12_RAYTRACING_GEOMETRY_DESC *geometry = NULL;
    struct rt_owner *owner = NULL;
    struct rt_binding *binding = NULL;
    BOOL top = in->Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    UINT64 dst = guest->DestAccelerationStructureData, view_size = 0;
    UINT i;
    const char *reason = "layout";
    static LONG failed, recorded[2];
    LONG n;

    if (!rt || !cl->host_cl || !cl->alloc || !cl->is_recording || !dst) return false;
    if (top || guest->SourceAccelerationStructureData != dst
            || !(guest->Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE))
        rt_flush_refits(cl, pending);
    if (!in->NumDescs || in->DescsLayout != D3D12_ELEMENTS_LAYOUT_ARRAY) goto fail;
    /* Rehydrate and incompatible updates always have full geometry. */
    in->Flags &= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE
            | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD
            | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY;
    if (!top && (guest->Inputs.Flags & (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE
            | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE)))
        in->Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
    if (top)
    {
        reason = "instances";
        if (!rt_instances(rt, cl, in, &owner)) goto fail;
    }
    else
    {
        SIZE_T bytes = (SIZE_T)in->NumDescs * sizeof(*geometry);
        reason = "geometry";
        if (!in->pGeometryDescs || !(geometry = malloc(bytes))) goto fail;
        memcpy(geometry, in->pGeometryDescs, bytes);
        in->pGeometryDescs = geometry;
        for (i = 0; i < in->NumDescs; ++i)
            if (!rt_geometry(cl, &geometry[i])) goto fail;
    }
    if (!top && (guest->Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE)
            && guest->SourceAccelerationStructureData == dst && rt_prepare_refit(rt, cl, &d, &sizes))
    {
        static LONG updates;
        LONG update = InterlockedIncrement(&updates);
        d.SourceAccelerationStructureData = d.DestAccelerationStructureData;
        in->Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        sizes.ScratchDataSizeInBytes = sizes.UpdateScratchDataSizeInBytes;
        if (!(update & (update - 1)))
            WARN("RT_REFIT n=%ld f=%I64u geometries=%u\n", update, cl->dev->dbg_present_count, in->NumDescs);
    }
    else
    {
        d.SourceAccelerationStructureData = 0;
        ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(rt->device, in, &sizes);
        reason = "prebuild";
        if (!sizes.ResultDataMaxSizeInBytes) goto fail;
        reason = "storage";
        if (!(binding = rt_reserve(rt, dst, sizes.ResultDataMaxSizeInBytes, top, !!rt->build))) goto fail;
        if (top)
        {
            binding->owner = owner;
            owner = NULL;
        }
        d.DestAccelerationStructureData = binding->host;
        view_size = binding->capacity;
    }
    if (!d.SourceAccelerationStructureData || cl->rt_scratch_size < sizes.ScratchDataSizeInBytes)
        rt_flush_refits(cl, pending);
    if (!cl->rt_scratch_size && sizes.ScratchDataSizeInBytes && sizes.ScratchDataSizeInBytes <= RT_SCRATCH_SLICE
            && (cl->rt_scratch = xs_host_rt_scratch(cl)))
        cl->rt_scratch_size = RT_SCRATCH_SLICE;
    if (cl->rt_scratch_size < sizes.ScratchDataSizeInBytes)
    {
        UINT64 capacity = (sizes.ScratchDataSizeInBytes + 65535) & ~65535ull;
        reason = "scratch";
        if (!rt_upload(cl, capacity, &cl->rt_scratch)) goto fail;
        cl->rt_scratch_size = capacity;
    }
    d.ScratchAccelerationStructureData = cl->rt_scratch;
    if (pending && rt->refit_batch && d.SourceAccelerationStructureData)
    {
        /* Reservations never overlap. A repeated destination or reuse of
         * scratch requires the previous group to complete first. Refits
         * leave the published host address and geometry layout unchanged. */
        for (i = 0; i < pending->count; ++i)
            if (pending->builds[i].DestAccelerationStructureData == d.DestAccelerationStructureData) break;
        if (i < pending->count || pending->count == ARRAY_SIZE(pending->builds)
                || sizes.ScratchDataSizeInBytes > cl->rt_scratch_size - pending->used)
            rt_flush_refits(cl, pending);
        d.ScratchAccelerationStructureData += pending->used;
        pending->used += (sizes.ScratchDataSizeInBytes + 255) & ~255ull;
        pending->guests[pending->count] = dst;
        pending->builds[pending->count++] = d;
        geometry = NULL;
    }
    else
    {
        xs_cl_prepare_as(cl);
        reason = "host build";
        if (!rt_record_build(cl, &d, view_size)) goto fail;
        if (!d.SourceAccelerationStructureData)
            rt_publish(cl, dst, binding, in, &sizes, NULL, extent);
    }
    n = InterlockedIncrement(&recorded[top]);
    if (n <= 4 || !(n & (n - 1)))
        WARN("RT_RECORD top=%d n=%ld f=%I64u va=%I64x host=%I64x result=%I64u scratch=%I64u\n", top,
                n, cl->dev->dbg_present_count, dst, d.DestAccelerationStructureData,
                sizes.ResultDataMaxSizeInBytes, sizes.ScratchDataSizeInBytes);
    free(geometry);
    return true;
fail:
    rt_flush_refits(cl, pending);
    n = InterlockedIncrement(&failed);
    if (n <= 12 || !(n & (n - 1)))
        WARN("RT_REJECT n=%ld top=%d va=%I64x reason=%s\n", n, top, dst, reason);
    AcquireSRWLockExclusive(&rt->lock);
    rt_release(rt, owner);
    rt_binding_put(rt, binding);
    ReleaseSRWLockExclusive(&rt->lock);
    rt_publish(cl, dst, NULL, NULL, NULL, NULL, 0);
    free(geometry);
    return false;
}

static void rt_clone(struct xs_cmd_list *cl, UINT64 dst, UINT64 src)
{
    struct xs_rt_state *rt = rt_get(cl->dev);
    struct rt_entry *e;
    struct rt_binding *from = NULL, *to = NULL;

    if (!rt || !cl->host_cl || !cl->is_recording || src == dst) return;
    AcquireSRWLockExclusive(&rt->lock);
    if ((e = *rt_slot(rt, src)) && (from = rt_binding_get(e->current)))
        rt_note(rt, cl, NULL, from);
    else if (e && e->displaced && ++rt->n_late < 10) WARN("RT_DISPLACED clone %I64x\n", e->guest);
    ReleaseSRWLockExclusive(&rt->lock);
    if (!from || !(to = rt_reserve(rt, dst, from->capacity, from->top, false))) goto fail;
    xs_cl_prepare_as(cl);
    if (rt->clone)
    {
        if (FAILED(rt->clone(cl->host_cl, to->host, from->host)))
        {
            WARN("RT_REJECT clone va=%I64x src=%I64x host=%I64x from=%I64x\n", dst, src, to->host, from->host);
            goto fail;
        }
    }
    else
        ID3D12GraphicsCommandList6_CopyRaytracingAccelerationStructure(cl->host_cl, to->host, from->host,
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
    if (from->top)
    {
        AcquireSRWLockExclusive(&rt->lock);
        to->owner = rt_retain(from->owner);
        ReleaseSRWLockExclusive(&rt->lock);
    }
    rt_publish(cl, dst, to, NULL, NULL, from, from->extent);
    to = NULL;
    goto done;

fail:
    rt_publish(cl, dst, NULL, NULL, NULL, NULL, 0);
done:
    AcquireSRWLockExclusive(&rt->lock);
    rt_binding_put(rt, to);
    rt_binding_put(rt, from);
    ReleaseSRWLockExclusive(&rt->lock);
}

static bool rt_reports_size(const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *post)
{
    return post->InfoType == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE
            || post->InfoType == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE;
}

static void WINAPI rt_build(void *builder, struct xs_cmd_list *cl, UINT count, const struct xs_rt_batch *batch)
{
    struct rt_refits pending = {0};
    UINT i;
    for (i = 0; i < count; ++i) rt_inspect(cl, &batch[i].desc, FALSE, batch[i].count);
    for (i = 0; i < count; ++i)
    {
        const struct xs_rt_batch *b = &batch[i];
        xs_sizes sizes = {0};
        UINT64 extent = 0;
        UINT j;

        if (b->count) rt_flush_refits(cl, &pending);
        /* Compaction currently clones the complete structure. Report the
         * guest footprint of that clone, never the size of the unrelated
         * native storage allocation. Publish alongside other GPU writes. */
        if (b->count && b->post)
        {
            original_sizes(builder, &b->desc.Inputs, b->stream.size ? &b->stream : NULL, &sizes);
            for (j = 0; j < b->count; ++j)
                if (b->post[j].DestBuffer && rt_reports_size(&b->post[j]))
                    extent = sizes.ResultDataMaxSizeInBytes;
        }
        if (!rt_record(cl, &b->desc, b->count || count < 2 ? NULL : &pending, extent) || !b->count || !b->post) continue;
        for (j = 0; j < b->count; ++j)
        {
            const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *post = b->post + j;
            static LONG reports;

            if (!rt_reports_size(post))
            {
                FIXME("Unhandled acceleration structure postbuild type %u.\n", post->InfoType);
                continue;
            }
            if (!post->DestBuffer || !sizes.ResultDataMaxSizeInBytes) continue;
            xs_cl_record_va_u64(cl, post->DestBuffer, sizes.ResultDataMaxSizeInBytes);
            if (InterlockedIncrement(&reports) <= 4)
                WARN("RT_POST type=%u dst=%I64x bytes=%I64u\n", post->InfoType,
                        post->DestBuffer, sizes.ResultDataMaxSizeInBytes);
        }
    }
    rt_flush_refits(cl, &pending);
}

static HRESULT WINAPI rt_rehydrate(void *builder, struct xs_cmd_list *cl, UINT count,
        const xs_build *batch, const UINT64 *cpu)
{
    UINT i;
    for (i = 0; i < count; ++i) rt_inspect(cl, &batch[i], TRUE, 0);
    for (i = 0; i < count; ++i) rt_record(cl, &batch[i], NULL, 0);
    return S_OK;
}

static void WINAPI rt_copy(void *builder, struct xs_cmd_list *cl, UINT64 dst, UINT64 src, xs_copy_mode mode)
{
    static LONG calls;
    LONG n = InterlockedIncrement(&calls);
    if (n <= 4 || !(n & (n - 1))) WARN("RT_COPY n=%ld mode=%u dst=%I64x src=%I64x\n", n, mode, dst, src);
    if (mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT
            || mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE)
        rt_clone(cl, dst, src);
    else
        original_copy(builder, cl, dst, src, mode);
}

/* Resolve by DLL and exact decorated ABI. Keep construction, destruction and
 * the original size contract intact. No dependency on an image base or RVA. */
static BOOL CALLBACK rt_builder_imports(INIT_ONCE *once, void *arg, void **context)
{
    static const struct
    {
        const char *name;
        void *entry;
        void **original;
    } api[] =
    {
        {"?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@IPEBUD3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z",
                rt_build, (void **)&original_build},
        {"?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z",
                rt_rehydrate, (void **)&original_rehydrate},
        {"?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_K1W4D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE@@@Z",
                rt_copy, (void **)&original_copy},
        {"?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z",
                rt_sizes, (void **)&original_sizes},
    };
    BYTE *base = (BYTE *)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    IMAGE_IMPORT_DESCRIPTOR *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress);
    HMODULE module = GetModuleHandleW(L"XboxBvhBuilder.dll");
    UINT i, j;

    if (!module) return TRUE;
    for (i = 0; i < dir.Size / sizeof(*imp) && imp[i].Name; ++i)
    {
        void **table, **slots[ARRAY_SIZE(api)] = {0};
        DWORD old;
        SIZE_T bytes;
        if (stricmp((const char *)base + imp[i].Name, "XboxBvhBuilder.dll")) continue;
        table = (void **)(base + imp[i].FirstThunk);
        for (j = 0; j < ARRAY_SIZE(api); ++j)
        {
            void **slot;
            void *fn = (void *)GetProcAddress(module, api[j].name);
            for (slot = table; *slot; ++slot)
                if (*slot == fn) slots[j] = slot;
            if (!slots[j]) return TRUE;
            *api[j].original = fn;
        }
        for (j = 0; table[j]; ++j) {}
        bytes = j * sizeof(*table);
        if (!VirtualProtect(table, bytes, PAGE_READWRITE, &old)) return FALSE;
        for (j = 0; j < ARRAY_SIZE(api); ++j) InterlockedExchangePointer(slots[j], api[j].entry);
        VirtualProtect(table, bytes, old, &old);
        WARN("RT_BUILDER connected XboxBvhBuilder imports\n");
        break;
    }
    return TRUE;
}

void xs_rt_init_builder(void)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, rt_builder_imports, NULL, NULL);
}

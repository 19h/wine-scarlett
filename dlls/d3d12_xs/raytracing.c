/* Scarlett acceleration structure builder integration.
 * The builder ABI is separate from ID3D12GraphicsCommandList4. */
#include "d3d12_xs_private.h"
#include "wine/exception.h"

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

struct rt_entry
{
    struct rt_entry *next;
    UINT64 guest, host, capacity;
    BOOL top;
    BOOL ready;
    UINT view;
    UINT build_flags, geometry_count;
    xs_sizes sizes;
    D3D12_RAYTRACING_GEOMETRY_DESC *layout;
};

struct xs_rt_state
{
    ID3D12Device5 *device;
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
};

static struct xs_rt_state *rt_get(struct xs_device *dev)
{
    struct xs_rt_state *rt, *old;

    if ((rt = __atomic_load_n(&dev->rt, __ATOMIC_ACQUIRE))) return rt;
    if (!(rt = calloc(1, sizeof(*rt)))) return NULL;
    if (FAILED(ID3D12Device2_QueryInterface(dev->host_dev, &IID_ID3D12Device5, (void **)&rt->device)))
    {
        free(rt);
        return NULL;
    }
    rt->refit_batch = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_refit_batch");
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
    for (i = 0; i < ARRAY_SIZE(rt->buckets); ++i)
        while ((e = rt->buckets[i]))
        {
            rt->buckets[i] = e->next;
            free(e->layout);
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
        rt->addresses[e->view] = e->ready && e->top ? e->host : 0;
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

static UINT64 rt_reserve(struct xs_rt_state *rt, UINT64 guest, UINT64 bytes, BOOL top)
{
    struct rt_storage *block;
    struct rt_entry **slot, *e;
    UINT64 va = 0;

    if (!guest || !bytes || bytes > UINT_MAX) return 0;
    bytes = (bytes + 255) & ~255ull;
    AcquireSRWLockExclusive(&rt->lock);
    slot = rt_slot(rt, guest);
    if (!(e = *slot))
    {
        if (!(e = calloc(1, sizeof(*e)))) goto done;
        e->guest = guest;
        *slot = e;
    }
    if (e->capacity >= bytes && e->top == top)
    {
        va = e->host;
        goto done;
    }
    block = rt->storage;
    if (!block || block->capacity - block->used < bytes)
    {
        D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1};
        D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = max(bytes, 16ull << 20),
                .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};

        if (!(block = calloc(1, sizeof(*block)))) goto done;
        if (FAILED(ID3D12Device5_CreateCommittedResource(rt->device, &heap, 0, &desc,
                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, NULL,
                &IID_ID3D12Resource, (void **)&block->resource)))
        {
            free(block);
            goto done;
        }
        block->capacity = desc.Width;
        block->va = ID3D12Resource_GetGPUVirtualAddress(block->resource);
        block->next = rt->storage;
        rt->storage = block;
        rt->allocated += block->capacity;
        TRACE("RT_STORAGE total=%I64u\n", rt->allocated);
    }
    va = block->va + block->used;
    block->used += bytes;
    e->host = va;
    e->capacity = bytes;
    e->top = top;
    e->ready = FALSE;
done:
    ReleaseSRWLockExclusive(&rt->lock);
    return va;
}

static void rt_publish(struct xs_rt_state *rt, UINT64 guest, UINT64 host, const xs_inputs *inputs,
        const xs_sizes *sizes, UINT64 clone)
{
    struct rt_entry *e;

    AcquireSRWLockExclusive(&rt->lock);
    if ((e = *rt_slot(rt, guest)) && (!host || host == e->host))
    {
        const D3D12_RAYTRACING_GEOMETRY_DESC *layout = NULL;
        const struct rt_entry *src;
        UINT count = 0, flags = 0;

        if (host && !e->top && inputs && (inputs->Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE))
        {
            flags = inputs->Flags & ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            count = inputs->NumDescs;
            layout = inputs->pGeometryDescs;
            e->sizes = *sizes;
        }
        else if (clone && (src = *rt_slot(rt, clone)) && src->ready && src->layout)
        {
            flags = src->build_flags;
            count = src->geometry_count;
            layout = src->layout;
            e->sizes = src->sizes;
        }
        if (e->geometry_count != count)
        {
            free(e->layout);
            e->layout = count ? malloc(count * sizeof(*layout)) : NULL;
            e->geometry_count = e->layout ? count : 0;
        }
        if (e->layout) memcpy(e->layout, layout, count * sizeof(*layout));
        e->build_flags = flags;
        e->ready = !!host;
        if (e->view && rt->addresses[e->view] != (e->top ? host : 0))
        {
            rt->addresses[e->view] = e->top ? host : 0;
            ++rt->generation;
        }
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

static bool rt_instances(struct xs_rt_state *rt, struct xs_cmd_list *cl, xs_inputs *in)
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
    AcquireSRWLockShared(&rt->lock);
    for (i = 0; i < in->NumDescs; ++i)
    {
        D3D12_RAYTRACING_INSTANCE_DESC *instance = &instances[i];
        struct rt_entry *e = *rt_slot(rt, instance->AccelerationStructure);

        instance->Flags &= 15;
        if (e && e->ready && !e->top)
        {
            instance->AccelerationStructure = e->host;
            ++mapped;
            active += !!instance->InstanceMask;
        }
        else
        {
            missing += !!instance->AccelerationStructure;
            instance->AccelerationStructure = 0;
            instance->InstanceMask = 0;
        }
    }
    ReleaseSRWLockShared(&rt->lock);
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
static bool rt_prepare_refit(struct xs_rt_state *rt, xs_build *d, xs_sizes *sizes)
{
    const xs_inputs *in = &d->Inputs;
    const struct rt_entry *e;
    UINT i;
    bool ok = false;

    AcquireSRWLockShared(&rt->lock);
    e = *rt_slot(rt, d->SourceAccelerationStructureData);
    if (e && e->ready && !e->top && e->layout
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
            ok = true;
        }
    }
    ReleaseSRWLockShared(&rt->lock);
    return ok;
}

struct rt_refits
{
    xs_build builds[64];
    UINT count;
    UINT64 used;
};

static void rt_flush_refits(struct xs_cmd_list *cl, struct rt_refits *pending)
{
    static LONG batches;
    UINT i;

    if (!pending || !pending->count) return;
    xs_cl_prepare_as(cl);
    if (pending->count == 1 || FAILED(cl->dev->rt->refit_batch(cl->host_cl, pending->count, pending->builds)))
    {
        for (i = 0; i < pending->count; ++i)
            ID3D12GraphicsCommandList6_BuildRaytracingAccelerationStructure(cl->host_cl, &pending->builds[i], 0, NULL);
    }
    else if (InterlockedIncrement(&batches) <= 4)
        WARN("RT_REFIT_BATCH count=%u scratch=%I64u\n", pending->count, pending->used);
    for (i = 0; i < pending->count; ++i)
        free((void *)pending->builds[i].Inputs.pGeometryDescs);
    pending->count = 0;
    pending->used = 0;
}

static bool rt_record(struct xs_cmd_list *cl, const xs_build *guest, struct rt_refits *pending)
{
    struct xs_rt_state *rt = rt_get(cl->dev);
    xs_build d = *guest;
    xs_inputs *in = &d.Inputs;
    xs_sizes sizes = {0};
    D3D12_RAYTRACING_GEOMETRY_DESC *geometry = NULL;
    BOOL top = in->Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    UINT64 dst = guest->DestAccelerationStructureData;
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
        if (!rt_instances(rt, cl, in)) goto fail;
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
            && guest->SourceAccelerationStructureData == dst && rt_prepare_refit(rt, &d, &sizes))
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
        if (!(d.DestAccelerationStructureData = rt_reserve(rt, dst, sizes.ResultDataMaxSizeInBytes, top))) goto fail;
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
        pending->builds[pending->count++] = d;
        geometry = NULL;
    }
    else
    {
        xs_cl_prepare_as(cl);
        ID3D12GraphicsCommandList6_BuildRaytracingAccelerationStructure(cl->host_cl, &d, 0, NULL);
        rt_publish(rt, dst, d.DestAccelerationStructureData, in, &sizes, 0);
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
    rt_publish(rt, dst, 0, NULL, NULL, 0);
    free(geometry);
    return false;
}

static void rt_clone(struct xs_cmd_list *cl, UINT64 dst, UINT64 src)
{
    struct xs_rt_state *rt = rt_get(cl->dev);
    struct rt_entry *e;
    UINT64 from = 0, to, size = 0;
    BOOL top = FALSE;

    if (!rt || !cl->host_cl || !cl->is_recording || src == dst) return;
    AcquireSRWLockShared(&rt->lock);
    if ((e = *rt_slot(rt, src)) && e->ready)
    {
        from = e->host;
        top = e->top;
        size = e->capacity;
    }
    ReleaseSRWLockShared(&rt->lock);
    if (!from || !(to = rt_reserve(rt, dst, size, top)))
    {
        rt_publish(rt, dst, 0, NULL, NULL, 0);
        return;
    }
    xs_cl_prepare_as(cl);
    ID3D12GraphicsCommandList6_CopyRaytracingAccelerationStructure(cl->host_cl, to, from,
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
    rt_publish(rt, dst, to, NULL, NULL, src);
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
        UINT j;

        if (b->count) rt_flush_refits(cl, &pending);
        if (!rt_record(cl, &b->desc, b->count || count < 2 ? NULL : &pending) || !b->count || !b->post) continue;
        /* Compaction currently clones the complete structure. Report the
         * guest footprint of that clone, never the size of the unrelated
         * native storage allocation. Publish alongside other GPU writes. */
        original_sizes(builder, &b->desc.Inputs, b->stream.size ? &b->stream : NULL, &sizes);
        for (j = 0; j < b->count; ++j)
        {
            const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *post = b->post + j;
            static LONG reports;

            if (post->InfoType != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE
                    && post->InfoType != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE)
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
    for (i = 0; i < count; ++i) rt_record(cl, &batch[i], NULL);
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

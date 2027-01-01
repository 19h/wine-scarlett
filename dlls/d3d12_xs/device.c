/*
 * Xbox Series X|S Direct3D 12 Runtime - Monolithic 2.4 Device, RootSig, Lazy PSO & Core Objects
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

#include <ctype.h>
#include <math.h>
#include "d3d12_xs_private.h"
#include "winternl.h"
#include "shader_private.h"
#include "sha256.h"
#include "spirv.h"
#include "vkd3d.h"
#include "wine/d3d12_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

/* ============================================================================
 * Private Data Store
 * ============================================================================ */

void xs_priv_init(struct xs_priv_store *s)
{
    InitializeCriticalSection(&s->lock);
    s->head = NULL;
}

void xs_priv_destroy(struct xs_priv_store *s)
{
    struct xs_priv_entry *e, *next;
    EnterCriticalSection(&s->lock);
    for (e = s->head; e; e = next)
    {
        next = e->next;
        if (e->is_iface && e->data)
            IUnknown_Release((IUnknown *)e->data);
        else if (e->data)
            HeapFree(GetProcessHeap(), 0, e->data);
        HeapFree(GetProcessHeap(), 0, e);
    }
    s->head = NULL;
    LeaveCriticalSection(&s->lock);
    DeleteCriticalSection(&s->lock);
}

HRESULT xs_priv_get(struct xs_priv_store *s, REFGUID guid, UINT *size, void *data)
{
    struct xs_priv_entry *e;
    if (!guid || !size) return E_INVALIDARG;
    EnterCriticalSection(&s->lock);
    for (e = s->head; e; e = e->next)
    {
        if (IsEqualGUID(&e->guid, guid))
        {
            if (!data)
            {
                *size = e->size;
                LeaveCriticalSection(&s->lock);
                return S_OK;
            }
            if (*size < e->size)
            {
                *size = e->size;
                LeaveCriticalSection(&s->lock);
                return DXGI_ERROR_MORE_DATA;
            }
            if (e->is_iface)
            {
                *(IUnknown **)data = (IUnknown *)e->data;
                if (e->data) IUnknown_AddRef((IUnknown *)e->data);
            }
            else if (e->size)
                memcpy(data, e->data, e->size);
            *size = e->size;
            LeaveCriticalSection(&s->lock);
            return S_OK;
        }
    }
    LeaveCriticalSection(&s->lock);
    return DXGI_ERROR_NOT_FOUND;
}

static void priv_remove_locked(struct xs_priv_store *s, REFGUID guid)
{
    struct xs_priv_entry **pp = &s->head;
    while (*pp)
    {
        if (IsEqualGUID(&(*pp)->guid, guid))
        {
            struct xs_priv_entry *e = *pp;
            *pp = e->next;
            if (e->is_iface && e->data) IUnknown_Release((IUnknown *)e->data);
            else if (e->data) HeapFree(GetProcessHeap(), 0, e->data);
            HeapFree(GetProcessHeap(), 0, e);
            return;
        }
        pp = &(*pp)->next;
    }
}

HRESULT xs_priv_set(struct xs_priv_store *s, REFGUID guid, UINT size, const void *data)
{
    struct xs_priv_entry *e;
    if (!guid) return E_INVALIDARG;
    EnterCriticalSection(&s->lock);
    priv_remove_locked(s, guid);
    if (size && data)
    {
        e = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*e));
        if (!e) { LeaveCriticalSection(&s->lock); return E_OUTOFMEMORY; }
        e->guid = *guid;
        e->size = size;
        e->data = HeapAlloc(GetProcessHeap(), 0, size);
        if (!e->data) { HeapFree(GetProcessHeap(), 0, e); LeaveCriticalSection(&s->lock); return E_OUTOFMEMORY; }
        memcpy(e->data, data, size);
        e->next = s->head;
        s->head = e;
    }
    LeaveCriticalSection(&s->lock);
    return S_OK;
}

HRESULT xs_priv_set_iface(struct xs_priv_store *s, REFGUID guid, const IUnknown *iface)
{
    struct xs_priv_entry *e;
    if (!guid) return E_INVALIDARG;
    EnterCriticalSection(&s->lock);
    priv_remove_locked(s, guid);
    if (iface)
    {
        e = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*e));
        if (!e) { LeaveCriticalSection(&s->lock); return E_OUTOFMEMORY; }
        e->guid = *guid;
        e->size = sizeof(void *);
        e->is_iface = true;
        e->data = (void *)iface;
        IUnknown_AddRef((IUnknown *)iface);
        e->next = s->head;
        s->head = e;
    }
    LeaveCriticalSection(&s->lock);
    return S_OK;
}

/* ============================================================================
 * ID3D10Blob (5-slot Scarlett Monolithic Table)
 * ============================================================================ */

static HRESULT WINAPI xs_blob_QI(struct xs_blob *b, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    InterlockedIncrement(&b->hdr.m_RefCount);
    *out = b;
    return S_OK;
}
static ULONG WINAPI xs_blob_AddRef(struct xs_blob *b) { return (ULONG)InterlockedIncrement(&b->hdr.m_RefCount); }
static ULONG WINAPI xs_blob_Release(struct xs_blob *b)
{
    ULONG r = (ULONG)InterlockedDecrement(&b->hdr.m_RefCount);
    if (!r)
    {
        if (b->data) HeapFree(GetProcessHeap(), 0, b->data);
        HeapFree(GetProcessHeap(), 0, b);
    }
    return r;
}
static void * WINAPI xs_blob_GetBufferPointer(struct xs_blob *b) { return b->data; }
static SIZE_T WINAPI xs_blob_GetBufferSize(struct xs_blob *b) { return b->size; }

static const void * const g_xs_blob_vtbl[5] =
{
    xs_blob_QI,
    xs_blob_AddRef,
    xs_blob_Release,
    xs_blob_GetBufferPointer,
    xs_blob_GetBufferSize,
};

HRESULT xs_blob_create(SIZE_T size, const void *init_data, void **out)
{
    struct xs_blob *b;
    if (!out) return E_POINTER;
    b = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*b));
    if (!b) return E_OUTOFMEMORY;
    b->hdr.m_pFunction = g_xs_blob_vtbl;
    b->hdr.m_RefCount = 1;
    b->size = size;
    if (size)
    {
        b->data = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size);
        if (!b->data) { HeapFree(GetProcessHeap(), 0, b); return E_OUTOFMEMORY; }
        if (init_data) memcpy(b->data, init_data, size);
    }
    *out = b;
    return S_OK;
}

/* ============================================================================
 * ID3D12Fence1 (13-slot Scarlett Monolithic Table)
 * ============================================================================ */

static HRESULT WINAPI xs_fence_QI(struct xs_fence *f, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &XS_IID_IGraphicsUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object) || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Pageable) || IsEqualGUID(riid, &IID_ID3D12Fence)
            || IsEqualGUID(riid, &XS_IID_ID3D12Fence1))
    {
        InterlockedIncrement(&f->hdr.m_RefCount);
        *out = f;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI xs_fence_AddRef(struct xs_fence *f) { return (ULONG)InterlockedIncrement(&f->hdr.m_RefCount); }
void xs_device_poison_fences_on_removal(struct xs_device *dev)
{
    struct xs_fence *f;
    UINT32 count = 0;

    if (!dev || InterlockedCompareExchange(&dev->fences_poisoned, 1, 0) != 0)
        return;
    AcquireSRWLockShared(&dev->fence_list_lock);
    for (f = dev->fences_head; f; f = f->list_next)
    {
        if (f->gpu_va_mem)
        {
            __atomic_store_n(f->gpu_va_mem, ~(UINT64)0, __ATOMIC_RELEASE);
            ++count;
        }
    }
    ReleaseSRWLockShared(&dev->fence_list_lock);
    WARN("Device %p removed: poisoned %u live xs_fence GPU-VA word(s) to UINT64_MAX.\n", dev, count);
}

static ULONG WINAPI xs_fence_Release(struct xs_fence *f)
{
    ULONG r = (ULONG)InterlockedDecrement(&f->hdr.m_RefCount);
    if (!r)
    {
        if (f->dev)
        {
            AcquireSRWLockExclusive(&f->dev->fence_list_lock);
            if (f->in_device_list)
            {
                if (f->list_prev) f->list_prev->list_next = f->list_next;
                else f->dev->fences_head = f->list_next;
                if (f->list_next) f->list_next->list_prev = f->list_prev;
                f->list_prev = f->list_next = NULL;
                f->in_device_list = false;
            }
            ReleaseSRWLockExclusive(&f->dev->fence_list_lock);
        }
        if (f->host_fence) ID3D12Fence_Release(f->host_fence);
        if (f->published_fence) ID3D12Fence_Release(f->published_fence);
        if (f->gpu_va_mem) VirtualFree(f->gpu_va_mem, 0, MEM_RELEASE);
        xs_priv_destroy(&f->priv);
        xs_device_release(f->dev);
        HeapFree(GetProcessHeap(), 0, f);
    }
    return r;
}
static HRESULT WINAPI xs_fence_GetPrivateData(struct xs_fence *f, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&f->priv, g, sz, d); }
static HRESULT WINAPI xs_fence_SetPrivateData(struct xs_fence *f, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&f->priv, g, sz, d); }
static HRESULT WINAPI xs_fence_SetPrivateDataInterface(struct xs_fence *f, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&f->priv, g, d); }
static HRESULT WINAPI xs_fence_SetName(struct xs_fence *f, LPCWSTR n) { if (f->host_fence && n) ID3D12Fence_SetName(f->host_fence, n); return S_OK; }
static void WINAPI xs_fence_GetDevice(struct xs_fence *f, REFIID riid, void **out) { if (out) { xs_device_addref(f->dev); *out = f->dev; } }
static UINT64 WINAPI xs_fence_GetCompletedValue(struct xs_fence *f)
{
    ID3D12Fence *fence = f->published_fence ? f->published_fence : f->host_fence;
    UINT64 v = fence ? ID3D12Fence_GetCompletedValue(fence) : f->shadow_val;
    /* On Scarlett (xgs12_10.dll), GetCompletedValue() reads *GetGpuAddressX().
     * On device removal both MUST become UINT64_MAX so CPU mwaitx pollers exit. */
    if (v == ~(UINT64)0 && f->dev && f->dev->host_dev
            && FAILED(ID3D12Device2_GetDeviceRemovedReason(f->dev->host_dev)))
    {
        xs_device_poison_fences_on_removal(f->dev);
        if (f->gpu_va_mem) __atomic_store_n(f->gpu_va_mem, ~(UINT64)0, __ATOMIC_RELEASE);
        return v;
    }
    /* never move the GPU-address copy backwards: a queue signal may have published a value still in flight */
    if (f->gpu_va_mem && __atomic_load_n(f->gpu_va_mem, __ATOMIC_RELAXED) < v)
        __atomic_store_n(f->gpu_va_mem, v, __ATOMIC_RELEASE);
    return v;
}
static HRESULT WINAPI xs_fence_SetEventOnCompletion(struct xs_fence *f, UINT64 val, HANDLE ev)
{
    if (f->host_fence)
    {
        if (f->dev && f->dev->sched_held && ID3D12Fence_GetCompletedValue(f->host_fence) < val)
            xs_device_flush_deferred(f->dev);
        return ID3D12Fence_SetEventOnCompletion(f->published_fence ? f->published_fence : f->host_fence, val, ev);
    }
    if (ev) SetEvent(ev);
    return S_OK;
}
static HRESULT WINAPI xs_fence_Signal(struct xs_fence *f, UINT64 val)
{
    if (f->dev && ReadAcquire(&f->dev->fences_poisoned))
        return DXGI_ERROR_DEVICE_REMOVED;
    f->shadow_val = val;
    if (f->gpu_va_mem) __atomic_store_n(f->gpu_va_mem, val, __ATOMIC_RELEASE);
    if (f->published_fence) ID3D12Fence_Signal(f->published_fence, val);
    return f->host_fence ? ID3D12Fence_Signal(f->host_fence, val) : S_OK;
}
static D3D12_FENCE_FLAGS WINAPI xs_fence_GetCreationFlags(struct xs_fence *f) { return f->flags; }
static D3D12_GPU_VIRTUAL_ADDRESS WINAPI xs_fence_GetGpuAddressX(struct xs_fence *f) { return (UINT64)(uintptr_t)f->gpu_va_mem; }

static const void * const g_xs_fence_vtbl[13] =
{
    xs_fence_QI, xs_fence_AddRef, xs_fence_Release,
    xs_fence_GetPrivateData, xs_fence_SetPrivateData, xs_fence_SetPrivateDataInterface, xs_fence_SetName,
    xs_fence_GetDevice,
    xs_fence_GetCompletedValue, xs_fence_SetEventOnCompletion, xs_fence_Signal,
    xs_fence_GetCreationFlags, xs_fence_GetGpuAddressX,
};

HRESULT xs_fence_create(struct xs_device *dev, UINT64 init_val, D3D12_FENCE_FLAGS flags, REFIID riid, void **out)
{
    struct xs_fence *f;
    HRESULT hr;
    if (!out) return E_POINTER;
    f = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*f));
    if (!f) return E_OUTOFMEMORY;
    f->hdr.m_pFunction = g_xs_fence_vtbl;
    f->hdr.m_RefCount = 1;
    xs_priv_init(&f->priv);
    f->dev = dev;
    xs_device_addref(dev);
    f->flags = flags;
    f->shadow_val = init_val;
    f->gpu_va_mem = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (f->gpu_va_mem) *f->gpu_va_mem = init_val;
    hr = ID3D12Device2_CreateFence(dev->host_dev, init_val, flags & D3D12_FENCE_FLAG_SHARED,
            &IID_ID3D12Fence, (void **)&f->host_fence);
    if (SUCCEEDED(hr) && f->gpu_va_mem && !flags && xs_linear_readback_enabled())
        hr = ID3D12Device2_CreateFence(dev->host_dev, init_val, 0, &IID_ID3D12Fence, (void **)&f->published_fence);
    if (FAILED(hr))
    {
        xs_fence_Release(f);
        return hr;
    }
    AcquireSRWLockExclusive(&dev->fence_list_lock);
    f->list_prev = NULL;
    f->list_next = dev->fences_head;
    if (dev->fences_head) dev->fences_head->list_prev = f;
    dev->fences_head = f;
    f->in_device_list = true;
    if (f->gpu_va_mem && (ReadAcquire(&dev->fences_poisoned)
            || (dev->host_dev && FAILED(ID3D12Device2_GetDeviceRemovedReason(dev->host_dev)))))
        __atomic_store_n(f->gpu_va_mem, ~(UINT64)0, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&dev->fence_list_lock);
    *out = f;
    return S_OK;
}

/* ============================================================================
 * ID3D12CommandAllocator (10-slot Scarlett Monolithic Table)
 * ============================================================================ */

#define XS_INDIRECT_UPLOAD_SIZE      (128u * 1024u)
#define XS_INDIRECT_UPLOAD_POOL_PAGE (1024u * 1024u)
#define XS_INDIRECT_UPLOAD_SLAB_SIZE (32ull * 1024u * 1024u)
#define XS_INDIRECT_UPLOAD_FREE_MAX  256u
#define XS_INDIRECT_UPLOAD_LARGE_MAX (256ull * 1024 * 1024)

/* Only slabs with available pages are linked. A page is checked out before
 * creating its resource, so another thread cannot trim its heap during Map. */
#define XS_UPLOAD_SLAB_PAGES (XS_INDIRECT_UPLOAD_SLAB_SIZE / XS_INDIRECT_UPLOAD_POOL_PAGE)
struct xs_upload_slab
{
    struct xs_upload_slab *next, **prev;
    ID3D12Heap *heap;
    struct xs_indirect_upload *free;
    UINT count;
    struct xs_indirect_upload pages[XS_UPLOAD_SLAB_PAGES];
};

static void xs_link_upload_slab(struct xs_device *dev, struct xs_upload_slab *slab)
{
    if ((slab->next = dev->indirect_upload_available)) slab->next->prev = &slab->next;
    slab->prev = &dev->indirect_upload_available;
    dev->indirect_upload_available = slab;
}

static void xs_unlink_upload_slab(struct xs_upload_slab *slab)
{
    if (slab->next) slab->next->prev = slab->prev;
    *slab->prev = slab->next;
}

static void xs_destroy_upload_slab(struct xs_upload_slab *slab)
{
    UINT i;

    for (i = 0; i < XS_UPLOAD_SLAB_PAGES; ++i)
    {
        ID3D12Resource *resource = slab->pages[i].resource;
        if (!resource) continue;
        ID3D12Resource_Unmap(resource, 0, NULL);
        ID3D12Resource_Release(resource);
    }
    ID3D12Heap_Release(slab->heap);
    HeapFree(GetProcessHeap(), 0, slab);
}

static void xs_return_upload_page(struct xs_device *dev, struct xs_indirect_upload *page)
{
    struct xs_upload_slab *slab = page->slab;

    AcquireSRWLockExclusive(&dev->indirect_upload_lock);
    if (!slab->count) xs_link_upload_slab(dev, slab);
    page->next = slab->free;
    slab->free = page;
    ++dev->indirect_upload_free_count;
    if (++slab->count == XS_UPLOAD_SLAB_PAGES && dev->indirect_upload_free_count > XS_INDIRECT_UPLOAD_FREE_MAX)
    {
        xs_unlink_upload_slab(slab);
        --dev->indirect_upload_slab_count;
        dev->indirect_upload_free_count -= XS_UPLOAD_SLAB_PAGES;
    }
    else slab = NULL;
    ReleaseSRWLockExclusive(&dev->indirect_upload_lock);
    if (slab) xs_destroy_upload_slab(slab);
}

/* Pages above the fixed slab size can have many slightly different widths.
 * The existing idle cache still holds whole resources. Keep their ranges in
 * address order until the cache or the last recording releases them. This
 * lets eviction return a range without a driver memory free for every page. */
struct xs_large_upload_heap
{
    struct xs_large_upload_heap *next;
    struct xs_indirect_upload *pages;
    ID3D12Heap *heap;
};

static void xs_release_large_upload_range(struct xs_device *dev, struct xs_indirect_upload *page)
{
    struct xs_large_upload_heap *heap = page->heap, **link;
    struct xs_indirect_upload **entry;

    AcquireSRWLockExclusive(&dev->large_upload_lock);
    for (entry = &heap->pages; *entry != page; entry = &(*entry)->heap_next) {}
    *entry = page->heap_next;
    page->heap = NULL;
    page->heap_next = NULL;
    if (!heap->pages)
    {
        for (link = &dev->large_upload_heaps; *link != heap; link = &(*link)->next) {}
        *link = heap->next;
        --dev->large_upload_heap_count;
    }
    else heap = NULL;
    ReleaseSRWLockExclusive(&dev->large_upload_lock);
    if (heap)
    {
        ID3D12Heap_Release(heap->heap);
        HeapFree(GetProcessHeap(), 0, heap);
    }
}

static bool xs_place_large_upload(struct xs_device *dev, const D3D12_HEAP_PROPERTIES *props,
        const D3D12_RESOURCE_DESC *desc, struct xs_indirect_upload *page)
{
    struct xs_large_upload_heap *heap;
    struct xs_indirect_upload **entry;
    UINT offset;

    /* Each size class is a multiple of 128 KiB. Bound both the search
     * and the physical cost of heaps pinned by scattered cache entries. */
    if (!dev->large_upload_slabs || desc->Width <= XS_INDIRECT_UPLOAD_POOL_PAGE
            || desc->Width > XS_INDIRECT_UPLOAD_SLAB_SIZE / 4) return false;
    AcquireSRWLockExclusive(&dev->large_upload_lock);
    for (heap = dev->large_upload_heaps; heap; heap = heap->next)
    {
        offset = 0;
        for (entry = &heap->pages; *entry; entry = &(*entry)->heap_next)
        {
            if (offset + desc->Width <= (*entry)->heap_offset) break;
            offset = (*entry)->heap_offset + (*entry)->size;
        }
        if (offset + desc->Width <= XS_INDIRECT_UPLOAD_SLAB_SIZE) break;
    }
    if (!heap)
    {
        D3D12_HEAP_DESC hd = {0};

        if (dev->large_upload_heap_count >= 2 * XS_INDIRECT_UPLOAD_LARGE_MAX / XS_INDIRECT_UPLOAD_SLAB_SIZE
                || !(heap = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*heap))))
            goto fail;
        hd.SizeInBytes = XS_INDIRECT_UPLOAD_SLAB_SIZE;
        hd.Properties = *props;
        hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
        if (FAILED(ID3D12Device2_CreateHeap(dev->host_dev, &hd, &IID_ID3D12Heap, (void **)&heap->heap)))
        {
            HeapFree(GetProcessHeap(), 0, heap);
            goto fail;
        }
        heap->next = dev->large_upload_heaps;
        dev->large_upload_heaps = heap;
        ++dev->large_upload_heap_count;
        entry = &heap->pages;
        offset = 0;
    }
    page->heap = heap;
    page->heap_offset = offset;
    page->size = desc->Width;
    page->heap_next = *entry;
    *entry = page;
    ReleaseSRWLockExclusive(&dev->large_upload_lock);

    /* This page pins its heap while resource creation and mapping run
     * outside the cache and range locks. */
    if (SUCCEEDED(ID3D12Device2_CreatePlacedResource(dev->host_dev, heap->heap, offset, desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&page->resource)))
    {
        if (SUCCEEDED(ID3D12Resource_Map(page->resource, 0, NULL, (void **)&page->data))) return true;
        ID3D12Resource_Release(page->resource);
    }
    page->resource = NULL;
    xs_release_large_upload_range(dev, page);
    return false;

fail:
    ReleaseSRWLockExclusive(&dev->large_upload_lock);
    return false;
}

static struct xs_indirect_upload *xs_device_alloc_indirect_upload_page(struct xs_device *dev, UINT alloc_size)
{
    struct xs_indirect_upload *page = NULL;
    const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_UPLOAD, .CreationNodeMask = 1, .VisibleNodeMask = 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
            .Width = alloc_size, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1,
            .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    struct xs_upload_slab *slab = NULL;

    if (alloc_size <= XS_INDIRECT_UPLOAD_POOL_PAGE)
    {
        AcquireSRWLockExclusive(&dev->indirect_upload_lock);
        if (!(slab = dev->indirect_upload_available))
        {
            D3D12_HEAP_DESC hd = {0};
            UINT i;

            hd.SizeInBytes = XS_INDIRECT_UPLOAD_SLAB_SIZE;
            hd.Properties = heap;
            hd.Alignment = 65536;
            hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
            if ((slab = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*slab))))
            {
                if (FAILED(ID3D12Device2_CreateHeap(dev->host_dev, &hd, &IID_ID3D12Heap, (void **)&slab->heap)))
                {
                    HeapFree(GetProcessHeap(), 0, slab);
                    slab = NULL;
                }
                else
                {
                    for (i = 0; i < XS_UPLOAD_SLAB_PAGES; ++i)
                    {
                        slab->pages[i].slab = slab;
                        slab->pages[i].next = slab->free;
                        slab->free = &slab->pages[i];
                    }
                    slab->count = XS_UPLOAD_SLAB_PAGES;
                    xs_link_upload_slab(dev, slab);
                    dev->indirect_upload_free_count += XS_UPLOAD_SLAB_PAGES;
                    ++dev->indirect_upload_slab_count;
                    dev->indirect_upload_slab_peak = max(dev->indirect_upload_slab_peak, dev->indirect_upload_slab_count);
                }
            }
        }
        if (slab)
        {
            page = slab->free;
            slab->free = page->next;
            page->next = NULL;
            --dev->indirect_upload_free_count;
            if (!--slab->count) xs_unlink_upload_slab(slab);
            desc.Width = XS_INDIRECT_UPLOAD_POOL_PAGE;
        }
        ReleaseSRWLockExclusive(&dev->indirect_upload_lock);
        if (page && page->resource) return page;
    }
    else
    {
        struct xs_indirect_upload **link;

        /* Group slightly different view lengths into reusable size classes. */
        if (alloc_size <= UINT_MAX - (XS_INDIRECT_UPLOAD_SIZE - 1))
            desc.Width = (alloc_size + XS_INDIRECT_UPLOAD_SIZE - 1) & ~(XS_INDIRECT_UPLOAD_SIZE - 1);
        AcquireSRWLockExclusive(&dev->indirect_upload_lock);
        for (link = &dev->indirect_upload_large; (page = *link); link = &page->next)
        {
            if (page->size != desc.Width) continue;
            *link = page->next;
            dev->indirect_upload_large_bytes -= page->size;
            ++dev->indirect_upload_large_hits;
            page->next = NULL;
            break;
        }
        ReleaseSRWLockExclusive(&dev->indirect_upload_lock);
        if (page) return page;
    }

    if (slab)
    {
        UINT64 offset = (page - slab->pages) * (UINT64)XS_INDIRECT_UPLOAD_POOL_PAGE;
        HRESULT hr = ID3D12Device2_CreatePlacedResource(dev->host_dev, slab->heap, offset, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&page->resource);
        if (FAILED(hr) || FAILED(ID3D12Resource_Map(page->resource, 0, NULL, (void **)&page->data)))
        {
            if (page->resource) ID3D12Resource_Release(page->resource);
            page->resource = NULL;
            xs_return_upload_page(dev, page);
            return NULL;
        }
    }
    else if (!(page = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*page)))) return NULL;
    else if (!xs_place_large_upload(dev, &heap, &desc, page)
            && (FAILED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&page->resource))
            || FAILED(ID3D12Resource_Map(page->resource, 0, NULL, (void **)&page->data))))
    {
        if (page->resource) ID3D12Resource_Release(page->resource);
        HeapFree(GetProcessHeap(), 0, page);
        return NULL;
    }
    page->va = ID3D12Resource_GetGPUVirtualAddress(page->resource);
    if (!page->heap) page->size = desc.Width;
    if (page->size > XS_INDIRECT_UPLOAD_POOL_PAGE)
        __atomic_fetch_add(&dev->indirect_upload_large_allocated, page->size, __ATOMIC_RELAXED);
    TRACE("Created %u-byte indirect upload page.\n", page->size);
    return page;
}

static void xs_free_indirect_upload_pages(struct xs_device *dev, struct xs_indirect_upload *page)
{
    while (page)
    {
        struct xs_indirect_upload *next = page->next;
        ID3D12Resource_Unmap(page->resource, 0, NULL);
        ID3D12Resource_Release(page->resource);
        if (page->heap) xs_release_large_upload_range(dev, page);
        if (page->size > XS_INDIRECT_UPLOAD_POOL_PAGE)
            __atomic_fetch_add(&dev->indirect_upload_large_freed, page->size, __ATOMIC_RELAXED);
        HeapFree(GetProcessHeap(), 0, page);
        page = next;
    }
}

static void xs_device_recycle_indirect_upload_page(struct xs_device *dev, struct xs_indirect_upload *page)
{
    if (page->slab)
    {
        xs_return_upload_page(dev, page);
        return;
    }
    page->next = NULL;
    xs_free_indirect_upload_pages(dev, page);
}

/* Return all snapshots at the allocator boundary. Per-allocator high water
 * marks otherwise accumulate even when recording peaks never overlap. */
void xs_device_release_indirect_upload_list(struct xs_device *dev, struct xs_indirect_upload *uploads)
{
    struct xs_indirect_upload *first = NULL, **tail = &first, **link, *page;
    UINT64 bytes = 0;

    if (!dev) return;
    while ((page = uploads))
    {
        uploads = page->next;
        if (page->size <= XS_INDIRECT_UPLOAD_POOL_PAGE)
        {
            xs_device_recycle_indirect_upload_page(dev, page);
            continue;
        }
        *tail = page;
        tail = &page->next;
        bytes += page->size;
    }
    if (!first) return;

    AcquireSRWLockExclusive(&dev->indirect_upload_lock);
    *tail = dev->indirect_upload_large;
    dev->indirect_upload_large = first;
    dev->indirect_upload_large_bytes += bytes;
    if (dev->indirect_upload_large_bytes > XS_INDIRECT_UPLOAD_LARGE_MAX)
    {
        bytes = 0;
        for (link = &dev->indirect_upload_large; (page = *link); link = &page->next)
        {
            if (bytes + page->size > XS_INDIRECT_UPLOAD_LARGE_MAX) break;
            bytes += page->size;
        }
        *link = NULL;
        dev->indirect_upload_large_bytes = bytes;
    }
    ReleaseSRWLockExclusive(&dev->indirect_upload_lock);
    xs_free_indirect_upload_pages(dev, page);
}

static void xs_reset_indirect_upload_pages(struct xs_cmd_alloc *alloc)
{
    struct xs_indirect_upload *uploads = alloc->indirect_uploads;

    alloc->indirect_uploads = NULL;
    alloc->indirect_upload = NULL;
    alloc->indirect_upload_offset = 0;
    xs_device_release_indirect_upload_list(alloc->dev, uploads);
}

/* Closed lists and their replay keep using these pages until the allocator
 * is reset. Resetting a command list alone cannot reclaim its uploads. */
void *xs_cmd_alloc_indirect_upload(struct xs_cmd_alloc *alloc, UINT size, UINT page_size, UINT64 *va,
        ID3D12Resource **resource, UINT *resource_offset)
{
    struct xs_indirect_upload *page;
    UINT32 offset;
    void *ret;

    if (!alloc || !size || size > UINT_MAX - 255u) return NULL;
    size = (size + 255) & ~255u;

    AcquireSRWLockExclusive(&alloc->alloc_lock);
    page = alloc->indirect_upload;
    offset = alloc->indirect_upload_offset;
    if (!page || offset > page->size || size > page->size - offset)
    {
        struct xs_indirect_upload **next = page ? &page->next : &alloc->indirect_uploads;
        UINT alloc_size = max(XS_INDIRECT_UPLOAD_SIZE, max(size, page_size));

        if (!(page = xs_device_alloc_indirect_upload_page(alloc->dev, alloc_size)))
        {
            ReleaseSRWLockExclusive(&alloc->alloc_lock);
            return NULL;
        }
        *next = page;
        offset = 0;
        alloc->indirect_upload = page;
    }

    alloc->indirect_upload_offset = offset + size;
    *va = page->va + offset;
    if (resource) *resource = page->resource;
    if (resource_offset) *resource_offset = offset;
    ret = page->data + offset;
    ReleaseSRWLockExclusive(&alloc->alloc_lock);
    return ret;
}

/* Sizes include the allocator's alignment. A recorded address stays
 * fixed, so only the current tail can grow. */
bool xs_cmd_grow_indirect_upload(struct xs_cmd_alloc *alloc, const void *data, UINT size, UINT grown_size)
{
    const struct xs_indirect_upload *page;
    UINT offset;

    if (!alloc) return false;
    AcquireSRWLockExclusive(&alloc->alloc_lock);
    page = alloc->indirect_upload;
    offset = alloc->indirect_upload_offset;
    if (!page || offset < size || page->data + (offset - size) != data
            || grown_size - size > page->size - offset)
    {
        ReleaseSRWLockExclusive(&alloc->alloc_lock);
        return false;
    }
    alloc->indirect_upload_offset += grown_size - size;
    ReleaseSRWLockExclusive(&alloc->alloc_lock);
    return true;
}

struct xs_indirect_job_table *xs_cmd_alloc_indirect_table(struct xs_cmd_alloc *alloc, UINT64 *va)
{
    struct xs_indirect_job_table *table = xs_cmd_alloc_indirect_upload(alloc, sizeof(*table), 0, va, NULL, NULL);

    if (table) table->count = 0;
    return table;
}

bool xs_cmd_alloc_keep_indirect_source(struct xs_cmd_alloc *alloc, struct xs_resource *source)
{
    UINT32 i;

    if (!alloc) return false;
    AcquireSRWLockExclusive(&alloc->alloc_lock);
    for (i = 0; i < alloc->indirect_source_count; ++i)
    {
        if (alloc->indirect_sources[i] == source)
        {
            ReleaseSRWLockExclusive(&alloc->alloc_lock);
            return true;
        }
    }
    if (i == alloc->indirect_source_capacity)
    {
        UINT32 capacity = max(8u, i * 2u);
        void *sources = alloc->indirect_sources
                ? HeapReAlloc(GetProcessHeap(), 0, alloc->indirect_sources, capacity * sizeof(*alloc->indirect_sources))
                : HeapAlloc(GetProcessHeap(), 0, capacity * sizeof(*alloc->indirect_sources));

        if (!sources)
        {
            ReleaseSRWLockExclusive(&alloc->alloc_lock);
            return false;
        }
        alloc->indirect_sources = sources;
        alloc->indirect_source_capacity = capacity;
    }
    IUnknown_AddRef((IUnknown *)source);
    alloc->indirect_sources[alloc->indirect_source_count++] = source;
    ReleaseSRWLockExclusive(&alloc->alloc_lock);
    return true;
}

static void xs_cmd_alloc_release_indirect_sources(struct xs_cmd_alloc *alloc)
{
    while (alloc->indirect_source_count)
    {
        struct xs_resource *source = alloc->indirect_sources[--alloc->indirect_source_count];

        IUnknown_Release((IUnknown *)source);
    }
}

static HRESULT WINAPI xs_ca_QI(struct xs_cmd_alloc *a, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    InterlockedIncrement(&a->hdr.m_RefCount);
    *out = a;
    return S_OK;
}
static ULONG WINAPI xs_ca_AddRef(struct xs_cmd_alloc *a) { return (ULONG)InterlockedIncrement(&a->hdr.m_RefCount); }
static ULONG WINAPI xs_ca_Release(struct xs_cmd_alloc *a)
{
    ULONG r = (ULONG)InterlockedDecrement(&a->hdr.m_RefCount);
    if (!r)
    {
        xs_cmd_alloc_release_host(a);
        xs_mirror_pages_reset(a);
        while (a->indirect_uploads)
        {
            struct xs_indirect_upload *page = a->indirect_uploads;

            a->indirect_uploads = page->next;
            xs_device_recycle_indirect_upload_page(a->dev, page);
        }
        xs_cmd_alloc_release_indirect_sources(a);
        if (a->indirect_sources) HeapFree(GetProcessHeap(), 0, a->indirect_sources);
        if (a->ia_snapshot.data) HeapFree(GetProcessHeap(), 0, a->ia_snapshot.data);
        if (a->scratch_pool) VirtualFree(a->scratch_pool, 0, MEM_RELEASE);
        xs_priv_destroy(&a->priv);
        xs_device_release(a->dev);
        HeapFree(GetProcessHeap(), 0, a);
    }
    return r;
}
static HRESULT WINAPI xs_ca_GetPrivateData(struct xs_cmd_alloc *a, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&a->priv, g, sz, d); }
static HRESULT WINAPI xs_ca_SetPrivateData(struct xs_cmd_alloc *a, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&a->priv, g, sz, d); }
static HRESULT WINAPI xs_ca_SetPrivateDataInterface(struct xs_cmd_alloc *a, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&a->priv, g, d); }
static HRESULT WINAPI xs_ca_SetName(struct xs_cmd_alloc *a, LPCWSTR n) { xs_cmd_alloc_set_host_name(a, n); return S_OK; }
static void WINAPI xs_ca_GetDevice(struct xs_cmd_alloc *a, REFIID riid, void **out) { if (out) { xs_device_addref(a->dev); *out = a->dev; } }
/* Called under alloc_lock while the old generation still owns the pages. */
void xs_cmd_alloc_reset_snapshots(struct xs_cmd_alloc *a)
{
    xs_mirror_pages_reset(a);
    a->scratch_used = 0;
    xs_reset_indirect_upload_pages(a);
    a->ia_snapshot.size = 0;
    xs_cmd_alloc_release_indirect_sources(a);
}

static HRESULT WINAPI xs_ca_Reset(struct xs_cmd_alloc *a)
{
    return xs_cmd_alloc_reset_host(a);
}
static void WINAPI xs_ca_SetAllocatorCallbackX(struct xs_cmd_alloc *a, void *cb, UINT64 ctx) {}

static const void * const g_xs_cmd_alloc_vtbl[10] =
{
    xs_ca_QI, xs_ca_AddRef, xs_ca_Release,
    xs_ca_GetPrivateData, xs_ca_SetPrivateData, xs_ca_SetPrivateDataInterface, xs_ca_SetName,
    xs_ca_GetDevice,
    xs_ca_Reset, xs_ca_SetAllocatorCallbackX,
};

HRESULT xs_cmd_alloc_create(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE type, REFIID riid, void **out)
{
    struct xs_cmd_alloc *a;
    D3D12_COMMAND_LIST_TYPE host_type = type;
    HRESULT hr;
    if (!out) return E_POINTER;
    if (dev->sparse) host_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    else if ((UINT)host_type >= 4) host_type = D3D12_COMMAND_LIST_TYPE_COPY; /* Xbox DMA -> COPY */
    if (host_type == D3D12_COMMAND_LIST_TYPE_COMPUTE && xs_single_queue_mode()) host_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    a = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*a));
    if (!a) return E_OUTOFMEMORY;
    a->hdr.m_pFunction = g_xs_cmd_alloc_vtbl;
    a->hdr.m_RefCount = 1;
    xs_priv_init(&a->priv);
    a->dev = dev;
    xs_device_addref(dev);
    a->type = type;
    a->host_type = host_type;
    InitializeSRWLock(&a->alloc_lock);
    hr = xs_device_acquire_initial_host_alloc(dev, host_type, a);
    if (FAILED(hr))
    {
        xs_ca_Release(a);
        return hr;
    }
    *out = a;
    return S_OK;
}

/* ============================================================================
 * ID3D12RootSignature (9-slot Scarlett Monolithic Table)
 * ============================================================================ */

static HRESULT WINAPI xs_rs_QI(struct xs_root_sig *rs, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    InterlockedIncrement(&rs->hdr.m_RefCount);
    *out = rs;
    return S_OK;
}
static ULONG WINAPI xs_rs_AddRef(struct xs_root_sig *rs) { return (ULONG)InterlockedIncrement(&rs->hdr.m_RefCount); }
static void xs_preload_mesh_root(struct xs_root_sig *rs);
static void xs_release_prepared_meshes(struct xs_root_sig *rs);

static ULONG WINAPI xs_rs_Release(struct xs_root_sig *rs)
{
    ULONG r = (ULONG)InterlockedDecrement(&rs->hdr.m_RefCount);
    if (!r)
    {
        xs_release_prepared_meshes(rs);
        if (rs->host_rs) ID3D12RootSignature_Release(rs->host_rs);
        if (rs->quad_rs) ID3D12RootSignature_Release(rs->quad_rs);
        if (rs->mesh_merge.host_rs) ID3D12RootSignature_Release(rs->mesh_merge.host_rs);
        if (rs->mesh_merge_texel.host_rs) ID3D12RootSignature_Release(rs->mesh_merge_texel.host_rs);
        if (rs->compute_batch_rs) ID3D12RootSignature_Release(rs->compute_batch_rs);
        if (rs->params) HeapFree(GetProcessHeap(), 0, rs->params);
        if (rs->orig_blob) HeapFree(GetProcessHeap(), 0, rs->orig_blob);
        xs_priv_destroy(&rs->priv);
        xs_device_release(rs->dev);
        HeapFree(GetProcessHeap(), 0, rs);
    }
    return r;
}
static HRESULT WINAPI xs_rs_GetPrivateData(struct xs_root_sig *rs, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&rs->priv, g, sz, d); }
static HRESULT WINAPI xs_rs_SetPrivateData(struct xs_root_sig *rs, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&rs->priv, g, sz, d); }
static HRESULT WINAPI xs_rs_SetPrivateDataInterface(struct xs_root_sig *rs, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&rs->priv, g, d); }
static HRESULT WINAPI xs_rs_SetName(struct xs_root_sig *rs, LPCWSTR n) { if (rs->host_rs && n) ID3D12RootSignature_SetName(rs->host_rs, n); return S_OK; }
static void WINAPI xs_rs_GetDevice(struct xs_root_sig *rs, REFIID riid, void **out) { if (out) { xs_device_addref(rs->dev); *out = rs->dev; } }
static HRESULT WINAPI xs_rs_GetComputeDescriptorX(struct xs_root_sig *rs, void *desc, UINT *size)
{
    if (size) *size = 0;
    return S_OK;
}

static const void * const g_xs_rs_vtbl[9] =
{
    xs_rs_QI, xs_rs_AddRef, xs_rs_Release,
    xs_rs_GetPrivateData, xs_rs_SetPrivateData, xs_rs_SetPrivateDataInterface, xs_rs_SetName,
    xs_rs_GetDevice, xs_rs_GetComputeDescriptorX,
};

/* Patch Xbox high flag bits out of a DXBC RTS0 chunk in-place on a temporary copy */

static ID3D12RootSignature *create_direct_heap_fallback_rs(struct xs_device *dev)
{
    D3D12_ROOT_PARAMETER param = {0};
    D3D12_ROOT_SIGNATURE_DESC desc = {0};
    ID3DBlob *blob = NULL, *err = NULL;
    ID3D12RootSignature *rs = NULL;

    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    param.Constants.ShaderRegister = 0;
    param.Constants.RegisterSpace = 0;
    param.Constants.Num32BitValues = 32;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    desc.NumParameters = 1;
    desc.pParameters = &param;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
               | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
               | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;

    if (SUCCEEDED(xs_host_D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err)))
    {
        ID3D12Device2_CreateRootSignature(dev->host_dev, 0,
                ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                &IID_ID3D12RootSignature, (void **)&rs);
        ID3D10Blob_Release(blob);
    }
    if (err) ID3D10Blob_Release(err);
    return rs;
}

static void xs_root_sig_init_mesh_merge(struct xs_root_sig *rs, const void *blob, SIZE_T size)
{
    ID3D12VersionedRootSignatureDeserializer *deserializer;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc;
    struct xs_device *dev = rs->dev;
    struct xs_mesh_batch_layout *texel;
    UINT i, words, address_words;

    if (!dev->mesh_merge_signature || (rs->num_params && !rs->params) || rs->total_user_data_dwords > 64)
        return;
    rs->mesh_merge_srv = UINT_MAX;
    for (i = 0; i < rs->num_params; ++i)
    {
        const struct xs_root_param *param = &rs->params[i];

        if (param->type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE
                || param->type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
            continue;
        if (param->type != D3D12_ROOT_PARAMETER_TYPE_SRV || param->vk_binding || rs->mesh_merge_srv != UINT_MAX)
            return;
        rs->mesh_merge_srv = i;
    }
    words = max(1u, rs->num_desc_tables ? rs->desc_table_pc_offset / 4 + rs->num_desc_tables
            : rs->total_pc_const_bytes / 4);
    if (words > XS_MESH_MERGE_MAX_DWORDS
            || FAILED(xs_host_D3D12CreateVersionedRootSignatureDeserializer(blob, size,
            &IID_ID3D12VersionedRootSignatureDeserializer, (void **)&deserializer))) return;
    if (SUCCEEDED(ID3D12VersionedRootSignatureDeserializer_GetRootSignatureDescAtVersion(
            deserializer, D3D_ROOT_SIGNATURE_VERSION_1_0, &desc)))
    {
        address_words = rs->mesh_merge_srv == UINT_MAX ? 0 : WINE_D3D12_MESH_BATCH_ADDRESS_DWORDS;
        if (dev->create_mesh_address_root && (!address_words || rs->ssbo_root_srv == !!dev->create_ssbo_root_sig)
                && words + address_words <= XS_MESH_MERGE_MAX_DWORDS
                && SUCCEEDED(dev->create_mesh_address_root((ID3D12Device *)dev->host_dev, &desc->Desc_1_0,
                &rs->mesh_merge.host_rs, &rs->mesh_merge.address_offset)))
        {
            rs->mesh_merge.addresses = true;
            rs->mesh_merge.record_dwords = words + address_words;
        }
        /* Physical reads cannot replace texel views for our sparse windows.
         * Keep both counted layouts when this device can place sparse buffers. */
        if (!dev->mesh_merge_direct && !rs->ssbo_root_srv
                && (!rs->mesh_merge.addresses || (dev->sparse && address_words)))
        {
            texel = rs->mesh_merge.addresses ? &rs->mesh_merge_texel : &rs->mesh_merge;
            texel->shared_srv = address_words && dev->add_mesh_merge_view && words < XS_MESH_MERGE_MAX_DWORDS;
            texel->record_dwords = words + texel->shared_srv;
            dev->create_mesh_merge_root((ID3D12Device *)dev->host_dev, &desc->Desc_1_0,
                    &texel->host_rs, &texel->descriptor_set);
        }
    }
    ID3D12VersionedRootSignatureDeserializer_Release(deserializer);
}

static void xs_root_sig_init_compute_batch(struct xs_root_sig *rs, const void *blob, SIZE_T size)
{
    ID3D12VersionedRootSignatureDeserializer *deserializer;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *source;
    D3D12_ROOT_PARAMETER params[64];
    D3D12_ROOT_SIGNATURE_DESC desc;
    const struct wine_d3d12_uniform_buffer_limits *limits = &rs->dev->host_uniform_buffer_limits;
    UINT words, aligned_words, cbv_size, cbv_records = 0;
    bool cbv;
    ID3DBlob *serialized;

    if (!rs->dev->compute_batch_enabled || rs->has_root_descs || !rs->num_desc_tables || !rs->params
            || rs->num_params >= ARRAY_SIZE(params) || rs->total_user_data_dwords > 62)
        return;
    words = rs->desc_table_pc_offset / sizeof(UINT32) + rs->num_desc_tables;
    if (words > 63 || FAILED(xs_host_D3D12CreateVersionedRootSignatureDeserializer(blob, size,
            &IID_ID3D12VersionedRootSignatureDeserializer, (void **)&deserializer))) return;
    aligned_words = (words + 3) & ~3u;
    cbv_size = min(limits->max_range, D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u);
    /* Keep the full group map even if the remaining range holds fewer
     * dispatch records. A multi-group dispatch still uses just one record. */
    if (words > 1 && rs->dev->host_push_root_cbv && limits->offset_alignment
            && !(D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT % limits->offset_alignment)
            && cbv_size > XS_COMPUTE_BATCH_GROUPS * sizeof(UINT32))
        cbv_records = (cbv_size / sizeof(UINT32) - XS_COMPUTE_BATCH_GROUPS) / aligned_words;
    cbv = cbv_records > 1;
    if (SUCCEEDED(ID3D12VersionedRootSignatureDeserializer_GetRootSignatureDescAtVersion(
            deserializer, D3D_ROOT_SIGNATURE_VERSION_1_0, &source)))
    {
        desc = source->Desc_1_0;
        memcpy(params, desc.pParameters, desc.NumParameters * sizeof(*params));
        params[desc.NumParameters++] = (D3D12_ROOT_PARAMETER){
                .ParameterType = cbv ? D3D12_ROOT_PARAMETER_TYPE_CBV : D3D12_ROOT_PARAMETER_TYPE_SRV,
                .Descriptor = {0, 0x7fff0000}, .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL};
        desc.pParameters = params;
        if (SUCCEEDED(xs_host_D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &serialized, NULL)))
        {
            if (SUCCEEDED(ID3D12Device2_CreateRootSignature(rs->dev->host_dev, 0,
                    ID3D10Blob_GetBufferPointer(serialized), ID3D10Blob_GetBufferSize(serialized),
                    &IID_ID3D12RootSignature, (void **)&rs->compute_batch_rs)))
            {
                rs->compute_batch_cbv = cbv;
                rs->compute_batch_dwords = cbv ? aligned_words : words;
                rs->compute_batch_max_records = cbv ? min(cbv_records, XS_COMPUTE_BATCH_GROUPS)
                        : XS_COMPUTE_BATCH_GROUPS;
            }
            ID3D10Blob_Release(serialized);
        }
    }
    ID3D12VersionedRootSignatureDeserializer_Release(deserializer);
}

HRESULT xs_root_sig_create(struct xs_device *dev, UINT node_mask, const void *blob, SIZE_T size,
        REFIID riid, void **out)
{
    struct xs_root_sig *rs;
    BYTE *copy;
    HRESULT hr;

    if (!blob || !size || !out) return E_INVALIDARG;

    rs = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*rs));
    if (!rs) return E_OUTOFMEMORY;
    rs->hdr.m_pFunction = g_xs_rs_vtbl;
    rs->hdr.m_RefCount = 1;
    xs_priv_init(&rs->priv);
    rs->dev = dev;
    xs_device_addref(dev);

    copy = HeapAlloc(GetProcessHeap(), 0, size);
    if (!copy) { xs_rs_Release(rs); return E_OUTOFMEMORY; }
    memcpy(copy, blob, size);
    rs->orig_blob = copy;
    rs->orig_blob_size = size;

    /* Sanitize Xbox high flag bits out of RTS0 before deserializing / creating on host */
    {
        BYTE *sanitized = HeapAlloc(GetProcessHeap(), 0, size);
        if (!sanitized) { xs_rs_Release(rs); return E_OUTOFMEMORY; }
        memcpy(sanitized, blob, size);
        xs_root_sig_sanitize(sanitized, size, &rs->orig_flags);

        /* Record Scarlett parameter layout for command-list user-data packing */
        xs_root_sig_parse(rs, sanitized, size);

        if (dev->create_ssbo_root_sig && rs->has_root_srv)
        {
            hr = dev->create_ssbo_root_sig(dev->host_dev0, sanitized, size,
                    &IID_ID3D12RootSignature, (void **)&rs->host_rs);
            if (SUCCEEDED(hr))
                rs->ssbo_root_srv = true;
            else
                hr = ID3D12Device2_CreateRootSignature(dev->host_dev, node_mask, sanitized, size,
                        &IID_ID3D12RootSignature, (void **)&rs->host_rs);
        }
        else
        {
            hr = ID3D12Device2_CreateRootSignature(dev->host_dev, node_mask, sanitized, size,
                    &IID_ID3D12RootSignature, (void **)&rs->host_rs);
        }
        if (SUCCEEDED(hr))
        {
            xs_root_sig_init_mesh_merge(rs, sanitized, size);
            xs_root_sig_init_compute_batch(rs, sanitized, size);
        }
        HeapFree(GetProcessHeap(), 0, sanitized);

        if (FAILED(hr))
        {
            WARN("host CreateRootSignature failed hr=%#x, falling back to direct-heap root signature\n", (unsigned)hr);
            rs->host_rs = dev->direct_heap_rs;
            if (rs->host_rs) ID3D12RootSignature_AddRef(rs->host_rs);
        }
    }

    if (dev->mesh_plan && rs->host_rs && rs->host_rs != dev->direct_heap_rs)
        xs_preload_mesh_root(rs);
    *out = rs;
    return S_OK;
}

/* ============================================================================
 * ID3D12PipelineState (14-slot Scarlett Monolithic Table, Lazy Materialization)
 * ============================================================================ */

static void copy_shader_blob(const D3D12_SHADER_BYTECODE *src, struct xs_shader_blob *dst)
{
    dst->data = NULL;
    dst->size = 0;
    if (src && src->pShaderBytecode && src->BytecodeLength)
    {
        dst->data = HeapAlloc(GetProcessHeap(), 0, src->BytecodeLength);
        if (dst->data)
        {
            memcpy(dst->data, src->pShaderBytecode, src->BytecodeLength);
            dst->size = src->BytecodeLength;
        }
    }
}

static void free_shader_blob(struct xs_shader_blob *b)
{
    if (b->data) HeapFree(GetProcessHeap(), 0, b->data);
    b->data = NULL;
    b->size = 0;
}

static HRESULT WINAPI xs_pso_QI(struct xs_pso *p, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    InterlockedIncrement(&p->hdr.m_RefCount);
    *out = p;
    return S_OK;
}
static ULONG WINAPI xs_pso_AddRef(struct xs_pso *p) { return (ULONG)InterlockedIncrement(&p->hdr.m_RefCount); }
static ULONG WINAPI xs_pso_Release(struct xs_pso *p)
{
    ULONG r = (ULONG)InterlockedDecrement(&p->hdr.m_RefCount);
    if (!r)
    {
        ID3D12PipelineState *host[5] = {p->host_pso, p->host_rect_pso, p->mesh_merge_pso,
                p->mesh_merge_texel_pso, p->compute_batch_pso};
        UINT i;

        /* Preload jobs are private and never record work. Every real PSO
         * using a published host pipeline has its own retired reference. */
        for (i = 0; i < ARRAY_SIZE(host); ++i)
        {
            if (!host[i]) continue;
            if (p->preload_target) ID3D12PipelineState_Release(host[i]);
            else xs_device_retire_host_object(p->dev, (IUnknown *)host[i]);
        }
        for (i = 0; i < ARRAY_SIZE(p->quad_variants); ++i)
            if (p->quad_variants[i]) xs_pso_Release(p->quad_variants[i]);
        if (p->rs) xs_rs_Release(p->rs);
        free_shader_blob(&p->vs); free_shader_blob(&p->ps);
        free_shader_blob(&p->hs); free_shader_blob(&p->ds);
        free_shader_blob(&p->gs); free_shader_blob(&p->cs);
        free_shader_blob(&p->ms); free_shader_blob(&p->as);
        if (p->semantic_names)
        {
            for (i = 0; i < p->num_input_elems; ++i)
                if (p->semantic_names[i]) HeapFree(GetProcessHeap(), 0, p->semantic_names[i]);
            HeapFree(GetProcessHeap(), 0, p->semantic_names);
        }
        if (p->input_elems) HeapFree(GetProcessHeap(), 0, p->input_elems);
        xs_priv_destroy(&p->priv);
        DeleteCriticalSection(&p->compile_lock);
        xs_device_release(p->dev);
        HeapFree(GetProcessHeap(), 0, p);
    }
    return r;
}
static HRESULT WINAPI xs_pso_GetPrivateData(struct xs_pso *p, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&p->priv, g, sz, d); }
static HRESULT WINAPI xs_pso_SetPrivateData(struct xs_pso *p, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&p->priv, g, sz, d); }
static HRESULT WINAPI xs_pso_SetPrivateDataInterface(struct xs_pso *p, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&p->priv, g, d); }
static HRESULT WINAPI xs_pso_SetName(struct xs_pso *p, LPCWSTR n) { return S_OK; }
static void WINAPI xs_pso_GetDevice(struct xs_pso *p, REFIID riid, void **out) { if (out) { xs_device_addref(p->dev); *out = p->dev; } }
static HRESULT WINAPI xs_pso_GetCachedBlob(struct xs_pso *p, void **blob) { return xs_blob_create(0, NULL, blob); }
static HRESULT WINAPI xs_pso_GetGraphicsDesc(struct xs_pso *p, D3D12_GRAPHICS_PIPELINE_STATE_DESC *d, void *ext, UINT cnt, void *so, void *il)
{
    if (d) *d = p->gfx_desc;
    return S_OK;
}
static HRESULT WINAPI xs_pso_GetComputeDesc(struct xs_pso *p, D3D12_COMPUTE_PIPELINE_STATE_DESC *d, void *ext, UINT cnt)
{
    if (d) *d = p->cmp_desc;
    return S_OK;
}
static HRESULT WINAPI xs_pso_GetInformationX(struct xs_pso *p, UINT info, UINT64 opt, void **blob)
{
    struct xs_fssm_program shader;
    HRESULT hr = E_NOTIMPL;

    if (!blob) return E_POINTER;
    *blob = NULL;
    if (info > 1 || (info == 1 && !p->is_compute)) return E_INVALIDARG;
    if (info || !p->is_compute) return E_NOTIMPL;

    /* Scratch per wave in units of 256 dwords. The caller reads one UINT even when scratch is disabled. */
    if (!xs_dxbc_parse_fssm(p->cs.data, p->cs.size, XS_STAGE_CS, &shader)) return E_NOTIMPL;
    if (shader.stage == XS_STAGE_CS && shader.scratch_size_known)
        hr = xs_blob_create(sizeof(shader.scratch_per_wave_kib), &shader.scratch_per_wave_kib, blob);
    xs_fssm_free(&shader);
    return hr;
}
static HRESULT WINAPI xs_pso_SetOptionX(struct xs_pso *p, UINT t, UINT64 f, UINT sz, const void *d) { return S_OK; }
static HRESULT WINAPI xs_pso_PatchShadersX(struct xs_pso *p, const void *vs, const void *ps, const void *es,
        const void *gs, const void *ls, const void *hs, const void *fs, const void *cs) { return S_OK; }

static const void * const g_xs_pso_vtbl[14] =
{
    xs_pso_QI, xs_pso_AddRef, xs_pso_Release,
    xs_pso_GetPrivateData, xs_pso_SetPrivateData, xs_pso_SetPrivateDataInterface, xs_pso_SetName,
    xs_pso_GetDevice,
    xs_pso_GetCachedBlob, xs_pso_GetGraphicsDesc, xs_pso_GetComputeDesc,
    xs_pso_GetInformationX, xs_pso_SetOptionX, xs_pso_PatchShadersX,
};

static struct xs_pso *alloc_xs_pso(struct xs_device *dev, struct xs_root_sig *rs)
{
    struct xs_pso *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*p));
    if (!p) return NULL;
    p->hdr.m_pFunction = g_xs_pso_vtbl;
    p->hdr.m_RefCount = 1;
    xs_priv_init(&p->priv);
    InitializeCriticalSection(&p->compile_lock);
    p->dev = dev;
    xs_device_addref(dev);
    p->rs = rs;
    if (rs) xs_rs_AddRef(rs);
    return p;
}

static void copy_input_layout(struct xs_pso *p, const D3D12_INPUT_LAYOUT_DESC *il)
{
    UINT i;
    if (!il || !il->NumElements || !il->pInputElementDescs) return;
    p->num_input_elems = il->NumElements;
    p->input_elems = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, il->NumElements * sizeof(*p->input_elems));
    p->semantic_names = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, il->NumElements * sizeof(*p->semantic_names));
    if (!p->input_elems || !p->semantic_names) { p->num_input_elems = 0; return; }
    for (i = 0; i < il->NumElements; ++i)
    {
        p->input_elems[i] = il->pInputElementDescs[i];
        p->input_elems[i].Format = xs_sanitize_format(p->input_elems[i].Format);
        if (il->pInputElementDescs[i].SemanticName)
        {
            SIZE_T len = strlen(il->pInputElementDescs[i].SemanticName) + 1;
            p->semantic_names[i] = HeapAlloc(GetProcessHeap(), 0, len);
            if (p->semantic_names[i]) memcpy(p->semantic_names[i], il->pInputElementDescs[i].SemanticName, len);
            p->input_elems[i].SemanticName = p->semantic_names[i];
        }
    }
}

static void xs_pso_scan_stage_tables(struct xs_pso *p, const struct xs_shader_blob *blob,
        enum xs_hw_stage stage, bool *all_ok)
{
    struct xs_fssm_program prog;
    UINT32 i;

    if (!blob || !blob->data || !blob->size) return;
    if (!xs_dxbc_parse_fssm(blob->data, blob->size, stage, &prog))
    {
        *all_ok = false;
        return;
    }
    if (prog.is_pc_dxbc || prog.is_raw_spirv)
    {
        *all_ok = false;
        xs_fssm_free(&prog);
        return;
    }
    for (i = 0; i < prog.used_res_count; ++i)
    {
        const struct xs_fssm_used_res *u = &prog.used_res[i];
        UINT32 div, slot;
        if (u->root_type != XS_ROOT_TABLE) continue;
        div = (u->res_type == XS_RES_SAMPLER) ? 4u : 8u;
        slot = u->table_offset_dwords / div;
        if (u->root_slot >= XS_PSO_MAX_TABLES || slot >= XS_PSO_SLOT_WORDS * 64u)
        {
            *all_ok = false;
            continue;
        }
        p->table_slot_mask[u->root_slot][slot >> 6] |= 1ull << (slot & 63u);
        if (slot + 1u > p->table_slot_max[u->root_slot])
            p->table_slot_max[u->root_slot] = slot + 1u;
    }
    xs_fssm_free(&prog);
}

static void xs_pso_scan_table_slots(struct xs_pso *p)
{
    bool all_ok = true;
    if (!p) return;
    memset(p->table_slot_max, 0, sizeof(p->table_slot_max));
    memset(p->table_slot_mask, 0, sizeof(p->table_slot_mask));
    p->table_slots_known = false;
    if (p->is_compute)
        xs_pso_scan_stage_tables(p, &p->cs, XS_STAGE_CS, &all_ok);
    else
    {
        xs_pso_scan_stage_tables(p, &p->vs, XS_STAGE_VS, &all_ok);
        xs_pso_scan_stage_tables(p, &p->ps, XS_STAGE_PS, &all_ok);
        xs_pso_scan_stage_tables(p, &p->hs, XS_STAGE_HS, &all_ok);
        xs_pso_scan_stage_tables(p, &p->ds, XS_STAGE_DS, &all_ok);
        xs_pso_scan_stage_tables(p, &p->gs, XS_STAGE_GS, &all_ok);
        xs_pso_scan_stage_tables(p, &p->ms, XS_STAGE_MS, &all_ok);
        xs_pso_scan_stage_tables(p, &p->as, XS_STAGE_AS, &all_ok);
    }
    p->table_slots_known = all_ok;
}

static void xs_device_enqueue_precompile(struct xs_device *dev, struct xs_pso *p);
static bool xs_use_prepared_mesh(struct xs_pso *p);
static void xs_publish_prepared_mesh(struct xs_pso *p);
static bool xs_preload_cached_psos_enabled(void);
static void xs_pso_fingerprint(const struct xs_pso *p, UINT32 quad_mask, UINT64 *k0_out, UINT64 *k1_out);

static bool xs_variant_trace(void)
{
    const char *trace = XS_GETENV("XS_VARIANT_TRACE");
    return trace && !strcmp(trace, "1");
}

/* A coverage variant goes through the same workers as an ordinary pipeline. Own its inputs
 * so a worker can finish after the game releases the unmasked pipeline. */
static struct xs_pso *xs_pso_create_quad_variant(struct xs_pso *p, UINT32 mask)
{
    const struct xs_shader_blob *src[] = {&p->vs, &p->ps, &p->hs, &p->ds, &p->gs, &p->ms, &p->as};
    struct xs_pso *v = alloc_xs_pso(p->dev, p->rs);
    UINT i;

    if (!v) return NULL;
    v->is_mesh = p->is_mesh;
    v->domain_mesh_1d = p->domain_mesh_1d;
    v->depth_bounds_enable = p->depth_bounds_enable;
    v->gfx_desc = p->gfx_desc;
    v->quad_pixel_mask = mask;
    v->table_slots_known = p->table_slots_known;
    memcpy(v->table_slot_max, p->table_slot_max, sizeof(v->table_slot_max));
    memcpy(v->table_slot_mask, p->table_slot_mask, sizeof(v->table_slot_mask));
    if (p->num_input_elems)
    {
        D3D12_INPUT_LAYOUT_DESC layout = {p->input_elems, p->num_input_elems};
        copy_input_layout(v, &layout);
        if (v->num_input_elems != p->num_input_elems) goto failed;
        for (i = 0; i < p->num_input_elems; ++i)
            if (p->input_elems[i].SemanticName && !v->input_elems[i].SemanticName) goto failed;
    }

    {
        struct xs_shader_blob *dst[] = {&v->vs, &v->ps, &v->hs, &v->ds, &v->gs, &v->ms, &v->as};
        for (i = 0; i < ARRAY_SIZE(src); ++i)
        {
            D3D12_SHADER_BYTECODE code = {src[i]->data, src[i]->size};
            copy_shader_blob(&code, dst[i]);
            if (dst[i]->size != src[i]->size) goto failed;
        }
    }
    if (xs_variant_trace())
    {
        UINT64 lo, hi;
        xs_pso_fingerprint(p, p->quad_pixel_mask, &lo, &hi);
        WARN("PSO_CLONE base=%p key=%016I64x%016I64x child=%p mask=%u pc=%u tables=%u\n",
                p, lo, hi, v, mask, p->rs ? p->rs->total_pc_const_bytes : 0,
                p->rs ? p->rs->num_desc_tables : 0);
    }
    return v;

failed:
    xs_pso_Release(v);
    return NULL;
}

HRESULT xs_pso_create_graphics(struct xs_device *dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
        REFIID riid, void **out)
{
    struct xs_pso *p;
    UINT i;
    if (!desc || !out) return E_INVALIDARG;
    p = alloc_xs_pso(dev, (struct xs_root_sig *)desc->pRootSignature);
    if (!p) return E_OUTOFMEMORY;
    p->is_compute = false;
    p->gfx_desc = *desc;
    for (i = 0; i < 8; ++i) p->gfx_desc.RTVFormats[i] = xs_sanitize_format(desc->RTVFormats[i]);
    p->gfx_desc.DSVFormat = xs_sanitize_format(desc->DSVFormat);
    copy_input_layout(p, &desc->InputLayout);
    copy_shader_blob(&desc->VS, &p->vs);
    copy_shader_blob(&desc->PS, &p->ps);
    copy_shader_blob(&desc->HS, &p->hs);
    copy_shader_blob(&desc->DS, &p->ds);
    copy_shader_blob(&desc->GS, &p->gs);
    xs_pso_scan_table_slots(p);
    xs_dlssg_classify_pso(p);
    xs_device_enqueue_precompile(dev, p);
    *out = p;
    return S_OK;
}

static bool xs_addr_in_module(const void *addr, const WCHAR *name)
{
    HMODULE m = GetModuleHandleW(name);
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)m;
    const IMAGE_NT_HEADERS *nt;
    if (!m || !addr || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    nt = (const IMAGE_NT_HEADERS *)((const BYTE *)m + dos->e_lfanew);
    return (const BYTE *)addr >= (const BYTE *)m && (const BYTE *)addr < (const BYTE *)m + nt->OptionalHeader.SizeOfImage;
}

/* The title's ray tracing is its own software: XboxBvhBuilder.dll (shipped beside the executable) creates about
 * 50 compute programs that build and refit acceleration structures in title memory through raw addresses, and the
 * title's trace programs walk them. Nothing of that is described to the graphics API. Until title memory by address
 * and exact partial thread groups exist here, these programs can only write garbage into the title's structures,
 * so they are recognised (their bytecode lives in that DLL's image) and left out unless XS_BVH_BUILDER=1. With no
 * structures every ray of the trace programs misses (see GFX10_ENC_FLAT in shader_spirv.c). */
bool xs_bvh_builder_enabled(void)
{
    static int on = -1;
    if (on < 0) on = getenv("XS_BVH_BUILDER") ? 1 : 0;
    return on;
}

/* Position of an ASCII name inside a shader container, or NULL (containers keep their source name and path). */
static const BYTE *xs_blob_find(const struct xs_shader_blob *b, const char *needle)
{
    const BYTE *d = b->data, *end;
    SIZE_T n = strlen(needle);
    if (!d || b->size < n) return NULL;
    for (end = d + b->size - n; d <= end; ++d)
        if (*d == (BYTE)needle[0] && !memcmp(d, needle, n)) return d;
    return NULL;
}

/* The outside renderer reuses two GPU argument arenas. The same shaders can
 * appear with other CPU producers, so verify this build's reset loop. */
static bool xs_has_cull_record_constructor(void)
{
    static const BYTE expected[32] = {
        0x68,0x9c,0xd7,0x91,0x2a,0x0d,0xb9,0x3d,0x0b,0x4d,0xf1,0x47,0x6a,0x06,0xc9,0x73,
        0x37,0x87,0xd5,0x58,0x12,0x5e,0x29,0xc2,0x28,0x72,0xf0,0xa6,0x68,0x81,0xf5,0xe3};
    const BYTE *base = (const BYTE *)GetModuleHandleW(NULL);
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS *nt;
    BYTE code[0x130], digest[32];
    SIZE_T read;
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.TimeDateStamp != 0x6af783d4
            || nt->OptionalHeader.SizeOfImage != 0xb06d000
            || !ReadProcessMemory(GetCurrentProcess(), base + 0x4e31d70, code, sizeof(code), &read)
            || read != sizeof(code)) return false;
    xs_sha256(code, sizeof(code), digest);
    return !memcmp(digest, expected, sizeof(expected));
}

static bool xs_has_indexed_record_constructor(void)
{
    static const BYTE expected[32] = {
        0x1a,0x28,0x03,0x80,0x33,0xb8,0xcf,0xc7,0x5a,0xd5,0x50,0xb1,0xb1,0x91,0xfb,0xf2,
        0x4c,0x60,0xca,0xd1,0x2d,0xd1,0x39,0x78,0xae,0xbe,0xe6,0x43,0x95,0xf8,0x24,0x78};
    const BYTE *base = (const BYTE *)GetModuleHandleW(NULL);
    BYTE code[0x102c], digest[32];
    SIZE_T read;

    if ((XS_GETENV("XS_INDEXED_JOB_PUBLISH") && !strcmp(XS_GETENV("XS_INDEXED_JOB_PUBLISH"), "0"))
            || !xs_has_cull_record_constructor()
            || !ReadProcessMemory(GetCurrentProcess(), base + 0x35a3b80, code, sizeof(code), &read)
            || read != sizeof(code)) return false;
    xs_sha256(code, sizeof(code), digest);
    return !memcmp(digest, expected, sizeof(expected));
}

/* Which compute programs belong to the title's ray tracing, by the names in their containers.
 * With no acceleration structures (the builder is off, see xs_bvh_builder_enabled) every ray misses, and:
 * - the hit-shading programs (CS_RaytracingResolve, about a thousand variants, each seconds to build) shade
 *   nothing: never built, never run;
 * - the miss programs of the opaque and transparent layers (CS_RayMiss_<hash>, first root constant 0 or 1) would
 *   paint sky light on every unresolved ray: dropped at dispatch; the water's layer is kept;
 * - CS_DefragHeap_ComputeRelocations costs GPU time for nothing here, and the water's tiled light
 *   (CS_TransmissionVolumetrics_Tiled) is written for 64-lane waves;
 * - the probe passes still run with their rays missing, so they can build and update their lighting history;
 * - CS_ScreenProbes_TemporalResolve writes the per-pixel indirect light: the stand-in follows it. */
static void xs_pso_classify(struct xs_pso *p)
{
    static const BYTE clear_digest[32] =
    {
        0x37, 0xb4, 0x5f, 0xdc, 0xc9, 0x4a, 0x33, 0xf6, 0xa1, 0x37, 0xac, 0xc7, 0xd9, 0x16, 0xef, 0x4b,
        0x73, 0xcb, 0x35, 0x9f, 0x13, 0x10, 0x5d, 0xeb, 0x38, 0xeb, 0xe0, 0xcb, 0xd1, 0xeb, 0x2b, 0xde,
    };
    static const BYTE initializer_digest[32] =
    {
        0x3b, 0xe4, 0x27, 0x79, 0x83, 0x98, 0x1c, 0xfd, 0x5b, 0x4f, 0xdd, 0x05, 0x50, 0x5c, 0xf4, 0x4e,
        0x3a, 0x91, 0xb7, 0x14, 0x9b, 0xe7, 0x35, 0xfc, 0x2f, 0x02, 0x43, 0xe4, 0xcb, 0x21, 0x29, 0x26,
    };
    const BYTE *m;
    if (!p->is_compute || !p->cs.data) return;
    if (p->rs && (!XS_GETENV("XS_CULL_JOB_PUBLISH") || strcmp(XS_GETENV("XS_CULL_JOB_PUBLISH"), "0"))
            && ((p->cs.size == 784 && p->rs->blob_hash == UINT64_C(0xd287378b8c828fdb))
            || (p->cs.size == 3856 && p->rs->blob_hash == UINT64_C(0x6ef88ada5ea579ef))
            || (p->cs.size == 944 && p->rs->blob_hash == UINT64_C(0x6d18428f5b1ad696)))
            && xs_has_cull_record_constructor())
    {
        static const BYTE setup[32] = {
            0xa4,0x83,0xb2,0x72,0xc6,0x43,0x77,0x29,0xbc,0x7a,0x21,0x58,0x62,0x82,0xa7,0x56,
            0x69,0x7d,0xb2,0x8a,0x7a,0xa1,0x78,0x19,0xa2,0x3c,0xac,0x17,0x49,0xed,0x99,0xdd};
        static const BYTE batch[32] = {
            0x39,0x81,0xd2,0x60,0x69,0x7d,0xcb,0x77,0x5f,0x31,0xfc,0x24,0x6e,0x1a,0x40,0x61,
            0xd1,0x40,0x04,0x00,0xca,0x44,0x58,0xeb,0x27,0x3f,0x1f,0x9b,0x01,0x1d,0x78,0x92};
        static const BYTE pack[32] = {
            0x00,0xdb,0xce,0x23,0xe2,0xbd,0x6b,0xda,0xe9,0xc5,0x48,0x4b,0x9a,0x81,0x1c,0x11,
            0xa8,0xf1,0x64,0xac,0x5d,0x0d,0x9c,0xad,0x5f,0x5a,0x18,0x1d,0x67,0xb4,0x8b,0x52};
        BYTE digest[32];
        xs_sha256(p->cs.data, p->cs.size, digest);
        p->cull_setup = !memcmp(digest, setup, sizeof(setup));
        p->indexed_setup = p->cull_setup && xs_has_indexed_record_constructor();
        p->cull_batch = !memcmp(digest, batch, sizeof(batch));
        p->cull_pack = !memcmp(digest, pack, sizeof(pack));
    }
    if (p->rs && p->rs->blob_hash == UINT64_C(0xc822f96b672f69d2))
    {
        static const struct { UINT size; BYTE digest[32]; } cull[] =
        {
            {14016,{0x60,0x31,0x07,0x87,0x7d,0x4c,0xd4,0xdb,0x0e,0x50,0x4c,0xb7,0xff,0x2b,0xe8,0x2e,
                    0xa8,0x9d,0xcd,0x45,0xdb,0x8a,0x86,0xe9,0x33,0xde,0x55,0xf8,0xa1,0x94,0xba,0x49}},
            {16916,{0x9d,0xfb,0x61,0x22,0x7f,0x1a,0x17,0x23,0x82,0xcc,0xa8,0x48,0xb8,0xef,0x01,0x95,
                    0x16,0x8e,0xaa,0x22,0xaf,0xfb,0xb0,0x77,0x23,0xc9,0x27,0x1a,0xe1,0xd8,0x84,0x55}},
            {11036,{0xca,0xcd,0x38,0xe2,0x99,0x84,0x49,0xad,0xe8,0xd8,0x0d,0xa5,0x66,0xae,0x22,0x39,
                    0xc4,0x05,0x1d,0xc5,0x6d,0x59,0x51,0xa4,0x47,0xe6,0x61,0x2a,0x6e,0xce,0x54,0x73}},
            /* CS_Prop_BatchNoCull also consumes the initialized indexed
             * counts, returning the old count as the meshlet instance ID. */
            {8540,{0xea,0xef,0x57,0xca,0x8b,0xb6,0x53,0xc6,0x05,0x9a,0x5b,0xc0,0x8f,0xac,0x1f,0x7e,
                   0xb5,0xa5,0xbd,0x94,0x4a,0xb8,0x81,0x73,0x9b,0xb7,0xfc,0x8e,0x11,0x72,0x23,0x00}},
            /* Grass */
            {11356,{0x5b,0xf0,0x1f,0x06,0x03,0xd1,0x33,0x9d,0xda,0x86,0xbc,0x25,0x23,0x6a,0x55,0xec,
                    0x3a,0x3d,0xd9,0xd4,0xff,0x40,0x43,0x5d,0x63,0x74,0x2d,0x9c,0x06,0xc0,0xf7,0x3e}},
            /* Simple */
            {11332,{0x2b,0xcf,0x67,0x52,0xbf,0xf0,0x87,0x9d,0x36,0x31,0x90,0xdb,0x98,0x5a,0x1a,0xc4,
                    0x69,0x89,0x2e,0x3b,0xab,0x45,0x23,0xe6,0xe1,0xbd,0xae,0x2b,0x82,0xac,0x4c,0x60}},
            /* Slod */
            {11844,{0xc7,0xb6,0x29,0x83,0xa7,0xd5,0x23,0x1e,0x4a,0x3d,0x23,0x8e,0xdb,0x56,0xfb,0x74,
                    0x7f,0xcf,0x50,0x18,0xc2,0x06,0x66,0x41,0x48,0x3a,0xe4,0xa8,0x17,0xf7,0xb8,0x70}},
        };
        UINT i;
        BYTE digest[32];
        for (i = 0; i < ARRAY_SIZE(cull); ++i)
        {
            if (p->cs.size != cull[i].size) continue;
            xs_sha256(p->cs.data, p->cs.size, digest);
            p->indexed_cull = !memcmp(digest, cull[i].digest, sizeof(digest)) && xs_has_indexed_record_constructor();
            break;
        }
    }
    if (p->rs && p->rs->blob_hash == UINT64_C(0x6d18428f5b1ad696) && p->cs.size == 768
            && p->dev->volatile_buffer_clear)
    {
        BYTE digest[32];

        xs_sha256(p->cs.data, p->cs.size, digest);
        p->volatile_buffer_clear = !memcmp(digest, clear_digest, sizeof(digest));
    }
    if (p->dev->indirect_initializer_enabled && p->rs && p->rs->blob_hash == UINT64_C(0xd287378b8c828fdb)
            && p->cs.size == 772 && !xs_shader_diag_enabled(xs_blob_tag(&p->cs)))
    {
        BYTE digest[32];

        /* CS_BatchCullInitArgs_1a720ef8_Wrapped: linear four-word stores through table zero. */
        xs_sha256(p->cs.data, p->cs.size, digest);
        p->indirect_initializer = !memcmp(digest, initializer_digest, sizeof(digest));
    }
    if (!p->is_bvh_builder && xs_blob_find(&p->cs, "\\XboxBvhBuilder\\"))
        p->is_bvh_builder = true;
    if (xs_blob_find(&p->cs, "CS_RaytracingResolve"))
        p->pass_class |= xs_hw_rt_requested() ? XS_PASS_RAY_RESOLVE : XS_PASS_LEFT_OUT;
    if (xs_blob_find(&p->cs, "CS_DefragHeap_ComputeRelocations"))
        p->pass_class |= XS_PASS_LEFT_OUT;
    if (xs_blob_find(&p->cs, "CS_TransmissionVolumetrics_Tiled"))
    {
        const char *exact = XS_GETENV("XS_WATER_WAVE_EXACT");
        if (!exact || strcmp(exact, "1"))
            p->pass_class |= XS_PASS_LEFT_OUT;
        else if (!xs_water_light_variant(p->cs.data, p->cs.size)
                || !p->dev->shader_subgroup_32 || !p->dev->shader_float64)
        {
            WARN("Using the existing water-light policy for shader %08x (unverified container or host capabilities).\n",
                    xs_blob_tag(&p->cs));
            p->pass_class |= XS_PASS_LEFT_OUT;
        }
    }
    /* XS_PROBE_INJECT=0 disables probe injection for diagnostics. */
    if (xs_blob_find(&p->cs, "CS_ScreenProbes_Inject"))
    {
        static int s_run = -1;
        if (s_run < 0)
        {
            const char *value = getenv("XS_PROBE_INJECT");
            s_run = !value || strcmp(value, "0");
        }
        if (!s_run) p->pass_class |= XS_PASS_LEFT_OUT;
    }
    if ((m = xs_blob_find(&p->cs, "CS_RayMiss_")) && m + 11 + 9 <= (const BYTE *)p->cs.data + p->cs.size)
    {
        UINT k;
        for (k = 0; k < 8 && isxdigit(m[11 + k]); ++k) {}
        if (k == 8 && m[19] == '_') p->pass_class |= XS_PASS_RAY_MISS;
    }
    if (xs_blob_find(&p->cs, "CS_ScreenProbes_TemporalResolve"))
        p->pass_class |= XS_PASS_PROBE_RESOLVE;
    if (p->dev->screen_light.field && xs_blob_find(&p->cs, "CS_CacheScreenSpaceRadiance"))
        p->pass_class |= XS_PASS_RADIANCE;
    if (p->dev->screen_light.shoulder.pipeline && xs_blob_find(&p->cs, "CS_TAA2_Resolve_"))
        p->pass_class |= XS_PASS_HDR_OUTPUT;
    if (p->is_bvh_builder || p->pass_class)
    {
        static LONG n_cls[7];
        UINT c = p->is_bvh_builder ? 0 : (p->pass_class & XS_PASS_LEFT_OUT) ? 1 :
                (p->pass_class & XS_PASS_RAY_MISS) ? 2 : (p->pass_class & XS_PASS_RADIANCE) ? 4 :
                (p->pass_class & XS_PASS_HDR_OUTPUT) ? 5 : (p->pass_class & XS_PASS_RAY_RESOLVE) ? 6 : 3;
        LONG n = InterlockedIncrement(&n_cls[c]);
        static const char *const names[] = { "structure builder", "left out", "ray miss", "probe resolve", "radiance", "HDR output", "ray resolve" };
        if (n <= 2 || !(n & (n - 1)))
            WARN("PASS_CLASS %s #%ld (%Iu bytes)%s\n", names[c], (long)n, (SIZE_T)p->cs.size,
                    xs_pso_left_out(p) ? ": never built, never run" : "");
    }
}

bool xs_pso_left_out(const struct xs_pso *p)
{
    return p && (p->is_bvh_builder || (p->pass_class & XS_PASS_LEFT_OUT)) && !xs_bvh_builder_enabled();
}

/* The title crashes on purpose (a store to address 0 at image+0x2215c35) when its main loop's heartbeat has not
 * moved for 30 one-second ticks. Stalls of that length are normal here (cold driver compiles of several seconds
 * each, a debugger or a capture tool), so its quit flag (bit 0 of the byte at image+0x71b6340, read right behind
 * the trap) is set once, and only when the bytes at the trap are the ones of this build. XS_TITLE_WATCHDOG=1
 * leaves the watchdog armed. */
static void xs_disarm_title_watchdog(void)
{
    static const BYTE trap[] = { 0xc7, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    static const BYTE flag_read[] = { 0x8a, 0x0d, 0xf6, 0x06, 0xfa, 0x04 }; /* mov cl, [image+0x71b6340] */
    BYTE *base = (BYTE *)GetModuleHandleW(NULL);
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS *nt;
    DWORD old;
    if (getenv("XS_TITLE_WATCHDOG") || !base || dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->OptionalHeader.SizeOfImage < 0x71b6341u) return;
    if (memcmp(base + 0x2215c35u, trap, sizeof(trap)) || memcmp(base + 0x2215c44u, flag_read, sizeof(flag_read)))
    {
        WARN("title hang watchdog not found at the expected place; left as it is\n");
        return;
    }
    if (VirtualProtect(base + 0x71b6340u, 1, PAGE_READWRITE, &old))
    {
        base[0x71b6340u] |= 1;
        WARN("title hang watchdog disarmed (XS_TITLE_WATCHDOG=1 keeps it)\n");
    }
}

HRESULT xs_pso_create_compute(struct xs_device *dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
        REFIID riid, void **out)
{
    struct xs_pso *p;
    if (!desc || !out) return E_INVALIDARG;
    p = alloc_xs_pso(dev, (struct xs_root_sig *)desc->pRootSignature);
    if (!p) return E_OUTOFMEMORY;
    p->is_compute = true;
    p->cmp_desc = *desc;
    if (xs_addr_in_module(desc->CS.pShaderBytecode, L"XboxBvhBuilder.dll"))
        p->is_bvh_builder = true;
    copy_shader_blob(&desc->CS, &p->cs);
    xs_pso_scan_table_slots(p);
    xs_pso_classify(p);
    xs_dlssg_classify_pso(p);
    if (xs_pso_left_out(p))
    {
        *out = p;
        return S_OK;
    }
    xs_device_enqueue_precompile(dev, p);
    *out = p;
    return S_OK;
}

HRESULT xs_pso_create_stream(struct xs_device *dev, const D3D12_PIPELINE_STATE_STREAM_DESC *desc,
        REFIID riid, void **out)
{
    struct xs_pso *p;
    const BYTE *ptr;
    SIZE_T off = 0;

    if (!desc || !desc->pPipelineStateSubobjectStream || !desc->SizeInBytes || !out)
        return E_INVALIDARG;

    p = alloc_xs_pso(dev, NULL);
    if (!p) return E_OUTOFMEMORY;

    /* Set exact D3D12 defaults for unspecified stream subobjects */
    p->gfx_desc.SampleMask = 0xffffffffu;
    p->gfx_desc.SampleDesc.Count = 1;
    p->gfx_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p->gfx_desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    p->gfx_desc.RasterizerState.DepthClipEnable = TRUE;
    {
        UINT rti;
        for (rti = 0; rti < 8; ++rti)
        {
            p->gfx_desc.BlendState.RenderTarget[rti].SrcBlend = D3D12_BLEND_ONE;
            p->gfx_desc.BlendState.RenderTarget[rti].DestBlend = D3D12_BLEND_ZERO;
            p->gfx_desc.BlendState.RenderTarget[rti].BlendOp = D3D12_BLEND_OP_ADD;
            p->gfx_desc.BlendState.RenderTarget[rti].SrcBlendAlpha = D3D12_BLEND_ONE;
            p->gfx_desc.BlendState.RenderTarget[rti].DestBlendAlpha = D3D12_BLEND_ZERO;
            p->gfx_desc.BlendState.RenderTarget[rti].BlendOpAlpha = D3D12_BLEND_OP_ADD;
            p->gfx_desc.BlendState.RenderTarget[rti].LogicOp = D3D12_LOGIC_OP_NOOP;
            p->gfx_desc.BlendState.RenderTarget[rti].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
    }
    p->gfx_desc.DepthStencilState.DepthEnable = TRUE;
    p->gfx_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    p->gfx_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    p->gfx_desc.DepthStencilState.StencilEnable = FALSE;
    p->gfx_desc.DepthStencilState.StencilReadMask = 0xff;
    p->gfx_desc.DepthStencilState.StencilWriteMask = 0xff;
    p->gfx_desc.DepthStencilState.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    p->gfx_desc.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    p->gfx_desc.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    p->gfx_desc.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    p->gfx_desc.DepthStencilState.BackFace = p->gfx_desc.DepthStencilState.FrontFace;
    p->gfx_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

    ptr = (const BYTE *)desc->pPipelineStateSubobjectStream;
    while (off + 4 <= desc->SizeInBytes)
    {
        UINT32 type = *(const UINT32 *)(ptr + off);
        SIZE_T payload_off = off + 4;
        SIZE_T payload_size = 0;

        switch (type)
        {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
            payload_off = (off + 4 + 7) & ~7ull;
            payload_size = sizeof(void *);
            if (payload_off + payload_size <= desc->SizeInBytes)
            {
                struct xs_root_sig *rs = *(struct xs_root_sig *const *)(ptr + payload_off);
                if (p->rs) xs_rs_Release(p->rs);
                p->rs = rs;
                if (rs) xs_rs_AddRef(rs);
            }
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case 23: /* Scarlett D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS */
        case 24: /* Scarlett D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS */
            payload_off = (off + 4 + 7) & ~7ull;
            payload_size = sizeof(D3D12_SHADER_BYTECODE);
            if (payload_off + payload_size <= desc->SizeInBytes)
            {
                const D3D12_SHADER_BYTECODE *bc = (const D3D12_SHADER_BYTECODE *)(ptr + payload_off);
                if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS) copy_shader_blob(bc, &p->vs);
                else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) copy_shader_blob(bc, &p->ps);
                else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS) copy_shader_blob(bc, &p->ds);
                else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS) copy_shader_blob(bc, &p->hs);
                else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS) copy_shader_blob(bc, &p->gs);
                else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) { copy_shader_blob(bc, &p->cs); p->is_compute = true; }
                else if (type == 23) copy_shader_blob(bc, &p->as);
                else if (type == 24) { copy_shader_blob(bc, &p->ms); p->is_mesh = true; }
            }
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
            payload_size = sizeof(D3D12_BLEND_DESC);
            if (payload_off + payload_size <= desc->SizeInBytes)
                memcpy(&p->gfx_desc.BlendState, ptr + payload_off, payload_size);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
            payload_size = sizeof(UINT);
            if (payload_off + payload_size <= desc->SizeInBytes)
                p->gfx_desc.SampleMask = *(const UINT *)(ptr + payload_off);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
            payload_size = sizeof(D3D12_RASTERIZER_DESC);
            if (payload_off + payload_size <= desc->SizeInBytes)
                memcpy(&p->gfx_desc.RasterizerState, ptr + payload_off, payload_size);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
            payload_size = sizeof(D3D12_DEPTH_STENCIL_DESC);
            if (payload_off + payload_size <= desc->SizeInBytes)
            {
                memcpy(&p->gfx_desc.DepthStencilState, ptr + payload_off, payload_size);
                p->stream_has_depth_state = true;
            }
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
            payload_size = sizeof(D3D12_DEPTH_STENCIL_DESC1);
            if (payload_off + payload_size <= desc->SizeInBytes)
            {
                memcpy(&p->gfx_desc.DepthStencilState, ptr + payload_off, sizeof(D3D12_DEPTH_STENCIL_DESC));
                /* the depth-bounds test lives only in this form of the state (bounds: OMSetDepthBounds/X) */
                p->depth_bounds_enable = !!((const D3D12_DEPTH_STENCIL_DESC1 *)(ptr + payload_off))->DepthBoundsTestEnable;
                p->stream_has_depth_state = true;
            }
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
            payload_off = (off + 4 + 7) & ~7ull;
            payload_size = sizeof(D3D12_INPUT_LAYOUT_DESC);
            if (payload_off + payload_size <= desc->SizeInBytes)
                copy_input_layout(p, (const D3D12_INPUT_LAYOUT_DESC *)(ptr + payload_off));
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
            payload_size = sizeof(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE);
            if (payload_off + payload_size <= desc->SizeInBytes)
                p->gfx_desc.IBStripCutValue = *(const D3D12_INDEX_BUFFER_STRIP_CUT_VALUE *)(ptr + payload_off);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
            payload_size = sizeof(D3D12_PRIMITIVE_TOPOLOGY_TYPE);
            if (payload_off + payload_size <= desc->SizeInBytes)
                p->gfx_desc.PrimitiveTopologyType = *(const D3D12_PRIMITIVE_TOPOLOGY_TYPE *)(ptr + payload_off);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
            payload_size = sizeof(struct D3D12_RT_FORMAT_ARRAY);
            if (payload_off + payload_size <= desc->SizeInBytes)
            {
                const struct D3D12_RT_FORMAT_ARRAY *rt = (const struct D3D12_RT_FORMAT_ARRAY *)(ptr + payload_off);
                UINT i;
                p->gfx_desc.NumRenderTargets = rt->NumRenderTargets;
                for (i = 0; i < 8; ++i) p->gfx_desc.RTVFormats[i] = xs_sanitize_format(rt->RTFormats[i]);
            }
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
            payload_size = sizeof(DXGI_FORMAT);
            if (payload_off + payload_size <= desc->SizeInBytes)
                p->gfx_desc.DSVFormat = xs_sanitize_format(*(const DXGI_FORMAT *)(ptr + payload_off));
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
            payload_size = sizeof(DXGI_SAMPLE_DESC);
            if (payload_off + payload_size <= desc->SizeInBytes)
                p->gfx_desc.SampleDesc = *(const DXGI_SAMPLE_DESC *)(ptr + payload_off);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
            payload_size = sizeof(UINT);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
            payload_off = (off + 4 + 7) & ~7ull;
            payload_size = sizeof(D3D12_CACHED_PIPELINE_STATE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
            payload_off = (off + 4 + 7) & ~7ull;
            payload_size = sizeof(D3D12_STREAM_OUTPUT_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
            payload_off = (off + 4 + 7) & ~7ull;
            payload_size = sizeof(D3D12_VIEW_INSTANCING_DESC);
            break;
        case 26: /* D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2 */
            payload_size = sizeof(D3D12_DEPTH_STENCIL_DESC1) + 4;
            if (payload_off + sizeof(D3D12_DEPTH_STENCIL_DESC) <= desc->SizeInBytes)
            {
                memcpy(&p->gfx_desc.DepthStencilState, ptr + payload_off, sizeof(D3D12_DEPTH_STENCIL_DESC));
                p->stream_has_depth_state = true;
            }
            break;
        case 27: /* D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1 */
            payload_size = sizeof(D3D12_RASTERIZER_DESC);
            if (payload_off + payload_size <= desc->SizeInBytes)
                memcpy(&p->gfx_desc.RasterizerState, ptr + payload_off, payload_size);
            break;
        case 28: /* D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2 */
            payload_size = sizeof(D3D12_RASTERIZER_DESC);
            if (payload_off + payload_size <= desc->SizeInBytes)
                memcpy(&p->gfx_desc.RasterizerState, ptr + payload_off, payload_size);
            break;
        default:
            /* Stop cleanly on Xbox-extended stream subobjects; captured core shaders are preserved */
            WARN("Stopping stream parse at Xbox subobject type %#x (off=%#Ix/%#Ix)\n", type, off, desc->SizeInBytes);
            off = desc->SizeInBytes;
            continue;
        }
        off = (payload_off + payload_size + 7) & ~7ull;
    }

    /* A stream with neither depth-stencil state nor a depth format means depth off. The preset above (test LESS,
     * write all) would otherwise make the host test and write whatever depth target happens to be bound while a
     * full-screen or lighting pass draws: pixels rejected, scene depth overwritten. */
    if (!p->stream_has_depth_state && p->gfx_desc.DSVFormat == DXGI_FORMAT_UNKNOWN)
    {
        p->gfx_desc.DepthStencilState.DepthEnable = FALSE;
        p->gfx_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        p->gfx_desc.DepthStencilState.StencilEnable = FALSE;
    }
    if (p->depth_bounds_enable)
    {
        static LONG n_db;
        LONG n = InterlockedIncrement(&n_db);
        if (n <= 2 || !(n & (n - 1)))
            WARN("pipeline #%ld with depth-bounds test (%s)\n", (long)n, p->ms.data ? "mesh" : p->vs.data ? "vertex" : "?");
    }
    if (p->is_compute)
    {
        if (xs_addr_in_module(p->cmp_desc.CS.pShaderBytecode, L"XboxBvhBuilder.dll")) p->is_bvh_builder = true;
        xs_pso_classify(p);
    }
    else if (p->is_mesh && !p->as.data)
    {
        const char *opt = XS_GETENV("XS_TESS_MESH_1D");
        p->domain_mesh_1d = opt && !strcmp(opt, "1") && xs_dxbc_is_domain_mesh(p->ms.data, p->ms.size);
    }
    xs_pso_scan_table_slots(p);
    xs_dlssg_classify_pso(p);
    if (!xs_pso_left_out(p) && !(p->rs && p->rs->prepared_meshes && xs_use_prepared_mesh(p)))
        xs_device_enqueue_precompile(dev, p);
    *out = p;
    return S_OK;
}

static UINT xs_vertex_format_byte_size(DXGI_FORMAT fmt)
{
    switch ((UINT)fmt)
    {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return 12;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return 8;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
        return 4;
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return 2;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:
        return 1;
    default:
        return 4;
    }
}

/* Remap D3D12_INPUT_ELEMENT_DESC array to match raw SPIR-V Location indices (= ISG1.reg),
 * because vkd3d assigns location = element_index when VS is raw SPIR-V without DXBC ISGN. */
static UINT remap_input_layout_for_spirv_vs(const void *vs_dxbc, SIZE_T vs_dxbc_sz,
        const D3D12_INPUT_ELEMENT_DESC *in_elems, UINT in_count,
        D3D12_INPUT_ELEMENT_DESC *out_elems, UINT out_cap)
{
    struct xs_sig_elem sig[XS_MAX_SIG_ELEMS];
    UINT32 sig_count = 0;
    UINT slot_off[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
    UINT resolved_off[32];
    bool have[32];
    UINT i, s, max_reg = 0;
    bool any = false, changed = false;

    if (!vs_dxbc || !in_elems || !in_count || in_count > 32 || out_cap < 32)
        return 0;
    if (!xs_dxbc_parse_input_sig(vs_dxbc, vs_dxbc_sz, sig, &sig_count) || !sig_count)
        return 0;

    memset(slot_off, 0, sizeof(slot_off));
    memset(have, 0, sizeof(have));
    for (i = 0; i < in_count; ++i)
    {
        UINT slot = in_elems[i].InputSlot;
        UINT sz = xs_vertex_format_byte_size(in_elems[i].Format);
        UINT align_to = sz < 4u ? sz : 4u;
        if (slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) slot = 0;
        if (in_elems[i].AlignedByteOffset != D3D12_APPEND_ALIGNED_ELEMENT)
            resolved_off[i] = in_elems[i].AlignedByteOffset;
        else
            resolved_off[i] = (slot_off[slot] + align_to - 1u) & ~(align_to - 1u);
        slot_off[slot] = resolved_off[i] + sz;
    }

    for (s = 0; s < sig_count; ++s)
    {
        UINT32 reg = sig[s].reg;
        if (sig[s].system_value != 0 || reg >= 32)
            continue;
        for (i = 0; i < in_count; ++i)
        {
            if (in_elems[i].SemanticName
                    && lstrcmpiA(in_elems[i].SemanticName, sig[s].semantic_name) == 0
                    && in_elems[i].SemanticIndex == sig[s].semantic_index)
            {
                out_elems[reg] = in_elems[i];
                out_elems[reg].AlignedByteOffset = resolved_off[i];
                have[reg] = true;
                if (reg > max_reg) max_reg = reg;
                if (reg != i) changed = true;
                any = true;
                break;
            }
        }
    }

    if (!any) return 0;

    for (i = 0; i <= max_reg; ++i)
    {
        if (!have[i])
        {
            out_elems[i] = in_elems[0];
            out_elems[i].AlignedByteOffset = resolved_off[0];
            changed = true;
        }
    }

    if (changed || (max_reg + 1u) != in_count)
    {
        TRACE("Remapped VS InputLayout (%u -> %u elems) by ISG1 semantics:\n", in_count, max_reg + 1u);
        for (i = 0; i <= max_reg; ++i)
            TRACE("  loc %u <- %s%u fmt=%u slot=%u off=%u (matched=%u)\n",
                    i, out_elems[i].SemanticName, out_elems[i].SemanticIndex,
                    (UINT)out_elems[i].Format, out_elems[i].InputSlot,
                    out_elems[i].AlignedByteOffset, have[i] ? 1u : 0u);
    }
    return max_reg + 1u;
}

static bool xs_is_integer_rt_format(DXGI_FORMAT fmt)
{
    switch ((UINT)fmt)
    {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_UINT:    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_UINT:       case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:     case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_UINT:       case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_UINT:          case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_UINT:         case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_UINT:          case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UINT:           case DXGI_FORMAT_R8_SINT:
        return true;
    default:
        return false;
    }
}

static D3D12_BLEND xs_remap_a8_blend_factor(D3D12_BLEND b)
{
    if (b == D3D12_BLEND_DEST_ALPHA) return D3D12_BLEND_DEST_COLOR;
    if (b == D3D12_BLEND_INV_DEST_ALPHA) return D3D12_BLEND_INV_DEST_COLOR;
    return b;
}

static UINT32 xs_fixup_host_blend_for_rt_formats(D3D12_BLEND_DESC *blend,
        const DXGI_FORMAT rtv_formats[8], UINT num_rts)
{
    UINT32 a8_mask = 0;
    bool need_indep = false;
    UINT i, n = num_rts < 8 ? num_rts : 8;

    for (i = 0; i < n; ++i)
    {
        if (rtv_formats[i] == DXGI_FORMAT_A8_UNORM)
        {
            a8_mask |= (1u << i);
            if (n > 1) need_indep = true;
        }
        else if (xs_is_integer_rt_format(rtv_formats[i]))
        {
            const D3D12_RENDER_TARGET_BLEND_DESC *src = &blend->RenderTarget[blend->IndependentBlendEnable ? i : 0];
            if (src->BlendEnable) need_indep = true;
        }
    }

    if (need_indep && !blend->IndependentBlendEnable)
    {
        blend->IndependentBlendEnable = TRUE;
        for (i = 1; i < 8; ++i)
            blend->RenderTarget[i] = blend->RenderTarget[0];
    }

    for (i = 0; i < n; ++i)
    {
        D3D12_RENDER_TARGET_BLEND_DESC *rt = &blend->RenderTarget[blend->IndependentBlendEnable ? i : 0];
        if (rtv_formats[i] == DXGI_FORMAT_A8_UNORM)
        {
            /* Vulkan backs DXGI_FORMAT_A8_UNORM with VK_FORMAT_R8_UNORM: map alpha blend/mask onto red */
            rt->RenderTargetWriteMask = (rt->RenderTargetWriteMask & D3D12_COLOR_WRITE_ENABLE_ALPHA)
                    ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;
            if (rt->BlendEnable)
            {
                rt->SrcBlend = xs_remap_a8_blend_factor(rt->SrcBlendAlpha);
                rt->DestBlend = xs_remap_a8_blend_factor(rt->DestBlendAlpha);
                rt->BlendOp = rt->BlendOpAlpha;
            }
        }
        else if (xs_is_integer_rt_format(rtv_formats[i]))
        {
            rt->BlendEnable = FALSE;
        }
    }
    {
        /* Dual-source blending (SRC1 factors on RT0): the PS must write its second colour to Location 0 Index 1.
         * Flag it to the PS compile (bit 31 of the RT mask, part of the shader cache key). */
        const D3D12_RENDER_TARGET_BLEND_DESC *rt0 = &blend->RenderTarget[0];
#define XS_IS_SRC1(b) ((b) >= D3D12_BLEND_SRC1_COLOR && (b) <= D3D12_BLEND_INV_SRC1_ALPHA)
        if (n >= 1 && rt0->BlendEnable && (XS_IS_SRC1(rt0->SrcBlend) || XS_IS_SRC1(rt0->DestBlend)
                || XS_IS_SRC1(rt0->SrcBlendAlpha) || XS_IS_SRC1(rt0->DestBlendAlpha)))
            a8_mask |= 0x80000000u;
#undef XS_IS_SRC1
    }
    return a8_mask;
}


/* A counted draw changes the source of root data, not the shader's arithmetic or exports. */
static UINT32 xs_pso_stage_flags(const struct xs_pso *p, enum xs_hw_stage stage, UINT32 a8_rt_mask)
{
    if (p->compact_mesh_io && (stage == XS_STAGE_MS || stage == XS_STAGE_PS))
        a8_rt_mask |= XS_SHADER_COMPACT_MESH_IO;
    if (!p->dev->shader_subgroup_vote || !p->dev->shader_subgroup_ballot) a8_rt_mask |= XS_SHADER_CORE_VOTE;
    if (p->dev->shader_subgroup_ballot) a8_rt_mask |= XS_SHADER_KHR_BALLOT;
    if (stage == XS_STAGE_PS && p->dev->fragment_shader_barycentric
            && p->gfx_desc.RasterizerState.FillMode == D3D12_FILL_MODE_SOLID)
        a8_rt_mask |= XS_SHADER_FRAGMENT_BARYCENTRIC;
    if (p->dev->packed_b5_uav)
        a8_rt_mask |= XS_SHADER_PACKED_B5_UAV;
    if (p->dev->create_raw_window_srv) a8_rt_mask |= XS_SHADER_RAW_WINDOW;
    if (p->dev->create_ssbo_srv) a8_rt_mask |= XS_SHADER_SSBO_BUF_SRV;
    if (p->dev->create_ssbo_uav) a8_rt_mask |= XS_SHADER_SSBO_BUF_UAV;
    if (p->rs && p->rs->ssbo_root_srv) a8_rt_mask |= XS_SHADER_SSBO_ROOT_SRV | XS_SHADER_SSBO_ROOT_UAV;
    if (p->dev->create_raw_metadata_view) a8_rt_mask |= XS_SHADER_VECTOR_RAW_METADATA;
    if (stage == XS_STAGE_CS || xs_spv_feature_on("XS_SPV_ALL_STAGE_FP16"))
    {
        if (p->dev->packed_float16) a8_rt_mask |= XS_SHADER_PACKED_FLOAT16;
        if (p->dev->packed_float16_fma) a8_rt_mask |= XS_SHADER_PACKED_FLOAT16_FMA;
    }
    if (!p->dev->create_ssbo_srv
            && (stage == XS_STAGE_CS || xs_spv_feature_on("XS_SPV_ALL_STAGE_WIDE_SRV")))
    {
        if (p->dev->create_wide_buffer_srv) a8_rt_mask |= XS_SHADER_WIDE_BUFFER_SRV;
        if (p->dev->wide_buffer_robust_reads) a8_rt_mask |= XS_SHADER_WIDE_BUFFER_ROBUST_READS;
    }
    return a8_rt_mask;
}

/* Compile one PSO stage and remember whether its translation dropped instructions (XS_STRICT) */
static bool xs_pso_compile_stage(struct xs_pso *p, const void *data, SIZE_T size, enum xs_hw_stage stage,
        UINT32 a8_rt_mask, void **spirv_out, SIZE_T *spirv_size_out, const struct xs_primitive_probe *probe)
{
    struct xs_shader_info info;
    bool ok;

    a8_rt_mask = xs_pso_stage_flags(p, stage, a8_rt_mask);
    if (stage == XS_STAGE_CS)
    {
        if (p->dev->shader_subgroup_32 && p->dev->shader_float64 && xs_water_light_variant(data, size))
            a8_rt_mask |= XS_SHADER_WATER_WAVE_EXACT;
        if (xs_irradiance_variant(data, size))
        {
            if (p->dev->shader_subgroup_32) a8_rt_mask |= XS_SHADER_IRRADIANCE_EXACT;
            else WARN("Using the existing irradiance translation for shader %08x (requires a 32-lane host subgroup).\n",
                    xs_blob_tag(&p->cs));
        }
    }
    ok = xs_shader_compile_stage_info(data, size, stage, p->rs, a8_rt_mask, probe, spirv_out, spirv_size_out, &info);
    {
        UINT32 i, j;
        for (i = 0; ok && i < info.table_acc_count; ++i)
        {
            for (j = 0; j < p->table_acc_count; ++j) if (p->table_acc[j] == info.table_acc[i]) break;
            if (j == p->table_acc_count && p->table_acc_count < ARRAY_SIZE(p->table_acc))
                p->table_acc[p->table_acc_count++] = info.table_acc[i];
        }
    }
    if (ok && info.unsafe)
    {
        if (!p->unsafe && xs_shader_strict_mode())
            WARN("XS_STRICT: PSO %p stage %u has %u untranslated instruction(s); its draws/dispatches will be skipped\n",
                    p, (UINT)stage, info.unhandled_total);
        p->unsafe = true;
    }
    return ok;
}

/* Host pipeline from a graphics description. The plain description has no place for the depth-bounds test, so a
 * pipeline whose creation stream asked for it (DEPTH_STENCIL1.DepthBoundsTestEnable; the title's light and decal
 * volumes) is created through the stream form. */
static HRESULT xs_host_create_graphics(struct xs_pso *p, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *gd,
        ID3D12PipelineState **out)
{
    BYTE stream_buf[1280];
    SIZE_T pos = 0;
    D3D12_PIPELINE_STATE_STREAM_DESC sdesc;
    D3D12_DEPTH_STENCIL_DESC1 ds1;
    struct D3D12_RT_FORMAT_ARRAY rtf;
    D3D12_SHADER_BYTECODE bc;
    D3D12_INPUT_LAYOUT_DESC il = gd->InputLayout;
    D3D12_BLEND_DESC blend = gd->BlendState;
    D3D12_RASTERIZER_DESC rast = gd->RasterizerState;
    DXGI_SAMPLE_DESC sd = gd->SampleDesc;
    ID3D12RootSignature *rs = gd->pRootSignature;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topo = gd->PrimitiveTopologyType;
    D3D12_INDEX_BUFFER_STRIP_CUT_VALUE cut = gd->IBStripCutValue;
    DXGI_FORMAT dsv = gd->DSVFormat;
    UINT mask = gd->SampleMask;

#define XS_PSO_HEAVY_SPV_BYTES  (1u * 1024u * 1024u)
#define XS_PSO_GIANT_SPV_BYTES  (4u * 1024u * 1024u)

    if (!p->depth_bounds_enable)
    {
        HRESULT hr;
        SIZE_T spv_sz = gd->VS.BytecodeLength + gd->PS.BytecodeLength + gd->GS.BytecodeLength;
        bool is_giant = (spv_sz >= XS_PSO_GIANT_SPV_BYTES);
        bool is_heavy = (spv_sz >= XS_PSO_HEAVY_SPV_BYTES);
        if (is_giant && p->dev) WaitForSingleObject(p->dev->pso_giant_sem, INFINITE);
        if (is_heavy && p->dev && p->dev->pso_host_sem) WaitForSingleObject(p->dev->pso_host_sem, INFINITE);
        hr = ID3D12Device2_CreateGraphicsPipelineState(p->dev->host_dev, gd, &IID_ID3D12PipelineState, (void **)out);
        if (is_heavy && p->dev && p->dev->pso_host_sem) ReleaseSemaphore(p->dev->pso_host_sem, 1, NULL);
        if (is_giant && p->dev) ReleaseSemaphore(p->dev->pso_giant_sem, 1, NULL);
        return hr;
    }

#define PUSH_GFX(type_enum, val_var) do { \
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE _t = (type_enum); \
    SIZE_T _start = (sizeof(_t) + __alignof__(val_var) - 1u) & ~(SIZE_T)(__alignof__(val_var) - 1u); \
    SIZE_T _pkt = (_start + sizeof(val_var) + sizeof(void *) - 1u) & ~(sizeof(void *) - 1u); \
    if (pos + _pkt <= sizeof(stream_buf)) { \
        memcpy(stream_buf + pos, &_t, sizeof(_t)); \
        memcpy(stream_buf + pos + _start, &(val_var), sizeof(val_var)); \
        pos += _pkt; \
    } \
} while (0)

    memset(stream_buf, 0, sizeof(stream_buf));
    memset(&rtf, 0, sizeof(rtf));
    rtf.NumRenderTargets = gd->NumRenderTargets > 8 ? 8 : gd->NumRenderTargets;
    memcpy(rtf.RTFormats, gd->RTVFormats, sizeof(rtf.RTFormats));
    memset(&ds1, 0, sizeof(ds1));
    memcpy(&ds1, &gd->DepthStencilState, sizeof(gd->DepthStencilState));
    ds1.DepthBoundsTestEnable = TRUE;
    if (!sd.Count) sd.Count = 1;

    PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs);
    bc = gd->VS; if (bc.pShaderBytecode) PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, bc);
    bc = gd->PS; if (bc.pShaderBytecode) PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, bc);
    bc = gd->GS; if (bc.pShaderBytecode) PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, bc);
    bc = gd->HS; if (bc.pShaderBytecode) PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS, bc);
    bc = gd->DS; if (bc.pShaderBytecode) PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS, bc);
    PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, blend);
    PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, mask);
    PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, rast);
    PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, ds1);
    PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, il);
    PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE, cut);
    PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, topo);
    PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, rtf);
    if (dsv != DXGI_FORMAT_UNKNOWN) PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, dsv);
    PUSH_GFX(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, sd);
#undef PUSH_GFX

    sdesc.SizeInBytes = pos;
    sdesc.pPipelineStateSubobjectStream = stream_buf;
    {
        HRESULT hr;
        SIZE_T spv_sz = gd->VS.BytecodeLength + gd->PS.BytecodeLength + gd->GS.BytecodeLength;
        bool is_giant = (spv_sz >= XS_PSO_GIANT_SPV_BYTES);
        bool is_heavy = (spv_sz >= XS_PSO_HEAVY_SPV_BYTES);
        if (is_giant && p->dev) WaitForSingleObject(p->dev->pso_giant_sem, INFINITE);
        if (is_heavy && p->dev && p->dev->pso_host_sem) WaitForSingleObject(p->dev->pso_host_sem, INFINITE);
        hr = ID3D12Device2_CreatePipelineState(p->dev->host_dev, &sdesc, &IID_ID3D12PipelineState, (void **)out);
        if (is_heavy && p->dev && p->dev->pso_host_sem) ReleaseSemaphore(p->dev->pso_host_sem, 1, NULL);
        if (is_giant && p->dev) ReleaseSemaphore(p->dev->pso_giant_sem, 1, NULL);
        return hr;
    }
}

static unsigned int xs_mesh_merge_mode(void)
{
    const char *option = XS_GETENV("XS_EI_MERGE");
    /* Default OFF: mesh_merge_texel allocates ~1800 VkDescriptorSets/frame and breaks
     * pipeline binding coherence (~3400 vkCmdBindPipeline/frame) for net negative CPU+GPU. */
    if (!option) return 0;
    return !strcmp(option, "2") ? 2 : !strcmp(option, "1");
}

bool xs_indirect_batch_enabled(void)
{
    const char *option = XS_GETENV("XS_EI_BATCH");
    return !option || strcmp(option, "0") || xs_mesh_merge_mode();
}

bool xs_domain_batch_enabled(void)
{
    const char *option = XS_GETENV("XS_EI_DOMAIN_BATCH");
    return option && !strcmp(option, "1") && xs_indirect_batch_enabled() && !xs_mesh_merge_mode();
}

static void xs_device_init_mesh_merge(struct xs_device *dev)
{
    const D3D12_INDIRECT_ARGUMENT_DESC arg = {.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH};
    const D3D12_COMMAND_SIGNATURE_DESC sig = {XS_INDIRECT_BATCH_STRIDE, 1, &arg};
    UINT (CDECL *draw_limit)(ID3D12Device *);
    HMODULE backend;

    if (!xs_mesh_merge_mode() || !dev->set_scarlett_descriptor_table
            || !(backend = GetModuleHandleW(L"wined3d.dll"))) return;
    dev->mesh_merge_direct = xs_mesh_merge_mode() == 2;
    dev->create_mesh_merge_root = (void *)GetProcAddress(backend, "vkd3d_create_mesh_batch_root_signature");
    dev->bind_mesh_merge = (void *)GetProcAddress(backend, "vkd3d_bind_mesh_batch");
    dev->set_mesh_merge_view = (void *)GetProcAddress(backend, "vkd3d_set_mesh_batch_view");
    dev->add_mesh_merge_view = (void *)GetProcAddress(backend, "vkd3d_add_mesh_batch_view");
    dev->get_mesh_address = (void *)GetProcAddress(backend, dev->create_ssbo_root_sig
            ? "vkd3d_get_mesh_batch_ssbo_address" : "vkd3d_get_mesh_batch_address");
    dev->bind_mesh_address = (void *)GetProcAddress(backend, "vkd3d_bind_mesh_address_batch");
    if (dev->get_mesh_address && dev->bind_mesh_address)
        dev->create_mesh_address_root = (void *)GetProcAddress(backend, "vkd3d_create_mesh_address_batch_root_signature");
    draw_limit = (void *)GetProcAddress(backend, "vkd3d_get_mesh_batch_draw_limit");
    dev->mesh_merge_draw_limit = draw_limit ? draw_limit(dev->host_dev0) : WINE_D3D12_MESH_BATCH_VIEW_COUNT;
    if (dev->create_mesh_merge_root && dev->bind_mesh_merge && dev->set_mesh_merge_view)
        ID3D12Device2_CreateCommandSignature(dev->host_dev, &sig, NULL,
                &IID_ID3D12CommandSignature, (void **)&dev->mesh_merge_signature);
}

static void xs_device_init_compute_batch(struct xs_device *dev)
{
    const char *option = XS_GETENV("XS_COMPUTE_BATCH");

    dev->compute_batch_enabled = (!option || strcmp(option, "0")) && dev->set_scarlett_descriptor_table
            && !XS_GETENV("XS_OP_TIMING") && !XS_GETENV("XS_CHECKPOINTS") && !XS_GETENV("XS_BREADCRUMB");
    option = XS_GETENV("XS_VOLATILE_BUFFER_CLEAR");
    dev->volatile_buffer_clear = dev->compute_batch_enabled && (!option || strcmp(option, "0")) && !XS_GETENV("XS_CUT");
    option = XS_GETENV("XS_FUSE_INDIRECT_INITIALIZER");
    dev->indirect_initializer_enabled = (!option || strcmp(option, "0")) && dev->set_scarlett_descriptor_table
            && !dev->create_ssbo_uav && !XS_GETENV("XS_OP_TIMING") && !XS_GETENV("XS_CHECKPOINTS") && !XS_GETENV("XS_BREADCRUMB");
}

static bool xs_compile_mesh_merge_stage(struct xs_pso *p, const struct xs_shader_blob *blob,
        enum xs_hw_stage stage, UINT32 a8_rt_mask, const struct xs_mesh_batch_shader *batch,
        D3D12_SHADER_BYTECODE *code)
{
    void *spirv;
    SIZE_T size;

    if (!blob->size) return true;
    a8_rt_mask = xs_pso_stage_flags(p, stage, a8_rt_mask);
    if (xs_host_has_image_atomic64(p->dev->host_dev)) a8_rt_mask |= XS_SHADER_IMAGE_ATOMIC64;
    if (!xs_shader_compile_mesh_batch(blob->data, blob->size, stage, p->rs, a8_rt_mask, batch, &spirv, &size))
        return false;
    *code = (D3D12_SHADER_BYTECODE){spirv, size};
    return true;
}

static void xs_pso_build_compute_batch(struct xs_pso *p)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = p->cmp_desc;
    ID3D12PipelineState *pipeline;
    void *spirv;
    SIZE_T size;
    UINT32 flags = 0;
    bool xyz;
    HRESULT hr;

    if (p->unsafe || xs_water_light_variant(p->cs.data, p->cs.size) || xs_irradiance_variant(p->cs.data, p->cs.size)) return;
    if (!p->dev->shader_subgroup_vote || !p->dev->shader_subgroup_ballot) flags |= XS_SHADER_CORE_VOTE;
    if (p->dev->shader_subgroup_ballot) flags |= XS_SHADER_KHR_BALLOT;
    if (p->dev->packed_b5_uav) flags |= XS_SHADER_PACKED_B5_UAV;
    if (p->dev->packed_float16) flags |= XS_SHADER_PACKED_FLOAT16;
    if (p->dev->packed_float16_fma) flags |= XS_SHADER_PACKED_FLOAT16_FMA;
    if (!p->dev->create_ssbo_srv)
    {
        if (p->dev->create_wide_buffer_srv) flags |= XS_SHADER_WIDE_BUFFER_SRV;
        if (p->dev->create_raw_window_srv) flags |= XS_SHADER_RAW_WINDOW;
        if (p->dev->create_raw_metadata_view) flags |= XS_SHADER_VECTOR_RAW_METADATA;
        if (p->dev->wide_buffer_robust_reads) flags |= XS_SHADER_WIDE_BUFFER_ROBUST_READS;
    }
    if (p->dev->create_ssbo_srv) flags |= XS_SHADER_SSBO_BUF_SRV;
    if (p->dev->create_ssbo_uav) flags |= XS_SHADER_SSBO_BUF_UAV;
    if (p->rs && p->rs->ssbo_root_srv) flags |= XS_SHADER_SSBO_ROOT_SRV | XS_SHADER_SSBO_ROOT_UAV;
    if (xs_host_has_image_atomic64(p->dev->host_dev)) flags |= XS_SHADER_IMAGE_ATOMIC64;
    if (xs_shader_compile_compute_batch(p->cs.data, p->cs.size, p->rs, flags, &spirv, &size, &xyz))
    {
        bool heavy, giant;

        desc.pRootSignature = p->rs->compute_batch_rs;
        desc.CS = (D3D12_SHADER_BYTECODE){spirv, size};
        desc.CachedPSO = (D3D12_CACHED_PIPELINE_STATE){0};
        giant = desc.CS.BytecodeLength >= XS_PSO_GIANT_SPV_BYTES;
        heavy = desc.CS.BytecodeLength >= XS_PSO_HEAVY_SPV_BYTES;
        if (giant && p->dev->pso_giant_sem) WaitForSingleObject(p->dev->pso_giant_sem, INFINITE);
        if (heavy && p->dev->pso_host_sem) WaitForSingleObject(p->dev->pso_host_sem, INFINITE);
        hr = ID3D12Device2_CreateComputePipelineState(p->dev->host_dev, &desc,
                &IID_ID3D12PipelineState, (void **)&pipeline);
        if (heavy && p->dev->pso_host_sem) ReleaseSemaphore(p->dev->pso_host_sem, 1, NULL);
        if (giant && p->dev->pso_giant_sem) ReleaseSemaphore(p->dev->pso_giant_sem, 1, NULL);
        if (SUCCEEDED(hr))
        {
            p->compute_batch_xyz = xyz;
            InterlockedExchangePointer((void * volatile *)&p->compute_batch_pso, pipeline);
        }
        HeapFree(GetProcessHeap(), 0, spirv);
    }
}

static void xs_pso_build_mesh_merge(struct xs_pso *p, D3D12_PIPELINE_STATE_STREAM_DESC *desc,
        SIZE_T mesh_offset, SIZE_T pixel_offset, UINT32 a8_rt_mask, const struct xs_mesh_batch_layout *layout,
        ID3D12PipelineState **out)
{
    struct xs_mesh_batch_shader batch = {layout->descriptor_set, p->ps.size ? 15 : UINT_MAX,
        layout->record_dwords, layout->shared_srv, layout->addresses, layout->address_offset};
    D3D12_SHADER_BYTECODE ms = {0}, ps = {0};
    ID3D12PipelineState *pipeline;
    BYTE *stream = desc->pPipelineStateSubobjectStream;
    SIZE_T size;
    bool giant, heavy;
    HRESULT hr;

    if (!xs_compile_mesh_merge_stage(p, &p->ms, XS_STAGE_MS, p->ps.size ? 0 : XS_SHADER_MS_NO_PS, &batch, &ms)
            || !xs_compile_mesh_merge_stage(p, &p->ps, XS_STAGE_PS, a8_rt_mask, &batch, &ps)) goto done;

    memcpy(stream + sizeof(void *), &layout->host_rs, sizeof(layout->host_rs));
    memcpy(stream + mesh_offset, &ms, sizeof(ms));
    if (p->ps.size) memcpy(stream + pixel_offset, &ps, sizeof(ps));
    size = ms.BytecodeLength + ps.BytecodeLength;
    giant = size >= XS_PSO_GIANT_SPV_BYTES;
    heavy = size >= XS_PSO_HEAVY_SPV_BYTES;
    if (giant && p->dev->pso_giant_sem) WaitForSingleObject(p->dev->pso_giant_sem, INFINITE);
    if (heavy && p->dev->pso_host_sem) WaitForSingleObject(p->dev->pso_host_sem, INFINITE);
    hr = ID3D12Device2_CreatePipelineState(p->dev->host_dev, desc, &IID_ID3D12PipelineState, (void **)&pipeline);
    if (heavy && p->dev->pso_host_sem) ReleaseSemaphore(p->dev->pso_host_sem, 1, NULL);
    if (giant && p->dev->pso_giant_sem) ReleaseSemaphore(p->dev->pso_giant_sem, 1, NULL);
    if (SUCCEEDED(hr)) InterlockedExchangePointer((void * volatile *)out, pipeline);
done:
    HeapFree(GetProcessHeap(), 0, (void *)ps.pShaderBytecode);
    HeapFree(GetProcessHeap(), 0, (void *)ms.pShaderBytecode);
}

static void xs_mark_albedo(struct xs_pso *p, void **code, SIZE_T *size);
static bool xs_mark_record(struct xs_pso *p, D3D12_BLEND_DESC *blend, void **code, SIZE_T *size);

static ID3D12PipelineState *materialize_graphics_pso(struct xs_pso *p, bool want_rect_gs,
        bool *built_rect_gs_out, SIZE_T max_spv_bytes, UINT32 *defer_ring_out, bool *read_only_out)
{
    void *vs_spv = NULL, *ps_spv = NULL, *gs_spv = NULL;
    SIZE_T vs_sz = 0, ps_sz = 0, gs_sz = 0;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = p->gfx_desc;
    D3D12_INPUT_ELEMENT_DESC remapped_elems[32];
    UINT remapped_cnt = 0;
    UINT32 a8_rt_mask;
    ID3D12PipelineState *out_pso = NULL;
    HRESULT hr = E_INVALIDARG;

    if (built_rect_gs_out) *built_rect_gs_out = false;
    if (defer_ring_out) *defer_ring_out = 0u;
    gd.pRootSignature = p->rs && p->rs->host_rs ? p->rs->host_rs : p->dev->direct_heap_rs;
    if (p->quad_pixel_mask == XS_QUAD_MASK_DYNAMIC) gd.pRootSignature = p->rs->quad_rs;
    a8_rt_mask = xs_fixup_host_blend_for_rt_formats(&gd.BlendState, gd.RTVFormats, gd.NumRenderTargets);
    a8_rt_mask |= (UINT32)p->quad_pixel_mask << XS_SHADER_QUAD_MASK_SHIFT;

    /* Map Xbox extended PrimitiveTopologyType (19=RECTANGLES, 32=QUADS) to host TRIANGLE */
    if ((UINT)gd.PrimitiveTopologyType == 19u)
    {
        want_rect_gs = true;
        gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
    else if ((UINT)gd.PrimitiveTopologyType == 32u)
    {
        gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
    /* Xbox Scarlett PT_RECTLIST ignores face culling (rectangles may be CW or CCW, e.g. VS_TiledLighting). */
    if (want_rect_gs)
        gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;

    if (xs_pso_compile_stage(p, p->vs.data, p->vs.size, XS_STAGE_VS, 0, &vs_spv, &vs_sz, NULL))
    {
        gd.VS.pShaderBytecode = vs_spv;
        gd.VS.BytecodeLength = vs_sz;
    }
    else
    {
        gd.VS.pShaderBytecode = p->vs.data;
        gd.VS.BytecodeLength = p->vs.size;
    }

    if (p->ps.data && p->ps.size && xs_pso_compile_stage(p, p->ps.data, p->ps.size, XS_STAGE_PS, a8_rt_mask, &ps_spv, &ps_sz, NULL))
    {
        if (XS_GETENV("XS_DUMP_ALBEDO_IDS")) xs_mark_albedo(p, &ps_spv, &ps_sz);
        if (XS_GETENV("XS_DUMP_EI_TAG")) xs_mark_record(p, &gd.BlendState, &ps_spv, &ps_sz);
        gd.PS.pShaderBytecode = ps_spv;
        gd.PS.BytecodeLength = ps_sz;
    }
    else
    {
        if (p->quad_pixel_mask) goto done;
        gd.PS.pShaderBytecode = p->ps.data;
        gd.PS.BytecodeLength = p->ps.size;
    }

    gd.HS.pShaderBytecode = p->hs.data; gd.HS.BytecodeLength = p->hs.size;
    gd.DS.pShaderBytecode = p->ds.data; gd.DS.BytecodeLength = p->ds.size;
    gd.GS.pShaderBytecode = p->gs.data; gd.GS.BytecodeLength = p->gs.size;

    if (want_rect_gs && !p->gs.data
            && xs_shader_build_rectlist_gs(p->vs.data, p->vs.size, p->ps.data, p->ps.size, &gs_spv, &gs_sz))
    {
        gd.GS.pShaderBytecode = gs_spv;
        gd.GS.BytecodeLength = gs_sz;
        if (built_rect_gs_out) *built_rect_gs_out = true;
    }

    if (vs_spv && p->input_elems && p->num_input_elems)
        remapped_cnt = remap_input_layout_for_spirv_vs(p->vs.data, p->vs.size,
                p->input_elems, p->num_input_elems, remapped_elems, ARRAY_SIZE(remapped_elems));

    if (remapped_cnt)
    {
        gd.InputLayout.pInputElementDescs = remapped_elems;
        gd.InputLayout.NumElements = remapped_cnt;
    }
    else
    {
        gd.InputLayout.pInputElementDescs = p->input_elems;
        gd.InputLayout.NumElements = p->num_input_elems;
    }
    gd.CachedPSO.pCachedBlob = NULL;
    gd.CachedPSO.CachedBlobSizeInBytes = 0;

    if (gd.VS.BytecodeLength + gd.PS.BytecodeLength + gd.GS.BytecodeLength >= max_spv_bytes)
    {
        SIZE_T spv_sz = gd.VS.BytecodeLength + gd.PS.BytecodeLength + gd.GS.BytecodeLength;
        if (defer_ring_out) *defer_ring_out = (spv_sz >= XS_PSO_GIANT_SPV_BYTES) ? 5u : 4u;
        if (vs_spv) HeapFree(GetProcessHeap(), 0, vs_spv);
        if (ps_spv) HeapFree(GetProcessHeap(), 0, ps_spv);
        if (gs_spv) HeapFree(GetProcessHeap(), 0, gs_spv);
        return NULL;
    }

    hr = xs_host_create_graphics(p, &gd, &out_pso);
    if (FAILED(hr) && gs_spv)
    {
        WARN("Graphics PSO with synthesized RECTLIST GS failed hr=%#x, retrying without GS\n", (unsigned)hr);
        gd.GS.pShaderBytecode = NULL;
        gd.GS.BytecodeLength = 0;
        if (built_rect_gs_out) *built_rect_gs_out = false;
        hr = xs_host_create_graphics(p, &gd, &out_pso);
    }
    if (FAILED(hr) && p->depth_bounds_enable)
    {
        /* the host refuses the test (or the stream): better the pipeline without it than no pipeline */
        static LONG s_logs;
        if (InterlockedIncrement(&s_logs) <= 8)
            WARN("pipeline with depth-bounds test refused by the host (hr=%#x), built without the test\n", (unsigned)hr);
        hr = ID3D12Device2_CreateGraphicsPipelineState(p->dev->host_dev, &gd,
                &IID_ID3D12PipelineState, (void **)&out_pso);
    }
done:
    if (read_only_out && SUCCEEDED(hr) && xs_indirect_batch_enabled())
        *read_only_out = !gd.StreamOutput.NumEntries
                && xs_indirect_stage_read_only(gd.VS.pShaderBytecode, gd.VS.BytecodeLength, XS_INDIRECT_TEXEL)
                && xs_indirect_stage_read_only(gd.PS.pShaderBytecode, gd.PS.BytecodeLength, XS_INDIRECT_TEXEL)
                && xs_indirect_stage_read_only(gd.GS.pShaderBytecode, gd.GS.BytecodeLength, XS_INDIRECT_TEXEL)
                && xs_indirect_stage_read_only(gd.HS.pShaderBytecode, gd.HS.BytecodeLength, XS_INDIRECT_TEXEL)
                && xs_indirect_stage_read_only(gd.DS.pShaderBytecode, gd.DS.BytecodeLength, XS_INDIRECT_TEXEL);
    if (FAILED(hr) && (!p->quad_pixel_mask || ps_spv))
        WARN("Lazy graphics PSO host compile failed hr=%#x (rect_gs=%u)\n", (unsigned)hr, want_rect_gs ? 1u : 0u);
    if (vs_spv) HeapFree(GetProcessHeap(), 0, vs_spv);
    if (ps_spv) HeapFree(GetProcessHeap(), 0, ps_spv);
    if (gs_spv) HeapFree(GetProcessHeap(), 0, gs_spv);
    return SUCCEEDED(hr) ? out_pso : NULL;
}

static inline CRITICAL_SECTION *xs_pso_lock_for(struct xs_pso *p)
{
    return &p->compile_lock;
}

static ID3D12PipelineState *xs_pso_materialize_rect_internal(struct xs_pso *p)
{
    CRITICAL_SECTION *lk;
    if (!p || p->is_compute || p->is_mesh || !p->vs.data || !p->vs.size)
        return xs_pso_materialize(p);
    if (p->host_pso && p->has_rect_gs)
        return p->host_pso;
    if (p->host_rect_pso)
        return p->host_rect_pso;
    lk = xs_pso_lock_for(p);
    EnterCriticalSection(lk);
    if (!p->host_rect_pso && !(p->has_rect_gs && p->host_pso) && !p->rect_compile_attempted)
    {
        bool built = false;
        ID3D12PipelineState *rpso = materialize_graphics_pso(p, true, &built, ~(SIZE_T)0, NULL, NULL);
        if (!built && rpso && !p->host_pso)
            InterlockedExchangePointer((void * volatile *)&p->host_pso, rpso);
        else
            InterlockedExchangePointer((void * volatile *)&p->host_rect_pso, rpso);
        p->rect_compile_attempted = true;
    }
    InterlockedExchange(&p->rect_compile_done, 1);
    LeaveCriticalSection(lk);
    if (p->dev)
    {
        EnterCriticalSection(&p->dev->pso_ready_lock);
        WakeAllConditionVariable(&p->dev->pso_ready_cv);
        LeaveCriticalSection(&p->dev->pso_ready_lock);
    }
    return p->host_rect_pso ? p->host_rect_pso : p->host_pso;
}

/* Pixel attribution diagnostic. Change stores to G-buffer target 1 in the private
 * PSO copy, after shader-cache lookup. Keep depth, discard and other exports. */
static bool xs_mark_mesh_pixels(UINT32 value, bool albedo, void **code, SIZE_T *size)
{
    UINT32 *words = *code, *out, *p, ids[8], nids = 0, target = 0, ptr = 0, vec = 0, f32 = 0;
    UINT32 i, n, at = 0, bound, stores = 0;
    SIZE_T count = *size / 4;
    if (!words || count < 5 || words[0] != SpvMagicNumber) return false;
    for (i = 5; i < count; i += n)
    {
        UINT32 op = words[i] & 0xffff;
        n = words[i] >> 16;
        if (!n || n > count - i) return false;
        if (op == SpvOpDecorate && n == 4 && words[i + 2] == SpvDecorationLocation
                && words[i + 3] == (albedo ? 0u : 1u) && nids < ARRAY_SIZE(ids))
            ids[nids++] = words[i + 1];
        if (op == SpvOpTypeFloat && n == 3 && words[i + 2] == 32)
            f32 = words[i + 1];
        if (op == SpvOpTypeVector && n == 4 && words[i + 2] == f32 && words[i + 3] == 4)
            vec = words[i + 1];
        if (op == SpvOpTypePointer && n == 4 && words[i + 2] == SpvStorageClassOutput && words[i + 3] == vec)
            ptr = words[i + 1];
        if (op == SpvOpVariable && n >= 4 && words[i + 1] == ptr && words[i + 3] == SpvStorageClassOutput)
        {
            UINT32 k;
            for (k = 0; k < nids; ++k)
                if (words[i + 2] == ids[k]) target = ids[k];
        }
        if (op == SpvOpFunction) { at = i; break; }
    }
    if (!target || !at) return false;
    if (albedo)
    {
        UINT32 next;
        /* Preserve material alpha and the original green sample for an independent
         * foliage-detail measurement. Red and blue encode the draw's shader pair. */
        for (i = at; i < count; i += n)
        {
            n = words[i] >> 16;
            if (!n || n > count - i) return false;
            if ((words[i] & 0xffff) == SpvOpStore && n >= 3 && words[i + 1] == target) ++stores;
        }
        if (!stores || !(out = HeapAlloc(GetProcessHeap(), 0, *size + (8 + 12 * (SIZE_T)stores) * sizeof(*out))))
            return false;
        memcpy(out, words, at * sizeof(*out));
        bound = out[3];
        out[3] += 2 * stores + 2;
        p = out + at;
        for (i = 0; i < 2; ++i)
        {
            float channel = ((value >> (i * 8)) & 255) / 255.0f;
            if (value & 0x10000)
                channel = channel <= 0.04045f ? channel / 12.92f : powf((channel + 0.055f) / 1.055f, 2.4f);
            *p++ = (4u << 16) | SpvOpConstant;
            *p++ = f32;
            *p++ = bound + i;
            memcpy(p++, &channel, sizeof(channel));
        }
        next = bound + 2;
        for (i = at; i < count; i += n)
        {
            n = words[i] >> 16;
            if ((words[i] & 0xffff) == SpvOpStore && n >= 3 && words[i + 1] == target)
            {
                UINT j, old = words[i + 2];
                for (j = 0; j < 2; ++j)
                {
                    *p++ = (6u << 16) | SpvOpCompositeInsert;
                    *p++ = vec;
                    *p++ = next;
                    *p++ = bound + j;
                    *p++ = old;
                    *p++ = 2 * j;
                    old = next++;
                }
                memcpy(p, words + i, n * sizeof(*p));
                p[2] = old;
            }
            else memcpy(p, words + i, n * sizeof(*p));
            p += n;
        }
        *size = (p - out) * sizeof(*p);
        HeapFree(GetProcessHeap(), 0, words);
        *code = out;
        return true;
    }
    if (!(out = HeapAlloc(GetProcessHeap(), 0, *size + 23 * sizeof(*out)))) return false;
    memcpy(out, words, at * sizeof(*out));
    bound = out[3];
    out[3] += 5;
    p = out + at;
    for (i = 0; i < 4; ++i)
    {
        float channel = ((value >> (8 * i)) & 255) / 255.0f;
        *p++ = (4u << 16) | SpvOpConstant;
        *p++ = f32;
        *p++ = bound + i;
        memcpy(p++, &channel, sizeof(channel));
    }
    *p++ = (7u << 16) | SpvOpConstantComposite;
    *p++ = vec;
    *p++ = bound + 4;
    for (i = 0; i < 4; ++i) *p++ = bound + i;
    memcpy(p, words + at, (count - at) * sizeof(*p));
    for (i = at + 23; i < count + 23; i += n)
    {
        n = out[i] >> 16;
        if (!n || n > count + 23 - i) { HeapFree(GetProcessHeap(), 0, out); return false; }
        if ((out[i] & 0xffff) == SpvOpStore && n >= 3 && out[i + 1] == target)
            out[i + 2] = bound + 4;
    }
    HeapFree(GetProcessHeap(), 0, words);
    *code = out;
    *size += 23 * sizeof(*out);
    return true;
}

static bool xs_mark_record(struct xs_pso *p, D3D12_BLEND_DESC *blend, void **code, SIZE_T *size)
{
    const char *spec = XS_GETENV("XS_DUMP_EI_TAG");
    bool albedo = !!XS_GETENV("XS_DUMP_EI_ALBEDO");
    D3D12_RENDER_TARGET_BLEND_DESC *rt = &blend->RenderTarget[albedo ? 0 : 1];
    UINT32 vertex, pixel, i;
    char trailing;

    if (!spec || p->gfx_desc.NumRenderTargets < 3 || p->gfx_desc.NumRenderTargets > 8
            || p->gfx_desc.RTVFormats[1] != DXGI_FORMAT_R8G8B8A8_UNORM
            || (albedo && (p->gfx_desc.RTVFormats[0] != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                    || rt->BlendEnable || rt->LogicOpEnable || rt->RenderTargetWriteMask != D3D12_COLOR_WRITE_ENABLE_ALL))
            || sscanf(spec, "%x/%x%c", &vertex, &pixel, &trailing) != 2
            || xs_blob_tag(p->is_mesh ? &p->ms : &p->vs) != vertex || xs_blob_tag(&p->ps) != pixel
            || !xs_mark_mesh_pixels(albedo ? 0xffffu : ~0u, albedo, code, size))
        return false;

    if (!blend->IndependentBlendEnable)
        for (i = 1; i < p->gfx_desc.NumRenderTargets; ++i) blend->RenderTarget[i] = blend->RenderTarget[0];
    blend->IndependentBlendEnable = TRUE;
    rt->LogicOpEnable = FALSE;
    rt->BlendEnable = TRUE;
    rt->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    rt->SrcBlend = rt->SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
    rt->DestBlend = rt->DestBlendAlpha = D3D12_BLEND_ZERO;
    rt->BlendOp = rt->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    p->dump_indirect_record = true;
    p->dump_record_albedo = albedo;
    return true;
}

static void xs_mark_albedo(struct xs_pso *p, void **code, SIZE_T *size)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static struct { UINT32 ms, ps; } pairs[4096];
    static unsigned int count;
    UINT32 mesh = xs_blob_tag(p->is_mesh ? &p->ms : &p->vs), pixel = xs_blob_tag(&p->ps);
    DXGI_FORMAT fmt = p->gfx_desc.RTVFormats[0];
    UINT id, color;

    if (p->gfx_desc.NumRenderTargets < 3 || (fmt != DXGI_FORMAT_R8G8B8A8_UNORM
            && fmt != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) return;

    AcquireSRWLockExclusive(&lock);
    for (id = 1; id <= count; ++id)
        if (pairs[id].ms == mesh && pairs[id].ps == pixel) break;
    color = (id * 40503u + 1009u) & 65535u;
    if (id > count && id < ARRAY_SIZE(pairs))
    {
        pairs[id].ms = mesh;
        pairs[id].ps = pixel;
        count = id;
        WARN("ALBEDO_RB id=%u sh=%08x/%08x nrt=%u mask=%#x blend=%d\n", color,
                mesh, pixel, p->gfx_desc.NumRenderTargets, p->gfx_desc.BlendState.RenderTarget[0].RenderTargetWriteMask,
                p->gfx_desc.BlendState.RenderTarget[0].BlendEnable);
    }
    ReleaseSRWLockExclusive(&lock);
    if (id < ARRAY_SIZE(pairs) && !xs_mark_mesh_pixels(color | (fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? 0x10000u : 0),
            true, code, size))
        WARN("ALBEDO_RB skipped id=%u\n", color);
}

/* Core host PSO materialization (shared by demand Draw/Dispatch and background precompile pool) */
static ID3D12PipelineState *xs_pso_materialize_internal(struct xs_pso *p, SIZE_T max_spv_bytes, UINT32 *defer_ring_out)
{
    D3D12_PIPELINE_STATE_STREAM_DESC mesh_merge_stream = {0};
    SIZE_T mesh_offset = 0, pixel_offset = 0;
    UINT32 mesh_merge_a8_rt_mask = 0;
    BYTE stream_buf[1024];
    HRESULT hr;
    CRITICAL_SECTION *lk;
    ID3D12PipelineState *new_pso = NULL;
    LONG64 ft0, fth = 0, host_ticks = 0;
    if (defer_ring_out) *defer_ring_out = 0u;
    if (!p) return NULL;
    /* Dump the guest bytes before the host compile, including a compile the
     * draw gives up on. Only pipelines that reach this worker are recorded. */
    xs_capture_observed_pso(p);
    if (p->host_pso) return p->host_pso;
    lk = xs_pso_lock_for(p);
    EnterCriticalSection(lk);
    if (p->host_pso || InterlockedCompareExchange(&p->compile_done, 0, 0))
    {
        ID3D12PipelineState *res = p->host_pso;
        LeaveCriticalSection(lk);
        return res;
    }
    ft0 = xs_ft_now();

    if (p->is_compute && p->cs.data && p->cs.size)
    {
        void *cs_spv = NULL;
        SIZE_T cs_sz = 0;
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd = p->cmp_desc;
        cd.pRootSignature = p->rs && p->rs->host_rs ? p->rs->host_rs : p->dev->direct_heap_rs;
        if (xs_pso_compile_stage(p, p->cs.data, p->cs.size, XS_STAGE_CS, 0, &cs_spv, &cs_sz, NULL))
        {
            cd.CS.pShaderBytecode = cs_spv;
            cd.CS.BytecodeLength = cs_sz;
        }
        else
        {
            cd.CS.pShaderBytecode = p->cs.data;
            cd.CS.BytecodeLength = p->cs.size;
        }
        cd.CachedPSO.pCachedBlob = NULL;
        cd.CachedPSO.CachedBlobSizeInBytes = 0;
        fth = xs_ft_now();
        {
            SIZE_T spv_sz = cd.CS.BytecodeLength;
            bool is_giant, is_heavy;
            if (spv_sz >= max_spv_bytes)
            {
                if (defer_ring_out) *defer_ring_out = (spv_sz >= XS_PSO_GIANT_SPV_BYTES) ? 5u : 4u;
                if (cs_spv) HeapFree(GetProcessHeap(), 0, cs_spv);
                LeaveCriticalSection(lk);
                return NULL;
            }
            is_giant = (spv_sz >= XS_PSO_GIANT_SPV_BYTES);
            is_heavy = (spv_sz >= XS_PSO_HEAVY_SPV_BYTES);
            if (is_giant)
            {
                InterlockedExchange(&p->is_giant, 1);
                if (p->dev)
                {
                    EnterCriticalSection(&p->dev->pso_ready_lock);
                    WakeAllConditionVariable(&p->dev->pso_ready_cv);
                    LeaveCriticalSection(&p->dev->pso_ready_lock);
                }
            }
            if (is_giant && p->dev) WaitForSingleObject(p->dev->pso_giant_sem, INFINITE);
            if (is_heavy && p->dev && p->dev->pso_host_sem) WaitForSingleObject(p->dev->pso_host_sem, INFINITE);
            hr = ID3D12Device2_CreateComputePipelineState(p->dev->host_dev, &cd,
                    &IID_ID3D12PipelineState, (void **)&new_pso);
            if (is_heavy && p->dev && p->dev->pso_host_sem) ReleaseSemaphore(p->dev->pso_host_sem, 1, NULL);
            if (is_giant && p->dev) ReleaseSemaphore(p->dev->pso_giant_sem, 1, NULL);
        }
        host_ticks = xs_ft_now() - fth;
        if (cs_spv) HeapFree(GetProcessHeap(), 0, cs_spv);
        if (FAILED(hr))
        {
            WARN("Lazy compute PSO host compile failed hr=%#x\n", (unsigned)hr);
            p->compile_failed = true;
        }
        else
        {
            InterlockedExchangePointer((void * volatile *)&p->host_pso, new_pso);
        }
    }
    else if (p->is_mesh && p->ms.data && p->ms.size)
    {
        void *ms_spv = NULL, *ps_spv = NULL, *as_spv = NULL;
        SIZE_T ms_sz = 0, ps_sz = 0, as_sz = 0;
        SIZE_T pos = 0;
        D3D12_PIPELINE_STATE_STREAM_DESC sdesc;
        D3D12_BLEND_DESC blend = p->gfx_desc.BlendState;
        D3D12_RASTERIZER_DESC rast = p->gfx_desc.RasterizerState;
        D3D12_DEPTH_STENCIL_DESC ds = p->gfx_desc.DepthStencilState;
        DXGI_SAMPLE_DESC sd = p->gfx_desc.SampleDesc;
        struct D3D12_RT_FORMAT_ARRAY rtf;
        ID3D12RootSignature *host_rs;
        D3D12_SHADER_BYTECODE bc;
        UINT32 a8_rt_mask;
        const char *probe_spec = getenv("XS_DUMP_MESH_PRIMS");
        const char *record_spec = getenv("XS_DUMP_EI_TAG");
        struct xs_primitive_probe probe;
        UINT32 mesh_tag, pixel_tag;
        char trailing;
        bool probed = false;

#define PUSH_SUBOBJ(type_enum, val_var, val_align) do { \
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE _t = (type_enum); \
    SIZE_T _start = (sizeof(_t) + (val_align) - 1u) & ~((val_align) - 1u); \
    SIZE_T _pkt = (_start + sizeof(val_var) + sizeof(void *) - 1u) & ~(sizeof(void *) - 1u); \
    if (pos + _pkt <= sizeof(stream_buf)) { \
        memcpy(stream_buf + pos, &_t, sizeof(_t)); \
        memcpy(stream_buf + pos + _start, &(val_var), sizeof(val_var)); \
        pos += _pkt; \
    } \
} while (0)

        memset(stream_buf, 0, sizeof(stream_buf));
        memset(&rtf, 0, sizeof(rtf));
        if (p->gfx_desc.NumRenderTargets > 8) rtf.NumRenderTargets = 8;
        else rtf.NumRenderTargets = p->gfx_desc.NumRenderTargets;
        memcpy(rtf.RTFormats, p->gfx_desc.RTVFormats, sizeof(rtf.RTFormats));
        if (!sd.Count) sd.Count = 1;
        a8_rt_mask = xs_fixup_host_blend_for_rt_formats(&blend, rtf.RTFormats, rtf.NumRenderTargets);
        a8_rt_mask |= (UINT32)p->quad_pixel_mask << XS_SHADER_QUAD_MASK_SHIFT;

        p->compact_mesh_io = xs_dxbc_compact_mesh_io(p->ms.data, p->ms.size, p->ps.data, p->ps.size);

        /* XS_DUMP_MESH_PRIMS=mesh_tag/pixel_tag:base_sgpr,draw_sgpr writes a primitive payload into MRT 1. */
        if (probe_spec && sscanf(probe_spec, "%x/%x:%u,%u%c", &mesh_tag, &pixel_tag,
                &probe.base_sgpr, &probe.draw_sgpr, &trailing) == 4 && mesh_tag && pixel_tag
                && mesh_tag == xs_blob_tag(&p->ms) && pixel_tag == xs_blob_tag(&p->ps)
                && rtf.NumRenderTargets >= 3 && rtf.RTFormats[1] == DXGI_FORMAT_R8G8B8A8_UNORM)
        {
            probed = xs_pso_compile_stage(p, p->ms.data, p->ms.size, XS_STAGE_MS, 0, &ms_spv, &ms_sz, &probe)
                    && xs_pso_compile_stage(p, p->ps.data, p->ps.size, XS_STAGE_PS, a8_rt_mask, &ps_spv, &ps_sz, &probe);
            if (!probed)
            {
                HeapFree(GetProcessHeap(), 0, ms_spv);
                HeapFree(GetProcessHeap(), 0, ps_spv);
                ms_spv = ps_spv = NULL;
                ms_sz = ps_sz = 0;
            }
        }
        if (!probed)
        {
            UINT32 ms_flags = (!p->ps.data || !p->ps.size) ? XS_SHADER_MS_NO_PS : 0u;
            xs_pso_compile_stage(p, p->ms.data, p->ms.size, XS_STAGE_MS, ms_flags, &ms_spv, &ms_sz, NULL);
            if (p->ps.data && p->ps.size)
                xs_pso_compile_stage(p, p->ps.data, p->ps.size, XS_STAGE_PS, a8_rt_mask, &ps_spv, &ps_sz, NULL);
            if (rtf.NumRenderTargets >= 3 && rtf.RTFormats[1] == DXGI_FORMAT_R8G8B8A8_UNORM)
            {
                if (!(record_spec && xs_mark_record(p, &blend, &ps_spv, &ps_sz)) && getenv("XS_DUMP_MESH_IDS"))
                    xs_mark_mesh_pixels(xs_blob_tag(&p->ms), false, &ps_spv, &ps_sz);
            }
            if (XS_GETENV("XS_DUMP_ALBEDO_IDS")) xs_mark_albedo(p, &ps_spv, &ps_sz);
        }
        if (p->quad_pixel_mask && !ps_spv)
        {
            if (ms_spv) HeapFree(GetProcessHeap(), 0, ms_spv);
            goto built;
        }
        if (p->as.data && p->as.size)
            xs_pso_compile_stage(p, p->as.data, p->as.size, XS_STAGE_AS, 0, &as_spv, &as_sz, NULL);

        host_rs = p->rs && p->rs->host_rs ? p->rs->host_rs : p->dev->direct_heap_rs;
        if (p->quad_pixel_mask == XS_QUAD_MASK_DYNAMIC) host_rs = p->rs->quad_rs;
        PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, host_rs, __alignof__(host_rs));

        if (as_spv || (p->as.data && p->as.size))
        {
            bc.pShaderBytecode = as_spv ? as_spv : p->as.data;
            bc.BytecodeLength  = as_spv ? as_sz  : p->as.size;
            PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, bc, __alignof__(bc));
        }

        bc.pShaderBytecode = ms_spv ? ms_spv : p->ms.data;
        bc.BytecodeLength  = ms_spv ? ms_sz  : p->ms.size;
        mesh_offset = pos + sizeof(void *);
        PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, bc, __alignof__(bc));

        if (ps_spv || (p->ps.data && p->ps.size))
        {
            bc.pShaderBytecode = ps_spv ? ps_spv : p->ps.data;
            bc.BytecodeLength  = ps_spv ? ps_sz  : p->ps.size;
            pixel_offset = pos + sizeof(void *);
            PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, bc, __alignof__(bc));
        }

        PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, rtf, __alignof__(rtf));
        if (p->gfx_desc.DSVFormat != DXGI_FORMAT_UNKNOWN)
        {
            DXGI_FORMAT dsv = p->gfx_desc.DSVFormat;
            PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, dsv, __alignof__(dsv));
        }
        PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, blend, __alignof__(blend));
        PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, p->gfx_desc.SampleMask, __alignof__(UINT));
        PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, rast, __alignof__(rast));
        if (p->depth_bounds_enable)
        {
            /* only the DEPTH_STENCIL1 form can ask for the depth-bounds test */
            D3D12_DEPTH_STENCIL_DESC1 ds1;
            memset(&ds1, 0, sizeof(ds1));
            memcpy(&ds1, &ds, sizeof(ds));
            ds1.DepthBoundsTestEnable = TRUE;
            PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, ds1, __alignof__(ds1));
        }
        else
            PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, ds, __alignof__(ds));
        PUSH_SUBOBJ(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, sd, __alignof__(sd));
#undef PUSH_SUBOBJ

        sdesc.SizeInBytes = pos;
        sdesc.pPipelineStateSubobjectStream = stream_buf;
        fth = xs_ft_now();
        {
            SIZE_T spv_sz = ms_sz + ps_sz + as_sz;
            bool is_giant, is_heavy;
            if (spv_sz >= max_spv_bytes)
            {
                if (defer_ring_out) *defer_ring_out = (spv_sz >= XS_PSO_GIANT_SPV_BYTES) ? 5u : 4u;
                if (ms_spv) HeapFree(GetProcessHeap(), 0, ms_spv);
                if (ps_spv) HeapFree(GetProcessHeap(), 0, ps_spv);
                if (as_spv) HeapFree(GetProcessHeap(), 0, as_spv);
                LeaveCriticalSection(lk);
                return NULL;
            }
            is_giant = (spv_sz >= XS_PSO_GIANT_SPV_BYTES);
            is_heavy = (spv_sz >= XS_PSO_HEAVY_SPV_BYTES);
            if (is_giant)
            {
                InterlockedExchange(&p->is_giant, 1);
                if (p->dev)
                {
                    EnterCriticalSection(&p->dev->pso_ready_lock);
                    WakeAllConditionVariable(&p->dev->pso_ready_cv);
                    LeaveCriticalSection(&p->dev->pso_ready_lock);
                }
            }
            if (is_giant && p->dev) WaitForSingleObject(p->dev->pso_giant_sem, INFINITE);
            if (is_heavy && p->dev && p->dev->pso_host_sem) WaitForSingleObject(p->dev->pso_host_sem, INFINITE);
            hr = ID3D12Device2_CreatePipelineState(p->dev->host_dev, &sdesc,
                    &IID_ID3D12PipelineState, (void **)&new_pso);
            if (is_heavy && p->dev && p->dev->pso_host_sem) ReleaseSemaphore(p->dev->pso_host_sem, 1, NULL);
            if (is_giant && p->dev) ReleaseSemaphore(p->dev->pso_giant_sem, 1, NULL);
        }
        host_ticks = xs_ft_now() - fth;
        if (SUCCEEDED(hr) && xs_indirect_batch_enabled())
        {
            enum xs_indirect_access access = p->rs && p->rs->mesh_merge.addresses && !p->as.size
                    ? XS_INDIRECT_SSBO : XS_INDIRECT_TEXEL;

            if (p->domain_mesh_1d && !p->as.size && !p->ps.size && !p->unsafe && !probed
                    && !p->dump_indirect_record && ms_spv && ms_sz && xs_domain_batch_enabled())
                access = XS_INDIRECT_DOMAIN;

            p->indirect_read_only = xs_indirect_stage_read_only(ms_spv ? ms_spv : p->ms.data, ms_spv ? ms_sz : p->ms.size, access)
                    && xs_indirect_stage_read_only(ps_spv ? ps_spv : p->ps.data, ps_spv ? ps_sz : p->ps.size, access)
                    && xs_indirect_stage_read_only(as_spv ? as_spv : p->as.data, as_spv ? as_sz : p->as.size, access);
        }
        if (ms_spv) HeapFree(GetProcessHeap(), 0, ms_spv);
        if (ps_spv) HeapFree(GetProcessHeap(), 0, ps_spv);
        if (as_spv) HeapFree(GetProcessHeap(), 0, as_spv);
        if (FAILED(hr))
        {
            WARN("Lazy mesh PSO host compile failed hr=%#x (ms_sz=%Iu ps_sz=%Iu as_sz=%Iu nrt=%u dsv=%u)\n",
                    (unsigned)hr, ms_sz, ps_sz, as_sz, rtf.NumRenderTargets, (UINT)p->gfx_desc.DSVFormat);
            p->compile_failed = true;
        }
        else
        {
            if (p->rs && p->rs->mesh_merge.host_rs && p->indirect_read_only && !p->unsafe && !p->as.size
                    && !p->quad_pixel_mask && !probed && !p->dump_indirect_record && !getenv("XS_DUMP_MESH_IDS")
                    && !getenv("XS_DUMP_ALBEDO_IDS"))
            {
                mesh_merge_stream = sdesc;
                mesh_merge_a8_rt_mask = a8_rt_mask;
            }
            if (probed) WARN("DUMP_MESH_PRIMS sh=%08x/%08x base=s%u draw=s%u\n",
                    mesh_tag, pixel_tag, probe.base_sgpr, probe.draw_sgpr);
            InterlockedExchangePointer((void * volatile *)&p->host_pso, new_pso);
        }
    }
    else if (!p->is_compute && !p->is_mesh && p->vs.data && p->vs.size)
    {
        bool built_rect_gs = false;
        UINT32 gfx_defer = 0u;
        new_pso = materialize_graphics_pso(p, (UINT)p->gfx_desc.PrimitiveTopologyType == 19u,
                &built_rect_gs, max_spv_bytes, &gfx_defer, &p->indirect_read_only);
        if (gfx_defer)
        {
            if (defer_ring_out) *defer_ring_out = gfx_defer;
            LeaveCriticalSection(lk);
            return NULL;
        }
        p->has_rect_gs = built_rect_gs;
        if (!new_pso) p->compile_failed = true;
        else InterlockedExchangePointer((void * volatile *)&p->host_pso, new_pso);
    }
built:
    InterlockedExchange(&p->compile_done, 1);
    LeaveCriticalSection(lk);
    {
        LONG64 total = xs_ft_now() - ft0;
        LARGE_INTEGER fq;
        static LONG s_slow_logs;
        bool trace = xs_variant_trace();
        __atomic_fetch_add(&xs_ft_ticks[XS_FT_PSO_COMPILE], total, __ATOMIC_SEQ_CST);
        InterlockedIncrement(&xs_ft_calls[XS_FT_PSO_COMPILE]);
        if (host_ticks)
        {
            __atomic_fetch_add(&xs_ft_ticks[XS_FT_PSO_HOST], host_ticks, __ATOMIC_SEQ_CST);
            InterlockedIncrement(&xs_ft_calls[XS_FT_PSO_HOST]);
        }
        QueryPerformanceFrequency(&fq);
        if (trace || (total * 1000 / fq.QuadPart >= 1500 && InterlockedIncrement(&s_slow_logs) <= 200))
        {
            const struct xs_shader_blob *b0 = p->is_compute ? &p->cs : p->is_mesh ? &p->ms : &p->vs;
            const BYTE *d0 = b0->data, *d1 = p->ps.data;
            WARN("%s total=%I64dms host=%I64dms kind=%s h0=%02x%02x%02x%02x(%Iu) ps=%02x%02x%02x%02x(%Iu)"
                    " in3d=%ld child=%p mask=%u ok=%u\n", trace ? "PSO_COST" : "PSO_SLOW",
                    total * 1000 / fq.QuadPart, host_ticks * 1000 / fq.QuadPart,
                    p->is_compute ? "cs" : p->is_mesh ? "mesh" : "gfx",
                    d0 && b0->size >= 8 ? d0[4] : 0, d0 && b0->size >= 8 ? d0[5] : 0, d0 && b0->size >= 8 ? d0[6] : 0,
                    d0 && b0->size >= 8 ? d0[7] : 0, b0->size,
                    d1 && p->ps.size >= 8 ? d1[4] : 0, d1 && p->ps.size >= 8 ? d1[5] : 0, d1 && p->ps.size >= 8 ? d1[6] : 0,
                    d1 && p->ps.size >= 8 ? d1[7] : 0, p->ps.size, (long)p->dev->in_3d_world,
                    p, p->quad_pixel_mask, !!p->host_pso);
        }
    }
    EnterCriticalSection(&p->dev->pso_ready_lock);
    WakeAllConditionVariable(&p->dev->pso_ready_cv);
    LeaveCriticalSection(&p->dev->pso_ready_lock);

    if (p->host_pso && !p->preload_target && xs_preload_cached_psos_enabled())
    {
        UINT64 k0, k1;
        xs_pso_fingerprint(p, p->quad_pixel_mask, &k0, &k1);
        xs_used_pso_record(k0, k1);
    }

    /* A recording thread can use the ordinary pipeline while this worker builds the variant. */
    if (mesh_merge_stream.SizeInBytes)
    {
        if (p->rs->mesh_merge_texel.host_rs)
            xs_pso_build_mesh_merge(p, &mesh_merge_stream, mesh_offset, pixel_offset, mesh_merge_a8_rt_mask,
                    &p->rs->mesh_merge_texel, &p->mesh_merge_texel_pso);
        xs_pso_build_mesh_merge(p, &mesh_merge_stream, mesh_offset, pixel_offset, mesh_merge_a8_rt_mask,
                &p->rs->mesh_merge, &p->mesh_merge_pso);
    }
    if (p->is_compute && p->host_pso && p->rs && p->rs->compute_batch_rs
            && !InterlockedCompareExchange(&p->is_giant, 0, 0))
        xs_pso_build_compute_batch(p);
    if (p->preload_target && p->host_pso && !p->unsafe && !p->compile_failed)
        xs_publish_prepared_mesh(p);
    return p->host_pso;
}

static bool xs_preload_cached_psos_enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *e = getenv("XS_PRELOAD_CACHED_PSOS");
        on = !e || strcmp(e, "0");
    }
    return on != 0;
}

static bool xs_wait_precompile_3d_enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *e = getenv("XS_WAIT_PRECOMPILE_3D");
        on = !e || strcmp(e, "0");
    }
    return on != 0;
}

static void xs_hash_mix(UINT64 *h0, UINT64 *h1, const void *data, SIZE_T len)
{
    const BYTE *b = (const BYTE *)data;
    SIZE_T i;

    for (i = 0; i < len; ++i)
    {
        *h0 = (*h0 ^ b[i]) * 1099511628211ull;
        *h1 ^= (UINT64)b[i] + 0x9e3779b97f4a7c15ull + (*h1 << 6) + (*h1 >> 2);
    }
}

static void xs_hash_blob(UINT64 *h0, UINT64 *h1, UINT32 tag, const struct xs_shader_blob *b)
{
    UINT64 sz;

    if (!b || !b->data || !b->size) return;
    sz = (UINT64)b->size;
    xs_hash_mix(h0, h1, &tag, sizeof(tag));
    xs_hash_mix(h0, h1, &sz, sizeof(sz));
    /* First 64 bytes include the DXBC header + 16-byte MD5 digest; also mix the tail. */
    xs_hash_mix(h0, h1, b->data, b->size < 64u ? b->size : 64u);
    if (b->size > 64u)
    {
        SIZE_T tail = b->size > 80u ? 16u : b->size - 64u;
        xs_hash_mix(h0, h1, (const BYTE *)b->data + b->size - tail, tail);
    }
}

static void xs_pso_fingerprint(const struct xs_pso *p, UINT32 quad_mask, UINT64 *k0_out, UINT64 *k1_out)
{
    UINT64 h0 = 14695981039346656037ull ^ ((UINT64)p->is_compute << 1) ^ ((UINT64)p->is_mesh << 2);
    UINT64 h1 = 0x9e3779b97f4a7c15ull ^ (p->rs ? p->rs->blob_hash : 0ull);

    if (p->is_compute)
    {
        xs_hash_blob(&h0, &h1, 1u, &p->cs);
    }
    else
    {
        UINT32 state[18];
        UINT i;

        xs_hash_blob(&h0, &h1, 2u, &p->ms);
        xs_hash_blob(&h0, &h1, 3u, &p->as);
        xs_hash_blob(&h0, &h1, 4u, &p->vs);
        xs_hash_blob(&h0, &h1, 5u, &p->ps);
        xs_hash_blob(&h0, &h1, 6u, &p->hs);
        xs_hash_blob(&h0, &h1, 7u, &p->ds);
        xs_hash_blob(&h0, &h1, 8u, &p->gs);

        state[0] = p->gfx_desc.NumRenderTargets;
        for (i = 0; i < 8; ++i)
            state[1 + i] = (UINT32)p->gfx_desc.RTVFormats[i];
        state[9]  = (UINT32)p->gfx_desc.DSVFormat;
        state[10] = (UINT32)p->gfx_desc.DepthStencilState.DepthEnable
                | ((UINT32)p->gfx_desc.DepthStencilState.DepthWriteMask << 1)
                | ((UINT32)p->gfx_desc.DepthStencilState.DepthFunc << 4)
                | ((UINT32)p->gfx_desc.DepthStencilState.StencilEnable << 8)
                | ((UINT32)p->depth_bounds_enable << 9)
                | (quad_mask << 10);
        state[11] = (UINT32)p->gfx_desc.RasterizerState.CullMode
                | ((UINT32)p->gfx_desc.RasterizerState.FillMode << 4)
                | ((UINT32)p->gfx_desc.RasterizerState.FrontCounterClockwise << 8);
        state[12] = (UINT32)p->gfx_desc.PrimitiveTopologyType;
        state[13] = p->gfx_desc.SampleDesc.Count;
        state[14] = (UINT32)p->gfx_desc.BlendState.RenderTarget[0].BlendEnable
                | ((UINT32)p->gfx_desc.BlendState.RenderTarget[0].SrcBlend << 1)
                | ((UINT32)p->gfx_desc.BlendState.RenderTarget[0].DestBlend << 6)
                | ((UINT32)p->gfx_desc.BlendState.RenderTarget[0].RenderTargetWriteMask << 12);
        state[15] = p->num_input_elems;
        state[16] = p->gfx_desc.SampleMask;
        state[17] = (UINT32)p->gfx_desc.BlendState.IndependentBlendEnable;
        xs_hash_mix(&h0, &h1, state, sizeof(state));
    }
    if (!h0 && !h1) h0 = 1u;
    *k0_out = h0;
    *k1_out = h1;
}

static bool xs_pso_is_screen_pass(const struct xs_pso *p)
{
    return p && !p->is_compute && !p->is_mesh && p->num_input_elems == 0
            && !p->gfx_desc.DepthStencilState.DepthEnable;
}


/* XS_CHECKPOINTS: if no frame is presented for 20 s once rendering has started, ask vkd3d (private GUID on the
 * host device) to dump its GPU checkpoints: faults on one channel can stall without reporting device loss. */
static DWORD WINAPI xs_stall_watchdog_proc(void *arg)
{
    static const GUID dump_guid = {0x5853434b, 0x5054, 0x4450, {0x4d, 0x55, 0x43, 0x4b, 0x50, 0x54, 0x30, 0x31}};
    struct xs_device *dev = arg;
    UINT64 last = 0;
    DWORD still = 0;
    for (;;)
    {
        Sleep(1000);
        if (InterlockedCompareExchange(&dev->precompile_gate_waiters, 0, 0) > 0) { still = 0; continue; }
        if (dev->dbg_present_count != last) { last = dev->dbg_present_count; still = 0; continue; }
        if (last < 200) continue;
        if (++still == 20)
        {
            ERR("STALL_WATCHDOG: no present for 20 s at f=%I64u; dumping GPU checkpoints\n", last);
            ID3D12Device2_SetPrivateData(dev->host_dev, &dump_guid, 0, NULL);
        }
    }
    return 0;
}

static bool xs_device_enqueue_ring(struct xs_device *dev, struct xs_pso *p, UINT32 ring_idx, bool wake_all)
{
    UINT32 next_tail, max_cap;
    if (!dev || !p || ring_idx >= ARRAY_SIZE(dev->precompile_rings)
            || InterlockedCompareExchange(&dev->precompile_stop, 0, 0))
        return false;

    max_cap = (ring_idx == 2u || ring_idx == 3u) ? 65536u : 32768u;

    EnterCriticalSection(&dev->precompile_lock);
    if (!dev->precompile_rings[ring_idx].cap)
    {
        UINT32 init_cap = (ring_idx == 2u || ring_idx == 3u) ? 4096u : 2048u;
        dev->precompile_rings[ring_idx].items = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                init_cap * sizeof(struct xs_pso *));
        if (!dev->precompile_rings[ring_idx].items)
        {
            LeaveCriticalSection(&dev->precompile_lock);
            return false;
        }
        dev->precompile_rings[ring_idx].cap = init_cap;
    }
    next_tail = (dev->precompile_rings[ring_idx].tail + 1u) & (dev->precompile_rings[ring_idx].cap - 1u);
    if (next_tail == dev->precompile_rings[ring_idx].head)
    {
        if (dev->precompile_rings[ring_idx].cap < max_cap)
        {
            UINT32 new_cap = dev->precompile_rings[ring_idx].cap * 2u;
            struct xs_pso **nq = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, new_cap * sizeof(*nq));
            if (nq)
            {
                UINT32 cnt = 0, idx = dev->precompile_rings[ring_idx].head;
                while (idx != dev->precompile_rings[ring_idx].tail)
                {
                    nq[cnt++] = dev->precompile_rings[ring_idx].items[idx];
                    idx = (idx + 1u) & (dev->precompile_rings[ring_idx].cap - 1u);
                }
                HeapFree(GetProcessHeap(), 0, dev->precompile_rings[ring_idx].items);
                dev->precompile_rings[ring_idx].items = nq;
                dev->precompile_rings[ring_idx].head = 0;
                dev->precompile_rings[ring_idx].tail = cnt;
                dev->precompile_rings[ring_idx].cap = new_cap;
                next_tail = (dev->precompile_rings[ring_idx].tail + 1u) & (new_cap - 1u);
            }
            else
            {
                LeaveCriticalSection(&dev->precompile_lock);
                return false;
            }
        }
        else
        {
            LeaveCriticalSection(&dev->precompile_lock);
            return false;
        }
    }
    xs_pso_AddRef(p);
    dev->precompile_rings[ring_idx].items[dev->precompile_rings[ring_idx].tail] = p;
    /* A recording thread can have requested this job after the previous
     * worker took it but before it was deferred to a larger worker. */
    if (p->compile_requested && ring_idx != 2u && ring_idx != 3u)
        xs_precompile_promote_slot(&dev->precompile_rings[ring_idx], dev->precompile_rings[ring_idx].tail);
    dev->precompile_rings[ring_idx].tail = next_tail;
    InterlockedIncrement(&dev->precompile_enq[ring_idx]);
    if (ring_idx == 0u || ring_idx == 1u || ring_idx == 4u || ring_idx == 5u)
        InterlockedIncrement(&dev->precompile_inflight);
    if (wake_all)
        WakeAllConditionVariable(&dev->precompile_cv);
    else
        WakeConditionVariable(&dev->precompile_cv);
    LeaveCriticalSection(&dev->precompile_lock);
    return true;
}

/* A used-PSO fingerprint can order jobs, but cannot create one before the
 * guest supplies its stream. An explicit local plan contains the missing
 * inputs. Never deserialize pointers, host objects or driver cache data. */
struct xs_mesh_plan
{
    BYTE magic[8];
    UINT32 count, bytes;
    BYTE digest[32];
};

struct xs_mesh_plan_item
{
    UINT32 root_size, ms_size, ps_size;
    struct xs_observed_gfx_state state;
    /* Followed by DWORD-aligned root, mesh and optional pixel containers. */
};

C_ASSERT(sizeof(struct xs_mesh_plan) == 48);
C_ASSERT(sizeof(struct xs_mesh_plan_item) == 512);

struct xs_prepared_mesh
{
    struct xs_prepared_mesh *next;
    const struct xs_mesh_plan_item *item;
    ID3D12PipelineState *host, *merge, *texel;
    bool indirect_read_only;
    UINT32 table_acc_count;
    UINT32 table_acc[ARRAY_SIZE(((struct xs_pso *)0)->table_acc)];
};

static bool xs_mesh_plan_blob(const BYTE *ptr, SIZE_T remaining, UINT32 size)
{
    UINT32 length, count;
    if (size < 32 || (size & 3) || size > remaining || memcmp(ptr, "DXBC", 4)) return false;
    memcpy(&length, ptr + 24, sizeof(length));
    memcpy(&count, ptr + 28, sizeof(count));
    return length == size && count && count <= (size - 32) / 4;
}

static bool xs_validate_mesh_plan(const struct xs_mesh_plan *plan, DWORD size)
{
    const BYTE *ptr = (const BYTE *)(plan + 1), *end = (const BYTE *)plan + size;
    BYTE digest[32];
    UINT i;

    if (memcmp(plan->magic, "XSMESH01", 8) || plan->bytes != size - sizeof(*plan)
            || !plan->count || plan->count > 256) return false;
    xs_sha256(ptr, plan->bytes, digest);
    if (memcmp(digest, plan->digest, sizeof(digest))) return false;

    for (i = 0; i < plan->count; ++i)
    {
        const struct xs_mesh_plan_item *item = (const struct xs_mesh_plan_item *)ptr;
        if ((SIZE_T)(end - ptr) < sizeof(*item) || item->state.version != XS_OBSERVED_GFX_VERSION
                || item->state.num_render_targets > 8 || item->state.depth_bounds > 1) return false;
        ptr += sizeof(*item);
        if (!xs_mesh_plan_blob(ptr, end - ptr, item->root_size)) return false;
        ptr += item->root_size;
        if (!xs_mesh_plan_blob(ptr, end - ptr, item->ms_size)) return false;
        ptr += item->ms_size;
        if (item->ps_size && !xs_mesh_plan_blob(ptr, end - ptr, item->ps_size)) return false;
        ptr += item->ps_size;
    }
    return ptr == end;
}

static struct xs_mesh_plan *xs_load_mesh_plan(void)
{
    struct xs_mesh_plan *plan = NULL;
    WCHAR path[MAX_PATH];
    LARGE_INTEGER size;
    DWORD len, got;
    HANDLE file;

    len = GetEnvironmentVariableW(L"XS_MESH_PRELOAD_PATH", path, ARRAY_SIZE(path));
    if (!len || len >= ARRAY_SIZE(path) || XS_GETENV("XS_DUMP_MESH_IDS")
            || XS_GETENV("XS_DUMP_MESH_PRIMS") || XS_GETENV("XS_DUMP_EI_TAG")
            || XS_GETENV("XS_DUMP_ALBEDO_IDS")) return NULL;
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file != INVALID_HANDLE_VALUE)
    {
        if (GetFileSizeEx(file, &size) && size.QuadPart >= (LONGLONG)sizeof(*plan)
                && size.QuadPart <= 16 * 1024 * 1024
                && (plan = HeapAlloc(GetProcessHeap(), 0, size.LowPart)))
        {
            if (!ReadFile(file, plan, size.LowPart, &got, NULL) || got != size.LowPart
                    || !xs_validate_mesh_plan(plan, got))
            {
                HeapFree(GetProcessHeap(), 0, plan);
                plan = NULL;
            }
        }
        CloseHandle(file);
    }
    if (!plan) WARN("Ignoring unreadable or invalid mesh preload plan %s.\n", debugstr_w(path));
    else if (xs_variant_trace()) WARN("MESH_PLAN loaded %u entries.\n", plan->count);
    return plan;
}

static void xs_release_prepared_meshes(struct xs_root_sig *rs)
{
    struct xs_prepared_mesh *entry;
    while ((entry = rs->prepared_meshes))
    {
        rs->prepared_meshes = entry->next;
        if (entry->host) ID3D12PipelineState_Release(entry->host);
        if (entry->merge) ID3D12PipelineState_Release(entry->merge);
        if (entry->texel) ID3D12PipelineState_Release(entry->texel);
        HeapFree(GetProcessHeap(), 0, entry);
    }
}

static void xs_preload_mesh_root(struct xs_root_sig *rs)
{
    const struct xs_mesh_plan *plan = rs->dev->mesh_plan;
    const BYTE *ptr = (const BYTE *)(plan + 1);
    UINT i;

    /* Only schedule while the title is loading. The list is immutable
     * once CreateRootSignature returns. Each job owns a root reference. */
    if (!rs->orig_blob || InterlockedCompareExchange(&rs->dev->in_3d_world, 0, 0)) return;
    for (i = 0; i < plan->count; ++i)
    {
        const struct xs_mesh_plan_item *item = (const struct xs_mesh_plan_item *)ptr;
        const struct xs_observed_gfx_state *s = &item->state;
        const BYTE *root = (const BYTE *)(item + 1), *ms = root + item->root_size;
        const D3D12_SHADER_BYTECODE mesh = {ms, item->ms_size}, pixel = {ms + item->ms_size, item->ps_size};
        struct xs_prepared_mesh *entry;
        struct xs_pso *p;
        const char *opt;

        ptr = ms + item->ms_size + item->ps_size;
        if (item->root_size != rs->orig_blob_size || memcmp(root, rs->orig_blob, item->root_size)) continue;
        if (!(p = alloc_xs_pso(rs->dev, rs))) return;
        copy_shader_blob(&mesh, &p->ms);
        copy_shader_blob(&pixel, &p->ps);
        if (p->ms.size != item->ms_size || p->ps.size != item->ps_size
                || !(entry = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*entry))))
        {
            xs_pso_Release(p);
            return;
        }
        p->is_mesh = true;
        p->stream_has_depth_state = true;
        p->depth_bounds_enable = !!s->depth_bounds;
        p->gfx_desc.SampleMask = s->sample_mask;
        p->gfx_desc.NumRenderTargets = s->num_render_targets;
        p->gfx_desc.IBStripCutValue = s->ib_strip_cut;
        p->gfx_desc.PrimitiveTopologyType = s->topology;
        p->gfx_desc.DSVFormat = s->dsv_format;
        p->gfx_desc.SampleDesc.Count = s->sample_count;
        p->gfx_desc.SampleDesc.Quality = s->sample_quality;
        p->gfx_desc.NodeMask = s->node_mask;
        p->gfx_desc.Flags = s->flags;
        memcpy(p->gfx_desc.RTVFormats, s->rtv_formats, sizeof(s->rtv_formats));
        p->gfx_desc.BlendState = s->blend;
        p->gfx_desc.RasterizerState = s->rasterizer;
        p->gfx_desc.DepthStencilState = s->depth;
        opt = XS_GETENV("XS_TESS_MESH_1D");
        p->domain_mesh_1d = opt && !strcmp(opt, "1") && xs_dxbc_is_domain_mesh(p->ms.data, p->ms.size);
        xs_pso_scan_table_slots(p);
        p->used_compute_captured = 1;
        p->preload_target = entry;
        entry->item = item;
        if (xs_device_enqueue_ring(rs->dev, p, 1, false))
        {
            entry->next = rs->prepared_meshes;
            rs->prepared_meshes = entry;
            if (xs_variant_trace()) WARN("MESH_PLAN queued %u root=%p job=%p\n", i, rs, p);
        }
        else
        {
            p->preload_target = NULL;
            HeapFree(GetProcessHeap(), 0, entry);
        }
        xs_pso_Release(p);
    }
}

/* Only host objects survive the worker. Holding an xs_pso here would keep
 * its root and device alive forever. Publish all metadata before host. */
static void xs_publish_prepared_mesh(struct xs_pso *p)
{
    struct xs_prepared_mesh *entry = p->preload_target;

    if ((entry->merge = p->mesh_merge_pso)) ID3D12PipelineState_AddRef(entry->merge);
    if ((entry->texel = p->mesh_merge_texel_pso)) ID3D12PipelineState_AddRef(entry->texel);
    entry->indirect_read_only = p->indirect_read_only;
    entry->table_acc_count = p->table_acc_count;
    memcpy(entry->table_acc, p->table_acc, sizeof(entry->table_acc));
    ID3D12PipelineState_AddRef(p->host_pso);
    InterlockedExchangePointer((void * volatile *)&entry->host, p->host_pso);
    if (xs_variant_trace()) WARN("MESH_PLAN ready job=%p host=%p\n", p, p->host_pso);
}

static void xs_clear_gfx_padding(struct xs_observed_gfx_state *s)
{
    UINT i;
    for (i = 0; i < ARRAY_SIZE(s->blend.RenderTarget); ++i)
    {
        D3D12_RENDER_TARGET_BLEND_DESC *rt = &s->blend.RenderTarget[i];
        memset((BYTE *)rt + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, RenderTargetWriteMask) + 1, 0,
                sizeof(*rt) - offsetof(D3D12_RENDER_TARGET_BLEND_DESC, RenderTargetWriteMask) - 1);
    }
    memset((BYTE *)&s->depth + offsetof(D3D12_DEPTH_STENCIL_DESC, StencilWriteMask) + 1, 0,
            offsetof(D3D12_DEPTH_STENCIL_DESC, FrontFace) - offsetof(D3D12_DEPTH_STENCIL_DESC, StencilWriteMask) - 1);
}

static bool xs_use_prepared_mesh(struct xs_pso *p)
{
    struct xs_prepared_mesh *entry;

    /* Loading can also prefetch masked variants. Leave that scheduling
     * alone. At runtime never wait for speculative work or trust its key. */
    if (!xs_mesh_preload_eligible(p) || !InterlockedCompareExchange(&p->dev->in_3d_world, 0, 0)) return false;

    for (entry = p->rs->prepared_meshes; entry; entry = entry->next)
    {
        const struct xs_mesh_plan_item *item = entry->item;
        const BYTE *ms = (const BYTE *)(item + 1) + item->root_size;
        struct xs_observed_gfx_state actual, expected;
        ID3D12PipelineState *host;

        if (p->ms.size != item->ms_size || p->ps.size != item->ps_size
                || memcmp(p->ms.data, ms, item->ms_size)
                || (item->ps_size && memcmp(p->ps.data, ms + item->ms_size, item->ps_size))) continue;
        xs_observed_gfx_state_init(&actual, p);
        expected = item->state;
        xs_clear_gfx_padding(&expected);
        xs_clear_gfx_padding(&actual);
        if (memcmp(&actual, &expected, sizeof(actual))) continue;
        if (!(host = InterlockedCompareExchangePointer((void * volatile *)&entry->host, NULL, NULL))) continue;

        xs_capture_observed_pso(p);
        if (xs_preload_cached_psos_enabled())
        {
            UINT64 k0, k1;
            xs_pso_fingerprint(p, 0, &k0, &k1);
            xs_used_pso_record(k0, k1);
        }
        if ((p->mesh_merge_pso = entry->merge)) ID3D12PipelineState_AddRef(p->mesh_merge_pso);
        if ((p->mesh_merge_texel_pso = entry->texel)) ID3D12PipelineState_AddRef(p->mesh_merge_texel_pso);
        p->indirect_read_only = entry->indirect_read_only;
        p->table_acc_count = entry->table_acc_count;
        memcpy(p->table_acc, entry->table_acc, sizeof(p->table_acc));
        ID3D12PipelineState_AddRef(host);
        InterlockedExchangePointer((void * volatile *)&p->host_pso, host);
        InterlockedExchange(&p->compile_done, 1);
        if (xs_variant_trace()) WARN("MESH_PLAN hit root=%p pso=%p host=%p\n", p->rs, p, host);
        return true;
    }
    return false;
}

static void xs_device_init_indirect_initializer(struct xs_device *dev)
{
    const D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0};
    const D3D12_ROOT_PARAMETER params[] =
    {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants.Num32BitValues = 4},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &range}},
    };
    const D3D12_ROOT_SIGNATURE_DESC root = {ARRAY_SIZE(params), params};
    struct xs_spirv_result spv;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {0};
    ID3DBlob *blob;
    HRESULT hr;

    if (FAILED(xs_host_D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, NULL))) return;
    hr = ID3D12Device2_CreateRootSignature(dev->host_dev, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&dev->indirect_initializer_rs);
    ID3D10Blob_Release(blob);
    if (FAILED(hr) || !xs_spirv_build_indirect_initializer_cs(&spv)) return;
    desc.pRootSignature = dev->indirect_initializer_rs;
    desc.CS = (D3D12_SHADER_BYTECODE){spv.words, spv.word_count * sizeof(UINT32)};
    hr = ID3D12Device2_CreateComputePipelineState(dev->host_dev, &desc,
            &IID_ID3D12PipelineState, (void **)&dev->indirect_initializer_pso);
    HeapFree(GetProcessHeap(), 0, spv.words);
    if (FAILED(hr)) WARN("Indirect initializer pipeline creation failed hr=%#x.\n", (unsigned)hr);
}

bool xs_device_ensure_indirect_initializer(struct xs_device *dev)
{
    if (__atomic_load_n(&dev->indirect_initializer_attempted, __ATOMIC_ACQUIRE))
        return dev->indirect_initializer_pso != NULL;

    xs_dev_lock_enter(&dev->lock);
    if (!dev->indirect_initializer_attempted)
    {
        xs_device_init_indirect_initializer(dev);
        __atomic_store_n(&dev->indirect_initializer_attempted, true, __ATOMIC_RELEASE);
    }
    LeaveCriticalSection(&dev->lock);
    return dev->indirect_initializer_pso != NULL;
}

bool xs_device_ensure_indirect_clamp(struct xs_device *dev)
{
    HRESULT (__cdecl *create_compute_root_signature)(ID3D12Device *, const D3D12_ROOT_SIGNATURE_DESC *,
            ID3D12RootSignature **);
    D3D12_ROOT_PARAMETER params[5];
    D3D12_ROOT_SIGNATURE_DESC rs_desc;
    ID3DBlob *rs_blob = NULL, *err_blob = NULL;
    struct xs_spirv_result spv = {0};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc;
    HMODULE backend;
    HRESULT hr;

    if (!dev || !dev->host_dev) return false;
    if (__atomic_load_n(&dev->indirect_clamp_attempted, __ATOMIC_ACQUIRE))
        return dev->indirect_clamp_pso != NULL;

    xs_dev_lock_enter(&dev->lock);
    if (dev->indirect_clamp_attempted)
    {
        LeaveCriticalSection(&dev->lock);
        return dev->indirect_clamp_pso != NULL;
    }

    memset(params, 0, sizeof(params));
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 8;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].Descriptor.ShaderRegister = 0;
    params[1].Descriptor.RegisterSpace = 0;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].Descriptor.ShaderRegister = 0;
    params[2].Descriptor.RegisterSpace = 0;

    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[3].Descriptor.ShaderRegister = 1;
    params[3].Descriptor.RegisterSpace = 0;

    memset(&rs_desc, 0, sizeof(rs_desc));
    rs_desc.NumParameters = 4;
    rs_desc.pParameters = params;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    backend = GetModuleHandleW(L"wined3d.dll");
    create_compute_root_signature = backend ? (void *)GetProcAddress(backend, "vkd3d_create_compute_root_signature") : NULL;
    if (create_compute_root_signature && SUCCEEDED(create_compute_root_signature((ID3D12Device *)dev->host_dev,
            &rs_desc, &dev->indirect_clamp_rs)))
        dev->indirect_clamp_compute_only = true;
    else
    {
        hr = xs_host_D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rs_blob, &err_blob);
        if (err_blob) ID3D10Blob_Release(err_blob);
        if (FAILED(hr) || !rs_blob)
        {
            WARN("Indirect clamp root signature serialization failed hr=%#x\n", (unsigned)hr);
            if (rs_blob) ID3D10Blob_Release(rs_blob);
            goto done;
        }

        hr = ID3D12Device2_CreateRootSignature(dev->host_dev, 0,
                ID3D10Blob_GetBufferPointer(rs_blob), ID3D10Blob_GetBufferSize(rs_blob),
                &IID_ID3D12RootSignature, (void **)&dev->indirect_clamp_rs);
        ID3D10Blob_Release(rs_blob);
        if (FAILED(hr) || !dev->indirect_clamp_rs)
        {
            WARN("Indirect clamp CreateRootSignature failed hr=%#x\n", (unsigned)hr);
            goto done;
        }
    }

    if (!xs_spirv_build_indirect_clamp_cs(&spv) || !spv.words)
    {
        WARN("Failed to emit indirect clamp SPIR-V compute shader\n");
        goto done;
    }

    memset(&pso_desc, 0, sizeof(pso_desc));
    pso_desc.pRootSignature = dev->indirect_clamp_rs;
    pso_desc.CS.pShaderBytecode = spv.words;
    pso_desc.CS.BytecodeLength = spv.word_count * sizeof(UINT32);
    hr = ID3D12Device2_CreateComputePipelineState(dev->host_dev, &pso_desc,
            &IID_ID3D12PipelineState, (void **)&dev->indirect_clamp_pso);
    HeapFree(GetProcessHeap(), 0, spv.words);
    if (FAILED(hr) || !dev->indirect_clamp_pso)
    {
        WARN("Indirect clamp CreateComputePipelineState failed hr=%#x\n", (unsigned)hr);
        goto done;
    }

    TRACE("Initialized GPU indirect argument clamp compute pipeline %p, compute-only constants %u.\n",
            dev->indirect_clamp_pso, dev->indirect_clamp_compute_only);
    if (dev->indirect_clamp_compute_only && xs_indirect_batch_enabled() && xs_spirv_build_indirect_job_cs(&spv, false))
    {
        BOOL (__cdecl *supports_srv_range)(ID3D12Device *, UINT64, UINT64);

        supports_srv_range = (void *)GetProcAddress(backend, "vkd3d_supports_raw_buffer_srv_range");
        dev->indirect_batch_source_size = 64 * 1024;
        /* Bound the source offsets to a range one raw root view can cover. */
        if (supports_srv_range && supports_srv_range((ID3D12Device *)dev->host_dev, 0, 1024 * 1024))
            dev->indirect_batch_source_size = 1024 * 1024;
        else if (supports_srv_range && supports_srv_range((ID3D12Device *)dev->host_dev, 0, 256 * 1024))
            dev->indirect_batch_source_size = 256 * 1024;

        pso_desc.CS.pShaderBytecode = spv.words;
        pso_desc.CS.BytecodeLength = spv.word_count * sizeof(UINT32);
        hr = ID3D12Device2_CreateComputePipelineState(dev->host_dev, &pso_desc,
                &IID_ID3D12PipelineState, (void **)&dev->indirect_batch_pso);
        HeapFree(GetProcessHeap(), 0, spv.words);
        if (FAILED(hr)) WARN("Indirect job pipeline creation failed hr=%#x.\n", (unsigned)hr);
    }
    if (dev->indirect_batch_pso && xs_spirv_build_indirect_job_cs(&spv, true))
    {
        params[4] = params[3];
        params[4].Descriptor.ShaderRegister = 2;
        rs_desc.NumParameters = ARRAY_SIZE(params);
        hr = create_compute_root_signature((ID3D12Device *)dev->host_dev, &rs_desc, &dev->indirect_two_source_rs);
        if (FAILED(hr))
        {
            WARN("Indirect job root signature creation failed hr=%#x.\n", (unsigned)hr);
            HeapFree(GetProcessHeap(), 0, spv.words);
            goto done;
        }
        pso_desc.pRootSignature = dev->indirect_two_source_rs;
        pso_desc.CS.pShaderBytecode = spv.words;
        pso_desc.CS.BytecodeLength = spv.word_count * sizeof(UINT32);
        hr = ID3D12Device2_CreateComputePipelineState(dev->host_dev, &pso_desc,
                &IID_ID3D12PipelineState, (void **)&dev->indirect_two_source_pso);
        HeapFree(GetProcessHeap(), 0, spv.words);
        if (FAILED(hr)) WARN("Two-source indirect job pipeline creation failed hr=%#x.\n", (unsigned)hr);
    }
done:
    __atomic_store_n(&dev->indirect_clamp_attempted, true, __ATOMIC_RELEASE);
    LeaveCriticalSection(&dev->lock);
    return dev->indirect_clamp_pso != NULL;
}

/* Called under upload_lock, which serializes creation with all detile users. */
bool xs_device_ensure_detile(struct xs_device *dev)
{
    D3D12_ROOT_PARAMETER params[3] = {0};
    D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc = {0};
    struct xs_spirv_result spv = {0};
    ID3D12RootSignature *root = NULL;
    ID3DBlob *blob = NULL;
    HRESULT hr;

    if (dev->detile_attempted) return !!dev->detile_pso;
    dev->detile_attempted = true;
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 8;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    root_desc.NumParameters = ARRAY_SIZE(params);
    root_desc.pParameters = params;
    hr = xs_host_D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, NULL);
    if (FAILED(hr)) goto done;
    hr = ID3D12Device2_CreateRootSignature(dev->host_dev, 0,
            ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
            &IID_ID3D12RootSignature, (void **)&root);
    if (FAILED(hr)) goto done;
    if (!xs_spirv_build_detile_cs(&spv))
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    pso_desc.pRootSignature = root;
    pso_desc.CS.pShaderBytecode = spv.words;
    pso_desc.CS.BytecodeLength = spv.word_count * sizeof(UINT32);
    hr = ID3D12Device2_CreateComputePipelineState(dev->host_dev, &pso_desc,
            &IID_ID3D12PipelineState, (void **)&dev->detile_pso);
    if (SUCCEEDED(hr))
    {
        dev->detile_rs = root;
        root = NULL;
    }
done:
    if (blob) ID3D10Blob_Release(blob);
    if (root) ID3D12RootSignature_Release(root);
    if (spv.words) HeapFree(GetProcessHeap(), 0, spv.words);
    if (FAILED(hr)) WARN("Could not initialize GPU detiling, hr=%#x.\n", (unsigned)hr);
    return !!dev->detile_pso;
}

ID3D12PipelineState *xs_device_get_depth_copy_pso(struct xs_device *dev, bool is_u16,
        DXGI_FORMAT dsv_fmt, ID3D12RootSignature **rs_out)
{
    UINT32 i;
    ID3D12PipelineState *pso = NULL;
    struct xs_spirv_result vs = {0}, ps = {0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
    HRESULT hr;

    if (!dev || !dev->host_dev) return NULL;

    xs_dev_lock_enter(&dev->lock);
    for (i = 0; i < dev->depth_copy_pso_count; ++i)
    {
        if (dev->depth_copy_psos[i].is_u16 == is_u16 && dev->depth_copy_psos[i].dsv_fmt == dsv_fmt)
        {
            pso = dev->depth_copy_psos[i].pso;
            if (rs_out) *rs_out = dev->depth_copy_rs;
            LeaveCriticalSection(&dev->lock);
            return pso;
        }
    }

    if (!dev->depth_copy_rs)
    {
        D3D12_ROOT_PARAMETER param;
        D3D12_ROOT_SIGNATURE_DESC rs_desc;
        ID3DBlob *rs_blob = NULL, *err_blob = NULL;

        memset(&param, 0, sizeof(param));
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        param.Constants.ShaderRegister = 0;
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 1;

        memset(&rs_desc, 0, sizeof(rs_desc));
        rs_desc.NumParameters = 1;
        rs_desc.pParameters = &param;
        rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;

        hr = xs_host_D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rs_blob, &err_blob);
        if (err_blob) ID3D10Blob_Release(err_blob);
        if (FAILED(hr) || !rs_blob)
        {
            WARN("Depth plane copy root signature serialization failed hr=%#x\n", (unsigned)hr);
            if (rs_blob) ID3D10Blob_Release(rs_blob);
            LeaveCriticalSection(&dev->lock);
            return NULL;
        }
        hr = ID3D12Device2_CreateRootSignature(dev->host_dev, 0,
                ID3D10Blob_GetBufferPointer(rs_blob), ID3D10Blob_GetBufferSize(rs_blob),
                &IID_ID3D12RootSignature, (void **)&dev->depth_copy_rs);
        ID3D10Blob_Release(rs_blob);
        if (FAILED(hr) || !dev->depth_copy_rs)
        {
            WARN("Depth plane copy CreateRootSignature failed hr=%#x\n", (unsigned)hr);
            LeaveCriticalSection(&dev->lock);
            return NULL;
        }
    }

    if (!xs_spirv_build_depth_plane_vs(&vs) || !xs_spirv_build_depth_plane_ps(is_u16, &ps))
    {
        WARN("Failed to build depth plane copy SPIR-V shaders (u16=%u)\n", is_u16 ? 1u : 0u);
        if (vs.words) HeapFree(GetProcessHeap(), 0, vs.words);
        if (ps.words) HeapFree(GetProcessHeap(), 0, ps.words);
        LeaveCriticalSection(&dev->lock);
        return NULL;
    }

    if (getenv("XS_DUMP_DEPTH_SPV")) /* debug: validate hand-assembled SPIR-V offline */
    {
        char path[MAX_PATH];
        DWORD wr;
        HANDLE f;
        snprintf(path, sizeof(path), "Z:\\media\\null\\ares\\gta6\\runtime\\depth_plane_vs.spv");
        if ((f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL)) != INVALID_HANDLE_VALUE)
        { WriteFile(f, vs.words, vs.word_count * 4, &wr, NULL); CloseHandle(f); }
        snprintf(path, sizeof(path), "Z:\\media\\null\\ares\\gta6\\runtime\\depth_plane_ps%s.spv", is_u16 ? "16" : "32");
        if ((f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL)) != INVALID_HANDLE_VALUE)
        { WriteFile(f, ps.words, ps.word_count * 4, &wr, NULL); CloseHandle(f); }
    }

    memset(&desc, 0, sizeof(desc));
    desc.pRootSignature = dev->depth_copy_rs;
    desc.VS.pShaderBytecode = vs.words;
    desc.VS.BytecodeLength = vs.word_count * sizeof(UINT32);
    desc.PS.pShaderBytecode = ps.words;
    desc.PS.BytecodeLength = ps.word_count * sizeof(UINT32);
    desc.SampleMask = 0xffffffffu;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthEnable = TRUE;
    desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.DepthStencilState.StencilEnable = FALSE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.DSVFormat = dsv_fmt;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;

    hr = ID3D12Device2_CreateGraphicsPipelineState(dev->host_dev, &desc,
            &IID_ID3D12PipelineState, (void **)&pso);
    HeapFree(GetProcessHeap(), 0, vs.words);
    HeapFree(GetProcessHeap(), 0, ps.words);
    if (FAILED(hr) || !pso)
    {
        WARN("Depth plane copy CreateGraphicsPipelineState failed hr=%#x u16=%u fmt=%u\n",
                (unsigned)hr, is_u16 ? 1u : 0u, (UINT)dsv_fmt);
        LeaveCriticalSection(&dev->lock);
        return NULL;
    }

    if (dev->depth_copy_pso_count < ARRAY_SIZE(dev->depth_copy_psos))
    {
        dev->depth_copy_psos[dev->depth_copy_pso_count].is_u16 = is_u16;
        dev->depth_copy_psos[dev->depth_copy_pso_count].dsv_fmt = dsv_fmt;
        dev->depth_copy_psos[dev->depth_copy_pso_count].pso = pso;
        dev->depth_copy_pso_count++;
    }
    if (rs_out) *rs_out = dev->depth_copy_rs;
    TRACE("Initialized depth plane copy PSO %p (u16=%u dsv_fmt=%u)\n", pso, is_u16 ? 1u : 0u, (UINT)dsv_fmt);
    LeaveCriticalSection(&dev->lock);
    return pso;
}

/* Returns the number of draws and dispatches the ending frame dropped while their pipelines compiled. */
LONG xs_device_on_frame_present(struct xs_device *dev)
{
    LONG drops, left_out;
    if (!dev) return 0;
    InterlockedExchange(&dev->frame_world_wait_ms, 0);
    InterlockedExchange(&dev->frame_screen_wait_ms, 0);
    InterlockedExchange(&dev->frame_compute_wait_ms, 0);
    __atomic_store_n(&dev->frame_pso_deadline, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&dev->last_present_ms, (LONG64)GetTickCount64(), __ATOMIC_SEQ_CST);
    drops = InterlockedExchange(&dev->frame_pso_drops, 0);
    left_out = InterlockedExchange(&dev->frame_left_out, 0);
    __atomic_store_n(&dev->last_frame_left_out, left_out, __ATOMIC_RELAXED);
    if (drops > 0)
    {
        static UINT64 last_log_frame = 0;
        if (dev->dbg_present_count - last_log_frame >= 5 || last_log_frame == 0)
        {
            last_log_frame = dev->dbg_present_count;
            WARN("ASYNC_PSO frame=%I64u drops=%ld left_out=%ld screen=%ld/%ld world=%ld/%ld heavy=%ld/%ld giant=%ld/%ld\n",
                    dev->dbg_present_count, drops, left_out,
                    dev->precompile_done[0], dev->precompile_enq[0],
                    dev->precompile_done[1], dev->precompile_enq[1],
                    dev->precompile_done[4], dev->precompile_enq[4],
                    dev->precompile_done[5], dev->precompile_enq[5]);
        }
    }
    return drops;
}

/* Pipelines still on a worker ring. The loading screen stays on the present thread, so a burst
 * must not hold that thread for the steady-state budget. */
static LONG xs_pso_outstanding(struct xs_device *dev)
{
    LONG n = 0;
    UINT i;

    for (i = 0; i < ARRAY_SIZE(dev->precompile_enq); ++i)
        n += dev->precompile_enq[i] - dev->precompile_done[i];
    return n > 0 ? n : 0;
}

static void xs_device_wait_precompile_3d(struct xs_device *dev, LONG level)
{
    ULONGLONG t0, last_keepalive, now;
    LONG initial, waiters;
    bool is_pumper = false;

    if (!dev || !xs_wait_precompile_3d_enabled()) return;
    initial = InterlockedCompareExchange(&dev->precompile_inflight, 0, 0);
    if (initial <= 0) return;

    waiters = InterlockedIncrement(&dev->precompile_gate_waiters);
    t0 = GetTickCount64();
    last_keepalive = t0;
    if (waiters == 1)
        WARN("PRECOMPILE_GATE hold level=%ld inflight=%ld screen=%ld/%ld world=%ld/%ld heavy=%ld/%ld giant=%ld/%ld\n",
                level, initial,
                dev->precompile_done[0], dev->precompile_enq[0],
                dev->precompile_done[1], dev->precompile_enq[1],
                dev->precompile_done[4], dev->precompile_enq[4],
                dev->precompile_done[5], dev->precompile_enq[5]);

    EnterCriticalSection(&dev->pso_ready_lock);
    while (InterlockedCompareExchange(&dev->precompile_inflight, 0, 0) > 0
            && !InterlockedCompareExchange(&dev->precompile_stop, 0, 0))
    {
        now = GetTickCount64();
        if (now - t0 >= 900000ull) break;
        if (now - last_keepalive >= 250ull)
        {
            if (!is_pumper && InterlockedCompareExchange(&dev->precompile_gate_pumper, 1, 0) == 0)
                is_pumper = true;
            if (is_pumper)
            {
                last_keepalive = now;
                LeaveCriticalSection(&dev->pso_ready_lock);
                xs_device_present_keepalive(dev);
                EnterCriticalSection(&dev->pso_ready_lock);
                if (InterlockedCompareExchange(&dev->precompile_inflight, 0, 0) <= 0) break;
                continue;
            }
        }
        SleepConditionVariableCS(&dev->pso_ready_cv, &dev->pso_ready_lock, 250);
    }
    LeaveCriticalSection(&dev->pso_ready_lock);

    if (is_pumper)
        InterlockedExchange(&dev->precompile_gate_pumper, 0);
    now = GetTickCount64();
    if (InterlockedDecrement(&dev->precompile_gate_waiters) == 0)
        WARN("PRECOMPILE_GATE release level=%ld waited=%I64ums initial=%ld remaining=%ld screen=%ld/%ld world=%ld/%ld heavy=%ld/%ld giant=%ld/%ld\n",
                level, now - t0, initial, InterlockedCompareExchange(&dev->precompile_inflight, 0, 0),
                dev->precompile_done[0], dev->precompile_enq[0],
                dev->precompile_done[1], dev->precompile_enq[1],
                dev->precompile_done[4], dev->precompile_enq[4],
                dev->precompile_done[5], dev->precompile_enq[5]);
}

void xs_device_enter_3d_world(struct xs_device *dev, LONG level)
{
    LONG prev;

    if (!dev) return;
    for (;;)
    {
        prev = InterlockedCompareExchange(&dev->in_3d_world, 0, 0);
        if (prev >= level) break;
        if (InterlockedCompareExchange(&dev->in_3d_world, level, prev) == prev)
            break;
    }
    if (prev < level && xs_wait_precompile_3d_enabled() && InterlockedCompareExchange(&dev->precompile_inflight, 0, 0) > 0)
        xs_device_wait_precompile_3d(dev, level);
}

/* Wait for an asynchronously compiled pipeline.
 * The title runs many passes exactly once (lighting tables at the world's first frame, bakes, compute passes at
 * scene changes); a pass dropped while its pipeline compiles is never repeated and the result stays wrong for the
 * scene. So draws and dispatches WAIT:
 * - before the world, and while more than a handful of pipelines are still queued, every waiter in the frame
 *   shares one 16 ms deadline. The loading screen records the draws whose pipelines are ready and presents;
 *   the rest stay queued and the progress strip advances with the next present;
 * - after that, a compute dispatch waits until its pipeline exists, up to 3 s of such waits per frame, then
 *   500 ms each;
 * - graphics draws share one deadline per frame, 10 s after the first waiter (all recording threads together);
 * - nobody waits once 20 s have passed since the last present, so that a frame always ends.
 * Only then is the work dropped (and counted). XS_PSO_WAIT_MS / XS_PSO_WAIT_COMPUTE_MS override the two
 * steady-state budgets. */
/* Work whose result outlives the frame. The title runs passes exactly once or reads their output in later frames
 * (lighting and BRDF tables, bakes, probe and light caches, temporal history, hair state): compute, and graphics
 * without a depth test (full-screen, bake and resolve passes). A dropped draw of depth-tested scene geometry is
 * gone for one frame only. Two cold runs left hair, sky and light caches wrong for minutes while a warm run was
 * right (OceanDrive pipeline/make.rs), so lasting work waits for its pipeline, giant ones included; the title's
 * own GPU watchdog is disarmed (xs_disarm_title_watchdog). XS_PSO_LASTING_WAIT=0 restores the frame budgets. */
static bool xs_pso_lasting(const struct xs_pso *p)
{
    static int on = -1;
    if (on < 0)
    {
        const char *option = getenv("XS_PSO_LASTING_WAIT");
        on = !option || strcmp(option, "0");
    }
    return on && (p->is_compute || !p->gfx_desc.DepthStencilState.DepthEnable);
}

static bool xs_pso_wait_lasting(struct xs_device *dev, struct xs_pso *p, void * volatile *host_slot,
        volatile LONG *done_flag)
{
    const struct xs_shader_blob *b0 = p->is_compute ? &p->cs : p->is_mesh ? &p->ms : &p->vs;
    const BYTE *d0 = b0->size >= 8 ? b0->data : NULL;
    ULONGLONG t0 = GetTickCount64(), now;
    LONG64 ft0 = xs_ft_now();
    static LONG logs;

    EnterCriticalSection(&dev->pso_ready_lock);
    while (!*host_slot && !InterlockedCompareExchange(done_flag, 0, 0))
    {
        /* a safety net for a compile that never finishes; the worker wakes every waiter when one completes */
        now = GetTickCount64();
        if (now - t0 >= 900000) break;
        /* The waiting thread is usually the one that presents: keep the window and the compile strip moving. */
        if (now - t0 >= 500)
        {
            LeaveCriticalSection(&dev->pso_ready_lock);
            xs_device_present_keepalive(dev);
            EnterCriticalSection(&dev->pso_ready_lock);
            if (*host_slot || InterlockedCompareExchange(done_flag, 0, 0)) break;
        }
        SleepConditionVariableCS(&dev->pso_ready_cv, &dev->pso_ready_lock, 250);
    }
    LeaveCriticalSection(&dev->pso_ready_lock);
    xs_ft_add(XS_FT_PSO_WAIT, ft0);
    now = GetTickCount64();
    if (p->is_compute)
        InterlockedExchangeAdd(&dev->frame_compute_wait_ms, (LONG)(now - t0));
    if ((now - t0 >= 1000 || !*host_slot) && InterlockedIncrement(&logs) <= 500)
        ERR("PSO_BLOCK %Iums kind=%s h0=%02x%02x%02x%02x giant=%ld ready=%u f=%I64u in3d=%ld\n", (SIZE_T)(now - t0),
                p->is_compute ? "cs" : p->is_mesh ? "mesh" : "gfx", d0 ? d0[4] : 0, d0 ? d0[5] : 0, d0 ? d0[6] : 0,
                d0 ? d0[7] : 0, InterlockedCompareExchange(&p->is_giant, 0, 0), !!*host_slot,
                dev->dbg_present_count, InterlockedCompareExchange(&dev->in_3d_world, 0, 0));
    return *host_slot || InterlockedCompareExchange(done_flag, 0, 0);
}

/* urgent_queued also covers preloads. On first use, bring the pending
 * entry forward even if it is already in a heavy or giant queue. A purely
 * speculative entry in rings 2/3 has a separate urgent submission. */
static void xs_pso_request_compile(struct xs_device *dev, struct xs_pso *p)
{
    EnterCriticalSection(&dev->precompile_lock);
    if (!p->compile_requested)
    {
        p->compile_requested = true;
        xs_precompile_promote(&dev->precompile_rings[0], p);
        xs_precompile_promote(&dev->precompile_rings[1], p);
        xs_precompile_promote(&dev->precompile_rings[4], p);
        xs_precompile_promote(&dev->precompile_rings[5], p);
        WakeAllConditionVariable(&dev->precompile_cv);
    }
    LeaveCriticalSection(&dev->precompile_lock);
}

static bool xs_pso_wait_ready(struct xs_device *dev, struct xs_pso *p, void * volatile *host_slot,
        volatile LONG *done_flag, bool in_3d)
{
    ULONGLONG now = GetTickCount64(), deadline, t0;
    LONG64 dl, ft0, last_present;
    static int s_budget_gfx = -1, s_budget_cmp = -1;
    bool loading;

    (void)in_3d;
    xs_pso_request_compile(dev, p);
    if (xs_pso_lasting(p))
        return xs_pso_wait_lasting(dev, p, host_slot, done_flag);
    if (InterlockedCompareExchange(&p->is_giant, 0, 0))
        return false;
    if (s_budget_gfx < 0)
    {
        const char *e = getenv("XS_PSO_WAIT_MS"), *c = getenv("XS_PSO_WAIT_COMPUTE_MS");
        s_budget_gfx = e ? atoi(e) : 10000;
        s_budget_cmp = c ? atoi(c) : 3000;
    }
    loading = InterlockedCompareExchange(&dev->in_3d_world, 0, 0) < 1
            || (!p->is_compute && !xs_wait_precompile_3d_enabled()
                && (InterlockedCompareExchange(&dev->in_3d_world, 0, 0) < 2 || xs_pso_outstanding(dev) > 16));
    if (loading)
    {
        dl = __atomic_load_n(&dev->frame_pso_deadline, __ATOMIC_SEQ_CST);
        if (!dl)
        {
            LONG64 want = (LONG64)now + 16, expect = 0;
            if (__atomic_compare_exchange_n(&dev->frame_pso_deadline, &expect, want, false,
                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                dl = want;
            else
                dl = expect;
        }
        deadline = (ULONGLONG)dl;
    }
    else if (p->is_compute)
    {
        LONG used = InterlockedCompareExchange(&dev->frame_compute_wait_ms, 0, 0);
        deadline = now + (ULONGLONG)(used < s_budget_cmp ? s_budget_cmp - used : 500);
    }
    else
    {
        dl = __atomic_load_n(&dev->frame_pso_deadline, __ATOMIC_SEQ_CST);
        if (!dl)
        {
            LONG64 want = (LONG64)now + s_budget_gfx, expect = 0;
            if (__atomic_compare_exchange_n(&dev->frame_pso_deadline, &expect, want, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                dl = want;
            else
                dl = expect;
        }
        deadline = (ULONGLONG)dl;
    }
    last_present = __atomic_load_n(&dev->last_present_ms, __ATOMIC_SEQ_CST);
    if (last_present && deadline > (ULONGLONG)last_present + 20000ull)
        deadline = (ULONGLONG)last_present + 20000ull;
    if (now < deadline)
    {
        ft0 = xs_ft_now();
        t0 = now;
        EnterCriticalSection(&dev->pso_ready_lock);
        while (!*host_slot && !InterlockedCompareExchange(done_flag, 0, 0)
                && !InterlockedCompareExchange(&p->is_giant, 0, 0))
        {
            now = GetTickCount64();
            if (now >= deadline) break;
            SleepConditionVariableCS(&dev->pso_ready_cv, &dev->pso_ready_lock, (DWORD)(deadline - now));
        }
        LeaveCriticalSection(&dev->pso_ready_lock);
        xs_ft_add(XS_FT_PSO_WAIT, ft0);
        if (p->is_compute)
            InterlockedExchangeAdd(&dev->frame_compute_wait_ms, (LONG)(GetTickCount64() - t0));
    }
    return *host_slot || InterlockedCompareExchange(done_flag, 0, 0);
}

/* Async-backed PSO materialization:
 * - Fast path: already compiled -> lockless pointer return.
 * - Cold path: promote the PSO to the urgent worker ring and wait within the frame's shared budget
 *   (see xs_pso_wait_ready); on timeout the draw is dropped and the compile continues in the background. */
ID3D12PipelineState *xs_pso_materialize(struct xs_pso *p)
{
    struct xs_device *dev;
    ID3D12PipelineState *hp;
    bool is_screen, in_3d;

    if (!p) return NULL;
    if (xs_pso_left_out(p)) return NULL; /* never built (callers return before reaching this; belt and braces) */
    hp = ReadPointerAcquire((void *const volatile *)&p->host_pso);
    if (hp) return hp;
    if (InterlockedCompareExchange(&p->compile_done, 0, 0))
        return p->host_pso;

    dev = p->dev;
    is_screen = xs_pso_is_screen_pass(p) || p->is_compute;
    in_3d = (InterlockedCompareExchange(&dev->in_3d_world, 0, 0) != 0);

    if (InterlockedCompareExchange(&p->urgent_queued, 1, 0) == 0)
        xs_device_enqueue_ring(dev, p, is_screen ? 0u : 1u, true);

    xs_pso_wait_ready(dev, p, (void * volatile *)&p->host_pso, &p->compile_done, in_3d);

    hp = ReadPointerAcquire((void *const volatile *)&p->host_pso);
    if (hp) return hp;
    if (!InterlockedCompareExchange(&p->compile_done, 0, 0))
        InterlockedIncrement(&dev->frame_pso_drops);
    return NULL;
}

ID3D12PipelineState *xs_pso_materialize_rect(struct xs_pso *p)
{
    struct xs_device *dev;
    ID3D12PipelineState *hp;
    bool in_3d;

    if (!p || p->is_compute || p->is_mesh || !p->vs.data || !p->vs.size)
        return xs_pso_materialize(p);
    if (p->host_pso && p->has_rect_gs)
        return p->host_pso;
    hp = ReadPointerAcquire((void *const volatile *)&p->host_rect_pso);
    if (hp) return hp;
    if (InterlockedCompareExchange(&p->rect_compile_done, 0, 0))
        return p->host_rect_pso ? p->host_rect_pso : xs_pso_materialize(p);

    dev = p->dev;
    in_3d = (InterlockedCompareExchange(&dev->in_3d_world, 0, 0) != 0);
    if (InterlockedCompareExchange(&p->rect_urgent_queued, 1, 0) == 0)
        xs_device_enqueue_ring(dev, p, 0u, true);

    xs_pso_wait_ready(dev, p, (void * volatile *)&p->host_rect_pso, &p->rect_compile_done, in_3d);

    hp = ReadPointerAcquire((void *const volatile *)&p->host_rect_pso);
    if (hp) return hp;
    if (InterlockedCompareExchange(&p->rect_compile_done, 0, 0))
        return xs_pso_materialize(p);
    InterlockedIncrement(&dev->frame_pso_drops);
    return NULL;
}

static BOOL CALLBACK xs_init_quad_root(INIT_ONCE *once, void *param, void **context)
{
    struct xs_root_sig *rs = param;
    BYTE *blob;

    /* A larger push range changes the driver pipeline key. Keep it private to
     * masked draws, even when compute and graphics share the guest signature. */
    if (!rs->orig_blob || !xs_root_push_bytes(rs)) return TRUE;
    if (!(blob = HeapAlloc(GetProcessHeap(), 0, rs->orig_blob_size))) return TRUE;
    memcpy(blob, rs->orig_blob, rs->orig_blob_size);
    xs_root_sig_sanitize(blob, rs->orig_blob_size, NULL);
    rs->dev->create_quad_root_sig(rs->host_rs, blob, rs->orig_blob_size,
            xs_quad_mask_offset(rs, rs->ssbo_root_srv), &rs->quad_rs);
    HeapFree(GetProcessHeap(), 0, blob);
    return TRUE;
}

bool xs_root_sig_enable_quad_mask(struct xs_root_sig *rs)
{
    return rs && rs->dev->create_quad_root_sig
            && InitOnceExecuteOnce(&rs->quad_once, xs_init_quad_root, rs, NULL) && rs->quad_rs;
}

ID3D12PipelineState *xs_pso_materialize_quad(struct xs_pso *p, bool rect, UINT32 quad_mask)
{
    struct xs_pso *variant;
    ID3D12PipelineState *hp;
    struct xs_pso **slot;

    if (!p->ps.data || !quad_mask || quad_mask > ARRAY_SIZE(p->quad_variants)) return NULL;
    slot = &p->quad_variants[quad_mask - 1];
    variant = ReadPointerAcquire((void *const volatile *)slot);
    if (!variant)
    {
        AcquireSRWLockExclusive(&p->quad_variant_lock);
        variant = *slot;
        if (!variant && (variant = xs_pso_create_quad_variant(p, quad_mask)))
            InterlockedExchangePointer((void * volatile *)slot, variant);
        ReleaseSRWLockExclusive(&p->quad_variant_lock);
        if (!variant) return NULL;
    }

    /* A mask can change on each draw during a fade. Keep recording with the ordinary
     * pipeline while the workers build the masked pipeline for its first use. */
    if (rect)
    {
        hp = ReadPointerAcquire((void *const volatile *)&variant->host_rect_pso);
        if (!hp)
        {
            if (InterlockedCompareExchange(&variant->rect_compile_done, 0, 0))
                hp = ReadPointerAcquire((void *const volatile *)&variant->host_pso);
            else if (!InterlockedCompareExchange(&variant->rect_urgent_queued, 1, 0)
                    && !xs_device_enqueue_ring(variant->dev, variant, 0u, true))
                InterlockedExchange(&variant->rect_urgent_queued, 0);
        }
    }
    else
    {
        hp = ReadPointerAcquire((void *const volatile *)&variant->host_pso);
        if (!hp && !InterlockedCompareExchange(&variant->compile_done, 0, 0)
                && !InterlockedCompareExchange(&variant->urgent_queued, 1, 0)
                && !xs_device_enqueue_ring(variant->dev, variant, xs_pso_is_screen_pass(variant) ? 0u : 1u, true))
            InterlockedExchange(&variant->urgent_queued, 0);
    }
    return hp && variant->unsafe && xs_shader_strict_mode() ? NULL : hp;
}

/* Different fixed-function states can require the same cold mesh and pixel
 * shaders. Let the first driver compile populate its cache before starting
 * another such job. Tags only affect scheduling, never pipeline identity. */
static UINT64 xs_precompile_mesh_pair(const struct xs_pso *p)
{
    return p->is_mesh ? ((UINT64)xs_blob_tag(&p->ms) << 32) | xs_blob_tag(&p->ps) : 0;
}

static struct xs_pso *xs_precompile_pop_ring(struct xs_device *dev, UINT32 ring_idx, bool requested_only)
{
    struct xs_precompile_ring *ring = &dev->precompile_rings[ring_idx];
    UINT32 mask = ring->cap - 1, pos = ring->head;
    UINT32 limit = requested_only ? min(ring->requested, 128u) : 128u;
    UINT32 i, count;

    for (count = 0; count < limit && pos != ring->tail; ++count, pos = (pos + 1) & mask)
    {
        struct xs_pso *p = ring->items[pos];
        UINT64 pair = xs_precompile_mesh_pair(p);

        if (pair)
        {
            for (i = 0; i < ARRAY_SIZE(dev->precompile_args); ++i)
                if (dev->precompile_args[i].mesh_pair == pair) break;
            if (i < ARRAY_SIZE(dev->precompile_args)) continue;
        }
        return xs_precompile_take(ring, pos);
    }
    if (count) dev->precompile_pair_wait = true;
    return NULL;
}

static struct xs_pso *xs_precompile_pop_urgent(struct xs_device *dev, UINT32 role, UINT32 *ring_idx)
{
    static const UINT32 order[] = {5, 4, 0, 1};
    UINT32 first = role == 4 ? 0 : role == 3 ? 1 : 2;
    struct xs_pso *p;
    UINT32 pass, i;

    /* Check for actual demand across all eligible queues before taking
     * preload work. Never raise a worker's shader size or memory budget. */
    for (pass = 0; pass < 2; ++pass)
        for (i = first; i < ARRAY_SIZE(order); ++i)
            if ((p = xs_precompile_pop_ring(dev, order[i], !pass)))
            {
                *ring_idx = order[i];
                return p;
            }
    return NULL;
}

static DWORD WINAPI xs_precompile_worker_proc(void *arg)
{
    struct xs_precompile_worker *worker = arg;
    struct xs_device *dev = worker->dev;
    UINT32 role = worker->role;
    SIZE_T max_spv;

    if (role == 4u) max_spv = ~(SIZE_T)0;
    else if (role == 3u) max_spv = XS_PSO_GIANT_SPV_BYTES;
    else max_spv = XS_PSO_HEAVY_SPV_BYTES;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;)
    {
        struct xs_pso *p = NULL;
        UINT32 popped_ring = 0u;
        bool in_3d;

        EnterCriticalSection(&dev->precompile_lock);
        for (;;)
        {
            if (InterlockedCompareExchange(&dev->precompile_stop, 0, 0))
                break;
            in_3d = (InterlockedCompareExchange(&dev->in_3d_world, 0, 0) != 0);

            if ((p = xs_precompile_pop_urgent(dev, role, &popped_ring))) break;

            /* Speculative precompile runs ONLY during loading (!in_3d) and NEVER on dedicated urgent workers */
            if (!in_3d && role != 0u && role != 4u)
            {
                UINT32 r_a = (role == 3u) ? 3u : 2u;
                UINT32 r_b = (role == 3u) ? 2u : 3u;
                if ((p = xs_precompile_pop_ring(dev, r_a, false))) { popped_ring = r_a; break; }
                if ((p = xs_precompile_pop_ring(dev, r_b, false))) { popped_ring = r_b; break; }
            }

            SleepConditionVariableCS(&dev->precompile_cv, &dev->precompile_lock, INFINITE);
        }
        if (p) worker->mesh_pair = xs_precompile_mesh_pair(p);
        LeaveCriticalSection(&dev->precompile_lock);

        if (InterlockedCompareExchange(&dev->precompile_stop, 0, 0) && !p)
            break;

        if (p)
        {
            if (p->hdr.m_RefCount > 1 && InterlockedCompareExchange(&p->rect_urgent_queued, 0, 0)
                    && !p->host_rect_pso && !InterlockedCompareExchange(&p->rect_compile_done, 0, 0))
            {
                xs_pso_materialize_rect_internal(p);
            }
            /* A preload job belongs to its queue, with no guest reference.
             * Its root still owns the publication slot through this job. */
            if ((p->preload_target || p->hdr.m_RefCount > 1) && !p->host_pso
                    && !InterlockedCompareExchange(&p->compile_done, 0, 0))
            {
                UINT32 defer_ring = 0u;
                if (popped_ring <= 3u)
                    p->orig_ring = (UINT8)popped_ring;
                xs_pso_materialize_internal(p, max_spv, &defer_ring);
                if (defer_ring)
                {
                    if (popped_ring >= 4u && defer_ring != popped_ring)
                        InterlockedIncrement(&dev->precompile_done[popped_ring]);
                    if (defer_ring == 5u)
                    {
                        InterlockedExchange(&p->is_giant, 1);
                        EnterCriticalSection(&dev->pso_ready_lock);
                        WakeAllConditionVariable(&dev->pso_ready_cv);
                        LeaveCriticalSection(&dev->pso_ready_lock);
                    }
                    xs_device_enqueue_ring(dev, p, defer_ring, true);
                }
                else
                {
                    UINT32 orig = popped_ring <= 3u ? popped_ring : (p->orig_ring < 4u ? (UINT32)p->orig_ring : 0u);
                    LONG d = InterlockedIncrement(&dev->precompile_done[orig]);
                    if (popped_ring >= 4u)
                        InterlockedIncrement(&dev->precompile_done[popped_ring]);
                    if (orig <= 1u && (d % 200 == 0 || d == dev->precompile_enq[orig]))
                    {
                        WARN("URGENT_STAT screen=%ld/%ld world=%ld/%ld heavy=%ld/%ld giant=%ld/%ld\n",
                                dev->precompile_done[0], dev->precompile_enq[0],
                                dev->precompile_done[1], dev->precompile_enq[1],
                                dev->precompile_done[4], dev->precompile_enq[4],
                                dev->precompile_done[5], dev->precompile_enq[5]);
                    }
                    else if (orig >= 2u && d % 1000 == 0)
                    {
                        WARN("PRECOMPILE_STAT pre_mesh=%ld/%ld pre_cs=%ld/%ld\n",
                                dev->precompile_done[2], dev->precompile_enq[2],
                                dev->precompile_done[3], dev->precompile_enq[3]);
                    }
                }
            }
            else
            {
                InterlockedIncrement(&dev->precompile_done[popped_ring]);
            }
            /* A deferred job can be waiting in a different worker class. */
            if (worker->mesh_pair)
            {
                EnterCriticalSection(&dev->precompile_lock);
                worker->mesh_pair = 0;
                if (dev->precompile_pair_wait)
                {
                    dev->precompile_pair_wait = false;
                    WakeAllConditionVariable(&dev->precompile_cv);
                }
                LeaveCriticalSection(&dev->precompile_lock);
            }
            if (popped_ring == 0u || popped_ring == 1u || popped_ring == 4u || popped_ring == 5u)
            {
                if (InterlockedDecrement(&dev->precompile_inflight) == 0)
                {
                    EnterCriticalSection(&dev->pso_ready_lock);
                    WakeAllConditionVariable(&dev->pso_ready_cv);
                    LeaveCriticalSection(&dev->pso_ready_lock);
                }
            }
            xs_pso_Release(p);
        }
    }
    return 0;
}

static void xs_device_enqueue_precompile(struct xs_device *dev, struct xs_pso *p)
{
    /* The title creates about 84,000 pipelines while loading and draws with 2,000-4,000 of them. Building the
     * others ahead fills the driver's queue and cache with pipelines nobody asks for (and kept 16 cores busy
     * through the whole loading phase), so pipelines are built when a draw first needs them, and the driver's
     * disk cache makes that cheap from the second run on. XS_PRECOMPILE=1: build mesh and compute pipelines
     * speculatively while loading, as before. */
    static int on = -1;

    if (!dev || !p) return;

    /* The GPU supplies the work counts for a series of indirect material
     * dispatches. Waiting for each pipeline to start compiling on first
     * use serializes that entire series on the recording thread. */
    if (p->pass_class & XS_PASS_RAY_RESOLVE)
    {
        if (!InterlockedCompareExchange(&p->urgent_queued, 1, 0)
                && !xs_device_enqueue_ring(dev, p, 1u, false))
            InterlockedExchange(&p->urgent_queued, 0);
        return;
    }

    /* A scene builds its head blend-shape mapping once. Start that pipeline at
     * creation so it has a chance to finish before the first dispatch. */
    if (p->is_compute && xs_blob_find(&p->cs, "CS_ComputeBlendshapeMappings_"))
    {
        if (xs_device_enqueue_ring(dev, p, 0u, false))
        {
            InterlockedExchange(&p->urgent_queued, 1);
            TRACE("Queued head blend-shape mapping pipeline %p at creation.\n", p);
        }
        return;
    }

    /* Preload previously-used / disk-cached PSOs during loading so all cached shaders finish
     * materializing before the 3D world starts (gated by xs_device_enter_3d_world). */
    if (xs_preload_cached_psos_enabled())
    {
        bool preload = false;
        if (xs_used_pso_has_index())
        {
            UINT64 k0, k1;
            xs_pso_fingerprint(p, p->quad_pixel_mask, &k0, &k1);
            preload = xs_used_pso_lookup(k0, k1);
            /* Variants are implicit, so no guest CreatePipelineState call will
             * otherwise look up their entries in the used-pipeline index. */
            if (dev->create_quad_root_sig && !p->is_compute && p->ps.data && !p->quad_pixel_mask
                    && p->gfx_desc.SampleDesc.Count <= 1 && !dev->in_3d_world)
            {
                xs_pso_fingerprint(p, XS_QUAD_MASK_DYNAMIC, &k0, &k1);
                if (xs_used_pso_lookup(k0, k1) && xs_root_sig_enable_quad_mask(p->rs))
                    xs_pso_materialize_quad(p, false, XS_QUAD_MASK_DYNAMIC);
            }
        }
        else if (p->is_compute && p->cs.data && p->cs.size)
        {
            preload = xs_shader_disk_cache_has(p->cs.data, p->cs.size, XS_STAGE_CS, p->rs, 0u);
        }
        if (preload && InterlockedCompareExchange(&p->urgent_queued, 1, 0) == 0)
        {
            UINT32 ring = (xs_pso_is_screen_pass(p) || p->is_compute) ? 0u : 1u;
            if (!xs_device_enqueue_ring(dev, p, ring, false))
                InterlockedExchange(&p->urgent_queued, 0);
            return;
        }
    }

    if (on < 0) on = getenv("XS_PRECOMPILE") ? 1 : 0;
    if (!on || InterlockedCompareExchange(&dev->in_3d_world, 0, 0))
        return;
    /* Only speculatively warm mesh & compute PSOs during loading; regular graphics PSOs
     * compile on first use in <20ms via URGENT rings without bloating the 84k queue. */
    if (p->is_mesh)
        xs_device_enqueue_ring(dev, p, 2u, false);
    else if (p->is_compute)
        xs_device_enqueue_ring(dev, p, 3u, false);
}

/* ============================================================================
 * QueryHeap (8 slots), CommandSignature (8 slots), StateObject (9 slots)
 * ============================================================================ */

static HRESULT WINAPI xs_qh_QI(struct xs_query_heap *q, REFIID riid, void **out) { if (!out) return E_POINTER; InterlockedIncrement(&q->hdr.m_RefCount); *out = q; return S_OK; }
static ULONG WINAPI xs_qh_AddRef(struct xs_query_heap *q) { return (ULONG)InterlockedIncrement(&q->hdr.m_RefCount); }
static ULONG WINAPI xs_qh_Release(struct xs_query_heap *q)
{
    ULONG r = (ULONG)InterlockedDecrement(&q->hdr.m_RefCount);
    if (!r)
    {
        if (q->host_qh) ID3D12QueryHeap_Release(q->host_qh);
        xs_priv_destroy(&q->priv);
        xs_device_release(q->dev);
        HeapFree(GetProcessHeap(), 0, q);
    }
    return r;
}
static HRESULT WINAPI xs_qh_GetPrivateData(struct xs_query_heap *q, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&q->priv, g, sz, d); }
static HRESULT WINAPI xs_qh_SetPrivateData(struct xs_query_heap *q, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&q->priv, g, sz, d); }
static HRESULT WINAPI xs_qh_SetPrivateDataInterface(struct xs_query_heap *q, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&q->priv, g, d); }
static HRESULT WINAPI xs_qh_SetName(struct xs_query_heap *q, LPCWSTR n) { return S_OK; }
static void WINAPI xs_qh_GetDevice(struct xs_query_heap *q, REFIID riid, void **out) { if (out) { xs_device_addref(q->dev); *out = q->dev; } }

static const void * const g_xs_qh_vtbl[8] =
{
    xs_qh_QI, xs_qh_AddRef, xs_qh_Release,
    xs_qh_GetPrivateData, xs_qh_SetPrivateData, xs_qh_SetPrivateDataInterface, xs_qh_SetName, xs_qh_GetDevice,
};

HRESULT xs_query_heap_create(struct xs_device *dev, const D3D12_QUERY_HEAP_DESC *desc, REFIID riid, void **out)
{
    struct xs_query_heap *q;
    if (!desc) return E_INVALIDARG;
    q = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*q));
    if (!q) return E_OUTOFMEMORY;
    q->hdr.m_pFunction = g_xs_qh_vtbl;
    q->hdr.m_RefCount = 1;
    xs_priv_init(&q->priv);
    q->dev = dev;
    xs_device_addref(dev);
    q->desc = *desc;
    ID3D12Device2_CreateQueryHeap(dev->host_dev, desc, &IID_ID3D12QueryHeap, (void **)&q->host_qh);
    if (out) *out = q;
    else xs_qh_Release(q);
    return S_OK;
}

static HRESULT WINAPI xs_cs_QI(struct xs_cmd_sig *s, REFIID riid, void **out) { if (!out) return E_POINTER; InterlockedIncrement(&s->hdr.m_RefCount); *out = s; return S_OK; }
static ULONG WINAPI xs_cs_AddRef(struct xs_cmd_sig *s) { return (ULONG)InterlockedIncrement(&s->hdr.m_RefCount); }
static ULONG WINAPI xs_cs_Release(struct xs_cmd_sig *s)
{
    ULONG r = (ULONG)InterlockedDecrement(&s->hdr.m_RefCount);
    if (!r)
    {
        if (s->host_sig) ID3D12CommandSignature_Release(s->host_sig);
        xs_priv_destroy(&s->priv);
        xs_device_release(s->dev);
        HeapFree(GetProcessHeap(), 0, s);
    }
    return r;
}
static HRESULT WINAPI xs_cs_GetPrivateData(struct xs_cmd_sig *s, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&s->priv, g, sz, d); }
static HRESULT WINAPI xs_cs_SetPrivateData(struct xs_cmd_sig *s, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&s->priv, g, sz, d); }
static HRESULT WINAPI xs_cs_SetPrivateDataInterface(struct xs_cmd_sig *s, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&s->priv, g, d); }
static HRESULT WINAPI xs_cs_SetName(struct xs_cmd_sig *s, LPCWSTR n) { return S_OK; }
static void WINAPI xs_cs_GetDevice(struct xs_cmd_sig *s, REFIID riid, void **out) { if (out) { xs_device_addref(s->dev); *out = s->dev; } }

static const void * const g_xs_cs_vtbl[8] =
{
    xs_cs_QI, xs_cs_AddRef, xs_cs_Release,
    xs_cs_GetPrivateData, xs_cs_SetPrivateData, xs_cs_SetPrivateDataInterface, xs_cs_SetName, xs_cs_GetDevice,
};

HRESULT xs_cmd_sig_create(struct xs_device *dev, const D3D12_COMMAND_SIGNATURE_DESC *desc,
        struct xs_root_sig *rs, REFIID riid, void **out)
{
    struct xs_cmd_sig *s;
    if (!desc) return E_INVALIDARG;
    s = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*s));
    if (!s) return E_OUTOFMEMORY;
    s->hdr.m_pFunction = g_xs_cs_vtbl;
    s->hdr.m_RefCount = 1;
    xs_priv_init(&s->priv);
    s->dev = dev;
    xs_device_addref(dev);
    s->desc = *desc;
    {
        D3D12_COMMAND_SIGNATURE_DESC host_desc = *desc;
        D3D12_INDIRECT_ARGUMENT_DESC *args_copy = NULL;
        UINT i;
        if (desc->NumArgumentDescs && desc->pArgumentDescs)
        {
            args_copy = HeapAlloc(GetProcessHeap(), 0, desc->NumArgumentDescs * sizeof(*args_copy));
            if (args_copy)
            {
                memcpy(args_copy, desc->pArgumentDescs, desc->NumArgumentDescs * sizeof(*args_copy));
                for (i = 0; i < desc->NumArgumentDescs; ++i)
                {
                    /* Scarlett indirect argument 0x69 (105): single-pass compute dispatch (stride 12: x, y, z) */
                    if ((UINT)args_copy[i].Type == 105u)
                        args_copy[i].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                    if (args_copy[i].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)
                        s->dispatches_compute = true;
                }
                s->first_arg_type = (UINT32)args_copy[0].Type;
                host_desc.pArgumentDescs = args_copy;
            }
        }
        ID3D12Device2_CreateCommandSignature(dev->host_dev, &host_desc, rs ? rs->host_rs : NULL,
                &IID_ID3D12CommandSignature, (void **)&s->host_sig);
        HeapFree(GetProcessHeap(), 0, args_copy);
    }
    if (out) *out = s;
    else xs_cs_Release(s);
    return S_OK;
}

static HRESULT WINAPI xs_so_QI(struct xs_state_obj *s, REFIID riid, void **out);
static ULONG WINAPI xs_so_AddRef(struct xs_state_obj *s) { return (ULONG)InterlockedIncrement(&s->hdr.m_RefCount); }
static ULONG WINAPI xs_so_Release(struct xs_state_obj *s)
{
    ULONG r = (ULONG)InterlockedDecrement(&s->hdr.m_RefCount);
    if (!r)
    {
        xs_priv_destroy(&s->priv);
        xs_device_release(s->dev);
        HeapFree(GetProcessHeap(), 0, s);
    }
    return r;
}
static HRESULT WINAPI xs_so_GetPrivateData(struct xs_state_obj *s, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&s->priv, g, sz, d); }
static HRESULT WINAPI xs_so_SetPrivateData(struct xs_state_obj *s, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&s->priv, g, sz, d); }
static HRESULT WINAPI xs_so_SetPrivateDataInterface(struct xs_state_obj *s, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&s->priv, g, d); }
static HRESULT WINAPI xs_so_SetName(struct xs_state_obj *s, LPCWSTR n) { return S_OK; }
static void WINAPI xs_so_GetDevice(struct xs_state_obj *s, REFIID riid, void **out) { if (out) { xs_device_addref(s->dev); *out = s->dev; } }
static void WINAPI xs_so_GetPipelineStateX(struct xs_state_obj *s, void **out) { if (out) *out = NULL; }

static const void * const g_xs_so_vtbl[9] =
{
    xs_so_QI, xs_so_AddRef, xs_so_Release,
    xs_so_GetPrivateData, xs_so_SetPrivateData, xs_so_SetPrivateDataInterface, xs_so_SetName,
    xs_so_GetDevice, xs_so_GetPipelineStateX,
};

static const void * WINAPI xs_sop_GetShaderIdentifier(struct xs_state_obj *s, LPCWSTR name) { return s->dummy_id; }
static UINT64 WINAPI xs_sop_GetShaderStackSize(struct xs_state_obj *s, LPCWSTR name) { return 1024; }
static UINT64 WINAPI xs_sop_GetPipelineStackSize(struct xs_state_obj *s) { return s->stack_size ? s->stack_size : 4096; }
static void WINAPI xs_sop_SetPipelineStackSize(struct xs_state_obj *s, UINT64 sz) { s->stack_size = sz; }
static void WINAPI xs_sop_GetInformationX(struct xs_state_obj *s, UINT64 f, void *out) { if (out) memset(out, 0, 64); }

static const void * const g_xs_sop_vtbl[8] =
{
    xs_so_QI, xs_so_AddRef, xs_so_Release,
    xs_sop_GetShaderIdentifier, xs_sop_GetShaderStackSize,
    xs_sop_GetPipelineStackSize, xs_sop_SetPipelineStackSize, xs_sop_GetInformationX,
};

struct xs_state_obj_props_view
{
    struct xs_unknown_hdr hdr;
    struct xs_state_obj  *owner;
};

static HRESULT WINAPI xs_so_QI(struct xs_state_obj *s, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(riid, &XS_IID_ID3D12StateObjectProperties))
    {
        /* Return a lightweight wrapper pointing to g_xs_sop_vtbl */
        struct xs_state_obj *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*p));
        if (!p) return E_OUTOFMEMORY;
        p->hdr.m_pFunction = g_xs_sop_vtbl;
        p->hdr.m_RefCount = 1;
        xs_priv_init(&p->priv);
        p->dev = s->dev;
        xs_device_addref(s->dev);
        p->stack_size = s->stack_size;
        *out = p;
        return S_OK;
    }
    InterlockedIncrement(&s->hdr.m_RefCount);
    *out = s;
    return S_OK;
}

HRESULT xs_state_obj_create(struct xs_device *dev, REFIID riid, void **out)
{
    struct xs_state_obj *s;
    if (!out) return E_POINTER;
    s = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*s));
    if (!s) return E_OUTOFMEMORY;
    s->hdr.m_pFunction = g_xs_so_vtbl;
    s->hdr.m_RefCount = 1;
    xs_priv_init(&s->priv);
    s->dev = dev;
    xs_device_addref(dev);
    s->stack_size = 4096;
    *out = s;
    return S_OK;
}

/* ============================================================================
 * ID3D12Device11 Function Table (139 slots, 0x458 bytes)
 * ============================================================================ */

void xs_device_addref(struct xs_device *dev)
{
    if (dev) InterlockedIncrement(&dev->hdr.m_RefCount);
}

void xs_device_release(struct xs_device *dev)
{
    ULONG r;
    if (!dev) return;
    r = (ULONG)InterlockedDecrement(&dev->hdr.m_RefCount);
    if (!r)
    {
        xs_device_stop_scheduler(dev);
        xs_dlssg_shutdown(dev);
        InterlockedExchange(&dev->precompile_stop, 1);
        EnterCriticalSection(&dev->precompile_lock);
        WakeAllConditionVariable(&dev->precompile_cv);
        LeaveCriticalSection(&dev->precompile_lock);
        if (dev->precompile_thread_count)
        {
            UINT ti;
            WaitForMultipleObjects(dev->precompile_thread_count, dev->precompile_threads, TRUE, 5000);
            for (ti = 0; ti < dev->precompile_thread_count; ++ti)
                if (dev->precompile_threads[ti]) CloseHandle(dev->precompile_threads[ti]);
            dev->precompile_thread_count = 0;
        }
        {
            UINT ri;
            for (ri = 0; ri < ARRAY_SIZE(dev->precompile_rings); ++ri)
            {
                if (dev->precompile_rings[ri].items)
                {
                    HeapFree(GetProcessHeap(), 0, dev->precompile_rings[ri].items);
                    dev->precompile_rings[ri].items = NULL;
                }
            }
        }
        DeleteCriticalSection(&dev->precompile_lock);
        HeapFree(GetProcessHeap(), 0, dev->mesh_plan);
        DeleteCriticalSection(&dev->pso_ready_lock);
        DeleteCriticalSection(&dev->pso_giant_lock);
        if (dev->pso_host_sem) CloseHandle(dev->pso_host_sem);
        if (dev->pso_giant_sem) CloseHandle(dev->pso_giant_sem);
        xs_device_stop_host_sweep(dev);
        xs_device_release_raw_placed_resources(dev);
        xs_device_release_detached_heaps(dev);
        if (xs_sparse_finish(dev))
        {
            xs_device_drain_retired_resources(dev, true);
            xs_rt_destroy(dev);
            xs_sparse_destroy(dev);
            xs_device_destroy_mem_pools(dev);
            xs_device_destroy_uploads(dev);
        }
        {
            UINT32 i;

            for (i = 0; i < ARRAY_SIZE(dev->texture_upload_snapshots); ++i)
                if (dev->texture_upload_snapshots[i].data)
                    HeapFree(GetProcessHeap(), 0, dev->texture_upload_snapshots[i].data);
        }
        if (dev->texture_upload_storage) HeapFree(GetProcessHeap(), 0, dev->texture_upload_storage);
        if (dev->null_uav_buf) ID3D12Resource_Release(dev->null_uav_buf);
        if (dev->pair_lock_buf) ID3D12Resource_Release(dev->pair_lock_buf);
        if (dev->zero_gpu_buf) ID3D12Resource_Release(dev->zero_gpu_buf);
        if (dev->indirect_clamp_pso) ID3D12PipelineState_Release(dev->indirect_clamp_pso);
        if (dev->indirect_initializer_pso) ID3D12PipelineState_Release(dev->indirect_initializer_pso);
        if (dev->indirect_initializer_rs) ID3D12RootSignature_Release(dev->indirect_initializer_rs);
        if (dev->indirect_batch_pso) ID3D12PipelineState_Release(dev->indirect_batch_pso);
        if (dev->indirect_two_source_pso) ID3D12PipelineState_Release(dev->indirect_two_source_pso);
        if (dev->indirect_two_source_rs) ID3D12RootSignature_Release(dev->indirect_two_source_rs);
        if (dev->mesh_merge_signature) ID3D12CommandSignature_Release(dev->mesh_merge_signature);
        for (unsigned int i = 0; i < ARRAY_SIZE(dev->mesh_stride_signatures); ++i)
            if (dev->mesh_stride_signatures[i]) ID3D12CommandSignature_Release(dev->mesh_stride_signatures[i]);
        if (dev->capture_switch) ID3D12Resource_Release(dev->capture_switch);
        if (dev->diag_buf)
        {
            if (dev->diag_ptr) ID3D12Resource_Unmap(dev->diag_buf, 0, NULL);
            ID3D12Resource_Release(dev->diag_buf);
        }
        if (dev->indirect_clamp_rs) ID3D12RootSignature_Release(dev->indirect_clamp_rs);
        if (dev->detile_pso) ID3D12PipelineState_Release(dev->detile_pso);
        if (dev->detile_rs) ID3D12RootSignature_Release(dev->detile_rs);
        {
            UINT32 dc;
            for (dc = 0; dc < dev->depth_copy_pso_count; ++dc)
                if (dev->depth_copy_psos[dc].pso) ID3D12PipelineState_Release(dev->depth_copy_psos[dc].pso);
            dev->depth_copy_pso_count = 0;
        }
        xs_screen_light_cleanup(&dev->screen_light);
        if (dev->depth_copy_rs) ID3D12RootSignature_Release(dev->depth_copy_rs);
        if (dev->pending_zero)
        {
            UINT32 pz;
            for (pz = 0; pz < dev->pending_zero_count; ++pz)
                ID3D12Resource_Release(dev->pending_zero[pz].resource);
            HeapFree(GetProcessHeap(), 0, dev->pending_zero);
            dev->pending_zero = NULL;
            dev->pending_zero_count = 0;
            dev->pending_zero_cap = 0;
        }
        xs_device_destroy_host_list_pool(dev);
        if (dev->transient_buf)
        {
            if (dev->transient_ptr) ID3D12Resource_Unmap(dev->transient_buf, 0, NULL);
            ID3D12Resource_Release(dev->transient_buf);
        }
        if (dev->transient_fence) ID3D12Fence_Release(dev->transient_fence);
        xs_mirror_pages_destroy(dev);
        if (dev->direct_heap_rs) ID3D12RootSignature_Release(dev->direct_heap_rs);
        if (dev->null_cbv_res) ID3D12Resource_Release(dev->null_cbv_res);
        xs_desc_flush_pool_destroy(dev);
        xs_free_indirect_upload_pages(dev, dev->indirect_upload_large);
        while (dev->indirect_upload_available)
        {
            struct xs_upload_slab *slab = dev->indirect_upload_available;
            xs_unlink_upload_slab(slab);
            xs_destroy_upload_slab(slab);
        }
        xs_linear_pool_release(dev->linear_pool);
        if (dev->removal_fence) ID3D12Fence_Release(dev->removal_fence);
        if (dev->removal_event) CloseHandle(dev->removal_event);
        if (dev->host_dev) ID3D12Device2_Release(dev->host_dev);
        if (dev->host_dev0) ID3D12Device_Release(dev->host_dev0);
        if (dev->va_nodes) HeapFree(GetProcessHeap(), 0, dev->va_nodes);
        if (dev->va_index.ents) HeapFree(GetProcessHeap(), 0, dev->va_index.ents);
        if (dev->va_index.small_heads) VirtualFree(dev->va_index.small_heads, 0, MEM_RELEASE);
        if (dev->va_index.large_heads) VirtualFree(dev->va_index.large_heads, 0, MEM_RELEASE);
        xs_stage_free_gpu_copies(dev);
        if (dev->stage_ents) VirtualFree(dev->stage_ents, 0, MEM_RELEASE);   /* mirror slots of title memory */
        if (dev->stage_heads) VirtualFree(dev->stage_heads, 0, MEM_RELEASE);
        if (dev->desc_heaps) HeapFree(GetProcessHeap(), 0, dev->desc_heaps);
        xs_priv_destroy(&dev->priv);
        {
            UINT pi;
            for (pi = 0; pi < ARRAY_SIZE(dev->pso_locks); ++pi)
                DeleteCriticalSection(&dev->pso_locks[pi]);
        }
        DeleteCriticalSection(&dev->pool_lock);
        DeleteCriticalSection(&dev->upload_lock);
        DeleteCriticalSection(&dev->submit_lock);
        DeleteCriticalSection(&dev->sched_lock);
        DeleteCriticalSection(&dev->lock);
        HeapFree(GetProcessHeap(), 0, dev);
    }
}

static HRESULT WINAPI xs_dev_QueryInterface(struct xs_device *dev, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &XS_IID_IGraphicsUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object) || IsEqualGUID(riid, &IID_ID3D12Device)
            || IsEqualGUID(riid, &IID_ID3D12Device1) || IsEqualGUID(riid, &IID_ID3D12Device2)
            || IsEqualGUID(riid, &IID_ID3D12Device3) || IsEqualGUID(riid, &IID_ID3D12Device4)
            || IsEqualGUID(riid, &IID_ID3D12Device5) || IsEqualGUID(riid, &IID_ID3D12Device6)
            || IsEqualGUID(riid, &IID_ID3D12Device7) || IsEqualGUID(riid, &IID_ID3D12Device8)
            || IsEqualGUID(riid, &IID_ID3D12Device9) || IsEqualGUID(riid, &XS_IID_ID3D12Device10)
            || IsEqualGUID(riid, &XS_IID_ID3D12Device11))
    {
        xs_device_addref(dev);
        *out = dev;
        return S_OK;
    }
    WARN("Device QI unsupported IID %s\n", debugstr_guid(riid));
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI xs_dev_AddRef(struct xs_device *dev) { return (ULONG)InterlockedIncrement(&dev->hdr.m_RefCount); }
static ULONG WINAPI xs_dev_Release(struct xs_device *dev)
{
    ULONG r = (ULONG)InterlockedDecrement(&dev->hdr.m_RefCount);
    if (!r)
    {
        /* Restore refcount to 1 and call shared cleanup */
        dev->hdr.m_RefCount = 1;
        xs_device_release(dev);
        return 0;
    }
    return r;
}
static HRESULT WINAPI xs_dev_GetPrivateData(struct xs_device *dev, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&dev->priv, g, sz, d); }
static HRESULT WINAPI xs_dev_SetPrivateData(struct xs_device *dev, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&dev->priv, g, sz, d); }
static HRESULT WINAPI xs_dev_SetPrivateDataInterface(struct xs_device *dev, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&dev->priv, g, d); }
static HRESULT WINAPI xs_dev_SetName(struct xs_device *dev, LPCWSTR n) { return S_OK; }
static UINT WINAPI xs_dev_GetNodeCount(struct xs_device *dev) { return 1; }

static HRESULT WINAPI xs_dev_CreateCommandQueue(struct xs_device *dev, const D3D12_COMMAND_QUEUE_DESC *desc, REFIID riid, void **out)
{
    return xs_cmd_queue_create(dev, desc, riid, out);
}
static HRESULT WINAPI xs_dev_CreateCommandAllocator(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE type, REFIID riid, void **out)
{
    return xs_cmd_alloc_create(dev, type, riid, out);
}
static HRESULT WINAPI xs_dev_CreateGraphicsPipelineState(struct xs_device *dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **out)
{
    return xs_pso_create_graphics(dev, desc, riid, out);
}
static HRESULT WINAPI xs_dev_CreateComputePipelineState(struct xs_device *dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **out)
{
    return xs_pso_create_compute(dev, desc, riid, out);
}
static HRESULT WINAPI xs_dev_CreateCommandList(struct xs_device *dev, UINT mask, D3D12_COMMAND_LIST_TYPE type,
        struct xs_cmd_alloc *alloc, struct xs_pso *init_pso, REFIID riid, void **out)
{
    return xs_cmd_list_create(dev, mask, type, alloc, init_pso, riid, out);
}

static HRESULT WINAPI xs_dev_CheckFeatureSupport(struct xs_device *dev, D3D12_FEATURE feature, void *data, UINT size)
{
    if (!data || !size) return E_INVALIDARG;

    switch (feature)
    {
    case D3D12_FEATURE_D3D12_OPTIONS:
        if (size >= sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS))
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS *o = data;
            ID3D12Device2_CheckFeatureSupport(dev->host_dev, feature, data, size);
            o->ResourceBindingTier = D3D12_RESOURCE_BINDING_TIER_3;
            o->ResourceHeapTier = D3D12_RESOURCE_HEAP_TIER_2;
            o->TiledResourcesTier = D3D12_TILED_RESOURCES_TIER_3;
            o->TypedUAVLoadAdditionalFormats = TRUE;
            o->ROVsSupported = TRUE;
            o->ConservativeRasterizationTier = D3D12_CONSERVATIVE_RASTERIZATION_TIER_3;
            o->StandardSwizzle64KBSupported = TRUE;
            o->PSSpecifiedStencilRefSupported = TRUE;
            o->VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation = TRUE;
            return S_OK;
        }
        break;
    case D3D12_FEATURE_ARCHITECTURE:
    case D3D12_FEATURE_ARCHITECTURE1:
        if (size >= sizeof(D3D12_FEATURE_DATA_ARCHITECTURE))
        {
            D3D12_FEATURE_DATA_ARCHITECTURE *a = data;
            a->TileBasedRenderer = FALSE;
            a->UMA = TRUE;
            a->CacheCoherentUMA = TRUE;
            return S_OK;
        }
        break;
    case D3D12_FEATURE_SHADER_MODEL:
        if (size >= sizeof(D3D12_FEATURE_DATA_SHADER_MODEL))
        {
            D3D12_FEATURE_DATA_SHADER_MODEL *sm = data;
            if (sm->HighestShaderModel > 0x67) sm->HighestShaderModel = 0x67;
            return S_OK;
        }
        break;
    case D3D12_FEATURE_D3D12_OPTIONS1:
        if (size >= sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS1))
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS1 *o = data;
            o->WaveOps = TRUE;
            o->WaveLaneCountMin = 32;
            o->WaveLaneCountMax = 64;
            o->TotalLaneCount = 3328;
            o->ExpandedComputeResourceStates = TRUE;
            o->Int64ShaderOps = TRUE;
            return S_OK;
        }
        break;
    case D3D12_FEATURE_D3D12_OPTIONS5:
        if (size >= sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS5))
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 *o = data;
            o->SRVOnlyTiledResourceTier3 = TRUE;
            o->RenderPassesTier = D3D12_RENDER_PASS_TIER_2;
            o->RaytracingTier = D3D12_RAYTRACING_TIER_1_1;
            return S_OK;
        }
        break;
    case D3D12_FEATURE_D3D12_OPTIONS6:
        if (size >= sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS6))
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS6 *o = data;
            memset(o, 0, sizeof(*o));
            o->VariableShadingRateTier = D3D12_VARIABLE_SHADING_RATE_TIER_2;
            o->ShadingRateImageTileSize = 8;
            return S_OK;
        }
        break;
    case D3D12_FEATURE_D3D12_OPTIONS7:
        if (size >= sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS7))
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS7 *o = data;
            o->MeshShaderTier = D3D12_MESH_SHADER_TIER_1;
            o->SamplerFeedbackTier = D3D12_SAMPLER_FEEDBACK_TIER_1_0;
            return S_OK;
        }
        break;
    case D3D12_FEATURE_D3D12_OPTIONS12:
        if (size >= sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS12))
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS12 *o = data;
            memset(o, 0, sizeof(*o));
            o->EnhancedBarriersSupported = TRUE;
            return S_OK;
        }
        break;
    case D3D12_FEATURE_FORMAT_SUPPORT:
        if (size >= sizeof(D3D12_FEATURE_DATA_FORMAT_SUPPORT))
        {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT *fs = data;
            DXGI_FORMAT orig = fs->Format;
            fs->Format = xs_sanitize_format(orig);
            ID3D12Device2_CheckFeatureSupport(dev->host_dev, feature, data, size);
            fs->Format = orig;
            return S_OK;
        }
        break;
    default:
        break;
    }

    if (SUCCEEDED(ID3D12Device2_CheckFeatureSupport(dev->host_dev, feature, data, size)))
        return S_OK;

    memset(data, 0, size);
    return S_OK;
}

static HRESULT WINAPI xs_dev_CreateDescriptorHeap(struct xs_device *dev, const D3D12_DESCRIPTOR_HEAP_DESC *desc, REFIID riid, void **out)
{
    return xs_desc_heap_create(dev, desc, riid, out);
}

static UINT WINAPI xs_dev_GetDescriptorHandleIncrementSize(struct xs_device *dev, D3D12_DESCRIPTOR_HEAP_TYPE type)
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

static HRESULT WINAPI xs_dev_CreateRootSignature(struct xs_device *dev, UINT mask, const void *blob, SIZE_T len, REFIID riid, void **out)
{
    return xs_root_sig_create(dev, mask, blob, len, riid, out);
}

static void WINAPI xs_dev_CreateConstantBufferView(struct xs_device *dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_cbv(dev, desc, dst);
}
static void WINAPI xs_dev_CreateShaderResourceView(struct xs_device *dev, struct xs_resource *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_srv(dev, res, desc, dst);
}
static void WINAPI xs_dev_CreateUnorderedAccessView(struct xs_device *dev, struct xs_resource *res, struct xs_resource *ctr, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_uav(dev, res, ctr, desc, dst);
}
static void WINAPI xs_dev_CreateRenderTargetView(struct xs_device *dev, struct xs_resource *res, const D3D12_RENDER_TARGET_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_rtv(dev, res, desc, dst);
}
static void WINAPI xs_dev_CreateDepthStencilView(struct xs_device *dev, struct xs_resource *res, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_dsv(dev, res, desc, dst);
}
static void WINAPI xs_dev_CreateSampler(struct xs_device *dev, const D3D12_SAMPLER_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_sampler(dev, desc, dst);
}
static void WINAPI xs_dev_CopyDescriptors(struct xs_device *dev, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE *ds, const UINT *dsz,
        UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE *ss, const UINT *ssz, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    xs_desc_copy(dev, nd, ds, dsz, ns, ss, ssz, type);
}
static void WINAPI xs_dev_CopyDescriptorsSimple(struct xs_device *dev, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dst,
        D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    xs_desc_copy_simple(dev, count, dst, src, type);
}

C_ASSERT(sizeof(D3D12_RESOURCE_DESC) == 56);
C_ASSERT(sizeof(D3D12_RESOURCE_DESC1) == 64);
C_ASSERT(sizeof(D3D12_PACKED_MIP_INFO) == 12);
C_ASSERT(sizeof(D3D12_TILE_SHAPE) == 12);
C_ASSERT(sizeof(D3D12_SUBRESOURCE_TILING) == 12);

static bool xs_format_element_info(UINT32 fmt, UINT64 *bpe_out, UINT64 *block_out)
{
    if (fmt >= 1 && fmt <= 4) { *bpe_out = 16; *block_out = 1; return true; }
    if (fmt >= 5 && fmt <= 8) { *bpe_out = 12; *block_out = 1; return true; }
    if (fmt >= 9 && fmt <= 22) { *bpe_out = 8; *block_out = 1; return true; }
    if ((fmt >= 23 && fmt <= 47) || fmt == 67 || (fmt >= 87 && fmt <= 93)
            || fmt == 116 || fmt == 117 || fmt == 189 || fmt == 191)
    {
        *bpe_out = 4; *block_out = 1; return true;
    }
    if (fmt >= 118 && fmt <= 120) { *bpe_out = 3; *block_out = 1; return true; }
    if ((fmt >= 48 && fmt <= 59) || fmt == 68 || fmt == 69 || fmt == 85 || fmt == 86 || fmt == 115)
    {
        *bpe_out = 2; *block_out = 1; return true;
    }
    if ((fmt >= 60 && fmt <= 65) || fmt == 190) { *bpe_out = 1; *block_out = 1; return true; }
    if ((fmt >= 70 && fmt <= 72) || (fmt >= 79 && fmt <= 81)) { *bpe_out = 8; *block_out = 4; return true; }
    if ((fmt >= 73 && fmt <= 78) || (fmt >= 82 && fmt <= 84) || (fmt >= 94 && fmt <= 99))
    {
        *bpe_out = 16; *block_out = 4; return true;
    }
    return false;
}

static bool xs_checked_align_up_u64(UINT64 value, UINT64 align, UINT64 *out)
{
    UINT64 rem;
    if (!align) return false;
    rem = value % align;
    if (!rem) { *out = value; return true; }
    if (value > UINT64_MAX - (align - rem)) return false;
    *out = value + (align - rem);
    return true;
}

static bool xs_resource_footprint(const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_ALLOCATION_INFO *out)
{
    const UINT64 kib_64 = 65536ull;
    const UINT64 mib_4 = 4ull << 20;
    UINT64 bytes, minimum, align, aligned_size;

    if (!desc) return false;

    if (desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        void *comp = NULL;
        if (SUCCEEDED(XGCreateTextureComputer(desc, &comp)) && comp)
        {
            void *const *vt = *(void *const *const *)comp;
            UINT64 lay_size = ((UINT64 (__cdecl *)(void *))vt[3])(comp);
            UINT64 lay_align = ((UINT64 (__cdecl *)(void *))vt[4])(comp);
            ((ULONG (__cdecl *)(void *))vt[1])(comp);

            align = (desc->Alignment > lay_align) ? desc->Alignment : lay_align;
            if (!align || (align & (align - 1)) != 0)
                return false;
            if (!xs_checked_align_up_u64(lay_size, align, &aligned_size))
                return false;
            out->SizeInBytes = aligned_size;
            out->Alignment = align;
            return true;
        }
    }

    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        bytes = desc->Width;
    }
    else
    {
        UINT64 bpe, block, depth, slices, height, samples, chain = 0;
        UINT32 mips, m;

        if (!xs_format_element_info((UINT32)desc->Format, &bpe, &block))
            return false;

        if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        {
            depth = desc->DepthOrArraySize;
            slices = 1;
        }
        else
        {
            depth = 1;
            slices = desc->DepthOrArraySize;
        }
        height = desc->Height;
        samples = desc->SampleDesc.Count ? desc->SampleDesc.Count : 1u;

        if (desc->MipLevels)
        {
            mips = desc->MipLevels;
        }
        else
        {
            UINT64 mx = desc->Width;
            if (height > mx) mx = height;
            if (depth > mx) mx = depth;
            if (!mx) mx = 1;
            mips = 1;
            while (mx > 1 && mips < 64) { mx >>= 1; mips++; }
        }
        if (mips > 64) mips = 64;

        for (m = 0; m < mips; ++m)
        {
            UINT64 w = (desc->Width >> m);
            UINT64 h = (height >> m);
            UINT64 d = (depth >> m);
            UINT64 bw, bh, mip_bytes;
            if (!w) w = 1;
            if (!h) h = 1;
            if (!d) d = 1;
            bw = (w + block - 1) / block;
            bh = (h + block - 1) / block;
            if (bw > UINT64_MAX / bh) return false;
            mip_bytes = bw * bh;
            if (mip_bytes > UINT64_MAX / d) return false;
            mip_bytes *= d;
            if (mip_bytes > UINT64_MAX / bpe) return false;
            mip_bytes *= bpe;
            if (chain > UINT64_MAX - mip_bytes) return false;
            chain += mip_bytes;
        }
        if (!slices || chain > UINT64_MAX / slices) return false;
        chain *= slices;
        if (chain > UINT64_MAX / samples) return false;
        bytes = chain * samples;
    }

    if (!bytes) return false;

    minimum = (desc->SampleDesc.Count > 1) ? mib_4 : kib_64;
    align = (desc->Alignment > minimum) ? desc->Alignment : minimum;
    if (!align || (align & (align - 1)) != 0)
        return false;
    if (!xs_checked_align_up_u64(bytes, kib_64, &aligned_size))
        return false;

    out->SizeInBytes = aligned_size;
    out->Alignment = align;
    return true;
}

static D3D12_RESOURCE_ALLOCATION_INFO xs_place_resource_descs(UINT num, const D3D12_RESOURCE_DESC *descs,
        D3D12_RESOURCE_ALLOCATION_INFO1 *info1)
{
    D3D12_RESOURCE_ALLOCATION_INFO total = { 0, 65536 };
    UINT i;

    if (!num || !descs)
        return total;

    for (i = 0; i < num; ++i)
    {
        D3D12_RESOURCE_ALLOCATION_INFO one;
        UINT64 offset;

        if (!xs_resource_footprint(&descs[i], &one)
                || !xs_checked_align_up_u64(total.SizeInBytes, one.Alignment, &offset)
                || offset > UINT64_MAX - one.SizeInBytes)
        {
            WARN("No Scarlett footprint for desc[%u] dim=%u %I64ux%ux%u mips=%u fmt=%u layout=%#x align=%#I64x flags=%#x\n",
                    i, descs[i].Dimension, descs[i].Width, descs[i].Height, descs[i].DepthOrArraySize,
                    descs[i].MipLevels, descs[i].Format, descs[i].Layout, descs[i].Alignment, descs[i].Flags);
            if (info1)
            {
                info1[i].Offset = UINT64_MAX;
                info1[i].Alignment = 0;
                info1[i].SizeInBytes = UINT64_MAX;
            }
            total.SizeInBytes = UINT64_MAX;
            total.Alignment = 0;
            return total;
        }

        if (info1)
        {
            info1[i].Offset = offset;
            info1[i].Alignment = one.Alignment;
            info1[i].SizeInBytes = one.SizeInBytes;
        }
        total.SizeInBytes = offset + one.SizeInBytes;
        if (one.Alignment > total.Alignment)
            total.Alignment = one.Alignment;
    }

    return total;
}

/* Struct returns > 8B -> Xbox Monolithic C ABI (RCX = &ret, RDX = dev, R8 = arg1, R9 = arg2) */
static D3D12_RESOURCE_ALLOCATION_INFO WINAPI xs_dev_GetResourceAllocationInfo(struct xs_device *dev,
        UINT mask, UINT num, const D3D12_RESOURCE_DESC *descs)
{
    return xs_place_resource_descs(num, descs, NULL);
}

static D3D12_HEAP_PROPERTIES WINAPI xs_dev_GetCustomHeapProperties(struct xs_device *dev,
        UINT mask, D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES p;
    p.Type = D3D12_HEAP_TYPE_CUSTOM;
    p.CreationNodeMask = mask ? mask : 1;
    p.VisibleNodeMask = mask ? mask : 1;
    p.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    if (type == D3D12_HEAP_TYPE_READBACK)
        p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    else if (type == D3D12_HEAP_TYPE_UPLOAD)
        p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
    else
        p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
    return p;
}

static HRESULT WINAPI xs_dev_CreateCommittedResource(struct xs_device *dev, const D3D12_HEAP_PROPERTIES *hp,
        D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st,
        const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    return xs_resource_create_committed(dev, hp, hf, desc, st, cv, riid, out);
}
static HRESULT WINAPI xs_dev_CreateHeap(struct xs_device *dev, const D3D12_HEAP_DESC *desc, REFIID riid, void **out)
{
    return xs_heap_create(dev, desc, riid, out);
}
static HRESULT WINAPI xs_dev_CreatePlacedResource(struct xs_device *dev, struct xs_heap *heap, UINT64 off,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    return xs_resource_create_placed(dev, heap, off, desc, st, cv, riid, out);
}
static HRESULT WINAPI xs_dev_CreateReservedResource(struct xs_device *dev, const D3D12_RESOURCE_DESC *desc,
        D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1 };
    return xs_resource_create_committed(dev, &hp, D3D12_HEAP_FLAG_NONE, desc, st, cv, riid, out);
}
static HRESULT WINAPI xs_dev_CreateSharedHandle(struct xs_device *dev, void *obj, const SECURITY_ATTRIBUTES *sa, DWORD acc, LPCWSTR name, HANDLE *out) { if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI xs_dev_OpenSharedHandle(struct xs_device *dev, HANDLE h, REFIID riid, void **out) { if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI xs_dev_OpenSharedHandleByName(struct xs_device *dev, LPCWSTR name, DWORD acc, HANDLE *out) { if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI xs_dev_MakeResident(struct xs_device *dev, UINT n, void *const *objs) { return S_OK; }
static HRESULT WINAPI xs_dev_Evict(struct xs_device *dev, UINT n, void *const *objs) { return S_OK; }
static HRESULT WINAPI xs_dev_CreateFence(struct xs_device *dev, UINT64 val, D3D12_FENCE_FLAGS fl, REFIID riid, void **out)
{
    return xs_fence_create(dev, val, fl, riid, out);
}
static HRESULT WINAPI xs_dev_GetDeviceRemovedReason(struct xs_device *dev)
{
    HRESULT hr = dev->host_dev ? ID3D12Device2_GetDeviceRemovedReason(dev->host_dev) : S_OK;
    if (FAILED(hr)) xs_device_poison_fences_on_removal(dev);
    return hr;
}
static void WINAPI xs_dev_GetCopyableFootprints(struct xs_device *dev, const D3D12_RESOURCE_DESC *desc,
        UINT first, UINT num, UINT64 base_off, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts,
        UINT *num_rows, UINT64 *row_sizes, UINT64 *total_bytes)
{
    D3D12_RESOURCE_DESC clean;
    if (!desc) return;
    xs_sanitize_resource_desc(desc, &clean, NULL, NULL);
    ID3D12Device2_GetCopyableFootprints(dev->host_dev, &clean, first, num, base_off, layouts, num_rows, row_sizes, total_bytes);
}
static HRESULT WINAPI xs_dev_CreateQueryHeap(struct xs_device *dev, const D3D12_QUERY_HEAP_DESC *desc, REFIID riid, void **out)
{
    return xs_query_heap_create(dev, desc, riid, out);
}
static HRESULT WINAPI xs_dev_SetStablePowerState(struct xs_device *dev, BOOL enable) { return S_OK; }
static HRESULT WINAPI xs_dev_CreateCommandSignature(struct xs_device *dev, const D3D12_COMMAND_SIGNATURE_DESC *desc,
        struct xs_root_sig *rs, REFIID riid, void **out)
{
    return xs_cmd_sig_create(dev, desc, rs, riid, out);
}
static void WINAPI xs_dev_GetResourceTiling(struct xs_device *dev, struct xs_resource *res, UINT *num_tiles,
        D3D12_PACKED_MIP_INFO *packed, D3D12_TILE_SHAPE *shape, UINT *num_sub, UINT first_sub, D3D12_SUBRESOURCE_TILING *sub)
{
    if (res && res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        void *comp = NULL;
        if (SUCCEEDED(XGCreateTextureComputer(&res->desc, &comp)) && comp)
        {
            void *const *vt = *(void *const *const *)comp;
            HRESULT hr = ((HRESULT (__cdecl *)(void *, UINT *, D3D12_PACKED_MIP_INFO *, D3D12_TILE_SHAPE *,
                    UINT *, UINT, D3D12_SUBRESOURCE_TILING *))vt[10])(comp, num_tiles, packed, shape,
                    num_sub, first_sub, sub);
            ((ULONG (__cdecl *)(void *))vt[1])(comp);
            if (SUCCEEDED(hr))
                return;
        }
    }
    if (res && res->host_res)
        ID3D12Device2_GetResourceTiling(dev->host_dev, res->host_res, num_tiles, packed, shape, num_sub, first_sub, sub);
    else
    {
        if (num_tiles) *num_tiles = 0;
        if (packed) memset(packed, 0, sizeof(*packed));
        if (shape) memset(shape, 0, sizeof(*shape));
        if (num_sub) *num_sub = 0;
    }
}
/* 8-byte struct return -> direct RAX in Xbox Monolithic C ABI */
static LUID WINAPI xs_dev_GetAdapterLuid(struct xs_device *dev)
{
    return ID3D12Device2_GetAdapterLuid(dev->host_dev);
}

/* [44..82] Xbox-specific ID3D12Device methods */
static HRESULT WINAPI xs_dev_CreatePlacedResourceX(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    return xs_resource_create_placed_x(dev, va, desc, st, cv, riid, out);
}
static HRESULT WINAPI xs_dev_CreateComponentPlacedResourceX(struct xs_device *dev, const UINT64 *addrs,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    return xs_resource_create_placed_x(dev, addrs ? addrs[0] : 0, desc, st, cv, riid, out);
}
static void WINAPI xs_dev_CreatePlacedShaderResourceViewX(struct xs_device *dev, struct xs_resource *res,
        const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_placed_srv_x(dev, res, desc, dst);
}
static void WINAPI xs_dev_CreatePlacedUnorderedAccessViewX(struct xs_device *dev, struct xs_resource *res,
        const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_placed_uav_x(dev, res, desc, dst);
}
static HRESULT WINAPI xs_dev_CreateCommandQueueX(struct xs_device *dev, const D3D12XBOX_COMMAND_QUEUE_DESC *xdesc,
        REFIID riid, void **out)
{
    D3D12_COMMAND_QUEUE_DESC d = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0 };
    if (xdesc)
    {
        d.Type = xdesc->Type;
        d.Flags = xdesc->Flags;
    }
    return xs_cmd_queue_create(dev, &d, riid, out);
}
static UINT64 WINAPI xs_dev_SetDriverHintX(struct xs_device *dev, UINT64 feature, UINT64 val) { return 0; }
static void WINAPI xs_dev_SetHangCallbacksX(struct xs_device *dev, void *a, void *b, void *c) {}
static void WINAPI xs_dev_ReportGpuHangX(struct xs_device *dev, UINT flags) { WARN("ReportGpuHangX(%#x)\n", flags); }
static void WINAPI xs_dev_SetDebugFlagsX(struct xs_device *dev, UINT flags) { dev->debug_flags = flags; }
static UINT WINAPI xs_dev_GetDebugFlagsX(struct xs_device *dev) { return dev->debug_flags; }
static void WINAPI xs_dev_SetDebugCallbackX(struct xs_device *dev, void *cb, void *ctx) {}
static HRESULT WINAPI xs_dev_CreateDerivedGraphicsPipelineStateX(struct xs_device *dev, struct xs_pso *src,
        UINT num, const void *descs, REFIID riid, void **out)
{
    if (!src) return E_INVALIDARG;
    return xs_pso_create_graphics(dev, &src->gfx_desc, riid, out);
}
static HRESULT WINAPI xs_dev_SerializeGraphicsPipelineStateX(struct xs_device *dev, struct xs_pso *pso, UINT fl, void *out) { return E_NOTIMPL; }
static HRESULT WINAPI xs_dev_DeserializeGraphicsPipelineStateX(struct xs_device *dev, const void *d, REFIID riid, void **out)
{
    if (out) *out = NULL;
    return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
}
static void WINAPI xs_dev_EnableManualGraphicsTLBInvalidationX(struct xs_device *dev, BOOL en) {}
static HRESULT WINAPI xs_dev_GetDefaultMSAAParametersX(struct xs_device *dev, const DXGI_SAMPLE_DESC *sd, void *loc, void *pri, void *par)
{
    if (loc) memset(loc, 0, 16);
    if (pri) memset(pri, 0, 16);
    if (par) memset(par, 0, 16);
    return S_OK;
}
static HRESULT WINAPI xs_dev_CreateGraphicsPipelineStateX(struct xs_device *dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *base,
        UINT num_ext, const void *ext, REFIID riid, void **out)
{
    return xs_pso_create_graphics(dev, base, riid, out);
}
static void WINAPI xs_dev_CreateSamplerX(struct xs_device *dev, const D3D12XBOX_SAMPLER_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_sampler_x(dev, desc, dst);
}
static HRESULT WINAPI xs_dev_CreateComputePipelineStateX(struct xs_device *dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC *base,
        UINT num_ext, const void *ext, REFIID riid, void **out)
{
    return xs_pso_create_compute(dev, base, riid, out);
}
static HRESULT WINAPI xs_dev_CreateDerivedComputePipelineStateX(struct xs_device *dev, struct xs_pso *src,
        UINT num, const void *descs, REFIID riid, void **out)
{
    if (!src) return E_INVALIDARG;
    return xs_pso_create_compute(dev, &src->cmp_desc, riid, out);
}
static UINT32 WINAPI xs_dev_RegisterCustomFenceLocationX(struct xs_device *dev, UINT64 va, LPCWSTR name) { return 1; }
static void WINAPI xs_dev_UnregisterCustomFenceLocationX(struct xs_device *dev, UINT32 handle) {}
static HRESULT WINAPI xs_dev_SerializeComputePipelineStateX(struct xs_device *dev, struct xs_pso *pso, UINT fl, void *out) { return E_NOTIMPL; }
static HRESULT WINAPI xs_dev_DeserializeComputePipelineStateX(struct xs_device *dev, const void *d, REFIID riid, void **out)
{
    if (out) *out = NULL;
    return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
}
static void WINAPI xs_dev_GetGpuHardwareConfigurationX(struct xs_device *dev, D3D12XBOX_GPU_HARDWARE_CONFIGURATION *cfg)
{
    if (cfg) *cfg = dev->hardware_config;
}
static HRESULT WINAPI xs_dev_SetDebugErrorFilterX(struct xs_device *dev, UINT id, UINT fl) { return S_OK; }
static void WINAPI xs_dev_CreatePlacedRawShaderResourceViewX(struct xs_device *dev, const D3D12_RESOURCE_DESC *rdesc,
        const D3D12XBOX_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_placed_raw_srv_x(dev, rdesc, desc, dst);
}
static void WINAPI xs_dev_CreatePlacedRawUnorderedAccessViewX(struct xs_device *dev, const D3D12_RESOURCE_DESC *rdesc,
        const D3D12XBOX_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_placed_raw_uav_x(dev, rdesc, desc, dst);
}
static HRESULT WINAPI xs_dev_SetGpuMemoryPriorityX(struct xs_device *dev, UINT pri) { return S_OK; }
static HRESULT WINAPI xs_dev_CreateCommandListX(struct xs_device *dev, const D3D12XBOX_COMMAND_LIST_DESC *xdesc,
        struct xs_cmd_alloc *alloc, struct xs_pso *init_pso, REFIID riid, void **out)
{
    return xs_cmd_list_create(dev, xdesc ? xdesc->NodeMask : 0,
            xdesc ? xdesc->Type : D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, init_pso, riid, out);
}
static HRESULT WINAPI xs_dev_RegisterPagePoolX(struct xs_device *dev, UINT64 addr, UINT pages, HANDLE *out)
{
    if (out) *out = (HANDLE)(uintptr_t)(addr ? addr : 0x504f4f4cu);
    return S_OK;
}
static HRESULT WINAPI xs_dev_UnregisterPagePoolX(struct xs_device *dev, HANDLE h) { return S_OK; }
static HRESULT WINAPI xs_dev_CreateCommittedResourceX(struct xs_device *dev, const D3D12_HEAP_PROPERTIES *hp,
        D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st,
        const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    return xs_resource_create_committed(dev, hp, hf, desc, st, cv, riid, out);
}
static HRESULT WINAPI xs_dev_CreateComponentPlacedResourceX1(struct xs_device *dev, const UINT64 *addrs,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    return xs_resource_create_placed_x(dev, addrs ? addrs[0] : 0, desc, st, cv, riid, out);
}

/* [78..81] Frame event pacing. PeriodInIntervals describes the queued frame
 * pipeline. The presentation interval is already given in microseconds. */
static HRESULT WINAPI xs_dev_SetFrameIntervalX(struct xs_device *dev, void *output, UINT length_us, UINT period, UINT flags)
{
    const char *option = XS_GETENV("XS_FRAME_INTERVAL_US");

    TRACE("SetFrameIntervalX(length_us=%u, period=%u, flags=%#x)\n", length_us, period, flags);
    if (!length_us) length_us = 16667;
    if (option && *option >= '0' && *option <= '9')
    {
        char *end;
        unsigned long value = strtoul(option, &end, 10);

        if (!*end && value >= 1000 && value <= 1000000)
        {
            TRACE("Using %lu us frame cadence in place of %u us.\n", value, length_us);
            length_us = value;
        }
    }
    AcquireSRWLockExclusive(&dev->frame_lock);
    if (dev->frame_interval_us != length_us)
    {
        dev->frame_interval_us = length_us;
        memset(dev->frame_event_qpc, 0, sizeof(dev->frame_event_qpc));
    }
    ReleaseSRWLockExclusive(&dev->frame_lock);
    return S_OK;
}
static HRESULT WINAPI xs_dev_ScheduleFrameEventX(struct xs_device *dev, UINT type, UINT offset_us, void *list, UINT flags)
{
    return S_OK;
}
static HRESULT WINAPI xs_dev_WaitFrameEventX(struct xs_device *dev, UINT type, UINT timeout_ms, void *list, UINT flags, UINT64 *token)
{
    const UINT origin = 0, process_token_on_timeout = 2;
    UINT64 wait_ms = 0, frame_token = 0;
    LONGLONG event, interval;
    LARGE_INTEGER now;
    HRESULT hr = S_OK;

    if (type >= ARRAY_SIZE(dev->frame_event_qpc)) return E_INVALIDARG;
    AcquireSRWLockExclusive(&dev->frame_lock);
    if (dev->qpc_freq.QuadPart && QueryPerformanceCounter(&now))
    {
        interval = dev->frame_interval_us * dev->qpc_freq.QuadPart / 1000000;
        /* A late wait can consume the event immediately. Keep deadlines per
         * event so polling origin does not restart the display-flip interval. */
        event = max(now.QuadPart, dev->frame_event_qpc[type] + interval);
        wait_ms = ((event - now.QuadPart) * 1000 + dev->qpc_freq.QuadPart - 1) / dev->qpc_freq.QuadPart;
        if (timeout_ms != INFINITE && wait_ms > timeout_ms)
        {
            hr = S_FALSE;
            wait_ms = timeout_ms;
        }
        else dev->frame_event_qpc[type] = event;
    }
    if (type == origin && (hr == S_OK || (flags & process_token_on_timeout)))
        frame_token = ++dev->frame_token_counter;
    ReleaseSRWLockExclusive(&dev->frame_lock);

    if (wait_ms) Sleep(min(wait_ms, (UINT64)INFINITE - 1));
    if (token && frame_token) *token = frame_token;
    return hr;
}
static HRESULT WINAPI xs_dev_GetFrameStatisticsX(struct xs_device *dev, UINT64 token, UINT types, UINT *count, void *stats)
{
    if (count) *count = 0;
    return S_OK;
}
static HRESULT WINAPI xs_dev_CreateCounterSetX(struct xs_device *dev, const void *desc, REFIID riid, void **out)
{
    if (out) *out = NULL;
    return E_NOTIMPL;
}

/* [83..138] ID3D12Device1..11 (shifted +39 vs PC!) */
static HRESULT WINAPI xs_dev_CreatePipelineLibrary(struct xs_device *dev, const void *b, SIZE_T sz, REFIID riid, void **out) { if (out) *out = NULL; return D3D12_ERROR_DRIVER_VERSION_MISMATCH; }
static HRESULT WINAPI xs_dev_SetEventOnMultipleFenceCompletion(struct xs_device *dev, struct xs_fence *const *fences,
        const UINT64 *vals, UINT num, D3D12_MULTIPLE_FENCE_WAIT_FLAGS flags, HANDLE ev)
{
    ID3D12Fence *local[16], **host = local;
    HRESULT hr = E_INVALIDARG;
    UINT i;

    if (!num || !fences || !vals || (flags & ~D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY))
        return E_INVALIDARG;
    if (num == 1 && fences[0])
        return xs_fence_SetEventOnCompletion(fences[0], vals[0], ev);
    if (num > ARRAY_SIZE(local) && !(host = malloc(num * sizeof(*host))))
        return E_OUTOFMEMORY;
    for (i = 0; i < num; ++i)
    {
        if (!fences[i] || !fences[i]->host_fence) goto done;
        host[i] = fences[i]->published_fence ? fences[i]->published_fence : fences[i]->host_fence;
    }
    if (ReadAcquire(&dev->sched_held)) xs_device_flush_deferred(dev);
    hr = ID3D12Device2_SetEventOnMultipleFenceCompletion(dev->host_dev, host, vals, num, flags, ev);
done:
    if (host != local) free(host);
    return hr;
}
static HRESULT WINAPI xs_dev_SetResidencyPriority(struct xs_device *dev, UINT n, void *const *o, const UINT *p) { return S_OK; }
static HRESULT WINAPI xs_dev_CreatePipelineState(struct xs_device *dev, const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID riid, void **out)
{
    return xs_pso_create_stream(dev, desc, riid, out);
}
static HRESULT WINAPI xs_dev_OpenExistingHeapFromAddress(struct xs_device *dev, const void *addr, REFIID riid, void **out)
{
    D3D12_HEAP_DESC hd = {0};
    struct xs_heap *h = NULL;
    HRESULT hr;
    hd.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
    hr = xs_heap_create(dev, &hd, riid, (void **)&h);
    if (SUCCEEDED(hr) && h)
    {
        h->cpu_base = (void *)addr;
        h->gpu_va = (UINT64)(uintptr_t)addr;
        h->owns_cpu_mem = false;
        if (out) *out = h;
    }
    return hr;
}
static HRESULT WINAPI xs_dev_OpenExistingHeapFromFileMapping(struct xs_device *dev, HANDLE fm, REFIID riid, void **out) { if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI xs_dev_EnqueueMakeResident(struct xs_device *dev, UINT fl, UINT n, void *const *o, struct xs_fence *f, UINT64 val)
{
    if (f) xs_fence_Signal(f, val);
    return S_OK;
}
static HRESULT WINAPI xs_dev_CreateCommandList1(struct xs_device *dev, UINT mask, D3D12_COMMAND_LIST_TYPE type, UINT fl, REFIID riid, void **out)
{
    return xs_cmd_list_create(dev, mask, type, NULL, NULL, riid, out);
}
static HRESULT WINAPI xs_dev_CreateProtectedResourceSession(struct xs_device *dev, const void *d, REFIID riid, void **out) { if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI xs_dev_CreateCommittedResource1(struct xs_device *dev, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS hf,
        const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, void *ps, REFIID riid, void **out)
{
    return xs_resource_create_committed(dev, hp, hf, desc, st, cv, riid, out);
}
static HRESULT WINAPI xs_dev_CreateHeap1(struct xs_device *dev, const D3D12_HEAP_DESC *desc, void *ps, REFIID riid, void **out)
{
    return xs_heap_create(dev, desc, riid, out);
}
static HRESULT WINAPI xs_dev_CreateReservedResource1(struct xs_device *dev, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st,
        const D3D12_CLEAR_VALUE *cv, void *ps, REFIID riid, void **out)
{
    return xs_dev_CreateReservedResource(dev, desc, st, cv, riid, out);
}
static D3D12_RESOURCE_ALLOCATION_INFO WINAPI xs_dev_GetResourceAllocationInfo1(struct xs_device *dev,
        UINT mask, UINT num, const D3D12_RESOURCE_DESC *descs, D3D12_RESOURCE_ALLOCATION_INFO1 *info1)
{
    return xs_place_resource_descs(num, descs, info1);
}
static HRESULT WINAPI xs_dev_CreateLifetimeTracker(struct xs_device *dev, void *owner, REFIID riid, void **out) { if (out) *out = NULL; return E_NOTIMPL; }
static void WINAPI xs_dev_RemoveDevice(struct xs_device *dev) {}
static HRESULT WINAPI xs_dev_EnumerateMetaCommands(struct xs_device *dev, UINT *n, void *d) { if (n) *n = 0; return S_OK; }
static HRESULT WINAPI xs_dev_EnumerateMetaCommandParameters(struct xs_device *dev, REFGUID id, UINT st, UINT *tot, UINT *cnt, void *d) { if (cnt) *cnt = 0; return S_OK; }
static HRESULT WINAPI xs_dev_CreateMetaCommand(struct xs_device *dev, REFGUID id, UINT mask, const void *d, SIZE_T sz, REFIID riid, void **out) { if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI xs_dev_CreateStateObject(struct xs_device *dev, const void *desc, REFIID riid, void **out) { return xs_state_obj_create(dev, riid, out); }
static void WINAPI xs_dev_GetRaytracingASPrebuildInfo(struct xs_device *dev, const void *desc, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *info)
{
    ID3D12Device5 *host;

    if (info && xs_hw_rt_requested())
    {
        memset(info, 0, sizeof(*info));
        if (desc && SUCCEEDED(ID3D12Device2_QueryInterface(dev->host_dev, &IID_ID3D12Device5, (void **)&host)))
        {
            ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(host, desc, info);
            ID3D12Device5_Release(host);
        }
        return;
    }
    if (info)
    {
        info->ResultDataMaxSizeInBytes = 65536;
        info->ScratchDataSizeInBytes = 65536;
        info->UpdateScratchDataSizeInBytes = 65536;
    }
}
static UINT WINAPI xs_dev_CheckDriverMatchingIdentifier(struct xs_device *dev, UINT t, const void *id) { return 0; }
static HRESULT WINAPI xs_dev_StoreDXRUnused(struct xs_device *dev, const void *a, void *b) { return S_OK; }
static HRESULT WINAPI xs_dev_SetBackgroundProcessingMode(struct xs_device *dev, UINT m, UINT a, HANDLE e, BOOL *f) { if (f) *f = FALSE; return S_OK; }
static HRESULT WINAPI xs_dev_AddToStateObject(struct xs_device *dev, const void *add, void *base, REFIID riid, void **out) { return xs_state_obj_create(dev, riid, out); }
static HRESULT WINAPI xs_dev_CreateProtectedResourceSession1(struct xs_device *dev, const void *d, REFIID riid, void **out) { if (out) *out = NULL; return E_NOTIMPL; }

static D3D12_RESOURCE_ALLOCATION_INFO WINAPI xs_dev_GetResourceAllocationInfo2(struct xs_device *dev,
        UINT mask, UINT num, const D3D12_RESOURCE_DESC1 *descs, D3D12_RESOURCE_ALLOCATION_INFO1 *info1)
{
    D3D12_RESOURCE_DESC *plain;
    D3D12_RESOURCE_ALLOCATION_INFO total = { 0, 65536 };
    UINT i;

    if (!num || !descs)
        return total;

    plain = HeapAlloc(GetProcessHeap(), 0, num * sizeof(*plain));
    if (!plain)
    {
        total.SizeInBytes = UINT64_MAX;
        total.Alignment = 0;
        return total;
    }
    for (i = 0; i < num; ++i)
        memcpy(&plain[i], &descs[i], sizeof(plain[i]));
    total = xs_place_resource_descs(num, plain, info1);
    HeapFree(GetProcessHeap(), 0, plain);
    return total;
}
static HRESULT WINAPI xs_dev_CreateCommittedResource2(struct xs_device *dev, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS hf,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, void *ps, REFIID riid, void **out)
{
    D3D12_RESOURCE_DESC d0;
    if (!desc) return E_INVALIDARG;
    memcpy(&d0, desc, sizeof(d0));
    return xs_resource_create_committed(dev, hp, hf, &d0, st, cv, riid, out);
}
static HRESULT WINAPI xs_dev_CreatePlacedResource1(struct xs_device *dev, struct xs_heap *heap, UINT64 off,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    D3D12_RESOURCE_DESC d0;
    if (!desc) return E_INVALIDARG;
    memcpy(&d0, desc, sizeof(d0));
    return xs_resource_create_placed(dev, heap, off, &d0, st, cv, riid, out);
}
static void WINAPI xs_dev_CreateSamplerFeedbackUAV(struct xs_device *dev, void *a, void *b, const void *c, D3D12_CPU_DESCRIPTOR_HANDLE dst) {}
static void WINAPI xs_dev_GetCopyableFootprints1(struct xs_device *dev, const D3D12_RESOURCE_DESC1 *desc,
        UINT first, UINT num, UINT64 base_off, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts,
        UINT *num_rows, UINT64 *row_sizes, UINT64 *total_bytes)
{
    D3D12_RESOURCE_DESC d0;
    if (!desc) return;
    memcpy(&d0, desc, sizeof(d0));
    xs_dev_GetCopyableFootprints(dev, &d0, first, num, base_off, layouts, num_rows, row_sizes, total_bytes);
}
static void WINAPI xs_dev_CreateMinMipSRVX(struct xs_device *dev, struct xs_resource *t, const D3D12_RESOURCE_DESC *td,
        struct xs_resource *mm, const D3D12_SHADER_RESOURCE_VIEW_DESC *d, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_srv(dev, t, d, dst);
}
static HRESULT WINAPI xs_dev_SerializeStateObjectX(struct xs_device *dev, void *so, UINT fl, void **out) { return xs_blob_create(0, NULL, out); }
static HRESULT WINAPI xs_dev_DeserializeStateObjectX(struct xs_device *dev, const void *d, UINT sz, void *rs, UINT fl, REFIID riid, void **out) { return xs_state_obj_create(dev, riid, out); }
static void WINAPI xs_dev_GetRaytracingASPrebuildInfoX(struct xs_device *dev, const void *in, const void *opt, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *info)
{
    xs_dev_GetRaytracingASPrebuildInfo(dev, in, info);
}
static UINT WINAPI xs_dev_GetSRVPRTLODIndexX(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE d) { return 0; }
static void WINAPI xs_dev_SetSRVPRTLODIndexX(struct xs_device *dev, D3D12_CPU_DESCRIPTOR_HANDLE d, UINT idx) {}
static HRESULT WINAPI xs_dev_AddBlobToGpuHangDumpX(struct xs_device *dev, UINT64 a, UINT sz, UINT64 m) { return S_OK; }
static HRESULT WINAPI xs_dev_RegisterPagePool2X(struct xs_device *dev, UINT64 a, UINT p, UINT fl, HANDLE *out) { return xs_dev_RegisterPagePoolX(dev, a, p, out); }
static void WINAPI xs_dev_SetShaderRecompileCallbackX(struct xs_device *dev, void *cb) {}
static void WINAPI xs_dev_SetCompileTimeShaderPdbPathX(struct xs_device *dev, const WCHAR *p) {}
static HRESULT WINAPI xs_dev_XboxReserved1(struct xs_device *dev, UINT64 a) { return S_OK; }
static HRESULT WINAPI xs_dev_CreateCommandQueue1(struct xs_device *dev, const D3D12_COMMAND_QUEUE_DESC *d, REFIID cid, REFIID riid, void **out) { return xs_cmd_queue_create(dev, d, riid, out); }
static HRESULT WINAPI xs_dev_CreateShaderCacheSession(struct xs_device *dev, const void *d, REFIID riid, void **out) { if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI xs_dev_ShaderCacheControl(struct xs_device *dev, UINT k, UINT c) { return S_OK; }

D3D12_RESOURCE_STATES xs_barrier_layout_to_state(D3D12_BARRIER_LAYOUT lay)
{
    switch (lay)
    {
    case D3D12_BARRIER_LAYOUT_RENDER_TARGET: return D3D12_RESOURCE_STATE_RENDER_TARGET;
    case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
    case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ: return D3D12_RESOURCE_STATE_DEPTH_READ;
    case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE: return D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    case D3D12_BARRIER_LAYOUT_COPY_SOURCE: return D3D12_RESOURCE_STATE_COPY_SOURCE;
    case D3D12_BARRIER_LAYOUT_COPY_DEST: return D3D12_RESOURCE_STATE_COPY_DEST;
    default: return D3D12_RESOURCE_STATE_COMMON;
    }
}

static HRESULT WINAPI xs_dev_CreateCommittedResource3(struct xs_device *dev, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS hf,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE *cv, void *ps,
        UINT32 nc, DXGI_FORMAT *cf, REFIID riid, void **out)
{
    D3D12_RESOURCE_DESC d0;
    if (!desc) return E_INVALIDARG;
    memcpy(&d0, desc, sizeof(d0));
    return xs_resource_create_committed(dev, hp, hf, &d0, xs_barrier_layout_to_state(lay), cv, riid, out);
}
static HRESULT WINAPI xs_dev_CreatePlacedResource2(struct xs_device *dev, struct xs_heap *heap, UINT64 off,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE *cv,
        UINT32 nc, DXGI_FORMAT *cf, REFIID riid, void **out)
{
    D3D12_RESOURCE_DESC d0;
    if (!desc) return E_INVALIDARG;
    memcpy(&d0, desc, sizeof(d0));
    return xs_resource_create_placed(dev, heap, off, &d0, xs_barrier_layout_to_state(lay), cv, riid, out);
}
static HRESULT WINAPI xs_dev_CreateReservedResource2(struct xs_device *dev, const D3D12_RESOURCE_DESC *desc,
        D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE *cv, void *ps, UINT32 nc, DXGI_FORMAT *cf, REFIID riid, void **out)
{
    return xs_dev_CreateReservedResource(dev, desc, xs_barrier_layout_to_state(lay), cv, riid, out);
}
static void WINAPI xs_dev_CreateSampler2(struct xs_device *dev, const D3D12_SAMPLER_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    xs_desc_create_sampler(dev, desc, dst);
}
static HRESULT WINAPI xs_dev_EnableLiveDebuggingX(struct xs_device *dev, void *p) { return S_OK; }
static void WINAPI xs_dev_ReportGpuHaltX(struct xs_device *dev, UINT f) {}
static HRESULT WINAPI xs_dev_CreatePlacedResourceX1(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    D3D12_RESOURCE_DESC d0;
    if (!desc) return E_INVALIDARG;
    memcpy(&d0, desc, sizeof(d0));
    return xs_resource_create_placed_x(dev, va, &d0, xs_barrier_layout_to_state(lay), cv, riid, out);
}
static HRESULT WINAPI xs_dev_CreateComponentPlacedResourceX2(struct xs_device *dev, const UINT64 *addrs,
        const D3D12_RESOURCE_DESC1 *desc, D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out)
{
    D3D12_RESOURCE_DESC d0;
    if (!desc) return E_INVALIDARG;
    memcpy(&d0, desc, sizeof(d0));
    return xs_resource_create_placed_x(dev, addrs ? addrs[0] : 0, &d0, xs_barrier_layout_to_state(lay), cv, riid, out);
}
static BOOL WINAPI xs_dev_IsLiveDebugServerActiveX(struct xs_device *dev) { return FALSE; }
static HRESULT WINAPI xs_dev_RehydrateRaytracingASX(struct xs_device *dev, const void *d) { return S_OK; }
static HRESULT WINAPI xs_dev_ValidateASBuildDescCrc32X(struct xs_device *dev, const void *d) { return S_OK; }
static HRESULT WINAPI xs_dev_QueryBVHStatsCPUX(struct xs_device *dev, const void *a, void *out) { if (out) memset(out, 0, 64); return S_OK; }

/* Exact 139-slot D3D12Device11_Function_Table */
static const void * const g_xs_device_vtbl[139] =
{
    xs_dev_QueryInterface,                       /* [  0] +0x000 */
    xs_dev_AddRef,                               /* [  1] +0x008 */
    xs_dev_Release,                              /* [  2] +0x010 */
    xs_dev_GetPrivateData,                       /* [  3] +0x018 */
    xs_dev_SetPrivateData,                       /* [  4] +0x020 */
    xs_dev_SetPrivateDataInterface,              /* [  5] +0x028 */
    xs_dev_SetName,                              /* [  6] +0x030 */
    xs_dev_GetNodeCount,                         /* [  7] +0x038 */
    xs_dev_CreateCommandQueue,                   /* [  8] +0x040 */
    xs_dev_CreateCommandAllocator,               /* [  9] +0x048 */
    xs_dev_CreateGraphicsPipelineState,          /* [ 10] +0x050 */
    xs_dev_CreateComputePipelineState,           /* [ 11] +0x058 */
    xs_dev_CreateCommandList,                    /* [ 12] +0x060 */
    xs_dev_CheckFeatureSupport,                  /* [ 13] +0x068 */
    xs_dev_CreateDescriptorHeap,                 /* [ 14] +0x070 */
    xs_dev_GetDescriptorHandleIncrementSize,     /* [ 15] +0x078 */
    xs_dev_CreateRootSignature,                  /* [ 16] +0x080 */
    xs_dev_CreateConstantBufferView,             /* [ 17] +0x088 */
    xs_dev_CreateShaderResourceView,             /* [ 18] +0x090 */
    xs_dev_CreateUnorderedAccessView,            /* [ 19] +0x098 */
    xs_dev_CreateRenderTargetView,               /* [ 20] +0x0a0 */
    xs_dev_CreateDepthStencilView,               /* [ 21] +0x0a8 */
    xs_dev_CreateSampler,                        /* [ 22] +0x0b0 */
    xs_dev_CopyDescriptors,                      /* [ 23] +0x0b8 */
    xs_dev_CopyDescriptorsSimple,                /* [ 24] +0x0c0 */
    xs_dev_GetResourceAllocationInfo,            /* [ 25] +0x0c8 */
    xs_dev_GetCustomHeapProperties,              /* [ 26] +0x0d0 */
    xs_dev_CreateCommittedResource,              /* [ 27] +0x0d8 */
    xs_dev_CreateHeap,                           /* [ 28] +0x0e0 */
    xs_dev_CreatePlacedResource,                 /* [ 29] +0x0e8 */
    xs_dev_CreateReservedResource,               /* [ 30] +0x0f0 */
    xs_dev_CreateSharedHandle,                   /* [ 31] +0x0f8 */
    xs_dev_OpenSharedHandle,                     /* [ 32] +0x100 */
    xs_dev_OpenSharedHandleByName,               /* [ 33] +0x108 */
    xs_dev_MakeResident,                         /* [ 34] +0x110 */
    xs_dev_Evict,                                /* [ 35] +0x118 */
    xs_dev_CreateFence,                          /* [ 36] +0x120 */
    xs_dev_GetDeviceRemovedReason,               /* [ 37] +0x128 */
    xs_dev_GetCopyableFootprints,                /* [ 38] +0x130 */
    xs_dev_CreateQueryHeap,                      /* [ 39] +0x138 */
    xs_dev_SetStablePowerState,                  /* [ 40] +0x140 */
    xs_dev_CreateCommandSignature,               /* [ 41] +0x148 */
    xs_dev_GetResourceTiling,                    /* [ 42] +0x150 */
    xs_dev_GetAdapterLuid,                       /* [ 43] +0x158 */
    xs_dev_CreatePlacedResourceX,                /* [ 44] +0x160 */
    xs_dev_CreateComponentPlacedResourceX,       /* [ 45] +0x168 */
    xs_dev_CreatePlacedShaderResourceViewX,      /* [ 46] +0x170 */
    xs_dev_CreatePlacedUnorderedAccessViewX,     /* [ 47] +0x178 */
    xs_dev_CreateCommandQueueX,                  /* [ 48] +0x180 */
    xs_dev_SetDriverHintX,                       /* [ 49] +0x188 */
    xs_dev_SetHangCallbacksX,                    /* [ 50] +0x190 */
    xs_dev_ReportGpuHangX,                       /* [ 51] +0x198 */
    xs_dev_SetDebugFlagsX,                       /* [ 52] +0x1a0 */
    xs_dev_GetDebugFlagsX,                       /* [ 53] +0x1a8 */
    xs_dev_SetDebugCallbackX,                    /* [ 54] +0x1b0 */
    xs_dev_CreateDerivedGraphicsPipelineStateX,  /* [ 55] +0x1b8 */
    xs_dev_SerializeGraphicsPipelineStateX,      /* [ 56] +0x1c0 */
    xs_dev_DeserializeGraphicsPipelineStateX,    /* [ 57] +0x1c8 */
    xs_dev_EnableManualGraphicsTLBInvalidationX, /* [ 58] +0x1d0 */
    xs_dev_GetDefaultMSAAParametersX,            /* [ 59] +0x1d8 */
    xs_dev_CreateGraphicsPipelineStateX,         /* [ 60] +0x1e0 */
    xs_dev_CreateSamplerX,                       /* [ 61] +0x1e8 */
    xs_dev_CreateComputePipelineStateX,          /* [ 62] +0x1f0 */
    xs_dev_CreateDerivedComputePipelineStateX,   /* [ 63] +0x1f8 */
    xs_dev_RegisterCustomFenceLocationX,         /* [ 64] +0x200 */
    xs_dev_UnregisterCustomFenceLocationX,       /* [ 65] +0x208 */
    xs_dev_SerializeComputePipelineStateX,       /* [ 66] +0x210 */
    xs_dev_DeserializeComputePipelineStateX,     /* [ 67] +0x218 */
    xs_dev_GetGpuHardwareConfigurationX,         /* [ 68] +0x220 */
    xs_dev_SetDebugErrorFilterX,                 /* [ 69] +0x228 */
    xs_dev_CreatePlacedRawShaderResourceViewX,   /* [ 70] +0x230 */
    xs_dev_CreatePlacedRawUnorderedAccessViewX,  /* [ 71] +0x238 */
    xs_dev_SetGpuMemoryPriorityX,                /* [ 72] +0x240 */
    xs_dev_CreateCommandListX,                   /* [ 73] +0x248 */
    xs_dev_RegisterPagePoolX,                    /* [ 74] +0x250 */
    xs_dev_UnregisterPagePoolX,                  /* [ 75] +0x258 */
    xs_dev_CreateCommittedResourceX,             /* [ 76] +0x260 */
    xs_dev_CreateComponentPlacedResourceX1,      /* [ 77] +0x268 */
    xs_dev_SetFrameIntervalX,                    /* [ 78] +0x270 */
    xs_dev_ScheduleFrameEventX,                  /* [ 79] +0x278 */
    xs_dev_WaitFrameEventX,                      /* [ 80] +0x280 */
    xs_dev_GetFrameStatisticsX,                  /* [ 81] +0x288 */
    xs_dev_CreateCounterSetX,                    /* [ 82] +0x290 */
    xs_dev_CreatePipelineLibrary,                /* [ 83] +0x298 */
    xs_dev_SetEventOnMultipleFenceCompletion,    /* [ 84] +0x2a0 */
    xs_dev_SetResidencyPriority,                 /* [ 85] +0x2a8 */
    xs_dev_CreatePipelineState,                  /* [ 86] +0x2b0 */
    xs_dev_OpenExistingHeapFromAddress,          /* [ 87] +0x2b8 */
    xs_dev_OpenExistingHeapFromFileMapping,      /* [ 88] +0x2c0 */
    xs_dev_EnqueueMakeResident,                  /* [ 89] +0x2c8 */
    xs_dev_CreateCommandList1,                   /* [ 90] +0x2d0 */
    xs_dev_CreateProtectedResourceSession,       /* [ 91] +0x2d8 */
    xs_dev_CreateCommittedResource1,             /* [ 92] +0x2e0 */
    xs_dev_CreateHeap1,                          /* [ 93] +0x2e8 */
    xs_dev_CreateReservedResource1,              /* [ 94] +0x2f0 */
    xs_dev_GetResourceAllocationInfo1,           /* [ 95] +0x2f8 */
    xs_dev_CreateLifetimeTracker,                /* [ 96] +0x300 */
    xs_dev_RemoveDevice,                         /* [ 97] +0x308 */
    xs_dev_EnumerateMetaCommands,                /* [ 98] +0x310 */
    xs_dev_EnumerateMetaCommandParameters,       /* [ 99] +0x318 */
    xs_dev_CreateMetaCommand,                    /* [100] +0x320 */
    xs_dev_CreateStateObject,                    /* [101] +0x328 */
    xs_dev_GetRaytracingASPrebuildInfo,          /* [102] +0x330 */
    xs_dev_CheckDriverMatchingIdentifier,        /* [103] +0x338 */
    xs_dev_StoreDXRUnused,                       /* [104] +0x340 */
    xs_dev_SetBackgroundProcessingMode,          /* [105] +0x348 */
    xs_dev_AddToStateObject,                     /* [106] +0x350 */
    xs_dev_CreateProtectedResourceSession1,      /* [107] +0x358 */
    xs_dev_GetResourceAllocationInfo2,           /* [108] +0x360 */
    xs_dev_CreateCommittedResource2,             /* [109] +0x368 */
    xs_dev_CreatePlacedResource1,                /* [110] +0x370 */
    xs_dev_CreateSamplerFeedbackUAV,             /* [111] +0x378 */
    xs_dev_GetCopyableFootprints1,               /* [112] +0x380 */
    xs_dev_CreateMinMipSRVX,                     /* [113] +0x388 */
    xs_dev_SerializeStateObjectX,                /* [114] +0x390 */
    xs_dev_DeserializeStateObjectX,              /* [115] +0x398 */
    xs_dev_GetRaytracingASPrebuildInfoX,         /* [116] +0x3a0 */
    xs_dev_GetSRVPRTLODIndexX,                   /* [117] +0x3a8 */
    xs_dev_SetSRVPRTLODIndexX,                   /* [118] +0x3b0 */
    xs_dev_AddBlobToGpuHangDumpX,                /* [119] +0x3b8 */
    xs_dev_RegisterPagePool2X,                   /* [120] +0x3c0 */
    xs_dev_SetShaderRecompileCallbackX,          /* [121] +0x3c8 */
    xs_dev_SetCompileTimeShaderPdbPathX,         /* [122] +0x3d0 */
    xs_dev_XboxReserved1,                        /* [123] +0x3d8 */
    xs_dev_CreateCommandQueue1,                  /* [124] +0x3e0 */
    xs_dev_CreateShaderCacheSession,             /* [125] +0x3e8 */
    xs_dev_ShaderCacheControl,                   /* [126] +0x3f0 */
    xs_dev_CreateCommittedResource3,             /* [127] +0x3f8 */
    xs_dev_CreatePlacedResource2,                /* [128] +0x400 */
    xs_dev_CreateReservedResource2,              /* [129] +0x408 */
    xs_dev_CreateSampler2,                       /* [130] +0x410 */
    xs_dev_EnableLiveDebuggingX,                 /* [131] +0x418 */
    xs_dev_ReportGpuHaltX,                       /* [132] +0x420 */
    xs_dev_CreatePlacedResourceX1,               /* [133] +0x428 */
    xs_dev_CreateComponentPlacedResourceX2,      /* [134] +0x430 */
    xs_dev_IsLiveDebugServerActiveX,             /* [135] +0x438 */
    xs_dev_RehydrateRaytracingASX,               /* [136] +0x440 */
    xs_dev_ValidateASBuildDescCrc32X,            /* [137] +0x448 */
    xs_dev_QueryBVHStatsCPUX,                    /* [138] +0x450 */
};

HRESULT xs_device_create(const D3D12XBOX_CREATE_DEVICE_PARAMETERS *params, REFIID riid, void **out)
{
    static LONG64 next_stage_device_id;
    struct xs_device *dev;
    struct xs_dlssg_state *dlssg = NULL;
    ID3D12Device2 *host_dev = NULL;
    UINT heavy_workers = 4;
    ULONG mode;
    bool lockhart;
    HRESULT hr;

    if (!out) return E_POINTER;

    if (xs_dlssg_enabled())
        dlssg = xs_dlssg_pre_device_init();

    hr = xs_host_D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_12_0, &IID_ID3D12Device2, (void **)&host_dev);
    if (FAILED(hr))
        hr = xs_host_D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device2, (void **)&host_dev);
    if (FAILED(hr))
    {
        ERR("Host D3D12CreateDevice failed hr=%#x\n", (unsigned)hr);
        if (dlssg) { struct xs_device tmp = {0}; tmp.dlssg = dlssg; xs_dlssg_shutdown(&tmp); }
        return hr;
    }

    if (xs_hw_rt_requested())
    {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {0};
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes = {0};
        ID3D12Device5 *host5;

        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        inputs.NumDescs = 1;
        if (SUCCEEDED(ID3D12Device2_QueryInterface(host_dev, &IID_ID3D12Device5, (void **)&host5)))
        {
            ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(host5, &inputs, &sizes);
            ID3D12Device5_Release(host5);
        }
        if (!sizes.ResultDataMaxSizeInBytes)
        {
            ERR("XS_HW_RT requires host acceleration structures and inline ray queries.\n");
            ID3D12Device2_Release(host_dev);
            if (dlssg) { struct xs_device tmp = {0}; tmp.dlssg = dlssg; xs_dlssg_shutdown(&tmp); }
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (params) xs_rt_init_builder();
    }

    dev = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*dev));
    if (!dev)
    {
        ID3D12Device2_Release(host_dev);
        if (dlssg) { struct xs_device tmp = {0}; tmp.dlssg = dlssg; xs_dlssg_shutdown(&tmp); }
        return E_OUTOFMEMORY;
    }
    dev->dlssg = dlssg;

    dev->hdr.m_pFunction = g_xs_device_vtbl;
    dev->hdr.m_RefCount = 1;
    dev->stage_device_id = InterlockedIncrement64(&next_stage_device_id);
    dev->m_OutOfLineFlags = 1; /* CRITICAL: forces inlined CreateCBV & CopyDescriptorsSimple out-of-line! */
    lockhart = wine_gameos_get_mode(&mode) && mode == WINE_GAMEOS_CONSOLE_LOCKHART;
    dev->hardware_config.HardwareVersion = lockhart ? XS_HW_VERSION_LOCKHART : XS_HW_VERSION_ANACONDA;
    dev->hardware_config.GpuFrequency = lockhart ? XS_GPU_FREQ_LOCKHART_HZ : XS_GPU_FREQ_HZ;
    xs_priv_init(&dev->priv);
    InitializeCriticalSection(&dev->lock);
    InitializeCriticalSection(&dev->upload_lock);
    InitializeCriticalSection(&dev->submit_lock);
    InitializeCriticalSection(&dev->sched_lock);
    InitializeSRWLock(&dev->epoch_queues_lock);
    InitializeSRWLock(&dev->indirect_upload_lock);
    InitializeSRWLock(&dev->large_upload_lock);
    {
        const char *opt = XS_GETENV("XS_LARGE_UPLOAD_SLABS");
        dev->large_upload_slabs = opt && opt[0] == '1' && !opt[1];
    }
    InitializeSRWLock(&dev->desc_global_lock);
    InitializeSRWLock(&dev->raw_va_lock);
    InitializeSRWLock(&dev->raw_mirror_lock);
    InitializeSRWLock(&dev->fence_list_lock);
    {
        UINT si;
        const char *stripe_env = XS_GETENV("XS_DESC_STRIPE_LOCK");
        for (si = 0; si < XS_DESC_STRIPE_COUNT; ++si)
            InitializeSRWLock(&dev->desc_stripe_locks[si].lock);
        dev->desc_stripe_enabled = !(stripe_env && stripe_env[0] == '0' && !stripe_env[1]);
    }
    InitializeCriticalSection(&dev->pool_lock);
    InitializeConditionVariable(&dev->transient_write_idle);
    dev->mem_pools[0].heap_flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    dev->mem_pools[1].heap_flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    dev->mem_pools[XS_MEM_POOL_UPLOAD].heap_flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    dev->mem_pools[XS_MEM_POOL_RAW_SRV].heap_flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    {
        UINT pi;
        for (pi = 0; pi < ARRAY_SIZE(dev->pool_growth); ++pi)
            InitializeSRWLock(&dev->pool_growth[pi]);
        for (pi = 0; pi < ARRAY_SIZE(dev->pso_locks); ++pi)
            InitializeCriticalSection(&dev->pso_locks[pi]);
    }
    InitializeCriticalSection(&dev->precompile_lock);
    InitializeConditionVariable(&dev->precompile_cv);
    InitializeCriticalSection(&dev->pso_ready_lock);
    InitializeConditionVariable(&dev->pso_ready_cv);
    InitializeCriticalSection(&dev->pso_giant_lock);
    if (xs_hw_rt_requested() && XS_GETENV("XS_RT_COMPILE_WORKERS"))
        heavy_workers = min(12, max(1, atoi(XS_GETENV("XS_RT_COMPILE_WORKERS"))));
    dev->pso_host_sem = CreateSemaphoreW(NULL, heavy_workers, heavy_workers, NULL);
    {
        /* Giant compiles run one at a time: a cold-cache host OOM (7ac43c50200), and two at once took the game to
         * 54 GB RSS with no host memory left on a 61 GB machine (2026-12-04). XS_GIANT_PARALLEL=n allows n. */
        const char *e = XS_GETENV("XS_GIANT_PARALLEL");
        LONG n = e ? atoi(e) : 1;
        if (n < 1) n = 1;
        dev->pso_giant_sem = CreateSemaphoreW(NULL, n, n, NULL);
        dev->giant_workers = n;
    }
    dev->host_dev = host_dev;
    ID3D12Device2_QueryInterface(host_dev, &IID_ID3D12Device, (void **)&dev->host_dev0);
    if (SUCCEEDED(ID3D12Device2_CreateFence(host_dev, 0, D3D12_FENCE_FLAG_NONE,
            &IID_ID3D12Fence, (void **)&dev->removal_fence)))
    {
        dev->removal_event = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (dev->removal_event)
            ID3D12Fence_SetEventOnCompletion(dev->removal_fence, 1, dev->removal_event);
    }
    if (dev->dlssg)
        xs_dlssg_post_device_init(dev);
    ID3D12Device2_CheckFeatureSupport(host_dev, WINE_D3D12_FEATURE_SCARLETT_DESCRIPTOR_TABLES,
            &dev->set_scarlett_descriptor_table, sizeof(dev->set_scarlett_descriptor_table));
    {
        BOOL push_cbv;

        dev->host_uniform_buffer_limits = (struct wine_d3d12_uniform_buffer_limits){
                D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u};
        if (SUCCEEDED(ID3D12Device2_CheckFeatureSupport(host_dev, WINE_D3D12_FEATURE_UNIFORM_BUFFER_LIMITS,
                &dev->host_uniform_buffer_limits, sizeof(dev->host_uniform_buffer_limits)))
                && SUCCEEDED(ID3D12Device2_CheckFeatureSupport(host_dev, WINE_D3D12_FEATURE_SCARLETT_PUSH_ROOT_CBV,
                &push_cbv, sizeof(push_cbv))))
            dev->host_push_root_cbv = push_cbv;
    }
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 options;

        dev->host_vrs_unsupported = SUCCEEDED(ID3D12Device2_CheckFeatureSupport(host_dev,
                D3D12_FEATURE_D3D12_OPTIONS6, &options, sizeof(options)))
                && options.VariableShadingRateTier == D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
    }
    {
        const char *wide = XS_GETENV("XS_WIDE_BUFFER_SRV");

        if (!wide || strcmp(wide, "0"))
        {
            struct wine_d3d12_wide_buffer_srv_support support = {0};

            if (SUCCEEDED(ID3D12Device2_CheckFeatureSupport(host_dev, WINE_D3D12_FEATURE_SCARLETT_WIDE_BUFFER_SRV,
                    &support, sizeof(support))))
            {
                dev->create_wide_buffer_srv = support.create_view;
                dev->wide_buffer_robust_reads = support.create_view && support.robust_reads;
            }
            else ID3D12Device2_CheckFeatureSupport(host_dev, WINE_D3D12_FEATURE_SCARLETT_WIDE_BUFFER_SRV,
                    &dev->create_wide_buffer_srv, sizeof(dev->create_wide_buffer_srv));
        }
    }
    {
        const char *windows = XS_GETENV("XS_RAW_WINDOW_SRV");
        const char *vector_metadata = XS_GETENV("XS_RAW_WINDOW_VECTOR_META");
        HMODULE backend = GetModuleHandleW(L"wined3d.dll");

        /* The shared raw-window path keeps per-slot metadata decode and range
         * remapping in the shader. Exact raw views lower to markedly smaller
         * SASS on the hot shaders, so keep raw windows opt-in. */
        if (backend && windows && windows[0] && strcmp(windows, "0"))
            dev->create_raw_window_srv = (void *)GetProcAddress(backend, "vkd3d_scarlett_raw_window_srv");
        if (dev->create_raw_window_srv && !dev->create_raw_window_srv(dev->host_dev0, NULL, 0,
                XS_DESC_RAW_RANGE_ELEMS * sizeof(UINT32), (D3D12_CPU_DESCRIPTOR_HANDLE){0}))
            dev->create_raw_window_srv = NULL;
        if (dev->create_raw_window_srv && (!vector_metadata || strcmp(vector_metadata, "0")))
            ID3D12Device2_CheckFeatureSupport(host_dev, WINE_D3D12_FEATURE_SCARLETT_WIDE_BUFFER_SRV,
                    &dev->create_raw_metadata_view, sizeof(dev->create_raw_metadata_view));
    }
    {
        const char *ssbo_env = XS_GETENV("XS_SSBO_BUF_SRV");
        HMODULE backend = GetModuleHandleW(L"wined3d.dll");

        /* Rebinding a raw address should only update the buffer, offset and range.
         * Exact texel views can exhaust driver objects at streaming draw rates,
         * even on devices where the texel load itself is cheaper. */
        if (backend && (!ssbo_env || strcmp(ssbo_env, "0")))
            dev->create_ssbo_srv = (void *)GetProcAddress(backend, "vkd3d_scarlett_create_ssbo_srv");
        if (dev->create_ssbo_srv && !dev->create_ssbo_srv(dev->host_dev0, NULL, 0, 0, (D3D12_CPU_DESCRIPTOR_HANDLE){0}))
            dev->create_ssbo_srv = NULL;
        if (dev->create_ssbo_srv)
        {
            const char *root_ssbo_env = XS_GETENV("XS_SSBO_ROOT_SRV");
            const char *uav_ssbo_env = XS_GETENV("XS_SSBO_BUF_UAV");
            if (!root_ssbo_env || strcmp(root_ssbo_env, "0"))
                dev->create_ssbo_root_sig = (void *)GetProcAddress(backend, "vkd3d_scarlett_create_biased_ssbo_root_signature");
            if (!uav_ssbo_env || strcmp(uav_ssbo_env, "0"))
                dev->create_ssbo_uav = (void *)GetProcAddress(backend, "vkd3d_scarlett_create_ssbo_uav");
            if (dev->create_ssbo_uav && !dev->create_ssbo_uav(dev->host_dev0, NULL, 0, 0, (D3D12_CPU_DESCRIPTOR_HANDLE){0}))
                dev->create_ssbo_uav = NULL;
            /* Mutable SSBO SRVs replace raw_window & wide_raw with zero VkBufferView allocations. */
            dev->create_raw_window_srv = NULL;
            dev->create_raw_metadata_view = NULL;
            dev->create_wide_buffer_srv = NULL;
            WARN("Mutable SSBO buffer SRVs/UAVs enabled (VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; uav_ssbo=%d root_ssbo=%d).\n",
                    dev->create_ssbo_uav != NULL, dev->create_ssbo_root_sig != NULL);
        }
    }
    {
        const char *dynamic = XS_GETENV("XS_DYNAMIC_QUAD_MASK");
        HMODULE backend = GetModuleHandleW(L"wined3d.dll");

        if (backend && dynamic && !strcmp(dynamic, "1"))
        {
            dev->set_quad_mask = (void *)GetProcAddress(backend, "vkd3d_scarlett_set_quad_mask");
            if (dev->set_quad_mask)
                dev->create_quad_root_sig = (void *)GetProcAddress(backend, "vkd3d_scarlett_create_quad_root_signature");
        }
    }
    xs_device_init_mesh_merge(dev);
    xs_device_init_compute_batch(dev);
    xs_device_init_watch_scatter(dev);
    if (XS_GETENV("XS_AMBIENT") && !strcmp(XS_GETENV("XS_AMBIENT"), "screen")
            && !xs_hw_rt_requested() && !xs_bvh_builder_enabled() && xs_single_queue_mode())
    {
        HRESULT light_hr = xs_screen_light_init(&dev->screen_light, dev->host_dev0, xs_host_D3D12SerializeRootSignature);
        if (FAILED(light_hr))
            WARN("Screen-space indirect light unavailable, hr %#x.\n", (unsigned)light_hr);
        else
            WARN("Screen-space indirect light enabled for direct-queue probe resolves.\n");
    }
    xs_sparse_init(dev);
    {
        const char *windows = XS_GETENV("XS_STATIC_UPLOAD_WINDOWS");
        HMODULE backend = GetModuleHandleW(L"wined3d.dll");

        if (backend && (!windows || strcmp(windows, "0")))
            dev->supports_static_upload_srv_range = (void *)GetProcAddress(backend, "vkd3d_supports_raw_buffer_srv_range");
        /* Slices of the raw SRV upload pool start at 256-byte boundaries. */
        if (dev->supports_static_upload_srv_range && !dev->supports_static_upload_srv_range(dev->host_dev0, 256, 4))
            dev->supports_static_upload_srv_range = NULL;
    }
    ID3D12Device2_CheckFeatureSupport(host_dev, WINE_D3D12_FEATURE_FRAGMENT_SHADER_BARYCENTRIC,
            &dev->fragment_shader_barycentric, sizeof(dev->fragment_shader_barycentric));
    {
        BOOL vote = FALSE, ballot = FALSE;

        dev->shader_subgroup_vote = SUCCEEDED(ID3D12Device2_CheckFeatureSupport(host_dev,
                WINE_D3D12_FEATURE_SHADER_SUBGROUP_VOTE, &vote, sizeof(vote))) && vote;
        dev->shader_subgroup_ballot = xs_spv_feature_on("XS_SPV_KHR_BALLOT")
                && SUCCEEDED(ID3D12Device2_CheckFeatureSupport(host_dev,
                WINE_D3D12_FEATURE_SHADER_SUBGROUP_BALLOT, &ballot, sizeof(ballot))) && ballot;
    }
    ID3D12Device2_CheckFeatureSupport(host_dev, WINE_D3D12_FEATURE_PACKED_B5_UAV,
            &dev->packed_b5_uav, sizeof(dev->packed_b5_uav));
    ID3D12Device2_CheckFeatureSupport(host_dev, WINE_D3D12_FEATURE_SCARLETT_PACKED_FLOAT16,
            &dev->packed_float16, sizeof(dev->packed_float16));
    if (dev->packed_float16)
    {
        BOOL fma = FALSE;

        ID3D12Device2_CheckFeatureSupport(host_dev, WINE_D3D12_FEATURE_SCARLETT_PACKED_FLOAT16_FMA,
                &fma, sizeof(fma));
        dev->packed_float16_fma = fma;
    }
    {
        const char *exact = XS_GETENV("XS_WATER_WAVE_EXACT");
        const char *irradiance = XS_GETENV("XS_IRRADIANCE_EXACT");
        const char *corpus = XS_GETENV("XS_CORPUS_DIR");
        D3D12_FEATURE_DATA_D3D12_OPTIONS options;
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 waves;

        dev->capture_used_compute = corpus && *corpus;
        if (((exact && !strcmp(exact, "1")) || (irradiance && !strcmp(irradiance, "1")))
                && SUCCEEDED(ID3D12Device2_CheckFeatureSupport(host_dev, D3D12_FEATURE_D3D12_OPTIONS1, &waves, sizeof(waves))))
            dev->shader_subgroup_32 = waves.WaveOps && waves.WaveLaneCountMin == 32 && waves.WaveLaneCountMax == 32;
        if (exact && !strcmp(exact, "1")
                && SUCCEEDED(ID3D12Device2_CheckFeatureSupport(host_dev, D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))))
            dev->shader_float64 = options.DoublePrecisionFloatShaderOps;
    }
    InitializeSRWLock(&dev->frame_lock);
    dev->frame_interval_us = 16667u;
    QueryPerformanceFrequency(&dev->qpc_freq);

    /* Zeroed buffer backing m_NullConstantBufferAddress and null CBVs: full 64 KiB (D3D12 max constant
     * buffer size) so constant reads at any in-range offset of a "null" CBV stay inside the allocation. */
    {
        D3D12_HEAP_PROPERTIES up = { D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1 };
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 65536;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (SUCCEEDED(ID3D12Device2_CreateCommittedResource(host_dev, &up, D3D12_HEAP_FLAG_NONE,
                &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&dev->null_cbv_res)))
        {
            void *p = NULL;
            if (SUCCEEDED(ID3D12Resource_Map(dev->null_cbv_res, 0, NULL, &p)) && p)
            {
                memset(p, 0, 65536);
                ID3D12Resource_Unmap(dev->null_cbv_res, 0, NULL);
            }
            dev->m_NullConstantBufferAddress = ID3D12Resource_GetGPUVirtualAddress(dev->null_cbv_res);
        }
    }

    dev->direct_heap_rs = create_direct_heap_fallback_rs(dev);
    xs_disarm_title_watchdog();

    {
        UINT ti;
        for (ti = 0; ti < ARRAY_SIZE(dev->precompile_threads); ++ti)
        {
            HANDLE h;
            dev->precompile_args[ti].dev = dev;
            /* Reserve the first two for urgent jobs and the last for giant
             * jobs. The heavy queue also handles material resolve shaders. */
            if (ti >= 16u - (UINT)min(max(dev->giant_workers, 1), 4)) dev->precompile_args[ti].role = 4u;
            else if (ti >= 15u - heavy_workers) dev->precompile_args[ti].role = 3u;
            else if (ti < 2u) dev->precompile_args[ti].role = 0u;
            else dev->precompile_args[ti].role = 1u;
            /* The driver's shader compiler recurses deeply on large translated shaders: give it far more than
             * the title's 1 MiB default stack. */
            h = CreateThread(NULL, 64u * 1024u * 1024u, xs_precompile_worker_proc, &dev->precompile_args[ti],
                    STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
            if (h) dev->precompile_threads[dev->precompile_thread_count++] = h;
        }
        if (getenv("XS_CHECKPOINTS"))
        {
            HANDLE wd = CreateThread(NULL, 0, xs_stall_watchdog_proc, dev, 0, NULL);
            if (wd) CloseHandle(wd);
        }
    }

    xs_device_reserve_spill_heaps(dev);
    if (dev->precompile_thread_count)
        dev->mesh_plan = xs_load_mesh_plan();
    TRACE("Created Scarlett ID3D12Device11 %p (host_dev=%p, Version=%#x, OutOfLine=%u)\n",
            dev, host_dev, params ? params->Version : 0, dev->m_OutOfLineFlags);

    *out = dev;
    return S_OK;
}

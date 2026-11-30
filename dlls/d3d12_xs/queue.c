/*
 * Xbox Series X|S Direct3D 12 Runtime - Monolithic 2.4 Command Queue (38-slot)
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

static HRESULT WINAPI xs_cq_QI(struct xs_cmd_queue *q, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &XS_IID_IGraphicsUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object) || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Pageable) || IsEqualGUID(riid, &IID_ID3D12CommandQueue))
    {
        InterlockedIncrement(&q->hdr.m_RefCount);
        *out = q;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI xs_cq_AddRef(struct xs_cmd_queue *q)
{
    return (ULONG)InterlockedIncrement(&q->hdr.m_RefCount);
}

static ULONG WINAPI xs_cq_Release(struct xs_cmd_queue *q)
{
    ULONG r = (ULONG)InterlockedDecrement(&q->hdr.m_RefCount);
    if (!r)
    {
        UINT i;
        for (i = 0; i < 3; ++i)
            if (q->sc_buffers[i]) ID3D12Resource_Release(q->sc_buffers[i]);
        if (q->swapchain) IDXGISwapChain3_Release(q->swapchain);
        if (q->present_cl) ID3D12GraphicsCommandList_Release(q->present_cl);
        if (q->present_alloc) ID3D12CommandAllocator_Release(q->present_alloc);
        if (q->present_fence) ID3D12Fence_Release(q->present_fence);
        if (q->present_event) CloseHandle(q->present_event);
        if (q->host_queue) ID3D12CommandQueue_Release(q->host_queue);
        DeleteCriticalSection(&q->sc_lock);
        xs_priv_destroy(&q->priv);
        xs_device_release(q->dev);
        HeapFree(GetProcessHeap(), 0, q);
    }
    return r;
}

static HRESULT WINAPI xs_cq_GetPrivateData(struct xs_cmd_queue *q, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&q->priv, g, sz, d); }
static HRESULT WINAPI xs_cq_SetPrivateData(struct xs_cmd_queue *q, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&q->priv, g, sz, d); }
static HRESULT WINAPI xs_cq_SetPrivateDataInterface(struct xs_cmd_queue *q, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&q->priv, g, d); }
static HRESULT WINAPI xs_cq_SetName(struct xs_cmd_queue *q, LPCWSTR n)
{
    if (q->host_queue && n) ID3D12CommandQueue_SetName(q->host_queue, n);
    return S_OK;
}
static void WINAPI xs_cq_GetDevice(struct xs_cmd_queue *q, REFIID riid, void **out)
{
    if (out) { xs_device_addref(q->dev); *out = q->dev; }
}

static void WINAPI xs_cq_UpdateTileMappings(struct xs_cmd_queue *q, struct xs_resource *r, UINT nr,
        const D3D12_TILED_RESOURCE_COORDINATE *c, const D3D12_TILE_REGION_SIZE *s,
        struct xs_heap *h, UINT nran, const D3D12_TILE_RANGE_FLAGS *rf,
        const UINT *ho, const UINT *rc, D3D12_TILE_MAPPING_FLAGS fl) {}

static void WINAPI xs_cq_CopyTileMappings(struct xs_cmd_queue *q, struct xs_resource *dr,
        const D3D12_TILED_RESOURCE_COORDINATE *dc, struct xs_resource *sr,
        const D3D12_TILED_RESOURCE_COORDINATE *sc, const D3D12_TILE_REGION_SIZE *rs,
        D3D12_TILE_MAPPING_FLAGS fl) {}

static void WINAPI xs_cq_ExecuteCommandLists(struct xs_cmd_queue *q, UINT count, struct xs_cmd_list *const *lists)
{
    ID3D12CommandList *stack_cls[32];
    ID3D12CommandList **host_cls = stack_cls;
    UINT i, n = 0;

    if (!count || !lists || !q->host_queue) return;
    if (count > 32)
    {
        host_cls = HeapAlloc(GetProcessHeap(), 0, count * sizeof(*host_cls));
        if (!host_cls) return;
    }
    for (i = 0; i < count; ++i)
    {
        if (lists[i] && lists[i]->host_cl)
            host_cls[n++] = (ID3D12CommandList *)lists[i]->host_cl;
    }
    if (n) ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, n, host_cls);
    if (host_cls != stack_cls) HeapFree(GetProcessHeap(), 0, host_cls);
}

static void WINAPI xs_cq_SetMarker(struct xs_cmd_queue *q, UINT m, const void *d, UINT s) {}
static void WINAPI xs_cq_BeginEvent(struct xs_cmd_queue *q, UINT m, const void *d, UINT s) {}
static void WINAPI xs_cq_EndEvent(struct xs_cmd_queue *q) {}
static void WINAPI xs_cq_InsertGpuMarker(struct xs_cmd_queue *q, UINT8 op, const void *d, UINT s) {}
static void WINAPI xs_cq_InsertTimingMarker(struct xs_cmd_queue *q, UINT8 op) {}

static HRESULT WINAPI xs_cq_Signal(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val)
{
    if (!f) return E_INVALIDARG;
    f->shadow_val = val;
    if (f->gpu_va_mem) *f->gpu_va_mem = val;
    if (q->host_queue && f->host_fence)
        return ID3D12CommandQueue_Signal(q->host_queue, f->host_fence, val);
    return S_OK;
}

static HRESULT WINAPI xs_cq_Wait(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val)
{
    if (!f) return E_INVALIDARG;
    if (q->host_queue && f->host_fence)
        return ID3D12CommandQueue_Wait(q->host_queue, f->host_fence, val);
    return S_OK;
}

static HRESULT WINAPI xs_cq_GetTimestampFrequency(struct xs_cmd_queue *q, UINT64 *freq)
{
    if (!freq) return E_POINTER;
    if (q->host_queue && SUCCEEDED(ID3D12CommandQueue_GetTimestampFrequency(q->host_queue, freq)) && *freq)
        return S_OK;
    *freq = XS_GPU_FREQ_HZ;
    return S_OK;
}

static HRESULT WINAPI xs_cq_GetClockCalibration(struct xs_cmd_queue *q, UINT64 *gpu_ts, UINT64 *cpu_ts)
{
    LARGE_INTEGER now;
    if (q->host_queue && SUCCEEDED(ID3D12CommandQueue_GetClockCalibration(q->host_queue, gpu_ts, cpu_ts)))
        return S_OK;
    QueryPerformanceCounter(&now);
    if (gpu_ts) *gpu_ts = (UINT64)now.QuadPart;
    if (cpu_ts) *cpu_ts = (UINT64)now.QuadPart;
    return S_OK;
}

static HRESULT WINAPI xs_cq_PIXCaptureNext(struct xs_cmd_queue *q, UINT f, LPCWSTR p) { return S_OK; }
static HRESULT WINAPI xs_cq_PIXBegin(struct xs_cmd_queue *q, UINT f, LPCWSTR p) { return S_OK; }
static HRESULT WINAPI xs_cq_PIXEnd(struct xs_cmd_queue *q) { return S_OK; }
static HRESULT WINAPI xs_cq_SuspendX(struct xs_cmd_queue *q, UINT f) { return S_OK; }
static HRESULT WINAPI xs_cq_ResumeX(struct xs_cmd_queue *q) { return S_OK; }

static HRESULT WINAPI xs_cq_SignalX(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val, UINT flush)
{
    return xs_cq_Signal(q, f, val);
}
static void WINAPI xs_cq_InvalidateGraphicsTLBX(struct xs_cmd_queue *q) {}
static void WINAPI xs_cq_KickoffX(struct xs_cmd_queue *q) {}

/* [28] void GetDesc(pQueue, D3D12_COMMAND_QUEUE_DESC *pDesc) - out pointer in Scarlett table */
static void WINAPI xs_cq_GetDesc(struct xs_cmd_queue *q, D3D12_COMMAND_QUEUE_DESC *desc)
{
    if (desc) *desc = q->desc;
}

static HRESULT WINAPI xs_cq_CopyPageMappingsX(struct xs_cmd_queue *q, UINT64 d, UINT rc, const void *r, UINT64 sp, UINT spc, UINT fl) { return S_OK; }
static HRESULT WINAPI xs_cq_ClearPageMappingsX(struct xs_cmd_queue *q, UINT64 d, UINT pc, UINT fl) { return S_OK; }
static HRESULT WINAPI xs_cq_CopyPageMappingsBatchX(struct xs_cmd_queue *q, UINT bc, const void *b, UINT64 sp, UINT spc, UINT fl) { return S_OK; }

static HRESULT WINAPI xs_cq_PresentX(struct xs_cmd_queue *q, UINT plane_count,
        const D3D12XBOX_PRESENT_PLANE_PARAMETERS *planes, const D3D12XBOX_PRESENT_PARAMETERS *params)
{
    q->present_count++;
    TRACE("PresentX frame=%I64u planes=%u\n", q->present_count, plane_count);
    return S_OK;
}

static HRESULT WINAPI xs_cq_SetHDRToneMapperX(struct xs_cmd_queue *q, struct xs_resource *r) { return S_OK; }
static HRESULT WINAPI xs_cq_Signal2X(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val, void *bop, void *top)
{
    return xs_cq_Signal(q, f, val);
}
static void WINAPI xs_cq_ExecuteCommandLists2X(struct xs_cmd_queue *q, UINT count,
        struct xs_cmd_list *const *lists, UINT64 token, UINT flags)
{
    xs_cq_ExecuteCommandLists(q, count, lists);
}
static HRESULT WINAPI xs_cq_EnableLiveDebuggingX(struct xs_cmd_queue *q, void *p) { return S_OK; }
static HRESULT WINAPI xs_cq_WaitX(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val, void *top)
{
    return xs_cq_Wait(q, f, val);
}

static const void * const g_xs_cmd_queue_vtbl[38] =
{
    xs_cq_QI,                       /* [ 0] +0x000 */
    xs_cq_AddRef,                   /* [ 1] +0x008 */
    xs_cq_Release,                  /* [ 2] +0x010 */
    xs_cq_GetPrivateData,           /* [ 3] +0x018 */
    xs_cq_SetPrivateData,           /* [ 4] +0x020 */
    xs_cq_SetPrivateDataInterface,  /* [ 5] +0x028 */
    xs_cq_SetName,                  /* [ 6] +0x030 */
    xs_cq_GetDevice,                /* [ 7] +0x038 */
    xs_cq_UpdateTileMappings,       /* [ 8] +0x040 */
    xs_cq_CopyTileMappings,         /* [ 9] +0x048 */
    xs_cq_ExecuteCommandLists,      /* [10] +0x050 */
    xs_cq_SetMarker,                /* [11] +0x058 */
    xs_cq_BeginEvent,               /* [12] +0x060 */
    xs_cq_EndEvent,                 /* [13] +0x068 */
    xs_cq_InsertGpuMarker,          /* [14] +0x070 */
    xs_cq_InsertTimingMarker,       /* [15] +0x078 */
    xs_cq_Signal,                   /* [16] +0x080 */
    xs_cq_Wait,                     /* [17] +0x088 */
    xs_cq_GetTimestampFrequency,    /* [18] +0x090 */
    xs_cq_GetClockCalibration,      /* [19] +0x098 */
    xs_cq_PIXCaptureNext,           /* [20] +0x0a0 */
    xs_cq_PIXBegin,                 /* [21] +0x0a8 */
    xs_cq_PIXEnd,                   /* [22] +0x0b0 */
    xs_cq_SuspendX,                 /* [23] +0x0b8 */
    xs_cq_ResumeX,                  /* [24] +0x0c0 */
    xs_cq_SignalX,                  /* [25] +0x0c8 */
    xs_cq_InvalidateGraphicsTLBX,   /* [26] +0x0d0 */
    xs_cq_KickoffX,                 /* [27] +0x0d8 */
    xs_cq_GetDesc,                  /* [28] +0x0e0 */
    xs_cq_CopyPageMappingsX,        /* [29] +0x0e8 */
    xs_cq_ClearPageMappingsX,       /* [30] +0x0f0 */
    xs_cq_CopyPageMappingsBatchX,   /* [31] +0x0f8 */
    xs_cq_PresentX,                 /* [32] +0x100 */
    xs_cq_SetHDRToneMapperX,        /* [33] +0x108 */
    xs_cq_Signal2X,                 /* [34] +0x110 */
    xs_cq_ExecuteCommandLists2X,    /* [35] +0x118 */
    xs_cq_EnableLiveDebuggingX,     /* [36] +0x120 */
    xs_cq_WaitX,                    /* [37] +0x128 */
};

HRESULT xs_cmd_queue_create(struct xs_device *dev, const D3D12_COMMAND_QUEUE_DESC *desc,
        REFIID riid, void **out)
{
    struct xs_cmd_queue *q;
    D3D12_COMMAND_QUEUE_DESC host_desc;
    HRESULT hr;

    if (!desc || !out) return E_INVALIDARG;

    q = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*q));
    if (!q) return E_OUTOFMEMORY;

    q->hdr.m_pFunction = g_xs_cmd_queue_vtbl;
    q->hdr.m_RefCount = 1;
    q->m_Type = desc->Type;
    xs_priv_init(&q->priv);
    InitializeCriticalSection(&q->sc_lock);
    q->dev = dev;
    xs_device_addref(dev);
    q->desc = *desc;

    host_desc = *desc;
    if ((UINT)host_desc.Type >= 4) host_desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    host_desc.Flags &= D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    host_desc.NodeMask = 0;

    hr = ID3D12Device2_CreateCommandQueue(dev->host_dev, &host_desc,
            &IID_ID3D12CommandQueue, (void **)&q->host_queue);
    if (FAILED(hr))
    {
        xs_cq_Release(q);
        return hr;
    }

    *out = q;
    return S_OK;
}

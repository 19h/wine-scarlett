/*
 * Xbox Series X|S Direct3D 12 Runtime - Full Monolithic 2.4 Command Queue & PresentX Swapchain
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
 * Title HWND Discovery & Swapchain Lifecycle for PresentX
 * ============================================================================ */

struct hwnd_search_ctx
{
    DWORD pid;
    HWND  found;
};

static BOOL CALLBACK enum_title_hwnd_cb(HWND hwnd, LPARAM lparam)
{
    struct hwnd_search_ctx *ctx = (struct hwnd_search_ctx *)lparam;
    DWORD pid = 0;
    RECT rc;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    if (!GetClientRect(hwnd, &rc) || (rc.right - rc.left) < 16 || (rc.bottom - rc.top) < 16)
        return TRUE;
    ctx->found = hwnd;
    return FALSE;
}

static HWND find_title_hwnd(void)
{
    HWND hwnd;
    struct hwnd_search_ctx ctx;

    /* First check the exact Scarlett title window class */
    hwnd = FindWindowA("sgaWindowClass", NULL);
    if (hwnd && IsWindow(hwnd))
        return hwnd;

    /* Fallback: find any visible top-level window belonging to this process */
    ctx.pid = GetCurrentProcessId();
    ctx.found = NULL;
    EnumWindows(enum_title_hwnd_cb, (LPARAM)&ctx);
    return ctx.found;
}

static DXGI_FORMAT pick_swapchain_format(DXGI_FORMAT src_fmt)
{
    switch (xs_sanitize_format(src_fmt))
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

static void wait_queue_fence(ID3D12Fence *fence, UINT64 val, HANDLE ev)
{
    if (!fence || !val) return;
    if (ID3D12Fence_GetCompletedValue(fence) >= val) return;
    if (ev && SUCCEEDED(ID3D12Fence_SetEventOnCompletion(fence, val, ev)))
    {
        DWORD wr = WaitForSingleObject(ev, 5000);
        if (wr != WAIT_OBJECT_0)
            WARN("wait_queue_fence timeout wr=%lu cur=%I64u want=%I64u\n",
                    (unsigned long)wr, ID3D12Fence_GetCompletedValue(fence), val);
    }
}

static void destroy_swapchain_locked(struct xs_cmd_queue *q)
{
    UINT i;
    wait_queue_fence(q->present_fence, q->present_fence_val, q->present_event);
    for (i = 0; i < 3; ++i)
    {
        if (q->sc_buffers[i])
        {
            ID3D12Resource_Release(q->sc_buffers[i]);
            q->sc_buffers[i] = NULL;
        }
    }
    if (q->swapchain)
    {
        IDXGISwapChain3_Release(q->swapchain);
        q->swapchain = NULL;
    }
    q->sc_width = 0;
    q->sc_height = 0;
    q->sc_format = DXGI_FORMAT_UNKNOWN;
}

static bool ensure_present_resources_locked(struct xs_cmd_queue *q, HWND hwnd,
        UINT32 width, UINT32 height, DXGI_FORMAT sc_fmt)
{
    IDXGIFactory4 *factory = NULL;
    IDXGISwapChain1 *sc1 = NULL;
    DXGI_SWAP_CHAIN_DESC1 scd;
    HRESULT hr;
    UINT i;

    if (!q->present_alloc)
    {
        hr = ID3D12Device2_CreateCommandAllocator(q->dev->host_dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void **)&q->present_alloc);
        if (FAILED(hr)) return false;
    }
    if (!q->present_cl)
    {
        hr = ID3D12Device2_CreateCommandList(q->dev->host_dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                q->present_alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&q->present_cl);
        if (FAILED(hr)) return false;
        ID3D12GraphicsCommandList_Close(q->present_cl);
    }
    if (!q->present_fence)
    {
        hr = ID3D12Device2_CreateFence(q->dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                &IID_ID3D12Fence, (void **)&q->present_fence);
        if (FAILED(hr)) return false;
    }
    if (!q->present_event)
    {
        q->present_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    }

    if (q->swapchain && q->sc_hwnd == hwnd && q->sc_width == width
            && q->sc_height == height && q->sc_format == sc_fmt)
        return true;

    destroy_swapchain_locked(q);

    hr = CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&factory);
    if (FAILED(hr) || !factory)
    {
        WARN("CreateDXGIFactory1(IDXGIFactory4) failed hr=%#x\n", (unsigned)hr);
        return false;
    }

    memset(&scd, 0, sizeof(scd));
    scd.Width = width;
    scd.Height = height;
    scd.Format = sc_fmt;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 3;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    hr = IDXGIFactory4_CreateSwapChainForHwnd(factory, (IUnknown *)q->host_queue, hwnd, &scd, NULL, NULL, &sc1);
    if (FAILED(hr) && sc_fmt != DXGI_FORMAT_R8G8B8A8_UNORM)
    {
        scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc_fmt = scd.Format;
        hr = IDXGIFactory4_CreateSwapChainForHwnd(factory, (IUnknown *)q->host_queue, hwnd, &scd, NULL, NULL, &sc1);
    }
    IDXGIFactory4_Release(factory);

    if (FAILED(hr) || !sc1)
    {
        WARN("CreateSwapChainForHwnd(hwnd=%p, %ux%u fmt=%u) failed hr=%#x\n",
                hwnd, width, height, sc_fmt, (unsigned)hr);
        return false;
    }

    hr = IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void **)&q->swapchain);
    IDXGISwapChain1_Release(sc1);
    if (FAILED(hr) || !q->swapchain)
    {
        WARN("QI IDXGISwapChain3 failed hr=%#x\n", (unsigned)hr);
        return false;
    }

    for (i = 0; i < 3; ++i)
    {
        hr = IDXGISwapChain3_GetBuffer(q->swapchain, i, &IID_ID3D12Resource, (void **)&q->sc_buffers[i]);
        if (FAILED(hr))
        {
            destroy_swapchain_locked(q);
            return false;
        }
    }

    q->sc_hwnd = hwnd;
    q->sc_width = width;
    q->sc_height = height;
    q->sc_format = sc_fmt;
    TRACE("Created PresentX IDXGISwapChain3 %p on hwnd=%p (%ux%u fmt=%u)\n",
            q->swapchain, hwnd, width, height, sc_fmt);
    return true;
}

/* Flush dirty XMem placed resources prior to submitting command lists.
 * Uses per-queue 32-slot upload allocators + wrap-around 128 MiB ring buffer so
 * DIRECT/COMPUTE/COPY queues NEVER wait on another queue's fence (zero cross-queue deadlocks!). */
static ID3D12CommandList *record_pre_submit_uploads(struct xs_cmd_queue *q, bool *locked_out, UINT32 *slot_out)
{
    D3D12_COMMAND_LIST_TYPE cl_type;
    struct xs_dirty_tex_item dirty_texs[256];
    UINT32 n_dirty, slot;
    bool recorded = false;
    bool has_uav_bufs = (q->dev->placed_uav_buf_count > 0);

    if (locked_out) *locked_out = false;
    if (slot_out) *slot_out = 0;

    cl_type = ((UINT)q->m_Type >= 4) ? D3D12_COMMAND_LIST_TYPE_COPY : q->m_Type;

    /* Single-pass sync of CPU-mapped buffers + collect dirty textures (DIRECT queues only can transition SRVs) */
    n_dirty = xs_device_collect_dirty_placed_resources(q->dev,
            (cl_type == D3D12_COMMAND_LIST_TYPE_DIRECT) ? dirty_texs : NULL,
            ARRAY_SIZE(dirty_texs));
    if (!n_dirty && !has_uav_bufs && cl_type == D3D12_COMMAND_LIST_TYPE_COPY)
        return NULL;

    EnterCriticalSection(&q->dev->upload_lock);
    has_uav_bufs = (q->dev->placed_uav_buf_count > 0);
    if (!n_dirty && !has_uav_bufs)
    {
        xs_device_sync_watched_gpu_memory(q->dev, NULL, cl_type);
        LeaveCriticalSection(&q->dev->upload_lock);
        return NULL;
    }

    slot = q->upload_slot % XS_UPLOAD_SLOTS;
    if (!q->upload_fence)
    {
        ID3D12Device2_CreateFence(q->dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                &IID_ID3D12Fence, (void **)&q->upload_fence);
    }
    if (!q->upload_event)
        q->upload_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!q->upload_alloc[slot])
    {
        if (FAILED(ID3D12Device2_CreateCommandAllocator(q->dev->host_dev, cl_type,
                &IID_ID3D12CommandAllocator, (void **)&q->upload_alloc[slot])))
        {
            LeaveCriticalSection(&q->dev->upload_lock);
            xs_device_release_dirty_tex_refs(dirty_texs, n_dirty);
            return NULL;
        }
    }
    if (!q->upload_cl[slot])
    {
        if (FAILED(ID3D12Device2_CreateCommandList(q->dev->host_dev, 0, cl_type,
                q->upload_alloc[slot], NULL, &IID_ID3D12GraphicsCommandList, (void **)&q->upload_cl[slot])))
        {
            LeaveCriticalSection(&q->dev->upload_lock);
            xs_device_release_dirty_tex_refs(dirty_texs, n_dirty);
            return NULL;
        }
        ID3D12GraphicsCommandList_Close(q->upload_cl[slot]);
    }

    /* Wait ONLY for THIS queue's slot from 32 submits ago (never another queue!). */
    if (q->upload_slot_fence_val[slot])
        wait_queue_fence(q->upload_fence, q->upload_slot_fence_val[slot], q->upload_event);

    /* Wrap the 128 MiB upload ring smoothly when > 3/4 full */
    if (q->dev->tex_upload_size && q->dev->tex_upload_head > (q->dev->tex_upload_size * 3ull) / 4ull)
        q->dev->tex_upload_head = 0;

    if (FAILED(ID3D12CommandAllocator_Reset(q->upload_alloc[slot]))
            || FAILED(ID3D12GraphicsCommandList_Reset(q->upload_cl[slot], q->upload_alloc[slot], NULL)))
    {
        LeaveCriticalSection(&q->dev->upload_lock);
        xs_device_release_dirty_tex_refs(dirty_texs, n_dirty);
        return NULL;
    }

    recorded |= xs_device_sync_watched_gpu_memory(q->dev, q->upload_cl[slot], cl_type);
    if (n_dirty)
        recorded |= xs_device_upload_placed_textures(q->dev, q->upload_cl[slot], dirty_texs, n_dirty);
    xs_device_release_dirty_tex_refs(dirty_texs, n_dirty);

    ID3D12GraphicsCommandList_Close(q->upload_cl[slot]);
    if (recorded)
    {
        q->upload_slot = (slot + 1u) % XS_UPLOAD_SLOTS;
        if (locked_out) *locked_out = true;
        if (slot_out) *slot_out = slot;
        return (ID3D12CommandList *)q->upload_cl[slot];
    }

    LeaveCriticalSection(&q->dev->upload_lock);
    return NULL;
}

/* ============================================================================
 * ID3D12CommandQueue (38-slot Scarlett Monolithic 2.4 Function Table)
 * ============================================================================ */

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
        EnterCriticalSection(&q->sc_lock);
        destroy_swapchain_locked(q);
        wait_queue_fence(q->upload_fence, q->upload_fence_val, q->upload_event);
        LeaveCriticalSection(&q->sc_lock);

        for (i = 0; i < XS_UPLOAD_SLOTS; ++i)
        {
            if (q->upload_cl[i]) ID3D12GraphicsCommandList_Release(q->upload_cl[i]);
            if (q->upload_alloc[i]) ID3D12CommandAllocator_Release(q->upload_alloc[i]);
        }
        if (q->upload_fence) ID3D12Fence_Release(q->upload_fence);
        if (q->upload_event) CloseHandle(q->upload_event);
        if (q->present_cl) ID3D12GraphicsCommandList_Release(q->present_cl);
        if (q->present_alloc) ID3D12CommandAllocator_Release(q->present_alloc);
        if (q->present_fence) ID3D12Fence_Release(q->present_fence);
        if (q->epoch_fence) ID3D12Fence_Release(q->epoch_fence);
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


/* XS_OP_TIMING (debug): print the slowest ops of a synchronously executed command list. */
/* XS_SINGLE_QUEUE=1 (diagnostic): run Xbox async-compute queues on the host DIRECT queue family, so all
 * GPU work executes in one serial stream and a hang can be attributed unambiguously. */
bool xs_single_queue_mode(void)
{
    static int mode = -1;
    if (mode < 0) { const char *e = getenv("XS_SINGLE_QUEUE"); mode = (e && e[0] && e[0] != '0') ? 1 : 0; }
    return mode;
}

static void xs_queue_dump_op_timing(struct xs_cmd_queue *q, struct xs_cmd_list *cl)
{
    static LONG s_logs = 0;
    static int s_min_ms = -1;
    UINT64 freq = 0, *ts = NULL, total;
    D3D12_RANGE rr;
    UINT32 n = cl->dbg_ts_count, k, j, top[16], ntop = 0;
    double ms;

    if (s_min_ms < 0) { const char *e = getenv("XS_OP_TIMING"); s_min_ms = (e && atoi(e) > 0) ? atoi(e) : 20; }
    if (FAILED(ID3D12CommandQueue_GetTimestampFrequency(q->host_queue, &freq)) || !freq) return;
    rr.Begin = 0; rr.End = (n + 1) * sizeof(UINT64);
    if (FAILED(ID3D12Resource_Map(cl->dbg_ts_buf, 0, &rr, (void **)&ts)) || !ts) return;
    total = (ts[n] > ts[0]) ? ts[n] - ts[0] : 0;
    ms = (double)total * 1000.0 / (double)freq;
    if (ms >= s_min_ms && InterlockedIncrement(&s_logs) <= 40)
    {
        for (k = 0; k < n; ++k)
        {
            UINT64 dk = ts[k + 1] > ts[k] ? ts[k + 1] - ts[k] : 0;
            for (j = 0; j < ntop; ++j)
            {
                UINT64 dj = ts[top[j] + 1] > ts[top[j]] ? ts[top[j] + 1] - ts[top[j]] : 0;
                if (dk > dj) break;
            }
            if (j >= ARRAY_SIZE(top)) continue;
            if (ntop < ARRAY_SIZE(top)) ntop++;
            memmove(&top[j + 1], &top[j], (ntop - 1 - j) * sizeof(top[0]));
            top[j] = k;
        }
        WARN("OP_TIMING qtype=%u f=%I64u cl=%p ops=%u gpu=%.2fms\n", (UINT)q->m_Type,
                q->dev->dbg_present_count, cl, cl->dbg_op_count, ms);
        for (j = 0; j < ntop && j < 8; ++j)
        {
            k = top[j];
            WARN("  OPT[%u] %.2fms: %c (%u,%u,%u) h0=%08x(%u) h1=%08x(%u) %s\n", k,
                    (double)(ts[k + 1] - ts[k]) * 1000.0 / (double)freq,
                    cl->dbg_ops[k].kind, cl->dbg_ops[k].a, cl->dbg_ops[k].b, cl->dbg_ops[k].c,
                    cl->dbg_ops[k].h0, cl->dbg_ops[k].sz0, cl->dbg_ops[k].h1, cl->dbg_ops[k].sz1,
                    cl->dbg_ops[k].name);
        }
    }
    rr.End = 0;
    ID3D12Resource_Unmap(cl->dbg_ts_buf, 0, &rr);
}

/* Highest device submit epoch E such that every submission with epoch <= E has completed on all queues
 * (idle queues do not constrain). Used to recycle per-frame resources only after the GPU is done. */
UINT64 xs_device_gpu_safe_epoch(struct xs_device *dev)
{
    UINT64 safe = (UINT64)dev->submit_epoch;
    LONG i, n = dev->epoch_queue_count < (LONG)ARRAY_SIZE(dev->epoch_queues) ? dev->epoch_queue_count : (LONG)ARRAY_SIZE(dev->epoch_queues);
    for (i = 0; i < n; ++i)
    {
        struct xs_cmd_queue *q = dev->epoch_queues[i];
        UINT64 done;
        if (!q || !q->epoch_fence || !q->epoch_last) continue;
        done = ID3D12Fence_GetCompletedValue(q->epoch_fence);
        if (done >= q->epoch_last) continue;
        if (done < safe) safe = done;
    }
    return safe;
}


/* Deferred GPU-timeline writes (see record_va_write): applied in submission order once the queue's dw_fence passes. */
static DWORD WINAPI xs_dw_worker_proc(void *arg)
{
    struct xs_cmd_queue *q = arg;
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    for (;;)
    {
        struct xs_dwrite_batch b;
        UINT32 i;
        EnterCriticalSection(&q->dw_lock);
        if (!q->dw_batch_count)
        {
            LeaveCriticalSection(&q->dw_lock);
            WaitForSingleObject(q->dw_work_event, INFINITE);
            continue;
        }
        b = q->dw_batches[0];
        LeaveCriticalSection(&q->dw_lock);
        if (ID3D12Fence_GetCompletedValue(q->dw_fence) < b.fence_value)
        {
            if (ev && SUCCEEDED(ID3D12Fence_SetEventOnCompletion(q->dw_fence, b.fence_value, ev)))
                WaitForSingleObject(ev, INFINITE);
            else
                while (ID3D12Fence_GetCompletedValue(q->dw_fence) < b.fence_value) Sleep(1);
        }
        for (i = 0; i < b.n; ++i)
            xs_apply_va_write(q->dev, b.w[i].va, b.w[i].val, b.w[i].size);
        HeapFree(GetProcessHeap(), 0, b.w);
        EnterCriticalSection(&q->dw_lock);
        memmove(&q->dw_batches[0], &q->dw_batches[1], (q->dw_batch_count - 1) * sizeof(q->dw_batches[0]));
        q->dw_batch_count--;
        LeaveCriticalSection(&q->dw_lock);
    }
    return 0;
}

void xs_queue_defer_writes(struct xs_cmd_queue *q, struct xs_cmd_list *const *lists, UINT count)
{
    UINT32 total = 0, k = 0, i;
    struct xs_dwrite *w;
    for (i = 0; i < count; ++i) if (lists[i]) total += lists[i]->dw_count;
    if (!total) return;
    if (!q->dw_fence || !(w = HeapAlloc(GetProcessHeap(), 0, total * sizeof(*w))))
    {
        /* no fence: fall back to immediate application after submission */
        for (i = 0; i < count; ++i)
            if (lists[i]) { UINT32 j; for (j = 0; j < lists[i]->dw_count; ++j)
                xs_apply_va_write(q->dev, lists[i]->dw[j].va, lists[i]->dw[j].val, lists[i]->dw[j].size); }
        return;
    }
    for (i = 0; i < count; ++i)
        if (lists[i] && lists[i]->dw_count)
        {
            memcpy(w + k, lists[i]->dw, lists[i]->dw_count * sizeof(*w));
            k += lists[i]->dw_count;
        }
    EnterCriticalSection(&q->dw_lock);
    if (q->dw_batch_count == q->dw_batch_cap)
    {
        UINT32 nc = q->dw_batch_cap ? q->dw_batch_cap * 2 : 64;
        struct xs_dwrite_batch *nb = q->dw_batches ? HeapReAlloc(GetProcessHeap(), 0, q->dw_batches, nc * sizeof(*nb))
                : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*nb));
        if (!nb)
        {
            LeaveCriticalSection(&q->dw_lock);
            for (i = 0; i < total; ++i) xs_apply_va_write(q->dev, w[i].va, w[i].val, w[i].size);
            HeapFree(GetProcessHeap(), 0, w);
            return;
        }
        q->dw_batches = nb;
        q->dw_batch_cap = nc;
    }
    q->dw_batches[q->dw_batch_count].fence_value = ++q->dw_val;
    q->dw_batches[q->dw_batch_count].w = w;
    q->dw_batches[q->dw_batch_count].n = total;
    q->dw_batch_count++;
    ID3D12CommandQueue_Signal(q->host_queue, q->dw_fence, q->dw_val);
    LeaveCriticalSection(&q->dw_lock);
    SetEvent(q->dw_work_event);
}

static void WINAPI xs_cq_ExecuteCommandLists(struct xs_cmd_queue *q, UINT count, struct xs_cmd_list *const *lists)
{
    ID3D12CommandList *stack_cls[33];
    ID3D12CommandList **host_cls = stack_cls;
    ID3D12CommandList *upload_cl;
    bool upload_locked = false;
    UINT32 upload_slot = 0;
    UINT i, n = 0;

    if (!q->host_queue) return;

    upload_cl = record_pre_submit_uploads(q, &upload_locked, &upload_slot);
    if (count + 1 > 33)
    {
        host_cls = HeapAlloc(GetProcessHeap(), 0, (count + 1) * sizeof(*host_cls));
        if (!host_cls)
        {
            if (upload_locked) LeaveCriticalSection(&q->dev->upload_lock);
            return;
        }
    }

    if (upload_cl)
        host_cls[n++] = upload_cl;
    for (i = 0; i < count && lists; ++i)
    {
        if (lists[i] && lists[i]->host_cl)
            host_cls[n++] = (ID3D12CommandList *)lists[i]->host_cl;
    }

    if (n)
    {
        static int s_sync_cl = -1;
        if (getenv("XS_DUMP_FRAME") && q->dev->dbg_present_count >= 798 && q->dev->dbg_present_count <= 812)
            WARN("EXEC qtype=%u f=%I64u n=%u upload_cl=%p\n", (UINT)q->m_Type, q->dev->dbg_present_count, n, upload_cl);
        if (s_sync_cl < 0)
        {
            const char *e = getenv("XS_SYNC_CL");
            if (e && e[0]) { int v = atoi(e); s_sync_cl = (v > 0) ? v : 0; }
            else s_sync_cl = 0;
        }
        if (s_sync_cl && (((s_sync_cl == 1 || s_sync_cl == 2) && q->dev->in_3d_world)
                    || (s_sync_cl == 3 && q->dev->in_3d_world >= 2)
                    || (s_sync_cl > 3 && q->dev->dbg_present_count >= (UINT64)s_sync_cl))
                && ((q->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT && !getenv("XS_SYNC_COMPUTE_ONLY"))
                    || (s_sync_cl != 2 && q->m_Type == D3D12_COMMAND_LIST_TYPE_COMPUTE)))
        {
            if (!q->sync_fence)
            {
                ID3D12Device2_CreateFence(q->dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                        &IID_ID3D12Fence, (void **)&q->sync_fence);
                q->sync_event = CreateEventW(NULL, FALSE, FALSE, NULL);
            }
            if (getenv("XS_SUBMIT_LOG"))
            {
                char buf[400]; int o = 0; UINT si;
                for (si = 0; si < count && lists && o < 360; ++si)
                    if (lists[si]) o += snprintf(buf + o, sizeof(buf) - o, " %#x(%u)", lists[si]->ckpt_serial, lists[si]->ckpt_count);
                ERR("SYNC_SUBMIT q=%u f=%I64u upload=%u lists:%s\n", (UINT)q->m_Type, q->dev->dbg_present_count, upload_cl != NULL, buf);
            }
            static SRWLOCK s_serial_lock = SRWLOCK_INIT; /* XS_SERIAL_CL debug: one CL on the GPU at a time */
            static int s_serial = -1;
            if (s_serial < 0) s_serial = getenv("XS_SERIAL_CL") ? 1 : 0;
            if (upload_cl)
            {
                ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, 1, &upload_cl);
            }
            for (i = 0; i < count && lists; ++i)
            {
                ID3D12CommandList *one;
                HRESULT rem = S_OK;
                DWORD wr = WAIT_OBJECT_0;
                if (!lists[i] || !lists[i]->host_cl) continue;
                if (s_serial) AcquireSRWLockExclusive(&s_serial_lock);
                xs_cl_dbg_poison_breadcrumb(lists[i]);
                one = (ID3D12CommandList *)lists[i]->host_cl;
                ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, 1, &one);
                if (q->sync_fence && q->sync_event)
                {
                    UINT64 v = ++q->sync_fence_val;
                    ID3D12CommandQueue_Signal(q->host_queue, q->sync_fence, v);
                    if (ID3D12Fence_GetCompletedValue(q->sync_fence) < v)
                    {
                        ULONGLONG t0 = GetTickCount64(), dt;
                        ID3D12Fence_SetEventOnCompletion(q->sync_fence, v, q->sync_event);
                        wr = WaitForSingleObject(q->sync_event, 4000);
                        dt = GetTickCount64() - t0;
                        if (wr == WAIT_OBJECT_0 && lists[i]->dbg_ts_count && lists[i]->dbg_ts_buf)
                            xs_queue_dump_op_timing(q, lists[i]);
                        if (q->dev->in_3d_world && lists[i]->dbg_op_count >= 12 && lists[i]->dbg_ops[11].h0 == 0xe006fc6eu)
                            WARN("E0_CL_DONE wr=%lu dt=%I64ums ops=%u\n", (unsigned long)wr, dt, lists[i]->dbg_op_count);
                        if (q->dev->in_3d_world && dt >= 150)
                        {
                            static LONG s_slow_cl_logs = 0;
                            if (InterlockedIncrement(&s_slow_cl_logs) <= 8)
                            {
                                UINT k;
                                WARN("SLOW_CL qtype=%u f=%I64u cl=%p dt=%I64ums ops=%u\n",
                                        (UINT)q->m_Type, q->dev->dbg_present_count, lists[i], dt, lists[i]->dbg_op_count);
                                for (k = 0; k < lists[i]->dbg_op_count && k < 80; ++k)
                                    WARN("  SOP[%u]: %c (%u,%u,%u) h0=%08x(%u) h1=%08x(%u) %s\n", k,
                                            lists[i]->dbg_ops[k].kind, lists[i]->dbg_ops[k].a, lists[i]->dbg_ops[k].b,
                                            lists[i]->dbg_ops[k].c, lists[i]->dbg_ops[k].h0, lists[i]->dbg_ops[k].sz0,
                                            lists[i]->dbg_ops[k].h1, lists[i]->dbg_ops[k].sz1, lists[i]->dbg_ops[k].name);
                            }
                        }
                    }
                }
                rem = ID3D12Device2_GetDeviceRemovedReason(q->dev->host_dev);
                if (wr != WAIT_OBJECT_0 || rem != S_OK)
                {
                    static int s_logged_hang = 0;
                    if (!s_logged_hang)
                    {
                        UINT k;
                        s_logged_hang = 1;
                        WARN("HANG_CL qtype=%u present=%I64u cl=%p wr=%lu rem=%#x ops=%u breadcrumb=%u\n",
                                (UINT)q->m_Type, q->dev->dbg_present_count, lists[i], (unsigned long)wr,
                                (unsigned)rem, lists[i]->dbg_op_count, xs_cl_dbg_read_breadcrumb(lists[i]));
                        for (k = 0; k < lists[i]->dbg_op_count; ++k)
                            WARN("  OP[%u]: %c (%u,%u,%u) h0=%08x(%u) h1=%08x(%u) %s\n", k,
                                    lists[i]->dbg_ops[k].kind, lists[i]->dbg_ops[k].a, lists[i]->dbg_ops[k].b,
                                    lists[i]->dbg_ops[k].c, lists[i]->dbg_ops[k].h0, lists[i]->dbg_ops[k].sz0,
                                    lists[i]->dbg_ops[k].h1, lists[i]->dbg_ops[k].sz1, lists[i]->dbg_ops[k].name);
                    }
                }
                if (s_serial) ReleaseSRWLockExclusive(&s_serial_lock);
            }
        }
        else
        {
            ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, n, host_cls);
            if (q->dev->in_3d_world && getenv("XS_REC_OPS"))
            {
                static int s_dumped_devlost = 0;
                if (!s_dumped_devlost && ID3D12Device2_GetDeviceRemovedReason(q->dev->host_dev) != S_OK)
                {
                    s_dumped_devlost = 1;
                    WARN("DEVLOST_AT qtype=%u present=%I64u count=%u\n", (UINT)q->m_Type, q->dev->dbg_present_count, count);
                }
                if (!s_dumped_devlost && q->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
                {
                    for (i = 0; i < count && lists; ++i)
                    {
                        if (lists[i] && lists[i]->dbg_op_count >= 20)
                        {
                            UINT k;
                            WARN("SUB_DIRECT_CL present=%I64u cl=%p ops=%u\n",
                                    q->dev->dbg_present_count, lists[i], lists[i]->dbg_op_count);
                            for (k = 0; k < lists[i]->dbg_op_count && k < 80; ++k)
                                WARN("  OP[%u]: %c (%u,%u,%u) h0=%08x(%u) %s\n", k,
                                        lists[i]->dbg_ops[k].kind, lists[i]->dbg_ops[k].a,
                                        lists[i]->dbg_ops[k].b, lists[i]->dbg_ops[k].c,
                                        lists[i]->dbg_ops[k].h0, lists[i]->dbg_ops[k].sz0,
                                        lists[i]->dbg_ops[k].name);
                        }
                    }
                }
            }
        }
        xs_device_mark_transient_submitted(q->dev, q->host_queue);
        if (q->epoch_fence)
        {
            UINT64 e;
            AcquireSRWLockExclusive(&q->epoch_lock);
            e = (UINT64)InterlockedIncrement64(&q->dev->submit_epoch);
            ID3D12CommandQueue_Signal(q->host_queue, q->epoch_fence, e);
            q->epoch_last = e;
            ReleaseSRWLockExclusive(&q->epoch_lock);
        }
    }
    if (lists) xs_queue_defer_writes(q, lists, count); /* GPU-timeline label writes, applied after completion */
    if (lists) xs_queue_stage_check(q->dev, lists, count);
    if (upload_cl && q->upload_fence)
    {
        UINT64 fv = ++q->upload_fence_val;
        q->upload_slot_fence_val[upload_slot] = fv;
        ID3D12CommandQueue_Signal(q->host_queue, q->upload_fence, fv);
    }
    if (upload_locked)
        LeaveCriticalSection(&q->dev->upload_lock);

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
static HRESULT WINAPI xs_cq_SignalX(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val, UINT flush) { return xs_cq_Signal(q, f, val); }
static void WINAPI xs_cq_InvalidateGraphicsTLBX(struct xs_cmd_queue *q) {}
static void WINAPI xs_cq_KickoffX(struct xs_cmd_queue *q) {}

static void WINAPI xs_cq_GetDesc(struct xs_cmd_queue *q, D3D12_COMMAND_QUEUE_DESC *desc)
{
    if (desc) *desc = q->desc;
}

struct xs_page_range
{
    UINT32 kind;  /* 0=pool[start..start+count), 1=repeat pool[start], 2=unmap, 3=skip */
    UINT32 start;
    UINT32 count;
};

struct xs_page_batch
{
    UINT64                      destination;
    UINT32                      count;
    const struct xs_page_range *ranges;
};

struct xs_nt_page_copy_op
{
    UINT64 dst_va;
    UINT64 src_va;
    UINT64 page_count;
    UINT64 flags;
};

typedef LONG (WINAPI *PFN_NtDirectGraphicsCall)(ULONG, void *, ULONG, void *, ULONG);

static PFN_NtDirectGraphicsCall get_nt_direct_graphics_call(void)
{
    static PFN_NtDirectGraphicsCall s_fn;
    static LONG s_init;
    if (!s_init)
    {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) s_fn = (PFN_NtDirectGraphicsCall)GetProcAddress(ntdll, "NtDirectGraphicsCall");
        InterlockedExchange(&s_init, 1);
    }
    return s_fn;
}

static void mark_remapped_resources_dirty(struct xs_device *dev, UINT64 dst_va, UINT64 len_bytes)
{
    xs_device_mark_va_range_dirty(dev, dst_va, len_bytes);
}

static HRESULT WINAPI xs_cq_CopyPageMappingsBatchX(struct xs_cmd_queue *q, UINT bc, const void *b_ptr,
        UINT64 sp, UINT spc, UINT fl)
{
    const struct xs_page_batch *batches = (const struct xs_page_batch *)b_ptr;
    PFN_NtDirectGraphicsCall pfn = get_nt_direct_graphics_call();
    struct xs_nt_page_copy_op stack_ops[64];
    struct xs_nt_page_copy_op *ops = stack_ops;
    UINT32 op_cap = ARRAY_SIZE(stack_ops), op_cnt = 0;
    UINT bi, ri;

    if (!pfn || !batches || !bc) return S_OK;

    for (bi = 0; bi < bc; ++bi)
    {
        const struct xs_page_batch *b = &batches[bi];
        UINT64 at = b->destination;
        UINT64 batch_len = 0;

        if (!b->ranges || !b->count) continue;
        for (ri = 0; ri < b->count; ++ri)
        {
            const struct xs_page_range *r = &b->ranges[ri];
            UINT64 len = (UINT64)r->count * 0x10000ull;
            struct xs_nt_page_copy_op op;
            bool emit = false;

            if (!r->count) continue;
            if (r->kind == 0 && (UINT64)r->start + r->count <= spc)
            {
                op.dst_va = at;
                op.src_va = sp + (UINT64)r->start * 0x10000ull;
                op.page_count = r->count;
                op.flags = 0;
                emit = true;
            }
            else if (r->kind == 1 && (UINT64)r->start + 1u <= spc)
            {
                op.dst_va = at;
                op.src_va = sp + (UINT64)r->start * 0x10000ull;
                op.page_count = r->count;
                op.flags = 1;
                emit = true;
            }
            else if (r->kind == 2)
            {
                op.dst_va = at;
                op.src_va = 0;
                op.page_count = r->count;
                op.flags = 0;
                emit = true;
            }

            if (emit)
            {
                if (op_cnt == op_cap)
                {
                    UINT32 ncap = op_cap * 2u;
                    struct xs_nt_page_copy_op *narr = (ops == stack_ops)
                            ? HeapAlloc(GetProcessHeap(), 0, ncap * sizeof(*narr))
                            : HeapReAlloc(GetProcessHeap(), 0, ops, ncap * sizeof(*narr));
                    if (!narr) break;
                    if (ops == stack_ops)
                        memcpy(narr, stack_ops, op_cnt * sizeof(*narr));
                    ops = narr;
                    op_cap = ncap;
                }
                ops[op_cnt++] = op;
            }
            at += len;
            batch_len += len;
        }
    }

    if (op_cnt)
    {
        pfn(0x001500C0u, ops, (ULONG)(op_cnt * sizeof(ops[0])), NULL, 0);
        for (bi = 0; bi < bc; ++bi)
        {
            const struct xs_page_batch *b = &batches[bi];
            UINT64 batch_len = 0;
            if (!b->ranges || !b->count) continue;
            for (ri = 0; ri < b->count; ++ri)
                batch_len += (UINT64)b->ranges[ri].count * 0x10000ull;
            if (batch_len)
                mark_remapped_resources_dirty(q->dev, b->destination, batch_len);
        }
    }

    if (ops != stack_ops)
        HeapFree(GetProcessHeap(), 0, ops);
    return S_OK;
}

static HRESULT WINAPI xs_cq_CopyPageMappingsX(struct xs_cmd_queue *q, UINT64 d, UINT rc, const void *r,
        UINT64 sp, UINT spc, UINT fl)
{
    struct xs_page_batch b;
    b.destination = d;
    b.count = rc;
    b.ranges = (const struct xs_page_range *)r;
    return xs_cq_CopyPageMappingsBatchX(q, 1, &b, sp, spc, fl);
}

static HRESULT WINAPI xs_cq_ClearPageMappingsX(struct xs_cmd_queue *q, UINT64 d, UINT pc, UINT fl)
{
    struct xs_page_range r;
    struct xs_page_batch b;
    if (!pc) return S_OK;
    r.kind = 2;
    r.start = 0;
    r.count = pc;
    b.destination = d;
    b.count = 1;
    b.ranges = &r;
    return xs_cq_CopyPageMappingsBatchX(q, 1, &b, 0, 0, fl);
}

/* [32] PresentX: Bridges Scarlett display plane directly to live IDXGISwapChain3::Present */
static HRESULT WINAPI xs_cq_PresentX(struct xs_cmd_queue *q, UINT plane_count,
        const D3D12XBOX_PRESENT_PLANE_PARAMETERS *planes, const D3D12XBOX_PRESENT_PARAMETERS *params)
{
    struct xs_resource *src = NULL;
    HWND hwnd;
    UINT32 w, h;
    DXGI_FORMAT sc_fmt;
    UINT bb_idx;
    ID3D12Resource *bb;
    D3D12_RESOURCE_BARRIER barriers[2];
    UINT nb = 0;
    HRESULT hr = S_OK;

    q->present_count++;
    if (q->dev) xs_diag_dump(q->dev);
    if (q->dev)
    {
        q->dev->dbg_present_count = q->present_count;
        xs_device_on_frame_present(q->dev);
    }
    xs_device_drain_retired_resources(q->dev, false);
    if (!plane_count || !planes || !planes[0].ResourceCount || !planes[0].ppResources)
        return S_OK;

    src = planes[0].ppResources[0];
    if (!src || !src->host_res)
        return S_OK;

    hwnd = find_title_hwnd();
    if (!hwnd)
    {
        TRACE("PresentX frame=%I64u: no visible HWND yet, skipping swapchain blit\n", q->present_count);
        return S_OK;
    }

    w = (UINT32)(src->desc.Width ? src->desc.Width : 1280);
    h = src->desc.Height ? src->desc.Height : 720;
    sc_fmt = pick_swapchain_format(src->desc.Format);
    if (q->dev->in_3d_world || (q->present_count % 100ull) == 0ull)
        WARN("PRESENT_HB f=%I64u in3d=%ld (%ux%u fmt=%u)\n",
                q->present_count, (long)q->dev->in_3d_world, w, h, (UINT)src->desc.Format);
    if ((q->present_count % 50ull) == 0ull) xs_dbg_alloc_dump();

    EnterCriticalSection(&q->sc_lock);
    if (!ensure_present_resources_locked(q, hwnd, w, h, sc_fmt))
    {
        LeaveCriticalSection(&q->sc_lock);
        return S_OK;
    }

    wait_queue_fence(q->present_fence, q->present_fence_val, q->present_event);

    bb_idx = IDXGISwapChain3_GetCurrentBackBufferIndex(q->swapchain);
    if (bb_idx >= 3 || !q->sc_buffers[bb_idx])
    {
        LeaveCriticalSection(&q->sc_lock);
        return S_OK;
    }
    bb = q->sc_buffers[bb_idx];

    if (SUCCEEDED(ID3D12CommandAllocator_Reset(q->present_alloc))
            && SUCCEEDED(ID3D12GraphicsCommandList_Reset(q->present_cl, q->present_alloc, NULL)))
    {
        D3D12_RESOURCE_STATES orig_src_state = src->current_state;

        memset(barriers, 0, sizeof(barriers));
        barriers[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[nb].Transition.pResource = bb;
        barriers[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barriers[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barriers[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        nb++;

        if (orig_src_state != D3D12_RESOURCE_STATE_COPY_SOURCE)
        {
            barriers[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[nb].Transition.pResource = src->host_res;
            barriers[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barriers[nb].Transition.StateBefore = orig_src_state;
            barriers[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            nb++;
        }
        ID3D12GraphicsCommandList_ResourceBarrier(q->present_cl, nb, barriers);

        /* Copy plane 0 into swapchain backbuffer */
        if (src->desc.Width == q->sc_width && src->desc.Height == q->sc_height
                && src->desc.SampleDesc.Count <= 1)
        {
            ID3D12GraphicsCommandList_CopyResource(q->present_cl, bb, src->host_res);
        }
        else
        {
            D3D12_TEXTURE_COPY_LOCATION dloc = {0}, sloc = {0};
            D3D12_BOX box = { 0, 0, 0,
                    (UINT)(src->desc.Width < q->sc_width ? src->desc.Width : q->sc_width),
                    (UINT)(src->desc.Height < q->sc_height ? src->desc.Height : q->sc_height), 1 };
            dloc.pResource = bb;
            dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sloc.pResource = src->host_res;
            sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            ID3D12GraphicsCommandList_CopyTextureRegion(q->present_cl, &dloc, 0, 0, 0, &sloc, &box);
        }

        nb = 0;
        barriers[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[nb].Transition.pResource = bb;
        barriers[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barriers[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barriers[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        nb++;

        if (orig_src_state != D3D12_RESOURCE_STATE_COPY_SOURCE)
        {
            barriers[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[nb].Transition.pResource = src->host_res;
            barriers[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barriers[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barriers[nb].Transition.StateAfter = orig_src_state;
            nb++;
        }
        ID3D12GraphicsCommandList_ResourceBarrier(q->present_cl, nb, barriers);

        if (SUCCEEDED(ID3D12GraphicsCommandList_Close(q->present_cl)))
        {
            ID3D12CommandList *cl_ptr = (ID3D12CommandList *)q->present_cl;
            if (getenv("XS_DUMP_FRAME") && q->present_count >= 795 && q->present_count <= 820)
                WARN("PRESENTX f=%I64u planes=%u rcnt=%u src=%p state=%#x bb=%u %ux%u fmt=%u\n",
                        q->present_count, plane_count, planes[0].ResourceCount, src,
                        (UINT)orig_src_state, bb_idx, w, h, (UINT)src->desc.Format);
            ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, 1, &cl_ptr);
            hr = IDXGISwapChain3_Present(q->swapchain, getenv("XS_PRESENT_SYNC") ? (UINT)atoi(getenv("XS_PRESENT_SYNC")) : 1u, 0);
            if (q->present_fence)
                ID3D12CommandQueue_Signal(q->host_queue, q->present_fence, ++q->present_fence_val);
        }
    }
    LeaveCriticalSection(&q->sc_lock);

    if (q->present_count <= 5 || (q->present_count % 120) == 0)
        TRACE("PresentX frame=%I64u src=%p (%ux%u fmt=%u state=%#x) -> IDXGISwapChain3::Present hr=%#x\n",
                q->present_count, src, w, h, sc_fmt, src->current_state, (unsigned)hr);
    return S_OK;
}

static HRESULT WINAPI xs_cq_SetHDRToneMapperX(struct xs_cmd_queue *q, struct xs_resource *r) { return S_OK; }
static HRESULT WINAPI xs_cq_Signal2X(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val, void *bop, void *top) { return xs_cq_Signal(q, f, val); }
static void WINAPI xs_cq_ExecuteCommandLists2X(struct xs_cmd_queue *q, UINT count,
        struct xs_cmd_list *const *lists, UINT64 token, UINT flags)
{
    xs_cq_ExecuteCommandLists(q, count, lists);
}
static HRESULT WINAPI xs_cq_EnableLiveDebuggingX(struct xs_cmd_queue *q, void *p) { return S_OK; }
static HRESULT WINAPI xs_cq_WaitX(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val, void *top) { return xs_cq_Wait(q, f, val); }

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
    if (host_desc.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE && xs_single_queue_mode())
        host_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    host_desc.Flags &= D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    host_desc.NodeMask = 0;

    hr = ID3D12Device2_CreateCommandQueue(dev->host_dev, &host_desc,
            &IID_ID3D12CommandQueue, (void **)&q->host_queue);
    if (FAILED(hr))
    {
        xs_cq_Release(q);
        return hr;
    }
    InitializeCriticalSection(&q->dw_lock);
    if (SUCCEEDED(ID3D12Device2_CreateFence(dev->host_dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
            (void **)&q->dw_fence)))
    {
        q->dw_work_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        q->dw_thread = CreateThread(NULL, 0, xs_dw_worker_proc, q, 0, NULL);
        if (!q->dw_work_event || !q->dw_thread)
        {
            ID3D12Fence_Release(q->dw_fence);
            q->dw_fence = NULL;
        }
    }
    if (SUCCEEDED(ID3D12Device2_CreateFence(dev->host_dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
            (void **)&q->epoch_fence)))
    {
        LONG n = InterlockedIncrement(&dev->epoch_queue_count) - 1;
        if (n < (LONG)ARRAY_SIZE(dev->epoch_queues)) dev->epoch_queues[n] = q;
        else { ID3D12Fence_Release(q->epoch_fence); q->epoch_fence = NULL; }
    }

    *out = q;
    return S_OK;
}

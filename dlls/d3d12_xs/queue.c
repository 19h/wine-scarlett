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
        WaitForSingleObject(ev, 5000);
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

/* Flush dirty XMem placed resources prior to submitting command lists */
static ID3D12CommandList *record_pre_submit_uploads(struct xs_cmd_queue *q)
{
    D3D12_COMMAND_LIST_TYPE cl_type;
    bool need_gpu_upload;

    /* First sync all CPU-mapped placed buffers immediately and see if any textures need GPU copies */
    need_gpu_upload = xs_device_flush_dirty_placed_resources(q->dev, NULL);
    if (!need_gpu_upload)
        return NULL;

    cl_type = ((UINT)q->m_Type >= 4) ? D3D12_COMMAND_LIST_TYPE_COPY : q->m_Type;
    if (cl_type == D3D12_COMMAND_LIST_TYPE_BUNDLE)
        return NULL;

    EnterCriticalSection(&q->sc_lock);
    if (!q->upload_alloc)
    {
        if (FAILED(ID3D12Device2_CreateCommandAllocator(q->dev->host_dev, cl_type,
                &IID_ID3D12CommandAllocator, (void **)&q->upload_alloc)))
        {
            LeaveCriticalSection(&q->sc_lock);
            return NULL;
        }
    }
    if (!q->upload_cl)
    {
        if (FAILED(ID3D12Device2_CreateCommandList(q->dev->host_dev, 0, cl_type,
                q->upload_alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&q->upload_cl)))
        {
            LeaveCriticalSection(&q->sc_lock);
            return NULL;
        }
        ID3D12GraphicsCommandList_Close(q->upload_cl);
    }
    if (!q->upload_fence)
    {
        ID3D12Device2_CreateFence(q->dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                &IID_ID3D12Fence, (void **)&q->upload_fence);
    }
    if (!q->upload_event)
        q->upload_event = CreateEventW(NULL, FALSE, FALSE, NULL);

    wait_queue_fence(q->upload_fence, q->upload_fence_val, q->upload_event);
    if (FAILED(ID3D12CommandAllocator_Reset(q->upload_alloc))
            || FAILED(ID3D12GraphicsCommandList_Reset(q->upload_cl, q->upload_alloc, NULL)))
    {
        LeaveCriticalSection(&q->sc_lock);
        return NULL;
    }

    if (xs_device_flush_dirty_placed_resources(q->dev, q->upload_cl))
    {
        ID3D12GraphicsCommandList_Close(q->upload_cl);
        LeaveCriticalSection(&q->sc_lock);
        return (ID3D12CommandList *)q->upload_cl;
    }

    ID3D12GraphicsCommandList_Close(q->upload_cl);
    LeaveCriticalSection(&q->sc_lock);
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
        EnterCriticalSection(&q->sc_lock);
        destroy_swapchain_locked(q);
        wait_queue_fence(q->upload_fence, q->upload_fence_val, q->upload_event);
        LeaveCriticalSection(&q->sc_lock);

        if (q->upload_cl) ID3D12GraphicsCommandList_Release(q->upload_cl);
        if (q->upload_alloc) ID3D12CommandAllocator_Release(q->upload_alloc);
        if (q->upload_fence) ID3D12Fence_Release(q->upload_fence);
        if (q->upload_event) CloseHandle(q->upload_event);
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
    ID3D12CommandList *stack_cls[33];
    ID3D12CommandList **host_cls = stack_cls;
    ID3D12CommandList *upload_cl;
    UINT i, n = 0;

    if (!q->host_queue) return;

    upload_cl = record_pre_submit_uploads(q);
    if (count + 1 > 33)
    {
        host_cls = HeapAlloc(GetProcessHeap(), 0, (count + 1) * sizeof(*host_cls));
        if (!host_cls) return;
    }

    if (upload_cl)
        host_cls[n++] = upload_cl;
    for (i = 0; i < count && lists; ++i)
    {
        if (lists[i] && lists[i]->host_cl)
            host_cls[n++] = (ID3D12CommandList *)lists[i]->host_cl;
    }

    if (n) ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, n, host_cls);
    if (upload_cl && q->upload_fence)
        ID3D12CommandQueue_Signal(q->host_queue, q->upload_fence, ++q->upload_fence_val);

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

static HRESULT WINAPI xs_cq_CopyPageMappingsX(struct xs_cmd_queue *q, UINT64 d, UINT rc, const void *r, UINT64 sp, UINT spc, UINT fl) { return S_OK; }
static HRESULT WINAPI xs_cq_ClearPageMappingsX(struct xs_cmd_queue *q, UINT64 d, UINT pc, UINT fl) { return S_OK; }
static HRESULT WINAPI xs_cq_CopyPageMappingsBatchX(struct xs_cmd_queue *q, UINT bc, const void *b, UINT64 sp, UINT spc, UINT fl) { return S_OK; }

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

        /* Flush any dirty CPU-backed textures prior to blit */
        xs_device_flush_dirty_placed_resources(q->dev, q->present_cl);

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
            ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, 1, &cl_ptr);
            hr = IDXGISwapChain3_Present(q->swapchain, 0, 0);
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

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
#include "fence_wait.h"
#include "wine/exception.h"
#include "wine/unixlib.h"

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

/* Record the actual interval rather than charging the whole elapsed
 * time to the frame that happened to collect the counter. */
void xs_log_upload_interval(const char *name, LONG64 start, LONG64 end)
{
    LARGE_INTEGER freq;

    QueryPerformanceFrequency(&freq);
    if (end - start >= freq.QuadPart / 20000 || !strcmp(name, "XS_FT_UPLOADS"))
        WARN("CPUZONE %s %I64d %I64d\n", name, start, end);
}

LONG64 xs_ft_ticks[XS_FT_COUNT];
LONG   xs_ft_calls[XS_FT_COUNT];
struct xs_ft_recording_shard xs_ft_recording[XS_FT_RECORDING_SHARDS];

static void xs_ft_take(enum xs_ft_kind kind, LONG64 *ticks, LONG *calls)
{
    UINT32 i, slot = kind == XS_FT_DRAW ? 0 : 1;

    *ticks = __atomic_exchange_n(&xs_ft_ticks[kind], 0, __ATOMIC_SEQ_CST);
    *calls = InterlockedExchange(&xs_ft_calls[kind], 0);
    if (kind == XS_FT_DRAW || kind == XS_FT_STAGE)
        for (i = 0; i < XS_FT_RECORDING_SHARDS; ++i)
        {
            *ticks += __atomic_exchange_n(&xs_ft_recording[i].ticks[slot], 0, __ATOMIC_RELAXED);
            *calls += __atomic_exchange_n(&xs_ft_recording[i].calls[slot], 0, __ATOMIC_RELAXED);
        }
}

static PFN_vkd3d_fence_set_completion_callback xs_set_fence_callback;

static BOOL CALLBACK xs_load_fence_callback(INIT_ONCE *once, void *param, void **context)
{
    xs_set_fence_callback = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"),
            "vkd3d_fence_set_completion_callback");
    return TRUE;
}

static PFN_vkd3d_fence_set_completion_callback xs_get_fence_callback(void)
{
    static INIT_ONCE init = INIT_ONCE_STATIC_INIT;

    InitOnceExecuteOnce(&init, xs_load_fence_callback, NULL, NULL);
    return xs_set_fence_callback;
}

DWORD xs_wait_fence(ID3D12Fence *fence, UINT64 val, DWORD timeout)
{
    return xs_wait_timed_fence(fence, val, timeout, xs_get_fence_callback());
}

static bool wait_queue_fence(ID3D12Fence *fence, UINT64 val)
{
    UINT64 completed;
    LONG64 ft0;
    DWORD wr;

    if (!val) return true;
    if (!fence) return false;
    completed = ID3D12Fence_GetCompletedValue(fence);
    if (completed >= val) return completed != ~(UINT64)0;

    ft0 = xs_ft_now();
    wr = xs_wait_fence(fence, val, 5000);
    xs_ft_add(XS_FT_FENCE_WAIT, ft0);
    if (wr == WAIT_TIMEOUT)
        WARN("wait_queue_fence timeout wr=%lu cur=%I64u want=%I64u\n",
                (unsigned long)wr, ID3D12Fence_GetCompletedValue(fence), val);
    return wr == WAIT_OBJECT_0;
}

static void destroy_swapchain_locked(struct xs_cmd_queue *q)
{
    UINT i;
    for (i = 0; i < ARRAY_SIZE(q->present_slots); ++i)
    {
        struct xs_present_slot *slot = &q->present_slots[i];

        if (slot->source) IUnknown_Release((IUnknown *)slot->source);
        if (slot->buffer) ID3D12Resource_Release(slot->buffer);
        slot->source = NULL;
        slot->buffer = NULL;
        slot->fence_value = 0;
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
        UINT32 width, UINT32 height, DXGI_FORMAT sc_fmt, bool direct_present)
{
    HRESULT (WINAPI *create_source)(IDXGIFactory4 *, ID3D12CommandQueue *, HWND,
            const DXGI_SWAP_CHAIN_DESC1 *, IDXGISwapChain1 **) = NULL;
    IDXGIFactory4 *factory = NULL;
    IDXGISwapChain1 *sc1 = NULL;
    DXGI_SWAP_CHAIN_DESC1 scd;
    HRESULT hr;
    UINT i;

    if (!q->present_fence)
    {
        hr = ID3D12Device2_CreateFence(q->dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                &IID_ID3D12Fence, (void **)&q->present_fence);
        if (FAILED(hr)) return false;
    }

    if (q->swapchain && q->sc_hwnd == hwnd && q->sc_width == width
            && q->sc_height == height && q->sc_format == sc_fmt)
        return true;

    if (!wait_queue_fence(q->present_fence, q->present_fence_val)) return false;
    destroy_swapchain_locked(q);

    hr = CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&factory);
    if (FAILED(hr) || !factory)
    {
        WARN("CreateDXGIFactory1(IDXGIFactory4) failed hr=%#x\n", (unsigned)hr);
        return false;
    }
    if (xs_dlssg_is_active(q->dev))
        xs_dlssg_upgrade_factory(q->dev, &factory);

    memset(&scd, 0, sizeof(scd));
    scd.Width = width;
    scd.Height = height;
    scd.Format = sc_fmt;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = ARRAY_SIZE(q->present_slots);
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    if (direct_present)
        create_source = (void *)GetProcAddress(GetModuleHandleW(L"dxgi.dll"), "WineDXGICreateSourceSwapChain");
    if (create_source)
        hr = create_source(factory, q->host_queue, hwnd, &scd, &sc1);
    else
        hr = IDXGIFactory4_CreateSwapChainForHwnd(factory, (IUnknown *)xs_dlssg_queue_for_present(q),
                hwnd, &scd, NULL, NULL, &sc1);
    if (FAILED(hr) && sc_fmt != DXGI_FORMAT_R8G8B8A8_UNORM)
    {
        scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc_fmt = scd.Format;
        hr = IDXGIFactory4_CreateSwapChainForHwnd(factory, (IUnknown *)xs_dlssg_queue_for_present(q),
                hwnd, &scd, NULL, NULL, &sc1);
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

    for (i = 0; !create_source && i < ARRAY_SIZE(q->present_slots); ++i)
    {
        hr = IDXGISwapChain3_GetBuffer(q->swapchain, i, &IID_ID3D12Resource, (void **)&q->present_slots[i].buffer);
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

static bool begin_present_copy_locked(struct xs_cmd_queue *q, struct xs_present_slot *slot)
{
    if (!wait_queue_fence(q->present_fence, slot->fence_value)) return false;
    if (slot->source)
    {
        IUnknown_Release((IUnknown *)slot->source);
        slot->source = NULL;
    }
    if (!slot->allocator)
    {
        ID3D12Device *pdev = xs_dlssg_device_for_present(q->dev);
        if (FAILED(ID3D12Device_CreateCommandAllocator(pdev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void **)&slot->allocator))) return false;
    }
    else if (FAILED(ID3D12CommandAllocator_Reset(slot->allocator))) return false;

    if (q->present_cl)
        return SUCCEEDED(ID3D12GraphicsCommandList_Reset(q->present_cl, slot->allocator, NULL));
    {
        ID3D12Device *pdev = xs_dlssg_device_for_present(q->dev);
        return SUCCEEDED(ID3D12Device_CreateCommandList(pdev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                slot->allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&q->present_cl));
    }
}

/* Bracket one submitted frame, including its initial GPU resources. Do not
 * start until the previous present has actually passed the queue fence. */
static void xs_capture_boundary(struct xs_cmd_queue *q, bool signalled)
{
    HRESULT (WINAPI *wait_present)(IDXGISwapChain3 *);
    UINT64 frame = q->capture_active ? 0 : q->capture_frame;
    bool complete = signalled && wait_queue_fence(q->present_fence, q->present_fence_val);
    bool ok;

    wait_present = (void *)GetProcAddress(GetModuleHandleW(L"dxgi.dll"), "WineDXGIWaitForPresentSubmission");
    complete = complete && wait_present && SUCCEEDED(wait_present(q->swapchain));
    ok = (!frame || (complete && frame == q->present_count + 1))
            && !__wine_init_unix_call() && !WINE_UNIX_CALL(0, &frame);
    WARN("REPLAY_CAPTURE f=%I64u %s fence=%u ok=%u\n", q->capture_frame, frame ? "start" : "end", complete, ok);
    q->capture_active = frame && ok;
    if (!q->capture_active)
    {
        q->capture_frame = 0;
        q->capture_notice = ok && complete ? "REPLAY SAVED" : "REPLAY FAILED";
        q->capture_notice_until = GetTickCount64() + 5000;
    }
}

static void mark_present_source_locked(struct xs_cmd_queue *q, struct xs_present_slot *slot, struct xs_resource *source)
{
    IUnknown_AddRef((IUnknown *)source);
    if (slot->source) IUnknown_Release((IUnknown *)slot->source);
    slot->source = source;
    slot->fence_value = ++q->present_fence_val;
    if (FAILED(ID3D12CommandQueue_Signal(xs_dlssg_queue_for_present(q), q->present_fence, slot->fence_value)))
    {
        WARN("Failed to signal presentation fence value %I64u.\n", slot->fence_value);
        if (q->capture_frame) xs_capture_boundary(q, false);
    }
    else if (q->capture_frame) xs_capture_boundary(q, true);
}

/* The collection of a sync (mapped buffers, static views, textures) on a thread of its own, while the submitting
 * thread runs the write-watch pass (UAV buffer shadows, descriptor heaps): the two look at disjoint resources and
 * neither needs the other's result. One collection at a time; a sync that finds it busy collects itself.
 * XS_ASYNC_COLLECT=0: collect first, as before. */
static struct
{
    SRWLOCK busy;
    HANDLE thread, go, done;
    struct xs_device *dev;
    struct xs_dirty_tex_item *out;
    UINT32 cap, result;
} xs_ac = { SRWLOCK_INIT };

static DWORD WINAPI xs_ac_proc(void *arg)
{
    for (;;)
    {
        WaitForSingleObject(xs_ac.go, INFINITE);
        xs_ac.result = xs_device_collect_dirty_placed_resources(xs_ac.dev, xs_ac.out, xs_ac.cap);
        SetEvent(xs_ac.done);
    }
    return 0;
}

static bool xs_ac_start(struct xs_device *dev, struct xs_dirty_tex_item *out, UINT32 cap)
{
    static int enabled = -1;
    if (enabled < 0)
    {
        const char *e = XS_GETENV("XS_ASYNC_COLLECT");
        enabled = !e || strcmp(e, "0");
    }
    if (!enabled || !TryAcquireSRWLockExclusive(&xs_ac.busy)) return false;
    if (!xs_ac.thread)
    {
        if (!xs_ac.go) xs_ac.go = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!xs_ac.done) xs_ac.done = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (xs_ac.go && xs_ac.done) xs_ac.thread = CreateThread(NULL, 0, xs_ac_proc, NULL, 0, NULL);
        if (!xs_ac.thread)
        {
            ReleaseSRWLockExclusive(&xs_ac.busy);
            return false;
        }
    }
    xs_ac.dev = dev;
    xs_ac.out = out;
    xs_ac.cap = cap;
    SetEvent(xs_ac.go);
    return true;
}

static UINT32 xs_ac_join(void)
{
    LONG64 ft0 = xs_ft_now();
    UINT32 n;
    WaitForSingleObject(xs_ac.done, INFINITE);
    n = xs_ac.result;
    ReleaseSRWLockExclusive(&xs_ac.busy);
    xs_ft_add_upload(XS_FT_UP_COLLECT, ft0);
    return n;
}

bool xs_upload_slot_ready(const struct xs_upload_recording *upload)
{
    const struct xs_cmd_queue *q = upload->queue;
    UINT64 pending = q->upload_slot_fence_val[upload->slot];
    ID3D12Fence *fence;

    if (!pending) return true;
    fence = (q->upload_epoch_slots & (1ull << upload->slot)) ? q->epoch_fence : q->upload_fence;
    return fence && ID3D12Fence_GetCompletedValue(fence) >= pending;
}

/* XS_BARRIER_ALL=1 (diagnostic): every host list (title pieces and upload lists) starts with a full memory
 * dependency on all earlier work of its queue, which removes overlap and visibility hazards between lists. */
static void xs_barrier_all_diag(ID3D12GraphicsCommandList *list)
{
    static HRESULT (CDECL *full_barrier)(ID3D12GraphicsCommandList *);
    static LONG resolved;

    if (!resolved)
    {
        HMODULE backend = GetModuleHandleW(L"wined3d.dll");

        if (XS_GETENV("XS_BARRIER_ALL") && backend)
            full_barrier = (void *)GetProcAddress(backend, "vkd3d_full_memory_barrier");
        InterlockedExchange(&resolved, 1);
    }
    if (full_barrier) full_barrier(list);
}

static void xs_upload_pre_barrier(ID3D12GraphicsCommandList *list)
{
    static HRESULT (CDECL *pre_barrier)(ID3D12GraphicsCommandList *);
    static LONG resolved;

    if (!resolved)
    {
        const char *option = XS_GETENV("XS_UPLOAD_PRE_BARRIER");
        HMODULE backend = GetModuleHandleW(L"wined3d.dll");

        if ((!option || strcmp(option, "0")) && backend)
        {
            if (option && !strcmp(option, "full"))
                pre_barrier = (void *)GetProcAddress(backend, "vkd3d_full_memory_barrier");
            else
            {
                pre_barrier = (void *)GetProcAddress(backend, "vkd3d_upload_pre_barrier");
                if (!pre_barrier)
                    pre_barrier = (void *)GetProcAddress(backend, "vkd3d_full_memory_barrier");
            }
        }
        InterlockedExchange(&resolved, 1);
    }
    if (pre_barrier) pre_barrier(list);
}

static ID3D12GraphicsCommandList *xs_get_upload_list_ex(struct xs_upload_recording *upload, bool wait)
{
    struct xs_cmd_queue *q = upload->queue;
    UINT32 slot = upload->slot;
    UINT64 pending = q->upload_slot_fence_val[slot];
    bool epoch = (q->upload_epoch_slots & (1ull << slot)) != 0;

    if (upload->attempted) return upload->list;
    if (!wait && !xs_upload_slot_ready(upload)) return NULL;
    upload->attempted = true;
    if (!q->upload_fence && FAILED(ID3D12Device2_CreateFence(q->dev->host_dev, 0,
            D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&q->upload_fence)))
        return NULL;
    if (!q->upload_alloc[slot] && FAILED(ID3D12Device2_CreateCommandAllocator(q->dev->host_dev, upload->type,
            &IID_ID3D12CommandAllocator, (void **)&q->upload_alloc[slot])))
        return NULL;
    if (!q->upload_cl[slot])
    {
        if (FAILED(ID3D12Device2_CreateCommandList(q->dev->host_dev, 0, upload->type,
                q->upload_alloc[slot], NULL, &IID_ID3D12GraphicsCommandList, (void **)&q->upload_cl[slot])))
            return NULL;
        if (FAILED(ID3D12GraphicsCommandList_Close(q->upload_cl[slot])))
        {
            ID3D12GraphicsCommandList_Release(q->upload_cl[slot]);
            q->upload_cl[slot] = NULL;
            return NULL;
        }
    }

    if ((wait && !wait_queue_fence(epoch ? q->epoch_fence : q->upload_fence, pending))
            || FAILED(ID3D12CommandAllocator_Reset(q->upload_alloc[slot]))
            || FAILED(ID3D12GraphicsCommandList_Reset(q->upload_cl[slot], q->upload_alloc[slot], NULL)))
        return NULL;

    if (upload->type != D3D12_COMMAND_LIST_TYPE_COPY)
        xs_upload_pre_barrier(q->upload_cl[slot]);
    else
        xs_barrier_all_diag(q->upload_cl[slot]);
    return upload->list = q->upload_cl[slot];
}

ID3D12GraphicsCommandList *xs_get_upload_list(struct xs_upload_recording *upload)
{
    return xs_get_upload_list_ex(upload, true);
}

ID3D12GraphicsCommandList *xs_try_get_upload_list(struct xs_upload_recording *upload)
{
    return xs_get_upload_list_ex(upload, false);
}

/* One host list on its way to the host queue, with what stands before it and what it carries. */
struct xs_unit
{
    struct xs_host_list        *recording;
    const struct xs_gpu_wait   *waits;
    const struct xs_dwrite     *dw;
    const struct xs_readback   *rb;
    UINT32                      wait_count, dw_count, rb_count;
};

static struct xs_host_list *xs_submit_recording(const struct xs_unit *units,
        struct xs_cmd_list *const *lists, UINT index)
{
    if (units) return units[index].recording;
    return lists && lists[index] ? lists[index]->host_recording : NULL;
}

/* Flush dirty XMem placed resources prior to submitting command lists.
 * The allocator slot and its staging chunks remain live through GPU completion on this queue. */
static struct
{
    volatile LONG64 sync_w, stage_gpu, stride_buf, raw_col, tex_up, cl_close, clears, nosync_cnt, sync_cnt;
} g_up_prof;

static bool xs_up_prof_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = XS_GETENV("XS_UP_PROF"); on = (e && !strcmp(e, "1")) ? 1 : 0; }
    return on != 0;
}

static ID3D12CommandList *record_pre_submit_uploads(struct xs_cmd_queue *q, bool sync_watches, bool *locked_out,
        UINT32 *slot_out, struct xs_dirty_tex_item *held_texs, UINT32 held_cap, UINT32 *n_held_out,
        const struct xs_unit *units, struct xs_cmd_list *const *lists, UINT count, UINT64 max_stage_seq)
{
    struct xs_upload_recording upload = {.queue = q};
    D3D12_COMMAND_LIST_TYPE cl_type;
    UINT32 n_dirty = 0, slot, first_clear = count, i;
    bool recorded = false, async = false;
    bool has_uav_bufs = (q->dev->placed_uav_buf_count > 0 || q->dev->sparse);

    if (locked_out) *locked_out = false;
    if (slot_out) *slot_out = 0;
    if (n_held_out) *n_held_out = 0;

    cl_type = (q->dev->sparse || q->shares_host_queue
            || (q->dev->shared_host_queue && q->host_queue == q->dev->shared_host_queue))
            ? D3D12_COMMAND_LIST_TYPE_DIRECT
            : ((UINT)q->m_Type >= 4) ? D3D12_COMMAND_LIST_TYPE_COPY : q->m_Type;
    if (q->dev->volatile_buffer_clear && cl_type != D3D12_COMMAND_LIST_TYPE_COPY)
        for (i = 0; i < count; ++i)
        {
            const struct xs_host_list *recording = xs_submit_recording(units, lists, i);

            if (recording && recording->volatile_clears)
            {
                first_clear = i;
                break;
            }
        }

    /* Only direct host command lists can upload dirty textures and transition them to SRVs.
     * When sync_watches is false (and not sparse), this submit only needs to flush VRAM
     * stride_buf pages, volatile clears, and any newly created raw textures from page refresh. */
    if (!sync_watches && !q->dev->sparse)
    {
        bool up_p = xs_up_prof_enabled();
        LONG64 ut0;
        if (up_p) __atomic_fetch_add(&g_up_prof.nosync_cnt, 1, __ATOMIC_RELAXED);
        if (first_clear == count
                && (cl_type == D3D12_COMMAND_LIST_TYPE_COPY || !xs_desc_has_dirty_stride(q->dev))
                && !__atomic_load_n(&q->dev->stage_gpu_copy_pending, __ATOMIC_ACQUIRE)
                && (cl_type != D3D12_COMMAND_LIST_TYPE_DIRECT
                    || !__atomic_load_n(&q->dev->raw_dirty_count, __ATOMIC_ACQUIRE)))
            return NULL;
        {
            LONG64 ft0 = xs_ft_now();
            EnterCriticalSection(&q->dev->upload_lock);
            xs_ft_add_upload(XS_FT_UP_LOCK, ft0);
        }
        slot = q->upload_slot % XS_UPLOAD_SLOTS;
        upload.slot = slot;
        upload.type = cl_type;
        ut0 = up_p ? xs_ft_now() : 0;
        xs_stage_flush_gpu_copies(q->dev, &upload, &recorded, max_stage_seq);
        if (up_p) __atomic_fetch_add(&g_up_prof.stage_gpu, xs_ft_now() - ut0, __ATOMIC_RELAXED);
        ut0 = up_p ? xs_ft_now() : 0;
        for (i = first_clear; i < count; ++i)
            recorded |= xs_host_list_prepare_clears(xs_submit_recording(units, lists, i), &upload);
        if (up_p) __atomic_fetch_add(&g_up_prof.clears, xs_ft_now() - ut0, __ATOMIC_RELAXED);
        ut0 = up_p ? xs_ft_now() : 0;
        if (cl_type != D3D12_COMMAND_LIST_TYPE_COPY && !xs_desc_flush_stride_bufs(q->dev, &upload, &recorded))
        {
            if (up_p) __atomic_fetch_add(&g_up_prof.stride_buf, xs_ft_now() - ut0, __ATOMIC_RELAXED);
            if (upload.list)
            {
                ID3D12GraphicsCommandList_Release(upload.list);
                q->upload_cl[slot] = NULL;
            }
            xs_device_retire_uploads(q->dev, NULL, 0);
            LeaveCriticalSection(&q->dev->upload_lock);
            return NULL;
        }
        if (up_p) __atomic_fetch_add(&g_up_prof.stride_buf, xs_ft_now() - ut0, __ATOMIC_RELAXED);
        if (cl_type == D3D12_COMMAND_LIST_TYPE_DIRECT
                && __atomic_load_n(&q->dev->raw_dirty_count, __ATOMIC_ACQUIRE))
        {
            ut0 = up_p ? xs_ft_now() : 0;
            n_dirty = xs_device_collect_raw_dirty_textures(q->dev, held_texs, 0, held_cap);
            if (up_p) __atomic_fetch_add(&g_up_prof.raw_col, xs_ft_now() - ut0, __ATOMIC_RELAXED);
            if (n_dirty)
            {
                LONG64 ft0 = xs_ft_now();
                if (!xs_device_upload_placed_textures(&upload, held_texs, n_dirty, &recorded))
                {
                    if (upload.list)
                    {
                        ID3D12GraphicsCommandList_Release(upload.list);
                        q->upload_cl[slot] = NULL;
                    }
                    xs_device_retire_uploads(q->dev, NULL, 0);
                    xs_device_retry_placed_textures(q->dev, held_texs, n_dirty);
                    LeaveCriticalSection(&q->dev->upload_lock);
                    xs_device_release_dirty_tex_refs(held_texs, n_dirty);
                    return NULL;
                }
                xs_ft_add_upload(XS_FT_UP_TEX, ft0);
                if (up_p) __atomic_fetch_add(&g_up_prof.tex_up, xs_ft_now() - ft0, __ATOMIC_RELAXED);
            }
        }
        ut0 = up_p ? xs_ft_now() : 0;
        if (upload.list && FAILED(ID3D12GraphicsCommandList_Close(upload.list)))
        {
            if (up_p) __atomic_fetch_add(&g_up_prof.cl_close, xs_ft_now() - ut0, __ATOMIC_RELAXED);
            ID3D12GraphicsCommandList_Release(q->upload_cl[slot]);
            q->upload_cl[slot] = NULL;
            xs_device_retire_uploads(q->dev, NULL, 0);
            xs_device_retry_placed_textures(q->dev, held_texs, n_dirty);
            LeaveCriticalSection(&q->dev->upload_lock);
            xs_device_release_dirty_tex_refs(held_texs, n_dirty);
            return NULL;
        }
        if (up_p) __atomic_fetch_add(&g_up_prof.cl_close, xs_ft_now() - ut0, __ATOMIC_RELAXED);
        if (recorded)
        {
            q->upload_slot = (slot + 1u) % XS_UPLOAD_SLOTS;
            if (locked_out) *locked_out = true;
            if (slot_out) *slot_out = slot;
            if (n_held_out) *n_held_out = n_dirty;
            return (ID3D12CommandList *)upload.list;
        }
        xs_device_retire_uploads(q->dev, NULL, 0);
        LeaveCriticalSection(&q->dev->upload_lock);
        xs_device_release_dirty_tex_refs(held_texs, n_dirty);
        return NULL;
    }

    if (cl_type == D3D12_COMMAND_LIST_TYPE_DIRECT && has_uav_bufs)
        async = xs_ac_start(q->dev, held_texs, held_cap);
    if (!async)
    {
        LONG64 ft0 = xs_ft_now();
        n_dirty = xs_device_collect_dirty_placed_resources(q->dev,
                (cl_type == D3D12_COMMAND_LIST_TYPE_DIRECT) ? held_texs : NULL,
                held_cap);
        xs_ft_add_upload(XS_FT_UP_COLLECT, ft0);
    }
#define XS_AC_JOIN() do { if (async) { n_dirty = xs_ac_join(); async = false; } } while (0)
    if (!n_dirty && !has_uav_bufs && cl_type == D3D12_COMMAND_LIST_TYPE_COPY)
        return NULL;

    {
        LONG64 ft0 = xs_ft_now();
        EnterCriticalSection(&q->dev->upload_lock);
        xs_ft_add_upload(XS_FT_UP_LOCK, ft0);
    }
    has_uav_bufs = (q->dev->placed_uav_buf_count > 0 || q->dev->sparse);
    if (!has_uav_bufs) XS_AC_JOIN();
    if (!n_dirty && !has_uav_bufs && first_clear == count
            && (cl_type == D3D12_COMMAND_LIST_TYPE_COPY || !xs_desc_has_dirty_stride(q->dev))
            && !__atomic_load_n(&q->dev->stage_gpu_copy_pending, __ATOMIC_ACQUIRE)
            && (cl_type != D3D12_COMMAND_LIST_TYPE_DIRECT
                || !__atomic_load_n(&q->dev->raw_dirty_count, __ATOMIC_ACQUIRE)))
    {
        xs_device_sync_watched_gpu_memory(q->dev, NULL, cl_type, sync_watches);
        LeaveCriticalSection(&q->dev->upload_lock);
        return NULL;
    }

    slot = q->upload_slot % XS_UPLOAD_SLOTS;
    upload.slot = slot;
    upload.type = cl_type;
    {
        bool up_p = xs_up_prof_enabled();
        LONG64 ut0;
        if (up_p) __atomic_fetch_add(&g_up_prof.sync_cnt, 1, __ATOMIC_RELAXED);
        ut0 = up_p ? xs_ft_now() : 0;
        recorded |= xs_device_sync_watched_gpu_memory(q->dev, &upload, cl_type, sync_watches);
        if (up_p) __atomic_fetch_add(&g_up_prof.sync_w, xs_ft_now() - ut0, __ATOMIC_RELAXED);
        XS_AC_JOIN();
        if (upload.attempted && !upload.list) goto failed;
        /* Flush GPU-ordered transient mirror updates (in-flight pend_rw slots) after
         * watch sync and before shaders consume them on this submission. */
        ut0 = up_p ? xs_ft_now() : 0;
        xs_stage_flush_gpu_copies(q->dev, &upload, &recorded, max_stage_seq);
        if (up_p) __atomic_fetch_add(&g_up_prof.stage_gpu, xs_ft_now() - ut0, __ATOMIC_RELAXED);
        /* Flush stride_buf (and drain any pending descriptor pages) BEFORE collecting late
         * raw_dirty_list textures and uploading placed textures, so on-demand raw textures
         * created during watch sync or page population are uploaded before shaders sample them. */
        ut0 = up_p ? xs_ft_now() : 0;
        if (cl_type != D3D12_COMMAND_LIST_TYPE_COPY && !xs_desc_flush_stride_bufs(q->dev, &upload, &recorded))
        {
            if (up_p) __atomic_fetch_add(&g_up_prof.stride_buf, xs_ft_now() - ut0, __ATOMIC_RELAXED);
            if (upload.list)
            {
                ID3D12GraphicsCommandList_Release(upload.list);
                q->upload_cl[slot] = NULL;
            }
            xs_device_retire_uploads(q->dev, NULL, 0);
            goto failed;
        }
        if (up_p) __atomic_fetch_add(&g_up_prof.stride_buf, xs_ft_now() - ut0, __ATOMIC_RELAXED);
        if (cl_type == D3D12_COMMAND_LIST_TYPE_DIRECT
                && __atomic_load_n(&q->dev->raw_dirty_count, __ATOMIC_ACQUIRE))
        {
            ut0 = up_p ? xs_ft_now() : 0;
            n_dirty = xs_device_collect_raw_dirty_textures(q->dev, held_texs, n_dirty, held_cap);
            if (up_p) __atomic_fetch_add(&g_up_prof.raw_col, xs_ft_now() - ut0, __ATOMIC_RELAXED);
        }
        if (n_dirty)
        {
            LONG64 ft0 = xs_ft_now();

            if (!xs_device_upload_placed_textures(&upload, held_texs, n_dirty, &recorded))
            {
                xs_device_retire_uploads(q->dev, NULL, 0);
                goto failed;
            }
            xs_ft_add_upload(XS_FT_UP_TEX, ft0);
            if (up_p) __atomic_fetch_add(&g_up_prof.tex_up, xs_ft_now() - ft0, __ATOMIC_RELAXED);
        }
        if (q->dev->sparse && !xs_record_sparse_uploads(&upload, &recorded))
        {
            if (upload.list)
            {
                ID3D12GraphicsCommandList_Release(upload.list);
                q->upload_cl[slot] = NULL;
            }
            xs_device_retire_uploads(q->dev, NULL, 0);
            goto failed;
        }

        ut0 = up_p ? xs_ft_now() : 0;
        for (i = first_clear; i < count; ++i)
            recorded |= xs_host_list_prepare_clears(xs_submit_recording(units, lists, i), &upload);
        if (up_p) __atomic_fetch_add(&g_up_prof.clears, xs_ft_now() - ut0, __ATOMIC_RELAXED);

        ut0 = up_p ? xs_ft_now() : 0;
        if (upload.list && FAILED(ID3D12GraphicsCommandList_Close(upload.list)))
        {
            if (up_p) __atomic_fetch_add(&g_up_prof.cl_close, xs_ft_now() - ut0, __ATOMIC_RELAXED);
            WARN("Could not close the texture upload list, retrying texture uploads.\n");
            if (q->detile_scratch) q->detile_failed_recording = true;
            ID3D12GraphicsCommandList_Release(q->upload_cl[slot]);
            q->upload_cl[slot] = NULL;
            xs_device_retire_uploads(q->dev, NULL, 0);
            goto failed;
        }
        if (up_p) __atomic_fetch_add(&g_up_prof.cl_close, xs_ft_now() - ut0, __ATOMIC_RELAXED);
    }
    if (recorded)
    {
        q->upload_slot = (slot + 1u) % XS_UPLOAD_SLOTS;
        if (locked_out) *locked_out = true;
        if (slot_out) *slot_out = slot;
        if (n_held_out) *n_held_out = n_dirty;
        return (ID3D12CommandList *)upload.list;
    }

    xs_device_retire_uploads(q->dev, NULL, 0);
    LeaveCriticalSection(&q->dev->upload_lock);
    xs_device_release_dirty_tex_refs(held_texs, n_dirty);
    return NULL;

failed:
    XS_AC_JOIN();
#undef XS_AC_JOIN
    xs_sparse_fail(q->dev);
    xs_device_refresh_private_uploads(q->dev);
    xs_device_retry_placed_textures(q->dev, held_texs, n_dirty);
    LeaveCriticalSection(&q->dev->upload_lock);
    xs_device_release_dirty_tex_refs(held_texs, n_dirty);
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

static void xs_dump_end_collection(struct xs_device *dev)
{
    AcquireSRWLockExclusive(&dev->dump_set_lock);
    dev->dump_collect = 0;
    dev->capture_present = 0;
    ReleaseSRWLockExclusive(&dev->dump_set_lock);
}

static void xs_dump_release_targets(struct xs_device *dev)
{
    LONG i;
    for (i = 0; i < dev->dump_count; ++i)
        IUnknown_Release((IUnknown *)dev->dump_set[i]);
    dev->dump_owner = NULL;
    dev->dump_count = dev->dump_seq_next = 0;
}

static void xs_sched_release_queue(struct xs_cmd_queue *q);
static void xs_dw_queue_stop(struct xs_dw_queue *dw);
static void xs_dump_writer_destroy(struct xs_dump_writer *writer);

static ULONG WINAPI xs_cq_Release(struct xs_cmd_queue *q)
{
    ULONG r = (ULONG)InterlockedDecrement(&q->hdr.m_RefCount);
    if (!r)
    {
        UINT i;
        xs_sched_release_queue(q);
        if (!q->shares_host_queue) xs_dw_queue_stop(q->dw);
        AcquireSRWLockExclusive(&q->dev->dump_present_lock);
        if (q->dev->dump_owner == q)
        {
            xs_dump_end_collection(q->dev);
            xs_dump_release_targets(q->dev);
        }
        if (q->dev->present_queue == q) q->dev->present_queue = NULL;
        ReleaseSRWLockExclusive(&q->dev->dump_present_lock);
        xs_dump_writer_destroy(q->dump_writer);
        EnterCriticalSection(&q->sc_lock);
        if (wait_queue_fence(q->present_fence, q->present_fence_val))
        {
            destroy_swapchain_locked(q);
            if (q->present_cl) ID3D12GraphicsCommandList_Release(q->present_cl);
            for (i = 0; i < ARRAY_SIZE(q->present_slots); ++i)
            {
                if (q->present_slots[i].allocator) ID3D12CommandAllocator_Release(q->present_slots[i].allocator);
                if (q->overlay_buffers[i]) ID3D12Resource_Release(q->overlay_buffers[i]);
            }
            xs_hud_destroy_locked(q);
            if (q->present_fence) ID3D12Fence_Release(q->present_fence);
            if (q->present_done_event) CloseHandle(q->present_done_event);
        }
        else WARN("Retaining presentation resources after the queue failed to retire.\n");
        wait_queue_fence(q->upload_fence, q->upload_fence_val);
        wait_queue_fence(q->epoch_fence, q->upload_epoch_val);
        LeaveCriticalSection(&q->sc_lock);

        if (q->held_texs) HeapFree(GetProcessHeap(), 0, q->held_texs);
        for (i = 0; i < XS_UPLOAD_SLOTS; ++i)
        {
            if (q->upload_cl[i]) ID3D12GraphicsCommandList_Release(q->upload_cl[i]);
            if (q->upload_alloc[i]) ID3D12CommandAllocator_Release(q->upload_alloc[i]);
        }
        if (q->detile_scratch) ID3D12Resource_Release(q->detile_scratch);
        if (q->upload_fence) ID3D12Fence_Release(q->upload_fence);
        if (q->sync_fence) ID3D12Fence_Release(q->sync_fence);
        if (q->epoch_fence)
        {
            EnterCriticalSection(&q->dev->sched_lock);
            AcquireSRWLockExclusive(&q->dev->epoch_queues_lock);
            for (i = 0; i < ARRAY_SIZE(q->dev->epoch_queues); ++i)
                if (q->dev->epoch_queues[i] == q) q->dev->epoch_queues[i] = NULL;
            ReleaseSRWLockExclusive(&q->dev->epoch_queues_lock);
            LeaveCriticalSection(&q->dev->sched_lock);
            ID3D12Fence_Release(q->epoch_fence);
        }
        if (q->dw_fence && q->shares_host_queue && q->dw_fence != q->dw->fence)
            ID3D12Fence_Release(q->dw_fence);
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


/* The scheduler cuts both graphics and compute lists at guest waits. Both
 * use DIRECT command buffers. XS_MULTI_QUEUE bypasses this mapping. */
bool xs_single_queue_mode(void)
{
    static int mode = -1;
    if (mode < 0)
    {
        const char *e = XS_GETENV("XS_MULTI_QUEUE"), *s = XS_GETENV("XS_SINGLE_QUEUE");
        mode = (e && e[0] && e[0] != '0') ? 0 : 1;
        if (s && s[0] == '0') mode = 0;
    }
    return mode;
}

/* XS_OP_TIMING aggregate (debug): GPU time per shader pair, summed over the synchronously executed command
 * lists of one frame and dumped at PresentX (OPT_FRAME / OPTF lines). */
struct xs_opt_acc { UINT32 h0, h1; char kind; UINT32 count; UINT64 ticks, units; char name[48]; };
static struct xs_opt_acc s_opt_acc[4096];
static UINT32 s_opt_acc_n, s_opt_cls, s_opt_ops;
static UINT64 s_opt_ticks[4], s_opt_freq;
static SRWLOCK s_opt_lock = SRWLOCK_INIT;

static void xs_opt_accumulate(struct xs_cmd_queue *q, struct xs_cmd_list *cl, const UINT64 *ts, UINT32 n, UINT64 freq)
{
    UINT32 k, j, nops = cl->dbg_op_count < n ? cl->dbg_op_count : n;
    AcquireSRWLockExclusive(&s_opt_lock);
    s_opt_freq = freq;
    s_opt_cls++;
    s_opt_ops += nops;
    if (ts[n] > ts[0]) s_opt_ticks[(UINT)q->m_Type & 3] += ts[n] - ts[0];
    for (k = 0; k < nops; ++k)
    {
        /* the last recorded op also carries everything up to Close */
        UINT64 end = (k + 1 == nops) ? ts[n] : ts[k + 1];
        UINT64 d = end > ts[k] ? end - ts[k] : 0;
        for (j = 0; j < s_opt_acc_n; ++j)
            if (s_opt_acc[j].h0 == cl->dbg_ops[k].h0 && s_opt_acc[j].h1 == cl->dbg_ops[k].h1
                    && s_opt_acc[j].kind == cl->dbg_ops[k].kind) break;
        if (j == s_opt_acc_n)
        {
            if (s_opt_acc_n >= ARRAY_SIZE(s_opt_acc)) continue;
            s_opt_acc_n++;
            memset(&s_opt_acc[j], 0, sizeof(s_opt_acc[j]));
            s_opt_acc[j].h0 = cl->dbg_ops[k].h0;
            s_opt_acc[j].h1 = cl->dbg_ops[k].h1;
            s_opt_acc[j].kind = cl->dbg_ops[k].kind;
            memcpy(s_opt_acc[j].name, cl->dbg_ops[k].name, sizeof(s_opt_acc[j].name));
        }
        s_opt_acc[j].count++;
        s_opt_acc[j].ticks += d;
        s_opt_acc[j].units += (UINT64)(cl->dbg_ops[k].a ? cl->dbg_ops[k].a : 1) * (cl->dbg_ops[k].b ? cl->dbg_ops[k].b : 1)
                * ((cl->dbg_ops[k].kind == 'C' || cl->dbg_ops[k].kind == 'M') ? (cl->dbg_ops[k].c ? cl->dbg_ops[k].c : 1) : 1);
    }
    ReleaseSRWLockExclusive(&s_opt_lock);
}

void xs_opt_collect_async_cl(struct xs_cmd_list *cl)
{
    ID3D12CommandQueue *hq = cl && cl->dev ? cl->dev->shared_host_queue : NULL;
    UINT64 freq = 0, *ts = NULL;
    D3D12_RANGE rr;
    struct xs_cmd_queue fake_q;

    if (!hq || !cl->dbg_ts_count || !cl->dbg_ts_buf) return;
    if (FAILED(ID3D12CommandQueue_GetTimestampFrequency(hq, &freq)) || !freq) return;
    rr.Begin = 0;
    rr.End = (cl->dbg_ts_count + 1) * sizeof(UINT64);
    if (FAILED(ID3D12Resource_Map(cl->dbg_ts_buf, 0, &rr, (void **)&ts)) || !ts) return;
    fake_q.m_Type = cl->m_Type;
    xs_opt_accumulate(&fake_q, cl, ts, cl->dbg_ts_count, freq);
    rr.End = 0;
    ID3D12Resource_Unmap(cl->dbg_ts_buf, 0, &rr);
}

static void xs_opt_frame_dump(struct xs_device *dev)
{
    static LONG s_dumps;
    static int s_max = -1;
    UINT32 i, j, top[40], ntop = 0;
    double f;
    if (!s_opt_cls) return;
    if (s_max < 0) { const char *e = XS_GETENV("XS_OPT_FRAMES"); s_max = (e && atoi(e) > 0) ? atoi(e) : 30; }
    AcquireSRWLockExclusive(&s_opt_lock);
    f = s_opt_freq ? 1000.0 / (double)s_opt_freq : 0.0;
    if (InterlockedIncrement(&s_dumps) <= s_max)
    {
        for (i = 0; i < s_opt_acc_n; ++i)
        {
            for (j = 0; j < ntop; ++j) if (s_opt_acc[i].ticks > s_opt_acc[top[j]].ticks) break;
            if (j >= ARRAY_SIZE(top)) continue;
            if (ntop < ARRAY_SIZE(top)) ntop++;
            memmove(&top[j + 1], &top[j], (ntop - 1 - j) * sizeof(top[0]));
            top[j] = i;
        }
        WARN("OPT_FRAME f=%I64u in3d=%ld cls=%u ops=%u shaders=%u gpu_ms direct=%.1f compute=%.1f other=%.1f\n",
                dev->dbg_present_count, (long)dev->in_3d_world, s_opt_cls, s_opt_ops, s_opt_acc_n,
                (double)s_opt_ticks[D3D12_COMMAND_LIST_TYPE_DIRECT] * f,
                (double)s_opt_ticks[D3D12_COMMAND_LIST_TYPE_COMPUTE] * f,
                (double)(s_opt_ticks[1] + s_opt_ticks[3]) * f);
        for (j = 0; j < ntop; ++j)
        {
            const struct xs_opt_acc *a = &s_opt_acc[top[j]];
            WARN("  OPTF %9.2fms n=%-5u units=%-9I64u %c h0=%08x h1=%08x %s\n",
                    (double)a->ticks * f, a->count, a->units, a->kind, a->h0, a->h1, a->name);
        }
    }
    s_opt_acc_n = 0; s_opt_cls = 0; s_opt_ops = 0;
    memset(s_opt_ticks, 0, sizeof(s_opt_ticks));
    ReleaseSRWLockExclusive(&s_opt_lock);
}

/* XS_GPU_PROF: GPU busy time per queue. Every submission pushes (epoch, submit time); the waiter thread
 * waits for the queue's epoch fence and accounts [max(submit, previous completion), completion] as busy. */
static int xs_gpu_prof_enabled(void)
{
    static int s = -1;
    if (s < 0) { const char *e = XS_GETENV("XS_GPU_PROF"); s = (e && e[0] && e[0] != '0') ? 1 : 0; }
    return s;
}

static DWORD WINAPI xs_gp_worker_proc(void *arg)
{
    struct xs_cmd_queue *q = arg;
    for (;;)
    {
        struct xs_gp_rec r;
        LONG64 now, start;
        EnterCriticalSection(&q->gp_lock);
        if (q->gp_head == q->gp_tail)
        {
            LeaveCriticalSection(&q->gp_lock);
            WaitForSingleObject(q->gp_event, INFINITE);
            continue;
        }
        r = q->gp_ring[q->gp_head % XS_GP_RING];
        q->gp_head++;
        LeaveCriticalSection(&q->gp_lock);
        if (ID3D12Fence_GetCompletedValue(q->epoch_fence) < r.epoch)
            xs_wait_fence(q->epoch_fence, r.epoch, 30000);
        now = xs_ft_now();
        start = r.t_submit > q->gp_last_done ? r.t_submit : q->gp_last_done;
        if (now > start)
            __atomic_fetch_add(&q->gp_busy_ticks, now - start, __ATOMIC_SEQ_CST);
        q->gp_last_done = now;
        InterlockedDecrement(&q->gp_pending);
    }
    return 0;
}

static void xs_gp_submitted(struct xs_cmd_queue *q, UINT64 epoch, LONG64 t_submit)
{
    if (!q->gp_thread) return;
    EnterCriticalSection(&q->gp_lock);
    if (q->gp_tail - q->gp_head < XS_GP_RING)
    {
        struct xs_gp_rec *gr = &q->gp_ring[q->gp_tail % XS_GP_RING];
        gr->epoch = epoch;
        gr->t_submit = t_submit;
        q->gp_tail++;
        InterlockedIncrement(&q->gp_pending);
        InterlockedIncrement(&q->gp_subs);
    }
    LeaveCriticalSection(&q->gp_lock);
    SetEvent(q->gp_event);
}

static struct
{
    LONG64 sched_wait, refresh_pages, vk_exec, exec_inner, pump_in_exec, pump_in_thread, pub_tex, retire;
    LONG   sched_wait_n, refresh_pages_n, vk_exec_n, exec_inner_n, pump_in_exec_n, pump_in_thread_n;
    LONG64 qtype_ticks[6];
    LONG   qtype_n[6];
} g_exec_prof;

static inline bool xs_exec_prof_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = XS_GETENV("XS_EXEC_PROF"); on = (e && e[0] && e[0] != '0') ? 1 : 0; }
    return on != 0;
}

/* One FRAME_T line per frame in the 3D world (per 50 frames before): wall time since the previous report, time
 * inside our entry points (summed over all title threads, so it can exceed wall), GPU busy time per queue.
 * Counters are harvested every frame so the realtime HUD stays current even before entering the 3D world, and
 * accumulated until the next FRAME_T checkpoint so log output is unchanged. */
LONG64 xs_dp_ticks[16];
LONG   xs_dp_calls[16];
bool xs_draw_prof_enabled(void)
{
    static int s = -1;
    if (s < 0) { const char *e = XS_GETENV("XS_DRAW_PROF"); s = (e && e[0] && e[0] != '0') ? 1 : 0; }
    return s != 0;
}

/* XS_DRAW_SIG (see d3d12_xs_private.h): the draw list of the frame being recorded, and the one before it. */
static SRWLOCK xs_drawsig_lock = SRWLOCK_INIT;
static struct xs_drawsig_ent *xs_drawsig_frame[2];
static UINT32 xs_drawsig_count[2], xs_drawsig_cap[2];

bool xs_drawsig_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = XS_GETENV("XS_DRAW_SIG"); on = (e && e[0] && e[0] != '0') ? 1 : 0; }
    return on != 0;
}

void xs_drawsig_submit(struct xs_cmd_list *const *lists, UINT count)
{
    UINT32 j, n = 0;
    UINT i;

    for (i = 0; i < count; ++i)
        if (lists[i]) n += lists[i]->dsig_count;
    if (!n) return;
    AcquireSRWLockExclusive(&xs_drawsig_lock);
    if (xs_drawsig_count[0] + n > xs_drawsig_cap[0])
    {
        UINT32 cap = max(xs_drawsig_cap[0] * 2, xs_drawsig_count[0] + n + 1024);
        struct xs_drawsig_ent *ents = xs_drawsig_frame[0]
                ? HeapReAlloc(GetProcessHeap(), 0, xs_drawsig_frame[0], cap * sizeof(*ents))
                : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*ents));
        if (!ents)
        {
            ReleaseSRWLockExclusive(&xs_drawsig_lock);
            return;
        }
        xs_drawsig_frame[0] = ents;
        xs_drawsig_cap[0] = cap;
    }
    for (i = 0; i < count; ++i)
    {
        if (!lists[i]) continue;
        for (j = 0; j < lists[i]->dsig_count; ++j)
            xs_drawsig_frame[0][xs_drawsig_count[0]++] = lists[i]->dsig[j];
    }
    ReleaseSRWLockExclusive(&xs_drawsig_lock);
}

static int __cdecl xs_drawsig_compare(const void *a, const void *b)
{
    const struct xs_drawsig_ent *x = a, *y = b;

    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    return (int)x->kind - (int)y->kind;
}

void xs_drawsig_present(struct xs_device *dev, UINT64 frame)
{
    struct xs_drawsig_ent *cur, *prev, *swap;
    UINT32 i, j, n = 0, n_prev, cap, calls[4] = {0}, differ = 0, shown = 0;
    UINT64 units[4] = {0};

    AcquireSRWLockExclusive(&xs_drawsig_lock);
    cur = xs_drawsig_frame[0];
    prev = xs_drawsig_frame[1];
    n_prev = xs_drawsig_count[1];
    /* the lists of a frame name the same shader pairs many times: one entry per pair and kind of call */
    if (xs_drawsig_count[0]) qsort(cur, xs_drawsig_count[0], sizeof(*cur), xs_drawsig_compare);
    for (i = 0; i < xs_drawsig_count[0]; ++i)
    {
        UINT32 k = cur[i].kind == 'D' ? 0 : cur[i].kind == 'C' ? 1 : cur[i].kind == 'E' ? 2 : 3;

        calls[k] += cur[i].calls;
        units[k] += cur[i].units;
        if (n && cur[n - 1].key == cur[i].key && cur[n - 1].kind == cur[i].kind)
        {
            cur[n - 1].calls += cur[i].calls;
            cur[n - 1].units += cur[i].units;
        }
        else cur[n++] = cur[i];
    }
    if (dev->in_3d_world >= 2)
    {
        for (i = 0, j = 0; i < n || j < n_prev; )
        {
            const struct xs_drawsig_ent *c = i < n ? &cur[i] : NULL, *p = j < n_prev ? &prev[j] : NULL;
            int order = !c ? 1 : !p ? -1 : xs_drawsig_compare(c, p);

            if (!order && c->calls == p->calls && c->units == p->units)
            {
                ++i;
                ++j;
                continue;
            }
            ++differ;
            if (shown++ < 24)
                WARN("DRAWSIG_D f=%I64u %c %08x/%08x calls %u -> %u units %I64u -> %I64u\n", frame,
                        (char)(order <= 0 ? c->kind : p->kind), (UINT)((order <= 0 ? c->key : p->key) >> 32),
                        (UINT)(order <= 0 ? c->key : p->key), order >= 0 ? p->calls : 0, order <= 0 ? c->calls : 0,
                        order >= 0 ? p->units : 0ull, order <= 0 ? c->units : 0ull);
            if (order <= 0) ++i;
            if (order >= 0) ++j;
        }
        WARN("DRAWSIG f=%I64u pairs=%u differ=%u draws=%u/%I64u dispatches=%u/%I64u indirects=%u/%I64u meshes=%u/%I64u\n",
                frame, n, differ, calls[0], units[0], calls[1], units[1], calls[2], units[2], calls[3], units[3]);
    }
    swap = xs_drawsig_frame[1];
    cap = xs_drawsig_cap[1];
    xs_drawsig_frame[1] = cur;
    xs_drawsig_cap[1] = xs_drawsig_cap[0];
    xs_drawsig_count[1] = n;
    xs_drawsig_frame[0] = swap;
    xs_drawsig_cap[0] = cap;
    xs_drawsig_count[0] = 0;
    ReleaseSRWLockExclusive(&xs_drawsig_lock);
}

/* XS_EI_PROBE (see d3d12_xs_private.h). */
#define XS_EIPROBE_BUFS 16
#define XS_EIPROBE_PENDING 8
#define XS_EIPROBE_RANGE_MAX (1u << 20)
#define XS_EIPROBE_RECORD 32u /* bytes looked at per record: its arguments and what the title keeps after them */
#define XS_EIPROBE_SLOTS (1u << 17)
#define XS_EIPROBE_RING 8u              /* frames of readback kept */
#define XS_EIPROBE_RING_BYTES (8u << 20)
#define XS_EIPROBE_DELAY 4u             /* presents between a frame's submissions and the reading of their copies */
#define XS_EIPROBE_RUN_MAX (256u << 10)
#define XS_EIPROBE_KEYS 2048u

/* One READBACK buffer per frame, mapped for good. A list takes a piece of the current one for each run of
 * records it read and copies them there behind its last draw; the bytes are looked at a few presents later. */
struct xs_eiprobe_ring
{
    ID3D12Resource *res;
    BYTE *map;
    LONG used;
    LONG gen;
};

struct xs_eiprobe_frame
{
    struct xs_eiprobe_ent *ents;
    struct xs_eiprobe_pre *pres;
    UINT32 count, npre;
    UINT64 frame;
};

struct xs_eiprobe_key
{
    UINT64 key;
    UINT32 kind, recs, zero, hash;
    UINT64 sum;
};

static SRWLOCK xs_eiprobe_lock = SRWLOCK_INIT;
static struct xs_eiprobe_ent *xs_eiprobe_ents;
static UINT32 xs_eiprobe_count, xs_eiprobe_cap;
static struct xs_eiprobe_pre *xs_eiprobe_pres;
static UINT32 xs_eiprobe_npre, xs_eiprobe_pre_cap;
static struct xs_eiprobe_ring xs_eiprobe_rings[XS_EIPROBE_RING];
static LONG xs_eiprobe_cur = -1;        /* ring in use, -1 before the first present of the world */
static struct xs_eiprobe_frame xs_eiprobe_frames[XS_EIPROBE_DELAY];
static UINT32 xs_eiprobe_nframes;
static struct xs_eiprobe_key *xs_eiprobe_keys;

#if 0 /* sampling at the present: superseded, the records are reset and rewritten between a draw and the present */
struct xs_eiprobe_buf
{
    ID3D12Resource *readback;
    ID3D12Resource *host;   /* the copy's source, kept until the copy has run */
    UINT64 va, lo, size, host_off;
    BYTE *cpu, *shadow;
};

struct xs_eiprobe_capture
{
    UINT64 frame;
    ID3D12Fence *fence;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    struct xs_eiprobe_ent *ents;
    UINT32 count, nbufs;
    struct xs_eiprobe_buf bufs[XS_EIPROBE_BUFS];
};

struct xs_eiprobe_last
{
    UINT64 rec;     /* title address of the record, 0 = free */
    UINT32 x, frame;
};

static UINT32 xs_eiprobe_nres;
static UINT64 xs_eiprobe_va[XS_EIPROBE_BUFS];
static struct xs_eiprobe_capture *xs_eiprobe_pending[XS_EIPROBE_PENDING];
static UINT32 xs_eiprobe_npending;
static struct xs_eiprobe_last *xs_eiprobe_table;
/* the upload shadow of each argument buffer's range at the capture before */
static struct { UINT64 va, lo, size; BYTE *shadow; } xs_eiprobe_prev[XS_EIPROBE_BUFS];
#endif

bool xs_eiprobe_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = XS_GETENV("XS_EI_PROBE"); on = (e && e[0] && e[0] != '0') ? 1 : 0; }
    return on != 0;
}

/* XS_EI_PROBE_PRE=<hex compute shader tag>[,..]: the shaders whose writable buffer views are read in front of their
 * dispatches. */
bool xs_eiprobe_pre_tag(UINT32 tag)
{
    static UINT32 tags[32];
    static LONG count = -1;
    LONG n = __atomic_load_n(&count, __ATOMIC_ACQUIRE), i;

    if (n < 0)
    {
        const char *e = XS_GETENV("XS_EI_PROBE_PRE");

        for (n = 0; e && *e && n < (LONG)ARRAY_SIZE(tags);)
        {
            char *end;
            UINT32 value = strtoul(e, &end, 16);

            if (end == e) break;
            tags[n++] = value;
            e = *end == ',' ? end + 1 : end;
        }
        __atomic_store_n(&count, n, __ATOMIC_RELEASE);
    }
    for (i = 0; i < n; ++i) if (tags[i] == tag) return true;
    return false;
}

static struct xs_eiprobe_pre *xs_eiprobe_next_sample(struct xs_cmd_list *cl)
{
    struct xs_eiprobe_pre *p;
    if (cl->eipp_count >= 2048) return NULL;
    if (cl->eipp_count == cl->eipp_cap)
    {
        UINT32 cap = cl->eipp_cap ? cl->eipp_cap * 2 : 64;

        p = cl->eipp ? HeapReAlloc(GetProcessHeap(), 0, cl->eipp, cap * sizeof(*p))
                : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*p));
        if (!p) return NULL;
        cl->eipp = p;
        cl->eipp_cap = cap;
    }
    p = &cl->eipp[cl->eipp_count];
    memset(p, 0, sizeof(*p));
    return p;
}

void xs_eiprobe_span(struct xs_cmd_list *cl, struct xs_resource *res, UINT64 va,
        UINT32 size, UINT32 id, UINT32 entry)
{
    LONG cur = __atomic_load_n(&xs_eiprobe_cur, __ATOMIC_ACQUIRE), at;
    struct xs_eiprobe_ring *ring;
    struct xs_eiprobe_pre *p;
    UINT64 base, off, width;

    if (cur < 0 || !res || !res->host_res || !size || size > (1u << 20)
            || !(ring = &xs_eiprobe_rings[cur])->res || va < res->xbox_va) return;
    off = va - res->xbox_va;
    if (off > res->desc.Width || size > res->desc.Width - off) return;
    base = ID3D12Resource_GetGPUVirtualAddress(res->host_res);
    if (res->host_va && base && res->host_va >= base) off += res->host_va - base;
    width = ID3D12Resource_GetDesc(res->host_res).Width;
    if (off > width || size > width - off || !(p = xs_eiprobe_next_sample(cl))) return;
    at = InterlockedExchangeAdd(&ring->used, size);
    if (at < 0 || (UINT32)at > XS_EIPROBE_RING_BYTES - size) return;
    ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, ring->res, at, res->host_res, off, size);
    p->va = va;
    p->slot = cur;
    p->gen = ring->gen;
    p->at = at;
    p->span_size = size;
    p->sample_id = id;
    p->entry = entry;
    ++cl->eipp_count;
}

/* In front of a dispatch that binds the address as a writable buffer view: copy what the card holds there into the
 * probe's ring and keep what title memory holds. Where the title sets a value from the processor before each use
 * (a counter back to zero) and the card's copy keeps what an earlier dispatch left, the two differ. */
void xs_eiprobe_pre(struct xs_cmd_list *cl, UINT32 tag, UINT32 table, UINT32 entry, UINT64 va)
{
    LONG cur = __atomic_load_n(&xs_eiprobe_cur, __ATOMIC_ACQUIRE), at;
    struct xs_eiprobe_ring *ring;
    struct xs_eiprobe_pre *p;
    struct xs_resource *res;
    D3D12_GPU_VIRTUAL_ADDRESS base;
    D3D12_RESOURCE_DESC hd;
    volatile bool readable = false;
    UINT64 off = 0, host_off;
    UINT32 i, first = 1;

    if (cur < 0 || !cl->host_cl || !(ring = &xs_eiprobe_rings[cur])->res || cl->eipp_count >= 2048) return;
    if (!(res = xs_va_lookup(cl->dev, va, &off)) || !res->host_res || res->mapped_upload_ptr || !res->cpu_ptr
            || res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || off + sizeof(p->cpu) > res->desc.Width)
        return;
    hd = ID3D12Resource_GetDesc(res->host_res);
    base = ID3D12Resource_GetGPUVirtualAddress(res->host_res);
    host_off = ((res->host_va && base && res->host_va >= base) ? res->host_va - base : 0) + off;
    if (hd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || host_off + sizeof(p->cpu) > hd.Width) return;
    /* the first dispatch of the list that binds the address, and one more */
    for (i = 0; i < cl->eipp_count; ++i)
    {
        if (cl->eipp[i].va != va) continue;
        if (!first) return;
        first = 0;
    }
    if (!(p = xs_eiprobe_next_sample(cl))) return;
    __TRY
    {
        memcpy(p->cpu, (const BYTE *)res->cpu_ptr + off, sizeof(p->cpu));
        readable = true;
    }
    __EXCEPT_PAGE_FAULT
    {
    }
    __ENDTRY
    if (!readable) return;
    at = InterlockedExchangeAdd(&ring->used, (LONG)sizeof(p->cpu));
    if (at < 0 || (UINT32)at + sizeof(p->cpu) > XS_EIPROBE_RING_BYTES) return;
    ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, ring->res, (UINT32)at, res->host_res, host_off,
            sizeof(p->cpu));
    p->va = va;
    p->tag = tag;
    p->table = table;
    p->entry = entry;
    p->first = first;
    p->slot = (UINT32)cur;
    p->gen = (UINT32)ring->gen;
    p->at = (UINT32)at;
    ++cl->eipp_count;
}

/* Called when a list (or a piece of it) stops recording: copy the records its indirect executions read, as they
 * stand behind the last of them, into the probe's ring. The host buffers are the ones those executions name, so
 * they live as long as the list needs them. */
void xs_eiprobe_capture(struct xs_cmd_list *cl)
{
    struct { ID3D12Resource *host; UINT64 lo, hi; UINT32 at; } runs[48];
    LONG cur = __atomic_load_n(&xs_eiprobe_cur, __ATOMIC_ACQUIRE);
    struct xs_eiprobe_ring *ring;
    UINT32 i, r, nruns = 0;

    if (cl->eip_done >= cl->eip_count) return;
    if (cur < 0 || !cl->host_cl || !(ring = &xs_eiprobe_rings[cur])->res)
    {
        cl->eip_done = cl->eip_count;
        return;
    }
    for (i = cl->eip_done; i < cl->eip_count; ++i)
    {
        struct xs_eiprobe_ent *e = &cl->eip[i];
        UINT64 lo = e->host_off, hi = lo + XS_EIPROBE_RECORD;

        e->at = ~0u;
        if (!e->host) continue;
        for (r = nruns; r-- > 0;)
        {
            if (runs[r].host != e->host || lo + 4096 < runs[r].lo || hi > runs[r].hi + 4096) continue;
            if (max(hi, runs[r].hi) - min(lo, runs[r].lo) > XS_EIPROBE_RUN_MAX) continue;
            runs[r].lo = min(lo, runs[r].lo);
            runs[r].hi = max(hi, runs[r].hi);
            break;
        }
        if (r == ~0u)
        {
            if (nruns == ARRAY_SIZE(runs)) continue;
            r = nruns++;
            runs[r].host = e->host;
            runs[r].lo = lo;
            runs[r].hi = hi;
        }
        e->at = r; /* the run, for now */
    }
    for (r = 0; r < nruns; ++r)
    {
        UINT32 size = (UINT32)(runs[r].hi - runs[r].lo);
        LONG at = InterlockedExchangeAdd(&ring->used, (LONG)size);

        runs[r].at = ~0u;
        if (at < 0 || (UINT32)at + size > XS_EIPROBE_RING_BYTES) continue;
        runs[r].at = (UINT32)at;
        ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, ring->res, (UINT32)at, runs[r].host, runs[r].lo, size);
    }
    for (i = cl->eip_done; i < cl->eip_count; ++i)
    {
        struct xs_eiprobe_ent *e = &cl->eip[i];

        if (e->at == ~0u) continue;
        r = e->at;
        e->at = runs[r].at == ~0u ? ~0u : runs[r].at + (UINT32)(e->host_off - runs[r].lo);
        e->slot = (UINT32)cur;
        e->gen = (UINT32)ring->gen;
    }
    cl->eip_done = cl->eip_count;
}

void xs_eiprobe_submit(struct xs_cmd_list *const *lists, UINT count)
{
    UINT32 j, n = 0, npre = 0;
    UINT i;

    for (i = 0; i < count; ++i)
    {
        if (!lists[i]) continue;
        n += lists[i]->eip_count;
        npre += lists[i]->eipp_count;
    }
    if (!n && !npre) return;
    AcquireSRWLockExclusive(&xs_eiprobe_lock);
    if (xs_eiprobe_npre + npre > xs_eiprobe_pre_cap)
    {
        UINT32 cap = max(xs_eiprobe_pre_cap * 2, xs_eiprobe_npre + npre + 1024);
        struct xs_eiprobe_pre *pres = xs_eiprobe_pres
                ? HeapReAlloc(GetProcessHeap(), 0, xs_eiprobe_pres, cap * sizeof(*pres))
                : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*pres));

        if (pres)
        {
            xs_eiprobe_pres = pres;
            xs_eiprobe_pre_cap = cap;
        }
    }
    for (i = 0; i < count; ++i)
    {
        if (!lists[i] || xs_eiprobe_npre + lists[i]->eipp_count > xs_eiprobe_pre_cap) continue;
        memcpy(xs_eiprobe_pres + xs_eiprobe_npre, lists[i]->eipp, lists[i]->eipp_count * sizeof(*xs_eiprobe_pres));
        xs_eiprobe_npre += lists[i]->eipp_count;
    }
    if (xs_eiprobe_count + n > xs_eiprobe_cap)
    {
        UINT32 cap = max(xs_eiprobe_cap * 2, xs_eiprobe_count + n + 4096);
        struct xs_eiprobe_ent *ents = xs_eiprobe_ents
                ? HeapReAlloc(GetProcessHeap(), 0, xs_eiprobe_ents, cap * sizeof(*ents))
                : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*ents));
        if (!ents)
        {
            ReleaseSRWLockExclusive(&xs_eiprobe_lock);
            return;
        }
        xs_eiprobe_ents = ents;
        xs_eiprobe_cap = cap;
    }
    for (i = 0; i < count; ++i)
    {
        if (!lists[i]) continue;
        for (j = 0; j < lists[i]->eip_count; ++j)
        {
            /* the host buffer is only compared from here on, never used */
            xs_eiprobe_ents[xs_eiprobe_count++] = lists[i]->eip[j];
        }
    }
    ReleaseSRWLockExclusive(&xs_eiprobe_lock);
}

/* What the executions of one frame read, by pipeline: records, records whose first argument is zero, the sum of
 * the first arguments and a hash of them in the order of execution. One frame that stands out from the one
 * before and the one after is a batch that was drawn, or left out, for that frame alone. */
static void xs_eiprobe_read(const struct xs_eiprobe_frame *f)
{
    UINT32 recs = 0, untaken = 0, stale = 0, unrun = 0, zero = 0, nkeys = 0, i, k, o;
    UINT32 pre_unrun = 0, pre_first = 0, pre_first_diff = 0, pre_later = 0, pre_later_diff = 0, pre_lines = 0;
    static UINT64 recs_from = ~0ull, recs_to;
    static LONG pre_total;
    bool list_recs;
    UINT64 sum = 0;
    char line[900];

    if (recs_from == ~0ull)
    {
        /* XS_EI_PROBE_RECS=<first frame>-<last frame>: every mesh dispatch record of those frames */
        const char *e = XS_GETENV("XS_EI_PROBE_RECS"), *dash = e ? strchr(e, '-') : NULL;

        recs_to = dash ? strtoul(dash + 1, NULL, 10) : 0;
        recs_from = e ? strtoul(e, NULL, 10) : ~0ull - 1;
    }
    list_recs = f->frame >= recs_from && f->frame <= recs_to;

    for (i = 0; i < f->npre; ++i)
    {
        const struct xs_eiprobe_pre *p = &f->pres[i];
        const struct xs_eiprobe_ring *ring = &xs_eiprobe_rings[p->slot % XS_EIPROBE_RING];
        UINT32 gpu[8];
        bool differs;

        if (!ring->map || (UINT32)ring->gen != p->gen) continue;
        if (p->span_size)
        {
            const char *dir = XS_GETENV("XS_DUMP_DIR");
            char path[MAX_PATH];
            HANDLE file;
            DWORD written = 0;
            if (!dir || p->at > XS_EIPROBE_RING_BYTES - p->span_size) continue;
            snprintf(path, sizeof(path), "%s\\cull_%05llu_%u_%u_%llx.bin", dir,
                    (unsigned long long)f->frame, p->sample_id, p->entry, (unsigned long long)p->va);
            if ((file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL)) != INVALID_HANDLE_VALUE)
            {
                WriteFile(file, ring->map + p->at, p->span_size, &written, NULL);
                CloseHandle(file);
            }
            if (written != p->span_size) WARN("Incomplete cull sample %s %lu/%u\n", path, written, p->span_size);
            continue;
        }
        if (p->at + sizeof(gpu) > XS_EIPROBE_RING_BYTES) continue;
        memcpy(gpu, ring->map + p->at, sizeof(gpu));
        if (gpu[0] == 0xeeeeeeeeu && gpu[1] == 0xeeeeeeeeu && gpu[7] == 0xeeeeeeeeu)
        {
            ++pre_unrun;
            continue;
        }
        differs = memcmp(gpu, p->cpu, sizeof(gpu)) != 0;
        if (p->first)
        {
            ++pre_first;
            pre_first_diff += differs;
        }
        else
        {
            ++pre_later;
            pre_later_diff += differs;
        }
        if (differs && pre_lines < (p->first ? 24u : 6u) && InterlockedIncrement(&pre_total) <= 20000)
        {
            ++pre_lines;
            WARN("EIPPD f=%I64u sh=%08x t%u+%u va=%#I64x first=%u cpu=%x,%x,%x,%x,%x,%x,%x,%x gpu=%x,%x,%x,%x,%x,%x,%x,%x\n",
                    f->frame, p->tag, p->table, p->entry, p->va, p->first, p->cpu[0], p->cpu[1], p->cpu[2], p->cpu[3],
                    p->cpu[4], p->cpu[5], p->cpu[6], p->cpu[7], gpu[0], gpu[1], gpu[2], gpu[3], gpu[4], gpu[5],
                    gpu[6], gpu[7]);
        }
    }
    if (f->npre)
        WARN("EIPP f=%I64u samples=%u unrun=%u first=%u differing=%u later=%u differing=%u\n", f->frame, f->npre,
                pre_unrun, pre_first, pre_first_diff, pre_later, pre_later_diff);

    if (!xs_eiprobe_keys && !(xs_eiprobe_keys = HeapAlloc(GetProcessHeap(), 0, XS_EIPROBE_KEYS * sizeof(*xs_eiprobe_keys))))
        return;
    for (i = 0, o = 0; i < f->count; ++i)
    {
        const struct xs_eiprobe_ent *e = &f->ents[i];
        const struct xs_eiprobe_ring *ring = &xs_eiprobe_rings[e->slot % XS_EIPROBE_RING];
        static struct { UINT64 va; const void *host; UINT64 lo, hi; } bufs[64];
        struct xs_eiprobe_key *key;
        UINT32 g[3];

        /* an argument buffer seen for the first time, or with another host buffer behind the same address */
        for (k = 0; k < ARRAY_SIZE(bufs) && bufs[k].va && bufs[k].va != e->va; ++k) ;
        if (k < ARRAY_SIZE(bufs) && e->host && (bufs[k].va != e->va || bufs[k].host != e->host))
        {
            WARN("EIP_ARGBUF f=%I64u va=%#I64x host=%p was=%p records %#I64x..%#I64x kind=%u\n", f->frame, e->va,
                    e->host, bufs[k].va ? bufs[k].host : NULL, bufs[k].lo, bufs[k].hi, e->kind);
            bufs[k].va = e->va;
            bufs[k].host = e->host;
            bufs[k].lo = ~0ull;
            bufs[k].hi = 0;
        }
        if (k < ARRAY_SIZE(bufs) && bufs[k].va == e->va)
        {
            bufs[k].lo = min(bufs[k].lo, e->aoff);
            bufs[k].hi = max(bufs[k].hi, e->aoff);
        }

        if (e->at == ~0u || e->at + XS_EIPROBE_RECORD > XS_EIPROBE_RING_BYTES || !ring->map)
        {
            ++untaken;
            continue;
        }
        if ((UINT32)ring->gen != e->gen)
        {
            ++stale;
            continue;
        }
        memcpy(g, ring->map + e->at, sizeof(g));
        if (g[0] == 0xeeeeeeeeu && g[1] == 0xeeeeeeeeu && g[2] == 0xeeeeeeeeu)
        {
            ++unrun; /* the list has not run yet, or never did */
            continue;
        }
        ++recs;
        sum += g[0];
        if (!g[0]) ++zero;
        if (list_recs && e->kind == 10)
        {
            o += snprintf(line + o, sizeof(line) - o, " %08x/%08x:%x.%I64x:%u", (UINT32)(e->key >> 32),
                    (UINT32)e->key, (UINT32)(e->va >> 12) & 0xfffff, e->aoff, g[0]);
            if (o > sizeof(line) - 60)
            {
                WARN("EIPR f=%I64u%s\n", f->frame, line);
                o = 0;
            }
        }
        for (k = 0; k < nkeys; ++k) if (xs_eiprobe_keys[k].key == e->key && xs_eiprobe_keys[k].kind == e->kind) break;
        if (k == nkeys)
        {
            if (nkeys == XS_EIPROBE_KEYS) continue;
            memset(&xs_eiprobe_keys[nkeys], 0, sizeof(xs_eiprobe_keys[0]));
            xs_eiprobe_keys[nkeys].key = e->key;
            xs_eiprobe_keys[nkeys].kind = e->kind;
            xs_eiprobe_keys[nkeys++].hash = 0x811c9dc5u;
        }
        key = &xs_eiprobe_keys[k];
        ++key->recs;
        key->sum += g[0];
        if (!g[0]) ++key->zero;
        key->hash = (key->hash ^ g[0]) * 0x01000193u;
    }
    if (o) WARN("EIPR f=%I64u%s\n", f->frame, line);
    WARN("EIP f=%I64u records=%u untaken=%u stale=%u unrun=%u zero=%u sum=%I64u keys=%u\n", f->frame, recs, untaken,
            stale, unrun, zero, sum, nkeys);
    for (k = 0, o = 0; k < nkeys; ++k)
    {
        const struct xs_eiprobe_key *key = &xs_eiprobe_keys[k];

        o += snprintf(line + o, sizeof(line) - o, " %u:%08x/%08x:%u:%u:%I64u:%08x", key->kind, (UINT32)(key->key >> 32),
                (UINT32)key->key, key->recs, key->zero, key->sum, key->hash);
        if (o > sizeof(line) - 80 || k == nkeys - 1)
        {
            WARN("EIPK f=%I64u%s\n", f->frame, line);
            o = 0;
        }
    }
}

void xs_eiprobe_present(struct xs_cmd_queue *q)
{
    struct xs_device *dev = q->dev;
    struct xs_eiprobe_frame done = {0};
    struct xs_eiprobe_ring *ring;
    struct xs_eiprobe_ent *ents;
    struct xs_eiprobe_pre *pres;
    UINT32 count, npre, next;

    AcquireSRWLockExclusive(&xs_eiprobe_lock);
    ents = xs_eiprobe_ents;
    count = xs_eiprobe_count;
    xs_eiprobe_ents = NULL;
    xs_eiprobe_count = xs_eiprobe_cap = 0;
    pres = xs_eiprobe_pres;
    npre = xs_eiprobe_npre;
    xs_eiprobe_pres = NULL;
    xs_eiprobe_npre = xs_eiprobe_pre_cap = 0;
    ReleaseSRWLockExclusive(&xs_eiprobe_lock);

    if (dev->in_3d_world < 2)
    {
        HeapFree(GetProcessHeap(), 0, ents);
        HeapFree(GetProcessHeap(), 0, pres);
        return;
    }
    if (xs_eiprobe_nframes == XS_EIPROBE_DELAY)
    {
        done = xs_eiprobe_frames[0];
        memmove(&xs_eiprobe_frames[0], &xs_eiprobe_frames[1], --xs_eiprobe_nframes * sizeof(xs_eiprobe_frames[0]));
    }
    xs_eiprobe_frames[xs_eiprobe_nframes].ents = ents;
    xs_eiprobe_frames[xs_eiprobe_nframes].count = count;
    xs_eiprobe_frames[xs_eiprobe_nframes].pres = pres;
    xs_eiprobe_frames[xs_eiprobe_nframes].npre = npre;
    xs_eiprobe_frames[xs_eiprobe_nframes++].frame = q->present_count;
    if (done.ents || done.pres)
    {
        xs_eiprobe_read(&done);
        HeapFree(GetProcessHeap(), 0, done.ents);
        HeapFree(GetProcessHeap(), 0, done.pres);
    }

    /* The next frame's lists copy into the next buffer; whatever still names its old contents sees a new generation. */
    next = (UINT32)(xs_eiprobe_cur + 1) % XS_EIPROBE_RING;
    ring = &xs_eiprobe_rings[next];
    if (!ring->res)
    {
        D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };
        D3D12_RESOURCE_DESC bd;
        void *map = NULL;

        memset(&bd, 0, sizeof(bd));
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = XS_EIPROBE_RING_BYTES;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&ring->res)) || !ring->res)
        {
            ring->res = NULL;
            return;
        }
        if (FAILED(ID3D12Resource_Map(ring->res, 0, NULL, &map)) || !map)
        {
            ID3D12Resource_Release(ring->res);
            ring->res = NULL;
            return;
        }
        ring->map = map;
    }
    InterlockedIncrement(&ring->gen);
    memset(ring->map, 0xee, XS_EIPROBE_RING_BYTES);
    InterlockedExchange(&ring->used, 0);
    __atomic_store_n(&xs_eiprobe_cur, (LONG)next, __ATOMIC_RELEASE);
}

#if 0 /* sampling at the present (see above) */
static void xs_eiprobe_free(struct xs_eiprobe_capture *c)
{
    UINT32 i;

    for (i = 0; i < c->nbufs; ++i)
    {
        if (c->bufs[i].readback) ID3D12Resource_Release(c->bufs[i].readback);
        HeapFree(GetProcessHeap(), 0, c->bufs[i].cpu);
        HeapFree(GetProcessHeap(), 0, c->bufs[i].shadow);
        if (c->bufs[i].host) ID3D12Resource_Release(c->bufs[i].host);
    }
    if (c->list) ID3D12GraphicsCommandList_Release(c->list);
    if (c->alloc) ID3D12CommandAllocator_Release(c->alloc);
    if (c->fence) ID3D12Fence_Release(c->fence);
    HeapFree(GetProcessHeap(), 0, c->ents);
    HeapFree(GetProcessHeap(), 0, c);
}

static void xs_eiprobe_analyse(struct xs_eiprobe_capture *c)
{
    UINT32 recs = 0, out = 0, zero = 0, gpu_written = 0, off = 0, on = 0, off_uploaded = 0, logged = 0;
    UINT32 lines = 0, lines_uploaded = 0, i, b;
    const BYTE *gpu[XS_EIPROBE_BUFS] = {0};
    const BYTE *prev_shadow[XS_EIPROBE_BUFS] = {0};
    UINT64 prev_lo[XS_EIPROBE_BUFS] = {0}, prev_size[XS_EIPROBE_BUFS] = {0};

    if (!xs_eiprobe_table && !(xs_eiprobe_table = VirtualAlloc(NULL, XS_EIPROBE_SLOTS * sizeof(*xs_eiprobe_table),
            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)))
        return;
    for (b = 0; b < c->nbufs; ++b)
    {
        const struct xs_eiprobe_buf *buf = &c->bufs[b];
        void *p = NULL;
        UINT64 lo, hi, at;
        UINT32 k;

        if (buf->readback && SUCCEEDED(ID3D12Resource_Map(buf->readback, 0, NULL, &p))) gpu[b] = p;
        for (k = 0; k < XS_EIPROBE_BUFS; ++k) if (xs_eiprobe_prev[k].shadow && xs_eiprobe_prev[k].va == buf->va) break;
        if (k == XS_EIPROBE_BUFS || !buf->shadow) continue;
        prev_shadow[b] = xs_eiprobe_prev[k].shadow;
        prev_lo[b] = xs_eiprobe_prev[k].lo;
        prev_size[b] = xs_eiprobe_prev[k].size;
        lo = max(buf->lo, prev_lo[b]);
        hi = min(buf->lo + buf->size, prev_lo[b] + prev_size[b]);
        for (at = lo; at + 64 <= hi; at += 64, ++lines)
            if (memcmp(buf->shadow + (at - buf->lo), prev_shadow[b] + (at - prev_lo[b]), 64)) ++lines_uploaded;
    }
    for (i = 0; i < c->count; ++i)
    {
        const struct xs_eiprobe_ent *e = &c->ents[i];
        const struct xs_eiprobe_buf *buf = &c->bufs[e->buf];
        UINT32 g[XS_EIPROBE_RECORD / 4], t[XS_EIPROBE_RECORD / 4], slot, probes;
        UINT64 rec = buf->va + e->aoff, line = e->aoff & ~63ull;
        struct xs_eiprobe_last *last = NULL;
        int uploaded = -1, line_is_title = -1;

        if (e->buf >= c->nbufs || !gpu[e->buf] || !buf->cpu || e->aoff < buf->lo
                || e->aoff + XS_EIPROBE_RECORD > buf->lo + buf->size)
        {
            ++out;
            continue;
        }
        ++recs;
        memcpy(g, gpu[e->buf] + (e->aoff - buf->lo), sizeof(g));
        memcpy(t, buf->cpu + (e->aoff - buf->lo), sizeof(t));
        if (!g[0]) ++zero;
        if (memcmp(g, t, 12)) ++gpu_written;
        if (line >= buf->lo && line + 64 <= buf->lo + buf->size)
        {
            line_is_title = !memcmp(gpu[e->buf] + (line - buf->lo), buf->cpu + (line - buf->lo), 64);
            if (prev_shadow[e->buf] && buf->shadow && line >= prev_lo[e->buf]
                    && line + 64 <= prev_lo[e->buf] + prev_size[e->buf])
                uploaded = !!memcmp(buf->shadow + (line - buf->lo), prev_shadow[e->buf] + (line - prev_lo[e->buf]), 64);
        }
        slot = (UINT32)((rec * 0x9e3779b97f4a7c15ull) >> 47) & (XS_EIPROBE_SLOTS - 1);
        for (probes = 0; probes < 64; ++probes, slot = (slot + 1) & (XS_EIPROBE_SLOTS - 1))
        {
            /* a record that was not read for a while makes room */
            if (!xs_eiprobe_table[slot].rec || xs_eiprobe_table[slot].rec == rec
                    || xs_eiprobe_table[slot].frame + 64 < (UINT32)c->frame)
            {
                last = &xs_eiprobe_table[slot];
                break;
            }
        }
        if (!last) continue;
        if (last->rec == rec && last->frame + 4 > (UINT32)c->frame && last->frame < (UINT32)c->frame
                && !last->x != !g[0])
        {
            if (g[0]) ++on;
            else
            {
                ++off;
                if (uploaded == 1) ++off_uploaded;
            }
            if (logged++ < 48)
                WARN("EI_FLIP f=%I64u kind=%u sh=%08x/%08x rec=%#I64x+%#I64x x %u -> %u (frame %u) gpu=%x,%x,%x,%x,%x,%x,%x,%x "
                        "title=%x,%x,%x,%x,%x,%x,%x,%x line_uploaded=%d line_is_title=%d\n", c->frame, e->kind,
                        (UINT32)(e->key >> 32), (UINT32)e->key, buf->va, e->aoff, last->x, g[0], last->frame,
                        g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7],
                        uploaded, line_is_title);
        }
        last->rec = rec;
        last->x = g[0];
        last->frame = (UINT32)c->frame;
    }
    WARN("EI_PROBE f=%I64u records=%u outside=%u zero=%u gpu_written=%u went_zero=%u (line uploaded %u) left_zero=%u "
            "lines=%u uploaded=%u bufs=%u\n", c->frame, recs, out, zero, gpu_written, off, off_uploaded, on, lines,
            lines_uploaded, c->nbufs);
    for (b = 0; b < c->nbufs; ++b)
    {
        struct xs_eiprobe_buf *buf = &c->bufs[b];
        UINT32 k, free_slot = XS_EIPROBE_BUFS;

        if (gpu[b]) ID3D12Resource_Unmap(buf->readback, 0, NULL);
        if (!buf->shadow) continue;
        for (k = 0; k < XS_EIPROBE_BUFS; ++k)
        {
            if (xs_eiprobe_prev[k].shadow && xs_eiprobe_prev[k].va == buf->va) break;
            if (!xs_eiprobe_prev[k].shadow && free_slot == XS_EIPROBE_BUFS) free_slot = k;
        }
        if (k == XS_EIPROBE_BUFS && (k = free_slot) == XS_EIPROBE_BUFS) continue;
        HeapFree(GetProcessHeap(), 0, xs_eiprobe_prev[k].shadow);
        xs_eiprobe_prev[k].va = buf->va;
        xs_eiprobe_prev[k].lo = buf->lo;
        xs_eiprobe_prev[k].size = buf->size;
        xs_eiprobe_prev[k].shadow = buf->shadow;
        buf->shadow = NULL;
    }
}

void xs_eiprobe_present(struct xs_cmd_queue *q)
{
    struct xs_device *dev = q->dev;
    UINT64 vas[XS_EIPROBE_BUFS];
    struct xs_eiprobe_capture *c;
    struct xs_eiprobe_ent *ents;
    UINT32 count, nres, i, copies = 0;

    while (xs_eiprobe_npending && ID3D12Fence_GetCompletedValue(xs_eiprobe_pending[0]->fence) >= 1)
    {
        xs_eiprobe_analyse(xs_eiprobe_pending[0]);
        xs_eiprobe_free(xs_eiprobe_pending[0]);
        memmove(&xs_eiprobe_pending[0], &xs_eiprobe_pending[1], --xs_eiprobe_npending * sizeof(xs_eiprobe_pending[0]));
    }

    AcquireSRWLockExclusive(&xs_eiprobe_lock);
    ents = xs_eiprobe_ents;
    count = xs_eiprobe_count;
    nres = xs_eiprobe_nres;
    memcpy(vas, xs_eiprobe_va, nres * sizeof(vas[0]));
    xs_eiprobe_ents = NULL;
    xs_eiprobe_count = xs_eiprobe_cap = xs_eiprobe_nres = 0;
    ReleaseSRWLockExclusive(&xs_eiprobe_lock);

    if (!count || dev->in_3d_world < 2 || !q->host_queue || xs_eiprobe_npending == XS_EIPROBE_PENDING
            || !(c = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c))))
    {
        HeapFree(GetProcessHeap(), 0, ents);
        return;
    }
    c->frame = q->present_count;
    c->ents = ents;
    c->count = count;
    c->nbufs = nres;
    for (i = 0; i < nres; ++i)
    {
        c->bufs[i].va = vas[i];
        c->bufs[i].lo = ~0ull;
    }
    for (i = 0; i < count; ++i)
    {
        struct xs_eiprobe_buf *buf = &c->bufs[ents[i].buf];
        UINT64 lo = ents[i].aoff & ~63ull, hi = (ents[i].aoff + XS_EIPROBE_RECORD + 63) & ~63ull;

        if (buf->lo == ~0ull)
        {
            buf->lo = lo;
            buf->size = hi - lo;
            continue;
        }
        /* keep the range bounded: records far from the first ones are counted as outside */
        if (lo < buf->lo && buf->lo + buf->size - lo <= XS_EIPROBE_RANGE_MAX)
        {
            buf->size += buf->lo - lo;
            buf->lo = lo;
        }
        if (hi > buf->lo + buf->size && hi - buf->lo <= XS_EIPROBE_RANGE_MAX) buf->size = hi - buf->lo;
    }
    if (FAILED(ID3D12Device2_CreateCommandAllocator(dev->host_dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&c->alloc))
            || FAILED(ID3D12Device2_CreateCommandList(dev->host_dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, c->alloc, NULL,
            &IID_ID3D12GraphicsCommandList, (void **)&c->list))
            || FAILED(ID3D12Device2_CreateFence(dev->host_dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
            (void **)&c->fence)))
    {
        xs_eiprobe_free(c);
        return;
    }
    for (i = 0; i < nres; ++i)
    {
        if (c->bufs[i].lo == ~0ull) continue;
        c->bufs[i].cpu = HeapAlloc(GetProcessHeap(), 0, c->bufs[i].size);
        c->bufs[i].shadow = HeapAlloc(GetProcessHeap(), 0, c->bufs[i].size);
    }
    /* A buffer is found again by its address. Its last release takes the device lock to leave the address index
     * before it frees anything, so what the index returns is whole while the lock is held. Only the host buffer
     * is kept beyond that, for the copy. */
    xs_dev_lock_enter(&dev->lock);
    for (i = 0; i < nres; ++i)
    {
        struct xs_eiprobe_buf *buf = &c->bufs[i];
        volatile bool cpu_read = false, shadow_read = false;
        D3D12_GPU_VIRTUAL_ADDRESS base;
        struct xs_resource *res;
        D3D12_RESOURCE_DESC hd;
        UINT64 offset = 0;

        if (buf->lo != ~0ull && (res = xs_va_lookup(dev, buf->va, &offset)) && !offset && res->xbox_va == buf->va
                && res->host_res && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                && buf->lo < res->desc.Width)
        {
            if (buf->size > res->desc.Width - buf->lo) buf->size = res->desc.Width - buf->lo;
            hd = ID3D12Resource_GetDesc(res->host_res);
            base = ID3D12Resource_GetGPUVirtualAddress(res->host_res);
            buf->host_off = (res->host_va && base && res->host_va >= base) ? res->host_va - base : 0;
            if (buf->host_off + buf->lo + buf->size <= hd.Width)
            {
                ID3D12Resource_AddRef(buf->host = res->host_res);
                __TRY
                {
                    const BYTE *cpu = res->cpu_ptr, *shadow = res->uav_buf_shadow;

                    if (buf->cpu && cpu)
                    {
                        memcpy(buf->cpu, cpu + buf->lo, buf->size);
                        cpu_read = true;
                    }
                    if (buf->shadow && shadow)
                    {
                        memcpy(buf->shadow, shadow + buf->lo, buf->size);
                        shadow_read = true;
                    }
                }
                __EXCEPT_PAGE_FAULT
                {
                }
                __ENDTRY
            }
        }
        if (!cpu_read)
        {
            HeapFree(GetProcessHeap(), 0, buf->cpu);
            buf->cpu = NULL;
        }
        if (!shadow_read)
        {
            HeapFree(GetProcessHeap(), 0, buf->shadow);
            buf->shadow = NULL;
        }
    }
    LeaveCriticalSection(&dev->lock);
    for (i = 0; i < nres; ++i)
    {
        struct xs_eiprobe_buf *buf = &c->bufs[i];
        D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };
        D3D12_RESOURCE_DESC bd;

        if (!buf->host) continue;
        memset(&bd, 0, sizeof(bd));
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = buf->size;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&buf->readback)))
            buf->readback = NULL;
    }
    /* Queue the readbacks at the present, behind everything the frame has sent to this host queue. */
    EnterCriticalSection(&dev->submit_lock);
    for (i = 0; i < nres; ++i)
    {
        if (!c->bufs[i].readback) continue;
        ID3D12GraphicsCommandList_CopyBufferRegion(c->list, c->bufs[i].readback, 0, c->bufs[i].host,
                c->bufs[i].host_off + c->bufs[i].lo, c->bufs[i].size);
        ++copies;
    }
    if (!copies || FAILED(ID3D12GraphicsCommandList_Close(c->list)))
    {
        LeaveCriticalSection(&dev->submit_lock);
        xs_eiprobe_free(c);
        return;
    }
    {
        ID3D12CommandList *one = (ID3D12CommandList *)c->list;

        ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, 1, &one);
        ID3D12CommandQueue_Signal(q->host_queue, c->fence, 1);
    }
    LeaveCriticalSection(&dev->submit_lock);
    xs_eiprobe_pending[xs_eiprobe_npending++] = c;
}
#endif

static void xs_frame_stat(struct xs_cmd_queue *pq)
{
    static const char *const names[XS_FT_COUNT] = { "exec", "uploads", "fence_wait", "transient_wait", "present", "close", "draw", "sync_wait", "pso_wait", "pso_compile", "pso_host",
            "up_collect", "up_lock", "up_heaps", "up_fullscan", "up_ww", "up_tex", "devlock_wait", "stage", "stage_sync",
            "sweep", "sweep_scan", "sweep_desc_wait", "gfx_root_skip", "up_tex_gpu", "pr_pump", "pr_swap",
            "ww_query", "ww_buffer", "ww_desc" };
    static struct
    {
        LONG64 ft_ticks[XS_FT_COUNT];
        LONG   ft_calls[XS_FT_COUNT];
        LONG64 gp_busy[16];
        LONG   gp_subs[16];
        LONG   gp_pending[16];
        UINT   gp_type[16];
        bool   gp_active[16];
        LONG   gp_count;
        LONG64 upload_bytes, upload_tex_bytes, stage_miss_bytes, stage_copy_bytes;
        LONG   ei_clamped[4], ei_windowed;
        LONG   stage_hits_fast, stage_hits_hash, stage_misses;
        LONG   stage_n_memo, stage_n_shared, stage_n_new, stage_n_same, stage_n_copy;
        LONG   stage_n_stale, stage_n_recycle, stage_n_pending, stage_n_fault, stage_n_refresh;
        LONG   tbl_n_resync, tbl_n_changed, desc_evictions, desc_evictions_old;
        LONG   ws_waits, ws_cuts, ws_held, ws_rel_value, ws_rel_flight, ws_rel_present, ws_rel_age, ws_signals_held;
    } acc;
    static LONG64 s_last, s_last_hud;
    static UINT64 s_last_frame;
    struct xs_device *dev = pq->dev;
    struct xs_hud_frame hf;
    LARGE_INTEGER fq;
    LONG64 now;
    char buf[1536];
    int o = 0, k;
    LONG64 t;
    LONG c, i, n;
    double ms;
    bool log_now;

    if (!dev) return;
    xs_opt_frame_dump(dev);
    log_now = dev->in_3d_world || !(pq->present_count % 50ull);
    if (!log_now && !xs_hud_enabled()) return;

    now = xs_ft_now();
    QueryPerformanceFrequency(&fq);
    ms = 1000.0 / (double)fq.QuadPart;

    memset(&hf, 0, sizeof(hf));
    hf.frame_num = pq->present_count;
    hf.wall_ms = s_last_hud ? (double)(now - s_last_hud) * ms : 0.0;
    s_last_hud = now;

    for (k = 0; k < XS_FT_COUNT; ++k)
    {
        xs_ft_take(k, &t, &c);
        hf.ft_ms[k] = (double)t * ms;
        hf.ft_calls[k] = c;
        acc.ft_ticks[k] += t;
        acc.ft_calls[k] += c;
    }

    AcquireSRWLockShared(&dev->epoch_queues_lock);
    n = dev->epoch_queue_count;
    if (n > 16) n = 16;
    if (n > acc.gp_count) acc.gp_count = n;
    for (i = 0; i < n; ++i)
    {
        struct xs_cmd_queue *q = dev->epoch_queues[i];
        LONG64 b;
        LONG s, p;
        if (!q || !q->gp_thread) continue;
        b = __atomic_exchange_n(&q->gp_busy_ticks, 0, __ATOMIC_SEQ_CST);
        s = InterlockedExchange(&q->gp_subs, 0);
        p = q->gp_pending;
        acc.gp_active[i] = true;
        acc.gp_type[i] = (UINT)q->m_Type;
        acc.gp_busy[i] += b;
        acc.gp_subs[i] += s;
        acc.gp_pending[i] = p;
        hf.gpu_prof_active = true;
        hf.gpu_busy_ms += (double)b * ms;
        hf.gpu_subs += s;
        hf.gpu_pending += p;
    }
    ReleaseSRWLockShared(&dev->epoch_queues_lock);

    hf.upload_bytes      = (UINT64)__atomic_exchange_n(&dev->upload_bytes, 0, __ATOMIC_SEQ_CST);
    hf.upload_tex_bytes  = (UINT64)__atomic_exchange_n(&dev->upload_tex_bytes, 0, __ATOMIC_SEQ_CST);
    hf.stage_miss_bytes  = (UINT64)__atomic_exchange_n(&dev->stage_miss_bytes, 0, __ATOMIC_SEQ_CST);
    hf.stage_copy_bytes  = (UINT64)__atomic_exchange_n(&dev->stage_copy_bytes, 0, __ATOMIC_SEQ_CST);
    acc.upload_bytes     += (LONG64)hf.upload_bytes;
    acc.upload_tex_bytes += (LONG64)hf.upload_tex_bytes;
    acc.stage_miss_bytes += (LONG64)hf.stage_miss_bytes;
    acc.stage_copy_bytes += (LONG64)hf.stage_copy_bytes;

    for (k = 0; k < 4; ++k)
    {
        hf.ei_clamped[k] = InterlockedExchange(&dev->ei_clamped[k], 0);
        acc.ei_clamped[k] += hf.ei_clamped[k];
    }
    hf.ei_windowed     = InterlockedExchange(&dev->ei_windowed, 0);
    hf.stage_hits_fast = InterlockedExchange(&dev->stage_hits_fast, 0);
    hf.stage_hits_hash = InterlockedExchange(&dev->stage_hits_hash, 0);
    hf.stage_misses    = InterlockedExchange(&dev->stage_misses, 0);
    acc.ei_windowed     += hf.ei_windowed;
    acc.stage_hits_fast += hf.stage_hits_fast;
    acc.stage_hits_hash += hf.stage_hits_hash;
    acc.stage_misses    += hf.stage_misses;

    if (dev->stage_ents)
    {
        hf.stage_n_memo    = InterlockedExchange(&dev->stage_n_memo, 0);
        hf.stage_n_shared  = InterlockedExchange(&dev->stage_n_shared, 0);
        hf.stage_n_new     = InterlockedExchange(&dev->stage_n_new, 0);
        hf.stage_n_same    = InterlockedExchange(&dev->stage_n_same, 0);
        hf.stage_n_copy    = InterlockedExchange(&dev->stage_n_copy, 0);
        hf.stage_n_stale   = InterlockedExchange(&dev->stage_n_stale, 0);
        hf.stage_n_recycle = InterlockedExchange(&dev->stage_n_recycle, 0);
        hf.stage_n_pending = InterlockedExchange(&dev->stage_n_pending, 0);
        hf.stage_n_fault   = InterlockedExchange(&dev->stage_n_fault, 0);
        acc.stage_n_memo    += hf.stage_n_memo;
        acc.stage_n_shared  += hf.stage_n_shared;
        acc.stage_n_new     += hf.stage_n_new;
        acc.stage_n_same    += hf.stage_n_same;
        acc.stage_n_copy    += hf.stage_n_copy;
        acc.stage_n_stale   += hf.stage_n_stale;
        acc.stage_n_recycle += hf.stage_n_recycle;
        acc.stage_n_pending += hf.stage_n_pending;
        acc.stage_n_fault   += hf.stage_n_fault;
    }

    hf.stage_n_refresh    = InterlockedExchange(&dev->stage_n_refresh, 0);
    hf.tbl_n_resync       = InterlockedExchange(&dev->tbl_n_resync, 0);
    hf.tbl_n_changed      = InterlockedExchange(&dev->tbl_n_changed, 0);
    hf.desc_evictions     = InterlockedExchange(&dev->desc_evictions, 0);
    hf.desc_evictions_old = InterlockedExchange(&dev->desc_evictions_old, 0);
    acc.stage_n_refresh    += hf.stage_n_refresh;
    acc.tbl_n_resync       += hf.tbl_n_resync;
    acc.tbl_n_changed      += hf.tbl_n_changed;
    acc.desc_evictions     += hf.desc_evictions;
    acc.desc_evictions_old += hf.desc_evictions_old;

    hf.ws_waits        = InterlockedExchange(&dev->ws_waits, 0);
    hf.ws_cuts         = InterlockedExchange(&dev->ws_cuts, 0);
    hf.ws_held         = InterlockedExchange(&dev->ws_held, 0);
    hf.ws_rel_value    = InterlockedExchange(&dev->ws_rel_value, 0);
    hf.ws_rel_flight   = InterlockedExchange(&dev->ws_rel_flight, 0);
    hf.ws_rel_present  = InterlockedExchange(&dev->ws_rel_present, 0);
    hf.ws_rel_age      = InterlockedExchange(&dev->ws_rel_age, 0);
    hf.ws_signals_held = InterlockedExchange(&dev->ws_signals_held, 0);
    acc.ws_waits        += hf.ws_waits;
    acc.ws_cuts         += hf.ws_cuts;
    acc.ws_held         += hf.ws_held;
    acc.ws_rel_value    += hf.ws_rel_value;
    acc.ws_rel_flight   += hf.ws_rel_flight;
    acc.ws_rel_present  += hf.ws_rel_present;
    acc.ws_rel_age      += hf.ws_rel_age;
    acc.ws_signals_held += hf.ws_signals_held;

    /* Per-frame execution counters for the HUD */
    hf.draws      = __atomic_exchange_n(&dev->hud_draws, 0, __ATOMIC_RELAXED);
    hf.dispatches = __atomic_exchange_n(&dev->hud_dispatches, 0, __ATOMIC_RELAXED);
    hf.meshes     = __atomic_exchange_n(&dev->hud_meshes, 0, __ATOMIC_RELAXED);
    hf.indirects  = __atomic_exchange_n(&dev->hud_indirects, 0, __ATOMIC_RELAXED);
    hf.pso_binds  = __atomic_exchange_n(&dev->hud_pso_binds, 0, __ATOMIC_RELAXED);
    hf.barriers   = __atomic_exchange_n(&dev->hud_barriers, 0, __ATOMIC_RELAXED);
    hf.copies     = __atomic_exchange_n(&dev->hud_copies, 0, __ATOMIC_RELAXED);
    for (k = 0; k < 4; ++k)
        hf.q_submits[k] = __atomic_exchange_n(&dev->hud_q_submits[k], 0, __ATOMIC_RELAXED);
    hf.q_cls        = __atomic_exchange_n(&dev->hud_q_cls, 0, __ATOMIC_RELAXED);
    hf.pso_drops    = pq->overlay_drops;
    hf.pso_left_out = __atomic_load_n(&dev->last_frame_left_out, __ATOMIC_RELAXED);

    xs_hud_on_frame(pq, &hf);

    if (!log_now) return;
    if (s_last)
    {
        /* Identify the measured interval, independent of when the log line
         * reaches stderr. Retain the counter precision near a frame deadline. */
        if (XS_GETENV("XS_FRAME_CLOCK") || xs_upload_intervals_enabled())
            o += snprintf(buf + o, sizeof(buf) - o, " qpc=%I64d..%I64d@%I64d", s_last, now, fq.QuadPart);
        for (k = 0; k < XS_FT_COUNT && o < (int)sizeof(buf) - 64; ++k)
        {
            if (acc.ft_calls[k])
            {
                UINT32 period = k == XS_FT_DRAW || k == XS_FT_STAGE ? xs_ft_sample_period(k) : 1u;

                o += snprintf(buf + o, sizeof(buf) - o, " %s=%.1f(%ld)", names[k], (double)acc.ft_ticks[k] * ms, (long)acc.ft_calls[k]);
                if (period > 1)
                    o += snprintf(buf + o, sizeof(buf) - o, " %s_sample=%u", names[k], period);
            }
        }
        for (i = 0; i < acc.gp_count && o < (int)sizeof(buf) - 64; ++i)
        {
            if (!acc.gp_active[i]) continue;
            if (acc.gp_subs[i] || acc.gp_busy[i])
                o += snprintf(buf + o, sizeof(buf) - o, " gpu_q%ld[t%u]=%.1f(%ld,pend %ld)", (long)i, acc.gp_type[i],
                        (double)acc.gp_busy[i] * ms, (long)acc.gp_subs[i], (long)acc.gp_pending[i]);
        }
        /* Bytes staged for host -> GPU copies; indirect executes clamped by their own dispatch (draw, indexed,
         * dispatch, mesh) / served from a clamp window (command_list.c, "Indirect clamp windows") */
        if (o < (int)sizeof(buf) - 64)
            o += snprintf(buf + o, sizeof(buf) - o, " upload=%.1fMiB(tex %.1f) ei_clamp=%ld/%ld/%ld/%ld ei_window=%ld",
                    (double)acc.upload_bytes / 1048576.0,
                    (double)acc.upload_tex_bytes / 1048576.0,
                    (long)acc.ei_clamped[0], (long)acc.ei_clamped[1],
                    (long)acc.ei_clamped[2], (long)acc.ei_clamped[3],
                    (long)acc.ei_windowed);
        if (o < (int)sizeof(buf) - 96)
            o += snprintf(buf + o, sizeof(buf) - o, " stage_fast/hash/miss=%ld/%ld/%ld(%.1fMiB)",
                    (long)acc.stage_hits_fast, (long)acc.stage_hits_hash,
                    (long)acc.stage_misses,
                    (double)acc.stage_miss_bytes / 1048576.0);
        /* Mirror slots (resource.c): binds answered from the list's own notes / by a slot that existed / by a new
         * slot; slots found unchanged / rewritten in place when brought up to date (MiB copied, new slots included);
         * notes whose slot was recycled before their list was given to a queue, next to the ring quarters recycled
         * (stale without a recycle would be a bug); rewrites of a slot that a list not yet run may read; reads of
         * title memory that faulted. */
        if (dev->stage_ents && o < (int)sizeof(buf) - 200)
            o += snprintf(buf + o, sizeof(buf) - o,
                    " mirror_memo/shared/new=%ld/%ld/%ld sync_same/changed=%ld/%ld(%.1fMiB) stale=%ld recycle=%ld pend_rw=%ld fault=%ld",
                    (long)acc.stage_n_memo, (long)acc.stage_n_shared,
                    (long)acc.stage_n_new, (long)acc.stage_n_same,
                    (long)acc.stage_n_copy,
                    (double)acc.stage_copy_bytes / 1048576.0,
                    (long)acc.stage_n_stale, (long)acc.stage_n_recycle,
                    (long)acc.stage_n_pending, (long)acc.stage_n_fault);
        if (o < (int)sizeof(buf) - 60)
            o += snprintf(buf + o, sizeof(buf) - o, " snap_refresh=%ld tbl_resync/changed=%ld/%ld desc_evict/old=%ld/%ld",
                    (long)acc.stage_n_refresh,
                    (long)acc.tbl_n_resync, (long)acc.tbl_n_changed,
                    (long)acc.desc_evictions,
                    (long)acc.desc_evictions_old);
        if (o < (int)sizeof(buf) - 120 && (acc.ws_waits || dev->sched_held))
            o += snprintf(buf + o, sizeof(buf) - o, " waits=%ld cuts=%ld held=%ld rel_value/flight/present/age=%ld/%ld/%ld/%ld sig_held=%ld still=%ld",
                    (long)acc.ws_waits, (long)acc.ws_cuts,
                    (long)acc.ws_held, (long)acc.ws_rel_value,
                    (long)acc.ws_rel_flight, (long)acc.ws_rel_present,
                    (long)acc.ws_rel_age, (long)acc.ws_signals_held,
                    (long)dev->sched_held);
        buf[o] = 0;
        if (o <= 860)
        {
            WARN("FRAME_T f=%I64u frames=%I64u in3d=%ld wall=%.1fms%s\n", pq->present_count, pq->present_count - s_last_frame,
                    (long)dev->in_3d_world, (double)(now - s_last) * ms, buf);
        }
        else
        {
            int split = 860;
            while (split > 400 && buf[split] != ' ') --split;
            WARN("FRAME_T f=%I64u frames=%I64u in3d=%ld wall=%.1fms%.*s\n", pq->present_count, pq->present_count - s_last_frame,
                    (long)dev->in_3d_world, (double)(now - s_last) * ms, split, buf);
            WARN("FRAME_T2 f=%I64u%s\n", pq->present_count, buf + split);
        }
        if (xs_exec_prof_enabled() && dev->in_3d_world >= 2)
        {
            LONG64 sw = __atomic_exchange_n(&g_exec_prof.sched_wait, 0, __ATOMIC_RELAXED);
            LONG64 rp = __atomic_exchange_n(&g_exec_prof.refresh_pages, 0, __ATOMIC_RELAXED);
            LONG64 ve = __atomic_exchange_n(&g_exec_prof.vk_exec, 0, __ATOMIC_RELAXED);
            LONG64 ei = __atomic_exchange_n(&g_exec_prof.exec_inner, 0, __ATOMIC_RELAXED);
            LONG64 pe = __atomic_exchange_n(&g_exec_prof.pump_in_exec, 0, __ATOMIC_RELAXED);
            LONG64 pt = __atomic_exchange_n(&g_exec_prof.pump_in_thread, 0, __ATOMIC_RELAXED);
            LONG64 px = __atomic_exchange_n(&g_exec_prof.pub_tex, 0, __ATOMIC_RELAXED);
            LONG64 rt = __atomic_exchange_n(&g_exec_prof.retire, 0, __ATOMIC_RELAXED);
            LONG swn = InterlockedExchange(&g_exec_prof.sched_wait_n, 0);
            LONG rpn = InterlockedExchange(&g_exec_prof.refresh_pages_n, 0);
            LONG ven = InterlockedExchange(&g_exec_prof.vk_exec_n, 0);
            LONG ein = InterlockedExchange(&g_exec_prof.exec_inner_n, 0);
            LONG pen = InterlockedExchange(&g_exec_prof.pump_in_exec_n, 0);
            LONG ptn = InterlockedExchange(&g_exec_prof.pump_in_thread_n, 0);
            LONG64 q0 = __atomic_exchange_n(&g_exec_prof.qtype_ticks[0], 0, __ATOMIC_RELAXED);
            LONG64 q2 = __atomic_exchange_n(&g_exec_prof.qtype_ticks[2], 0, __ATOMIC_RELAXED);
            LONG64 q3 = __atomic_exchange_n(&g_exec_prof.qtype_ticks[3], 0, __ATOMIC_RELAXED);
            LONG64 qo = __atomic_exchange_n(&g_exec_prof.qtype_ticks[5], 0, __ATOMIC_RELAXED);
            LONG q0n = InterlockedExchange(&g_exec_prof.qtype_n[0], 0);
            LONG q2n = InterlockedExchange(&g_exec_prof.qtype_n[2], 0);
            LONG q3n = InterlockedExchange(&g_exec_prof.qtype_n[3], 0);
            LONG qon = InterlockedExchange(&g_exec_prof.qtype_n[5], 0);
            WARN("EXEC_PROF f=%I64u sched_wait=%.1f(%ld) refresh_pg=%.1f(%ld) vk_exec=%.1f(%ld) inner=%.1f(%ld) pump_exec=%.1f(%ld) pump_thr=%.1f(%ld) pub_tex=%.1f retire=%.1f q[dir=%.1f(%ld) cmp=%.1f(%ld) cpy=%.1f(%ld) oth=%.1f(%ld)]\n",
                    pq->present_count, (double)sw * ms, (long)swn, (double)rp * ms, (long)rpn,
                    (double)ve * ms, (long)ven, (double)ei * ms, (long)ein,
                    (double)pe * ms, (long)pen, (double)pt * ms, (long)ptn,
                    (double)px * ms, (double)rt * ms,
                    (double)q0 * ms, (long)q0n, (double)q2 * ms, (long)q2n,
                    (double)q3 * ms, (long)q3n, (double)qo * ms, (long)qon);
        }
    }
    memset(&acc, 0, sizeof(acc));
    s_last = now;
    s_last_frame = pq->present_count;
}

static void xs_queue_dump_op_timing(struct xs_cmd_queue *q, struct xs_cmd_list *cl)
{
    static LONG s_logs = 0;
    static int s_min_ms = -1;
    UINT64 freq = 0, *ts = NULL, total;
    D3D12_RANGE rr;
    UINT32 n = cl->dbg_ts_count, k, j, top[16], ntop = 0;
    double ms;

    if (s_min_ms < 0) { const char *e = XS_GETENV("XS_OP_TIMING"); s_min_ms = (e && atoi(e) > 0) ? atoi(e) : 20; }
    if (FAILED(ID3D12CommandQueue_GetTimestampFrequency(q->host_queue, &freq)) || !freq) return;
    rr.Begin = 0; rr.End = (n + 1) * sizeof(UINT64);
    if (FAILED(ID3D12Resource_Map(cl->dbg_ts_buf, 0, &rr, (void **)&ts)) || !ts) return;
    total = (ts[n] > ts[0]) ? ts[n] - ts[0] : 0;
    ms = (double)total * 1000.0 / (double)freq;
    xs_opt_accumulate(q, cl, ts, n, freq);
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
    UINT64 safe = (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE);
    LONG i;

    AcquireSRWLockShared(&dev->epoch_queues_lock);
    for (i = 0; i < dev->epoch_queue_count; ++i)
    {
        struct xs_cmd_queue *q = dev->epoch_queues[i];
        UINT64 done, last;
        if (!q || !q->epoch_fence || !(last = __atomic_load_n(&q->epoch_last, __ATOMIC_ACQUIRE))) continue;
        done = ID3D12Fence_GetCompletedValue(q->epoch_fence);
        if (done >= last) continue;
        if (done < safe) safe = done;
    }
    ReleaseSRWLockShared(&dev->epoch_queues_lock);
    return safe;
}

bool xs_device_wait_safe_epoch(struct xs_device *dev, UINT64 target, DWORD timeout_ms)
{
    UINT64 submitted, wait_to;
    ULONGLONG deadline;

    if (!dev || !target) return true;
    submitted = (UINT64)__atomic_load_n(&dev->submit_epoch, __ATOMIC_ACQUIRE);
    wait_to = target <= submitted ? target : submitted;
    if (!wait_to || xs_device_gpu_safe_epoch(dev) >= wait_to) return true;

    deadline = GetTickCount64() + timeout_ms;
    for (;;)
    {
        ID3D12Fence *fence = NULL;
        UINT64 wait_val = 0;
        LONG i;

        AcquireSRWLockShared(&dev->epoch_queues_lock);
        for (i = 0; i < dev->epoch_queue_count; ++i)
        {
            struct xs_cmd_queue *q = dev->epoch_queues[i];
            UINT64 last, done;
            if (!q || !q->epoch_fence || !(last = __atomic_load_n(&q->epoch_last, __ATOMIC_ACQUIRE))) continue;
            if (last == ~(UINT64)0) continue;
            done = ID3D12Fence_GetCompletedValue(q->epoch_fence);
            if (done >= last || done >= wait_to) continue;
            fence = q->epoch_fence;
            ID3D12Fence_AddRef(fence);
            wait_val = last < wait_to ? last : wait_to;
            break;
        }
        ReleaseSRWLockShared(&dev->epoch_queues_lock);

        if (!fence) return xs_device_gpu_safe_epoch(dev) >= wait_to;
        if (ID3D12Fence_GetCompletedValue(fence) < wait_val)
        {
            ULONGLONG now = GetTickCount64();
            DWORD rem = now < deadline ? (DWORD)(deadline - now) : 0;
            if (!rem)
            {
                ID3D12Fence_Release(fence);
                return false;
            }
            if (xs_wait_fence(fence, wait_val, rem) != WAIT_OBJECT_0)
            {
                ID3D12Fence_Release(fence);
                return false;
            }
        }
        ID3D12Fence_Release(fence);
        if (xs_device_gpu_safe_epoch(dev) >= wait_to) return true;
        if (GetTickCount64() >= deadline) return false;
    }
}


static void xs_sched_pump(struct xs_device *dev, int force_all, struct xs_cmd_queue *presenting, bool flush_deferred);

/* Mark the queue busy before advancing the device-wide index, so a
 * concurrent sweep cannot count an epoch that has yet to reach the host. */
static UINT64 xs_cq_reserve_epoch(struct xs_cmd_queue *q)
{
    AcquireSRWLockExclusive(&q->epoch_lock);
    __atomic_store_n(&q->epoch_last, ~(UINT64)0, __ATOMIC_RELEASE);
    return (UINT64)InterlockedIncrement64(&q->dev->submit_epoch);
}

static UINT64 xs_cq_finish_epoch(struct xs_cmd_queue *q, UINT64 epoch, LONG64 started, HRESULT hr)
{
    __atomic_store_n(&q->epoch_last, epoch, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&q->epoch_lock);
    if (FAILED(hr))
    {
        WARN("Could not signal submission epoch %#I64x, hr %#lx.\n", epoch, hr);
        return 0;
    }
    xs_gp_submitted(q, epoch, started);
    return epoch;
}

static UINT64 xs_cq_signal_epoch(struct xs_cmd_queue *q, LONG64 started)
{
    UINT64 epoch;

    if (!q->epoch_fence) return 0;
    epoch = xs_cq_reserve_epoch(q);
    return xs_cq_finish_epoch(q, epoch, started, ID3D12CommandQueue_Signal(q->host_queue, q->epoch_fence, epoch));
}

static BOOL CALLBACK xs_get_execute_and_signal(INIT_ONCE *once, void *param, void **context)
{
    PFN_vkd3d_queue_execute_and_signal *execute = param;

    *execute = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_queue_execute_and_signal");
    return TRUE;
}

static BOOL CALLBACK xs_get_execute_sync(INIT_ONCE *once, void *param, void **context)
{
    PFN_vkd3d_queue_execute_sync *execute = param;

    *execute = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"), "vkd3d_queue_execute_sync");
    return TRUE;
}

static PFN_vkd3d_queue_execute_sync xs_backend_execute_sync(void)
{
    static INIT_ONCE init = INIT_ONCE_STATIC_INIT;
    static PFN_vkd3d_queue_execute_sync fn;

    return InitOnceExecuteOnce(&init, xs_get_execute_sync, &fn, NULL) ? fn : NULL;
}

static inline void xs_wc_fence(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("sfence" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static UINT64 xs_cq_execute_with_epoch_sync(struct xs_cmd_queue *q,
        unsigned int wait_count, const struct vkd3d_queue_fence_signal *waits,
        UINT count, ID3D12CommandList *const *lists, UINT chunk_size, LONG64 started,
        const struct vkd3d_queue_fence_signal *extra_sig,
        struct vkd3d_queue_fence_signal *guest, bool *transient_used)
{
    static INIT_ONCE init = INIT_ONCE_STATIC_INIT;
    static PFN_vkd3d_queue_execute_and_signal backend_execute;
    PFN_vkd3d_queue_execute_sync execute_sync = NULL;
    PFN_vkd3d_queue_execute_and_signal execute = NULL;
    struct vkd3d_queue_fence_signal signals[VKD3D_MAX_EXECUTE_SIGNALS];
    unsigned int signal_count = 0, wi;
    ID3D12Fence *transient;
    UINT64 epoch, value;
    HRESULT hr;

    xs_wc_fence();
    if (q->epoch_fence)
    {
        execute_sync = xs_backend_execute_sync();
        if (!execute_sync && q->shares_host_queue
                && InitOnceExecuteOnce(&init, xs_get_execute_and_signal, &backend_execute, NULL))
            execute = backend_execute;
    }
    epoch = q->epoch_fence && (execute_sync || execute || chunk_size) ? xs_cq_reserve_epoch(q) : 0;
    if ((transient = (execute_sync || execute) ? xs_device_prepare_transient_signal(q->dev, &value) : NULL))
        signals[signal_count++] = (struct vkd3d_queue_fence_signal){transient, value};
    if (transient_used) *transient_used = (!execute_sync && !execute) || transient;
    /* A long plain run shares its upload prelude and retirement point.
     * Keep the driver batches bounded and signal only after the last one. */
    if (wait_count && (!execute_sync || (chunk_size && count > chunk_size)))
    {
        for (wi = 0; wi < wait_count; ++wi)
            ID3D12CommandQueue_Wait(q->host_queue, waits[wi].fence, waits[wi].value);
        wait_count = 0;
    }
    while (chunk_size && count > chunk_size)
    {
        ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, chunk_size, lists);
        count -= chunk_size;
        lists += chunk_size;
    }
    if (!execute_sync && !execute)
    {
        ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, count, lists);
        xs_device_mark_transient_submitted(q->dev, q->host_queue);
        if (extra_sig && extra_sig->fence)
            ID3D12CommandQueue_Signal(q->host_queue, extra_sig->fence, extra_sig->value);
        return epoch ? xs_cq_finish_epoch(q, epoch, started,
                ID3D12CommandQueue_Signal(q->host_queue, q->epoch_fence, epoch)) : xs_cq_signal_epoch(q, started);
    }
    signals[signal_count++] = (struct vkd3d_queue_fence_signal){q->epoch_fence, epoch};
    if (extra_sig && extra_sig->fence && signal_count < VKD3D_MAX_EXECUTE_SIGNALS)
        signals[signal_count++] = *extra_sig;
    if (guest && signal_count < VKD3D_MAX_EXECUTE_SIGNALS)
    {
        signals[signal_count] = *guest;
        hr = execute_sync
                ? execute_sync(q->host_queue, wait_count, waits, count, lists, signal_count + 1, signals)
                : execute(q->host_queue, count, lists, signal_count + 1, signals);
        if (SUCCEEDED(hr))
            guest->fence = NULL;
    }
    /* A backend with a smaller signal limit can still attach the internal fences. */
    if (!guest || guest->fence)
    {
        hr = execute_sync
                ? execute_sync(q->host_queue, wait_count, waits, count, lists, signal_count, signals)
                : execute(q->host_queue, count, lists, signal_count, signals);
        if (FAILED(hr))
        {
            for (wi = 0; wi < wait_count; ++wi)
                ID3D12CommandQueue_Wait(q->host_queue, waits[wi].fence, waits[wi].value);
            ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, count, lists);
            if (transient) ID3D12CommandQueue_Signal(q->host_queue, transient, value);
            if (extra_sig && extra_sig->fence)
                ID3D12CommandQueue_Signal(q->host_queue, extra_sig->fence, extra_sig->value);
            hr = ID3D12CommandQueue_Signal(q->host_queue, q->epoch_fence, epoch);
        }
    }
    if (transient) ID3D12Fence_Release(transient);
    return xs_cq_finish_epoch(q, epoch, started, hr);
}

static UINT64 xs_cq_execute_with_epoch(struct xs_cmd_queue *q, UINT count,
        ID3D12CommandList *const *lists, UINT chunk_size, LONG64 started,
        struct vkd3d_queue_fence_signal *guest, bool *transient_used)
{
    return xs_cq_execute_with_epoch_sync(q, 0, NULL, count, lists, chunk_size, started, NULL, guest, transient_used);
}

static void xs_cq_retire_uploads(struct xs_cmd_queue *q, UINT32 slot, UINT64 epoch)
{
    ID3D12Fence *fence;
    UINT64 value;

    if (epoch)
    {
        fence = q->epoch_fence;
        value = q->upload_epoch_val = epoch;
        q->upload_epoch_slots |= 1ull << slot;
    }
    else
    {
        fence = q->upload_fence;
        value = ++q->upload_fence_val;
        q->upload_epoch_slots &= ~(1ull << slot);
        ID3D12CommandQueue_Signal(q->host_queue, fence, value);
    }
    q->upload_slot_fence_val[slot] = value;
    xs_device_retire_uploads(q->dev, fence, value);
}

/* One timeline write lands: the value, or the time at which the GPU got there. */
static void xs_apply_dwrite(struct xs_device *dev, const struct xs_dwrite *d)
{
    UINT64 val = d->val;
    if (d->kind == 3)
    {
        if (d->fence)
        {
            if (d->fence->gpu_va_mem && !ReadAcquire(&dev->fences_poisoned)
                    && __atomic_load_n(d->fence->gpu_va_mem, __ATOMIC_RELAXED) < val)
                __atomic_store_n(d->fence->gpu_va_mem, val, __ATOMIC_RELEASE);
            if (d->fence->published_fence)
                ID3D12Fence_Signal(d->fence->published_fence, val);
            IUnknown_Release((IUnknown *)d->fence);
        }
        return;
    }
    if (d->kind == 1) val = xs_gpu_clock_now(dev);
    else if (d->kind == 2)
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        val = (UINT64)t.QuadPart;
    }
    /* timestamps take their value only now; what the list streamed was the recorded placeholder */
    xs_apply_va_write(dev, d->va, val, d->size, d->kind == 0);
}

/* The last guest queue may be released while the host is waiting on a
 * future signal. Let the worker drain independently of the wrapper. Each
 * batch holds the device through its last scheduler access. The last such
 * release can itself tear down the device on this thread. */
static void xs_dw_queue_stop(struct xs_dw_queue *dw)
{
    HANDLE thread;
    bool join;

    if (!dw) return;
    EnterCriticalSection(&dw->lock);
    thread = dw->thread;
    join = !dw->head && GetThreadId(thread) != GetCurrentThreadId();
    dw->stopping = true;
    SetEvent(dw->work_event);
    LeaveCriticalSection(&dw->lock);
    if (join) WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
}

static void xs_dw_queue_free(struct xs_dw_queue *dw)
{
    if (dw->work_event) CloseHandle(dw->work_event);
    if (dw->fence) ID3D12Fence_Release(dw->fence);
    ID3D12CommandQueue_Release(dw->host_queue);
    DeleteCriticalSection(&dw->lock);
    HeapFree(GetProcessHeap(), 0, dw);
}

/* Deferred GPU-timeline writes (see record_va_write): applied in submission order after GPU completion.
 * Queues sharing dev->shared_host_queue share dev->shared_dw so label writes from q0/q2/... land in
 * strict monotonic submit-epoch order and an older queue's worker can never overwrite a newer reset. */
static DWORD WINAPI xs_dw_worker_proc(void *arg)
{
    struct xs_dw_queue *dw = arg;
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    for (;;)
    {
        struct xs_dwrite_batch *b;
        ID3D12Fence *fence;
        bool removed;
        UINT32 i;
        EnterCriticalSection(&dw->lock);
        if (!(b = dw->head))
        {
            bool stopping = dw->stopping;

            LeaveCriticalSection(&dw->lock);
            if (stopping) break;
            if (dw->dev->removal_event && !ReadAcquire(&dw->dev->fences_poisoned))
            {
                HANDLE hs[2] = {dw->work_event, dw->dev->removal_event};
                DWORD wr = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
                if (wr == WAIT_OBJECT_0 + 1 && dw->dev->host_dev
                        && FAILED(ID3D12Device2_GetDeviceRemovedReason(dw->dev->host_dev)))
                    xs_device_poison_fences_on_removal(dw->dev);
            }
            else
                WaitForSingleObject(dw->work_event, INFINITE);
            continue;
        }
        LeaveCriticalSection(&dw->lock);
        fence = b->epoch_fence;
        if (ID3D12Fence_GetCompletedValue(fence) < b->fence_value)
        {
            if (ev && SUCCEEDED(ID3D12Fence_SetEventOnCompletion(fence, b->fence_value, ev)))
                WaitForSingleObject(ev, INFINITE);
            else
                while (ID3D12Fence_GetCompletedValue(fence) < b->fence_value) Sleep(1);
        }
        /* Removal wakes the relay without completing the queued copies. Drop
         * their references without publishing data, labels or timestamps,
         * while poisoning Scarlett fence GPU-VA memory to UINT64_MAX. */
        removed = ID3D12Fence_GetCompletedValue(fence) == ~(UINT64)0 && dw->dev->host_dev
                && FAILED(ID3D12Device2_GetDeviceRemovedReason(dw->dev->host_dev));
        if (removed)
            xs_device_poison_fences_on_removal(dw->dev);
        if (!removed)
            for (i = 0; i < b->rb_n; ++i)
                xs_apply_readback(dw->dev, &b->rb[i]);
        xs_readbacks_release(b->rb, b->rb_n);
        for (i = 0; i < b->n; ++i)
        {
            if (!removed)
                xs_apply_dwrite(dw->dev, &b->w[i]);
            else if (b->w[i].kind == 3 && b->w[i].fence)
                IUnknown_Release((IUnknown *)b->w[i].fence);
        }
        /* out of the line first (xs_wait_pending_value reads the entries under the lock), then freed */
        EnterCriticalSection(&dw->lock);
        if (!(dw->head = b->next)) dw->tail = NULL;
        LeaveCriticalSection(&dw->lock);
        ID3D12Fence_Release(b->epoch_fence);
        if (b->done) InterlockedExchange(b->done, 1);
        else HeapFree(GetProcessHeap(), 0, b);
        /* a value another queue stands at may have landed */
        if (ReadAcquire(&dw->dev->sched_held))
        {
            if (dw->dev->sched_thread && dw->dev->sched_event)
                SetEvent(dw->dev->sched_event);
            else
            {
                EnterCriticalSection(&dw->dev->submit_lock);
                xs_sched_pump(dw->dev, 0, NULL, false);
                LeaveCriticalSection(&dw->dev->submit_lock);
            }
        }
        xs_device_release(dw->dev);
    }
    if (ev) CloseHandle(ev);
    xs_dw_queue_free(dw);
    return 0;
}

static struct xs_dw_queue *xs_dw_queue_create(struct xs_device *dev, ID3D12CommandQueue *host_queue)
{
    struct xs_dw_queue *dw;

    if (!(dw = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*dw)))) return NULL;
    dw->dev = dev;
    dw->host_queue = host_queue;
    ID3D12CommandQueue_AddRef(host_queue);
    InitializeCriticalSection(&dw->lock);
    if (SUCCEEDED(ID3D12Device2_CreateFence(dev->host_dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
            (void **)&dw->fence)))
    {
        dw->work_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        dw->thread = dw->work_event ? CreateThread(NULL, 0, xs_dw_worker_proc, dw, 0, NULL) : NULL;
        if (dw->thread) return dw;
    }
    xs_dw_queue_free(dw);
    return NULL;
}

/* Enqueue the completion and its payload as one allocation. If allocation
 * failed after submission, the caller lends its records until retirement.
 * Never expose the labels early or drop a buffer still in GPU use. */
static void xs_dw_enqueue(struct xs_cmd_queue *q, struct xs_dwrite_batch *b,
        ID3D12Fence *fence, UINT64 value, bool borrowed)
{
    struct xs_dw_queue *dw = q->dw;
    LONG done = 0;

    b->next = NULL;
    b->done = borrowed ? &done : NULL;
    b->epoch_fence = fence ? fence : q->dw_fence;
    ID3D12Fence_AddRef(b->epoch_fence);
    xs_device_addref(dw->dev);
    xs_readbacks_ref(b->rb, b->rb_n);
    EnterCriticalSection(&dw->lock);
    b->fence_value = fence ? value : ++dw->val;
    if (!fence)
        ID3D12CommandQueue_Signal(q->host_queue, q->dw_fence, b->fence_value);
    if (dw->tail) dw->tail->next = b;
    else dw->head = b;
    dw->tail = b;
    LeaveCriticalSection(&dw->lock);
    SetEvent(dw->work_event);
    if (borrowed)
        while (!ReadAcquire(&done)) Sleep(1);
}

static struct xs_dwrite_batch *xs_dw_alloc(UINT32 n, UINT32 rb_n)
{
    return HeapAlloc(GetProcessHeap(), 0, sizeof(struct xs_dwrite_batch)
            + n * sizeof(struct xs_dwrite) + rb_n * sizeof(struct xs_readback));
}

static void xs_queue_defer_fence_gpu_va(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val)
{
    struct xs_dwrite_batch local, *b;
    struct xs_dwrite w;

    if (!f || !f->gpu_va_mem) return;
    if (!(b = xs_dw_alloc(1, 0))) b = &local;
    w = (struct xs_dwrite){(UINT_PTR)f->gpu_va_mem, val, 8, 3, f};
    IUnknown_AddRef((IUnknown *)f);
    if (b != &local) *(struct xs_dwrite *)(b + 1) = w;
    b->w = b == &local ? &w : (const struct xs_dwrite *)(b + 1);
    b->n = 1;
    b->rb = NULL;
    b->rb_n = 0;
    /* A guest fence can rewind before the worker gets to it. Use a
     * separate monotonic point when it gates CPU-visible publication. */
    xs_dw_enqueue(q, b, f->published_fence ? NULL : f->host_fence, val, b == &local);
}

static void xs_queue_defer_writes(struct xs_cmd_queue *q, const struct xs_unit *units,
        struct xs_cmd_list *const *lists, UINT count, UINT64 epoch, UINT32 total, UINT32 rb_total)
{
    ID3D12Fence *fence = epoch ? q->epoch_fence : NULL;
    struct xs_dwrite_batch *b;
    struct xs_readback *rb;
    struct xs_dwrite *w;
    UINT i;

    if (lists)
        for (i = 0; i < count; ++i)
            if (lists[i])
            {
                total += lists[i]->dw_count;
                rb_total += lists[i]->rb_count;
            }
    if (!total && !rb_total) return;
    if (!(b = xs_dw_alloc(total, rb_total)))
    {
        struct xs_dwrite_batch local = {0};

        for (i = 0; i < count; ++i)
        {
            if (lists && !lists[i]) continue;
            local.rb = units ? units[i].rb : lists[i]->rb;
            local.rb_n = units ? units[i].rb_count : lists[i]->rb_count;
            if (local.rb_n) xs_dw_enqueue(q, &local, fence, epoch, true);
        }
        local.rb_n = 0;
        for (i = 0; i < count; ++i)
        {
            if (lists && !lists[i]) continue;
            local.w = units ? units[i].dw : lists[i]->dw;
            local.n = units ? units[i].dw_count : lists[i]->dw_count;
            if (local.n) xs_dw_enqueue(q, &local, fence, epoch, true);
        }
        return;
    }
    w = (struct xs_dwrite *)(b + 1);
    rb = (struct xs_readback *)(w + total);
    b->w = w;
    b->n = total;
    b->rb = rb;
    b->rb_n = rb_total;
    for (i = 0; i < count; ++i)
    {
        UINT32 n, rb_n;
        if (lists && !lists[i]) continue;
        n = units ? units[i].dw_count : lists[i]->dw_count;
        rb_n = units ? units[i].rb_count : lists[i]->rb_count;
        if (n) memcpy(w, units ? units[i].dw : lists[i]->dw, n * sizeof(*w));
        if (rb_n) memcpy(rb, units ? units[i].rb : lists[i]->rb, rb_n * sizeof(*rb));
        w += n;
        rb += rb_n;
    }
    xs_dw_enqueue(q, b, fence, epoch, false);
}

/* ---- Queue order ---------------------------------------------------------------------------------------------
 * The console runs each title queue as its own stream, and a list may hold waits (Wait32BitValueX /
 * Wait64BitValueX): the queue runs the list up to the wait and stands there until the value at an address compares
 * true. The values are written by other queues' lists at the bottom of the pipe. The title orders the work of its
 * five queues this way; without it a compute list that lights the scene runs before the depth pass it waits for.
 *
 * Here every direct and compute title queue submits to one host queue, so what is sent first runs first, and one
 * lock (dev->sched_lock) orders all submissions. A list recorded with waits arrives as pieces (command_list.c,
 * xs_cl_cut). A piece is sent when the waits standing before it hold: the value in title memory compares true, or
 * a piece already sent (still in flight) will write a value that does - host order then guarantees the rest. What
 * cannot be sent is held in the queue's line, with everything the queue is given afterwards (pieces, fence
 * signals). Submissions and fence completions wake the scheduler. Waits on guest memory still poll because
 * the CPU can write the value directly. So that nothing can stand for ever: a present sends what the presenting queue holds
 * and what other queues have held for a whole frame, and anything held longer than XS_HOLD_MAX_MS (default 1000)
 * is sent. The counts are on the FRAME_T line (waits, cuts, held, released by value / flight / present / age).
 * XS_NO_WAITS=1: waits are ignored, as before. */
enum { XS_HELD_PART, XS_HELD_SIGNAL, XS_HELD_FENCE_WAIT, XS_HELD_PRESENT };

struct xs_held
{
    struct xs_held             *next;
    struct xs_submission_ticket ticket;
    UINT8                       kind;
    bool                        deferred;    /* coalesced: waits for the next ordering point (xs_sched_flush_locked) */
    struct xs_host_list        *recording;   /* retained until this submission reaches the host queue */
    UINT32                      wait_count, dw_count, rb_count;
    struct xs_gpu_wait         *waits;       /* these three follow the entry in its allocation */
    struct xs_dwrite           *dw;
    struct xs_readback         *rb;
    ID3D12Fence                *host_fence;  /* signal / fence wait: a reference is held */
    struct xs_fence            *guest_fence; /* signal: its title-visible value lands when the signal is sent */
    HANDLE                      fence_event; /* armed completion callback's wake target */
    LONG                        fence_reached;
    UINT64                      fence_val;
    ULONGLONG                   since_ms;
    UINT64                      since_frame;
    UINT64                      enq_seq;
    UINT64                      stage_seq;
    bool                        stage_writes;
    struct xs_stage_late       *late;        /* XS_STAGE_LATE: the mirror notes of the piece's ExecuteCommandLists */
    struct xs_resource         *present_src; /* XS_HELD_PRESENT: retained swapchain source */
    UINT32                      present_w, present_h;
    DXGI_FORMAT                 present_fmt;
    UINT                        present_sync;
    LONG64                      present_seq;
};

bool xs_waits_enabled(void)
{
    static int on = -1;
    if (on < 0)
        on = (xs_single_queue_mode() && !XS_GETENV("XS_NO_WAITS") && !XS_GETENV("XS_SYNC_CL") && !XS_GETENV("XS_OP_TIMING")
                && !XS_GETENV("XS_BREADCRUMB") && !XS_GETENV("XS_SERIAL_CL") && !XS_GETENV("XS_REC_OPS")) ? 1 : 0;
    return on;
}

static SRWLOCK s_cl_pool_lock = SRWLOCK_INIT;
static SRWLOCK s_host_alloc_lock = SRWLOCK_INIT;

struct xs_host_chunk
{
    ID3D12CommandAllocator *alloc;
    struct xs_host_chunk *next;
};

struct xs_host_alloc
{
    struct xs_device *dev;
    ID3D12CommandAllocator *alloc;
    struct xs_host_chunk *chunks;
    UINT32 list_count;
    struct xs_host_alloc *next;
    struct xs_host_alloc *chained;
    UINT64 rt_scratch_lease;
    D3D12_COMMAND_LIST_TYPE type;
    volatile LONG leases;
    volatile LONG recording;
    volatile LONG64 last_submit_epoch;
    volatile LONG dirty;
    struct xs_indirect_upload *indirect_uploads;
    struct xs_resource **indirect_sources;
    UINT32 indirect_source_count;
    bool has_mirror_handoff;
    UINT64 mirror_pages[192];
    struct xs_mirror_spill_ref *mirror_spills;
};

/* Only one list records on this host allocator at once. Closed lists can
 * still overlap on the GPU, so give each recording its own slice. */
UINT64 xs_host_rt_scratch(struct xs_cmd_list *cl)
{
    struct xs_host_alloc *ha = cl->host_recording ? cl->host_recording->host_alloc : NULL;

    return ha ? xs_rt_borrow_scratch(cl->dev, &ha->rt_scratch_lease) : 0;
}

static UINT xs_cl_pool_index(D3D12_COMMAND_LIST_TYPE t)
{
    return t == D3D12_COMMAND_LIST_TYPE_DIRECT ? 0u
            : t == D3D12_COMMAND_LIST_TYPE_COMPUTE ? 1u
            : t == D3D12_COMMAND_LIST_TYPE_BUNDLE ? 3u
            : 2u;
}

static void xs_host_alloc_release_lease(struct xs_host_alloc *ha);

static void xs_host_alloc_clear_handoff(struct xs_host_alloc *ha)
{
    struct xs_host_alloc *chained;

    if (!ha) return;
    if (ha->rt_scratch_lease) xs_rt_return_scratch(ha->dev, &ha->rt_scratch_lease);
    if (ha->indirect_uploads)
    {
        struct xs_indirect_upload *u = ha->indirect_uploads;
        ha->indirect_uploads = NULL;
        xs_device_release_indirect_upload_list(ha->dev, u);
    }
    if (ha->indirect_sources)
    {
        while (ha->indirect_source_count)
        {
            struct xs_resource *src = ha->indirect_sources[--ha->indirect_source_count];
            IUnknown_Release((IUnknown *)src);
        }
        HeapFree(GetProcessHeap(), 0, ha->indirect_sources);
        ha->indirect_sources = NULL;
    }
    if (ha->has_mirror_handoff)
    {
        ha->has_mirror_handoff = false;
        xs_mirror_pages_release(ha->dev, ha->mirror_pages, &ha->mirror_spills);
    }
    if ((chained = ha->chained))
    {
        ha->chained = NULL;
        xs_host_alloc_release_lease(chained);
    }
}

/* The Vulkan pool behind a D3D12 allocator retains its command buffers.
 * A long recording sequence on one guest allocator should not make every
 * later short sequence reset all those buffers. Keep a small base with
 * each lease and borrow additional allocators for longer sequences. */
enum
{
    XS_HOST_BASE_LISTS = 4,
    XS_HOST_CHUNK_LISTS = 32,
    XS_HOST_CACHED_CHUNKS = 64,
};

static void xs_host_chunk_destroy(struct xs_host_chunk *chunk)
{
    ID3D12CommandAllocator_Release(chunk->alloc);
    HeapFree(GetProcessHeap(), 0, chunk);
}

/* The caller owns ha's exclusive recording claim. Even when it has to
 * change the backing allocator, the host list keeps the same logical
 * lease and participates in the same submission and snapshot lifetime. */
static ID3D12CommandAllocator *xs_host_alloc_for_recording(struct xs_host_alloc *ha)
{
    const char *enabled = XS_GETENV("XS_COMMAND_CHUNKS");
    struct xs_device *dev = ha->dev;
    struct xs_host_chunk *chunk;
    UINT t;

    if (!enabled || strcmp(enabled, "1")) return ha->alloc;
    if (ha->list_count >= (ha->chunks ? XS_HOST_CHUNK_LISTS : XS_HOST_BASE_LISTS))
    {
        t = xs_cl_pool_index(ha->type);
        AcquireSRWLockExclusive(&s_host_alloc_lock);
        if ((chunk = dev->host_chunks[t]))
        {
            dev->host_chunks[t] = chunk->next;
            --dev->host_chunk_count[t];
        }
        ReleaseSRWLockExclusive(&s_host_alloc_lock);

        if (!chunk && (chunk = HeapAlloc(GetProcessHeap(), 0, sizeof(*chunk))))
        {
            if (FAILED(ID3D12Device2_CreateCommandAllocator(dev->host_dev, ha->type,
                    &IID_ID3D12CommandAllocator, (void **)&chunk->alloc)))
            {
                HeapFree(GetProcessHeap(), 0, chunk);
                chunk = NULL;
            }
        }
        /* The existing allocator remains usable if growth fails. */
        if (!chunk) return ha->chunks ? ha->chunks->alloc : ha->alloc;
        chunk->next = ha->chunks;
        ha->chunks = chunk;
        ha->list_count = 0;
    }
    ++ha->list_count;
    return ha->chunks ? ha->chunks->alloc : ha->alloc;
}

/* Called only after both lease retirement and GPU completion, including
 * all predecessors sharing the snapshots. Publish only reset allocators.
 * A failed reset must leave the lease dirty even on the in-place path. */
static HRESULT xs_host_alloc_reset(struct xs_host_alloc *ha)
{
    struct xs_device *dev = ha->dev;
    struct xs_host_chunk *chunk;
    UINT t = xs_cl_pool_index(ha->type);
    HRESULT hr;

    if (!ReadAcquire(&ha->dirty)) return S_OK;
    if (FAILED(hr = ID3D12CommandAllocator_Reset(ha->alloc))) return hr;
    while ((chunk = ha->chunks))
    {
        if (FAILED(hr = ID3D12CommandAllocator_Reset(chunk->alloc))) return hr;
        ha->chunks = chunk->next;
        AcquireSRWLockExclusive(&s_host_alloc_lock);
        if (dev->host_chunk_count[t] < XS_HOST_CACHED_CHUNKS)
        {
            chunk->next = dev->host_chunks[t];
            dev->host_chunks[t] = chunk;
            ++dev->host_chunk_count[t];
            chunk = NULL;
        }
        ReleaseSRWLockExclusive(&s_host_alloc_lock);
        if (chunk) xs_host_chunk_destroy(chunk);
    }
    ha->list_count = 0;
    InterlockedExchange(&ha->dirty, 0);
    return S_OK;
}

static void xs_host_alloc_destroy(struct xs_host_alloc *ha)
{
    struct xs_host_chunk *chunk;

    if (!ha) return;
    xs_host_alloc_clear_handoff(ha);
    while ((chunk = ha->chunks))
    {
        ha->chunks = chunk->next;
        xs_host_chunk_destroy(chunk);
    }
    if (ha->alloc) ID3D12CommandAllocator_Release(ha->alloc);
    HeapFree(GetProcessHeap(), 0, ha);
}

static bool xs_host_alloc_ready(const struct xs_host_alloc *ha, UINT64 safe_epoch)
{
    const struct xs_host_alloc *c;

    if (ReadAcquire(&ha->recording) || (UINT64)__atomic_load_n(&ha->last_submit_epoch, __ATOMIC_ACQUIRE) > safe_epoch)
        return false;
    for (c = ha->chained; c; c = c->chained)
    {
        if (ReadAcquire(&c->recording) || ReadAcquire(&c->leases) > 1
                || (UINT64)__atomic_load_n(&c->last_submit_epoch, __ATOMIC_ACQUIRE) > safe_epoch)
            return false;
    }
    return true;
}

static void xs_host_alloc_release_lease(struct xs_host_alloc *ha)
{
    struct xs_device *dev;
    UINT t;
    bool clean;

    if (!ha || InterlockedDecrement(&ha->leases) > 0) return;
    dev = ha->dev;
    if (!dev)
    {
        xs_host_alloc_destroy(ha);
        return;
    }
    t = xs_cl_pool_index(ha->type);
    clean = !ReadAcquire(&ha->dirty) && !__atomic_load_n(&ha->last_submit_epoch, __ATOMIC_ACQUIRE)
            && !ha->indirect_uploads && !ha->indirect_sources && !ha->has_mirror_handoff && !ha->chained
            && !ha->rt_scratch_lease;
    AcquireSRWLockExclusive(&s_host_alloc_lock);
    ha->next = NULL;
    if (clean)
    {
        ha->next = dev->host_alloc_free[t];
        dev->host_alloc_free[t] = ha;
    }
    else
    {
        if (dev->host_alloc_retire_tail[t]) dev->host_alloc_retire_tail[t]->next = ha;
        else dev->host_alloc_retire_head[t] = ha;
        dev->host_alloc_retire_tail[t] = ha;
    }
    ReleaseSRWLockExclusive(&s_host_alloc_lock);
}

static HRESULT xs_device_obtain_clean_host_alloc(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        struct xs_host_alloc **out)
{
    UINT t = xs_cl_pool_index(host_type);
    struct xs_host_alloc *ha = NULL;
    UINT64 safe_epoch = 0;
    HRESULT hr;

    *out = NULL;
    if (dev->host_alloc_retire_head[t])
        safe_epoch = xs_device_gpu_safe_epoch(dev);

    AcquireSRWLockExclusive(&s_host_alloc_lock);
    if ((ha = dev->host_alloc_free[t]))
    {
        dev->host_alloc_free[t] = ha->next;
        ha->next = NULL;
        ha->leases = 1;
        ha->recording = 0;
        ha->dirty = 0;
        ha->last_submit_epoch = 0;
        ReleaseSRWLockExclusive(&s_host_alloc_lock);
        *out = ha;
        return S_OK;
    }
    if (dev->host_alloc_retire_head[t])
    {
        struct xs_host_alloc **link, *prev = NULL, *cur;

        for (link = &dev->host_alloc_retire_head[t]; (cur = *link); prev = cur, link = &cur->next)
        {
            if (!xs_host_alloc_ready(cur, safe_epoch)) continue;
            *link = cur->next;
            if (!cur->next) dev->host_alloc_retire_tail[t] = prev;
            cur->next = NULL;
            ha = cur;
            break;
        }
    }
    ReleaseSRWLockExclusive(&s_host_alloc_lock);

    if (ha)
    {
        xs_host_alloc_clear_handoff(ha);
        if (SUCCEEDED(xs_host_alloc_reset(ha)))
        {
            ha->leases = 1;
            ha->recording = 0;
            ha->last_submit_epoch = 0;
            *out = ha;
            return S_OK;
        }
        xs_host_alloc_destroy(ha);
        ha = NULL;
    }

    if (!(ha = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*ha))))
        return E_OUTOFMEMORY;
    hr = ID3D12Device2_CreateCommandAllocator(dev->host_dev, host_type,
            &IID_ID3D12CommandAllocator, (void **)&ha->alloc);
    if (FAILED(hr))
    {
        HeapFree(GetProcessHeap(), 0, ha);
        return hr;
    }
    ha->dev = dev;
    ha->type = host_type;
    ha->leases = 1;
    *out = ha;
    return S_OK;
}

static void xs_cmd_alloc_handoff_to_host_alloc(struct xs_cmd_alloc *a, struct xs_host_alloc *ha)
{
    if (!a || !ha) return;
    if (a->dev && a->dev->mirror_map)
    {
        xs_mirror_pages_handoff(a->dev, a, ha->mirror_pages, &ha->mirror_spills);
        ha->has_mirror_handoff = true;
    }
    if (a->indirect_uploads)
    {
        ha->indirect_uploads = a->indirect_uploads;
        a->indirect_uploads = NULL;
        a->indirect_upload = NULL;
        a->indirect_upload_offset = 0;
    }
    if (a->indirect_source_count && a->indirect_sources)
    {
        ha->indirect_sources = a->indirect_sources;
        ha->indirect_source_count = a->indirect_source_count;
        a->indirect_sources = NULL;
        a->indirect_source_count = 0;
        a->indirect_source_capacity = 0;
    }
    a->scratch_used = 0;
    a->ia_snapshot.size = 0;
}

HRESULT xs_device_acquire_initial_host_alloc(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        struct xs_cmd_alloc *alloc)
{
    struct xs_host_alloc *ha = NULL;
    HRESULT hr;

    if (!dev || !alloc) return E_INVALIDARG;
    hr = xs_device_obtain_clean_host_alloc(dev, host_type, &ha);
    if (FAILED(hr)) return hr;
    alloc->pooled_alloc = ha;
    alloc->host_alloc = ha->alloc;
    return S_OK;
}

HRESULT xs_cmd_alloc_reset_host(struct xs_cmd_alloc *a)
{
    struct xs_host_alloc *old_ha, *new_ha = NULL;
    HRESULT hr;

    if (!a || !a->dev) return E_INVALIDARG;

    AcquireSRWLockExclusive(&a->alloc_lock);
    old_ha = a->pooled_alloc;
    if (old_ha && !ReadAcquire(&old_ha->recording) && ReadAcquire(&old_ha->leases) == 1 && !old_ha->chained)
    {
        UINT64 sub = (UINT64)__atomic_load_n(&old_ha->last_submit_epoch, __ATOMIC_ACQUIRE);
        if (!sub || sub <= xs_device_gpu_safe_epoch(a->dev))
        {
            if (SUCCEEDED(xs_host_alloc_reset(old_ha)))
            {
                if (old_ha->rt_scratch_lease) xs_rt_return_scratch(a->dev, &old_ha->rt_scratch_lease);
                __atomic_store_n(&old_ha->last_submit_epoch, 0, __ATOMIC_RELEASE);
                xs_cmd_alloc_reset_snapshots(a);
                ReleaseSRWLockExclusive(&a->alloc_lock);
                return S_OK;
            }
        }
    }
    if (old_ha)
        xs_cmd_alloc_handoff_to_host_alloc(a, old_ha);
    a->pooled_alloc = NULL;
    a->host_alloc = NULL;
    ReleaseSRWLockExclusive(&a->alloc_lock);

    if (old_ha)
        xs_host_alloc_release_lease(old_ha);

    hr = xs_device_obtain_clean_host_alloc(a->dev, a->host_type, &new_ha);
    if (FAILED(hr)) return hr;

    AcquireSRWLockExclusive(&a->alloc_lock);
    if (!a->pooled_alloc)
    {
        a->pooled_alloc = new_ha;
        a->host_alloc = new_ha->alloc;
        new_ha = NULL;
    }
    ReleaseSRWLockExclusive(&a->alloc_lock);
    if (new_ha)
        xs_host_alloc_release_lease(new_ha);
    return S_OK;
}

void xs_cmd_alloc_release_host(struct xs_cmd_alloc *a)
{
    struct xs_host_alloc *old_ha;
    UINT64 safe_epoch = 0;

    if (!a) return;
    if (a->dev && a->pooled_alloc && __atomic_load_n(&a->pooled_alloc->last_submit_epoch, __ATOMIC_ACQUIRE))
        safe_epoch = xs_device_gpu_safe_epoch(a->dev);
    AcquireSRWLockExclusive(&a->alloc_lock);
    old_ha = a->pooled_alloc;
    if (old_ha && (ReadAcquire(&old_ha->recording) || ReadAcquire(&old_ha->leases) > 1
            || old_ha->chained || (UINT64)__atomic_load_n(&old_ha->last_submit_epoch, __ATOMIC_ACQUIRE) > safe_epoch))
        xs_cmd_alloc_handoff_to_host_alloc(a, old_ha);
    a->pooled_alloc = NULL;
    a->host_alloc = NULL;
    ReleaseSRWLockExclusive(&a->alloc_lock);
    if (old_ha)
        xs_host_alloc_release_lease(old_ha);
}

void xs_cmd_alloc_set_host_name(struct xs_cmd_alloc *a, LPCWSTR name)
{
    ID3D12CommandAllocator *host = NULL;

    if (!a || !name) return;
    AcquireSRWLockShared(&a->alloc_lock);
    if (a->pooled_alloc && a->pooled_alloc->alloc)
    {
        host = a->pooled_alloc->alloc;
        ID3D12CommandAllocator_AddRef(host);
    }
    ReleaseSRWLockShared(&a->alloc_lock);
    if (host)
    {
        ID3D12CommandAllocator_SetName(host, name);
        ID3D12CommandAllocator_Release(host);
    }
}

static HRESULT xs_cmd_alloc_claim_for_recording(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        struct xs_cmd_alloc *a, struct xs_host_alloc **out)
{
    struct xs_host_alloc *ha = NULL;
    HRESULT hr;

    *out = NULL;
    if (!a)
    {
        hr = xs_device_obtain_clean_host_alloc(dev, host_type, &ha);
        if (FAILED(hr)) return hr;
        ha->recording = 1;
        ha->dirty = 1;
        *out = ha;
        return S_OK;
    }

    AcquireSRWLockExclusive(&a->alloc_lock);
    if (a->pooled_alloc && InterlockedCompareExchange(&a->pooled_alloc->recording, 1, 0) == 0)
    {
        ha = a->pooled_alloc;
        InterlockedIncrement(&ha->leases);
        InterlockedExchange(&ha->dirty, 1);
        ReleaseSRWLockExclusive(&a->alloc_lock);
        *out = ha;
        return S_OK;
    }
    ReleaseSRWLockExclusive(&a->alloc_lock);

    hr = xs_device_obtain_clean_host_alloc(dev, host_type, &ha);
    if (FAILED(hr)) return hr;
    ha->recording = 1;
    ha->dirty = 1;
    InterlockedIncrement(&ha->leases); /* 1 for a->pooled_alloc, 1 for the opened recording */

    AcquireSRWLockExclusive(&a->alloc_lock);
    /* A recording may have closed while we obtained ha. Even an idle
     * predecessor can have pending submissions using the same snapshots.
     * Transfer its attachment lease to the chain so reset waits for both. */
    ha->chained = a->pooled_alloc;
    a->pooled_alloc = ha;
    a->host_alloc = ha->alloc;
    ReleaseSRWLockExclusive(&a->alloc_lock);
    *out = ha;
    return S_OK;
}

static void xs_host_alloc_note_submit(struct xs_host_list *recording, UINT64 epoch)
{
    struct xs_host_alloc *ha;
    LONG64 cur;

    if (recording && recording->rt_work) xs_rt_submit(recording->rt_work, epoch);
    if (!recording || !epoch || !(ha = recording->host_alloc)) return;
    cur = __atomic_load_n(&ha->last_submit_epoch, __ATOMIC_ACQUIRE);
    while ((UINT64)cur < epoch)
    {
        if (__atomic_compare_exchange_n(&ha->last_submit_epoch, &cur, (LONG64)epoch,
                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            break;
    }
}

HRESULT xs_host_list_close(struct xs_host_list *recording)
{
    HRESULT hr = S_OK;

    if (!recording) return S_OK;
    if (recording->list)
        hr = ID3D12GraphicsCommandList6_Close(recording->list);
    if (InterlockedExchange(&recording->alloc_recording, 0) && recording->host_alloc)
        InterlockedDecrement(&recording->host_alloc->recording);
    return hr;
}

void xs_host_list_release_alloc(struct xs_host_list *recording)
{
    struct xs_host_alloc *ha;

    if (!recording) return;
    if (recording->rt_work)
    {
        xs_rt_discard(recording->rt_work);
        recording->rt_work = NULL;
    }
    if (InterlockedExchange(&recording->alloc_recording, 0) && recording->host_alloc)
        InterlockedDecrement(&recording->host_alloc->recording);
    if ((ha = recording->host_alloc))
    {
        recording->host_alloc = NULL;
        xs_host_alloc_release_lease(ha);
    }
}

static void xs_host_list_destroy(struct xs_host_list *recording)
{
    xs_host_list_free_clears(recording);
    ID3D12GraphicsCommandList6_Release(recording->list);
    xs_host_list_release_alloc(recording);
    HeapFree(GetProcessHeap(), 0, recording->pages);
    HeapFree(GetProcessHeap(), 0, recording);
}

static HRESULT xs_device_open_host_list_on_raw(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        ID3D12CommandAllocator *alloc, ID3D12PipelineState *pso, struct xs_host_list **out)
{
    struct xs_host_list *recording = NULL;
    UINT t = xs_cl_pool_index(host_type);
    HRESULT hr;

    *out = NULL;
    AcquireSRWLockExclusive(&s_cl_pool_lock);
    if (dev->cl_pool_count[t]) recording = dev->cl_pool[t][--dev->cl_pool_count[t]];
    ReleaseSRWLockExclusive(&s_cl_pool_lock);
    if (recording && FAILED(ID3D12GraphicsCommandList6_Reset(recording->list, alloc, pso)))
    {
        xs_host_list_destroy(recording);
        recording = NULL;
    }
    if (!recording)
    {
        if (!(recording = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*recording)))) return E_OUTOFMEMORY;
        hr = ID3D12Device2_CreateCommandList(dev->host_dev, 0, host_type, alloc, pso,
                &IID_ID3D12GraphicsCommandList6, (void **)&recording->list);
        if (FAILED(hr))
            hr = ID3D12Device2_CreateCommandList(dev->host_dev, 0, host_type, alloc, pso,
                    &IID_ID3D12GraphicsCommandList, (void **)&recording->list);
        if (FAILED(hr))
        {
            HeapFree(GetProcessHeap(), 0, recording);
            return hr;
        }
        recording->type = host_type;
    }
    recording->refcount = 1;
    recording->page_heap = NULL;
    recording->page_count = 0;
    recording->dlssg_mv_slot = -1;
    recording->dlssg_hl_slot = -1;
    xs_barrier_all_diag((ID3D12GraphicsCommandList *)recording->list);
    *out = recording;
    return S_OK;
}

/* A host list in the recording state on alloc: one of the closed ones kept for this, or a new one. */
HRESULT xs_device_get_host_list(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        ID3D12CommandAllocator *alloc, ID3D12PipelineState *pso, struct xs_host_list **out)
{
    return xs_device_open_host_list_on_raw(dev, host_type, alloc, pso, out);
}

HRESULT xs_device_open_host_list(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        struct xs_cmd_alloc *alloc, ID3D12PipelineState *pso, struct xs_host_list **out)
{
    struct xs_host_alloc *ha = NULL;
    struct xs_host_list *recording = NULL;
    HRESULT hr;

    *out = NULL;
    hr = xs_cmd_alloc_claim_for_recording(dev, host_type, alloc, &ha);
    if (FAILED(hr)) return hr;
    hr = xs_device_open_host_list_on_raw(dev, host_type, xs_host_alloc_for_recording(ha), pso, &recording);
    if (FAILED(hr))
    {
        InterlockedDecrement(&ha->recording);
        xs_host_alloc_release_lease(ha);
        return hr;
    }
    recording->host_alloc = ha;
    InterlockedExchange(&recording->alloc_recording, 1);
    *out = recording;
    return S_OK;
}

HRESULT xs_host_list_reopen(struct xs_device *dev, D3D12_COMMAND_LIST_TYPE host_type,
        struct xs_cmd_alloc *alloc, ID3D12PipelineState *pso, struct xs_host_list *recording)
{
    struct xs_host_alloc *ha = NULL;
    HRESULT hr;

    if (!recording || !recording->list) return E_INVALIDARG;
    xs_host_list_release_alloc(recording);
    hr = xs_cmd_alloc_claim_for_recording(dev, host_type, alloc, &ha);
    if (FAILED(hr)) return hr;
    recording->page_heap = NULL;
    recording->page_count = 0;
    if (dev && dev->dlssg)
        xs_dlssg_on_recording_reset(dev, recording);
    hr = ID3D12GraphicsCommandList6_Reset(recording->list, xs_host_alloc_for_recording(ha), pso);
    if (FAILED(hr))
    {
        InterlockedDecrement(&ha->recording);
        xs_host_alloc_release_lease(ha);
        return hr;
    }
    recording->host_alloc = ha;
    InterlockedExchange(&recording->alloc_recording, 1);
    xs_barrier_all_diag((ID3D12GraphicsCommandList *)recording->list);
    return S_OK;
}

/* Map and touch the bound pages again at submission (XS_SUBMIT_PAGE_REFRESH=0 disables). A bind touches its
 * pages with the device epoch current at recording time, and a page may be evicted once the GPU has completed any
 * later epoch, so without this only the frame-age rule protects a list that executes after other work (held by
 * the scheduler, submitted late, or queued behind a busy GPU); with about 200 evictions per frame its tables
 * could then read another page's descriptors. Touched here, before the submission's epoch is reserved (the queue
 * is marked busy first), the pages stay until that submission completes. Run 15's pool exhaustion with this on
 * came from page notes that accumulated across list resets (fixed in xs_cl_Reset); bind ages are now 0-1 frames. */
bool xs_submit_page_refresh_enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *option = XS_GETENV("XS_SUBMIT_PAGE_REFRESH");
        on = !option || strcmp(option, "0");
    }
    return on;
}

static bool xs_page_submit_check_enabled(void)
{
    static int on = -1;
    if (on < 0) on = XS_GETENV("XS_PAGE_SUBMIT_CHECK") ? 1 : 0;
    return on;
}

/* Note the paged-ring pages of a bound table range with their current host pages. Called on the list's
 * recording thread after the bind's own sync. */
void xs_note_table_pages(struct xs_host_list *recording, struct xs_desc_heap *h, UINT32 first, UINT32 count)
{
    UINT32 page, last;

    if (!recording || !h || !h->ring_pt || !count || first + count <= XS_DESC_RING_BASE) return;
    /* the tables of a list name one shader-visible heap; a second one is not tracked */
    if (recording->page_heap && recording->page_heap != h) return;
    if (!recording->page_heap)
    {
        recording->page_heap = h;
        recording->page_frame = h->dev->dbg_present_count;
    }
    page = max(first, XS_DESC_RING_BASE) >> XS_DESC_PAGE_SHIFT;
    last = (first + count - 1) >> XS_DESC_PAGE_SHIFT;
    for (; page <= last && page < XS_DESC_MAX_XBOX_PAGES; ++page)
    {
        UINT32 host = __atomic_load_n(&h->ring_pt[page], __ATOMIC_ACQUIRE);
        UINT32 i, recent = recording->page_count > 8 ? recording->page_count - 8 : 0;

        /* consecutive binds mostly repeat a page: keep the mapping of the latest bind */
        for (i = recording->page_count; i > recent; --i)
            if ((recording->pages[i - 1] >> 16) == page) break;
        if (i > recent)
        {
            recording->pages[i - 1] = page << 16 | host;
            continue;
        }
        if (recording->page_count == recording->page_cap)
        {
            UINT32 cap = recording->page_cap ? recording->page_cap * 2 : 64;
            UINT32 *pages = recording->pages
                    ? HeapReAlloc(GetProcessHeap(), 0, recording->pages, cap * sizeof(*pages))
                    : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*pages));
            if (!pages) return;
            recording->pages = pages;
            recording->page_cap = cap;
        }
        recording->pages[recording->page_count++] = page << 16 | host;
    }
}

/* Before host lists are sent: map every page their tables bound again. A piece may be submitted frames after
 * its table binds (the title records ahead, and held pieces wait), long enough for an idle page to be evicted.
 * The shaders resolve a table through the page table when they run, so an evicted page would read as null
 * descriptors and a moved one would read through a page cleared for repopulation. xs_desc_host_index() maps
 * and touches each page (protecting it from eviction for this submission), and the population is flushed
 * here so that lists sent without an upload sync are covered too.
 * XS_PAGE_SUBMIT_CHECK=1 logs how many pages had changed and how old the binds were (one line per frame). */
static void xs_refresh_submit_pages(struct xs_device *dev, const struct xs_unit *u,
        struct xs_cmd_list *const *lists, UINT n)
{
    static LONG frame_checked, frame_evicted, frame_moved, frame_age[4], logs;
    static UINT64 frame_of;
    struct xs_desc_heap *touched[4];
    UINT32 n_touched = 0;
    UINT64 frame = dev->dbg_present_count;
    bool check = xs_page_submit_check_enabled();
    UINT i, k;

    if (check && frame != frame_of)
    {
        LONG c = InterlockedExchange(&frame_checked, 0), e = InterlockedExchange(&frame_evicted, 0),
                m = InterlockedExchange(&frame_moved, 0), a[4];
        for (k = 0; k < 4; ++k) a[k] = InterlockedExchange(&frame_age[k], 0);
        if ((e || m || !(frame_of % 100)) && c)
            WARN("PAGE_SUBMIT f=%I64u checked=%ld evicted=%ld moved=%ld bind_age(0/1/2/3+)=%ld/%ld/%ld/%ld\n",
                    frame_of, (long)c, (long)e, (long)m, (long)a[0], (long)a[1], (long)a[2], (long)a[3]);
        frame_of = frame;
    }
    for (i = 0; i < n; ++i)
    {
        const struct xs_host_list *r = xs_submit_recording(u, lists, i);
        UINT32 t;

        if (!r || !r->page_heap) continue;
        for (t = 0; t < n_touched; ++t)
            if (touched[t] == r->page_heap) break;
        if (t == n_touched && n_touched < ARRAY_SIZE(touched))
            touched[n_touched++] = r->page_heap;
        if (check) InterlockedIncrement(&frame_age[min(frame - r->page_frame, 3)]);
        for (k = 0; k < r->page_count; ++k)
        {
            UINT32 page = r->pages[k] >> 16, bound = r->pages[k] & 0xffff, now;

            now = __atomic_load_n(&r->page_heap->ring_pt[page], __ATOMIC_ACQUIRE);
            if (check)
            {
                InterlockedIncrement(&frame_checked);
                if (now != bound)
                {
                    InterlockedIncrement(now ? &frame_moved : &frame_evicted);
                    if (InterlockedIncrement(&logs) <= 20)
                        WARN("PAGE_SUBMIT_STALE f=%I64u xbox page %u bound at host page %u, now %u (bound f=%I64u)\n",
                                frame, page, bound, now, r->page_frame);
                }
            }
            if (xs_submit_page_refresh_enabled()) xs_desc_host_index(r->page_heap, page << XS_DESC_PAGE_SHIFT);
        }
    }
    if (xs_submit_page_refresh_enabled())
        for (i = 0; i < n_touched; ++i)
            if (__atomic_load_n(&touched[i]->pending_count, __ATOMIC_ACQUIRE))
                xs_desc_flush_pending_pages(dev, touched[i]);
}

/* Recycle closed lists after the guest recording and the deferred submissions release them. */
void xs_device_put_host_list(struct xs_device *dev, struct xs_host_list *recording)
{
    if (!recording || InterlockedDecrement(&recording->refcount)) return;
    if (dev && dev->dlssg) xs_dlssg_on_recording_reset(dev, recording);
    xs_host_list_free_clears(recording);
    if (dev && !ReadAcquire(&recording->alloc_recording))
    {
        UINT t = xs_cl_pool_index(recording->type);

        xs_host_list_release_alloc(recording);
        AcquireSRWLockExclusive(&s_cl_pool_lock);
        if (dev->cl_pool_count[t] < ARRAY_SIZE(dev->cl_pool[t]))
        {
            dev->cl_pool[t][dev->cl_pool_count[t]++] = recording;
            recording = NULL;
        }
        ReleaseSRWLockExclusive(&s_cl_pool_lock);
    }
    if (recording) xs_host_list_destroy(recording);
}

void xs_device_destroy_host_list_pool(struct xs_device *dev)
{
    UINT t;

    for (t = 0; t < ARRAY_SIZE(dev->cl_pool); ++t)
        while (dev->cl_pool_count[t]) xs_host_list_destroy(dev->cl_pool[t][--dev->cl_pool_count[t]]);
    for (t = 0; t < ARRAY_SIZE(dev->host_alloc_free); ++t)
    {
        struct xs_host_alloc *ha;
        while ((ha = dev->host_alloc_free[t]))
        {
            dev->host_alloc_free[t] = ha->next;
            ha->next = NULL;
            xs_host_alloc_destroy(ha);
        }
        while ((ha = dev->host_alloc_retire_head[t]))
        {
            dev->host_alloc_retire_head[t] = ha->next;
            ha->next = NULL;
            xs_host_alloc_destroy(ha);
        }
        dev->host_alloc_retire_tail[t] = NULL;
        while (dev->host_chunks[t])
        {
            struct xs_host_chunk *chunk = dev->host_chunks[t];
            dev->host_chunks[t] = chunk->next;
            xs_host_chunk_destroy(chunk);
        }
        dev->host_chunk_count[t] = 0;
    }
}

static bool xs_wait_cmp(UINT64 v, const struct xs_gpu_wait *w)
{
    UINT64 m = w->mask ? w->mask : ~0ull, r = w->ref;
    if (w->size == 4) { m &= 0xffffffffull; r &= 0xffffffffull; }
    v &= m;
    switch (w->func)
    {
    case D3D12_COMPARISON_FUNC_NEVER:         return false;
    case D3D12_COMPARISON_FUNC_LESS:          return v < r;
    case D3D12_COMPARISON_FUNC_EQUAL:         return v == r;
    case D3D12_COMPARISON_FUNC_LESS_EQUAL:    return v <= r;
    case D3D12_COMPARISON_FUNC_GREATER:       return v > r;
    case D3D12_COMPARISON_FUNC_NOT_EQUAL:     return v != r;
    case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return v >= r;
    default:                                  return true; /* ALWAYS, and codes the console does not define */
    }
}

/* The value the title would see at the wait's address now; false if there is no memory there. */
static bool xs_wait_read(struct xs_device *dev, const struct xs_gpu_wait *w, UINT64 *out)
{
    UINT64 off = 0, v = 0;
    struct xs_resource *res = xs_va_lookup(dev, w->va, &off);
    const void *p = (const void *)(ULONG_PTR)w->va;
    bool ok = true;
    if (res && res->cpu_ptr && off + w->size <= res->size_bytes) p = (const BYTE *)res->cpu_ptr + off;
    else if (w->va < 0x10000ull || w->va >= 0x0000800000000000ull) return false;
    __TRY
    {
        memcpy(&v, p, w->size);
    }
    __EXCEPT_PAGE_FAULT
    {
        ok = false;
    }
    __ENDTRY
    *out = v;
    return ok;
}

/* The value the last label write already on the shared host queue leaves at the wait's address. A piece released
 * now runs after every one of those writes, so that value, not title memory (which receives them only at
 * completion), is what the console's wait would see: a reset the title queued for this frame must hold the wait
 * even while memory still shows last frame's value. Batches on dev->shared_dw are strictly FIFO-ordered by epoch. */
static bool xs_wait_pending_value(struct xs_device *dev, const struct xs_gpu_wait *w, UINT64 *out)
{
    struct xs_dw_queue *dws[2] = {__atomic_load_n(&dev->shared_dw, __ATOMIC_ACQUIRE),
            __atomic_load_n(&dev->async_cmp_dw, __ATOMIC_ACQUIRE)};
    UINT64 best_epoch = 0;
    bool found = false;
    UINT qi, i;

    for (qi = 0; qi < 2u; ++qi)
    {
        struct xs_dw_queue *dw = dws[qi];
        const struct xs_dwrite_batch *batch;
        if (!dw) continue;
        EnterCriticalSection(&dw->lock);
        for (batch = dw->head; batch; batch = batch->next)
        {
            const struct xs_dwrite *d = batch->w;
            for (i = 0; i < batch->n; ++i)
            {
                UINT64 v;
                if (d[i].kind && d[i].kind != 3) continue;
                if (d[i].va == w->va && d[i].size >= w->size) v = d[i].val;
                else if (d[i].size == 8 && w->size == 4 && d[i].va + 4 == w->va) v = d[i].val >> 32;
                else continue;
                if (!found || (xs_linear_readback_enabled() && !dws[1]) || batch->fence_value >= best_epoch)
                {
                    best_epoch = batch->fence_value;
                    *out = v;
                    found = true;
                }
            }
        }
        LeaveCriticalSection(&dw->lock);
    }
    return found;
}

/* Return true if an earlier held piece (enq_seq < before_seq) on another queue carries a deferred
 * GPU-timeline label write to w->va. That write is not in dev->shared_dw yet; releasing a waiter now
 * could observe stale title memory (e.g. from 2 frames ago on a ping-pong sync label) and run ahead
 * of the earlier queue's reset/producer. Also clears deferred on the blocking prefix so xs_sched_pump
 * dispatches it immediately. Caller holds dev->sched_lock. */
static bool xs_wait_held_dw_blocks_locked(struct xs_device *dev, const struct xs_cmd_queue *waiter_q,
        UINT64 before_seq, const struct xs_gpu_wait *w)
{
    UINT32 qi, nq = (UINT32)ReadAcquire(&dev->epoch_queue_count);
    for (qi = 0; qi < nq; ++qi)
    {
        struct xs_cmd_queue *oq = dev->epoch_queues[qi];
        struct xs_held *h;
        if (!oq || oq == waiter_q) continue;
        for (h = oq->held_head; h; h = h->next)
        {
            UINT32 i;
            if (h->kind != XS_HELD_PART) continue;
            if (h->enq_seq >= before_seq) break;
            for (i = 0; i < h->dw_count; ++i)
            {
                const struct xs_dwrite *d = &h->dw[i];
                if (d->kind && d->kind != 3) continue;
                if ((d->va == w->va && d->size >= w->size)
                        || (d->size == 8 && w->size == 4 && d->va + 4 == w->va))
                {
                    struct xs_held *p;
                    static LONG s_logs;
                    LONG c = InterlockedIncrement(&s_logs);
                    for (p = oq->held_head; p; p = p->next)
                    {
                        p->deferred = false;
                        if (p == h) break;
                    }
                    if (c <= 20 || !(c & (c - 1)))
                        TRACE("HELD_DW_BLOCK #%ld f=%I64u waiter_q=%u prod_q=%u va=%#I64x val=%#I64x ref=%#I64x seq=%I64u<%I64u\n",
                                (long)c, dev->dbg_present_count, waiter_q ? (UINT)waiter_q->m_Type : 9u,
                                (UINT)oq->m_Type, w->va, d->val, w->ref, h->enq_seq, before_seq);
                    return true;
                }
            }
        }
    }
    return false;
}

/* 0: some wait does not hold; 1: all hold in memory (or there are none); 2: all hold, some through a write in flight */
static int xs_waits_met(struct xs_device *dev, const struct xs_cmd_queue *waiter_q, UINT64 before_seq,
        const struct xs_gpu_wait *w, UINT32 n)
{
    /* XS_WAIT_PENDING=0: the previous order (title memory first, a write in flight only to accept) as a control */
    static int pending_first = -1;
    int how = 1;
    UINT32 i;
    if (pending_first < 0)
    {
        const char *e = XS_GETENV("XS_WAIT_PENDING");
        pending_first = !e || strcmp(e, "0");
    }
    for (i = 0; i < n; ++i)
    {
        UINT64 v;
        if (!w[i].va) continue;
        if (pending_first && xs_wait_held_dw_blocks_locked(dev, waiter_q, before_seq, &w[i]))
            return 0;
        if (pending_first && xs_wait_pending_value(dev, &w[i], &v))
        {
            if (!xs_wait_cmp(v, &w[i]))
            {
                static LONG logged;
                UINT64 mem;
                /* the case the memory-first order released early */
                if (xs_wait_read(dev, &w[i], &mem) && xs_wait_cmp(mem, &w[i]) && InterlockedIncrement(&logged) <= 50)
                    WARN("WAIT_PENDING_HOLD f=%I64u va=%#I64x func=%u ref=%#I64x mask=%#I64x memory=%#I64x pending=%#I64x\n",
                            dev->dbg_present_count, w[i].va, w[i].func, w[i].ref, w[i].mask, mem, v);
                return 0;
            }
            how = 2;
            continue;
        }
        if (!xs_wait_read(dev, &w[i], &v) || xs_wait_cmp(v, &w[i])) continue;
        if (pending_first || !xs_wait_pending_value(dev, &w[i], &v) || !xs_wait_cmp(v, &w[i])) return 0;
        how = 2;
    }
    return how;
}

/* Send host lists to the host queue: the sync of title memory that must be in front of them (unless !sync: one
 * made for the same batch of lists precedes them already), the lists, the epoch, and the completion record that
 * lands what they write. A successful submission without transient retirement can share its watch scan.
 * The caller holds dev->submit_lock while sched_lock may be dropped. */
static bool xs_cq_submit_units_ex(struct xs_cmd_queue *q, const struct xs_unit *u, UINT n, bool sync,
        UINT chunk_size, struct vkd3d_queue_fence_signal *guest, UINT64 max_stage_seq)
{
    ID3D12CommandList *stack_cls[65], **host_cls = stack_cls;
    ID3D12CommandList *upload_cl;
    struct xs_dirty_tex_item *held_texs;
    UINT32 held_cap = 0;
    bool upload_locked = false, transient_used = false;
    UINT32 upload_slot = 0, n_held = 0, dw_total = 0, rb_total = 0;
    UINT64 epoch = 0;
    UINT i, k = 0, adj_chunk = chunk_size;
    LONG64 gp_t0, ft0 = xs_ft_now();

    if (!q->host_queue || !n) return false;
    if (!q->held_texs && (q->held_texs = HeapAlloc(GetProcessHeap(), 0,
            XS_PLACED_TEXTURES_PER_SUBMIT * sizeof(*q->held_texs))))
        q->held_texs_cap = XS_PLACED_TEXTURES_PER_SUBMIT;
    held_texs = q->held_texs;
    held_cap = q->held_texs_cap;
    if ((SIZE_T)n + 1 > ARRAY_SIZE(stack_cls)
            && !(host_cls = HeapAlloc(GetProcessHeap(), 0, ((SIZE_T)n + 1) * sizeof(*host_cls))))
        return false;
    {
        LONG64 ep_t0 = xs_exec_prof_enabled() ? xs_ft_now() : 0;
        xs_refresh_submit_pages(q->dev, u, NULL, n);
        if (ep_t0)
        {
            __atomic_fetch_add(&g_exec_prof.refresh_pages, xs_ft_now() - ep_t0, __ATOMIC_RELAXED);
            InterlockedIncrement(&g_exec_prof.refresh_pages_n);
        }
    }
    upload_cl = (sync || q->dev->sparse || xs_desc_has_dirty_stride(q->dev)
            || __atomic_load_n(&q->dev->stage_gpu_copy_pending, __ATOMIC_ACQUIRE)
            || __atomic_load_n(&q->dev->raw_dirty_count, __ATOMIC_ACQUIRE))
            ? record_pre_submit_uploads(q, sync, &upload_locked, &upload_slot,
            held_texs, held_cap, &n_held, u, NULL, n, max_stage_seq) : NULL;
    if (xs_sparse_failed(q->dev))
    {
        if (host_cls != stack_cls) HeapFree(GetProcessHeap(), 0, host_cls);
        return false;
    }
    if (sync || q->dev->sparse || upload_cl) xs_ft_add_upload(XS_FT_UPLOADS, ft0);
    gp_t0 = xs_ft_now();
    {
        struct xs_device *dev = q->dev;
        bool two_q = dev && dev->async_compute_host_queue && dev->gfx_sync_fence && dev->cmp_sync_fence
                && q->shares_host_queue;
        bool is_cmp = q->is_async_compute_host;
        bool has_waits = false;

        static int s_fold_dw_sig = -1, s_async_up_nowait = -1;
        bool fold_guest, has_volatile_clears = false;
        if (s_fold_dw_sig < 0)
        {
            const char *e = XS_GETENV("XS_FOLD_DW_SIGNAL");
            s_fold_dw_sig = (e && e[0] == '0' && !e[1]) ? 0 : 1;
        }
        if (s_async_up_nowait < 0)
        {
            const char *e = XS_GETENV("XS_ASYNC_UPLOAD_NOWAIT");
            s_async_up_nowait = (e && !strcmp(e, "1")) ? 1 : 0;
        }
        for (i = 0; i < n; ++i)
        {
            if (u[i].wait_count) has_waits = true;
            if (u[i].recording)
            {
                InterlockedIncrement(&u[i].recording->refcount);
                if (u[i].recording->volatile_clears) has_volatile_clears = true;
            }
            dw_total += u[i].dw_count;
            rb_total += u[i].rb_count;
        }
        fold_guest = s_fold_dw_sig ? !rb_total : (!dw_total && !rb_total);
        if (upload_cl)
        {
            host_cls[k++] = upload_cl;
            if (adj_chunk && !two_q) adj_chunk++;
        }
        for (i = 0; i < n; ++i)
            if (u[i].recording)
                host_cls[k++] = (ID3D12CommandList *)u[i].recording->list;

        if (k)
        {
            LONG64 ep_t0 = xs_exec_prof_enabled() ? xs_ft_now() : 0;

            if (two_q)
            {
                struct xs_queue_sync *queue = is_cmp ? &dev->cmp_sync : &dev->gfx_sync;
                const struct xs_queue_sync *peer = is_cmp ? &dev->gfx_sync : &dev->cmp_sync;
                bool order_upload = !s_async_up_nowait || sync || dev->sparse || has_volatile_clears;
                struct vkd3d_queue_fence_signal wait, signal;

                wait.fence = is_cmp ? dev->gfx_sync_fence : dev->cmp_sync_fence;
                wait.value = xs_queue_sync_wait(queue, peer, !!upload_cl, order_upload, has_waits);
                signal.fence = is_cmp ? dev->cmp_sync_fence : dev->gfx_sync_fence;
                signal.value = queue->submitted + 1;
                epoch = xs_cq_execute_with_epoch_sync(q, wait.value ? 1 : 0, &wait, k, host_cls,
                        adj_chunk, gp_t0, &signal, fold_guest ? guest : NULL, &transient_used);
                xs_queue_sync_submit(queue, wait.value, !!upload_cl, !!dw_total);
            }
            else
                epoch = xs_cq_execute_with_epoch(q, k, host_cls, adj_chunk,
                        gp_t0, fold_guest ? guest : NULL, &transient_used);

            if (ep_t0)
            {
                __atomic_fetch_add(&g_exec_prof.vk_exec, xs_ft_now() - ep_t0, __ATOMIC_RELAXED);
                InterlockedIncrement(&g_exec_prof.vk_exec_n);
            }
        }
        for (i = 0; i < n; ++i)
        {
            if (u[i].recording)
            {
                xs_host_alloc_note_submit(u[i].recording, epoch);
                if (q->dev && q->dev->dlssg)
                    xs_dlssg_on_recording_submitted(q->dev, u[i].recording);
            }
        }
    }
    xs_queue_defer_writes(q, u, NULL, n, epoch, dw_total, rb_total);
    for (i = 0; i < n; ++i)
        if (u[i].recording)
            xs_device_put_host_list(q->dev, u[i].recording);
    for (i = 0; i < n_held; ++i) xs_texture_publish_epoch(&held_texs[i], epoch);
    {
        LONG64 ep_t0 = xs_exec_prof_enabled() ? xs_ft_now() : 0;
        xs_desc_publish_pending_textures(q->dev);
        if (ep_t0) __atomic_fetch_add(&g_exec_prof.pub_tex, xs_ft_now() - ep_t0, __ATOMIC_RELAXED);
    }
    if (upload_cl)
    {
        LONG64 ep_t0 = xs_exec_prof_enabled() ? xs_ft_now() : 0;
        xs_cq_retire_uploads(q, upload_slot, epoch);
        if (ep_t0) __atomic_fetch_add(&g_exec_prof.retire, xs_ft_now() - ep_t0, __ATOMIC_RELAXED);
    }
    if (upload_locked) LeaveCriticalSection(&q->dev->upload_lock);
    if (n_held) xs_device_release_dirty_tex_refs(held_texs, n_held);
    if (host_cls != stack_cls) HeapFree(GetProcessHeap(), 0, host_cls);
    return epoch && !transient_used;
}

static void xs_cq_submit_units(struct xs_cmd_queue *q, const struct xs_unit *u, UINT n, UINT64 max_stage_seq)
{
    xs_cq_submit_units_ex(q, u, n, true, 0, NULL, max_stage_seq);
}

static void xs_cq_held_append(struct xs_cmd_queue *q, struct xs_held *h)
{
    h->since_ms = GetTickCount64();
    h->since_frame = q->dev->dbg_present_count;
    h->enq_seq = ++q->dev->sched_enq_seq;
    h->next = NULL;
    if (q->held_tail) q->held_tail->next = h;
    else q->held_head = h;
    q->held_tail = h;
    q->held_count++;
    InterlockedIncrement(&q->dev->sched_held);
}


static HRESULT xs_sched_fence_completed(HANDLE cookie)
{
    struct xs_held *h = (void *)cookie;

    InterlockedExchange(&h->fence_reached, 1);
    SetEvent(h->fence_event);
    return S_OK;
}

static bool xs_sched_fence_ready(struct xs_device *dev, struct xs_held *h)
{
    HRESULT hr;

    if (h->fence_event) return ReadAcquire(&h->fence_reached) != 0;
    if (dev->sched_event && xs_get_fence_callback())
    {
        h->fence_event = dev->sched_event;
        hr = xs_set_fence_callback(h->host_fence, h->fence_val, h, xs_sched_fence_completed, TRUE);
        if (hr == S_OK) return ReadAcquire(&h->fence_reached) != 0;
        h->fence_event = NULL;
        if (hr == S_FALSE) return true;
    }
    return ID3D12Fence_GetCompletedValue(h->host_fence) >= h->fence_val;
}

/* Keep a handoff visible until its host epoch is published. A delayed
 * piece inherits the original serial before ExecuteCommandLists returns,
 * including when it is already being pumped on another thread. */
static void xs_ticket_begin(struct xs_device *dev, struct xs_submission_ticket *ticket, UINT64 serial)
{
    AcquireSRWLockExclusive(&dev->ticket_lock);
    ticket->serial = serial ? serial : ++dev->ticket_serial;
    ticket->prev = &dev->tickets;
    if ((ticket->next = dev->tickets)) ticket->next->prev = &ticket->next;
    dev->tickets = ticket;
    ReleaseSRWLockExclusive(&dev->ticket_lock);
}

static void xs_ticket_end(struct xs_device *dev, struct xs_submission_ticket *ticket)
{
    AcquireSRWLockExclusive(&dev->ticket_lock);
    *ticket->prev = ticket->next;
    if (ticket->next) ticket->next->prev = ticket->prev;
    ReleaseSRWLockExclusive(&dev->ticket_lock);
}

static void xs_held_free(struct xs_device *dev, struct xs_held *h)
{
    if (!h) return;
    if (h->kind == XS_HELD_PART) xs_ticket_end(dev, &h->ticket);
    xs_readbacks_release(h->rb, h->rb_count);
    if (h->recording) xs_device_put_host_list(dev, h->recording);
    if (h->fence_event) xs_set_fence_callback(h->host_fence, h->fence_val, h, xs_sched_fence_completed, FALSE);
    if (h->host_fence) ID3D12Fence_Release(h->host_fence);
    if (h->guest_fence) IUnknown_Release((IUnknown *)h->guest_fence);
    if (h->present_src) IUnknown_Release((IUnknown *)h->present_src);
    xs_stage_late_release(h->late);
    HeapFree(GetProcessHeap(), 0, h);
}

static struct xs_held *xs_cq_held_unlink_head(struct xs_cmd_queue *q)
{
    struct xs_held *h = q->held_head;
    if (!h) return NULL;
    q->held_head = h->next;
    if (!q->held_head) q->held_tail = NULL;
    h->next = NULL;
    q->held_count--;
    return h;
}

static void xs_cq_held_pop(struct xs_cmd_queue *q)
{
    struct xs_held *h = xs_cq_held_unlink_head(q);
    if (!h) return;
    if (h->kind == XS_HELD_PRESENT)
    {
        InterlockedDecrement(&q->held_present_count);
        __atomic_store_n(&q->present_done_seq, h->present_seq, __ATOMIC_RELEASE);
        if (q->present_done_event) SetEvent(q->present_done_event);
    }
    InterlockedDecrement(&q->dev->sched_held);
    xs_held_free(q->dev, h);
}

/* A held queue signal reaches the host queue: defer publication to the fence's guest GPU address
 * until the host fence actually completes on the GPU (preventing CPU readers from reusing in-flight
 * frame buffers early), while cross-queue GPU waits see the pending value in dev->shared_dw immediately. */
static void xs_held_land_signal(struct xs_cmd_queue *q, const struct xs_held *h)
{
    if (h && h->kind == XS_HELD_SIGNAL && h->guest_fence && h->guest_fence->gpu_va_mem)
        xs_queue_defer_fence_gpu_va(q, h->guest_fence, h->fence_val);
}

static bool xs_cq_hold_unit(struct xs_cmd_queue *q, const struct xs_unit *u, bool deferred, UINT64 stage_seq,
        bool stage_writes, struct xs_stage_late *late, UINT64 serial)
{
    struct xs_held *h = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*h) + u->wait_count * sizeof(*h->waits)
            + u->dw_count * sizeof(*h->dw) + u->rb_count * sizeof(*h->rb));
    if (!h) return false;
    h->kind = XS_HELD_PART;
    xs_ticket_begin(q->dev, &h->ticket, serial);
    h->deferred = deferred;
    h->stage_seq = stage_seq;
    h->stage_writes = stage_writes;
    h->late = late;
    xs_stage_late_addref(late);
    h->recording = u->recording;
    InterlockedIncrement(&h->recording->refcount);
    h->waits = (struct xs_gpu_wait *)(h + 1);
    h->dw = (struct xs_dwrite *)(h->waits + u->wait_count);
    h->rb = (struct xs_readback *)(h->dw + u->dw_count);
    h->wait_count = u->wait_count;
    h->dw_count = u->dw_count;
    h->rb_count = u->rb_count;
    if (u->wait_count) memcpy(h->waits, u->waits, u->wait_count * sizeof(*h->waits));
    if (u->dw_count) memcpy(h->dw, u->dw, u->dw_count * sizeof(*h->dw));
    if (u->rb_count) memcpy(h->rb, u->rb, u->rb_count * sizeof(*h->rb));
    xs_readbacks_ref(h->rb, h->rb_count);
    xs_cq_held_append(q, h);
    InterlockedIncrement(&q->dev->ws_held);
    return true;
}

static bool xs_cq_hold_fence(struct xs_cmd_queue *q, UINT8 kind, struct xs_fence *f, UINT64 val)
{
    struct xs_held *h = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*h));
    if (!h) return false;
    h->kind = kind;
    h->host_fence = f->host_fence;
    ID3D12Fence_AddRef(h->host_fence);
    h->fence_val = val;
    if (kind == XS_HELD_SIGNAL)
    {
        h->guest_fence = f;
        IUnknown_AddRef((IUnknown *)f);
    }
    xs_cq_held_append(q, h);
    return true;
}

static ULONGLONG xs_hold_max_ms(void)
{
    static LONG ms = -1;
    if (ms < 0) { const char *e = XS_GETENV("XS_HOLD_MAX_MS"); ms = (e && atoi(e) > 0) ? atoi(e) : 1000; }
    return (ULONGLONG)ms;
}

/* Submission coalescing (XS_COALESCE_MS, 0 = off). Every host submission is preceded by a sync of title memory
 * whose cost does not depend on how much changed. The console GPU reads title memory when a list runs, not when it
 * is given to a queue, so lists given in a row can share one sync. ExecuteCommandLists only adds them to the
 * queue's line, deferred; the next ordering point sends everything deferred on all queues (xs_sched_flush_locked):
 * a fence signal (the CPU or another queue can observe progress from there) and a present. Lists that wait longer
 * than the limit in ms are sent anyway, so that labels the title polls in memory still land. */
static ULONGLONG xs_coalesce_ms(void)
{
    static LONG ms = -1;
    if (ms < 0)
    {
        const char *e = XS_GETENV("XS_COALESCE_MS");
        ms = e ? atoi(e) : 10;
        if (ms < 0) ms = 0;
    }
    return (ULONGLONG)ms;
}

/* A queue signal remains ordered behind its lists. When the scheduler can
 * poll the queues, keep signals and label writes in the same batching
 * window as other lists. Present still drains the frame explicitly. */
static bool xs_coalesce_order_points(const struct xs_device *dev)
{
    const char *option = XS_GETENV("XS_COALESCE_ORDER_POINTS");

    return dev->sched_thread && (!option || strcmp(option, "0"));
}

static bool xs_coalesce_adaptive_enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *e = XS_GETENV("XS_COALESCE_ADAPTIVE");
        on = (e && !strcmp(e, "1")) ? 1 : 0;
    }
    return on != 0;
}

static ULONGLONG xs_effective_coalesce_ms(const struct xs_device *dev, ULONGLONG base_ms)
{
    LONG i, nq;
    if (!base_ms || !dev || !xs_coalesce_adaptive_enabled()) return base_ms;
    nq = dev->epoch_queue_count < (LONG)ARRAY_SIZE(dev->epoch_queues)
            ? dev->epoch_queue_count : (LONG)ARRAY_SIZE(dev->epoch_queues);
    for (i = 0; i < nq; ++i)
    {
        struct xs_cmd_queue *q = dev->epoch_queues[i];
        UINT64 last, done;
        if (!q || q->m_Type != D3D12_COMMAND_LIST_TYPE_DIRECT || !q->epoch_fence) continue;
        last = __atomic_load_n(&q->epoch_last, __ATOMIC_ACQUIRE);
        if (!last) return 0;
        done = ID3D12Fence_GetCompletedValue(q->epoch_fence);
        /* If the GPU has <= 1 batch in flight on the primary direct queue, flush immediately
         * instead of holding ready lists for 8 ms and starving the GPU! */
        if (last <= done + 1u) return 0;
        break;
    }
    return base_ms;
}

static int xs_sync_gated_mode(void)
{
    static int mode = -1;
    if (mode < 0)
    {
        const char *option = XS_GETENV("XS_SYNC_GATED");
        mode = option ? atoi(option) : 0;
        if (mode < 0 || mode > 2) mode = 0;
    }
    return mode;
}

static void xs_cq_exec_present_from_sched(struct xs_cmd_queue *q, struct xs_held *h);

/* Send what can go. presenting: the queue that presents now (its line and everything held for a whole frame is
 * sent whatever its waits say), NULL otherwise. force_all: empty every line. flush_deferred: clear deferred flags
 * across all queues before pumping so a single sync serves them.
 * Caller holds dev->submit_lock and does NOT hold dev->sched_lock (strict order: submit_lock -> sched_lock). */
static void xs_sched_pump(struct xs_device *dev, int force_all, struct xs_cmd_queue *presenting, bool flush_deferred)
{
    enum { STACK_UNITS = 64, MAX_PLAIN_UNITS = 256, MIN_FRAGMENTED_WATCH_INTERVALS = 1024 };
    ULONGLONG now, max_ms = xs_hold_max_ms(), coalesce_ms = xs_effective_coalesce_ms(dev, xs_coalesce_ms());
    struct xs_unit *extended_run = NULL;
    struct xs_held **extended_popped = NULL;
    ID3D12CommandQueue *watch_queue = NULL;
    /* Everything sent here that was enqueued before the last sync shares it: 1 = made,
     * 2 = made on a direct queue (only that one uploads textures). Persist across pump calls
     * under submit_lock so yielding for Present never forces a duplicate write-watch sync. */
    UINT synced = (coalesce_ms && !dev->sparse) ? dev->last_watch_sync_flags : 0;
    UINT64 synced_seq = (coalesce_ms && !dev->sparse) ? dev->last_watch_sync_seq : 0;
    bool progress, allow_force = false;

    EnterCriticalSection(&dev->sched_lock);
    if (flush_deferred && dev->sched_held)
    {
        LONG qi, nq = dev->epoch_queue_count < (LONG)ARRAY_SIZE(dev->epoch_queues) ? dev->epoch_queue_count
                : (LONG)ARRAY_SIZE(dev->epoch_queues);
        struct xs_held *h;

        for (qi = 0; qi < nq; ++qi)
            if (dev->epoch_queues[qi])
                for (h = dev->epoch_queues[qi]->held_head; h; h = h->next) h->deferred = false;
    }
    do
    {
        LONG oi, nq = dev->epoch_queue_count < (LONG)ARRAY_SIZE(dev->epoch_queues) ? dev->epoch_queue_count
                : (LONG)ARRAY_SIZE(dev->epoch_queues);
        LONG order[ARRAY_SIZE(dev->epoch_queues)];
        UINT64 ready_seq = 0;
        struct xs_cmd_queue *eff_presenting = presenting;
        bool expired = false;
        now = GetTickCount64();
        progress = false;
        /* If any queue has a queued XS_HELD_PRESENT, flush all work enqueued up to it
         * immediately (no coalesce wait) and treat that queue as presenting for wait release. */
        for (oi = 0; oi < nq; ++oi)
        {
            struct xs_cmd_queue *q = dev->epoch_queues[oi];
            if (q && ReadAcquire(&q->held_present_count) > 0)
            {
                struct xs_held *hp;
                if (!eff_presenting) eff_presenting = q;
                for (hp = q->held_head; hp; hp = hp->next)
                    if (hp->kind == XS_HELD_PRESENT)
                    {
                        if (hp->enq_seq > ready_seq) ready_seq = hp->enq_seq;
                        break;
                    }
            }
        }
        /* If any queue has a ready (un-deferred or coalesce-expired) head piece,
         * clear deferred on earlier-enqueued pieces across all queues and pump in
         * ascending enq_seq order so earlier async compute producers submit before
         * later direct consumers without ever blocking or deadlocking waits. */
        for (oi = 0; oi < nq; ++oi)
        {
            struct xs_cmd_queue *q = dev->epoch_queues[oi];
            struct xs_held *h = q ? q->held_head : NULL;
            if (!h) continue;
            /* A stall can age a consumer while its producer is still in
             * the coalescing window. Make all queued producers eligible
             * before considering a timeout. */
            if (now >= h->since_ms && now - h->since_ms >= max_ms)
            {
                expired = true;
                ready_seq = dev->sched_enq_seq;
                break;
            }
            if ((h->kind == XS_HELD_PART && (!h->deferred || force_all || eff_presenting
                        || (now >= h->since_ms && now - h->since_ms >= coalesce_ms)))
                    || (h->kind == XS_HELD_FENCE_WAIT && h->host_fence && !xs_sched_fence_ready(dev, h))
                    || h->kind == XS_HELD_PRESENT)
                if (h->enq_seq > ready_seq) ready_seq = h->enq_seq;
        }
        if (ready_seq)
        {
            for (oi = 0; oi < nq; ++oi)
            {
                struct xs_cmd_queue *q = dev->epoch_queues[oi];
                struct xs_held *h;
                if (!q) continue;
                for (h = q->held_head; h && h->enq_seq <= ready_seq; h = h->next)
                    if (h->kind == XS_HELD_PART) h->deferred = false;
            }
        }
        for (oi = 0; oi < nq; ++oi) order[oi] = oi;
        for (oi = 1; oi < nq; ++oi)
        {
            LONG idx = order[oi], j = oi;
            UINT64 key = (dev->epoch_queues[idx] && dev->epoch_queues[idx]->held_head)
                    ? dev->epoch_queues[idx]->held_head->enq_seq : UINT64_MAX;
            while (j > 0)
            {
                LONG prev = order[j - 1];
                UINT64 pkey = (dev->epoch_queues[prev] && dev->epoch_queues[prev]->held_head)
                        ? dev->epoch_queues[prev]->held_head->enq_seq : UINT64_MAX;
                if (pkey <= key) break;
                order[j] = prev;
                --j;
            }
            order[j] = idx;
        }
        for (oi = 0; oi < nq; ++oi)
        {
            struct xs_cmd_queue *q = dev->epoch_queues[order[oi]];
            if (!q) continue;
            while (q->held_head)
            {
                struct xs_held *h = q->held_head, *e, *tail_sig_node = NULL;
                struct vkd3d_queue_fence_signal guest = {0}, *tail_signal = NULL;
                struct xs_unit stack_run[STACK_UNITS], *run = stack_run;
                struct xs_held *stack_popped[STACK_UNITS], **popped = stack_popped;
                UINT n = 0, i;
                UINT64 batch_max_seq = 0, batch_max_stage_seq = 0, sync_watermark = 0;
                bool direct = q->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT, sync, reuse_ok;
                bool plain = coalesce_ms && dev->sparse
                        && ReadAcquire(&dev->sparse_legacy_watch_intervals) >= MIN_FRAGMENTED_WATCH_INTERVALS;
                bool force_head = allow_force && !progress;
                bool forced_present = force_all || (force_head && eff_presenting && (q == eff_presenting
                        || h->since_frame + 1 < dev->dbg_present_count));
                bool forced_age = force_head && !forced_present && now >= h->since_ms && now - h->since_ms >= max_ms;
                bool batch_has_dw = false, batch_has_waits = false;

                if (h->kind == XS_HELD_PRESENT)
                {
                    struct xs_held *ph = xs_cq_held_unlink_head(q);
                    watch_queue = NULL;
                    q->submitting = true;
                    LeaveCriticalSection(&dev->sched_lock);
                    xs_cq_exec_present_from_sched(q, ph);
                    xs_held_free(dev, ph);
                    EnterCriticalSection(&dev->sched_lock);
                    now = GetTickCount64();
                    q->submitting = false;
                    InterlockedDecrement(&q->held_present_count);
                    InterlockedDecrement(&dev->sched_held);
                    progress = true;
                    break; /* re-evaluate cross-queue order for the next frame */
                }
                if (h->kind == XS_HELD_SIGNAL)
                {
                    watch_queue = NULL;
                    if (q->host_queue && h->host_fence)
                        ID3D12CommandQueue_Signal(q->host_queue, h->host_fence, h->fence_val);
                    xs_held_land_signal(q, h);
                    xs_cq_held_pop(q);
                    progress = true;
                    continue;
                }
                if (h->kind == XS_HELD_FENCE_WAIT)
                {
                    watch_queue = NULL;
                    if (!forced_present && !forced_age && h->host_fence && !xs_sched_fence_ready(dev, h))
                        break;
                    if (dev->async_compute_host_queue && q->host_queue && h->host_fence)
                        ID3D12CommandQueue_Wait(q->host_queue, h->host_fence, h->fence_val);
                    xs_cq_held_pop(q);
                    progress = true;
                    continue;
                }
                for (e = h; e && e->kind == XS_HELD_PART && n < MAX_PLAIN_UNITS; e = e->next)
                {
                    bool ordered = e->wait_count || e->dw_count || e->rb_count;
                    int met;
                    /* Each batch installs one set of mirror bytes before any
                     * of its command lists run. A later guest submission that
                     * updates in-flight slots needs its own upload boundary. */
                    if (n && e->stage_writes && e->stage_seq != batch_max_stage_seq) break;
                    /* deferred lists wait for an ordering point, or until they are old */
                    if (e->deferred && !force_all && !presenting && (now < e->since_ms || now - e->since_ms < coalesce_ms)) break;
                    if (n >= STACK_UNITS && (!plain || ordered)) break;
                    if (n == STACK_UNITS)
                    {
                        /* Plain sparse lists can share an expensive fragmented
                         * scan without delaying a CPU or guest queue notification. */
                        if (!extended_run && !(extended_run = HeapAlloc(GetProcessHeap(), 0,
                                MAX_PLAIN_UNITS * sizeof(*extended_run)))) break;
                        if (!extended_popped && !(extended_popped = HeapAlloc(GetProcessHeap(), 0,
                                MAX_PLAIN_UNITS * sizeof(*extended_popped)))) break;
                        memcpy(extended_run, stack_run, sizeof(stack_run));
                        memcpy(extended_popped, stack_popped, sizeof(stack_popped));
                        run = extended_run;
                        popped = extended_popped;
                    }
                    /* If an earlier piece in this batch carries deferred label writes (e.g. resetting
                     * a sync label to 0), submit those first so xs_waits_met observes them in shared_dw
                     * instead of reading last frame's stale label from title memory. */
                    if (e->wait_count && batch_has_dw) break;
                    met = xs_waits_met(dev, q, e->enq_seq, e->waits, e->wait_count);
                    if (!met)
                    {
                        /* only the head of a line is forced: what follows it is then looked at afresh */
                        if (e != h || (!forced_present && !forced_age)) break;
                        InterlockedIncrement(forced_present ? &dev->ws_rel_present : &dev->ws_rel_age);
                        if (forced_age)
                        {
                            static LONG s_logs;
                            LONG c = InterlockedIncrement(&s_logs);
                            UINT64 v = 0;
                            if (e->wait_count) xs_wait_read(dev, &e->waits[0], &v);
                            if (c <= 16 || !(c & (c - 1)))
                                WARN("HELD_TOO_LONG #%ld queue %p (type %u): sent after %I64u ms; first of %u waits: %u-bit value at %#I64x is %#I64x, func %u ref %#I64x mask %#I64x\n",
                                        (long)c, q, (UINT)q->m_Type, now >= e->since_ms ? now - e->since_ms : 0ull, e->wait_count,
                                        e->wait_count ? e->waits[0].size * 8u : 0u, e->wait_count ? e->waits[0].va : 0ull, v,
                                        e->wait_count ? (UINT)e->waits[0].func : 0u, e->wait_count ? e->waits[0].ref : 0ull,
                                        e->wait_count ? e->waits[0].mask : 0ull);
                        }
                    }
                    else if (e->wait_count)
                        InterlockedIncrement(met == 2 ? &dev->ws_rel_flight : &dev->ws_rel_value);
                    run[n].recording = e->recording;
                    run[n].waits = e->waits;
                    run[n].dw = e->dw;
                    run[n].rb = e->rb;
                    run[n].wait_count = e->wait_count;
                    run[n].dw_count = e->dw_count;
                    run[n].rb_count = e->rb_count;
                    if (e->enq_seq > batch_max_seq) batch_max_seq = e->enq_seq;
                    if (e->stage_seq > batch_max_stage_seq) batch_max_stage_seq = e->stage_seq;
                    if (e->dw_count) batch_has_dw = true;
                    if (e->wait_count) batch_has_waits = true;
                    plain = plain && !ordered;
                    ++n;
                }
                if (!n) break;
                for (i = 0; i < n; ++i) popped[i] = xs_cq_held_unlink_head(q);
                if (q->held_head && q->held_head->kind == XS_HELD_SIGNAL && q->held_head->host_fence)
                {
                    tail_sig_node = xs_cq_held_unlink_head(q);
                    guest = (struct vkd3d_queue_fence_signal){tail_sig_node->host_fence, tail_sig_node->fence_val};
                    tail_signal = &guest;
                }
                /* Only reuse an earlier sync for pieces already enqueued before that sync started.
                 * XS_SYNC_GATED (debug, off): a piece that stood behind a wait reads title memory when the wait
                 * lets it run, which may be long after the sync that covered its hand-over; 1 makes a sync of its
                 * own for every batch with such a piece, 2 for every batch. */
                if (batch_max_seq > synced_seq || xs_sync_gated_mode() >= 2
                        || (xs_sync_gated_mode() == 1 && batch_has_waits))
                {
                    synced = 0;
                    watch_queue = NULL;
                    if (!dev->sparse) dev->last_watch_sync_flags = 0;
                }
                sync = dev->sparse ? !plain || watch_queue != q->host_queue
                        : !coalesce_ms || (!(synced & 2) && !(synced && !direct));
                if (sync) sync_watermark = dev->sched_enq_seq;
                /* Keep q->submitting=true and dev->sched_held elevated while submitting outside sched_lock,
                 * so concurrent ExecuteCommandLists/Signal/Wait append to held_tail without blocking on uploads. */
                q->submitting = true;
                LeaveCriticalSection(&dev->sched_lock);

                if (xs_stage_late_mode())
                {
                    /* the pieces of one ExecuteCommandLists call share their notes and stand in a row */
                    struct xs_stage_late *lates[16];
                    UINT32 n_lates = 0, late_waits = 0;
                    UINT64 late_seq;

                    for (i = 0; i < n; ++i)
                    {
                        late_waits += popped[i]->wait_count;
                        if (!popped[i]->late || (n_lates && lates[n_lates - 1] == popped[i]->late)) continue;
                        if (n_lates == ARRAY_SIZE(lates))
                        {
                            late_seq = xs_stage_late_sync(dev, lates, n_lates, (UINT)q->m_Type, late_waits);
                            if (late_seq > batch_max_stage_seq) batch_max_stage_seq = late_seq;
                            n_lates = 0;
                        }
                        lates[n_lates++] = popped[i]->late;
                    }
                    late_seq = xs_stage_late_sync(dev, lates, n_lates, (UINT)q->m_Type, late_waits);
                    if (late_seq > batch_max_stage_seq) batch_max_stage_seq = late_seq;
                }
                reuse_ok = xs_cq_submit_units_ex(q, run, n, sync, n > STACK_UNITS ? STACK_UNITS : 0, tail_signal, batch_max_stage_seq);
                for (i = 0; i < n; ++i) xs_held_free(dev, popped[i]);

                EnterCriticalSection(&dev->sched_lock);
                now = GetTickCount64();
                q->submitting = false;
                InterlockedExchangeAdd(&dev->sched_held, -(LONG)n);
                if (tail_sig_node)
                {
                    if (!guest.fence)
                    {
                        xs_held_land_signal(q, tail_sig_node);
                        InterlockedDecrement(&dev->sched_held);
                        xs_held_free(dev, tail_sig_node);
                    }
                    else
                    {
                        tail_sig_node->next = q->held_head;
                        q->held_head = tail_sig_node;
                        if (!q->held_tail) q->held_tail = tail_sig_node;
                        q->held_count++;
                    }
                }
                if (reuse_ok && plain && !tail_signal)
                    watch_queue = q->host_queue;
                else watch_queue = NULL;
                if (sync)
                {
                    synced |= direct ? 3 : 1;
                    synced_seq = sync_watermark;
                    if (!dev->sparse)
                    {
                        dev->last_watch_sync_flags = synced;
                        dev->last_watch_sync_seq = synced_seq;
                    }
                }
                progress = true;
            }
        }
        if (!presenting && !force_all && ReadAcquire(&dev->present_waiting) > 0)
            break;
        /* Only break a wait after a full pass without progress. Releasing
         * one head may unblock producers on other queues, so drain normally
         * again before breaking another wait. */
        allow_force = !progress && !allow_force && (eff_presenting || expired);
        if (allow_force) progress = true;
    } while (progress);
    LeaveCriticalSection(&dev->sched_lock);
    if (extended_popped) HeapFree(GetProcessHeap(), 0, extended_popped);
    if (extended_run) HeapFree(GetProcessHeap(), 0, extended_run);
}

static void xs_sched_release_queue(struct xs_cmd_queue *q)
{
    struct xs_held *h;

    EnterCriticalSection(&q->dev->submit_lock);
    EnterCriticalSection(&q->dev->sched_lock);
    if (q->held_head)
    {
        for (h = q->held_head; h; h = h->next) h->deferred = false;
        LeaveCriticalSection(&q->dev->sched_lock);
        xs_sched_pump(q->dev, 0, NULL, false);
        EnterCriticalSection(&q->dev->sched_lock);
        while (q->held_head) xs_cq_held_pop(q);
    }
    LeaveCriticalSection(&q->dev->sched_lock);
    LeaveCriticalSection(&q->dev->submit_lock);
}

static DWORD xs_sched_timeout_locked(struct xs_device *dev)
{
    ULONGLONG now = GetTickCount64(), max_ms = xs_hold_max_ms(), coalesce_ms = xs_effective_coalesce_ms(dev, xs_coalesce_ms());
    DWORD timeout = INFINITE;
    LONG i;

    for (i = 0; i < dev->epoch_queue_count; ++i)
    {
        struct xs_cmd_queue *q = dev->epoch_queues[i];
        ULONGLONG elapsed;

        if (!q || !q->held_head) continue;
        if (q->held_head->kind == XS_HELD_PRESENT || ReadAcquire(&q->held_present_count) > 0) return 0;
        elapsed = now >= q->held_head->since_ms ? now - q->held_head->since_ms : 0;
        if (q->held_head->kind == XS_HELD_PART && q->held_head->deferred && coalesce_ms)
        {
            timeout = min(timeout, elapsed < coalesce_ms ? (DWORD)(coalesce_ms - elapsed) : 1);
            continue;
        }
        if (!q->held_head->fence_event) return 1;
        timeout = min(timeout, elapsed < max_ms ? (DWORD)(max_ms - elapsed) : 1);
    }
    return timeout;
}

static DWORD WINAPI xs_sched_thread_proc(void *arg)
{
    struct xs_device *dev = arg;
    DWORD timeout = INFINITE;

    for (;;)
    {
        WaitForSingleObject(dev->sched_event, timeout);
        if (ReadAcquire(&dev->sched_stop)) break;
        if (ReadAcquire(&dev->sched_held))
        {
            LONG64 ep_t0 = xs_exec_prof_enabled() ? xs_ft_now() : 0;
            EnterCriticalSection(&dev->submit_lock);
            xs_sched_pump(dev, 0, NULL, false);
            LeaveCriticalSection(&dev->submit_lock);
            if (ep_t0)
            {
                __atomic_fetch_add(&g_exec_prof.pump_in_thread, xs_ft_now() - ep_t0, __ATOMIC_RELAXED);
                InterlockedIncrement(&g_exec_prof.pump_in_thread_n);
            }
        }
        EnterCriticalSection(&dev->sched_lock);
        timeout = dev->sched_held ? xs_sched_timeout_locked(dev) : INFINITE;
        LeaveCriticalSection(&dev->sched_lock);
    }
    return 0;
}

void xs_device_stop_scheduler(struct xs_device *dev)
{
    if (dev->sched_thread)
    {
        InterlockedExchange(&dev->sched_stop, 1);
        SetEvent(dev->sched_event);
        WaitForSingleObject(dev->sched_thread, INFINITE);
        CloseHandle(dev->sched_thread);
    }
    if (dev->sched_event) CloseHandle(dev->sched_event);
    xs_dw_queue_stop(dev->shared_dw);
    xs_dw_queue_stop(dev->async_cmp_dw);
}

void xs_device_flush_deferred(struct xs_device *dev)
{
    if (!dev || !ReadAcquire(&dev->sched_held)) return;
    EnterCriticalSection(&dev->submit_lock);
    xs_sched_pump(dev, 0, NULL, true);
    LeaveCriticalSection(&dev->submit_lock);
}

/* something is held: make sure somebody looks at the lines again. dev->sched_lock is held. */
static void xs_sched_kick_locked(struct xs_device *dev, bool wake_event)
{
    if (!dev->sched_held) return;
    if (!dev->sched_event) dev->sched_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!dev->sched_thread && dev->sched_event)
    {
        dev->sched_thread = CreateThread(NULL, 0, xs_sched_thread_proc, dev, 0, NULL);
        wake_event = true;
    }
    if (wake_event && dev->sched_event) SetEvent(dev->sched_event);
}

static void xs_cq_exec_inner(struct xs_cmd_queue *q, UINT count, struct xs_cmd_list *const *lists)
{
    ID3D12CommandList *stack_cls[65];
    ID3D12CommandList **host_cls = stack_cls;
    struct xs_host_list *stack_recs[64];
    struct xs_host_list **host_recs = stack_recs;
    ID3D12CommandList *upload_cl;
    struct xs_dirty_tex_item *held_texs;
    UINT32 held_cap = 0;
    bool upload_locked = false;
    bool sync_shared = q->dev && q->dev->shared_host_queue && q->host_queue != q->dev->shared_host_queue;
    UINT32 upload_slot = 0, n_held = 0;
    UINT64 epoch = 0;
    UINT i, n = 0, n_recs = 0;
    LONG64 gp_t0 = xs_ft_now();

    if (!q->host_queue) return;
    if (!q->held_texs && (q->held_texs = HeapAlloc(GetProcessHeap(), 0,
            XS_PLACED_TEXTURES_PER_SUBMIT * sizeof(*q->held_texs))))
        q->held_texs_cap = XS_PLACED_TEXTURES_PER_SUBMIT;
    held_texs = q->held_texs;
    held_cap = q->held_texs_cap;

    if ((SIZE_T)count + 1 > ARRAY_SIZE(stack_cls)
            && !(host_cls = HeapAlloc(GetProcessHeap(), 0, ((SIZE_T)count + 1) * sizeof(*host_cls))))
        return;
    if ((SIZE_T)count > ARRAY_SIZE(stack_recs)
            && !(host_recs = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)count * sizeof(*host_recs))))
    {
        if (host_cls != stack_cls) HeapFree(GetProcessHeap(), 0, host_cls);
        return;
    }
    if (sync_shared) EnterCriticalSection(&q->dev->submit_lock);
    xs_refresh_submit_pages(q->dev, NULL, lists, count);
    {
        LONG64 ft0 = xs_ft_now();
        upload_cl = record_pre_submit_uploads(q, true, &upload_locked, &upload_slot,
                held_texs, held_cap, &n_held, NULL, lists, count, UINT64_MAX);
        xs_ft_add_upload(XS_FT_UPLOADS, ft0);
    }
    if (xs_sparse_failed(q->dev))
    {
        if (upload_locked) LeaveCriticalSection(&q->dev->upload_lock);
        if (sync_shared) LeaveCriticalSection(&q->dev->submit_lock);
        if (host_recs != stack_recs) HeapFree(GetProcessHeap(), 0, host_recs);
        if (host_cls != stack_cls) HeapFree(GetProcessHeap(), 0, host_cls);
        return;
    }
    gp_t0 = xs_ft_now(); /* GPU busy accounting starts at the host submission, not at the CPU-side staging */

    if (upload_cl)
        host_cls[n++] = upload_cl;
    for (i = 0; i < count && lists; ++i)
    {
        if (lists[i] && lists[i]->host_cl)
        {
            host_cls[n++] = (ID3D12CommandList *)lists[i]->host_cl;
            if (lists[i]->host_recording)
            {
                InterlockedIncrement(&lists[i]->host_recording->refcount);
                host_recs[n_recs++] = lists[i]->host_recording;
            }
        }
    }

    if (n)
    {
        static int s_sync_cl = -1;
        if (XS_GETENV("XS_DUMP_FRAME") && q->dev->dbg_present_count >= 798 && q->dev->dbg_present_count <= 812)
            WARN("EXEC qtype=%u f=%I64u n=%u upload_cl=%p\n", (UINT)q->m_Type, q->dev->dbg_present_count, n, upload_cl);
        if (s_sync_cl < 0)
        {
            const char *e = XS_GETENV("XS_SYNC_CL");
            if (e && e[0]) { int v = atoi(e); s_sync_cl = (v > 0) ? v : 0; }
            else s_sync_cl = 0;
        }
        if (s_sync_cl && (((s_sync_cl == 1 || s_sync_cl == 2) && q->dev->in_3d_world)
                    || (s_sync_cl == 3 && q->dev->in_3d_world >= 2)
                    || (s_sync_cl > 3 && q->dev->dbg_present_count >= (UINT64)s_sync_cl))
                && ((q->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT && !XS_GETENV("XS_SYNC_COMPUTE_ONLY"))
                    || (s_sync_cl != 2 && q->m_Type == D3D12_COMMAND_LIST_TYPE_COMPUTE)))
        {
            if (!q->sync_fence)
            {
                ID3D12Device2_CreateFence(q->dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                        &IID_ID3D12Fence, (void **)&q->sync_fence);
            }
            if (XS_GETENV("XS_SUBMIT_LOG"))
            {
                char buf[400]; int o = 0; UINT si;
                for (si = 0; si < count && lists && o < 360; ++si)
                    if (lists[si]) o += snprintf(buf + o, sizeof(buf) - o, " %#x(%u)", lists[si]->ckpt_serial, lists[si]->ckpt_count);
                ERR("SYNC_SUBMIT q=%u f=%I64u upload=%u lists:%s\n", (UINT)q->m_Type, q->dev->dbg_present_count, upload_cl != NULL, buf);
            }
            static SRWLOCK s_serial_lock = SRWLOCK_INIT; /* XS_SERIAL_CL debug: one CL on the GPU at a time */
            static int s_serial = -1;
            if (s_serial < 0) s_serial = XS_GETENV("XS_SERIAL_CL") ? 1 : 0;
            if (upload_cl)
            {
                xs_wc_fence();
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
                xs_wc_fence();
                ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, 1, &one);
                if (q->sync_fence)
                {
                    UINT64 v = ++q->sync_fence_val;
                    ID3D12CommandQueue_Signal(q->host_queue, q->sync_fence, v);
                    if (ID3D12Fence_GetCompletedValue(q->sync_fence) < v)
                    {
                        ULONGLONG t0 = GetTickCount64(), dt;
                        LONG64 ft0 = xs_ft_now();
                        wr = xs_wait_fence(q->sync_fence, v, 4000);
                        xs_ft_add(XS_FT_SYNC_WAIT, ft0);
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
            xs_device_mark_transient_submitted(q->dev, q->host_queue);
            epoch = xs_cq_signal_epoch(q, gp_t0);
        }
        else
        {
            epoch = xs_cq_execute_with_epoch(q, n, host_cls, 0, gp_t0, NULL, NULL);
            if (q->dev->in_3d_world && XS_GETENV("XS_REC_OPS"))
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
    }
    for (i = 0; i < n_held; ++i) xs_texture_publish_epoch(&held_texs[i], epoch);
    for (i = 0; i < n_recs; ++i)
    {
        xs_host_alloc_note_submit(host_recs[i], epoch);
        if (q->dev && q->dev->dlssg)
            xs_dlssg_on_recording_submitted(q->dev, host_recs[i]);
    }
    xs_desc_publish_pending_textures(q->dev);
    if (lists) xs_queue_defer_writes(q, NULL, lists, count, epoch, 0, 0);
    if (lists) xs_queue_stage_check(q->dev, lists, count);
    for (i = 0; i < n_recs; ++i)
        xs_device_put_host_list(q->dev, host_recs[i]);
    if (upload_cl && sync_shared && q->epoch_fence && epoch)
        ID3D12CommandQueue_Wait(q->dev->shared_host_queue, q->epoch_fence, epoch);
    if (upload_cl) xs_cq_retire_uploads(q, upload_slot, epoch);
    if (upload_locked)
        LeaveCriticalSection(&q->dev->upload_lock);
    if (sync_shared) LeaveCriticalSection(&q->dev->submit_lock);
    if (n_held) xs_device_release_dirty_tex_refs(held_texs, n_held);

    if (host_recs != stack_recs) HeapFree(GetProcessHeap(), 0, host_recs);
    if (host_cls != stack_cls) HeapFree(GetProcessHeap(), 0, host_cls);
}

/* ExecuteCommandLists with the queue order of "Queue order" above. */
static void xs_cq_exec_ordered(struct xs_cmd_queue *q, UINT count, struct xs_cmd_list *const *lists, UINT64 stage_seq,
        bool stage_writes, struct xs_stage_late *late, UINT64 serial)
{
    struct xs_device *dev = q->dev;
    struct xs_unit stack_units[64], *units = stack_units;
    UINT i, n = 0, total = 0, k = 0;
    bool plain, defer = xs_coalesce_ms() != 0, need_flush = false, hold_failed = false;
    LONG prev_held;

    if (!dev || !lists || !q->shares_host_queue || !xs_waits_enabled())
    {
        LONG64 ep_t0 = xs_exec_prof_enabled() ? xs_ft_now() : 0;
        xs_cq_exec_inner(q, count, lists);
        if (ep_t0)
        {
            __atomic_fetch_add(&g_exec_prof.exec_inner, xs_ft_now() - ep_t0, __ATOMIC_RELAXED);
            InterlockedIncrement(&g_exec_prof.exec_inner_n);
        }
        return;
    }
    if (!defer) EnterCriticalSection(&dev->submit_lock);
    {
        LONG64 ep_t0 = xs_exec_prof_enabled() ? xs_ft_now() : 0;
        EnterCriticalSection(&dev->sched_lock);
        if (ep_t0)
        {
            __atomic_fetch_add(&g_exec_prof.sched_wait, xs_ft_now() - ep_t0, __ATOMIC_RELAXED);
            InterlockedIncrement(&g_exec_prof.sched_wait_n);
        }
    }
    /* The immediate single-queue path carries no cross-queue fences. */
    plain = !q->held_head && !q->submitting && !defer && !dev->async_compute_host_queue;
    for (i = 0; i < count; ++i)
    {
        if (!lists[i]) continue;
        total += 1 + lists[i]->part_count;
        if (lists[i]->part_count || lists[i]->wait_count) plain = false;
    }
    if (plain)
    {
        /* nothing waits and nothing is in front: straight to the host queue.
         * Keep q->submitting=true while outside sched_lock so concurrent
         * Signal/Wait calls on q cannot jump ahead of this submission. */
        q->submitting = true;
        LeaveCriticalSection(&dev->sched_lock);
        xs_cq_exec_inner(q, count, lists);
        EnterCriticalSection(&dev->sched_lock);
        q->submitting = false;
        LeaveCriticalSection(&dev->sched_lock);
        if (ReadAcquire(&dev->sched_held)) xs_sched_pump(dev, 0, NULL, false);
        LeaveCriticalSection(&dev->submit_lock);
        return;
    }
    if (total > ARRAY_SIZE(stack_units) && !(units = HeapAlloc(GetProcessHeap(), 0, total * sizeof(*units))))
    {
        ERR("no memory for %u pieces: submission dropped\n", total);
        LeaveCriticalSection(&dev->sched_lock);
        if (!defer) LeaveCriticalSection(&dev->submit_lock);
        return;
    }
    for (i = 0; i < count; ++i)
    {
        struct xs_cmd_list *l = lists[i];
        struct xs_unit *u;
        UINT32 p, dw0 = 0, rb0 = 0;
        if (!l) continue;
        for (p = 0; p < l->part_count; ++p)
        {
            u = &units[n++];
            u->recording = l->parts[p].recording;
            u->waits = l->waits + l->parts[p].wait_begin;
            u->wait_count = l->parts[p].wait_count;
            u->dw = l->dw + dw0;
            u->dw_count = l->parts[p].dw_end - dw0;
            u->rb = l->rb + rb0;
            u->rb_count = l->parts[p].rb_end - rb0;
            dw0 = l->parts[p].dw_end;
            rb0 = l->parts[p].rb_end;
        }
        u = &units[n++];
        u->recording = l->host_recording;
        u->waits = l->waits + l->cur_wait_begin;
        u->wait_count = l->wait_count - l->cur_wait_begin;
        u->dw = l->dw + dw0;
        u->dw_count = l->dw_count - dw0;
        u->rb = l->rb + rb0;
        u->rb_count = l->rb_count - rb0;
    }
    /* what can go at once: everything up to the first piece whose waits do not hold (coalescing: nothing, the
     * next ordering point sends it) */
    if (!q->held_head && !q->submitting && !defer)
    {
        bool batch_has_dw = false;
        while (k < n)
        {
            int met;
            if (units[k].wait_count && batch_has_dw) break;
            met = xs_waits_met(dev, q, UINT64_MAX, units[k].waits, units[k].wait_count);
            if (!met) break;
            if (units[k].wait_count) InterlockedIncrement(met == 2 ? &dev->ws_rel_flight : &dev->ws_rel_value);
            if (units[k].dw_count) batch_has_dw = true;
            ++k;
        }
    }
    if (k)
    {
        q->submitting = true;
        LeaveCriticalSection(&dev->sched_lock);
        xs_cq_submit_units(q, units, k, stage_seq);
        EnterCriticalSection(&dev->sched_lock);
        q->submitting = false;
    }
    prev_held = dev->sched_held;
    for (i = k; i < n; ++i)
    {
        if (!units[i].recording) continue;
        if (!xs_cq_hold_unit(q, &units[i], defer, stage_seq, stage_writes, late, serial))
        {
            hold_failed = true;
            break;
        }
    }
    if (hold_failed)
    {
        LeaveCriticalSection(&dev->sched_lock);
        if (defer) EnterCriticalSection(&dev->submit_lock);
        for (; i < n; ++i)
            if (units[i].recording) xs_cq_submit_units(q, &units[i], 1, stage_seq);
        xs_sched_pump(dev, 0, NULL, false);
        LeaveCriticalSection(&dev->submit_lock);
        if (units != stack_units) HeapFree(GetProcessHeap(), 0, units);
        return;
    }
    /* Ensure the background scheduler exists before checking xs_coalesce_order_points(). */
    xs_sched_kick_locked(dev, !defer || prev_held == 0);
    /* The CPU can poll labels and readbacks. Flush before returning unless
     * the scheduler owns the bounded submission window. */
    if (defer && !xs_coalesce_order_points(dev))
        for (i = 0; i < n; ++i)
            if (units[i].dw_count || units[i].rb_count)
            {
                need_flush = true;
                break;
            }
    LeaveCriticalSection(&dev->sched_lock);
    if (!defer)
    {
        LONG64 ep_t0 = xs_exec_prof_enabled() ? xs_ft_now() : 0;
        xs_sched_pump(dev, 0, NULL, false);
        if (ep_t0)
        {
            __atomic_fetch_add(&g_exec_prof.pump_in_exec, xs_ft_now() - ep_t0, __ATOMIC_RELAXED);
            InterlockedIncrement(&g_exec_prof.pump_in_exec_n);
        }
        LeaveCriticalSection(&dev->submit_lock);
    }
    else if (need_flush)
    {
        EnterCriticalSection(&dev->submit_lock);
        xs_sched_pump(dev, 0, NULL, true);
        LeaveCriticalSection(&dev->submit_lock);
    }
    if (units != stack_units) HeapFree(GetProcessHeap(), 0, units);
}

static void WINAPI xs_cq_ExecuteCommandLists(struct xs_cmd_queue *q, UINT count, struct xs_cmd_list *const *lists)
{
    struct xs_submission_ticket ticket = {0};
    LONG64 ft0 = xs_ft_now();
    UINT64 stage_seq = 0;
    bool stage_writes = false;
    if (q->dev && q->dev->host_dev && FAILED(ID3D12Device2_GetDeviceRemovedReason(q->dev->host_dev)))
    {
        xs_device_poison_fences_on_removal(q->dev);
        return;
    }
    if (q->dev) xs_ticket_begin(q->dev, &ticket, 0);
    /* a submission ends the validity of staged snapshots of title memory (see xs_stage_va_to_transient_ring) */
    if (q->dev) InterlockedIncrement(&q->dev->stage_epoch);
    /* Mirror slots of title memory are brought up to date here, where the title hands the lists over, and not where
     * their host lists reach the host queue (xs_cq_exec_inner, or xs_cq_submit_units for the pieces of lists that
     * were cut at GPU waits, which another thread may send later): the notes belong to the title's list, and from
     * this moment on the console GPU could read the memory. */
    if (q->dev && lists) xs_cl_resync_tables(q->dev, lists, count);
    if (q->dev && lists) xs_stage_refresh_snapshots(q->dev, lists, count);
    if (q->dev && lists) stage_seq = xs_stage_sync_lists(q->dev, lists, count, &stage_writes);
    if (q->dev && lists && xs_drawsig_enabled()) xs_drawsig_submit(lists, count);
    if (q->dev && lists && xs_eiprobe_enabled()) xs_eiprobe_submit(lists, count);
    if (q->dev && lists && xs_stage_late_mode())
    {
        struct xs_stage_late *late = xs_stage_late_capture(q->dev, lists, count);

        xs_cq_exec_ordered(q, count, lists, stage_seq, stage_writes, late, ticket.serial);
        xs_stage_late_release(late);
    }
    else xs_cq_exec_ordered(q, count, lists, stage_seq, stage_writes, NULL, ticket.serial);
    if (q->dev)
    {
        UINT qt = (UINT)q->m_Type <= 3u ? (UINT)q->m_Type : 1u;
        xs_ticket_end(q->dev, &ticket);
        __atomic_fetch_add(&q->dev->hud_q_submits[qt], 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&q->dev->hud_q_cls, (LONG)count, __ATOMIC_RELAXED);
    }
    if (xs_exec_prof_enabled())
    {
        UINT qt = (UINT)q->m_Type <= 3u ? (UINT)q->m_Type : 5u;
        __atomic_fetch_add(&g_exec_prof.qtype_ticks[qt], xs_ft_now() - ft0, __ATOMIC_RELAXED);
        InterlockedIncrement(&g_exec_prof.qtype_n[qt]);
    }
    xs_ft_add(XS_FT_EXEC, ft0);
}

static void WINAPI xs_cq_SetMarker(struct xs_cmd_queue *q, UINT m, const void *d, UINT s) {}
static void WINAPI xs_cq_BeginEvent(struct xs_cmd_queue *q, UINT m, const void *d, UINT s) {}
static void WINAPI xs_cq_EndEvent(struct xs_cmd_queue *q) {}
static void WINAPI xs_cq_InsertGpuMarker(struct xs_cmd_queue *q, UINT8 op, const void *d, UINT s) {}
static void WINAPI xs_cq_InsertTimingMarker(struct xs_cmd_queue *q, UINT8 op) {}

static HRESULT WINAPI xs_cq_Signal(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val)
{
    HRESULT hr;
    if (!f) return E_INVALIDARG;
    f->shadow_val = val;
    if (!q->host_queue || !f->host_fence)
    {
        if (f->gpu_va_mem) *f->gpu_va_mem = val;
        if (f->published_fence) ID3D12Fence_Signal(f->published_fence, val);
        return S_OK;
    }
    if (q->dev && q->shares_host_queue && xs_waits_enabled())
    {
        /* a signal follows the work the queue was given before it, also the work that still waits. Its value
         * appears at the fence's GPU address only once that work is on the host queue: a GPU wait of another
         * queue reading it earlier would let the waiting work overtake the work it waits for (it was written
         * here before, held or not). */
        bool need_flush = false;
        EnterCriticalSection(&q->dev->sched_lock);
        if ((q->held_head || q->submitting) && xs_cq_hold_fence(q, XS_HELD_SIGNAL, f, val))
        {
            InterlockedIncrement(&q->dev->ws_signals_held);
            hr = S_OK;
        }
        else
        {
            hr = ID3D12CommandQueue_Signal(q->host_queue, f->host_fence, val);
            if (SUCCEEDED(hr)) xs_queue_defer_fence_gpu_va(q, f, val);
        }
        if (xs_coalesce_ms())
        {
            if (xs_coalesce_order_points(q->dev)) xs_sched_kick_locked(q->dev, true);
            else need_flush = true;
        }
        LeaveCriticalSection(&q->dev->sched_lock);
        if (need_flush)
        {
            EnterCriticalSection(&q->dev->submit_lock);
            xs_sched_pump(q->dev, 0, NULL, true);
            LeaveCriticalSection(&q->dev->submit_lock);
        }
        return hr;
    }
    hr = ID3D12CommandQueue_Signal(q->host_queue, f->host_fence, val);
    if (SUCCEEDED(hr)) xs_queue_defer_fence_gpu_va(q, f, val);
    return hr;
}

static HRESULT WINAPI xs_cq_Wait(struct xs_cmd_queue *q, struct xs_fence *f, UINT64 val)
{
    static LONG s_logs;
    LONG n;
    if (!f) return E_INVALIDARG;
    if (!q->host_queue || !f->host_fence) return S_OK;
    n = InterlockedIncrement(&s_logs);
    if (n <= 8 || !(n & (n - 1)))
        WARN("queue Wait #%ld: queue %p (type %u) for fence %p value %I64u (now %I64u)\n", (long)n, q, (UINT)q->m_Type,
                f, val, ID3D12Fence_GetCompletedValue(f->host_fence));
    if (q->dev && q->shares_host_queue && xs_waits_enabled())
    {
        /* only this title queue stands; a host queue wait would stop all of them (they share the host queue) */
        EnterCriticalSection(&q->dev->sched_lock);
        if (q->held_head || q->submitting || ID3D12Fence_GetCompletedValue(f->host_fence) < val)
        {
            xs_cq_hold_fence(q, XS_HELD_FENCE_WAIT, f, val);
            xs_sched_kick_locked(q->dev, true);
        }
        LeaveCriticalSection(&q->dev->sched_lock);
        return S_OK;
    }
    return ID3D12CommandQueue_Wait(q->host_queue, f->host_fence, val);
}

static HRESULT WINAPI xs_cq_GetTimestampFrequency(struct xs_cmd_queue *q, UINT64 *freq)
{
    if (!freq) return E_POINTER;
    if (q->host_queue && SUCCEEDED(ID3D12CommandQueue_GetTimestampFrequency(q->host_queue, freq)) && *freq)
        return S_OK;
    *freq = q->dev->hardware_config.GpuFrequency;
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

        if (!b->ranges || !b->count) continue;
        for (ri = 0; ri < b->count; ++ri)
        {
            const struct xs_page_range *r = &b->ranges[ri];
            UINT64 len = (UINT64)r->count * 0x10000ull;
            struct xs_nt_page_copy_op op;
            bool emit = false;

            if (!r->count) continue;
            if (len > UINT64_MAX - at) break;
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
        }
    }

    if (op_cnt)
    {
        pfn(0x001500C0u, ops, (ULONG)(op_cnt * sizeof(ops[0])), NULL, 0);
        /* Invalidate the destinations sent to GameOS. Skip ranges can cover
         * resident textures whose copies are already current. */
        for (bi = 0; bi < op_cnt;)
        {
            UINT64 start = ops[bi].dst_va, end;

            do
                end = ops[bi].dst_va + ops[bi].page_count * 0x10000ull;
            while (++bi < op_cnt && ops[bi].dst_va == end);
            xs_device_mark_va_range_dirty(q->dev, start, end - start);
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
/* ---- XS_DUMP_TARGETS=<frame>[,<frame>...] (debug) ---------------------------------------------------------------
 * A look at what a frame's passes produced: at the present of each named frame, mip 0 / slice 0 of every texture
 * that was bound as a render or depth target, or moved to or from the unordered-access state, since the previous
 * present is written to XS_DUMP_DIR (a Windows path, default the current directory) as
 * rt_<frame>_<order>_<kind>_<width>x<height>_f<host format>_p<row pitch>_s<title state>.raw
 * (kind R/D/U, P = the presented image; order = first use in the frame). runtime/tools/rtdump_png.py turns a
 * directory of these into pictures. */
struct xs_dump_item
{
    ID3D12Resource *buf;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 total, buf_off, va;
    struct xs_resource *res;
    char kind;
    bool is_buf, reusable;
    UINT32 seq;
    D3D12_RESOURCE_STATES st;
};

struct xs_dump_job
{
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    struct xs_dump_item *items;
    UINT64 frame;
    LONG count, requested;
    bool pair_end;
};

struct xs_dump_writer
{
    SRWLOCK lock;
    PTP_WORK work;
    struct xs_dump_job jobs[4]; /* two trigger pairs, in submission order */
    struct
    {
        ID3D12Resource *buf;
        UINT64 bytes;
    } idle[2];
    unsigned int head, pending;
    bool failed;
    LONG result;
    LONG64 close_deadline;
};

/* Private to this queue and device. An idle buffer is in COPY_DEST, with
 * both the GPU copy and the worker's CPU read finished. Never hand off
 * padding from an earlier image or retain more than one pair of spares. */
static ID3D12Resource *xs_dump_take_buffer(struct xs_dump_writer *writer, UINT64 bytes)
{
    ID3D12Resource *buf = NULL;
    unsigned int i;

    if (!writer) return NULL;
    AcquireSRWLockExclusive(&writer->lock);
    for (i = 0; i < ARRAY_SIZE(writer->idle); ++i)
        if (writer->idle[i].buf && writer->idle[i].bytes == bytes)
        {
            buf = writer->idle[i].buf;
            writer->idle[i].buf = NULL;
            break;
        }
    ReleaseSRWLockExclusive(&writer->lock);
    return buf;
}

static void xs_dump_return_buffer(struct xs_dump_writer *writer, struct xs_dump_item *item)
{
    unsigned int i;

    AcquireSRWLockExclusive(&writer->lock);
    for (i = 0; i < ARRAY_SIZE(writer->idle); ++i)
        if (!writer->idle[i].buf || writer->idle[i].bytes != item->total)
        {
            ID3D12Resource *old = writer->idle[i].buf;

            writer->idle[i].buf = item->buf;
            writer->idle[i].bytes = item->total;
            item->buf = old;
            break;
        }
    ReleaseSRWLockExclusive(&writer->lock);
}

static void xs_dump_job_release(struct xs_dump_job *job)
{
    LONG i;

    for (i = 0; i < job->count; ++i)
    {
        if (job->items[i].buf) ID3D12Resource_Release(job->items[i].buf);
        IUnknown_Release((IUnknown *)job->items[i].res);
    }
    ID3D12Fence_Release(job->fence);
    ID3D12GraphicsCommandList_Release(job->list);
    ID3D12CommandAllocator_Release(job->alloc);
    HeapFree(GetProcessHeap(), 0, job->items);
}

static bool xs_dump_complete(struct xs_dump_job *job, struct xs_dump_writer *writer)
{
    const char *dir = XS_GETENV("XS_DUMP_DIR");
    ULONGLONG start = GetTickCount64();
    LONG i, written = 0;
    UINT64 completed;

    /* Only the readback worker polls for player captures. No outstanding
     * fence event can outlive a timed-out wait and be reused for another job. */
    while (!(completed = ID3D12Fence_GetCompletedValue(job->fence)))
    {
        ULONGLONG now = GetTickCount64();
        ULONGLONG deadline = writer ? ReadAcquire64(&writer->close_deadline) : start + 180000;

        if (deadline && now >= deadline) break;
        Sleep(now - start < 5000 ? 2 : 100);
    }
    if (completed == 1)
    {
        for (i = 0; i < job->count; ++i)
        {
            struct xs_dump_item *t = &job->items[i];
            char path[MAX_PATH];
            void *p = NULL;
            HANDLE f;
            DWORD done;
            if (t->is_buf)
                snprintf(path, sizeof(path), "%s%sbuf_%05I64u_%04u_%I64x_%I64u.raw", dir ? dir : "", dir ? "\\" : "",
                        job->frame, t->seq, t->va, t->total);
            else
                snprintf(path, sizeof(path), "%s%srt_%05I64u_%04u_%c_%ux%u_f%u_p%u_s%x.raw", dir ? dir : "", dir ? "\\" : "",
                        job->frame, t->seq, t->kind, t->fp.Footprint.Width, t->fp.Footprint.Height,
                        (UINT)t->fp.Footprint.Format, t->fp.Footprint.RowPitch, (UINT)t->st);
            WARN("DUMP_FILE f=%I64u order=%04u kind=%c res=%p va=%#I64x %I64ux%u fmt=%u flags=%#x state=%#x depth=%u\n", job->frame,
                    t->seq, t->kind, t->res, t->va, t->res->desc.Width, t->res->desc.Height, (UINT)t->res->desc.Format,
                    (UINT)t->res->desc.Flags, (UINT)t->st, t->is_buf ? 0u : (UINT)t->fp.Footprint.Depth);
            if (FAILED(ID3D12Resource_Map(t->buf, 0, NULL, &p)) || !p) continue;
            f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
            if (f != INVALID_HANDLE_VALUE)
            {
                bool saved;
                if (t->is_buf) saved = t->total <= MAXDWORD && WriteFile(f, p, (DWORD)t->total, &done, NULL)
                        && done == t->total;
                else
                {
                    /* a volume is written whole, slice after slice (rows x pitch bytes each, see "depth=" of its
                     * DUMP_FILE line): tools that only know 2D read the first slice as before */
                    UINT64 bytes = (UINT64)t->fp.Footprint.RowPitch * t->rows;
                    if (t->fp.Footprint.Depth > 1)
                    {
                        bytes *= t->fp.Footprint.Depth;
                        if (bytes > t->total) bytes = t->total;
                    }
                    saved = bytes <= MAXDWORD && WriteFile(f, (const BYTE *)p + t->fp.Offset, (DWORD)bytes, &done, NULL)
                            && done == bytes;
                }
                CloseHandle(f);
                if (saved) ++written;
            }
            ID3D12Resource_Unmap(t->buf, 0, NULL);
            if (writer && t->reusable) xs_dump_return_buffer(writer, t);
        }
    }
    else
        WARN("Readback for frame %I64u did not complete, fence %#I64x.\n", job->frame, completed);
    WARN("DUMP_TARGETS f=%I64u: %ld of %ld textures written to %s\n", job->frame,
            (long)written, (long)job->requested, dir ? dir : ".");
    /* A stalled queue may still access every resource in the batch.
     * As with the swapchain, never recycle it without retirement evidence. */
    if (completed) xs_dump_job_release(job);
    return written == job->requested;
}

/* The presenter is the only producer. A single worker owns the head
 * until its file is closed, including across two rapid F7 presses. */
static void CALLBACK xs_dump_worker(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    struct xs_dump_writer *writer = context;
    bool saved;

    for (;;)
    {
        saved = xs_dump_complete(&writer->jobs[writer->head], writer);
        AcquireSRWLockExclusive(&writer->lock);
        writer->failed |= !saved;
        if (writer->jobs[writer->head].pair_end)
        {
            InterlockedExchange(&writer->result, writer->failed ? -1 : 1);
            writer->failed = false;
        }
        writer->head = (writer->head + 1) % ARRAY_SIZE(writer->jobs);
        if (!--writer->pending)
        {
            ReleaseSRWLockExclusive(&writer->lock);
            break;
        }
        ReleaseSRWLockExclusive(&writer->lock);
    }
}

static void xs_dump_writer_destroy(struct xs_dump_writer *writer)
{
    unsigned int i;

    if (!writer) return;
    WriteRelease64(&writer->close_deadline, GetTickCount64() + 5000);
    WaitForThreadpoolWorkCallbacks(writer->work, FALSE);
    CloseThreadpoolWork(writer->work);
    for (i = 0; i < ARRAY_SIZE(writer->idle); ++i)
        if (writer->idle[i].buf) ID3D12Resource_Release(writer->idle[i].buf);
    free(writer);
}

static bool xs_dump_enqueue(struct xs_cmd_queue *q, const struct xs_dump_job *job)
{
    struct xs_dump_writer *writer = q->dump_writer;
    bool start;

    if (!writer)
    {
        if (!(writer = calloc(1, sizeof(*writer)))) return false;
        if (!(writer->work = CreateThreadpoolWork(xs_dump_worker, writer, NULL)))
        {
            free(writer);
            return false;
        }
        q->dump_writer = writer;
    }
    AcquireSRWLockExclusive(&writer->lock);
    if (writer->pending == ARRAY_SIZE(writer->jobs))
    {
        ReleaseSRWLockExclusive(&writer->lock);
        return false;
    }
    start = !writer->pending;
    writer->jobs[(writer->head + writer->pending) % ARRAY_SIZE(writer->jobs)] = *job;
    ++writer->pending;
    WARN("DUMP_QUEUED f=%I64u\n", job->frame);
    ReleaseSRWLockExclusive(&writer->lock);
    if (start) SubmitThreadpoolWork(writer->work);
    return true;
}

/* A number with a leading '+' counts frames from the first frame of the 3D world (which starts at a different frame
 * in every run): XS_DUMP_TARGETS=+3,+60,1900. */
static bool xs_dump_frame_wanted(struct xs_cmd_queue *q, UINT64 frame)
{
    struct xs_device *dev = q->dev;
    static UINT64 frames[256], first_3d;
    static bool rel[ARRAY_SIZE(frames)];
    static int n = -1;
    int i;
    if (n < 0)
    {
        const char *e = XS_GETENV("XS_DUMP_TARGETS");
        n = 0;
        while (e && *e && n < ARRAY_SIZE(frames))
        {
            char *end;
            UINT64 v;
            rel[n] = (*e == '+');
            v = strtoull(rel[n] ? e + 1 : e, &end, 10);
            if (end == e || end == e + 1) break;
            frames[n++] = v;
            e = (*end == ',') ? end + 1 : end;
        }
    }
    if (!first_3d && dev->in_3d_world >= 2) first_3d = frame;
    for (i = 0; i < n; ++i)
        if (rel[i] ? (first_3d && frames[i] == frame - first_3d) : (frames[i] == frame)) return true;
    {
        /* XS_DUMP_TRIGGER=<Windows path> (debug, with XS_DUMP_TARGETS set): when the file appears, dump this frame
         * and the next one, and delete the file, to catch a state that is seen live. Looked for every frame: broken
         * frames come in runs of 6-8 frames (about one second). */
        static WCHAR trigger[MAX_PATH];
        static int have_trigger = -1;

        if (have_trigger < 0)
        {
            const char *e = XS_GETENV("XS_DUMP_TRIGGER");
            have_trigger = e && MultiByteToWideChar(CP_ACP, 0, e, -1, trigger, ARRAY_SIZE(trigger)) > 0;
        }
        if (q->dump_pair_end && frame == q->dump_pair_end) return true;
        if (!have_trigger || GetFileAttributesW(trigger) == INVALID_FILE_ATTRIBUTES) return false;
        /* Leave a new request on disk until both images fit. */
        if (q->dump_writer)
        {
            struct xs_dump_writer *writer = q->dump_writer;
            bool full;

            AcquireSRWLockShared(&writer->lock);
            full = writer->pending > ARRAY_SIZE(writer->jobs) - 2;
            ReleaseSRWLockShared(&writer->lock);
            if (full) return false;
        }
        if (DeleteFileW(trigger))
        {
            if (XS_GETENV("XS_CAPTURE_LAYER") && !q->capture_frame) q->capture_frame = frame;
            q->capture_notice = "CAPTURING";
            q->capture_notice_until = GetTickCount64() + 5000;
            WARN("DUMP_TRIGGER at frame %I64u\n", frame);
            q->dump_pair_end = frame + 1;
            return true;
        }
    }
    return false;
}

void xs_dump_note_target(struct xs_device *dev, struct xs_resource *res, char kind, bool selected)
{
    LONG i;
    /* A = indirect arguments, B = small buffers from the requested descriptor tables. */
    if (!dev || !res || (!dev->dump_collect && !(kind == 'P' && dev->capture_present)) || !res->host_res
            || (!selected && XS_GETENV("XS_DUMP_PASSES"))
            || (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && kind != 'A' && kind != 'B' && kind != 'I')) return;
    AcquireSRWLockExclusive(&dev->dump_set_lock);
    if (!dev->dump_collect && !(kind == 'P' && dev->capture_present))
    {
        ReleaseSRWLockExclusive(&dev->dump_set_lock);
        return;
    }
    for (i = 0; i < dev->dump_count; ++i) if (dev->dump_set[i] == res) break;
    if (i < dev->dump_count && (kind == 'I' || kind == 'H' || (kind == 'P' && XS_GETENV("XS_DUMP_COLOR_TAPS"))))
        dev->dump_kind[i] = kind;
    if (i == dev->dump_count && i < (LONG)ARRAY_SIZE(dev->dump_set))
    {
        IUnknown_AddRef((IUnknown *)res);
        dev->dump_set[i] = res;
        dev->dump_kind[i] = kind;
        dev->dump_seq[i] = (UINT32)InterlockedIncrement(&dev->dump_seq_next);
        dev->dump_count++;
    }
    ReleaseSRWLockExclusive(&dev->dump_set_lock);
}

static bool xs_dump_targets(struct xs_cmd_queue *q, bool *queued)
{
    struct xs_device *dev = q->dev;
    struct xs_dump_item *it;
    ID3D12CommandAllocator *alloc = NULL;
    ID3D12GraphicsCommandList *cl = NULL;
    ID3D12Fence *fence = NULL;
    const char *async = XS_GETENV("XS_CAPTURE_ASYNC");
    const char *region = XS_GETENV("XS_DUMP_RT_BOX");
    const char *present_region = XS_GETENV("XS_DUMP_PRESENT_BOX");
    bool color_taps = !!XS_GETENV("XS_DUMP_COLOR_TAPS");
    D3D12_BOX box = {0}, present_box = {0};
    LONG i, n = dev->dump_count, k = 0;
    bool player, reused = false;
    LONG64 buffer_ticks = 0;
    char trailing;

    if (n <= 0 || !q->host_queue) return false;
    player = n == 1 && dev->dump_kind[0] == 'P' && q->present_count <= q->dump_pair_end
            && XS_GETENV("XS_CAPTURE_PRESENT_ONLY") && !XS_GETENV("XS_CAPTURE_LAYER")
            && (!async || strcmp(async, "0"));
    if (present_region)
    {
        if (sscanf(present_region, "%u,%u,%u,%u%c", &present_box.left, &present_box.top,
                &present_box.right, &present_box.bottom, &trailing) != 4
                || present_box.right <= present_box.left || present_box.bottom <= present_box.top) return false;
        present_box.back = 1;
    }
    if (region)
    {
        if (sscanf(region, "%u,%u,%u,%u%c", &box.left, &box.top, &box.right, &box.bottom, &trailing) != 4
                || box.right <= box.left || box.bottom <= box.top)
            return false;
        box.back = 1;
    }
    if (!(it = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(*it)))) return false;
    if (FAILED(ID3D12Device2_CreateCommandAllocator(dev->host_dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&alloc))
            || FAILED(ID3D12Device2_CreateCommandList(dev->host_dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
            &IID_ID3D12GraphicsCommandList, (void **)&cl))
            || FAILED(ID3D12Device2_CreateFence(dev->host_dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence)))
        goto done;
    /* Queue all readbacks before a subsequent submission can clear or reuse the
     * targets. Release the submission lock before waiting for the GPU or writing files. */
    EnterCriticalSection(&dev->submit_lock);
    for (i = 0; i < n; ++i)
    {
        struct xs_resource *res = dev->dump_set[i];
        D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };
        D3D12_RESOURCE_DESC hd, bd;
        D3D12_TEXTURE_COPY_LOCATION dloc, sloc;
        D3D12_RESOURCE_BARRIER b;
        struct xs_dump_item *t = &it[k];
        UINT64 rowsize = 0;
        D3D12_BOX center;
        const D3D12_BOX *crop = dev->dump_kind[i] == 'P' && present_region ? &present_box : region ? &box : NULL;
        if (!res || !res->host_res) continue;
        hd = ID3D12Resource_GetDesc(res->host_res);
        if (hd.SampleDesc.Count > 1) continue;
        if (color_taps)
        {
            if (hd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || hd.DepthOrArraySize != 1
                    || hd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
                continue;
            switch (hd.Format)
            {
                case DXGI_FORMAT_R32G32B32A32_FLOAT:
                case DXGI_FORMAT_R16G16B16A16_FLOAT:
                case DXGI_FORMAT_R32G32_FLOAT:
                case DXGI_FORMAT_R10G10B10A2_UNORM:
                case DXGI_FORMAT_R11G11B10_FLOAT:
                case DXGI_FORMAT_R8G8B8A8_UNORM:
                case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                case DXGI_FORMAT_R16G16_FLOAT:
                case DXGI_FORMAT_R32_FLOAT:
                case DXGI_FORMAT_R16_FLOAT:
                case DXGI_FORMAT_R8_UNORM:
                case DXGI_FORMAT_B8G8R8A8_UNORM:
                    break;
                default: continue;
            }
            center.left = (hd.Width - min(hd.Width, 128)) / 2;
            center.top = (hd.Height - min(hd.Height, 80)) / 2;
            center.right = center.left + min(hd.Width, 128);
            center.bottom = center.top + min(hd.Height, 80);
            center.front = 0;
            center.back = 1;
            if (XS_GETENV("XS_DUMP_BLOOM_CHAIN") && (dev->dump_kind[i] == 'H'
                    || (hd.Width <= 1280 && hd.Height <= 720 && hd.Format == DXGI_FORMAT_R11G11B10_FLOAT)))
            {
                center.left = center.top = 0;
                center.right = hd.Width;
                center.bottom = hd.Height;
            }
            crop = &center;
        }
        if (XS_GETENV("XS_DUMP_MESH_IDS") && dev->dump_kind[i] != 'R' && crop != &present_box) continue;
        /* Crop color attachments in native target coordinates; leave depth/stencil and
         * block-compressed inputs out of this diagnostic. Only subresource zero is read. */
        if (crop)
        {
            if ((!color_taps && dev->dump_kind[i] != 'R' && crop != &present_box) || hd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
                    || (!color_taps && crop != &present_box && !(hd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
                    || (hd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
                    || crop->right > hd.Width || crop->bottom > hd.Height)
                continue;
            hd.Width = crop->right - crop->left;
            hd.Height = crop->bottom - crop->top;
            hd.MipLevels = hd.DepthOrArraySize = 1;
            hd.Alignment = 0;
        }
        if (res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            /* the title's buffer may be a slice of a pooled host buffer: host_va tells where */
            D3D12_GPU_VIRTUAL_ADDRESS base = ID3D12Resource_GetGPUVirtualAddress(res->host_res);
            UINT64 limit = 1ull << 20;
            const char *input_mb = XS_GETENV("XS_DUMP_INPUT_MB");
            t->buf_off = (res->host_va && base && res->host_va >= base) ? res->host_va - base : 0;
            if (dev->dump_kind[i] == 'I' && input_mb)
                limit = min(strtoull(input_mb, NULL, 0), 512ull) << 20;
            t->total = min(res->desc.Width, limit);
            if (t->buf_off + t->total > hd.Width) continue;
            t->is_buf = true;
        }
        else
            ID3D12Device2_GetCopyableFootprints(dev->host_dev, &hd, 0, 1, 0, &t->fp, &t->rows, &rowsize, &t->total);
        if (crop && t->total != ~(UINT64)0)
            t->total = (UINT64)t->fp.Footprint.RowPitch * t->rows;
        if (!t->total || t->total > (512ull << 20)) continue;
        memset(&bd, 0, sizeof(bd));
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = t->total;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (player)
        {
            buffer_ticks = xs_ft_now();
            t->reusable = !t->is_buf && !t->fp.Offset && t->fp.Footprint.Depth == 1
                    && t->fp.Footprint.RowPitch == rowsize && t->total == rowsize * t->rows
                    && t->total <= (64ull << 20);
            if (t->reusable) t->buf = xs_dump_take_buffer(q->dump_writer, t->total);
            reused = !!t->buf;
        }
        if (!t->buf && (FAILED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&t->buf)) || !t->buf)) continue;
        if (player) buffer_ticks = xs_ft_now() - buffer_ticks;
        t->res = res;
        t->kind = dev->dump_kind[i];
        t->seq = dev->dump_seq[i];
        t->st = res->current_state;
        t->va = res->xbox_va;
        if (t->is_buf)
        {
            /* buffers are read as they stand (no state change: the host does not need one to copy from a buffer) */
            ID3D12GraphicsCommandList_CopyBufferRegion(cl, t->buf, 0, res->host_res, t->buf_off, t->total);
            ++k;
            continue;
        }
        memset(&b, 0, sizeof(b));
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res->host_res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = t->st;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        if (t->st != D3D12_RESOURCE_STATE_COPY_SOURCE) ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
        memset(&dloc, 0, sizeof(dloc));
        memset(&sloc, 0, sizeof(sloc));
        dloc.pResource = t->buf;
        dloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dloc.PlacedFootprint = t->fp;
        sloc.pResource = res->host_res;
        sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        ID3D12GraphicsCommandList_CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, crop);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = t->st;
        if (t->st != D3D12_RESOURCE_STATE_COPY_SOURCE) ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
        ++k;
    }
    if (SUCCEEDED(ID3D12GraphicsCommandList_Close(cl)) && k)
    {
        ID3D12CommandList *one = (ID3D12CommandList *)cl;
        struct xs_dump_job job = {alloc, cl, fence, it, q->present_count, k, n,
                q->present_count == q->dump_pair_end};
        HRESULT hr;

        /* Keep the source allocation alive even if the title releases it
         * immediately after PresentX. The job owns all of the host objects. */
        for (i = 0; i < k; ++i) IUnknown_AddRef((IUnknown *)it[i].res);
        ID3D12CommandQueue_ExecuteCommandLists(q->host_queue, 1, &one);
        hr = ID3D12CommandQueue_Signal(q->host_queue, fence, 1);
        LeaveCriticalSection(&dev->submit_lock);
        if (FAILED(hr))
        {
            WARN("Failed to signal frame %I64u readback, hr %#lx.\n", job.frame, (long)hr);
            if (FAILED(ID3D12Device2_GetDeviceRemovedReason(dev->host_dev))) xs_dump_job_release(&job);
            return false;
        }
        if (player)
            WARN("DUMP_BUFFER f=%I64u bytes=%I64u reused=%u ticks=%I64d\n",
                    job.frame, it->total, reused, buffer_ticks);
        if (player && xs_dump_enqueue(q, &job))
        {
            *queued = true;
            return true;
        }
        return xs_dump_complete(&job, NULL);
    }
    LeaveCriticalSection(&dev->submit_lock);
done:
    for (i = 0; i < k; ++i) if (it[i].buf) ID3D12Resource_Release(it[i].buf);
    if (fence) ID3D12Fence_Release(fence);
    if (cl) ID3D12GraphicsCommandList_Release(cl);
    if (alloc) ID3D12CommandAllocator_Release(alloc);
    HeapFree(GetProcessHeap(), 0, it);
    return false;
}

/* ---- XS_PSO_OVERLAY=1 (debug) -----------------------------------------------------------------------------------
 * Pipeline compile progress drawn into the top-left corner of every presented image: ready/requested pipelines of
 * the screen, world, heavy and giant compile rings, the precompile rings, and the draws and dispatches the frame
 * dropped because their pipeline was not ready. The strip is copied into the swapchain buffer after the title's
 * image, so it never reaches the title's own resources; while it is on, XS_DIRECT_PRESENT is not used. Only 8-bit
 * RGBA/BGRA swapchains get the strip (white on black, so the channel order does not matter). */
#define XS_OVERLAY_SCALE  3
#define XS_OVERLAY_CHARS  84
#define XS_OVERLAY_WIDTH  1536   /* 4-byte pixels: a 6144-byte row is already 256-byte aligned */
#define XS_OVERLAY_HEIGHT 76
#define XS_OVERLAY_MARGIN 24
#define XS_OVERLAY_BAR_Y  58
#define XS_OVERLAY_BAR_H  12
#define XS_OVERLAY_LINGER_MS 5000

static bool xs_pso_overlay_enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *option = XS_GETENV("XS_PSO_OVERLAY");
        on = !option || strcmp(option, "0"); /* on unless XS_PSO_OVERLAY=0 (2026-12-07, user request) */
    }
    return on;
}

/* 5x7 glyphs, one byte per row, bit 4 = leftmost column */
static const char xs_overlay_charset[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ/:%-.";
static const BYTE xs_overlay_glyphs[][7] =
{
    {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}, {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}, {0x0e,0x11,0x01,0x02,0x04,0x08,0x1f},
    {0x1f,0x02,0x04,0x02,0x01,0x11,0x0e}, {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e},
    {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}, {0x1f,0x01,0x02,0x04,0x08,0x08,0x08}, {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e},
    {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}, {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e},
    {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, {0x1c,0x12,0x11,0x11,0x11,0x12,0x1c}, {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f},
    {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}, {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}, {0x11,0x11,0x11,0x1f,0x11,0x11,0x11},
    {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0c}, {0x11,0x12,0x14,0x18,0x14,0x12,0x11},
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1f}, {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, {0x11,0x11,0x19,0x15,0x13,0x11,0x11},
    {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}, {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d},
    {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}, {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, {0x1f,0x04,0x04,0x04,0x04,0x04,0x04},
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x11,0x11,0x11,0x11,0x11,0x0a,0x04}, {0x11,0x11,0x11,0x15,0x15,0x15,0x0a},
    {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11}, {0x11,0x11,0x11,0x0a,0x04,0x04,0x04}, {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f},
    {0x01,0x01,0x02,0x04,0x08,0x10,0x10}, {0x00,0x0c,0x0c,0x00,0x0c,0x0c,0x00}, {0x18,0x19,0x02,0x04,0x08,0x13,0x03},
    {0x00,0x00,0x00,0x1f,0x00,0x00,0x00}, {0x00,0x00,0x00,0x00,0x00,0x0c,0x0c},
};
C_ASSERT(ARRAY_SIZE(xs_overlay_glyphs) == sizeof(xs_overlay_charset) - 1);

/* One class on the bar. The track is the same hue, dimmed, and the bright part is how much of
 * that class is finished. Green keeps its channel under an RGBA/BGRA swap; the others stay
 * distinct from it and from each other either way. */
static void xs_overlay_segment(BYTE *pixels, UINT32 x0, UINT32 x1, LONG finished, LONG queued,
        BYTE r, BYTE g, BYTE b)
{
    const UINT32 pitch = XS_OVERLAY_WIDTH * 4;
    UINT32 x, y, fill, y0 = XS_OVERLAY_BAR_Y, y1 = XS_OVERLAY_BAR_Y + XS_OVERLAY_BAR_H;
    BYTE tr = r / 5, tg = g / 5, tb = b / 5;

    if (x1 > XS_OVERLAY_WIDTH) x1 = XS_OVERLAY_WIDTH;
    if (y1 > XS_OVERLAY_HEIGHT) y1 = XS_OVERLAY_HEIGHT;
    if (x0 >= x1) return;
    for (y = y0; y < y1; ++y)
        for (x = x0; x < x1; ++x)
        {
            BYTE *p = pixels + y * pitch + x * 4;
            p[0] = tr; p[1] = tg; p[2] = tb; p[3] = 0xff;
        }
    if (queued <= 0 || finished <= 0) return;
    if (finished > queued) finished = queued;
    fill = x0 + (UINT32)(((UINT64)(x1 - x0) * (UINT64)finished) / (UINT64)queued);
    if (fill <= x0) return;
    for (y = y0; y < y1; ++y)
        for (x = x0; x < fill; ++x)
        {
            BYTE *p = pixels + y * pitch + x * 4;
            p[0] = r; p[1] = g; p[2] = b; p[3] = 0xff;
        }
}

static void xs_overlay_clear(BYTE *pixels)
{
    const UINT32 pitch = XS_OVERLAY_WIDTH * 4;
    UINT32 x, y;

    for (y = 0; y < XS_OVERLAY_HEIGHT; ++y)
        for (x = 0; x < XS_OVERLAY_WIDTH; ++x)
        {
            BYTE *p = pixels + y * pitch + x * 4;
            p[0] = p[1] = p[2] = 0;
            p[3] = 0xff;
        }
}

static void xs_overlay_render_text(BYTE *pixels, UINT32 top, UINT32 scale, const char *text)
{
    const UINT32 pitch = XS_OVERLAY_WIDTH * 4;
    UINT32 i, row, col, y, limit;

    if (!scale) scale = 1;
    limit = (XS_OVERLAY_WIDTH - 12) / (6 * scale);
    for (i = 0; text[i] && i < limit; ++i)
    {
        const char *found = strchr(xs_overlay_charset, text[i]);
        const UINT32 left = 6 + i * 6 * scale;

        if (text[i] == ' ' || !found) continue;
        for (row = 0; row < 7; ++row)
            for (col = 0; col < 5; ++col)
            {
                if (!(xs_overlay_glyphs[found - xs_overlay_charset][row] & (0x10 >> col))) continue;
                for (y = 0; y < scale; ++y)
                    memset(pixels + (top + row * scale + y) * pitch
                            + (left + col * scale) * 4, 0xff, scale * 4);
            }
    }
}

/* Records the copy of the progress strip into bb, which must be in the COPY_DEST state. Called with sc_lock held,
 * after begin_present_copy_locked has waited for the slot's previous presentation, so its buffer is free. */
static void xs_pso_overlay_record_locked(struct xs_cmd_queue *q, UINT bb_idx, ID3D12Resource *bb,
        DXGI_FORMAT sc_fmt)
{
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1};
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    D3D12_RESOURCE_DESC desc = {0};
    D3D12_BOX box = {0, 0, 0, XS_OVERLAY_WIDTH, XS_OVERLAY_HEIGHT, 1};
    const volatile LONG *done = q->dev->precompile_done, *enq = q->dev->precompile_enq;
    char title[64], detail[160];
    LONG made = 0, total = 0, i;
    UINT32 seg, gap, x, nseg;
    ULONGLONG now;
    static ULONGLONG linger_until;
    static const BYTE seg_rgb[5][3] = {
        {255, 255, 255}, /* screen: small, urgent */
        {168, 168, 168}, /* world */
        {255, 72, 72},   /* heavy */
        {255, 196, 32},  /* giant */
        {48, 210, 64},   /* precompile, mesh and compute */
    };
    LONG seg_done[5], seg_enq[5];

    if (sc_fmt != DXGI_FORMAT_R8G8B8A8_UNORM && sc_fmt != DXGI_FORMAT_B8G8R8A8_UNORM) return;
    if (q->sc_width < XS_OVERLAY_MARGIN + XS_OVERLAY_WIDTH || q->sc_height < XS_OVERLAY_MARGIN + XS_OVERLAY_HEIGHT)
        return;
    if (!q->overlay_buffers[bb_idx])
    {
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = (UINT64)XS_OVERLAY_WIDTH * 4 * XS_OVERLAY_HEIGHT;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(ID3D12Device2_CreateCommittedResource(q->dev->host_dev, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&q->overlay_buffers[bb_idx])))
            return;
        if (FAILED(ID3D12Resource_Map(q->overlay_buffers[bb_idx], 0, NULL, (void **)&q->overlay_data[bb_idx])))
        {
            ID3D12Resource_Release(q->overlay_buffers[bb_idx]);
            q->overlay_buffers[bb_idx] = NULL;
            return;
        }
    }

    for (i = 0; i < 6; ++i)
    {
        made += done[i];
        total += enq[i];
    }
    now = GetTickCount64();
    /* Stay up after the queue drains so the finished small/heavy/giant counts can be read. */
    if (total > made || q->overlay_drops > 0)
        linger_until = now + XS_OVERLAY_LINGER_MS;
    else if (!linger_until || now >= linger_until)
        return;
    snprintf(title, sizeof(title), "COMPILING %ld/%ld", (long)made, (long)total);
    snprintf(detail, sizeof(detail),
            "SCR %ld/%ld WORLD %ld/%ld HEAVY %ld/%ld GIANT %ld/%ld PRE %ld/%ld DROP %ld",
            done[0], enq[0], done[1], enq[1], done[4], enq[4], done[5], enq[5],
            done[2] + done[3], enq[2] + enq[3], (long)q->overlay_drops);
    seg_done[0] = done[0]; seg_enq[0] = enq[0];
    seg_done[1] = done[1]; seg_enq[1] = enq[1];
    seg_done[2] = done[4]; seg_enq[2] = enq[4];
    seg_done[3] = done[5]; seg_enq[3] = enq[5];
    seg_done[4] = done[2] + done[3]; seg_enq[4] = enq[2] + enq[3];
    xs_overlay_clear(q->overlay_data[bb_idx]);
    xs_overlay_render_text(q->overlay_data[bb_idx], 4, XS_OVERLAY_SCALE, title);
    xs_overlay_render_text(q->overlay_data[bb_idx], 30, 2, detail);
    /* Five equal slots, same order as the line above: screen, world, heavy, giant, precompile.
     * Width is the class, not the count, so one giant is not a pixel beside thousands of screen shaders.
     * The bright fraction of a slot is how many of that class are finished. */
    nseg = 5;
    gap = 6;
    seg = (XS_OVERLAY_WIDTH - 16 - gap * (nseg - 1)) / nseg;
    x = 8;
    for (i = 0; i < (LONG)nseg; ++i)
    {
        xs_overlay_segment(q->overlay_data[bb_idx], x, x + seg, seg_done[i], seg_enq[i],
                seg_rgb[i][0], seg_rgb[i][1], seg_rgb[i][2]);
        x += seg + gap;
    }

    dst.pResource = bb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = q->overlay_buffers[bb_idx];
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format = sc_fmt;
    src.PlacedFootprint.Footprint.Width = XS_OVERLAY_WIDTH;
    src.PlacedFootprint.Footprint.Height = XS_OVERLAY_HEIGHT;
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = XS_OVERLAY_WIDTH * 4;
    ID3D12GraphicsCommandList_CopyTextureRegion(q->present_cl, &dst, XS_OVERLAY_MARGIN, XS_OVERLAY_MARGIN, 0, &src, &box);
}

/* Record into the reset present list: the title image src into backbuffer bb, the compile strip over it, and the
 * states back. Closes the list; false if it cannot be closed. */
static bool record_present_copy_locked(struct xs_cmd_queue *q, UINT bb_idx, ID3D12Resource *bb,
        struct xs_resource *src, DXGI_FORMAT sc_fmt, bool keepalive)
{
    D3D12_RESOURCE_STATES orig_src_state = src->current_state;
    D3D12_RESOURCE_BARRIER barriers[2];
    UINT nb = 0;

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
    if (src->desc.Width == q->sc_width && src->desc.Height == q->sc_height && src->desc.SampleDesc.Count <= 1)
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
    if (xs_pso_overlay_enabled()) xs_pso_overlay_record_locked(q, bb_idx, bb, sc_fmt);
    if (xs_hud_enabled()) xs_hud_record_locked(q, bb_idx, bb, sc_fmt, keepalive);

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
    if (!keepalive && xs_dlssg_is_active(q->dev))
        xs_dlssg_pre_present(q, q->present_cl, q->sc_width, q->sc_height, sc_fmt);
    return SUCCEEDED(ID3D12GraphicsCommandList_Close(q->present_cl));
}

/* A title thread is held inside a pipeline wait (xs_pso_wait_lasting) and nothing has been presented for a while:
 * show the last presented image again with a current compile strip, so the window stays live and the strip moves.
 * The present counter, frame statistics and title resources are untouched. */
void xs_device_present_keepalive(struct xs_device *dev)
{
    struct xs_present_slot *slot, *last = NULL;
    struct xs_cmd_queue *q;
    struct xs_resource *src;
    UINT i, bb_idx;

    if (!dev || (!xs_pso_overlay_enabled() && !xs_hud_enabled())) return;
    AcquireSRWLockShared(&dev->dump_present_lock);
    q = dev->present_queue;
    if (q)
    {
        /* xs_cq_Release clears present_queue under this lock after the count reached zero: take a reference only
         * from a live count */
        LONG refs;
        do
        {
            if ((refs = q->hdr.m_RefCount) <= 0) break;
        } while (InterlockedCompareExchange(&q->hdr.m_RefCount, refs + 1, refs) != refs);
        if (refs <= 0) q = NULL;
    }
    ReleaseSRWLockShared(&dev->dump_present_lock);
    if (!q) return;

    EnterCriticalSection(&q->sc_lock);
    if (!q->swapchain) goto done;
    for (i = 0; i < ARRAY_SIZE(q->present_slots); ++i)
        if (q->present_slots[i].source && (!last || q->present_slots[i].fence_value > last->fence_value))
            last = &q->present_slots[i];
    if (!last) goto done;
    src = last->source;
    IUnknown_AddRef((IUnknown *)src);
    bb_idx = IDXGISwapChain3_GetCurrentBackBufferIndex(q->swapchain);
    if (bb_idx < ARRAY_SIZE(q->present_slots))
    {
        slot = &q->present_slots[bb_idx];
        if ((slot->buffer || SUCCEEDED(IDXGISwapChain3_GetBuffer(q->swapchain, bb_idx,
                &IID_ID3D12Resource, (void **)&slot->buffer)))
                && begin_present_copy_locked(q, slot)
                && record_present_copy_locked(q, bb_idx, slot->buffer, src, q->sc_format, true))
        {
            ID3D12CommandList *cl_ptr = (ID3D12CommandList *)q->present_cl;

            ID3D12CommandQueue_ExecuteCommandLists(xs_dlssg_queue_for_present(q), 1, &cl_ptr);
            IDXGISwapChain3_Present(q->swapchain, 0, 0);
            mark_present_source_locked(q, slot, src);
        }
    }
    IUnknown_Release((IUnknown *)src);
done:
    LeaveCriticalSection(&q->sc_lock);
    xs_cq_Release(q);
}

/* Limit frames in flight on the host queue so a brief GPU slip cannot stack two full frames
 * simultaneously and trigger overlapping-frame upload/GPU hazards.
 * Default 1: wait for F - 1 after presenting F (0.0ms when CPU wall > GPU time; preserves full
 * 1-frame CPU/GPU pipelining). Set XS_MAX_INFLIGHT=0 to disable. */
static UINT xs_max_inflight(void)
{
    static int val = -1;
    if (val < 0)
    {
        const char *e = XS_GETENV("XS_MAX_INFLIGHT");
        val = e ? atoi(e) : 1;
        if (val < 0) val = 0;
    }
    return (UINT)val;
}

static void xs_cq_exec_present_from_sched(struct xs_cmd_queue *q, struct xs_held *h)
{
    struct xs_resource *src = h->present_src;
    UINT bb_idx;
    struct xs_present_slot *slot;
    ID3D12Resource *bb;

    if (q->dev->async_compute_host_queue && q->dev->cmp_sync_fence && q->dev->cmp_sync.submitted && q->host_queue)
        ID3D12CommandQueue_Wait(q->host_queue, q->dev->cmp_sync_fence, q->dev->cmp_sync.submitted);

    EnterCriticalSection(&q->sc_lock);
    if (q->swapchain && src && src->host_res && q->sc_width == h->present_w
            && q->sc_height == h->present_h && q->sc_format == h->present_fmt)
    {
        bb_idx = IDXGISwapChain3_GetCurrentBackBufferIndex(q->swapchain);
        if (bb_idx < ARRAY_SIZE(q->present_slots))
        {
            slot = &q->present_slots[bb_idx];
            if (slot->buffer || SUCCEEDED(IDXGISwapChain3_GetBuffer(q->swapchain, bb_idx,
                    &IID_ID3D12Resource, (void **)&slot->buffer)))
            {
                bb = slot->buffer;
                if (begin_present_copy_locked(q, slot)
                        && record_present_copy_locked(q, bb_idx, bb, src, h->present_fmt, false))
                {
                    ID3D12CommandList *cl_ptr = (ID3D12CommandList *)q->present_cl;
                    LONG64 swap_t0;

                    ID3D12CommandQueue_ExecuteCommandLists(xs_dlssg_queue_for_present(q), 1, &cl_ptr);
                    swap_t0 = xs_ft_now();
                    IDXGISwapChain3_Present(q->swapchain, h->present_sync, 0);
                    mark_present_source_locked(q, slot, src);
                    xs_ft_add(XS_FT_PRESENT_SWAP, swap_t0);
                    AcquireSRWLockExclusive(&q->dev->dump_present_lock);
                    q->dev->present_queue = q;
                    ReleaseSRWLockExclusive(&q->dev->dump_present_lock);
                }
            }
        }
    }
    LeaveCriticalSection(&q->sc_lock);
    __atomic_store_n(&q->present_done_seq, h->present_seq, __ATOMIC_RELEASE);
    if (q->present_done_event) SetEvent(q->present_done_event);
}

static bool xs_async_present_enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *e = XS_GETENV("XS_ASYNC_PRESENT");
        on = (xs_waits_enabled() && (!e || strcmp(e, "0"))) ? 1 : 0;
    }
    return on != 0;
}

static void xs_cq_wait_async_present(struct xs_cmd_queue *q, LONG64 target_seq)
{
    LONG64 ft0 = xs_ft_now();
    bool waited = false;

    while (__atomic_load_n(&q->present_done_seq, __ATOMIC_ACQUIRE) < target_seq)
    {
        waited = true;
        if (q->present_done_event)
            WaitForSingleObject(q->present_done_event, 50);
        else
            Sleep(1);
    }
    if (waited) xs_ft_add(XS_FT_PRESENT_PUMP, ft0);
}

/* Keep the synchronous PresentX sections on the queue timestamp clock.
 * Emit one record after releasing both locks. An absent section stays zero. */
struct xs_present_timing
{
    LONG64 pump_start, acquired, pump_end;
    LONG64 swap_start, swap_end;
    LONG64 limit_start, limit_end;
};

static HRESULT xs_cq_present_inner(struct xs_cmd_queue *q, UINT plane_count,
        const D3D12XBOX_PRESENT_PLANE_PARAMETERS *planes, const D3D12XBOX_PRESENT_PARAMETERS *params,
        struct xs_present_timing *timing)
{
    struct xs_resource *src = NULL;
    struct xs_present_slot *slot;
    HRESULT (WINAPI *present_source)(IDXGISwapChain3 *, UINT, ID3D12Resource *, D3D12_RESOURCE_STATES);
    const char *sync_option, *direct_option;
    HWND hwnd;
    UINT32 w, h;
    DXGI_FORMAT sc_fmt;
    UINT bb_idx;
    ID3D12Resource *bb;
    UINT sync_interval;
    UINT64 presented_val = 0;
    bool direct_present, can_async = false;
    HRESULT hr = S_OK;

    q->present_count++;
    if (q->dev) xs_diag_dump(q->dev);
    if (q->dev)
    {
        q->dev->dbg_present_count = q->present_count;
        if (q->present_count == 760) xs_desc_audit_heap_usage(q->dev);
        q->overlay_drops = xs_device_on_frame_present(q->dev);
        if (xs_up_prof_enabled() && q->dev->in_3d_world >= 2)
        {
            LARGE_INTEGER fq;
            double s;
            LONG64 sw = __atomic_exchange_n(&g_up_prof.sync_w, 0, __ATOMIC_RELAXED);
            LONG64 sg = __atomic_exchange_n(&g_up_prof.stage_gpu, 0, __ATOMIC_RELAXED);
            LONG64 sb = __atomic_exchange_n(&g_up_prof.stride_buf, 0, __ATOMIC_RELAXED);
            LONG64 rc = __atomic_exchange_n(&g_up_prof.raw_col, 0, __ATOMIC_RELAXED);
            LONG64 tu = __atomic_exchange_n(&g_up_prof.tex_up, 0, __ATOMIC_RELAXED);
            LONG64 cc = __atomic_exchange_n(&g_up_prof.cl_close, 0, __ATOMIC_RELAXED);
            LONG64 cl = __atomic_exchange_n(&g_up_prof.clears, 0, __ATOMIC_RELAXED);
            LONG64 sc = __atomic_exchange_n(&g_up_prof.sync_cnt, 0, __ATOMIC_RELAXED);
            LONG64 nc = __atomic_exchange_n(&g_up_prof.nosync_cnt, 0, __ATOMIC_RELAXED);
            QueryPerformanceFrequency(&fq);
            s = fq.QuadPart ? 1000.0 / (double)fq.QuadPart : 0.0;
            WARN("UP_PROF f=%I64u sync_w=%.1f(%I64d) stage_gpu=%.1f stride=%.1f raw_col=%.1f tex=%.1f close=%.1f clears=%.1f nosync=%I64d\n",
                    q->present_count, (double)sw * s, sc, (double)sg * s, (double)sb * s,
                    (double)rc * s, (double)tu * s, (double)cc * s, (double)cl * s, nc);
        }
    }

    if (plane_count && planes && planes[0].ResourceCount && planes[0].ppResources)
        src = planes[0].ppResources[0];
    if (src && src->host_res && q->dev && q->dev->sched_thread && xs_async_present_enabled()
            && !xs_dlssg_is_active(q->dev) && !q->dev->dump_collect
            && !XS_GETENV("XS_DUMP_TARGETS") && !XS_GETENV("XS_DUMP_FRAME"))
    {
        w = (UINT32)(src->desc.Width ? src->desc.Width : 1280);
        h = src->desc.Height ? src->desc.Height : 720;
        sc_fmt = pick_swapchain_format(src->desc.Format);
        direct_option = XS_GETENV("XS_DIRECT_PRESENT");
        direct_present = (!direct_option || strcmp(direct_option, "0")) && sc_fmt == DXGI_FORMAT_R8G8B8A8_UNORM
                && !xs_pso_overlay_enabled() && !xs_hud_enabled();
        if (!direct_present && q->swapchain && q->sc_width == w && q->sc_height == h && q->sc_format == sc_fmt)
            can_async = true;
    }

    if (q->dev->diag_ptr && !(q->present_count % 30) && xs_rt_stats())
    {
        volatile UINT32 *stats = q->dev->diag_ptr + 1;
        WARN("RT_GPU f=%I64u view=%u root=%u narrow=%u wide=%u mapped=%u query=%u hit=%u filtered=%u leaf=%u resumed=%u invalid=%u\n",
                q->present_count, stats[0], stats[1], stats[2], stats[3], stats[4], stats[5], stats[6], stats[7],
                stats[8], stats[9], stats[10]);
    }
    if (can_async)
    {
        struct xs_held *ph;
        LONG64 seq;
        UINT max_inflight = xs_max_inflight();
        UINT64 pfv;

        sync_option = XS_GETENV("XS_PRESENT_SYNC");
        sync_interval = sync_option ? atoi(sync_option) : 1;
        if (q->dev->in_3d_world || (q->present_count % 100ull) == 0ull)
            WARN("PRESENT_HB f=%I64u in3d=%ld (%ux%u fmt=%u)\n",
                    q->present_count, (long)q->dev->in_3d_world, w, h, (UINT)src->desc.Format);
        if ((q->present_count % 50ull) == 0ull) xs_dbg_alloc_dump();

        if (!q->present_done_event)
            q->present_done_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        /* Keep at most 1 queued present ahead of 034c so Frame N+1 recording overlaps
         * Frame N's tail uploads + swapchain present without reusing swapchain RTs early. */
        if (q->present_enq_seq > 0)
            xs_cq_wait_async_present(q, q->present_enq_seq);
        pfv = __atomic_load_n(&q->present_fence_val, __ATOMIC_ACQUIRE);
        if (max_inflight && pfv > max_inflight)
            wait_queue_fence(q->present_fence, pfv - max_inflight);

        ph = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*ph));
        if (ph)
        {
            LONG qi, nq;
            struct xs_held *it;

            seq = ++q->present_enq_seq;
            ph->kind = XS_HELD_PRESENT;
            ph->present_src = src;
            IUnknown_AddRef((IUnknown *)src);
            ph->present_w = w;
            ph->present_h = h;
            ph->present_fmt = sc_fmt;
            ph->present_sync = sync_interval;
            ph->present_seq = seq;

            EnterCriticalSection(&q->dev->sched_lock);
            xs_cq_held_append(q, ph);
            InterlockedIncrement(&q->held_present_count);
            nq = q->dev->epoch_queue_count < (LONG)ARRAY_SIZE(q->dev->epoch_queues)
                    ? q->dev->epoch_queue_count : (LONG)ARRAY_SIZE(q->dev->epoch_queues);
            for (qi = 0; qi < nq; ++qi)
                if (q->dev->epoch_queues[qi])
                    for (it = q->dev->epoch_queues[qi]->held_head; it && it->enq_seq <= ph->enq_seq; it = it->next)
                        if (it->kind == XS_HELD_PART) it->deferred = false;
            LeaveCriticalSection(&q->dev->sched_lock);
            SetEvent(q->dev->sched_event);

            /* Run housekeeping AFTER waking 034c so 034c pumps tail uploads in parallel! */
            xs_device_sweep_host_copies(q->dev);
            xs_device_drain_texture_events(q->dev);
            xs_device_drain_retired_resources(q->dev, false);
            return S_OK;
        }
    }

    if (q->present_enq_seq > 0)
        xs_cq_wait_async_present(q, q->present_enq_seq);

    if (q->dev && ReadAcquire(&q->dev->sched_held))
    {
        LONG64 pump_t0 = xs_ft_now();

        /* the frame is over: flush deferred lists on all queues and drain this queue in ONE shared sync */
        InterlockedIncrement(&q->dev->present_waiting);
        EnterCriticalSection(&q->dev->submit_lock);
        if (timing) timing->acquired = xs_ft_now();
        InterlockedDecrement(&q->dev->present_waiting);
        xs_sched_pump(q->dev, 0, q, xs_coalesce_ms() != 0);
        if (q->dev->async_compute_host_queue && q->dev->cmp_sync_fence && q->dev->cmp_sync.submitted && q->host_queue)
            ID3D12CommandQueue_Wait(q->host_queue, q->dev->cmp_sync_fence, q->dev->cmp_sync.submitted);
        LeaveCriticalSection(&q->dev->submit_lock);
        if (timing)
        {
            timing->pump_start = pump_t0;
            timing->pump_end = xs_ft_now();
        }
        xs_ft_add(XS_FT_PRESENT_PUMP, pump_t0);
    }
    if (q->dev && (q->dev->dump_collect || XS_GETENV("XS_DUMP_TARGETS")))
    {
        AcquireSRWLockExclusive(&q->dev->dump_present_lock);
        if (q->dump_writer && q->present_count > q->dump_pair_end && ReadAcquire(&q->dump_writer->result))
        {
            LONG result = InterlockedExchange(&q->dump_writer->result, 0);

            q->capture_notice = result > 0 ? "FRAME SAVED" : "FRAME FAILED";
            q->capture_notice_until = GetTickCount64() + 5000;
        }
        if (q->dev->dump_owner == q)
        {
            bool queued = false;

            if (plane_count && planes && planes[0].ResourceCount && planes[0].ppResources)
                xs_dump_note_target(q->dev, planes[0].ppResources[0], 'P', true);
            xs_dump_end_collection(q->dev);
            if (!xs_dump_targets(q, &queued))
            {
                q->capture_notice = "FRAME FAILED";
                q->capture_notice_until = GetTickCount64() + 5000;
            }
            else if (!queued && !XS_GETENV("XS_CAPTURE_LAYER") && XS_GETENV("XS_CAPTURE_PRESENT_ONLY"))
            {
                q->capture_notice = "FRAME SAVED";
                q->capture_notice_until = GetTickCount64() + 5000;
            }
            xs_dump_release_targets(q->dev);
        }
        if (!q->dev->dump_owner && xs_dump_frame_wanted(q, q->present_count + 1))
        {
            q->dev->dump_owner = q;
            AcquireSRWLockExclusive(&q->dev->dump_set_lock);
            /* The target debugger disables batching and residency sweeps.
             * A player capture needs the ordinary execution paths intact. */
            if (XS_GETENV("XS_CAPTURE_PRESENT_ONLY"))
            {
                InterlockedExchange(&q->dev->capture_bytes, 0);
                InterlockedExchange(&q->dev->capture_copies, 0);
                q->dev->capture_present = 1;
            }
            else q->dev->dump_collect = 1;
            ReleaseSRWLockExclusive(&q->dev->dump_set_lock);
        }
        ReleaseSRWLockExclusive(&q->dev->dump_present_lock);
    }
    xs_device_sweep_host_copies(q->dev);
    xs_device_drain_texture_events(q->dev);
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

    direct_option = XS_GETENV("XS_DIRECT_PRESENT");
    direct_present = (!direct_option || strcmp(direct_option, "0")) && sc_fmt == DXGI_FORMAT_R8G8B8A8_UNORM
            && !xs_pso_overlay_enabled() && !xs_hud_enabled() && !xs_dlssg_is_active(q->dev);

    EnterCriticalSection(&q->sc_lock);
    if (!ensure_present_resources_locked(q, hwnd, w, h, sc_fmt, direct_present))
    {
        LeaveCriticalSection(&q->sc_lock);
        return S_OK;
    }

    bb_idx = IDXGISwapChain3_GetCurrentBackBufferIndex(q->swapchain);
    if (bb_idx >= ARRAY_SIZE(q->present_slots))
    {
        LeaveCriticalSection(&q->sc_lock);
        return S_OK;
    }
    slot = &q->present_slots[bb_idx];
    sync_option = XS_GETENV("XS_PRESENT_SYNC");
    /* A generated frame and its source must both reach the compositor.
     * Immediate/mailbox can replace the first before the next refresh. */
    sync_interval = sync_option ? atoi(sync_option) : 1;

    if (direct_present && plane_count == 1 && planes[0].ResourceCount == 1
            && (present_source = (void *)GetProcAddress(GetModuleHandleW(L"dxgi.dll"), "WineDXGIPresentSource")))
    {
        if (!wait_queue_fence(q->present_fence, slot->fence_value)) goto done;
        if (SUCCEEDED(hr = present_source(q->swapchain, sync_interval, src->host_res, src->current_state)))
        {
            mark_present_source_locked(q, slot, src);
            presented_val = slot->fence_value;
            TRACE("Presented source directly for frame %I64u.\n", q->present_count);
            goto done;
        }
    }

    if (!slot->buffer && FAILED(hr = IDXGISwapChain3_GetBuffer(q->swapchain, bb_idx,
            &IID_ID3D12Resource, (void **)&slot->buffer))) goto done;
    bb = slot->buffer;
    if (begin_present_copy_locked(q, slot) && record_present_copy_locked(q, bb_idx, bb, src, sc_fmt, false))
    {
        ID3D12CommandList *cl_ptr = (ID3D12CommandList *)q->present_cl;
        LONG64 swap_t0;

        if (XS_GETENV("XS_DUMP_FRAME") && q->present_count >= 795 && q->present_count <= 820)
            WARN("PRESENTX f=%I64u planes=%u rcnt=%u src=%p state=%#x bb=%u %ux%u fmt=%u\n",
                    q->present_count, plane_count, planes[0].ResourceCount, src,
                    (UINT)src->current_state, bb_idx, w, h, (UINT)src->desc.Format);
        ID3D12CommandQueue_ExecuteCommandLists(xs_dlssg_queue_for_present(q), 1, &cl_ptr);
        swap_t0 = xs_ft_now();
        xs_dlssg_before_swapchain_present(q);
        hr = IDXGISwapChain3_Present(q->swapchain, sync_interval, 0);
        mark_present_source_locked(q, slot, src);
        xs_dlssg_post_present(q);
        if (timing)
        {
            timing->swap_start = swap_t0;
            timing->swap_end = xs_ft_now();
        }
        xs_ft_add(XS_FT_PRESENT_SWAP, swap_t0);
        presented_val = slot->fence_value;
        AcquireSRWLockExclusive(&q->dev->dump_present_lock);
        q->dev->present_queue = q;
        ReleaseSRWLockExclusive(&q->dev->dump_present_lock);
    }
done:
    if (presented_val)
    {
        UINT max_inflight = xs_max_inflight();
        if (max_inflight && presented_val > max_inflight)
        {
            if (timing) timing->limit_start = xs_ft_now();
            wait_queue_fence(q->present_fence, presented_val - max_inflight);
            if (timing) timing->limit_end = xs_ft_now();
        }
    }
    LeaveCriticalSection(&q->sc_lock);

    if (q->present_count <= 5 || (q->present_count % 120) == 0)
        TRACE("PresentX frame=%I64u src=%p (%ux%u fmt=%u state=%#x) -> IDXGISwapChain3::Present hr=%#x\n",
                q->present_count, src, w, h, sc_fmt, src->current_state, (unsigned)hr);
    return S_OK;
}

static HRESULT WINAPI xs_cq_PresentX(struct xs_cmd_queue *q, UINT plane_count,
        const D3D12XBOX_PRESENT_PLANE_PARAMETERS *planes, const D3D12XBOX_PRESENT_PARAMETERS *params)
{
    LONG64 ft0 = xs_ft_now();
    struct xs_present_timing timing = {0};
    bool trace = xs_upload_intervals_enabled();
    HRESULT hr;

    if (q->dev && q->dev->host_dev && FAILED(ID3D12Device2_GetDeviceRemovedReason(q->dev->host_dev)))
    {
        xs_device_poison_fences_on_removal(q->dev);
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    hr = xs_cq_present_inner(q, plane_count, planes, params, trace ? &timing : NULL);
    if (q->dev && q->dev->host_dev && FAILED(ID3D12Device2_GetDeviceRemovedReason(q->dev->host_dev)))
    {
        xs_device_poison_fences_on_removal(q->dev);
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (q->dev) xs_desc_publish_pending_textures(q->dev);
    xs_ft_add(XS_FT_PRESENT, ft0);
    if (trace)
        WARN("PRESENT_QPC f=%I64u begin=%I64d pump=%I64d,%I64d,%I64d swap=%I64d,%I64d limit=%I64d,%I64d end=%I64d\n",
                q->present_count, ft0, timing.pump_start, timing.acquired, timing.pump_end,
                timing.swap_start, timing.swap_end, timing.limit_start, timing.limit_end, xs_ft_now());
    xs_frame_stat(q);
    if (q->dev)
    {
        xs_stage_late_frame(q->dev, q->present_count);
        if (xs_drawsig_enabled()) xs_drawsig_present(q->dev, q->present_count);
        if (xs_eiprobe_enabled()) xs_eiprobe_present(q);
    }
    if (q->dev && q->dev->in_3d_world >= 2 && (q->present_count % 100) == 0)
    {
        LONG held = __atomic_load_n(&q->dev->pending_tex_held_stat, __ATOMIC_RELAXED);
        LONG pub = __atomic_load_n(&q->dev->pending_tex_pub_stat, __ATOMIC_RELAXED);
        LONG cur = __atomic_load_n(&q->dev->pending_tex_total, __ATOMIC_RELAXED);
        LONG stale = __atomic_load_n(&q->dev->stale_gen_stat, __ATOMIC_RELAXED);
        LONG ovf = __atomic_load_n(&q->dev->raw_dirty_overflow_stat, __ATOMIC_RELAXED);
        UINT64 idle, hits;
        UINT slabs, peak, available;

        AcquireSRWLockShared(&q->dev->indirect_upload_lock);
        slabs = q->dev->indirect_upload_slab_count;
        peak = q->dev->indirect_upload_slab_peak;
        available = q->dev->indirect_upload_free_count;
        idle = q->dev->indirect_upload_large_bytes;
        hits = q->dev->indirect_upload_large_hits;
        ReleaseSRWLockShared(&q->dev->indirect_upload_lock);
        WARN("UPLOAD_SLAB f=%I64u slabs=%u peak=%u available_pages=%u\n",
                q->present_count, slabs, peak, available);
        WARN("UPLOAD_LARGE f=%I64u allocated=%I64u freed=%I64u idle=%I64u hits=%I64u\n",
                q->present_count, __atomic_load_n(&q->dev->indirect_upload_large_allocated, __ATOMIC_RELAXED),
                __atomic_load_n(&q->dev->indirect_upload_large_freed, __ATOMIC_RELAXED), idle, hits);
        WARN("DESC_DIAG f=%I64u stale_gen=%ld raw_ovf=%ld tex_hold=%ld/%ld/%ld revoked=%ld unmapped=%ld\n",
                q->present_count, (long)stale, (long)ovf, (long)held, (long)pub, (long)cur,
                (long)ReadAcquire(&q->dev->retired_texture_slots), (long)ReadAcquire(&q->dev->retired_texture_unmapped));
    }
    if (xs_draw_prof_enabled() && q->dev->in_3d_world >= 2 && (q->present_count % 15) == 0)
    {
        LARGE_INTEGER fq;
        double inv;
        LONG64 dt[16];
        LONG dc[16];
        int di;
        QueryPerformanceFrequency(&fq);
        inv = 1000.0 / (double)fq.QuadPart;
        for (di = 0; di < 16; ++di)
        {
            dt[di] = __atomic_exchange_n(&xs_dp_ticks[di], 0, __ATOMIC_RELAXED);
            dc[di] = __atomic_exchange_n(&xs_dp_calls[di], 0, __ATOMIC_RELAXED);
        }
        WARN("DRAW_PROF f=%I64u (15f avg/f): sync_tbl=%.1f(%ld) dlock_wait=%.1f(%ld) dlock_hold=%.1f pend_flush=%.1f(%ld) note_pg=%.1f | reuse mask=%ld range=%ld memo=%ld | miss mask=%ld range=%ld | glob=%ld srv=%ld uav=%ld cpy=%ld pglob=%ld notc=%ld\n",
                q->present_count,
                (double)dt[0]*inv/15.0, (long)(dc[0]/15),
                (double)dt[1]*inv/15.0, (long)(dc[1]/15),
                (double)dt[2]*inv/15.0,
                (double)dt[3]*inv/15.0, (long)(dc[3]/15),
                (double)dt[4]*inv/15.0,
                (long)(dc[5]/15), (long)(dc[6]/15), (long)(dc[7]/15),
                (long)(dc[8]/15), (long)(dc[9]/15),
                (long)(dc[10]/15), (long)(dc[11]/15), (long)(dc[12]/15),
                (long)(dc[13]/15), (long)(dc[14]/15), (long)(dc[15]/15));
    }
    {
        /* Debug aids for frame-capture tools (off by default):
         * XS_POKE=<rva>:<byte>[,...]  write bytes into the title image once at the first present, e.g. to set the
         *     title's hang-watchdog quit flag so that a long pause does not make it kill itself;
         * XS_PRESENT_PAUSE_MS=<ms>    after every present in the 3D world, hold the presenting thread, so that a
         *     capture tool can finish writing a captured frame before the next present reaches it. */
        static int s_pause = -1, s_npoke = -1;
        static ULONG_PTR s_poke_rva[8];
        static BYTE s_poke_val[8];
        BYTE *base = (BYTE *)GetModuleHandleW(NULL);
        int k;
        if (s_npoke < 0)
        {
            const char *e = XS_GETENV("XS_POKE");
            s_npoke = 0;
            while (e && *e && base && s_npoke < 8)
            {
                char *end;
                ULONG_PTR rva = (ULONG_PTR)strtoull(e, &end, 16);
                DWORD old;
                if (end == e || *end != ':') break;
                e = end + 1;
                s_poke_rva[s_npoke] = rva;
                s_poke_val[s_npoke] = (BYTE)strtoul(e, &end, 16);
                if (VirtualProtect(base + rva, 1, PAGE_READWRITE, &old))
                {
                    WARN("XS_POKE image+%#Ix = %#x (written at every present)\n", rva, s_poke_val[s_npoke]);
                    s_npoke++;
                }
                e = (*end == ',') ? end + 1 : end;
            }
        }
        for (k = 0; k < s_npoke && base; ++k)
            base[s_poke_rva[k]] = s_poke_val[k];
        if (s_pause < 0) { const char *e = XS_GETENV("XS_PRESENT_PAUSE_MS"); s_pause = e ? atoi(e) : 0; }
        if (s_pause > 0 && q->dev && q->dev->in_3d_world >= 2)
        {
            /* XS_PRESENT_PAUSE_FROM=<frame>: only pause from this present on;
             * XS_PRESENT_PAUSE_AFTER_3D=<n>: only pause from the n-th present of the 3D world on */
            static int s_from = -1, s_after3d = -1;
            static UINT64 s_first3d;
            if (s_from < 0) { const char *e = XS_GETENV("XS_PRESENT_PAUSE_FROM"); s_from = e ? atoi(e) : 0; }
            if (s_after3d < 0) { const char *e = XS_GETENV("XS_PRESENT_PAUSE_AFTER_3D"); s_after3d = e ? atoi(e) : 0; }
            if (!s_first3d) s_first3d = q->present_count;
            if (q->present_count >= (UINT64)s_from && q->present_count - s_first3d >= (UINT64)s_after3d)
            {
                WARN("XS_PRESENT_PAUSE f=%I64u for %d ms\n", q->present_count, s_pause);
                Sleep((DWORD)s_pause);
            }
        }
    }
    return hr;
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
    if (dev->sparse) host_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    else if ((UINT)host_desc.Type >= 4) host_desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (host_desc.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE && xs_single_queue_mode())
        host_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    host_desc.Flags &= D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    host_desc.NodeMask = 0;

    if (xs_single_queue_mode() && host_desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
    {
        const char *mode = XS_GETENV("XS_ASYNC_COMPUTE_Q");
        bool want_async_cmp = desc->Type == D3D12_COMMAND_LIST_TYPE_COMPUTE
                && (!mode || strcmp(mode, "0")) && xs_waits_enabled();
        hr = S_OK;
        EnterCriticalSection(&dev->sched_lock);
        if (want_async_cmp)
        {
            if (!dev->async_compute_host_queue)
            {
                HRESULT (CDECL *create_async_q)(ID3D12Device *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
                bool paired = mode && !strcmp(mode, "paired");

                /* The bundled backend puts ordinary DIRECT queues on the
                 * primary VkQueue. Preserve separate logical queues, wait
                 * streams and completion fences even on a single engine. */
                if (paired)
                    hr = ID3D12Device2_CreateCommandQueue(dev->host_dev, &host_desc, &IID_ID3D12CommandQueue,
                            (void **)&dev->async_compute_host_queue);
                else
                {
                    HMODULE w3d = GetModuleHandleW(L"wined3d.dll");

                    create_async_q = w3d ? (void *)GetProcAddress(w3d, "vkd3d_create_async_direct_queue") : NULL;
                    if (create_async_q)
                        hr = create_async_q(dev->host_dev0, &host_desc, &IID_ID3D12CommandQueue,
                                (void **)&dev->async_compute_host_queue);
                }
                if (SUCCEEDED(hr) && dev->async_compute_host_queue)
                {
                    if (!dev->gfx_sync_fence)
                        ID3D12Device2_CreateFence(dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                                &IID_ID3D12Fence, (void **)&dev->gfx_sync_fence);
                    if (!dev->cmp_sync_fence)
                        ID3D12Device2_CreateFence(dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                                &IID_ID3D12Fence, (void **)&dev->cmp_sync_fence);
                    if (!dev->gfx_sync_fence || !dev->cmp_sync_fence)
                    {
                        WARN("No cross-queue fences, using the shared graphics queue.\n");
                        ID3D12CommandQueue_Release(dev->async_compute_host_queue);
                        dev->async_compute_host_queue = NULL;
                    }
                    else
                        WARN("ASYNC_COMPUTE_Q enabled: compute uses a separate DIRECT queue (%s)\n",
                                paired ? "paired on primary VkQueue" : "second VkQueue when available");
                }
            }
            if (SUCCEEDED(hr) && dev->async_compute_host_queue)
            {
                q->host_queue = dev->async_compute_host_queue;
                ID3D12CommandQueue_AddRef(q->host_queue);
                q->shares_host_queue = true;
                q->is_async_compute_host = true;
            }
        }
        if (!q->host_queue)
        {
            if (!dev->shared_host_queue)
            {
                if (xs_dlssg_is_active(dev))
                    hr = xs_dlssg_create_shared_queue(dev, &host_desc, &dev->shared_host_queue);
                else
                    hr = ID3D12Device2_CreateCommandQueue(dev->host_dev, &host_desc, &IID_ID3D12CommandQueue,
                            (void **)&dev->shared_host_queue);
            }
            if (SUCCEEDED(hr) && dev->shared_host_queue)
            {
                q->host_queue = dev->shared_host_queue;
                ID3D12CommandQueue_AddRef(q->host_queue);
                q->shares_host_queue = true;
            }
        }
        LeaveCriticalSection(&dev->sched_lock);
    }
    else
        hr = ID3D12Device2_CreateCommandQueue(dev->host_dev, &host_desc,
                &IID_ID3D12CommandQueue, (void **)&q->host_queue);
    if (FAILED(hr))
    {
        xs_cq_Release(q);
        return hr;
    }
    if (q->shares_host_queue)
    {
        /* The shared scheduler only submits resolved waits. Its host queues
         * can overlap, but CPU publication must follow their submission
         * order. A dependent guest fence must not outrun a readback on
         * another host queue. Dedicated queues can wait on future signals. */
        bool ordered = xs_linear_readback_enabled() && xs_waits_enabled();
        struct xs_dw_queue **target = q->is_async_compute_host && !ordered ? &dev->async_cmp_dw : &dev->shared_dw;

        EnterCriticalSection(&dev->sched_lock);
        if (!*target)
            __atomic_store_n(target, xs_dw_queue_create(dev, q->host_queue), __ATOMIC_RELEASE);
        q->dw = *target;
        LeaveCriticalSection(&dev->sched_lock);
    }
    else
        q->dw = xs_dw_queue_create(dev, q->host_queue);
    if (!q->dw)
    {
        xs_cq_Release(q);
        return E_OUTOFMEMORY;
    }
    q->dw_fence = q->dw->fence;
    if (q->dw->host_queue != q->host_queue)
    {
        /* A fallback completion point cannot share a counter across
         * independent host queues, even with a common CPU worker. */
        q->dw_fence = NULL;
        if (FAILED(hr = ID3D12Device2_CreateFence(dev->host_dev, 0, D3D12_FENCE_FLAG_NONE,
                &IID_ID3D12Fence, (void **)&q->dw_fence)))
        {
            xs_cq_Release(q);
            return hr;
        }
    }
    if (SUCCEEDED(ID3D12Device2_CreateFence(dev->host_dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
            (void **)&q->epoch_fence)))
    {
        LONG n;

        EnterCriticalSection(&dev->sched_lock);
        AcquireSRWLockExclusive(&dev->epoch_queues_lock);
        for (n = 0; n < dev->epoch_queue_count && dev->epoch_queues[n]; ++n) {}
        if (n < (LONG)ARRAY_SIZE(dev->epoch_queues))
        {
            dev->epoch_queues[n] = q;
            if (n == dev->epoch_queue_count) ++dev->epoch_queue_count;
        }
        else { ID3D12Fence_Release(q->epoch_fence); q->epoch_fence = NULL; }
        ReleaseSRWLockExclusive(&dev->epoch_queues_lock);
        LeaveCriticalSection(&dev->sched_lock);
    }
    InitializeCriticalSection(&q->gp_lock);
    if (q->epoch_fence && xs_gpu_prof_enabled()
            && (q->gp_ring = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, XS_GP_RING * sizeof(*q->gp_ring))))
    {
        q->gp_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        q->gp_thread = q->gp_event ? CreateThread(NULL, 0, xs_gp_worker_proc, q, 0, NULL) : NULL;
    }

    *out = q;
    return S_OK;
}

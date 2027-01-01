/*
 * Xbox Series X|S Direct3D 12 Runtime - Full Monolithic 2.4 Command Lists
 * (150-slot ID3D12GraphicsCommandList8 + 34-slot ID3D12XboxDmaCommandList)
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

#include <math.h>
#include "d3d12_xs_private.h"
#include "wine/exception.h"
#include "shader_private.h"
#include "vkd3d.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

/* ============================================================================
 * Internal helpers
 * ============================================================================ */

static void record_user_data_const(struct xs_root_sig *rs, UINT32 *ud, bool *dirty,
        UINT param_idx, UINT off_dwords, UINT count, const UINT32 *vals)
{
    UINT32 base, i;
    if (!rs || param_idx >= rs->num_params || !vals) return;
    base = rs->params[param_idx].user_data_offset + off_dwords;
    for (i = 0; i < count && (base + i) < 64; ++i)
        ud[base + i] = vals[i];
    *dirty = true;
}

static void record_user_data_u64(struct xs_root_sig *rs, UINT32 *ud, bool *dirty,
        UINT param_idx, UINT64 val)
{
    UINT32 pair[2] = { (UINT32)(val & 0xffffffffu), (UINT32)(val >> 32) };
    record_user_data_const(rs, ud, dirty, param_idx, 0, 2, pair);
}

static void xs_cl_set_host_table(struct xs_cmd_list *cl, BOOL compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle,
        UINT guest_index)
{
    if (cl->dev->set_scarlett_descriptor_table && guest_index != UINT_MAX)
        cl->dev->set_scarlett_descriptor_table((ID3D12GraphicsCommandList *)cl->host_cl, compute, index, handle, guest_index);
    else if (compute)
        ID3D12GraphicsCommandList6_SetComputeRootDescriptorTable(cl->host_cl, index, handle);
    else
        ID3D12GraphicsCommandList6_SetGraphicsRootDescriptorTable(cl->host_cl, index, handle);
}

static UINT xs_cl_guest_table_index(const struct xs_cmd_list *cl, const struct xs_root_sig *rs,
        const struct xs_desc_heap *heap, UINT parameter, UINT index)
{
    if (cl->dev->set_scarlett_descriptor_table && heap && heap->ring_pt && parameter < 64
            && rs && parameter < rs->num_params && rs->params[parameter].user_data_offset < 64)
        return index;
    return UINT_MAX;
}

/* Caller serializes the shadow with upload_lock. */
static void xs_replace_uav_shadow(struct xs_resource *res, UINT64 offset, const void *data, SIZE_T size)
{
    xs_uav_invalidate_shadow(res, offset, size);
    memcpy(res->uav_buf_shadow + offset, data, size);
}

/* Write bytes to the host buffer in stream order. update_shadow: the title memory already holds the same bytes (a
 * fill or memory copy writes both at record time), so the upload diff must not see them as a CPU change. A label
 * reaches title memory only when the list completes; its shadow follows then (xs_apply_va_write), because a shadow
 * ahead of title memory made every upload scan in between send the old value over the new one on the GPU. */
static void cl_sync_gpu_buf_write(struct xs_cmd_list *cl, struct xs_resource *res, UINT64 off,
        const void *data, UINT64 size_bytes, bool update_shadow)
{
    if (!cl || !cl->host_cl || !res || !res->host_res || res->mapped_upload_ptr
            || res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
            || !size_bytes || off + size_bytes > res->desc.Width)
        return;
    if (update_shadow && res->uav_buf_shadow && off + size_bytes <= res->desc.Width)
    {
        EnterCriticalSection(&cl->dev->upload_lock);
        xs_replace_uav_shadow(res, off, data, (SIZE_T)size_bytes);
        LeaveCriticalSection(&cl->dev->upload_lock);
    }
    if (size_bytes <= 16ull * 1024 * 1024)
    {
        UINT offset;
        ID3D12Resource *src = xs_stage_cpu_bytes(cl, data, size_bytes, &offset);
        if (src) ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, res->host_res, off, src, offset, size_bytes);
    }
}

/* Apply a Scarlett GPU-timeline memory write (fence/label) to title memory and its upload mirror. Called by the
 * queue's completion worker once the GPU has executed the command list that recorded it. streamed: the list also
 * wrote the value into the host buffer (cl_sync_gpu_buf_write), so the upload shadow takes it here and the next
 * upload scan has nothing to send; otherwise the scan uploads it from title memory. */
void xs_apply_va_write(struct xs_device *dev, UINT64 va, UINT64 val, UINT32 size, bool streamed)
{
    UINT64 off = 0;
    struct xs_resource *res;
    if (!va || !dev || (size != 4 && size != 8)) return;
    res = xs_va_lookup(dev, va, &off);
    if (res && res->cpu_ptr && off + size <= res->size_bytes)
    {
        bool sync_shadow = streamed && res->uav_buf_shadow && !res->mapped_upload_ptr && res->host_res
                && res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && off + size <= res->desc.Width;
        if (sync_shadow) EnterCriticalSection(&dev->upload_lock);
        memcpy((BYTE *)res->cpu_ptr + off, &val, size);
        if (res->mapped_upload_ptr && off + size <= res->desc.Width)
            memcpy((BYTE *)res->mapped_upload_ptr + off, &val, size);
        else if (sync_shadow)
            xs_replace_uav_shadow(res, off, &val, size);
        if (sync_shadow) LeaveCriticalSection(&dev->upload_lock);
        xs_resource_mark_cpu_dirty(res);
    }
    else if (va >= 0x10000ull && va < 0x0000800000000000ull)
    {
        /* May point to a fence gpu_va_mem or heap-backed CPU memory */
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((LPCVOID)(uintptr_t)va, &mbi, sizeof(mbi)) == sizeof(mbi)
                && mbi.State == MEM_COMMIT
                && (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)))
        {
            if (size == 8) *(volatile UINT64 *)(uintptr_t)va = val;
            else *(volatile UINT32 *)(uintptr_t)va = (UINT32)val;
        }
    }
}

/* Record a GPU-timeline write (Write32/64BitValue{BOP,TOP,BOS,BOP2}X, WriteBufferImmediate). Titles poll these
 * locations as fences: performing them at record time (as before) told the title its GPU work had finished before it
 * was even submitted, so it recycled constant/descriptor rings and memory the GPU was still reading. The CPU-visible
 * write is deferred until the GPU completes the command list; GPU-only copies are updated in stream order now. */
static void record_va_write_kind(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 val, UINT32 size, UINT32 kind)
{
    struct xs_device *dev = cl ? cl->dev : NULL;
    UINT64 off = 0;
    struct xs_resource *res;
    static int immediate = -1;
    if (!va || !dev) return;
    cl->part_work = true; /* another queue may wait for this value: a wait after it cuts the list */
    cl->part_wait_barrier = false;
    if (immediate < 0) immediate = XS_GETENV("XS_IMMEDIATE_LABELS") ? 1 : 0;
    if (immediate) { xs_apply_va_write(dev, va, val, size, false); return; }
    res = xs_va_lookup(dev, va, &off);
    xs_trace_timeline_write(dev, va, size, res, "label");
    if (res && res->cpu_ptr && off + size <= res->size_bytes && !(res->mapped_upload_ptr && off + size <= res->desc.Width))
        cl_sync_gpu_buf_write(cl, res, off, &val, size, false);
    if (cl->dw_count == cl->dw_cap)
    {
        UINT32 nc = cl->dw_cap ? cl->dw_cap * 2 : 64;
        struct xs_dwrite *n = cl->dw ? HeapReAlloc(GetProcessHeap(), 0, cl->dw, nc * sizeof(*n))
                : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*n));
        if (!n) { xs_apply_va_write(dev, va, val, size, true); return; }
        cl->dw = n;
        cl->dw_cap = nc;
    }
    cl->dw[cl->dw_count].va = va;
    cl->dw[cl->dw_count].val = val;
    cl->dw[cl->dw_count].size = size;
    cl->dw[cl->dw_count].kind = kind;
    cl->dw_count++;
}

static void record_va_write(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 val, UINT32 size)
{
    record_va_write_kind(cl, va, val, size, 0);
}

/* One clock for everything the title reads as GPU time (timestamp writes, resolved timestamp queries): the host
 * queue's, which is also what GetClockCalibration and GetTimestampFrequency hand to the title. */
UINT64 xs_gpu_clock_now(struct xs_device *dev)
{
    struct xs_cmd_queue *q = (dev && dev->epoch_queue_count > 0) ? dev->epoch_queues[0] : NULL;
    UINT64 gpu_ts = 0, cpu_ts = 0;
    LARGE_INTEGER now;
    if (q && q->host_queue && SUCCEEDED(ID3D12CommandQueue_GetClockCalibration(q->host_queue, &gpu_ts, &cpu_ts)) && gpu_ts)
        return gpu_ts;
    QueryPerformanceCounter(&now);
    return (UINT64)now.QuadPart;
}

static void write_cpu_va_u32(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS va, UINT32 val)
{
    record_va_write(cl, va, val, 4);
}

void xs_cl_record_va_u64(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 val)
{
    record_va_write(cl, va, val, 8);
}

/* XS_CHECKPOINTS=<path>: put a VK_NV_device_diagnostic_checkpoints marker (via SetMarker) before every
 * draw/dispatch; marker = (command list serial << 32) | op index. The marker -> shader mapping of each
 * command list is appended to <path> on Close, so the last checkpoints vkd3d reports after a device
 * loss can be resolved to concrete PSOs. */
static const char *xs_checkpoints_path(void)
{
    static const char *path = (const char *)1;
    if (path == (const char *)1)
    {
        const char *e = XS_GETENV("XS_CHECKPOINTS");
        path = (e && e[0]) ? e : NULL;
    }
    return path;
}

static void xs_cl_checkpoint(struct xs_cmd_list *cl)
{
    const struct xs_pso *p = cl->cur_pso;
    UINT64 marker;
    char line[640];
    int len;

    if (!xs_checkpoints_path() || !cl->host_cl || !p) return;
    marker = ((UINT64)cl->ckpt_serial << 32) | ++cl->ckpt_count;
    ID3D12GraphicsCommandList6_SetMarker(cl->host_cl, 0, &marker, sizeof(marker));
    {
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC *g = &p->gfx_desc;
        float ssdb = g->RasterizerState.SlopeScaledDepthBias;
        len = snprintf(line, sizeof(line), "%016I64x %c %08x %08x %u,%u,%u pso=%p hp=%p dsv=%u nrt=%u rt0=%u ms=%u fill=%u cull=%u db=%d ssdb=%g dclip=%u cons=%u topo=%u\n", marker,
                p->is_compute ? 'C' : p->is_mesh ? 'M' : 'G',
                xs_blob_tag(p->is_compute ? &p->cs : p->is_mesh ? &p->ms : &p->vs), xs_blob_tag(&p->ps),
                cl->ckpt_args[0], cl->ckpt_args[1], cl->ckpt_args[2], p, p->host_pso,
                p->is_compute ? 0 : (UINT)g->DSVFormat, p->is_compute ? 0 : g->NumRenderTargets,
                p->is_compute ? 0 : (UINT)g->RTVFormats[0], p->is_compute ? 0 : g->SampleDesc.Count,
                p->is_compute ? 0 : (UINT)g->RasterizerState.FillMode, p->is_compute ? 0 : (UINT)g->RasterizerState.CullMode,
                p->is_compute ? 0 : g->RasterizerState.DepthBias, p->is_compute ? 0.0 : (double)ssdb,
                p->is_compute ? 0 : (UINT)g->RasterizerState.DepthClipEnable,
                p->is_compute ? 0 : (UINT)g->RasterizerState.ConservativeRaster,
                p->is_compute ? 0 : (UINT)g->PrimitiveTopologyType);
        if (len > 0 && len < (int)sizeof(line) && !p->is_compute)
        {
            UINT32 i;
            len--; /* drop newline */
            for (i = 0; i < 6 && len < (int)sizeof(line) - 40; ++i)
                len += snprintf(line + len, sizeof(line) - len, " r%u=%u:%I64x/%u", i, (UINT)cl->gfx_root_kind[i],
                        cl->gfx_root_val[i], cl->gfx_user_data[i]);
            len += snprintf(line + len, sizeof(line) - len, "\n");
        }
    }
    if (len <= 0) return;
    if (cl->ckpt_len + len > cl->ckpt_cap)
    {
        SIZE_T cap = cl->ckpt_cap ? cl->ckpt_cap * 2 : 16384;
        char *n = cl->ckpt_log ? HeapReAlloc(GetProcessHeap(), 0, cl->ckpt_log, cap) : HeapAlloc(GetProcessHeap(), 0, cap);
        if (!n) return;
        cl->ckpt_log = n;
        cl->ckpt_cap = cap;
    }
    memcpy(cl->ckpt_log + cl->ckpt_len, line, len);
    cl->ckpt_len += len;
}


/* ---- Indirect clamp windows --------------------------------------------------------------------------------------
 * Every indirect argument record is clamped by a small dispatch before the host executes it (garbage counts hang the
 * GPU; a console mesh record fills only X). The title draws its objects with one single-record ExecuteIndirect each,
 * stepping through one argument buffer, a few thousand a frame: a dispatch, two barriers and a render pass restart
 * per object. Instead the first execute of such a run clamps a window of the records that follow, at the spacing
 * seen between the executes before, and the next executes that land on that grid read their clamped copy. The
 * arguments cannot change while a window is open: it closes at every command that writes memory or orders work
 * (barriers, copies, clears, writes, dispatches, waits), when the scratch is reused, and at Close/Reset.
 * XS_EI_WINDOW=0 clamps every execute on its own. */
/* The GPU consumes these upload counts after the recording is submitted.
 * Keep the running totals off the upload mapping while recording. */
static inline void xs_cl_close_indirect_batch(struct xs_cmd_list *cl)
{
    if (cl->ei_batch.table)
    {
        cl->ei_batch.table->count = cl->ei_batch.jobs;
        cl->ei_batch.table = NULL;
    }
}

static inline void xs_cl_close_mesh_merge(struct xs_cmd_list *cl)
{
    if (cl->mesh_merge.count)
    {
        /* Counted draws were recorded at the head of the run. Direct draws
         * must wait until both the stride and final draw count are known. */
        if (cl->mesh_merge.source.host)
        {
            ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, cl->mesh_merge.signature,
                    cl->mesh_merge.draws, cl->mesh_merge.source.host, cl->mesh_merge.source.base, NULL, 0);
            cl->mesh_merge.source = (struct xs_indirect_source){0};
        }
        *cl->mesh_merge.count = cl->mesh_merge.draws;
        cl->mesh_merge.count = NULL;
    }
}

static inline void xs_cl_close_indirect_windows(struct xs_cmd_list *cl)
{
    cl->eiw_res = NULL;
    cl->eil_res = NULL;
    xs_cl_close_indirect_batch(cl);
    xs_cl_close_mesh_merge(cl);
}

struct xs_volatile_clear
{
    struct xs_volatile_clear *next;
    struct xs_desc_heap *heap;
    UINT table;
    bool shadow_synced;
    struct vkd3d_volatile_buffer_clear arguments;
    struct vkd3d_buffer_clear_span spans[];
};

static unsigned int (CDECL *volatile_clear_size)(ID3D12GraphicsCommandList *, unsigned int);
static HRESULT (CDECL *record_volatile_clear)(ID3D12GraphicsCommandList *,
        const struct vkd3d_volatile_buffer_clear *);
static HRESULT (CDECL *prepare_volatile_clear)(ID3D12GraphicsCommandList *,
        const struct vkd3d_volatile_buffer_clear *, ID3D12DescriptorHeap *, unsigned int,
        ID3D12Resource *, const struct vkd3d_buffer_clear_span *);

static BOOL WINAPI init_volatile_clear(INIT_ONCE *once, void *param, void **context)
{
    HMODULE backend = GetModuleHandleW(L"wined3d.dll");

    volatile_clear_size = (void *)GetProcAddress(backend, "vkd3d_volatile_buffer_clear_scratch_size");
    record_volatile_clear = (void *)GetProcAddress(backend, "vkd3d_record_volatile_buffer_clear");
    prepare_volatile_clear = (void *)GetProcAddress(backend, "vkd3d_prepare_volatile_buffer_clear");
    return TRUE;
}

static int volatile_clear_span_compare(const void *a, const void *b)
{
    unsigned int ao = ((const struct vkd3d_buffer_clear_span *)a)->offset;
    unsigned int bo = ((const struct vkd3d_buffer_clear_span *)b)->offset;

    return ao < bo ? -1 : ao > bo;
}

static bool xs_cl_record_volatile_clear(struct xs_cmd_list *cl, const struct xs_compute_batch_slot *slot)
{
    static INIT_ONCE init = INIT_ONCE_STATIC_INIT;
    struct vkd3d_buffer_clear_span spans[VKD3D_VOLATILE_CLEAR_MAX_RANGES];
    struct xs_volatile_clear *pending;
    const struct xs_root_sig *rs = slot->rs;
    ID3D12GraphicsCommandList *list = (ID3D12GraphicsCommandList *)cl->host_cl;
    const UINT *map = slot->group_map;
    UINT count = slot->dispatches, groups = slot->groups;
    UINT table_offset, params_offset, table, i, j, group = 0, bytes, offset;
    UINT64 va;

    if (!slot->pso->volatile_buffer_clear || slot->pso->compute_batch_xyz
            || !count || count > ARRAY_SIZE(spans)
            || !cl->host_recording || !cl->bound_srv_heap || !cl->bound_srv_heap->ring_pt
            || !rs || rs->num_params != 2 || !InitOnceExecuteOnce(&init, init_volatile_clear, NULL, NULL)
            || !volatile_clear_size || !record_volatile_clear || !prepare_volatile_clear
            || !volatile_clear_size(list, 1))
        return false;
    params_offset = rs->params[1].pc_offset / sizeof(UINT32);
    table_offset = rs->desc_table_pc_offset / sizeof(UINT32) + rs->params[0].table_idx;
    if (params_offset + 1 >= rs->compute_batch_dwords || table_offset >= rs->compute_batch_dwords)
        return false;
    table = map[XS_COMPUTE_BATCH_GROUPS + table_offset];
    if (table >= cl->bound_srv_heap->desc.NumDescriptors)
        return false;

    for (i = 0; i < count; ++i)
    {
        const UINT record = XS_COMPUTE_BATCH_GROUPS + i * rs->compute_batch_dwords;
        const UINT64 first = 2ull * map[record + params_offset];
        const UINT size = map[record + params_offset + 1];
        UINT start = group;

        while (group < groups && (map[group] >> XS_COMPUTE_BATCH_GROUP_BITS) == record) ++group;
        if (map[record + table_offset] != table || !size || size > (group - start) * 64
                || size > VKD3D_VOLATILE_CLEAR_MAX_SPAN / 8 || (first + size) * 8 > UINT_MAX)
            return false;
        spans[i] = (struct vkd3d_buffer_clear_span){first * 8, size * 8};
    }
    if (group != groups) return false;
    qsort(spans, count, sizeof(spans[0]), volatile_clear_span_compare);
    for (i = 1, j = 0; i < count; ++i)
    {
        UINT end = spans[j].offset + spans[j].size;

        if (spans[i].offset <= end)
        {
            end = max(end, spans[i].offset + spans[i].size);
            if (end - spans[j].offset > VKD3D_VOLATILE_CLEAR_MAX_SPAN) return false;
            spans[j].size = end - spans[j].offset;
        }
        else
            spans[++j] = spans[i];
    }
    count = j + 1;
    if (!(bytes = volatile_clear_size(list, count))
            || !(pending = HeapAlloc(GetProcessHeap(), 0, offsetof(struct xs_volatile_clear, spans)
                    + count * sizeof(spans[0]))))
        return false;
    pending->arguments = (struct vkd3d_volatile_buffer_clear){.count = count, .fallback_groups = groups};
    if (!xs_cmd_alloc_indirect_upload(cl->alloc, bytes, 0, &va, &pending->arguments.scratch, &offset))
        goto failed;
    pending->arguments.scratch_offset = offset;
    if (FAILED(record_volatile_clear(list, &pending->arguments))) goto failed;
    memcpy(pending->spans, spans, count * sizeof(spans[0]));
    pending->heap = cl->bound_srv_heap;
    IUnknown_AddRef((IUnknown *)pending->heap);
    pending->table = table;
    pending->shadow_synced = false;
    pending->next = cl->host_recording->volatile_clears;
    cl->host_recording->volatile_clears = pending;
    return true;

failed:
    HeapFree(GetProcessHeap(), 0, pending);
    return false;
}

void xs_host_list_free_clears(struct xs_host_list *recording)
{
    struct xs_volatile_clear *clear = recording->volatile_clears, *next;

    recording->volatile_clears = NULL;
    while (clear)
    {
        next = clear->next;
        IUnknown_Release((IUnknown *)clear->heap);
        HeapFree(GetProcessHeap(), 0, clear);
        clear = next;
    }
}

bool xs_host_list_prepare_clears(struct xs_host_list *recording, struct xs_upload_recording *upload)
{
    struct xs_volatile_clear *clear;
    struct xs_device *dev = upload->queue->dev;
    unsigned int prepared = 0;

    if (!recording || !recording->volatile_clears || !xs_try_get_upload_list(upload))
        return false;
    xs_desc_lock_global(dev);
    for (clear = recording->volatile_clears; clear; clear = clear->next)
    {
        struct xs_desc_heap *heap = clear->heap;
        UINT index = clear->table, word, twin;
        const struct xs_typed_view *view;

        if (!heap->stride_ptr || !heap->typed_twins) continue;
        if (index >= XS_DESC_RING_BASE)
        {
            UINT page = index >> XS_DESC_PAGE_SHIFT;

            if (page >= XS_DESC_MAX_XBOX_PAGES) continue;
            index = (heap->stride_ptr[XS_DESC_STRIDE_SLOT + page] << XS_DESC_PAGE_SHIFT) | (index & 255);
        }
        if (index >= XS_DESC_TYPED_BASE) continue;
        word = heap->stride_ptr[index];
        twin = ((word >> 16) & 0x3fff) | ((word & 0x3800) << 3);
        if (!twin || word != XS_SLOT_META_TYPED(8, 0, twin, XS_TCLASS_UINT)
                || !heap->typed_twin_slot || heap->typed_twin_slot[index] != twin)
            continue;
        view = &heap->typed_twins[twin].view;
        if (view->format == DXGI_FORMAT_R16G16B16A16_UINT && view->component_mapping == UINT_MAX
                && view->resource && SUCCEEDED(prepare_volatile_clear(upload->list, &clear->arguments,
                heap->host_heap, XS_DESC_TYPED_BASE + twin - 1, view->resource, clear->spans)))
        {
            if (!clear->shadow_synced && heap->entries && clear->table < heap->desc.NumDescriptors)
            {
                struct xs_resource *xr = heap->entries[clear->table].res;
                UINT64 view_base = (UINT64)view->first_element * 8ull;
                UINT s;

                if (xr && xr->host_res == view->resource && xr->uav_buf_shadow && xr->cpu_ptr)
                {
                    for (s = 0; s < clear->arguments.count; ++s)
                    {
                        UINT64 off = view_base + clear->spans[s].offset;
                        UINT64 len = clear->spans[s].size;

                        if (off >= xr->desc.Width) continue;
                        if (len > xr->desc.Width - off) len = xr->desc.Width - off;
                        if (off + len <= xr->size_bytes)
                        {
                            __TRY
                            {
                                BYTE *cpu = (BYTE *)xr->cpu_ptr + off;
                                BYTE *shd = xr->uav_buf_shadow + off;
                                UINT64 pos = 0;

                                while (pos + 8 <= len)
                                {
                                    UINT64 cv, sv;
                                    memcpy(&cv, cpu + pos, 8);
                                    memcpy(&sv, shd + pos, 8);
                                    if (cv == sv) memset(cpu + pos, 0, 8);
                                    pos += 8;
                                }
                                while (pos < len)
                                {
                                    if (cpu[pos] == shd[pos]) cpu[pos] = 0;
                                    ++pos;
                                }
                            }
                            __EXCEPT_PAGE_FAULT
                            {
                            }
                            __ENDTRY
                        }
                        xs_uav_invalidate_shadow(xr, off, len);
                        memset(xr->uav_buf_shadow + off, 0, (SIZE_T)len);
                    }
                }
                clear->shadow_synced = true;
            }
            ++prepared;
        }
    }
    xs_desc_unlock_global(dev);
    if (prepared) TRACE("Prepared %u volatile buffer clears.\n", prepared);
    return prepared != 0;
}

static void xs_cl_set_host_table(struct xs_cmd_list *cl, BOOL compute, UINT idx,
        D3D12_GPU_DESCRIPTOR_HANDLE handle, UINT guest_index);

static inline bool xs_compute_multi_batch_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0)
    {
        const char *e = XS_GETENV("XS_COMPUTE_MULTI_BATCH");
        s_on = (e && e[0] == '1') ? 1 : 0;
    }
    return s_on != 0;
}

static void xs_cl_flush_compute_slot(struct xs_cmd_list *cl, struct xs_compute_batch_slot *b,
        const struct xs_root_sig **bound_rs)
{
    const struct xs_root_sig *rs = b->rs;
    UINT i;

    if (!b->group_map || !b->groups) return;
    if (*bound_rs != rs)
    {
        ID3D12GraphicsCommandList6_SetComputeRootSignature(cl->host_cl, rs->compute_batch_rs);
        *bound_rs = rs;
    }
    for (i = 0; i < rs->num_params && i < XS_PSO_MAX_TABLES; ++i)
    {
        if (b->table_mask & (1u << i))
        {
            D3D12_GPU_DESCRIPTOR_HANDLE handle = {b->table_vals[i]};
            xs_cl_set_host_table(cl, TRUE, i, handle, b->table_slots[i]);
        }
    }
    if (rs->compute_batch_cbv)
        ID3D12GraphicsCommandList6_SetComputeRootConstantBufferView(cl->host_cl, rs->num_params, b->map_va);
    else
        ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(cl->host_cl, rs->num_params, b->map_va);
    ID3D12GraphicsCommandList6_SetPipelineState(cl->host_cl, b->pipeline);
    if (!xs_cl_record_volatile_clear(cl, b))
        ID3D12GraphicsCommandList6_Dispatch(cl->host_cl, b->groups, 1, 1);
    TRACE("Dispatched compute batch of %u groups (%u dispatches).\n", b->groups, b->dispatches);
    b->group_map = NULL;
    b->groups = b->dispatches = 0;
}

static inline void xs_cl_close_compute_batch(struct xs_cmd_list *cl)
{
    const struct xs_root_sig *bound_rs = NULL;
    UINT bi;

    if (!cl->compute_batch_count) return;
    for (bi = 0; bi < cl->compute_batch_count; ++bi)
        xs_cl_flush_compute_slot(cl, &cl->compute_batches[bi], &bound_rs);
    if (cl->cur_cmp_rs && cl->cur_cmp_rs->host_rs)
        ID3D12GraphicsCommandList6_SetComputeRootSignature(cl->host_cl, cl->cur_cmp_rs->host_rs);
    cl->cmp_roots_clobbered = true;
    if (cl->cur_gfx_rs) cl->gfx_roots_clobbered = true;
    cl->bound_host_pso = NULL;
    cl->compute_batch_count = 0;
}

static inline void xs_cl_eiw_close(struct xs_cmd_list *cl)
{
    xs_cl_close_indirect_windows(cl);
    xs_cl_close_compute_batch(cl);
}

static void xs_diag_cb_close(struct xs_cmd_list *cl, UINT32 reason);

static void xs_cl_flush_deferred_barriers(struct xs_cmd_list *cl);
static void xs_flush_linear_copies(struct xs_cmd_list *cl);

static inline void xs_cl_forget_uav_barrier(struct xs_cmd_list *cl)
{
    cl->legacy_uav_barrier = false;
    cl->uav_barrier_sb = 0;
    cl->uav_barrier_sa = 0;
}

/* XS_CHECKPOINTS: marker for a non-draw command (kind 'X'), so hangs between draws can be attributed */
static void xs_cl_cmd_mark(struct xs_cmd_list *cl, const char *name)
{
    UINT64 marker;
    char line[400];
    int len;
    if (cl)
    {
        xs_diag_cb_close(cl, (!strcmp(name, "Barrier") || !strcmp(name, "ResourceBarrierX") || !strcmp(name, "SyncPipeX")) ? 1u : 2u);
        xs_cl_close_compute_batch(cl);
    }
    /* Commands that neither write memory nor order work leave a clamp window open */
    if (cl && strcmp(name, "SetGraphicsRootSRV") && strcmp(name, "BeginQuery") && strcmp(name, "EndQuery")
            && strcmp(name, "BeginRenderPass") && strcmp(name, "EndRenderPass") && strcmp(name, "SetPredication"))
        xs_cl_eiw_close(cl);
    if (cl && cl->ei_batch.table
            && (!strcmp(name, "BeginQuery") || !strcmp(name, "EndQuery") || !strcmp(name, "SetPredication")))
        xs_cl_close_indirect_batch(cl);
    if (cl && cl->mesh_merge.count && strcmp(name, "SetGraphicsRootSRV")) xs_cl_close_mesh_merge(cl);
    if (cl) { cl->part_work = true; cl->part_wait_barrier = false; } /* every caller records work (copies, clears, barriers, writes): see xs_cl_wait_value */
    if (cl && strcmp(name, "SetGraphicsRootSRV") && strcmp(name, "ResourceBarrierX") && strcmp(name, "Barrier")
            && strcmp(name, "SyncPipeX") && strcmp(name, "FlushPipelineX"))
    {
        xs_cl_flush_deferred_barriers(cl);
        xs_cl_forget_uav_barrier(cl);
        cl->bar_seen_gfx = true;
    }
    if (!cl || !xs_checkpoints_path() || !cl->host_cl) return;
    marker = ((UINT64)cl->ckpt_serial << 32) | ++cl->ckpt_count;
    ID3D12GraphicsCommandList6_SetMarker(cl->host_cl, 0, &marker, sizeof(marker));
    len = snprintf(line, sizeof(line), "%016I64x X %s 0\n", marker, name);
    if (len <= 0) return;
    if (cl->ckpt_len + len > cl->ckpt_cap)
    {
        SIZE_T cap = cl->ckpt_cap ? cl->ckpt_cap * 2 : 16384;
        char *n = cl->ckpt_log ? HeapReAlloc(GetProcessHeap(), 0, cl->ckpt_log, cap) : HeapAlloc(GetProcessHeap(), 0, cap);
        if (!n) return;
        cl->ckpt_log = n;
        cl->ckpt_cap = cap;
    }
    memcpy(cl->ckpt_log + cl->ckpt_len, line, len);
    cl->ckpt_len += len;
}

static void xs_cl_checkpoint_flush(struct xs_cmd_list *cl)
{
    static CRITICAL_SECTION *cs;
    HANDLE f;
    DWORD written;

    if (!cl->ckpt_len || !xs_checkpoints_path()) return;
    if (!cs)
    {
        CRITICAL_SECTION *n = HeapAlloc(GetProcessHeap(), 0, sizeof(*n));
        InitializeCriticalSection(n);
        if (InterlockedCompareExchangePointer((void **)&cs, n, NULL)) { DeleteCriticalSection(n); HeapFree(GetProcessHeap(), 0, n); }
    }
    EnterCriticalSection(cs);
    f = CreateFileA(xs_checkpoints_path(), FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
    if (f != INVALID_HANDLE_VALUE)
    {
        WriteFile(f, cl->ckpt_log, (DWORD)cl->ckpt_len, &written, NULL);
        CloseHandle(f);
    }
    LeaveCriticalSection(cs);
    cl->ckpt_len = 0;
}

static void xs_dbg_gfx_probe(struct xs_cmd_list *cl);

/* XS_PAGE_VALIDATE=1 (diagnostic): at each draw/dispatch, verify that every paged-heap page covered by the
 * bound descriptor tables is mapped and populated. */
static void xs_dbg_page_validate(struct xs_cmd_list *cl)
{
    static int on = -1;
    static LONG n_bad;
    const struct xs_root_sig *rs;
    const UINT32 *tbl;
    struct xs_desc_heap *h = cl->bound_srv_heap;
    UINT32 p, k;
    if (on < 0) on = XS_GETENV("XS_PAGE_VALIDATE") ? 1 : 0;
    if (!on || !cl->cur_pso || !h || !h->ring_pt) return;
    rs = cl->cur_pso->is_compute ? cl->cur_cmp_rs : cl->cur_gfx_rs;
    tbl = cl->cur_pso->is_compute ? cl->dbg_cmp_tbl_idx : cl->dbg_gfx_tbl_idx;
    if (!rs) return;
    for (p = 0; p < rs->num_params && p < 8; ++p)
    {
        if (rs->params[p].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        for (k = 0; k < 128; k += 1)
        {
            UINT32 x = tbl[p] + k, page = x >> XS_DESC_PAGE_SHIFT, mapped, pool;
            bool pending = false;
            if (x < XS_DESC_RING_BASE || x >= h->desc.NumDescriptors) continue;
            AcquireSRWLockShared(&h->page_lock);
            mapped = page < XS_DESC_MAX_XBOX_PAGES ? h->ring_pt[page] : 0;
            if (mapped)
            {
                pool = mapped - XS_DESC_RING_PAGE0;
                pending = h->pending_pages[pool].generation == h->pool_gen[pool];
            }
            ReleaseSRWLockShared(&h->page_lock);
            if (!mapped || pending)
            {
                LONG n = InterlockedIncrement(&n_bad);
                if (n <= 40)
                    ERR("PAGE_INVALID #%ld f=%I64u %s param=%u base=%u x=%u page=%u mapped=%u pending=%u kind=%u vs/cs=%08x\n", (long)n,
                            cl->dev->dbg_present_count, cl->cur_pso->is_compute ? "CS" : "GFX", p, tbl[p], x, page,
                            mapped, pending, h->entries[x].kind,
                            xs_blob_tag(cl->cur_pso->is_compute ? &cl->cur_pso->cs : cl->cur_pso->is_mesh ? &cl->cur_pso->ms : &cl->cur_pso->vs));
                break;
            }
        }
    }
}


/* XS_KIND_CHECK=1 (diagnostic): at each draw/dispatch, compare the descriptor kinds the root signature declares for
 * the bound tables (CBV/SRV/UAV ranges) with what the Xbox heap actually holds; host descriptors are typed, so a
 * buffer SRV/UAV sitting in a CBV range (legal on Scarlett: both are buffer V#s) is read through a UBO binding. */
static void xs_dbg_kind_check(struct xs_cmd_list *cl)
{
    static int on = -1;
    static LONG n_bad;
    static UINT64 seen[512];
    static UINT32 nseen;
    const UINT32 *tbl;
    struct xs_desc_heap *h = cl->bound_srv_heap;
    UINT32 a;
    if (on < 0) on = XS_GETENV("XS_KIND_CHECK") ? 1 : 0;
    if (!on || !cl->cur_pso || !h) return;
    {
        static LONG n_info;
        if (cl->cur_pso->table_acc_count && InterlockedIncrement(&n_info) <= 5)
            ERR("KIND_CHECK pso %p has %u table accesses (first %#x)\n", cl->cur_pso, cl->cur_pso->table_acc_count, cl->cur_pso->table_acc[0]);
    }
    tbl = cl->cur_pso->is_compute ? cl->dbg_cmp_tbl_idx : cl->dbg_gfx_tbl_idx;
    for (a = 0; a < cl->cur_pso->table_acc_count; ++a)
    {
        UINT32 v = cl->cur_pso->table_acc[a], slot = v >> 24, off = (v >> 4) & 0xfffffu, pk = v & 0xfu;
        UINT32 want = pk == 7 ? XS_DESC_CBV : pk == 5 ? XS_DESC_SRV : pk == 6 ? XS_DESC_UAV : 0, x, kind, i;
        UINT64 key;
        if (!want || slot >= 8) continue;
        x = tbl[slot] + off;
        if (x >= h->desc.NumDescriptors) continue;
        kind = h->entries[x].kind;
        if (kind == want) continue;
        key = ((UINT64)xs_blob_tag(cl->cur_pso->is_compute ? &cl->cur_pso->cs : cl->cur_pso->is_mesh ? &cl->cur_pso->ms : &cl->cur_pso->vs) << 32)
                ^ ((UINT64)v << 4) ^ kind;
        for (i = 0; i < nseen; ++i) if (seen[i] == key) break;
        if (i < nseen) continue;
        if (nseen < ARRAY_SIZE(seen)) seen[nseen++] = key;
        if (InterlockedIncrement(&n_bad) <= 300)
            ERR("KIND_MISMATCH f=%I64u %s tag=%08x/%08x slot=%u off=%u want=%u have=%u buf=%u sz=%u fmt=%u xbox=%u\n",
                    cl->dev->dbg_present_count, cl->cur_pso->is_compute ? "CS" : "GFX",
                    xs_blob_tag(cl->cur_pso->is_compute ? &cl->cur_pso->cs : cl->cur_pso->is_mesh ? &cl->cur_pso->ms : &cl->cur_pso->vs),
                    xs_blob_tag(&cl->cur_pso->ps), slot, off, want, kind, h->entries[x].is_buf_srv,
                    h->entries[x].size_bytes, (UINT)h->entries[x].format, x);
    }
}

static bool xs_dump_targets_wanted(void)
{
    static int on = -1;
    if (on < 0) on = XS_GETENV("XS_DUMP_TARGETS") && !XS_GETENV("XS_CAPTURE_PRESENT_ONLY");
    return on;
}

/* XS_DUMP_SLOTS=<hex shader tag>[,..] (debug, with XS_DUMP_TARGETS): for the passes of a collected frame that use
 * one of these shaders, what DUMP_PASS cannot say:
 *   DUMP_STATE (draws): the output-merger state the pixels are tested with (depth and stencil tests, reference,
 *       depth bounds, blending of target 0), at most 600 lines a run;
 *   DUMP_SLOTS: every filled slot of the bound descriptor tables with its place in the table (the console listings
 *       address a descriptor as table + slot * 32 bytes) - "+slot:<C|S|U><view format>:<resource>(dims)" for
 *       textures, "+slot:..:<resource>@<title address>/<bytes>" for buffers; first two passes of each tag only.
 * XS_DUMP_SLOT_RESOURCE=t0+132 also reads back that table entry's backing resource. */
static void xs_dump_pass_slots(struct xs_cmd_list *cl, LONG seq)
{
    static UINT32 tags[16];
    static LONG n_tags = -1, listed[16], n_state;
    static UINT32 input_table = UINT_MAX, input_slot = UINT_MAX;
    const struct xs_pso *p = cl->cur_pso;
    const struct xs_desc_heap *h = cl->bound_srv_heap;
    const UINT8 *kind = p->is_compute ? cl->cmp_root_kind : cl->gfx_root_kind;
    const UINT32 *tbl = p->is_compute ? cl->dbg_cmp_tbl_idx : cl->dbg_gfx_tbl_idx;
    UINT32 t0, t1, i, j;
    LONG n = n_tags, k;
    char buf[720];
    int o;

    if (n < 0)
    {
        const char *e = XS_GETENV("XS_DUMP_SLOTS");
        const char *selected = XS_GETENV("XS_DUMP_SLOT_RESOURCE");
        if (selected) sscanf(selected, "t%u+%u", &input_table, &input_slot);
        n = 0;
        while (e && *e && n < (LONG)ARRAY_SIZE(tags))
        {
            char *end;
            UINT32 v = (UINT32)strtoul(e, &end, 16);
            if (end == e) break;
            tags[n++] = v; /* a second thread parsing at the same time stores the same values */
            e = (*end == ',') ? end + 1 : end;
        }
        n_tags = n;
    }
    if (!n) return;
    t0 = xs_blob_tag(p->is_compute ? &p->cs : p->is_mesh ? &p->ms : &p->vs);
    t1 = xs_blob_tag(&p->ps);
    for (k = 0; k < n; ++k) if (tags[k] == t0 || (t1 && tags[k] == t1)) break;
    if (k == n) return;

    if (!p->is_compute && InterlockedIncrement(&n_state) <= 600)
    {
        const D3D12_DEPTH_STENCIL_DESC *d = &p->gfx_desc.DepthStencilState;
        const D3D12_RENDER_TARGET_BLEND_DESC *b = &p->gfx_desc.BlendState.RenderTarget[0];
        snprintf(buf, sizeof(buf), "DUMP_STATE n=%ld depth=%u/func%u/write%u stencil=%u/front%u,%u,%u,%u/back%u,%u,%u,%u/rd%#x/wr%#x"
                " ref=%u%s depth_bounds=%u/%g..%g%s blend0=%u/%u,%u,%u/%u,%u,%u/wr%#x indep=%u cull=%u ccw=%u topo=%u/%u"
                " dsvfmt=%u smask=%#x",
                (long)seq, (UINT)d->DepthEnable, (UINT)d->DepthFunc, (UINT)d->DepthWriteMask, (UINT)d->StencilEnable,
                (UINT)d->FrontFace.StencilFunc, (UINT)d->FrontFace.StencilFailOp, (UINT)d->FrontFace.StencilDepthFailOp,
                (UINT)d->FrontFace.StencilPassOp, (UINT)d->BackFace.StencilFunc, (UINT)d->BackFace.StencilFailOp,
                (UINT)d->BackFace.StencilDepthFailOp, (UINT)d->BackFace.StencilPassOp,
                (UINT)d->StencilReadMask, (UINT)d->StencilWriteMask,
                cl->cur_stencil_ref, cl->cur_stencil_ref_set ? "" : "(unset)",
                p->depth_bounds_enable ? 1u : 0u, (double)cl->cur_depth_bounds[0], (double)cl->cur_depth_bounds[1],
                cl->cur_depth_bounds_set ? "" : "(unset)",
                (UINT)b->BlendEnable, (UINT)b->SrcBlend, (UINT)b->DestBlend, (UINT)b->BlendOp,
                (UINT)b->SrcBlendAlpha, (UINT)b->DestBlendAlpha, (UINT)b->BlendOpAlpha, (UINT)b->RenderTargetWriteMask,
                (UINT)p->gfx_desc.BlendState.IndependentBlendEnable, (UINT)p->gfx_desc.RasterizerState.CullMode,
                (UINT)p->gfx_desc.RasterizerState.FrontCounterClockwise, (UINT)p->gfx_desc.PrimitiveTopologyType,
                (UINT)cl->cur_topology, (UINT)p->gfx_desc.DSVFormat, (UINT)p->gfx_desc.SampleMask);
        WARN("%s\n", buf);
    }

    if (!h || !h->entries || (InterlockedIncrement(&listed[k]) > 2 && !XS_GETENV("XS_DUMP_BLOOM_CHAIN"))) return;
    for (i = 0; i < 8; ++i)
    {
        if (kind[i] != 1) continue;
        o = 0;
        for (j = 0; j < 192 && tbl[i] + j < h->desc.NumDescriptors; ++j)
        {
            const struct xs_desc_entry *e = &h->entries[tbl[i] + j];
            char c = e->kind == XS_DESC_CBV ? 'C' : e->kind == XS_DESC_SRV ? 'S' : e->kind == XS_DESC_UAV ? 'U' : 0;
            if (!c) continue;
            if (i == input_table && j == input_slot && e->res)
            {
                struct xs_resource *r = e->res;
                xs_dump_note_target(cl->dev, r, r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 'I' : 'S', true);
                WARN("DUMP_INPUT n=%ld t%u+%u res=%p va=%#I64x cpu=%p size=%I64u view=%u staged=%u tiled=%u layout=%#x"
                        " uploaded=%u/%u base_mip=%u checksum=%#I64x dirty=%u\n",
                        (long)seq, i, j, r, r->xbox_va, r->cpu_ptr, r->size_bytes, e->size_bytes,
                        e->staged_host_sz, r->is_tiled, r->xg_layout,
                        r->uploaded_subres_count, r->xg_sub_count, r->host_base_mip, r->last_upload_checksum, r->cpu_dirty);
                if (r->cpu_ptr && r->size_bytes && r->size_bytes <= (1u << 20))
                {
                    SIZE_T bytes = 0, pos, nonzero = 0;
                    BYTE *copy = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)r->size_bytes);
                    if (copy && ReadProcessMemory(GetCurrentProcess(), r->cpu_ptr, copy, r->size_bytes, &bytes))
                    {
                        for (pos = 0; pos < bytes; ++pos) if (copy[pos]) ++nonzero;
                        WARN("DUMP_INPUT_CPU n=%ld res=%p nonzero=%Iu/%Iu bytes\n", (long)seq, r, nonzero, bytes);
                    }
                    if (copy) HeapFree(GetProcessHeap(), 0, copy);
                }
            }
            if (e->res && e->res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
                o += snprintf(buf + o, sizeof(buf) - o, " +%u:%c%u:%p(%I64ux%ux%u%s)", j, c, (UINT)e->format, e->res,
                        e->res->desc.Width, e->res->desc.Height, (UINT)e->res->desc.DepthOrArraySize,
                        e->res->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? ",3d" : "");
            else
            {
                o += snprintf(buf + o, sizeof(buf) - o, " +%u:%c%u:%p@%I64x/%u", j, c, (UINT)e->format, e->res,
                        e->gpu_va, e->size_bytes);
                if (e->res && e->res->desc.Width <= 64)
                    xs_dump_note_target(cl->dev, e->res, 'B', true);
            }
            if (o > (int)sizeof(buf) - 80)
            {
                WARN("DUMP_SLOTS n=%ld t%u=%u%s\n", (long)seq, i, tbl[i], buf);
                o = 0;
            }
        }
        if (o) WARN("DUMP_SLOTS n=%ld t%u=%u%s\n", (long)seq, i, tbl[i], buf);
    }
}

static bool xs_dump_pass_matches(const char *filter, UINT32 primary, UINT32 fragment)
{
    while (*filter)
    {
        char *end;
        UINT32 tag = strtoul(filter, &end, 16);
        if (end == filter || (*end && *end != ',')) break;
        if (tag == primary || (fragment && tag == fragment)) return true;
        if (!*end) break;
        filter = end + 1;
    }
    return false;
}

/* XS_DUMP_TARGETS: one line per pass of the collected frame (a run of draws or dispatches with one pipeline and one
 * set of targets): the shaders, the targets, and the textures its bound descriptor tables show as writable (U) and
 * readable (S). The scan checks the first 48 slots of each bound table.
 * XS_DUMP_PASSES=<tag>[,<tag>...] restricts collection to matching shaders and includes their named inputs. */
static void xs_dump_pass(struct xs_cmd_list *cl)
{
    static LONG s_seq;
    struct xs_pso *p = cl->cur_pso;
    struct xs_desc_heap *h = cl->bound_srv_heap;
    const UINT8 *kind = p->is_compute ? cl->cmp_root_kind : cl->gfx_root_kind;
    const UINT32 *tbl = p->is_compute ? cl->dbg_cmp_tbl_idx : cl->dbg_gfx_tbl_idx;
    struct xs_resource *u[16], *s[24];
    UINT nu = 0, ns = 0, i, j, k;
    UINT32 primary, fragment;
    const char *filter;
    char buf[1400];
    int o;
    LONG seq;

    if (cl->dump_logged_pso == p && cl->dump_logged_rt_gen == cl->dump_rt_gen
            && cl->dump_logged_frame == cl->dev->dbg_present_count) return;
    cl->dump_logged_frame = cl->dev->dbg_present_count;
    cl->dump_logged_pso = p;
    cl->dump_logged_rt_gen = cl->dump_rt_gen;
    primary = xs_blob_tag(p->is_compute ? &p->cs : p->is_mesh ? &p->ms : &p->vs);
    fragment = xs_blob_tag(&p->ps);
    if (XS_GETENV("XS_CAPTURE_PRESENT_ONLY"))
    {
        LONG ready = InterlockedCompareExchange(&p->compile_done, 0, 0);
        LONG id = xs_capture_guest_pso(p);
        WARN("CAPTURE_PSO f=%I64u cl=%p pso=%p id=%ld stage=%s sh=%08x/%08x rs=%016I64x ready=%ld failed=%u unsafe=%u timeout=%ld\n",
                cl->dev->dbg_present_count + 1, cl, p, id, p->is_compute ? "cs" : p->is_mesh ? "ms" : "vs",
                primary, fragment, p->rs ? p->rs->blob_hash : 0ull, ready, ready && p->compile_failed,
                ready && p->unsafe, p->wait_gave_up);
        return;
    }
    filter = XS_GETENV("XS_DUMP_PASSES");
    if (filter && !xs_dump_pass_matches(filter, primary, fragment)) return;
    if ((seq = InterlockedIncrement(&s_seq)) > 40000) return;
    if (!p->is_compute)
    {
        /* the targets may have been set before the collection began */
        for (i = 0; i < cl->dump_nrt; ++i)
            if (cl->dump_rt[i]) xs_dump_note_target(cl->dev, cl->dump_rt[i], 'R', true);
        if (cl->dump_ds) xs_dump_note_target(cl->dev, cl->dump_ds, 'D', true);
    }
    for (i = 0; h && h->entries && i < 8; ++i)
    {
        if (kind[i] != 1) continue;
        for (j = 0; j < 48 && tbl[i] + j < h->desc.NumDescriptors; ++j)
        {
            const struct xs_desc_entry *e = &h->entries[tbl[i] + j];
            if (!e->res || e->res->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) continue;
            if (i == 1 && (j == 7 || j == 20) && primary == 0x189706aa && XS_GETENV("XS_DUMP_BLOOM_CHAIN"))
                xs_dump_note_target(cl->dev, e->res, 'H', true);
            if (e->kind == XS_DESC_UAV)
            {
                for (k = 0; k < nu; ++k) if (u[k] == e->res) break;
                if (k == nu && nu < ARRAY_SIZE(u))
                {
                    u[nu++] = e->res;
                    xs_dump_note_target(cl->dev, e->res, 'U', true);
                }
            }
            else if (e->kind == XS_DESC_SRV)
            {
                for (k = 0; k < ns; ++k) if (s[k] == e->res) break;
                if (k == ns && ns < ARRAY_SIZE(s))
                {
                    s[ns++] = e->res;
                    if (filter) xs_dump_note_target(cl->dev, e->res, 'S', true);
                }
            }
        }
    }
    o = snprintf(buf, sizeof(buf), "DUMP_PASS f=%I64u n=%ld cl=%#x q=%u k=%c sh=%08x/%08x", cl->dev->dbg_present_count + 1,
            (long)seq, cl->ckpt_serial, (UINT)cl->m_Type, p->is_compute ? 'C' : p->is_mesh ? 'M' : 'G',
            primary, fragment);
    if (!p->is_compute)
    {
        o += snprintf(buf + o, sizeof(buf) - o, " rt=");
        for (i = 0; i < cl->dump_nrt; ++i) o += snprintf(buf + o, sizeof(buf) - o, "%s%p", i ? "," : "", cl->dump_rt[i]);
        o += snprintf(buf + o, sizeof(buf) - o, " ds=%p", cl->dump_ds);
    }
    o += snprintf(buf + o, sizeof(buf) - o, " U=");
    for (i = 0; i < nu && o < (int)sizeof(buf) - 40; ++i) o += snprintf(buf + o, sizeof(buf) - o, "%s%p", i ? "," : "", u[i]);
    o += snprintf(buf + o, sizeof(buf) - o, " S=");
    for (i = 0; i < ns && o < (int)sizeof(buf) - 40; ++i) o += snprintf(buf + o, sizeof(buf) - o, "%s%p", i ? "," : "", s[i]);
    if (filter && !p->is_compute && cl->cur_viewport_count == 1 && o < (int)sizeof(buf))
    {
        const D3D12_VIEWPORT *vp = &cl->cur_viewports[0];
        snprintf(buf + o, sizeof(buf) - o, " vp=%g,%g,%g,%g",
                vp->TopLeftX, vp->TopLeftY, vp->Width, vp->Height);
    }
    WARN("%s\n", buf);
    xs_dump_pass_slots(cl, seq);
}

/* XS_EI_PROBE: what a compute pipeline can write through its bound tables - the buffer views marked writable, by
 * title address, with the title resource and the host buffer each resolved to. Every use of the title's record
 * initializer, the first two uses of any other pipeline. */
/* XS_EI_PROBE_HASH=<first>-<last> (debug, with XS_EI_PROBE_PRE): for those frames, a hash of the title's bytes behind
 * every buffer view the named shaders can reach through their tables, per dispatch. A range whose hash differs only
 * in a frame that draws wrongly was written differently by the title; equal hashes put the difference on our side. */
static bool xs_eiprobe_hash_frame(UINT64 frame)
{
    static UINT64 first, last;
    static int parsed;

    if (!parsed)
    {
        const char *e = XS_GETENV("XS_EI_PROBE_HASH");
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

static UINT64 xs_eiprobe_hash_bytes(UINT64 va, UINT64 size)
{
    volatile UINT64 h = 0x9e3779b97f4a7c15ull;
    __TRY
    {
        const UINT64 *p = (const UINT64 *)(UINT_PTR)va;
        UINT64 i, n = min(size, 16ull << 20) / 8, acc = h;

        for (i = 0; i < n; ++i) acc = (acc ^ p[i]) * 0x100000001b3ull + (acc >> 29);
        h = acc;
    }
    __EXCEPT_PAGE_FAULT
    {
        h = 0xdeadull;
    }
    __ENDTRY
    return h;
}

/* The words of a view's bytes that differ from what the same view (shader, table, slot) held at its previous
 * dispatch: EIPD ... n=<differing dwords> then up to 22 of them as offset:old>new. */
static void xs_eiprobe_diff_bytes(UINT64 frame, UINT32 tag, UINT32 view, UINT32 table, UINT32 slot, UINT64 va, UINT32 size)
{
    static struct { UINT32 tag, view, table, slot, size; UINT32 *data; } prev[1024];
    static SRWLOCK lock = SRWLOCK_INIT;
    volatile UINT32 n = 0;
    volatile int o = 0;
    char buf[700];
    UINT32 i, words = size / 4;

    if (size < 16 || size > (4u << 20)) return;
    AcquireSRWLockExclusive(&lock);
    for (i = 0; i < ARRAY_SIZE(prev) && prev[i].data; ++i)
        if (prev[i].tag == tag && prev[i].view == view && prev[i].table == table && prev[i].slot == slot) break;
    if (i < ARRAY_SIZE(prev))
    {
        if (prev[i].data && prev[i].size != size)
        {
            HeapFree(GetProcessHeap(), 0, prev[i].data);
            prev[i].data = NULL;
        }
        if (!prev[i].data)
        {
            prev[i].tag = tag;
            prev[i].view = view;
            prev[i].table = table;
            prev[i].slot = slot;
            prev[i].size = size;
            if ((prev[i].data = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, words * 4)))
            {
                __TRY
                {
                    memcpy(prev[i].data, (const void *)(UINT_PTR)va, words * 4);
                }
                __EXCEPT_PAGE_FAULT
                {
                }
                __ENDTRY
            }
        }
        else
        {
            __TRY
            {
                const UINT32 *now = (const UINT32 *)(UINT_PTR)va;
                UINT32 w;

                for (w = 0; w < words; ++w)
                {
                    UINT32 value = now[w];

                    if (value == prev[i].data[w]) continue;
                    if (n < 22 && o < (int)sizeof(buf) - 32)
                        o += snprintf(buf + o, sizeof(buf) - o, " %x:%x>%x", w * 4, prev[i].data[w], value);
                    prev[i].data[w] = value;
                    ++n;
                }
            }
            __EXCEPT_PAGE_FAULT
            {
            }
            __ENDTRY
            buf[o] = 0;
            WARN("EIPD f=%I64u sh=%08x v=%03x t%u+%u size=%x n=%u%s\n", frame, tag, view, table, slot, size, n, buf);
        }
    }
    ReleaseSRWLockExclusive(&lock);
}

/* XS_EI_PROBE_DUMP=<Windows directory> (debug, with XS_EI_PROBE_HASH): the title's bytes behind each such view,
 * once per frame and table slot, as eipb_<frame>_t<table>_<slot>_<address>_<size>.raw. */
static void xs_eiprobe_dump_bytes(UINT64 frame, UINT32 table, UINT32 slot, UINT64 va, UINT32 size)
{
    static UINT64 last[8][256];
    static WCHAR dir[MAX_PATH];
    static int have_dir = -1;
    WCHAR path[MAX_PATH + 80];
    volatile DWORD written = 0;
    HANDLE file;

    if (have_dir < 0)
    {
        const char *e = XS_GETENV("XS_EI_PROBE_DUMP");
        have_dir = e && MultiByteToWideChar(CP_ACP, 0, e, -1, dir, ARRAY_SIZE(dir)) > 0;
    }
    if (!have_dir || table >= 8 || slot >= 256 || size < 16 || size > (4u << 20)) return;
    if (__atomic_exchange_n(&last[table][slot], frame, __ATOMIC_ACQ_REL) == frame) return;
    swprintf(path, ARRAY_SIZE(path), L"%s\\eipb_%05u_t%u_%03u_%I64x_%x.raw", dir, (UINT)frame, table, slot, va, size);
    file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    __TRY
    {
        WriteFile(file, (const void *)(UINT_PTR)va, size, (DWORD *)&written, NULL);
    }
    __EXCEPT_PAGE_FAULT
    {
    }
    __ENDTRY
    CloseHandle(file);
}

static void xs_eiprobe_hash_inputs(struct xs_cmd_list *cl, const struct xs_desc_heap *h, UINT32 tag)
{
    UINT64 frame = cl->dev->dbg_present_count + 1;
    char buf[600];
    UINT32 i, j;
    int o = 0;

    /* short lines: a debug line is cut at about a thousand characters */
    WARN("EIPH f=%I64u cl=%p sh=%08x ud=%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x\n", frame, cl, tag,
            cl->cmp_user_data[0], cl->cmp_user_data[1], cl->cmp_user_data[2], cl->cmp_user_data[3], cl->cmp_user_data[4],
            cl->cmp_user_data[5], cl->cmp_user_data[6], cl->cmp_user_data[7], cl->cmp_user_data[8], cl->cmp_user_data[9],
            cl->cmp_user_data[10], cl->cmp_user_data[11]);
    for (i = 0; i < 8; ++i)
    {
        if (cl->cmp_root_kind[i] != 1) continue;
        for (j = 0; j < 256 && cl->dbg_cmp_tbl_idx[i] + j < h->desc.NumDescriptors; ++j)
        {
            const struct xs_desc_entry *e = &h->entries[cl->dbg_cmp_tbl_idx[i] + j];

            if (!e->gpu_va || !e->size_bytes || !(e->kind == XS_DESC_CBV || (e->kind == XS_DESC_SRV && e->is_buf_srv)))
                continue;
            o += snprintf(buf + o, sizeof(buf) - o, " t%u+%u:%c:%I64x/%x=%016I64x", i, j, e->kind == XS_DESC_CBV ? 'C' : 'S',
                    e->gpu_va, (UINT)e->size_bytes, xs_eiprobe_hash_bytes(e->gpu_va, e->size_bytes));
            xs_eiprobe_diff_bytes(frame, tag, cl->cmp_user_data[1] & 0xfff, i, j, e->gpu_va, e->size_bytes);
            xs_eiprobe_dump_bytes(frame, i, j, e->gpu_va, e->size_bytes);
            if (o > (int)sizeof(buf) - 80)
            {
                WARN("EIPHV f=%I64u cl=%p sh=%08x%s\n", frame, cl, tag, buf);
                o = 0;
            }
        }
    }
    if (o) WARN("EIPHV f=%I64u cl=%p sh=%08x%s\n", frame, cl, tag, buf);
}

/* Collect the address ranges declared as UAVs by this root signature. The shader may
 * use only a subset; matching the shader's stores is a separate step. */
static void xs_dump_ei_arena(struct xs_cmd_list *cl)
{
    const char *opt = XS_GETENV("XS_DUMP_EI_ARENA");
    const struct xs_root_sig *rs = cl->cur_cmp_rs;
    UINT64 va;
    UINT32 i, j, k, tag;
    if (!opt || !rs || !(va = strtoull(opt, NULL, 16))) return;
    tag = xs_blob_tag(&cl->cur_pso->cs);
    for (i = 0; i < min(rs->num_params, ARRAY_SIZE(cl->dbg_cmp_tbl_idx)); ++i)
    {
        const struct xs_root_param *param = &rs->params[i];
        const struct xs_desc_heap *h = cl->cmp_tbl_heap[i];
        if (cl->cmp_root_kind[i] != 1 || !h || !h->entries) continue;
        for (j = 0; j < param->num_ranges; ++j)
        {
            const struct xs_root_table_range *range = &param->ranges[j];
            for (k = 0; k < min(range->num_descs, 256u); ++k)
            {
                UINT32 rel = range->offset_in_descs + k;
                UINT64 slot = (UINT64)cl->cmp_tbl_idx[i] + rel;
                const struct xs_desc_entry *e;
                bool cull;
                if (slot >= h->desc.NumDescriptors) break;
                e = &h->entries[slot];
                cull = i == 0 && rel < 6 && (tag == 0x4294eaea || tag == 0xbba8596a || tag == 0xd30ece65);
                if (!cull && (range->range_type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV
                        || ((!e->res || e->res->xbox_va != va) && e->gpu_va - va >= (256ull << 20)))) continue;
                WARN("EI_VIEW f=%I64u sh=%08x t%u+%u va=%#I64x records=%u stride=%u meta=%x ud=%x,%x,%x,%x kind=%u range=%u bytes=%u res=%#I64x host=%p typed=%p:%I64u tbl=%u\n",
                        cl->dev->dbg_present_count + 1, tag, i, rel,
                        e->gpu_va, e->buffer_records, e->elem_stride, e->slot_meta,
                        cl->cmp_user_data[2], cl->cmp_user_data[3], cl->cmp_user_data[4], cl->cmp_user_data[5],
                        e->kind, range->range_type, e->size_bytes, e->res ? e->res->xbox_va : 0ull,
                        e->res ? e->res->host_res : NULL, e->typed_view.resource, e->typed_view.first_element, cl->cmp_tbl_idx[i]);
            }
        }
    }
}

static void xs_eiprobe_note_compute(struct xs_cmd_list *cl)
{
    static void *volatile seen[4096];
    static LONG uses[4096], lines;
    const struct xs_pso *p = cl->cur_pso;
    const struct xs_desc_heap *h = cl->bound_srv_heap;
    UINT32 i, j, slot;
    char buf[900];
    int o = 0;

    if (!cl->dev || cl->dev->in_3d_world < 2 || !h || !h->entries) return;
    if (xs_eiprobe_pre_tag(xs_blob_tag(&p->cs)))
    {
        if (xs_eiprobe_hash_frame(cl->dev->dbg_present_count + 1)) xs_eiprobe_hash_inputs(cl, h, xs_blob_tag(&p->cs));
        /* the small writable views (counters, argument blocks): what the card holds in front of this dispatch */
        for (i = 0; i < 8; ++i)
        {
            if (cl->cmp_root_kind[i] != 1) continue;
            for (j = 0; j < 20 && cl->dbg_cmp_tbl_idx[i] + j < h->desc.NumDescriptors; ++j)
            {
                const struct xs_desc_entry *e = &h->entries[cl->dbg_cmp_tbl_idx[i] + j];

                if (e->kind != XS_DESC_UAV || !e->gpu_va) continue;
                xs_eiprobe_pre(cl, xs_blob_tag(&p->cs), i, j, e->gpu_va);
            }
        }
    }
    slot = ((UINT32)((UINT_PTR)p >> 4) * 0x9e3779b1u) >> 20;
    for (i = 0; i < 64; ++i, slot = (slot + 1) & 4095)
    {
        if (seen[slot] == p) break;
        if (!seen[slot] && !InterlockedCompareExchangePointer(&seen[slot], (void *)p, NULL)) break;
        if (seen[slot] == p) break;
    }
    if (i == 64) return;
    if (!p->indirect_initializer && InterlockedIncrement(&uses[slot]) > 2) return;
    if (InterlockedIncrement(&lines) > 60000) return;
    buf[0] = 0;
    for (i = 0; i < 8 && o < (int)sizeof(buf) - 100; ++i)
    {
        if (cl->cmp_root_kind[i] != 1) continue;
        for (j = 0; j < 64 && cl->dbg_cmp_tbl_idx[i] + j < h->desc.NumDescriptors && o < (int)sizeof(buf) - 100; ++j)
        {
            const struct xs_desc_entry *e = &h->entries[cl->dbg_cmp_tbl_idx[i] + j];

            if (e->kind != XS_DESC_UAV || (e->res && e->res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)) continue;
            o += snprintf(buf + o, sizeof(buf) - o, " t%u+%u:%I64x/%u@%I64x/%p", i, j, e->gpu_va, (UINT)e->size_bytes,
                    e->res ? e->res->xbox_va : 0, e->res ? (void *)e->res->host_res : NULL);
        }
    }
    WARN("EIP_CS f=%I64u cl=%p sh=%08x init=%u ud=%x,%x,%x,%x,%x,%x%s\n", cl->dev->dbg_present_count + 1, cl,
            xs_blob_tag(&p->cs), (UINT)p->indirect_initializer, cl->cmp_user_data[0], cl->cmp_user_data[1],
            cl->cmp_user_data[2], cl->cmp_user_data[3], cl->cmp_user_data[4], cl->cmp_user_data[5], buf);
}

static void xs_cl_restore_graphics_root_state(struct xs_cmd_list *cl);

/* A draw which never acquired a host PSO is invisible to Vulkan capture.
 * Preserve its guest identity and reason alongside the submitted work. */
static void xs_capture_missing_pso(struct xs_cmd_list *cl, const char *reason)
{
    struct xs_pso *p = cl->cur_pso;

    if (!cl->dev || !cl->dev->capture_present) return;
    WARN("CAPTURE_DROP f=%I64u cl=%p pso=%p reason=%s sh=%08x/%08x ready=%ld timeout=%ld\n",
            cl->dev->dbg_present_count + 1, cl, p, reason,
            xs_blob_tag(p->is_compute ? &p->cs : p->is_mesh ? &p->ms : &p->vs),
            xs_blob_tag(&p->ps), p->compile_done, p->wait_gave_up);
}

static bool ensure_host_pso_bound(struct xs_cmd_list *cl)
{
    ID3D12PipelineState *hp;
    UINT32 quad_mask = 0xf;
    bool want_rect, dynamic;
    if (!cl->host_cl || !cl->cur_pso) return false;
    if (cl->dev && (cl->dev->dump_collect || cl->dev->capture_present)) xs_dump_pass(cl);
    if (cl->cur_pso->is_compute && xs_eiprobe_enabled()) xs_eiprobe_note_compute(cl);
    if (cl->cur_pso->unsafe && xs_shader_strict_mode())
    {
        /* XS_STRICT: never execute shaders with untranslated instructions (stale-register garbage can hang the GPU) */
        static LONG skipped;
        LONG n = InterlockedIncrement(&skipped);
        if (!(n & (n - 1)))
            WARN("XS_STRICT: skipped %ld draw(s)/dispatch(es) using unsafe PSOs so far\n", (long)n);
        xs_capture_missing_pso(cl, "strict");
        return false;
    }
    if (xs_pso_left_out(cl->cur_pso))
    {
        /* a pass that is left out on purpose (see xs_pso_classify): not a dropped draw */
        xs_capture_missing_pso(cl, "excluded");
        if (cl->dev) InterlockedIncrement(&cl->dev->frame_left_out);
        return false;
    }
    {
        /* XS_SKIP_TAGS=<hex tag>[,...] (diagnostic): skip draws/dispatches whose PSO uses one of these shaders */
        static UINT32 skip_tags[128];
        static int n_skip = -1;
        UINT32 t0, t1;
        int k;
        if (n_skip < 0)
        {
            const char *e = XS_GETENV("XS_SKIP_TAGS");
            n_skip = 0;
            while (e && *e && n_skip < 128)
            {
                char *end;
                UINT32 v = (UINT32)strtoul(e, &end, 16);
                if (end == e) break;
                skip_tags[n_skip++] = v;
                e = (*end == ',') ? end + 1 : end;
            }
        }
        if (n_skip)
        {
            const struct xs_pso *p = cl->cur_pso;
            t0 = xs_blob_tag(p->is_compute ? &p->cs : p->is_mesh ? &p->ms : &p->vs);
            t1 = xs_blob_tag(&p->ps);
            for (k = 0; k < n_skip; ++k)
                if (skip_tags[k] == t0 || (t1 && skip_tags[k] == t1)) return false;
        }
    }
    want_rect = (cl->cur_topology == 17u && !cl->cur_pso->is_compute
            && !cl->cur_pso->is_mesh && !cl->cur_pso->has_rect_gs && !cl->cur_pso->gs.data);
    if (cl->disabled_quad_samples && !cl->cur_pso->is_compute && cl->cur_pso->gfx_desc.SampleDesc.Count <= 1)
    {
        UINT64 mask = ~cl->disabled_quad_samples;
        /* Each 2x2 pixel contributes 16 bits. Single-sample draws use bit zero of each group. */
        quad_mask = ((mask >> 0) & 1u) | ((mask >> 15) & 2u) | ((mask >> 30) & 4u) | ((mask >> 45) & 8u);
        if (!quad_mask) return false;
    }

    dynamic = quad_mask < 0xf && cl->cur_pso->rs == cl->cur_gfx_rs && xs_root_sig_enable_quad_mask(cl->cur_gfx_rs);
    hp = quad_mask < 0xf ? xs_pso_materialize_quad(cl->cur_pso, want_rect,
            dynamic ? XS_QUAD_MASK_DYNAMIC : quad_mask) : NULL;
    /* The ordinary pipeline remains usable while a variant is compiling. Change
     * layouts only when the corresponding host pipeline is actually available. */
    if (!cl->cur_pso->is_compute && (dynamic || cl->gfx_quad))
    {
        bool alternate = dynamic && hp && cl->cur_gfx_rs->quad_rs != cl->cur_gfx_rs->host_rs;

        if (cl->gfx_quad != alternate || (alternate && cl->gfx_roots_clobbered))
        {
            cl->gfx_quad = alternate;
            xs_cl_restore_graphics_root_state(cl);
            cl->gfx_roots_clobbered = false;
        }
        if (dynamic && hp)
            cl->dev->set_quad_mask((ID3D12GraphicsCommandList *)cl->host_cl, cl->cur_gfx_rs->quad_rs, quad_mask);
    }
    if (!hp) hp = want_rect ? xs_pso_materialize_rect(cl->cur_pso) : xs_pso_materialize(cl->cur_pso);
    if (!hp)
    {
        xs_capture_missing_pso(cl, "unavailable");
        return false;
    }
    if (cl->bound_host_pso != hp && !cl->compute_batch_count && !cl->mesh_merge.count)
    {
        ID3D12GraphicsCommandList6_SetPipelineState(cl->host_cl, hp);
        cl->bound_host_pso = hp;
    }
    xs_dbg_gfx_probe(cl);
    xs_dbg_page_validate(cl);
    xs_dbg_kind_check(cl);
    xs_cl_checkpoint(cl);
    return true;
}

static void xs_cl_null_root_descs(struct xs_cmd_list *cl, bool compute);

static void xs_cl_invalidate_gfx_root_args(struct xs_cmd_list *cl)
{
    if (!cl->gfx_root_dedup) return;
    cl->gfx_host_constants_valid = 0;
    memset(cl->gfx_host_view_kind, 0, sizeof(cl->gfx_host_view_kind));
}

static bool xs_cl_gfx_root_dedup(const struct xs_cmd_list *cl)
{
    return cl->gfx_root_dedup && !cl->gfx_roots_clobbered
            && cl->cur_gfx_rs && cl->cur_gfx_rs->host_rs;
}

static bool xs_cl_same_gfx_view(struct xs_cmd_list *cl, UINT idx, UINT8 kind, UINT64 value)
{
    if (!xs_cl_gfx_root_dedup(cl) || idx >= ARRAY_SIZE(cl->gfx_host_view) || idx >= cl->cur_gfx_rs->num_params)
        return false;
    if (cl->gfx_host_view_kind[idx] == kind && cl->gfx_host_view[idx] == value)
    {
        cl->gfx_host_writes_skipped++;
        return true;
    }
    cl->gfx_host_view_kind[idx] = kind;
    cl->gfx_host_view[idx] = value;
    return false;
}

static bool xs_cl_same_gfx_constants(struct xs_cmd_list *cl, UINT idx, UINT off, UINT n, const UINT32 *values)
{
    const struct xs_root_param *param;
    UINT64 mask;
    UINT offset;

    if (!n || !xs_cl_gfx_root_dedup(cl) || !cl->cur_gfx_rs->params || idx >= cl->cur_gfx_rs->num_params)
        return false;
    param = &cl->cur_gfx_rs->params[idx];
    if (param->type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS || off >= param->num_dwords
            || n > param->num_dwords - off || param->user_data_offset >= ARRAY_SIZE(cl->gfx_host_constants)
            || off >= ARRAY_SIZE(cl->gfx_host_constants) - param->user_data_offset)
        return false;
    offset = param->user_data_offset + off;
    if (n > ARRAY_SIZE(cl->gfx_host_constants) - offset)
        return false;
    mask = (UINT64_MAX >> (64 - n)) << offset;
    if ((cl->gfx_host_constants_valid & mask) == mask
            && !memcmp(&cl->gfx_host_constants[offset], values, n * sizeof(*values)))
    {
        cl->gfx_host_writes_skipped++;
        return true;
    }
    memcpy(&cl->gfx_host_constants[offset], values, n * sizeof(*values));
    cl->gfx_host_constants_valid |= mask;
    return false;
}

static inline void xs_cl_push_graphics_constants(struct xs_cmd_list *cl, UINT32 index)
{
    const struct xs_root_param *param = &cl->cur_gfx_rs->params[index];

    if (param->num_dwords && param->user_data_offset + param->num_dwords <= ARRAY_SIZE(cl->gfx_user_data))
        ID3D12GraphicsCommandList6_SetGraphicsRoot32BitConstants(cl->host_cl, index,
                param->num_dwords, &cl->gfx_user_data[param->user_data_offset], 0);
}

static void xs_cl_restore_graphics_constants(struct xs_cmd_list *cl)
{
    UINT32 i, count = min(cl->cur_gfx_rs->num_params, ARRAY_SIZE(cl->gfx_root_kind));

    for (i = 0; i < count; ++i)
        if (cl->gfx_root_kind[i] == 2) xs_cl_push_graphics_constants(cl, i);
}

static void xs_cl_restore_graphics_root_state(struct xs_cmd_list *cl)
{
    struct xs_root_sig *rs = cl->cur_gfx_rs;
    UINT32 i, lim;
    xs_cl_invalidate_gfx_root_args(cl);
    if (!cl->host_cl || !rs || !rs->host_rs) return;
    /* A repeated signature bind preserves host arguments. Force their
     * invalidation before replaying the guest state if it is still bound. */
    if (!cl->gfx_counted_root) ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, NULL);
    ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, cl->gfx_quad ? rs->quad_rs : rs->host_rs);
    cl->gfx_counted_root = NULL;
    lim = rs->num_params < 64u ? rs->num_params : 64u;
    for (i = 0; i < lim; ++i)
    {
        switch (cl->gfx_root_kind[i])
        {
            case 1:
            {
                D3D12_GPU_DESCRIPTOR_HANDLE hh;
                hh.ptr = cl->gfx_root_val[i];
                xs_cl_set_host_table(cl, FALSE, i, hh, (cl->gfx_guest_tables & (1ull << i))
                        ? cl->gfx_user_data[rs->params[i].user_data_offset] : UINT_MAX);
                break;
            }
            case 2:
                xs_cl_push_graphics_constants(cl, i);
                break;
            case 3:
                ID3D12GraphicsCommandList6_SetGraphicsRootConstantBufferView(cl->host_cl, i, cl->gfx_root_val[i]);
                break;
            case 4:
                ID3D12GraphicsCommandList6_SetGraphicsRootShaderResourceView(cl->host_cl, i, cl->gfx_root_val[i]);
                break;
            case 5:
                ID3D12GraphicsCommandList6_SetGraphicsRootUnorderedAccessView(cl->host_cl, i, cl->gfx_root_val[i]);
                break;
            default:
                break;
        }
    }
    xs_cl_null_root_descs(cl, false);
}

static void xs_cl_restore_compute_root_state(struct xs_cmd_list *cl)
{
    struct xs_root_sig *rs = cl->cur_cmp_rs;
    UINT32 i, lim;
    if (!cl->host_cl || !rs || !rs->host_rs) return;
    ID3D12GraphicsCommandList6_SetComputeRootSignature(cl->host_cl, NULL);
    ID3D12GraphicsCommandList6_SetComputeRootSignature(cl->host_cl, rs->host_rs);
    lim = rs->num_params < 64u ? rs->num_params : 64u;
    for (i = 0; i < lim; ++i)
    {
        switch (cl->cmp_root_kind[i])
        {
            case 1:
            {
                D3D12_GPU_DESCRIPTOR_HANDLE hh;
                hh.ptr = cl->cmp_root_val[i];
                xs_cl_set_host_table(cl, TRUE, i, hh, (cl->cmp_guest_tables & (1ull << i))
                        ? cl->cmp_user_data[rs->params[i].user_data_offset] : UINT_MAX);
                break;
            }
            case 2:
            {
                const struct xs_root_param *rp = &rs->params[i];
                if (rp->num_dwords && rp->user_data_offset + rp->num_dwords <= 64u)
                    ID3D12GraphicsCommandList6_SetComputeRoot32BitConstants(cl->host_cl, i,
                            rp->num_dwords, &cl->cmp_user_data[rp->user_data_offset], 0);
                break;
            }
            case 3:
                ID3D12GraphicsCommandList6_SetComputeRootConstantBufferView(cl->host_cl, i, cl->cmp_root_val[i]);
                break;
            case 4:
                ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(cl->host_cl, i, cl->cmp_root_val[i]);
                break;
            case 5:
                ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(cl->host_cl, i, cl->cmp_root_val[i]);
                break;
            default:
                break;
        }
    }
    xs_cl_null_root_descs(cl, true);
}

static bool xs_cl_indirect_read_only(const struct xs_cmd_list *cl)
{
    return cl->cur_pso && !cl->cur_pso->is_compute
            && (cl->mesh_merge.count || (cl->bound_host_pso
                    && cl->bound_host_pso == __atomic_load_n(&cl->cur_pso->host_pso, __ATOMIC_RELAXED)))
            && cl->cur_pso->indirect_read_only;
}

static UINT32 root_table_sync_count(const struct xs_root_sig *rs, UINT param_idx, UINT32 def_cnt);
static bool xs_tex_wants_cpu_readback(const struct xs_resource *r);
static void xs_cl_note_tex_readback(struct xs_cmd_list *cl, struct xs_resource *r, D3D12_RESOURCE_STATES state);
static void xs_cl_update_tex_readback_state(struct xs_cmd_list *cl, struct xs_resource *r, D3D12_RESOURCE_STATES state);
static void xs_cl_flush_tex_readbacks(struct xs_cmd_list *cl);

static void xs_cl_sync_bound_tables(struct xs_cmd_list *cl, bool is_compute)
{
    static int s_floor = -1, s_memo = -1;
    const struct xs_root_sig *rs = is_compute ? cl->cur_cmp_rs : cl->cur_gfx_rs;
    struct xs_pso *pso = cl->cur_pso;
    struct xs_desc_heap **tbl_heap = is_compute ? cl->cmp_tbl_heap : cl->gfx_tbl_heap;
    const UINT32 *tbl_idx = is_compute ? cl->cmp_tbl_idx : cl->gfx_tbl_idx;
    struct xs_desc_heap **synced_dh = is_compute ? cl->cmp_synced_dh : cl->gfx_synced_dh;
    UINT32 *synced_idx = is_compute ? cl->cmp_synced_idx : cl->gfx_synced_idx;
    UINT64 (*synced_mask)[XS_PSO_SLOT_WORDS] = is_compute ? cl->cmp_synced_mask : cl->gfx_synced_mask;
    struct xs_pso **synced_pso = is_compute ? &cl->cmp_synced_pso : &cl->gfx_synced_pso;
    UINT32 *dirty_mask = is_compute ? &cl->cmp_tbl_dirty_mask : &cl->gfx_tbl_dirty_mask;
    UINT32 i, limit;
    bool pso_changed, dp;
    LONG64 t_st0;

    if (!cl || !rs) return;
    if (s_floor < 0) s_floor = XS_GETENV("XS_TABLE_SYNC_FLOOR") ? 1 : 0;
    if (s_memo < 0)
    {
        const char *e = XS_GETENV("XS_CL_TABLE_MEMO");
        s_memo = (e && e[0] == '0' && !e[1]) ? 0 : 1;
    }
    pso_changed = (pso != *synced_pso);
    if (!pso_changed && !*dirty_mask) return;
    dp = xs_draw_prof_enabled();
    t_st0 = dp ? xs_ft_now() : 0;

    limit = rs->num_params < XS_PSO_MAX_TABLES ? rs->num_params : XS_PSO_MAX_TABLES;
    for (i = 0; i < limit; ++i)
    {
        struct xs_desc_heap *dh = tbl_heap[i];
        UINT32 desc_idx;
        bool is_dirty = (*dirty_mask & (1u << i)) != 0;

        if (!dh || rs->params[i].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        if (!pso_changed && !is_dirty) continue;
        desc_idx = tbl_idx[i];

        if (!s_floor && pso && pso->is_compute == is_compute && pso->table_slots_known)
        {
            UINT32 max_slot = pso->table_slot_max[i];
            UINT32 pin_cnt = root_table_sync_count(rs, i, 128);
            UINT64 delta_mask[XS_PSO_SLOT_WORDS];
            const UINT64 *sync_mask = pso->table_slot_mask[i];
            UINT32 w;
            bool any_delta = false;

            if (s_memo && !is_dirty && synced_dh[i] == dh && synced_idx[i] == desc_idx)
            {
                if (!max_slot) continue;
                for (w = 0; w < XS_PSO_SLOT_WORDS; ++w)
                {
                    delta_mask[w] = pso->table_slot_mask[i][w] & ~synced_mask[i][w];
                    if (delta_mask[w]) any_delta = true;
                }
                if (!any_delta)
                {
                    if (dp) __atomic_fetch_add(&xs_dp_calls[7], 1, __ATOMIC_RELAXED);
                    continue;
                }
                sync_mask = delta_mask;
            }
            else
            {
                if (pin_cnt)
                {
                    LONG64 t_np = dp ? xs_ft_now() : 0;
                    xs_note_table_pages(cl->host_recording, dh, desc_idx, pin_cnt);
                    if (dp) __atomic_fetch_add(&xs_dp_ticks[4], xs_ft_now() - t_np, __ATOMIC_RELAXED);
                }
                synced_dh[i] = dh;
                synced_idx[i] = desc_idx;
                memset(synced_mask[i], 0, sizeof(synced_mask[i]));
                if (!max_slot) continue;
            }
            xs_stage_context.list = cl;
            xs_desc_sync_mask(cl->dev, dh, desc_idx, sync_mask, max_slot);
            xs_stage_context.list = NULL;
            for (w = 0; w < XS_PSO_SLOT_WORDS; ++w)
            {
                UINT64 bits = sync_mask[w];
                synced_mask[i][w] |= pso->table_slot_mask[i][w];
                while (bits)
                {
                    UINT32 bit = (UINT32)__builtin_ctzll(bits);
                    UINT32 slot = w * 64u + bit;
                    bits &= bits - 1ull;
                    if (slot < max_slot && desc_idx + slot < dh->desc.NumDescriptors)
                    {
                        const struct xs_desc_entry *de = &dh->entries[desc_idx + slot];
                        if (de->kind == XS_DESC_UAV && de->res && xs_tex_wants_cpu_readback(de->res))
                        {
                            __atomic_store_n(&de->res->gpu_written, true, __ATOMIC_RELEASE);
                            xs_cl_note_tex_readback(cl, de->res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        }
                    }
                }
            }
            if (max_slot > pin_cnt)
                xs_note_table_pages(cl->host_recording, dh, desc_idx, max_slot);
            xs_cl_note_table(cl, dh, desc_idx, max_slot);
        }
        else
        {
            UINT32 sync_cnt = root_table_sync_count(rs, i, 128), k, r_idx;
            if (!sync_cnt) continue;
            xs_stage_context.list = cl;
            xs_desc_sync_range(cl->dev, dh, desc_idx, sync_cnt);
            xs_stage_context.list = NULL;
            for (r_idx = 0; r_idx < rs->params[i].num_ranges; ++r_idx)
            {
                const struct xs_root_table_range *rg = &rs->params[i].ranges[r_idx];
                UINT32 r_end;
                if (rg->range_type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV) continue;
                r_end = rg->num_descs == ~0u ? sync_cnt : min(sync_cnt, rg->offset_in_descs + rg->num_descs);
                for (k = rg->offset_in_descs; k < r_end && desc_idx + k < dh->desc.NumDescriptors; ++k)
                {
                    const struct xs_desc_entry *de = &dh->entries[desc_idx + k];
                    if (de->kind == XS_DESC_UAV && de->res && xs_tex_wants_cpu_readback(de->res))
                    {
                        __atomic_store_n(&de->res->gpu_written, true, __ATOMIC_RELEASE);
                        xs_cl_note_tex_readback(cl, de->res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                }
            }
            xs_note_table_pages(cl->host_recording, dh, desc_idx, sync_cnt);
            xs_cl_note_table(cl, dh, desc_idx, sync_cnt);
            synced_dh[i] = dh;
            synced_idx[i] = desc_idx;
            memset(synced_mask[i], 0, sizeof(synced_mask[i]));
            for (k = 0; k < min(sync_cnt, XS_PSO_SLOT_WORDS * 64u); ++k)
                synced_mask[i][k / 64u] |= 1ull << (k % 64u);
        }
    }
    *synced_pso = pso;
    *dirty_mask = 0;
    if (dp)
    {
        __atomic_fetch_add(&xs_dp_ticks[0], xs_ft_now() - t_st0, __ATOMIC_RELAXED);
        __atomic_fetch_add(&xs_dp_calls[0], 1, __ATOMIC_RELAXED);
    }
}

static void xs_cl_prepare_graphics_roots(struct xs_cmd_list *cl)
{
    xs_cl_close_compute_batch(cl);
    xs_cl_close_mesh_merge(cl);
    if (cl->ei_batch.table && !xs_cl_indirect_read_only(cl))
        xs_cl_close_indirect_batch(cl);
    xs_cl_sync_bound_tables(cl, false);
    if (cl->gfx_roots_clobbered)
    {
        xs_cl_restore_graphics_root_state(cl);
        cl->gfx_roots_clobbered = false;
    }
    if (cl->cur_cmp_rs)
        cl->cmp_roots_clobbered = true;
}

static void xs_cl_prepare_compute_roots(struct xs_cmd_list *cl)
{
    xs_cl_close_mesh_merge(cl);
    xs_cl_close_indirect_batch(cl);
    xs_cl_sync_bound_tables(cl, true);
    if (cl->cmp_roots_clobbered)
    {
        xs_cl_restore_compute_root_state(cl);
        cl->cmp_roots_clobbered = false;
    }
    if (cl->cur_gfx_rs)
        cl->gfx_roots_clobbered = true;
}

/* ============================================================================
 * IGraphicsUnknown / ID3D12Object / ID3D12DeviceChild / ID3D12CommandList
 * ============================================================================ */

static HRESULT WINAPI xs_cl_QI(struct xs_cmd_list *cl, REFIID riid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &XS_IID_IGraphicsUnknown)
            || IsEqualGUID(riid, &IID_ID3D12Object) || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12CommandList)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList1)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList2)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList3)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList4)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList5)
            || IsEqualGUID(riid, &IID_ID3D12GraphicsCommandList6)
            || IsEqualGUID(riid, &XS_IID_ID3D12GraphicsCommandList7)
            || IsEqualGUID(riid, &XS_IID_ID3D12GraphicsCommandList8)
            || IsEqualGUID(riid, &XS_IID_ID3D12XboxDmaCommandList))
    {
        InterlockedIncrement(&cl->hdr.m_RefCount);
        *out = cl;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI xs_cl_AddRef(struct xs_cmd_list *cl) { return (ULONG)InterlockedIncrement(&cl->hdr.m_RefCount); }

static ULONG WINAPI xs_cl_Release(struct xs_cmd_list *cl)
{
    ULONG r = (ULONG)InterlockedDecrement(&cl->hdr.m_RefCount);
    if (!r)
    {
        if (cl->indirect_scratch)
        {
            xs_device_retire_host_res(cl->dev, cl->indirect_scratch);
            cl->indirect_scratch = NULL;
        }
        if (cl->dbg_ts_heap) ID3D12QueryHeap_Release(cl->dbg_ts_heap);
        if (cl->dbg_ts_buf) ID3D12Resource_Release(cl->dbg_ts_buf);
        if (cl->dbg_bc_buf) ID3D12Resource_Release(cl->dbg_bc_buf);
        if (cl->ckpt_log) HeapFree(GetProcessHeap(), 0, cl->ckpt_log);
        if (cl->dsig) HeapFree(GetProcessHeap(), 0, cl->dsig);
        if (cl->eip) HeapFree(GetProcessHeap(), 0, cl->eip);
        if (cl->eipp) HeapFree(GetProcessHeap(), 0, cl->eipp);
        if (cl->dw) HeapFree(GetProcessHeap(), 0, cl->dw);
        xs_readbacks_release(cl->rb, cl->rb_count);
        if (cl->rb) HeapFree(GetProcessHeap(), 0, cl->rb);
        while (cl->part_count)
            xs_device_put_host_list(cl->dev, cl->parts[--cl->part_count].recording);
        if (cl->parts) HeapFree(GetProcessHeap(), 0, cl->parts);
        HeapFree(GetProcessHeap(), 0, cl->indexed_reset.streams);
        if (cl->waits) HeapFree(GetProcessHeap(), 0, cl->waits);
        if (cl->stg) HeapFree(GetProcessHeap(), 0, cl->stg);
        if (cl->tbl) HeapFree(GetProcessHeap(), 0, cl->tbl);
        if (cl->sref) HeapFree(GetProcessHeap(), 0, cl->sref);
        if (cl->sref_idx) HeapFree(GetProcessHeap(), 0, cl->sref_idx);
        if (cl->defer_imgs) HeapFree(GetProcessHeap(), 0, cl->defer_imgs);
        if (cl->dev && cl->dev->dlssg && cl->host_recording)
            xs_dlssg_on_recording_reset(cl->dev, cl->host_recording);
        xs_device_put_host_list(cl->is_recording ? NULL : cl->dev, cl->host_recording);
        xs_priv_destroy(&cl->priv);
        xs_device_release(cl->dev);
        HeapFree(GetProcessHeap(), 0, cl);
    }
    return r;
}

static HRESULT WINAPI xs_cl_GetPrivateData(struct xs_cmd_list *cl, REFGUID g, UINT *sz, void *d) { return xs_priv_get(&cl->priv, g, sz, d); }
static HRESULT WINAPI xs_cl_SetPrivateData(struct xs_cmd_list *cl, REFGUID g, UINT sz, const void *d) { return xs_priv_set(&cl->priv, g, sz, d); }
static HRESULT WINAPI xs_cl_SetPrivateDataInterface(struct xs_cmd_list *cl, REFGUID g, const IUnknown *d) { return xs_priv_set_iface(&cl->priv, g, d); }
static HRESULT WINAPI xs_cl_SetName(struct xs_cmd_list *cl, LPCWSTR n) { if (cl->host_cl && n) ID3D12GraphicsCommandList6_SetName(cl->host_cl, n); return S_OK; }
static void WINAPI xs_cl_GetDevice(struct xs_cmd_list *cl, REFIID riid, void **out) { if (out) { xs_device_addref(cl->dev); *out = cl->dev; } }
static D3D12_COMMAND_LIST_TYPE WINAPI xs_cl_GetType(struct xs_cmd_list *cl) { return cl->m_Type; }

/* ============================================================================
 * Core GraphicsCommandList Methods [9..61]
 * ============================================================================ */

static void dbg_bc_mark(struct xs_cmd_list *cl, UINT32 idx);
static void xs_cl_leave_scratch(struct xs_cmd_list *cl);
/* XS_BREADCRUMB sub-marker: 0x10000 + current_op*16 + site */
#define dbg_bc_site(cl, site) do { if ((cl)->dbg_bc_buf) dbg_bc_mark((cl), 0x10000u + ((cl)->dbg_op_count & 0x3ffu) * 16u + (site)); } while (0)

static void xs_cl_finish_indexed_job(struct xs_cmd_list *cl);

static HRESULT xs_cl_Close_i(struct xs_cmd_list *cl)
{
    xs_cl_finish_indexed_job(cl);
    xs_cl_eiw_close(cl);
    xs_cl_close_compute_batch(cl);
    xs_cl_close_mesh_merge(cl);
    xs_cl_flush_deferred_barriers(cl);
    xs_cl_flush_tex_readbacks(cl);
    xs_flush_linear_copies(cl);
    memset(cl->indirect_recent_sources, 0, sizeof(cl->indirect_recent_sources));
    xs_cl_leave_scratch(cl);
    if (cl->eip_done < cl->eip_count) xs_eiprobe_capture(cl);
    if (cl->dbg_op_count) dbg_bc_mark(cl, cl->dbg_op_count);
    if (cl->host_cl && cl->dbg_ts_count && cl->dbg_ts_heap && cl->dbg_ts_buf)
    {
        ID3D12GraphicsCommandList6_EndQuery(cl->host_cl, cl->dbg_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, cl->dbg_ts_count);
        ID3D12GraphicsCommandList6_ResolveQueryData(cl->host_cl, cl->dbg_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP,
                0, cl->dbg_ts_count + 1, cl->dbg_ts_buf, 0);
    }
    cl->is_recording = false;
    xs_cl_checkpoint_flush(cl);
    /* The console's Close does not fail for state a PC host rejects, and the title's code is not written for a
     * failure here: report host failures in the log, never to the title. */
    if (cl->host_cl)
    {
        HRESULT hr = cl->host_recording ? xs_host_list_close(cl->host_recording)
                : ID3D12GraphicsCommandList6_Close(cl->host_cl);
        if (FAILED(hr))
        {
            static LONG s_logs;
            if (InterlockedIncrement(&s_logs) <= 20)
                ERR("host command list %p did not close: hr=%#x (serial %#x, %u ops)\n", cl, (unsigned)hr,
                        cl->ckpt_serial, cl->dbg_op_count);
        }
    }
    return S_OK;
}

static HRESULT WINAPI xs_cl_Close(struct xs_cmd_list *cl)
{
    LONG64 ft0 = xs_ft_now();
    HRESULT r = xs_cl_Close_i(cl);
    xs_ft_add(XS_FT_CLOSE, ft0);
    if (cl->gfx_host_writes_skipped)
    {
        InterlockedExchangeAdd(&xs_ft_calls[XS_FT_GFX_ROOT_SKIP], cl->gfx_host_writes_skipped);
        cl->gfx_host_writes_skipped = 0;
    }
    if (cl->dev)
    {
        if (cl->hud_draws)      { __atomic_fetch_add(&cl->dev->hud_draws,      (LONG)cl->hud_draws,      __ATOMIC_RELAXED); cl->hud_draws = 0; }
        if (cl->hud_dispatches) { __atomic_fetch_add(&cl->dev->hud_dispatches, (LONG)cl->hud_dispatches, __ATOMIC_RELAXED); cl->hud_dispatches = 0; }
        if (cl->hud_meshes)     { __atomic_fetch_add(&cl->dev->hud_meshes,     (LONG)cl->hud_meshes,     __ATOMIC_RELAXED); cl->hud_meshes = 0; }
        if (cl->hud_indirects)  { __atomic_fetch_add(&cl->dev->hud_indirects,  (LONG)cl->hud_indirects,  __ATOMIC_RELAXED); cl->hud_indirects = 0; }
        if (cl->hud_pso_binds)  { __atomic_fetch_add(&cl->dev->hud_pso_binds,  (LONG)cl->hud_pso_binds,  __ATOMIC_RELAXED); cl->hud_pso_binds = 0; }
        if (cl->hud_barriers)   { __atomic_fetch_add(&cl->dev->hud_barriers,   (LONG)cl->hud_barriers,   __ATOMIC_RELAXED); cl->hud_barriers = 0; }
        if (cl->hud_copies)     { __atomic_fetch_add(&cl->dev->hud_copies,     (LONG)cl->hud_copies,     __ATOMIC_RELAXED); cl->hud_copies = 0; }
    }
    return r;
}

static HRESULT WINAPI xs_cl_Reset(struct xs_cmd_list *cl, struct xs_cmd_alloc *alloc, struct xs_pso *init_pso)
{
    ID3D12PipelineState *host_pso = NULL;
    HRESULT hr;
    if (!alloc || alloc->host_type != cl->host_type) return E_INVALIDARG;
    xs_cl_eiw_close(cl);
    memset(cl->indirect_recent_sources, 0, sizeof(cl->indirect_recent_sources));
    cl->indirect_predicated = false;
    cl->alloc = alloc;
    cl->rt_scratch = cl->rt_scratch_size = 0;
    cl->cur_pso = init_pso;
    cl->cur_gfx_rs = NULL;
    cl->cur_cmp_rs = NULL;
    cl->bound_srv_heap = NULL;
    cl->bound_smp_heap = NULL;
    cl->gfx_ud_dirty = false;
    cl->cmp_ud_dirty = false;
    cl->bound_host_pso = NULL;
    cl->disabled_quad_samples = 0;
    cl->cur_topology = 0;
    cl->tex_rb_count = 0;
    cl->cur_viewport_count = 0;
    cl->cur_scissor_count = 0;
    cl->cur_host_rtv_count = 0;
    cl->cur_host_rtv_single = FALSE;
    cl->cur_has_host_dsv = false;
    memset(cl->gfx_tbl_heap, 0, sizeof(cl->gfx_tbl_heap));
    memset(cl->cmp_tbl_heap, 0, sizeof(cl->cmp_tbl_heap));
    memset(cl->gfx_synced_dh, 0, sizeof(cl->gfx_synced_dh));
    memset(cl->cmp_synced_dh, 0, sizeof(cl->cmp_synced_dh));
    cl->gfx_synced_pso = NULL;
    cl->cmp_synced_pso = NULL;
    cl->gfx_tbl_dirty_mask = 0;
    cl->cmp_tbl_dirty_mask = 0;
    cl->dump_nrt = 0;
    cl->dump_ds = NULL;
    cl->dump_logged_pso = NULL;
    cl->host_ib_set = false;
    cl->cur_ib_xbox_va = 0;
    cl->cur_ib_valid = false;
    cl->cur_vb_mask = 0;
    cl->cur_blend_factor_set = false;
    cl->cur_stencil_ref_set = false;
    cl->cur_depth_bounds_set = false;
    /* A deferred submission keeps its own reference to these pieces. */
    while (cl->part_count)
        xs_device_put_host_list(cl->dev, cl->parts[--cl->part_count].recording);
    cl->wait_count = 0;
    cl->cur_wait_begin = 0;
    cl->part_work = false;
    cl->part_wait_barrier = false;
    if (cl->dbg_ts_count && cl->dbg_ts_buf && XS_GETENV("XS_OP_TIMING_ASYNC"))
        xs_opt_collect_async_cl(cl);
    cl->dbg_ts_count = 0;
    cl->dbg_op_count = 0;
    cl->dw_count = 0;
    xs_readbacks_release(cl->rb, cl->rb_count);
    cl->rb_count = 0;
    cl->tex_rb_count = 0;
    memset(&cl->ib_read_epoch, 0, sizeof(cl->ib_read_epoch));
    cl->ib_readable = 0;
    cl->stg_count = 0;
    cl->tbl_count = 0;
    xs_cl_sref_reset(cl);
    cl->twin_last_res = NULL;
    cl->dsig_count = 0;
    cl->eip_count = 0;
    cl->eipp_count = 0;
    cl->eip_done = 0;
    cl->hud_draws = 0;
    cl->hud_dispatches = 0;
    cl->hud_meshes = 0;
    cl->hud_indirects = 0;
    cl->cull_record_count = 0;
    cl->indexed_reset.upload = NULL;
    cl->hud_pso_binds = 0;
    cl->hud_barriers = 0;
    cl->hud_copies = 0;
    xs_cl_forget_uav_barrier(cl);
    cl->defer_bar_active = false;
    cl->defer_mem_sb = 0;
    cl->defer_mem_sa = 0;
    cl->defer_mem_ab = 0x80000000u;
    cl->defer_mem_aa = 0x80000000u;
    cl->defer_img_n = 0;
    {
        static LONG ckpt_serial;
        cl->ckpt_serial = (UINT32)InterlockedIncrement(&ckpt_serial);
        cl->ckpt_count = 0;
        cl->ckpt_len = 0;
    }
    cl->indirect_scratch_used = 0;
    xs_cl_invalidate_gfx_root_args(cl);
    cl->gfx_roots_clobbered = false;
    cl->cmp_roots_clobbered = false;
    cl->gfx_counted_root = NULL;
    cl->gfx_quad = false;
    memset(cl->gfx_user_data, 0, sizeof(cl->gfx_user_data));
    memset(cl->cmp_user_data, 0, sizeof(cl->cmp_user_data));
    cl->gfx_guest_tables = cl->cmp_guest_tables = 0;
    cl->compute_paged_tables = 0;
    cl->compute_batch_count = 0;
    cl->bar_seen_gfx = true;
    cl->bar_seen_cmp = true;
    cl->mesh_merge_tables = 0;
    cl->mesh_merge_heap_mask = 0;
    cl->mesh_merge_runs = cl->mesh_merge_appended = 0;
    memset(cl->gfx_root_kind, 0, sizeof(cl->gfx_root_kind));
    memset(cl->gfx_root_val, 0, sizeof(cl->gfx_root_val));
    memset(cl->cmp_root_kind, 0, sizeof(cl->cmp_root_kind));
    memset(cl->cmp_root_val, 0, sizeof(cl->cmp_root_val));

    if (init_pso && init_pso->host_pso)
    {
        host_pso = init_pso->host_pso;
        cl->bound_host_pso = init_pso->host_pso;
    }
    if (!cl->host_recording || ReadAcquire(&cl->host_recording->refcount) > 1)
    {
        struct xs_host_list *old = cl->host_recording;

        /* A pending submission still needs the old closed recording. */
        hr = xs_device_open_host_list(cl->dev, cl->host_type, alloc, host_pso, &cl->host_recording);
        cl->host_cl = cl->host_recording ? cl->host_recording->list : NULL;
        xs_device_put_host_list(cl->dev, old);
    }
    else
    {
        /* the recording starts over: so do the ring pages its tables bind */
        hr = xs_host_list_reopen(cl->dev, cl->host_type, alloc, host_pso, cl->host_recording);
    }
    if (SUCCEEDED(hr)) cl->is_recording = true;
    else
    {
        /* as for Close: the console's Reset succeeds with a valid allocator (ResetX asserts on failure) */
        static LONG s_logs;
        if (InterlockedIncrement(&s_logs) <= 20)
            ERR("host command list %p did not reset: hr=%#x\n", cl, (unsigned)hr);
    }
    return S_OK;
}

static void WINAPI xs_cl_ClearState(struct xs_cmd_list *cl, struct xs_pso *pso)
{
    xs_cl_finish_indexed_job(cl);
    xs_cl_eiw_close(cl);
    xs_cl_flush_deferred_barriers(cl);
    if (cl->gfx_counted_root && cl->host_cl && cl->cur_gfx_rs)
        ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, cl->cur_gfx_rs->host_rs);
    cl->gfx_counted_root = NULL;
    cl->gfx_quad = false;
    cl->cur_pso = pso;
    cl->cull_record_count = 0;
    cl->cur_gfx_rs = NULL;
    cl->cur_cmp_rs = NULL;
    cl->bound_srv_heap = NULL;
    cl->bound_smp_heap = NULL;
    cl->bound_host_pso = NULL;
    cl->disabled_quad_samples = 0;
    cl->cur_topology = 0;
    cl->tex_rb_count = 0;
    xs_cl_invalidate_gfx_root_args(cl);
    cl->gfx_roots_clobbered = false;
    cl->cmp_roots_clobbered = false;
    cl->gfx_guest_tables = cl->cmp_guest_tables = 0;
    cl->compute_paged_tables = 0;
    cl->compute_batch_count = 0;
    cl->bar_seen_gfx = true;
    cl->bar_seen_cmp = true;
    cl->mesh_merge_tables = 0;
    cl->mesh_merge_heap_mask = 0;
    memset(cl->gfx_root_kind, 0, sizeof(cl->gfx_root_kind));
    memset(cl->gfx_root_val, 0, sizeof(cl->gfx_root_val));
    memset(cl->cmp_root_kind, 0, sizeof(cl->cmp_root_kind));
    memset(cl->cmp_root_val, 0, sizeof(cl->cmp_root_val));
    memset(cl->gfx_tbl_heap, 0, sizeof(cl->gfx_tbl_heap));
    memset(cl->cmp_tbl_heap, 0, sizeof(cl->cmp_tbl_heap));
    memset(cl->gfx_synced_dh, 0, sizeof(cl->gfx_synced_dh));
    memset(cl->cmp_synced_dh, 0, sizeof(cl->cmp_synced_dh));
    cl->gfx_synced_pso = NULL;
    cl->cmp_synced_pso = NULL;
    cl->gfx_tbl_dirty_mask = 0;
    cl->cmp_tbl_dirty_mask = 0;
    if (cl->host_cl)
        ID3D12GraphicsCommandList6_ClearState(cl->host_cl, pso ? pso->host_pso : NULL);
}

static UINT32 root_table_sync_count(const struct xs_root_sig *rs, UINT param_idx, UINT32 def_cnt)
{
    UINT32 max_end = def_cnt;
    static int floor_cnt = -1;
    if (floor_cnt < 0) floor_cnt = XS_GETENV("XS_TABLE_SYNC_FLOOR") ? 1 : 0;
    if (rs && param_idx < rs->num_params && rs->params[param_idx].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
    {
        const struct xs_root_param *rp = &rs->params[param_idx];
        /* Use table_sync_end computed across ALL declared descriptor ranges (not clamped to 16).
         * XS_TABLE_SYNC_FLOOR=1: keep the def_cnt minimum floor. */
        if (!floor_cnt && rp->num_ranges) max_end = 0;
        if (rp->table_sync_end > max_end) max_end = rp->table_sync_end;
    }
    if (max_end > XS_DESC_MAX_SYNC_SLOTS) max_end = XS_DESC_MAX_SYNC_SLOTS;
    return max_end;
}

static bool xs_cl_should_dump(const struct xs_cmd_list *cl)
{
    static int s_init = 0;
    static UINT64 s_frames[8];
    static UINT s_nframes = 0;
    UINT64 cur;
    UINT i;
    if (!cl || !cl->dev) return false;
    if (!s_init)
    {
        const char *env = XS_GETENV("XS_DUMP_FRAME");
        if (env && *env)
        {
            const char *p = env;
            while (*p && s_nframes < ARRAY_SIZE(s_frames))
            {
                char *end = NULL;
                unsigned long long v = strtoull(p, &end, 10);
                if (end && end != p) s_frames[s_nframes++] = (UINT64)v;
                if (!end || !*end) break;
                p = (*end == ',') ? end + 1 : end;
            }
        }
        s_init = 1;
    }
    if (!s_nframes) return false;
    cur = cl->dev->dbg_present_count;
    for (i = 0; i < s_nframes; ++i)
        if (cur == s_frames[i]) return true;
    return false;
}

static UINT32 xs_quick_blob_tag(const void *p, SIZE_T sz)
{
    const BYTE *b = (const BYTE *)p;
    UINT32 h = 2166136261u;
    SIZE_T i;
    if (!b || !sz) return 0;
    for (i = 0; i < sz; ++i) { h ^= b[i]; h *= 16777619u; }
    return h;
}

/* XS_BREADCRUMB (debug): after all prior GPU work completes, store "idx" into a host-visible marker. */
static ID3D12Resource *dbg_bc_src;
static void dbg_bc_mark(struct xs_cmd_list *cl, UINT32 idx)
{
    static int s_bc = -1;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC rd;
    D3D12_RESOURCE_BARRIER b;

    if (s_bc < 0) s_bc = XS_GETENV("XS_BREADCRUMB") ? 1 : 0;
    if (!s_bc || !cl->host_cl || !cl->dev->host_dev || cl->m_Type == D3D12_COMMAND_LIST_TYPE_COPY) return;
    memset(&rd, 0, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    memset(&hp, 0, sizeof(hp));
    if (!dbg_bc_src)
    {
        ID3D12Resource *r = NULL;
        UINT32 *p, k;
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        rd.Width = 0x14100 * sizeof(UINT32);
        if (SUCCEEDED(ID3D12Device2_CreateCommittedResource(cl->dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&r))
                && SUCCEEDED(ID3D12Resource_Map(r, 0, NULL, (void **)&p)))
        {
            for (k = 0; k < 0x14100; ++k) p[k] = k;
            ID3D12Resource_Unmap(r, 0, NULL);
            if (InterlockedCompareExchangePointer((void **)&dbg_bc_src, r, NULL)) ID3D12Resource_Release(r);
        }
        else if (r) ID3D12Resource_Release(r);
    }
    if (!cl->dbg_bc_buf)
    {
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        rd.Width = 16 + 1024 * 16; /* [0]=breadcrumb, [16 + op*16]=clamped indirect args of op */
        ID3D12Device2_CreateCommittedResource(cl->dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&cl->dbg_bc_buf);
    }
    if (!dbg_bc_src || !cl->dbg_bc_buf || idx >= 0x14100) return;
    memset(&b, 0, sizeof(b));
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &b);
    ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, cl->dbg_bc_buf, 0, dbg_bc_src, idx * sizeof(UINT32), sizeof(UINT32));
}

void xs_cl_dbg_poison_breadcrumb(struct xs_cmd_list *cl)
{
    UINT32 *p = NULL;
    D3D12_RANGE rr = {0, 0};
    if (cl->dbg_bc_buf && SUCCEEDED(ID3D12Resource_Map(cl->dbg_bc_buf, 0, &rr, (void **)&p)) && p)
    {
        *(volatile UINT32 *)p = 0xdeadbeefu;
        rr.End = sizeof(UINT32);
        ID3D12Resource_Unmap(cl->dbg_bc_buf, 0, &rr);
    }
}

UINT32 xs_cl_dbg_read_breadcrumb(struct xs_cmd_list *cl)
{
    UINT32 *p = NULL, v = ~0u, k;
    D3D12_RANGE rr = {0, 16 + 1024 * 16};
    if (cl->dbg_bc_buf && SUCCEEDED(ID3D12Resource_Map(cl->dbg_bc_buf, 0, &rr, (void **)&p)) && p)
    {
        v = *(volatile UINT32 *)p;
        for (k = 0; k < cl->dbg_op_count && k < 1024; ++k)
        {
            const UINT32 *a = p + 4 + k * 4;
            if (cl->dbg_ops[k].kind != 'E') continue;
            if ((k + 4 >= v && k <= v + 1) || a[0] > 4096 || a[1] > 4096)
                WARN("  EI_ARGS op[%u]%s: %u %u %u\n", k, k == v ? " <== HUNG" : "", a[0], a[1], a[2]);
        }
        rr.End = 0;
        ID3D12Resource_Unmap(cl->dbg_bc_buf, 0, &rr);
    }
    return v;
}

static void dbg_ts_mark(struct xs_cmd_list *cl, UINT32 idx)
{
    static int s_ts = -1, s_ts_async = -1;
        if (s_ts < 0) s_ts = XS_GETENV("XS_OP_TIMING") ? 1 : 0;
        if (s_ts_async < 0) { const char *e = XS_GETENV("XS_OP_TIMING_ASYNC"); s_ts_async = e ? atoi(e) : 0; }
        if ((s_ts || (s_ts_async > 0 && cl->dev && cl->dev->dbg_present_count >= (UINT64)s_ts_async))
                && cl->host_cl && cl->dev->host_dev && cl->m_Type != D3D12_COMMAND_LIST_TYPE_COPY
                && idx == cl->dbg_ts_count)
        {
            if (!cl->dbg_ts_heap)
            {
                D3D12_QUERY_HEAP_DESC qd;
                memset(&qd, 0, sizeof(qd));
                qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                qd.Count = ARRAY_SIZE(cl->dbg_ops) + 1;
                ID3D12Device2_CreateQueryHeap(cl->dev->host_dev, &qd, &IID_ID3D12QueryHeap, (void **)&cl->dbg_ts_heap);
            }
            if (!cl->dbg_ts_buf)
            {
                D3D12_HEAP_PROPERTIES hp;
                D3D12_RESOURCE_DESC rd;
                memset(&hp, 0, sizeof(hp));
                hp.Type = D3D12_HEAP_TYPE_READBACK;
                memset(&rd, 0, sizeof(rd));
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = (ARRAY_SIZE(cl->dbg_ops) + 1) * sizeof(UINT64);
                rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                ID3D12Device2_CreateCommittedResource(cl->dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&cl->dbg_ts_buf);
            }
            if (cl->dbg_ts_heap && cl->dbg_ts_buf)
            {
                ID3D12GraphicsCommandList6_EndQuery(cl->host_cl, cl->dbg_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, idx);
                cl->dbg_ts_count = idx + 1;
            }
        }
}

static void dbg_record_op(struct xs_cmd_list *cl, char kind, UINT32 a, UINT32 b, UINT32 c_arg)
{
    static int s_sync = -1;
    if (cl)
    {
        xs_cl_flush_deferred_barriers(cl);
        cl->ckpt_args[0] = a; cl->ckpt_args[1] = b; cl->ckpt_args[2] = c_arg;
        cl->part_work = true; cl->part_wait_barrier = false;
        xs_cl_forget_uav_barrier(cl);
        if (kind == 'C' || (kind == 'E' && cl->cur_pso && cl->cur_pso->is_compute))
            cl->bar_seen_cmp = true;
        else
            cl->bar_seen_gfx = true;
    }
    if (s_sync < 0) s_sync = (XS_GETENV("XS_SYNC_CL") || XS_GETENV("XS_CUT_DIRECT") || XS_GETENV("XS_REC_OPS") || XS_GETENV("XS_OP_TIMING_ASYNC")) ? 1 : 0;
    if (!s_sync || !cl || cl->dbg_op_count >= ARRAY_SIZE(cl->dbg_ops)) return;
    {
        UINT32 idx = cl->dbg_op_count++;
        const struct xs_pso *p = cl->cur_pso;
        const struct xs_shader_blob *b0 = NULL, *b1 = NULL;
        UINT32 h0 = 0, h1 = 0;
        if (p)
        {
            if (p->is_compute) b0 = &p->cs;
            else if (p->is_mesh) { b0 = &p->ms; b1 = &p->ps; }
            else { b0 = &p->vs; b1 = &p->ps; }
        }
        if (b0 && b0->data && b0->size >= 20)
        {
            const BYTE *p0 = (const BYTE *)b0->data;
            h0 = ((UINT32)p0[4] << 24) | ((UINT32)p0[5] << 16) | ((UINT32)p0[6] << 8) | p0[7];
        }
        if (b1 && b1->data && b1->size >= 20)
        {
            const BYTE *p1 = (const BYTE *)b1->data;
            h1 = ((UINT32)p1[4] << 24) | ((UINT32)p1[5] << 16) | ((UINT32)p1[6] << 8) | p1[7];
        }
        cl->dbg_ops[idx].kind = kind;
        cl->dbg_ops[idx].a = a;
        cl->dbg_ops[idx].b = b;
        cl->dbg_ops[idx].c = c_arg;
        cl->dbg_ops[idx].h0 = h0;
        cl->dbg_ops[idx].h1 = h1;
        cl->dbg_ops[idx].sz0 = b0 ? (UINT32)b0->size : 0;
        cl->dbg_ops[idx].sz1 = b1 ? (UINT32)b1->size : 0;
        cl->dbg_ops[idx].name[0] = '\0';
        if (b0 && b0->data && b0->size >= 40)
        {
            const BYTE *p0 = (const BYTE *)b0->data;
            SIZE_T lim = b0->size < 2048 ? b0->size : 2048, pos;
            for (pos = 0; pos + 4 < lim; ++pos)
            {
                if ((p0[pos] == 'C' || p0[pos] == 'V' || p0[pos] == 'P' || p0[pos] == 'M')
                        && p0[pos + 1] == 'S' && p0[pos + 2] == '_')
                {
                    UINT n = 0;
                    while (n < 47 && pos + n < lim && p0[pos + n] >= 32 && p0[pos + n] < 127)
                    {
                        cl->dbg_ops[idx].name[n] = (char)p0[pos + n];
                        n++;
                    }
                    cl->dbg_ops[idx].name[n] = '\0';
                    break;
                }
            }
        }
        dbg_ts_mark(cl, idx);
        dbg_bc_mark(cl, idx);
    }
}

static bool xs_cut_q2_op(struct xs_cmd_list *cl, bool is_indirect, UINT indirect_kind);

static void xs_cl_DrawInstanced_i(struct xs_cmd_list *cl, UINT vc, UINT ic, UINT sv, UINT si)
{
    if (xs_cl_should_dump(cl))
    {
        const struct xs_pso *p = cl->cur_pso;
        WARN("FDUMP[%I64u] DrawInstanced vc=%u ic=%u sv=%u si=%u topo=%u pso=%p vs=%08x(%Iu) ps=%08x(%Iu) depth=%u/%u sten=%u/%#x/%#x/%u blend=%u/%u/%u cull=%u nrt=%u rtf0=%u dsvf=%u il=%u\n",
                cl->dev->dbg_present_count, vc, ic, sv, si, (UINT)cl->cur_topology, p,
                p ? xs_quick_blob_tag(p->vs.data, p->vs.size) : 0u, p ? p->vs.size : 0,
                p ? xs_quick_blob_tag(p->ps.data, p->ps.size) : 0u, p ? p->ps.size : 0,
                p ? (UINT)p->gfx_desc.DepthStencilState.DepthEnable : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.DepthFunc : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.StencilEnable : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.StencilReadMask : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.StencilWriteMask : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.FrontFace.StencilFunc : 0u,
                p ? (UINT)p->gfx_desc.BlendState.RenderTarget[0].BlendEnable : 0u,
                p ? (UINT)p->gfx_desc.BlendState.RenderTarget[0].SrcBlend : 0u,
                p ? (UINT)p->gfx_desc.BlendState.RenderTarget[0].DestBlend : 0u,
                p ? (UINT)p->gfx_desc.RasterizerState.CullMode : 0u,
                p ? p->gfx_desc.NumRenderTargets : 0u,
                p ? (UINT)p->gfx_desc.RTVFormats[0] : 0u,
                p ? (UINT)p->gfx_desc.DSVFormat : 0u,
                p ? p->num_input_elems : 0u);
        if (cl->cur_vb_xbox_vas[0] && cl->cur_vbs[0].StrideInBytes >= 12 && vc >= 3 && vc <= 6)
        {
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery((LPCVOID)(uintptr_t)cl->cur_vb_xbox_vas[0], &mbi, sizeof(mbi)) == sizeof(mbi)
                    && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
            {
                const BYTE *vb = (const BYTE *)(uintptr_t)cl->cur_vb_xbox_vas[0];
                UINT st = cl->cur_vbs[0].StrideInBytes, vi;
                for (vi = 0; vi < vc && (UINT64)(sv + vi + 1) * st <= cl->cur_vbs[0].SizeInBytes; ++vi)
                {
                    float f[6] = {0};
                    UINT nf = st / 4;
                    if (nf > 6) nf = 6;
                    memcpy(f, vb + (UINT64)(sv + vi) * st, nf * 4);
                    WARN("  FDUMP IVERT[%u]: (%.4g, %.4g, %.4g, %.4g, %.4g, %.4g)\n",
                            vi, f[0], f[1], f[2], f[3], f[4], f[5]);
                }
            }
        }
    }
    dbg_record_op(cl, 'D', vc, ic, sv);
    xs_cl_prepare_graphics_roots(cl);
    if (ensure_host_pso_bound(cl))
    {
        UINT32 event = cl->dev->capture_present ? xs_pass_begin(cl, "draw", NULL, 0, 0, vc, ic, sv) : 0;
        ID3D12GraphicsCommandList6_DrawInstanced(cl->host_cl, vc, ic, sv, si);
        if (event) xs_pass_end(cl, event);
        if (cl->dev->dlssg && cl->cur_pso && cl->cur_pso->is_dlssg_hudless_pso)
            xs_dlssg_on_hudless_draw(cl);
    }
}

static inline LONG64 xs_draw_timing_begin(void)
{
    static __thread struct xs_ft_sampler timing;

    return xs_ft_sample_begin(XS_FT_DRAW, &timing);
}

/* XS_EI_PROBE: note a single-record indirect execution of the title in its list. */
void xs_eiprobe_note(struct xs_cmd_list *cl, struct xs_resource *arg, UINT64 aoff, UINT32 kind)
{
    const struct xs_pso *pso = cl->cur_pso;
    struct xs_eiprobe_ent *e;

    if (!pso || !arg || !arg->xbox_va) return;
    if (cl->eip_count == cl->eip_cap)
    {
        UINT32 cap = cl->eip_cap ? cl->eip_cap * 2 : 256;

        e = cl->eip ? HeapReAlloc(GetProcessHeap(), 0, cl->eip, cap * sizeof(*e))
                : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*e));
        if (!e) return;
        cl->eip = e;
        cl->eip_cap = cap;
    }
    e = &cl->eip[cl->eip_count++];
    e->va = arg->xbox_va;
    e->aoff = aoff;
    e->kind = kind;
    e->buf = 0;
    e->slot = e->gen = 0;
    e->at = ~0u;
    e->host = NULL;
    e->host_off = 0;
    if (arg->host_res && arg->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        /* the title's buffer may be a slice of a pooled host buffer: host_va tells where */
        D3D12_GPU_VIRTUAL_ADDRESS base = ID3D12Resource_GetGPUVirtualAddress(arg->host_res);
        D3D12_RESOURCE_DESC hd = ID3D12Resource_GetDesc(arg->host_res);
        UINT64 off = ((arg->host_va && base && arg->host_va >= base) ? arg->host_va - base : 0) + aoff;

        if (off + 32 <= hd.Width)
        {
            e->host = arg->host_res;
            e->host_off = off;
        }
    }
    if (pso->is_compute) e->key = (UINT64)xs_blob_tag(&pso->cs) << 32;
    else e->key = (UINT64)(pso->ms.data ? xs_blob_tag(&pso->ms) : xs_blob_tag(&pso->vs)) << 32 | xs_blob_tag(&pso->ps);
}

/* XS_DRAW_SIG: count a call of the title in its list, by the shaders bound and the kind of call. */
void xs_drawsig_note(struct xs_cmd_list *cl, char kind, UINT64 units)
{
    const struct xs_pso *pso = cl->cur_pso;
    struct xs_drawsig_ent *e;
    UINT64 key;
    UINT32 i;

    if (!xs_drawsig_enabled()) return;
    if (!pso) key = 0;
    else if (pso->is_compute) key = (UINT64)xs_blob_tag(&pso->cs) << 32;
    else key = (UINT64)(pso->ms.data ? xs_blob_tag(&pso->ms) : xs_blob_tag(&pso->vs)) << 32 | xs_blob_tag(&pso->ps);
    i = cl->dsig_last;
    if (i >= cl->dsig_count || cl->dsig[i].key != key || cl->dsig[i].kind != (UINT32)kind)
    {
        for (i = 0; i < cl->dsig_count; ++i)
            if (cl->dsig[i].key == key && cl->dsig[i].kind == (UINT32)kind) break;
        if (i == cl->dsig_count)
        {
            if (cl->dsig_count == cl->dsig_cap)
            {
                UINT32 cap = cl->dsig_cap ? cl->dsig_cap * 2 : 64;

                e = cl->dsig ? HeapReAlloc(GetProcessHeap(), 0, cl->dsig, cap * sizeof(*e))
                        : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*e));
                if (!e) return;
                cl->dsig = e;
                cl->dsig_cap = cap;
            }
            cl->dsig[cl->dsig_count++] = (struct xs_drawsig_ent){.key = key, .kind = (UINT32)kind};
        }
        cl->dsig_last = i;
    }
    e = &cl->dsig[i];
    e->calls++;
    e->units += units;
}

static void WINAPI xs_cl_DrawInstanced(struct xs_cmd_list *cl, UINT vc, UINT ic, UINT sv, UINT si)
{
    LONG64 ft0 = xs_draw_timing_begin();
    cl->hud_draws++;
    xs_drawsig_note(cl, 'D', (UINT64)vc * ic);
    xs_cl_DrawInstanced_i(cl, vc, ic, sv, si);
    xs_ft_sample_end(XS_FT_DRAW, ft0);
}

static void xs_cl_DrawIndexedInstanced_i(struct xs_cmd_list *cl, UINT ic, UINT inst, UINT si, INT bv, UINT sinst)
{
    if (XS_GETENV("XS_CUT_DRAW") && xs_cut_q2_op(cl, false, 0)) return;
    if (xs_cl_should_dump(cl))
    {
        const struct xs_pso *p = cl->cur_pso;
        WARN("FDUMP[%I64u] DrawIndexed ic=%u inst=%u si=%u bv=%d sinst=%u topo=%u pso=%p vs=%08x(%Iu) ps=%08x(%Iu) depth=%u/%u sten=%u/%#x/%#x/%u/%u blend=%u cull=%u nrt=%u rtf0=%u dsvf=%u il=%u\n",
                cl->dev->dbg_present_count, ic, inst, si, bv, sinst, (UINT)cl->cur_topology, p,
                p ? xs_quick_blob_tag(p->vs.data, p->vs.size) : 0u, p ? p->vs.size : 0,
                p ? xs_quick_blob_tag(p->ps.data, p->ps.size) : 0u, p ? p->ps.size : 0,
                p ? (UINT)p->gfx_desc.DepthStencilState.DepthEnable : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.DepthFunc : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.StencilEnable : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.StencilReadMask : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.StencilWriteMask : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.FrontFace.StencilFunc : 0u,
                p ? (UINT)p->gfx_desc.DepthStencilState.FrontFace.StencilPassOp : 0u,
                p ? (UINT)p->gfx_desc.BlendState.RenderTarget[0].BlendEnable : 0u,
                p ? (UINT)p->gfx_desc.RasterizerState.CullMode : 0u,
                p ? p->gfx_desc.NumRenderTargets : 0u,
                p ? (UINT)p->gfx_desc.RTVFormats[0] : 0u,
                p ? (UINT)p->gfx_desc.DSVFormat : 0u,
                p ? p->num_input_elems : 0u);
        if (p && p->input_elems)
        {
            UINT ie, pos_off = 0, pos_fmt = 0;
            for (ie = 0; ie < p->num_input_elems && ie < 6; ++ie)
            {
                if (p->input_elems[ie].SemanticName && !strcmp(p->input_elems[ie].SemanticName, "POSITION"))
                {
                    pos_off = p->input_elems[ie].AlignedByteOffset;
                    pos_fmt = (UINT)p->input_elems[ie].Format;
                }
            }
            if (cl->cur_vb_xbox_vas[0] && cl->cur_vbs[0].StrideInBytes)
            {
                UINT32 idxs[4] = {0, 1, 2, 3};
                UINT stride = cl->cur_vbs[0].StrideInBytes;
                MEMORY_BASIC_INFORMATION mbi;
                if (cl->cur_ib_xbox_va && VirtualQuery((LPCVOID)(uintptr_t)cl->cur_ib_xbox_va, &mbi, sizeof(mbi)) == sizeof(mbi)
                        && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
                {
                    UINT k;
                    for (k = 0; k < 4 && k < ic; ++k)
                    {
                        if (cl->cur_ib_fmt == DXGI_FORMAT_R16_UINT)
                            idxs[k] = ((const UINT16 *)(uintptr_t)cl->cur_ib_xbox_va)[si + k];
                        else
                            idxs[k] = ((const UINT32 *)(uintptr_t)cl->cur_ib_xbox_va)[si + k];
                    }
                }
                if (VirtualQuery((LPCVOID)(uintptr_t)cl->cur_vb_xbox_vas[0], &mbi, sizeof(mbi)) == sizeof(mbi)
                        && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
                {
                    const BYTE *vb = (const BYTE *)(uintptr_t)cl->cur_vb_xbox_vas[0];
                    float p0[2]={0}, p1[2]={0}, p2[2]={0};
                    UINT32 c0=0, c1=0;
                    UINT32 i0 = (UINT32)((INT)idxs[0] + bv), i1 = (UINT32)((INT)idxs[1] + bv), i2 = (UINT32)((INT)idxs[2] + bv);
                    if ((UINT64)(i0 + 1) * stride <= cl->cur_vbs[0].SizeInBytes)
                    {
                        memcpy(&c0, vb + (UINT64)i0 * stride, 4);
                        if (stride >= 8) memcpy(&c1, vb + (UINT64)i0 * stride + 4, 4);
                        if (pos_off + 8 <= stride) memcpy(p0, vb + (UINT64)i0 * stride + pos_off, 8);
                    }
                    if ((UINT64)(i1 + 1) * stride <= cl->cur_vbs[0].SizeInBytes && pos_off + 8 <= stride)
                        memcpy(p1, vb + (UINT64)i1 * stride + pos_off, 8);
                    if ((UINT64)(i2 + 1) * stride <= cl->cur_vbs[0].SizeInBytes && pos_off + 8 <= stride)
                        memcpy(p2, vb + (UINT64)i2 * stride + pos_off, 8);
                    WARN("  FDUMP VERTS: idx=[%u,%u,%u] stride=%u pos_off=%u fmt=%u v0=(%.2f,%.2f) v1=(%.2f,%.2f) v2=(%.2f,%.2f) w0=%#x w1=%#x ud=[%u,%u,%u,%u]\n",
                            idxs[0], idxs[1], idxs[2], stride, pos_off, pos_fmt,
                            p0[0], p0[1], p1[0], p1[1], p2[0], p2[1], c0, c1,
                            cl->gfx_user_data[0], cl->gfx_user_data[1], cl->gfx_user_data[2], cl->gfx_user_data[3]);
                    if (cl->cur_ib_xbox_va && p->vs.size != 1612 && p->vs.size != 1460)
                    {
                        float pminx = 1e9f, pmaxx = -1e9f, pminy = 1e9f, pmaxy = -1e9f;
                        UINT32 kk;
                        for (kk = 0; kk < ic; ++kk)
                        {
                            UINT32 ix = (cl->cur_ib_fmt == DXGI_FORMAT_R16_UINT)
                                    ? ((const UINT16 *)(uintptr_t)cl->cur_ib_xbox_va)[si + kk]
                                    : ((const UINT32 *)(uintptr_t)cl->cur_ib_xbox_va)[si + kk];
                            UINT32 vi = (UINT32)((INT)ix + bv);
                            if ((UINT64)(vi + 1) * stride <= cl->cur_vbs[0].SizeInBytes && pos_off + 8 <= stride)
                            {
                                float pp[2];
                                memcpy(pp, vb + (UINT64)vi * stride + pos_off, 8);
                                if (pp[0] < pminx) pminx = pp[0];
                                if (pp[0] > pmaxx) pmaxx = pp[0];
                                if (pp[1] < pminy) pminy = pp[1];
                                if (pp[1] > pmaxy) pmaxy = pp[1];
                            }
                        }
                        WARN("  FDUMP POS_BOUNDS: x=[%.1f..%.1f] y=[%.1f..%.1f]\n", pminx, pmaxx, pminy, pmaxy);
                    }
                    if (p->vs.size == 1612 && cl->cur_ib_xbox_va)
                    {
                        UINT32 bmin[4] = {255,255,255,255}, bmax[4] = {0,0,0,0}, kk;
                        UINT32 b2_uniq = 0, b2_mask = 0;
                        static int s_il_dumped = 0;
                        if (!s_il_dumped)
                        {
                            s_il_dumped = 1;
                            for (ie = 0; ie < p->num_input_elems; ++ie)
                                WARN("  FDUMP b45ce375 IL[%u]: sem=%s[%u] fmt=%u slot=%u off=%u\n",
                                        ie, p->input_elems[ie].SemanticName ? p->input_elems[ie].SemanticName : "?",
                                        p->input_elems[ie].SemanticIndex, (UINT)p->input_elems[ie].Format,
                                        p->input_elems[ie].InputSlot, p->input_elems[ie].AlignedByteOffset);
                        }
                        for (kk = 0; kk < ic; ++kk)
                        {
                            UINT32 ix = (cl->cur_ib_fmt == DXGI_FORMAT_R16_UINT)
                                    ? ((const UINT16 *)(uintptr_t)cl->cur_ib_xbox_va)[si + kk]
                                    : ((const UINT32 *)(uintptr_t)cl->cur_ib_xbox_va)[si + kk];
                            UINT32 vi = (UINT32)((INT)ix + bv);
                            if ((UINT64)(vi + 1) * stride <= cl->cur_vbs[0].SizeInBytes && stride >= 8)
                            {
                                const BYTE *w1p = vb + (UINT64)vi * stride + 4;
                                UINT bi;
                                for (bi = 0; bi < 4; ++bi)
                                {
                                    if (w1p[bi] < bmin[bi]) bmin[bi] = w1p[bi];
                                    if (w1p[bi] > bmax[bi]) bmax[bi] = w1p[bi];
                                }
                                if (w1p[2] < 32 && !(b2_mask & (1u << w1p[2])))
                                {
                                    b2_mask |= (1u << w1p[2]);
                                    b2_uniq++;
                                }
                            }
                        }
                        WARN("  FDUMP b45ce375 W1_BYTES: b0=[%u..%u] b1=[%u..%u] b2=[%u..%u](uniq=%u mask=%#x) b3=[%u..%u]\n",
                                bmin[0], bmax[0], bmin[1], bmax[1], bmin[2], bmax[2], b2_uniq, b2_mask, bmin[3], bmax[3]);
                    }
                }
            }
        }
    }
    dbg_record_op(cl, 'I', ic, inst, si);
    if (!cl->host_ib_set)
    {
        /* no usable index buffer on the host list: the driver would read indices through stale or absent state */
        static LONG s_logs;
        LONG n = InterlockedIncrement(&s_logs);
        if (n <= 8 || !(n & (n - 1)))
            WARN("indexed draw #%ld dropped: no index buffer bound on the host list (title va=%#I64x fmt=%u)\n",
                    (long)n, cl->cur_ib_xbox_va, (UINT)cl->cur_ib_fmt);
        return;
    }
    xs_cl_prepare_graphics_roots(cl);
    if (ensure_host_pso_bound(cl))
    {
        D3D12_INDEX_BUFFER_VIEW span;
        bool staged = cl->ib_snapshot_source && xs_stage_draw_indices(cl, ic, si, &span);
        UINT32 event = cl->dev->capture_present ? xs_pass_begin(cl, "indexed", NULL, 0, 0, ic, inst, si) : 0;

        if (staged) ID3D12GraphicsCommandList6_IASetIndexBuffer(cl->host_cl, &span);
        ID3D12GraphicsCommandList6_DrawIndexedInstanced(cl->host_cl, ic, inst, staged ? 0 : si, bv, sinst);
        if (event) xs_pass_end(cl, event);
        if (staged)
        {
            D3D12_INDEX_BUFFER_VIEW original = cl->cur_ib_view;
            original.BufferLocation = cl->cur_ib_host_va;
            ID3D12GraphicsCommandList6_IASetIndexBuffer(cl->host_cl, &original);
        }
        if (cl->dev->dlssg && cl->cur_pso && cl->cur_pso->is_dlssg_hudless_pso)
            xs_dlssg_on_hudless_draw(cl);
    }
}

static void WINAPI xs_cl_DrawIndexedInstanced(struct xs_cmd_list *cl, UINT ic, UINT inst, UINT si, INT bv, UINT sinst)
{
    LONG64 ft0 = xs_draw_timing_begin();
    cl->hud_draws++;
    xs_drawsig_note(cl, 'D', (UINT64)ic * inst);
    xs_cl_DrawIndexedInstanced_i(cl, ic, inst, si, bv, sinst);
    xs_ft_sample_end(XS_FT_DRAW, ft0);
}

static bool xs_cut_q2_op(struct xs_cmd_list *cl, bool is_indirect, UINT indirect_kind)
{
    static int s_cut = -2, s_cut_dir = -2, s_skip_mask = 0;
    static UINT32 s_skip_h0 = 0, s_skip_cs_lo = 1u, s_skip_cs_hi = 0u;
    static const char *s_skip_name = NULL;
    if (s_cut == -2)
    {
        const char *e = XS_GETENV("XS_CUT_Q2");
        const char *ed = XS_GETENV("XS_CUT_DIRECT");
        const char *eh = XS_GETENV("XS_SKIP_H0");
        const char *em = XS_GETENV("XS_SKIP_MASK");
        const char *en = XS_GETENV("XS_SKIP_NAME");
        const char *elo = XS_GETENV("XS_SKIP_CS_LO");
        const char *ehi = XS_GETENV("XS_SKIP_CS_HI");
        s_cut = (e && e[0]) ? atoi(e) : -1;
        s_cut_dir = (ed && ed[0]) ? atoi(ed) : -1;
        s_skip_h0 = (eh && eh[0]) ? (UINT32)strtoul(eh, NULL, 16) : 0u;
        s_skip_mask = (em && em[0]) ? atoi(em) : 0;
        s_skip_name = (en && en[0]) ? en : NULL;
        if (elo && elo[0] && ehi && ehi[0])
        {
            s_skip_cs_lo = (UINT32)strtoul(elo, NULL, 16);
            s_skip_cs_hi = (UINT32)strtoul(ehi, NULL, 16);
        }
    }
    if (!is_indirect && s_skip_cs_lo <= s_skip_cs_hi && cl && cl->dev && cl->dev->in_3d_world
            && cl->cur_pso && cl->cur_pso->is_compute && cl->cur_pso->cs.data && cl->cur_pso->cs.size >= 8)
    {
        const BYTE *bb = (const BYTE *)cl->cur_pso->cs.data;
        UINT32 tag = ((UINT32)bb[4] << 24) | ((UINT32)bb[5] << 16) | ((UINT32)bb[6] << 8) | bb[7];
        if (tag >= s_skip_cs_lo && tag <= s_skip_cs_hi)
        {
            if (XS_GETENV("XS_LOG_SKIP_CS"))
            {
                static UINT32 s_seen[64];
                static UINT32 s_seen_n = 0;
                UINT32 si;
                bool dup = false;
                for (si = 0; si < s_seen_n; ++si) if (s_seen[si] == tag) { dup = true; break; }
                if (!dup && s_seen_n < 64)
                {
                    char nm[64] = {0};
                    SIZE_T lim = cl->cur_pso->cs.size < 2048 ? cl->cur_pso->cs.size : 2048, pos;
                    s_seen[s_seen_n++] = tag;
                    for (pos = 0; pos + 4 < lim; ++pos)
                    {
                        if (bb[pos] == 'C' && bb[pos + 1] == 'S' && bb[pos + 2] == '_')
                        {
                            UINT n = 0;
                            while (n < 63 && pos + n < lim && bb[pos + n] >= 32 && bb[pos + n] < 127)
                                { nm[n] = (char)bb[pos + n]; n++; }
                            break;
                        }
                    }
                    WARN("SKIP_CS q=%u tag=%08x sz=%Iu %s\n", (UINT)cl->m_Type, tag, cl->cur_pso->cs.size, nm);
                }
            }
            return true;
        }
    }
    if (s_skip_mask && cl && cl->dev && cl->dev->in_3d_world)
    {
        if (!is_indirect && (s_skip_mask & 4)) return true;
        if (is_indirect && indirect_kind == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH && (s_skip_mask & 1)) return true;
        if (is_indirect && (indirect_kind == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH || indirect_kind == 105u) && (s_skip_mask & 2)) return true;
        if (is_indirect && (indirect_kind == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW || indirect_kind == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) && (s_skip_mask & 8)) return true;
    }
    if (s_skip_name && cl && cl->dev && cl->dev->in_3d_world && cl->cur_pso)
    {
        const struct xs_pso *p = cl->cur_pso;
        const struct xs_shader_blob *b0 = p->is_compute ? &p->cs : (p->is_mesh ? &p->ms : &p->vs);
        if (b0->data && b0->size >= 40)
        {
            const char *hay = (const char *)b0->data;
            SIZE_T lim = b0->size < 2048 ? b0->size : 2048;
            SIZE_T nlen = strlen(s_skip_name), pos;
            for (pos = 0; pos + nlen <= lim; ++pos)
                if (memcmp(hay + pos, s_skip_name, nlen) == 0)
                    return true;
        }
    }
    if (s_skip_h0 && cl && cl->cur_pso)
    {
        const struct xs_pso *p = cl->cur_pso;
        const struct xs_shader_blob *b0 = p->is_compute ? &p->cs : (p->is_mesh ? &p->ms : &p->vs);
        if (b0->data && b0->size >= 8)
        {
            const BYTE *bb = (const BYTE *)b0->data;
            UINT32 tag = ((UINT32)bb[4] << 24) | ((UINT32)bb[5] << 16) | ((UINT32)bb[6] << 8) | bb[7];
            if (tag == s_skip_h0)
            {
                static int s_dumped = 0;
                if (!s_dumped)
                {
                    const char *la = XS_GETENV("LOCALAPPDATA");
                    s_dumped = 1;
                    WARN("SKIP_AND_DUMP_H0 tag=%08x sz=%Iu\n", tag, b0->size);
                    if (la && la[0])
                    {
                        char fp[512];
                        FILE *f;
                        snprintf(fp, sizeof(fp), "%s\\WineGameOS\\ShaderCache\\hang_%08x.bin", la, tag);
                        if ((f = fopen(fp, "wb"))) { fwrite(b0->data, 1, b0->size, f); fclose(f); }
                    }
                }
                return true;
            }
        }
    }
    if (s_cut_dir >= 0 && cl && cl->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT
            && cl->dev->in_3d_world && cl->dbg_op_count >= (UINT32)s_cut_dir)
        return true;
    if (s_cut >= 0 && cl && cl->m_Type == D3D12_COMMAND_LIST_TYPE_COMPUTE
            && cl->dev->dbg_present_count >= 500 && cl->dbg_op_count >= (UINT32)s_cut)
    {
        static LONG s_q2_log = 0;
        if (cl->dev->in_3d_world && InterlockedIncrement(&s_q2_log) <= 30 && cl->cur_pso)
        {
            const struct xs_shader_blob *b0 = &cl->cur_pso->cs;
            UINT32 tag = 0;
            char nm[48] = {0};
            if (b0->data && b0->size >= 40)
            {
                const BYTE *p0 = (const BYTE *)b0->data;
                SIZE_T lim = b0->size < 2048 ? b0->size : 2048, pos;
                tag = ((UINT32)p0[4] << 24) | ((UINT32)p0[5] << 16) | ((UINT32)p0[6] << 8) | p0[7];
                for (pos = 0; pos + 4 < lim; ++pos)
                {
                    if (p0[pos] == 'C' && p0[pos + 1] == 'S' && p0[pos + 2] == '_')
                    {
                        UINT n = 0;
                        while (n < 47 && pos + n < lim && p0[pos + n] >= 32 && p0[pos + n] < 127)
                            { nm[n] = (char)p0[pos + n]; n++; }
                        break;
                    }
                }
            }
            WARN("Q2_SKIP #%ld op=%u h0=%08x(%Iu) %s\n", (long)s_q2_log, cl->dbg_op_count, tag, b0->size, nm);
        }
        return true;
    }
    return false;
}

/* XS_DESC_PROBE_TAG=<hex tag> (diagnostic): on the first dispatches of that compute shader, dump which of the
 * slots its descriptor tables point to are populated in our descriptor shadow (E=empty C=CBV S=SRV U=UAV). */
static void xs_dbg_desc_probe(struct xs_cmd_list *cl)
{
    static UINT32 want = 0xffffffffu;
    static LONG n_done;
    const struct xs_root_sig *rs = cl->cur_cmp_rs;
    const struct xs_desc_heap *h = cl->bound_srv_heap;
    UINT32 p, k;

    if (want == 0xffffffffu) { const char *e = XS_GETENV("XS_DESC_PROBE_TAG"); want = e ? (UINT32)strtoul(e, NULL, 16) : 0; }
    static char last_map[8][129];
    static UINT32 last_base[8];
    if (!want || !cl->cur_pso || !cl->cur_pso->is_compute || xs_blob_tag(&cl->cur_pso->cs) != want || !rs || !h) return;
    for (p = 0; p < rs->num_params && p < 8; ++p)
    {
        char map[129];
        UINT32 base = cl->dbg_cmp_tbl_idx[p], r;
        if (rs->params[p].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        for (k = 0; k < 128; ++k)
        {
            UINT32 i = base + k;
            enum xs_desc_kind kd = (i < h->desc.NumDescriptors && h->entries) ? h->entries[i].kind : XS_DESC_EMPTY;
            map[k] = kd == XS_DESC_EMPTY ? 'E' : kd == XS_DESC_CBV ? 'C' : kd == XS_DESC_SRV ? 'S' : kd == XS_DESC_UAV ? 'U' : '?';
        }
        map[128] = 0;
        if (base == last_base[p] && !strcmp(map, last_map[p])) continue;
        last_base[p] = base;
        strcpy(last_map[p], map);
        if (InterlockedIncrement(&n_done) > 60) return;
        ERR("DESC_PROBE f=%I64u tag=%08x param=%u table_base=%u heap=%u(n=%u) map[0..127]=%s\n", cl->dev->dbg_present_count,
                want, p, base, h->heap_id, h->desc.NumDescriptors, map);
        if (n_done > 2) continue;
        for (r = 0; r < rs->params[p].num_ranges; ++r)
            ERR("DESC_PROBE   range%u type=%u off=%u num=%u\n", r, rs->params[p].ranges[r].range_type,
                    rs->params[p].ranges[r].offset_in_descs, rs->params[p].ranges[r].num_descs);
    }
}

/* XS_GFX_PROBE_TAG=<hex vs/ms tag> (diagnostic): dump paged-heap translation state of graphics tables */
static void xs_dbg_gfx_probe(struct xs_cmd_list *cl)
{
    static UINT32 want = 0xffffffffu;
    static LONG n_done;
    struct xs_desc_heap *h = cl->bound_srv_heap;
    UINT32 p, k;
    if (want == 0xffffffffu) { const char *e = XS_GETENV("XS_GFX_PROBE_TAG"); want = e ? (UINT32)strtoul(e, NULL, 16) : 0; }
    if (!want || !cl->cur_pso || cl->cur_pso->is_compute || !cl->cur_gfx_rs || !h) return;
    if (xs_blob_tag(cl->cur_pso->is_mesh ? &cl->cur_pso->ms : &cl->cur_pso->vs) != want) return;
    {
        static UINT64 start = ~0ull;
        if (start == ~0ull) { const char *e = XS_GETENV("XS_GFX_PROBE_FROM"); start = e ? strtoull(e, NULL, 10) : 0; }
        if (cl->dev->dbg_present_count < start) return;
    }
    if (InterlockedIncrement(&n_done) > 400) return;
    {
        char buf[512]; int o = 0;
        for (p = 0; p < cl->cur_gfx_rs->num_params && p < 12 && o < 400; ++p)
            o += sprintf(buf + o, " p%u:t%u@%u/%u", p, (UINT)cl->cur_gfx_rs->params[p].type,
                    cl->cur_gfx_rs->params[p].user_data_offset, cl->cur_gfx_rs->params[p].num_dwords);
        ERR("GFX_PROBE_RS f=%I64u%s ud=[%u %u %u %u %u %u %u %u %u %u %u %u] tbl=[%u %u %u %u]\n", cl->dev->dbg_present_count, buf,
                cl->gfx_user_data[0], cl->gfx_user_data[1], cl->gfx_user_data[2], cl->gfx_user_data[3],
                cl->gfx_user_data[4], cl->gfx_user_data[5], cl->gfx_user_data[6], cl->gfx_user_data[7],
                cl->gfx_user_data[8], cl->gfx_user_data[9], cl->gfx_user_data[10], cl->gfx_user_data[11],
                cl->dbg_gfx_tbl_idx[0], cl->dbg_gfx_tbl_idx[1], cl->dbg_gfx_tbl_idx[2], cl->dbg_gfx_tbl_idx[3]);
    }
    for (p = 0; p < cl->cur_gfx_rs->num_params && p < 8; ++p)
    {
        UINT32 base = cl->dbg_gfx_tbl_idx[p];
        if (cl->cur_gfx_rs->params[p].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        for (k = 2; k < 3; ++k)
        {
            UINT32 x = base + k, page = x >> XS_DESC_PAGE_SHIFT;
            UINT32 gpu_pt = (h->stride_ptr && page < XS_DESC_MAX_XBOX_PAGES) ? h->stride_ptr[XS_DESC_STRIDE_SLOT + page] : ~0u;
            UINT32 cpu_pt = (h->ring_pt && page < XS_DESC_MAX_XBOX_PAGES) ? h->ring_pt[page] : ~0u;
            ERR("GFX_PROBE f=%I64u heap=%u(n=%u paged=%u) param=%u x=%u page=%u gpu_pt=%u cpu_pt=%u host=%u kind=%u gpu_va=%#I64x\n",
                    cl->dev->dbg_present_count, h->heap_id, h->desc.NumDescriptors, h->ring_pt != NULL, p, x, page, gpu_pt,
                    cpu_pt, xs_desc_host_index(h, x), x < h->desc.NumDescriptors ? h->entries[x].kind : 99,
                    x < h->desc.NumDescriptors ? h->entries[x].gpu_va : 0);
        }
    }
}

static void WINAPI xs_cl_ClearUAVUint(struct xs_cmd_list *cl, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
        struct xs_resource *r, const UINT v[4], UINT nr, const D3D12_RECT *rects);

/* RGB9E5 shared-exponent packing as the title's light images hold it: r bits 0-8, g 9-17, b 18-26, exponent 27-31,
 * value = mantissa * 2^(exponent - 24). */
static UINT32 xs_pack_rgb9e5(float r, float g, float b)
{
    float m = r > g ? (r > b ? r : b) : (g > b ? g : b), denom;
    int e, rm, gm, bm, mm;
    if (m < 1e-12f) return 0;
    if (m > 65408.0f) m = 65408.0f;
    e = (int)floorf(log2f(m)) + 1 + 15;
    if (e < 0) e = 0;
    denom = ldexpf(1.0f, e - 24);
    mm = (int)floorf(m / denom + 0.5f);
    if (mm == 512) { denom *= 2.0f; e++; }
    rm = (int)floorf(r / denom + 0.5f); gm = (int)floorf(g / denom + 0.5f); bm = (int)floorf(b / denom + 0.5f);
    if (rm > 511) rm = 511; if (gm > 511) gm = 511; if (bm > 511) bm = 511;
    return ((UINT32)e << 27) | ((UINT32)bm << 18) | ((UINT32)gm << 9) | (UINT32)rm;
}

/* XS_AMBIENT=<level> optionally fills the title's diffuse indirect light with a
 * neutral value for diagnostics. CS_ScreenProbes_TemporalResolve writes the
 * RGB9E5 image through the UAV at root table 1, descriptor 22. By default the
 * title's result is preserved, including the contrast between inside and outside. */
static void xs_cl_ambient_stand_in(struct xs_cmd_list *cl)
{
    static int s_init;
    static UINT32 s_packed;
    static LONG s_logs;
    struct xs_desc_heap *dh = cl->bound_srv_heap;
    const struct xs_desc_entry *de;
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    D3D12_CPU_DESCRIPTOR_HANDLE c;
    UINT v[4];
    UINT32 idx;

    if (!s_init)
    {
        const char *e = XS_GETENV("XS_AMBIENT");
        float level = e ? (float)atof(e) : 0.0f;
        s_packed = level > 0.0f ? xs_pack_rgb9e5(1.0f * level, 0.98f * level, 0.94f * level) : 0;
        s_init = 1;
    }
    if (!s_packed || xs_bvh_builder_enabled() || !dh || !cl->host_cl || cl->cmp_root_kind[1] != 1) return;
    idx = cl->dbg_cmp_tbl_idx[1] + 22u;
    if (idx >= dh->desc.NumDescriptors) return;
    xs_desc_sync_range(cl->dev, dh, idx, 1);
    de = &dh->entries[idx];
    if (de->kind != XS_DESC_UAV || !de->res || !de->res->host_res
            || de->res->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || de->res->desc.DepthOrArraySize > 1 || de->res->desc.SampleDesc.Count > 1
            || (de->format != DXGI_FORMAT_R32_UINT && de->res->desc.Format != DXGI_FORMAT_R32_UINT
                && de->res->desc.Format != DXGI_FORMAT_R32_TYPELESS))
    {
        if (InterlockedIncrement(&s_logs) <= 8)
            WARN("AMBIENT: descriptor %u (table %u + 22) is not the light image: kind=%u res=%p dim=%u fmt=%u/%u\n",
                    idx, cl->dbg_cmp_tbl_idx[1], (UINT)de->kind, de->res,
                    de->res ? (UINT)de->res->desc.Dimension : 0u, (UINT)de->format,
                    de->res ? (UINT)de->res->desc.Format : 0u);
        return;
    }
    if (InterlockedIncrement(&s_logs) <= 3)
        WARN("AMBIENT: light image %p %I64ux%u fmt=%u/%u filled with %#x\n", de->res, de->res->desc.Width,
                de->res->desc.Height, (UINT)de->format, (UINT)de->res->desc.Format, s_packed);
    g.ptr = (UINT64)(uintptr_t)dh->shadow_cpu + (UINT64)idx * dh->xbox_inc;
    c.ptr = (SIZE_T)g.ptr;
    v[0] = s_packed; v[1] = v[2] = v[3] = 0;
    xs_cl_ClearUAVUint(cl, g, c, de->res, v, 0, NULL);
}

/* The guest table can be paged and remapped between recording and submit.
 * The helper kernels use ordinary host descriptors. Keep immutable views of
 * the producer's actual images instead of keeping a transient heap index. */
struct xs_light_views
{
    ID3D12DescriptorHeap *heap;
    ID3D12Resource *source, *target;
};

static void xs_free_light_views(struct xs_device *dev, struct xs_light_views *views)
{
    xs_device_retire_host_object(dev, (IUnknown *)views->heap);
    ID3D12Resource_Release(views->source);
    if (views->target) ID3D12Resource_Release(views->target);
    HeapFree(GetProcessHeap(), 0, views);
}

void xs_release_light_views(struct xs_resource *resource)
{
    xs_free_light_views(resource->dev, resource->light_views);
    resource->light_views = NULL;
}

static ID3D12DescriptorHeap *xs_get_light_views(struct xs_resource *source, ID3D12Resource *target)
{
    struct xs_device *dev = source->dev;
    struct xs_light_views *views, *old = NULL;
    ID3D12DescriptorHeap *heap = NULL;

    EnterCriticalSection(&dev->lock);
    views = source->light_views;
    if (!views || views->source != source->host_res || views->target != target)
    {
        if (!(views = HeapAlloc(GetProcessHeap(), 0, sizeof(*views)))) goto done;
        if (FAILED(xs_screen_light_views(dev->host_dev0, source->host_res, target, &views->heap)))
        {
            HeapFree(GetProcessHeap(), 0, views);
            goto done;
        }
        views->source = source->host_res;
        views->target = target;
        ID3D12Resource_AddRef(views->source);
        if (target) ID3D12Resource_AddRef(target);
        old = source->light_views;
        source->light_views = views;
    }
    heap = views->heap;
    ID3D12DescriptorHeap_AddRef(heap);
done:
    LeaveCriticalSection(&dev->lock);
    if (old) xs_free_light_views(dev, old);
    return heap;
}

static struct xs_resource *xs_light_uav(const struct xs_desc_entry *entry, DXGI_FORMAT format)
{
    struct xs_resource *r = entry->res;
    if (entry->kind != XS_DESC_UAV || entry->format != format || entry->needs_population
            || entry->uav_twin_kind || !r || !r->host_res || r->host_base_mip
            || r->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || r->desc.DepthOrArraySize != 1
            || r->desc.MipLevels != 1 || r->desc.SampleDesc.Count != 1)
        return NULL;
    IUnknown_AddRef((IUnknown *)r);
    return r;
}

static bool xs_pso_cs_group_threads(struct xs_pso *p, UINT32 out[3]);

static void xs_cl_screen_light(struct xs_cmd_list *cl, UINT x, UINT y, UINT z)
{
    struct xs_device *dev = cl->dev;
    struct xs_desc_heap *dh = cl->cmp_tbl_heap[1];
    bool resolve = !!(cl->cur_pso->pass_class & XS_PASS_PROBE_RESOLVE);
    bool hdr = !!(cl->cur_pso->pass_class & XS_PASS_HDR_OUTPUT);
    UINT base = cl->cmp_tbl_idx[1], first = hdr ? 17 : resolve ? 16 : 2, last = hdr ? 20 : resolve ? 22 : 2;
    struct xs_resource *source, *target = NULL;
    ID3D12Resource *output;
    ID3D12DescriptorHeap *views, *heaps[2];
    struct xs_desc_lock_guard guard;
    UINT32 group[3], n = 0;
    static LONG gathers, resolves, outputs, rejected;

    if (cl->m_Type != D3D12_COMMAND_LIST_TYPE_DIRECT || cl->indirect_predicated || !x || !y || z != 1
            || cl->cmp_root_kind[1] != 1 || !dh || dh != cl->bound_srv_heap || !dh->entries
            || base >= dh->desc.NumDescriptors || last >= dh->desc.NumDescriptors - base
            || !xs_pso_cs_group_threads(cl->cur_pso, group))
        return;

    /* The cache exports visible radiance, the temporal probe family exports
     * current linear depth and diffuse lighting. Both are UAVs at this point.
     * Refuse other table layouts and partial or layered dispatches. */
    xs_desc_lock_pages(dev, dh->heap_id, (base + first) >> XS_DESC_PAGE_SHIFT,
            (base + last) >> XS_DESC_PAGE_SHIFT, &guard);
    /* The temporal resolve has independent history and HDR destinations.
     * Only the latter feeds bloom. Never modify the history in place. */
    if (hdr)
    {
        const struct xs_desc_entry *history = &dh->entries[base + first];
        const struct xs_desc_entry *colour = &dh->entries[base + last];

        source = history->kind == XS_DESC_UAV && history->format == DXGI_FORMAT_R16G16B16A16_FLOAT
                && history->res && colour->res && history->res->host_res != colour->res->host_res
                && history->res->desc.Width == colour->res->desc.Width
                && history->res->desc.Height == colour->res->desc.Height
                ? xs_light_uav(colour, DXGI_FORMAT_R16G16B16A16_FLOAT) : NULL;
    }
    else source = xs_light_uav(&dh->entries[base + first], resolve ? DXGI_FORMAT_R16_FLOAT : DXGI_FORMAT_R11G11B10_FLOAT);
    if (resolve) target = xs_light_uav(&dh->entries[base + last], DXGI_FORMAT_R32_UINT);
    xs_desc_unlock_pages(dev, &guard);

    output = hdr && source ? source->host_res : target ? target->host_res : NULL;
    if (!source || (resolve && !target) || (UINT64)x * group[0] < source->desc.Width
            || (UINT64)y * group[1] < source->desc.Height || group[2] != 1
            || !(views = xs_get_light_views(source, output)))
    {
        if (InterlockedIncrement(&rejected) <= 4)
            WARN("Screen light rejected %s input %p output %p dispatch %ux%u groups %ux%ux%u.\n",
                    hdr ? "HDR" : resolve ? "resolve" : "gather", source, target, x, y, group[0], group[1], group[2]);
        goto done;
    }

    if (InterlockedIncrement(hdr ? &outputs : resolve ? &resolves : &gathers) == 1)
        WARN("Screen light %s %I64ux%u f=%I64u.\n", hdr ? "HDR" : resolve ? "resolve" : "gather",
                source->desc.Width, source->desc.Height, dev->dbg_present_count + 1);
    xs_screen_light_record(&dev->screen_light, (ID3D12GraphicsCommandList *)cl->host_cl,
            views, source->host_res, output, (UINT)dev->dbg_present_count);
    ID3D12DescriptorHeap_Release(views);

    heaps[n++] = dh->host_heap;
    if (cl->bound_smp_heap && cl->bound_smp_heap->host_heap) heaps[n++] = cl->bound_smp_heap->host_heap;
    ID3D12GraphicsCommandList6_SetDescriptorHeaps(cl->host_cl, n, heaps);
    xs_cl_restore_compute_root_state(cl);
    if (cl->cur_gfx_rs) cl->gfx_roots_clobbered = true;
    cl->bound_host_pso = NULL;
done:
    if (target) IUnknown_Release((IUnknown *)target);
    if (source) IUnknown_Release((IUnknown *)source);
}

static bool xs_cl_skip_sky_miss(const struct xs_cmd_list *cl)
{
    const struct xs_root_sig *rs = cl->cur_cmp_rs;
    UINT k, offset;

    if (!(cl->cur_pso->pass_class & XS_PASS_RAY_MISS) || xs_hw_rt_requested()
            || xs_bvh_builder_enabled() || !rs) return false;

    /* Without acceleration structures every reflection ray misses. Adding sky
     * light in the opaque and transparent layers washes out indoor reflections. */
    for (k = 0; k < rs->num_params; ++k)
    {
        if (rs->params[k].type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) continue;
        offset = rs->params[k].user_data_offset;
        if (offset >= ARRAY_SIZE(cl->cmp_user_data)) break;
        return cl->cmp_user_data[offset] <= 1u;
    }
    return false;
}

static bool xs_diag_gpu_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0)
    {
        const char *e = XS_GETENV("XS_DIAG_GPU");
        s_on = (e && e[0] == '1' && !e[1]) ? 1 : 0;
    }
    return s_on != 0;
}

struct xs_cb_diag_ent
{
    UINT32 h0;
    UINT32 hits, misses;
    UINT64 groups;
    UINT32 reason_mask;
    UINT32 rs_params;
    UINT32 has_root_descs;
};
static struct xs_cb_diag_ent g_cb_diag[256];
static UINT32 g_cb_diag_n;
static LONG g_cb_batches_emitted, g_cb_dispatches_batched, g_cb_dispatches_missed;
static LONG g_cb_close_reason[8]; /* 0:SetPSO 1:Barrier/RB 2:CmdMark 3:Full/Switch 4:EI/Root 5:Close 6:DispatchMiss 7:Other */
struct xs_bar_hist_ent { UINT32 sb, sa, ab, aa, has_img; UINT32 cnt; };
static struct xs_bar_hist_ent g_bar_hist[128];
static UINT32 g_bar_hist_n;
static LONG g_bar_diag[10]; /* 0:SyncTop 1:SyncBot_cs 2:SyncBot_all 3:Bar_buf 4:Bar_tex 5:Defer_out 6:EI_clamp 7:EI_close 8:Legacy 9:Close_cb */
static LONG64 g_copy_diag[16]; /* 0:CpyBuf 1:CpyBufB 2:CpyTex 3:CpyRes 4:CpyMem 5:CpyMemB 6:FillMem 7:FillMemB 8:ClrUAV 9:ClrRTV 10:ClrDSV 11:ResQ 12:ResQCnt 13:VolClr 14:VolSpans 15:Rb */
static inline void xs_diag_copy_add(struct xs_cmd_list *cl, UINT32 idx, LONG64 delta)
{
    if (xs_diag_gpu_enabled() && cl && cl->dev
            && cl->dev->dbg_present_count >= 1850 && cl->dev->dbg_present_count <= 1950 && idx < 16u)
        __atomic_fetch_add(&g_copy_diag[idx], delta, __ATOMIC_RELAXED);
}
static SRWLOCK g_cb_diag_lock = SRWLOCK_INIT;
static LONG g_cb_diag_dumped;

static void xs_diag_record_bar_tuple(struct xs_device *dev, UINT32 sb, UINT32 sa, UINT32 ab, UINT32 aa, UINT32 img_n)
{
    UINT32 i, hi = img_n ? 1u : 0u;
    if (!dev || dev->dbg_present_count < 1850 || dev->dbg_present_count > 1950) return;
    AcquireSRWLockExclusive(&g_cb_diag_lock);
    for (i = 0; i < g_bar_hist_n; ++i)
        if (g_bar_hist[i].sb == sb && g_bar_hist[i].sa == sa && g_bar_hist[i].ab == ab
                && g_bar_hist[i].aa == aa && g_bar_hist[i].has_img == hi)
            break;
    if (i == g_bar_hist_n && g_bar_hist_n < ARRAY_SIZE(g_bar_hist))
    {
        g_bar_hist[i] = (struct xs_bar_hist_ent){sb, sa, ab, aa, hi, 0};
        ++g_bar_hist_n;
    }
    if (i < g_bar_hist_n) ++g_bar_hist[i].cnt;
    ReleaseSRWLockExclusive(&g_cb_diag_lock);
}

static void xs_diag_cb_close(struct xs_cmd_list *cl, UINT32 reason)
{
    if (!xs_diag_gpu_enabled() || !cl || !cl->dev || !cl->compute_batch_count) return;
    if (cl->dev->dbg_present_count >= 1850 && cl->dev->dbg_present_count <= 1950 && reason < 8u)
        InterlockedIncrement(&g_cb_close_reason[reason]);
}

static void xs_diag_cb_record(struct xs_device *dev, const struct xs_pso *pso, const struct xs_root_sig *rs,
        UINT64 groups, bool hit, UINT32 reason_bit)
{
    UINT32 h0 = pso ? xs_blob_tag(&pso->cs) : 0;
    UINT32 i;
    if (!dev || dev->dbg_present_count < 1850 || dev->dbg_present_count > 1950)
    {
        if (dev && dev->dbg_present_count > 1950 && !InterlockedCompareExchange(&g_cb_diag_dumped, 1, 0))
        {
            AcquireSRWLockExclusive(&g_cb_diag_lock);
            WARN("DIAG_GPU f=1850..1950 (101 frames): cb_batched=%ld cb_batches=%ld (avg=%.2f/batch) cb_missed=%ld | CB_CLOSE/f: SetPSO=%.1f Bar=%.1f CmdMark=%.1f Full=%.1f Root/EI=%.1f Close=%.1f Miss=%.1f | BAR/f: BarBuf=%.1f BarTex=%.1f DeferOut=%.1f EIClamp=%.1f EIClose=%.1f\n",
                    (long)g_cb_dispatches_batched, (long)g_cb_batches_emitted,
                    g_cb_batches_emitted ? (double)g_cb_dispatches_batched / g_cb_batches_emitted : 0.0,
                    (long)g_cb_dispatches_missed,
                    g_cb_close_reason[0] / 101.0, g_cb_close_reason[1] / 101.0, g_cb_close_reason[2] / 101.0,
                    g_cb_close_reason[3] / 101.0, g_cb_close_reason[4] / 101.0, g_cb_close_reason[5] / 101.0,
                    g_cb_close_reason[6] / 101.0,
                    g_bar_diag[3] / 101.0, g_bar_diag[4] / 101.0, g_bar_diag[5] / 101.0,
                    g_bar_diag[6] / 101.0, g_bar_diag[7] / 101.0);
            WARN("DIAG_COPY f=1850..1950/f: CpyBuf=%.1f(%.2fM) CpyTex=%.1f(rb=%.1f) CpyRes=%.1f CpyMem=%.1f(%.2fM) FillMem=%.1f(%.2fM) ClrUAV=%.1f ClrRTV=%.1f ClrDSV=%.1f ResQ=%.1f(n=%.1f) VolClr=%.1f(sp=%.1f)\n",
                    g_copy_diag[0] / 101.0, g_copy_diag[1] / (101.0 * 1048576.0),
                    g_copy_diag[2] / 101.0, g_copy_diag[15] / 101.0,
                    g_copy_diag[3] / 101.0,
                    g_copy_diag[4] / 101.0, g_copy_diag[5] / (101.0 * 1048576.0),
                    g_copy_diag[6] / 101.0, g_copy_diag[7] / (101.0 * 1048576.0),
                    g_copy_diag[8] / 101.0, g_copy_diag[9] / 101.0, g_copy_diag[10] / 101.0,
                    g_copy_diag[11] / 101.0, g_copy_diag[12] / 101.0,
                    g_copy_diag[13] / 101.0, g_copy_diag[14] / 101.0);
            for (i = 0; i < g_bar_hist_n; ++i)
            {
                UINT32 j, best = i;
                for (j = i + 1; j < g_bar_hist_n; ++j)
                    if (g_bar_hist[j].cnt > g_bar_hist[best].cnt) best = j;
                if (best != i) { struct xs_bar_hist_ent t = g_bar_hist[i]; g_bar_hist[i] = g_bar_hist[best]; g_bar_hist[best] = t; }
                if (i < 16)
                    WARN("  DIAG_BAR[%2u] %.1f/f img=%u sb=%#x sa=%#x ab=%#x aa=%#x\n",
                            i, g_bar_hist[i].cnt / 101.0, g_bar_hist[i].has_img,
                            g_bar_hist[i].sb, g_bar_hist[i].sa, g_bar_hist[i].ab, g_bar_hist[i].aa);
            }
            for (i = 0; i < g_cb_diag_n; ++i)
            {
                UINT32 j, best = i;
                for (j = i + 1; j < g_cb_diag_n; ++j)
                    if (g_cb_diag[j].misses + g_cb_diag[j].hits > g_cb_diag[best].misses + g_cb_diag[best].hits)
                        best = j;
                if (best != i) { struct xs_cb_diag_ent tmp = g_cb_diag[i]; g_cb_diag[i] = g_cb_diag[best]; g_cb_diag[best] = tmp; }
                if (i < 16)
                    WARN("  DIAG_CB[%2u] h0=%08x hits=%.1f/f miss=%.1f/f avg_grp=%.1f rmask=%#x np=%u rdesc=%u\n",
                            i, g_cb_diag[i].h0, g_cb_diag[i].hits / 101.0, g_cb_diag[i].misses / 101.0,
                            (g_cb_diag[i].hits + g_cb_diag[i].misses)
                                    ? (double)g_cb_diag[i].groups / (g_cb_diag[i].hits + g_cb_diag[i].misses) : 0.0,
                            g_cb_diag[i].reason_mask, g_cb_diag[i].rs_params, g_cb_diag[i].has_root_descs);
            }
            ReleaseSRWLockExclusive(&g_cb_diag_lock);
        }
        return;
    }
    if (hit) InterlockedIncrement(&g_cb_dispatches_batched);
    else InterlockedIncrement(&g_cb_dispatches_missed);
    AcquireSRWLockExclusive(&g_cb_diag_lock);
    for (i = 0; i < g_cb_diag_n; ++i)
        if (g_cb_diag[i].h0 == h0) break;
    if (i == g_cb_diag_n && g_cb_diag_n < ARRAY_SIZE(g_cb_diag))
    {
        g_cb_diag[i].h0 = h0;
        g_cb_diag[i].rs_params = rs ? rs->num_params : 0;
        g_cb_diag[i].has_root_descs = rs ? (rs->has_root_descs ? 1u : 0u) : 0;
        ++g_cb_diag_n;
    }
    if (i < g_cb_diag_n)
    {
        if (hit) ++g_cb_diag[i].hits;
        else { ++g_cb_diag[i].misses; g_cb_diag[i].reason_mask |= reason_bit; }
        g_cb_diag[i].groups += groups;
    }
    ReleaseSRWLockExclusive(&g_cb_diag_lock);
}

static bool xs_cl_emit_compute_batch(struct xs_cmd_list *cl, UINT x, UINT y, UINT z)
{
    const UINT header = XS_COMPUTE_BATCH_GROUPS * sizeof(UINT32);
    const struct xs_pso *pso = cl->cur_pso;
    const struct xs_root_sig *rs = cl->cur_cmp_rs;
    UINT32 snapshot[64] = {0}, *group_map;
    ID3D12PipelineState *pipeline = NULL;
    UINT64 table_vals[XS_PSO_MAX_TABLES] = {0};
    UINT32 table_slots[XS_PSO_MAX_TABLES] = {0};
    UINT32 table_mask = 0;
    UINT i, bi, stride, groups, record, need_bytes, max_bytes, max_buckets;
    UINT64 va;
    struct xs_compute_batch_slot *b = NULL;
    bool diag = xs_diag_gpu_enabled();
    bool multi = xs_compute_multi_batch_enabled();

    if (!cl->dev->compute_batch_enabled || !pso || !pso->is_compute || !rs || pso->rs != rs || !cl->alloc
            || (pso->pass_class & (XS_PASS_PROBE_RESOLVE | XS_PASS_RADIANCE | XS_PASS_HDR_OUTPUT))
            || !x || x > XS_COMPUTE_BATCH_GROUPS || cl->indirect_predicated
            || !(pipeline = ReadPointerAcquire((void *const volatile *)&pso->compute_batch_pso)))
    {
        if (diag)
        {
            UINT32 rm = 0;
            if (!rs || pso->rs != rs) rm |= 1u;
            else if (rs->has_root_descs) rm |= 2u;
            else if (!rs->compute_batch_rs) rm |= 4u;
            if (!pipeline) rm |= 8u;
            if (x > XS_COMPUTE_BATCH_GROUPS) rm |= 16u;
            if (cl->indirect_predicated) rm |= 32u;
            xs_diag_cb_record(cl->dev, pso, rs, (UINT64)x * y * z, false, rm);
        }
        return false;
    }
    if ((y != 1 || z != 1) && (!pso->compute_batch_xyz || !y || !z
            || y > XS_COMPUTE_BATCH_GROUPS / x || z > XS_COMPUTE_BATCH_GROUPS / (x * y)))
    {
        if (diag) xs_diag_cb_record(cl->dev, pso, rs, (UINT64)x * y * z, false, 64u);
        return false;
    }
    groups = x * y * z;
    stride = rs->compute_batch_dwords;
    for (i = 0; i < rs->num_params; ++i)
    {
        const struct xs_root_param *param = &rs->params[i];

        if (param->type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
        {
            if (i >= XS_PSO_MAX_TABLES || !(cl->compute_paged_tables & (UINT64_C(1) << i)))
            {
                if (diag) xs_diag_cb_record(cl->dev, pso, rs, groups, false, 128u);
                return false;
            }
            table_mask |= 1u << i;
            table_vals[i] = cl->cmp_root_val[i];
            table_slots[i] = cl->cmp_user_data[param->user_data_offset];
            snapshot[rs->desc_table_pc_offset / sizeof(UINT32) + param->table_idx] =
                    cl->cmp_user_data[param->user_data_offset];
        }
        else
        {
            memcpy(snapshot + param->pc_offset / sizeof(UINT32), cl->cmp_user_data + param->user_data_offset,
                    param->num_dwords * sizeof(UINT32));
        }
    }

    max_bytes = (header + rs->compute_batch_max_records * stride * sizeof(UINT32) + 255u) & ~255u;
    max_buckets = multi ? XS_COMPUTE_BATCH_BUCKETS : 1u;
    for (bi = 0; bi < cl->compute_batch_count; ++bi)
    {
        struct xs_compute_batch_slot *cand = &cl->compute_batches[bi];
        if (cand->pso != pso || cand->rs != rs || cand->table_mask != table_mask)
            continue;
        if (groups > XS_COMPUTE_BATCH_GROUPS - cand->groups || cand->dispatches >= rs->compute_batch_max_records)
            continue;
        need_bytes = (header + (cand->dispatches + 1u) * stride * sizeof(UINT32) + 255u) & ~255u;
        if (need_bytes > cand->map_cap_bytes)
        {
            if (xs_cmd_grow_indirect_upload(cl->alloc, cand->group_map, cand->map_cap_bytes, need_bytes))
                cand->map_cap_bytes = need_bytes;
            else
            {
                UINT new_cap = min(max_bytes, max(need_bytes, cand->map_cap_bytes * 2u));
                UINT32 *new_map = xs_cmd_alloc_indirect_upload(cl->alloc, new_cap, max_bytes, &va, NULL, NULL);
                if (!new_map) continue;
                memcpy(new_map, cand->group_map, header + cand->dispatches * stride * sizeof(UINT32));
                cand->group_map = new_map;
                cand->map_va = va;
                cand->map_cap_bytes = new_cap;
            }
        }
        b = cand;
        break;
    }

    if (!b)
    {
        UINT init_recs = multi ? min(rs->compute_batch_max_records, 32u) : 1u;
        UINT init_bytes = (header + init_recs * stride * sizeof(UINT32) + 255u) & ~255u;
        if (cl->compute_batch_count >= max_buckets)
        {
            xs_diag_cb_close(cl, 3u);
            xs_cl_close_compute_batch(cl);
        }
        if (!(group_map = xs_cmd_alloc_indirect_upload(cl->alloc, init_bytes, max_bytes, &va, NULL, NULL)))
            return false;
        b = &cl->compute_batches[cl->compute_batch_count++];
        b->group_map = group_map;
        b->map_va = va;
        b->map_cap_bytes = init_bytes;
        b->pso = pso;
        b->rs = rs;
        b->pipeline = pipeline;
        b->table_mask = table_mask;
        memcpy(b->table_vals, table_vals, sizeof(table_vals));
        memcpy(b->table_slots, table_slots, sizeof(table_slots));
        b->groups = b->dispatches = 0;
        cl->cmp_roots_clobbered = true;
        if (cl->cur_gfx_rs) cl->gfx_roots_clobbered = true;
        TRACE("Opened compute dispatch bucket #%u with %u groups.\n", cl->compute_batch_count, groups);
    }
    else TRACE("Appended %u groups to compute dispatch bucket at %u.\n", groups, b->groups);

    /* Each group names a dispatch's root record after the fixed-size map. */
    group_map = b->group_map + b->groups;
    record = XS_COMPUTE_BATCH_GROUPS + b->dispatches * stride;
    memcpy(b->group_map + record, snapshot, stride * sizeof(UINT32));
    if (pso->compute_batch_xyz)
    {
        UINT width_x = x > 1 ? 32u - __builtin_clz(x - 1) : 0;
        UINT width_y = y > 1 ? 32u - __builtin_clz(y - 1) : 0;
        UINT packed = b->dispatches << XS_COMPUTE_BATCH_RECORD_SHIFT
                | width_x << XS_COMPUTE_BATCH_COORD_BITS
                | width_y << (XS_COMPUTE_BATCH_COORD_BITS + XS_COMPUTE_BATCH_WIDTH_BITS);
        UINT gx, gy, gz;

        /* Rounding the three axes to powers of two adds at most two
         * bits to log2(2048). X and Y widths delimit the coordinates. */
        for (gz = 0; gz < z; ++gz)
            for (gy = 0; gy < y; ++gy)
            {
                UINT row = packed | (gz << (width_x + width_y)) | (gy << width_x);

                for (gx = 0; gx < x; ++gx) *group_map++ = row | gx;
            }
    }
    else
    {
        UINT group;

        for (group = 0; group < x; ++group)
            group_map[group] = (record << XS_COMPUTE_BATCH_GROUP_BITS) | group;
    }
    b->groups += groups;
    ++b->dispatches;
    if (diag)
    {
        if (b->dispatches == 1 && cl->dev->dbg_present_count >= 1850 && cl->dev->dbg_present_count <= 1950)
            InterlockedIncrement(&g_cb_batches_emitted);
        xs_diag_cb_record(cl->dev, pso, rs, groups, true, 0u);
    }
    return true;
}

static void xs_cl_begin_cull_job(struct xs_cmd_list *cl, UINT x, UINT y, UINT z);
static void xs_cl_collect_indexed_streams(struct xs_cmd_list *cl, UINT groups);
static void xs_dump_index_counts_before_cull(struct xs_cmd_list *cl, UINT groups);

/* Compare recorded metering views with the descriptor indices seen in shader probes.
 * Reading the page table directly avoids allocating or refreshing a page for the trace. */
static void xs_trace_meter_tables(struct xs_cmd_list *cl)
{
    struct xs_desc_heap *heap = cl->bound_srv_heap;
    UINT32 tag = xs_blob_tag(&cl->cur_pso->cs), base = cl->dbg_cmp_tbl_idx[1], i;
    char line[1024];
    int n = 0;

    if ((tag != 0x073eaa91 && tag != 0x137db248 && tag != 0xe8226568)
            || !heap || !heap->entries || cl->cmp_root_kind[1] != 1
            || base >= heap->desc.NumDescriptors) return;
    xs_desc_lock_global(cl->dev);
    for (i = 0; i <= 10 && i < heap->desc.NumDescriptors - base; ++i)
    {
        const struct xs_desc_entry *e = &heap->entries[base + i];
        UINT32 xi = base + i, hi = xi, page = xi >> XS_DESC_PAGE_SHIFT, pp;

        if (heap->ring_pt && xi >= XS_DESC_RING_BASE)
        {
            pp = page < XS_DESC_MAX_XBOX_PAGES ? __atomic_load_n(&heap->ring_pt[page], __ATOMIC_ACQUIRE) : 0;
            hi = ((pp ? pp : XS_DESC_NULL_PAGE) << XS_DESC_PAGE_SHIFT) | (xi & ((1u << XS_DESC_PAGE_SHIFT) - 1));
        }
        if (!e->res || e->res->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
        {
            UINT32 needed = tag == 0xe8226568 ? 0x107 : tag == 0x137db248 ? 0x387 : 0x392;
            if ((needed & (1u << i)) && heap->shadow_cpu && heap->xbox_inc >= 32)
            {
                UINT32 raw[8] = {0};
                const void *source = heap->shadow_cpu + (SIZE_T)xi * heap->xbox_inc;
                const struct xs_desc_heap *origin;
                SIZE_T got = 0;
                ReadProcessMemory(GetCurrentProcess(), source, raw, sizeof(raw), &got);
                if (raw[0] == XS_DESC_TOKEN_MAGIC && raw[1] < ARRAY_SIZE(cl->dev->desc_heap_by_id)
                        && (origin = __atomic_load_n(&cl->dev->desc_heap_by_id[raw[1]], __ATOMIC_ACQUIRE))
                        && raw[2] < origin->desc.NumDescriptors)
                {
                    const struct xs_desc_entry *oe = &origin->entries[raw[2]];
                    WARN("METER_ORIGIN f=%I64u xi=%u token=%u/%u/%u kind=%u gen=%u va=%#I64x width=%I64u height=%u\n",
                            cl->dev->dbg_present_count + 1, xi, raw[1], raw[2], raw[3], oe->kind, oe->gen,
                            oe->res ? oe->res->xbox_va : oe->gpu_va, oe->res ? oe->res->desc.Width : 0ull,
                            oe->res ? oe->res->desc.Height : 0u);
                }
                WARN("METER_MISSING f=%I64u cl=%#x sh=%08x slot=%u xi=%u hi=%u src=%p bytes=%Iu"
                        " dw=%08x/%08x/%08x/%08x/%08x/%08x/%08x/%08x kind=%u va=%#I64x mirror=%u/%u/%u"
                        " staged=%u/%u pending=%u mask=%I64x known=%u\n", cl->dev->dbg_present_count + 1,
                        cl->ckpt_serial, tag, i, xi, hi, source, got, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5],
                        raw[6], raw[7], e->kind, e->gpu_va, e->mirrored_src_heap_id, e->mirrored_src_idx,
                        e->mirrored_src_gen, e->staged_host_idx, e->staged_pool_gen, e->needs_population,
                        cl->cur_pso->table_slot_mask[1][0], cl->cur_pso->table_slots_known);
            }
            continue;
        }
        n += snprintf(line + n, sizeof(line) - n, " %u=%u/%u/%#I64x/g%u/t%u.%u.%u", i, xi, hi, e->res->xbox_va,
                e->gen, e->mirrored_src_heap_id, e->mirrored_src_idx, e->mirrored_src_gen);
    }
    xs_desc_unlock_global(cl->dev);
    if (n) WARN("METER_TABLE f=%I64u cl=%#x sh=%08x%s\n", cl->dev->dbg_present_count + 1,
            cl->ckpt_serial, tag, line);
}
static void xs_cl_publish_cull_records(struct xs_cmd_list *cl, bool pack);

static void xs_cl_Dispatch_i(struct xs_cmd_list *cl, UINT x, UINT y, UINT z)
{
    if (cl->cur_pso && cl->cur_pso->cull_setup)
    {
        xs_cl_finish_indexed_job(cl);
        cl->cull_record_count = 0;
    }
    xs_cl_close_indirect_windows(cl);
    if (cl->cur_pso && cl->cur_pso->is_compute)
    {
        /* passes left out on purpose return before any binding, descriptor or memory work */
        if (xs_pso_left_out(cl->cur_pso) || xs_cl_skip_sky_miss(cl))
        {
            if (cl->dev) InterlockedIncrement(&cl->dev->frame_left_out);
            return;
        }
    }
    if (xs_cut_q2_op(cl, false, 0)) return;
    dbg_record_op(cl, 'C', x, y, z);
    if (cl->cur_pso && cl->cur_pso->is_compute && cl->dev->capture_used_compute)
        xs_capture_used_compute(cl->cur_pso);
    xs_dbg_desc_probe(cl);
    if (cl->cur_pso && cl->cur_pso->is_compute && cl->cur_pso->cs.data && cl->cur_pso->cs.size >= 20 && cl->bound_srv_heap)
    {
        const BYTE *p0 = (const BYTE *)cl->cur_pso->cs.data;
        UINT32 h0 = ((UINT32)p0[4] << 24) | ((UINT32)p0[5] << 16) | ((UINT32)p0[6] << 8) | p0[7];
        if (h0 == 0xdd607f04u || h0 == 0xc0f4a23cu || h0 == 0x9b0f7621u || h0 == 0x6ac03a0du)
        {
            static LONG s_probe_dd = 0, s_probe_c0 = 0, s_probe_9b = 0, s_probe_6a = 0;
            LONG cnt = (h0 == 0xdd607f04u) ? InterlockedIncrement(&s_probe_dd)
                     : (h0 == 0xc0f4a23cu) ? InterlockedIncrement(&s_probe_c0)
                     : (h0 == 0x9b0f7621u) ? InterlockedIncrement(&s_probe_9b)
                                           : InterlockedIncrement(&s_probe_6a);
            if (cnt <= 2)
            {
                struct xs_desc_heap *dh = cl->bound_srv_heap;
                UINT32 slot_off = (h0 == 0xdd607f04u) ? 22u : 86u;
                UINT32 base_x0 = cl->dbg_cmp_tbl_idx[0];
                UINT32 base_x1 = cl->dbg_cmp_tbl_idx[1];
                UINT32 xi0 = base_x0 + slot_off;
                UINT32 xi1 = base_x1;
                UINT32 check_slots[12] = {
                    xi0, xi1,
                    base_x0 + 9u, base_x0 + 16u, base_x0 + 25u, base_x0 + 89u, base_x0 + 185u,
                    base_x1 + 1u, base_x1 + 2u, base_x1 + 3u, base_x1 + 4u, base_x1 + 5u
                };
                int ncheck = (h0 == 0xc0f4a23cu && cnt == 1) ? 12 : 2;
                int k;
                WARN("PROBE_%08x (%u,%u,%u) q=%u t0=%u(sync=%u) t1=%u(sync=%u) hnum=%u xnum=%u ud=[%u,%u,%u,%u]\n",
                        h0, x, y, z, (UINT)cl->m_Type,
                        base_x0, cl->dbg_cmp_tbl_sync[0], base_x1, cl->dbg_cmp_tbl_sync[1],
                        dh->host_num_descs, dh->desc.NumDescriptors,
                        cl->cmp_user_data[0], cl->cmp_user_data[1], cl->cmp_user_data[2], cl->cmp_user_data[3]);
                for (k = 0; k < ncheck; ++k)
                {
                    UINT32 xi = check_slots[k];
                    const struct xs_desc_entry *de = (xi < dh->desc.NumDescriptors) ? &dh->entries[xi] : NULL;
                    const UINT32 *dw = (xi < dh->desc.NumDescriptors && dh->shadow_cpu)
                            ? (const UINT32 *)(dh->shadow_cpu + (SIZE_T)xi * dh->xbox_inc) : NULL;
                    UINT32 d0 = 0xdeadbeefu, d1 = 0xdeadbeefu, d2 = 0xdeadbeefu, d730 = 0xdeadbeefu;
                    UINT64 probe_va = (de && de->gpu_va) ? de->gpu_va : ((de && de->res && de->res->cpu_ptr) ? (UINT64)(uintptr_t)de->res->cpu_ptr : 0);
                    if (probe_va)
                    {
                        MEMORY_BASIC_INFORMATION mbi;
                        if (VirtualQuery((LPCVOID)(uintptr_t)probe_va, &mbi, sizeof(mbi)) == sizeof(mbi)
                                && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
                        {
                            SIZE_T avail = (SIZE_T)(((const BYTE *)mbi.BaseAddress + mbi.RegionSize) - (const BYTE *)(uintptr_t)probe_va);
                            if (avail >= 12) { memcpy(&d0, (const void *)(uintptr_t)probe_va, 4); memcpy(&d1, (const BYTE *)(uintptr_t)probe_va + 4, 4); memcpy(&d2, (const BYTE *)(uintptr_t)probe_va + 8, 4); }
                            if (avail >= 0x734) memcpy(&d730, (const BYTE *)(uintptr_t)probe_va + 0x730, 4);
                        }
                    }
                    if (de)
                        WARN("  SLOT[%d] xi=%u->hi=%u kind=%u res=%p(dim=%u w=%I64u placed=%u fl=%#x map=%u) bsrv=%u va=%#I64x sz=%u str=%u f=%u n=%u shdw=[%#x,%#x,%#x,%#x] mem=[%#x,%#x,%#x @730=%#x]\n",
                                k, xi, xs_desc_host_index(dh, xi), (UINT)de->kind, de->res,
                                de->res ? (UINT)de->res->desc.Dimension : 0u, de->res ? de->res->desc.Width : 0ull,
                                de->res ? (UINT)de->res->is_placed_x : 0u, de->res ? (UINT)de->res->desc.Flags : 0u,
                                (de->res && de->res->mapped_upload_ptr) ? 1u : 0u,
                                (UINT)de->is_buf_srv, de->gpu_va, de->size_bytes, de->srv_stride,
                                (UINT)de->srv_first_elem, de->srv_num_elems,
                                dw ? dw[0] : 0u, dw ? dw[1] : 0u, dw ? dw[2] : 0u, dw ? dw[3] : 0u,
                                d0, d1, d2, d730);
                }
            }
        }
    }
    /* Appending uses the guest shadow state. Sync the PSO's exact descriptor slots
     * before either batched or ordinary dispatch; restore host roots only if not batching. */
    if (cl->cur_pso && cl->cur_pso->cull_setup) xs_cl_close_compute_batch(cl);
    xs_cl_sync_bound_tables(cl, true);
    if (!cl->compute_batch_count) xs_cl_prepare_compute_roots(cl);
    if (ensure_host_pso_bound(cl))
    {
        if (XS_GETENV("XS_METER_TABLES") && cl->cur_pso) xs_trace_meter_tables(cl);
        if (cl->dev->dump_collect) xs_dump_ei_arena(cl);
        if (cl->dev->dump_collect && XS_GETENV("XS_DUMP_INDEX_PRE")) xs_dump_index_counts_before_cull(cl, x);
        if (cl->cur_pso->cull_setup)
            xs_cl_begin_cull_job(cl, x, y, z);
        else if (cl->cur_pso->indexed_cull && cl->indexed_reset.upload && x && y == 1 && z == 1)
            xs_cl_collect_indexed_streams(cl, x);
        else if (cl->cur_pso->cull_pack && cl->cull_record_count && x && y == 1 && z == 1)
            xs_cl_publish_cull_records(cl, true);
        if (cl->cur_pso->cull_pack) xs_cl_finish_indexed_job(cl);
        if (cl->dev && cl->dev->in_3d_world && cl->cur_pso && cl->cur_pso->cs.data && cl->cur_pso->cs.size >= 8 && XS_GETENV("XS_LOG_RUN_CS"))
        {
            const BYTE *bb = (const BYTE *)cl->cur_pso->cs.data;
            UINT32 tag = ((UINT32)bb[4] << 24) | ((UINT32)bb[5] << 16) | ((UINT32)bb[6] << 8) | bb[7];
            if (tag >= 0xf0000000u && tag <= 0xf7ffffffu)
            {
                static UINT32 s_run_seen[64];
                static UINT32 s_run_n = 0;
                UINT32 si;
                bool dup = false;
                for (si = 0; si < s_run_n; ++si) if (s_run_seen[si] == tag) { dup = true; break; }
                if (!dup && s_run_n < 64)
                {
                    char nm[64] = {0};
                    SIZE_T lim = cl->cur_pso->cs.size < 2048 ? cl->cur_pso->cs.size : 2048, pos;
                    s_run_seen[s_run_n++] = tag;
                    for (pos = 0; pos + 4 < lim; ++pos)
                        if (bb[pos] == 'C' && bb[pos + 1] == 'S' && bb[pos + 2] == '_')
                        {
                            UINT n = 0;
                            while (n < 63 && pos + n < lim && bb[pos + n] >= 32 && bb[pos + n] < 127)
                                { nm[n] = (char)bb[pos + n]; n++; }
                            break;
                        }
                    WARN("RUN_CS q=%u tag=%08x (%u,%u,%u) sz=%Iu %s\n", (UINT)cl->m_Type, tag, x, y, z, cl->cur_pso->cs.size, nm);
                }
            }
        }
        if (cl->cur_pso && cl->cur_pso->is_compute && cl->cur_pso->cs.data && cl->cur_pso->cs.size >= 8)
        {
            const BYTE *bb = (const BYTE *)cl->cur_pso->cs.data;
            UINT32 tag = ((UINT32)bb[4] << 24) | ((UINT32)bb[5] << 16) | ((UINT32)bb[6] << 8) | bb[7];
            if (tag == 0xe006fc6eu)
            {
                static LONG s_exec_e0 = 0;
                if (cl->dev && (cl->dev->in_3d_world < 2 || cl->dev->precompile_gate_waiters))
                    xs_device_enter_3d_world(cl->dev, 2);
                if (InterlockedIncrement(&s_exec_e0) == 1 && cl->bound_srv_heap)
                {
                    static const UINT32 t0_offs[] = {2,13,15,22,24,31,42,46,52,54,61,73,83,94,109,110,124,125,127,146,158,164,172,174,177,178};
                    struct xs_desc_heap *dh = cl->bound_srv_heap;
                    UINT32 base_x0 = cl->dbg_cmp_tbl_idx[0], base_x1 = cl->dbg_cmp_tbl_idx[1];
                    const struct xs_root_sig *rs = cl->cur_cmp_rs;
                    UINT k;
                    WARN("EXEC_e006fc6e (%u,%u,%u) q=%u host_pso=%p t0=%u t1=%u rs_np=%u ss=%u/%u/%u dt_pc=%u pc_b=%u ud=[%u,%u,%u,%u] rk=[%u,%u,%u,%u]\n",
                            x, y, z, (UINT)cl->m_Type, cl->cur_pso->host_pso, base_x0, base_x1,
                            rs ? rs->num_params : 0u, rs ? rs->num_static_samplers : 0u,
                            rs ? rs->static_samp_set : 99u, rs ? rs->vk_set_count : 99u,
                            rs ? rs->desc_table_pc_offset : 99u, rs ? rs->total_pc_const_bytes : 99u,
                            cl->cmp_user_data[0], cl->cmp_user_data[1], cl->cmp_user_data[2], cl->cmp_user_data[3],
                            cl->cmp_root_kind[0], cl->cmp_root_kind[1], cl->cmp_root_kind[2], cl->cmp_root_kind[3]);
                    if (rs)
                        for (k = 0; k < rs->num_params; ++k)
                            WARN("  RS_PARAM[%u] type=%u ndw=%u udoff=%u pcoff=%u tidx=%u\n", k,
                                    (UINT)rs->params[k].type, rs->params[k].num_dwords,
                                    rs->params[k].user_data_offset, rs->params[k].pc_offset, rs->params[k].table_idx);
                    for (k = 0; k < ARRAY_SIZE(t0_offs) + 9; ++k)
                    {
                        UINT32 xi = (k < ARRAY_SIZE(t0_offs)) ? (base_x0 + t0_offs[k]) : (base_x1 + (k - ARRAY_SIZE(t0_offs)));
                        const char *tbl = (k < ARRAY_SIZE(t0_offs)) ? "t0" : "t1";
                        UINT32 rel = (k < ARRAY_SIZE(t0_offs)) ? t0_offs[k] : (k - ARRAY_SIZE(t0_offs));
                        const struct xs_desc_entry *de = (xi < dh->desc.NumDescriptors) ? &dh->entries[xi] : NULL;
                        if (de)
                            WARN("  E0X[%s+%u] xi=%u->hi=%u kind=%u bsrv=%u fmt=%u res=%p(dim=%u %I64ux%u) va=%#I64x sz=%u\n",
                                    tbl, rel, xi, xs_desc_host_index(dh, xi), (UINT)de->kind, (UINT)de->is_buf_srv,
                                    (UINT)de->format, de->res, de->res ? (UINT)de->res->desc.Dimension : 0u,
                                    de->res ? de->res->desc.Width : 0ull, de->res ? de->res->desc.Height : 0u,
                                    de->gpu_va, de->size_bytes);
                    }
                }
                if (XS_GETENV("XS_E0_1X1")) { x = 1; y = 2; z = 1; }
            }
        }
        if ((cl->dev->capture_present && (XS_GETENV("XS_CAPTURE_WATCH") || xs_pass_selected(cl->cur_pso)))
                || !xs_cl_emit_compute_batch(cl, x, y, z))
        {
            xs_cl_close_compute_batch(cl);
            if (cl->cmp_roots_clobbered) xs_cl_prepare_compute_roots(cl);
            if (cl->dev->dlssg && cl->cur_pso && cl->cur_pso->is_dlssg_mv_pso && x && y && z)
                xs_dlssg_on_mv_dispatch(cl);
            if (cl->bound_host_pso || ensure_host_pso_bound(cl))
            {
                UINT32 event = cl->dev->capture_present ? xs_pass_begin(cl, "dispatch", NULL, 0, 0, x, y, z) : 0;
                ID3D12GraphicsCommandList6_Dispatch(cl->host_cl, x, y, z);
                if (event) xs_pass_end(cl, event);
                if (cl->dev->screen_light.field && cl->cur_pso
                        && (cl->cur_pso->pass_class & (XS_PASS_PROBE_RESOLVE | XS_PASS_RADIANCE | XS_PASS_HDR_OUTPUT)))
                    xs_cl_screen_light(cl, x, y, z);
            }
        }
    }
    /* An explicit diagnostic fill can also run when the title's pipeline is pending. */
    if (cl->cur_pso && (cl->cur_pso->pass_class & XS_PASS_PROBE_RESOLVE) && x && y && z)
        xs_cl_ambient_stand_in(cl);
}

static void WINAPI xs_cl_Dispatch(struct xs_cmd_list *cl, UINT x, UINT y, UINT z)
{
    LONG64 ft0 = xs_draw_timing_begin();
    cl->hud_dispatches++;
    xs_drawsig_note(cl, 'C', (UINT64)x * y * z);
    xs_cl_Dispatch_i(cl, x, y, z);
    xs_ft_sample_end(XS_FT_DRAW, ft0);
}

static UINT xs_copy_format_bytes(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return 16;
    case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R32G32B32_TYPELESS: return 12;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS: return 8;
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R16G16_TYPELESS: return 4;
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R8G8_TYPELESS: return 2;
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_A8_UNORM: return 1;
    default: return 0;
    }
}

static DXGI_FORMAT xs_concrete_copy_format(DXGI_FORMAT f)
{
    f = xs_sanitize_format(f);
    switch (f)
    {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_UINT;
    case DXGI_FORMAT_R32G32B32_TYPELESS:    return DXGI_FORMAT_R32G32B32_UINT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_UINT;
    case DXGI_FORMAT_R32G32_TYPELESS:       return DXGI_FORMAT_R32G32_UINT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UINT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UINT;
    case DXGI_FORMAT_R16G16_TYPELESS:       return DXGI_FORMAT_R16G16_UINT;
    case DXGI_FORMAT_R32_TYPELESS:          return DXGI_FORMAT_R32_UINT;
    case DXGI_FORMAT_R8G8_TYPELESS:         return DXGI_FORMAT_R8G8_UINT;
    case DXGI_FORMAT_R16_TYPELESS:          return DXGI_FORMAT_R16_UINT;
    case DXGI_FORMAT_R8_TYPELESS:           return DXGI_FORMAT_R8_UINT;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return DXGI_FORMAT_B8G8R8X8_UNORM;
    default:                                return f;
    }
}

static bool xs_rb_alloc_slot(struct xs_device *dev, UINT64 need_bytes, UINT64 align, UINT64 *out_slot)
{
    UINT64 need;
    if (!dev || !dev->host_dev || !need_bytes || !out_slot) return false;
    if (align < 256ull) align = 256ull;
    need = (need_bytes + align - 1ull) & ~(align - 1ull);
    if (need > (8u << 20)) return false;

    if (!dev->rb_ptr)
    {
        D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };
        D3D12_RESOURCE_DESC rd;
        ID3D12Resource *buf = NULL;
        void *p = NULL;
        memset(&rd, 0, sizeof(rd));
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 128u << 20;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&buf)) || !buf) return false;
        if (FAILED(ID3D12Resource_Map(buf, 0, NULL, &p)) || !p) { ID3D12Resource_Release(buf); return false; }
        EnterCriticalSection(&dev->lock);
        if (!dev->rb_ptr) { dev->rb_buf = buf; dev->rb_size = 128u << 20; dev->rb_ptr = p; buf = NULL; }
        LeaveCriticalSection(&dev->lock);
        if (buf) { ID3D12Resource_Unmap(buf, 0, NULL); ID3D12Resource_Release(buf); }
    }
    for (;;)
    {
        LONG head = dev->rb_head;
        UINT64 start = ((UINT64)(UINT32)head + align - 1ull) & ~(align - 1ull);
        LONG next;
        if (start + need > dev->rb_size) start = 0;
        next = (LONG)(start + need);
        if (InterlockedCompareExchange(&dev->rb_head, next, head) == head)
        {
            *out_slot = start;
            return true;
        }
    }
}

bool xs_cl_push_readback(struct xs_cmd_list *cl, const struct xs_readback *rec)
{
    if (cl->rb_count == cl->rb_cap)
    {
        UINT32 nc = cl->rb_cap ? cl->rb_cap * 2 : 16;
        struct xs_readback *nr = cl->rb ? HeapReAlloc(GetProcessHeap(), 0, cl->rb, nc * sizeof(*nr))
                : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*nr));
        if (!nr) return false;
        cl->rb = nr;
        cl->rb_cap = nc;
    }
    cl->rb[cl->rb_count++] = *rec;
    return true;
}

static bool xs_tex_readback_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0)
    {
        const char *e = XS_GETENV("XS_TEXTURE_BACK");
        s_on = !(e && e[0] == '0' && !e[1]) && !XS_GETENV("XS_NO_READBACK");
    }
    return s_on != 0;
}

/* Placed single-mip 2D GPU simulation grids, lookup strips, linear textures, and Map()ped
 * targets that console CPU code (water buoyancy, swimming heightfields, wave/region queries,
 * exposure) samples directly through unified memory without an explicit GPU->buffer copy. */
static bool xs_tex_wants_cpu_readback(const struct xs_resource *r)
{
    UINT bpp;
    UINT64 w, h, row_pitch, pitched_bytes;

    if (xs_linear_readback_enabled() || !xs_tex_readback_enabled() || !r || !r->is_placed_x || r->is_raw_placed
            || !r->cpu_ptr || !r->host_res || !r->xbox_va)
        return false;
    if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || r->desc.MipLevels > 1 || r->desc.DepthOrArraySize > 1 || r->desc.SampleDesc.Count > 1)
        return false;
    if ((r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
            || r->uav_depth_twin || r->uav_stencil_twin)
        return false;
    bpp = xs_copy_format_bytes(xs_concrete_copy_format(r->host_desc.Format ? r->host_desc.Format : r->desc.Format));
    if (!bpp) return false;
    w = r->desc.Width;
    h = r->desc.Height;
    if (!w || !h) return false;
    row_pitch = (w * bpp + 255ull) & ~255ull;
    pitched_bytes = row_pitch * h;
    if (!pitched_bytes || pitched_bytes > (1u << 20))
        return false;
    if (!r->is_tiled || __atomic_load_n(&r->cpu_read_mapped, __ATOMIC_RELAXED))
        return true;
    if (pitched_bytes > (512u << 10))
        return false;
    if (h == 1 && w <= 256)
        return true;
    if (!(w & (w - 1ull)) && !(h & (h - 1ull)) && w * h <= 262144ull)
        return true;
    return false;
}

static void xs_cl_note_tex_readback(struct xs_cmd_list *cl, struct xs_resource *r, D3D12_RESOURCE_STATES state)
{
    UINT32 i;
    if (!cl || !r || !xs_tex_wants_cpu_readback(r)) return;
    for (i = 0; i < cl->tex_rb_count; ++i)
    {
        if (cl->tex_rb[i].res == r)
        {
            cl->tex_rb[i].state = state;
            return;
        }
    }
    if (cl->tex_rb_count < XS_CL_MAX_TEX_RB)
    {
        cl->tex_rb[cl->tex_rb_count].res = r;
        cl->tex_rb[cl->tex_rb_count].state = state;
        cl->tex_rb_count++;
    }
}

static void xs_cl_update_tex_readback_state(struct xs_cmd_list *cl, struct xs_resource *r, D3D12_RESOURCE_STATES state)
{
    UINT32 i;
    if (!cl || !r || !cl->tex_rb_count) return;
    for (i = 0; i < cl->tex_rb_count; ++i)
    {
        if (cl->tex_rb[i].res == r)
        {
            cl->tex_rb[i].state = state;
            return;
        }
    }
}

static D3D12_RESOURCE_STATES xs_cl_get_tex_readback_state(const struct xs_cmd_list *cl, const struct xs_resource *r)
{
    UINT32 i;
    if (cl)
    {
        for (i = 0; i < cl->tex_rb_count; ++i)
            if (cl->tex_rb[i].res == r)
                return cl->tex_rb[i].state;
    }
    return r ? r->current_state : D3D12_RESOURCE_STATE_COMMON;
}

static void xs_cl_flush_tex_readbacks(struct xs_cmd_list *cl)
{
    D3D12_RESOURCE_BARRIER pre_b[XS_CL_MAX_TEX_RB], post_b[XS_CL_MAX_TEX_RB];
    UINT32 i, n_pre = 0, n_post = 0, n;

    if (!cl || !cl->tex_rb_count) return;
    n = cl->tex_rb_count;
    cl->tex_rb_count = 0;
    if (!cl->host_cl || !cl->is_recording || !cl->dev) return;

    for (i = 0; i < n; ++i)
    {
        struct xs_resource *sr = cl->tex_rb[i].res;
        D3D12_RESOURCE_STATES st = cl->tex_rb[i].state & 0x00ffffffu;
        if (!sr || !sr->host_res) continue;
        if (cl->host_type == D3D12_COMMAND_LIST_TYPE_COPY)
            st = (st & (D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE))
                    ? st : D3D12_RESOURCE_STATE_COMMON;
        cl->tex_rb[i].state = st;
        if (st != D3D12_RESOURCE_STATE_COPY_SOURCE)
        {
            memset(&pre_b[n_pre], 0, sizeof(pre_b[n_pre]));
            pre_b[n_pre].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre_b[n_pre].Transition.pResource = sr->host_res;
            pre_b[n_pre].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre_b[n_pre].Transition.StateBefore = st;
            pre_b[n_pre].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            n_pre++;
        }
    }
    if (n_pre)
        ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, n_pre, pre_b);

    for (i = 0; i < n; ++i)
    {
        struct xs_resource *sr = cl->tex_rb[i].res;
        D3D12_RESOURCE_STATES st = cl->tex_rb[i].state;
        DXGI_FORMAT copy_fmt;
        UINT bpp;
        UINT32 w, h, row_pitch;
        UINT64 slice_bytes, slot = 0;
        D3D12_TEXTURE_COPY_LOCATION d, s;
        struct xs_readback rec;

        if (!sr || !sr->host_res) continue;
        copy_fmt = xs_concrete_copy_format(sr->host_desc.Format ? sr->host_desc.Format : sr->desc.Format);
        bpp = xs_copy_format_bytes(copy_fmt);
        w = (UINT32)sr->desc.Width;
        h = sr->desc.Height;
        if (bpp && w && h)
        {
            row_pitch = (w * bpp + 255u) & ~255u;
            slice_bytes = (UINT64)row_pitch * h;
            if (xs_rb_alloc_slot(cl->dev, slice_bytes, 512ull, &slot))
            {
                memset(&d, 0, sizeof(d));
                d.pResource = cl->dev->rb_buf;
                d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                d.PlacedFootprint.Offset = slot;
                d.PlacedFootprint.Footprint.Format = copy_fmt;
                d.PlacedFootprint.Footprint.Width = w;
                d.PlacedFootprint.Footprint.Height = h;
                d.PlacedFootprint.Footprint.Depth = 1;
                d.PlacedFootprint.Footprint.RowPitch = row_pitch;
                memset(&s, 0, sizeof(s));
                s.pResource = sr->host_res;
                s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                s.SubresourceIndex = 0;
                ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &d, 0, 0, 0, &s, NULL);

                memset(&rec, 0, sizeof(rec));
                rec.title_va = sr->xbox_va;
                rec.res_cookie = (UINT64)(UINT_PTR)sr;
                rec.rb_off = (UINT32)slot;
                rec.bytes = (UINT32)slice_bytes;
                rec.row_pitch = row_pitch;
                rec.kind = XS_RB_TEXTURE;
                xs_cl_push_readback(cl, &rec);
            }
        }
        if (st != D3D12_RESOURCE_STATE_COPY_SOURCE)
        {
            memset(&post_b[n_post], 0, sizeof(post_b[n_post]));
            post_b[n_post].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            post_b[n_post].Transition.pResource = sr->host_res;
            post_b[n_post].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            post_b[n_post].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            post_b[n_post].Transition.StateAfter = st;
            n_post++;
        }
    }
    if (n_post)
        ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, n_post, post_b);
}

static void WINAPI xs_cl_CopyBufferRegion(struct xs_cmd_list *cl, struct xs_resource *dst, UINT64 doff,
        struct xs_resource *src, UINT64 soff, UINT64 bytes)
{
    static int s_no_rb = -1;
    xs_cl_cmd_mark(cl, "CopyBufferRegion");
    dbg_bc_site(cl, 5);
    if (s_no_rb < 0) s_no_rb = XS_GETENV("XS_NO_READBACK") ? 1 : 0;
    if (cl->host_cl && dst && dst->host_res && src && src->host_res && bytes)
    {
        if (cl->dev->dump_collect && XS_GETENV("XS_DUMP_EI_ARENA"))
            WARN("EI_COPY f=%I64u dst=%#I64x+%#I64x host=%p src=%#I64x+%#I64x host=%p bytes=%I64u\n",
                    cl->dev->dbg_present_count + 1, dst->xbox_va, doff, dst->host_res,
                    src->xbox_va, soff, src->host_res, bytes);
        cl->hud_copies++;
        xs_diag_copy_add(cl, 0, 1); xs_diag_copy_add(cl, 1, (LONG64)bytes);
        ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, dst->host_res, doff, src->host_res, soff, bytes);
        if (!s_no_rb && dst->is_placed_x && dst->cpu_ptr && dst->xbox_va
                && bytes <= (256u << 10) && doff + bytes <= dst->desc.Width && soff + bytes <= src->desc.Width)
        {
            UINT64 slot = 0;
            if (xs_rb_alloc_slot(cl->dev, bytes, 256ull, &slot))
            {
                struct xs_readback rec;
                ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, cl->dev->rb_buf, slot,
                        src->host_res, soff, bytes);
                memset(&rec, 0, sizeof(rec));
                rec.title_va = dst->xbox_va + doff;
                rec.rb_off = (UINT32)slot;
                rec.bytes = (UINT32)bytes;
                rec.kind = XS_RB_BUFFER_MERGE;
                xs_cl_push_readback(cl, &rec);
            }
        }
    }
}

/* Hold one transfer per linear image and closed piece. A guest reset may
 * release its reference before a deferred submission or its completion. */
struct xs_linear_copy
{
    struct xs_linear_copy *next, **prev;
    struct xs_linear_block *block;
    LONG refs;
    struct xs_resource *owner;
    ID3D12Resource *image;
    D3D12_RESOURCE_STATES state;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    struct gameos_readback copy;
    struct xs_va_range range;
    bool invalid;
};

#define XS_LINEAR_BLOCK_SIZE (2u << 20)
#define XS_LINEAR_SLOT_SIZE (XS_LINEAR_BLOCK_SIZE / 64)

/* Private copy destinations are never returned to the guest. Keep the
 * mapping live across recordings and reserve a disjoint footprint for
 * every copy until its last recording and completion reference is gone. */
struct xs_linear_block
{
    struct xs_linear_block *next, **prev;
    struct xs_linear_pool *pool;
    ID3D12Resource *buffer;
    UINT_PTR data;
    UINT size, bucket;
    UINT64 available, mask;
    struct xs_linear_copy slots[];
};

struct xs_linear_pool
{
    SRWLOCK lock;
    LONG refs;
    UINT64 idle;
    struct xs_linear_block *partial[8];
    struct xs_linear_block *spare[2];
    struct xs_linear_copy *active[XS_VA_REGION_COUNT];
};

/* A command list can outlive the VA change journal. Track live destinations
 * by the region of their first byte, including until the last replay. A
 * transient alias must invalidate a copy even if it is gone at completion.
 * The device lock serializes changes with publication. The pool lock also
 * protects membership against concurrent recording and final release. */
void xs_linear_invalidate_locked(struct xs_device *dev, UINT64 base, UINT64 size)
{
    struct xs_linear_pool *pool = __atomic_load_n(&dev->linear_pool, __ATOMIC_ACQUIRE);
    const UINT64 reach = (XS_LINEAR_SLOT_SIZE << (ARRAY_SIZE(pool->partial) - 1)) - 1;
    struct xs_linear_copy *c;
    UINT64 first, last, end, i;

    if (!pool || !size) return;
    end = base + min(size - 1, UINT64_MAX - base);
    first = (base - min(base, reach)) >> XS_VA_REGION_SHIFT;
    last = min(end >> XS_VA_REGION_SHIFT, first + ARRAY_SIZE(pool->active) - 1);
    AcquireSRWLockExclusive(&pool->lock);
    for (i = first; i <= last; ++i)
        for (c = pool->active[i % ARRAY_SIZE(pool->active)]; c; c = c->next)
            if (c->range.first <= end && c->range.last >= base) c->invalid = true;
    ReleaseSRWLockExclusive(&pool->lock);
}

static void xs_linear_track(struct xs_device *dev, struct xs_linear_copy *c, UINT64 generation)
{
    struct xs_linear_pool *pool = c->block->pool;
    UINT slot = (c->range.first >> XS_VA_REGION_SHIFT) % ARRAY_SIZE(pool->active);

    AcquireSRWLockExclusive(&pool->lock);
    /* Cover changes during acquisition, before the copy joined the list. */
    c->invalid = !xs_va_range_unchanged(dev, &c->range, generation, ReadAcquire64(&dev->va_index.change));
    c->prev = &pool->active[slot];
    if ((c->next = *c->prev)) c->next->prev = &c->next;
    *c->prev = c;
    ReleaseSRWLockExclusive(&pool->lock);
}

static void xs_free_linear_block(struct xs_linear_block *block)
{
    ID3D12Resource_Unmap(block->buffer, 0, NULL);
    ID3D12Resource_Release(block->buffer);
    free(block);
}

void xs_linear_pool_release(struct xs_linear_pool *pool)
{
    struct xs_linear_block *block;
    UINT i;
    if (!pool || InterlockedDecrement(&pool->refs)) return;
    /* A partial block still holds at least one pool reference. */
    for (i = 0; i < ARRAY_SIZE(pool->spare); ++i)
        while ((block = pool->spare[i]))
        {
            pool->spare[i] = block->next;
            xs_free_linear_block(block);
        }
    free(pool);
}

static struct xs_linear_block *xs_create_linear_block(struct xs_device *dev,
        struct xs_linear_pool *pool, UINT size)
{
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_RESOURCE_DESC bd = {0};
    struct xs_linear_block *block;
    UINT count = size == XS_LINEAR_BLOCK_SIZE ? 64 : 1;
    void *data;

    if (!(block = calloc(1, sizeof(*block) + count * sizeof(*block->slots)))) return NULL;
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = size;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(ID3D12Device2_CreateCommittedResource(dev->host_dev, &heap, 0, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void **)&block->buffer))
            || FAILED(ID3D12Resource_Map(block->buffer, 0, NULL, &data)))
    {
        if (block->buffer) ID3D12Resource_Release(block->buffer);
        free(block);
        return NULL;
    }

    block->pool = pool;
    block->size = size;
    block->data = (UINT_PTR)data;
    return block;
}

/* Fill partial blocks first. Only the last recording or submission
 * reference can move a block to the spare list and allow repartitioning.
 * Charge the idle budget only for mappings we can actually release. */
static void xs_linear_link_block(struct xs_linear_block *block)
{
    block->prev = &block->pool->partial[block->bucket];
    if ((block->next = *block->prev)) block->next->prev = &block->next;
    *block->prev = block;
}

static void xs_linear_unlink_block(struct xs_linear_block *block)
{
    *block->prev = block->next;
    if (block->next) block->next->prev = block->prev;
}

static struct xs_linear_copy *xs_linear_acquire(struct xs_device *dev, UINT64 bytes)
{
    struct xs_linear_pool *pool = __atomic_load_n(&dev->linear_pool, __ATOMIC_ACQUIRE);
    struct xs_linear_block *block;
    struct xs_linear_copy *c;
    UINT bucket = 0, bucket_size, slot;

    while ((XS_LINEAR_SLOT_SIZE << bucket) < bytes && bucket + 1 < ARRAY_SIZE(pool->partial)) ++bucket;
    bucket_size = XS_LINEAR_SLOT_SIZE << bucket;
    if (bucket_size < bytes) return NULL;
    if (!pool)
    {
        if (!(pool = calloc(1, sizeof(*pool)))) return NULL;
        pool->refs = 1;
        if (InterlockedCompareExchangePointer((void **)&dev->linear_pool, pool, NULL))
        {
            free(pool);
            pool = __atomic_load_n(&dev->linear_pool, __ATOMIC_ACQUIRE);
        }
    }
    AcquireSRWLockExclusive(&pool->lock);
    if (!(block = pool->partial[bucket]))
    {
        UINT size = max(bucket_size, XS_LINEAR_BLOCK_SIZE);
        UINT index = size > XS_LINEAR_BLOCK_SIZE;

        if ((block = pool->spare[index]))
        {
            pool->spare[index] = block->next;
            pool->idle -= size;
        }
        else
        {
            ReleaseSRWLockExclusive(&pool->lock);
            if (!(block = xs_create_linear_block(dev, pool, size))
                    && (size == bucket_size || !(block = xs_create_linear_block(dev, pool, bucket_size))))
                return NULL;
            AcquireSRWLockExclusive(&pool->lock);
        }
        block->bucket = bucket;
        block->mask = block->available = ~(UINT64)0 >> (64 - block->size / bucket_size);
        xs_linear_link_block(block);
    }
    slot = __builtin_ctzll(block->available);
    block->available &= block->available - 1;
    if (!block->available) xs_linear_unlink_block(block);
    ReleaseSRWLockExclusive(&pool->lock);
    c = &block->slots[slot];
    InterlockedIncrement(&pool->refs);
    c->block = block;
    c->copy.source = block->data + slot * bucket_size;
    c->refs = 1;
    return c;
}

bool xs_linear_readback_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0)
    {
        const char *opt = XS_GETENV("XS_LINEAR_READBACK");
        enabled = opt && !strcmp(opt, "1") && !XS_GETENV("XS_NO_READBACK") && xs_waits_enabled();
    }
    return enabled;
}

void xs_readbacks_ref(const struct xs_readback *records, UINT count)
{
    UINT i;
    for (i = 0; i < count; ++i)
    {
        if (records[i].kind == XS_RB_PASS) xs_pass_copy_ref(records[i].capture);
        else if (records[i].linear) InterlockedIncrement(&records[i].linear->refs);
    }
}

void xs_readbacks_release(const struct xs_readback *records, UINT count)
{
    UINT i;
    for (i = 0; i < count; ++i)
    {
        struct xs_linear_copy *c = records[i].linear;
        struct xs_linear_block *block;
        struct xs_linear_pool *pool;
        if (records[i].kind == XS_RB_PASS)
        {
            xs_pass_copy_release(records[i].capture);
            continue;
        }
        if (!c || InterlockedDecrement(&c->refs)) continue;
        ID3D12Resource_Release(c->image);
        block = c->block;
        pool = block->pool;
        AcquireSRWLockExclusive(&pool->lock);
        *c->prev = c->next;
        if (c->next) c->next->prev = c->prev;
        if (!block->available) xs_linear_link_block(block);
        block->available |= (UINT64)1 << (c - block->slots);
        if (block->available == block->mask)
        {
            UINT index = block->size > XS_LINEAR_BLOCK_SIZE;

            xs_linear_unlink_block(block);
            /* Smaller blocks are single-copy fallbacks on low memory. */
            if (block->size >= XS_LINEAR_BLOCK_SIZE && pool->idle + block->size <= (64u << 20))
            {
                block->next = pool->spare[index];
                pool->spare[index] = block;
                pool->idle += block->size;
                block = NULL;
            }
        }
        else block = NULL;
        ReleaseSRWLockExclusive(&pool->lock);
        if (block) xs_free_linear_block(block);
        xs_linear_pool_release(pool);
    }
}

static LONG xs_linear_call(ULONG op, void *data, ULONG bytes, void *out, ULONG size)
{
    typedef LONG (WINAPI *graphics_call)(ULONG, void *, ULONG, void *, ULONG);
    static graphics_call call;

    if (!call) call = (graphics_call)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDirectGraphicsCall");
    return call ? call(op, data, bytes, out, size) : -1;
}

static void xs_linear_transition(struct xs_cmd_list *cl, struct xs_resource *r,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after, bool invalidate)
{
    const UINT writes = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS
            | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST;
    D3D12_RESOURCE_DESC hd;
    struct gameos_read_epoch epoch;
    UINT64 generation;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    struct gameos_read_range range;
    struct xs_linear_copy *c;
    UINT i, rows;
    UINT64 bytes, row_size;

    if (!r->is_placed_x || r->is_tiled || r->is_raw_placed || !r->cpu_ptr || !r->xbox_va
            || r->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || r->desc.DepthOrArraySize != 1
            || r->desc.MipLevels != 1 || r->desc.SampleDesc.Count > 1 || r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
            || !xs_linear_readback_enabled()) return;

    for (i = cl->part_count ? cl->parts[cl->part_count - 1].rb_end : 0; i < cl->rb_count; ++i)
        if ((c = cl->rb[i].linear) && c->image == r->host_res)
        {
            /* A discard or an unfinished split transition invalidates
             * the earlier write. No transfer has been recorded yet. */
            if (invalidate)
            {
                xs_readbacks_release(&cl->rb[i], 1);
                cl->rb[i].linear = NULL;
            }
            else c->state = after;
            return;
        }
    if (invalidate || !(before & writes)) return;
    hd = ID3D12Resource_GetDesc(r->host_res);
    ID3D12Device2_GetCopyableFootprints(cl->dev->host_dev, &hd, 0, 1, 0, &fp, &rows, &row_size, &bytes);
    if (!bytes || bytes > r->size_bytes || !row_size || !rows || rows != hd.Height || fp.Offset
            || bytes != (rows - 1ull) * fp.Footprint.RowPitch + row_size
            || fp.Footprint.RowPitch != ((row_size + 255ull) & ~255ull)) return;
    if (cl->rb_count == cl->rb_cap)
    {
        UINT cap = cl->rb_cap ? cl->rb_cap * 2 : 16;
        struct xs_readback *rb = cl->rb ? HeapReAlloc(GetProcessHeap(), 0, cl->rb, cap * sizeof(*rb))
                : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*rb));
        if (!rb) return;
        cl->rb = rb;
        cl->rb_cap = cap;
    }
    generation = ReadNoFence64(&cl->dev->va_index.change);
    range = (struct gameos_read_range){r->xbox_va, bytes};
    if (xs_linear_call(GAMEOS_QUERY_READABLE_RANGES, &range, sizeof(range), &epoch, sizeof(epoch))
            || range.readable != bytes || !epoch.sequence || !(c = xs_linear_acquire(cl->dev, bytes))) return;
    c->copy.epoch = epoch;
    c->image = r->host_res;
    ID3D12Resource_AddRef(c->image);
    c->state = after;
    c->owner = r;
    c->range = (struct xs_va_range){r->xbox_va, r->xbox_va + bytes - 1};
    c->copy.address = r->xbox_va;
    c->copy.rows = rows;
    c->copy.pitch = fp.Footprint.RowPitch;
    c->copy.row_bytes = row_size;
    c->footprint = fp;
    c->footprint.Offset = c->copy.source - c->block->data;
    xs_linear_track(cl->dev, c, generation);
    cl->rb[cl->rb_count++] = (struct xs_readback){.linear = c};
}

enum { XS_LINEAR_COPY_BATCH = 32 };

static void xs_record_linear_copies(struct xs_cmd_list *cl, struct xs_linear_copy **copies, UINT count)
{
    D3D12_RESOURCE_BARRIER barriers[XS_LINEAR_COPY_BATCH];
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    UINT i, n = 0;

    for (i = 0; i < count; ++i)
    {
        struct xs_linear_copy *c = copies[i];
        D3D12_RESOURCE_BARRIER *b;

        if (c->state == D3D12_RESOURCE_STATE_COPY_SOURCE) continue;
        b = &barriers[n++];
        b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b->Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b->Transition.pResource = c->image;
        b->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b->Transition.StateBefore = c->state;
        b->Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    if (n) ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, n, barriers);
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    for (i = 0; i < count; ++i)
    {
        dst.pResource = copies[i]->block->buffer;
        dst.PlacedFootprint = copies[i]->footprint;
        src.pResource = copies[i]->image;
        ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &dst, 0, 0, 0, &src, NULL);
    }
    for (i = 0; i < n; ++i)
    {
        barriers[i].Transition.StateAfter = barriers[i].Transition.StateBefore;
        barriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    if (n) ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, n, barriers);
}

static void xs_flush_linear_copies(struct xs_cmd_list *cl)
{
    struct xs_linear_copy *copies[XS_LINEAR_COPY_BATCH];
    UINT i, count = 0;

    /* xs_linear_transition keeps one record per host image per piece.
     * Each image has its own committed allocation or pool slice. Group
     * the transitions without moving copies across a cut or reordering
     * the records published to guest memory on completion. */
    for (i = cl->part_count ? cl->parts[cl->part_count - 1].rb_end : 0; i < cl->rb_count; ++i)
    {
        if (!cl->rb[i].linear) continue;
        copies[count++] = cl->rb[i].linear;
        if (count == ARRAY_SIZE(copies))
        {
            xs_record_linear_copies(cl, copies, count);
            count = 0;
        }
    }
    if (count) xs_record_linear_copies(cl, copies, count);
}

static void xs_land_linear_copy(struct xs_device *dev, struct xs_linear_copy *c)
{
    struct gameos_readback copy = c->copy;
    LONG status = -1;
    EnterCriticalSection(&dev->lock);
    if (!c->invalid && xs_va_owns_range_locked(dev, &c->range, c->owner, c->image))
        status = xs_linear_call(GAMEOS_PUBLISH_READBACK, &copy, sizeof(copy), NULL, 0);
    LeaveCriticalSection(&dev->lock);
    if (XS_GETENV("XS_LINEAR_TRACE"))
        WARN("LINTEST f=%I64u va=%I64x %ux%u %u size=%I64u st=%lx\n", dev->dbg_present_count, copy.address,
                c->footprint.Footprint.Width, copy.rows, (UINT)c->footprint.Footprint.Format,
                c->range.last - c->range.first + 1, status);
}

static void xs_apply_buffer_readback_bytes(struct xs_device *dev, UINT64 title_va, const BYTE *src_bytes,
        UINT32 bytes, bool merge_shadow)
{
    UINT64 off = 0;
    struct xs_resource *res;

    if (!dev || !title_va || !src_bytes || !bytes) return;
    res = xs_va_lookup(dev, title_va, &off);
    if (!res)
    {
        if (!IsBadWritePtr((void *)(UINT_PTR)title_va, bytes))
            memcpy((void *)(UINT_PTR)title_va, src_bytes, bytes);
        return;
    }
    if (!res->cpu_ptr || off + bytes > res->size_bytes) return;
    if (IsBadWritePtr((BYTE *)res->cpu_ptr + off, bytes)) return;
    if (res->sparse)
    {
        xs_sparse_accept_readback(res, off, src_bytes, bytes);
        return;
    }
    if (merge_shadow && res->uav_buf_shadow && off + bytes <= res->desc.Width)
    {
        BYTE *cpu = (BYTE *)res->cpu_ptr + off;
        BYTE *shd = res->uav_buf_shadow + off;
        UINT32 i = 0;
        EnterCriticalSection(&dev->upload_lock);
        xs_uav_invalidate_shadow(res, off, bytes);
        for (; i + 4u <= bytes; i += 4u)
        {
            UINT32 c, s, g;
            memcpy(&c, cpu + i, 4);
            memcpy(&s, shd + i, 4);
            memcpy(&g, src_bytes + i, 4);
            if (c == s) memcpy(cpu + i, &g, 4);
            memcpy(shd + i, &g, 4);
        }
        for (; i < bytes; ++i)
        {
            BYTE g = src_bytes[i];
            if (cpu[i] == shd[i]) cpu[i] = g;
            shd[i] = g;
        }
        LeaveCriticalSection(&dev->upload_lock);
        return;
    }
    {
        bool sync_shadow = res->uav_buf_shadow && off + bytes <= res->desc.Width;
        if (sync_shadow) EnterCriticalSection(&dev->upload_lock);
        memcpy((BYTE *)res->cpu_ptr + off, src_bytes, bytes);
        if (res->mapped_upload_ptr && off + bytes <= res->desc.Width)
            memcpy((BYTE *)res->mapped_upload_ptr + off, src_bytes, bytes);
        if (sync_shadow)
        {
            xs_replace_uav_shadow(res, off, src_bytes, bytes);
            LeaveCriticalSection(&dev->upload_lock);
        }
    }
}

/* Put what a GPU write or copy produced into unified title memory when the list has run,
 * before bottom-of-pipe timeline labels wake CPU consumers. */
void xs_apply_readback(struct xs_device *dev, const struct xs_readback *r)
{
    const BYTE *src_bytes;

    if (r->kind == XS_RB_PASS)
    {
        xs_pass_copy_save(r->capture);
        return;
    }
    if (r->linear)
    {
        xs_land_linear_copy(dev, r->linear);
        return;
    }
    if (!dev || !dev->rb_ptr || !r->bytes || (UINT64)r->rb_off + r->bytes > dev->rb_size) return;
    src_bytes = dev->rb_ptr + r->rb_off;

    if (r->kind == XS_RB_TEXTURE)
    {
        static LONG s_tex_rb_logs;
        bool ok = xs_resource_tile_into_cpu(dev, r->title_va, r->res_cookie, src_bytes, r->row_pitch, r->bytes,
                0, NULL, 0);
        LONG n = InterlockedIncrement(&s_tex_rb_logs);
        if (n <= 24 || !(n & (n - 1)))
            WARN("TEX_RB #%ld f=%I64u va=%#I64x pitch=%u bytes=%u ok=%u w0=%08x\n",
                    (long)n, dev->dbg_present_count, r->title_va, r->row_pitch, r->bytes, ok ? 1u : 0u,
                    r->bytes >= 4 ? *(const UINT32 *)src_bytes : 0u);
        return;
    }
    if (r->kind == XS_RB_TEX_TO_VA)
    {
        BYTE *tmp = HeapAlloc(GetProcessHeap(), 0, r->bytes);
        if (tmp)
        {
            if (xs_resource_tile_into_cpu(dev, 0, r->res_cookie, src_bytes,
                    r->row_pitch, 0, r->src_sub_off, tmp, r->bytes))
                xs_apply_buffer_readback_bytes(dev, r->title_va, tmp, r->bytes, true);
            HeapFree(GetProcessHeap(), 0, tmp);
        }
        return;
    }
    if (r->kind == XS_RB_RAW_VA)
    {
        if (!IsBadWritePtr((void *)(UINT_PTR)r->title_va, r->bytes))
            memcpy((void *)(UINT_PTR)r->title_va, src_bytes, r->bytes);
        return;
    }

    if (xs_eiprobe_enabled() && xs_eiprobe_hash_frame(dev->dbg_present_count + 1))
        WARN("RBLAND f=%I64u va=%#I64x bytes=%u kind=%u hash=%016I64x\n", dev->dbg_present_count + 1, r->title_va,
                r->bytes, (UINT)r->kind, xs_eiprobe_hash_bytes((UINT_PTR)src_bytes, r->bytes));
    xs_apply_buffer_readback_bytes(dev, r->title_va, src_bytes, r->bytes, r->kind == XS_RB_BUFFER_MERGE);
}

/* dst: the title's destination (a placed footprint in a title-memory buffer), s: host source location. */
static void xs_cl_note_readback(struct xs_cmd_list *cl, struct xs_resource *dr, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *s, const struct xs_resource *sr, const D3D12_BOX *box)
{
    struct xs_device *dev = cl->dev;
    const D3D12_SUBRESOURCE_FOOTPRINT *fp = &dst->PlacedFootprint.Footprint;
    UINT bpp = xs_copy_format_bytes(xs_concrete_copy_format(fp->Format));
    UINT64 w = box ? box->right - box->left : fp->Width, h = box ? box->bottom - box->top : fp->Height;
    UINT64 need, first, bytes, slot = 0;
    D3D12_TEXTURE_COPY_LOCATION d;
    struct xs_readback rec;
    static LONG s_logs;
    LONG n = InterlockedIncrement(&s_logs);

    if (n <= 12 || !(n & (n - 1)))
        WARN("READBACK #%ld title buffer %p (va=%#I64x w=%I64u) off=%I64u fmt=%u %ux%u pitch=%u dst=(%u,%u,%u) box=%I64ux%I64u src=%I64ux%u fmt=%u\n",
                (long)n, dr, dr->xbox_va, dr->desc.Width, dst->PlacedFootprint.Offset, (UINT)fp->Format, fp->Width, fp->Height,
                fp->RowPitch, x, y, z, w, h, sr ? sr->desc.Width : 0ull, sr ? sr->desc.Height : 0u, sr ? (UINT)sr->desc.Format : 0u);
    if (!bpp || z || fp->Depth > 1 || !w || !h || !fp->RowPitch) return; /* block formats and volumes: not needed so far */
    first = (UINT64)y * fp->RowPitch + (UINT64)x * bpp;
    bytes = (h - 1) * fp->RowPitch + w * bpp;
    need = (first + bytes + 511ull) & ~511ull;
    if (need > (8u << 20) || dst->PlacedFootprint.Offset + first + bytes > dr->desc.Width) return;
    if (!xs_rb_alloc_slot(dev, need, 512ull, &slot)) return;

    d = *dst;
    d.pResource = dev->rb_buf;
    d.PlacedFootprint.Offset = slot;
    d.PlacedFootprint.Footprint.Format = xs_concrete_copy_format(fp->Format);
    ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &d, x, y, z, s, box);

    memset(&rec, 0, sizeof(rec));
    rec.title_va = dr->xbox_va + dst->PlacedFootprint.Offset + first;
    rec.rb_off = (UINT32)(slot + first);
    rec.bytes = (UINT32)bytes;
    rec.kind = XS_RB_BUFFER_DIRECT;
    if (!xs_cl_push_readback(cl, &rec)) return;
    if (xs_eiprobe_enabled() && xs_eiprobe_hash_frame(dev->dbg_present_count + 1))
        WARN("RBREC f=%I64u cl=%p va=%#I64x bytes=%u fmt=%u %ux%u\n", dev->dbg_present_count + 1, cl,
                rec.title_va, (UINT)bytes, (UINT)fp->Format, (UINT)fp->Width, (UINT)fp->Height);
}

static void WINAPI xs_cl_CopyTextureRegion(struct xs_cmd_list *cl, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
{
    D3D12_TEXTURE_COPY_LOCATION d, s;
    static LONG s_ctr_log;
    xs_cl_cmd_mark(cl, "CopyTextureRegion");
    dbg_bc_site(cl, 6);
    if (!cl->host_cl || !dst || !src) return;
    cl->hud_copies++;
    d = *dst;
    s = *src;
    if (InterlockedIncrement(&s_ctr_log) <= 40)
    {
        struct xs_resource *dr = (struct xs_resource *)dst->pResource;
        struct xs_resource *sr = (struct xs_resource *)src->pResource;
        TRACE("CopyTextureRegion #%ld dst=%p(t=%u %llux%u fmt=%u) <- src=%p(t=%u %llux%u fmt=%u)\n",
                (long)s_ctr_log, dr, d.Type, dr ? (unsigned long long)dr->desc.Width : 0ull, dr ? dr->desc.Height : 0u,
                dr ? (UINT)dr->desc.Format : 0u, sr, s.Type, sr ? (unsigned long long)sr->desc.Width : 0ull,
                sr ? sr->desc.Height : 0u, sr ? (UINT)sr->desc.Format : 0u);
    }
    if (d.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        d.PlacedFootprint.Footprint.Format = xs_sanitize_format(d.PlacedFootprint.Footprint.Format);
    if (s.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        s.PlacedFootprint.Footprint.Format = xs_sanitize_format(s.PlacedFootprint.Footprint.Format);
    if (d.pResource)
    {
        struct xs_resource *dr = (struct xs_resource *)d.pResource;
        if (cl->dev->capture_present)
        {
            xs_pass_watch(cl, dr, "texture-dest", 0, x, y);
            xs_pass_watch(cl, (struct xs_resource *)src->pResource, "texture-src", 0, x, y);
        }
        if (dr->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            __atomic_store_n(&dr->gpu_written, true, __ATOMIC_RELEASE);
            xs_cl_note_tex_readback(cl, dr, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        d.pResource = dr->host_res;
    }
    if (s.pResource)
        s.pResource = ((struct xs_resource *)s.pResource)->host_res;
    if (d.pResource && s.pResource)
    {
        xs_diag_copy_add(cl, 2, 1);
        ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &d, x, y, z, &s, box);
    }
    {
        /* texture -> title-memory buffer: the title reads the result at its own address (XS_NO_READBACK=1: as before) */
        struct xs_resource *dr = (struct xs_resource *)dst->pResource, *sr = (struct xs_resource *)src->pResource;
        static int s_off = -1;
        static int meter_trace = -1;
        static LONG s_tb_logs;
        if (s_off < 0) s_off = XS_GETENV("XS_NO_READBACK") ? 1 : 0;
        if (meter_trace < 0) meter_trace = XS_GETENV("XS_EXPOSURE_TRACE") != NULL;
        if (meter_trace && d.pResource && s.pResource && dr && sr
                && d.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT
                && s.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
                && dr->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                && sr->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
                && sr->desc.Height == 1 && (sr->desc.Width == 1 || sr->desc.Width == 5)
                && d.PlacedFootprint.Footprint.Format == DXGI_FORMAT_R32G32B32A32_FLOAT
                && !box && !y && !z)
        {
            UINT bytes = sr->desc.Width * 16;
            UINT64 offset = d.PlacedFootprint.Offset + (UINT64)x * 16;
            if (offset >= d.PlacedFootprint.Offset && offset < (1ull << 55) && offset <= dr->desc.Width
                    && bytes <= dr->desc.Width - offset)
            {
                __atomic_store_n(&dr->dbg_meter_copy, (offset << 8) | bytes, __ATOMIC_RELAXED);
                WARN("METER_COPY f=%I64u va=%#I64x src=%p offset=%I64u bytes=%u type=%u page=%u\n",
                        cl->dev->dbg_present_count, dr->xbox_va, sr, offset, bytes,
                        dr->heap_props.Type, dr->heap_props.CPUPageProperty);
            }
        }
        if (dr && sr && dr->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                && sr->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && InterlockedIncrement(&s_tb_logs) <= 12)
            WARN("texture to buffer copy: dst %p (va=%#I64x cpu=%p width=%I64u placed=%u) type=%u <- src %p (%I64ux%u fmt=%u) type=%u host=%p/%p\n",
                    dr, dr->xbox_va, dr->cpu_ptr, dr->desc.Width, (UINT)dr->is_placed_x, (UINT)dst->Type,
                    sr, sr->desc.Width, sr->desc.Height, (UINT)sr->desc.Format, (UINT)src->Type, d.pResource, s.pResource);
        if (!s_off && dr && sr && s.pResource && dr->cpu_ptr && dr->xbox_va
                && dr->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                && sr->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
                && dst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        {
            xs_diag_copy_add(cl, 15, 1);
            xs_cl_note_readback(cl, dr, dst, x, y, z, &s, sr, box);
        }
    }
}

static void WINAPI xs_cl_CopyResource(struct xs_cmd_list *cl, struct xs_resource *dst, struct xs_resource *src)
{
    xs_cl_cmd_mark(cl, "CopyResource");
    dbg_bc_site(cl, 7);
    if (cl->host_cl && dst && dst->host_res && src && src->host_res)
    {
        cl->hud_copies++;
        xs_diag_copy_add(cl, 3, 1);
        if (cl->dev->capture_present)
        {
            xs_pass_watch(cl, dst, "copy-dest", 0, 0, 0);
            xs_pass_watch(cl, src, "copy-src", 0, 0, 0);
        }
        if (dst->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            __atomic_store_n(&dst->gpu_written, true, __ATOMIC_RELEASE);
            xs_cl_note_tex_readback(cl, dst, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        ID3D12GraphicsCommandList6_CopyResource(cl->host_cl, dst->host_res, src->host_res);
    }
}

static void WINAPI xs_cl_CopyTiles(struct xs_cmd_list *cl, struct xs_resource *r, const D3D12_TILED_RESOURCE_COORDINATE *c,
        const D3D12_TILE_REGION_SIZE *s, struct xs_resource *b, UINT64 off, D3D12_TILE_COPY_FLAGS fl) {}

static void WINAPI xs_cl_ResolveSubresource(struct xs_cmd_list *cl, struct xs_resource *dst, UINT ds,
        struct xs_resource *src, UINT ss, DXGI_FORMAT fmt)
{
    xs_cl_cmd_mark(cl, "ResolveSubresource");
    xs_cl_cmd_mark(cl, "CopyTiles");
    dbg_bc_site(cl, 8);
    if (cl->host_cl && dst && dst->host_res && src && src->host_res)
    {
        cl->hud_copies++;
        xs_diag_copy_add(cl, 3, 1);
        if (dst->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            __atomic_store_n(&dst->gpu_written, true, __ATOMIC_RELEASE);
            xs_cl_note_tex_readback(cl, dst, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        }
        ID3D12GraphicsCommandList6_ResolveSubresource(cl->host_cl, dst->host_res, ds, src->host_res, ss, xs_sanitize_format(fmt));
    }
}

static void WINAPI xs_cl_IASetPrimitiveTopology(struct xs_cmd_list *cl, D3D12_PRIMITIVE_TOPOLOGY topo)
{
    if (cl->cur_topology != topo) xs_cl_close_mesh_merge(cl);
    cl->cur_topology = topo;
    /* Xbox Scarlett extended primitive topologies -> standard D3D12/Vulkan equivalents */
    switch ((UINT)topo)
    {
        case 6u:  /* D3D_PRIMITIVE_TOPOLOGY_TRIANGLEFAN */
        case 17u: /* D3D_PRIMITIVE_TOPOLOGY_RECTLIST */
        case 19u: /* D3D_PRIMITIVE_TOPOLOGY_QUADLIST */
            topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            break;
        case 18u: /* D3D_PRIMITIVE_TOPOLOGY_LINELOOP */
            topo = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
            break;
        case 20u: /* D3D_PRIMITIVE_TOPOLOGY_QUADSTRIP */
            topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
            break;
        default:
            break;
    }
    if (cl->host_cl) ID3D12GraphicsCommandList6_IASetPrimitiveTopology(cl->host_cl, topo);
}

static void WINAPI xs_cl_RSSetViewports(struct xs_cmd_list *cl, UINT cnt, const D3D12_VIEWPORT *vp)
{
    if (xs_cl_should_dump(cl) && cnt && vp)
        WARN("FDUMP[%I64u] RSSetViewports cnt=%u [0]=(%.1f,%.1f %.1fx%.1f z=%.2f..%.2f)\n",
                cl->dev->dbg_present_count, cnt, vp[0].TopLeftX, vp[0].TopLeftY, vp[0].Width, vp[0].Height, vp[0].MinDepth, vp[0].MaxDepth);
    if (cnt && vp)
    {
        UINT n = cnt > 16u ? 16u : cnt;
        if (cl->mesh_merge.count && (cnt > n || cl->cur_viewport_count != n
                || memcmp(cl->cur_viewports, vp, n * sizeof(*vp))))
            xs_cl_close_mesh_merge(cl);
        memcpy(cl->cur_viewports, vp, n * sizeof(*vp));
        cl->cur_viewport_count = n;
    }
    if (cl->host_cl && cnt && vp) ID3D12GraphicsCommandList6_RSSetViewports(cl->host_cl, cnt, vp);
}

static void WINAPI xs_cl_RSSetScissorRects(struct xs_cmd_list *cl, UINT cnt, const D3D12_RECT *r)
{
    if (xs_cl_should_dump(cl) && cnt && r)
        WARN("FDUMP[%I64u] RSSetScissorRects cnt=%u [0]=(%ld,%ld..%ld,%ld)\n",
                cl->dev->dbg_present_count, cnt, (long)r[0].left, (long)r[0].top, (long)r[0].right, (long)r[0].bottom);
    if (cnt && r)
    {
        UINT n = cnt > 16u ? 16u : cnt;
        if (cl->mesh_merge.count && (cnt > n || cl->cur_scissor_count != n
                || memcmp(cl->cur_scissors, r, n * sizeof(*r))))
            xs_cl_close_mesh_merge(cl);
        memcpy(cl->cur_scissors, r, n * sizeof(*r));
        cl->cur_scissor_count = n;
    }
    if (cl->host_cl && cnt && r) ID3D12GraphicsCommandList6_RSSetScissorRects(cl->host_cl, cnt, r);
}

static void WINAPI xs_cl_OMSetBlendFactor(struct xs_cmd_list *cl, const FLOAT f[4])
{
    xs_cl_close_mesh_merge(cl);
    if (f) { memcpy(cl->cur_blend_factor, f, sizeof(cl->cur_blend_factor)); cl->cur_blend_factor_set = true; }
    if (cl->host_cl) ID3D12GraphicsCommandList6_OMSetBlendFactor(cl->host_cl, f);
}

static void WINAPI xs_cl_OMSetStencilRef(struct xs_cmd_list *cl, UINT ref)
{
    if (!cl->cur_stencil_ref_set || cl->cur_stencil_ref != ref) xs_cl_close_mesh_merge(cl);
    cl->cur_stencil_ref = ref;
    cl->cur_stencil_ref_set = true;
    if (xs_cl_should_dump(cl))
        WARN("FDUMP[%I64u] OMSetStencilRef ref=%u\n", cl->dev->dbg_present_count, ref);
    if (cl->host_cl) ID3D12GraphicsCommandList6_OMSetStencilRef(cl->host_cl, ref);
}

static void WINAPI xs_cl_SetPipelineState(struct xs_cmd_list *cl, struct xs_pso *pso)
{
    bool multi = xs_compute_multi_batch_enabled();
    if (cl->cur_pso != pso)
    {
        cl->hud_pso_binds++;
        xs_cl_close_mesh_merge(cl);
        if (!multi || !pso || !pso->is_compute)
        {
            xs_diag_cb_close(cl, 0u);
            xs_cl_close_compute_batch(cl);
        }
    }
    else if (cl->compute_batch_count || cl->mesh_merge.count) return;
    else if (pso && pso->host_pso && cl->bound_host_pso == pso->host_pso
            && !(cl->cur_topology == 17u && !pso->is_compute && !pso->is_mesh && !pso->has_rect_gs && !pso->gs.data))
        return;
    cl->cur_pso = pso;
    cl->bound_host_pso = NULL;
    if (multi && cl->compute_batch_count && pso && pso->is_compute
            && ReadPointerAcquire((void *const volatile *)&pso->compute_batch_pso))
        return;
    if (cl->host_cl && pso && pso->host_pso
            && !(cl->cur_topology == 17u && !pso->is_compute && !pso->is_mesh && !pso->has_rect_gs && !pso->gs.data))
    {
        ID3D12GraphicsCommandList6_SetPipelineState(cl->host_cl, pso->host_pso);
        cl->bound_host_pso = pso->host_pso;
    }
}

static bool xs_fmt_has_stencil(DXGI_FORMAT fmt)
{
    return fmt == DXGI_FORMAT_D24_UNORM_S8_UINT || fmt == DXGI_FORMAT_R24G8_TYPELESS
            || fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || fmt == DXGI_FORMAT_R32G8X24_TYPELESS;
}

static DXGI_FORMAT xs_host_dsv_format(DXGI_FORMAT fmt)
{
    if (fmt == DXGI_FORMAT_R24G8_TYPELESS) return DXGI_FORMAT_D24_UNORM_S8_UINT;
    if (fmt == DXGI_FORMAT_R32G8X24_TYPELESS) return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    if (fmt == DXGI_FORMAT_R32_TYPELESS) return DXGI_FORMAT_D32_FLOAT;
    if (fmt == DXGI_FORMAT_R16_TYPELESS) return DXGI_FORMAT_D16_UNORM;
    return fmt;
}

static void xs_cl_restore_after_twin_pass(struct xs_cmd_list *cl)
{
    ID3D12DescriptorHeap *heaps[2];
    UINT hn = 0;

    if (cl->bound_srv_heap && cl->bound_srv_heap->host_heap)
        heaps[hn++] = cl->bound_srv_heap->host_heap;
    if (cl->bound_smp_heap && cl->bound_smp_heap->host_heap)
        heaps[hn++] = cl->bound_smp_heap->host_heap;
    if (hn)
        ID3D12GraphicsCommandList6_SetDescriptorHeaps(cl->host_cl, hn, heaps);

    if (cl->cur_gfx_rs && cl->cur_gfx_rs->host_rs)
        ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, cl->cur_gfx_rs->host_rs);
    cl->gfx_counted_root = NULL;
    cl->gfx_quad = false;
    if (cl->cur_gfx_rs) cl->gfx_roots_clobbered = true;
    if (cl->cur_cmp_rs) cl->cmp_roots_clobbered = true;
    cl->bound_host_pso = NULL;

    if (cl->cur_host_rtv_count || cl->cur_has_host_dsv)
        ID3D12GraphicsCommandList6_OMSetRenderTargets(cl->host_cl, cl->cur_host_rtv_count,
                cl->cur_host_rtv_count ? cl->cur_host_rtvs : NULL, cl->cur_host_rtv_single,
                cl->cur_has_host_dsv ? &cl->cur_host_dsv : NULL);
    if (cl->cur_viewport_count)
        ID3D12GraphicsCommandList6_RSSetViewports(cl->host_cl, cl->cur_viewport_count, cl->cur_viewports);
    if (cl->cur_scissor_count)
        ID3D12GraphicsCommandList6_RSSetScissorRects(cl->host_cl, cl->cur_scissor_count, cl->cur_scissors);
    if (cl->cur_topology)
        xs_cl_IASetPrimitiveTopology(cl, cl->cur_topology);
}

static bool xs_ensure_depth_twin_heaps(struct xs_device *dev, struct xs_resource *xr,
        DXGI_FORMAT dsv_fmt, UINT32 mips, UINT32 slices)
{
    UINT32 count = mips * slices;
    UINT32 slice, mip, srv_inc, dsv_inc;

    if (xr->uav_depth_twin_srv_heap && xr->uav_depth_dsv_heap)
        return true;
    if (!dev || !dev->host_dev || !xr->uav_depth_twin || !xr->host_res || !count)
        return false;

    xs_desc_lock_global(dev);
    if (!xr->uav_depth_twin_srv_heap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd;
        ID3D12DescriptorHeap *heap = NULL;
        memset(&hd, 0, sizeof(hd));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = count;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (SUCCEEDED(ID3D12Device2_CreateDescriptorHeap(dev->host_dev, &hd,
                &IID_ID3D12DescriptorHeap, (void **)&heap)) && heap)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
            srv_inc = ID3D12Device2_GetDescriptorHandleIncrementSize(dev->host_dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (slice = 0; slice < slices; ++slice)
            {
                for (mip = 0; mip < mips; ++mip)
                {
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv;
                    D3D12_CPU_DESCRIPTOR_HANDLE h;
                    memset(&sv, 0, sizeof(sv));
                    sv.Format = (xr->uav_depth_twin_fmt == DXGI_FORMAT_R16_TYPELESS)
                            ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_FLOAT;
                    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Texture2DArray.MostDetailedMip = mip;
                    sv.Texture2DArray.MipLevels = 1;
                    sv.Texture2DArray.FirstArraySlice = slice;
                    sv.Texture2DArray.ArraySize = 1;
                    h.ptr = cpu.ptr + (SIZE_T)(slice * mips + mip) * srv_inc;
                    ID3D12Device2_CreateShaderResourceView(dev->host_dev, xr->uav_depth_twin, &sv, h);
                }
            }
            xr->uav_depth_twin_srv_heap = heap;
        }
    }
    if (!xr->uav_depth_dsv_heap)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd;
        ID3D12DescriptorHeap *heap = NULL;
        memset(&hd, 0, sizeof(hd));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hd.NumDescriptors = count;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (SUCCEEDED(ID3D12Device2_CreateDescriptorHeap(dev->host_dev, &hd,
                &IID_ID3D12DescriptorHeap, (void **)&heap)) && heap)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
            dsv_inc = ID3D12Device2_GetDescriptorHandleIncrementSize(dev->host_dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
            for (slice = 0; slice < slices; ++slice)
            {
                for (mip = 0; mip < mips; ++mip)
                {
                    D3D12_DEPTH_STENCIL_VIEW_DESC dv;
                    D3D12_CPU_DESCRIPTOR_HANDLE h;
                    memset(&dv, 0, sizeof(dv));
                    dv.Format = dsv_fmt;
                    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
                    dv.Texture2DArray.MipSlice = mip;
                    dv.Texture2DArray.FirstArraySlice = slice;
                    dv.Texture2DArray.ArraySize = 1;
                    h.ptr = cpu.ptr + (SIZE_T)(slice * mips + mip) * dsv_inc;
                    ID3D12Device2_CreateDepthStencilView(dev->host_dev, xr->host_res, &dv, h);
                }
            }
            xr->uav_depth_dsv_heap = heap;
        }
    }
    xs_desc_unlock_global(dev);
    return (xr->uav_depth_twin_srv_heap && xr->uav_depth_dsv_heap);
}

static HRESULT (CDECL *xs_vkd3d_enhanced_barrier)(ID3D12GraphicsCommandList *list,
        UINT32 mem_sync_before, UINT32 mem_sync_after,
        UINT32 mem_access_before, UINT32 mem_access_after,
        UINT32 image_count, const struct vkd3d_enhanced_image_barrier *images);
static HRESULT (CDECL *xs_vkd3d_full_barrier)(ID3D12GraphicsCommandList *list);
static INIT_ONCE xs_barrier_procs_once = INIT_ONCE_STATIC_INIT;

static BOOL WINAPI xs_init_barrier_procs(INIT_ONCE *once, void *param, void **context)
{
    HMODULE mod = GetModuleHandleW(L"wined3d.dll");
    if (mod)
    {
        xs_vkd3d_enhanced_barrier = (void *)GetProcAddress(mod, "vkd3d_enhanced_barrier");
        xs_vkd3d_full_barrier = (void *)GetProcAddress(mod, "vkd3d_full_memory_barrier");
    }
    return TRUE;
}

static inline bool xs_enhanced_barrier_ready(void)
{
    static int enabled = -1;
    if (enabled < 0)
    {
        const char *e = XS_GETENV("XS_ENHANCED_BARRIER");
        enabled = !(e && e[0] == '0' && !e[1]);
    }
    if (!enabled) return false;
    InitOnceExecuteOnce(&xs_barrier_procs_once, xs_init_barrier_procs, NULL, NULL);
    return xs_vkd3d_enhanced_barrier != NULL;
}

#define XS_DEFER_MAX_IMGS 64u

static inline void xs_barrier_merge_access(UINT32 *dst, UINT32 src)
{
    if (src == 0x80000000u) return; /* NO_ACCESS */
    *dst &= ~0x80000000u;
    if (!src) *dst |= 0x40000000u; /* ACCESS_COMMON */
    else *dst |= (src & ~0x80000000u);
}

static inline bool xs_barrier_is_read_only_access(UINT32 access)
{
    const UINT32 write_bits = D3D12_BARRIER_ACCESS_RENDER_TARGET | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS
            | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE | D3D12_BARRIER_ACCESS_STREAM_OUTPUT
            | D3D12_BARRIER_ACCESS_COPY_DEST | D3D12_BARRIER_ACCESS_RESOLVE_DEST
            | D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE;
    if (access == 0x80000000u) return true; /* NO_ACCESS */
    if (!access) return false; /* ACCESS_COMMON may include writes */
    return (access & write_bits) == 0;
}

/* A read followed by a different read can extend a previous write's
 * visibility, e.g. UAV -> shader resource -> indirect argument. This
 * also applies when the producer was recorded on a different list. */
static inline bool xs_memory_barrier_needed(UINT32 before, UINT32 after)
{
    if (before == D3D12_BARRIER_ACCESS_NO_ACCESS) return !xs_barrier_is_read_only_access(after);
    if (after == D3D12_BARRIER_ACCESS_NO_ACCESS) return !xs_barrier_is_read_only_access(before);
    return true;
}

static inline bool xs_barrier_coalesce_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0)
    {
        const char *e = XS_GETENV("XS_BARRIER_COALESCE");
        s_on = (!e || e[0] != '0') ? 1 : 0;
    }
    return s_on != 0;
}

static inline bool xs_defer_barriers_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0)
    {
        const char *e = XS_GETENV("XS_DEFER_BARRIERS");
        s_on = (!e || e[0] != '0') ? 1 : 0;
    }
    return s_on != 0;
}

static bool xs_cl_emit_scoped_barrier(struct xs_cmd_list *cl, UINT32 sb, UINT32 sa, UINT32 ab, UINT32 aa,
        UINT32 image_count, const struct vkd3d_enhanced_image_barrier *images)
{
    bool uav = !image_count && ab == D3D12_BARRIER_ACCESS_UNORDERED_ACCESS
            && aa == D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;

    /* A shader dependency cannot cover an indirect fetch, transfer, or other
     * access just because the stage masks match. Keep one actual UAV pair.
     * A->B and C->D separately give no guarantee for A->D. */
    if (uav && xs_barrier_coalesce_enabled() && !(sb & ~cl->uav_barrier_sb) && !(sa & ~cl->uav_barrier_sa))
        return false;

    xs_cl_forget_uav_barrier(cl);
    if (FAILED(xs_vkd3d_enhanced_barrier((ID3D12GraphicsCommandList *)cl->host_cl,
            sb, sa, ab, aa, image_count, image_count ? images : NULL)))
        return false;
    if (uav)
    {
        cl->uav_barrier_sb = sb;
        cl->uav_barrier_sa = sa;
    }
    return true;
}

static void xs_cl_flush_deferred_barriers(struct xs_cmd_list *cl)
{
    UINT32 sb, sa, ab, aa, img_n;
    const struct vkd3d_enhanced_image_barrier *imgs;
    if (!cl || !cl->defer_bar_active) return;
    sb = cl->defer_mem_sb;
    sa = cl->defer_mem_sa;
    ab = cl->defer_mem_ab;
    aa = cl->defer_mem_aa;
    img_n = cl->defer_img_n;
    imgs = (const struct vkd3d_enhanced_image_barrier *)cl->defer_imgs;
    cl->defer_bar_active = false;
    cl->defer_mem_sb = 0;
    cl->defer_mem_sa = 0;
    cl->defer_mem_ab = 0x80000000u;
    cl->defer_mem_aa = 0x80000000u;
    cl->defer_img_n = 0;
    if (!cl->host_cl || (!sb && !sa && !img_n)) return;
    {
        static int s_scope = -1;
        if (s_scope < 0)
        {
            const char *e = XS_GETENV("XS_SCOPE_COMPUTE_BARRIER");
            s_scope = (e && e[0] == '0') ? 0 : 1;
        }
        if (s_scope && !img_n)
        {
            if (cl->m_Type == D3D12_COMMAND_LIST_TYPE_COMPUTE)
            {
                if (sb & (0x1000u | 0x2000u)) sb = (sb & ~(0x1000u | 0x2000u)) | 0x80u;
                if (sa & (0x1000u | 0x2000u)) sa = (sa & ~(0x1000u | 0x2000u)) | 0x80u;
            }
            else if (!cl->bar_seen_gfx && cl->bar_seen_cmp)
            {
                if (sb & (0x1000u | 0x2000u)) sb = (sb & ~(0x1000u | 0x2000u)) | 0x80u;
            }
        }
    }
    if (!xs_cl_emit_scoped_barrier(cl, sb, sa, ab, aa, img_n, imgs)) return;
    if (xs_diag_gpu_enabled() && cl->dev && cl->dev->dbg_present_count >= 1850 && cl->dev->dbg_present_count <= 1950)
    {
        InterlockedIncrement(&g_bar_diag[5]);
        xs_diag_record_bar_tuple(cl->dev, sb, sa, ab, aa, img_n);
    }
    if (sb & (0x1u | 0x2u | 0x1000u)) cl->bar_seen_gfx = false;
    if (sb & (0x1u | 0x80u | 0x1000u)) cl->bar_seen_cmp = false;
}

static void xs_cl_defer_mem_barrier(struct xs_cmd_list *cl, UINT32 sb, UINT32 sa, UINT32 ab, UINT32 aa)
{
    cl->part_work = true;
    cl->part_wait_barrier = false;
    if (!cl->defer_bar_active)
    {
        cl->defer_bar_active = true;
        cl->defer_mem_sb = 0;
        cl->defer_mem_sa = 0;
        cl->defer_mem_ab = 0x80000000u;
        cl->defer_mem_aa = 0x80000000u;
        cl->defer_img_n = 0;
    }
    cl->defer_mem_sb |= sb;
    cl->defer_mem_sa |= sa;
    xs_barrier_merge_access(&cl->defer_mem_ab, ab);
    xs_barrier_merge_access(&cl->defer_mem_aa, aa);
}

static void xs_cl_defer_img_barrier(struct xs_cmd_list *cl, const struct vkd3d_enhanced_image_barrier *ib)
{
    struct vkd3d_enhanced_image_barrier *imgs = (struct vkd3d_enhanced_image_barrier *)cl->defer_imgs;
    UINT32 k;
    cl->part_work = true;
    cl->part_wait_barrier = false;
    if (!imgs)
    {
        imgs = HeapAlloc(GetProcessHeap(), 0, XS_DEFER_MAX_IMGS * sizeof(*imgs));
        if (!imgs)
        {
            xs_cl_flush_deferred_barriers(cl);
            xs_vkd3d_enhanced_barrier((ID3D12GraphicsCommandList *)cl->host_cl, 0, 0, 0x80000000u, 0x80000000u, 1, ib);
            return;
        }
        cl->defer_imgs = imgs;
    }
    if (cl->defer_bar_active)
    {
        if (cl->defer_img_n >= XS_DEFER_MAX_IMGS)
            xs_cl_flush_deferred_barriers(cl);
        else
        {
            for (k = 0; k < cl->defer_img_n; ++k)
            {
                if (imgs[k].resource == ib->resource
                        && (imgs[k].subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
                            || ib->subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
                            || imgs[k].subresource == ib->subresource))
                {
                    xs_cl_flush_deferred_barriers(cl);
                    break;
                }
            }
        }
    }
    if (!cl->defer_bar_active)
    {
        cl->defer_bar_active = true;
        cl->defer_mem_sb = 0;
        cl->defer_mem_sa = 0;
        cl->defer_mem_ab = 0x80000000u;
        cl->defer_mem_aa = 0x80000000u;
        cl->defer_img_n = 0;
    }
    imgs[cl->defer_img_n++] = *ib;
}

static inline void xs_cl_emit_full_barrier(struct xs_cmd_list *cl)
{
    if (xs_defer_barriers_enabled() && xs_enhanced_barrier_ready())
    {
        xs_cl_defer_mem_barrier(cl, 0x1u, 0x1u, 0u, 0u);
        return;
    }
    xs_cl_flush_deferred_barriers(cl);
    InitOnceExecuteOnce(&xs_barrier_procs_once, xs_init_barrier_procs, NULL, NULL);
    if (xs_vkd3d_full_barrier
            && SUCCEEDED(xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl)))
        return;
    {
        D3D12_RESOURCE_BARRIER uav = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV};
        ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &uav);
    }
}

void xs_pass_barrier(struct xs_cmd_list *cl)
{
    xs_cl_emit_full_barrier(cl);
    xs_cl_flush_deferred_barriers(cl);
}

static void xs_cl_emit_transition(ID3D12GraphicsCommandList6 *hcl, ID3D12Resource *res,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER tb;
    if (!hcl || !res || before == after) return;
    memset(&tb, 0, sizeof(tb));
    tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    tb.Transition.pResource = res;
    tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    tb.Transition.StateBefore = before;
    tb.Transition.StateAfter = after;
    ID3D12GraphicsCommandList6_ResourceBarrier(hcl, 1, &tb);
}

/* Synchronize color UAV twins (uav_stencil_twin & uav_depth_twin) back into the real
 * depth/stencil host texture, leaving xr->host_res in target_state and twins in UNORDERED_ACCESS. */
static void xs_cl_sync_depth_twins_to_host(struct xs_cmd_list *cl, struct xs_resource *xr,
        D3D12_RESOURCE_STATES cur_state, D3D12_RESOURCE_STATES target_state)
{
    DXGI_FORMAT hfmt;
    UINT32 mips, slices, plane_stride, sub;
    bool has_stencil, ran_gfx_pass = false;
    D3D12_RESOURCE_BARRIER uav_b;
    LONG cleared_bits = 0;
    dbg_bc_site(cl, 3);

    if (!cl || !cl->host_cl || !xr || !xr->host_res || xr->desc.SampleDesc.Count > 1)
    {
        if (cl && cl->host_cl && xr && xr->host_res && cur_state != target_state)
            xs_cl_emit_transition(cl->host_cl, xr->host_res, cur_state, target_state);
        if (xr) xr->current_state = target_state;
        return;
    }

    hfmt = xs_sanitize_format(xr->desc.Format);
    has_stencil = xs_fmt_has_stencil(hfmt);
    mips = xr->desc.MipLevels ? xr->desc.MipLevels : 1u;
    slices = xr->desc.DepthOrArraySize ? xr->desc.DepthOrArraySize : 1u;
    plane_stride = mips * slices;

    /* Ensure prior UAV shader writes to twins are visible before copying/sampling */
    if (xs_enhanced_barrier_ready())
    {
        xs_vkd3d_enhanced_barrier((ID3D12GraphicsCommandList *)cl->host_cl,
                0x1000u /* ALL_SHADING */, 0x210u /* COPY | PIXEL_SHADING */,
                0x10u /* UNORDERED_ACCESS */, 0x880u /* COPY_SOURCE | SHADER_RESOURCE */,
                0, NULL);
    }
    else
    {
        memset(&uav_b, 0, sizeof(uav_b));
        uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav_b.UAV.pResource = NULL;
        ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &uav_b);
    }

    /* 1) Stencil twin (R8_TYPELESS) -> host_res stencil plane (plane 1) via CopyTextureRegion */
    if (xr->uav_stencil_twin && has_stencil)
    {
        xs_cl_emit_transition(cl->host_cl, xr->uav_stencil_twin,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        xs_cl_emit_transition(cl->host_cl, xr->host_res, cur_state, D3D12_RESOURCE_STATE_COPY_DEST);
        cur_state = D3D12_RESOURCE_STATE_COPY_DEST;

        for (sub = 0; sub < plane_stride; ++sub)
        {
            D3D12_TEXTURE_COPY_LOCATION dl, sl;
            memset(&dl, 0, sizeof(dl));
            dl.pResource = xr->host_res;
            dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dl.SubresourceIndex = plane_stride + sub;
            memset(&sl, 0, sizeof(sl));
            sl.pResource = xr->uav_stencil_twin;
            sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sl.SubresourceIndex = sub;
            ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &dl, 0, 0, 0, &sl, NULL);
        }

        xs_cl_emit_transition(cl->host_cl, xr->uav_stencil_twin,
                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cleared_bits |= 2;
    }

    /* 2) Depth twin -> host_res depth plane (plane 0) */
    if (xr->uav_depth_twin)
    {
        if (!has_stencil)
        {
            /* Single-plane depth (D32_FLOAT / D16_UNORM): direct CopyTextureRegion */
            xs_cl_emit_transition(cl->host_cl, xr->uav_depth_twin,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            xs_cl_emit_transition(cl->host_cl, xr->host_res, cur_state, D3D12_RESOURCE_STATE_COPY_DEST);
            cur_state = D3D12_RESOURCE_STATE_COPY_DEST;

            for (sub = 0; sub < plane_stride; ++sub)
            {
                D3D12_TEXTURE_COPY_LOCATION dl, sl;
                memset(&dl, 0, sizeof(dl));
                dl.pResource = xr->host_res;
                dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dl.SubresourceIndex = sub;
                memset(&sl, 0, sizeof(sl));
                sl.pResource = xr->uav_depth_twin;
                sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                sl.SubresourceIndex = sub;
                ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &dl, 0, 0, 0, &sl, NULL);
            }

            xs_cl_emit_transition(cl->host_cl, xr->uav_depth_twin,
                    D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cleared_bits |= 1;
        }
        else if (cl->m_Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        {
            /* Defer combined depth-plane graphics pass until a DIRECT command list transitions xr */
            InterlockedOr(&xr->uav_twin_dirty, 1);
        }
        else
        {
            /* Combined depth-stencil (e.g. Xbox D16_UNORM_S8_UINT -> host D24_UNORM_S8_UINT):
             * draw fullscreen triangle writing gl_FragDepth with StencilEnable=FALSE. */
            DXGI_FORMAT dsv_fmt = xs_host_dsv_format(hfmt);
            bool is_u16 = (xr->uav_depth_twin_fmt == DXGI_FORMAT_R16_TYPELESS);
            ID3D12RootSignature *copy_rs = NULL;
            ID3D12PipelineState *copy_pso = xs_device_get_depth_copy_pso(cl->dev, is_u16, dsv_fmt, &copy_rs);
            if (copy_pso && copy_rs && xs_ensure_depth_twin_heaps(cl->dev, xr, dsv_fmt, mips, slices))
            {
                D3D12_CPU_DESCRIPTOR_HANDLE dsv_base =
                        ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(xr->uav_depth_dsv_heap);
                UINT32 dsv_inc = ID3D12Device2_GetDescriptorHandleIncrementSize(
                        cl->dev->host_dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
                UINT32 slice, mip;

                xs_cl_emit_transition(cl->host_cl, xr->uav_depth_twin,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                xs_cl_emit_transition(cl->host_cl, xr->host_res, cur_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                cur_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;

                ID3D12GraphicsCommandList6_SetDescriptorHeaps(cl->host_cl, 1, &xr->uav_depth_twin_srv_heap);
                ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, copy_rs);
                ID3D12GraphicsCommandList6_SetPipelineState(cl->host_cl, copy_pso);
                ID3D12GraphicsCommandList6_IASetPrimitiveTopology(cl->host_cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

                for (slice = 0; slice < slices; ++slice)
                {
                    for (mip = 0; mip < mips; ++mip)
                    {
                        UINT32 slot = slice * mips + mip;
                        UINT32 w = (UINT32)(xr->desc.Width >> mip);
                        UINT32 h = (UINT32)((xr->desc.Height ? xr->desc.Height : 1u) >> mip);
                        D3D12_CPU_DESCRIPTOR_HANDLE dsv_h;
                        D3D12_VIEWPORT vp;
                        D3D12_RECT sc;

                        if (!w) w = 1;
                        if (!h) h = 1;
                        dsv_h.ptr = dsv_base.ptr + (SIZE_T)slot * dsv_inc;

                        vp.TopLeftX = 0.0f; vp.TopLeftY = 0.0f;
                        vp.Width = (FLOAT)w; vp.Height = (FLOAT)h;
                        vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
                        sc.left = 0; sc.top = 0; sc.right = (LONG)w; sc.bottom = (LONG)h;

                        ID3D12GraphicsCommandList6_SetGraphicsRoot32BitConstants(cl->host_cl, 0, 1, &slot, 0);
                        ID3D12GraphicsCommandList6_OMSetRenderTargets(cl->host_cl, 0, NULL, FALSE, &dsv_h);
                        ID3D12GraphicsCommandList6_RSSetViewports(cl->host_cl, 1, &vp);
                        ID3D12GraphicsCommandList6_RSSetScissorRects(cl->host_cl, 1, &sc);
                        ID3D12GraphicsCommandList6_DrawInstanced(cl->host_cl, 3, 1, 0, 0);
                    }
                }

                xs_cl_emit_transition(cl->host_cl, xr->uav_depth_twin,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ran_gfx_pass = true;
                cleared_bits |= 1;
            }
        }
    }

    if (cur_state != target_state)
        xs_cl_emit_transition(cl->host_cl, xr->host_res, cur_state, target_state);
    xr->current_state = target_state;

    if (cleared_bits)
    {
        static LONG s_twin_ds_log = 0, s_twin_d_log = 0;
        InterlockedAnd(&xr->uav_twin_dirty, ~cleared_bits);
        if (has_stencil ? (InterlockedIncrement(&s_twin_ds_log) <= 10) : (InterlockedIncrement(&s_twin_d_log) <= 5))
            WARN("DEPTH_TWIN_SYNC ds=%u res=%p (%I64ux%u fmt=%u) bits=%ld gfx=%u cur->tgt=%#x->%#x\n",
                    has_stencil ? 1u : 0u, xr, xr->desc.Width, xr->desc.Height, (UINT)xr->desc.Format,
                    (long)cleared_bits, ran_gfx_pass ? 1u : 0u, (UINT)cur_state, (UINT)target_state);
    }
    if (ran_gfx_pass)
        xs_cl_restore_after_twin_pass(cl);
}

static void xs_cl_sync_host_to_depth_twins(struct xs_cmd_list *cl, struct xs_resource *xr,
        D3D12_RESOURCE_STATES cur_state, D3D12_RESOURCE_STATES target_state)
{
    DXGI_FORMAT hfmt;
    UINT32 mips, slices, plane_stride, sub;
    bool has_stencil;
    dbg_bc_site(cl, 4);

    if (!cl || !cl->host_cl || !xr || !xr->host_res || xr->desc.SampleDesc.Count > 1)
    {
        if (cl && cl->host_cl && xr && xr->host_res && cur_state != target_state)
            xs_cl_emit_transition(cl->host_cl, xr->host_res, cur_state, target_state);
        if (xr) xr->current_state = target_state;
        return;
    }

    hfmt = xs_sanitize_format(xr->desc.Format);
    has_stencil = xs_fmt_has_stencil(hfmt);
    mips = xr->desc.MipLevels ? xr->desc.MipLevels : 1u;
    slices = xr->desc.DepthOrArraySize ? xr->desc.DepthOrArraySize : 1u;
    plane_stride = mips * slices;

    if (xr->uav_stencil_twin && has_stencil)
    {
        xs_cl_emit_transition(cl->host_cl, xr->host_res, cur_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cur_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        xs_cl_emit_transition(cl->host_cl, xr->uav_stencil_twin,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);

        for (sub = 0; sub < plane_stride; ++sub)
        {
            D3D12_TEXTURE_COPY_LOCATION dl, sl;
            memset(&dl, 0, sizeof(dl));
            dl.pResource = xr->uav_stencil_twin;
            dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dl.SubresourceIndex = sub;
            memset(&sl, 0, sizeof(sl));
            sl.pResource = xr->host_res;
            sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sl.SubresourceIndex = plane_stride + sub;
            ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &dl, 0, 0, 0, &sl, NULL);
        }

        xs_cl_emit_transition(cl->host_cl, xr->uav_stencil_twin,
                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    if (xr->uav_depth_twin && !has_stencil)
    {
        xs_cl_emit_transition(cl->host_cl, xr->host_res, cur_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cur_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        xs_cl_emit_transition(cl->host_cl, xr->uav_depth_twin,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);

        for (sub = 0; sub < plane_stride; ++sub)
        {
            D3D12_TEXTURE_COPY_LOCATION dl, sl;
            memset(&dl, 0, sizeof(dl));
            dl.pResource = xr->uav_depth_twin;
            dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dl.SubresourceIndex = sub;
            memset(&sl, 0, sizeof(sl));
            sl.pResource = xr->host_res;
            sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sl.SubresourceIndex = sub;
            ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &dl, 0, 0, 0, &sl, NULL);
        }

        xs_cl_emit_transition(cl->host_cl, xr->uav_depth_twin,
                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    if (cur_state != target_state)
        xs_cl_emit_transition(cl->host_cl, xr->host_res, cur_state, target_state);
    xr->current_state = target_state;
}

/* Transition a depth/stencil resource that has color UAV twins. The host resource is always
 * transitioned as a whole, so when the title transitions each plane separately, the sibling
 * barrier must neither resync the twins nor reuse the title's stale per-plane "before" state.
 * Returns false if the transition does not involve the twins. */
static bool xs_cl_twin_transition(struct xs_cmd_list *cl, struct xs_resource *xr, bool whole,
        D3D12_RESOURCE_STATES sb, D3D12_RESOURCE_STATES sa)
{
    bool from_uav = (sb & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0;
    bool to_uav   = (sa & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0;
    bool dirty    = (InterlockedCompareExchange(&xr->uav_twin_dirty, 0, 0) != 0);
    D3D12_RESOURCE_STATES host_sb = sb;

    if (!whole && cl->twin_last_res == xr)
    {
        if (cl->twin_last_state == sa && !dirty)
            return true;
        host_sb = cl->twin_last_state;
    }

    if (!to_uav && (from_uav || dirty))
        xs_cl_sync_depth_twins_to_host(cl, xr, host_sb, sa);
    else if (!from_uav && to_uav)
        xs_cl_sync_host_to_depth_twins(cl, xr, host_sb, sa);
    else if (host_sb != sb)
    {
        if (host_sb != sa)
            xs_cl_emit_transition(cl->host_cl, xr->host_res, host_sb, sa);
        xr->current_state = sa;
    }
    else
    {
        if (cl->twin_last_res == xr)
            cl->twin_last_res = NULL;
        return false;
    }
    cl->twin_last_res = xr;
    cl->twin_last_state = sa;
    return true;
}

static UINT32 WINAPI xs_cl_ResourceBarrier(struct xs_cmd_list *cl, UINT num, const D3D12_RESOURCE_BARRIER *barriers)
{
    D3D12_RESOURCE_BARRIER stack_b[16];
    D3D12_RESOURCE_BARRIER *hb = stack_b;
    UINT i, out_n = 0;
    bool coalesce = xs_barrier_coalesce_enabled();
    bool emitted_global_uav = false;
    dbg_bc_site(cl, 1);

    xs_cl_eiw_close(cl);
    if (cl->mesh_merge.count) xs_cl_close_mesh_merge(cl);
    if (!cl->host_cl || !num || !barriers) return 0;
    cl->hud_barriers += num;
    if (xs_defer_barriers_enabled() && xs_enhanced_barrier_ready())
    {
        bool only_uav_or_noop = true, has_uav = false;
        for (i = 0; i < num; ++i)
        {
            const D3D12_RESOURCE_BARRIER *b = &barriers[i];
            if (b->Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
                has_uav = true;
            else if (b->Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
            {
                struct xs_resource *xr = (struct xs_resource *)b->Transition.pResource;
                D3D12_RESOURCE_STATES sb = b->Transition.StateBefore & 0x00ffffffu;
                D3D12_RESOURCE_STATES sa = b->Transition.StateAfter & 0x00ffffffu;
                if (!xr || !xr->host_res || sb == sa) continue;
                /* As for enhanced barriers, a buffer state change can
                 * publish an earlier write to another read stage. */
                only_uav_or_noop = false;
                break;
            }
            else
            {
                only_uav_or_noop = false;
                break;
            }
        }
        if (only_uav_or_noop)
        {
            if (has_uav)
            {
                UINT32 stage = (cl->m_Type == D3D12_COMMAND_LIST_TYPE_COMPUTE
                        || (!cl->bar_seen_gfx && cl->bar_seen_cmp)) ? 0x80u : 0x1000u;
                xs_cl_defer_mem_barrier(cl, stage, stage, 0x10u, 0x10u);
            }
            return 0;
        }
    }
    xs_cl_flush_deferred_barriers(cl);
    if (num > 16)
    {
        hb = HeapAlloc(GetProcessHeap(), 0, num * sizeof(*hb));
        if (!hb) return 0;
    }
    for (i = 0; i < num; ++i)
    {
        D3D12_RESOURCE_BARRIER b = barriers[i];
        if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
        {
            struct xs_resource *xr = (struct xs_resource *)b.Transition.pResource;
            if (!xr || !xr->host_res) continue;
            b.Transition.pResource = xr->host_res;
            /* Strip Xbox-only extended state bits above 0x3FFFFFF */
            b.Transition.StateBefore &= 0x00ffffffu;
            b.Transition.StateAfter  &= 0x00ffffffu;
            xs_linear_transition(cl, xr, b.Transition.StateBefore, b.Transition.StateAfter,
                    !!(b.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY));
            if (b.Transition.StateBefore == b.Transition.StateAfter) continue;
            if (xr->uav_depth_twin || xr->uav_stencil_twin)
            {
                if (out_n) { ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, out_n, hb); out_n = 0; }
                if (xs_cl_twin_transition(cl, xr,
                        b.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        b.Transition.StateBefore, b.Transition.StateAfter))
                    continue;
            }
            if (cl->dev->dump_collect && ((b.Transition.StateBefore | b.Transition.StateAfter) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                xs_dump_note_target(cl->dev, xr, 'U', false);
            if ((b.Transition.StateBefore & (D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_RENDER_TARGET
                    | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST))
                    && xs_tex_wants_cpu_readback(xr))
            {
                __atomic_store_n(&xr->gpu_written, true, __ATOMIC_RELEASE);
                xs_cl_note_tex_readback(cl, xr, b.Transition.StateAfter);
            }
            else
                xs_cl_update_tex_readback_state(cl, xr, b.Transition.StateAfter);
            xr->current_state = b.Transition.StateAfter;
            hb[out_n++] = b;
        }
        else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
        {
            struct xs_resource *xr = (struct xs_resource *)b.UAV.pResource;
            if (coalesce && (cl->legacy_uav_barrier || emitted_global_uav))
                continue;
            if (xr && (xr->uav_depth_twin || xr->uav_stencil_twin || xr->is_placed_x))
                b.UAV.pResource = NULL;
            else
                b.UAV.pResource = xr ? xr->host_res : NULL;
            if (!b.UAV.pResource) emitted_global_uav = true;
            hb[out_n++] = b;
        }
        else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING)
        {
            struct xs_resource *rb = (struct xs_resource *)b.Aliasing.pResourceBefore;
            struct xs_resource *ra = (struct xs_resource *)b.Aliasing.pResourceAfter;
            b.Aliasing.pResourceBefore = rb ? rb->host_res : NULL;
            b.Aliasing.pResourceAfter = ra ? ra->host_res : NULL;
            hb[out_n++] = b;
        }
    }
    if (out_n) ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, out_n, hb);
    if (emitted_global_uav) cl->legacy_uav_barrier = true;
    if (hb != stack_b) HeapFree(GetProcessHeap(), 0, hb);
    return 0;
}

static void WINAPI xs_cl_ExecuteBundle(struct xs_cmd_list *cl, struct xs_cmd_list *b)
{
    xs_cl_cmd_mark(cl, "ExecuteBundle");
    if (b) xs_cl_sref_merge(cl, b); /* the bundle's table binds are read when cl runs */
    if (cl->host_cl && b && b->host_cl)
    {
        if (cl->gfx_counted_root) xs_cl_prepare_graphics_roots(cl);
        xs_cl_invalidate_gfx_root_args(cl);
        ID3D12GraphicsCommandList6_ExecuteBundle(cl->host_cl, (ID3D12GraphicsCommandList *)b->host_cl);
    }
}

/* Queries are not run on the host (XS_QUERIES=1: run them, results stay in the host buffer as before).
 * Their results must appear in the title's own buffer memory once the list has run, which a host resolve into our
 * copy of a placed buffer never did: the title read zeros, i.e. "occluded" for every tested object and 0 for every
 * GPU timestamp. Draws dropped or reordered here would make real counts wrong as well. So a resolve writes, at its
 * place in the list and into title memory when the list has completed: 2^20 samples for an occlusion query, 1 for a
 * binary one, the GPU clock for a timestamp, zeros for statistics. */
static bool xs_host_queries(void)
{
    static int on = -1;
    if (on < 0) on = XS_GETENV("XS_QUERIES") ? 1 : 0;
    return on;
}

static void WINAPI xs_cl_BeginQuery(struct xs_cmd_list *cl, struct xs_query_heap *qh, D3D12_QUERY_TYPE t, UINT idx)
{
    xs_cl_cmd_mark(cl, "BeginQuery");
    if (!xs_host_queries()) return;
    if (cl->host_cl && qh && qh->host_qh) ID3D12GraphicsCommandList6_BeginQuery(cl->host_cl, qh->host_qh, t, idx);
}

static void WINAPI xs_cl_EndQuery(struct xs_cmd_list *cl, struct xs_query_heap *qh, D3D12_QUERY_TYPE t, UINT idx)
{
    xs_cl_cmd_mark(cl, "EndQuery");
    if (!xs_host_queries()) return;
    if (cl->host_cl && qh && qh->host_qh) ID3D12GraphicsCommandList6_EndQuery(cl->host_cl, qh->host_qh, t, idx);
}

static void WINAPI xs_cl_ResolveQueryData(struct xs_cmd_list *cl, struct xs_query_heap *qh, D3D12_QUERY_TYPE t,
        UINT start, UINT cnt, struct xs_resource *dst, UINT64 off)
{
    static LONG s_logs;
    UINT64 val, stride = 8, i;
    xs_cl_cmd_mark(cl, "ResolveQueryData");
    xs_diag_copy_add(cl, 11, 1); xs_diag_copy_add(cl, 12, (LONG64)cnt);
    if (xs_host_queries())
    {
        if (cl->host_cl && qh && qh->host_qh && dst && dst->host_res)
            ID3D12GraphicsCommandList6_ResolveQueryData(cl->host_cl, qh->host_qh, t, start, cnt, dst->host_res, off);
        return;
    }
    if (!dst || !cnt) return;
    switch ((UINT)t)
    {
    case D3D12_QUERY_TYPE_OCCLUSION:        val = 1ull << 20; break;
    case D3D12_QUERY_TYPE_BINARY_OCCLUSION: val = 1; break;
    case D3D12_QUERY_TYPE_TIMESTAMP:
    {
        /* the queue's own clock (see xs_cq_GetClockCalibration), so that the title's conversions stay consistent */
        val = xs_gpu_clock_now(cl->dev);
        break;
    }
    case D3D12_QUERY_TYPE_PIPELINE_STATISTICS: val = 0; stride = 88; break;
    default:                                val = 0; stride = 16; break;
    }
    if (InterlockedIncrement(&s_logs) <= 6)
        WARN("ResolveQueryData type=%u start=%u count=%u dst=%p (%s, va=%#I64x) off=%#I64x -> %#I64x each\n", (UINT)t, start,
                cnt, dst, dst->cpu_ptr ? "title memory" : "committed", dst->xbox_va, off, val);
    if (off + (UINT64)cnt * stride > dst->desc.Width) return;
    if (dst->cpu_ptr && dst->xbox_va)
    {
        /* title memory: host copy now (in list order), the title's bytes when the list has run */
        for (i = 0; i < (UINT64)cnt * (stride / 8); ++i)
            record_va_write(cl, dst->xbox_va + off + i * 8, val, 8);
    }
    else if (cl->host_cl && dst->host_res && dst->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        /* a committed buffer the title reads through Map: fill our buffer at this place in the list */
        UINT64 bytes = (UINT64)cnt * stride, done = 0, vals[512];
        for (i = 0; i < ARRAY_SIZE(vals); ++i) vals[i] = val;
        while (done < bytes)
        {
            UINT64 n = bytes - done < sizeof(vals) ? bytes - done : sizeof(vals);
            UINT offset;
            ID3D12Resource *src = xs_stage_cpu_bytes(cl, vals, n, &offset);
            if (!src) break;
            ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, dst->host_res, off + done, src, offset, n);
            done += n;
        }
    }
}

static void WINAPI xs_cl_SetPredication(struct xs_cmd_list *cl, struct xs_resource *b, UINT64 off, D3D12_PREDICATION_OP op)
{
    xs_cl_cmd_mark(cl, "SetPredication");
    cl->indirect_predicated = b && b->host_res;
    if (cl->host_cl)
        ID3D12GraphicsCommandList6_SetPredication(cl->host_cl, b ? b->host_res : NULL, off, op);
}

static void WINAPI xs_cl_SetDescriptorHeaps(struct xs_cmd_list *cl, UINT num, struct xs_desc_heap *const *heaps)
{
    ID3D12DescriptorHeap *host_heaps[2];
    UINT i, n = 0, heap_mask = 0;
    if (!cl->host_cl || !heaps) return;
    for (i = 0; i < num && n < 2; ++i)
    {
        if (!heaps[i] || !heaps[i]->host_heap) continue;
        if (heaps[i]->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        {
            heap_mask |= 1u << D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            if (cl->bound_srv_heap != heaps[i])
            {
                xs_cl_close_mesh_merge(cl);
                cl->mesh_merge_tables = 0;
            }
            cl->bound_srv_heap = heaps[i];
        }
        else if (heaps[i]->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
        {
            heap_mask |= 1u << D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            if (cl->bound_smp_heap != heaps[i])
            {
                xs_cl_close_mesh_merge(cl);
                cl->mesh_merge_tables = 0;
            }
            cl->bound_smp_heap = heaps[i];
        }
        host_heaps[n++] = heaps[i]->host_heap;
    }
    if (n)
    {
        xs_cl_close_compute_batch(cl);
        if (cl->mesh_merge.source.host) xs_cl_close_mesh_merge(cl);
        cl->compute_paged_tables = 0;
        if (cl->mesh_merge_heap_mask != heap_mask)
        {
            xs_cl_close_mesh_merge(cl);
            cl->mesh_merge_tables = 0;
            cl->mesh_merge_heap_mask = heap_mask;
        }
        xs_cl_invalidate_gfx_root_args(cl);
        ID3D12GraphicsCommandList6_SetDescriptorHeaps(cl->host_cl, n, host_heaps);
    }
}


/* Push null root CBV/SRV/UAV descriptors for every root-descriptor parameter the title has not set: Vulkan push
 * descriptors are undefined until written (VUID-vkCmdDispatch-None-08114), D3D12/Xbox reads them as null. */
static void xs_cl_null_root_descs(struct xs_cmd_list *cl, bool compute)
{
    const struct xs_root_sig *rs = compute ? cl->cur_cmp_rs : cl->cur_gfx_rs;
    const UINT8 *kind = compute ? cl->cmp_root_kind : cl->gfx_root_kind;
    UINT32 i, lim;
    if (!cl->host_cl || !rs || !rs->host_rs) return;
    lim = rs->num_params < 64u ? rs->num_params : 64u;
    for (i = 0; i < lim; ++i)
    {
        if (kind[i]) continue;
        switch (rs->params[i].type)
        {
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
            if (compute) ID3D12GraphicsCommandList6_SetComputeRootConstantBufferView(cl->host_cl, i, 0);
            else ID3D12GraphicsCommandList6_SetGraphicsRootConstantBufferView(cl->host_cl, i, 0);
            break;
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
            if (compute) ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(cl->host_cl, i, 0);
            else ID3D12GraphicsCommandList6_SetGraphicsRootShaderResourceView(cl->host_cl, i, 0);
            break;
        case D3D12_ROOT_PARAMETER_TYPE_UAV:
            if (compute) ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(cl->host_cl, i, 0);
            else ID3D12GraphicsCommandList6_SetGraphicsRootUnorderedAccessView(cl->host_cl, i, 0);
            break;
        default:
            break;
        }
    }
}

static void WINAPI xs_cl_SetComputeRootSignature(struct xs_cmd_list *cl, struct xs_root_sig *rs)
{
    if (cl->mesh_merge.source.host) xs_cl_close_mesh_merge(cl);
    if (cl->cur_cmp_rs == rs)
    {
        if (cl->cmp_roots_clobbered && !cl->compute_batch_count)
        {
            xs_cl_restore_compute_root_state(cl);
            cl->cmp_roots_clobbered = false;
        }
        return;
    }
    if (!xs_compute_multi_batch_enabled())
        xs_cl_close_compute_batch(cl);
    cl->cur_cmp_rs = rs;
    cl->compute_paged_tables = 0;
    memset(cl->cmp_root_kind, 0, sizeof(cl->cmp_root_kind));
    memset(cl->cmp_root_val, 0, sizeof(cl->cmp_root_val));
    memset(cl->cmp_user_data, 0, sizeof(cl->cmp_user_data));
    cl->cmp_guest_tables = 0;
    memset(cl->cmp_tbl_heap, 0, sizeof(cl->cmp_tbl_heap));
    memset(cl->cmp_synced_dh, 0, sizeof(cl->cmp_synced_dh));
    cl->cmp_synced_pso = NULL;
    cl->cmp_tbl_dirty_mask = 0;
    if (cl->host_cl && !cl->compute_batch_count && rs && rs->host_rs)
    {
        ID3D12GraphicsCommandList6_SetComputeRootSignature(cl->host_cl, rs->host_rs);
        xs_cl_null_root_descs(cl, true);
    }
    cl->cmp_roots_clobbered = cl->compute_batch_count != 0;
}

static void WINAPI xs_cl_SetGraphicsRootSignature(struct xs_cmd_list *cl, struct xs_root_sig *rs)
{
    if (cl->cur_gfx_rs == rs)
    {
        if (cl->gfx_roots_clobbered && !cl->gfx_counted_root)
        {
            xs_cl_restore_graphics_root_state(cl);
            cl->gfx_roots_clobbered = false;
        }
        return;
    }
    cl->cur_gfx_rs = rs;
    xs_cl_close_mesh_merge(cl);
    if (cl->gfx_counted_root && cl->host_cl && (!rs || !rs->host_rs))
        ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, NULL);
    cl->gfx_counted_root = NULL;
    cl->gfx_quad = false;
    cl->mesh_merge_tables = 0;
    xs_cl_invalidate_gfx_root_args(cl);
    memset(cl->gfx_root_kind, 0, sizeof(cl->gfx_root_kind));
    memset(cl->gfx_root_val, 0, sizeof(cl->gfx_root_val));
    memset(cl->gfx_user_data, 0, sizeof(cl->gfx_user_data));
    cl->gfx_guest_tables = 0;
    memset(cl->gfx_tbl_heap, 0, sizeof(cl->gfx_tbl_heap));
    memset(cl->gfx_synced_dh, 0, sizeof(cl->gfx_synced_dh));
    cl->gfx_synced_pso = NULL;
    cl->gfx_tbl_dirty_mask = 0;
    if (cl->host_cl && rs && rs->host_rs)
    {
        ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, rs->host_rs);
        xs_cl_null_root_descs(cl, false);
    }
    cl->gfx_roots_clobbered = false;
}

/* Descriptor tables are synced from title memory when they are bound, but the console GPU reads the descriptors when
 * the list executes, and the title may write them in between (observed: the UAV of the hair-resolve passes was absent
 * at the bind in the frames whose hair tiles came out black or stale, 2026-12-07 run 29). A list keeps the ranges it
 * bound, and ExecuteCommandLists syncs them again.
 * XS_TABLE_RESYNC=1 (experiment, off): run 30 resynced ~11,190 ranges per frame, none took the table cache's reuse
 * path, frames went from ~150 to 160-290 ms, and the hair tiles still flickered. The missing UAV turned out to be
 * missing in good frames too (a transient resource), so the premise above is unproven. */
static bool xs_table_resync_enabled(void)
{
    static int on = -1;
    if (on < 0) on = XS_GETENV("XS_TABLE_RESYNC") ? 1 : 0;
    return on;
}

void xs_cl_note_table(struct xs_cmd_list *cl, struct xs_desc_heap *heap, UINT32 start, UINT32 count)
{
    struct xs_tbl_note *n;
    UINT32 i, recent;

    if (!cl || !heap || !count || !xs_table_resync_enabled()) return;
    /* binds repeat a few tables: look back over the latest notes */
    recent = cl->tbl_count > 16 ? cl->tbl_count - 16 : 0;
    for (i = cl->tbl_count; i > recent; --i)
    {
        n = &cl->tbl[i - 1];
        if (n->heap == heap && n->start == start && n->count >= count) return;
    }
    if (cl->tbl_count == cl->tbl_cap)
    {
        UINT32 cap = cl->tbl_cap ? cl->tbl_cap * 2 : 64;
        struct xs_tbl_note *grown = cl->tbl ? HeapReAlloc(GetProcessHeap(), 0, cl->tbl, cap * sizeof(*grown))
                : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*grown));
        if (!grown) return;
        cl->tbl = grown;
        cl->tbl_cap = cap;
    }
    n = &cl->tbl[cl->tbl_count++];
    n->heap = heap;
    n->start = start;
    n->count = count;
}

/* At ExecuteCommandLists, before the mirror sync (the mirrors a changed slot needs are noted in the list). Returns the
 * number of ranges that were not found unchanged. */
LONG xs_cl_resync_tables(struct xs_device *dev, struct xs_cmd_list *const *lists, UINT count)
{
    LONG changed = 0, total = 0;
    UINT i, j;

    if (!dev || !lists || !xs_table_resync_enabled()) return 0;
    for (i = 0; i < count; ++i)
    {
        struct xs_cmd_list *cl = lists[i];
        if (!cl || !cl->tbl_count) continue;
        xs_stage_context.list = cl;
        for (j = 0; j < cl->tbl_count; ++j)
            changed += xs_desc_sync_range(dev, cl->tbl[j].heap, cl->tbl[j].start, cl->tbl[j].count);
        xs_stage_context.list = NULL;
        total += cl->tbl_count;
    }
    if (total) InterlockedExchangeAdd(&dev->tbl_n_resync, total);
    if (changed) InterlockedExchangeAdd(&dev->tbl_n_changed, changed);
    return changed;
}

static void WINAPI xs_cl_SetComputeRootDescriptorTable(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h)
{
    struct xs_desc_heap *dh = NULL;
    D3D12_GPU_DESCRIPTOR_HANDLE hh;
    UINT32 desc_idx = 0;
    if (cl->mesh_merge.source.host) xs_cl_close_mesh_merge(cl);
    if (xs_desc_resolve_gpu(cl->dev, h, &dh, &desc_idx, &hh))
    {
        UINT32 sync_cnt = root_table_sync_count(cl->cur_cmp_rs, idx, 128);
        UINT guest_index = xs_cl_guest_table_index(cl, cl->cur_cmp_rs, dh, idx, desc_idx);
        if (idx < 8) { cl->dbg_cmp_tbl_idx[idx] = desc_idx; cl->dbg_cmp_tbl_sync[idx] = sync_cnt; }
        if (dh)
        {
            if (idx < XS_PSO_MAX_TABLES)
            {
                cl->cmp_tbl_heap[idx] = dh;
                cl->cmp_tbl_idx[idx] = desc_idx;
                cl->cmp_tbl_dirty_mask |= (1u << idx);
            }
            else
            {
                xs_stage_context.list = cl;
                xs_desc_sync_range(cl->dev, dh, desc_idx, sync_cnt);
                xs_stage_context.list = NULL;
                xs_note_table_pages(cl->host_recording, dh, desc_idx, sync_cnt);
                xs_cl_note_table(cl, dh, desc_idx, sync_cnt);
            }
        }
        record_user_data_const(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, 0, 1, &desc_idx /* Xbox index: shaders translate paged heaps */);
        if (idx < 64)
        {
            cl->cmp_root_kind[idx] = 1;
            cl->cmp_root_val[idx] = hh.ptr;
            if (guest_index != UINT_MAX) cl->cmp_guest_tables |= 1ull << idx;
            else cl->cmp_guest_tables &= ~(1ull << idx);
            if (cl->dev->compute_batch_enabled || cl->dev->indirect_initializer_enabled)
            {
                if (guest_index != UINT_MAX && dh == cl->bound_srv_heap)
                    cl->compute_paged_tables |= UINT64_C(1) << idx;
                else
                    cl->compute_paged_tables &= ~(UINT64_C(1) << idx);
            }
        }
        if (cl->host_cl && !cl->compute_batch_count)
            xs_cl_set_host_table(cl, TRUE, idx, hh, guest_index);
    }
}

static void WINAPI xs_cl_SetGraphicsRootDescriptorTable(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h)
{
    struct xs_desc_heap *dh = NULL;
    D3D12_GPU_DESCRIPTOR_HANDLE hh;
    UINT32 desc_idx = 0;
    if (xs_desc_resolve_gpu(cl->dev, h, &dh, &desc_idx, &hh))
    {
        UINT guest_index = xs_cl_guest_table_index(cl, cl->cur_gfx_rs, dh, idx, desc_idx);
        UINT previous_guest = UINT_MAX;

        if (idx < 64 && (cl->gfx_guest_tables & (1ull << idx)))
            previous_guest = cl->gfx_user_data[cl->cur_gfx_rs->params[idx].user_data_offset];
        if (dh)
        {
            if (idx < XS_PSO_MAX_TABLES)
            {
                cl->gfx_tbl_heap[idx] = dh;
                cl->gfx_tbl_idx[idx] = desc_idx;
                cl->gfx_tbl_dirty_mask |= (1u << idx);
            }
            else
            {
                UINT32 sync_cnt = root_table_sync_count(cl->cur_gfx_rs, idx, 128);
                xs_stage_context.list = cl;
                xs_desc_sync_range(cl->dev, dh, desc_idx, sync_cnt);
                xs_stage_context.list = NULL;
                xs_note_table_pages(cl->host_recording, dh, desc_idx, sync_cnt);
                xs_cl_note_table(cl, dh, desc_idx, sync_cnt);
            }
        }
        if (dh && XS_GETENV("XS_RED_PROBE") && (desc_idx + 1) < dh->desc.NumDescriptors)
        {
            const struct xs_desc_entry *pe = &dh->entries[desc_idx + 1];
            if (pe->kind == XS_DESC_CBV && pe->size_bytes == 2304 && pe->gpu_va)
            {
                D3D12_GPU_VIRTUAL_ADDRESS hva = xs_va_to_host_cbv_mirror(cl->dev, pe->gpu_va, 2304);
                if (hva >= cl->dev->transient_gpu_va
                        && hva + 2304 <= cl->dev->transient_gpu_va + cl->dev->transient_size)
                {
                    float *tf = (float *)(cl->dev->transient_ptr + (hva - cl->dev->transient_gpu_va));
                    UINT bj;
                    for (bj = 0; bj < 24; ++bj)
                    {
                        float ty = tf[(bj * 6 + 5) * 4 + 3];
                        if (ty < 0.25f) { tf[(bj * 6) * 4 + 0] = 1.0f; tf[(bj * 6) * 4 + 1] = 0.05f; tf[(bj * 6) * 4 + 2] = 0.05f; }
                        else            { tf[(bj * 6) * 4 + 0] = 0.05f; tf[(bj * 6) * 4 + 1] = 1.0f; tf[(bj * 6) * 4 + 2] = 0.05f; }
                    }
                }
            }
        }
        if (idx < 8) cl->dbg_gfx_tbl_idx[idx] = desc_idx;
        record_user_data_const(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, 0, 1, &desc_idx /* Xbox index: shaders translate paged heaps */);
        if (xs_cl_should_dump(cl) && dh)
        {
            UINT32 host_desc_idx = (UINT32)((hh.ptr - dh->host_gpu_start.ptr) / dh->host_inc);
            UINT32 k;
            WARN("FDUMP[%I64u] SetGfxRootDescTable param=%u heap=%u type=%u idx=%u host_idx=%u\n",
                    cl->dev->dbg_present_count, idx, dh->heap_id, (UINT)dh->desc.Type, desc_idx, host_desc_idx);
            for (k = 0; k < 4 && (desc_idx + k) < dh->desc.NumDescriptors; ++k)
            {
                const struct xs_desc_entry *e = &dh->entries[desc_idx + k];
                if (e->kind == XS_DESC_CBV)
                {
                    float fv[16] = {0};
                    MEMORY_BASIC_INFORMATION mbi;
                    if (e->gpu_va && VirtualQuery((LPCVOID)(uintptr_t)e->gpu_va, &mbi, sizeof(mbi)) == sizeof(mbi)
                            && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
                        memcpy(fv, (const void *)(uintptr_t)e->gpu_va, sizeof(fv));
                    WARN("  FDUMP slot+%u: CBV va=%#I64x sz=%u res=%p f=[%.3g,%.3g,%.3g,%.3g | %.3g,%.3g,%.3g,%.3g] m=[%.4g,%.4g,%.4g,%.4g | %.4g,%.4g,%.4g,%.4g]\n",
                            k, e->gpu_va, e->size_bytes, e->res,
                            fv[0], fv[1], fv[2], fv[3], fv[4], fv[5], fv[6], fv[7],
                            fv[8], fv[9], fv[10], fv[11], fv[12], fv[13], fv[14], fv[15]);
                    if (e->size_bytes == 96 && e->gpu_va
                            && VirtualQuery((LPCVOID)(uintptr_t)e->gpu_va, &mbi, sizeof(mbi)) == sizeof(mbi)
                            && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
                    {
                        float fv2[8] = {0}, tv5[4] = {0};
                        const UINT32 *dw = (const UINT32 *)(dh->shadow_cpu + (SIZE_T)(desc_idx + k) * dh->xbox_inc);
                        D3D12_GPU_VIRTUAL_ADDRESS hva_cbv = xs_va_to_host_cbv_mirror(cl->dev, e->gpu_va, 256);
                        memcpy(fv2, (const BYTE *)(uintptr_t)e->gpu_va + 64, 32);
                        if (hva_cbv >= cl->dev->transient_gpu_va
                                && hva_cbv + 96 <= cl->dev->transient_gpu_va + cl->dev->transient_size)
                            memcpy(tv5, cl->dev->transient_ptr + (hva_cbv - cl->dev->transient_gpu_va) + 80, 16);
                        WARN("  FDUMP CBV96 v4=(%.3g,%.3g,%.3g,%.4f) v5=(%.3g,%.3g,%.3g,%.4f) ring_v5=(%.3g,%.3g,%.3g,%.4f) hva=%#I64x tok=[%#x,%u,%u,%u | %#x,%#x,%u,%#x]\n",
                                fv2[0], fv2[1], fv2[2], fv2[3], fv2[4], fv2[5], fv2[6], fv2[7],
                                tv5[0], tv5[1], tv5[2], tv5[3], hva_cbv,
                                dw[0], dw[1], dw[2], dw[3], dw[4], dw[5], dw[6], dw[7]);
                    }
                    if ((e->size_bytes == 2304 || e->size_bytes == 1536) && e->gpu_va
                            && VirtualQuery((LPCVOID)(uintptr_t)e->gpu_va, &mbi, sizeof(mbi)) == sizeof(mbi)
                            && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
                    {
                        const float *cf = (const float *)(uintptr_t)e->gpu_va;
                        UINT stride_v4 = (e->size_bytes == 2304) ? 6u : 4u;
                        UINT mat_off = (e->size_bytes == 2304) ? 4u : 2u;
                        float min_ty = 999.0f, max_ty = -999.0f, max_sx = 0.0f, max_sy = 0.0f;
                        UINT bi, big_k = 99;
                        for (bi = 0; bi < 24; ++bi)
                        {
                            float sx = cf[(bi * stride_v4 + mat_off) * 4 + 0];
                            float sy = cf[(bi * stride_v4 + mat_off + 1) * 4 + 1];
                            float ty = cf[(bi * stride_v4 + mat_off + 1) * 4 + 3];
                            if (ty < min_ty) min_ty = ty;
                            if (ty > max_ty) max_ty = ty;
                            if (fabsf(sx) > max_sx) { max_sx = fabsf(sx); big_k = bi; }
                            if (fabsf(sy) > max_sy) { max_sy = fabsf(sy); big_k = bi; }
                        }
                        if (e->size_bytes == 2304)
                        {
                            D3D12_GPU_VIRTUAL_ADDRESS hva_cbv = xs_va_to_host_cbv_mirror(cl->dev, e->gpu_va, 2304);
                            float tv5[4] = {0};
                            if (hva_cbv >= cl->dev->transient_gpu_va
                                    && hva_cbv + 2304 <= cl->dev->transient_gpu_va + cl->dev->transient_size)
                            {
                                const float *tf = (const float *)(cl->dev->transient_ptr + (hva_cbv - cl->dev->transient_gpu_va));
                                memcpy(tv5, tf + 5*4, 16);
                            }
                            WARN("  FDUMP CBV2304 ty=[%.4f..%.4f] k0v4=(%.3g,%.3g,%.3g,%.4f) k0v5=(%.3g,%.3g,%.3g,%.4f) ring_v5=(%.3g,%.3g,%.3g,%.4f) hva=%#I64x\n",
                                    min_ty, max_ty,
                                    cf[4*4+0], cf[4*4+1], cf[4*4+2], cf[4*4+3],
                                    cf[5*4+0], cf[5*4+1], cf[5*4+2], cf[5*4+3],
                                    tv5[0], tv5[1], tv5[2], tv5[3], hva_cbv);
                        }
                        else if (max_sx * 32768.0f > 0.25f || max_sy * 32768.0f > 0.25f)
                        {
                            WARN("  FDUMP CBV1536 BIG k=%u sx=%.4g sy=%.4g tx=%.4f ty=%.4f\n",
                                    big_k,
                                    cf[(big_k*4+2)*4+0], cf[(big_k*4+3)*4+1],
                                    cf[(big_k*4+2)*4+3], cf[(big_k*4+3)*4+3]);
                        }
                    }
                }
                else if (e->kind == XS_DESC_SRV)
                {
                    UINT32 nz = 0, first_nz = 0;
                    if (e->res && e->res->cpu_ptr && !e->is_buf_srv)
                    {
                        const BYTE *bp = (const BYTE *)e->res->cpu_ptr;
                        UINT64 lim = e->res->size_bytes < 262144 ? e->res->size_bytes : 262144;
                        UINT64 bi;
                        for (bi = 0; bi < lim; ++bi)
                            if (bp[bi]) { if (!nz) first_nz = (UINT32)bi; nz++; }
                    }
                    WARN("  FDUMP slot+%u: SRV res=%p (%I64ux%u fmt=%u tiled=%u buf=%u map=%#x nz=%u@%u va=%#I64x sz=%u)\n",
                            k, e->res, e->res ? e->res->desc.Width : 0ull, e->res ? e->res->desc.Height : 0u,
                            (UINT)e->format, (e->res && e->res->is_tiled) ? 1u : 0u, e->is_buf_srv ? 1u : 0u,
                            e->srv_comp_map, nz, first_nz, e->gpu_va, e->size_bytes);
                }
            }
        }
        if (idx < 64)
        {
            cl->gfx_root_kind[idx] = 1;
            cl->gfx_root_val[idx] = hh.ptr;
            if (guest_index != UINT_MAX) cl->gfx_guest_tables |= 1ull << idx;
            else cl->gfx_guest_tables &= ~(1ull << idx);
            if (cl->dev->mesh_merge_signature && dh && (dh == cl->bound_srv_heap || dh == cl->bound_smp_heap)
                    && (cl->mesh_merge_heap_mask & (1u << dh->desc.Type))
                    && (guest_index != UINT_MAX || hh.ptr == dh->host_gpu_start.ptr + (UINT64)desc_idx * dh->host_inc))
                cl->mesh_merge_tables |= 1ull << idx;
            else cl->mesh_merge_tables &= ~(1ull << idx);
        }
        if (cl->host_cl && !cl->gfx_counted_root
                && (!xs_cl_same_gfx_view(cl, idx, 1, hh.ptr) || previous_guest != guest_index))
            xs_cl_set_host_table(cl, FALSE, idx, hh, guest_index);
    }
}

static void WINAPI xs_cl_SetComputeRoot32BitConstant(struct xs_cmd_list *cl, UINT idx, UINT data, UINT off)
{
    if (cl->mesh_merge.source.host) xs_cl_close_mesh_merge(cl);
    record_user_data_const(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, off, 1, &data);
    if (idx < 64) cl->cmp_root_kind[idx] = 2;
    if (cl->cur_gfx_rs) cl->gfx_roots_clobbered = true;
    if (cl->host_cl && !cl->compute_batch_count)
        ID3D12GraphicsCommandList6_SetComputeRoot32BitConstant(cl->host_cl, idx, data, off);
}

static void WINAPI xs_cl_SetGraphicsRoot32BitConstant(struct xs_cmd_list *cl, UINT idx, UINT data, UINT off)
{
    record_user_data_const(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, off, 1, &data);
    if (idx < 64) cl->gfx_root_kind[idx] = 2;
    if (cl->cur_cmp_rs) cl->cmp_roots_clobbered = true;
    if (cl->host_cl && !cl->gfx_counted_root && !xs_cl_same_gfx_constants(cl, idx, off, 1, &data))
        ID3D12GraphicsCommandList6_SetGraphicsRoot32BitConstant(cl->host_cl, idx, data, off);
}

static void WINAPI xs_cl_SetComputeRoot32BitConstants(struct xs_cmd_list *cl, UINT idx, UINT n, const void *d, UINT off)
{
    if (cl->mesh_merge.source.host) xs_cl_close_mesh_merge(cl);
    if (!d || !n) return;
    record_user_data_const(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, off, n, (const UINT32 *)d);
    if (idx < 64) cl->cmp_root_kind[idx] = 2;
    if (cl->cur_gfx_rs) cl->gfx_roots_clobbered = true;
    if (cl->host_cl && !cl->compute_batch_count)
        ID3D12GraphicsCommandList6_SetComputeRoot32BitConstants(cl->host_cl, idx, n, d, off);
}

static void WINAPI xs_cl_SetGraphicsRoot32BitConstants(struct xs_cmd_list *cl, UINT idx, UINT n, const void *d, UINT off)
{
    if (!d || !n) return;
    record_user_data_const(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, off, n, (const UINT32 *)d);
    if (idx < 64) cl->gfx_root_kind[idx] = 2;
    if (cl->cur_cmp_rs) cl->cmp_roots_clobbered = true;
    if (cl->host_cl && !cl->gfx_counted_root && !xs_cl_same_gfx_constants(cl, idx, off, n, d))
        ID3D12GraphicsCommandList6_SetGraphicsRoot32BitConstants(cl->host_cl, idx, n, d, off);
}

static void WINAPI xs_cl_SetComputeRootCBV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva = xs_va_to_host_cbv(cl, va, 65536);
    if (cl->mesh_merge.source.host) xs_cl_close_mesh_merge(cl);
    xs_cl_close_compute_batch(cl);
    record_user_data_u64(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, hva);
    if (idx < 64) { cl->cmp_root_kind[idx] = 3; cl->cmp_root_val[idx] = hva; }
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRootConstantBufferView(cl->host_cl, idx, hva);
}

static void WINAPI xs_cl_SetGraphicsRootCBV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva = xs_va_to_host_cbv(cl, va, 65536);
    record_user_data_u64(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, hva);
    if (idx < 64) { cl->gfx_root_kind[idx] = 3; cl->gfx_root_val[idx] = hva; }
    if (cl->host_cl && !cl->gfx_counted_root && !xs_cl_same_gfx_view(cl, idx, 3, hva))
        ID3D12GraphicsCommandList6_SetGraphicsRootConstantBufferView(cl->host_cl, idx, hva);
}

static bool xs_cl_left_out_builder_bound(const struct xs_cmd_list *cl);

static void WINAPI xs_cl_SetComputeRootSRV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva;
    if (cl->mesh_merge.source.host) xs_cl_close_mesh_merge(cl);
    if (xs_cl_left_out_builder_bound(cl)) return;
    xs_cl_close_compute_batch(cl);
    hva = xs_va_to_host_root_view(cl, va, false);
    record_user_data_u64(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, hva);
    if (idx < 64) { cl->cmp_root_kind[idx] = 4; cl->cmp_root_val[idx] = hva; }
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(cl->host_cl, idx, hva);
}

static void WINAPI xs_cl_SetGraphicsRootSRV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva;
    hva = xs_va_to_host_root_view(cl, va, false);
    xs_cl_cmd_mark(cl, "SetGraphicsRootSRV");
    if (XS_GETENV("XS_ROOTSRV_LOG"))
    {
        static LONG n;
        UINT64 off = 0;
        struct xs_resource *r = xs_va_lookup(cl->dev, va, &off);
        if (idx && InterlockedIncrement(&n) <= 80)
            ERR("ROOTSRV f=%I64u idx=%u va=%#I64x -> hva=%#I64x res=%p off=%#I64x size=%#I64x dim=%u placed=%u cpu=%p upload=%p shadow=%p hostva=%#I64x flags=%#x word11c=%#x\n",
                    cl->dev->dbg_present_count, idx, va, hva, r, off, r ? r->size_bytes : 0, r ? (UINT)r->desc.Dimension : 0,
                    r ? r->is_placed_x : 0, r ? r->cpu_ptr : NULL, r ? r->mapped_upload_ptr : NULL, r ? r->uav_buf_shadow : NULL,
                    r ? r->host_va : 0, r ? (UINT)r->desc.Flags : 0,
                    (r && r->cpu_ptr && off + 0x120 <= r->size_bytes) ? *(const UINT32 *)((const BYTE *)r->cpu_ptr + off + 0x11c) : 0xdeadu);
    }
    record_user_data_u64(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, hva);
    if (idx < 64) { cl->gfx_root_kind[idx] = 4; cl->gfx_root_val[idx] = hva; }
    if (cl->host_cl && !cl->gfx_counted_root && !xs_cl_same_gfx_view(cl, idx, 4, hva))
        ID3D12GraphicsCommandList6_SetGraphicsRootShaderResourceView(cl->host_cl, idx, hva);
}

/* The structure builder names its buffers by raw address through root views. While its programs are left out
 * nothing may be set up for them: every address would create an implicit window over title memory (up to 16 MiB,
 * never released) and a snapshot of it. Its programs have their own root signature, so nothing else depends on
 * these arguments. */
static bool xs_cl_left_out_builder_bound(const struct xs_cmd_list *cl)
{
    return cl->cur_pso && cl->cur_pso->is_compute && cl->cur_pso->is_bvh_builder && xs_pso_left_out(cl->cur_pso);
}

static void WINAPI xs_cl_SetComputeRootUAV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva;
    if (cl->mesh_merge.source.host) xs_cl_close_mesh_merge(cl);
    if (xs_cl_left_out_builder_bound(cl)) return;
    xs_cl_close_compute_batch(cl);
    hva = xs_va_to_host_root_view(cl, va, true);
    record_user_data_u64(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, hva);
    if (idx < 64) { cl->cmp_root_kind[idx] = 5; cl->cmp_root_val[idx] = hva; }
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(cl->host_cl, idx, hva);
}

static void WINAPI xs_cl_SetGraphicsRootUAV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva;
    hva = xs_va_to_host_root_view(cl, va, true);
    record_user_data_u64(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, hva);
    if (idx < 64) { cl->gfx_root_kind[idx] = 5; cl->gfx_root_val[idx] = hva; }
    if (cl->host_cl && !cl->gfx_counted_root && !xs_cl_same_gfx_view(cl, idx, 5, hva))
        ID3D12GraphicsCommandList6_SetGraphicsRootUnorderedAccessView(cl->host_cl, idx, hva);
}

static void WINAPI xs_cl_IASetIndexBuffer(struct xs_cmd_list *cl, const D3D12_INDEX_BUFFER_VIEW *v)
{
    if (cl->mesh_merge.source.host) xs_cl_close_mesh_merge(cl);
    if (!cl->host_cl) return;
    if (v)
    {
        D3D12_INDEX_BUFFER_VIEW hv = *v;
        hv.BufferLocation = xs_va_to_host_ia(cl, v->BufferLocation, v->SizeInBytes, &cl->ib_snapshot_source);
        cl->cur_ib_host_va = hv.BufferLocation;
        cl->cur_ib_xbox_va = v->BufferLocation;
        cl->cur_ib_fmt = v->Format;
        if (v != &cl->cur_ib_view) cl->cur_ib_view = *v;
        cl->cur_ib_valid = true;
        /* the host ignores a view it cannot use and keeps what was bound before; indexed draws wait for a good one */
        cl->host_ib_set = hv.BufferLocation && (v->Format == DXGI_FORMAT_R16_UINT || v->Format == DXGI_FORMAT_R32_UINT);
        if (xs_cl_should_dump(cl))
        {
            UINT64 off = 0;
            struct xs_resource *r = xs_va_lookup(cl->dev, v->BufferLocation, &off);
            WARN("FDUMP[%I64u] IASetIndexBuffer va=%#I64x sz=%u fmt=%u -> hva=%#I64x (res=%p off=%#I64x mapped=%u rw=%#I64x)\n",
                    cl->dev->dbg_present_count, v->BufferLocation, v->SizeInBytes, (UINT)v->Format,
                    hv.BufferLocation, r, off, (r && r->mapped_upload_ptr) ? 1u : 0u, r ? r->desc.Width : 0ull);
        }
        ID3D12GraphicsCommandList6_IASetIndexBuffer(cl->host_cl, &hv);
    }
    else
    {
        cl->cur_ib_valid = false;
        cl->host_ib_set = false;
        cl->cur_ib_xbox_va = 0;
        cl->ib_snapshot_source = NULL;
        cl->cur_ib_fmt = DXGI_FORMAT_UNKNOWN;
        ID3D12GraphicsCommandList6_IASetIndexBuffer(cl->host_cl, NULL);
    }
}

static void WINAPI xs_cl_IASetVertexBuffers(struct xs_cmd_list *cl, UINT start, UINT num, const D3D12_VERTEX_BUFFER_VIEW *views)
{
    D3D12_VERTEX_BUFFER_VIEW hv[16];
    UINT i;
    if (cl->mesh_merge.source.host) xs_cl_close_mesh_merge(cl);
    if (!cl->host_cl || !num) return;
    if (!views) { ID3D12GraphicsCommandList6_IASetVertexBuffers(cl->host_cl, start, num, NULL); return; }
    if (num > 16) num = 16;
    for (i = 0; i < num; ++i)
    {
        hv[i] = views[i];
        hv[i].BufferLocation = xs_va_to_host_ia(cl, views[i].BufferLocation, views[i].SizeInBytes, NULL);
        if (xs_cl_should_dump(cl))
        {
            UINT64 off = 0;
            struct xs_resource *r = xs_va_lookup(cl->dev, views[i].BufferLocation, &off);
            WARN("FDUMP[%I64u] IASetVertexBuffers[%u] va=%#I64x sz=%u stride=%u -> hva=%#I64x (res=%p off=%#I64x mapped=%u rw=%#I64x)\n",
                    cl->dev->dbg_present_count, start + i, views[i].BufferLocation, views[i].SizeInBytes, views[i].StrideInBytes,
                    hv[i].BufferLocation, r, off, (r && r->mapped_upload_ptr) ? 1u : 0u, r ? r->desc.Width : 0ull);
        }
        if (start + i < 16)
        {
            cl->cur_vbs[start + i] = hv[i];
            cl->cur_vb_xbox_vas[start + i] = views[i].BufferLocation;
            cl->cur_vb_mask |= 1u << (start + i);
        }
    }
    ID3D12GraphicsCommandList6_IASetVertexBuffers(cl->host_cl, start, num, hv);
}

static void WINAPI xs_cl_SOSetTargets(struct xs_cmd_list *cl, UINT start, UINT num, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *v) {}

static void WINAPI xs_cl_OMSetRenderTargets(struct xs_cmd_list *cl, UINT num_rt,
        const D3D12_CPU_DESCRIPTOR_HANDLE *rts, BOOL single_range, const D3D12_CPU_DESCRIPTOR_HANDLE *dsv)
{
    D3D12_CPU_DESCRIPTOR_HANDLE host_rts[8], host_dsv;
    const D3D12_CPU_DESCRIPTOR_HANDLE *pdsv = NULL;
    struct xs_desc_heap *dh = NULL;
    UINT32 di = 0;
    struct xs_resource *dr = NULL;
    UINT i;
    if (!cl->host_cl) return;
    xs_cl_close_mesh_merge(cl);
    if (num_rt > 8) num_rt = 8;
    if (dsv && xs_desc_resolve_cpu(cl->dev, *dsv, &dh, &di, &host_dsv))
    {
        pdsv = &host_dsv;
        if (dh && di < dh->desc.NumDescriptors)
            dr = dh->entries[di].res;
    }
    if (xs_checkpoints_path())
    {
        char nm[200];
        struct xs_desc_heap *rh = NULL;
        UINT32 ri = 0;
        D3D12_CPU_DESCRIPTOR_HANDLE tmp;
        struct xs_resource *r0 = NULL;
        if (num_rt && rts && xs_desc_resolve_cpu(cl->dev, rts[0], &rh, &ri, &tmp) && rh && ri < rh->desc.NumDescriptors)
            r0 = rh->entries[ri].res;
        snprintf(nm, sizeof(nm), "OMSetRT_dsv=%p(%I64ux%u,f%u,tiled%u,placed%u,mips%u,arr%u)_rt0=%p(%I64ux%u,f%u,tiled%u,placed%u)_n%u",
                dr, dr ? dr->desc.Width : 0, dr ? dr->desc.Height : 0, dr ? (UINT)dr->desc.Format : 0,
                dr ? (UINT)dr->is_tiled : 0, dr ? (UINT)dr->is_placed_x : 0, dr ? (UINT)dr->desc.MipLevels : 0,
                dr ? (UINT)dr->desc.DepthOrArraySize : 0,
                r0, r0 ? r0->desc.Width : 0, r0 ? r0->desc.Height : 0, r0 ? (UINT)r0->desc.Format : 0,
                r0 ? (UINT)r0->is_tiled : 0, r0 ? (UINT)r0->is_placed_x : 0, num_rt);
        xs_cl_cmd_mark(cl, nm);
    }

    {
        struct xs_resource *new_rts[8] = {0};
        struct xs_desc_heap *rh = NULL;
        UINT32 ri = 0;
        D3D12_CPU_DESCRIPTOR_HANDLE tmp;

        for (i = 0; rts && i < num_rt; ++i)
        {
            if (single_range)
            {
                if (!i && !xs_desc_resolve_cpu(cl->dev, rts[0], &rh, &ri, &tmp)) break;
                if (rh && ri + i < rh->desc.NumDescriptors) new_rts[i] = rh->entries[ri + i].res;
            }
            else if (xs_desc_resolve_cpu(cl->dev, rts[i], &rh, &ri, &tmp) && rh && ri < rh->desc.NumDescriptors)
                new_rts[i] = rh->entries[ri].res;
        }
        if (dr && dr->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
            __atomic_store_n(&dr->gpu_written, true, __ATOMIC_RELEASE);
        for (i = 0; i < num_rt; ++i)
            if (new_rts[i] && new_rts[i]->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
            {
                __atomic_store_n(&new_rts[i]->gpu_written, true, __ATOMIC_RELEASE);
                xs_cl_note_tex_readback(cl, new_rts[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
        if (cl->dev->dlssg)
            cl->dlssg_rt0 = num_rt ? new_rts[0] : NULL;
        if (cl->dev->dump_collect || xs_dump_targets_wanted() || XS_GETENV("XS_CAPTURE_PASSES"))
        {
            if (dr) xs_dump_note_target(cl->dev, dr, 'D', false);
            cl->dump_ds = dr;
            cl->dump_nrt = 0;
            cl->dump_rt_gen++;
            if (cl->dev->dump_collect && XS_GETENV("XS_DUMP_FOLIAGE_RT") && (num_rt == 3 || num_rt == 6)
                    && new_rts[0] && new_rts[0]->desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
                WARN("FOLIAGE_RT f=%I64u n=%u r0=%p %I64ux%u r1=%p r2=%p\n",
                        cl->dev->dbg_present_count, num_rt, new_rts[0], new_rts[0]->desc.Width,
                        new_rts[0]->desc.Height, new_rts[1], new_rts[2]);
            for (i = 0; i < num_rt; ++i)
            {
                bool selected = num_rt == 6 && i < 2 && XS_GETENV("XS_DUMP_SIX_MRT");
                if (num_rt == 3 && i < 2 && XS_GETENV("XS_DUMP_FOLIAGE_RT") && new_rts[0] && new_rts[2]
                        && new_rts[0]->desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                        && new_rts[2]->desc.Format == DXGI_FORMAT_R16G16_FLOAT) selected = true;
                if (new_rts[i]) xs_dump_note_target(cl->dev, new_rts[i], 'R', selected);
                if (cl->dump_nrt < 8) cl->dump_rt[cl->dump_nrt++] = new_rts[i];
            }
        }
    }

    if (num_rt && rts)
    {
        if (single_range)
        {
            if (xs_desc_resolve_cpu(cl->dev, rts[0], NULL, NULL, &host_rts[0]))
            {
                cl->cur_host_rtvs[0] = host_rts[0];
                cl->cur_host_rtv_count = num_rt;
                cl->cur_host_rtv_single = TRUE;
                cl->cur_has_host_dsv = (pdsv != NULL);
                if (pdsv) cl->cur_host_dsv = *pdsv;
                ID3D12GraphicsCommandList6_OMSetRenderTargets(cl->host_cl, num_rt, &host_rts[0], TRUE, pdsv);
            }
            return;
        }
        for (i = 0; i < num_rt; ++i)
        {
            if (!xs_desc_resolve_cpu(cl->dev, rts[i], NULL, NULL, &host_rts[i]))
                host_rts[i].ptr = 0;
        }
    }
    cl->cur_host_rtv_count = num_rt;
    cl->cur_host_rtv_single = FALSE;
    if (num_rt) memcpy(cl->cur_host_rtvs, host_rts, num_rt * sizeof(host_rts[0]));
    cl->cur_has_host_dsv = (pdsv != NULL);
    if (pdsv) cl->cur_host_dsv = *pdsv;
    if (xs_cl_should_dump(cl))
    {
        struct xs_desc_heap *rh = NULL;
        UINT32 ri = 0;
        struct xs_resource *rr = NULL;
        if (num_rt && rts && xs_desc_resolve_cpu(cl->dev, rts[0], &rh, &ri, NULL) && rh && ri < rh->desc.NumDescriptors)
            rr = rh->entries[ri].res;
        WARN("FDUMP[%I64u] OMSetRenderTargets nrt=%u rt0=%p(%I64ux%u fmt=%u) dsv=%p(%I64ux%u fmt=%u)\n",
                cl->dev->dbg_present_count, num_rt,
                rr, rr ? rr->desc.Width : 0ull, rr ? rr->desc.Height : 0u, rr ? (UINT)rr->desc.Format : 0u,
                dr, dr ? dr->desc.Width : 0ull, dr ? dr->desc.Height : 0u, dr ? (UINT)dr->desc.Format : 0u);
    }
    ID3D12GraphicsCommandList6_OMSetRenderTargets(cl->host_cl, num_rt, num_rt ? host_rts : NULL, FALSE, pdsv);
}

static void WINAPI xs_cl_ClearDSV(struct xs_cmd_list *cl, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS fl,
        FLOAT depth, UINT8 stencil, UINT nr, const D3D12_RECT *r)
{
    struct xs_desc_heap *dh = NULL;
    UINT32 di = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE hd;
    xs_cl_cmd_mark(cl, "ClearDSV");
    dbg_bc_site(cl, 9);
    if (xs_cl_should_dump(cl))
        WARN("FDUMP[%I64u] ClearDSV fl=%#x depth=%.2f stencil=%u nr=%u\n", cl->dev->dbg_present_count, (UINT)fl, depth, (UINT)stencil, nr);
    if (cl->host_cl && xs_desc_resolve_cpu(cl->dev, dsv, &dh, &di, &hd))
    {
        if (dh && di < dh->desc.NumDescriptors && dh->entries[di].res
                && dh->entries[di].res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
            __atomic_store_n(&dh->entries[di].res->gpu_written, true, __ATOMIC_RELEASE);
        if (!nr && dh && di < dh->desc.NumDescriptors)
        {
            struct xs_resource *dr = dh->entries[di].res;
            if (dr && (dr->uav_depth_twin || dr->uav_stencil_twin))
            {
                LONG clr = ((fl & D3D12_CLEAR_FLAG_DEPTH) ? 1 : 0) | ((fl & D3D12_CLEAR_FLAG_STENCIL) ? 2 : 0);
                if (clr) InterlockedAnd(&dr->uav_twin_dirty, ~clr);
            }
        }
        xs_diag_copy_add(cl, 10, 1);
        ID3D12GraphicsCommandList6_ClearDepthStencilView(cl->host_cl, hd, fl, depth, stencil, nr, r);
    }
}

static void WINAPI xs_cl_ClearRTV(struct xs_cmd_list *cl, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT rgba[4],
        UINT nr, const D3D12_RECT *r)
{
    struct xs_desc_heap *dh = NULL;
    UINT32 idx = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE hr;
    xs_cl_cmd_mark(cl, "ClearRTV");
    dbg_bc_site(cl, 10);
    if (xs_cl_should_dump(cl))
        WARN("FDUMP[%I64u] ClearRTV rgba=(%.2f,%.2f,%.2f,%.2f) nr=%u\n", cl->dev->dbg_present_count,
                rgba ? rgba[0] : 0.f, rgba ? rgba[1] : 0.f, rgba ? rgba[2] : 0.f, rgba ? rgba[3] : 0.f, nr);
    if (cl->host_cl && xs_desc_resolve_cpu(cl->dev, rtv, &dh, &idx, &hr))
    {
        if (dh && idx < dh->desc.NumDescriptors && dh->entries[idx].res
                && dh->entries[idx].res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            __atomic_store_n(&dh->entries[idx].res->gpu_written, true, __ATOMIC_RELEASE);
            xs_cl_note_tex_readback(cl, dh->entries[idx].res, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        xs_diag_copy_add(cl, 9, 1);
        if (rgba && dh && idx < dh->desc.NumDescriptors && dh->entries[idx].format == DXGI_FORMAT_A8_UNORM)
        {
            FLOAT a8_c[4] = { rgba[3], rgba[3], rgba[3], rgba[3] };
            ID3D12GraphicsCommandList6_ClearRenderTargetView(cl->host_cl, hr, a8_c, nr, r);
        }
        else
            ID3D12GraphicsCommandList6_ClearRenderTargetView(cl->host_cl, hr, rgba, nr, r);
    }
}

static ID3D12Resource *xs_uav_clear_host_res(struct xs_resource *r, struct xs_desc_heap *cdh, UINT32 cidx,
        struct xs_desc_heap *gdh, UINT32 gidx)
{
    UINT8 tk = 0;
    if (!r) return NULL;
    if (cdh && cidx < cdh->desc.NumDescriptors && cdh->entries[cidx].kind == XS_DESC_UAV)
        tk = cdh->entries[cidx].uav_twin_kind;
    else if (gdh && gidx < gdh->desc.NumDescriptors && gdh->entries[gidx].kind == XS_DESC_UAV)
        tk = gdh->entries[gidx].uav_twin_kind;
    if (tk == 1u && r->uav_depth_twin) return r->uav_depth_twin;
    if (tk == 2u && r->uav_stencil_twin) return r->uav_stencil_twin;
    return r->host_res;
}

static void WINAPI xs_cl_ClearUAVUint(struct xs_cmd_list *cl, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
        struct xs_resource *r, const UINT v[4], UINT nr, const D3D12_RECT *rects)
{
    struct xs_desc_heap *gdh = NULL, *cdh = NULL;
    UINT32 gidx = 0, cidx = 0;
    D3D12_GPU_DESCRIPTOR_HANDLE hg = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE hc = {0};
    xs_cl_cmd_mark(cl, "ClearUAVUint");
    dbg_bc_site(cl, 11);
    if (!cl->host_cl || !r || !r->host_res) return;
    if (xs_desc_resolve_gpu(cl->dev, g, &gdh, &gidx, &hg) && gdh)
        xs_desc_sync_range(cl->dev, gdh, gidx, 1);
    if (xs_desc_resolve_cpu(cl->dev, c, &cdh, &cidx, &hc))
    {
        ID3D12Resource *hres;
        if (cdh && (cdh != gdh || cidx != gidx))
            xs_desc_sync_range(cl->dev, cdh, cidx, 1);
        hres = xs_uav_clear_host_res(r, cdh, cidx, gdh, gidx);
        if (hres)
        {
            if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
            {
                __atomic_store_n(&r->gpu_written, true, __ATOMIC_RELEASE);
                xs_cl_note_tex_readback(cl, r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            xs_diag_copy_add(cl, 8, 1);
            ID3D12GraphicsCommandList6_ClearUnorderedAccessViewUint(cl->host_cl, hg, hc, hres, v, nr, rects);
            if (hres == r->uav_depth_twin) InterlockedOr(&r->uav_twin_dirty, 1);
            else if (hres == r->uav_stencil_twin) InterlockedOr(&r->uav_twin_dirty, 2);
        }
        if (cl->cur_gfx_rs) cl->gfx_roots_clobbered = true;
        if (cl->cur_cmp_rs) cl->cmp_roots_clobbered = true;
    }
}

static void WINAPI xs_cl_ClearUAVFloat(struct xs_cmd_list *cl, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
        struct xs_resource *r, const FLOAT v[4], UINT nr, const D3D12_RECT *rects)
{
    struct xs_desc_heap *gdh = NULL, *cdh = NULL;
    UINT32 gidx = 0, cidx = 0;
    D3D12_GPU_DESCRIPTOR_HANDLE hg = {0};
    D3D12_CPU_DESCRIPTOR_HANDLE hc = {0};
    xs_cl_cmd_mark(cl, "ClearUAVFloat");
    dbg_bc_site(cl, 11);
    if (!cl->host_cl || !r || !r->host_res) return;
    if (xs_desc_resolve_gpu(cl->dev, g, &gdh, &gidx, &hg) && gdh)
        xs_desc_sync_range(cl->dev, gdh, gidx, 1);
    if (xs_desc_resolve_cpu(cl->dev, c, &cdh, &cidx, &hc))
    {
        ID3D12Resource *hres;
        if (cdh && (cdh != gdh || cidx != gidx))
            xs_desc_sync_range(cl->dev, cdh, cidx, 1);
        hres = xs_uav_clear_host_res(r, cdh, cidx, gdh, gidx);
        if (hres)
        {
            if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
            {
                __atomic_store_n(&r->gpu_written, true, __ATOMIC_RELEASE);
                xs_cl_note_tex_readback(cl, r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            xs_diag_copy_add(cl, 8, 1);
            ID3D12GraphicsCommandList6_ClearUnorderedAccessViewFloat(cl->host_cl, hg, hc, hres, v, nr, rects);
            if (hres == r->uav_depth_twin) InterlockedOr(&r->uav_twin_dirty, 1);
            else if (hres == r->uav_stencil_twin) InterlockedOr(&r->uav_twin_dirty, 2);
        }
        if (cl->cur_gfx_rs) cl->gfx_roots_clobbered = true;
        if (cl->cur_cmp_rs) cl->cmp_roots_clobbered = true;
    }
}

static void WINAPI xs_cl_DiscardResource(struct xs_cmd_list *cl, struct xs_resource *r, const D3D12_DISCARD_REGION *d)
{
    xs_cl_cmd_mark(cl, "DiscardResource");
    dbg_bc_site(cl, 12);
    if (cl->host_cl && r && r->host_res)
        ID3D12GraphicsCommandList6_DiscardResource(cl->host_cl, r->host_res, d);
}

static bool xs_cl_ensure_indirect_scratch(struct xs_cmd_list *cl, UINT64 need_bytes)
{
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC rd;
    ID3D12Resource *buf = NULL;
    UINT64 alloc_sz = 262144ull;

    if (cl->indirect_scratch && cl->indirect_scratch_size >= need_bytes)
        return true;
    if (!cl->dev || !cl->dev->host_dev) return false;

    while (alloc_sz < need_bytes)
        alloc_sz *= 2ull;
    if (alloc_sz > 16ull * 1024 * 1024)
        alloc_sz = (need_bytes + 255ull) & ~255ull;

    memset(&hp, 0, sizeof(hp));
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    memset(&rd, 0, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = alloc_sz;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (FAILED(ID3D12Device2_CreateCommittedResource(cl->dev->host_dev, &hp, D3D12_HEAP_FLAG_NONE,
            &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&buf)) || !buf)
        return false;

    if (cl->indirect_scratch)
        xs_device_retire_host_res(cl->dev, cl->indirect_scratch);
    xs_cl_eiw_close(cl);
    cl->indirect_scratch = buf;
    cl->indirect_scratch_va = ID3D12Resource_GetGPUVirtualAddress(buf);
    cl->indirect_scratch_size = alloc_sz;
    cl->indirect_scratch_used = 0;
    cl->indirect_scratch_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    return true;
}

static HRESULT xs_cl_set_mesh_merge_view(struct xs_cmd_list *cl, const struct xs_mesh_batch_layout *layout,
        UINT64 token, UINT index, UINT64 srv, UINT32 *snapshot)
{
    if (cl->cur_gfx_rs->mesh_merge_srv == UINT_MAX || layout->addresses) return S_OK;
    if (layout->shared_srv)
        return cl->dev->add_mesh_merge_view((ID3D12GraphicsCommandList *)cl->host_cl,
                token, srv, &snapshot[layout->record_dwords - 1]);
    return cl->dev->set_mesh_merge_view((ID3D12GraphicsCommandList *)cl->host_cl, token, index, srv);
}

static bool xs_cl_can_merge_mesh(const struct xs_cmd_list *cl)
{
    /* A capture needs the argument range and exports of each guest draw.
     * The merged shader uses a separate draw record and has no export tap. */
    return cl->dev->mesh_merge_signature && cl->cur_pso && cl->cur_pso->rs
            && cl->cur_pso->rs == cl->cur_gfx_rs && cl->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT
            && cl->alloc && !cl->indirect_predicated && !cl->disabled_quad_samples
            && !(cl->dev->capture_present && (XS_GETENV("XS_CAPTURE_WATCH") || xs_pass_selected(cl->cur_pso)))
            && !cl->dbg_bc_buf && !cl->dbg_ts_heap && !cl->dev->dump_collect && !xs_checkpoints_path();
}

/* Single-record calls need not use the spacing declared by the guest
 * signature. Learn it from the second offset, then require an exact run.
 * Keep a bounded, immutable signature cache. Larger gaps start a new run. */
static bool xs_cl_mesh_spacing(struct xs_cmd_list *cl, struct xs_resource *arg, UINT64 offset)
{
    const struct xs_indirect_source *source = &cl->mesh_merge.source;
    struct xs_device *dev = cl->dev;
    ID3D12CommandSignature *signature;
    UINT64 delta;

    if (source->resource != arg || source->host != arg->host_res || offset <= source->base) return false;
    delta = offset - source->base;
    if (cl->mesh_merge.draws > 1)
        return delta == (UINT64)cl->mesh_merge.spacing * cl->mesh_merge.draws;
    if (delta < 12 || delta / 4 >= ARRAY_SIZE(dev->mesh_stride_signatures)) return false;
    signature = ReadPointerAcquire((void *const volatile *)&dev->mesh_stride_signatures[delta / 4]);
    if (!signature)
    {
        const D3D12_INDIRECT_ARGUMENT_DESC mesh = {.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH};
        const D3D12_COMMAND_SIGNATURE_DESC desc = {(UINT)delta, 1, &mesh};
        ID3D12CommandSignature *prev;

        if (FAILED(ID3D12Device2_CreateCommandSignature(dev->host_dev, &desc, NULL,
                &IID_ID3D12CommandSignature, (void **)&signature))) return false;
        if ((prev = InterlockedCompareExchangePointer((void **)&dev->mesh_stride_signatures[delta / 4],
                signature, NULL)))
        {
            ID3D12CommandSignature_Release(signature);
            signature = prev;
        }
    }
    cl->mesh_merge.signature = signature;
    cl->mesh_merge.spacing = delta;
    return true;
}

static bool xs_cl_emit_mesh_merge(struct xs_cmd_list *cl, ID3D12PipelineState *pipeline,
        ID3D12PipelineState *texel_pipeline, struct xs_resource *arg, UINT slot, UINT64 offset)
{
    const struct xs_indirect_job_table *job = cl->ei_batch.table;
    const struct xs_root_sig *rs = cl->cur_pso->rs;
    const struct xs_mesh_batch_layout *layout = &rs->mesh_merge;
    UINT32 snapshot[XS_MESH_MERGE_MAX_DWORDS] = {0};
    UINT32 *count, *records;
    ID3D12Resource *upload;
    UINT64 va, token, srv = 0;
    UINT limit = cl->dev->mesh_merge_draw_limit, stride, count_offset, page_size, i;
    HRESULT hr;

    for (i = 0; i < rs->num_params; ++i)
    {
        const struct xs_root_param *param = &rs->params[i];

        if (param->type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
            memcpy(snapshot + param->pc_offset / sizeof(UINT32), cl->gfx_user_data + param->user_data_offset,
                    param->num_dwords * sizeof(UINT32));
        else if (param->type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && cl->gfx_root_kind[i])
        {
            if (!(cl->mesh_merge_tables & (1ull << i))) return false;
            snapshot[rs->desc_table_pc_offset / sizeof(UINT32) + param->table_idx] =
                    cl->gfx_user_data[param->user_data_offset];
        }
    }
    if (rs->mesh_merge_srv != UINT_MAX && cl->gfx_root_kind[rs->mesh_merge_srv] == 4)
        srv = cl->gfx_root_val[rs->mesh_merge_srv];
    if (pipeline && layout->addresses && rs->mesh_merge_srv != UINT_MAX
            && FAILED(cl->dev->get_mesh_address((ID3D12GraphicsCommandList *)cl->host_cl,
            srv, snapshot + layout->record_dwords - WINE_D3D12_MESH_BATCH_ADDRESS_DWORDS)))
        pipeline = NULL;
    if (!pipeline)
    {
        if (!texel_pipeline)
        {
            xs_cl_close_mesh_merge(cl);
            return false;
        }
        pipeline = texel_pipeline;
        layout = &rs->mesh_merge_texel;
    }
    if (rs->mesh_merge_srv != UINT_MAX && !layout->addresses && !layout->shared_srv)
        limit = min(limit, WINE_D3D12_MESH_BATCH_VIEW_COUNT);
    stride = layout->record_dwords * sizeof(*snapshot);

    /* Active batches take graphics root arguments from the shadow state.
     * The ordinary arguments stay clobbered until a draw needs them. */
    if (cl->mesh_merge.count && cl->mesh_merge.job == job && cl->mesh_merge.pipeline == pipeline
            && cl->mesh_merge.draws < min(limit, XS_INDIRECT_BATCH_RECORDS)
            && (arg ? xs_cl_mesh_spacing(cl, arg, offset)
                    : !cl->mesh_merge.source.host && slot == cl->mesh_merge.first_slot + cl->mesh_merge.draws))
    {
        UINT used = 256 + cl->mesh_merge.draws * stride;
        UINT old_size = (used + 255) & ~255u;
        UINT size = (used + stride + 255) & ~255u;

        if ((size == old_size || xs_cmd_grow_indirect_upload(cl->alloc, cl->mesh_merge.count, old_size, size))
                && SUCCEEDED(xs_cl_set_mesh_merge_view(cl, layout, cl->mesh_merge.token,
                cl->mesh_merge.draws, srv, snapshot)))
        {
            memcpy(cl->mesh_merge.records + cl->mesh_merge.draws * layout->record_dwords, snapshot, stride);
            ++cl->mesh_merge.draws;
            ++cl->mesh_merge_appended;
            return true;
        }
    }
    xs_cl_close_mesh_merge(cl);
    if (arg && !xs_cmd_alloc_keep_indirect_source(cl->alloc, arg)) return false;
    limit = min(XS_INDIRECT_BATCH_RECORDS - slot, limit);
    page_size = 256 + min(limit, WINE_D3D12_MESH_BATCH_VIEW_COUNT) * stride;
    if (!limit || !(count = xs_cmd_alloc_indirect_upload(cl->alloc, 256 + stride, page_size,
            &va, &upload, &count_offset))) return false;
    records = count + 256 / sizeof(UINT32);

    if (cl->gfx_counted_root != layout->host_rs)
        ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, layout->host_rs);
    for (i = 0; i < rs->num_params; ++i)
    {
        if (cl->gfx_root_kind[i] == 1)
        {
            D3D12_GPU_DESCRIPTOR_HANDLE handle = {cl->gfx_root_val[i]};
            xs_cl_set_host_table(cl, FALSE, i, handle, (cl->gfx_guest_tables & (1ull << i))
                    ? cl->gfx_user_data[rs->params[i].user_data_offset] : UINT_MAX);
        }
    }
    token = 0;
    if (layout->addresses)
        hr = cl->dev->bind_mesh_address((ID3D12GraphicsCommandList *)cl->host_cl, va + 256, stride);
    else
        hr = cl->dev->bind_mesh_merge((ID3D12GraphicsCommandList *)cl->host_cl, va + 256, &token);
    if (SUCCEEDED(hr))
        hr = xs_cl_set_mesh_merge_view(cl, layout, token, 0, srv, snapshot);
    if (SUCCEEDED(hr))
    {
        memcpy(records, snapshot, stride);
        ID3D12GraphicsCommandList6_SetPipelineState(cl->host_cl, pipeline);
        if (arg)
        {
            cl->mesh_merge.source = (struct xs_indirect_source){arg, arg->host_res, offset};
            cl->mesh_merge.signature = cl->dev->mesh_merge_signature;
        }
        else
            ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, cl->dev->mesh_merge_signature, limit,
                    cl->indirect_scratch, offset, upload, count_offset);
        cl->bound_host_pso = NULL;
        cl->mesh_merge.count = count;
        cl->mesh_merge.draws = 1;
        cl->mesh_merge.records = records;
        cl->mesh_merge.job = job;
        cl->mesh_merge.pipeline = pipeline;
        cl->mesh_merge.first_slot = slot;
        cl->mesh_merge.token = token;
        ++cl->mesh_merge_runs;
    }
    /* A later group can reuse this layout. A different variant rebinds its
     * layout, and ordinary work restores the guest signature and arguments. */
    cl->gfx_counted_root = SUCCEEDED(hr) ? layout->host_rs : NULL;
    if (!cl->gfx_counted_root) ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, rs->host_rs);
    cl->gfx_roots_clobbered = true;
    return SUCCEEDED(hr);
}

static bool xs_indirect_source_matches(const struct xs_indirect_source *source, const struct xs_resource *arg, UINT64 base)
{
    return source->resource == arg && source->host == arg->host_res && source->base == base;
}

static void xs_cl_remember_indirect_source(struct xs_cmd_list *cl, struct xs_resource *arg, UINT64 base)
{
    struct xs_indirect_source *sources = cl->indirect_recent_sources;

    if (xs_indirect_source_matches(&sources[0], arg, base)) return;
    if (sources[1].resource != arg && !xs_cmd_alloc_keep_indirect_source(cl->alloc, arg)) return;

    /* A later clamp can bind this source even before it adds a job for
     * it. Keep the allocation and any sparse mapping on the allocator
     * that owns the recorded view and its replayable job table. */
    sources[1] = sources[0];
    sources[0] = (struct xs_indirect_source){arg, arg->host_res, base};
}

static bool xs_cl_sync_compute(struct xs_cmd_list *cl);

static bool xs_cl_get_indirect_initializer(struct xs_cmd_list *cl, UINT32 *stride,
        UINT32 *slot, D3D12_GPU_DESCRIPTOR_HANDLE *table)
{
    const struct xs_root_sig *rs = cl->cur_cmp_rs;
    bool have_stride = false, have_table = false;
    UINT32 i;

    if (!cl->cur_pso || !cl->cur_pso->indirect_initializer
            || !rs || cl->cur_pso->rs != rs || cl->indirect_predicated || cl->dbg_bc_buf
            || cl->dbg_ts_heap || cl->dev->dump_collect)
        return false;
    for (i = 0; i < min(rs->num_params, 64u); ++i)
    {
        const struct xs_root_param *param = &rs->params[i];

        if (param->user_data_offset >= ARRAY_SIZE(cl->cmp_user_data)) continue;
        if (param->type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && !param->pc_offset && cl->cmp_root_kind[i] == 2)
        {
            *stride = cl->cmp_user_data[param->user_data_offset];
            have_stride = true;
        }
        else if (param->type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && !param->table_idx
                && (cl->compute_paged_tables & (UINT64_C(1) << i)))
        {
            *slot = cl->cmp_user_data[param->user_data_offset];
            table->ptr = cl->cmp_root_val[i];
            have_table = true;
        }
    }
    return have_stride && have_table && xs_device_ensure_indirect_initializer(cl->dev);
}

static HRESULT (CDECL *xs_record_deferred_copy)(ID3D12GraphicsCommandList *, ID3D12Resource *,
        UINT64, UINT, ID3D12Resource *, UINT64 *);
static unsigned int (CDECL *xs_copy_arguments_size)(ID3D12GraphicsCommandList *, unsigned int);

static BOOL WINAPI xs_init_deferred_copy(INIT_ONCE *once, void *param, void **context)
{
    HMODULE mod = GetModuleHandleW(L"wined3d.dll");
    if (mod)
    {
        xs_record_deferred_copy = (void *)GetProcAddress(mod, "vkd3d_record_deferred_buffer_copy");
        xs_copy_arguments_size = (void *)GetProcAddress(mod, "vkd3d_indirect_zero_buffer_arguments_size");
    }
    return TRUE;
}

static void xs_dump_indexed_setup(struct xs_cmd_list *cl, struct xs_resource *arena, UINT capacity, UINT slot)
{
    static const UINT64 starts[] = {0x86400000, 0x87600000, 0x86500000, 0x87700000};
    UINT i;
    if (!cl->dev->dump_collect || !XS_GETENV("XS_DUMP_INDEX_SETUP_PRE") || capacity < 10000 || capacity > 12500
            || !xs_eiprobe_enabled() || !xs_enhanced_barrier_ready() || !xs_vkd3d_full_barrier) return;
    xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
    for (i = 0; i < ARRAY_SIZE(starts); ++i)
        xs_eiprobe_span(cl, arena, starts[i], 960 * 1024, cl->dev->dbg_present_count + 1, slot + i);
    xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
}

/* The title constructs one indexed argument stream per object in a frame
 * arena. Its setup dispatch precedes the batches that expose the CPU-written
 * workgroup tables. Reserve an allocator-owned upload at setup, then fill it
 * before the closed list can execute. A zero count leaves an unmatched job inert. */
static void xs_cl_begin_indexed_job(struct xs_cmd_list *cl, struct xs_resource *arena, UINT capacity)
{
    struct vkd3d_buffer_clear_span *streams;
    UINT32 *header;
    ID3D12Resource *source;
    UINT64 va;
    UINT off, size = capacity * sizeof(UINT32);

    if (arena->host_va != ID3D12Resource_GetGPUVirtualAddress(arena->host_res)
            || !arena->cpu_ptr || arena->desc.Width > UINT_MAX) return;
    if (cl->indexed_reset.allocated < capacity)
    {
        SIZE_T bytes = (SIZE_T)capacity * sizeof(*streams);
        if (cl->indexed_reset.streams)
            streams = HeapReAlloc(GetProcessHeap(), 0, cl->indexed_reset.streams, bytes);
        else
            streams = HeapAlloc(GetProcessHeap(), 0, bytes);
        if (!streams) return;
        cl->indexed_reset.streams = streams;
        cl->indexed_reset.allocated = capacity;
    }
    if (!(header = xs_cmd_alloc_indirect_upload(cl->alloc, size + VKD3D_DEFERRED_COPY_HEADER_SIZE,
            0, &va, &source, &off))) return;
    header[0] = UINT32_MAX;
    header[1] = 0;
    xs_dump_indexed_setup(cl, arena, capacity, 80);
    if (xs_record_linear_upload(cl, source, off, arena, size))
    {
        xs_dump_indexed_setup(cl, arena, capacity, 90);
        cl->indexed_reset.upload = header;
        cl->indexed_reset.arena = arena;
        cl->indexed_reset.capacity = capacity;
        cl->indexed_reset.count = 0;
    }
    cl->cmp_roots_clobbered = true;
    cl->bound_host_pso = NULL;
    xs_cl_prepare_compute_roots(cl);
    ensure_host_pso_bound(cl);
}

static void xs_cl_finish_indexed_job(struct xs_cmd_list *cl)
{
    UINT32 *header = cl->indexed_reset.upload, *offsets;
    const struct vkd3d_buffer_clear_span *prev = NULL;
    UINT i, j, count = 0;

    if (!header) return;
    cl->indexed_reset.upload = NULL;
    offsets = header + VKD3D_DEFERRED_COPY_HEADER_SIZE / sizeof(*header);
    qsort(cl->indexed_reset.streams, cl->indexed_reset.count, sizeof(*prev), volatile_clear_span_compare);
    for (i = 0; i < cl->indexed_reset.count; ++i)
    {
        const struct vkd3d_buffer_clear_span *span = &cl->indexed_reset.streams[i];
        UINT records = span->size / sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
        if (prev && prev->offset == span->offset && prev->size == span->size) continue;
        if ((prev && span->offset < prev->offset + prev->size)
                || records > cl->indexed_reset.capacity - count)
        {
            if (XS_GETENV("XS_INDEXED_JOB_TRACE"))
                WARN("INDEX_UNRESOLVED cl=%#x offset=%#I64x records=%u assigned=%u capacity=%u\n",
                        cl->ckpt_serial, (UINT64)span->offset, records, count, cl->indexed_reset.capacity);
            return;
        }
        for (j = 0; j < records; ++j)
            offsets[count++] = span->offset / 4 + j * (sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) / 4) + 1;
        prev = span;
    }
    header[1] = count;
    if (XS_GETENV("XS_INDEXED_JOB_TRACE"))
        WARN("INDEX_PUBLISHED f=%I64u cl=%#x streams=%u words=%u capacity=%u\n", cl->dev->dbg_present_count + 1,
                cl->ckpt_serial, cl->indexed_reset.count, count, cl->indexed_reset.capacity);
}

static void xs_cl_collect_indexed_streams(struct xs_cmd_list *cl, UINT groups)
{
    static const D3D12_DRAW_INDEXED_ARGUMENTS empty;
    const struct xs_desc_heap *global = cl->cmp_tbl_heap[0], *local = cl->cmp_tbl_heap[1];
    struct xs_resource *arena = cl->indexed_reset.arena;
    UINT64 width = arena->desc.Width, index = cl->cmp_tbl_idx[0], off;
    const struct xs_desc_entry *table;
    const BYTE *cpu = arena->cpu_ptr;
    UINT i, initial = cl->indexed_reset.count;

    if (cl->indirect_predicated || !cl->cur_cmp_rs || cl->cur_cmp_rs->blob_hash != cl->cur_pso->rs->blob_hash
            || cl->cmp_root_kind[0] != 1 || cl->cmp_root_kind[1] != 1 || !global || !global->entries
            || index + 185 >= global->desc.NumDescriptors || !local || !local->entries
            || cl->cmp_tbl_idx[1] >= local->desc.NumDescriptors) return;
    table = global->entries + index;
    /* The model, argument templates and sentinel precede their header.
     * Bound the entire chain by the arena SRV the cull shader actually reads. */
    width = min(width, (UINT64)table[86].size_bytes);
    if (!xs_buffer_srv_targets(&table[86], arena, width) || table[86].gpu_va != arena->xbox_va
            || table[185].res != arena || table[185].kind != XS_DESC_UAV || table[185].gpu_va != arena->xbox_va) return;
    table = local->entries + cl->cmp_tbl_idx[1];
    if (!xs_buffer_srv_targets(table, arena, (UINT64)groups * sizeof(UINT32))) return;
    off = table->gpu_va - arena->xbox_va;
    if (off & 3) return;
    __TRY
    {
        const UINT32 *map = (const UINT32 *)(cpu + off);
        for (i = 0; i < groups; ++i)
        {
            UINT32 row = map[i], model, base, template_count, records, j;
            const D3D12_DRAW_INDEXED_ARGUMENTS *args;
            const UINT32 *header;
            UINT64 end;

            if (row % 92 || (UINT64)row + 92 > width) continue;
            header = (const UINT32 *)(cpu + row);
            if (header[15] != cl->cmp_user_data[2] + (UINT64)i * 64 || !header[16]) continue;
            model = header[2];
            base = header[9];
            if (model % 140 || ((UINT64)model + 140 + 91) / 92 * 92 != row || base & 3) continue;
            template_count = ((const UINT32 *)(cpu + model))[32];
            records = ((const UINT32 *)(cpu + model))[33];
            if (!template_count || !records || records % template_count) continue;
            end = (UINT64)base + ((UINT64)records + 1) * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
            /* The constructor appends a zero record and optionally an array
             * of 16-byte meshlet records before aligning the model to 140. */
            if ((end + 139) / 140 * 140 != model
                    && (end + ((UINT64)records + 1) * 16 + 139) / 140 * 140 != model) continue;
            args = (const D3D12_DRAW_INDEXED_ARGUMENTS *)(cpu + base);
            for (j = 0; j < records; ++j)
                if (args[j].InstanceCount) break;
            if (j != records || memcmp(&args[records], &empty, sizeof(empty))) continue;
            if (cl->indexed_reset.count == cl->indexed_reset.capacity)
            {
                if (XS_GETENV("XS_INDEXED_JOB_TRACE"))
                    WARN("INDEX_UNRESOLVED cl=%#x exhausted stream capacity %u\n",
                            cl->ckpt_serial, cl->indexed_reset.capacity);
                cl->indexed_reset.upload = NULL;
                break;
            }
            cl->indexed_reset.streams[cl->indexed_reset.count++] = (struct vkd3d_buffer_clear_span){
                    base, records * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)};
        }
    }
    __EXCEPT_PAGE_FAULT
    {
        cl->indexed_reset.count = initial;
    }
    __ENDTRY
    if (XS_GETENV("XS_INDEXED_JOB_TRACE"))
        WARN("INDEX_STREAMS f=%I64u cl=%#x sh=%08x groups=%u added=%u\n", cl->dev->dbg_present_count + 1,
                cl->ckpt_serial, xs_blob_tag(&cl->cur_pso->cs), groups, cl->indexed_reset.count - initial);
}

/* The offsets pass marks a new CPU-initialized meshlet job. Its argument table
 * becomes visible to Wine at a subsequent cull or pack. Record the copy now so
 * that even intermediate GPU writers and repeated batches see it in order. */
static void xs_cl_begin_cull_job(struct xs_cmd_list *cl, UINT x, UINT y, UINT z)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    const struct xs_desc_heap *heap = cl->cmp_tbl_heap[0];
    UINT index = cl->cmp_tbl_idx[0], records = cl->cmp_user_data[1], off;
    struct vkd3d_deferred_copy_args *args;
    const struct xs_desc_entry *entry;
    ID3D12Resource *source;
    UINT64 va;
    cl->cull_record_count = 0;
    if (!cl->alloc || cl->indirect_predicated || !cl->cur_cmp_rs
            || cl->cur_cmp_rs->blob_hash != cl->cur_pso->rs->blob_hash || cl->cmp_root_kind[0] != 1
            || !heap || !heap->entries || index >= heap->desc.NumDescriptors
            || !records || records > (UINT_MAX - VKD3D_DEFERRED_COPY_HEADER_SIZE - 255) / 16
            || x != (records - 1) / 64 + 1 || y != 1 || z != 1) return;
    entry = heap->entries + index;
    if (entry->kind != XS_DESC_UAV || !entry->res || !entry->gpu_va || !entry->res->host_res
            || !entry->res->is_placed_x || !entry->res->uav_buf_shadow
            || 16ull * records > entry->res->desc.Width) return;
    InitOnceExecuteOnce(&once, xs_init_deferred_copy, NULL, NULL);
    cl->cull_compute_copy = !xs_record_deferred_copy || !xs_copy_arguments_size
            || !xs_copy_arguments_size((ID3D12GraphicsCommandList *)cl->host_cl, 1);
    args = xs_cmd_alloc_indirect_upload(cl->alloc, records * 16 + VKD3D_DEFERRED_COPY_HEADER_SIZE, 0, &va, &source, &off);
    if (!args) return;
    xs_cl_flush_deferred_barriers(cl);
    if (cl->cull_compute_copy)
    {
        bool recorded;

        memset(args, 0, VKD3D_DEFERRED_COPY_HEADER_SIZE);
        recorded = xs_record_linear_upload(cl, source, off, entry->res, records * 16);
        cl->cmp_roots_clobbered = true;
        cl->bound_host_pso = NULL;
        xs_cl_prepare_compute_roots(cl);
        if (!ensure_host_pso_bound(cl) || !recorded) return;
    }
    else if (FAILED(xs_record_deferred_copy((ID3D12GraphicsCommandList *)cl->host_cl, source, off, records * 16,
            entry->res->host_res, &cl->cull_target_address))) return;
    cl->cull_target_buffer = entry->res->host_res;
    cl->cull_offsets_va = entry->gpu_va;
    cl->cull_upload = args;
    cl->cull_record_count = records;
    if (cl->cur_pso->indexed_setup) xs_cl_begin_indexed_job(cl, entry->res, records);
    if (cl->dev->dump_collect && XS_GETENV("XS_DUMP_INDEX_GROUPS"))
        WARN("INDEX_SETUP f=%I64u cl=%#x arena=%#I64x records=%u\n", cl->dev->dbg_present_count + 1,
                cl->ckpt_serial, entry->res->xbox_va, records);
}

/* UPLOAD memory can be write-combined. Validate each snapshot in cached
 * memory, then stream it to the upload without reading the mapping back.
 * The caller keeps the copy disabled until all records have passed. */
static bool xs_upload_repeated_records(BYTE *dst, const BYTE *src, UINT count, const UINT32 pattern[4])
{
    UINT32 block[256][4];
    SIZE_T read;

    while (count)
    {
        UINT records = min(count, ARRAY_SIZE(block));
        UINT bytes = records * sizeof(block[0]);

        if (!ReadProcessMemory(GetCurrentProcess(), src, block, bytes, &read) || read != bytes)
            return false;
        /* Equal adjacent records and a matching first record prove the whole block. */
        if (memcmp(block[0], pattern, sizeof(block[0]))
                || memcmp(block, block + 1, bytes - sizeof(block[0])))
            return false;
        memcpy(dst, block, bytes);
        dst += bytes;
        src += bytes;
        count -= records;
    }
    return true;
}

static void xs_cl_publish_cull_records(struct xs_cmd_list *cl, bool pack)
{
    const struct xs_desc_heap *heap = cl->cmp_tbl_heap[0];
    const struct xs_desc_entry *lookup, *output;
    const UINT32 pattern[4] = {0, 1, 1, 0};
    UINT32 n = cl->cull_record_count, size = 16 * n, index = cl->cmp_tbl_idx[0];
    struct xs_resource *res;
    UINT64 off;
    BYTE *data;

    cl->cull_record_count = 0;
    if (!n || !cl->cur_cmp_rs || cl->cur_cmp_rs->blob_hash != cl->cur_pso->rs->blob_hash
            || cl->cmp_root_kind[0] != 1 || !heap || !heap->entries
            || (UINT64)index + (pack ? 2 : 5) >= heap->desc.NumDescriptors) return;
    lookup = heap->entries + index + (pack ? 1 : 0);
    output = heap->entries + index + (pack ? 2 : 5);
    res = output->res;
    if (!res || !res->cpu_ptr || res->host_res != cl->cull_target_buffer
            || lookup->kind != (pack ? XS_DESC_UAV : XS_DESC_SRV) || lookup->gpu_va != cl->cull_offsets_va
            || (!pack && lookup->size_bytes != n * 4) || output->kind != XS_DESC_UAV
            || output->buffer_records != size || output->gpu_va < res->xbox_va || (output->gpu_va & 15)
            || (cl->cmp_user_data[2] & 0x3ffffff) != 16) return;
    off = output->gpu_va - res->xbox_va;
    if (off > res->desc.Width || size > res->desc.Width - off) return;
    data = (BYTE *)cl->cull_upload + VKD3D_DEFERRED_COPY_HEADER_SIZE;
    if (!xs_upload_repeated_records(data, (BYTE *)res->cpu_ptr + off, n, pattern)) return;
    if (cl->cull_compute_copy)
    {
        UINT32 header[2];
        if ((off + size) / 4 > UINT_MAX) return;
        header[0] = off / 4;
        header[1] = size / 4;
        memcpy(cl->cull_upload, header, sizeof(header));
    }
    else
    {
        cl->cull_upload->dst = cl->cull_target_address + off;
        cl->cull_upload->size = size;
    }
    if (XS_GETENV("XS_CULL_JOB_TRACE"))
        WARN("CULL_PUBLISHED f=%I64u cl=%p n=%u va=%#I64x pack=%u compute=%u\n", cl->dev->dbg_present_count + 1,
                cl, n, output->gpu_va, pack, cl->cull_compute_copy);
}

/* Limited counter-publication experiment. Resolve the small prop's three indexed
 * arguments through the cull workgroup table and capture its guest initialization.
 * The adjacent 6-index record remains an independent control. */
static void xs_dump_publish_index_test(struct xs_cmd_list *cl, struct xs_resource *arena,
        const struct xs_desc_entry *table, UINT groups, UINT id)
{
    const UINT32 prefix[5] = {6, 0, 0, 0, 0}, last[5] = {48, 0, 0, 0, 0};
    UINT32 i, rows, offsets[2048], pos, written = 0, previous = UINT_MAX;
    UINT64 va, width = arena->desc.Width;
    UINT off;
    ID3D12Resource *upload;
    UINT32 *word;
    SIZE_T read;

    if (!groups || groups > ARRAY_SIZE(offsets) || !xs_buffer_srv_targets(table, arena, groups * sizeof(UINT32))
            || !arena->cpu_ptr
            || arena->host_va != ID3D12Resource_GetGPUVirtualAddress(arena->host_res)
            || table->gpu_va < arena->xbox_va || table->gpu_va - arena->xbox_va > width
            || groups * 4 > width - (table->gpu_va - arena->xbox_va)
            || !ReadProcessMemory(GetCurrentProcess(), (BYTE *)arena->cpu_ptr + (table->gpu_va - arena->xbox_va),
                    offsets, groups * 4, &read) || read != groups * 4) return;
    if (XS_GETENV("XS_DUMP_INDEX_ORIGIN"))
    {
        UINT32 hash = 2166136261u;
        for (i = 0; i < groups; ++i) hash = (hash ^ offsets[i]) * 16777619u;
        WARN("INDEX_CPU_GROUPS id=%u hash=%08x\n", id, hash);
        if (id <= 6)
        {
            void *stack[16] = {0};
            const BYTE *base = (const BYTE *)GetModuleHandleW(NULL);
            USHORT n = RtlCaptureStackBackTrace(0, ARRAY_SIZE(stack), stack, NULL);
            for (i = 0; i < n; ++i)
                if ((UINT_PTR)stack[i] - (UINT_PTR)base < 0xb06d000)
                    WARN("INDEX_JOB_CALLER id=%u depth=%u rva=%Ix\n", id, i, (UINT_PTR)stack[i] - (UINT_PTR)base);
        }
    }
    rows = 0;
    for (i = 0; i < groups; ++i)
    {
        UINT32 header[3], records[15], row = offsets[i];

        if (row == previous || (UINT64)row + 40 > width || row % 4) continue;
        previous = row;
        if (!ReadProcessMemory(GetCurrentProcess(), (BYTE *)arena->cpu_ptr + row + 28, header, sizeof(header),
                &read) || read != sizeof(header) || (header[1] != 3 && header[1] != 6)
                || header[0] == UINT_MAX || (UINT64)header[2] + sizeof(records) > width
                || (header[2] & 3)) continue;
        pos = header[2];
        if (!ReadProcessMemory(GetCurrentProcess(), (BYTE *)arena->cpu_ptr + pos, records, sizeof(records), &read)
                || read != sizeof(records) || memcmp(records + 5, prefix, sizeof(prefix))
                || memcmp(records + 10, last, sizeof(last))) continue;
        offsets[rows++] = pos + 44;
    }
    if (rows && (word = xs_cmd_alloc_indirect_upload(cl->alloc, 4, 0, &va, &upload, &off)))
    {
        *word = 0;
        if (XS_GETENV("XS_DUMP_INDEX_RESET_PROOF"))
        {
            for (i = 0; i < rows; ++i)
                xs_eiprobe_span(cl, arena, arena->xbox_va + offsets[i] - 24, 40, id, 85);
            xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
        }
        for (i = 0; i < rows; ++i)
        {
            ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, arena->host_res, offsets[i], upload, off, 4);
            ++written;
        }
        xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
    }
    WARN("INDEX_RESET_TEST id=%u groups=%u writes=%u\n", id, groups, written);
}

static void xs_dump_index_counts_before_cull(struct xs_cmd_list *cl, UINT groups)
{
    static LONG64 last_frame;
    const UINT32 tag = xs_blob_tag(&cl->cur_pso->cs);
    struct xs_desc_heap *heap = cl->cmp_tbl_heap[0];
    UINT64 slot = (UINT64)cl->dbg_cmp_tbl_idx[0] + 185;
    LONG64 frame = cl->dev->dbg_present_count + 1, seen;
    struct xs_resource *arena;
    UINT i;
    static const UINT64 starts[] = {0x86400000, 0x87600000, 0x86500000, 0x87700000};

    if ((!cl->cur_pso->indexed_cull && tag != 0xc0f4a23c && tag != 0x6ac03a0d && tag != 0x9b0f7621)
            || cl->cmp_root_kind[0] != 1 || !heap || slot >= heap->desc.NumDescriptors
            || !heap->entries || heap->entries[slot].kind != XS_DESC_UAV
            || !(arena = heap->entries[slot].res) || arena->xbox_va != 0x80b00000
            || !xs_eiprobe_enabled() || !xs_enhanced_barrier_ready() || !xs_vkd3d_full_barrier)
        return;
    if (XS_GETENV("XS_DUMP_INDEX_GROUPS") && cl->cmp_root_kind[1] == 1 && cl->cmp_tbl_heap[1]
            && cl->cmp_tbl_heap[1]->entries && cl->dbg_cmp_tbl_idx[1] < cl->cmp_tbl_heap[1]->desc.NumDescriptors)
    {
        static LONG serial;
        const struct xs_desc_entry *entry = cl->cmp_tbl_heap[1]->entries + cl->dbg_cmp_tbl_idx[1];
        UINT id = InterlockedIncrement(&serial);

        WARN("INDEX_GROUPS f=%I64d id=%u sh=%08x cl=%#x groups=%u ud2=%u t1=%u kind=%u va=%#I64x bytes=%u parent=%#I64x\n",
                frame, id, tag, cl->ckpt_serial, groups, cl->cmp_user_data[2], cl->dbg_cmp_tbl_idx[1],
                entry->kind, entry->gpu_va, entry->size_bytes, entry->res ? entry->res->xbox_va : 0);
        if (groups && groups <= (1u << 18) && xs_buffer_srv_targets(entry, arena, groups * sizeof(UINT32)))
        {
            xs_cl_close_compute_batch(cl);
            xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
            xs_eiprobe_span(cl, arena, entry->gpu_va, groups * 4, id, 84);
            xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
            if (XS_GETENV("XS_DUMP_INDEX_RESET_TEST"))
                xs_dump_publish_index_test(cl, arena, entry, groups, id);
        }
    }
    if (XS_GETENV("XS_DUMP_INDEX_SETUP_PRE")) return;
    seen = InterlockedCompareExchange64(&last_frame, 0, 0);
    if (frame <= seen || InterlockedCompareExchange64(&last_frame, frame, seen) != seen) return;
    xs_cl_close_compute_batch(cl);
    xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
    for (i = 0; i < ARRAY_SIZE(starts); ++i)
        xs_eiprobe_span(cl, arena, starts[i], 1u << 20, frame, 80 + i);
    xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
    WARN("INDEX_PRE f=%I64d sh=%08x cl=%p type=%u table=%u arena=%#I64x\n",
            frame, tag, cl, cl->m_Type, cl->dbg_cmp_tbl_idx[0], arena->xbox_va);
}

static void xs_cl_ExecuteIndirect_i(struct xs_cmd_list *cl, struct xs_cmd_sig *sig, UINT max_cnt,
        struct xs_resource *arg, UINT64 aoff, struct xs_resource *cnt, UINT64 coff)
{
    UINT clamp_kind = 99u, min_stride = 0;
    UINT32 stride;
    xs_cl_close_compute_batch(cl);
    if (cl->cur_pso && (xs_pso_left_out(cl->cur_pso)
            || (sig && sig->desc.NumArgumentDescs == 1
                && (sig->first_arg_type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH || sig->first_arg_type == 105u)
                && xs_cl_skip_sky_miss(cl))))
    {
        if (cl->dev) InterlockedIncrement(&cl->dev->frame_left_out);
        return;
    }

    if (sig && sig->first_arg_type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH && cl->dev
            && (!cl->dev->in_3d_world || cl->dev->precompile_gate_waiters))
        xs_device_enter_3d_world(cl->dev, 1);
    if (xs_cut_q2_op(cl, true, sig ? sig->first_arg_type : 99u)) return;
    dbg_record_op(cl, 'E', max_cnt, sig ? sig->desc.ByteStride : 0, cnt ? 1 : 0);
    if (cl->dev && cl->dev->in_3d_world && arg)
    {
        static LONG s_ei_log = 0;
        LONG log_index;

        if (ReadNoFence(&s_ei_log) < 30 && (log_index = InterlockedIncrement(&s_ei_log)) <= 30)
        {
            UINT64 l_off = 0;
            struct xs_resource *alias = arg->xbox_va ? xs_va_lookup(cl->dev, arg->xbox_va + aoff, &l_off) : NULL;
            WARN("EI_ARG #%ld q=%u kind=%u max=%u str=%u arg=%p(va=%#I64x w=%I64u fl=%#x pl=%u) aoff=%#I64x cnt=%p alias=%p(same=%u loff=%#I64x)\n",
                    (long)log_index, (UINT)cl->m_Type, sig ? sig->first_arg_type : 99u, max_cnt,
                    sig ? sig->desc.ByteStride : 0u, arg, arg->xbox_va, arg->desc.Width,
                    (UINT)arg->desc.Flags, arg->is_placed_x ? 1u : 0u, aoff, cnt,
                    alias, (alias == arg) ? 1u : 0u, l_off);
        }
    }
    if (cl->dev && (cl->dev->dump_collect || cl->dev->capture_present) && arg && sig)
    {
        /* XS_DUMP_TARGETS: which record of which buffer each indirect execution of the frame reads, and with what */
        static LONG s_logs;
        const struct xs_pso *p = cl->cur_pso;
        xs_dump_note_target(cl->dev, arg, 'A', false);
        if (cl->dev->capture_present || InterlockedIncrement(&s_logs) <= 20000)
            WARN("DUMP_EI f=%I64u kind=%u arg=%#I64x+%#I64x max=%u stride=%u cnt=%#I64x+%#I64x sh=%08x/%08x\n",
                    cl->dev->dbg_present_count + 1, sig->first_arg_type, arg->xbox_va, aoff, max_cnt, sig->desc.ByteStride,
                    cnt ? cnt->xbox_va : 0ull, coff,
                    p ? xs_blob_tag(p->is_compute ? &p->cs : p->is_mesh ? &p->ms : &p->vs) : 0u, p ? xs_blob_tag(&p->ps) : 0u);
    }
    if (sig && sig->desc.NumArgumentDescs == 1
            && sig->first_arg_type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED && !cl->host_ib_set)
    {
        static LONG dropped;
        LONG n = InterlockedIncrement(&dropped);
        if (!(n & (n - 1)))
            WARN("Skipped indirect indexed draw #%ld with no bound index buffer, vs=%08x ps=%08x\n",
                    n, cl->cur_pso ? xs_blob_tag(&cl->cur_pso->vs) : 0,
                    cl->cur_pso ? xs_blob_tag(&cl->cur_pso->ps) : 0);
        return;
    }
    if (sig && sig->host_sig && sig->dispatches_compute && max_cnt && arg && arg->host_res
            && cl->cur_pso && cl->cur_pso->is_compute && cl->dev->capture_used_compute)
        xs_capture_used_compute(cl->cur_pso);
    if (!ensure_host_pso_bound(cl) || !sig || !sig->host_sig || !arg || !arg->host_res)
        return;
    xs_cl_sync_bound_tables(cl, sig->dispatches_compute);
    if (sig->dispatches_compute && cl->dev->dump_collect) xs_dump_ei_arena(cl);

    stride = sig->desc.ByteStride;
    if (!max_cnt || !stride || (stride & 3) || (aoff & 3) || aoff >= arg->desc.Width)
        return;
    if (cnt && (!cnt->host_res || (coff & 3) || coff > cnt->desc.Width || cnt->desc.Width - coff < 4))
        return;
    if (sig->desc.NumArgumentDescs == 1)
    {
        switch (sig->first_arg_type)
        {
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:          clamp_kind = 0u; min_stride = 16u; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:  clamp_kind = 1u; min_stride = 20u; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
            case 105u:                                       clamp_kind = 2u; min_stride = 12u; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: clamp_kind = 3u; min_stride = 12u; break;
            default: break;
        }
    }

    if (min_stride)
    {
        UINT64 remaining = arg->desc.Width - aoff;
        UINT64 records;
        if (stride < min_stride || remaining < min_stride) return;
        records = 1 + (remaining - min_stride) / stride;
        if (max_cnt > records) max_cnt = records;
    }
    if (max_cnt == 1 && !cnt && xs_eiprobe_enabled()) xs_eiprobe_note(cl, arg, aoff, sig->first_arg_type);
    if (cl->cur_pso->cull_batch && cl->cull_record_count && clamp_kind == 2 && max_cnt == 1 && !cnt)
        xs_cl_publish_cull_records(cl, false);

    {
        static int s_indirect_clamp = -1;
        bool domain = clamp_kind == 3u && cl->cur_pso->domain_mesh_1d;

        if (s_indirect_clamp < 0)
        {
            const char *e = XS_GETENV("XS_INDIRECT_CLAMP");
            if (e && e[0] == '1' && !e[1]) s_indirect_clamp = 1;
            else if (e && e[0] == '2' && !e[1]) s_indirect_clamp = 2;
            else s_indirect_clamp = 0;
        }
        if (!s_indirect_clamp && !domain && clamp_kind == 3u && max_cnt == 1 && !cnt && cl->dev->mesh_merge_direct
                && xs_cl_can_merge_mesh(cl) && cl->cur_gfx_rs->mesh_merge.addresses
                && !cl->cur_pso->dump_indirect_record && !xs_eiprobe_enabled())
        {
            ID3D12PipelineState *pipeline = ReadPointerAcquire((void *const volatile *)&cl->cur_pso->mesh_merge_pso);

            if (pipeline && xs_cl_emit_mesh_merge(cl, pipeline, NULL, arg, 0, aoff)) return;
        }
        if ((s_indirect_clamp || domain) && !cl->cur_pso->dump_indirect_record
                && (s_indirect_clamp == 1 ? clamp_kind <= 3u : clamp_kind == 3u)
                && cl->m_Type != D3D12_COMMAND_LIST_TYPE_COPY && (UINT)cl->m_Type < 4u
                && xs_device_ensure_indirect_clamp(cl->dev))
        {
        struct xs_indirect_job_table *table = NULL;
        struct xs_indirect_source secondary = {0};
        ID3D12PipelineState *mesh_merge_pso = NULL, *mesh_merge_texel_pso = NULL;
        static int window = -1;
        UINT eff_max = max_cnt;
        UINT64 cap_max = (16ull * 1024 * 1024) / stride;
        UINT64 need_bytes, aligned_need;
        UINT64 table_va = 0, batch_base = 0;
        UINT32 clamp_stride = stride, win_spacing = 0;
        UINT32 initializer_stride = 0, initializer_slot = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE initializer_table;
        bool initializer = clamp_kind == 2u && max_cnt == 1 && !cnt
                && xs_cl_get_indirect_initializer(cl, &initializer_stride, &initializer_slot, &initializer_table);
        bool regular_window = false, mesh_merge;

        /* A tessellation producer can write the next record between two
         * executes. Convert exactly the requested span at execution time,
         * without consuming or publishing a speculative scratch window. */
        if (initializer || domain) cl->eiw_res = NULL;
        if (!domain && clamp_kind == 3u && max_cnt == 1 && !cnt && xs_cl_can_merge_mesh(cl))
        {
            mesh_merge_pso = ReadPointerAcquire((void *const volatile *)&cl->cur_pso->mesh_merge_pso);
            if (cl->cur_pso->rs->mesh_merge_texel.host_rs)
                mesh_merge_texel_pso = ReadPointerAcquire((void *const volatile *)&cl->cur_pso->mesh_merge_texel_pso);
        }
        mesh_merge = mesh_merge_pso || mesh_merge_texel_pso;

        if (window < 0)
        {
            const char *e = XS_GETENV("XS_EI_WINDOW");
            window = !e || strcmp(e, "0");
        }
        if (!domain && !initializer && !mesh_merge && window && max_cnt == 1 && !cnt)
        {
            UINT32 observed_spacing = 0;

            /* Learn the spacing of a run of single-record executes on one buffer. */
            if (cl->eil_res == arg && aoff > cl->eil_aoff)
            {
                UINT64 d = aoff - cl->eil_aoff;

                if (d >= min_stride && d >= stride && !(d & 3) && d <= 4096)
                {
                    if (cl->dev->indirect_batch_pso)
                    {
                        observed_spacing = (UINT32)d;
                        regular_window = !cl->indirect_observed_spacing
                                || cl->indirect_observed_spacing == observed_spacing;
                    }
                    arg->ei_spacing = (UINT32)d;
                }
            }
            if (cl->dev->indirect_batch_pso)
                cl->indirect_observed_spacing = observed_spacing;
            cl->eil_res = arg;
            cl->eil_aoff = aoff;
            if (cl->eiw_res == arg && cl->eiw_kind == clamp_kind && cl->eiw_stride == stride
                    && aoff >= cl->eiw_base && aoff < cl->eiw_end && !((aoff - cl->eiw_base) % cl->eiw_spacing)
                    && cl->indirect_scratch_state == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)
            {
                xs_cl_close_indirect_batch(cl);
                InterlockedIncrement(&cl->dev->ei_windowed);
                if (clamp_kind == 2u)
                    xs_cl_prepare_compute_roots(cl);
                else
                    xs_cl_prepare_graphics_roots(cl);
                ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, sig->host_sig, 1,
                        cl->indirect_scratch, cl->eiw_dst + (aoff - cl->eiw_base), NULL, 0);
                return;
            }
        }

        /* A domain conversion must retain y and z for mixed and 3D
         * records. Use the ordinary counted kernel, not the job kernel
         * which forces a 1D mesh dispatch. Only append exact consecutive
         * records at the scratch stride. Closing the batch publishes the
         * count before execution, so no speculative records are read. */
        if (domain && max_cnt == 1 && !cnt && !cl->cur_pso->ps.size && !cl->cur_pso->as.size
                && cl->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT && cl->alloc && !cl->indirect_predicated
                && cl->dev->indirect_clamp_compute_only && !cl->dev->dump_collect
                && !cl->dbg_bc_buf && !cl->dbg_ts_heap && xs_domain_batch_enabled()
                && !xs_checkpoints_path() && xs_cl_indirect_read_only(cl)
                && !(cl->dev->capture_present && (XS_GETENV("XS_CAPTURE_WATCH") || xs_pass_selected(cl->cur_pso))))
        {
            /* Reserve one workgroup. Each original draw still executes
             * separately with its own graphics state and argument offset. */
            const UINT capacity = 64;

            if (cl->ei_batch.table && cl->ei_batch.kind == XS_INDIRECT_DOMAIN_MESH
                    && cl->ei_batch.jobs < capacity && cl->ei_batch.source.resource == arg
                    && cl->ei_batch.source.host == arg->host_res && aoff >= cl->ei_batch.source.base
                    && aoff - cl->ei_batch.source.base == XS_INDIRECT_BATCH_STRIDE * cl->ei_batch.jobs
                    && cl->indirect_scratch_state == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)
            {
                UINT64 offset = cl->ei_batch.scratch_offset + XS_INDIRECT_BATCH_STRIDE * cl->ei_batch.jobs++;

                InterlockedIncrement(&cl->dev->ei_windowed);
                xs_cl_prepare_graphics_roots(cl);
                if (!ensure_host_pso_bound(cl)) return;
                ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, sig->host_sig, 1,
                        cl->indirect_scratch, offset, NULL, 0);
                return;
            }
            if (xs_cl_ensure_indirect_scratch(cl, capacity * XS_INDIRECT_BATCH_STRIDE)
                    && (table = xs_cmd_alloc_indirect_table(cl->alloc, &table_va)))
            {
                batch_base = aoff;
                eff_max = cap_max = capacity;
                clamp_stride = XS_INDIRECT_BATCH_STRIDE;
            }
        }
        if (!domain && cl->dev->indirect_batch_pso && max_cnt == 1 && !cnt && clamp_kind != 2u
                && (!regular_window || cl->ei_batch.table)
                && cl->m_Type == D3D12_COMMAND_LIST_TYPE_DIRECT && cl->alloc && !cl->indirect_predicated
                && !cl->dbg_bc_buf && !cl->dbg_ts_heap && !cl->dev->dump_collect && xs_cl_indirect_read_only(cl))
        {
            UINT64 source_size = cl->dev->indirect_batch_source_size;
            bool record_fits, use_secondary;

            batch_base = aoff & ~(source_size - 1);
            record_fits = aoff - batch_base <= source_size - min_stride;
            if (record_fits && cl->dev->indirect_two_source_pso) xs_cl_remember_indirect_source(cl, arg, batch_base);
            use_secondary = xs_indirect_source_matches(&cl->indirect_batch_secondary, arg, batch_base);
            if (record_fits && cl->ei_batch.table && cl->ei_batch.kind == clamp_kind
                    && (use_secondary || xs_indirect_source_matches(&cl->ei_batch.source, arg, batch_base))
                    && cl->ei_batch.jobs < XS_INDIRECT_BATCH_RECORDS
                    && cl->indirect_scratch_state == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)
            {
                UINT slot = cl->ei_batch.jobs++;
                UINT64 offset = cl->ei_batch.scratch_offset + XS_INDIRECT_BATCH_STRIDE * slot;

                /* The earlier clamp reads this allocator-owned table on execution. */
                cl->ei_batch.table->offsets[slot] = (aoff - batch_base) / sizeof(UINT32)
                        | (use_secondary ? XS_INDIRECT_JOB_SECOND_SOURCE : 0);
                if (mesh_merge && xs_cl_emit_mesh_merge(cl, mesh_merge_pso, mesh_merge_texel_pso, NULL, slot, offset)) return;
                xs_cl_prepare_graphics_roots(cl);
                if (!ensure_host_pso_bound(cl)) return;
                ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, sig->host_sig, 1,
                        cl->indirect_scratch, offset, NULL, 0);
                return;
            }

            /* Prefer the stride window when opening new work. A record that
             * fits in an open job table needs no new clamp dispatch. */
            if (!regular_window && record_fits
                    && xs_cl_ensure_indirect_scratch(cl, XS_INDIRECT_BATCH_RECORDS * XS_INDIRECT_BATCH_STRIDE)
                    && (table = xs_cmd_alloc_indirect_table(cl->alloc, &table_va)))
            {
                table->offsets[0] = (aoff - batch_base) / sizeof(UINT32);
                eff_max = cap_max = XS_INDIRECT_BATCH_RECORDS;
                clamp_stride = XS_INDIRECT_BATCH_STRIDE;
                cl->eiw_res = NULL;
                if (xs_indirect_source_matches(&cl->indirect_recent_sources[0], arg, batch_base))
                    secondary = cl->indirect_recent_sources[1];
                if (secondary.resource && secondary.host != secondary.resource->host_res)
                    secondary = (struct xs_indirect_source){0};
            }
        }
        xs_cl_close_indirect_batch(cl);
        xs_cl_close_mesh_merge(cl);
        if (!domain && !initializer && !table && window && max_cnt == 1 && !cnt)
        {
            /* Open a window here: up to 64 KiB of records at the learned spacing */
            if (arg->ei_spacing >= stride && arg->ei_spacing >= min_stride && !(arg->ei_spacing & 3))
            {
                UINT64 sp = arg->ei_spacing, k = 1 + (arg->desc.Width - aoff - min_stride) / sp;
                if (k > 65536 / sp) k = 65536 / sp;
                if (k >= 2)
                {
                    win_spacing = (UINT32)sp;
                    clamp_stride = (UINT32)sp;
                    eff_max = (UINT)k;
                    cap_max = k;
                }
            }
        }
        InterlockedIncrement(&cl->dev->ei_clamped[clamp_kind]);
        if ((UINT64)eff_max > cap_max) eff_max = (UINT)cap_max;
        need_bytes = (UINT64)eff_max * clamp_stride;
        aligned_need = (need_bytes + 15ull) & ~15ull;

        if (eff_max > 0 && xs_cl_ensure_indirect_scratch(cl, aligned_need))
        {
            D3D12_GPU_VIRTUAL_ADDRESS arg_va = arg->host_va ? arg->host_va : ID3D12Resource_GetGPUVirtualAddress(arg->host_res);
            D3D12_GPU_VIRTUAL_ADDRESS cnt_va = table ? table_va : (cnt && cnt->host_res)
                    ? (cnt->host_va ? cnt->host_va : ID3D12Resource_GetGPUVirtualAddress(cnt->host_res)) : 0;
            UINT64 dst_off, src_base, dst_base, cnt_base;
            UINT32 pc[8];
            D3D12_RESOURCE_BARRIER pre_b[4], post_b;
            UINT pre_n = 0;
            bool try_merge = mesh_merge && table;

            if (arg_va)
            {
                static int ei_opt = -1;
                bool use_ei_opt, wrapped = false;
                if (ei_opt < 0)
                {
                    const char *e = XS_GETENV("XS_EI_OPT");
                    ei_opt = !(e && e[0] == '0' && !e[1]);
                }
                use_ei_opt = ei_opt && xs_enhanced_barrier_ready();

                if (cl->indirect_scratch_used + aligned_need > cl->indirect_scratch_size)
                {
                    cl->indirect_scratch_used = 0;
                    cl->eiw_res = NULL; /* its records get overwritten */
                    wrapped = true;
                }
                dst_off = cl->indirect_scratch_used;
                cl->indirect_scratch_used += aligned_need;

                if (use_ei_opt)
                {
                    /* Title barriers for EXECUTE_INDIRECT / INDIRECT_ARGUMENT are widened to
                     * include COMPUTE_SHADER + SHADER_READ, so prior writes to indirect arg/count
                     * buffers are already visible to the clamp shader. Only order scratch reuse
                     * when the monotonic scratch ring wraps back to offset 0. */
                    if (wrapped)
                        xs_vkd3d_enhanced_barrier((ID3D12GraphicsCommandList *)cl->host_cl,
                                VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY, 0x80u /* COMPUTE_SHADING */,
                                0x80000000u /* NO_ACCESS (execution barrier only) */, 0x80000000u,
                                0, NULL);
                    cl->indirect_scratch_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                }
                else
                {
                    /* Legacy fallback (XS_EI_OPT=0) */
                    memset(pre_b, 0, sizeof(pre_b));
                    if (arg->is_placed_x || (cnt && cnt->is_placed_x)
                            || (secondary.resource && secondary.resource->is_placed_x))
                    {
                        pre_b[pre_n].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        pre_b[pre_n].UAV.pResource = NULL;
                        ++pre_n;
                    }
                    else
                    {
                        if (arg->host_res && (arg->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                        {
                            pre_b[pre_n].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            pre_b[pre_n].UAV.pResource = arg->host_res;
                            ++pre_n;
                        }
                        if (cnt && cnt->host_res && cnt->host_res != arg->host_res
                                && (cnt->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                        {
                            pre_b[pre_n].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            pre_b[pre_n].UAV.pResource = cnt->host_res;
                            ++pre_n;
                        }
                        if (secondary.host && secondary.resource
                                && secondary.host != arg->host_res && (!cnt || secondary.host != cnt->host_res)
                                && (secondary.resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                        {
                            pre_b[pre_n].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            pre_b[pre_n].UAV.pResource = secondary.host;
                            ++pre_n;
                        }
                    }
                    if (cl->indirect_scratch_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                    {
                        pre_b[pre_n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        pre_b[pre_n].Transition.pResource = cl->indirect_scratch;
                        pre_b[pre_n].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        pre_b[pre_n].Transition.StateBefore = cl->indirect_scratch_state;
                        pre_b[pre_n].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        ++pre_n;
                    }
                    if (pre_n)
                        ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, pre_n, pre_b);
                    cl->indirect_scratch_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                }

                src_base = table && !domain ? batch_base : aoff & ~255ull;
                dst_base = dst_off & ~255ull;
                cnt_base = cnt && cnt_va ? (coff & ~255ull) : 0;

                pc[0] = domain ? XS_INDIRECT_DOMAIN_MESH : clamp_kind;
                pc[1] = clamp_stride / 4u;
                pc[2] = eff_max;
                pc[3] = (UINT32)((aoff - src_base) / 4u);
                pc[4] = (UINT32)((dst_off - dst_base) / 4u);
                pc[5] = cnt_va ? 1u : 0u;
                pc[6] = cnt && cnt_va ? (UINT32)((coff - cnt_base) / 4u) : 0u;
                {
                    static UINT32 mesh_lim;
                    if (!mesh_lim) { const char *e = XS_GETENV("XS_MESH_EI_MAX"); mesh_lim = (e && *e) ? (UINT32)strtoul(e, NULL, 0) : 65535u; }
                    pc[7] = mesh_lim; /* DISPATCH_MESH: records with X above this are dropped */
                }

                if (initializer)
                {
                    UINT32 constants[] = {pc[3], pc[4], initializer_stride, initializer_slot};

                    ID3D12GraphicsCommandList6_SetComputeRootSignature(cl->host_cl, cl->dev->indirect_initializer_rs);
                    ID3D12GraphicsCommandList6_SetPipelineState(cl->host_cl, cl->dev->indirect_initializer_pso);
                    ID3D12GraphicsCommandList6_SetComputeRoot32BitConstants(cl->host_cl, 0,
                            ARRAY_SIZE(constants), constants, 0);
                    ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(cl->host_cl, 1, arg_va + src_base);
                    ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(cl->host_cl, 2,
                            cl->indirect_scratch_va + dst_base);
                    xs_cl_set_host_table(cl, TRUE, 3, initializer_table, initializer_slot);
                    ID3D12GraphicsCommandList6_Dispatch(cl->host_cl, 1, 1, 1);
                    /* The helper can also write through the guest UAV. Keep
                     * those writes ordered with the following shader work. */
                    if (!xs_cl_sync_compute(cl))
                    {
                        D3D12_RESOURCE_BARRIER uav = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV};
                        ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &uav);
                    }
                    TRACE("Recorded bounded indirect initializer for guest slot %u, stride %u.\n",
                            initializer_slot, initializer_stride);
                }
                else
                {
                    ID3D12GraphicsCommandList6_SetComputeRootSignature(cl->host_cl,
                            secondary.resource ? cl->dev->indirect_two_source_rs : cl->dev->indirect_clamp_rs);
                    ID3D12GraphicsCommandList6_SetPipelineState(cl->host_cl,
                            secondary.resource ? cl->dev->indirect_two_source_pso
                                    : table && !domain ? cl->dev->indirect_batch_pso : cl->dev->indirect_clamp_pso);
                    ID3D12GraphicsCommandList6_SetComputeRoot32BitConstants(cl->host_cl, 0, 8, pc, 0);
                    ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(cl->host_cl, 1, arg_va + src_base);
                    ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(cl->host_cl, 2,
                            cl->indirect_scratch_va + dst_base);
                    ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(cl->host_cl, 3,
                            cnt_va ? (cnt_va + cnt_base) : 0);
                    if (secondary.resource)
                    {
                        UINT64 va = secondary.resource->host_va ? secondary.resource->host_va
                                : ID3D12Resource_GetGPUVirtualAddress(secondary.host);

                        ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(cl->host_cl, 4, va + secondary.base);
                    }
                    ID3D12GraphicsCommandList6_Dispatch(cl->host_cl, (eff_max + 63u) / 64u, 1u, 1u);
                }

                if (use_ei_opt)
                {
                    if (xs_diag_gpu_enabled() && cl->dev && cl->dev->dbg_present_count >= 1850 && cl->dev->dbg_present_count <= 1950)
                        InterlockedIncrement(&g_bar_diag[6]);
                    xs_vkd3d_enhanced_barrier((ID3D12GraphicsCommandList *)cl->host_cl,
                            0x80u /* COMPUTE_SHADING */, VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY,
                            0x10u /* UNORDERED_ACCESS */, 0x200u /* INDIRECT_ARGUMENT */,
                            0, NULL);
                    cl->indirect_scratch_state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
                }
                else
                {
                    memset(&post_b, 0, sizeof(post_b));
                    post_b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    post_b.Transition.pResource = cl->indirect_scratch;
                    post_b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    post_b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    post_b.Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
                    ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &post_b);
                    cl->indirect_scratch_state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
                }

                if (cl->cur_cmp_rs && cl->cur_cmp_rs->host_rs)
                    ID3D12GraphicsCommandList6_SetComputeRootSignature(cl->host_cl, cl->cur_cmp_rs->host_rs);
                if (cl->cur_gfx_rs)
                {
                    /* The private clamp leaves graphics descriptors alone.
                     * Restore only explicit constants here. vkd3d re-pushes
                     * table offsets before the draw on the existing sets. */
                    if (!try_merge && clamp_kind != 2u && cl->dev->indirect_clamp_compute_only && !cl->gfx_roots_clobbered)
                        xs_cl_restore_graphics_constants(cl);
                    else cl->gfx_roots_clobbered = true;
                }
                if (cl->cur_cmp_rs) cl->cmp_roots_clobbered = true;
                if (clamp_kind == 2u)
                    xs_cl_prepare_compute_roots(cl);
                else if (!try_merge)
                    xs_cl_prepare_graphics_roots(cl);
                cl->bound_host_pso = NULL;
                if (!ensure_host_pso_bound(cl))
                    return;

                if (table)
                {
                    cl->ei_batch.table = table;
                    cl->ei_batch.jobs = 1;
                    cl->ei_batch.source = (struct xs_indirect_source){arg, arg->host_res, batch_base};
                    cl->indirect_batch_secondary = secondary;
                    cl->ei_batch.scratch_offset = dst_off;
                    cl->ei_batch.kind = pc[0];
                    eff_max = 1;
                    TRACE("Opened indirect job table for source %p at %#I64x.\n", arg, batch_base);
                    if (try_merge)
                    {
                        if (xs_cl_emit_mesh_merge(cl, mesh_merge_pso, mesh_merge_texel_pso, NULL, 0, dst_off)) return;
                        xs_cl_prepare_graphics_roots(cl);
                        if (!ensure_host_pso_bound(cl)) return;
                    }
                }
                else if (win_spacing)
                {
                    cl->eiw_res = arg;
                    cl->eiw_base = aoff;
                    cl->eiw_end = aoff + (UINT64)eff_max * win_spacing;
                    cl->eiw_dst = dst_off;
                    cl->eiw_spacing = win_spacing;
                    cl->eiw_kind = clamp_kind;
                    cl->eiw_stride = stride;
                    eff_max = 1;
                }
                if (domain)
                {
                    static LONG logged;
                    if (!InterlockedExchange(&logged, 1))
                        WARN("Converting tessellation mesh indirect records on GPU, stride %u count %u.\n",
                                stride, eff_max);
                }
                {
                    UINT32 event = cl->dev->capture_present ? xs_pass_begin(cl, domain ? "domain" : "indirect",
                            cl->indirect_scratch, dst_off, min((UINT64)stride * eff_max, 1ull << 20),
                            sig->first_arg_type, eff_max, stride) : 0;
                    ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, sig->host_sig, eff_max,
                            cl->indirect_scratch, dst_off, cnt ? cnt->host_res : NULL, coff);
                    if (event) xs_pass_end(cl, event);
                }
                if (cl->dbg_bc_buf && cl->dbg_op_count && cl->dbg_op_count <= 1024) /* XS_BREADCRUMB debug */
                {
                    D3D12_RESOURCE_BARRIER ub;
                    memset(&ub, 0, sizeof(ub));
                    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &ub);
                    ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, cl->dbg_bc_buf,
                            16 + (UINT64)(cl->dbg_op_count - 1) * 16, cl->indirect_scratch, dst_off, 12);
                }
                return;
            }
        }
        }
    }

    xs_cl_close_indirect_batch(cl);
    if (cl->cur_pso && cl->cur_pso->is_compute)
        xs_cl_prepare_compute_roots(cl);
    else
        xs_cl_prepare_graphics_roots(cl);
    /* A pending direct run suppressed the initial ordinary PSO bind. */
    if (cl->dev->mesh_merge_direct && !cl->bound_host_pso && !ensure_host_pso_bound(cl)) return;
    /* A white PS export multiplied by this factor puts the actual indirect record offset
     * in MRT 1. Preserve the title's blend constant for the next command. */
    if (cl->cur_pso->dump_indirect_record)
    {
        static const FLOAT ones[4] = {1,1,1,1};
        static LONG next_sample;
        static LONG next_color;
        UINT32 sample = 0;
        UINT32 color = 0;
        FLOAT factor[4];
        UINT i;
        const struct xs_desc_entry *table = NULL;
        if (cl->cur_pso->dump_record_albedo && cl->gfx_root_kind[1] == 1 && cl->gfx_tbl_heap[1]
                && cl->gfx_tbl_heap[1]->entries
                && (UINT64)cl->dbg_gfx_tbl_idx[1] + 6 < cl->gfx_tbl_heap[1]->desc.NumDescriptors)
            table = cl->gfx_tbl_heap[1]->entries + cl->dbg_gfx_tbl_idx[1];
        if (cl->dev->dump_collect && sig->first_arg_type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED
                && max_cnt == 1 && xs_eiprobe_enabled() && xs_enhanced_barrier_ready() && xs_vkd3d_full_barrier
                && (!XS_GETENV("XS_DUMP_INDEX_PRE") || (table && (table[6].buffer_records == 6 || table[6].buffer_records == 3)))
                && arg->host_va == ID3D12Resource_GetGPUVirtualAddress(arg->host_res))
        {
            sample = InterlockedIncrement(&next_sample);
            xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
            xs_eiprobe_span(cl, arg, arg->xbox_va + aoff, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), sample, 20);
            if (table)
            {
                const struct xs_desc_entry *instances = &table[6], *transforms = &table[3];
                UINT size = min(instances->size_bytes, 256);
                if (size) xs_eiprobe_span(cl, instances->res, instances->gpu_va, size, sample, 6);
                WARN("INDEX_INPUT sample=%u table=%u list=%#I64x/%u/%u/%u parent=%#I64x host=%p typed=%p:%I64u"
                        " transforms=%#I64x/%u/%u/%u parent=%#I64x host=%p typed=%p:%I64u\n",
                        sample, cl->dbg_gfx_tbl_idx[1], instances->gpu_va, instances->size_bytes,
                        instances->buffer_records, instances->elem_stride, instances->res ? instances->res->xbox_va : 0,
                        instances->res ? instances->res->host_res : NULL, instances->typed_view.resource,
                        instances->typed_view.first_element, transforms->gpu_va, transforms->size_bytes,
                        transforms->buffer_records, transforms->elem_stride, transforms->res ? transforms->res->xbox_va : 0,
                        transforms->res ? transforms->res->host_res : NULL, transforms->typed_view.resource,
                        transforms->typed_view.first_element);
            }
            xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
        }
        if (cl->cur_pso->dump_record_albedo)
        {
            color = ((UINT32)InterlockedIncrement(&next_color) % 65534u) + 1;
            factor[1] = factor[3] = 1.0f;
            for (i = 0; i < 2; ++i)
            {
                FLOAT srgb = ((color >> (8*i)) & 255u) / 255.0f;
                factor[2*i] = srgb <= 0.04045f ? srgb / 12.92f : powf((srgb + 0.055f) / 1.055f, 2.4f);
            }
        }
        else for (i = 0; i < 4; ++i) factor[i] = ((aoff >> (8*i)) & 255) / 255.0f;
        ID3D12GraphicsCommandList6_OMSetBlendFactor(cl->host_cl, factor);
        ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, sig->host_sig, max_cnt, arg->host_res, aoff,
                cnt ? cnt->host_res : NULL, coff);
        ID3D12GraphicsCommandList6_OMSetBlendFactor(cl->host_cl, cl->cur_blend_factor_set ? cl->cur_blend_factor : ones);
        if (cl->dev->dump_collect)
        {
            UINT32 cpu[5] = {0};
            SIZE_T read = 0;
            UINT bytes = min(min_stride, sizeof(cpu));
            if (arg->cpu_ptr && bytes && bytes <= arg->desc.Width - aoff)
                ReadProcessMemory(GetCurrentProcess(), (const BYTE *)arg->cpu_ptr + aoff, cpu, bytes, &read);
            WARN("PIX_RECORD f=%I64u arg=%#I64x+%#I64x sig=%u tbl=%u,%u ud=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x cpu=%Iu:%x,%x,%x,%x,%x sample=%u color=%u\n",
                    cl->dev->dbg_present_count + 1, arg->xbox_va, aoff, sig->first_arg_type,
                    cl->dbg_gfx_tbl_idx[0], cl->dbg_gfx_tbl_idx[1],
                    cl->gfx_user_data[0], cl->gfx_user_data[1], cl->gfx_user_data[2], cl->gfx_user_data[3],
                    cl->gfx_user_data[4], cl->gfx_user_data[5], cl->gfx_user_data[6], cl->gfx_user_data[7],
                    read, cpu[0], cpu[1], cpu[2], cpu[3], cpu[4], sample, color);
        }
        return;
    }
    if (cl->dev->dump_collect && sig->dispatches_compute && xs_blob_tag(&cl->cur_pso->cs) == 0xd30ece65
            && XS_GETENV("XS_DUMP_CULL_COUNTERS") && xs_eiprobe_enabled() && xs_enhanced_barrier_ready()
            && xs_vkd3d_full_barrier && cl->cmp_root_kind[0] == 1 && cl->cmp_tbl_heap[0])
    {
        static LONG sequence;
        const struct xs_desc_heap *heap = cl->cmp_tbl_heap[0];
        UINT64 table = cl->cmp_tbl_idx[0];
        if (table + 5 < heap->desc.NumDescriptors && heap->entries && max_cnt == 1 && !cnt)
        {
            const struct xs_desc_entry *e = heap->entries + table;
            UINT32 id = InterlockedIncrement(&sequence);
            xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
            xs_eiprobe_span(cl, arg, arg->xbox_va + aoff, 12, id, 9);
            xs_eiprobe_span(cl, e[0].res, e[0].gpu_va, e[0].size_bytes, id, 0);
            xs_eiprobe_span(cl, e[2].res, e[2].gpu_va, e[2].size_bytes, id, 2);
            xs_eiprobe_span(cl, e[5].res, e[5].gpu_va, e[5].buffer_records, id, 5);
            xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
            if (XS_GETENV("XS_CULL_PUBLISH_TEST") && e[5].res && e[5].res->cpu_ptr
                    && e[5].res->xbox_va <= e[5].gpu_va && e[5].buffer_records
                    && e[5].buffer_records <= 131072 && !(e[5].buffer_records & 15))
            {
                UINT64 off = e[5].gpu_va - e[5].res->xbox_va;
                UINT32 size = e[5].buffer_records, i, resets = 0;
                UINT32 *snapshot = malloc(size);
                SIZE_T read = 0;
                if (snapshot && off <= e[5].res->desc.Width && size <= e[5].res->desc.Width - off
                        && ReadProcessMemory(GetCurrentProcess(), (const BYTE *)e[5].res->cpu_ptr + off,
                                snapshot, size, &read) && read == size)
                {
                    for (i = 0; i < size / 4; i += 4)
                        if (!snapshot[i] && snapshot[i+1] == 1 && snapshot[i+2] == 1 && !snapshot[i+3]) ++resets;
                    if (resets == size / 16)
                    {
                        cl_sync_gpu_buf_write(cl, e[5].res, off, snapshot, size, false);
                        xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
                    }
                }
                WARN("CULL_PUBLISH f=%I64u id=%u va=%#I64x read=%Iu resets=%u/%u\n",
                        cl->dev->dbg_present_count + 1, id, e[5].gpu_va, read, resets, size/16);
                free(snapshot);
            }
            ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, sig->host_sig, max_cnt, arg->host_res, aoff, NULL, 0);
            xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
            xs_eiprobe_span(cl, e[5].res, e[5].gpu_va, e[5].buffer_records, id, 15);
            xs_vkd3d_full_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
            WARN("CULL_COUNTER f=%I64u id=%u table=%I64u ud=%x,%x,%x,%x\n",
                    cl->dev->dbg_present_count + 1, id, table, cl->cmp_user_data[0],
                    cl->cmp_user_data[1], cl->cmp_user_data[2], cl->cmp_user_data[3]);
            return;
        }
    }
    {
        UINT32 event = cl->dev->capture_present ? xs_pass_begin(cl, "indirect", arg->host_res, aoff,
                min((UINT64)stride * max_cnt, 1ull << 20), sig->first_arg_type, max_cnt, stride) : 0;
        ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, sig->host_sig, max_cnt, arg->host_res, aoff,
                cnt ? cnt->host_res : NULL, coff);
        if (event) xs_pass_end(cl, event);
    }
}

static void WINAPI xs_cl_ExecuteIndirect(struct xs_cmd_list *cl, struct xs_cmd_sig *sig, UINT max_cnt,
        struct xs_resource *arg, UINT64 aoff, struct xs_resource *cnt, UINT64 coff)
{
    LONG64 ft0 = xs_draw_timing_begin();
    cl->hud_indirects++;
    xs_drawsig_note(cl, 'E', max_cnt);
    xs_cl_ExecuteIndirect_i(cl, sig, max_cnt, arg, aoff, cnt, coff);
    if (!sig || sig->desc.NumArgumentDescs > 1)
        xs_cl_invalidate_gfx_root_args(cl);
    xs_ft_sample_end(XS_FT_DRAW, ft0);
}

static void WINAPI xs_cl_FlushPipelineX(struct xs_cmd_list *cl, UINT flush_flags, UINT64 va, UINT64 sz)
{
    xs_cl_cmd_mark(cl, "FlushPipelineX");
    if (cl && cl->host_cl)
        xs_cl_emit_full_barrier(cl);
}

/* ============================================================================
 * Xbox Extensions [62..106] & GraphicsCommandList1..8 [107..149]
 * ============================================================================ */

/* Diagnostic: report GPU-timeline memory writes that land in descriptor-heap memory (which our CPU-side
 * descriptor mirroring cannot see) or that target addresses no resource covers. */
static void xs_dbg_gpu_write_probe(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 size,
        const char *what, bool resolved)
{
    static LONG n_heap, n_unres;
    UINT32 i;
    for (i = 0; i < cl->dev->desc_heap_count; ++i)
    {
        const struct xs_desc_heap *h = cl->dev->desc_heaps[i];
        UINT64 b = (UINT64)(ULONG_PTR)h->shadow_cpu, e = b + (UINT64)h->desc.NumDescriptors * h->xbox_inc;
        if (h->shadow_cpu && va < e && va + size > b)
        {
            LONG n = InterlockedIncrement(&n_heap);
            if (n <= 20 || !(n & (n - 1)))
                ERR("GPU_DESC_WRITE #%ld %s va=%#I64x size=%I64u heap=%u type=%u slot=%I64u resolved=%u\n", (long)n, what,
                        va, size, h->heap_id, (UINT)h->desc.Type, (va - b) / (h->xbox_inc ? h->xbox_inc : 1), resolved);
            return;
        }
    }
    if (!resolved)
    {
        LONG n = InterlockedIncrement(&n_unres);
        if (n <= 20 || !(n & (n - 1)))
            ERR("GPU_WRITE_UNRESOLVED #%ld %s va=%#I64x size=%I64u\n", (long)n, what, va, size);
    }
}

/* XS_TRACE_MEMOPS=1 (debug): one line per GPU-timeline fill or memory copy (first 4000), with the resources the
 * addresses resolve to, to see what the record-time CPU side of these commands touches. */
static void xs_trace_memop(struct xs_cmd_list *cl, const char *what, UINT64 dst_va, UINT64 size,
        const struct xs_resource *dst_r, UINT64 src_va, const struct xs_resource *src_r)
{
    static int on = -1;
    static LONG n;
    if (on < 0) on = XS_GETENV("XS_TRACE_MEMOPS") ? 1 : 0;
    if (!on || InterlockedIncrement(&n) > 4000) return;
    WARN("MEMOP f=%I64u cl=%#x %s dst=%#I64x size=%I64u res=%#I64x+%I64u flags=%#x upload=%u shadow=%u raw=%u "
            "src=%#I64x src_res=%#I64x+%I64u src_flags=%#x\n", cl->dev->dbg_present_count, cl->ckpt_serial, what, dst_va,
            size, dst_r ? dst_r->xbox_va : 0, dst_r ? dst_r->desc.Width : 0, dst_r ? dst_r->desc.Flags : 0,
            dst_r && dst_r->mapped_upload_ptr, dst_r && dst_r->uav_buf_shadow, dst_r && dst_r->is_raw_placed, src_va,
            src_r ? src_r->xbox_va : 0, src_r ? src_r->desc.Width : 0, src_r ? src_r->desc.Flags : 0);
}

static void WINAPI xs_cl_CopyMemoryToMemoryX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst_va,
        D3D12_GPU_VIRTUAL_ADDRESS src_va, UINT64 size_bytes, UINT flags)
{
    static int s_no_rb = -1;
    UINT64 dst_off = 0, src_off = 0;
    struct xs_resource *dst_r, *src_r;
    bool resolved = false, async_cpu_queued = false;

    xs_cl_cmd_mark(cl, "CopyMemoryToMemoryX");
    dbg_bc_site(cl, 13);
    if (!dst_va || !src_va || !size_bytes) return;
    if (s_no_rb < 0) s_no_rb = XS_GETENV("XS_NO_READBACK") ? 1 : 0;

    dst_r = xs_va_lookup(cl->dev, dst_va, &dst_off);
    src_r = xs_va_lookup(cl->dev, src_va, &src_off);
    xs_trace_timeline_write(cl->dev, dst_va, size_bytes, dst_r, "CopyMemoryToMemoryX");
    xs_trace_memop(cl, "copy", dst_va, size_bytes, dst_r, src_va, src_r);

    if (cl->host_cl && dst_r && dst_r->host_res && src_r && src_r->host_res
            && dst_r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
            && src_r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
            && dst_off + size_bytes <= dst_r->desc.Width
            && src_off + size_bytes <= src_r->desc.Width)
    {
        xs_diag_copy_add(cl, 4, 1); xs_diag_copy_add(cl, 5, (LONG64)size_bytes);
        ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl,
                dst_r->host_res, dst_off, src_r->host_res, src_off, size_bytes);
        resolved = true;
    }

    if (!s_no_rb && cl->host_cl && src_r && src_r->host_res
            && src_r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
            && src_off + size_bytes <= src_r->desc.Width && size_bytes <= (1u << 20)
            && ((src_r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || !src_r->cpu_ptr || !dst_r))
    {
        UINT64 slot = 0;
        if (xs_rb_alloc_slot(cl->dev, size_bytes, 256ull, &slot))
        {
            struct xs_readback rec;
            ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, cl->dev->rb_buf, slot,
                    src_r->host_res, src_off, size_bytes);
            memset(&rec, 0, sizeof(rec));
            rec.title_va = dst_va;
            rec.rb_off = (UINT32)slot;
            rec.bytes = (UINT32)size_bytes;
            rec.kind = dst_r ? XS_RB_BUFFER_MERGE : XS_RB_RAW_VA;
            if (xs_cl_push_readback(cl, &rec))
            {
                resolved = true;
                async_cpu_queued = true;
            }
        }
    }
    else if (!s_no_rb && cl->host_cl && src_r && src_r->host_res
            && src_r->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
            && src_r->desc.MipLevels <= 1 && src_r->desc.DepthOrArraySize <= 1 && src_r->desc.SampleDesc.Count <= 1
            && __atomic_load_n(&src_r->gpu_written, __ATOMIC_ACQUIRE) && size_bytes <= (1u << 20))
    {
        DXGI_FORMAT copy_fmt = xs_concrete_copy_format(src_r->host_desc.Format ? src_r->host_desc.Format : src_r->desc.Format);
        UINT bpp = xs_copy_format_bytes(copy_fmt);
        UINT32 w = (UINT32)src_r->desc.Width, h = src_r->desc.Height;
        UINT32 row_pitch = (w * bpp + 255u) & ~255u;
        UINT64 slice_bytes = (UINT64)row_pitch * h, slot = 0;
        if (bpp && w && h && slice_bytes <= (2u << 20) && xs_rb_alloc_slot(cl->dev, slice_bytes, 512ull, &slot))
        {
            D3D12_RESOURCE_STATES st = xs_cl_get_tex_readback_state(cl, src_r) & 0x00ffffffu;
            D3D12_TEXTURE_COPY_LOCATION d, s;
            D3D12_RESOURCE_BARRIER b;
            struct xs_readback rec;
            if (cl->host_type == D3D12_COMMAND_LIST_TYPE_COPY)
                st = (st & (D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE))
                        ? st : D3D12_RESOURCE_STATE_COMMON;
            xs_cl_close_compute_batch(cl);
            xs_cl_close_mesh_merge(cl);
            xs_cl_flush_deferred_barriers(cl);
            if (st != D3D12_RESOURCE_STATE_COPY_SOURCE)
            {
                memset(&b, 0, sizeof(b));
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = src_r->host_res;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = st;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &b);
            }
            memset(&d, 0, sizeof(d));
            d.pResource = cl->dev->rb_buf;
            d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            d.PlacedFootprint.Offset = slot;
            d.PlacedFootprint.Footprint.Format = copy_fmt;
            d.PlacedFootprint.Footprint.Width = w;
            d.PlacedFootprint.Footprint.Height = h;
            d.PlacedFootprint.Footprint.Depth = 1;
            d.PlacedFootprint.Footprint.RowPitch = row_pitch;
            memset(&s, 0, sizeof(s));
            s.pResource = src_r->host_res;
            s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            s.SubresourceIndex = 0;
            ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &d, 0, 0, 0, &s, NULL);
            if (st != D3D12_RESOURCE_STATE_COPY_SOURCE)
            {
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                b.Transition.StateAfter = st;
                ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &b);
            }
            memset(&rec, 0, sizeof(rec));
            rec.title_va = dst_va;
            rec.res_cookie = (UINT64)(UINT_PTR)src_r;
            rec.rb_off = (UINT32)slot;
            rec.bytes = (UINT32)size_bytes;
            rec.row_pitch = row_pitch;
            rec.src_sub_off = (UINT32)src_off;
            rec.kind = XS_RB_TEX_TO_VA;
            if (xs_cl_push_readback(cl, &rec))
            {
                resolved = true;
                async_cpu_queued = true;
            }
        }
    }

    if (!async_cpu_queued)
    {
        const void *cpu_src = (src_r && src_r->cpu_ptr && src_off + size_bytes <= src_r->size_bytes)
                ? ((const BYTE *)src_r->cpu_ptr + src_off)
                : (!src_r && !IsBadReadPtr((const void *)(UINT_PTR)src_va, (SIZE_T)size_bytes)
                    ? (const void *)(UINT_PTR)src_va : NULL);
        if (cpu_src && dst_r && dst_r->cpu_ptr && dst_off + size_bytes <= dst_r->size_bytes)
        {
            bool sync_shadow = dst_r->uav_buf_shadow && dst_off + size_bytes <= dst_r->desc.Width;
            if (sync_shadow) EnterCriticalSection(&cl->dev->upload_lock);
            memcpy((BYTE *)dst_r->cpu_ptr + dst_off, cpu_src, (SIZE_T)size_bytes);
            if (sync_shadow)
            {
                xs_replace_uav_shadow(dst_r, dst_off, cpu_src, (SIZE_T)size_bytes);
                LeaveCriticalSection(&cl->dev->upload_lock);
            }
            if (!src_r && dst_r->host_res && dst_r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                    && dst_off + size_bytes <= dst_r->desc.Width)
                cl_sync_gpu_buf_write(cl, dst_r, dst_off, cpu_src, size_bytes, false);
            xs_resource_mark_cpu_dirty(dst_r);
            resolved = true;
        }
        else if (cpu_src && !dst_r && !IsBadWritePtr((void *)(UINT_PTR)dst_va, (SIZE_T)size_bytes))
        {
            memcpy((void *)(UINT_PTR)dst_va, cpu_src, (SIZE_T)size_bytes);
            resolved = true;
        }
    }
    xs_dbg_gpu_write_probe(cl, dst_va, size_bytes, "CopyMemoryToMemoryX", resolved || dst_r != NULL);
}

static void WINAPI xs_cl_FillMemoryWith32BitValueX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst_va,
        UINT64 size_bytes, UINT val, UINT flags)
{
    UINT64 off = 0, i;
    struct xs_resource *dst_r;
    xs_cl_cmd_mark(cl, "FillMemoryWith32BitValueX");
    xs_diag_copy_add(cl, 6, 1); xs_diag_copy_add(cl, 7, (LONG64)size_bytes);
    if (!dst_va || size_bytes < 4) return;
    dst_r = xs_va_lookup(cl->dev, dst_va, &off);
    xs_dbg_gpu_write_probe(cl, dst_va, size_bytes, "FillMemoryWith32BitValueX", dst_r != NULL);
    xs_trace_timeline_write(cl->dev, dst_va, size_bytes, dst_r, "FillMemoryWith32BitValueX");
    xs_trace_memop(cl, "fill32", dst_va, size_bytes, dst_r, val, NULL);
    if (dst_r && dst_r->cpu_ptr && off + size_bytes <= dst_r->size_bytes)
    {
        UINT32 *p = (UINT32 *)((BYTE *)dst_r->cpu_ptr + off);
        bool sync_shadow = !dst_r->mapped_upload_ptr && dst_r->uav_buf_shadow && off + size_bytes <= dst_r->desc.Width;
        if (sync_shadow) EnterCriticalSection(&cl->dev->upload_lock);
        for (i = 0; i < size_bytes / 4; ++i) p[i] = val;
        if (dst_r->mapped_upload_ptr && off + size_bytes <= dst_r->desc.Width)
            memcpy((BYTE *)dst_r->mapped_upload_ptr + off, p, (SIZE_T)size_bytes);
        else
        {
            if (sync_shadow)
            {
                xs_replace_uav_shadow(dst_r, off, p, (SIZE_T)size_bytes);
                LeaveCriticalSection(&cl->dev->upload_lock);
            }
            cl_sync_gpu_buf_write(cl, dst_r, off, p, size_bytes, false);
        }
        xs_resource_mark_cpu_dirty(dst_r);
    }
}

static void WINAPI xs_cl_FillMemoryWith64BitValueX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst_va,
        UINT64 size_bytes, UINT64 val, UINT flags)
{
    UINT64 off = 0, i;
    struct xs_resource *dst_r;
    xs_cl_cmd_mark(cl, "FillMemoryWith64BitValueX");
    if (!dst_va || size_bytes < 8) return;
    dst_r = xs_va_lookup(cl->dev, dst_va, &off);
    xs_dbg_gpu_write_probe(cl, dst_va, size_bytes, "FillMemoryWith64BitValueX", dst_r != NULL);
    xs_trace_timeline_write(cl->dev, dst_va, size_bytes, dst_r, "FillMemoryWith64BitValueX");
    xs_trace_memop(cl, "fill64", dst_va, size_bytes, dst_r, val, NULL);
    if (dst_r && dst_r->cpu_ptr && off + size_bytes <= dst_r->size_bytes)
    {
        UINT64 *p = (UINT64 *)((BYTE *)dst_r->cpu_ptr + off);
        bool sync_shadow = !dst_r->mapped_upload_ptr && dst_r->uav_buf_shadow && off + size_bytes <= dst_r->desc.Width;
        if (sync_shadow) EnterCriticalSection(&cl->dev->upload_lock);
        for (i = 0; i < size_bytes / 8; ++i) p[i] = val;
        if (dst_r->mapped_upload_ptr && off + size_bytes <= dst_r->desc.Width)
            memcpy((BYTE *)dst_r->mapped_upload_ptr + off, p, (SIZE_T)size_bytes);
        else
        {
            if (sync_shadow)
            {
                xs_replace_uav_shadow(dst_r, off, p, (SIZE_T)size_bytes);
                LeaveCriticalSection(&cl->dev->upload_lock);
            }
            cl_sync_gpu_buf_write(cl, dst_r, off, p, size_bytes, false);
        }
        xs_resource_mark_cpu_dirty(dst_r);
    }
}

static void WINAPI xs_cl_FillMemoryWith128BitValueX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst_va,
        UINT64 size_bytes, UINT val[4], UINT flags)
{
    UINT64 off = 0, i;
    struct xs_resource *dst_r;
    xs_cl_cmd_mark(cl, "FillMemoryWith128BitValueX");
    if (!dst_va || !val || size_bytes < 16) return;
    dst_r = xs_va_lookup(cl->dev, dst_va, &off);
    xs_dbg_gpu_write_probe(cl, dst_va, size_bytes, "FillMemoryWith128BitValueX", dst_r != NULL);
    xs_trace_timeline_write(cl->dev, dst_va, size_bytes, dst_r, "FillMemoryWith128BitValueX");
    xs_trace_memop(cl, "fill128", dst_va, size_bytes, dst_r, val[0], NULL);
    if (dst_r && dst_r->cpu_ptr && off + size_bytes <= dst_r->size_bytes)
    {
        UINT32 *p = (UINT32 *)((BYTE *)dst_r->cpu_ptr + off);
        bool sync_shadow = !dst_r->mapped_upload_ptr && dst_r->uav_buf_shadow && off + size_bytes <= dst_r->desc.Width;
        if (sync_shadow) EnterCriticalSection(&cl->dev->upload_lock);
        for (i = 0; i < size_bytes / 16; ++i)
        {
            p[i * 4 + 0] = val[0];
            p[i * 4 + 1] = val[1];
            p[i * 4 + 2] = val[2];
            p[i * 4 + 3] = val[3];
        }
        if (dst_r->mapped_upload_ptr && off + size_bytes <= dst_r->desc.Width)
            memcpy((BYTE *)dst_r->mapped_upload_ptr + off, p, (SIZE_T)size_bytes);
        else
        {
            if (sync_shadow)
            {
                xs_replace_uav_shadow(dst_r, off, p, (SIZE_T)size_bytes);
                LeaveCriticalSection(&cl->dev->upload_lock);
            }
            cl_sync_gpu_buf_write(cl, dst_r, off, p, size_bytes, false);
        }
        xs_resource_mark_cpu_dirty(dst_r);
    }
}

static void WINAPI xs_cl_OMSetDepthBoundsX(struct xs_cmd_list *cl, FLOAT min_z, FLOAT max_z)
{
    if (!cl->cur_depth_bounds_set || cl->cur_depth_bounds[0] != min_z || cl->cur_depth_bounds[1] != max_z)
        xs_cl_close_mesh_merge(cl);
    cl->cur_depth_bounds[0] = min_z;
    cl->cur_depth_bounds[1] = max_z;
    cl->cur_depth_bounds_set = true;
    if (cl->host_cl) ID3D12GraphicsCommandList6_OMSetDepthBounds(cl->host_cl, min_z, max_z);
}

static void WINAPI xs_cl_Write32BitValueBOPX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT val, UINT flush, UINT flags)
{
    xs_cl_cmd_mark(cl, "Write32BitValueBOPX");
    write_cpu_va_u32(cl, dst, val);
}

static void WINAPI xs_cl_Write64BitValueBOPX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT64 val, UINT flush, UINT flags)
{
    xs_cl_cmd_mark(cl, "Write64BitValueBOPX");
    /* D3D12XBOX_WRITE_VALUE_BOP_FLAG_GPU_TIMESTAMP (1) / _SYSTEM_TIMESTAMP (2): the value stored is the time at
     * which the GPU got here, not Value (the title times its passes this way, with Value 0) */
    if (flags & 3u) record_va_write_kind(cl, dst, val, 8, (flags & 1u) ? 1 : 2);
    else xs_cl_record_va_u64(cl, dst, val);
}

static void WINAPI xs_cl_Write32BitValueTOPX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT val, UINT flags)
{
    xs_cl_cmd_mark(cl, "Write32BitValueTOPX");
    write_cpu_va_u32(cl, dst, val);
}

static void WINAPI xs_cl_Write64BitValueTOPX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT64 val, UINT flags)
{
    xs_cl_cmd_mark(cl, "Write64BitValueTOPX");
    /* D3D12XBOX_WRITE_VALUE_TOP_FLAG_GPU_TIMESTAMP (4) / _SYSTEM_TIMESTAMP (8) */
    if (flags & 0xcu) record_va_write_kind(cl, dst, val, 8, (flags & 4u) ? 1 : 2);
    else xs_cl_record_va_u64(cl, dst, val);
}

static void WINAPI xs_cl_Write32BitValueBOSX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT val, UINT stage)
{
    xs_cl_cmd_mark(cl, "Write32BitValueBOSX");
    write_cpu_va_u32(cl, dst, val);
}

static void WINAPI xs_cl_Write32BitValueBOP2X(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT val, UINT sf, UINT cf, UINT wf)
{
    xs_cl_cmd_mark(cl, "Write32BitValueBOP2X");
    write_cpu_va_u32(cl, dst, val);
}

static void WINAPI xs_cl_Write64BitValueBOP2X(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT64 val, UINT sf, UINT cf, UINT wf)
{
    xs_cl_cmd_mark(cl, "Write64BitValueBOP2X");
    xs_cl_record_va_u64(cl, dst, val);
}

/* Threads per group and dimension of the bound compute shader (from its container), read once per PSO. */
static bool xs_pso_cs_group_threads(struct xs_pso *p, UINT32 out[3])
{
    if (!p || !p->is_compute || !p->cs.data || !p->cs.size) return false;
    if (!p->cs_group_threads[0])
    {
        struct xs_fssm_program *prog = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*prog));
        UINT32 t[3] = { 0, 1, 1 };
        if (!prog) return false;
        if (xs_dxbc_parse_fssm(p->cs.data, p->cs.size, XS_STAGE_CS, prog))
        {
            t[0] = prog->cs_threads[0] ? prog->cs_threads[0] : 64u;
            t[1] = prog->cs_threads[1] ? prog->cs_threads[1] : 1u;
            t[2] = prog->cs_threads[2] ? prog->cs_threads[2] : 1u;
            xs_fssm_free(prog);
        }
        HeapFree(GetProcessHeap(), 0, prog);
        if (!t[0]) return false;
        p->cs_group_threads[2] = t[2];
        p->cs_group_threads[1] = t[1];
        p->cs_group_threads[0] = t[0]; /* written last: readers test element 0 */
    }
    out[0] = p->cs_group_threads[0];
    out[1] = p->cs_group_threads[1];
    out[2] = p->cs_group_threads[2];
    return true;
}

/* D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS (d3d12_x.h): "Interpret ThreadGroupCount* parameters as total
 * thread counts to dispatch in each dimension". The host API only knows group counts, so dispatch the groups that
 * hold the threads. The threads of a last partial group beyond the count still run (the console does not launch
 * them); PARTIAL_TG logs how often that happens so it can be masked in the shader if a title depends on it.
 * Ignoring the flag ran such passes with up to 64 times their thread count. XS_NO_THREAD_DIMS=1: old behaviour. */
#define XS_DISPATCH_FLAG_USE_THREAD_DIMENSIONS 0x20u
static void WINAPI xs_cl_DispatchX(struct xs_cmd_list *cl, UINT x, UINT y, UINT z, UINT fl)
{
    static int s_off = -1;
    if (s_off < 0) s_off = XS_GETENV("XS_NO_THREAD_DIMS") ? 1 : 0;
    if ((fl & XS_DISPATCH_FLAG_USE_THREAD_DIMENSIONS) && !s_off)
    {
        UINT32 g[3];
        if (xs_pso_cs_group_threads(cl->cur_pso, g))
        {
            static LONG s_logs, s_partial;
            UINT gx = (x + g[0] - 1u) / g[0], gy = (y + g[1] - 1u) / g[1], gz = (z + g[2] - 1u) / g[2];
            bool partial = (x % g[0]) || (y % g[1]) || (z % g[2]);
            if (InterlockedIncrement(&s_logs) <= 40 || (partial && InterlockedIncrement(&s_partial) <= 40))
            {
                const BYTE *d = cl->cur_pso->cs.data;
                WARN("THREAD_DIMS%s cs=%02x%02x%02x%02x threads=(%u,%u,%u) group=(%u,%u,%u) -> groups=(%u,%u,%u) flags=%#x\n",
                        partial ? " PARTIAL_TG" : "", d[4], d[5], d[6], d[7], x, y, z, g[0], g[1], g[2], gx, gy, gz, fl);
            }
            xs_cl_Dispatch(cl, gx, gy, gz);
            return;
        }
        WARN("DispatchX with thread dimensions (%u,%u,%u) but no compute shader bound; treated as groups\n", x, y, z);
    }
    xs_cl_Dispatch(cl, x, y, z);
}

static void WINAPI xs_cl_DrawIndexedX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS ib_va,
        DXGI_FORMAT fmt, UINT idx_cnt, UINT idx_off)
{
    D3D12_INDEX_BUFFER_VIEW ibv;
    UINT stride = (fmt == DXGI_FORMAT_R32_UINT) ? 4u : 2u;
    UINT64 size = ((UINT64)idx_off + idx_cnt) * stride;
    if (!cl->host_cl) return;
    if (size > UINT_MAX) return;
    ibv.SizeInBytes = size;
    ibv.BufferLocation = ib_va;
    ibv.Format = fmt;
    xs_cl_IASetIndexBuffer(cl, &ibv);
    xs_cl_DrawIndexedInstanced(cl, idx_cnt, 1, idx_off, 0, 0);
}

static void WINAPI xs_cl_CopyTextureRegionX(struct xs_cmd_list *cl, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box, UINT flags)
{
    xs_cl_cmd_mark(cl, "CopyTextureRegionX");
    dbg_bc_site(cl, 14);
    xs_cl_CopyTextureRegion(cl, dst, x, y, z, src, box);
}

static void WINAPI xs_cl_CopyResourceX(struct xs_cmd_list *cl, struct xs_resource *dst,
        struct xs_resource *src, UINT flags)
{
    xs_cl_cmd_mark(cl, "CopyResourceX");
    dbg_bc_site(cl, 14);
    xs_cl_CopyResource(cl, dst, src);
}

static void WINAPI xs_cl_DispatchMeshX(struct xs_cmd_list *cl, UINT x, UINT64 fl, UINT64 ind, UINT64 pay)
{
    cl->hud_meshes++;
    xs_drawsig_note(cl, 'M', x);
    if (cl->dev && (!cl->dev->in_3d_world || cl->dev->precompile_gate_waiters))
        xs_device_enter_3d_world(cl->dev, 1);
    dbg_record_op(cl, 'X', x, 1, 1);
    xs_cl_prepare_graphics_roots(cl);
    if (ensure_host_pso_bound(cl))
        ID3D12GraphicsCommandList6_DispatchMesh(cl->host_cl, x, 1, 1);
}

static void WINAPI xs_cl_AtomicCopyBufferUINT(struct xs_cmd_list *cl, struct xs_resource *dst, UINT64 doff,
        struct xs_resource *src, UINT64 soff, UINT deps, void *const *dep_res, const void *dep_ranges)
{
    xs_cl_cmd_mark(cl, "AtomicCopyBufferUINT");
    xs_cl_CopyBufferRegion(cl, dst, doff, src, soff, 4);
}

static void WINAPI xs_cl_AtomicCopyBufferUINT64(struct xs_cmd_list *cl, struct xs_resource *dst, UINT64 doff,
        struct xs_resource *src, UINT64 soff, UINT deps, void *const *dep_res, const void *dep_ranges)
{
    xs_cl_cmd_mark(cl, "AtomicCopyBufferUINT64");
    xs_cl_CopyBufferRegion(cl, dst, doff, src, soff, 8);
}

static void WINAPI xs_cl_OMSetDepthBounds(struct xs_cmd_list *cl, FLOAT min_z, FLOAT max_z)
{
    xs_cl_OMSetDepthBoundsX(cl, min_z, max_z);
}

static void WINAPI xs_cl_SetSamplePositions(struct xs_cmd_list *cl, UINT ns, UINT np, D3D12_SAMPLE_POSITION *pos)
{
    xs_cl_close_mesh_merge(cl);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetSamplePositions(cl->host_cl, ns, np, pos);
}

static void WINAPI xs_cl_ResolveSubresourceRegion(struct xs_cmd_list *cl, struct xs_resource *dst, UINT ds,
        UINT dx, UINT dy, struct xs_resource *src, UINT ss, D3D12_RECT *srect, DXGI_FORMAT fmt, D3D12_RESOLVE_MODE mode)
{
    if (cl->host_cl && dst && dst->host_res && src && src->host_res)
    {
        cl->hud_copies++;
        xs_diag_copy_add(cl, 3, 1);
        if (dst->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
            __atomic_store_n(&dst->gpu_written, true, __ATOMIC_RELEASE);
        xs_cl_cmd_mark(cl, "ResolveSubresourceRegion");
        ID3D12GraphicsCommandList6_ResolveSubresourceRegion(cl->host_cl, dst->host_res, ds, dx, dy,
                src->host_res, ss, srect, xs_sanitize_format(fmt), mode);
    }
}

static void WINAPI xs_cl_SetViewInstanceMask(struct xs_cmd_list *cl, UINT mask)
{
    xs_cl_close_mesh_merge(cl);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetViewInstanceMask(cl->host_cl, mask);
}

static void WINAPI xs_cl_WriteBufferImmediate(struct xs_cmd_list *cl, UINT count,
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *params, const D3D12_WRITEBUFFERIMMEDIATE_MODE *modes)
{
    UINT i;
    xs_cl_cmd_mark(cl, "WriteBufferImmediate");
    if (!params || !count) return;
    for (i = 0; i < count; ++i)
        write_cpu_va_u32(cl, params[i].Dest, params[i].Value);
}

static void WINAPI xs_cl_BeginRenderPass(struct xs_cmd_list *cl, UINT num_rt,
        const D3D12_RENDER_PASS_RENDER_TARGET_DESC *rts, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *ds,
        D3D12_RENDER_PASS_FLAGS flags)
{
    D3D12_RENDER_PASS_RENDER_TARGET_DESC hrts[8];
    D3D12_RENDER_PASS_DEPTH_STENCIL_DESC hds;
    const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *pds = NULL;
    UINT i;
    xs_cl_cmd_mark(cl, "BeginRenderPass");

    if (!cl->host_cl) return;
    if (num_rt > 8) num_rt = 8;
    for (i = 0; i < num_rt && rts; ++i)
    {
        struct xs_desc_heap *rh = NULL;
        UINT32 ri = 0;
        hrts[i] = rts[i];
        if (xs_desc_resolve_cpu(cl->dev, rts[i].cpuDescriptor, &rh, &ri, &hrts[i].cpuDescriptor)
                && rh && ri < rh->desc.NumDescriptors && rh->entries[ri].res
                && rh->entries[ri].res->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        {
            __atomic_store_n(&rh->entries[ri].res->gpu_written, true, __ATOMIC_RELEASE);
            xs_cl_note_tex_readback(cl, rh->entries[ri].res, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
    }
    if (ds)
    {
        hds = *ds;
        xs_desc_resolve_cpu(cl->dev, ds->cpuDescriptor, NULL, NULL, &hds.cpuDescriptor);
        pds = &hds;
    }
    ID3D12GraphicsCommandList6_BeginRenderPass(cl->host_cl, num_rt, num_rt ? hrts : NULL, pds, flags);
}

static void WINAPI xs_cl_EndRenderPass(struct xs_cmd_list *cl)
{
    xs_cl_cmd_mark(cl, "EndRenderPass");
    if (cl->host_cl) ID3D12GraphicsCommandList6_EndRenderPass(cl->host_cl);
}

static void WINAPI xs_cl_RSSetShadingRate(struct xs_cmd_list *cl, D3D12_SHADING_RATE rate,
        const D3D12_SHADING_RATE_COMBINER *comb)
{
    /* A host without VRS already shades at 1x1. The default request
     * leaves its raster state unchanged and need not end a mesh batch. */
    if (cl->dev->host_vrs_unsupported && rate == D3D12_SHADING_RATE_1X1 && (!comb
            || (comb[0] == D3D12_SHADING_RATE_COMBINER_PASSTHROUGH && comb[1] == D3D12_SHADING_RATE_COMBINER_PASSTHROUGH)))
        return;
    xs_cl_close_mesh_merge(cl);
    if (cl->host_cl) ID3D12GraphicsCommandList6_RSSetShadingRate(cl->host_cl, rate, comb);
}

static void WINAPI xs_cl_RSSetShadingRateImage(struct xs_cmd_list *cl, struct xs_resource *img)
{
    xs_cl_close_mesh_merge(cl);
    if (cl->host_cl) ID3D12GraphicsCommandList6_RSSetShadingRateImage(cl->host_cl, img ? img->host_res : NULL);
}

static void xs_cl_DispatchMesh_i(struct xs_cmd_list *cl, UINT x, UINT y, UINT z)
{
    if (cl->dev && (!cl->dev->in_3d_world || cl->dev->precompile_gate_waiters))
        xs_device_enter_3d_world(cl->dev, 1);
    dbg_record_op(cl, 'M', x, y, z);
    if ((UINT64)x * y * z > 65535u || x > 65535u || y > 65535u || z > 65535u)
    {
        static LONG n_big;
        if (InterlockedIncrement(&n_big) <= 30)
            ERR("MESH_BIG f=%I64u ms=%08x groups=%u,%u,%u\n", cl->dev->dbg_present_count,
                    cl->cur_pso ? xs_blob_tag(&cl->cur_pso->ms) : 0, x, y, z);
    }
    xs_cl_prepare_graphics_roots(cl);
    if (ensure_host_pso_bound(cl))
    {
        ID3D12GraphicsCommandList6_DispatchMesh(cl->host_cl, x, y, z);
        dbg_bc_site(cl, 15);
    }
}

static void WINAPI xs_cl_DispatchMesh(struct xs_cmd_list *cl, UINT x, UINT y, UINT z)
{
    LONG64 ft0 = xs_draw_timing_begin();
    cl->hud_meshes++;
    xs_drawsig_note(cl, 'M', (UINT64)x * y * z);
    xs_cl_DispatchMesh_i(cl, x, y, z);
    xs_ft_sample_end(XS_FT_DRAW, ft0);
}

static HRESULT WINAPI xs_cl_ResetX(struct xs_cmd_list *cl, struct xs_cmd_alloc *a, struct xs_pso *p, UINT fl)
{
    return xs_cl_Reset(cl, a, p);
}

static void WINAPI xs_cl_ResourceBarrierX(struct xs_cmd_list *cl, UINT n, const D3D12_RESOURCE_BARRIER *b,
        UINT fl, void *act)
{
    xs_cl_cmd_mark(cl, "ResourceBarrierX");
    xs_cl_ResourceBarrier(cl, n, b);
    if (act) memset(act, 0, 16);
}

/* [146] Enhanced Barriers -> Native scoped Vulkan barriers via vkd3d_enhanced_barrier
 * (fallback to legacy ResourceBarrier when XS_ENHANCED_BARRIER=0). */
static void WINAPI xs_cl_Barrier(struct xs_cmd_list *cl, UINT32 num_groups, const D3D12_BARRIER_GROUP *groups)
{
    UINT32 g, i;
    xs_cl_cmd_mark(cl, "Barrier");
    dbg_bc_site(cl, 2);
    if (!cl->host_cl || !num_groups || !groups) return;
    cl->hud_barriers += num_groups;

    if (xs_enhanced_barrier_ready())
    {
        bool defer = xs_defer_barriers_enabled();
        UINT32 mem_sb = 0, mem_sa = 0;
        UINT32 mem_ab = 0x80000000u, mem_aa = 0x80000000u;
        struct vkd3d_enhanced_image_barrier imgs[64];
        UINT32 img_n = 0;

        for (g = 0; g < num_groups; ++g)
        {
            if (groups[g].Type == D3D12_BARRIER_TYPE_GLOBAL && groups[g].pGlobalBarriers)
            {
                for (i = 0; i < groups[g].NumBarriers; ++i)
                {
                    const D3D12_GLOBAL_BARRIER *gb = &groups[g].pGlobalBarriers[i];
                    if (!gb->SyncBefore || !gb->SyncAfter) continue;
                    if (!xs_memory_barrier_needed(gb->AccessBefore, gb->AccessAfter))
                        continue;
                    if (defer)
                    {
                        xs_cl_defer_mem_barrier(cl, (UINT32)gb->SyncBefore, (UINT32)gb->SyncAfter,
                                (UINT32)gb->AccessBefore, (UINT32)gb->AccessAfter);
                    }
                    else
                    {
                        mem_sb |= (UINT32)gb->SyncBefore;
                        mem_sa |= (UINT32)gb->SyncAfter;
                        xs_barrier_merge_access(&mem_ab, (UINT32)gb->AccessBefore);
                        xs_barrier_merge_access(&mem_aa, (UINT32)gb->AccessAfter);
                    }
                }
            }
            else if (groups[g].Type == D3D12_BARRIER_TYPE_BUFFER && groups[g].pBufferBarriers)
            {
                for (i = 0; i < groups[g].NumBarriers; ++i)
                {
                    const D3D12_BUFFER_BARRIER *bb = &groups[g].pBufferBarriers[i];
                    if (!bb->SyncBefore || !bb->SyncAfter) continue;
                    if (!xs_memory_barrier_needed(bb->AccessBefore, bb->AccessAfter))
                        continue;
                    if (defer)
                    {
                        xs_cl_defer_mem_barrier(cl, (UINT32)bb->SyncBefore, (UINT32)bb->SyncAfter,
                                (UINT32)bb->AccessBefore, (UINT32)bb->AccessAfter);
                    }
                    else
                    {
                        mem_sb |= (UINT32)bb->SyncBefore;
                        mem_sa |= (UINT32)bb->SyncAfter;
                        xs_barrier_merge_access(&mem_ab, (UINT32)bb->AccessBefore);
                        xs_barrier_merge_access(&mem_aa, (UINT32)bb->AccessAfter);
                    }
                }
            }
            else if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[g].pTextureBarriers)
            {
                for (i = 0; i < groups[g].NumBarriers; ++i)
                {
                    const D3D12_TEXTURE_BARRIER *tb = &groups[g].pTextureBarriers[i];
                    struct xs_resource *xr = (struct xs_resource *)tb->pResource;
                    bool twin;
                    D3D12_RESOURCE_STATES sb, sa;

                    if (!xr || !xr->host_res) continue;
                    sb = xs_barrier_layout_to_state(tb->LayoutBefore);
                    sa = xs_barrier_layout_to_state(tb->LayoutAfter);
                    xs_linear_transition(cl, xr, sb, sa, tb->SyncAfter == D3D12_BARRIER_SYNC_SPLIT
                            || (tb->Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD)
                            || tb->LayoutAfter == D3D12_BARRIER_LAYOUT_UNDEFINED);
                    twin = xr->uav_depth_twin || xr->uav_stencil_twin;

                    if (sb != sa)
                    {
                        UINT subres = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        /* Pure read-only SRV-stage switches (PS <-> non-PS) map to the same
                         * VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL with zero write hazard. */
                        if (!twin
                                && sb && sa
                                && !(sb & ~D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE)
                                && !(sa & ~D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE)
                                && xs_barrier_is_read_only_access(tb->AccessBefore)
                                && xs_barrier_is_read_only_access(tb->AccessAfter))
                        {
                            xs_cl_update_tex_readback_state(cl, xr, sa);
                            xr->current_state = sa;
                            continue;
                        }
                        if (xr->desc.MipLevels > 0)
                        {
                            UINT total_sub = xr->desc.MipLevels * (xr->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                    ? 1u : (xr->desc.DepthOrArraySize ? xr->desc.DepthOrArraySize : 1u));
                            if (tb->Subresources.NumMipLevels == 0
                                    && tb->Subresources.IndexOrFirstMipLevel < total_sub)
                                subres = tb->Subresources.IndexOrFirstMipLevel;
                            else if (tb->Subresources.NumMipLevels == 1 && tb->Subresources.NumArraySlices == 1
                                    && tb->Subresources.IndexOrFirstMipLevel < xr->desc.MipLevels)
                            {
                                UINT sidx = tb->Subresources.IndexOrFirstMipLevel
                                        + tb->Subresources.FirstArraySlice * xr->desc.MipLevels;
                                if (sidx < total_sub) subres = sidx;
                            }
                        }
                        if (twin)
                        {
                            if (defer)
                                xs_cl_flush_deferred_barriers(cl);
                            else if (mem_sb || mem_sa || img_n)
                            {
                                xs_vkd3d_enhanced_barrier((ID3D12GraphicsCommandList *)cl->host_cl,
                                        mem_sb, mem_sa, mem_ab, mem_aa, img_n, imgs);
                                mem_sb = mem_sa = 0;
                                mem_ab = mem_aa = 0x80000000u;
                                img_n = 0;
                            }
                            if (xs_cl_twin_transition(cl, xr,
                                    tb->Subresources.IndexOrFirstMipLevel == 0xffffffffu, sb, sa))
                                continue;
                        }
                        if (defer)
                        {
                            struct vkd3d_enhanced_image_barrier ib;
                            ib.resource = xr->host_res;
                            ib.subresource = subres;
                            ib.layout_state_before = sb;
                            ib.layout_state_after = sa;
                            ib.sync_before = (UINT32)tb->SyncBefore;
                            ib.sync_after = (UINT32)tb->SyncAfter;
                            ib.access_before = (UINT32)tb->AccessBefore;
                            ib.access_after = (UINT32)tb->AccessAfter;
                            xs_cl_defer_img_barrier(cl, &ib);
                        }
                        else
                        {
                            if (img_n == ARRAY_SIZE(imgs))
                            {
                                xs_vkd3d_enhanced_barrier((ID3D12GraphicsCommandList *)cl->host_cl,
                                        mem_sb, mem_sa, mem_ab, mem_aa, img_n, imgs);
                                mem_sb = mem_sa = 0;
                                mem_ab = mem_aa = 0x80000000u;
                                img_n = 0;
                            }
                            imgs[img_n].resource = xr->host_res;
                            imgs[img_n].subresource = subres;
                            imgs[img_n].layout_state_before = sb;
                            imgs[img_n].layout_state_after = sa;
                            imgs[img_n].sync_before = (UINT32)tb->SyncBefore;
                            imgs[img_n].sync_after = (UINT32)tb->SyncAfter;
                            imgs[img_n].access_before = (UINT32)tb->AccessBefore;
                            imgs[img_n].access_after = (UINT32)tb->AccessAfter;
                            ++img_n;
                        }
                        if (cl->dev->dump_collect && ((sb | sa) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                            xs_dump_note_target(cl->dev, xr, 'U', false);
                        if (!xs_barrier_is_read_only_access(tb->AccessBefore)
                                && (sb & (D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_RENDER_TARGET
                                    | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST))
                                && xs_tex_wants_cpu_readback(xr))
                        {
                            __atomic_store_n(&xr->gpu_written, true, __ATOMIC_RELEASE);
                            xs_cl_note_tex_readback(cl, xr, sa);
                        }
                        else
                            xs_cl_update_tex_readback_state(cl, xr, sa);
                        xr->current_state = sa;
                    }
                    else
                    {
                        if (!tb->SyncBefore || !tb->SyncAfter) continue;
                        if (xs_barrier_is_read_only_access(tb->AccessBefore)
                                && xs_barrier_is_read_only_access(tb->AccessAfter))
                            continue;
                        if (defer)
                        {
                            xs_cl_defer_mem_barrier(cl, (UINT32)tb->SyncBefore, (UINT32)tb->SyncAfter,
                                    (UINT32)tb->AccessBefore, (UINT32)tb->AccessAfter);
                        }
                        else
                        {
                            mem_sb |= (UINT32)tb->SyncBefore;
                            mem_sa |= (UINT32)tb->SyncAfter;
                            xs_barrier_merge_access(&mem_ab, (UINT32)tb->AccessBefore);
                            xs_barrier_merge_access(&mem_aa, (UINT32)tb->AccessAfter);
                        }
                    }
                }
            }
        }
        if (defer)
        {
            if (xs_diag_gpu_enabled() && cl->dev && cl->dev->dbg_present_count >= 1850 && cl->dev->dbg_present_count <= 1950)
                InterlockedIncrement(&g_bar_diag[cl->defer_img_n ? 4 : 3]);
            return;
        }
        if (mem_sb || mem_sa || img_n)
            xs_cl_emit_scoped_barrier(cl, mem_sb, mem_sa, mem_ab, mem_aa, img_n, imgs);
        return;
    }

    xs_cl_flush_deferred_barriers(cl);

    for (g = 0; g < num_groups; ++g)
    {
        if (groups[g].Type == D3D12_BARRIER_TYPE_GLOBAL && groups[g].NumBarriers)
        {
            D3D12_RESOURCE_BARRIER uav = {0};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &uav);
        }
        else if (groups[g].Type == D3D12_BARRIER_TYPE_BUFFER && groups[g].pBufferBarriers)
        {
            D3D12_RESOURCE_BARRIER barriers[32];
            UINT32 first = 0, count;
            bool need_global = false;

            for (i = 0; i < groups[g].NumBarriers; ++i)
            {
                struct xs_resource *xr = (struct xs_resource *)groups[g].pBufferBarriers[i].pResource;
                if (!xr || xr->is_placed_x) { need_global = true; break; }
            }
            if (need_global)
            {
                D3D12_RESOURCE_BARRIER uav = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV};
                ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &uav);
            }
            else
            {
                while (first < groups[g].NumBarriers)
                {
                    count = min(groups[g].NumBarriers - first, ARRAY_SIZE(barriers));
                    for (i = 0; i < count; ++i)
                    {
                        struct xs_resource *xr = (struct xs_resource *)groups[g].pBufferBarriers[first + i].pResource;

                        barriers[i] = (D3D12_RESOURCE_BARRIER){.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
                                .UAV.pResource = xr ? xr->host_res : NULL};
                    }
                    ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, count, barriers);
                    first += count;
                }
            }
        }
        else if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[g].pTextureBarriers)
        {
            D3D12_RESOURCE_BARRIER barriers[16];
            UINT32 count = 0;

            for (i = 0; i < groups[g].NumBarriers; ++i)
            {
                const D3D12_TEXTURE_BARRIER *tb = &groups[g].pTextureBarriers[i];
                struct xs_resource *xr = (struct xs_resource *)tb->pResource;
                bool twin;
                D3D12_RESOURCE_STATES sb, sa;

                if (!xr || !xr->host_res) continue;
                sb = xs_barrier_layout_to_state(tb->LayoutBefore);
                sa = xs_barrier_layout_to_state(tb->LayoutAfter);
                xs_linear_transition(cl, xr, sb, sa, tb->SyncAfter == D3D12_BARRIER_SYNC_SPLIT
                        || (tb->Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD)
                        || tb->LayoutAfter == D3D12_BARRIER_LAYOUT_UNDEFINED);
                twin = xr->uav_depth_twin || xr->uav_stencil_twin;
                if (count && (twin || (sb == sa && count == ARRAY_SIZE(barriers))))
                {
                    ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, count, barriers);
                    count = 0;
                }
                if (sb != sa)
                {
                    if (twin && xs_cl_twin_transition(cl, xr,
                            tb->Subresources.IndexOrFirstMipLevel == 0xffffffffu, sb, sa))
                        continue;
                    barriers[count++] = (D3D12_RESOURCE_BARRIER){.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                            .Transition = {xr->host_res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, sb, sa}};
                    if (cl->dev->dump_collect && ((sb | sa) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                        xs_dump_note_target(cl->dev, xr, 'U', false);
                    if (!xs_barrier_is_read_only_access(tb->AccessBefore)
                            && (sb & (D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_RENDER_TARGET
                                | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST))
                            && xs_tex_wants_cpu_readback(xr))
                    {
                        __atomic_store_n(&xr->gpu_written, true, __ATOMIC_RELEASE);
                        xs_cl_note_tex_readback(cl, xr, sa);
                    }
                    else
                        xs_cl_update_tex_readback_state(cl, xr, sa);
                    xr->current_state = sa;
                    if (count == ARRAY_SIZE(barriers))
                    {
                        ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, count, barriers);
                        count = 0;
                    }
                }
                else
                {
                    /* Do not pass a texture handle on a same-state UAV barrier: vkd3d forces
                     * VK_IMAGE_LAYOUT_GENERAL -> GENERAL even if the texture is an RT or SRV. */
                    barriers[count++] = (D3D12_RESOURCE_BARRIER){.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
                            .UAV.pResource = NULL};
                    if (count == ARRAY_SIZE(barriers))
                    {
                        ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, count, barriers);
                        count = 0;
                    }
                }
            }
            if (count) ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, count, barriers);
        }
    }
}

static void WINAPI xs_cl_OMSetFrontAndBackStencilRef(struct xs_cmd_list *cl, UINT front, UINT back)
{
    xs_cl_close_mesh_merge(cl);
    if (xs_cl_should_dump(cl))
        WARN("FDUMP[%I64u] OMSetFrontAndBackStencilRef front=%u back=%u\n", cl->dev->dbg_present_count, front, back);
    if (cl->host_cl) ID3D12GraphicsCommandList6_OMSetStencilRef(cl->host_cl, front);
}

static void * WINAPI xs_cl_AllocateFromCommandAllocatorX(struct xs_cmd_list *cl, UINT size, UINT align)
{
    UINT32 off;
    void *ret = NULL;
    if (!cl->alloc || !size) return NULL;
    if (!align) align = 16;
    AcquireSRWLockExclusive(&cl->alloc->alloc_lock);
    if (!cl->alloc->scratch_pool)
    {
        cl->alloc->scratch_cap = 4 * 1024 * 1024;
        cl->alloc->scratch_pool = VirtualAlloc(NULL, cl->alloc->scratch_cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    if (cl->alloc->scratch_pool)
    {
        off = (cl->alloc->scratch_used + align - 1) & ~(align - 1);
        if (off + size <= cl->alloc->scratch_cap)
        {
            cl->alloc->scratch_used = off + size;
            ret = cl->alloc->scratch_pool + off;
        }
    }
    ReleaseSRWLockExclusive(&cl->alloc->alloc_lock);
    return ret;
}

static HRESULT WINAPI xs_dma_LZDecompressMemoryX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        D3D12_GPU_VIRTUAL_ADDRESS src, UINT64 src_bytes)
{
    FIXME("DMA LZDecompressMemoryX(dst=%#I64x, src=%#I64x, bytes=%#I64x) stub\n", dst, src, src_bytes);
    return S_OK;
}

static void WINAPI xs_cl_OMSetSampleMaskX(struct xs_cmd_list *cl, UINT64 mask)
{
    if (cl->disabled_quad_samples != ~mask) xs_cl_close_mesh_merge(cl);
    cl->disabled_quad_samples = ~mask;
}

static void WINAPI xs_cl_nop_void(struct xs_cmd_list *cl) {}

/* SyncTopOfPipeX / SyncBottomOfPipeX(SyncFlags, ControlFlags, BaseAddress, SizeInBytes) (GDK d3d12_xs.h): wait for
 * earlier pipeline work and flush caches. A title that tells the console not to synchronise by itself issues these
 * between a pass that writes and the pass that reads, and they are then the only ordering point; the host orders
 * nothing between two dispatches unless told. One global unordered-access barrier does that on the host. */
static HRESULT (CDECL *sync_compute_shader_writes)(ID3D12GraphicsCommandList *list);

static BOOL WINAPI init_scoped_pipe_sync(INIT_ONCE *once, void *param, void **context)
{
    sync_compute_shader_writes = (void *)GetProcAddress(GetModuleHandleW(L"wined3d.dll"),
            "vkd3d_sync_compute_shader_writes");
    return TRUE;
}

static bool xs_cl_sync_compute(struct xs_cmd_list *cl)
{
    static INIT_ONCE init = INIT_ONCE_STATIC_INIT;

    return InitOnceExecuteOnce(&init, init_scoped_pipe_sync, NULL, NULL) && sync_compute_shader_writes
            && SUCCEEDED(sync_compute_shader_writes((ID3D12GraphicsCommandList *)cl->host_cl));
}

static bool xs_narrow_sync_enabled(void)
{
    static int cached = -1;
    if (cached < 0)
    {
        const char *v = XS_GETENV("XS_NARROW_SYNC");
        cached = (v && !strcmp(v, "0")) ? 0 : 1;
    }
    return cached != 0;
}

static void xs_cl_sync_pipe_scoped(struct xs_cmd_list *cl, UINT32 sb, UINT32 sa, UINT32 ab, UINT32 aa, bool compute_only)
{
    xs_cl_cmd_mark(cl, "SyncPipeX");
    if (!cl->host_cl) return;
    if (xs_defer_barriers_enabled() && xs_enhanced_barrier_ready())
    {
        xs_cl_defer_mem_barrier(cl, sb, sa, ab, aa);
        return;
    }
    xs_cl_flush_deferred_barriers(cl);
    if (compute_only && xs_cl_sync_compute(cl)) return;
    xs_cl_emit_full_barrier(cl);
}

static void WINAPI xs_cl_SyncTopOfPipeX(struct xs_cmd_list *cl, UINT sync_flags, UINT control_flags,
        D3D12_GPU_VIRTUAL_ADDRESS base, SIZE_T size)
{
    /* Scarlett SyncTopOfPipeX (vt+0x418): top-of-pipe cache writeback/invalidate.
     * Pure cache-invalidate/PFP flags do not wait for earlier shaders (the host's
     * barriers already enforce cache visibility). Only wait if IDLE, SYNC_CPDMA,
     * CB/DB coherency, or sync_flags==0 is requested. */
    if (xs_narrow_sync_enabled() && sync_flags
            && !(sync_flags & (0x80000000u | 0x00020000u | 0x40000000u | 0x20000000u)))
        return;
    if (xs_diag_gpu_enabled() && cl->dev && cl->dev->dbg_present_count >= 1850 && cl->dev->dbg_present_count <= 1950)
        InterlockedIncrement(&g_bar_diag[0]);
    xs_cl_sync_pipe_scoped(cl, 0x1u, 0x1u, 0u, 0u, false);
}

static void WINAPI xs_cl_SyncBottomOfPipeX(struct xs_cmd_list *cl, UINT sync_flags, UINT control_flags,
        D3D12_GPU_VIRTUAL_ADDRESS base, SIZE_T size)
{
    /* Scarlett SyncBottomOfPipeX (vt+0x420): wait for specified bottom-of-pipe
     * producers (CS/VS/PS partial flushes, CB/DB flushes) and flush caches. */
    bool cs_only = (sync_flags == 0x00100000u && !control_flags && !base && size == 0xffffffffff00ull);
    if (xs_diag_gpu_enabled() && cl->dev && cl->dev->dbg_present_count >= 1850 && cl->dev->dbg_present_count <= 1950)
        InterlockedIncrement(&g_bar_diag[cs_only ? 1 : 2]);
    if (xs_narrow_sync_enabled() && sync_flags && !(sync_flags & (0x80000000u | 0x00020000u | 0x00800000u)))
    {
        UINT32 sb = 0, ab = 0;
        if (sync_flags & 0x00100000u) { sb |= 0x80u; ab |= 0x10u; }  /* CS_PARTIAL_FLUSH -> COMPUTE_SHADING */
        if (sync_flags & 0x00200000u) { sb |= 0x8u;  ab |= 0x10u; }  /* VS_PARTIAL_FLUSH -> VERTEX_SHADING */
        if (sync_flags & 0x00400000u) { sb |= 0x10u; ab |= 0x10u; }  /* PS_PARTIAL_FLUSH -> PIXEL_SHADING */
        if (sync_flags & (0x00040000u | 0x08000000u | 0x40000000u)) { sb |= 0x40u; ab |= 0x8u; }  /* COLOR_BLOCK */
        if (sync_flags & (0x00080000u | 0x10000000u | 0x20000000u)) { sb |= 0x20u; ab |= 0x20u; } /* DEPTH_BLOCK */
        if (sb)
        {
            xs_cl_sync_pipe_scoped(cl, sb, 0x1u, ab, 0u, sb == 0x80u);
            return;
        }
    }
    if (cs_only)
        xs_cl_sync_pipe_scoped(cl, 0x80u, 0x1u, 0x10u, 0u, true);
    else
        xs_cl_sync_pipe_scoped(cl, 0x1u, 0x1u, 0u, 0u, false);
}
/* Standard GDK build descriptors share the D3D12 layout. Only accept buffers
 * already resident in the host VA namespace. Embedded instance references
 * must be addresses returned by committed AS resources, never CPU mirrors. */
static bool xs_as_native_buffer(struct xs_cmd_list *cl, UINT64 va)
{
    struct xs_resource *r;
    UINT64 offset;

    return va && (r = xs_va_lookup(cl->dev, va, &offset)) && r->host_res
            && r->host_va && r->host_va == r->xbox_va && offset < r->size_bytes;
}

static bool xs_as_native_inputs(struct xs_cmd_list *cl,
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *in)
{
    const D3D12_RAYTRACING_GEOMETRY_DESC *g;
    UINT i;

    if (in->Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL)
        return xs_as_native_buffer(cl, in->InstanceDescs);
    if (in->Type != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL
            || in->DescsLayout > D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS || !in->pGeometryDescs) return false;
    for (i = 0; i < in->NumDescs; ++i)
    {
        g = in->DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ? &in->pGeometryDescs[i] : in->ppGeometryDescs[i];
        if (!g || g->Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES
                || !xs_as_native_buffer(cl, g->Triangles.VertexBuffer.StartAddress)
                || (g->Triangles.IndexFormat != DXGI_FORMAT_UNKNOWN && !xs_as_native_buffer(cl, g->Triangles.IndexBuffer))
                || (g->Triangles.Transform3x4 && !xs_as_native_buffer(cl, g->Triangles.Transform3x4)))
            return false;
    }
    return true;
}

void xs_cl_prepare_as(struct xs_cmd_list *cl)
{
    xs_cl_finish_indexed_job(cl);
    xs_cl_eiw_close(cl);
    xs_cl_close_compute_batch(cl);
    xs_cl_close_mesh_merge(cl);
    xs_cl_flush_deferred_barriers(cl);
    xs_flush_linear_copies(cl);
    cl->part_work = true;
}

static void WINAPI xs_cl_BuildRaytracingAS(struct xs_cmd_list *cl,
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *desc, UINT count,
        const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *postbuild)
{
    if (!xs_hw_rt_requested() || !cl->host_cl || !cl->is_recording) return;
    if (!desc || !xs_as_native_buffer(cl, desc->DestAccelerationStructureData)
            || (desc->SourceAccelerationStructureData && !xs_as_native_buffer(cl, desc->SourceAccelerationStructureData))
            || (desc->ScratchAccelerationStructureData && !xs_as_native_buffer(cl, desc->ScratchAccelerationStructureData))
            || !xs_as_native_inputs(cl, &desc->Inputs))
    {
        WARN("Ray tracing build needs guest address translation.\n");
        return;
    }
    xs_cl_prepare_as(cl);
    ID3D12GraphicsCommandList6_BuildRaytracingAccelerationStructure(cl->host_cl, desc, count, postbuild);
}

static void WINAPI xs_cl_CopyRaytracingAS(struct xs_cmd_list *cl, UINT64 dst, UINT64 src,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode)
{
    if (!xs_hw_rt_requested() || !cl->host_cl || !cl->is_recording) return;
    if (!xs_as_native_buffer(cl, dst) || !xs_as_native_buffer(cl, src))
    {
        WARN("Ray tracing copy needs guest address translation.\n");
        return;
    }
    xs_cl_prepare_as(cl);
    ID3D12GraphicsCommandList6_CopyRaytracingAccelerationStructure(cl->host_cl, dst, src, mode);
}

static UINT64 WINAPI xs_cl_nop_u64(struct xs_cmd_list *cl) { return 0; }
static HRESULT WINAPI xs_cl_nop_hr(struct xs_cmd_list *cl) { return S_OK; }

/* ---- Wait32BitValueX / Wait64BitValueX: the list is cut here -------------------------------------------------
 * A wait stands in the middle of a recording. The host has no such command, so the recording becomes pieces: the
 * host list is closed at a wait that follows work, a fresh host list takes what comes after, and the queue runs a
 * piece only when the waits standing before it hold (queue.c, "Queue order"). */

/* A host list starts with nothing bound: give the new piece what the title had set. Root arguments and the
 * pipeline are re-applied by the next draw or dispatch (clobbered flags), the rest here. */
static void xs_cl_replay_state(struct xs_cmd_list *cl)
{
    ID3D12DescriptorHeap *heaps[2];
    UINT n = 0, i;
    cl->gfx_counted_root = NULL;
    cl->gfx_quad = false;
    if (!cl->host_cl) return;
    xs_cl_invalidate_gfx_root_args(cl);
    if (cl->bound_srv_heap && cl->bound_srv_heap->host_heap) heaps[n++] = cl->bound_srv_heap->host_heap;
    if (cl->bound_smp_heap && cl->bound_smp_heap->host_heap) heaps[n++] = cl->bound_smp_heap->host_heap;
    if (n) ID3D12GraphicsCommandList6_SetDescriptorHeaps(cl->host_cl, n, heaps);
    cl->bound_host_pso = NULL;
    /* the signatures now (a root argument the title sets next goes straight to the host list), the arguments at
     * the next draw / dispatch */
    if (cl->cur_cmp_rs && cl->cur_cmp_rs->host_rs)
    {
        ID3D12GraphicsCommandList6_SetComputeRootSignature(cl->host_cl, cl->cur_cmp_rs->host_rs);
        cl->cmp_roots_clobbered = true;
    }
    if (cl->host_type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    if (cl->cur_gfx_rs && cl->cur_gfx_rs->host_rs)
    {
        ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, cl->cur_gfx_rs->host_rs);
        cl->gfx_roots_clobbered = true;
    }
    if (cl->cur_host_rtv_count || cl->cur_has_host_dsv)
        ID3D12GraphicsCommandList6_OMSetRenderTargets(cl->host_cl, cl->cur_host_rtv_count,
                cl->cur_host_rtv_count ? cl->cur_host_rtvs : NULL, cl->cur_host_rtv_single,
                cl->cur_has_host_dsv ? &cl->cur_host_dsv : NULL);
    if (cl->cur_viewport_count)
        ID3D12GraphicsCommandList6_RSSetViewports(cl->host_cl, cl->cur_viewport_count, cl->cur_viewports);
    if (cl->cur_scissor_count)
        ID3D12GraphicsCommandList6_RSSetScissorRects(cl->host_cl, cl->cur_scissor_count, cl->cur_scissors);
    if (cl->cur_topology) xs_cl_IASetPrimitiveTopology(cl, cl->cur_topology);
    cl->host_ib_set = false;
    if (cl->cur_ib_valid) xs_cl_IASetIndexBuffer(cl, &cl->cur_ib_view);
    for (i = 0; i < 16; ++i)
        if (cl->cur_vb_mask & (1u << i))
            ID3D12GraphicsCommandList6_IASetVertexBuffers(cl->host_cl, i, 1, &cl->cur_vbs[i]);
    if (cl->cur_blend_factor_set) ID3D12GraphicsCommandList6_OMSetBlendFactor(cl->host_cl, cl->cur_blend_factor);
    if (cl->cur_stencil_ref_set) ID3D12GraphicsCommandList6_OMSetStencilRef(cl->host_cl, cl->cur_stencil_ref);
    if (cl->cur_depth_bounds_set)
        ID3D12GraphicsCommandList6_OMSetDepthBounds(cl->host_cl, cl->cur_depth_bounds[0], cl->cur_depth_bounds[1]);
}

static void xs_cl_leave_scratch(struct xs_cmd_list *cl)
{
    if (cl->host_cl && cl->indirect_scratch && cl->indirect_scratch_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
    {
        static int ei_close_opt = -1;
        if (ei_close_opt < 0)
        {
            const char *e = XS_GETENV("XS_EI_OPT");
            ei_close_opt = !(e && e[0] == '0' && !e[1]);
        }
        if (ei_close_opt && xs_enhanced_barrier_ready())
        {
            if (xs_diag_gpu_enabled() && cl->dev && cl->dev->dbg_present_count >= 1850 && cl->dev->dbg_present_count <= 1950)
                InterlockedIncrement(&g_bar_diag[7]);
            xs_vkd3d_enhanced_barrier((ID3D12GraphicsCommandList *)cl->host_cl,
                    VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY, 0x80u /* COMPUTE_SHADING */,
                    0x80000000u /* NO_ACCESS (execution barrier only) */, 0x80000000u,
                    0, NULL);
        }
        else
        {
            D3D12_RESOURCE_BARRIER b;
            memset(&b, 0, sizeof(b));
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = cl->indirect_scratch;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = cl->indirect_scratch_state;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &b);
        }
        cl->indirect_scratch_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
}

/* End the piece being recorded and start the next one. */
static bool xs_cl_cut(struct xs_cmd_list *cl)
{
    struct xs_host_list *next;
    struct xs_cl_part *p;
    HRESULT hr;
    if (!cl->host_cl || !cl->is_recording || !cl->alloc) return false;
    if (cl->part_count == cl->part_cap)
    {
        UINT32 nc = cl->part_cap ? cl->part_cap * 2 : 8;
        struct xs_cl_part *np = cl->parts ? HeapReAlloc(GetProcessHeap(), 0, cl->parts, nc * sizeof(*np))
                : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*np));
        if (!np) return false;
        cl->parts = np;
        cl->part_cap = nc;
    }
    xs_cl_close_compute_batch(cl);
    xs_cl_close_mesh_merge(cl);
    xs_cl_flush_deferred_barriers(cl);
    xs_cl_flush_tex_readbacks(cl);
    xs_flush_linear_copies(cl);
    xs_cl_leave_scratch(cl);
    if (cl->eip_done < cl->eip_count) xs_eiprobe_capture(cl);
    hr = cl->host_recording ? xs_host_list_close(cl->host_recording)
            : ID3D12GraphicsCommandList6_Close(cl->host_cl);
    if (FAILED(hr)) ERR("piece %u of list %p did not close: hr=%#x\n", cl->part_count, cl, (unsigned)hr);
    cl->rt_scratch = cl->rt_scratch_size = 0;
    /* only one list records on a host allocator at a time: the closed piece has made room */
    if (FAILED(xs_device_open_host_list(cl->dev, cl->host_type, cl->alloc, NULL, &next)))
    {
        /* no host list for what follows: keep recording into the old one (the wait is then not honoured) */
        ERR("no host list for the next piece of list %p\n", cl);
        if (!cl->host_recording || FAILED(xs_host_list_reopen(cl->dev, cl->host_type, cl->alloc, NULL, cl->host_recording)))
            cl->is_recording = false;
        xs_cl_replay_state(cl);
        return false;
    }
    p = &cl->parts[cl->part_count++];
    p->recording = cl->host_recording;
    p->wait_begin = cl->cur_wait_begin;
    p->wait_count = cl->wait_count - cl->cur_wait_begin;
    p->dw_end = cl->dw_count;
    p->rb_end = cl->rb_count;
    cl->host_recording = next;
    cl->host_cl = next->list;
    cl->cur_wait_begin = cl->wait_count;
    cl->part_work = false;
    cl->part_wait_barrier = false;
    InterlockedIncrement(&cl->dev->ws_cuts);
    xs_cl_replay_state(cl);
    memset(cl->gfx_synced_dh, 0, sizeof(cl->gfx_synced_dh));
    memset(cl->cmp_synced_dh, 0, sizeof(cl->cmp_synced_dh));
    cl->gfx_tbl_dirty_mask = (1u << XS_PSO_MAX_TABLES) - 1u;
    cl->cmp_tbl_dirty_mask = (1u << XS_PSO_MAX_TABLES) - 1u;
    return true;
}

static void xs_cl_wait_value(struct xs_cmd_list *cl, UINT64 va, UINT func, UINT64 ref, UINT64 mask, UINT size, UINT flags)
{
    static LONG s_logs;
    LONG n;
    if (!cl || !cl->dev) return;
    xs_cl_eiw_close(cl); /* another queue may change the arguments meanwhile */
    memset(cl->indirect_recent_sources, 0, sizeof(cl->indirect_recent_sources));
    n = InterlockedIncrement(&s_logs);
    if (n <= 32 || !(n & (n - 1)))
        WARN("WAIT #%ld list %p (type %u, piece %u, %s work before): %u-bit value at %#I64x func %u ref %#I64x mask %#I64x flags %#x\n",
                (long)n, cl, (UINT)cl->m_Type, cl->part_count, cl->part_work ? "with" : "no", size * 8, va, func, ref,
                mask, flags);
    /* only lists for the shared host queue are cut (direct and compute title lists); others keep ignoring waits */
    if (!xs_waits_enabled() || !cl->host_cl || !cl->is_recording || cl->host_type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    InterlockedIncrement(&cl->dev->ws_waits);
    if (cl->part_work && !xs_cl_cut(cl)) return;
    if (cl->wait_count == cl->wait_cap)
    {
        UINT32 nc = cl->wait_cap ? cl->wait_cap * 2 : 16;
        struct xs_gpu_wait *nw = cl->waits ? HeapReAlloc(GetProcessHeap(), 0, cl->waits, nc * sizeof(*nw))
                : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*nw));
        if (!nw) return;
        cl->waits = nw;
        cl->wait_cap = nc;
    }
    cl->waits[cl->wait_count].va = va;
    cl->waits[cl->wait_count].ref = ref;
    cl->waits[cl->wait_count].mask = mask;
    cl->waits[cl->wait_count].func = (UINT8)func;
    cl->waits[cl->wait_count].size = (UINT8)size;
    cl->wait_count++;
    {
        /* The scheduler can release this piece once the producing write is merely queued ahead of it on the
         * shared host queue (xs_wait_in_flight). Submission order alone does not finish that work or make its
         * writes visible, while the console wait does both, so the piece starts with a full dependency on all
         * earlier work. XS_WAIT_BARRIER=0 leaves it out. */
        static HRESULT (CDECL *wait_barrier)(ID3D12GraphicsCommandList *);
        static LONG resolved;
        if (!resolved)
        {
            const char *option = XS_GETENV("XS_WAIT_BARRIER");
            HMODULE backend = GetModuleHandleW(L"wined3d.dll");

            if ((!option || strcmp(option, "0")) && backend)
            {
                if (option && !strcmp(option, "full"))
                    wait_barrier = (void *)GetProcAddress(backend, "vkd3d_full_memory_barrier");
                else
                {
                    wait_barrier = (void *)GetProcAddress(backend, "vkd3d_wait_memory_barrier");
                    if (!wait_barrier)
                        wait_barrier = (void *)GetProcAddress(backend, "vkd3d_full_memory_barrier");
                }
            }
            InterlockedExchange(&resolved, 1);
        }
        if (wait_barrier && !cl->part_wait_barrier)
        {
            wait_barrier((ID3D12GraphicsCommandList *)cl->host_cl);
            cl->part_wait_barrier = true;
        }
    }
}

static void WINAPI xs_cl_Wait32BitValueX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS va, UINT func, UINT ref,
        UINT mask, UINT flags)
{
    xs_cl_wait_value(cl, va, func, ref, mask, 4, flags);
}

static void WINAPI xs_cl_Wait64BitValueX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS va, UINT func, UINT64 ref,
        UINT flags)
{
    xs_cl_wait_value(cl, va, func, ref, ~0ull, 8, flags);
}

/* Exact 150-slot D3D12GraphicsCommandList8_Function_Table */
static const void * const g_xs_gfx_cl_vtbl[150] =
{
    xs_cl_QI,                              /* [  0] +0x000 */
    xs_cl_AddRef,                          /* [  1] +0x008 */
    xs_cl_Release,                         /* [  2] +0x010 */
    xs_cl_GetPrivateData,                  /* [  3] +0x018 */
    xs_cl_SetPrivateData,                  /* [  4] +0x020 */
    xs_cl_SetPrivateDataInterface,         /* [  5] +0x028 */
    xs_cl_SetName,                         /* [  6] +0x030 */
    xs_cl_GetDevice,                       /* [  7] +0x038 */
    xs_cl_GetType,                         /* [  8] +0x040 */
    xs_cl_Close,                           /* [  9] +0x048 */
    xs_cl_Reset,                           /* [ 10] +0x050 */
    xs_cl_ClearState,                      /* [ 11] +0x058 */
    xs_cl_DrawInstanced,                   /* [ 12] +0x060 */
    xs_cl_DrawIndexedInstanced,            /* [ 13] +0x068 */
    xs_cl_Dispatch,                        /* [ 14] +0x070 */
    xs_cl_CopyBufferRegion,                /* [ 15] +0x078 */
    xs_cl_CopyTextureRegion,               /* [ 16] +0x080 */
    xs_cl_CopyResource,                    /* [ 17] +0x088 */
    xs_cl_CopyTiles,                       /* [ 18] +0x090 */
    xs_cl_ResolveSubresource,              /* [ 19] +0x098 */
    xs_cl_IASetPrimitiveTopology,          /* [ 20] +0x0a0 */
    xs_cl_RSSetViewports,                  /* [ 21] +0x0a8 */
    xs_cl_RSSetScissorRects,               /* [ 22] +0x0b0 */
    xs_cl_OMSetBlendFactor,                /* [ 23] +0x0b8 */
    xs_cl_OMSetStencilRef,                 /* [ 24] +0x0c0 */
    xs_cl_SetPipelineState,                /* [ 25] +0x0c8 */
    xs_cl_ResourceBarrier,                 /* [ 26] +0x0d0 */
    xs_cl_ExecuteBundle,                   /* [ 27] +0x0d8 */
    xs_cl_BeginQuery,                      /* [ 28] +0x0e0 */
    xs_cl_EndQuery,                        /* [ 29] +0x0e8 */
    xs_cl_ResolveQueryData,                /* [ 30] +0x0f0 */
    xs_cl_SetPredication,                  /* [ 31] +0x0f8 */
    xs_cl_SetDescriptorHeaps,              /* [ 32] +0x100 */
    xs_cl_SetComputeRootSignature,         /* [ 33] +0x108 */
    xs_cl_SetGraphicsRootSignature,        /* [ 34] +0x110 */
    xs_cl_SetComputeRootDescriptorTable,   /* [ 35] +0x118 */
    xs_cl_SetGraphicsRootDescriptorTable,  /* [ 36] +0x120 */
    xs_cl_SetComputeRoot32BitConstant,     /* [ 37] +0x128 */
    xs_cl_SetGraphicsRoot32BitConstant,    /* [ 38] +0x130 */
    xs_cl_SetComputeRoot32BitConstants,    /* [ 39] +0x138 */
    xs_cl_SetGraphicsRoot32BitConstants,   /* [ 40] +0x140 */
    xs_cl_SetComputeRootCBV,               /* [ 41] +0x148 */
    xs_cl_SetGraphicsRootCBV,              /* [ 42] +0x150 */
    xs_cl_SetComputeRootSRV,               /* [ 43] +0x158 */
    xs_cl_SetGraphicsRootSRV,              /* [ 44] +0x160 */
    xs_cl_SetComputeRootUAV,               /* [ 45] +0x168 */
    xs_cl_SetGraphicsRootUAV,              /* [ 46] +0x170 */
    xs_cl_IASetIndexBuffer,                /* [ 47] +0x178 */
    xs_cl_IASetVertexBuffers,              /* [ 48] +0x180 */
    xs_cl_SOSetTargets,                    /* [ 49] +0x188 */
    xs_cl_OMSetRenderTargets,              /* [ 50] +0x190 */
    xs_cl_ClearDSV,                        /* [ 51] +0x198 */
    xs_cl_ClearRTV,                        /* [ 52] +0x1a0 */
    xs_cl_ClearUAVUint,                    /* [ 53] +0x1a8 */
    xs_cl_ClearUAVFloat,                   /* [ 54] +0x1b0 */
    xs_cl_DiscardResource,                 /* [ 55] +0x1b8 */
    xs_cl_nop_void,                        /* [ 56] SetMarker */
    xs_cl_nop_void,                        /* [ 57] BeginEvent */
    xs_cl_nop_void,                        /* [ 58] EndEvent */
    xs_cl_nop_void,                        /* [ 59] InsertGpuMarker */
    xs_cl_nop_void,                        /* [ 60] InsertTimingMarker */
    xs_cl_ExecuteIndirect,                 /* [ 61] +0x1e8 */
    xs_cl_CopyMemoryToMemoryX,             /* [ 62] +0x1f0 */
    xs_cl_FillMemoryWith32BitValueX,       /* [ 63] +0x1f8 */
    xs_cl_FillMemoryWith64BitValueX,       /* [ 64] +0x200 */
    xs_cl_FillMemoryWith128BitValueX,      /* [ 65] +0x208 */
    xs_cl_nop_void,                        /* [ 66] SetOcclusionQueryControlX */
    xs_cl_nop_void,                        /* [ 67] SetPerfectOcclusionQueriesX */
    xs_cl_nop_void,                        /* [ 68] SetHiStencilControlX */
    xs_cl_FlushPipelineX,                  /* [ 69] FlushPipelineX */
    xs_cl_OMSetDepthBoundsX,               /* [ 70] +0x230 */
    xs_cl_Write32BitValueBOPX,             /* [ 71] +0x238 */
    xs_cl_Write64BitValueBOPX,             /* [ 72] +0x240 */
    xs_cl_Wait32BitValueX,                 /* [ 73] Wait32BitValueX */
    xs_cl_Wait64BitValueX,                 /* [ 74] Wait64BitValueX */
    xs_cl_nop_void,                        /* [ 75] SetPixelShaderDepthForceZOrderX */
    xs_cl_nop_void,                        /* [ 76] ExecuteIndirectBundleX */
    xs_cl_nop_void,                        /* [ 77] SetupOrderedAppendCounterX */
    xs_cl_nop_void,                        /* [ 78] WriteGDSX */
    xs_cl_nop_void,                        /* [ 79] ReadGDSX */
    xs_cl_DispatchX,                       /* [ 80] +0x280 */
    xs_cl_nop_void,                        /* [ 81] SetHiStencilStateX */
    xs_cl_nop_void,                        /* [ 82] RSSetMSAAParametersX */
    xs_cl_DrawIndexedX,                    /* [ 83] +0x298 */
    xs_cl_nop_void,                        /* [ 84] NopX */
    xs_cl_CopyTextureRegionX,              /* [ 85] +0x2a8 */
    xs_cl_CopyResourceX,                   /* [ 86] +0x2b0 */
    xs_cl_nop_void,                        /* [ 87] Deprecated */
    xs_cl_nop_void,                        /* [ 88] Deprecated */
    xs_cl_nop_void,                        /* [ 89] ExecuteCommandListsX */
    xs_cl_Write32BitValueTOPX,             /* [ 90] +0x2d0 */
    xs_cl_Write64BitValueTOPX,             /* [ 91] +0x2d8 */
    xs_cl_Write32BitValueBOSX,             /* [ 92] +0x2e0 */
    xs_cl_nop_u64,                         /* [ 93] GetExecutionCommandSizeX */
    xs_cl_nop_u64,                         /* [ 94] CloseBundleX */
    xs_cl_nop_void,                        /* [ 95] KickoffX */
    xs_cl_nop_void,                        /* [ 96] RSSetDepthBiasX */
    xs_cl_nop_void,                        /* [ 97] SetGraphicsShaderLimitsX */
    xs_cl_nop_void,                        /* [ 98] SetComputeShaderLimitsX */
    xs_cl_nop_void,                        /* [ 99] SetResourceCompressionStateX */
    xs_cl_DispatchMeshX,                   /* [100] +0x320 */
    xs_cl_nop_u64,                         /* [101] DriverHintX */
    xs_cl_nop_void,                        /* [102] StartCountersX */
    xs_cl_nop_void,                        /* [103] SampleCountersX */
    xs_cl_nop_void,                        /* [104] StopCountersX */
    xs_cl_nop_void,                        /* [105] SetDeferredPrimitiveBatchBinningX */
    xs_cl_nop_void,                        /* [106] DeferredPrimitiveBreakBatchX */
    xs_cl_AtomicCopyBufferUINT,            /* [107] +0x358 */
    xs_cl_AtomicCopyBufferUINT64,          /* [108] +0x360 */
    xs_cl_OMSetDepthBounds,                /* [109] +0x368 */
    xs_cl_SetSamplePositions,              /* [110] +0x370 */
    xs_cl_ResolveSubresourceRegion,        /* [111] +0x378 */
    xs_cl_SetViewInstanceMask,             /* [112] +0x380 */
    xs_cl_WriteBufferImmediate,            /* [113] +0x388 */
    xs_cl_nop_void,                        /* [114] SetProtectedResourceSession */
    xs_cl_BeginRenderPass,                 /* [115] +0x398 */
    xs_cl_EndRenderPass,                   /* [116] +0x3a0 */
    xs_cl_nop_void,                        /* [117] InitializeMetaCommand */
    xs_cl_nop_void,                        /* [118] ExecuteMetaCommand */
    xs_cl_BuildRaytracingAS,               /* [119] BuildRaytracingAccelerationStructure */
    xs_cl_nop_void,                        /* [120] EmitRaytracingASPostbuildInfo */
    xs_cl_CopyRaytracingAS,                /* [121] CopyRaytracingAS */
    xs_cl_nop_void,                        /* [122] SetPipelineState1 */
    xs_cl_nop_void,                        /* [123] DispatchRays */
    xs_cl_nop_void,                        /* [124] CpuValidateResultX */
    xs_cl_nop_void,                        /* [125] BuildRaytracingASFromCanonicalBVH */
    xs_cl_RSSetShadingRate,                /* [126] +0x3f0 */
    xs_cl_RSSetShadingRateImage,           /* [127] +0x3f8 */
    xs_cl_nop_void,                        /* [128] RSSetShadingRateX */
    xs_cl_DispatchMesh,                    /* [129] +0x408 */
    xs_cl_nop_void,                        /* [130] BuildRaytracingASBatchedX */
    xs_cl_SyncTopOfPipeX,                  /* [131] SyncTopOfPipeX */
    xs_cl_SyncBottomOfPipeX,               /* [132] SyncBottomOfPipeX */
    xs_cl_nop_void,                        /* [133] BuildRaytracingASBatched2X */
    xs_cl_nop_void,                        /* [134] DispatchRaysX */
    xs_cl_nop_void,                        /* [135] PrefetchMemoryX */
    xs_cl_nop_void,                        /* [136] PrefetchPipelineStateX */
    xs_cl_Write32BitValueBOP2X,            /* [137] +0x448 */
    xs_cl_Write64BitValueBOP2X,            /* [138] +0x450 */
    xs_cl_ResetX,                          /* [139] +0x458 */
    xs_cl_ResourceBarrierX,                /* [140] +0x460 */
    xs_cl_nop_void,                        /* [141] SetShaderScratchSpaceX */
    xs_cl_OMSetSampleMaskX,                /* [142] OMSetSampleMaskX */
    xs_cl_nop_void,                        /* [143] WritePRTLODStatisticsX */
    xs_cl_nop_hr,                          /* [144] EnableLiveDebuggingX */
    xs_cl_nop_void,                        /* [145] SetComputeShaderLaunchParametersX */
    xs_cl_Barrier,                         /* [146] +0x490 */
    xs_cl_OMSetFrontAndBackStencilRef,     /* [147] +0x498 */
    xs_cl_AllocateFromCommandAllocatorX,   /* [148] +0x4a0 */
    xs_cl_nop_hr,                          /* [149] RehydrateRaytracingASBatchedX */
};

/* Exact 34-slot D3D12DmaCommandList_Function_Table */
static const void * const g_xs_dma_cl_vtbl[34] =
{
    xs_cl_QI,                       /* [ 0] +0x000 */
    xs_cl_AddRef,                   /* [ 1] +0x008 */
    xs_cl_Release,                  /* [ 2] +0x010 */
    xs_cl_GetPrivateData,           /* [ 3] +0x018 */
    xs_cl_SetPrivateData,           /* [ 4] +0x020 */
    xs_cl_SetPrivateDataInterface,  /* [ 5] +0x028 */
    xs_cl_SetName,                  /* [ 6] +0x030 */
    xs_cl_GetDevice,                /* [ 7] +0x038 */
    xs_cl_GetType,                  /* [ 8] +0x040 */
    xs_cl_Close,                    /* [ 9] +0x048 */
    xs_cl_Reset,                    /* [10] +0x050 */
    xs_cl_CopyBufferRegion,         /* [11] +0x058 */
    xs_cl_CopyTextureRegion,        /* [12] +0x060 */
    xs_cl_CopyResource,             /* [13] +0x068 */
    xs_cl_CopyTiles,                /* [14] +0x070 */
    xs_cl_ResourceBarrier,          /* [15] +0x078 */
    xs_cl_BeginQuery,               /* [16] +0x080 */
    xs_cl_EndQuery,                 /* [17] +0x088 */
    xs_cl_ResolveQueryData,         /* [18] +0x090 */
    xs_cl_nop_void,                 /* [19] SetMarker */
    xs_cl_nop_void,                 /* [20] BeginEvent */
    xs_cl_nop_void,                 /* [21] EndEvent */
    xs_cl_nop_void,                 /* [22] InsertGpuMarker */
    xs_cl_nop_void,                 /* [23] InsertTimingMarker */
    xs_cl_CopyMemoryToMemoryX,      /* [24] +0x0c0 */
    xs_cl_FillMemoryWith32BitValueX,/* [25] +0x0c8 */
    xs_cl_Write64BitValueBOPX,      /* [26] +0x0d0 */
    xs_cl_Wait64BitValueX,          /* [27] Wait64BitValueX */
    xs_cl_nop_void,                 /* [28] CopyLastErrorCodeToMemoryX */
    xs_dma_LZDecompressMemoryX,     /* [29] +0x0e8 */
    xs_cl_nop_hr,                   /* [30] LZCompressMemoryX */
    xs_cl_nop_hr,                   /* [31] JPEGDecodeMemoryX */
    xs_cl_nop_void,                 /* [32] EnqueueDwordsX */
    xs_cl_nop_void,                 /* [33] KickoffX */
};

HRESULT xs_cmd_list_create(struct xs_device *dev, UINT node_mask, D3D12_COMMAND_LIST_TYPE type,
        struct xs_cmd_alloc *alloc, struct xs_pso *init_pso, REFIID riid, void **out)
{
    struct xs_cmd_list *cl;
    D3D12_COMMAND_LIST_TYPE host_type = type;
    bool is_dma = ((UINT)type >= 4) || (riid && IsEqualGUID(riid, &XS_IID_ID3D12XboxDmaCommandList));
    const char *dedup = XS_GETENV("XS_GFX_ROOT_DEDUP");
    HRESULT hr;

    if (!out) return E_POINTER;
    if (dev->sparse) host_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    else if ((UINT)host_type >= 4) host_type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (host_type == D3D12_COMMAND_LIST_TYPE_COMPUTE && xs_single_queue_mode()) host_type = D3D12_COMMAND_LIST_TYPE_DIRECT;

    cl = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*cl));
    if (!cl) return E_OUTOFMEMORY;

    cl->hdr.m_pFunction = is_dma ? g_xs_dma_cl_vtbl : g_xs_gfx_cl_vtbl;
    cl->hdr.m_RefCount = 1;
    cl->m_Type = type;
    /* m_InlineBlock[0x550] is zeroed -> m_Putter == NULL forces out-of-line Monolithic 2.4 dispatch! */
    xs_priv_init(&cl->priv);
    cl->dev = dev;
    xs_device_addref(dev);
    cl->alloc = alloc;
    cl->cur_pso = init_pso;
    cl->host_type = host_type;
    cl->gfx_root_dedup = !dedup || strcmp(dedup, "0");

    if (alloc)
    {
        if (alloc->host_type != host_type)
        {
            xs_cl_Release(cl);
            return E_INVALIDARG;
        }
        hr = xs_device_open_host_list(dev, host_type, alloc, init_pso ? init_pso->host_pso : NULL,
                &cl->host_recording);
        if (SUCCEEDED(hr))
        {
            cl->host_cl = cl->host_recording->list;
            cl->is_recording = true;
        }
    }
    else
    {
        hr = xs_device_open_host_list(dev, host_type, NULL, NULL, &cl->host_recording);
        if (SUCCEEDED(hr))
        {
            cl->host_cl = cl->host_recording->list;
            xs_host_list_close(cl->host_recording);
            xs_host_list_release_alloc(cl->host_recording);
        }
    }

    if (FAILED(hr))
    {
        xs_cl_Release(cl);
        return hr;
    }

    TRACE("Created Scarlett command list %p (type=%u, dma=%d, host=%p)\n", cl, type, is_dma, cl->host_cl);
    *out = cl;
    return S_OK;
}

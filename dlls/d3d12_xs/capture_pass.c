/*
 * Optional pass-time evidence for PresentX captures.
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

#include <stdio.h>
#include "shader_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

#define XS_PASS_BUDGET (256u << 20)
#define XS_PASS_MAX_COPY (32u << 20)

struct xs_pass_copy
{
    LONG refs, published;
    ID3D12Resource *buffer;
    UINT size;
    char path[MAX_PATH], header[512];
};

void xs_pass_copy_ref(struct xs_pass_copy *copy)
{
    InterlockedIncrement(&copy->refs);
}

void xs_pass_copy_release(struct xs_pass_copy *copy)
{
    if (InterlockedDecrement(&copy->refs)) return;
    ID3D12Resource_Release(copy->buffer);
    free(copy);
}

/* The normal readback relay owns this record through the actual submission
 * fence, including list cuts, held lists and allocator reset. Never map at
 * Present, which may race command list execution on another queue. */
void xs_pass_copy_save(struct xs_pass_copy *copy)
{
    char temp[MAX_PATH];
    UINT len = strlen(copy->header);
    DWORD written;
    void *bytes;
    HANDLE file;
    bool ok = false;

    if (InterlockedExchange(&copy->published, 1)) return;
    if (FAILED(ID3D12Resource_Map(copy->buffer, 0, NULL, &bytes)))
    {
        WARN("CAPTURE_INCOMPLETE map %s\n", copy->path);
        return;
    }
    snprintf(temp, sizeof(temp), "%s.tmp", copy->path);
    file = CreateFileA(temp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE)
    {
        ok = WriteFile(file, copy->header, len, &written, NULL) && written == len
                && WriteFile(file, bytes, copy->size, &written, NULL) && written == copy->size;
        CloseHandle(file);
        if (!ok || !(ok = MoveFileA(temp, copy->path))) DeleteFileA(temp);
    }
    ID3D12Resource_Unmap(copy->buffer, 0, NULL);
    if (!ok) WARN("CAPTURE_INCOMPLETE save %s\n", copy->path);
}

static bool pass_matches(const char *p, UINT32 primary, UINT32 fragment)
{
    while (p && *p)
    {
        char *end;
        UINT32 value = strtoul(p, &end, 16);
        if (p == end || (*end && *end != ',')) break;
        if (value && (value == primary || value == fragment)) return true;
        p = *end ? end + 1 : end;
    }
    return false;
}

enum pass_capture_mode
{
    CAPTURE_NONE,
    CAPTURE_ARGUMENTS,
    CAPTURE_ALL,
};

static enum pass_capture_mode pass_mode(UINT32 primary, UINT32 fragment)
{
    if (pass_matches(XS_GETENV("XS_CAPTURE_PASSES"), primary, fragment)) return CAPTURE_ALL;
    if (pass_matches(XS_GETENV("XS_CAPTURE_ARGS"), primary, fragment)) return CAPTURE_ARGUMENTS;
    return CAPTURE_NONE;
}

bool xs_pass_selected(const struct xs_pso *pso)
{
    /* Keep selected draws separate even when only their arguments are requested. */
    return pso && pass_mode(xs_blob_tag(pso->is_compute ? &pso->cs : pso->is_mesh ? &pso->ms : &pso->vs),
            xs_blob_tag(&pso->ps)) != CAPTURE_NONE;
}

static void capture_resource(struct xs_cmd_list *cl, UINT32 event, const char *role,
        UINT table, UINT slot, ID3D12Resource *src, UINT64 offset, UINT64 size, UINT64 va,
        const struct xs_desc_entry *view)
{
    const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    const char *dir = XS_GETENV("XS_DUMP_DIR");
    struct xs_readback rec = {.kind = XS_RB_PASS};
    D3D12_RESOURCE_DESC rd = {0}, desc;
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, from = {0};
    struct xs_pass_copy *copy;
    UINT64 width;
    UINT rows = 0, pitch = 0;
    LONG used;
    int len;

    if (!src || !dir || strlen(dir) + 72 >= MAX_PATH || InterlockedIncrement(&cl->dev->capture_copies) > 512)
        goto skip;
    desc = ID3D12Resource_GetDesc(src);
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
    {
        if (!size || offset > desc.Width || size > desc.Width - offset) goto skip;
    }
    else
    {
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1) goto skip;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        ID3D12Device2_GetCopyableFootprints(cl->dev->host_dev, &desc, 0, 1, 0,
                &dst.PlacedFootprint, &rows, &width, &size);
        pitch = dst.PlacedFootprint.Footprint.RowPitch;
        if (!size || !rows || !pitch || width > pitch) goto skip;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.pResource = src;
    }
    if (size > XS_PASS_MAX_COPY) goto skip;
    do
    {
        used = ReadAcquire(&cl->dev->capture_bytes);
        if ((UINT64)used + size > XS_PASS_BUDGET) goto skip;
    } while (InterlockedCompareExchange(&cl->dev->capture_bytes, used + size, used) != used);
    if (!(copy = calloc(1, sizeof(*copy)))) goto skip;
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (size + 511) & ~(UINT64)511;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(ID3D12Device2_CreateCommittedResource(cl->dev->host_dev, &heap, 0, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&copy->buffer)))
    {
        free(copy);
        goto skip;
    }
    copy->refs = 1;
    copy->size = size;
    snprintf(copy->path, sizeof(copy->path), "%s\\pass-%u-%s-%u-%u.bin", dir, event, role, table, slot);
    len = snprintf(copy->header, sizeof(copy->header),
            "{\"version\":1,\"event\":%u,\"role\":\"%s\",\"table\":%u,\"slot\":%u,\"va\":\"%I64x\","
            "\"offset\":%I64u,\"size\":%u,\"width\":%I64u,\"height\":%u,\"pitch\":%u,\"rows\":%u,"
            "\"format\":%u,\"view\":%u,\"stride\":%u,\"generation\":%u,\"subresource\":0,\"resource\":\"%p\"}\n",
            event, role, table, slot, va, offset, copy->size, desc.Width, desc.Height, pitch, rows,
            desc.Format, view ? view->format : 0, view ? view->elem_stride : 0, view ? view->gen : 0, src);
    rec.capture = copy;
    if (len <= 0 || len >= sizeof(copy->header) || !xs_cl_push_readback(cl, &rec))
    {
        xs_pass_copy_release(copy);
        goto skip;
    }
    if (pitch)
    {
        dst.pResource = copy->buffer;
        ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &dst, 0, 0, 0, &from, NULL);
    }
    else
        ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, copy->buffer, 0, src, offset, size);
    WARN("CAPTURE_COPY event=%u role=%s table=%u slot=%u size=%u\n", event, role, table, slot, copy->size);
    return;
skip:
    WARN("CAPTURE_INCOMPLETE event=%u role=%s table=%u slot=%u bytes=%I64u src=%p offset=%I64u va=%I64x kind=%u records=%u stride=%u\n",
            event, role, table, slot, size, src, offset, va, view ? view->kind : 0,
            view ? view->buffer_records : 0, view ? view->elem_stride : 0);
}

void xs_pass_watch(struct xs_cmd_list *cl, const struct xs_resource *r, const char *role,
        UINT32 tag, UINT table, UINT slot)
{
    const char *watch = XS_GETENV("XS_CAPTURE_WATCH");
    unsigned int w, h, fmt;
    if (!watch || !r || !r->host_res || r->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || sscanf(watch, "%ux%u:%u", &w, &h, &fmt) != 3 || w != r->desc.Width
            || h != r->desc.Height || fmt != r->desc.Format)
        return;
    WARN("CAPTURE_WATCH f=%I64u cl=%p sh=%08x role=%s table=%u slot=%u va=%I64x resource=%p\n",
            cl->dev->dbg_present_count + 1, cl, tag, role, table, slot, r->xbox_va, r->host_res);
}

static void capture_tables(struct xs_cmd_list *cl, UINT32 event, bool after)
{
    const struct xs_pso *pso = cl->cur_pso;
    const struct xs_root_sig *rs = pso->is_compute ? cl->cur_cmp_rs : cl->cur_gfx_rs;
    UINT i, j;

    if (!rs) return;
    for (i = 0; i < min(rs->num_params, XS_PSO_MAX_TABLES); ++i)
    {
        const struct xs_desc_heap *heap = pso->is_compute ? cl->cmp_tbl_heap[i] : cl->gfx_tbl_heap[i];
        UINT32 base = pso->is_compute ? cl->cmp_tbl_idx[i] : cl->gfx_tbl_idx[i];
        UINT32 span = pso->table_slots_known ? pso->table_slot_max[i] : rs->params[i].table_sync_end;
        if (!heap || !heap->entries || rs->params[i].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE
                || base >= heap->desc.NumDescriptors) continue;
        span = min(span, heap->desc.NumDescriptors - base);
        span = min(span, XS_PSO_SLOT_WORDS * 64);
        for (j = 0; j < span; ++j)
        {
            const struct xs_desc_entry *entry = &heap->entries[base + j];
            struct xs_resource *r;
            ID3D12Resource *src;
            UINT64 off = 0, host, size;
            if (pso->table_slots_known && !(pso->table_slot_mask[i][j >> 6] & (1ull << (j & 63)))) continue;
            if (entry->kind != XS_DESC_UAV && (after || (entry->kind != XS_DESC_SRV && entry->kind != XS_DESC_CBV))) continue;
            r = entry->res ? entry->res : entry->explicit_owner;
            if (!event)
            {
                xs_pass_watch(cl, r, entry->kind == XS_DESC_UAV ? "uav" : "srv",
                        xs_blob_tag(pso->is_compute ? &pso->cs : &pso->ps), i, j);
                continue;
            }
            src = r ? r->host_res : NULL;
            size = entry->size_bytes;
            if (!r && !entry->staged_host_va && !entry->gpu_va && !size && !entry->buffer_records)
            {
                WARN("CAPTURE_UNBOUND event=%u role=%s table=%u slot=%u kind=%u\n",
                        event, after ? "out" : "in", i, j, entry->kind);
                continue;
            }
            if (entry->staged_host_va && entry->staged_host_va >= cl->dev->transient_gpu_va
                    && entry->staged_host_va - cl->dev->transient_gpu_va < cl->dev->transient_size)
            {
                src = cl->dev->transient_buf;
                off = entry->staged_host_va - cl->dev->transient_gpu_va;
                size = min(size, entry->staged_host_sz);
            }
            else if (r && src && r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
            {
                host = ID3D12Resource_GetGPUVirtualAddress(src);
                if (entry->gpu_va < r->xbox_va || r->host_va < host) src = NULL;
                else off = (r->host_va - host) + (entry->gpu_va - r->xbox_va);
                if (entry->kind == XS_DESC_UAV && entry->buffer_records)
                {
                    if (entry->typed_view.resource == src && entry->typed_view.count)
                    {
                        off = entry->typed_view.first_element * entry->elem_stride;
                        size = (UINT64)entry->typed_view.count * entry->elem_stride;
                    }
                    else
                        size = min((UINT64)entry->buffer_records * max(1u, entry->elem_stride), r->desc.Width);
                }
            }
            else if (!r && entry->staged_host_va)
            {
                UINT64 available;
                if ((src = xs_mirror_spill_backing(cl->dev, entry->staged_host_va, &off, &available)))
                    size = min(size, min(available, entry->staged_host_sz));
            }
            else if (r && entry->uav_twin_kind)
                src = entry->uav_twin_kind == 1 ? r->uav_depth_twin : r->uav_stencil_twin;
            capture_resource(cl, event, after ? "out" : "in", i, j, src, off, size,
                    entry->gpu_va ? entry->gpu_va : r ? r->xbox_va : 0, entry);
        }
    }
}

static void vertex_switch(struct xs_cmd_list *cl, bool enable)
{
    ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, cl->dev->diag_buf,
            4ull * XS_DIAG_WORDS, cl->dev->capture_switch, enable ? 0 : 8, 8);
}

UINT32 xs_pass_begin(struct xs_cmd_list *cl, const char *op, ID3D12Resource *args,
        UINT64 offset, UINT32 bytes, UINT32 x, UINT32 y, UINT32 z)
{
    static LONG seq;
    struct xs_pso *pso = cl->cur_pso;
    enum pass_capture_mode mode;
    const UINT32 *ud;
    UINT32 primary, fragment, event, i;
    char data[64 * 8 + 1];

    if (!cl->dev->capture_present || !pso || !xs_waits_enabled() || cl->host_type == D3D12_COMMAND_LIST_TYPE_BUNDLE)
        return 0;
    primary = xs_blob_tag(pso->is_compute ? &pso->cs : pso->is_mesh ? &pso->ms : &pso->vs);
    fragment = xs_blob_tag(&pso->ps);
    if (XS_GETENV("XS_CAPTURE_WATCH"))
    {
        if (pso->table_slots_known) capture_tables(cl, 0, false);
        if (!pso->is_compute)
            for (i = 0; i < cl->dump_nrt; ++i)
                xs_pass_watch(cl, cl->dump_rt[i], "rt", fragment, 0, i);
    }
    mode = pass_mode(primary, fragment);
    if (mode == CAPTURE_NONE || (mode == CAPTURE_ARGUMENTS && !args)) return 0;
    event = InterlockedIncrement(&seq);
    ud = pso->is_compute ? cl->cmp_user_data : cl->gfx_user_data;
    for (i = 0; i < 64; ++i) snprintf(data + i * 8, 9, "%08x", ud[i]);
    WARN("CAPTURE_PASS f=%I64u event=%u id=%ld op=%s sh=%08x/%08x xyz=%u,%u,%u ud=%s\n",
            cl->dev->dbg_present_count + 1, event, xs_capture_guest_pso(pso), op, primary, fragment, x, y, z, data);
    xs_pass_barrier(cl);
    if (args) capture_resource(cl, event, "args", 0, 0, args, offset, bytes, 0, NULL);
    /* A small indirect argument record can share a pass with hundreds of
     * megabytes of attachments. Keep the pre-execution copy and its normal
     * fence, and return no event for post-draw capture in this mode. */
    if (mode == CAPTURE_ARGUMENTS)
    {
        xs_pass_barrier(cl);
        return 0;
    }
    /* For the many small mesh dispatches the export stream and arguments
     * alone are useful. Copying all attachments per dispatch exhausts the
     * frame budget before the consumer is reached. */
    if (!pso->is_mesh || !xs_shader_capture_vertices(primary))
        capture_tables(cl, event, false);
    if (!pso->is_compute && cl->dev->capture_switch && xs_shader_capture_vertices(primary))
        vertex_switch(cl, true);
    xs_pass_barrier(cl);
    return event;
}

void xs_pass_end(struct xs_cmd_list *cl, UINT32 event)
{
    const struct xs_pso *pso = cl->cur_pso;
    UINT i;

    xs_pass_barrier(cl);
    if (!pso->is_compute)
    {
        if (cl->dev->capture_switch && xs_shader_capture_vertices(xs_blob_tag(pso->is_mesh ? &pso->ms : &pso->vs)))
        {
            capture_resource(cl, event, pso->is_mesh ? "mesh" : "vertices", 0, 0, cl->dev->diag_buf,
                    4ull * XS_DIAG_WORDS, 4ull * (pso->is_mesh ? XS_MESH_WORDS : XS_VERTEX_WORDS), 0, NULL);
            xs_pass_barrier(cl);
            vertex_switch(cl, false);
            if (pso->is_mesh)
            {
                xs_pass_barrier(cl);
                return;
            }
        }
        if (cl->dump_ds)
            capture_resource(cl, event, "depth", 0, 0, cl->dump_ds->host_res, 0, 0, cl->dump_ds->xbox_va, NULL);
        for (i = 0; i < cl->dump_nrt; ++i)
            if (cl->dump_rt[i])
                capture_resource(cl, event, "rt", 0, i, cl->dump_rt[i]->host_res, 0, 0, cl->dump_rt[i]->xbox_va, NULL);
    }
    capture_tables(cl, event, true);
    xs_pass_barrier(cl);
}

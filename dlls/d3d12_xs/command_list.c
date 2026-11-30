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

#include "d3d12_xs_private.h"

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

static void write_cpu_va_u32(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va, UINT32 val)
{
    UINT64 off = 0;
    struct xs_resource *res;
    if (!va) return;
    res = xs_va_lookup(dev, va, &off);
    if (res && res->cpu_ptr && off + 4 <= res->size_bytes)
    {
        *(UINT32 *)((BYTE *)res->cpu_ptr + off) = val;
        if (res->mapped_upload_ptr && off + 4 <= res->desc.Width)
            *(UINT32 *)((BYTE *)res->mapped_upload_ptr + off) = val;
        res->cpu_dirty = true;
    }
    else if (va >= 0x10000ull && va < 0x0000800000000000ull)
    {
        /* May point to a fence gpu_va_mem or heap-backed CPU memory */
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((LPCVOID)(uintptr_t)va, &mbi, sizeof(mbi)) == sizeof(mbi)
                && mbi.State == MEM_COMMIT
                && (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)))
        {
            *(volatile UINT32 *)(uintptr_t)va = val;
        }
    }
}

static void write_cpu_va_u64(struct xs_device *dev, D3D12_GPU_VIRTUAL_ADDRESS va, UINT64 val)
{
    UINT64 off = 0;
    struct xs_resource *res;
    if (!va) return;
    res = xs_va_lookup(dev, va, &off);
    if (res && res->cpu_ptr && off + 8 <= res->size_bytes)
    {
        *(UINT64 *)((BYTE *)res->cpu_ptr + off) = val;
        if (res->mapped_upload_ptr && off + 8 <= res->desc.Width)
            *(UINT64 *)((BYTE *)res->mapped_upload_ptr + off) = val;
        res->cpu_dirty = true;
    }
    else if (va >= 0x10000ull && va < 0x0000800000000000ull)
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((LPCVOID)(uintptr_t)va, &mbi, sizeof(mbi)) == sizeof(mbi)
                && mbi.State == MEM_COMMIT
                && (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)))
        {
            *(volatile UINT64 *)(uintptr_t)va = val;
        }
    }
}

static bool ensure_host_pso_bound(struct xs_cmd_list *cl)
{
    ID3D12PipelineState *hp;
    if (!cl->host_cl || !cl->cur_pso) return false;
    hp = xs_pso_materialize(cl->cur_pso);
    if (!hp) return false;
    if (!cl->pso_bound_on_host)
    {
        ID3D12GraphicsCommandList6_SetPipelineState(cl->host_cl, hp);
        cl->pso_bound_on_host = true;
    }
    return true;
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
        if (cl->host_cl) ID3D12GraphicsCommandList6_Release(cl->host_cl);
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

static HRESULT WINAPI xs_cl_Close(struct xs_cmd_list *cl)
{
    cl->is_recording = false;
    return cl->host_cl ? ID3D12GraphicsCommandList6_Close(cl->host_cl) : S_OK;
}

static HRESULT WINAPI xs_cl_Reset(struct xs_cmd_list *cl, struct xs_cmd_alloc *alloc, struct xs_pso *init_pso)
{
    ID3D12PipelineState *host_pso = NULL;
    HRESULT hr;
    if (!alloc || !alloc->host_alloc) return E_INVALIDARG;
    cl->alloc = alloc;
    cl->cur_pso = init_pso;
    cl->cur_gfx_rs = NULL;
    cl->cur_cmp_rs = NULL;
    cl->bound_srv_heap = NULL;
    cl->bound_smp_heap = NULL;
    cl->gfx_ud_dirty = false;
    cl->cmp_ud_dirty = false;
    cl->pso_bound_on_host = false;
    memset(cl->gfx_user_data, 0, sizeof(cl->gfx_user_data));
    memset(cl->cmp_user_data, 0, sizeof(cl->cmp_user_data));

    if (init_pso && init_pso->host_pso)
    {
        host_pso = init_pso->host_pso;
        cl->pso_bound_on_host = true;
    }
    hr = cl->host_cl ? ID3D12GraphicsCommandList6_Reset(cl->host_cl, alloc->host_alloc, host_pso) : S_OK;
    if (SUCCEEDED(hr)) cl->is_recording = true;
    return hr;
}

static void WINAPI xs_cl_ClearState(struct xs_cmd_list *cl, struct xs_pso *pso)
{
    cl->cur_pso = pso;
    cl->cur_gfx_rs = NULL;
    cl->cur_cmp_rs = NULL;
    cl->bound_srv_heap = NULL;
    cl->bound_smp_heap = NULL;
    cl->pso_bound_on_host = false;
    if (cl->host_cl)
        ID3D12GraphicsCommandList6_ClearState(cl->host_cl, pso ? pso->host_pso : NULL);
}

static bool try_draw_rectlist(struct xs_cmd_list *cl, UINT vc, UINT ic, UINT sv, UINT si)
{
    const D3D12_VERTEX_BUFFER_VIEW *vb = &cl->cur_vbs[0];
    D3D12_GPU_VIRTUAL_ADDRESS src_va = cl->cur_vb_xbox_vas[0];
    UINT stride = vb->StrideInBytes;
    UINT nrects, out_bytes, r, e;
    const BYTE *src_base;
    BYTE *tmp;
    D3D12_VERTEX_BUFFER_VIEW exp_vb;
    D3D12_GPU_VIRTUAL_ADDRESS exp_va;
    MEMORY_BASIC_INFORMATION mbi;

    if (cl->cur_topology != 17u || vc < 3 || (vc % 3) != 0 || stride < 12 || stride > 256 || !src_va)
        return false;
    if ((UINT64)(sv + vc) * stride > vb->SizeInBytes)
        return false;

    src_base = (const BYTE *)(ULONG_PTR)src_va + (SIZE_T)sv * stride;
    if (VirtualQuery(src_base, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT)
        return false;

    nrects = vc / 3;
    out_bytes = nrects * 6u * stride;
    tmp = HeapAlloc(GetProcessHeap(), 0, out_bytes);
    if (!tmp) return false;

    for (r = 0; r < nrects; ++r)
    {
        const BYTE *v0 = src_base + (SIZE_T)(r * 3 + 0) * stride;
        const BYTE *v1 = src_base + (SIZE_T)(r * 3 + 1) * stride;
        const BYTE *v2 = src_base + (SIZE_T)(r * 3 + 2) * stride;
        const BYTE *vc_ptr, *va_ptr, *vb_ptr;
        BYTE v3[256];
        BYTE *dst = tmp + (SIZE_T)(r * 6) * stride;
        const float *p0 = (const float *)v0;
        const float *p1 = (const float *)v1;
        const float *p2 = (const float *)v2;
        float d0 = (p1[0] - p0[0]) * (p2[0] - p0[0]) + (p1[1] - p0[1]) * (p2[1] - p0[1]);
        float d1 = (p0[0] - p1[0]) * (p2[0] - p1[0]) + (p0[1] - p1[1]) * (p2[1] - p1[1]);
        float d2 = (p0[0] - p2[0]) * (p1[0] - p2[0]) + (p0[1] - p2[1]) * (p1[1] - p2[1]);
        const float *pc, *pa, *pb;
        float cross;
        if (d0 < 0.0f) d0 = -d0;
        if (d1 < 0.0f) d1 = -d1;
        if (d2 < 0.0f) d2 = -d2;

        /* Identify the right-angle corner vc_ptr so diagonal endpoints are va_ptr, vb_ptr
         * and missing 4th corner is v3 = va + vb - vc! */
        if (d1 <= d0 && d1 <= d2)      { vc_ptr = v1; va_ptr = v0; vb_ptr = v2; }
        else if (d2 <= d0 && d2 <= d1) { vc_ptr = v2; va_ptr = v0; vb_ptr = v1; }
        else                           { vc_ptr = v0; va_ptr = v1; vb_ptr = v2; }

        pc = (const float *)vc_ptr;
        pa = (const float *)va_ptr;
        pb = (const float *)vb_ptr;
        cross = (pa[0] - pc[0]) * (pb[1] - pc[1]) - (pa[1] - pc[1]) * (pb[0] - pc[0]);

        memcpy(v3, vc_ptr, stride);
        /* Extrapolate all FLOAT attributes in the PSO input layout: v3 = va + vb - vc */
        if (cl->cur_pso && cl->cur_pso->num_input_elems && cl->cur_pso->input_elems)
        {
            UINT run_off = 0;
            for (e = 0; e < cl->cur_pso->num_input_elems; ++e)
            {
                const D3D12_INPUT_ELEMENT_DESC *ie = &cl->cur_pso->input_elems[e];
                UINT off, nfloats = 0, elem_bytes = 0, k;
                if (ie->InputSlot != 0) continue;
                off = (ie->AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT) ? run_off : ie->AlignedByteOffset;
                switch (ie->Format)
                {
                case DXGI_FORMAT_R32G32B32A32_FLOAT: nfloats = 4; elem_bytes = 16; break;
                case DXGI_FORMAT_R32G32B32_FLOAT:    nfloats = 3; elem_bytes = 12; break;
                case DXGI_FORMAT_R32G32_FLOAT:       nfloats = 2; elem_bytes = 8;  break;
                case DXGI_FORMAT_R32_FLOAT:          nfloats = 1; elem_bytes = 4;  break;
                case DXGI_FORMAT_R8G8B8A8_UNORM:
                case DXGI_FORMAT_B8G8R8A8_UNORM:
                case DXGI_FORMAT_R8G8B8A8_UINT:
                case DXGI_FORMAT_R16G16_FLOAT:
                case DXGI_FORMAT_R16G16_UNORM:       elem_bytes = 4; break;
                case DXGI_FORMAT_R16G16B16A16_FLOAT:
                case DXGI_FORMAT_R16G16B16A16_UNORM: elem_bytes = 8; break;
                default:                             elem_bytes = 4; break;
                }
                for (k = 0; k < nfloats && off + (k + 1) * 4 <= stride; ++k)
                {
                    float fc = *(const float *)(vc_ptr + off + k * 4);
                    float fa = *(const float *)(va_ptr + off + k * 4);
                    float fb = *(const float *)(vb_ptr + off + k * 4);
                    *(float *)(v3 + off + k * 4) = fa + fb - fc;
                }
                run_off = off + elem_bytes;
            }
        }
        else
        {
            UINT k;
            for (k = 0; k < 3; ++k)
                *(float *)(v3 + k * 4) = pa[k] + pb[k] - pc[k];
        }

        /* Emit 2 clockwise triangles covering the full rectangle (vc, va, vb, v3) along diagonal (va, vb) */
        if (cross > 0.0f)
        {
            memcpy(dst + 0 * stride, vc_ptr, stride);
            memcpy(dst + 1 * stride, vb_ptr, stride);
            memcpy(dst + 2 * stride, va_ptr, stride);
            memcpy(dst + 3 * stride, va_ptr, stride);
            memcpy(dst + 4 * stride, vb_ptr, stride);
            memcpy(dst + 5 * stride, v3, stride);
        }
        else
        {
            memcpy(dst + 0 * stride, vc_ptr, stride);
            memcpy(dst + 1 * stride, va_ptr, stride);
            memcpy(dst + 2 * stride, vb_ptr, stride);
            memcpy(dst + 3 * stride, va_ptr, stride);
            memcpy(dst + 4 * stride, v3, stride);
            memcpy(dst + 5 * stride, vb_ptr, stride);
        }
    }

    exp_va = xs_stage_cpu_bytes(cl->dev, tmp, out_bytes);
    HeapFree(GetProcessHeap(), 0, tmp);
    if (!exp_va) return false;

    exp_vb.BufferLocation = exp_va;
    exp_vb.SizeInBytes = out_bytes;
    exp_vb.StrideInBytes = stride;
    ID3D12GraphicsCommandList6_IASetVertexBuffers(cl->host_cl, 0, 1, &exp_vb);
    ID3D12GraphicsCommandList6_DrawInstanced(cl->host_cl, nrects * 6u, ic, 0, si);
    ID3D12GraphicsCommandList6_IASetVertexBuffers(cl->host_cl, 0, 1, vb);
    return true;
}

static void WINAPI xs_cl_DrawInstanced(struct xs_cmd_list *cl, UINT vc, UINT ic, UINT sv, UINT si)
{
    if (ensure_host_pso_bound(cl))
    {
        if (cl->cur_topology == 17u && try_draw_rectlist(cl, vc, ic, sv, si))
            return;
        ID3D12GraphicsCommandList6_DrawInstanced(cl->host_cl, vc, ic, sv, si);
    }
}

static void WINAPI xs_cl_DrawIndexedInstanced(struct xs_cmd_list *cl, UINT ic, UINT inst, UINT si, INT bv, UINT sinst)
{
    if (ensure_host_pso_bound(cl))
        ID3D12GraphicsCommandList6_DrawIndexedInstanced(cl->host_cl, ic, inst, si, bv, sinst);
}

static void WINAPI xs_cl_Dispatch(struct xs_cmd_list *cl, UINT x, UINT y, UINT z)
{
    if (ensure_host_pso_bound(cl))
        ID3D12GraphicsCommandList6_Dispatch(cl->host_cl, x, y, z);
}

static void WINAPI xs_cl_CopyBufferRegion(struct xs_cmd_list *cl, struct xs_resource *dst, UINT64 doff,
        struct xs_resource *src, UINT64 soff, UINT64 bytes)
{
    if (cl->host_cl && dst && dst->host_res && src && src->host_res && bytes)
        ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, dst->host_res, doff, src->host_res, soff, bytes);
}

static void WINAPI xs_cl_CopyTextureRegion(struct xs_cmd_list *cl, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
{
    D3D12_TEXTURE_COPY_LOCATION d, s;
    if (!cl->host_cl || !dst || !src) return;
    d = *dst;
    s = *src;
    if (d.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        d.PlacedFootprint.Footprint.Format = xs_sanitize_format(d.PlacedFootprint.Footprint.Format);
    if (s.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        s.PlacedFootprint.Footprint.Format = xs_sanitize_format(s.PlacedFootprint.Footprint.Format);
    if (d.pResource) d.pResource = ((struct xs_resource *)d.pResource)->host_res;
    if (s.pResource) s.pResource = ((struct xs_resource *)s.pResource)->host_res;
    if (d.pResource && s.pResource)
        ID3D12GraphicsCommandList6_CopyTextureRegion(cl->host_cl, &d, x, y, z, &s, box);
}

static void WINAPI xs_cl_CopyResource(struct xs_cmd_list *cl, struct xs_resource *dst, struct xs_resource *src)
{
    if (cl->host_cl && dst && dst->host_res && src && src->host_res)
        ID3D12GraphicsCommandList6_CopyResource(cl->host_cl, dst->host_res, src->host_res);
}

static void WINAPI xs_cl_CopyTiles(struct xs_cmd_list *cl, struct xs_resource *r, const D3D12_TILED_RESOURCE_COORDINATE *c,
        const D3D12_TILE_REGION_SIZE *s, struct xs_resource *b, UINT64 off, D3D12_TILE_COPY_FLAGS fl) {}

static void WINAPI xs_cl_ResolveSubresource(struct xs_cmd_list *cl, struct xs_resource *dst, UINT ds,
        struct xs_resource *src, UINT ss, DXGI_FORMAT fmt)
{
    if (cl->host_cl && dst && dst->host_res && src && src->host_res)
        ID3D12GraphicsCommandList6_ResolveSubresource(cl->host_cl, dst->host_res, ds, src->host_res, ss, xs_sanitize_format(fmt));
}

static void WINAPI xs_cl_IASetPrimitiveTopology(struct xs_cmd_list *cl, D3D12_PRIMITIVE_TOPOLOGY topo)
{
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
    if (cl->host_cl && cnt && vp) ID3D12GraphicsCommandList6_RSSetViewports(cl->host_cl, cnt, vp);
}

static void WINAPI xs_cl_RSSetScissorRects(struct xs_cmd_list *cl, UINT cnt, const D3D12_RECT *r)
{
    if (cl->host_cl && cnt && r) ID3D12GraphicsCommandList6_RSSetScissorRects(cl->host_cl, cnt, r);
}

static void WINAPI xs_cl_OMSetBlendFactor(struct xs_cmd_list *cl, const FLOAT f[4])
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_OMSetBlendFactor(cl->host_cl, f);
}

static void WINAPI xs_cl_OMSetStencilRef(struct xs_cmd_list *cl, UINT ref)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_OMSetStencilRef(cl->host_cl, ref);
}

static void WINAPI xs_cl_SetPipelineState(struct xs_cmd_list *cl, struct xs_pso *pso)
{
    cl->cur_pso = pso;
    cl->pso_bound_on_host = false;
    if (cl->host_cl && pso && pso->host_pso)
    {
        ID3D12GraphicsCommandList6_SetPipelineState(cl->host_cl, pso->host_pso);
        cl->pso_bound_on_host = true;
    }
}

static UINT32 WINAPI xs_cl_ResourceBarrier(struct xs_cmd_list *cl, UINT num, const D3D12_RESOURCE_BARRIER *barriers)
{
    D3D12_RESOURCE_BARRIER stack_b[16];
    D3D12_RESOURCE_BARRIER *hb = stack_b;
    UINT i, out_n = 0;

    if (!cl->host_cl || !num || !barriers) return 0;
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
            if (b.Transition.StateBefore == b.Transition.StateAfter) continue;
            xr->current_state = b.Transition.StateAfter;
            hb[out_n++] = b;
        }
        else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
        {
            struct xs_resource *xr = (struct xs_resource *)b.UAV.pResource;
            b.UAV.pResource = xr ? xr->host_res : NULL;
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
    if (hb != stack_b) HeapFree(GetProcessHeap(), 0, hb);
    return 0;
}

static void WINAPI xs_cl_ExecuteBundle(struct xs_cmd_list *cl, struct xs_cmd_list *b)
{
    if (cl->host_cl && b && b->host_cl)
        ID3D12GraphicsCommandList6_ExecuteBundle(cl->host_cl, (ID3D12GraphicsCommandList *)b->host_cl);
}

static void WINAPI xs_cl_BeginQuery(struct xs_cmd_list *cl, struct xs_query_heap *qh, D3D12_QUERY_TYPE t, UINT idx)
{
    if (cl->host_cl && qh && qh->host_qh) ID3D12GraphicsCommandList6_BeginQuery(cl->host_cl, qh->host_qh, t, idx);
}

static void WINAPI xs_cl_EndQuery(struct xs_cmd_list *cl, struct xs_query_heap *qh, D3D12_QUERY_TYPE t, UINT idx)
{
    if (cl->host_cl && qh && qh->host_qh) ID3D12GraphicsCommandList6_EndQuery(cl->host_cl, qh->host_qh, t, idx);
}

static void WINAPI xs_cl_ResolveQueryData(struct xs_cmd_list *cl, struct xs_query_heap *qh, D3D12_QUERY_TYPE t,
        UINT start, UINT cnt, struct xs_resource *dst, UINT64 off)
{
    if (cl->host_cl && qh && qh->host_qh && dst && dst->host_res)
        ID3D12GraphicsCommandList6_ResolveQueryData(cl->host_cl, qh->host_qh, t, start, cnt, dst->host_res, off);
}

static void WINAPI xs_cl_SetPredication(struct xs_cmd_list *cl, struct xs_resource *b, UINT64 off, D3D12_PREDICATION_OP op)
{
    if (cl->host_cl)
        ID3D12GraphicsCommandList6_SetPredication(cl->host_cl, b ? b->host_res : NULL, off, op);
}

static void WINAPI xs_cl_SetDescriptorHeaps(struct xs_cmd_list *cl, UINT num, struct xs_desc_heap *const *heaps)
{
    ID3D12DescriptorHeap *host_heaps[2];
    UINT i, n = 0;
    if (!cl->host_cl || !heaps) return;
    for (i = 0; i < num && n < 2; ++i)
    {
        if (!heaps[i] || !heaps[i]->host_heap) continue;
        if (heaps[i]->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) cl->bound_srv_heap = heaps[i];
        else if (heaps[i]->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) cl->bound_smp_heap = heaps[i];
        host_heaps[n++] = heaps[i]->host_heap;
    }
    if (n) ID3D12GraphicsCommandList6_SetDescriptorHeaps(cl->host_cl, n, host_heaps);
}

static void WINAPI xs_cl_SetComputeRootSignature(struct xs_cmd_list *cl, struct xs_root_sig *rs)
{
    cl->cur_cmp_rs = rs;
    if (cl->host_cl && rs && rs->host_rs)
        ID3D12GraphicsCommandList6_SetComputeRootSignature(cl->host_cl, rs->host_rs);
}

static void WINAPI xs_cl_SetGraphicsRootSignature(struct xs_cmd_list *cl, struct xs_root_sig *rs)
{
    cl->cur_gfx_rs = rs;
    if (cl->host_cl && rs && rs->host_rs)
        ID3D12GraphicsCommandList6_SetGraphicsRootSignature(cl->host_cl, rs->host_rs);
}

static void WINAPI xs_cl_SetComputeRootDescriptorTable(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h)
{
    struct xs_desc_heap *dh = NULL;
    D3D12_GPU_DESCRIPTOR_HANDLE hh;
    UINT32 desc_idx = 0;
    if (xs_desc_resolve_gpu(cl->dev, h, &dh, &desc_idx, &hh))
    {
        if (dh) xs_desc_sync_range(cl->dev, dh, desc_idx, 32);
        record_user_data_const(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, 0, 1, &desc_idx);
        if (cl->host_cl)
            ID3D12GraphicsCommandList6_SetComputeRootDescriptorTable(cl->host_cl, idx, hh);
    }
}

static void WINAPI xs_cl_SetGraphicsRootDescriptorTable(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h)
{
    struct xs_desc_heap *dh = NULL;
    D3D12_GPU_DESCRIPTOR_HANDLE hh;
    UINT32 desc_idx = 0;
    if (xs_desc_resolve_gpu(cl->dev, h, &dh, &desc_idx, &hh))
    {
        if (dh) xs_desc_sync_range(cl->dev, dh, desc_idx, 16);
        record_user_data_const(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, 0, 1, &desc_idx);
        if (cl->host_cl)
            ID3D12GraphicsCommandList6_SetGraphicsRootDescriptorTable(cl->host_cl, idx, hh);
    }
}

static void WINAPI xs_cl_SetComputeRoot32BitConstant(struct xs_cmd_list *cl, UINT idx, UINT data, UINT off)
{
    record_user_data_const(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, off, 1, &data);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRoot32BitConstant(cl->host_cl, idx, data, off);
}

static void WINAPI xs_cl_SetGraphicsRoot32BitConstant(struct xs_cmd_list *cl, UINT idx, UINT data, UINT off)
{
    record_user_data_const(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, off, 1, &data);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetGraphicsRoot32BitConstant(cl->host_cl, idx, data, off);
}

static void WINAPI xs_cl_SetComputeRoot32BitConstants(struct xs_cmd_list *cl, UINT idx, UINT n, const void *d, UINT off)
{
    if (!d || !n) return;
    record_user_data_const(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, off, n, (const UINT32 *)d);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRoot32BitConstants(cl->host_cl, idx, n, d, off);
}

static void WINAPI xs_cl_SetGraphicsRoot32BitConstants(struct xs_cmd_list *cl, UINT idx, UINT n, const void *d, UINT off)
{
    if (!d || !n) return;
    record_user_data_const(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, off, n, (const UINT32 *)d);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetGraphicsRoot32BitConstants(cl->host_cl, idx, n, d, off);
}

static void WINAPI xs_cl_SetComputeRootCBV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva = xs_va_to_host(cl->dev, va);
    record_user_data_u64(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, hva);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRootConstantBufferView(cl->host_cl, idx, hva);
}

static void WINAPI xs_cl_SetGraphicsRootCBV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva = xs_va_to_host(cl->dev, va);
    record_user_data_u64(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, hva);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetGraphicsRootConstantBufferView(cl->host_cl, idx, hva);
}

static void WINAPI xs_cl_SetComputeRootSRV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva = xs_va_to_host(cl->dev, va);
    record_user_data_u64(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, hva);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(cl->host_cl, idx, hva);
}

static void WINAPI xs_cl_SetGraphicsRootSRV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva = xs_va_to_host(cl->dev, va);
    record_user_data_u64(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, hva);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetGraphicsRootShaderResourceView(cl->host_cl, idx, hva);
}

static void WINAPI xs_cl_SetComputeRootUAV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva = xs_va_to_host_uav(cl->dev, va);
    record_user_data_u64(cl->cur_cmp_rs, cl->cmp_user_data, &cl->cmp_ud_dirty, idx, hva);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(cl->host_cl, idx, hva);
}

static void WINAPI xs_cl_SetGraphicsRootUAV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    D3D12_GPU_VIRTUAL_ADDRESS hva = xs_va_to_host_uav(cl->dev, va);
    record_user_data_u64(cl->cur_gfx_rs, cl->gfx_user_data, &cl->gfx_ud_dirty, idx, hva);
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetGraphicsRootUnorderedAccessView(cl->host_cl, idx, hva);
}

static void WINAPI xs_cl_IASetIndexBuffer(struct xs_cmd_list *cl, const D3D12_INDEX_BUFFER_VIEW *v)
{
    if (!cl->host_cl) return;
    if (v)
    {
        D3D12_INDEX_BUFFER_VIEW hv = *v;
        hv.BufferLocation = xs_va_to_host_sized(cl->dev, v->BufferLocation, v->SizeInBytes);
        ID3D12GraphicsCommandList6_IASetIndexBuffer(cl->host_cl, &hv);
    }
    else
        ID3D12GraphicsCommandList6_IASetIndexBuffer(cl->host_cl, NULL);
}

static void WINAPI xs_cl_IASetVertexBuffers(struct xs_cmd_list *cl, UINT start, UINT num, const D3D12_VERTEX_BUFFER_VIEW *views)
{
    D3D12_VERTEX_BUFFER_VIEW hv[16];
    UINT i;
    if (!cl->host_cl || !num) return;
    if (!views) { ID3D12GraphicsCommandList6_IASetVertexBuffers(cl->host_cl, start, num, NULL); return; }
    if (num > 16) num = 16;
    for (i = 0; i < num; ++i)
    {
        hv[i] = views[i];
        hv[i].BufferLocation = xs_va_to_host_sized(cl->dev, views[i].BufferLocation, views[i].SizeInBytes);
        if (start + i < 16)
        {
            cl->cur_vbs[start + i] = hv[i];
            cl->cur_vb_xbox_vas[start + i] = views[i].BufferLocation;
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
    UINT i;
    if (!cl->host_cl) return;
    if (num_rt > 8) num_rt = 8;
    if (num_rt && rts)
    {
        if (single_range)
        {
            if (xs_desc_resolve_cpu(cl->dev, rts[0], NULL, NULL, &host_rts[0]))
            {
                if (dsv && xs_desc_resolve_cpu(cl->dev, *dsv, NULL, NULL, &host_dsv)) pdsv = &host_dsv;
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
    if (dsv && xs_desc_resolve_cpu(cl->dev, *dsv, NULL, NULL, &host_dsv)) pdsv = &host_dsv;
    ID3D12GraphicsCommandList6_OMSetRenderTargets(cl->host_cl, num_rt, num_rt ? host_rts : NULL, FALSE, pdsv);
}

static void WINAPI xs_cl_ClearDSV(struct xs_cmd_list *cl, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS fl,
        FLOAT depth, UINT8 stencil, UINT nr, const D3D12_RECT *r)
{
    D3D12_CPU_DESCRIPTOR_HANDLE hd;
    if (cl->host_cl && xs_desc_resolve_cpu(cl->dev, dsv, NULL, NULL, &hd))
        ID3D12GraphicsCommandList6_ClearDepthStencilView(cl->host_cl, hd, fl, depth, stencil, nr, r);
}

static void WINAPI xs_cl_ClearRTV(struct xs_cmd_list *cl, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT rgba[4],
        UINT nr, const D3D12_RECT *r)
{
    D3D12_CPU_DESCRIPTOR_HANDLE hr;
    if (cl->host_cl && xs_desc_resolve_cpu(cl->dev, rtv, NULL, NULL, &hr))
        ID3D12GraphicsCommandList6_ClearRenderTargetView(cl->host_cl, hr, rgba, nr, r);
}

static void WINAPI xs_cl_ClearUAVUint(struct xs_cmd_list *cl, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
        struct xs_resource *r, const UINT v[4], UINT nr, const D3D12_RECT *rects)
{
    D3D12_GPU_DESCRIPTOR_HANDLE hg;
    D3D12_CPU_DESCRIPTOR_HANDLE hc;
    if (cl->host_cl && r && r->host_res && xs_desc_resolve_gpu(cl->dev, g, NULL, NULL, &hg)
            && xs_desc_resolve_cpu(cl->dev, c, NULL, NULL, &hc))
        ID3D12GraphicsCommandList6_ClearUnorderedAccessViewUint(cl->host_cl, hg, hc, r->host_res, v, nr, rects);
}

static void WINAPI xs_cl_ClearUAVFloat(struct xs_cmd_list *cl, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
        struct xs_resource *r, const FLOAT v[4], UINT nr, const D3D12_RECT *rects)
{
    D3D12_GPU_DESCRIPTOR_HANDLE hg;
    D3D12_CPU_DESCRIPTOR_HANDLE hc;
    if (cl->host_cl && r && r->host_res && xs_desc_resolve_gpu(cl->dev, g, NULL, NULL, &hg)
            && xs_desc_resolve_cpu(cl->dev, c, NULL, NULL, &hc))
        ID3D12GraphicsCommandList6_ClearUnorderedAccessViewFloat(cl->host_cl, hg, hc, r->host_res, v, nr, rects);
}

static void WINAPI xs_cl_DiscardResource(struct xs_cmd_list *cl, struct xs_resource *r, const D3D12_DISCARD_REGION *d)
{
    if (cl->host_cl && r && r->host_res)
        ID3D12GraphicsCommandList6_DiscardResource(cl->host_cl, r->host_res, d);
}

static void WINAPI xs_cl_ExecuteIndirect(struct xs_cmd_list *cl, struct xs_cmd_sig *sig, UINT max_cnt,
        struct xs_resource *arg, UINT64 aoff, struct xs_resource *cnt, UINT64 coff)
{
    if (ensure_host_pso_bound(cl) && sig && sig->host_sig && arg && arg->host_res)
        ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, sig->host_sig, max_cnt, arg->host_res, aoff,
                cnt ? cnt->host_res : NULL, coff);
}

/* ============================================================================
 * Xbox Extensions [62..106] & GraphicsCommandList1..8 [107..149]
 * ============================================================================ */

static void WINAPI xs_cl_CopyMemoryToMemoryX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst_va,
        D3D12_GPU_VIRTUAL_ADDRESS src_va, UINT64 size_bytes, UINT flags)
{
    UINT64 dst_off = 0, src_off = 0;
    struct xs_resource *dst_r, *src_r;
    if (!dst_va || !src_va || !size_bytes) return;

    dst_r = xs_va_lookup(cl->dev, dst_va, &dst_off);
    src_r = xs_va_lookup(cl->dev, src_va, &src_off);

    if (cl->host_cl && dst_r && dst_r->host_res && src_r && src_r->host_res
            && dst_r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
            && src_r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
            && dst_off + size_bytes <= dst_r->desc.Width
            && src_off + size_bytes <= src_r->desc.Width)
    {
        ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl,
                dst_r->host_res, dst_off, src_r->host_res, src_off, size_bytes);
    }

    if (dst_r && dst_r->cpu_ptr && src_r && src_r->cpu_ptr
            && dst_off + size_bytes <= dst_r->size_bytes
            && src_off + size_bytes <= src_r->size_bytes)
    {
        memcpy((BYTE *)dst_r->cpu_ptr + dst_off, (const BYTE *)src_r->cpu_ptr + src_off, (SIZE_T)size_bytes);
        dst_r->cpu_dirty = true;
    }
}

static void WINAPI xs_cl_FillMemoryWith32BitValueX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst_va,
        UINT64 size_bytes, UINT val, UINT flags)
{
    UINT64 off = 0, i;
    struct xs_resource *dst_r;
    if (!dst_va || size_bytes < 4) return;
    dst_r = xs_va_lookup(cl->dev, dst_va, &off);
    if (dst_r && dst_r->cpu_ptr && off + size_bytes <= dst_r->size_bytes)
    {
        UINT32 *p = (UINT32 *)((BYTE *)dst_r->cpu_ptr + off);
        for (i = 0; i < size_bytes / 4; ++i) p[i] = val;
        if (dst_r->mapped_upload_ptr && off + size_bytes <= dst_r->desc.Width)
            memcpy((BYTE *)dst_r->mapped_upload_ptr + off, p, (SIZE_T)size_bytes);
        dst_r->cpu_dirty = true;
    }
}

static void WINAPI xs_cl_FillMemoryWith64BitValueX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst_va,
        UINT64 size_bytes, UINT64 val, UINT flags)
{
    UINT64 off = 0, i;
    struct xs_resource *dst_r;
    if (!dst_va || size_bytes < 8) return;
    dst_r = xs_va_lookup(cl->dev, dst_va, &off);
    if (dst_r && dst_r->cpu_ptr && off + size_bytes <= dst_r->size_bytes)
    {
        UINT64 *p = (UINT64 *)((BYTE *)dst_r->cpu_ptr + off);
        for (i = 0; i < size_bytes / 8; ++i) p[i] = val;
        if (dst_r->mapped_upload_ptr && off + size_bytes <= dst_r->desc.Width)
            memcpy((BYTE *)dst_r->mapped_upload_ptr + off, p, (SIZE_T)size_bytes);
        dst_r->cpu_dirty = true;
    }
}

static void WINAPI xs_cl_FillMemoryWith128BitValueX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst_va,
        UINT64 size_bytes, UINT val[4], UINT flags)
{
    UINT64 off = 0, i;
    struct xs_resource *dst_r;
    if (!dst_va || !val || size_bytes < 16) return;
    dst_r = xs_va_lookup(cl->dev, dst_va, &off);
    if (dst_r && dst_r->cpu_ptr && off + size_bytes <= dst_r->size_bytes)
    {
        UINT32 *p = (UINT32 *)((BYTE *)dst_r->cpu_ptr + off);
        for (i = 0; i < size_bytes / 16; ++i)
        {
            p[i * 4 + 0] = val[0];
            p[i * 4 + 1] = val[1];
            p[i * 4 + 2] = val[2];
            p[i * 4 + 3] = val[3];
        }
        if (dst_r->mapped_upload_ptr && off + size_bytes <= dst_r->desc.Width)
            memcpy((BYTE *)dst_r->mapped_upload_ptr + off, p, (SIZE_T)size_bytes);
        dst_r->cpu_dirty = true;
    }
}

static void WINAPI xs_cl_OMSetDepthBoundsX(struct xs_cmd_list *cl, FLOAT min_z, FLOAT max_z)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_OMSetDepthBounds(cl->host_cl, min_z, max_z);
}

static void WINAPI xs_cl_Write32BitValueBOPX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT val, UINT flush, UINT flags)
{
    write_cpu_va_u32(cl->dev, dst, val);
}

static void WINAPI xs_cl_Write64BitValueBOPX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT64 val, UINT flush, UINT flags)
{
    write_cpu_va_u64(cl->dev, dst, val);
}

static void WINAPI xs_cl_Write32BitValueTOPX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT val, UINT flags)
{
    write_cpu_va_u32(cl->dev, dst, val);
}

static void WINAPI xs_cl_Write64BitValueTOPX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT64 val, UINT flags)
{
    write_cpu_va_u64(cl->dev, dst, val);
}

static void WINAPI xs_cl_Write32BitValueBOSX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT val, UINT stage)
{
    write_cpu_va_u32(cl->dev, dst, val);
}

static void WINAPI xs_cl_Write32BitValueBOP2X(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT val, UINT sf, UINT cf, UINT wf)
{
    write_cpu_va_u32(cl->dev, dst, val);
}

static void WINAPI xs_cl_Write64BitValueBOP2X(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        UINT64 val, UINT sf, UINT cf, UINT wf)
{
    write_cpu_va_u64(cl->dev, dst, val);
}

static void WINAPI xs_cl_DispatchX(struct xs_cmd_list *cl, UINT x, UINT y, UINT z, UINT fl)
{
    xs_cl_Dispatch(cl, x, y, z);
}

static void WINAPI xs_cl_DrawIndexedX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS ib_va,
        DXGI_FORMAT fmt, UINT idx_cnt, UINT idx_off)
{
    D3D12_INDEX_BUFFER_VIEW ibv;
    UINT stride = (fmt == DXGI_FORMAT_R32_UINT) ? 4u : 2u;
    if (!cl->host_cl) return;
    ibv.SizeInBytes = (idx_off + idx_cnt) * stride;
    ibv.BufferLocation = xs_va_to_host_sized(cl->dev, ib_va, ibv.SizeInBytes);
    ibv.Format = fmt;
    ID3D12GraphicsCommandList6_IASetIndexBuffer(cl->host_cl, &ibv);
    xs_cl_DrawIndexedInstanced(cl, idx_cnt, 1, idx_off, 0, 0);
}

static void WINAPI xs_cl_CopyTextureRegionX(struct xs_cmd_list *cl, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box, UINT flags)
{
    xs_cl_CopyTextureRegion(cl, dst, x, y, z, src, box);
}

static void WINAPI xs_cl_CopyResourceX(struct xs_cmd_list *cl, struct xs_resource *dst,
        struct xs_resource *src, UINT flags)
{
    xs_cl_CopyResource(cl, dst, src);
}

static void WINAPI xs_cl_DispatchMeshX(struct xs_cmd_list *cl, UINT x, UINT64 fl, UINT64 ind, UINT64 pay)
{
    if (ensure_host_pso_bound(cl))
        ID3D12GraphicsCommandList6_DispatchMesh(cl->host_cl, x, 1, 1);
}

static void WINAPI xs_cl_AtomicCopyBufferUINT(struct xs_cmd_list *cl, struct xs_resource *dst, UINT64 doff,
        struct xs_resource *src, UINT64 soff, UINT deps, void *const *dep_res, const void *dep_ranges)
{
    xs_cl_CopyBufferRegion(cl, dst, doff, src, soff, 4);
}

static void WINAPI xs_cl_AtomicCopyBufferUINT64(struct xs_cmd_list *cl, struct xs_resource *dst, UINT64 doff,
        struct xs_resource *src, UINT64 soff, UINT deps, void *const *dep_res, const void *dep_ranges)
{
    xs_cl_CopyBufferRegion(cl, dst, doff, src, soff, 8);
}

static void WINAPI xs_cl_OMSetDepthBounds(struct xs_cmd_list *cl, FLOAT min_z, FLOAT max_z)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_OMSetDepthBounds(cl->host_cl, min_z, max_z);
}

static void WINAPI xs_cl_SetSamplePositions(struct xs_cmd_list *cl, UINT ns, UINT np, D3D12_SAMPLE_POSITION *pos)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetSamplePositions(cl->host_cl, ns, np, pos);
}

static void WINAPI xs_cl_ResolveSubresourceRegion(struct xs_cmd_list *cl, struct xs_resource *dst, UINT ds,
        UINT dx, UINT dy, struct xs_resource *src, UINT ss, D3D12_RECT *srect, DXGI_FORMAT fmt, D3D12_RESOLVE_MODE mode)
{
    if (cl->host_cl && dst && dst->host_res && src && src->host_res)
        ID3D12GraphicsCommandList6_ResolveSubresourceRegion(cl->host_cl, dst->host_res, ds, dx, dy,
                src->host_res, ss, srect, xs_sanitize_format(fmt), mode);
}

static void WINAPI xs_cl_SetViewInstanceMask(struct xs_cmd_list *cl, UINT mask)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetViewInstanceMask(cl->host_cl, mask);
}

static void WINAPI xs_cl_WriteBufferImmediate(struct xs_cmd_list *cl, UINT count,
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *params, const D3D12_WRITEBUFFERIMMEDIATE_MODE *modes)
{
    UINT i;
    if (!params || !count) return;
    for (i = 0; i < count; ++i)
        write_cpu_va_u32(cl->dev, params[i].Dest, params[i].Value);
}

static void WINAPI xs_cl_BeginRenderPass(struct xs_cmd_list *cl, UINT num_rt,
        const D3D12_RENDER_PASS_RENDER_TARGET_DESC *rts, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *ds,
        D3D12_RENDER_PASS_FLAGS flags)
{
    D3D12_RENDER_PASS_RENDER_TARGET_DESC hrts[8];
    D3D12_RENDER_PASS_DEPTH_STENCIL_DESC hds;
    const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *pds = NULL;
    UINT i;

    if (!cl->host_cl) return;
    if (num_rt > 8) num_rt = 8;
    for (i = 0; i < num_rt && rts; ++i)
    {
        hrts[i] = rts[i];
        xs_desc_resolve_cpu(cl->dev, rts[i].cpuDescriptor, NULL, NULL, &hrts[i].cpuDescriptor);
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
    if (cl->host_cl) ID3D12GraphicsCommandList6_EndRenderPass(cl->host_cl);
}

static void WINAPI xs_cl_RSSetShadingRate(struct xs_cmd_list *cl, D3D12_SHADING_RATE rate,
        const D3D12_SHADING_RATE_COMBINER *comb)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_RSSetShadingRate(cl->host_cl, rate, comb);
}

static void WINAPI xs_cl_RSSetShadingRateImage(struct xs_cmd_list *cl, struct xs_resource *img)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_RSSetShadingRateImage(cl->host_cl, img ? img->host_res : NULL);
}

static void WINAPI xs_cl_DispatchMesh(struct xs_cmd_list *cl, UINT x, UINT y, UINT z)
{
    if (ensure_host_pso_bound(cl))
        ID3D12GraphicsCommandList6_DispatchMesh(cl->host_cl, x, y, z);
}

static HRESULT WINAPI xs_cl_ResetX(struct xs_cmd_list *cl, struct xs_cmd_alloc *a, struct xs_pso *p, UINT fl)
{
    return xs_cl_Reset(cl, a, p);
}

static void WINAPI xs_cl_ResourceBarrierX(struct xs_cmd_list *cl, UINT n, const D3D12_RESOURCE_BARRIER *b,
        UINT fl, void *act)
{
    xs_cl_ResourceBarrier(cl, n, b);
    if (act) memset(act, 0, 16);
}

/* [146] Enhanced Barriers -> Legacy Transition + UAV barriers for host vkd3d */
static void WINAPI xs_cl_Barrier(struct xs_cmd_list *cl, UINT32 num_groups, const D3D12_BARRIER_GROUP *groups)
{
    UINT32 g, i;
    if (!cl->host_cl || !num_groups || !groups) return;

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
            for (i = 0; i < groups[g].NumBarriers; ++i)
            {
                const D3D12_BUFFER_BARRIER *bb = &groups[g].pBufferBarriers[i];
                struct xs_resource *xr = (struct xs_resource *)bb->pResource;
                D3D12_RESOURCE_BARRIER uav = {0};
                uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                uav.UAV.pResource = xr ? xr->host_res : NULL;
                ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &uav);
            }
        }
        else if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[g].pTextureBarriers)
        {
            for (i = 0; i < groups[g].NumBarriers; ++i)
            {
                const D3D12_TEXTURE_BARRIER *tb = &groups[g].pTextureBarriers[i];
                struct xs_resource *xr = (struct xs_resource *)tb->pResource;
                D3D12_RESOURCE_STATES sb, sa;
                if (!xr || !xr->host_res) continue;
                sb = xs_barrier_layout_to_state(tb->LayoutBefore);
                sa = xs_barrier_layout_to_state(tb->LayoutAfter);
                if (sb != sa)
                {
                    D3D12_RESOURCE_BARRIER b = {0};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = xr->host_res;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = sb;
                    b.Transition.StateAfter = sa;
                    xr->current_state = sa;
                    ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &b);
                }
                else
                {
                    D3D12_RESOURCE_BARRIER uav = {0};
                    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uav.UAV.pResource = xr->host_res;
                    ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, 1, &uav);
                }
            }
        }
    }
}

static void WINAPI xs_cl_OMSetFrontAndBackStencilRef(struct xs_cmd_list *cl, UINT front, UINT back)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_OMSetStencilRef(cl->host_cl, front);
}

static void * WINAPI xs_cl_AllocateFromCommandAllocatorX(struct xs_cmd_list *cl, UINT size, UINT align)
{
    UINT32 off;
    if (!cl->alloc || !size) return NULL;
    if (!align) align = 16;
    if (!cl->alloc->scratch_pool)
    {
        cl->alloc->scratch_cap = 4 * 1024 * 1024;
        cl->alloc->scratch_pool = VirtualAlloc(NULL, cl->alloc->scratch_cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!cl->alloc->scratch_pool) return NULL;
    }
    off = (cl->alloc->scratch_used + align - 1) & ~(align - 1);
    if (off + size > cl->alloc->scratch_cap) return NULL;
    cl->alloc->scratch_used = off + size;
    return cl->alloc->scratch_pool + off;
}

static HRESULT WINAPI xs_dma_LZDecompressMemoryX(struct xs_cmd_list *cl, D3D12_GPU_VIRTUAL_ADDRESS dst,
        D3D12_GPU_VIRTUAL_ADDRESS src, UINT64 src_bytes)
{
    FIXME("DMA LZDecompressMemoryX(dst=%#I64x, src=%#I64x, bytes=%#I64x) stub\n", dst, src, src_bytes);
    return S_OK;
}

static void WINAPI xs_cl_nop_void(struct xs_cmd_list *cl) {}
static UINT64 WINAPI xs_cl_nop_u64(struct xs_cmd_list *cl) { return 0; }
static HRESULT WINAPI xs_cl_nop_hr(struct xs_cmd_list *cl) { return S_OK; }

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
    xs_cl_nop_void,                        /* [ 69] FlushPipelineX */
    xs_cl_OMSetDepthBoundsX,               /* [ 70] +0x230 */
    xs_cl_Write32BitValueBOPX,             /* [ 71] +0x238 */
    xs_cl_Write64BitValueBOPX,             /* [ 72] +0x240 */
    xs_cl_nop_void,                        /* [ 73] Wait32BitValueX */
    xs_cl_nop_void,                        /* [ 74] Wait64BitValueX */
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
    xs_cl_nop_void,                        /* [119] BuildRaytracingAccelerationStructure */
    xs_cl_nop_void,                        /* [120] EmitRaytracingASPostbuildInfo */
    xs_cl_nop_void,                        /* [121] CopyRaytracingAS */
    xs_cl_nop_void,                        /* [122] SetPipelineState1 */
    xs_cl_nop_void,                        /* [123] DispatchRays */
    xs_cl_nop_void,                        /* [124] CpuValidateResultX */
    xs_cl_nop_void,                        /* [125] BuildRaytracingASFromCanonicalBVH */
    xs_cl_RSSetShadingRate,                /* [126] +0x3f0 */
    xs_cl_RSSetShadingRateImage,           /* [127] +0x3f8 */
    xs_cl_nop_void,                        /* [128] RSSetShadingRateX */
    xs_cl_DispatchMesh,                    /* [129] +0x408 */
    xs_cl_nop_void,                        /* [130] BuildRaytracingASBatchedX */
    xs_cl_nop_void,                        /* [131] SyncTopOfPipeX */
    xs_cl_nop_void,                        /* [132] SyncBottomOfPipeX */
    xs_cl_nop_void,                        /* [133] BuildRaytracingASBatched2X */
    xs_cl_nop_void,                        /* [134] DispatchRaysX */
    xs_cl_nop_void,                        /* [135] PrefetchMemoryX */
    xs_cl_nop_void,                        /* [136] PrefetchPipelineStateX */
    xs_cl_Write32BitValueBOP2X,            /* [137] +0x448 */
    xs_cl_Write64BitValueBOP2X,            /* [138] +0x450 */
    xs_cl_ResetX,                          /* [139] +0x458 */
    xs_cl_ResourceBarrierX,                /* [140] +0x460 */
    xs_cl_nop_void,                        /* [141] SetShaderScratchSpaceX */
    xs_cl_nop_void,                        /* [142] OMSetSampleMaskX */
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
    xs_cl_nop_void,                 /* [27] Wait64BitValueX */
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
    HRESULT hr;

    if (!out) return E_POINTER;
    if ((UINT)host_type >= 4) host_type = D3D12_COMMAND_LIST_TYPE_COPY;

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

    if (alloc && alloc->host_alloc)
    {
        hr = ID3D12Device2_CreateCommandList(dev->host_dev, 0, host_type, alloc->host_alloc,
                init_pso ? init_pso->host_pso : NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl->host_cl);
        if (FAILED(hr))
            hr = ID3D12Device2_CreateCommandList(dev->host_dev, 0, host_type, alloc->host_alloc,
                    init_pso ? init_pso->host_pso : NULL, &IID_ID3D12GraphicsCommandList, (void **)&cl->host_cl);
        if (SUCCEEDED(hr)) cl->is_recording = true;
    }
    else
    {
        ID3D12CommandAllocator *tmp_alloc = NULL;
        hr = ID3D12Device2_CreateCommandAllocator(dev->host_dev, host_type,
                &IID_ID3D12CommandAllocator, (void **)&tmp_alloc);
        if (SUCCEEDED(hr) && tmp_alloc)
        {
            hr = ID3D12Device2_CreateCommandList(dev->host_dev, 0, host_type, tmp_alloc, NULL,
                    &IID_ID3D12GraphicsCommandList6, (void **)&cl->host_cl);
            if (FAILED(hr))
                hr = ID3D12Device2_CreateCommandList(dev->host_dev, 0, host_type, tmp_alloc, NULL,
                        &IID_ID3D12GraphicsCommandList, (void **)&cl->host_cl);
            if (SUCCEEDED(hr) && cl->host_cl)
                ID3D12GraphicsCommandList6_Close(cl->host_cl);
            ID3D12CommandAllocator_Release(tmp_alloc);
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

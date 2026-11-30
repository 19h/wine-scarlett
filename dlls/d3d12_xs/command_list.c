/*
 * Xbox Series X|S Direct3D 12 Runtime - Monolithic 2.4 Command Lists (150-slot GfxCL8 + 34-slot DMA)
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
    cl->pso_bound_on_host = false;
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
    cl->pso_bound_on_host = false;
    if (cl->host_cl)
        ID3D12GraphicsCommandList6_ClearState(cl->host_cl, pso ? pso->host_pso : NULL);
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

static void WINAPI xs_cl_DrawInstanced(struct xs_cmd_list *cl, UINT vc, UINT ic, UINT sv, UINT si)
{
    if (ensure_host_pso_bound(cl))
        ID3D12GraphicsCommandList6_DrawInstanced(cl->host_cl, vc, ic, sv, si);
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
    if (cl->host_cl && dst && dst->host_res && src && src->host_res)
        ID3D12GraphicsCommandList6_CopyBufferRegion(cl->host_cl, dst->host_res, doff, src->host_res, soff, bytes);
}
static void WINAPI xs_cl_CopyTextureRegion(struct xs_cmd_list *cl, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
{
    D3D12_TEXTURE_COPY_LOCATION d, s;
    if (!cl->host_cl || !dst || !src) return;
    d = *dst; s = *src;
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
static void WINAPI xs_cl_CopyTiles(struct xs_cmd_list *cl, void *a, const void *b, const void *c, void *d, UINT64 e, UINT f) {}
static void WINAPI xs_cl_ResolveSubresource(struct xs_cmd_list *cl, struct xs_resource *dst, UINT ds,
        struct xs_resource *src, UINT ss, DXGI_FORMAT fmt)
{
    if (cl->host_cl && dst && dst->host_res && src && src->host_res)
        ID3D12GraphicsCommandList6_ResolveSubresource(cl->host_cl, dst->host_res, ds, src->host_res, ss, xs_sanitize_format(fmt));
}
static void WINAPI xs_cl_IASetPrimitiveTopology(struct xs_cmd_list *cl, D3D12_PRIMITIVE_TOPOLOGY topo)
{
    cl->cur_topology = topo;
    if ((UINT)topo == 19) topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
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
    }
    if (out_n) ID3D12GraphicsCommandList6_ResourceBarrier(cl->host_cl, out_n, hb);
    if (hb != stack_b) HeapFree(GetProcessHeap(), 0, hb);
    return 0;
}
static void WINAPI xs_cl_ExecuteBundle(struct xs_cmd_list *cl, struct xs_cmd_list *b) {}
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
static void WINAPI xs_cl_SetPredication(struct xs_cmd_list *cl, struct xs_resource *b, UINT64 off, D3D12_PREDICATION_OP op) {}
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
    D3D12_GPU_DESCRIPTOR_HANDLE hh;
    if (cl->host_cl && xs_desc_resolve_gpu(cl->dev, h, NULL, NULL, &hh))
        ID3D12GraphicsCommandList6_SetComputeRootDescriptorTable(cl->host_cl, idx, hh);
}
static void WINAPI xs_cl_SetGraphicsRootDescriptorTable(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h)
{
    D3D12_GPU_DESCRIPTOR_HANDLE hh;
    if (cl->host_cl && xs_desc_resolve_gpu(cl->dev, h, NULL, NULL, &hh))
        ID3D12GraphicsCommandList6_SetGraphicsRootDescriptorTable(cl->host_cl, idx, hh);
}
static void WINAPI xs_cl_SetComputeRoot32BitConstant(struct xs_cmd_list *cl, UINT idx, UINT data, UINT off)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRoot32BitConstant(cl->host_cl, idx, data, off);
}
static void WINAPI xs_cl_SetGraphicsRoot32BitConstant(struct xs_cmd_list *cl, UINT idx, UINT data, UINT off)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetGraphicsRoot32BitConstant(cl->host_cl, idx, data, off);
}
static void WINAPI xs_cl_SetComputeRoot32BitConstants(struct xs_cmd_list *cl, UINT idx, UINT n, const void *d, UINT off)
{
    if (cl->host_cl && d && n) ID3D12GraphicsCommandList6_SetComputeRoot32BitConstants(cl->host_cl, idx, n, d, off);
}
static void WINAPI xs_cl_SetGraphicsRoot32BitConstants(struct xs_cmd_list *cl, UINT idx, UINT n, const void *d, UINT off)
{
    if (cl->host_cl && d && n) ID3D12GraphicsCommandList6_SetGraphicsRoot32BitConstants(cl->host_cl, idx, n, d, off);
}
static void WINAPI xs_cl_SetComputeRootCBV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRootConstantBufferView(cl->host_cl, idx, xs_va_to_host(cl->dev, va));
}
static void WINAPI xs_cl_SetGraphicsRootCBV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetGraphicsRootConstantBufferView(cl->host_cl, idx, xs_va_to_host(cl->dev, va));
}
static void WINAPI xs_cl_SetComputeRootSRV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRootShaderResourceView(cl->host_cl, idx, xs_va_to_host(cl->dev, va));
}
static void WINAPI xs_cl_SetGraphicsRootSRV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetGraphicsRootShaderResourceView(cl->host_cl, idx, xs_va_to_host(cl->dev, va));
}
static void WINAPI xs_cl_SetComputeRootUAV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetComputeRootUnorderedAccessView(cl->host_cl, idx, xs_va_to_host(cl->dev, va));
}
static void WINAPI xs_cl_SetGraphicsRootUAV(struct xs_cmd_list *cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    if (cl->host_cl) ID3D12GraphicsCommandList6_SetGraphicsRootUnorderedAccessView(cl->host_cl, idx, xs_va_to_host(cl->dev, va));
}
static void WINAPI xs_cl_IASetIndexBuffer(struct xs_cmd_list *cl, const D3D12_INDEX_BUFFER_VIEW *v)
{
    if (!cl->host_cl) return;
    if (v)
    {
        D3D12_INDEX_BUFFER_VIEW hv = *v;
        hv.BufferLocation = xs_va_to_host(cl->dev, v->BufferLocation);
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
        hv[i].BufferLocation = xs_va_to_host(cl->dev, views[i].BufferLocation);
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
    D3D12_GPU_DESCRIPTOR_HANDLE hg; D3D12_CPU_DESCRIPTOR_HANDLE hc;
    if (cl->host_cl && r && r->host_res && xs_desc_resolve_gpu(cl->dev, g, NULL, NULL, &hg)
            && xs_desc_resolve_cpu(cl->dev, c, NULL, NULL, &hc))
        ID3D12GraphicsCommandList6_ClearUnorderedAccessViewUint(cl->host_cl, hg, hc, r->host_res, v, nr, rects);
}
static void WINAPI xs_cl_ClearUAVFloat(struct xs_cmd_list *cl, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
        struct xs_resource *r, const FLOAT v[4], UINT nr, const D3D12_RECT *rects)
{
    D3D12_GPU_DESCRIPTOR_HANDLE hg; D3D12_CPU_DESCRIPTOR_HANDLE hc;
    if (cl->host_cl && r && r->host_res && xs_desc_resolve_gpu(cl->dev, g, NULL, NULL, &hg)
            && xs_desc_resolve_cpu(cl->dev, c, NULL, NULL, &hc))
        ID3D12GraphicsCommandList6_ClearUnorderedAccessViewFloat(cl->host_cl, hg, hc, r->host_res, v, nr, rects);
}
static void WINAPI xs_cl_DiscardResource(struct xs_cmd_list *cl, struct xs_resource *r, const D3D12_DISCARD_REGION *d) {}
static void WINAPI xs_cl_ExecuteIndirect(struct xs_cmd_list *cl, struct xs_cmd_sig *sig, UINT max_cnt,
        struct xs_resource *arg, UINT64 aoff, struct xs_resource *cnt, UINT64 coff)
{
    if (ensure_host_pso_bound(cl) && sig && sig->host_sig && arg && arg->host_res)
        ID3D12GraphicsCommandList6_ExecuteIndirect(cl->host_cl, sig->host_sig, max_cnt, arg->host_res, aoff,
                cnt ? cnt->host_res : NULL, coff);
}
static void WINAPI xs_cl_DispatchX(struct xs_cmd_list *cl, UINT x, UINT y, UINT z, UINT fl) { xs_cl_Dispatch(cl, x, y, z); }
static void WINAPI xs_cl_DispatchMesh(struct xs_cmd_list *cl, UINT x, UINT y, UINT z)
{
    if (ensure_host_pso_bound(cl))
        ID3D12GraphicsCommandList6_DispatchMesh(cl->host_cl, x, y, z);
}
static void WINAPI xs_cl_DispatchMeshX(struct xs_cmd_list *cl, UINT x, UINT64 fl, UINT64 ind, UINT64 pay)
{
    xs_cl_DispatchMesh(cl, x, 1, 1);
}
static HRESULT WINAPI xs_cl_ResetX(struct xs_cmd_list *cl, struct xs_cmd_alloc *a, struct xs_pso *p, UINT fl)
{
    return xs_cl_Reset(cl, a, p);
}
static void WINAPI xs_cl_ResourceBarrierX(struct xs_cmd_list *cl, UINT n, const D3D12_RESOURCE_BARRIER *b, UINT fl, void *act)
{
    xs_cl_ResourceBarrier(cl, n, b);
    if (act) memset(act, 0, 16);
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
static void WINAPI xs_cl_nop_void(struct xs_cmd_list *cl) {}
static UINT64 WINAPI xs_cl_nop_u64(struct xs_cmd_list *cl) { return 0; }
static HRESULT WINAPI xs_cl_nop_hr(struct xs_cmd_list *cl) { return S_OK; }

/* Exact 150-slot D3D12GraphicsCommandList8_Function_Table */
static const void * const g_xs_gfx_cl_vtbl[150] =
{
    xs_cl_QI, xs_cl_AddRef, xs_cl_Release,
    xs_cl_GetPrivateData, xs_cl_SetPrivateData, xs_cl_SetPrivateDataInterface, xs_cl_SetName,
    xs_cl_GetDevice, xs_cl_GetType, xs_cl_Close, xs_cl_Reset, xs_cl_ClearState,
    xs_cl_DrawInstanced, xs_cl_DrawIndexedInstanced, xs_cl_Dispatch,
    xs_cl_CopyBufferRegion, xs_cl_CopyTextureRegion, xs_cl_CopyResource, xs_cl_CopyTiles, xs_cl_ResolveSubresource,
    xs_cl_IASetPrimitiveTopology, xs_cl_RSSetViewports, xs_cl_RSSetScissorRects,
    xs_cl_OMSetBlendFactor, xs_cl_OMSetStencilRef, xs_cl_SetPipelineState, xs_cl_ResourceBarrier,
    xs_cl_ExecuteBundle, xs_cl_BeginQuery, xs_cl_EndQuery, xs_cl_ResolveQueryData, xs_cl_SetPredication,
    xs_cl_SetDescriptorHeaps, xs_cl_SetComputeRootSignature, xs_cl_SetGraphicsRootSignature,
    xs_cl_SetComputeRootDescriptorTable, xs_cl_SetGraphicsRootDescriptorTable,
    xs_cl_SetComputeRoot32BitConstant, xs_cl_SetGraphicsRoot32BitConstant,
    xs_cl_SetComputeRoot32BitConstants, xs_cl_SetGraphicsRoot32BitConstants,
    xs_cl_SetComputeRootCBV, xs_cl_SetGraphicsRootCBV,
    xs_cl_SetComputeRootSRV, xs_cl_SetGraphicsRootSRV,
    xs_cl_SetComputeRootUAV, xs_cl_SetGraphicsRootUAV,
    xs_cl_IASetIndexBuffer, xs_cl_IASetVertexBuffers, xs_cl_SOSetTargets,
    xs_cl_OMSetRenderTargets, xs_cl_ClearDSV, xs_cl_ClearRTV, xs_cl_ClearUAVUint, xs_cl_ClearUAVFloat,
    xs_cl_DiscardResource,
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [56..60] markers */
    xs_cl_ExecuteIndirect,
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [62..65] Copy/FillMemoryX (Milestone 4) */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [66..69] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [70..74] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [75..79] */
    xs_cl_DispatchX, /* [80] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [81..84] */
    xs_cl_CopyTextureRegion, xs_cl_CopyResource, /* [85..86] CopyTextureRegionX / CopyResourceX */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [87..89] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [90..92] */
    xs_cl_nop_u64, xs_cl_nop_u64, xs_cl_nop_void, /* [93..95] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [96..99] */
    xs_cl_DispatchMeshX, xs_cl_nop_u64, /* [100..101] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [102..106] */
    xs_cl_CopyBufferRegion, xs_cl_CopyBufferRegion, /* [107..108] AtomicCopyBuffer */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [109..113] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [114..118] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [119..123] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [124..128] */
    xs_cl_DispatchMesh, /* [129] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [130..134] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [135..138] */
    xs_cl_ResetX, xs_cl_ResourceBarrierX, /* [139..140] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_hr, xs_cl_nop_void, /* [141..145] */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_AllocateFromCommandAllocatorX, xs_cl_nop_hr, /* [146..149] */
};

/* Exact 34-slot D3D12DmaCommandList_Function_Table */
static const void * const g_xs_dma_cl_vtbl[34] =
{
    xs_cl_QI, xs_cl_AddRef, xs_cl_Release,
    xs_cl_GetPrivateData, xs_cl_SetPrivateData, xs_cl_SetPrivateDataInterface, xs_cl_SetName,
    xs_cl_GetDevice, xs_cl_GetType, xs_cl_Close, xs_cl_Reset,
    xs_cl_CopyBufferRegion, xs_cl_CopyTextureRegion, xs_cl_CopyResource, xs_cl_CopyTiles,
    xs_cl_ResourceBarrier, xs_cl_BeginQuery, xs_cl_EndQuery, xs_cl_ResolveQueryData,
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [19..23] markers */
    xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, xs_cl_nop_void, /* [24..28] */
    xs_cl_nop_hr, xs_cl_nop_hr, xs_cl_nop_hr, xs_cl_nop_void, xs_cl_nop_void,       /* [29..33] */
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
    /* m_InlineBlock[0x550] is already zeroed -> m_Putter == NULL forces out-of-line calls! */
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
        /* CreateCommandList1 (closed initially): allocate temporary internal allocator if needed */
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

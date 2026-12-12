/*
 * Xbox Series X|S Texture Address / Tiling Library (xg_xs.dll)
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

#include "xg_xs_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(xg_xs);

static CRITICAL_SECTION g_xg_lock;
static BOOL g_xg_lock_enabled = FALSE;
static BOOL g_xg_initialized = FALSE;

static void xg_ensure_init(void)
{
    if (!g_xg_initialized)
    {
        InitializeCriticalSection(&g_xg_lock);
        g_xg_initialized = TRUE;
    }
}

/* ============================================================================
 * XGTextureAddressComputer (14-slot vtable, NO QueryInterface)
 * ============================================================================ */

struct xg_computer
{
    const void *lpVtbl;
    LONG        ref;
    XG_RESOURCE_DESC        desc;
    XG_RESOURCE_LAYOUT      layout;
    struct xg_plane_swizzle swiz[XG_MAX_PLANES];
    bool                    is_tiled;
};

BOOL __cdecl XGWineGetDetileParams(void *computer, struct xg_detile_params *params)
{
    const struct xg_computer *c = computer;
    const struct xg_plane_swizzle *sw;
    const XG_MIPLEVEL_LAYOUT *mip;
    UINT64 tile_rows, tile_cols, tiles;
    UINT32 i;

    if (!c || !params || c->layout.Planes != 1) return FALSE;
    sw = &c->swiz[0];
    mip = &c->layout.Plane[0].MipLayout[0];
    if (sw->dim != XG_RESOURCE_DIMENSION_TEXTURE2D || sw->depth_or_array != 1 || sw->samples != 1
            || sw->thick || sw->is_xor || !sw->block_log2 || mip->IsMipTail
            || mip->SwizzleMode < XG_SWIZZLE_MODE_256B_S || mip->SwizzleMode > XG_SWIZZLE_MODE_VAR_R
            || sw->mip_tail_x[0] || sw->mip_tail_y[0] || sw->table->pat_z[0]
            || (sw->bpe != 4 && sw->bpe != 8 && sw->bpe != 16)
            || !sw->tile_w || sw->tile_w > 256 || !sw->tile_h || sw->tile_h > 256
            || (sw->tile_w & (sw->tile_w - 1)) || (sw->tile_h & (sw->tile_h - 1)))
        return FALSE;

    params->offset = sw->base_offset + mip->OffsetBytes;
    params->width = mip->WidthElements;
    params->height = mip->HeightElements;
    params->bpe = sw->bpe;
    params->tile_w = sw->tile_w;
    params->tile_h = sw->tile_h;
    params->tile_log2 = sw->block_log2;
    params->pitch_tiles = mip->PaddedWidthElements / sw->tile_w;
    tile_cols = (params->width + sw->tile_w - 1) / sw->tile_w;
    tile_rows = (params->height + sw->tile_h - 1) / sw->tile_h;
    if (!tile_cols || !tile_rows || tile_cols > params->pitch_tiles)
        return FALSE;
    tiles = (tile_rows - 1) * params->pitch_tiles + tile_cols;
    params->bytes = tiles << sw->block_log2;
    if (params->offset > c->layout.SizeBytes || params->bytes > c->layout.SizeBytes - params->offset)
        return FALSE;
    memset(params->offsets, 0, sizeof(params->offsets));
    for (i = 0; i < sw->tile_w; ++i) params->offsets[i] = sw->table->pat_x[i] / 4;
    for (i = 0; i < sw->tile_h; ++i) params->offsets[256 + i] = sw->table->pat_y[i] / 4;
    return TRUE;
}

static ULONG __cdecl xg_AddRef(struct xg_computer *c)
{
    return (ULONG)InterlockedIncrement(&c->ref);
}

static ULONG __cdecl xg_Release(struct xg_computer *c)
{
    ULONG r = (ULONG)InterlockedDecrement(&c->ref);
    if (!r) HeapFree(GetProcessHeap(), 0, c);
    return r;
}

static HRESULT __cdecl xg_GetResourceLayout(struct xg_computer *c, XG_RESOURCE_LAYOUT *out)
{
    if (!out) return E_INVALIDARG;
    *out = c->layout;
    return S_OK;
}

static UINT64 __cdecl xg_GetResourceSizeBytes(struct xg_computer *c)
{
    return c->layout.SizeBytes;
}

static UINT64 __cdecl xg_GetResourceBaseAlignmentBytes(struct xg_computer *c)
{
    return c->layout.BaseAlignmentBytes;
}

static UINT64 __cdecl xg_GetMipLevelOffsetBytes(struct xg_computer *c, UINT32 plane, UINT32 mip)
{
    if (plane >= c->layout.Planes || mip >= c->layout.MipLevels)
        return 0;
    return xg_texel_offset_bytes(&c->layout.Plane[plane], &c->swiz[plane], mip, 0, 0, 0);
}

static UINT64 __cdecl xg_GetTexelElementOffsetBytes(struct xg_computer *c, UINT32 plane, UINT32 mip,
        UINT64 x, UINT32 y, UINT32 z_or_slice, UINT32 sample, UINT32 *bit_position)
{
    if (bit_position) *bit_position = 0;
    if (plane >= c->layout.Planes || mip >= c->layout.MipLevels)
        return 0;
    return xg_texel_offset_bytes(&c->layout.Plane[plane], &c->swiz[plane], mip, x, y, z_or_slice);
}

static HRESULT __cdecl xg_GetTexelCoordinate(struct xg_computer *c, UINT64 offset,
        UINT32 *plane_out, UINT32 *mip_out, UINT64 *x_out, UINT32 *y_out, UINT32 *z_out, UINT32 *sample_out)
{
    UINT32 p;
    if (sample_out) *sample_out = 0;
    for (p = 0; p < c->layout.Planes; ++p)
    {
        const XG_PLANE_LAYOUT *pl = &c->layout.Plane[p];
        if (offset >= pl->BaseOffsetBytes && offset < pl->BaseOffsetBytes + pl->SizeBytes)
        {
            HRESULT hr = xg_offset_to_coord(pl, &c->swiz[p], offset - pl->BaseOffsetBytes,
                    mip_out, x_out, y_out, z_out);
            if (SUCCEEDED(hr) && plane_out)
                *plane_out = p;
            return hr;
        }
    }
    return E_INVALIDARG;
}

static HRESULT __cdecl xg_CopyIntoSubresource(struct xg_computer *c, void *tiled_base, UINT32 plane,
        UINT32 subresource, const void *linear_data, UINT32 row_pitch, UINT32 slice_pitch)
{
    if (plane >= c->layout.Planes)
        return E_INVALIDARG;
    return xg_copy_subresource(&c->layout.Plane[plane], &c->swiz[plane], tiled_base,
            subresource, (void *)linear_data, row_pitch, slice_pitch, false, 0, ~0u, 0, 0, 0);
}

static HRESULT __cdecl xg_CopyFromSubresource(struct xg_computer *c, void *linear_data, UINT32 plane,
        UINT32 subresource, UINT32 sample, const void *tiled_base, UINT32 row_pitch, UINT32 slice_pitch)
{
    if (plane >= c->layout.Planes)
        return E_INVALIDARG;
    return xg_copy_subresource(&c->layout.Plane[plane], &c->swiz[plane], (void *)tiled_base,
            subresource, linear_data, row_pitch, slice_pitch, true, 0, ~0u, 0, 0, 0);
}

/* Row coordinates are in elements, including block rows for BC formats.
 * linear_data is the base of the full destination subresource. */
HRESULT CDECL XGWineCopyTextureRows(struct xg_computer *c, void *linear_data, UINT32 subresource,
        const void *tiled_base, UINT32 row_pitch, UINT32 rows, UINT32 first, UINT32 end)
{
    const XG_PLANE_LAYOUT *plane = &c->layout.Plane[0];
    const struct xg_plane_swizzle *swiz = &c->swiz[0];
    const XG_MIPLEVEL_LAYOUT *mip;

    if (c->layout.Planes != 1 || swiz->dim != XG_RESOURCE_DIMENSION_TEXTURE2D || !swiz->mips
            || subresource / swiz->mips >= swiz->depth_or_array || first >= end || end > rows)
        return E_INVALIDARG;
    mip = &plane->MipLayout[subresource % swiz->mips];
    if (rows != mip->HeightElements || row_pitch < (UINT64)mip->WidthElements * swiz->bpe)
        return E_INVALIDARG;
    return xg_copy_subresource(plane, swiz, (void *)tiled_base, subresource, linear_data,
            row_pitch, 0, true, first, end, 0, 0, 0);
}

static const XG_MIPLEVEL_LAYOUT *xg_standard_mip_span(const struct xg_computer *c, UINT32 subresource,
        UINT64 *base, UINT64 *pitch, UINT64 *row_bytes)
{
    const XG_PLANE_LAYOUT *plane = &c->layout.Plane[0];
    const struct xg_plane_swizzle *swiz = &c->swiz[0];
    const XG_MIPLEVEL_LAYOUT *mip;
    UINT32 slice, level;
    UINT64 cols, pitch_tiles;

    if (c->layout.Planes != 1 || swiz->dim != XG_RESOURCE_DIMENSION_TEXTURE2D || !swiz->mips
            || !swiz->block_log2 || !swiz->tile_w || !swiz->tile_h || swiz->thick || swiz->samples != 1)
        return NULL;
    slice = subresource / swiz->mips;
    if (slice >= swiz->depth_or_array) return NULL;
    level = subresource % swiz->mips;
    mip = &plane->MipLayout[level];
    cols = ((UINT64)mip->WidthElements + swiz->tile_w - 1) / swiz->tile_w;
    pitch_tiles = mip->PaddedWidthElements / swiz->tile_w;
    if (mip->IsMipTail || swiz->mip_tail_x[level] || swiz->mip_tail_y[level] || !cols
            || !mip->HeightElements || cols > pitch_tiles || !mip->Slice2DSizeBytes)
        return NULL;
    *base = swiz->base_offset + (UINT64)slice * swiz->slice_size + mip->OffsetBytes;
    *pitch = pitch_tiles << swiz->block_log2;
    *row_bytes = cols << swiz->block_log2;
    return mip;
}

HRESULT CDECL XGWineGetTextureBandLayout(struct xg_computer *c, UINT32 subresource, UINT64 origin, UINT64 size,
        UINT32 rows, UINT32 *band_rows, UINT32 *block_height, UINT64 *band_bytes)
{
    const struct xg_plane_swizzle *swiz = &c->swiz[0];
    const XG_MIPLEVEL_LAYOUT *mip;
    UINT64 base, pitch, row_bytes;

    if (!(mip = xg_standard_mip_span(c, subresource, &base, &pitch, &row_bytes)) || origin != base || rows != mip->HeightElements
            || size < mip->Slice2DSizeBytes || (UINT64)((mip->HeightElements - 1) / swiz->tile_h) * pitch + row_bytes > size)
        return E_INVALIDARG;
    *band_rows = swiz->tile_h;
    *block_height = swiz->block_texels;
    *band_bytes = pitch;
    return S_OK;
}

/* A standard mip has its own tiled span. Keep the subresource index and
 * original row coordinates so the snapshot uses the same slice and row XOR. */
HRESULT CDECL XGWineCopyTextureBand(struct xg_computer *c, void *linear_data, UINT32 subresource,
        const void *tiled_data, UINT64 origin, UINT64 size, UINT32 row_pitch, UINT32 first, UINT32 end)
{
    const struct xg_plane_swizzle *swiz = &c->swiz[0];
    const XG_MIPLEVEL_LAYOUT *mip;
    UINT64 base, pitch, row_bytes;

    if (!(mip = xg_standard_mip_span(c, subresource, &base, &pitch, &row_bytes)) || first >= end
            || end > mip->HeightElements || first % swiz->tile_h
            || (end < mip->HeightElements && end % swiz->tile_h)
            || origin != base + (UINT64)(first / swiz->tile_h) * pitch
            || (UINT64)((end - 1 - first) / swiz->tile_h) * pitch + row_bytes > size
            || row_pitch < (UINT64)mip->WidthElements * swiz->bpe)
        return E_INVALIDARG;
    return xg_copy_subresource(&c->layout.Plane[0], swiz, (void *)tiled_data, subresource, linear_data,
            row_pitch, 0, true, first, end, first, origin, size);
}

HRESULT CDECL XGWineCopyTextureSpan(struct xg_computer *c, void *linear_data, UINT32 subresource,
        const void *tiled_data, UINT64 origin, UINT64 size, UINT32 row_pitch, UINT32 rows)
{
    const struct xg_plane_swizzle *swiz = &c->swiz[0];
    const XG_MIPLEVEL_LAYOUT *mip;
    UINT32 band_rows, block_height;
    UINT32 level, slice;
    UINT64 band_bytes;

    if (!swiz->mips) return E_INVALIDARG;
    level = subresource % swiz->mips;
    slice = subresource / swiz->mips;
    mip = &c->layout.Plane[0].MipLayout[level];
    if (row_pitch < (UINT64)mip->WidthElements * swiz->bpe) return E_INVALIDARG;
    if (mip->IsMipTail)
    {
        /* Tail levels share the first tile of the slice. Their X/Y offsets
         * select elements within that tile, not separately based bands. */
        if (c->layout.Planes != 1 || swiz->dim != XG_RESOURCE_DIMENSION_TEXTURE2D
                || !swiz->block_log2 || swiz->thick || swiz->samples != 1 || slice >= swiz->depth_or_array
                || !rows || rows != mip->HeightElements || !mip->WidthElements
                || origin != swiz->base_offset + (UINT64)slice * swiz->slice_size
                || size < (UINT64_C(1) << swiz->block_log2)
                || (UINT64)swiz->mip_tail_x[level] + mip->WidthElements > swiz->tile_w
                || (UINT64)swiz->mip_tail_y[level] + rows > swiz->tile_h)
            return E_INVALIDARG;
    }
    else if (FAILED(XGWineGetTextureBandLayout(c, subresource, origin, size, rows, &band_rows, &block_height, &band_bytes)))
        return E_INVALIDARG;
    return xg_copy_subresource(&c->layout.Plane[0], &c->swiz[0], (void *)tiled_data, subresource, linear_data,
            row_pitch, 0, true, 0, rows, 0, origin, size);
}

static HRESULT __cdecl xg_GetResourceTiling(struct xg_computer *c,
        UINT32 *num_tiles_total, XG_PACKED_MIP_DESC *packed_mip, XG_TILE_SHAPE *tile_shape,
        UINT32 *num_subres_tilings, UINT32 first_subres, XG_SUBRESOURCE_TILING *subres_tilings)
{
    const XG_PLANE_LAYOUT *pl = &c->layout.Plane[0];
    const struct xg_plane_swizzle *sw = &c->swiz[0];
    UINT32 mips = c->layout.MipLevels;
    UINT32 std_mips = pl->StandardMipCount;
    UINT32 packed_mips = pl->MipTailMipCount;
    bool has_tail = std_mips < mips;
    UINT64 tail_tiles;

    if (pl->BaseAlignmentBytes != XG_GPU_PAGE_SIZE_BYTES)
        return E_FAIL;
    if (sw->thick)
        return E_NOTIMPL;

    if (std_mips == 0)
        tail_tiles = pl->SliceSizeBytes / XG_GPU_PAGE_SIZE_BYTES;
    else if (has_tail)
        tail_tiles = pl->MipLayout[std_mips - 1].OffsetBytes / XG_GPU_PAGE_SIZE_BYTES;
    else
        tail_tiles = 0;

    if (num_tiles_total)
        *num_tiles_total = (UINT32)(pl->SizeBytes / XG_GPU_PAGE_SIZE_BYTES);

    if (tile_shape)
    {
        tile_shape->WidthInTexels = sw->tile_w * sw->block_texels;
        tile_shape->HeightInTexels = sw->tile_h * sw->block_texels;
        tile_shape->DepthInTexels = sw->tile_d;
    }

    if (packed_mip)
    {
        packed_mip->NumStandardMips = (UINT8)std_mips;
        packed_mip->NumPackedMips = (UINT8)packed_mips;
        packed_mip->NumTilesForPackedMips = (UINT32)tail_tiles;
        packed_mip->StartTileIndexInOverallResource = 0;
    }

    if (num_subres_tilings)
    {
        UINT32 slices = has_tail ? (sw->slices < 2u ? sw->slices : 2u) : sw->slices;
        UINT32 total = std_mips * slices;
        UINT32 avail = (first_subres < total) ? (total - first_subres) : 0u;
        UINT32 count = (*num_subres_tilings < avail) ? *num_subres_tilings : avail;
        UINT32 i;

        if (subres_tilings)
        {
            for (i = 0; i < count; ++i)
            {
                UINT32 sub = first_subres + i;
                UINT32 s = sub / std_mips;
                UINT32 m = sub % std_mips;
                const XG_MIPLEVEL_LAYOUT *ml = &pl->MipLayout[m];
                if (has_tail && s > 0)
                {
                    memset(&subres_tilings[i], 0, sizeof(subres_tilings[i]));
                }
                else
                {
                    UINT64 byte_off = (UINT64)s * pl->SliceSizeBytes + ml->OffsetBytes;
                    subres_tilings[i].WidthInTiles = sw->tile_w ? (ml->PaddedWidthElements / sw->tile_w) : 1u;
                    subres_tilings[i].HeightInTiles = (UINT16)(sw->tile_h ? (ml->PaddedHeightElements / sw->tile_h) : 1u);
                    subres_tilings[i].DepthInTiles = 1u;
                    subres_tilings[i].StartTileIndexInOverallResource = (UINT32)(byte_off / XG_GPU_PAGE_SIZE_BYTES);
                }
            }
        }
        *num_subres_tilings = count;
    }

    return S_OK;
}

static HRESULT __cdecl xg_GetTextureViewDescriptor(struct xg_computer *c, UINT32 plane,
        XG_DESCRIPTOR_TEXTURE_VIEW *out)
{
    if (!out || plane >= c->layout.Planes)
        return E_INVALIDARG;
    memset(out, 0, sizeof(*out));
    /* Encode minimal RDNA2 SQ_IMG_RSRC_WORD metadata */
    out->Dword[1] = ((c->desc.Format & 0xffu) << 20);
    out->Dword[2] = (((UINT32)c->desc.Width - 1u) & 0x3fffu) | (((c->desc.Height ? c->desc.Height - 1u : 0u) & 0x3fffu) << 14);
    out->Dword[3] = ((UINT32)c->swiz[plane].swizzle & 0x1fu) << 20;
    out->Dword[4] = (c->desc.DepthOrArraySize ? c->desc.DepthOrArraySize - 1u : 0u) & 0x1fffu;
    return S_OK;
}

static bool __cdecl xg_IsTiledResource(struct xg_computer *c)
{
    return c->is_tiled;
}

static HRESULT __cdecl xg_GetSwizzlePatternInfo(struct xg_computer *c, UINT32 plane,
        XG_SWIZZLE_PATTERN_INFO *info)
{
    if (!info || plane >= c->layout.Planes)
        return E_INVALIDARG;
    info->EquationIndex = (c->swiz[plane].swizzle == XG_SWIZZLE_MODE_LINEAR)
            ? 0xffffffffu : (UINT32)c->swiz[plane].swizzle;
    info->BlockWidth = c->swiz[plane].tile_w;
    info->BlockHeight = c->swiz[plane].tile_h;
    info->BlockSlices = c->swiz[plane].thick ? c->swiz[plane].tile_d : 1u;
    return S_OK;
}

/* Exact 14-slot XGTextureAddressComputer vtable (NO QueryInterface) */
static const void * const g_xg_computer_vtbl[14] =
{
    xg_AddRef,                      /* [0]  +0x00 */
    xg_Release,                     /* [1]  +0x08 */
    xg_GetResourceLayout,           /* [2]  +0x10 */
    xg_GetResourceSizeBytes,        /* [3]  +0x18 */
    xg_GetResourceBaseAlignmentBytes,/* [4] +0x20 */
    xg_GetMipLevelOffsetBytes,      /* [5]  +0x28 */
    xg_GetTexelElementOffsetBytes,  /* [6]  +0x30 */
    xg_GetTexelCoordinate,          /* [7]  +0x38 */
    xg_CopyIntoSubresource,         /* [8]  +0x40 */
    xg_CopyFromSubresource,         /* [9]  +0x48 */
    xg_GetResourceTiling,           /* [10] +0x50 */
    xg_GetTextureViewDescriptor,    /* [11] +0x58 */
    xg_IsTiledResource,             /* [12] +0x60 */
    xg_GetSwizzlePatternInfo,       /* [13] +0x68 */
};

static HRESULT create_computer_from_resource_desc(const XG_RESOURCE_DESC *desc, UINT32 pitch_override,
        bool is_tiled, void **out)
{
    struct xg_computer *c;
    HRESULT hr;

    if (!desc || !out)
        return E_INVALIDARG;
    if (desc->Dimension == XG_RESOURCE_DIMENSION_BUFFER)
        return E_INVALIDARG;

    xg_ensure_init();
    if (g_xg_lock_enabled) EnterCriticalSection(&g_xg_lock);

    c = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c));
    if (!c)
    {
        if (g_xg_lock_enabled) LeaveCriticalSection(&g_xg_lock);
        return E_OUTOFMEMORY;
    }

    c->lpVtbl = g_xg_computer_vtbl;
    c->ref = 1;
    c->desc = *desc;
    c->is_tiled = is_tiled || (desc->Layout == XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE);

    hr = xg_compute_resource_layout(desc, pitch_override, xg_is_series_x_hardware(),
            &c->layout, c->swiz);
    if (g_xg_lock_enabled) LeaveCriticalSection(&g_xg_lock);

    if (FAILED(hr))
    {
        HeapFree(GetProcessHeap(), 0, c);
        return hr;
    }

    *out = c;
    return S_OK;
}

/* ============================================================================
 * XGBVHComputer (9-slot vtable starting with virtual destructor)
 * ============================================================================ */

struct xg_bvh_computer
{
    const void *lpVtbl;
    LONG        ref;
    void       *device;
};

static void * __cdecl bvh_Dtor(struct xg_bvh_computer *c, UINT flags)
{
    if (flags & 1) HeapFree(GetProcessHeap(), 0, c);
    return c;
}

static ULONG __cdecl bvh_AddRef(struct xg_bvh_computer *c) { return (ULONG)InterlockedIncrement(&c->ref); }
static ULONG __cdecl bvh_Release(struct xg_bvh_computer *c)
{
    ULONG r = (ULONG)InterlockedDecrement(&c->ref);
    if (!r) HeapFree(GetProcessHeap(), 0, c);
    return r;
}
static HRESULT __cdecl bvh_DeserializeBVH(struct xg_bvh_computer *c, const void *hdr, UINT64 *out_va)
{
    FIXME("(%p, %p, %p) stub\n", c, hdr, out_va);
    if (out_va) *out_va = (UINT64)(uintptr_t)hdr;
    return S_OK;
}
static HRESULT __cdecl bvh_DecompressBVH(struct xg_bvh_computer *c, const void *desc)
{
    FIXME("(%p, %p) stub\n", c, desc);
    return S_OK;
}
static HRESULT __cdecl bvh_DecompressBVH_Legacy(struct xg_bvh_computer *c, const void *a, void *b,
        UINT64 sz, const void **vb, UINT32 *vs, UINT32 *vf, const void **ib, UINT32 *inf, UINT32 n)
{
    FIXME("(%p, n=%u) stub\n", c, n);
    return S_OK;
}
static HRESULT __cdecl bvh_ValidateDecompressedBVH(struct xg_bvh_computer *c, const void *a, const void *b)
{
    return S_OK;
}
static UINT64 __cdecl bvh_GetRequiredGpuScratchSizeInBytes(struct xg_bvh_computer *c, UINT num_geom)
{
    return (UINT64)(num_geom ? num_geom : 1u) * 4096u;
}
static HRESULT __cdecl bvh_DecompressBVH_BatchedGPU(struct xg_bvh_computer *c, void *cl, const void *descs, UINT32 n)
{
    FIXME("(%p, cl=%p, n=%u) stub\n", c, cl, n);
    return S_OK;
}

static const void * const g_xg_bvh_vtbl[9] =
{
    bvh_Dtor,
    bvh_AddRef,
    bvh_Release,
    bvh_DeserializeBVH,
    bvh_DecompressBVH,
    bvh_DecompressBVH_Legacy,
    bvh_ValidateDecompressedBVH,
    bvh_GetRequiredGpuScratchSizeInBytes,
    bvh_DecompressBVH_BatchedGPU,
};

/* ============================================================================
 * Exported XG API functions (exact Scarlett ABI)
 * ============================================================================ */

static void res_desc_from_tex1d(const XG_TEXTURE1D_DESC *d, XG_RESOURCE_DESC *r)
{
    memset(r, 0, sizeof(*r));
    r->Dimension = XG_RESOURCE_DIMENSION_TEXTURE1D;
    r->Width = d->Width;
    r->Height = 1;
    r->DepthOrArraySize = (UINT16)(d->ArraySize ? d->ArraySize : 1);
    r->MipLevels = (UINT16)d->MipLevels;
    r->Format = d->Format;
    r->SampleDesc.Count = 1;
    r->Layout = (XG_TEXTURE_LAYOUT)(0x100u | ((UINT32)d->SwizzleMode & 0x1fu));
    r->MiscFlags = (d->BindFlags & 0x20u ? 0x1u : 0u) | (d->BindFlags & 0x40u ? 0x2u : 0u)
                 | (d->BindFlags & 0x80u ? 0x4u : 0u);
}

static void res_desc_from_tex2d(const XG_TEXTURE2D_DESC *d, XG_RESOURCE_DESC *r)
{
    memset(r, 0, sizeof(*r));
    r->Dimension = XG_RESOURCE_DIMENSION_TEXTURE2D;
    r->Width = d->Width;
    r->Height = d->Height;
    r->DepthOrArraySize = (UINT16)(d->ArraySize ? d->ArraySize : 1);
    r->MipLevels = (UINT16)d->MipLevels;
    r->Format = d->Format;
    r->SampleDesc = d->SampleDesc;
    if (!r->SampleDesc.Count) r->SampleDesc.Count = 1;
    r->Layout = (XG_TEXTURE_LAYOUT)(0x100u | ((UINT32)d->SwizzleMode & 0x1fu));
    r->MiscFlags = (d->BindFlags & 0x20u ? 0x1u : 0u) | (d->BindFlags & 0x40u ? 0x2u : 0u)
                 | (d->BindFlags & 0x80u ? 0x4u : 0u);
}

static void res_desc_from_tex3d(const XG_TEXTURE3D_DESC *d, XG_RESOURCE_DESC *r)
{
    memset(r, 0, sizeof(*r));
    r->Dimension = XG_RESOURCE_DIMENSION_TEXTURE3D;
    r->Width = d->Width;
    r->Height = d->Height;
    r->DepthOrArraySize = (UINT16)(d->Depth ? d->Depth : 1);
    r->MipLevels = (UINT16)d->MipLevels;
    r->Format = d->Format;
    r->SampleDesc.Count = 1;
    r->Layout = (XG_TEXTURE_LAYOUT)(0x100u | ((UINT32)d->SwizzleMode & 0x1fu));
    r->MiscFlags = (d->BindFlags & 0x20u ? 0x1u : 0u) | (d->BindFlags & 0x40u ? 0x2u : 0u)
                 | (d->BindFlags & 0x80u ? 0x4u : 0u);
}

HRESULT CDECL XGComputeBufferLayout(const XG_BUFFER_DESC *desc, XG_RESOURCE_LAYOUT *layout)
{
    XG_RESOURCE_DESC r;
    if (!desc || !layout) return E_INVALIDARG;
    memset(&r, 0, sizeof(r));
    r.Dimension = XG_RESOURCE_DIMENSION_BUFFER;
    r.Width = desc->ByteWidth;
    r.Height = 1;
    r.DepthOrArraySize = 1;
    r.MipLevels = 1;
    r.SampleDesc.Count = 1;
    return xg_compute_resource_layout(&r, 0, xg_is_series_x_hardware(), layout, NULL);
}

HRESULT CDECL XGComputeTexture1DLayout(const XG_TEXTURE1D_DESC *desc, XG_RESOURCE_LAYOUT *layout)
{
    XG_RESOURCE_DESC r;
    if (!desc || !layout) return E_INVALIDARG;
    res_desc_from_tex1d(desc, &r);
    return xg_compute_resource_layout(&r, desc->Pitch, xg_is_series_x_hardware(), layout, NULL);
}

HRESULT CDECL XGComputeTexture2DLayout(const XG_TEXTURE2D_DESC *desc, XG_RESOURCE_LAYOUT *layout)
{
    XG_RESOURCE_DESC r;
    if (!desc || !layout) return E_INVALIDARG;
    res_desc_from_tex2d(desc, &r);
    return xg_compute_resource_layout(&r, desc->Pitch, xg_is_series_x_hardware(), layout, NULL);
}

HRESULT CDECL XGComputeTexture3DLayout(const XG_TEXTURE3D_DESC *desc, XG_RESOURCE_LAYOUT *layout)
{
    XG_RESOURCE_DESC r;
    if (!desc || !layout) return E_INVALIDARG;
    res_desc_from_tex3d(desc, &r);
    return xg_compute_resource_layout(&r, desc->Pitch, xg_is_series_x_hardware(), layout, NULL);
}

HRESULT CDECL XGSuggestSwizzleMode(const XG_RESOURCE_DESC *desc, UINT32 flags, XG_TEXTURE_LAYOUT *out_layout)
{
    UINT32 layout;
    XG_SWIZZLE_MODE sw;
    TRACE("(%p, flags=%#x, %p)\n", desc, flags, out_layout);
    if (!desc || !out_layout)
        return E_INVALIDARG;
    if ((desc->MiscFlags & 0x1u) && (desc->MiscFlags & 0x2u))
        return E_INVALIDARG;
    if ((flags & 1u) && (flags & 2u))
        return E_INVALIDARG;

    if (desc->Dimension == XG_RESOURCE_DIMENSION_BUFFER)
    {
        *out_layout = XG_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR;
        return S_OK;
    }

    if (desc->Dimension != XG_RESOURCE_DIMENSION_TEXTURE1D
            && desc->Dimension != XG_RESOURCE_DIMENSION_TEXTURE2D
            && desc->Dimension != XG_RESOURCE_DIMENSION_TEXTURE3D)
        return E_INVALIDARG;

    layout = (desc->Layout == XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE
              || desc->Layout == XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)
             ? (UINT32)desc->Layout : XG_TEXTURE_LAYOUT_UNKNOWN;

    sw = xg_layout_to_swizzle(desc->Dimension, layout, desc->MiscFlags);
    if (sw == XG_SWIZZLE_MODE_INVALID)
        return E_NOTIMPL;

    *out_layout = (XG_TEXTURE_LAYOUT)(0x100u | ((UINT32)sw & 0xffu));
    return S_OK;
}

XG_SWIZZLE_MODE CDECL XGComputeOptimalSwizzleMode(XG_RESOURCE_DIMENSION dim, UINT32 format,
        UINT32 width, UINT32 height, UINT32 depth_or_array, UINT32 samples,
        UINT32 bind_flags, UINT32 misc_flags)
{
    UINT32 xg12_flags = (bind_flags & 0x20u ? 0x1u : 0u) | (bind_flags & 0x40u ? 0x2u : 0u);
    UINT32 layout = (misc_flags & 0x8000000u) ? XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE : XG_TEXTURE_LAYOUT_UNKNOWN;
    if (dim != XG_RESOURCE_DIMENSION_TEXTURE1D
            && dim != XG_RESOURCE_DIMENSION_TEXTURE2D
            && dim != XG_RESOURCE_DIMENSION_TEXTURE3D)
        return XG_SWIZZLE_MODE_INVALID;
    return xg_layout_to_swizzle(dim, layout, xg12_flags);
}

void CDECL XGComputeOptimalDepthStencilSwizzleMode(UINT32 format, UINT32 width, UINT32 height,
        UINT32 depth_or_array, UINT32 samples, BOOL compressed, BOOL tiled, BOOL tex_compat,
        XG_SWIZZLE_MODE *out_mode)
{
    if (out_mode)
        *out_mode = tiled ? XG_SWIZZLE_MODE_INVALID : XG_SWIZZLE_MODE_64KB_Z_X;
}

HRESULT CDECL XGValidateDepthStencilSwizzleMode(UINT32 format, UINT32 samples, XG_SWIZZLE_MODE swizzle)
{
    struct xg_format_info fi;
    if (!xg_get_format_info(format, &fi) || !fi.is_depth)
        return E_INVALIDARG;
    if (swizzle == XG_SWIZZLE_MODE_64KB_Z_X || swizzle == XG_SWIZZLE_MODE_64KB_Z
            || swizzle == XG_SWIZZLE_MODE_64KB_Z_T || swizzle == XG_SWIZZLE_MODE_4KB_Z_X)
        return S_OK;
    return E_FAIL;
}

HRESULT CDECL XGCreateTextureComputer(const XG_RESOURCE_DESC *desc, void **out)
{
    TRACE("(%p, %p)\n", desc, out);
    return create_computer_from_resource_desc(desc, 0, false, out);
}

HRESULT CDECL XGCreateTexture1DComputer(const XG_TEXTURE1D_DESC *desc, void **out)
{
    XG_RESOURCE_DESC r;
    if (!desc) return E_INVALIDARG;
    res_desc_from_tex1d(desc, &r);
    return create_computer_from_resource_desc(&r, desc->Pitch, (desc->MiscFlags & 0x8000000u) != 0, out);
}

HRESULT CDECL XGCreateTexture2DComputer(const XG_TEXTURE2D_DESC *desc, void **out)
{
    XG_RESOURCE_DESC r;
    if (!desc) return E_INVALIDARG;
    res_desc_from_tex2d(desc, &r);
    return create_computer_from_resource_desc(&r, desc->Pitch, (desc->MiscFlags & 0x8000000u) != 0, out);
}

HRESULT CDECL XGCreateTexture3DComputer(const XG_TEXTURE3D_DESC *desc, void **out)
{
    XG_RESOURCE_DESC r;
    if (!desc) return E_INVALIDARG;
    res_desc_from_tex3d(desc, &r);
    return create_computer_from_resource_desc(&r, desc->Pitch, (desc->MiscFlags & 0x8000000u) != 0, out);
}

HRESULT CDECL XGCreateTextureComputerFromDescriptor(const XG_DESCRIPTOR_TEXTURE_VIEW *view, void **out)
{
    XG_RESOURCE_DESC r;
    if (!view || !out) return E_INVALIDARG;
    memset(&r, 0, sizeof(r));
    r.Dimension = XG_RESOURCE_DIMENSION_TEXTURE2D;
    r.Width = (view->Dword[2] & 0x3fffu) + 1u;
    r.Height = ((view->Dword[2] >> 14) & 0x3fffu) + 1u;
    r.DepthOrArraySize = (UINT16)((view->Dword[4] & 0x1fffu) + 1u);
    r.MipLevels = 1;
    r.Format = (view->Dword[1] >> 20) & 0xffu;
    if (!r.Format) r.Format = 28; /* R8G8B8A8_UNORM */
    r.SampleDesc.Count = 1;
    r.Layout = (XG_TEXTURE_LAYOUT)(0x100u | ((view->Dword[3] >> 20) & 0x1fu));
    return create_computer_from_resource_desc(&r, 0, false, out);
}

HRESULT CDECL XGComputeTileShape(XG_RESOURCE_DIMENSION dim, UINT32 format, UINT32 bpe_in,
        UINT32 samples, XG_TILE_SHAPE *shape_texels, XG_TILE_SHAPE_ELEMENTS *shape_elems)
{
    struct xg_format_info fi;
    UINT32 bpe = bpe_in;
    UINT32 block_texels = 1;
    UINT32 w_el = 1, h_el = 1, d_el = 1;

    if (!samples) samples = 1;
    if (format != 0)
    {
        if (!xg_get_format_info(format, &fi))
            return E_INVALIDARG;
        bpe = fi.bpe[0];
        block_texels = fi.block_w;
    }
    if (!bpe || (bpe & (bpe - 1u)) != 0 || bpe > 16)
        return E_INVALIDARG;

    if (dim == XG_RESOURCE_DIMENSION_TEXTURE3D)
    {
        static const UINT32 b64k_3d[5][3] = {{64, 32, 32}, {32, 32, 32}, {32, 32, 16}, {32, 16, 16}, {16, 16, 16}};
        UINT32 l = (UINT32)__builtin_ctz(bpe);
        w_el = b64k_3d[l][0];
        h_el = b64k_3d[l][1];
        d_el = b64k_3d[l][2];
    }
    else
    {
        UINT32 elems_log2 = 16u - (UINT32)__builtin_ctz(bpe) - (UINT32)__builtin_ctz(samples);
        UINT32 w_log2 = (elems_log2 + ((__builtin_ctz(samples) & 1) == 0 ? 1u : 0u)) / 2u;
        w_el = 1u << w_log2;
        h_el = 1u << (elems_log2 - w_log2);
        d_el = 1u;
    }

    if (shape_elems)
    {
        shape_elems->WidthInElements = w_el;
        shape_elems->HeightInElements = h_el;
        shape_elems->DepthInElements = d_el;
    }
    if (shape_texels)
    {
        if (format == 0)
            memset(shape_texels, 0, sizeof(*shape_texels));
        else
        {
            shape_texels->WidthInTexels = w_el * block_texels;
            shape_texels->HeightInTexels = h_el * block_texels;
            shape_texels->DepthInTexels = d_el;
        }
    }
    return S_OK;
}

HRESULT CDECL XGCreateBVHComputer(void **out)
{
    struct xg_bvh_computer *c;
    if (!out) return E_POINTER;
    c = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c));
    if (!c) return E_OUTOFMEMORY;
    c->lpVtbl = g_xg_bvh_vtbl;
    c->ref = 1;
    *out = c;
    return S_OK;
}

HRESULT CDECL XGCreateBVHComputer2(void *device, void **out)
{
    HRESULT hr = XGCreateBVHComputer(out);
    if (SUCCEEDED(hr) && out && *out)
        ((struct xg_bvh_computer *)*out)->device = device;
    return hr;
}

HRESULT CDECL XGDecodeDCC(UINT32 blocks, const void *src, const void *keys, void *dst,
        UINT32 format, XG_SWIZZLE_MODE swizzle, XG_RESOURCE_DIMENSION dim, const void *opts)
{
    if (src && dst && blocks)
        memcpy(dst, src, (SIZE_T)blocks * 256u);
    return S_OK;
}

HRESULT CDECL XGDecodeDCCSurface(UINT32 a, UINT32 b, UINT32 format, XG_SWIZZLE_MODE swizzle,
        const void *opts, UINT64 c, UINT64 d, const void *src, const void *keys, void *dst)
{
    FIXME("stub\n");
    return S_OK;
}

HRESULT CDECL XGEncodeDCC(UINT32 blocks, const void *src, void *dst, void *keys, UINT *sizes,
        UINT32 format, XG_SWIZZLE_MODE swizzle, XG_RESOURCE_DIMENSION dim, const void *opts)
{
    if (src && dst && blocks)
        memcpy(dst, src, (SIZE_T)blocks * 256u);
    if (keys && blocks)
        memset(keys, 0xff, blocks); /* uncompressed DCC key = 0xFF */
    if (sizes && blocks)
    {
        UINT32 i;
        for (i = 0; i < blocks; ++i) sizes[i] = 256;
    }
    return S_OK;
}

void CDECL XGEnableExclusiveLocking(BOOL enable)
{
    xg_ensure_init();
    g_xg_lock_enabled = enable;
}

BOOL CDECL XGEnterExclusiveLock(void)
{
    if (!g_xg_lock_enabled) return FALSE;
    xg_ensure_init();
    EnterCriticalSection(&g_xg_lock);
    return TRUE;
}

void CDECL XGLeaveExclusiveLock(void)
{
    if (g_xg_lock_enabled && g_xg_initialized)
        LeaveCriticalSection(&g_xg_lock);
}

HRESULT CDECL XGInitializeLibrary(void)
{
    if (g_xg_initialized) return S_FALSE;
    xg_ensure_init();
    return S_OK;
}

HRESULT CDECL XGTerminateLibrary(void)
{
    if (!g_xg_initialized) return S_FALSE;
    DeleteCriticalSection(&g_xg_lock);
    g_xg_initialized = FALSE;
    return S_OK;
}

void CDECL XGSetHardwareVersion(XG_HARDWARE_VERSION ver)
{
    xg_ensure_init();
    xg_set_hardware_version_internal(ver);
}

HRESULT CDECL XGValidateDescriptor(UINT32 dword_count, const UINT32 *desc, UINT32 flags)
{
    if (!desc || (dword_count != 4 && dword_count != 8))
        return E_INVALIDARG;
    return S_OK;
}

HRESULT CDECL XGShuffleTextureBufferForDirectStorage(const void *src, void *dst, SIZE_T size,
        UINT32 format, UINT32 *out_mode)
{
    if (!src || !dst) return E_INVALIDARG;
    if (size) memcpy(dst, src, size);
    if (out_mode) *out_mode = 0;
    return S_OK;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(inst);
    return TRUE;
}

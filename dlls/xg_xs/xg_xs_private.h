/*
 * Xbox Series X|S Texture Address / Tiling Library (xg_xs.dll) - Internal Header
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

#ifndef __WINE_XG_XS_PRIVATE_H
#define __WINE_XG_XS_PRIVATE_H

#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "wine/debug.h"

#define XG_GPU_PAGE_SIZE_SHIFT 16
#define XG_GPU_PAGE_SIZE_BYTES (1u << XG_GPU_PAGE_SIZE_SHIFT)
#define XG_GPU_PAGE_SIZE_MASK  (XG_GPU_PAGE_SIZE_BYTES - 1u)
#define XG_MAX_MIPS            15u
#define XG_MAX_PLANES          4u
#define XG_MAX_EXTENT          16384u
#define XG_PACKED_TILE         0xffffffffu

typedef enum XG_SWIZZLE_MODE
{
    XG_SWIZZLE_MODE_LINEAR   = 0x00,
    XG_SWIZZLE_MODE_256B_S   = 0x01,
    XG_SWIZZLE_MODE_256B_D   = 0x02,
    XG_SWIZZLE_MODE_256B_R   = 0x03,
    XG_SWIZZLE_MODE_4KB_Z    = 0x04,
    XG_SWIZZLE_MODE_4KB_S    = 0x05,
    XG_SWIZZLE_MODE_4KB_D    = 0x06,
    XG_SWIZZLE_MODE_4KB_R    = 0x07,
    XG_SWIZZLE_MODE_64KB_Z   = 0x08,
    XG_SWIZZLE_MODE_64KB_S   = 0x09,
    XG_SWIZZLE_MODE_64KB_D   = 0x0a,
    XG_SWIZZLE_MODE_64KB_R   = 0x0b,
    XG_SWIZZLE_MODE_VAR_Z    = 0x0c,
    XG_SWIZZLE_MODE_VAR_S    = 0x0d,
    XG_SWIZZLE_MODE_VAR_D    = 0x0e,
    XG_SWIZZLE_MODE_VAR_R    = 0x0f,
    XG_SWIZZLE_MODE_64KB_Z_T = 0x10,
    XG_SWIZZLE_MODE_64KB_S_T = 0x11,
    XG_SWIZZLE_MODE_64KB_D_T = 0x12,
    XG_SWIZZLE_MODE_64KB_R_T = 0x13,
    XG_SWIZZLE_MODE_4KB_Z_X  = 0x14,
    XG_SWIZZLE_MODE_4KB_S_X  = 0x15,
    XG_SWIZZLE_MODE_4KB_D_X  = 0x16,
    XG_SWIZZLE_MODE_4KB_R_X  = 0x17,
    XG_SWIZZLE_MODE_64KB_Z_X = 0x18,
    XG_SWIZZLE_MODE_64KB_S_X = 0x19,
    XG_SWIZZLE_MODE_64KB_D_X = 0x1a,
    XG_SWIZZLE_MODE_64KB_R_X = 0x1b,
    XG_SWIZZLE_MODE_VAR_Z_X  = 0x1c,
    XG_SWIZZLE_MODE_VAR_S_X  = 0x1d,
    XG_SWIZZLE_MODE_VAR_D_X  = 0x1e,
    XG_SWIZZLE_MODE_VAR_R_X  = 0x1f,
    XG_SWIZZLE_MODE_INVALID  = 0xffffffff
} XG_SWIZZLE_MODE;

typedef enum XG_TEXTURE_LAYOUT
{
    XG_TEXTURE_LAYOUT_UNKNOWN                = 0,
    XG_TEXTURE_LAYOUT_ROW_MAJOR              = 1,
    XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE = 2,
    XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE  = 3,
    XG_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR    = 0x100,
    XG_TEXTURE_LAYOUT_SWIZZLE_MODE_4KB_S_X   = 0x115,
    XG_TEXTURE_LAYOUT_SWIZZLE_MODE_64KB_Z_X  = 0x118,
    XG_TEXTURE_LAYOUT_SWIZZLE_MODE_64KB_S_X  = 0x119,
    XG_TEXTURE_LAYOUT_SWIZZLE_MODE_64KB_D_X  = 0x11a,
    XG_TEXTURE_LAYOUT_SWIZZLE_MODE_64KB_R_X  = 0x11b,
    XG_TEXTURE_LAYOUT_SWIZZLE_MODE_MASK      = 0x11f
} XG_TEXTURE_LAYOUT;

typedef enum XG_RESOURCE_DIMENSION
{
    XG_RESOURCE_DIMENSION_UNKNOWN   = 0,
    XG_RESOURCE_DIMENSION_BUFFER    = 1,
    XG_RESOURCE_DIMENSION_TEXTURE1D = 2,
    XG_RESOURCE_DIMENSION_TEXTURE2D = 3,
    XG_RESOURCE_DIMENSION_TEXTURE3D = 4
} XG_RESOURCE_DIMENSION;

typedef enum XG_PLANE_USAGE
{
    XG_PLANE_USAGE_UNUSED                  = 0,
    XG_PLANE_USAGE_DEFAULT                 = 1,
    XG_PLANE_USAGE_COLOR_MASK              = 2,
    XG_PLANE_USAGE_FRAGMENT_MASK           = 3,
    XG_PLANE_USAGE_HTILE                   = 4,
    XG_PLANE_USAGE_LUMA                    = 5,
    XG_PLANE_USAGE_CHROMA                  = 6,
    XG_PLANE_USAGE_DEPTH                   = 7,
    XG_PLANE_USAGE_STENCIL                 = 8,
    XG_PLANE_USAGE_DELTA_COLOR_COMPRESSION = 9
} XG_PLANE_USAGE;

typedef enum XG_HARDWARE_VERSION
{
    XG_HARDWARE_VERSION_XBOX_ONE               = 0,
    XG_HARDWARE_VERSION_XBOX_ONE_S             = 1,
    XG_HARDWARE_VERSION_XBOX_ONE_X             = 2,
    XG_HARDWARE_VERSION_XBOX_ONE_X_DEVKIT      = 3,
    XG_HARDWARE_VERSION_XBOX_SCARLETT_LOCKHART = 4,
    XG_HARDWARE_VERSION_XBOX_SCARLETT_ANACONDA = 5,
    XG_HARDWARE_VERSION_XBOX_SCARLETT_DEVKIT   = 6
} XG_HARDWARE_VERSION;

typedef struct XG_SAMPLE_DESC
{
    UINT Count;
    UINT Quality;
} XG_SAMPLE_DESC;

typedef struct XG_BUFFER_DESC
{
    UINT ByteWidth;
    UINT Usage;
    UINT BindFlags;
    UINT CPUAccessFlags;
    UINT MiscFlags;
    UINT StructureByteStride;
} XG_BUFFER_DESC;

typedef struct XG_TEXTURE1D_DESC
{
    UINT            Width;
    UINT            MipLevels;
    UINT            ArraySize;
    UINT            Format;
    UINT            Usage;
    UINT            BindFlags;
    UINT            CPUAccessFlags;
    UINT            MiscFlags;
    XG_SWIZZLE_MODE SwizzleMode;
    UINT            Pitch;
} XG_TEXTURE1D_DESC;

typedef struct XG_TEXTURE2D_DESC
{
    UINT            Width;
    UINT            Height;
    UINT            MipLevels;
    UINT            ArraySize;
    UINT            Format;
    XG_SAMPLE_DESC  SampleDesc;
    UINT            Usage;
    UINT            BindFlags;
    UINT            CPUAccessFlags;
    UINT            MiscFlags;
    XG_SWIZZLE_MODE SwizzleMode;
    UINT            Pitch;
} XG_TEXTURE2D_DESC;

typedef struct XG_TEXTURE3D_DESC
{
    UINT            Width;
    UINT            Height;
    UINT            Depth;
    UINT            MipLevels;
    UINT            Format;
    UINT            Usage;
    UINT            BindFlags;
    UINT            CPUAccessFlags;
    UINT            MiscFlags;
    XG_SWIZZLE_MODE SwizzleMode;
    UINT            Pitch;
} XG_TEXTURE3D_DESC;

typedef struct XG_RESOURCE_DESC
{
    XG_RESOURCE_DIMENSION Dimension;
    UINT64                Alignment;
    UINT64                Width;
    UINT                  Height;
    UINT16                DepthOrArraySize;
    UINT16                MipLevels;
    UINT                  Format;
    XG_SAMPLE_DESC        SampleDesc;
    XG_TEXTURE_LAYOUT     Layout;
    UINT                  MiscFlags;
} XG_RESOURCE_DESC;

typedef struct XG_MIPLEVEL_LAYOUT
{
    UINT64          SizeBytes;
    UINT64          OffsetBytes;
    UINT64          Slice2DSizeBytes;
    UINT32          PitchPixels;
    UINT32          PitchBytes;
    UINT32          AlignmentBytes;
    UINT32          PaddedWidthElements;
    UINT32          PaddedHeightElements;
    UINT32          PaddedDepthOrArraySize;
    UINT32          WidthElements;
    UINT32          HeightElements;
    UINT32          WidthPixels;
    UINT32          HeightPixels;
    UINT32          DepthOrArraySize;
    UINT32          SampleCount;
    XG_SWIZZLE_MODE SwizzleMode;
    UINT64          BankRotationAddressBitMask;
    UINT64          BankRotationBytesPerSlice;
    UINT32          SliceDepthElements;
    UINT32          IsMipTail;
    UINT32          MipTailOffsetElementsX : 11;
    UINT32          MipTailOffsetElementsY : 11;
    UINT32          MipTailOffsetElementsZ : 10;
} XG_MIPLEVEL_LAYOUT;

typedef struct XG_PLANE_LAYOUT
{
    XG_PLANE_USAGE     Usage;
    UINT64             SizeBytes;
    UINT64             SliceSizeBytes;
    UINT64             BaseOffsetBytes;
    UINT64             BaseAlignmentBytes;
    UINT32             BytesPerElement;
    UINT32             StandardMipCount;
    UINT32             MipTailMipCount;
    XG_MIPLEVEL_LAYOUT MipLayout[XG_MAX_MIPS];
} XG_PLANE_LAYOUT;

typedef struct XG_RESOURCE_LAYOUT
{
    UINT64                SizeBytes;
    UINT64                BaseAlignmentBytes;
    UINT32                MipLevels;
    UINT32                Planes;
    XG_PLANE_LAYOUT       Plane[XG_MAX_PLANES];
    XG_RESOURCE_DIMENSION Dimension;
} XG_RESOURCE_LAYOUT;

typedef struct XG_SUBRESOURCE_TILING
{
    UINT32 WidthInTiles;
    UINT16 HeightInTiles;
    UINT16 DepthInTiles;
    UINT32 StartTileIndexInOverallResource;
} XG_SUBRESOURCE_TILING;

typedef struct XG_TILE_SHAPE
{
    UINT32 WidthInTexels;
    UINT32 HeightInTexels;
    UINT32 DepthInTexels;
} XG_TILE_SHAPE;

typedef struct XG_TILE_SHAPE_ELEMENTS
{
    UINT32 WidthInElements;
    UINT32 HeightInElements;
    UINT32 DepthInElements;
} XG_TILE_SHAPE_ELEMENTS;

typedef struct XG_PACKED_MIP_DESC
{
    UINT8  NumStandardMips;
    UINT8  NumPackedMips;
    UINT32 NumTilesForPackedMips;
    UINT32 StartTileIndexInOverallResource;
} XG_PACKED_MIP_DESC;

typedef struct XG_DESCRIPTOR_TEXTURE_VIEW
{
    UINT32 Dword[8];
} XG_DESCRIPTOR_TEXTURE_VIEW;

typedef struct XG_SWIZZLE_PATTERN_INFO
{
    UINT32 EquationIndex;
    UINT32 BlockWidth;
    UINT32 BlockHeight;
    UINT32 BlockSlices;
} XG_SWIZZLE_PATTERN_INFO;

C_ASSERT(sizeof(XG_RESOURCE_DESC)   == 0x38);
C_ASSERT(sizeof(XG_MIPLEVEL_LAYOUT) == 0x70);
C_ASSERT(sizeof(XG_PLANE_LAYOUT)    == 0x6c8);
C_ASSERT(sizeof(XG_RESOURCE_LAYOUT) == 0x1b40);

/* Format metadata */
struct xg_format_info
{
    UINT32         format;
    UINT8          planes;
    UINT8          block_w;
    UINT8          block_h;
    UINT8          bpe[2];
    XG_PLANE_USAGE usage[2];
    bool           is_depth;
    bool           is_stencil;
    bool           is_yuv;
};

/* Immutable address contributions shared by planes with the same equation. */
struct xg_swizzle_table
{
    UINT32 pat_x[256];
    UINT32 pat_y[256];
    UINT32 pat_z[64];
    UINT16 xor_tile_x_step[9][16]; /* Indexed by the log2 of the tile width. */
    UINT16 xor_y_step[16];
    UINT32 pat_mask_x;
    UINT32 pat_mask_y;
    UINT32 pat_mask_z;
};

/* Computed per-plane swizzle parameters for fast addressing/tiling */
struct xg_plane_swizzle
{
    XG_RESOURCE_DIMENSION dim;
    XG_SWIZZLE_MODE       swizzle;
    UINT32                width_texels;
    UINT32                height_texels;
    UINT32                depth_or_array;
    UINT32                mips;
    UINT32                samples;
    UINT32                bpe;
    UINT32                block_texels; /* 1 or 4 */
    UINT32                tile_w;
    UINT32                tile_h;
    UINT32                tile_d;
    UINT32                block_log2;   /* 0 for linear, 8/12/16 */
    UINT32                slices;       /* array slices or depth slabs */
    UINT32                first_tail_mip;
    UINT64                slice_size;
    UINT64                base_offset;
    bool                  thick;
    bool                  is_xor;
    bool                  is_series_x;
    int                   xor_family;   /* 0..11 or -1 */
    const struct xg_swizzle_table *table;
    UINT32                mip_tail_x[XG_MAX_MIPS];
    UINT32                mip_tail_y[XG_MAX_MIPS];
    UINT32                mip_tail_byte_offset[XG_MAX_MIPS];
};

struct xg_detile_params
{
    UINT64 offset, bytes;
    UINT32 width, height, bpe, tile_w, tile_h, tile_log2, pitch_tiles;
    UINT32 offsets[512]; /* Two 256-entry tables in DWORDs. */
};

BOOL __cdecl XGWineGetDetileParams(void *computer, struct xg_detile_params *params);

bool xg_get_format_info(UINT32 format, struct xg_format_info *out);
bool xg_is_series_x_hardware(void);
void xg_set_hardware_version_internal(XG_HARDWARE_VERSION ver);

HRESULT xg_compute_plane_layout(XG_RESOURCE_DIMENSION dim, UINT32 width, UINT32 height,
        UINT32 depth_or_array, UINT32 mips, UINT32 samples, UINT32 bpe, UINT32 block_texels,
        XG_PLANE_USAGE usage, XG_SWIZZLE_MODE swizzle, UINT32 pitch_override_bytes,
        bool is_series_x, XG_PLANE_LAYOUT *plane_out, struct xg_plane_swizzle *swiz_out);

HRESULT xg_compute_resource_layout(const XG_RESOURCE_DESC *desc, UINT32 pitch_override,
        bool is_series_x, XG_RESOURCE_LAYOUT *layout_out, struct xg_plane_swizzle swiz_out[XG_MAX_PLANES]);

UINT64 xg_texel_offset_bytes(const XG_PLANE_LAYOUT *plane, const struct xg_plane_swizzle *swiz,
        UINT32 mip, UINT64 x, UINT32 y, UINT32 z);

HRESULT xg_offset_to_coord(const XG_PLANE_LAYOUT *plane, const struct xg_plane_swizzle *swiz,
        UINT64 offset_in_plane, UINT32 *mip_out, UINT64 *x_out, UINT32 *y_out, UINT32 *z_out);

HRESULT xg_copy_subresource(const XG_PLANE_LAYOUT *plane, const struct xg_plane_swizzle *swiz,
        void *tiled_base, UINT32 subresource, void *linear_data,
        UINT32 row_pitch, UINT32 slice_pitch, bool detile, UINT32 first_row, UINT32 end_row,
        UINT32 linear_first_row, UINT64 tiled_origin, UINT64 tiled_size);

typedef HRESULT (CDECL *xg_copy_texture_rows_fn)(void *, void *, UINT32, const void *, UINT32, UINT32, UINT32, UINT32);
typedef HRESULT (CDECL *xg_get_texture_band_layout_fn)(void *, UINT32, UINT64, UINT64, UINT32,
        UINT32 *, UINT32 *, UINT64 *);
typedef HRESULT (CDECL *xg_copy_texture_band_fn)(void *, void *, UINT32, const void *, UINT64, UINT64,
        UINT32, UINT32, UINT32);

XG_SWIZZLE_MODE xg_layout_to_swizzle(XG_RESOURCE_DIMENSION dim, UINT32 layout, UINT32 misc_flags);
XG_SWIZZLE_MODE xg_choose_swizzle_mode(XG_RESOURCE_DIMENSION dim, UINT32 format,
        UINT32 width, UINT32 height, UINT32 depth_or_array, UINT32 samples,
        UINT32 misc_flags, bool optimize_memory, bool tiled_resource);

#endif /* __WINE_XG_XS_PRIVATE_H */

/*
 * Xbox Series X|S Texture Address / Tiling Library (xg_xs.dll) - Format Table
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

bool xg_get_format_info(UINT32 format, struct xg_format_info *out)
{
    memset(out, 0, sizeof(*out));
    out->format = format;
    out->planes = 1;
    out->block_w = 1;
    out->block_h = 1;
    out->usage[0] = XG_PLANE_USAGE_DEFAULT;

    switch (format)
    {
    /* 128-bit (16 BPE) */
    case 1: case 2: case 3: case 4: /* R32G32B32A32_* */
        out->bpe[0] = 16;
        return true;

    /* 96-bit (treated as 12 BPE; rare buffer/linear) */
    case 5: case 6: case 7: case 8: /* R32G32B32_* */
        out->bpe[0] = 12;
        return true;

    /* 64-bit (8 BPE) */
    case 9: case 10: case 11: case 12: case 13: case 14: /* R16G16B16A16_* */
    case 15: case 16: case 17: case 18:                  /* R32G32_* */
    case 102:                                            /* Y416 */
        out->bpe[0] = 8;
        return true;

    /* D32_FLOAT_S8X24_UINT (2 planes: 4B depth + 1B stencil) */
    case 19: case 20: case 21: case 22:
        out->planes = 2;
        out->bpe[0] = 4;
        out->bpe[1] = 1;
        out->usage[0] = XG_PLANE_USAGE_DEPTH;
        out->usage[1] = XG_PLANE_USAGE_STENCIL;
        out->is_depth = true;
        out->is_stencil = true;
        return true;

    /* 32-bit (4 BPE) */
    case 23: case 24: case 25:                           /* R10G10B10A2_* */
    case 26:                                             /* R11G11B10_FLOAT */
    case 27: case 28: case 29: case 30: case 31: case 32:/* R8G8B8A8_* */
    case 33: case 34: case 35: case 36: case 37: case 38:/* R16G16_* */
    case 39: case 41: case 42: case 43:                  /* R32_* */
    case 67:                                             /* R9G9B9E5_SHAREDEXP */
    case 68: case 69:                                    /* R8G8_B8G8 / G8R8_G8B8 */
    case 87: case 88: case 89: case 90: case 91: case 92: case 93: /* B8G8R8A8/X8, XR_BIAS */
    case 100: case 101: case 107: case 108:              /* AYUV, Y410, YUY2, Y210 */
    case 116: case 117: case 189: case 191:              /* Xbox 7E3/6E4/SNORM_A2/R24G8 */
        out->bpe[0] = 4;
        return true;

    /* D32_FLOAT */
    case 40:
        out->bpe[0] = 4;
        out->usage[0] = XG_PLANE_USAGE_DEPTH;
        out->is_depth = true;
        return true;

    /* D24_UNORM_S8_UINT (on Scarlett stored as 2 planes: 4B depth + 1B stencil, or 4B combined) */
    case 44: case 45: case 46: case 47:
        out->planes = 2;
        out->bpe[0] = 4;
        out->bpe[1] = 1;
        out->usage[0] = XG_PLANE_USAGE_DEPTH;
        out->usage[1] = XG_PLANE_USAGE_STENCIL;
        out->is_depth = true;
        out->is_stencil = true;
        return true;

    /* 16-bit (2 BPE) */
    case 48: case 49: case 50: case 51: case 52:         /* R8G8_* */
    case 53: case 54: case 56: case 57: case 58: case 59:/* R16_* */
    case 85: case 86: case 115:                          /* B5G6R5, B5G5R5A1, B4G4R4A4 */
    case 114:                                            /* A8P8 */
        out->bpe[0] = 2;
        return true;

    /* D16_UNORM */
    case 55:
        out->bpe[0] = 2;
        out->usage[0] = XG_PLANE_USAGE_DEPTH;
        out->is_depth = true;
        return true;

    /* Xbox D16_UNORM_S8_UINT (2 planes: 2B depth + 1B stencil) */
    case 118: case 119: case 120:
        out->planes = 2;
        out->bpe[0] = 2;
        out->bpe[1] = 1;
        out->usage[0] = XG_PLANE_USAGE_DEPTH;
        out->usage[1] = XG_PLANE_USAGE_STENCIL;
        out->is_depth = true;
        out->is_stencil = true;
        return true;

    /* 8-bit (1 BPE) */
    case 60: case 61: case 62: case 63: case 64: case 65:/* R8_*, A8 */
    case 66: case 111: case 112: case 113: case 190:     /* R1, AI44, IA44, P8, R4G4 */
        out->bpe[0] = 1;
        return true;

    /* BC1 / BC4: 4x4 block = 8 bytes */
    case 70: case 71: case 72:                           /* BC1 */
    case 79: case 80: case 81:                           /* BC4 */
        out->block_w = 4;
        out->block_h = 4;
        out->bpe[0] = 8;
        return true;

    /* BC2 / BC3 / BC5 / BC6H / BC7: 4x4 block = 16 bytes */
    case 73: case 74: case 75:                           /* BC2 */
    case 76: case 77: case 78:                           /* BC3 */
    case 82: case 83: case 84:                           /* BC5 */
    case 94: case 95: case 96:                           /* BC6H */
    case 97: case 98: case 99:                           /* BC7 */
        out->block_w = 4;
        out->block_h = 4;
        out->bpe[0] = 16;
        return true;

    /* YUV planar 2-plane formats */
    case 103: case 106: case 110:                        /* NV12, 420_OPAQUE, NV11 */
        out->planes = 2;
        out->bpe[0] = 1;
        out->bpe[1] = 2;
        out->usage[0] = XG_PLANE_USAGE_LUMA;
        out->usage[1] = XG_PLANE_USAGE_CHROMA;
        out->is_yuv = true;
        return true;

    case 104: case 105:                                  /* P010, P016 */
        out->planes = 2;
        out->bpe[0] = 2;
        out->bpe[1] = 4;
        out->usage[0] = XG_PLANE_USAGE_LUMA;
        out->usage[1] = XG_PLANE_USAGE_CHROMA;
        out->is_yuv = true;
        return true;

    case 109:                                            /* Y216 */
        out->bpe[0] = 8;
        return true;

    default:
        return false;
    }
}

/*
 * Xbox Series X|S BCPack Decoder (BC1, BC3, BC4, BC5, BC6H, BC7)
 * 100% pure C, in-tree inside dlls/xcrdapi (zero external dependencies)
 *
 * Decodes 12/16-lane interleaved rANS streams using 128 static models,
 * 256-block rolling history, and per-format 255-entry dictionaries into
 * L1-resident 256-block strips.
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

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#ifdef __WINESRC__
#include <stdarg.h>
#include "windef.h"
#include "winbase.h"
#endif

#include "bcpack.h"
#include "bcpack_tables.h"

#define BCP_MODELS      128u
#define BCP_BUCKETS     9u
#define BCP_HISTORY     256u
#define BCP_DICTIONARY  255u
#define BCP_STRIP       256u
#define BCP_LOW         (1u << 24)
#define BCP_ROUND_BYTES 8u
#define BCP_NONE        (-1)

/* SWAR masks for 16 packed 3-bit lanes in bits 0..47 of a uint64_t */
#define M3_LO2 0x00006db6db6db6dbULL /* 0o3333333333333333 */
#define M3_HI1 0x0000924924924924ULL /* 0o4444444444444444 */
#define M3_LSB 0x0000249249249249ULL /* 0o1111111111111111 */

struct bcp_bucket
{
    uint64_t recip;
    uint16_t eff_start;
    uint16_t eff_freq;
    uint16_t last_slot;
    uint8_t  base_sym;
    uint8_t  pad;
};

struct bcp_model
{
    struct bcp_bucket buckets[16];
    uint8_t           window[256];
};

struct bcp_ctrl7_meta
{
    uint16_t ctrl;
    uint16_t header_bits;
    uint16_t anchor_mask;
    uint8_t  header_len;
    uint8_t  mode;
    uint8_t  subsets;
    uint8_t  columns;
    bool     has_pbits;
    uint8_t  idx_bits[2];
    uint8_t  prec[4];
    uint8_t  order[4];
};

struct bcp_bc1_entry
{
    uint8_t  ep[6];
    uint32_t ix;
};

struct bcp_bc3_entry
{
    uint8_t  ep[8];
    uint64_t ix_a;
    uint32_t ix_c;
};

struct bcp_bc4_entry
{
    uint8_t  ep[2];
    uint64_t ix;
};

struct bcp_bc5_entry
{
    uint8_t  ep[4];
    uint64_t ix0;
    uint64_t ix1;
};

struct bcp_bc6_ep
{
    uint16_t e[4][3];
};

struct bcp_bc6_ix
{
    uint8_t mode;
    int16_t ix[16];
};

struct bcp_bc6_entry
{
    struct bcp_bc6_ep ep;
    struct bcp_bc6_ix ix;
};

struct bcp_bc7_ep
{
    uint16_t ctrl;
    uint16_t rows[3][8];
};

struct bcp_bc7_ix
{
    uint8_t bits[2];
    int16_t ix[2][16];
};

struct bcp_bc7_entry
{
    struct bcp_bc7_ep ep;
    struct bcp_bc7_ix ix;
};

struct bcp_tables
{
    struct bcp_model      models[BCP_MODELS];
    uint16_t              rank1_quad[256];
    uint8_t               rank3a_pair[64];
    uint16_t              rank3c_quad[256];
    uint8_t               rank4_pair[64];
    uint8_t               rank5_pair[64];
    struct bcp_ctrl7_meta ctrl7_meta[512];
    struct bcp_bc1_entry  bc1[BCP_DICTIONARY];
    struct bcp_bc3_entry  bc3[BCP_DICTIONARY];
    struct bcp_bc4_entry  bc4[BCP_DICTIONARY];
    struct bcp_bc5_entry  bc5[BCP_DICTIONARY];
    struct bcp_bc6_entry  bc6[BCP_DICTIONARY];
    struct bcp_bc7_entry  bc7[BCP_DICTIONARY];
    uint8_t               spread4[16];
    uint16_t              spread8[256];
    int8_t                nibbles[256][2];
};

static const uint8_t BC1_WIDTHS[12] = { 7, 7, 4, 5, 4, 4, 5, 4, 7, 7, 7, 7 };
static const uint8_t BC3_WIDTHS[12] = { 3, 3, 7, 5, 5, 5, 5, 4, 5, 4, 7, 7 };
static const uint8_t BC4_WIDTHS[12] = { 7, 7, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5 };
static const uint8_t BC5_WIDTHS[12] = { 3, 3, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5 };
static const uint8_t BC6_WIDTHS[16] = { 3, 3, 7, 7, 7, 4, 4, 4, 5, 5, 5, 7, 7, 7, 7, 4 };
static const uint8_t BC7_WIDTHS[16] = { 3, 3, 7, 7, 7, 7, 7, 6, 6, 4, 5, 7, 7, 7, 7, 4 };

static const uint8_t ANCHOR2[64] = {
    15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15, 2, 8, 2, 2, 8, 8,15, 2, 8,
     2, 2, 8, 8, 2, 2,15,15, 6, 8, 2, 8,15,15, 2, 8, 2, 2, 2,15,15, 6, 6, 2, 6, 8,
    15,15, 2, 2,15,15,15,15,15, 2, 2,15,
};
static const uint8_t ANCHOR3A[64] = {
     3, 3,15,15, 8, 3,15,15, 8, 8, 6, 6, 6, 5, 3, 3, 3, 3, 8,15, 3, 3, 6,10, 5, 8,
     8, 6, 8, 5,15,15, 8,15, 3, 5, 6,10, 8,15,15, 3,15, 5,15,15,15,15, 3,15, 5, 5,
     5, 8, 5,10, 5,10, 8,13,15,12, 3, 3,
};
static const uint8_t ANCHOR3B[64] = {
    15, 8, 8, 3,15,15, 3, 8,15,15,15,15,15,15,15, 8,15, 8,15, 3,15, 8,15, 8, 3,15,
     6,10,15,15,10, 8,15, 3,15,10,10, 8, 9,10, 6,15, 8,15, 3, 6, 6, 8,15, 3,15,15,
    15,15,15,15,15,15,15,15, 3,15,15, 8,
};

static const uint8_t BC7_BITS[8][4] = {
    { 4, 4, 4, 0 }, { 6, 6, 6, 0 }, { 5, 5, 5, 0 }, { 7, 7, 7, 0 },
    { 5, 5, 5, 6 }, { 7, 7, 7, 8 }, { 7, 7, 7, 7 }, { 5, 5, 5, 5 },
};
static const uint8_t BC7_INDEX[8][2] = {
    { 3, 0 }, { 3, 0 }, { 2, 0 }, { 2, 0 },
    { 3, 2 }, { 2, 2 }, { 4, 0 }, { 2, 0 },
};

static const uint8_t BC6_BITS[15][4] = {
    {  0,  0,  0,  0 },
    { 10,  5,  5,  5 }, {  7,  6,  6,  6 }, { 11,  5,  4,  4 }, { 11,  4,  5,  4 },
    { 11,  4,  4,  5 }, {  9,  5,  5,  5 }, {  8,  6,  5,  5 }, {  8,  5,  6,  5 },
    {  8,  5,  5,  6 }, {  6,  6,  6,  6 }, { 10, 10, 10, 10 }, { 11,  9,  9,  9 },
    { 12,  8,  8,  8 }, { 16,  4,  4,  4 },
};
static const uint64_t BC6_CODE_VAL[15] = {
    0, 0, 1, 2, 6, 10, 14, 18, 22, 26, 30, 3, 7, 11, 15,
};
static const uint32_t BC6_CODE_LEN[15] = {
    0, 2, 2, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
};

struct bcp_run { uint8_t ch, ep, first, len; };
#define R_CH 0
#define G_CH 1
#define B_CH 2
#define D_RUN { 3, 0, 0, 5 }

static const struct bcp_run BC6_L1[]  = { {G_CH,2,4,1},{B_CH,2,4,1},{B_CH,3,4,1},{R_CH,0,0,10},{G_CH,0,0,10},{B_CH,0,0,10},{R_CH,1,0,5},{G_CH,3,4,1},{G_CH,2,0,4},{G_CH,1,0,5},{B_CH,3,0,1},{G_CH,3,0,4},{B_CH,1,0,5},{B_CH,3,1,1},{B_CH,2,0,4},{R_CH,2,0,5},{B_CH,3,2,1},{R_CH,3,0,5},{B_CH,3,3,1},D_RUN };
static const struct bcp_run BC6_L2[]  = { {G_CH,2,5,1},{G_CH,3,4,1},{G_CH,3,5,1},{R_CH,0,0,7},{B_CH,3,0,1},{B_CH,3,1,1},{B_CH,2,4,1},{G_CH,0,0,7},{B_CH,2,5,1},{B_CH,3,2,1},{G_CH,2,4,1},{B_CH,0,0,7},{B_CH,3,3,1},{B_CH,3,5,1},{B_CH,3,4,1},{R_CH,1,0,6},{G_CH,2,0,4},{G_CH,1,0,6},{G_CH,3,0,4},{B_CH,1,0,6},{B_CH,2,0,4},{R_CH,2,0,6},{R_CH,3,0,6},D_RUN };
static const struct bcp_run BC6_L3[]  = { {R_CH,0,0,10},{G_CH,0,0,10},{B_CH,0,0,10},{R_CH,1,0,5},{R_CH,0,10,1},{G_CH,2,0,4},{G_CH,1,0,4},{G_CH,0,10,1},{B_CH,3,0,1},{G_CH,3,0,4},{B_CH,1,0,4},{B_CH,0,10,1},{B_CH,3,1,1},{B_CH,2,0,4},{R_CH,2,0,5},{B_CH,3,2,1},{R_CH,3,0,5},{B_CH,3,3,1},D_RUN };
static const struct bcp_run BC6_L4[]  = { {R_CH,0,0,10},{G_CH,0,0,10},{B_CH,0,0,10},{R_CH,1,0,4},{R_CH,0,10,1},{G_CH,3,4,1},{G_CH,2,0,4},{G_CH,1,0,5},{G_CH,0,10,1},{G_CH,3,0,4},{B_CH,1,0,4},{B_CH,0,10,1},{B_CH,3,1,1},{B_CH,2,0,4},{R_CH,2,0,4},{B_CH,3,0,1},{B_CH,3,2,1},{R_CH,3,0,4},{G_CH,2,4,1},{B_CH,3,3,1},D_RUN };
static const struct bcp_run BC6_L5[]  = { {R_CH,0,0,10},{G_CH,0,0,10},{B_CH,0,0,10},{R_CH,1,0,4},{R_CH,0,10,1},{B_CH,2,4,1},{G_CH,2,0,4},{G_CH,1,0,4},{G_CH,0,10,1},{B_CH,3,0,1},{G_CH,3,0,4},{B_CH,1,0,5},{B_CH,0,10,1},{B_CH,2,0,4},{R_CH,2,0,4},{B_CH,3,1,1},{B_CH,3,2,1},{R_CH,3,0,4},{B_CH,3,4,1},{B_CH,3,3,1},D_RUN };
static const struct bcp_run BC6_L6[]  = { {R_CH,0,0,9},{B_CH,2,4,1},{G_CH,0,0,9},{G_CH,2,4,1},{B_CH,0,0,9},{B_CH,3,4,1},{R_CH,1,0,5},{G_CH,3,4,1},{G_CH,2,0,4},{G_CH,1,0,5},{B_CH,3,0,1},{G_CH,3,0,4},{B_CH,1,0,5},{B_CH,3,1,1},{B_CH,2,0,4},{R_CH,2,0,5},{B_CH,3,2,1},{R_CH,3,0,5},{B_CH,3,3,1},D_RUN };
static const struct bcp_run BC6_L7[]  = { {R_CH,0,0,8},{G_CH,3,4,1},{B_CH,2,4,1},{G_CH,0,0,8},{B_CH,3,2,1},{G_CH,2,4,1},{B_CH,0,0,8},{B_CH,3,3,1},{B_CH,3,4,1},{R_CH,1,0,6},{G_CH,2,0,4},{G_CH,1,0,5},{B_CH,3,0,1},{G_CH,3,0,4},{B_CH,1,0,5},{B_CH,3,1,1},{B_CH,2,0,4},{R_CH,2,0,6},{R_CH,3,0,6},D_RUN };
static const struct bcp_run BC6_L8[]  = { {R_CH,0,0,8},{B_CH,3,0,1},{B_CH,2,4,1},{G_CH,0,0,8},{G_CH,2,5,1},{G_CH,2,4,1},{B_CH,0,0,8},{G_CH,3,5,1},{B_CH,3,4,1},{R_CH,1,0,5},{G_CH,3,4,1},{G_CH,2,0,4},{G_CH,1,0,6},{G_CH,3,0,4},{B_CH,1,0,5},{B_CH,3,1,1},{B_CH,2,0,4},{R_CH,2,0,5},{B_CH,3,2,1},{R_CH,3,0,5},{B_CH,3,3,1},D_RUN };
static const struct bcp_run BC6_L9[]  = { {R_CH,0,0,8},{B_CH,3,1,1},{B_CH,2,4,1},{G_CH,0,0,8},{B_CH,2,5,1},{G_CH,2,4,1},{B_CH,0,0,8},{B_CH,3,5,1},{B_CH,3,4,1},{R_CH,1,0,5},{G_CH,3,4,1},{G_CH,2,0,4},{G_CH,1,0,5},{B_CH,3,0,1},{G_CH,3,0,4},{B_CH,1,0,6},{B_CH,2,0,4},{R_CH,2,0,5},{B_CH,3,2,1},{R_CH,3,0,5},{B_CH,3,3,1},D_RUN };
static const struct bcp_run BC6_L10[] = { {R_CH,0,0,6},{G_CH,3,4,1},{B_CH,3,0,1},{B_CH,3,1,1},{B_CH,2,4,1},{G_CH,0,0,6},{G_CH,2,5,1},{B_CH,2,5,1},{B_CH,3,2,1},{G_CH,2,4,1},{B_CH,0,0,6},{G_CH,3,5,1},{B_CH,3,3,1},{B_CH,3,5,1},{B_CH,3,4,1},{R_CH,1,0,6},{G_CH,2,0,4},{G_CH,1,0,6},{G_CH,3,0,4},{B_CH,1,0,6},{B_CH,2,0,4},{R_CH,2,0,6},{R_CH,3,0,6},D_RUN };
static const struct bcp_run BC6_L11[] = { {R_CH,0,0,10},{G_CH,0,0,10},{B_CH,0,0,10},{R_CH,1,0,10},{G_CH,1,0,10},{B_CH,1,0,10} };
static const struct bcp_run BC6_L12[] = { {R_CH,0,0,10},{G_CH,0,0,10},{B_CH,0,0,10},{R_CH,1,0,9},{R_CH,0,10,1},{G_CH,1,0,9},{G_CH,0,10,1},{B_CH,1,0,9},{B_CH,0,10,1} };
static const struct bcp_run BC6_L13[] = { {R_CH,0,0,10},{G_CH,0,0,10},{B_CH,0,0,10},{R_CH,1,0,8},{R_CH,0,10,2},{G_CH,1,0,8},{G_CH,0,10,2},{B_CH,1,0,8},{B_CH,0,10,2} };
static const struct bcp_run BC6_L14[] = { {R_CH,0,0,10},{G_CH,0,0,10},{B_CH,0,0,10},{R_CH,1,0,4},{R_CH,0,10,6},{G_CH,1,0,4},{G_CH,0,10,6},{B_CH,1,0,4},{B_CH,0,10,6} };

static const struct { const struct bcp_run *runs; uint32_t count; } BC6_LAYOUTS[15] = {
    { NULL, 0 },
    { BC6_L1,  (uint32_t)(sizeof(BC6_L1)/sizeof(BC6_L1[0])) },
    { BC6_L2,  (uint32_t)(sizeof(BC6_L2)/sizeof(BC6_L2[0])) },
    { BC6_L3,  (uint32_t)(sizeof(BC6_L3)/sizeof(BC6_L3[0])) },
    { BC6_L4,  (uint32_t)(sizeof(BC6_L4)/sizeof(BC6_L4[0])) },
    { BC6_L5,  (uint32_t)(sizeof(BC6_L5)/sizeof(BC6_L5[0])) },
    { BC6_L6,  (uint32_t)(sizeof(BC6_L6)/sizeof(BC6_L6[0])) },
    { BC6_L7,  (uint32_t)(sizeof(BC6_L7)/sizeof(BC6_L7[0])) },
    { BC6_L8,  (uint32_t)(sizeof(BC6_L8)/sizeof(BC6_L8[0])) },
    { BC6_L9,  (uint32_t)(sizeof(BC6_L9)/sizeof(BC6_L9[0])) },
    { BC6_L10, (uint32_t)(sizeof(BC6_L10)/sizeof(BC6_L10[0])) },
    { BC6_L11, (uint32_t)(sizeof(BC6_L11)/sizeof(BC6_L11[0])) },
    { BC6_L12, (uint32_t)(sizeof(BC6_L12)/sizeof(BC6_L12[0])) },
    { BC6_L13, (uint32_t)(sizeof(BC6_L13)/sizeof(BC6_L13[0])) },
    { BC6_L14, (uint32_t)(sizeof(BC6_L14)/sizeof(BC6_L14[0])) },
};

static inline uint8_t rd_u8( const uint8_t **p )
{
    uint8_t v = **p;
    (*p)++;
    return v;
}

static inline uint16_t rd_u16( const uint8_t **p )
{
    uint16_t v = (uint16_t)(*p)[0] | ((uint16_t)(*p)[1] << 8);
    (*p) += 2;
    return v;
}

static inline uint32_t pack_ix2( const uint8_t *ix )
{
    uint32_t out = 0, k;
    for (k = 0; k < 16; ++k)
        out |= (uint32_t)(ix[k] & 3u) << (2u * k);
    return out;
}

static inline uint64_t pack_ix3( const uint8_t *ix )
{
    uint64_t out = 0;
    uint32_t k;
    for (k = 0; k < 16; ++k)
        out |= (uint64_t)(ix[k] & 7u) << (3u * k);
    return out;
}

static bool bc7_has_pbits( uint16_t mode )
{
    return mode == 0 || mode == 1 || mode == 3 || mode == 6 || mode == 7;
}

static uint32_t bc7_rotation( uint16_t ctrl )
{
    uint16_t mode = ctrl & 7u;
    if (mode == 4 || mode == 5)
        return (ctrl >> 3) & 3u;
    return 0;
}

static void build_ctrl7_meta( uint16_t ctrl, struct bcp_ctrl7_meta *m )
{
    uint16_t mode, subsets, part;
    uint32_t rot;
    uint8_t tmp;

    memset( m, 0, sizeof(*m) );
    if (!ctrl) return;

    mode = ctrl & 7u;
    subsets = (ctrl & 0xffu) >> 6;
    part = (ctrl >> 8) & 63u;
    rot = bc7_rotation( ctrl );

    memcpy( m->prec, BC7_BITS[mode], 4 );
    if (rot != 0)
    {
        tmp = m->prec[3];
        m->prec[3] = m->prec[rot - 1];
        m->prec[rot - 1] = tmp;
    }
    else if (bc7_has_pbits( mode ))
    {
        m->prec[0]++;
    }

    m->order[0] = 0; m->order[1] = 1; m->order[2] = 2; m->order[3] = 3;
    if (rot != 0)
    {
        tmp = m->order[3];
        m->order[3] = m->order[rot - 1];
        m->order[rot - 1] = tmp;
    }

    if (subsets == 2)
        m->anchor_mask = (uint16_t)(1u | (1u << ANCHOR2[part]));
    else if (subsets == 3)
        m->anchor_mask = (uint16_t)(1u | (1u << ANCHOR3A[part]) | (1u << ANCHOR3B[part]));
    else
        m->anchor_mask = 1u;

    m->header_bits = (uint16_t)(1u << mode);
    m->header_len = (uint8_t)(mode + 1u);
    switch (mode)
    {
    case 0:
        m->header_bits |= (uint16_t)((part & 0xfu) << m->header_len);
        m->header_len += 4;
        break;
    case 1: case 2: case 3: case 7:
        m->header_bits |= (uint16_t)((part & 0x3fu) << m->header_len);
        m->header_len += 6;
        break;
    case 4:
        m->header_bits |= (uint16_t)((rot & 3u) << m->header_len);
        m->header_len += 2;
        m->header_bits |= (uint16_t)(((ctrl >> 5) & 1u) << m->header_len);
        m->header_len += 1;
        break;
    case 5:
        m->header_bits |= (uint16_t)((rot & 3u) << m->header_len);
        m->header_len += 2;
        break;
    default:
        break;
    }

    m->ctrl = ctrl;
    m->mode = (uint8_t)mode;
    m->subsets = (uint8_t)subsets;
    m->columns = m->prec[3] ? 8u : 6u;
    m->has_pbits = bc7_has_pbits( mode );
    m->idx_bits[0] = BC7_INDEX[mode][0];
    m->idx_bits[1] = BC7_INDEX[mode][1];
}

static bool init_tables( struct bcp_tables *t )
{
    const uint8_t *p = bcpack_tables_raw;
    uint32_t m, b, i, k, w;

    memset( t, 0, sizeof(*t) );

    /* Precompute SPREAD4, SPREAD8, NIBBLES */
    for (i = 0; i < 16; ++i)
    {
        uint8_t out = 0;
        for (k = 0; k < 4; ++k)
            out |= (uint8_t)(((i >> k) & 1u) << (2u * k));
        t->spread4[i] = out;
    }
    for (i = 0; i < 256; ++i)
    {
        uint8_t even = 0, odd = 0;
        t->spread8[i] = (uint16_t)t->spread4[i & 15u] | ((uint16_t)t->spread4[i >> 4] << 8);
        for (k = 0; k < 4; ++k)
        {
            even |= (uint8_t)(((i >> (2u * k)) & 1u) << k);
            odd  |= (uint8_t)(((i >> (2u * k + 1u)) & 1u) << k);
        }
        t->nibbles[i][0] = (int8_t)((even >> 1) ^ (uint8_t)(-(int)(even & 1u)));
        t->nibbles[i][1] = (int8_t)((odd  >> 1) ^ (uint8_t)(-(int)(odd  & 1u)));
    }

    /* 128 static rANS models */
    for (m = 0; m < BCP_MODELS; ++m)
    {
        uint32_t f[BCP_BUCKETS];
        uint32_t st[BCP_BUCKETS + 1];
        uint64_t rec[BCP_BUCKETS];
        uint32_t used = m / 16u + 2u;
        uint32_t at = 0;
        struct bcp_model *mt = &t->models[m];

        for (b = 0; b < BCP_BUCKETS; ++b)
            f[b] = rd_u16( &p );

        for (b = 0; b < used; ++b)
        {
            if (f[b] == 0) return false;
            st[b] = at;
            rec[b] = ((1ULL << 32) + f[b] - 1ULL) / f[b];
            at += f[b] << (b ? (b - 1u) : 0u);
        }
        if (at != 65536u) return false;
        for (b = used; b <= BCP_BUCKETS; ++b)
            st[b] = 65536u;

        mt->buckets[0].recip = 0;
        mt->buckets[0].eff_start = 1;
        mt->buckets[0].eff_freq = (uint16_t)(f[0] - 1u);
        mt->buckets[0].last_slot = (uint16_t)(st[1] - 1u);
        mt->buckets[0].base_sym = 0;
        for (b = 1; b < used; ++b)
        {
            mt->buckets[b].recip = rec[b];
            mt->buckets[b].eff_start = (uint16_t)st[b];
            mt->buckets[b].eff_freq = (uint16_t)f[b];
            mt->buckets[b].last_slot = (uint16_t)(st[b + 1] - 1u);
            mt->buckets[b].base_sym = (uint8_t)(1u << (b - 1u));
        }
        for (b = used; b < 16; ++b)
            mt->buckets[b].last_slot = 0xffffu;

        for (w = 0; w < 256; ++w)
        {
            uint32_t first = w << 8;
            uint8_t cnt = 0;
            for (b = 1; b <= BCP_BUCKETS; ++b)
                if (st[b] <= first) cnt++;
            mt->window[w] = cnt;
        }
    }

    /* Rank tables */
    for (i = 0; i < 256; ++i) { uint8_t v = rd_u8( &p ); t->rank1_quad[i]  = (uint16_t)(v & 0x0fu) | ((uint16_t)(v & 0xf0u) << 4); }
    for (i = 0; i <  64; ++i) { uint8_t v = rd_u8( &p ); t->rank3a_pair[i] = (uint8_t)((v & 7u) | (((v >> 4) & 7u) << 3)); }
    for (i = 0; i < 256; ++i) { uint8_t v = rd_u8( &p ); t->rank3c_quad[i] = (uint16_t)(v & 0x0fu) | ((uint16_t)(v & 0xf0u) << 4); }
    for (i = 0; i <  64; ++i) { uint8_t v = rd_u8( &p ); t->rank4_pair[i]  = (uint8_t)((v & 7u) | (((v >> 4) & 7u) << 3)); }
    for (i = 0; i <  64; ++i) { uint8_t v = rd_u8( &p ); t->rank5_pair[i]  = (uint8_t)((v & 7u) | (((v >> 4) & 7u) << 3)); }

    /* 512 BC7 control words */
    for (i = 0; i < 512; ++i)
        build_ctrl7_meta( rd_u16( &p ), &t->ctrl7_meta[i] );

    /* Per-format 255-entry dictionaries */
    for (i = 0; i < BCP_DICTIONARY; ++i)
    {
        memcpy( t->bc1[i].ep, p, 6 ); p += 6;
        t->bc1[i].ix = pack_ix2( p ); p += 16;
    }
    for (i = 0; i < BCP_DICTIONARY; ++i)
    {
        memcpy( t->bc3[i].ep, p, 8 ); p += 8;
        t->bc3[i].ix_a = pack_ix3( p ); p += 16;
        t->bc3[i].ix_c = pack_ix2( p ); p += 16;
    }
    for (i = 0; i < BCP_DICTIONARY; ++i)
    {
        memcpy( t->bc4[i].ep, p, 2 ); p += 2;
        t->bc4[i].ix = pack_ix3( p ); p += 16;
    }
    for (i = 0; i < BCP_DICTIONARY; ++i)
    {
        memcpy( t->bc5[i].ep, p, 4 ); p += 4;
        t->bc5[i].ix0 = pack_ix3( p ); p += 16;
        t->bc5[i].ix1 = pack_ix3( p ); p += 16;
    }
    for (i = 0; i < BCP_DICTIONARY; ++i)
    {
        uint32_t e, c;
        (void)rd_u8( &p ); /* endpoint mode byte unused */
        for (e = 0; e < 4; ++e)
            for (c = 0; c < 3; ++c)
                t->bc6[i].ep.e[e][c] = rd_u16( &p );
        t->bc6[i].ix.mode = rd_u8( &p );
        for (k = 0; k < 16; ++k)
            t->bc6[i].ix.ix[k] = (int16_t)rd_u16( &p );
    }
    for (i = 0; i < BCP_DICTIONARY; ++i)
    {
        uint32_t r, c;
        t->bc7[i].ep.ctrl = rd_u16( &p );
        for (r = 0; r < 3; ++r)
            for (c = 0; c < 8; ++c)
                t->bc7[i].ep.rows[r][c] = rd_u16( &p );
        t->bc7[i].ix.bits[0] = rd_u8( &p );
        t->bc7[i].ix.bits[1] = rd_u8( &p );
        for (r = 0; r < 2; ++r)
            for (k = 0; k < 16; ++k)
                t->bc7[i].ix.ix[r][k] = (int16_t)rd_u16( &p );
    }

    return (size_t)(p - bcpack_tables_raw) == BCPACK_TABLES_RAW_SIZE;
}

static struct bcp_tables *g_tables = NULL;
#ifdef __WINESRC__
static LONG g_tables_state = 0;
#else
static int g_tables_state = 0;
#endif

static const struct bcp_tables *get_tables( void )
{
#ifdef __WINESRC__
    if (InterlockedCompareExchange( &g_tables_state, 1, 0 ) == 0)
    {
        struct bcp_tables *t = HeapAlloc( GetProcessHeap(), 0, sizeof(*t) );
        if (t && init_tables( t ))
            g_tables = t;
        else if (t)
            HeapFree( GetProcessHeap(), 0, t );
        InterlockedExchange( &g_tables_state, 2 );
    }
    else
    {
        while (InterlockedCompareExchange( &g_tables_state, 2, 2 ) != 2)
            SwitchToThread();
    }
#else
    if (!g_tables_state)
    {
        struct bcp_tables *t = malloc( sizeof(*t) );
        if (t && init_tables( t ))
            g_tables = t;
        else
            free( t );
        g_tables_state = 2;
    }
#endif
    return g_tables;
}

/* ============================================================================
 * Interleaved 12/16-lane rANS Strip Decoder
 * ============================================================================ */

struct bcp_lane
{
    uint32_t x;
    uint32_t left;
    int16_t  latch;
    int16_t  out;
    uint8_t  model;
    uint8_t  need;
    uint8_t  stalled;
    uint8_t  state; /* bits[1:0]=phase, bit4=reset, bit5=long */
};

static inline void lane_init( struct bcp_lane *l )
{
    l->x = 0;
    l->left = 0;
    l->latch = BCP_NONE;
    l->out = BCP_NONE;
    l->model = 0;
    l->need = 1;
    l->stalled = 0;
    l->state = 0;
}

static inline uint8_t decode_symbol( const struct bcp_model *mt, uint32_t x, uint32_t *next_x )
{
    uint16_t slot16 = (uint16_t)x;
    uint32_t b = mt->window[slot16 >> 8] & 15u;
    const struct bcp_bucket *entry;
    uint32_t offset, q, f;

    while (mt->buckets[b].last_slot < slot16)
        b = (b + 1u) & 15u;

    entry = &mt->buckets[b];
    offset = (uint32_t)slot16 - (uint32_t)entry->eff_start;
    q = (uint32_t)(((uint64_t)offset * entry->recip) >> 32);
    f = (uint32_t)entry->eff_freq;
    *next_x = ((x >> 16) - q) * f + offset;
    return (uint8_t)(entry->base_sym + q);
}

static void lane_step_slow( struct bcp_lane *l, uint8_t width, const struct bcp_tables *t )
{
    uint8_t phase = l->state & 3u;
    uint32_t x;

    if (phase != 3u)
    {
        uint8_t b;
        if (l->latch < 0) return;
        b = (uint8_t)l->latch;
        l->latch = BCP_NONE;
        l->need = 1;
        if (phase == 0u)
        {
            uint8_t group = (uint8_t)(width - (b >> 6));
            l->model = (uint8_t)(group * 16u + (b & 15u));
            l->left = 0;
            l->state = (uint8_t)((b & 0x30u) | 1u);
        }
        else if (phase == 1u && (l->state & 0x20u))
        {
            l->left = (uint32_t)b;
            l->state = (uint8_t)((l->state & 0x30u) | 2u);
        }
        else if (phase == 1u)
        {
            l->left = (uint32_t)b + 1u;
            l->state = (uint8_t)((l->state & 0x30u) | 3u);
        }
        else
        {
            l->left = (((uint32_t)b << 8) | l->left) + 257u;
            l->state = (uint8_t)((l->state & 0x30u) | 3u);
        }
        return;
    }

    x = l->x;
    if (x < BCP_LOW && l->latch >= 0)
    {
        uint32_t b = (uint32_t)l->latch;
        l->latch = BCP_NONE;
        l->left -= 1u;
        x = (x << 8) | b;
    }
    l->need = (l->left != 0 && l->latch < 0) ? 1u : 0u;
    if (x > BCP_LOW)
    {
        uint32_t nx;
        uint8_t sym = decode_symbol( &t->models[l->model & 127u], x, &nx );
        l->x = nx;
        l->out = (int16_t)sym;
    }
    else if (l->left != 0)
    {
        l->x = x;
    }
    else
    {
        l->state &= 0x30u;
        l->need = (l->latch < 0) ? 1u : 0u;
        if (l->state & 0x10u)
            l->x = 0;
    }
}

static bool lanes_strip( const struct bcp_tables *t, uint32_t nlanes, uint32_t per,
                         const uint8_t *widths, struct bcp_lane *lanes,
                         const uint8_t *src, size_t src_len, size_t *src_pos,
                         uint8_t *records, size_t strip_blocks )
{
    uint32_t stride = nlanes * per;
    uint32_t full = (1u << nlanes) - 1u;
    size_t block_idx = 0;
    uint32_t sub = 0, done = 0, idle = 0;

    if (!strip_blocks) return true;

    for (;;)
    {
        uint32_t min_left = 0xffffffffu, j;
        bool all_payload = true;

        for (j = 0; j < nlanes; ++j)
        {
            if ((lanes[j].state & 3u) != 3u)
            {
                all_payload = false;
                break;
            }
            if (lanes[j].left < min_left) min_left = lanes[j].left;
        }

        if (all_payload && min_left > 1u)
        {
            uint32_t fast_rounds = min_left - 1u;
            while (fast_rounds > 0 && src_len - *src_pos >= BCP_ROUND_BYTES)
            {
                const uint8_t *chunk = src + *src_pos;
                uint8_t *rec = records + block_idx * stride;
                uint32_t taken = 0;
                bool moved = false;

                for (j = 0; j < nlanes; ++j)
                {
                    struct bcp_lane *l = &lanes[j];
                    uint32_t bit = 1u << j;
                    int16_t out = l->out;
                    uint8_t need = l->need;
                    uint8_t waiting, stalled;

                    if (!l->stalled)
                    {
                        uint32_t x = l->x;
                        int16_t latch = l->latch;
                        if (x < BCP_LOW && latch >= 0)
                        {
                            l->left -= 1u;
                            x = (x << 8) | (uint32_t)latch;
                            latch = BCP_NONE;
                            l->latch = BCP_NONE;
                        }
                        need = (latch < 0) ? 1u : 0u;
                        l->need = need;
                        if (x > BCP_LOW)
                        {
                            uint32_t nx;
                            uint8_t sym = decode_symbol( &t->models[l->model & 127u], x, &nx );
                            l->x = nx;
                            out = (int16_t)sym;
                            l->out = out;
                        }
                        else
                        {
                            l->x = x;
                        }
                    }

                    waiting = (out >= 0 && (done & bit) != 0) ? 1u : 0u;
                    if (waiting)
                    {
                        stalled = 1;
                    }
                    else if (need)
                    {
                        if (taken < BCP_ROUND_BYTES)
                        {
                            l->latch = (int16_t)chunk[taken++];
                            stalled = 0;
                        }
                        else
                        {
                            stalled = 1;
                        }
                    }
                    else
                    {
                        stalled = 0;
                    }

                    l->stalled = stalled;
                    if (!stalled && out >= 0)
                    {
                        rec[j * per + sub] = (uint8_t)out;
                        l->out = BCP_NONE;
                        done |= bit;
                        moved = true;
                    }
                }

                *src_pos += taken;
                if (done == full)
                {
                    done = 0;
                    moved = true;
                    if (per == 1u)
                    {
                        if (++block_idx == strip_blocks) return true;
                    }
                    else if (sub == 0u)
                    {
                        sub = 1u;
                    }
                    else
                    {
                        sub = 0u;
                        if (++block_idx == strip_blocks) return true;
                    }
                }
                if (taken > 0 || moved)
                    idle = 0;
                else if (++idle > 3u)
                    return false;

                fast_rounds--;
            }
        }

        /* Slow round */
        {
            uint8_t *rec = records + block_idx * stride;
            uint32_t taken = 0;
            bool moved = false;

            for (j = 0; j < nlanes; ++j)
            {
                struct bcp_lane *l = &lanes[j];
                uint32_t bit = 1u << j;
                uint32_t before = taken;
                uint8_t waiting;

                if (!l->stalled)
                    lane_step_slow( l, widths[j], t );

                waiting = (l->out >= 0 && (done & bit) != 0) ? 1u : 0u;
                if (l->need && !waiting && taken < BCP_ROUND_BYTES && *src_pos < src_len)
                {
                    l->latch = (int16_t)src[(*src_pos)++];
                    taken++;
                }
                l->stalled = ((l->need && before >= BCP_ROUND_BYTES) || waiting) ? 1u : 0u;
                if (!l->stalled && l->out >= 0)
                {
                    rec[j * per + sub] = (uint8_t)l->out;
                    l->out = BCP_NONE;
                    done |= bit;
                    moved = true;
                }
            }

            if (done == full)
            {
                done = 0;
                moved = true;
                if (per == 1u)
                {
                    if (++block_idx == strip_blocks) return true;
                }
                else if (sub == 0u)
                {
                    sub = 1u;
                }
                else
                {
                    sub = 0u;
                    if (++block_idx == strip_blocks) return true;
                }
            }
            if (taken > 0 || moved)
                idle = 0;
            else if (++idle > 3u)
                return false;
        }
    }
}

/* ============================================================================
 * Block Reconstruction Helpers
 * ============================================================================ */

static inline uint8_t interleave4( const struct bcp_tables *t, uint8_t a, uint8_t b )
{
    return (uint8_t)(t->spread4[a & 15u] | (t->spread4[b & 15u] << 1));
}

static inline uint16_t wide8( const struct bcp_tables *t, uint8_t a, uint8_t b )
{
    return (uint16_t)(t->spread8[a] | (t->spread8[b] << 1));
}

static inline uint8_t zz_u8( uint8_t v )
{
    return (uint8_t)((v >> 1) ^ (uint8_t)(-(int)(v & 1u)));
}

static inline uint16_t zz_u16( uint8_t v )
{
    return (uint16_t)(((uint16_t)(v >> 1)) ^ (uint16_t)(-(int)(v & 1u)));
}

static inline uint16_t zz16_u16( uint16_t v )
{
    return (uint16_t)((v >> 1) ^ (uint16_t)(-(int32_t)(v & 1u)));
}

static inline void refs_unpaired( const uint8_t *s, size_t *ep_ref, size_t *ix_ref )
{
    uint8_t d = s[0], ix = s[1];
    uint8_t delta = zz_u8( d );
    *ep_ref = (uint8_t)(ix + delta);
    *ix_ref = ix;
}

static inline void refs_paired( const struct bcp_tables *t, const uint8_t *s, size_t *ep_ref, size_t *ix_ref )
{
    uint8_t d = interleave4( t, s[0], s[1] );
    uint8_t ix = interleave4( t, s[2], s[3] );
    uint8_t delta = zz_u8( d );
    *ep_ref = (uint8_t)(ix + delta);
    *ix_ref = ix;
}

static inline uint32_t swar_add2( uint32_t a, uint32_t b )
{
    uint32_t sum_lo = (a & 0x55555555u) + (b & 0x55555555u);
    uint32_t sum_hi = (a ^ b) & 0xaaaaaaaau;
    return sum_lo ^ sum_hi;
}

static inline uint32_t swar_bc1_code( uint32_t ix )
{
    uint32_t lo = (ix >> 1) & 0x55555555u;
    uint32_t hi = (ix ^ (ix << 1)) & 0xaaaaaaaau;
    return lo | hi;
}

static inline uint64_t swar_add3( uint64_t a, uint64_t b )
{
    uint64_t sum_lo = (a & M3_LO2) + (b & M3_LO2);
    uint64_t sum_hi = (a ^ b) & M3_HI1;
    return sum_lo ^ sum_hi;
}

static inline uint64_t swar_bc4_code( uint64_t ix )
{
    uint64_t nz = (ix | (ix >> 1) | (ix >> 2)) & M3_LSB;
    uint64_t s7 = (ix & (ix >> 1) & (ix >> 2)) & M3_LSB;
    return swar_add3( ix, nz + s7 );
}

static inline uint32_t quads_packed( const uint16_t *rq, uint8_t s0, uint8_t s1, uint8_t s2, uint8_t s3 )
{
    return (uint32_t)rq[s0]
         | ((uint32_t)rq[s1] << 4)
         | ((uint32_t)rq[s2] << 16)
         | ((uint32_t)rq[s3] << 20);
}

static inline uint64_t pairs_packed( const uint8_t *rp, const uint8_t *s )
{
    return (uint64_t)rp[s[0] & 63u]
         | ((uint64_t)rp[s[1] & 63u] << 6)
         | ((uint64_t)rp[s[2] & 63u] << 12)
         | ((uint64_t)rp[s[3] & 63u] << 18)
         | ((uint64_t)rp[s[4] & 63u] << 24)
         | ((uint64_t)rp[s[5] & 63u] << 30)
         | ((uint64_t)rp[s[6] & 63u] << 36)
         | ((uint64_t)rp[s[7] & 63u] << 42);
}

static inline void wr_u64_le( uint8_t *out, uint64_t v )
{
    memcpy( out, &v, 8 );
}

static inline void write_bc1_color( const uint8_t ep[6], uint32_t ix, uint8_t *out )
{
    uint16_t c0 = (uint16_t)(((uint16_t)ep[0] << 11) | ((uint16_t)ep[1] << 5) | ep[2]);
    uint16_t c1 = (uint16_t)(((uint16_t)ep[3] << 11) | ((uint16_t)ep[4] << 5) | ep[5]);
    uint32_t bits = swar_bc1_code( ix );
    uint64_t blk = (uint64_t)c0 | ((uint64_t)c1 << 16) | ((uint64_t)bits << 32);
    wr_u64_le( out, blk );
}

static inline void write_bc4_alpha( uint8_t e0, uint8_t e1, uint64_t ix, uint8_t *out )
{
    uint64_t bits = swar_bc4_code( ix );
    uint64_t blk = (uint64_t)(e0 ^ 0x80u) | ((uint64_t)(e1 ^ 0x80u) << 8) | (bits << 16);
    wr_u64_le( out, blk );
}

struct bcp_bits
{
    uint64_t lo;
    uint64_t hi;
    uint32_t at;
};

static inline void bits_put_unmasked( struct bcp_bits *w, uint64_t value, uint32_t n )
{
    uint32_t at = w->at;
    if (at < 64u)
    {
        w->lo |= value << at;
        w->hi |= (value >> 1) >> (63u - at);
    }
    else if (at < 128u)
    {
        w->hi |= value << (at - 64u);
    }
    w->at = at + n;
}

static inline void bits_put( struct bcp_bits *w, uint64_t value, uint32_t n )
{
    if (n > 0u)
    {
        uint64_t mask = (1ULL << n) - 1ULL;
        bits_put_unmasked( w, value & mask, n );
    }
}

static inline int16_t ashr16( uint16_t u, uint32_t sh )
{
    int16_t s = (int16_t)u;
    if (s >= 0) return (int16_t)((uint16_t)s >> sh);
    return (int16_t)(~((uint16_t)(~s) >> sh));
}

static void decode_index_set( const struct bcp_tables *t, const uint8_t bytes[8], uint8_t bits,
                              const int16_t ref_ix[16], uint8_t ref_bits, int16_t dst[16] )
{
    uint32_t sh = 16u - (uint32_t)bits;
    int16_t raw[16];
    uint32_t k, p;

    for (k = 0; k < 6; ++k)
    {
        raw[2 * k]     = t->nibbles[bytes[k]][1];
        raw[2 * k + 1] = t->nibbles[bytes[k]][0];
    }
    for (k = 6; k < 8; ++k)
    {
        raw[2 * k]     = t->nibbles[bytes[k]][0];
        raw[2 * k + 1] = t->nibbles[bytes[k]][1];
    }

    if (ref_bits == 0 || ref_bits > 16)
    {
        for (p = 0; p < 16; ++p)
            dst[p] = ashr16( (uint16_t)((uint16_t)raw[p] << sh), sh );
    }
    else if (ref_bits == bits)
    {
        for (p = 0; p < 16; ++p)
        {
            uint16_t sum = (uint16_t)(((uint16_t)raw[p] + (uint16_t)ref_ix[p]) << sh);
            dst[p] = ashr16( sum, sh );
        }
    }
    else
    {
        uint32_t ref_sh = 16u - (uint32_t)ref_bits;
        for (p = 0; p < 16; ++p)
        {
            uint16_t sum = (uint16_t)(((uint16_t)raw[p] << sh) + ((uint16_t)ref_ix[p] << ref_sh));
            dst[p] = ashr16( sum, sh );
        }
    }
}

/* ============================================================================
 * Per-Format Strip Decoders (BC1, BC3, BC4, BC5, BC6H, BC7)
 * ============================================================================ */

static bool decode_bc1( const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len, const struct bcp_tables *t )
{
    struct bcp_lane lanes[12];
    uint8_t strip[BCP_STRIP * 12];
    struct bcp_bc1_entry history[BCP_HISTORY];
    struct bcp_bc1_entry zero;
    size_t src_pos = 0, block_base = 0, total_blocks = dst_len / 8u;
    uint32_t j;

    for (j = 0; j < 12; ++j) lane_init( &lanes[j] );
    memset( history, 0, sizeof(history) );
    memset( &zero, 0, sizeof(zero) );

    while (block_base < total_blocks)
    {
        size_t n = total_blocks - block_base;
        size_t k;
        if (n > BCP_STRIP) n = BCP_STRIP;
        if (!lanes_strip( t, 12, 1, BC1_WIDTHS, lanes, src, src_len, &src_pos, strip, n ))
            return false;

        for (k = 0; k < n; ++k)
        {
            size_t i = block_base + k, ep_ref, ix_ref;
            const uint8_t *s = strip + k * 12;
            const struct bcp_bc1_entry *er_e, *ir_e;
            struct bcp_bc1_entry cur;

            refs_unpaired( s, &ep_ref, &ix_ref );
            er_e = (ep_ref == 0) ? &zero : ((ep_ref <= i) ? &history[(i - ep_ref) & 255u] : &t->bc1[ep_ref - i - 1u]);
            ir_e = (ix_ref == 0) ? &zero : ((ix_ref <= i) ? &history[(i - ix_ref) & 255u] : &t->bc1[ix_ref - i - 1u]);

            cur.ep[0] = (uint8_t)((er_e->ep[0] + zz_u8( s[2] )) & 0x1fu);
            cur.ep[1] = (uint8_t)((er_e->ep[1] + zz_u8( s[3] )) & 0x3fu);
            cur.ep[2] = (uint8_t)((er_e->ep[2] + zz_u8( s[4] )) & 0x1fu);
            cur.ep[3] = (uint8_t)((er_e->ep[3] + zz_u8( s[5] )) & 0x1fu);
            cur.ep[4] = (uint8_t)((er_e->ep[4] + zz_u8( s[6] )) & 0x3fu);
            cur.ep[5] = (uint8_t)((er_e->ep[5] + zz_u8( s[7] )) & 0x1fu);
            cur.ix = swar_add2( ir_e->ix, quads_packed( t->rank1_quad, s[8], s[9], s[10], s[11] ) );
            history[i & 255u] = cur;
            write_bc1_color( cur.ep, cur.ix, dst + i * 8u );
        }
        block_base += n;
    }
    return true;
}

static bool decode_bc3( const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len, const struct bcp_tables *t )
{
    struct bcp_lane lanes[12];
    uint8_t strip[BCP_STRIP * 24];
    struct bcp_bc3_entry history[BCP_HISTORY];
    struct bcp_bc3_entry zero;
    size_t src_pos = 0, block_base = 0, total_blocks = dst_len / 16u;
    uint32_t j;

    for (j = 0; j < 12; ++j) lane_init( &lanes[j] );
    memset( history, 0, sizeof(history) );
    memset( &zero, 0, sizeof(zero) );

    while (block_base < total_blocks)
    {
        size_t n = total_blocks - block_base;
        size_t k;
        if (n > BCP_STRIP) n = BCP_STRIP;
        if (!lanes_strip( t, 12, 2, BC3_WIDTHS, lanes, src, src_len, &src_pos, strip, n ))
            return false;

        for (k = 0; k < n; ++k)
        {
            size_t i = block_base + k, ep_ref, ix_ref;
            const uint8_t *s = strip + k * 24;
            const struct bcp_bc3_entry *er_e, *ir_e;
            struct bcp_bc3_entry cur;
            uint8_t *out = dst + i * 16u;

            refs_paired( t, s, &ep_ref, &ix_ref );
            er_e = (ep_ref == 0) ? &zero : ((ep_ref <= i) ? &history[(i - ep_ref) & 255u] : &t->bc3[ep_ref - i - 1u]);
            ir_e = (ix_ref == 0) ? &zero : ((ix_ref <= i) ? &history[(i - ix_ref) & 255u] : &t->bc3[ix_ref - i - 1u]);

            cur.ep[0] = (uint8_t)((er_e->ep[0] + zz_u8( s[14] )) & 0x1fu);
            cur.ep[1] = (uint8_t)((er_e->ep[1] + zz_u8( s[16] )) & 0x3fu);
            cur.ep[2] = (uint8_t)((er_e->ep[2] + zz_u8( s[18] )) & 0x1fu);
            cur.ep[3] = (uint8_t)((er_e->ep[3] + zz_u8( s[15] )) & 0x1fu);
            cur.ep[4] = (uint8_t)((er_e->ep[4] + zz_u8( s[17] )) & 0x3fu);
            cur.ep[5] = (uint8_t)((er_e->ep[5] + zz_u8( s[19] )) & 0x1fu);
            cur.ep[6] = (uint8_t)(er_e->ep[6] + zz_u8( s[4] ));
            cur.ep[7] = (uint8_t)(er_e->ep[7] + zz_u8( s[5] ));
            cur.ix_a = swar_add3( ir_e->ix_a, pairs_packed( t->rank3a_pair, s + 6 ) );
            cur.ix_c = swar_add2( ir_e->ix_c, quads_packed( t->rank3c_quad, s[20], s[21], s[22], s[23] ) );
            history[i & 255u] = cur;
            write_bc4_alpha( cur.ep[6], cur.ep[7], cur.ix_a, out );
            write_bc1_color( cur.ep, cur.ix_c, out + 8 );
        }
        block_base += n;
    }
    return true;
}

static bool decode_bc4( const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len, const struct bcp_tables *t )
{
    struct bcp_lane lanes[12];
    uint8_t strip[BCP_STRIP * 12];
    struct bcp_bc4_entry history[BCP_HISTORY];
    struct bcp_bc4_entry zero;
    size_t src_pos = 0, block_base = 0, total_blocks = dst_len / 8u;
    uint32_t j;

    for (j = 0; j < 12; ++j) lane_init( &lanes[j] );
    memset( history, 0, sizeof(history) );
    memset( &zero, 0, sizeof(zero) );

    while (block_base < total_blocks)
    {
        size_t n = total_blocks - block_base;
        size_t k;
        if (n > BCP_STRIP) n = BCP_STRIP;
        if (!lanes_strip( t, 12, 1, BC4_WIDTHS, lanes, src, src_len, &src_pos, strip, n ))
            return false;

        for (k = 0; k < n; ++k)
        {
            size_t i = block_base + k, ep_ref, ix_ref;
            const uint8_t *s = strip + k * 12;
            const struct bcp_bc4_entry *er_e, *ir_e;
            struct bcp_bc4_entry cur;

            refs_unpaired( s, &ep_ref, &ix_ref );
            er_e = (ep_ref == 0) ? &zero : ((ep_ref <= i) ? &history[(i - ep_ref) & 255u] : &t->bc4[ep_ref - i - 1u]);
            ir_e = (ix_ref == 0) ? &zero : ((ix_ref <= i) ? &history[(i - ix_ref) & 255u] : &t->bc4[ix_ref - i - 1u]);

            cur.ep[0] = (uint8_t)(er_e->ep[0] + zz_u8( s[2] ));
            cur.ep[1] = (uint8_t)(er_e->ep[1] + zz_u8( s[3] ));
            cur.ix = swar_add3( ir_e->ix, pairs_packed( t->rank4_pair, s + 4 ) );
            history[i & 255u] = cur;
            write_bc4_alpha( cur.ep[0], cur.ep[1], cur.ix, dst + i * 8u );
        }
        block_base += n;
    }
    return true;
}

static bool decode_bc5( const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len, const struct bcp_tables *t )
{
    struct bcp_lane lanes[12];
    uint8_t strip[BCP_STRIP * 24];
    struct bcp_bc5_entry history[BCP_HISTORY];
    struct bcp_bc5_entry zero;
    size_t src_pos = 0, block_base = 0, total_blocks = dst_len / 16u;
    uint32_t j;

    for (j = 0; j < 12; ++j) lane_init( &lanes[j] );
    memset( history, 0, sizeof(history) );
    memset( &zero, 0, sizeof(zero) );

    while (block_base < total_blocks)
    {
        size_t n = total_blocks - block_base;
        size_t k;
        if (n > BCP_STRIP) n = BCP_STRIP;
        if (!lanes_strip( t, 12, 2, BC5_WIDTHS, lanes, src, src_len, &src_pos, strip, n ))
            return false;

        for (k = 0; k < n; ++k)
        {
            size_t i = block_base + k, ep_ref, ix_ref;
            const uint8_t *s = strip + k * 24;
            const struct bcp_bc5_entry *er_e, *ir_e;
            struct bcp_bc5_entry cur;
            uint8_t *out = dst + i * 16u;

            refs_paired( t, s, &ep_ref, &ix_ref );
            er_e = (ep_ref == 0) ? &zero : ((ep_ref <= i) ? &history[(i - ep_ref) & 255u] : &t->bc5[ep_ref - i - 1u]);
            ir_e = (ix_ref == 0) ? &zero : ((ix_ref <= i) ? &history[(i - ix_ref) & 255u] : &t->bc5[ix_ref - i - 1u]);

            cur.ep[0] = (uint8_t)(er_e->ep[0] + zz_u8( s[4] ));
            cur.ep[1] = (uint8_t)(er_e->ep[1] + zz_u8( s[5] ));
            cur.ep[2] = (uint8_t)(er_e->ep[2] + zz_u8( s[6] ));
            cur.ep[3] = (uint8_t)(er_e->ep[3] + zz_u8( s[7] ));
            cur.ix0 = swar_add3( ir_e->ix0, pairs_packed( t->rank5_pair, s + 8 ) );
            cur.ix1 = swar_add3( ir_e->ix1, pairs_packed( t->rank5_pair, s + 16 ) );
            history[i & 255u] = cur;
            write_bc4_alpha( cur.ep[0], cur.ep[1], cur.ix0, out );
            write_bc4_alpha( cur.ep[2], cur.ep[3], cur.ix1, out + 8 );
        }
        block_base += n;
    }
    return true;
}

static inline uint8_t bc6_index_bits( uint8_t mode )
{
    if (mode >= 1 && mode <= 10) return 3;
    if (mode >= 11 && mode <= 14) return 4;
    return 0;
}

static bool decode_bc6( const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len, const struct bcp_tables *t )
{
    struct bcp_lane lanes[16];
    uint8_t strip[BCP_STRIP * 32];
    struct bcp_bc6_entry *history;
    struct bcp_bc6_entry zero;
    size_t src_pos = 0, block_base = 0, total_blocks = dst_len / 16u;
    uint32_t j;
    bool ok = true;

#ifdef __WINESRC__
    history = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, BCP_HISTORY * sizeof(*history) );
#else
    history = calloc( BCP_HISTORY, sizeof(*history) );
#endif
    if (!history) return false;

    for (j = 0; j < 16; ++j) lane_init( &lanes[j] );
    memset( &zero, 0, sizeof(zero) );
    zero.ix.mode = 11;

    while (block_base < total_blocks)
    {
        size_t n = total_blocks - block_base;
        size_t k;
        if (n > BCP_STRIP) n = BCP_STRIP;
        if (!lanes_strip( t, 16, 2, BC6_WIDTHS, lanes, src, src_len, &src_pos, strip, n ))
        {
            ok = false;
            break;
        }

        for (k = 0; k < n; ++k)
        {
            size_t i = block_base + k, ep_ref, ix_ref;
            const uint8_t *s = strip + k * 32;
            uint8_t mode = (uint8_t)(s[30] + 1u);
            bool two;
            uint32_t shift[4], c, p, r_i, bits_u32, sh;
            uint16_t e0[3], e1[3], m0, m1[3], anchor_mask, bias;
            const struct bcp_bc6_ep *r;
            const struct bcp_bc6_ix *rx;
            struct bcp_bc6_ep ep;
            struct bcp_bc6_ix ix;
            uint64_t f[4][3], hi;
            struct bcp_bits w;
            uint8_t part, bits, ix_bytes[8];

            if (mode < 1 || mode > 14) { ok = false; break; }
            refs_paired( t, s, &ep_ref, &ix_ref );
            two = mode < 11;
            for (c = 0; c < 4; ++c) shift[c] = 16u - (uint32_t)BC6_BITS[mode][c];

            e0[0] = zz16_u16( wide8( t, s[4], s[5] ) );
            e0[1] = zz16_u16( wide8( t, s[6], s[7] ) );
            e0[2] = zz16_u16( wide8( t, s[8], s[9] ) );
            e1[0] = zz16_u16( wide8( t, s[10], s[11] ) );
            e1[1] = zz16_u16( wide8( t, s[12], s[13] ) );
            e1[2] = zz16_u16( wide8( t, s[14], s[15] ) );

            r = (ep_ref == 0) ? &zero.ep : ((ep_ref <= i) ? &history[(i - ep_ref) & 255u].ep : &t->bc6[ep_ref - i - 1u].ep);
            memset( &ep, 0, sizeof(ep) );
            m0 = (uint16_t)(0xffffu << shift[0]);
            m1[0] = (uint16_t)(0xffffu << shift[1]);
            m1[1] = (uint16_t)(0xffffu << shift[2]);
            m1[2] = (uint16_t)(0xffffu << shift[3]);
            for (c = 0; c < 3; ++c)
            {
                ep.e[0][c] = (uint16_t)((r->e[0][c] + (uint16_t)(e0[c] << shift[0])) & m0);
                ep.e[1][c] = (uint16_t)((r->e[1][c] + (uint16_t)(e1[c] << shift[1 + c])) & m1[c]);
            }
            if (two)
            {
                uint16_t e2[3] = { zz_u16( s[16] ), zz_u16( s[18] ), zz_u16( s[20] ) };
                uint16_t e3[3] = { zz_u16( s[17] ), zz_u16( s[19] ), zz_u16( s[21] ) };
                for (c = 0; c < 3; ++c)
                {
                    ep.e[2][c] = (uint16_t)((r->e[2][c] + (uint16_t)(e2[c] << shift[1 + c])) & m1[c]);
                    ep.e[3][c] = (uint16_t)((r->e[3][c] + (uint16_t)(e3[c] << shift[1 + c])) & m1[c]);
                }
            }
            else
            {
                for (c = 0; c < 3; ++c)
                {
                    ep.e[2][c] = (uint16_t)((ep.e[0][c] >> shift[0]) << shift[1]);
                    ep.e[3][c] = ep.e[1][c];
                }
            }

            rx = (ix_ref == 0) ? &zero.ix : ((ix_ref <= i) ? &history[(i - ix_ref) & 255u].ix : &t->bc6[ix_ref - i - 1u].ix);
            bits = bc6_index_bits( mode );
            memset( &ix, 0, sizeof(ix) );
            ix.mode = mode;
            memcpy( ix_bytes, s + 22, 8 );
            decode_index_set( t, ix_bytes, bits, rx->ix, bc6_index_bits( rx->mode ), ix.ix );

            history[i & 255u].ep = ep;
            history[i & 255u].ix = ix;

            for (c = 0; c < 3; ++c)
            {
                f[0][c] = (uint64_t)((uint16_t)(ep.e[0][c] ^ 0x8000u) >> shift[0]);
                f[1][c] = (uint64_t)((uint16_t)(ep.e[1][c] ^ 0x8000u) >> shift[1 + c]);
                f[2][c] = (uint64_t)((uint16_t)(ep.e[2][c] ^ 0x8000u) >> shift[1 + c]);
                f[3][c] = (uint64_t)((uint16_t)(ep.e[3][c] ^ 0x8000u) >> shift[1 + c]);
            }

            w.lo = BC6_CODE_VAL[mode];
            w.hi = 0;
            w.at = BC6_CODE_LEN[mode];
            part = s[31] & 31u;
            for (r_i = 0; r_i < BC6_LAYOUTS[mode].count; ++r_i)
            {
                const struct bcp_run *run = &BC6_LAYOUTS[mode].runs[r_i];
                if (run->ch == 3)
                    bits_put_unmasked( &w, (uint64_t)part, 5u );
                else
                    bits_put( &w, f[run->ep][run->ch] >> run->first, run->len );
            }

            anchor_mask = two ? (uint16_t)(1u | (1u << ANCHOR2[part])) : 1u;
            bias = (uint16_t)(1u << (bits - 1u));
            bits_u32 = (uint32_t)bits;
            hi = w.hi;
            sh = w.at - 64u;
            for (p = 0; p < 16u; ++p)
            {
                uint32_t nb = bits_u32 - ((anchor_mask >> p) & 1u);
                uint64_t v = (uint64_t)((uint16_t)((uint16_t)ix.ix[p] + bias)) & ((1ULL << nb) - 1ULL);
                hi |= v << sh;
                sh += nb;
            }
            w.hi = hi;
            wr_u64_le( dst + i * 16u, w.lo );
            wr_u64_le( dst + i * 16u + 8u, w.hi );
        }
        if (!ok) break;
        block_base += n;
    }

#ifdef __WINESRC__
    HeapFree( GetProcessHeap(), 0, history );
#else
    free( history );
#endif
    return ok;
}

static inline void bc7_pack_indices( struct bcp_bits *w, const int16_t ix[16], uint32_t bits, uint16_t anchor_mask )
{
    uint64_t mask_full = (1ULL << bits) - 1ULL;
    uint64_t mask_short = mask_full >> 1;
    uint32_t p;

    if (w->at >= 64u && w->at + 15u * bits < 128u)
    {
        uint64_t hi = w->hi;
        uint32_t shift = w->at - 64u;
        for (p = 0; p < 16u; ++p)
        {
            uint32_t shrt = (anchor_mask >> p) & 1u;
            uint32_t nb = bits - shrt;
            uint64_t mask = shrt ? mask_short : mask_full;
            hi |= ((uint64_t)(uint16_t)ix[p] & mask) << shift;
            shift += nb;
        }
        w->hi = hi;
        w->at = shift + 64u;
    }
    else
    {
        for (p = 0; p < 16u; ++p)
        {
            uint32_t shrt = (anchor_mask >> p) & 1u;
            uint32_t nb = bits - shrt;
            uint64_t mask = shrt ? mask_short : mask_full;
            bits_put_unmasked( w, (uint64_t)(uint16_t)ix[p] & mask, nb );
        }
    }
}

static void bc7_pack( const struct bcp_bc7_ep *ep, const struct bcp_bc7_ix *ix,
                      const struct bcp_ctrl7_meta *meta, uint8_t *out )
{
    uint32_t subsets = meta->subsets;
    struct bcp_bits w;
    uint32_t oi, row;

    w.lo = meta->header_bits;
    w.hi = 0;
    w.at = meta->header_len;

    for (oi = 0; oi < 4u; ++oi)
    {
        uint32_t ch = meta->order[oi];
        uint32_t p = meta->prec[ch];
        uint32_t drop, shift, nb, col;
        if (!p) continue;
        drop = (ch == 0 && meta->has_pbits) ? 1u : 0u;
        shift = 16u - p + drop;
        nb = p - drop;
        col = 2u * ch;
        for (row = 0; row < subsets; ++row)
        {
            bits_put_unmasked( &w, (uint64_t)(ep->rows[row][col] >> shift), nb );
            bits_put_unmasked( &w, (uint64_t)(ep->rows[row][col + 1] >> shift), nb );
        }
    }

    if (meta->mode == 1)
    {
        uint32_t sh0 = 16u - (uint32_t)meta->prec[0];
        for (row = 0; row < subsets; ++row)
            bits_put_unmasked( &w, (uint64_t)((ep->rows[row][0] >> sh0) & 1u), 1u );
    }
    else if (meta->has_pbits)
    {
        uint32_t sh0 = 16u - (uint32_t)meta->prec[0];
        for (row = 0; row < subsets; ++row)
        {
            bits_put_unmasked( &w, (uint64_t)((ep->rows[row][0] >> sh0) & 1u), 1u );
            bits_put_unmasked( &w, (uint64_t)((ep->rows[row][1] >> sh0) & 1u), 1u );
        }
    }

    if (meta->mode == 4)
    {
        bc7_pack_indices( &w, ix->ix[1], ix->bits[1], meta->anchor_mask );
        bc7_pack_indices( &w, ix->ix[0], ix->bits[0], meta->anchor_mask );
    }
    else if (meta->mode == 5)
    {
        bc7_pack_indices( &w, ix->ix[0], ix->bits[0], meta->anchor_mask );
        bc7_pack_indices( &w, ix->ix[1], ix->bits[1], meta->anchor_mask );
    }
    else
    {
        bc7_pack_indices( &w, ix->ix[0], ix->bits[0], meta->anchor_mask );
    }

    wr_u64_le( out, w.lo );
    wr_u64_le( out + 8u, w.hi );
}

static bool decode_bc7( const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len, const struct bcp_tables *t )
{
    struct bcp_lane lanes[16];
    uint8_t strip[BCP_STRIP * 32];
    struct bcp_bc7_entry *history;
    struct bcp_bc7_entry zero;
    size_t src_pos = 0, block_base = 0, total_blocks = dst_len / 16u;
    uint32_t j;
    bool ok = true;

#ifdef __WINESRC__
    history = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, BCP_HISTORY * sizeof(*history) );
#else
    history = calloc( BCP_HISTORY, sizeof(*history) );
#endif
    if (!history) return false;

    for (j = 0; j < 16; ++j) lane_init( &lanes[j] );
    memset( &zero, 0, sizeof(zero) );

    while (block_base < total_blocks)
    {
        size_t n = total_blocks - block_base;
        size_t k;
        if (n > BCP_STRIP) n = BCP_STRIP;
        if (!lanes_strip( t, 16, 2, BC7_WIDTHS, lanes, src, src_len, &src_pos, strip, n ))
        {
            ok = false;
            break;
        }

        for (k = 0; k < n; ++k)
        {
            size_t i = block_base + k, ep_ref, ix_ref;
            const uint8_t *s = strip + k * 32;
            uint32_t ctrl_idx = (((uint32_t)(s[31] & 15u)) << 5) | (uint32_t)(s[30] & 31u);
            const struct bcp_ctrl7_meta *meta = &t->ctrl7_meta[ctrl_idx];
            uint32_t subsets, columns, common, c;
            const struct bcp_bc7_ep *r;
            const struct bcp_bc7_ix *rx;
            struct bcp_bc7_ep ep;
            struct bcp_bc7_ix ix;
            struct bcp_bc7_entry *dst_slot;

            if (!meta->ctrl) { ok = false; break; }
            refs_paired( t, s, &ep_ref, &ix_ref );
            subsets = meta->subsets;
            columns = meta->columns;
            r = (ep_ref == 0) ? &zero.ep : ((ep_ref <= i) ? &history[(i - ep_ref) & 255u].ep : &t->bc7[ep_ref - i - 1u].ep);

            memset( &ep, 0, sizeof(ep) );
            ep.ctrl = meta->ctrl;
            common = (uint32_t)((r->ctrl & 0xffu) >> 6);
            if (subsets < common) common = subsets;

            if (subsets == 1u)
            {
                for (c = 0; c < columns; ++c)
                {
                    uint8_t p = meta->prec[c / 2u];
                    uint32_t sh;
                    uint16_t mask;
                    if (!p) continue;
                    sh = 16u - (uint32_t)p;
                    mask = (uint16_t)(0xffffu << sh);
                    ep.rows[0][c] = (uint16_t)((r->rows[0][c] & mask) + (uint16_t)(zz_u16( s[4 + c] ) << sh));
                }
            }
            else if (subsets == 2u)
            {
                uint32_t r1 = (common >= 2u) ? 1u : 0u;
                for (c = 0; c < columns; ++c)
                {
                    uint8_t p = meta->prec[c / 2u];
                    uint32_t sh;
                    uint16_t mask;
                    if (!p) continue;
                    sh = 16u - (uint32_t)p;
                    mask = (uint16_t)(0xffffu << sh);
                    ep.rows[0][c] = (uint16_t)((r->rows[0][c] & mask) + (uint16_t)(zz_u16( s[4 + c] ) << sh));
                    ep.rows[1][c] = (uint16_t)((r->rows[r1][c] & mask) + (uint16_t)(zz_u16( s[12 + c] ) << sh));
                }
            }
            else if (subsets == 3u)
            {
                uint32_t r1 = (common >= 2u) ? 1u : 0u;
                uint32_t r2 = (common >= 3u) ? 2u : 0u;
                uint8_t s0[8] = { s[4],  s[5],  s[6],  s[7],  s[8],  s[9],  0, 0 };
                uint8_t s1[8] = { s[12], s[13], s[14], s[15], s[16], s[17], 0, 0 };
                uint8_t s2[8] = { s[20], s[21], s[10], s[11], s[18], s[19], 0, 0 };
                for (c = 0; c < columns; ++c)
                {
                    uint8_t p = meta->prec[c / 2u];
                    uint32_t sh;
                    uint16_t mask;
                    if (!p) continue;
                    sh = 16u - (uint32_t)p;
                    mask = (uint16_t)(0xffffu << sh);
                    ep.rows[0][c] = (uint16_t)((r->rows[0][c] & mask) + (uint16_t)(zz_u16( s0[c] ) << sh));
                    ep.rows[1][c] = (uint16_t)((r->rows[r1][c] & mask) + (uint16_t)(zz_u16( s1[c] ) << sh));
                    ep.rows[2][c] = (uint16_t)((r->rows[r2][c] & mask) + (uint16_t)(zz_u16( s2[c] ) << sh));
                }
            }

            rx = (ix_ref == 0) ? &zero.ix : ((ix_ref <= i) ? &history[(i - ix_ref) & 255u].ix : &t->bc7[ix_ref - i - 1u].ix);
            memset( &ix, 0, sizeof(ix) );
            ix.bits[0] = meta->idx_bits[0];
            ix.bits[1] = meta->idx_bits[1];
            if (ix.bits[0])
            {
                uint8_t b0[8] = { s[22], s[23], s[24], s[25], s[26], s[27], s[28], s[29] };
                decode_index_set( t, b0, ix.bits[0], rx->ix[0], rx->bits[0], ix.ix[0] );
            }
            if (ix.bits[1])
            {
                uint8_t b1[8] = { s[12], s[13], s[14], s[15], s[16], s[17], s[20], s[21] };
                decode_index_set( t, b1, ix.bits[1], rx->ix[1], rx->bits[1], ix.ix[1] );
            }

            dst_slot = &history[i & 255u];
            dst_slot->ep.ctrl = ep.ctrl;
            if (subsets == 0u)
                memset( dst_slot->ep.rows[0], 0, sizeof(dst_slot->ep.rows[0]) );
            else if (subsets == 1u)
                memcpy( dst_slot->ep.rows[0], ep.rows[0], sizeof(ep.rows[0]) );
            else if (subsets == 2u)
            {
                memcpy( dst_slot->ep.rows[0], ep.rows[0], sizeof(ep.rows[0]) );
                memcpy( dst_slot->ep.rows[1], ep.rows[1], sizeof(ep.rows[1]) );
            }
            else
                memcpy( dst_slot->ep.rows, ep.rows, sizeof(ep.rows) );

            dst_slot->ix.bits[0] = ix.bits[0];
            dst_slot->ix.bits[1] = ix.bits[1];
            if (ix.bits[0]) memcpy( dst_slot->ix.ix[0], ix.ix[0], sizeof(ix.ix[0]) );
            if (ix.bits[1]) memcpy( dst_slot->ix.ix[1], ix.ix[1], sizeof(ix.ix[1]) );

            bc7_pack( &ep, &ix, meta, dst + i * 16u );
        }
        if (!ok) break;
        block_base += n;
    }

#ifdef __WINESRC__
    HeapFree( GetProcessHeap(), 0, history );
#else
    free( history );
#endif
    return ok;
}

bool bcpack_decode( uint8_t bc, const uint8_t *src, size_t src_len,
                    uint8_t *dst, size_t dst_len )
{
    const struct bcp_tables *t;
    size_t blk;

    if (!src || !dst || !dst_len) return false;
    switch (bc)
    {
    case 1: case 4: blk = 8u;  break;
    case 3: case 5: case 6: case 7: blk = 16u; break;
    default: return false;
    }
    if ((dst_len % blk) != 0) return false;

    t = get_tables();
    if (!t) return false;

    switch (bc)
    {
    case 1: return decode_bc1( src, src_len, dst, dst_len, t );
    case 3: return decode_bc3( src, src_len, dst, dst_len, t );
    case 4: return decode_bc4( src, src_len, dst, dst_len, t );
    case 5: return decode_bc5( src, src_len, dst, dst_len, t );
    case 6: return decode_bc6( src, src_len, dst, dst_len, t );
    case 7: return decode_bc7( src, src_len, dst, dst_len, t );
    default: return false;
    }
}

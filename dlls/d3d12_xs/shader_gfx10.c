/*
 * Xbox Series X|S Scarlett RDNA2 (GFX10_A / GFX10.3) Binary Instruction Decoder
 * 100% pure C, in-tree inside dlls/d3d12_xs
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

#include "shader_private.h"

static bool src_needs_extra_word(UINT32 src9)
{
    /* 0xFF = 32-bit literal, 0xF9 = SDWA, 0xFA = DPP16, 0xE9/0xEA = DPP8 */
    return src9 == 0xffu || src9 == 0xf9u || src9 == 0xfau || src9 == 0xe9u || src9 == 0xeau;
}

static bool vop2_always_has_literal(UINT32 op)
{
    /* v_madmk_f32 (0x20), v_madak_f32 (0x21), v_fmamk_f32 (0x2c), v_fmaak_f32 (0x2d),
     * v_fmamk_f16 (0x37), v_fmaak_f16 (0x38) */
    return op == 0x20u || op == 0x21u || op == 0x2cu || op == 0x2du || op == 0x37u || op == 0x38u;
}

static void decode_sdwa_ext(struct xs_gfx10_inst *inst, UINT32 ext, bool is_vopc)
{
    inst->sdwa_valid      = true;
    inst->sdwa_src0_sel   = (UINT8)((ext >> 16) & 0x7u);
    inst->sdwa_src1_sel   = (UINT8)((ext >> 24) & 0x7u);
    inst->sdwa_sext       = (UINT8)(((ext >> 19) & 1u) | (((ext >> 27) & 1u) << 1));
    inst->neg_mask        = (UINT8)(((ext >> 20) & 1u) | (((ext >> 28) & 1u) << 1));
    inst->abs_mask        = (UINT8)(((ext >> 21) & 1u) | (((ext >> 29) & 1u) << 1));
    inst->src0            = (UINT16)((ext & 0xffu) | ((ext & (1u << 23)) ? 0u : GFX10_OP_VGPR0));
    if (ext & (1u << 31))
    {
        if (inst->src1 >= GFX10_OP_VGPR0)
            inst->src1 = (UINT16)(inst->src1 - GFX10_OP_VGPR0);
    }
    if (is_vopc)
    {
        inst->sdwa_dst_sel    = 6;
        inst->sdwa_dst_unused = 0;
        if (ext & (1u << 15))
            inst->dst = (UINT16)((ext >> 8) & 0x7fu);
    }
    else
    {
        inst->sdwa_dst_sel    = (UINT8)((ext >> 8) & 0x7u);
        inst->sdwa_dst_unused = (UINT8)((ext >> 11) & 0x3u);
        inst->clamp           = !!(ext & (1u << 13));
        inst->omod            = (UINT8)((ext >> 14) & 0x3u);
    }
}

static void decode_dpp_ext(struct xs_gfx10_inst *inst, UINT16 raw_src0, UINT32 ext)
{
    inst->dpp_ext = ext;
    inst->src0    = (UINT16)(GFX10_OP_VGPR0 + (ext & 0xffu));
    if (raw_src0 == 0xfau)
    {
        inst->dpp_mode = 1;
        inst->dpp_fi   = !!(ext & (1u << 18));
        inst->neg_mask = (UINT8)(((ext >> 20) & 1u) | ((ext >> 21) & 2u));
        inst->abs_mask = (UINT8)(((ext >> 21) & 1u) | ((ext >> 22) & 2u));
    }
    else /* 0xe9 = DPP8, 0xea = DPP8FI */
    {
        inst->dpp_mode = 2;
        inst->dpp_fi   = (raw_src0 == 0xeau);
    }
}

UINT32 xs_gfx10_decode(const UINT32 *code, UINT32 code_dwords, UINT32 pc, struct xs_gfx10_inst *inst)
{
    UINT32 w0, w1 = 0, sz = 1;

    memset(inst, 0, sizeof(*inst));
    inst->pc_dword = pc;
    if (!code || pc >= code_dwords)
    {
        inst->enc = GFX10_ENC_UNKNOWN;
        inst->size_dwords = 1;
        return 1;
    }

    w0 = code[pc];
    inst->raw[0] = w0;
    if (pc + 1 < code_dwords) w1 = code[pc + 1];

    /* ------------------------------------------------------------------------
     * Bit 31 == 0 : VOP2, VOP1, VOPC
     * ------------------------------------------------------------------------ */
    if ((w0 & 0x80000000u) == 0)
    {
        UINT32 top7 = w0 >> 25;
        if (top7 == 0x3fu) /* VOP1 */
        {
            inst->enc  = GFX10_ENC_VOP1;
            inst->op   = (UINT16)((w0 >> 9) & 0xffu);
            inst->dst  = (UINT16)(GFX10_OP_VGPR0 + ((w0 >> 17) & 0xffu));
            inst->src0 = (UINT16)(w0 & 0x1ffu);
            /* Even a literal or DPP selector in the unused bits is padding. */
            if (xs_vop1_no_operands(inst)) inst->dst = inst->src0 = GFX10_OP_NULL;
            if (src_needs_extra_word(inst->src0) && pc + 1 < code_dwords)
            {
                sz = 2;
                inst->raw[1] = w1;
                inst->literal = w1;
                if (inst->src0 == 0xf9u)
                    decode_sdwa_ext(inst, w1, false);
                else if (inst->src0 == 0xfau || inst->src0 == 0xe9u || inst->src0 == 0xeau)
                    decode_dpp_ext(inst, inst->src0, w1);
            }
        }
        else if (top7 == 0x3eu) /* VOPC */
        {
            inst->enc  = GFX10_ENC_VOPC;
            inst->op   = (UINT16)((w0 >> 17) & 0xffu);
            inst->dst  = (inst->op & 0x10u) ? GFX10_OP_EXEC_LO : GFX10_OP_VCC_LO;
            inst->src0 = (UINT16)(w0 & 0x1ffu);
            inst->src1 = (UINT16)(GFX10_OP_VGPR0 + ((w0 >> 9) & 0xffu));
            if (src_needs_extra_word(inst->src0) && pc + 1 < code_dwords)
            {
                sz = 2;
                inst->raw[1] = w1;
                inst->literal = w1;
                if (inst->src0 == 0xf9u)
                    decode_sdwa_ext(inst, w1, true);
                else if (inst->src0 == 0xfau || inst->src0 == 0xe9u || inst->src0 == 0xeau)
                    decode_dpp_ext(inst, inst->src0, w1);
            }
        }
        else /* VOP2 */
        {
            inst->enc  = GFX10_ENC_VOP2;
            inst->op   = (UINT16)((w0 >> 25) & 0x3fu);
            inst->dst  = (UINT16)(GFX10_OP_VGPR0 + ((w0 >> 17) & 0xffu));
            inst->src0 = (UINT16)(w0 & 0x1ffu);
            inst->src1 = (UINT16)(GFX10_OP_VGPR0 + ((w0 >> 9) & 0xffu));
            if ((src_needs_extra_word(inst->src0) || vop2_always_has_literal(inst->op))
                    && pc + 1 < code_dwords)
            {
                sz = 2;
                inst->raw[1] = w1;
                inst->literal = w1;
                if (inst->src0 == 0xf9u)
                    decode_sdwa_ext(inst, w1, false);
                else if (inst->src0 == 0xfau || inst->src0 == 0xe9u || inst->src0 == 0xeau)
                    decode_dpp_ext(inst, inst->src0, w1);
            }
        }
        inst->size_dwords = (UINT8)sz;
        return sz;
    }

    /* ------------------------------------------------------------------------
     * Bits [31:30] == 0b10 : Scalar encodings (SOP1, SOPC, SOPP, SOPK, SOP2)
     * ------------------------------------------------------------------------ */
    if ((w0 >> 30) == 2u)
    {
        UINT32 top9 = w0 >> 23;
        if (top9 == 0x17du) /* SOP1 */
        {
            inst->enc  = GFX10_ENC_SOP1;
            inst->op   = (UINT16)((w0 >> 8) & 0xffu);
            inst->dst  = (UINT16)((w0 >> 16) & 0x7fu);
            inst->src0 = (UINT16)(w0 & 0xffu);
            if (inst->src0 == GFX10_OP_LITERAL && pc + 1 < code_dwords)
            {
                sz = 2;
                inst->raw[1] = w1;
                inst->literal = w1;
            }
        }
        else if (top9 == 0x17eu) /* SOPC */
        {
            inst->enc  = GFX10_ENC_SOPC;
            inst->op   = (UINT16)((w0 >> 16) & 0x7fu);
            inst->dst  = GFX10_OP_SCC;
            inst->src0 = (UINT16)(w0 & 0xffu);
            inst->src1 = (UINT16)((w0 >> 8) & 0xffu);
            if ((inst->src0 == GFX10_OP_LITERAL || inst->src1 == GFX10_OP_LITERAL)
                    && pc + 1 < code_dwords)
            {
                sz = 2;
                inst->raw[1] = w1;
                inst->literal = w1;
            }
        }
        else if (top9 == 0x17fu) /* SOPP */
        {
            inst->enc    = GFX10_ENC_SOPP;
            inst->op     = (UINT16)((w0 >> 16) & 0x7fu);
            inst->simm16 = (INT16)(w0 & 0xffffu);
        }
        else if ((w0 >> 28) == 0xbu) /* SOPK */
        {
            inst->enc    = GFX10_ENC_SOPK;
            inst->op     = (UINT16)((w0 >> 23) & 0x1fu);
            inst->dst    = (UINT16)((w0 >> 16) & 0x7fu);
            inst->simm16 = (INT16)(w0 & 0xffffu);
            if (inst->op == 0x15u && pc + 1 < code_dwords) /* s_setreg_imm32_b32 */
            {
                sz = 2;
                inst->raw[1] = w1;
                inst->literal = w1;
            }
        }
        else /* SOP2 */
        {
            inst->enc  = GFX10_ENC_SOP2;
            inst->op   = (UINT16)((w0 >> 23) & 0x7fu);
            inst->dst  = (UINT16)((w0 >> 16) & 0x7fu);
            inst->src0 = (UINT16)(w0 & 0xffu);
            inst->src1 = (UINT16)((w0 >> 8) & 0xffu);
            if ((inst->src0 == GFX10_OP_LITERAL || inst->src1 == GFX10_OP_LITERAL)
                    && pc + 1 < code_dwords)
            {
                sz = 2;
                inst->raw[1] = w1;
                inst->literal = w1;
            }
        }
        inst->size_dwords = (UINT8)sz;
        return sz;
    }

    /* ------------------------------------------------------------------------
     * Bits [31:30] == 0b11 : VINTRP, VOP3P, VOP3, DS, FLAT, MUBUF, MTBUF, MIMG, SMEM, EXP
     * ------------------------------------------------------------------------ */
    switch (w0 >> 26)
    {
    case 0x32u: /* VINTRP (32-bit) */
        inst->enc         = GFX10_ENC_VINTRP;
        inst->op          = (UINT16)((w0 >> 16) & 0x3u);
        inst->dst         = (UINT16)(GFX10_OP_VGPR0 + ((w0 >> 18) & 0xffu));
        inst->vintrp_attr = (UINT8)((w0 >> 10) & 0x3fu);
        inst->vintrp_chan = (UINT8)((w0 >> 8) & 0x3u);
        inst->src0        = (UINT16)(GFX10_OP_VGPR0 + (w0 & 0xffu));
        sz = 1;
        break;

    case 0x33u: /* VOP3P (64-bit, or 96-bit with literal) */
        inst->enc       = GFX10_ENC_VOP3P;
        inst->op        = (UINT16)((w0 >> 16) & 0x7fu);
        inst->dst       = (UINT16)(GFX10_OP_VGPR0 + (w0 & 0xffu));
        inst->abs_mask  = (UINT8)((w0 >> 8) & 0x7u); /* neg_hi[2:0] (or abs[2:0] for v_fma_mix) */
        inst->op_sel    = (UINT8)((w0 >> 11) & 0x7u);
        inst->clamp     = !!(w0 & (1u << 15));
        inst->raw[1]    = w1;
        inst->src0      = (UINT16)(w1 & 0x1ffu);
        inst->src1      = (UINT16)((w1 >> 9) & 0x1ffu);
        inst->src2      = (UINT16)((w1 >> 18) & 0x1ffu);
        inst->op_sel_hi = (UINT8)(((w1 >> 27) & 0x3u) | (((w0 >> 14) & 1u) << 2));
        inst->neg_mask  = (UINT8)((w1 >> 29) & 0x7u);
        sz = 2;
        if ((inst->src0 == GFX10_OP_LITERAL || inst->src1 == GFX10_OP_LITERAL
                || inst->src2 == GFX10_OP_LITERAL) && pc + 2 < code_dwords)
        {
            sz = 3;
            inst->raw[2] = code[pc + 2];
            inst->literal = code[pc + 2];
        }
        break;

    case 0x35u: /* VOP3 (64-bit, or 96-bit with literal) + Xbox v_nop_xbox_data (0xd580xxxx) */
        inst->op = (UINT16)((w0 >> 16) & 0x3ffu);
        inst->raw[1] = w1;
        inst->src0 = (UINT16)(w1 & 0x1ffu);
        inst->src1 = (UINT16)((w1 >> 9) & 0x1ffu);
        inst->src2 = (UINT16)((w1 >> 18) & 0x1ffu);
        sz = 2;
        if ((inst->src0 == GFX10_OP_LITERAL || inst->src1 == GFX10_OP_LITERAL
                || inst->src2 == GFX10_OP_LITERAL) && pc + 2 < code_dwords)
        {
            sz = 3;
            inst->raw[2] = code[pc + 2];
            inst->literal = code[pc + 2];
        }
        if ((w0 & 0xffff0000u) == 0xd5800000u)
        {
            /* Xbox Scarlett v_nop_xbox_data (12 bytes) */
            inst->enc = GFX10_ENC_XBOX_NOP;
            if (sz < 3 && pc + 2 < code_dwords) { sz = 3; inst->raw[2] = code[pc + 2]; }
            break;
        }
        inst->enc = GFX10_ENC_VOP3;
        if (xs_vop1_no_operands(inst))
        {
            inst->src0 = inst->src1 = inst->src2 = inst->dst = GFX10_OP_NULL;
            sz = 2;
            break;
        }
        if (inst->op < 0x100u) /* VOP3-encoded VOPC */
        {
            inst->dst = (UINT16)(w0 & 0x7fu); /* SDST */
            if (inst->op & 0x10u) inst->dst = GFX10_OP_EXEC_LO;
            inst->abs_mask = (UINT8)((w0 >> 8) & 0x7u);
            inst->op_sel   = (UINT8)((w0 >> 11) & 0xfu);
            inst->clamp    = !!(w0 & (1u << 15));
        }
        else if (inst->op == 0x128u || inst->op == 0x129u || inst->op == 0x12au
                || inst->op == 0x30fu || inst->op == 0x310u || inst->op == 0x319u
                || inst->op == 0x16du || inst->op == 0x16eu || inst->op == 0x176u || inst->op == 0x177u)
        {
            /* VOP3b (has SDST carry output in bits [14:8]) */
            inst->dst   = (UINT16)(GFX10_OP_VGPR0 + (w0 & 0xffu));
            inst->sdst  = (UINT16)((w0 >> 8) & 0x7fu);
            inst->clamp = !!(w0 & (1u << 15));
        }
        else
        {
            /* VOP3a */
            inst->dst      = (inst->op == 0x360u) ? (UINT16)(w0 & 0x7fu) /* v_readlane_b32 writes SGPR */
                                                  : (UINT16)(GFX10_OP_VGPR0 + (w0 & 0xffu));
            inst->abs_mask = (UINT8)((w0 >> 8) & 0x7u);
            inst->op_sel   = (UINT8)((w0 >> 11) & 0xfu);
            inst->clamp    = !!(w0 & (1u << 15));
        }
        inst->omod     = (UINT8)((w1 >> 27) & 0x3u);
        inst->neg_mask = (UINT8)((w1 >> 29) & 0x7u);
        break;

    case 0x36u: /* DS (64-bit) */
        inst->enc     = GFX10_ENC_DS;
        inst->op      = (UINT16)((w0 >> 18) & 0xffu);
        inst->offset0 = (UINT8)(w0 & 0xffu);
        inst->offset1 = (UINT8)((w0 >> 8) & 0xffu);
        inst->offset  = (INT32)(w0 & 0xffffu);
        inst->raw[1]  = w1;
        inst->vaddr   = (UINT8)(w1 & 0xffu);
        inst->vdata   = (UINT8)((w1 >> 8) & 0xffu);
        inst->vdata2  = (UINT8)((w1 >> 16) & 0xffu);
        inst->dst     = (UINT16)(GFX10_OP_VGPR0 + ((w1 >> 24) & 0xffu));
        sz = 2;
        break;

    case 0x37u: /* FLAT / SCRATCH / GLOBAL (64-bit) */
        inst->enc    = GFX10_ENC_FLAT;
        inst->op     = (UINT16)((w0 >> 18) & 0x7fu);
        inst->seg    = (UINT8)((w0 >> 14) & 0x3u);
        inst->glc    = !!(w0 & (1u << 16));
        /* 12-bit signed offset in bits [11:0] for global/scratch, unsigned 12-bit for flat */
        inst->offset = (inst->seg != 0 && (w0 & 0x800u)) ? (INT32)(w0 | 0xfffff000u) : (INT32)(w0 & 0xfffu);
        inst->raw[1] = w1;
        inst->vaddr  = (UINT8)(w1 & 0xffu);
        inst->vdata  = (UINT8)((w1 >> 8) & 0xffu);
        inst->sbase  = (UINT8)((w1 >> 16) & 0x7fu);
        inst->dst    = (UINT16)(GFX10_OP_VGPR0 + ((w1 >> 24) & 0xffu));
        sz = 2;
        break;

    case 0x38u: /* MUBUF (64-bit) */
        inst->enc     = GFX10_ENC_MUBUF;
        inst->op      = (UINT16)(((w0 >> 18) & 0x7fu) | (((w0 >> 25) & 1u) << 7));
        inst->offset  = (INT32)(w0 & 0xfffu);
        inst->offen   = !!(w0 & (1u << 12));
        inst->idxen   = !!(w0 & (1u << 13));
        inst->glc     = !!(w0 & (1u << 14));
        inst->raw[1]  = w1;
        inst->vaddr   = (UINT8)(w1 & 0xffu);
        inst->vdata   = (UINT8)((w1 >> 8) & 0xffu);
        inst->sbase   = (UINT8)(((w1 >> 16) & 0x1fu) << 2);
        inst->soffset = (UINT16)((w1 >> 24) & 0xffu);
        sz = 2;
        break;

    case 0x3au: /* MTBUF (64-bit) */
        inst->enc      = GFX10_ENC_MTBUF;
        inst->op       = (UINT16)(((w0 >> 16) & 0x7u) | (((w1 >> 21) & 1u) << 3));
        inst->tbuf_fmt = (UINT8)((w0 >> 19) & 0x7fu);
        inst->offset   = (INT32)(w0 & 0xfffu);
        inst->offen    = !!(w0 & (1u << 12));
        inst->idxen    = !!(w0 & (1u << 13));
        inst->glc      = !!(w0 & (1u << 14));
        inst->raw[1]   = w1;
        inst->vaddr    = (UINT8)(w1 & 0xffu);
        inst->vdata    = (UINT8)((w1 >> 8) & 0xffu);
        inst->sbase    = (UINT8)(((w1 >> 16) & 0x1fu) << 2);
        inst->soffset  = (UINT16)((w1 >> 24) & 0xffu);
        sz = 2;
        break;

    case 0x3cu: /* MIMG (64-bit + 0..3 NSA address dwords) */
    {
        UINT32 nsa_dw = (w0 >> 1) & 0x3u;
        UINT32 k;
        inst->enc    = GFX10_ENC_MIMG;
        inst->op     = (UINT16)(((w0 >> 18) & 0x7fu) | ((w0 & 1u) << 7));
        inst->dim    = (UINT8)((w0 >> 3) & 0x7u);
        inst->dmask  = (UINT8)((w0 >> 8) & 0xfu);
        inst->unrm   = !!(w0 & (1u << 12));
        inst->glc    = !!(w0 & (1u << 13));
        inst->r128   = !!(w0 & (1u << 15));
        inst->lwe    = !!(w0 & (1u << 17));
        inst->a16    = !!(w1 & (1u << 30)); /* GFX10 MIMG a16 is bit 30 of w1 (w0[16] is tfe) */
        inst->d16    = !!(w1 & (1u << 31));
        inst->raw[1] = w1;
        inst->vaddr  = (UINT8)(w1 & 0xffu);
        inst->vdata  = (UINT8)((w1 >> 8) & 0xffu);
        inst->sbase  = (UINT8)(((w1 >> 16) & 0x1fu) << 2);
        inst->ssamp  = (UINT8)(((w1 >> 21) & 0x1fu) << 2);
        inst->mimg_vaddrs[0] = inst->vaddr;
        inst->mimg_nsa_count = 0;
        sz = 2 + nsa_dw;
        if (pc + sz > code_dwords) sz = code_dwords - pc;
        for (k = 0; k < nsa_dw && (pc + 2 + k) < code_dwords; ++k)
        {
            UINT32 nw = code[pc + 2 + k];
            inst->raw[2 + k] = nw;
            inst->mimg_vaddrs[1 + k * 4 + 0] = (UINT8)(nw & 0xffu);
            inst->mimg_vaddrs[1 + k * 4 + 1] = (UINT8)((nw >> 8) & 0xffu);
            inst->mimg_vaddrs[1 + k * 4 + 2] = (UINT8)((nw >> 16) & 0xffu);
            inst->mimg_vaddrs[1 + k * 4 + 3] = (UINT8)((nw >> 24) & 0xffu);
            inst->mimg_nsa_count = (UINT8)(1 + (k + 1) * 4);
        }
        break;
    }

    case 0x3du: /* SMEM (64-bit) */
        inst->enc    = GFX10_ENC_SMEM;
        inst->op     = (UINT16)((w0 >> 18) & 0xffu);
        inst->sbase  = (UINT8)((w0 & 0x3fu) << 1);
        inst->dst    = (UINT16)((w0 >> 6) & 0x7fu);
        inst->glc    = !!(w0 & (1u << 16));
        inst->raw[1] = w1;
        /* GFX10 SMEM: 21-bit signed byte offset in w1[20:0], soffset in w1[31:25] */
        inst->offset = (w1 & 0x100000u) ? (INT32)(w1 | 0xffe00000u) : (INT32)(w1 & 0x1fffffu);
        inst->soffset = (UINT16)((w1 >> 25) & 0x7fu);
        sz = 2;
        break;

    case 0x3eu: /* EXP (64-bit) */
        inst->enc         = GFX10_ENC_EXP;
        inst->exp_en      = (UINT8)(w0 & 0xfu);
        inst->exp_target  = (UINT8)((w0 >> 4) & 0x3fu);
        inst->exp_compr   = !!(w0 & (1u << 10));
        inst->exp_done    = !!(w0 & (1u << 11));
        inst->exp_vm      = !!(w0 & (1u << 12));
        inst->raw[1]      = w1;
        inst->exp_vsrc[0] = (UINT8)(w1 & 0xffu);
        inst->exp_vsrc[1] = (UINT8)((w1 >> 8) & 0xffu);
        inst->exp_vsrc[2] = (UINT8)((w1 >> 16) & 0xffu);
        inst->exp_vsrc[3] = (UINT8)((w1 >> 24) & 0xffu);
        sz = 2;
        break;

    default:
        inst->enc = GFX10_ENC_UNKNOWN;
        sz = 1;
        break;
    }

    inst->size_dwords = (UINT8)sz;
    return sz;
}

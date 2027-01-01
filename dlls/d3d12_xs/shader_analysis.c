/*
 * Xbox Series X|S Scarlett Shader Machine-Level Dataflow Analysis
 * Exact liveness, dead SCC/VCC detection, path-sensitive EXEC activity,
 * and sound wave-uniformity analysis over decoded GFX10.3 instructions.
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
#include <string.h>

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

#define ANA_MAX_SGPRS 106u
#define ANA_MAX_VGPRS 256u

#define SPEC_SCC     0x01u
#define SPEC_VCC_LO  0x02u
#define SPEC_VCC_HI  0x04u
#define SPEC_EXEC_LO 0x08u
#define SPEC_EXEC_HI 0x10u
#define SPEC_M0      0x20u

static inline void mask_set_s(struct xs_reg_live *m, UINT32 s)
{
    if (s < ANA_MAX_SGPRS) m->s[s >> 6] |= (1ull << (s & 63u));
}

static inline void mask_clr_s(struct xs_reg_live *m, UINT32 s)
{
    if (s < ANA_MAX_SGPRS) m->s[s >> 6] &= ~(1ull << (s & 63u));
}

static inline bool mask_get_s(const struct xs_reg_live *m, UINT32 s)
{
    return s < ANA_MAX_SGPRS && ((m->s[s >> 6] >> (s & 63u)) & 1ull) != 0;
}

static inline void mask_set_v(struct xs_reg_live *m, UINT32 v)
{
    if (v < ANA_MAX_VGPRS) m->v[v >> 6] |= (1ull << (v & 63u));
}

static inline void mask_clr_v(struct xs_reg_live *m, UINT32 v)
{
    if (v < ANA_MAX_VGPRS) m->v[v >> 6] &= ~(1ull << (v & 63u));
}

static inline bool mask_get_v(const struct xs_reg_live *m, UINT32 v)
{
    return v < ANA_MAX_VGPRS && ((m->v[v >> 6] >> (v & 63u)) & 1ull) != 0;
}

static inline void mask_set_all_s(struct xs_reg_live *m)
{
    m->s[0] = ~0ull;
    m->s[1] = (1ull << (ANA_MAX_SGPRS - 64u)) - 1ull;
}

static inline void mask_set_all_v(struct xs_reg_live *m)
{
    m->v[0] = m->v[1] = m->v[2] = m->v[3] = ~0ull;
}

static inline void mask_set_all(struct xs_reg_live *m)
{
    mask_set_all_s(m);
    mask_set_all_v(m);
    m->spec = SPEC_SCC | SPEC_VCC_LO | SPEC_VCC_HI | SPEC_EXEC_LO | SPEC_EXEC_HI | SPEC_M0;
}

static inline void mask_or(struct xs_reg_live *dst, const struct xs_reg_live *src)
{
    dst->s[0] |= src->s[0];
    dst->s[1] |= src->s[1];
    dst->v[0] |= src->v[0];
    dst->v[1] |= src->v[1];
    dst->v[2] |= src->v[2];
    dst->v[3] |= src->v[3];
    dst->spec |= src->spec;
}

static inline bool mask_eq(const struct xs_reg_live *a, const struct xs_reg_live *b)
{
    return a->s[0] == b->s[0] && a->s[1] == b->s[1]
            && a->v[0] == b->v[0] && a->v[1] == b->v[1]
            && a->v[2] == b->v[2] && a->v[3] == b->v[3]
            && a->spec == b->spec;
}

static void mask_add_op(struct xs_reg_live *m, UINT16 op, bool wide)
{
    if (op < ANA_MAX_SGPRS)
    {
        mask_set_s(m, op);
        if (wide && op + 1u < ANA_MAX_SGPRS) mask_set_s(m, op + 1u);
    }
    else if (op == GFX10_OP_VCC_LO)
    {
        m->spec |= SPEC_VCC_LO;
        if (wide) m->spec |= SPEC_VCC_HI;
    }
    else if (op == GFX10_OP_VCC_HI) m->spec |= SPEC_VCC_HI;
    else if (op == GFX10_OP_EXEC_LO)
    {
        m->spec |= SPEC_EXEC_LO;
        if (wide) m->spec |= SPEC_EXEC_HI;
    }
    else if (op == GFX10_OP_EXEC_HI) m->spec |= SPEC_EXEC_HI;
    else if (op == GFX10_OP_M0) m->spec |= SPEC_M0;
    else if (op == GFX10_OP_SCC) m->spec |= SPEC_SCC;
    else if (op >= GFX10_OP_VGPR0 && op < GFX10_OP_VGPR0 + ANA_MAX_VGPRS)
    {
        UINT32 v = op - GFX10_OP_VGPR0;
        mask_set_v(m, v);
        if (wide && v + 1u < ANA_MAX_VGPRS) mask_set_v(m, v + 1u);
    }
}

static void mask_add_sdst(struct xs_reg_live *m, UINT16 dst, bool wide)
{
    if (dst == GFX10_OP_NULL) return;
    if (dst < ANA_MAX_SGPRS)
    {
        mask_set_s(m, dst);
        if (wide && dst + 1u < ANA_MAX_SGPRS) mask_set_s(m, dst + 1u);
    }
    else if (dst == GFX10_OP_VCC_LO)
    {
        m->spec |= SPEC_VCC_LO;
        if (wide) m->spec |= SPEC_VCC_HI;
    }
    else if (dst == GFX10_OP_VCC_HI) m->spec |= SPEC_VCC_HI;
    else if (dst == GFX10_OP_EXEC_LO)
    {
        m->spec |= SPEC_EXEC_LO;
        if (wide) m->spec |= SPEC_EXEC_HI;
    }
    else if (dst == GFX10_OP_EXEC_HI) m->spec |= SPEC_EXEC_HI;
    else if (dst == GFX10_OP_M0) m->spec |= SPEC_M0;
}

static bool mask_test_sdst(const struct xs_reg_live *m, UINT16 dst, bool wide)
{
    if (dst == GFX10_OP_NULL) return false;
    if (dst < ANA_MAX_SGPRS)
        return mask_get_s(m, dst) || (wide && dst + 1u < ANA_MAX_SGPRS && mask_get_s(m, dst + 1u));
    if (dst == GFX10_OP_VCC_LO)
        return !!(m->spec & (wide ? (SPEC_VCC_LO | SPEC_VCC_HI) : SPEC_VCC_LO));
    if (dst == GFX10_OP_VCC_HI) return !!(m->spec & SPEC_VCC_HI);
    if (dst == GFX10_OP_EXEC_LO)
        return !!(m->spec & (wide ? (SPEC_EXEC_LO | SPEC_EXEC_HI) : SPEC_EXEC_LO));
    if (dst == GFX10_OP_EXEC_HI) return !!(m->spec & SPEC_EXEC_HI);
    if (dst == GFX10_OP_M0) return !!(m->spec & SPEC_M0);
    return true;
}

bool inst_modifies_exec(const struct xs_gfx10_inst *in)
{
    if (in->enc == GFX10_ENC_SOP1)
    {
        if (in->dst == GFX10_OP_EXEC_LO || in->dst == GFX10_OP_EXEC_HI) return true;
        if ((in->op >= 0x24u && in->op <= 0x2bu) || (in->op >= 0x37u && in->op <= 0x3au)
                || (in->op >= 0x3cu && in->op <= 0x47u)) return true;
    }
    else if (in->enc == GFX10_ENC_SOP2 || in->enc == GFX10_ENC_SOPK)
    {
        if (in->dst == GFX10_OP_EXEC_LO || in->dst == GFX10_OP_EXEC_HI) return true;
    }
    else if (in->enc == GFX10_ENC_VOPC)
    {
        if ((in->op & 0x10u) || in->dst == GFX10_OP_EXEC_LO || in->dst == GFX10_OP_EXEC_HI) return true;
    }
    else if (in->enc == GFX10_ENC_VOP3)
    {
        if (in->op < 0x100u && ((in->op & 0x10u) || in->dst == GFX10_OP_EXEC_LO || in->dst == GFX10_OP_EXEC_HI))
            return true;
        if (in->sdst == GFX10_OP_EXEC_LO || in->sdst == GFX10_OP_EXEC_HI) return true;
    }
    return false;
}

/* True when an EXEC update can activate lanes that were inactive before. A
 * v_cmpx compare computes EXEC = EXEC & compare and can only remove lanes. */
static bool inst_exec_may_widen(const struct xs_gfx10_inst *in)
{
    if ((in->enc == GFX10_ENC_VOPC || (in->enc == GFX10_ENC_VOP3 && in->op < 0x100u))
            && (in->op & 0x10u))
        return false;
    if (in->enc == GFX10_ENC_SOP1
            && (in->op == 0x24u || in->op == 0x3cu       /* s_and_saveexec */
                || in->op == 0x37u || in->op == 0x44u   /* s_andn1_saveexec */
                || in->op == 0x39u || in->op == 0x46u)) /* s_andn1_wrexec */
        return false;
    if (in->enc == GFX10_ENC_SOP2 && (in->op == 0x0eu || in->op == 0x0fu)
            && (in->src0 == GFX10_OP_EXEC_LO || in->src1 == GFX10_OP_EXEC_LO))
        return false;
    return inst_modifies_exec(in);
}

/* Per-lane memory operations only read their own lane's VGPR values, so an
 * EXEC-changing instruction already covers inactive-lane observation of them
 * through live-out. Only explicit cross-lane transfers (DPP, DS permute/
 * swizzle, lane moves/reads/writes, readfirstlane) can observe an inactive
 * lane's retained value without an intervening EXEC change. */
static bool inst_is_cross_lane(const struct xs_gfx10_inst *in)
{
    if (in->dpp_mode) return true;
    switch (in->enc)
    {
    case GFX10_ENC_DS:
        return true;
    case GFX10_ENC_VOP1:
        /* v_readfirstlane, v_movrel* */
        return in->op == 0x02u || (in->op >= 0x42u && in->op <= 0x45u);
    case GFX10_ENC_VOP3:
        /* v_readfirstlane, v_movrel*, v_readlane, v_writelane, v_permlane* */
        return in->op == 0x182u || (in->op >= 0x1c2u && in->op <= 0x1c5u)
                || in->op == 0x360u || in->op == 0x361u
                || in->op == 0x377u || in->op == 0x378u;
    default:
        return false;
    }
}

static void vmask_set_ana(UINT64 v[4], UINT32 reg)
{
    if (reg < ANA_MAX_VGPRS) v[reg >> 6] |= 1ull << (reg & 63u);
}

/* Exact VGPR destination mask for memory/interpolation instructions. Returns false
 * when the opcode can write VGPRs in a shape not modeled here; callers then stay
 * conservative. Unmodeled store/invalidate forms that write no VGPR are also left
 * unknown because the conservative flag has no emitted VGPR write to affect. */
static bool inst_vgpr_dest_mask(const struct xs_gfx10_inst *in, UINT64 v[4])
{
    UINT32 base = 0, count = 0, k, n;

    memset(v, 0, 4 * sizeof(*v));
    switch (in->enc)
    {
    case GFX10_ENC_MUBUF:
        if (in->op <= 3u)
            count = in->op + 1u;
        else if (in->op >= 0x80u && in->op <= 0x83u)
        {
            n = (in->op - 0x80u) + 1u;
            count = (n + 1u) / 2u;
        }
        else if (in->op >= 0x08u && in->op <= 0x0bu)
            count = 1u;
        else if (in->op == 0x0cu)
            count = 1u;
        else if (in->op == 0x0du)
            count = 2u;
        else if (in->op == 0x0eu)
            count = 4u;
        else if (in->op == 0x0fu)
            count = 3u;
        else
            return false;
        base = in->vdata;
        break;

    case GFX10_ENC_MTBUF:
        if (in->op <= 3u)
            count = in->op + 1u;
        else if (in->op >= 8u && in->op <= 11u)
        {
            n = (in->op - 8u) + 1u;
            count = (n + 1u) / 2u;
        }
        else
            return false;
        base = in->vdata;
        break;

    case GFX10_ENC_MIMG:
        if (in->op <= 5u || in->op == 0x80u
                || (in->op >= 0x20u && in->op <= 0x3fu)
                || (in->op >= 0x68u && in->op <= 0x6fu)
                || (in->op >= 0xa2u && in->op <= 0xbbu)
                || in->op == 0x0eu)
        {
            n = (UINT32)__builtin_popcount((unsigned)in->dmask);
            count = (in->op != 0x0eu && in->d16) ? (n + 1u) / 2u : n;
        }
        else if (in->op == 0x60u)
        {
            n = (UINT32)__builtin_popcount((unsigned)in->dmask);
            count = in->d16 ? (n + 1u) / 2u : n;
        }
        else if (in->op >= 0x40u && in->op <= 0x5fu)
            count = in->d16 ? 2u : 4u;
        else
            return false;
        base = in->vdata;
        break;

    case GFX10_ENC_DS:
        base = (in->dst >= GFX10_OP_VGPR0) ? (UINT32)(in->dst - GFX10_OP_VGPR0) : 0u;
        switch (in->op)
        {
        case 0x35u: case 0x36u: case 0x39u: case 0x3au: case 0x3bu: case 0x3cu:
        case 0xa4u: case 0xa5u: case 0xa6u: case 0xa7u: case 0xb3u:
            count = 1u;
            break;
        case 0x37u: case 0x38u: case 0x76u:
            count = 2u;
            break;
        case 0x77u: case 0x78u: case 0xffu:
            count = 4u;
            break;
        case 0xfeu:
            count = 3u;
            break;
        default:
            return false;
        }
        break;

    case GFX10_ENC_FLAT:
        base = (in->dst >= GFX10_OP_VGPR0) ? (UINT32)(in->dst - GFX10_OP_VGPR0) : 0u;
        switch (in->op)
        {
        case 8: case 9: case 10: case 11: case 12: count = 1u; break;
        case 13: count = 2u; break;
        case 14: count = 4u; break;
        case 15: count = 3u; break;
        case 24: case 26: case 28: case 29: case 30: case 31: count = 0u; break;
        default:
            if (in->op >= 48 && in->op <= 64) count = in->glc ? 1u : 0u;
            else if (in->op >= 80 && in->op <= 96) count = in->glc ? 2u : 0u;
            else return false;
            break;
        }
        break;

    case GFX10_ENC_VINTRP:
        if (in->dst < GFX10_OP_VGPR0) return false;
        base = (UINT32)(in->dst - GFX10_OP_VGPR0);
        if (in->op == 1u || in->op == 2u) count = 1u;
        else if (in->op == 0u) count = 0u;
        else return false;
        break;

    default:
        return false;
    }

    for (k = 0; k < count; ++k)
        vmask_set_ana(v, base + k);
    return true;
}

/* Classify exact register uses and unconditional kills (defs) for one instruction.
 * Soundness rule: any unknown/complex opcode over-approximates `use` and under-approximates `def`. */
static void inst_use_def(const struct xs_gfx10_inst *in, bool wave32, bool cs_mask_mode, bool exec_all_active,
        struct xs_reg_live *use, struct xs_reg_live *def, bool *writes_scc, bool *writes_vcc_carry,
        UINT16 *carry_sdst, bool *writes_vgpr_dst, UINT32 *vgpr_dst)
{
    UINT32 k;
    memset(use, 0, sizeof(*use));
    memset(def, 0, sizeof(*def));
    *writes_scc = false;
    *writes_vcc_carry = false;
    *carry_sdst = GFX10_OP_NULL;
    *writes_vgpr_dst = false;
    *vgpr_dst = 0;

    /* A spurious definition here would kill a live-in across a block
     * boundary, even though the emitter performs no register write. */
    if (xs_vop1_no_operands(in)) return;

    switch (in->enc)
    {
    case GFX10_ENC_SOP1:
    {
        bool wide_src = (in->op == 0x04u || in->op == 0x06u || in->op == 0x08u || in->op == 0x0au
                || in->op == 0x0cu || in->op == 0x0eu || in->op == 0x10u || in->op == 0x12u
                || in->op == 0x14u || in->op == 0x16u || in->op == 0x1cu || in->op == 0x1eu
                || (in->op >= 0x24u && in->op <= 0x2bu) || (in->op >= 0x37u && in->op <= 0x3au));
        bool wide_dst = (in->op == 0x04u || in->op == 0x06u || in->op == 0x08u || in->op == 0x0au
                || in->op == 0x0cu || in->op == 0x1cu || in->op == 0x1eu || in->op == 0x1fu
                || (in->op >= 0x24u && in->op <= 0x2bu) || (in->op >= 0x37u && in->op <= 0x3bu));
        if (in->op == 0x20u || in->op == 0x21u) /* s_setpc_b64 / s_swappc_b64 */
        {
            mask_set_all(use);
            return;
        }
        if (in->op == 0x2eu || in->op == 0x2fu || in->op == 0x30u || in->op == 0x31u || in->op == 0x49u)
        {
            mask_set_all_s(use);
            use->spec |= SPEC_M0;
            return;
        }
        if (in->op != 0x1fu) /* s_getpc_b64 has no src */
            mask_add_op(use, in->src0, wide_src);
        if (in->op == 0x05u || in->op == 0x06u) /* s_cmov_b32/b64 */
        {
            use->spec |= SPEC_SCC;
            mask_add_op(use, in->dst, wide_dst);
        }
        else if (in->op == 0x1bu || in->op == 0x1du) /* s_bitset0/1_b32 */
        {
            mask_add_op(use, in->dst, false);
        }
        if ((in->op >= 0x24u && in->op <= 0x2bu) || (in->op >= 0x37u && in->op <= 0x3au)
                || (in->op >= 0x3cu && in->op <= 0x47u))
        {
            use->spec |= SPEC_EXEC_LO | (wide_dst ? SPEC_EXEC_HI : 0u);
            def->spec |= SPEC_EXEC_LO | (wide_dst ? SPEC_EXEC_HI : 0u) | SPEC_SCC;
            *writes_scc = true;
            mask_add_sdst(def, in->dst, wide_dst);
        }
        else
        {
            if (in->op == 0x07u || in->op == 0x08u || in->op == 0x09u || in->op == 0x0au
                    || in->op == 0x0fu || in->op == 0x10u)
            {
                def->spec |= SPEC_SCC;
                *writes_scc = true;
            }
            if (in->op == 0x03u || in->op == 0x04u || in->op == 0x05u || in->op == 0x06u
                    || (in->op >= 0x07u && in->op <= 0x1bu) || in->op == 0x1du || in->op == 0x1fu
                    || in->op == 0x34u || in->op == 0x3bu)
                mask_add_sdst(def, in->dst, wide_dst);
        }
        break;
    }

    case GFX10_ENC_SOP2:
    {
        bool wide_s0 = (in->op == 0x0bu || (in->op >= 0x0fu && in->op <= 0x1du && (in->op & 1u))
                || in->op == 0x1fu || in->op == 0x21u || in->op == 0x23u);
        bool wide_s1 = (in->op == 0x0bu || (in->op >= 0x0fu && in->op <= 0x1du && (in->op & 1u)));
        /* In !cs_mask_mode, 64-bit mask ops (0x0b, odd 0x0f..0x1d) leave dst+1 untouched; in cs_mask_mode they write both halves. */
        bool wide_dst = ((cs_mask_mode ? wide_s0 : (in->op == 0x1fu || in->op == 0x21u || in->op == 0x23u))
                || in->op == 0x25u);
        mask_add_op(use, in->src0, wide_s0);
        mask_add_op(use, in->src1, wide_s1);
        if (in->op == 0x04u || in->op == 0x05u || in->op == 0x0au || in->op == 0x0bu)
            use->spec |= SPEC_SCC;
        if (in->op <= 0x09u || (in->op >= 0x0eu && in->op <= 0x23u)
                || in->op == 0x27u || in->op == 0x28u || in->op == 0x2cu)
        {
            def->spec |= SPEC_SCC;
            *writes_scc = true;
        }
        if (in->op <= 0x36u)
            mask_add_sdst(def, in->dst, wide_dst);
        break;
    }

    case GFX10_ENC_SOPK:
        if (in->op == 0x00u) /* s_movk_i32 */
        {
            mask_add_sdst(def, in->dst, false);
        }
        else if (in->op == 0x02u) /* s_cmovk_i32 */
        {
            use->spec |= SPEC_SCC;
            mask_add_op(use, in->dst, false);
            mask_add_sdst(def, in->dst, false);
        }
        else if (in->op >= 0x03u && in->op <= 0x0eu) /* s_cmpk_* */
        {
            mask_add_op(use, in->dst, false);
            def->spec |= SPEC_SCC;
            *writes_scc = true;
        }
        else if (in->op == 0x0fu) /* s_addk_i32 */
        {
            mask_add_op(use, in->dst, false);
            mask_add_sdst(def, in->dst, false);
            def->spec |= SPEC_SCC;
            *writes_scc = true;
        }
        else if (in->op == 0x10u) /* s_mulk_i32 */
        {
            mask_add_op(use, in->dst, false);
            mask_add_sdst(def, in->dst, false);
        }
        else if (in->op == 0x01u || in->op == 0x13u || in->op == 0x15u || (in->op >= 0x17u && in->op <= 0x1au))
        {
            /* nop / waitcnt / setreg */
        }
        else
        {
            mask_add_op(use, in->dst, true);
        }
        break;

    case GFX10_ENC_SOPC:
    {
        bool wide_s0 = (in->op == 0x0eu || in->op == 0x0fu || in->op == 0x12u || in->op == 0x13u);
        bool wide_s1 = (in->op == 0x12u || in->op == 0x13u);
        mask_add_op(use, in->src0, wide_s0);
        mask_add_op(use, in->src1, wide_s1);
        if (in->op <= 0x0fu || in->op == 0x12u || in->op == 0x13u)
        {
            def->spec |= SPEC_SCC;
            *writes_scc = true;
        }
        break;
    }

    case GFX10_ENC_SOPP:
        if (in->op == 0x04u || in->op == 0x05u) use->spec |= SPEC_SCC;
        else if (in->op == 0x06u || in->op == 0x07u) use->spec |= SPEC_VCC_LO | (wave32 ? 0u : SPEC_VCC_HI);
        else if (in->op == 0x08u || in->op == 0x09u) use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        break;

    case GFX10_ENC_SMEM:
    {
        UINT32 n = 16u;
        if (in->op <= 0x04u) n = 1u << in->op;
        else if (in->op >= 0x08u && in->op <= 0x0cu) n = 1u << (in->op - 0x08u);
        for (k = 0; k < 4u; ++k) mask_set_s(use, in->sbase + k);
        if (in->soffset != GFX10_OP_NULL) mask_add_op(use, in->soffset, false);
        if (in->op <= 0x04u || (in->op >= 0x08u && in->op <= 0x0cu))
        {
            for (k = 0; k < n; ++k) mask_set_s(def, in->dst + k);
        }
        break;
    }

    case GFX10_ENC_VOPC:
    {
        /* Conservatively treat possible 64-bit VOPC ops as 64-bit sources */
        bool wide_src = (in->op >= 0x20u && in->op <= 0x3fu)
                || (in->op >= 0xa0u && in->op <= 0xbfu)
                || (in->op >= 0xe0u && in->op <= 0xffu);
        mask_add_op(use, in->src0, wide_src);
        mask_add_op(use, in->src1, wide_src);
        use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        mask_add_sdst(def, in->dst, !wave32);
        if (in->op & 0x10u)
            def->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        break;
    }

    case GFX10_ENC_VOP1:
    {
        if (in->op == 0x02u) /* v_readfirstlane_b32: writes SGPR (dst - 256) */
        {
            mask_add_op(use, in->src0, false);
            use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
            mask_add_sdst(def, in->dst - GFX10_OP_VGPR0, false);
        }
        else if (in->op >= 0x42u && in->op <= 0x45u) /* v_movrel* */
        {
            mask_set_all_v(use);
            use->spec |= SPEC_M0 | SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        }
        else
        {
            bool wide_src = xs_vector_alu_wide(in);
            bool preserves_dst = in->sdwa_valid || in->dpp_mode != 0
                    || in->op == 0x0au /* v_cvt_f16_f32 (wr_v_f16_half) */
                    || (in->op >= 0x50u && in->op <= 0x67u); /* 16-bit half-preserving ops */
            UINT32 dv = in->dst >= GFX10_OP_VGPR0 ? in->dst - GFX10_OP_VGPR0 : 0u;
            mask_add_op(use, in->src0, wide_src);
            if (preserves_dst) mask_set_v(use, dv);
            if (!exec_all_active) use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
            if (exec_all_active && !preserves_dst && !wide_src && in->dst >= GFX10_OP_VGPR0)
                mask_set_v(def, dv);
            if (!preserves_dst && !wide_src && in->dst >= GFX10_OP_VGPR0)
            {
                *writes_vgpr_dst = true;
                *vgpr_dst = dv;
            }
        }
        break;
    }

    case GFX10_ENC_VOP2:
    {
        UINT32 dv = in->dst >= GFX10_OP_VGPR0 ? in->dst - GFX10_OP_VGPR0 : 0u;
        bool reads_dst = (in->op == 0x02u || in->op == 0x06u || in->op == 0x0du
                || in->op == 0x1fu || in->op == 0x2bu || in->op == 0x36u
                || in->op == 0x3cu); /* dot2c/mac_legacy/dot4c/mac/fmac_f32/fmac_f16/pk_fmac_f16 */
        bool partial_dst = in->sdwa_valid || in->dpp_mode != 0
                || (in->op >= 0x32u && in->op <= 0x3bu); /* f16 half-preserving ops */
        mask_add_op(use, in->src0, false);
        mask_add_op(use, in->src1, false);
        if (reads_dst || partial_dst) mask_set_v(use, dv);
        if (in->op == 0x01u || in->op == 0x28u || in->op == 0x29u || in->op == 0x2au)
            use->spec |= SPEC_VCC_LO | (wave32 ? 0u : SPEC_VCC_HI);
        if (in->op == 0x28u || in->op == 0x29u || in->op == 0x2au)
        {
            *writes_vcc_carry = true;
            *carry_sdst = GFX10_OP_VCC_LO;
            def->spec |= SPEC_VCC_LO | (wave32 ? 0u : SPEC_VCC_HI);
            use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        }
        if (!exec_all_active) use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        if (exec_all_active && !partial_dst && in->dst >= GFX10_OP_VGPR0)
            mask_set_v(def, dv);
        if (!partial_dst && in->dst >= GFX10_OP_VGPR0)
        {
            *writes_vgpr_dst = true;
            *vgpr_dst = dv;
        }
        break;
    }

    case GFX10_ENC_VOP3:
        if (in->op < 0x100u) /* VOPC in VOP3 encoding */
        {
            bool wide_src = (in->op >= 0x20u && in->op <= 0x3fu)
                    || (in->op >= 0xa0u && in->op <= 0xbfu)
                    || (in->op >= 0xe0u && in->op <= 0xffu);
            mask_add_op(use, in->src0, wide_src);
            mask_add_op(use, in->src1, wide_src);
            use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
            mask_add_sdst(def, in->dst, !wave32);
            if (in->op & 0x10u)
                def->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        }
        else if (in->op == 0x182u) /* v_readfirstlane_b32 */
        {
            mask_add_op(use, in->src0, false);
            use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
            mask_add_sdst(def, in->dst >= GFX10_OP_VGPR0 ? in->dst - GFX10_OP_VGPR0 : in->dst, false);
        }
        else if (in->op == 0x360u) /* v_readlane_b32 */
        {
            mask_add_op(use, in->src0, false);
            mask_add_op(use, in->src1, false);
            mask_add_sdst(def, in->dst, false);
        }
        else if (in->op == 0x361u) /* v_writelane_b32 */
        {
            mask_add_op(use, in->src0, false);
            mask_add_op(use, in->src1, false);
            mask_add_op(use, in->dst, false);
        }
        else if (in->op >= 0x1c2u && in->op <= 0x1c5u) /* v_movrel* */
        {
            mask_set_all_v(use);
            use->spec |= SPEC_M0 | SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        }
        else
        {
            UINT32 dv = in->dst >= GFX10_OP_VGPR0 ? in->dst - GFX10_OP_VGPR0 : 0u;
            bool is_carry_out = (in->op == 0x128u || in->op == 0x129u || in->op == 0x12au
                    || in->op == 0x30fu || in->op == 0x310u || in->op == 0x319u
                    || in->op == 0x16du || in->op == 0x16eu || in->op == 0x176u || in->op == 0x177u);
            bool wide_op = xs_vector_alu_wide(in);
            bool reads_dst = (in->op == 0x102u || in->op == 0x106u || in->op == 0x10du
                    || in->op == 0x11fu || in->op == 0x12bu || in->op == 0x136u
                    || in->op == 0x13cu); /* dot2c/mac_legacy/dot4c/mac/fmac_f32/fmac_f16/pk_fmac_f16 */
            bool preserves_dst = wide_op
                    || in->op == 0x18au /* v_cvt_f16_f32 */
                    || (in->op >= 0x132u && in->op <= 0x13bu)
                    || (in->op >= 0x1d0u && in->op <= 0x1e7u)
                    || (in->op >= 0x303u && in->op <= 0x30eu)
                    || in->op == 0x314u /* v_lshlrev_b16 */
                    || in->op == 0x340u || in->op == 0x342u || in->op == 0x343u /* mad_u16, interp_p1*_f16 no-op */
                    || in->op == 0x344u || in->op == 0x345u || in->op == 0x346u
                    || in->op == 0x34bu || in->op == 0x351u || in->op == 0x354u
                    || in->op == 0x357u || in->op == 0x35au || in->op == 0x35bu
                    || in->op == 0x35cu || in->op == 0x35du || in->op == 0x35eu || in->op == 0x35fu
                    || in->op == 0x377u || in->op == 0x378u;
            mask_add_op(use, in->src0, wide_op);
            mask_add_op(use, in->src1, wide_op);
            mask_add_op(use, in->src2, wide_op || in->op == 0x101u || in->op == 0x128u || in->op == 0x129u || in->op == 0x12au);
            if (reads_dst || preserves_dst) mask_set_v(use, dv);
            if (is_carry_out)
            {
                *writes_vcc_carry = true;
                *carry_sdst = in->sdst;
                mask_add_sdst(def, in->sdst, !wave32);
                use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
            }
            if (!exec_all_active) use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
            if (exec_all_active && !preserves_dst && in->dst >= GFX10_OP_VGPR0)
                mask_set_v(def, dv);
            if (!preserves_dst && in->dst >= GFX10_OP_VGPR0)
            {
                *writes_vgpr_dst = true;
                *vgpr_dst = dv;
            }
        }
        break;

    case GFX10_ENC_VOP3P:
    {
        UINT32 dv = in->dst >= GFX10_OP_VGPR0 ? in->dst - GFX10_OP_VGPR0 : 0u;
        bool reads_dst = (in->op == 0x3cu); /* v_pk_fmac_f16 */
        bool preserves_dst = (in->op == 0x21u || in->op == 0x22u); /* v_fma_mixlo_f16, v_fma_mixhi_f16 */
        mask_add_op(use, in->src0, false);
        mask_add_op(use, in->src1, false);
        mask_add_op(use, in->src2, false);
        if (reads_dst || preserves_dst) mask_set_v(use, dv);
        if (!exec_all_active) use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        if (exec_all_active && !preserves_dst && in->dst >= GFX10_OP_VGPR0)
            mask_set_v(def, dv);
        if (!preserves_dst && in->dst >= GFX10_OP_VGPR0)
        {
            *writes_vgpr_dst = true;
            *vgpr_dst = dv;
        }
        break;
    }

    case GFX10_ENC_VINTRP:
    {
        UINT32 dv = in->dst >= GFX10_OP_VGPR0 ? in->dst - GFX10_OP_VGPR0 : 0u;
        mask_add_op(use, in->src0, false);
        use->spec |= SPEC_M0;
        if (in->op == 0x01u) mask_set_v(use, dv); /* v_interp_p2_f32 accumulates dst */
        if (!exec_all_active) use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        if (exec_all_active && in->op != 0x01u && in->dst >= GFX10_OP_VGPR0)
            mask_set_v(def, dv);
        break;
    }

    case GFX10_ENC_MUBUF:
    case GFX10_ENC_MTBUF:
        for (k = 0; k < 4u; ++k) mask_set_s(use, in->sbase + k);
        if (in->soffset != GFX10_OP_NULL) mask_add_op(use, in->soffset, false);
        if (in->idxen || in->offen)
        {
            mask_set_v(use, in->vaddr);
            if (in->idxen && in->offen) mask_set_v(use, in->vaddr + 1u);
        }
        /* Conservatively mark vdata[0..3] used on stores/atomics (or d16_hi RMW loads) */
        if (in->enc == GFX10_ENC_MUBUF && ((in->op >= 0x04u && in->op <= 0x07u)
                || (in->op >= 0x18u && in->op <= 0x1fu)
                || (in->op >= 0x30u && in->op <= 0x6fu)
                || (in->op >= 0x74u && in->op <= 0x77u)
                || in->op == 0x81u /* buffer_load_format_d16_hi_x preserves low 16 bits */
                || (in->op >= 0x84u && in->op <= 0x87u)))
        {
            for (k = 0; k < 4u; ++k) mask_set_v(use, in->vdata + k);
        }
        else if (in->enc == GFX10_ENC_MTBUF && in->op >= 0x04u && in->op <= 0x07u)
        {
            for (k = 0; k < 4u; ++k) mask_set_v(use, in->vdata + k);
        }
        use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        break;

    case GFX10_ENC_MIMG:
        for (k = 0; k < 8u; ++k) mask_set_s(use, in->sbase + k);
        for (k = 0; k < 4u; ++k) mask_set_s(use, in->ssamp + k);
        if (in->mimg_nsa_count > 0)
        {
            for (k = 0; k < in->mimg_nsa_count && k < 16u; ++k)
                mask_set_v(use, in->mimg_vaddrs[k]);
        }
        else
        {
            for (k = 0; k < 12u && in->vaddr + k < ANA_MAX_VGPRS; ++k)
                mask_set_v(use, in->vaddr + k);
        }
        /* Image stores and atomics read vdata[0..3] */
        if ((in->op >= 0x08u && in->op <= 0x0bu) || (in->op >= 0x0fu && in->op <= 0x1cu))
        {
            for (k = 0; k < 4u; ++k) mask_set_v(use, in->vdata + k);
        }
        use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        break;

    case GFX10_ENC_DS:
        mask_set_v(use, in->vaddr);
        for (k = 0; k < 4u; ++k) mask_set_v(use, in->vdata + k);
        for (k = 0; k < 4u; ++k) mask_set_v(use, in->vdata2 + k);
        if (in->op >= 0xa4u && in->op <= 0xa7u) /* ds_read_*_d16_hi preserves low 16 bits of dst */
            mask_set_v(use, in->dst >= GFX10_OP_VGPR0 ? in->dst - GFX10_OP_VGPR0 : in->dst);
        use->spec |= SPEC_M0 | SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        break;

    case GFX10_ENC_FLAT:
        if (in->sbase < ANA_MAX_SGPRS)
        {
            mask_set_s(use, in->sbase);
            mask_set_s(use, in->sbase + 1u);
        }
        mask_set_v(use, in->vaddr);
        mask_set_v(use, in->vaddr + 1u);
        for (k = 0; k < 4u; ++k) mask_set_v(use, in->vdata + k);
        use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        break;

    case GFX10_ENC_EXP:
        if (in->exp_compr)
        {
            if (in->exp_en & 0x3u) mask_set_v(use, in->exp_vsrc[0]);
            if (in->exp_en & 0xcu) mask_set_v(use, in->exp_vsrc[1]);
        }
        else
        {
            for (k = 0; k < 4u; ++k)
                if (in->exp_en & (1u << k))
                    mask_set_v(use, in->exp_vsrc[k]);
        }
        use->spec |= SPEC_EXEC_LO | (wave32 ? 0u : SPEC_EXEC_HI);
        break;

    case GFX10_ENC_XBOX_NOP:
        break;

    default:
        mask_set_all(use);
        break;
    }

    if (exec_all_active)
    {
        UINT64 dm[4];
        if (inst_vgpr_dest_mask(in, dm))
            for (k = 0; k < 4u; ++k) def->v[k] |= dm[k];
    }
}

struct ana_exec_state
{
    bool full;
    bool zero;
    UINT64 ones[2];
    UINT64 zeros[2];
};

static bool ana_bit_get(const UINT64 bits[2], UINT32 r)
{
    return r < ANA_MAX_SGPRS && ((bits[r >> 6] >> (r & 63u)) & 1ull) != 0;
}

static void ana_bit_clear(UINT64 bits[2], UINT32 r)
{
    if (r < ANA_MAX_SGPRS) bits[r >> 6] &= ~(1ull << (r & 63u));
}

static void ana_bit_set(UINT64 bits[2], UINT32 r)
{
    if (r < ANA_MAX_SGPRS) bits[r >> 6] |= 1ull << (r & 63u);
}

static void ana_sgpr_set(UINT64 ones[2], UINT64 zeros[2], UINT16 dst, bool wide,
        bool v_ones, bool v_zeros)
{
    if (dst >= ANA_MAX_SGPRS) return;
    ana_bit_clear(ones, dst);
    ana_bit_clear(zeros, dst);
    if (v_ones) ana_bit_set(ones, dst);
    else if (v_zeros) ana_bit_set(zeros, dst);
    if (wide && dst + 1u < ANA_MAX_SGPRS)
    {
        ana_bit_clear(ones, dst + 1u);
        ana_bit_clear(zeros, dst + 1u);
        if (v_ones) ana_bit_set(ones, dst + 1u);
        else if (v_zeros) ana_bit_set(zeros, dst + 1u);
    }
}

static void ana_src_get(const struct xs_gfx10_inst *in, UINT16 op, bool wide,
        const struct ana_exec_state *st, bool *v_ones, bool *v_zeros)
{
    *v_ones = false;
    *v_zeros = false;
    if (op < ANA_MAX_SGPRS)
    {
        if (wide && op + 1u < ANA_MAX_SGPRS)
        {
            *v_ones = ana_bit_get(st->ones, op) && ana_bit_get(st->ones, op + 1u);
            *v_zeros = ana_bit_get(st->zeros, op) && ana_bit_get(st->zeros, op + 1u);
        }
        else
        {
            *v_ones = ana_bit_get(st->ones, op);
            *v_zeros = ana_bit_get(st->zeros, op);
        }
    }
    else if (op == GFX10_OP_EXEC_LO || op == GFX10_OP_EXEC_HI)
    {
        *v_ones = st->full;
        *v_zeros = st->zero;
    }
    else if (op == GFX10_OP_NULL || op == 128u)
    {
        *v_zeros = true;
    }
    else if (op == 193u)
    {
        *v_ones = true;
    }
    else if (op == GFX10_OP_LITERAL)
    {
        if (in->literal == 0xffffffffu && !wide) *v_ones = true;
        else if (in->literal == 0u) *v_zeros = true;
    }
}

/* Advance the SGPR/EXEC all-ones and all-zeros lattice across one guest instruction. */
static void ana_exec_step(const struct xs_gfx10_inst *in, bool wave32, bool cs_mask_mode,
        struct ana_exec_state *st)
{
    struct ana_exec_state old = *st;
    struct xs_reg_live use, def;
    bool wscc, wvcc, wvgpr, handled_exec = false;
    UINT16 csdst;
    UINT32 vdst;

    inst_use_def(in, wave32, cs_mask_mode, false, &use, &def, &wscc, &wvcc, &csdst, &wvgpr, &vdst);
    st->ones[0] &= ~def.s[0];
    st->ones[1] &= ~def.s[1];
    st->zeros[0] &= ~def.s[0];
    st->zeros[1] &= ~def.s[1];

    if (in->enc == GFX10_ENC_SOP1)
    {
        bool is_save = (in->op >= 0x24u && in->op <= 0x2bu)
                || (in->op >= 0x37u && in->op <= 0x3au)
                || (in->op >= 0x3cu && in->op <= 0x47u);
        bool is_b64 = in->op <= 0x3au;

        if (is_save)
        {
            bool is_wrexec = (in->op == 0x39u || in->op == 0x3au
                    || in->op == 0x46u || in->op == 0x47u);
            bool s_ones, s_zeros, new_ones = false, new_zeros = false;
            bool dst_ones, dst_zeros;
            UINT16 bop;

            ana_src_get(in, in->src0, is_b64, &old, &s_ones, &s_zeros);
            if (in->op >= 0x3cu && in->op <= 0x43u) bop = in->op - 0x18u;
            else if (in->op >= 0x44u && in->op <= 0x47u) bop = in->op - 0x0du;
            else bop = in->op;
            switch (bop)
            {
            case 0x24u: /* src & exec */
                new_ones = s_ones && old.full;
                new_zeros = s_zeros || old.zero;
                break;
            case 0x25u: /* src | exec */
                new_ones = s_ones || old.full;
                new_zeros = s_zeros && old.zero;
                break;
            case 0x26u: /* src ^ exec */
                new_ones = (s_ones && old.zero) || (s_zeros && old.full);
                new_zeros = (s_ones && old.full) || (s_zeros && old.zero);
                break;
            case 0x27u: /* src & ~exec */
            case 0x3au:
                new_ones = s_ones && old.zero;
                new_zeros = s_zeros || old.full;
                break;
            case 0x28u: /* src | ~exec */
                new_ones = s_ones || old.zero;
                new_zeros = s_zeros && old.full;
                break;
            case 0x29u: /* ~(src & exec) */
                new_ones = s_zeros || old.zero;
                new_zeros = s_ones && old.full;
                break;
            case 0x2au: /* ~(src | exec) */
                new_ones = s_zeros && old.zero;
                new_zeros = s_ones || old.full;
                break;
            case 0x2bu: /* ~(src ^ exec) */
                new_ones = (s_ones && old.full) || (s_zeros && old.zero);
                new_zeros = (s_ones && old.zero) || (s_zeros && old.full);
                break;
            case 0x37u: /* ~src & exec */
            case 0x39u:
                new_ones = s_zeros && old.full;
                new_zeros = s_ones || old.zero;
                break;
            case 0x38u: /* ~src | exec */
                new_ones = s_zeros || old.full;
                new_zeros = s_ones && old.zero;
                break;
            default:
                break;
            }
            if (is_b64 || wave32)
            {
                st->full = new_ones;
                st->zero = new_zeros;
            }
            else
            {
                st->full = old.full && new_ones;
                st->zero = old.zero && new_zeros;
            }
            handled_exec = true;
            if (is_wrexec)
            {
                dst_ones = new_ones;
                dst_zeros = new_zeros;
            }
            else
            {
                dst_ones = old.full;
                dst_zeros = old.zero;
            }
            ana_sgpr_set(st->ones, st->zeros, in->dst, is_b64, dst_ones, dst_zeros);
        }
        else if (in->op == 0x03u || in->op == 0x04u)
        {
            bool s_ones, s_zeros;
            bool op_b64 = in->op == 0x04u;

            ana_src_get(in, in->src0, op_b64, &old, &s_ones, &s_zeros);
            if (in->dst == GFX10_OP_EXEC_LO)
            {
                if (op_b64 || wave32)
                {
                    st->full = s_ones;
                    st->zero = s_zeros;
                }
                else
                {
                    st->full = old.full && s_ones;
                    st->zero = old.zero && s_zeros;
                }
                handled_exec = true;
            }
            else if (in->dst == GFX10_OP_EXEC_HI)
            {
                st->full = old.full && s_ones;
                st->zero = old.zero && s_zeros;
                handled_exec = true;
            }
            else
                ana_sgpr_set(st->ones, st->zeros, in->dst, op_b64, s_ones, s_zeros);
        }
        else if (in->op == 0x07u || in->op == 0x08u)
        {
            bool s_ones, s_zeros, new_ones, new_zeros;
            bool op_b64 = in->op == 0x08u;

            ana_src_get(in, in->src0, op_b64, &old, &s_ones, &s_zeros);
            new_ones = s_zeros;
            new_zeros = s_ones;
            if (in->dst == GFX10_OP_EXEC_LO)
            {
                if (op_b64 || wave32)
                {
                    st->full = new_ones;
                    st->zero = new_zeros;
                }
                else
                {
                    st->full = old.full && new_ones;
                    st->zero = old.zero && new_zeros;
                }
                handled_exec = true;
            }
            else if (in->dst == GFX10_OP_EXEC_HI)
            {
                st->full = old.full && new_ones;
                st->zero = old.zero && new_zeros;
                handled_exec = true;
            }
            else
                ana_sgpr_set(st->ones, st->zeros, in->dst, op_b64, new_ones, new_zeros);
        }
    }
    else if (in->enc == GFX10_ENC_SOP2)
    {
        bool do_model = false, is_b64 = false, is_sel = false;
        UINT16 bop = 0;

        if (in->op == 0x0au || in->op == 0x0bu)
        {
            is_b64 = in->op == 0x0bu;
            is_sel = true;
            do_model = true;
        }
        else if (in->op >= 0x0eu && in->op <= 0x1du)
        {
            is_b64 = (in->op & 1u) != 0;
            bop = in->op & ~1u;
            do_model = true;
        }
        if (do_model)
        {
            bool a_ones, a_zeros, b_ones, b_zeros;
            bool new_ones = false, new_zeros = false;

            ana_src_get(in, in->src0, is_b64, &old, &a_ones, &a_zeros);
            ana_src_get(in, in->src1, is_b64, &old, &b_ones, &b_zeros);
            if (is_sel)
            {
                new_ones = a_ones && b_ones;
                new_zeros = a_zeros && b_zeros;
            }
            else switch (bop)
            {
            case 0x0eu: /* src0 & src1 */
                new_ones = a_ones && b_ones;
                new_zeros = a_zeros || b_zeros;
                break;
            case 0x10u: /* src0 | src1 */
                new_ones = a_ones || b_ones;
                new_zeros = a_zeros && b_zeros;
                break;
            case 0x12u: /* src0 ^ src1 */
                new_ones = (a_ones && b_zeros) || (a_zeros && b_ones);
                new_zeros = (a_ones && b_ones) || (a_zeros && b_zeros);
                break;
            case 0x14u: /* src0 & ~src1 */
                new_ones = a_ones && b_zeros;
                new_zeros = a_zeros || b_ones;
                break;
            case 0x16u: /* src0 | ~src1 */
                new_ones = a_ones || b_zeros;
                new_zeros = a_zeros && b_ones;
                break;
            case 0x18u: /* ~(src0 & src1) */
                new_ones = a_zeros || b_zeros;
                new_zeros = a_ones && b_ones;
                break;
            case 0x1au: /* ~(src0 | src1) */
                new_ones = a_zeros && b_zeros;
                new_zeros = a_ones || b_ones;
                break;
            case 0x1cu: /* ~(src0 ^ src1) */
                new_ones = (a_ones && b_ones) || (a_zeros && b_zeros);
                new_zeros = (a_ones && b_zeros) || (a_zeros && b_ones);
                break;
            default:
                break;
            }
            if (in->dst == GFX10_OP_EXEC_LO)
            {
                if (is_b64 || wave32)
                {
                    st->full = new_ones;
                    st->zero = new_zeros;
                }
                else
                {
                    st->full = old.full && new_ones;
                    st->zero = old.zero && new_zeros;
                }
                handled_exec = true;
            }
            else if (in->dst == GFX10_OP_EXEC_HI)
            {
                st->full = old.full && new_ones;
                st->zero = old.zero && new_zeros;
                handled_exec = true;
            }
            else
                ana_sgpr_set(st->ones, st->zeros, in->dst, is_b64, new_ones, new_zeros);
        }
    }

    if (inst_modifies_exec(in) && !handled_exec)
    {
        st->full = false;
        st->zero = false;
    }
}

static UINT32 ana_block_succs(const struct xs_gfx10_inst *insts, const UINT32 *bb_pcs,
        const UINT32 *bb_first, const UINT32 *bb_end, UINT32 num_bbs, UINT32 b,
        UINT32 succ[2], UINT32 *nsucc, UINT32 *term_idx_out)
{
    UINT32 i, i1 = bb_end[b];
    *nsucc = 0;
    for (i = bb_first[b]; i < i1; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];
        if (in->enc != GFX10_ENC_SOPP) continue;
        if (in->op == 0x01u || in->op == 0x1fu || in->op == 0x1bu || in->op == 0x1eu)
        {
            if (term_idx_out) *term_idx_out = i;
            return i;
        }
        if (in->op == 0x02u || (in->op >= 0x04u && in->op <= 0x09u))
        {
            INT32 tgt = in->has_abs_target ? (INT32)in->abs_target
                    : ((INT32)in->pc_dword + (INT32)in->size_dwords + (INT32)in->simm16);
            UINT32 lo = 0, hi = num_bbs;
            while (tgt >= 0 && lo < hi)
            {
                UINT32 mid = lo + (hi - lo) / 2u;
                if (bb_pcs[mid] == (UINT32)tgt) { succ[(*nsucc)++] = mid; break; }
                if (bb_pcs[mid] < (UINT32)tgt) lo = mid + 1u; else hi = mid;
            }
            if (in->op != 0x02u && b + 1u < num_bbs) succ[(*nsucc)++] = b + 1u;
            if (term_idx_out) *term_idx_out = i;
            return i;
        }
    }
    if (b + 1u < num_bbs) succ[(*nsucc)++] = b + 1u;
    if (term_idx_out) *term_idx_out = i1;
    return i1;
}

static bool s_mask_op_varying(const UINT64 s_var[2], bool cs_mask_mode, UINT16 op, bool wide)
{
    if (op < ANA_MAX_SGPRS)
    {
        if ((s_var[op >> 6] >> (op & 63u)) & 1ull) return true;
        if (wide && op + 1u < ANA_MAX_SGPRS && ((s_var[(op + 1u) >> 6] >> ((op + 1u) & 63u)) & 1ull)) return true;
        return false;
    }
    if (op == GFX10_OP_VCC_LO || op == GFX10_OP_VCC_HI || op == GFX10_OP_EXEC_LO || op == GFX10_OP_EXEC_HI)
        return !cs_mask_mode;
    if (op == GFX10_OP_M0 || op >= GFX10_OP_VGPR0) return true;
    return false;
}

static void s_mask_set_var(UINT64 s_var[2], UINT16 dst, bool wide, bool varying)
{
    if (dst >= ANA_MAX_SGPRS) return;
    if (varying) s_var[dst >> 6] |= (1ull << (dst & 63u));
    else         s_var[dst >> 6] &= ~(1ull << (dst & 63u));
    if (wide && dst + 1u < ANA_MAX_SGPRS)
    {
        UINT32 d1 = dst + 1u;
        if (varying) s_var[d1 >> 6] |= (1ull << (d1 & 63u));
        else         s_var[d1 >> 6] &= ~(1ull << (d1 & 63u));
    }
}

static bool inst_reaches_other_waves(const struct xs_gfx10_inst *in);

static bool inst_uses_view(const struct xs_gfx10_inst *in)
{
    if (in->enc == GFX10_ENC_MUBUF) return in->op != 0x71u && in->op != 0x72u; /* buffer_gl0_inv, buffer_gl1_inv */
    return in->enc == GFX10_ENC_MTBUF || in->enc == GFX10_ENC_MIMG || in->enc == GFX10_ENC_FLAT;
}

/* A 32-bit atomic other than a compare-swap. */
static bool inst_is_plain_atomic(const struct xs_gfx10_inst *in)
{
    if (in->enc == GFX10_ENC_MIMG) return in->op >= 0x0fu && in->op <= 0x1cu && in->op != 0x10u;
    return (in->enc == GFX10_ENC_MUBUF || in->enc == GFX10_ENC_FLAT)
            && in->op >= 0x30u && in->op <= 0x3du && in->op != 0x31u;
}

static bool inst_is_store_wait(const struct xs_gfx10_inst *in)
{
    return in->enc == GFX10_ENC_SOPK && in->op == 0x17u; /* s_waitcnt_vscnt */
}

static bool inst_is_barrier(const struct xs_gfx10_inst *in)
{
    return in->enc == GFX10_ENC_SOPP && in->op == 0x0au; /* s_barrier */
}

/* The guest's atomics and stores are in no order but where it waits for them: at s_waitcnt_vscnt, or at an s_barrier with
 * its waits. Mark those that have a write to a view on some way to them and a use of one on some way from them. A store
 * wait right before a barrier is left to the barrier. */
static void mark_view_orders(const struct xs_gfx10_inst *insts, const UINT32 *bb_pcs, const UINT32 *bb_first,
        const UINT32 *bb_end, UINT32 num_bbs, struct xs_analysis *out)
{
    bool *written = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 2u * num_bbs * sizeof(*written));
    bool *used = written ? written + num_bbs : NULL, changed = written != NULL;
    UINT32 succ[2], nsucc, b, i, j;

    /* WRITTEN: before the start of a block, USED: from its start on. */
    while (changed)
    {
        changed = false;
        for (b = 0; b < num_bbs; ++b)
        {
            bool writes = written[b], uses = used[b];

            ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);
            for (i = bb_first[b]; i < bb_end[b]; ++i)
            {
                if (!inst_uses_view(&insts[i])) continue;
                uses = true;
                if (inst_reaches_other_waves(&insts[i])) writes = true;
            }
            for (i = 0; i < nsucc; ++i)
            {
                if (writes && !written[succ[i]]) written[succ[i]] = changed = true;
                if (used[succ[i]]) uses = true;
            }
            if (uses && !used[b]) used[b] = changed = true;
        }
    }

    for (b = 0; b < num_bbs; ++b)
    {
        bool writes = !written || written[b];

        ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);
        for (i = bb_first[b]; i < bb_end[b]; ++i)
        {
            bool uses = !written;

            if (inst_uses_view(&insts[i]) && inst_reaches_other_waves(&insts[i])) writes = true;
            if (!writes || (!inst_is_store_wait(&insts[i]) && !inst_is_barrier(&insts[i]))) continue;
            for (j = i + 1; j < bb_end[b] && !uses; ++j) uses = inst_uses_view(&insts[j]);
            for (j = 0; j < nsucc && !uses; ++j) uses = used[succ[j]];
            if (!uses) continue;
            out->orders_views = out->uav_needs_coherent = true;
            if (inst_is_barrier(&insts[i])) continue;
            for (j = i + 1; j < bb_end[b] && (inst_is_store_wait(&insts[j]) || (insts[j].enc == GFX10_ENC_SOPP
                    && (insts[j].op == 0x00u || insts[j].op == 0x0cu))); ++j) {} /* s_nop, s_waitcnt */
            if (j == bb_end[b] || !inst_is_barrier(&insts[j])) out->inst_flags[i] |= XS_INST_ORDERS_VIEWS;
        }
    }
    HeapFree(GetProcessHeap(), 0, written);
}

bool xs_analyze_program(const struct xs_fssm_program *prog, const struct xs_gfx10_inst *insts,
        UINT32 num_insts, const UINT32 *bb_pcs, const UINT32 *bb_first, const UINT32 *bb_end,
        UINT32 num_bbs, bool cs_mask_mode, bool exec_init_partial, bool ever_modifies_exec,
        bool allow_uniform_desc, struct xs_analysis *out)
{
    struct xs_reg_live *bb_in = NULL, *bb_out = NULL, *bb_use = NULL, *bb_def = NULL;
    struct xs_reg_live *obs_in = NULL, *obs_out = NULL, *obs_kill = NULL, *obs_trig = NULL;
    UINT64 (*u_s_var)[2] = NULL;
    bool *u_scc_var = NULL, *u_cf_div = NULL, *u_reached = NULL;
    struct ana_exec_state *ex_in = NULL, *ex_out = NULL;
    bool *ex_reached = NULL;
    UINT32 b, i, iter;
    bool changed, guest_order;

    memset(out, 0, sizeof(*out));
    if (!num_insts || !num_bbs) return true;

    out->inst_flags = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_insts * sizeof(UINT8));
    out->bb_live_out = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(struct xs_reg_live));
    bb_in = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(struct xs_reg_live));
    bb_use = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(struct xs_reg_live));
    bb_def = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(struct xs_reg_live));
    obs_in = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 4u * num_bbs * sizeof(struct xs_reg_live));
    if (obs_in)
    {
        obs_out = obs_in + num_bbs;
        obs_kill = obs_out + num_bbs;
        obs_trig = obs_kill + num_bbs;
    }
    u_s_var = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(*u_s_var));
    u_scc_var = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(bool));
    u_cf_div = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(bool));
    u_reached = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(bool));
    ex_in = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(*ex_in));
    ex_out = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(*ex_out));
    ex_reached = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, num_bbs * sizeof(bool));

    if (!out->inst_flags || !out->bb_live_out || !bb_in || !bb_use || !bb_def || !obs_in
            || !u_s_var || !u_scc_var || !u_cf_div || !u_reached || !ex_in || !ex_out || !ex_reached)
    {
        xs_analysis_free(out);
        HeapFree(GetProcessHeap(), 0, bb_in);
        HeapFree(GetProcessHeap(), 0, bb_use);
        HeapFree(GetProcessHeap(), 0, bb_def);
        HeapFree(GetProcessHeap(), 0, obs_in);
        HeapFree(GetProcessHeap(), 0, u_s_var);
        HeapFree(GetProcessHeap(), 0, u_scc_var);
        HeapFree(GetProcessHeap(), 0, u_cf_div);
        HeapFree(GetProcessHeap(), 0, u_reached);
        HeapFree(GetProcessHeap(), 0, ex_in);
        HeapFree(GetProcessHeap(), 0, ex_out);
        HeapFree(GetProcessHeap(), 0, ex_reached);
        return false;
    }

    bb_out = out->bb_live_out;
    out->num_insts = num_insts;
    out->num_bbs = num_bbs;

    /* ---- Pass A: Forward path-sensitive EXEC all-active analysis ----
     * Tracks an all-ones/all-zeros lattice for SGPRs together with the EXEC mask.
     * Starting at entry (all-active unless exec_init_partial), this proves instructions
     * where EXEC is guaranteed all-active across masks saved/restored through SGPR
     * pairs and bitwise mask operations, not just literal s_mov exec, -1. */
    ex_reached[0] = true;
    ex_in[0].full = !exec_init_partial;
    ex_in[0].zero = false;
    if (!ever_modifies_exec && !exec_init_partial)
    {
        for (i = 0; i < num_insts; ++i)
            out->inst_flags[i] |= XS_INST_EXEC_ALL;
    }
    else
    {
        bool converged = false;
        for (iter = 0; iter < 512u; ++iter)
        {
            changed = false;
            for (b = 0; b < num_bbs; ++b)
            {
                UINT32 succ[2], nsucc, term_idx;
                struct ana_exec_state st;
                if (!ex_reached[b]) continue;
                st = ex_in[b];
                term_idx = ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);
                for (i = bb_first[b]; i < term_idx; ++i)
                    ana_exec_step(&insts[i], prog->wave32, cs_mask_mode, &st);
                ex_out[b] = st;
                for (i = 0; i < nsucc; ++i)
                {
                    UINT32 s = succ[i];
                    if (!ex_reached[s])
                    {
                        ex_reached[s] = true;
                        ex_in[s] = st;
                        changed = true;
                    }
                    else
                    {
                        struct ana_exec_state *dst = &ex_in[s];
                        bool nfull = dst->full && st.full;
                        bool nzero = dst->zero && st.zero;
                        UINT64 n0 = dst->ones[0] & st.ones[0];
                        UINT64 n1 = dst->ones[1] & st.ones[1];
                        UINT64 z0 = dst->zeros[0] & st.zeros[0];
                        UINT64 z1 = dst->zeros[1] & st.zeros[1];
                        if (nfull != dst->full || nzero != dst->zero || n0 != dst->ones[0]
                                || n1 != dst->ones[1] || z0 != dst->zeros[0] || z1 != dst->zeros[1])
                        {
                            dst->full = nfull;
                            dst->zero = nzero;
                            dst->ones[0] = n0;
                            dst->ones[1] = n1;
                            dst->zeros[0] = z0;
                            dst->zeros[1] = z1;
                            changed = true;
                        }
                    }
                }
            }
            if (!changed)
            {
                converged = true;
                break;
            }
        }
        /* Record per-instruction XS_INST_EXEC_ALL (only if fixpoint converged) */
        if (converged)
        {
            for (b = 0; b < num_bbs; ++b)
            {
                UINT32 succ[2], nsucc, term_idx;
                struct ana_exec_state st;
                if (!ex_reached[b]) continue;
                st = ex_in[b];
                term_idx = ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);
                for (i = bb_first[b]; i < term_idx; ++i)
                {
                    if (st.full) out->inst_flags[i] |= XS_INST_EXEC_ALL;
                    ana_exec_step(&insts[i], prog->wave32, cs_mask_mode, &st);
                }
            }
        }
    }

    /* ---- Pass B: Exact Backward Register Liveness ---- */
    for (b = 0; b < num_bbs; ++b)
    {
        UINT32 succ[2], nsucc, term_idx;
        struct xs_reg_live bu, bd;
        memset(&bu, 0, sizeof(bu));
        memset(&bd, 0, sizeof(bd));
        term_idx = ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);
        for (i = bb_first[b]; i < bb_end[b]; ++i)
        {
            struct xs_reg_live iu, id;
            bool wscc, wvcc, wvgpr;
            UINT16 csdst;
            UINT32 vdst;
            if (i > term_idx) break;
            inst_use_def(&insts[i], prog->wave32, cs_mask_mode, !!(out->inst_flags[i] & XS_INST_EXEC_ALL),
                    &iu, &id, &wscc, &wvcc, &csdst, &wvgpr, &vdst);
            /* bu |= (iu & ~bd) */
            bu.s[0] |= iu.s[0] & ~bd.s[0];
            bu.s[1] |= iu.s[1] & ~bd.s[1];
            bu.v[0] |= iu.v[0] & ~bd.v[0];
            bu.v[1] |= iu.v[1] & ~bd.v[1];
            bu.v[2] |= iu.v[2] & ~bd.v[2];
            bu.v[3] |= iu.v[3] & ~bd.v[3];
            bu.spec |= iu.spec & ~bd.spec;
            mask_or(&bd, &id);
            if (i == term_idx) break;
        }
        bb_use[b] = bu;
        bb_def[b] = bd;
    }

    for (iter = 0; iter < 512u; ++iter)
    {
        changed = false;
        for (b = num_bbs; b-- > 0;)
        {
            UINT32 succ[2], nsucc;
            struct xs_reg_live new_out, new_in;
            memset(&new_out, 0, sizeof(new_out));
            ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);
            for (i = 0; i < nsucc; ++i)
                mask_or(&new_out, &bb_in[succ[i]]);
            new_in = bb_use[b];
            new_in.s[0] |= new_out.s[0] & ~bb_def[b].s[0];
            new_in.s[1] |= new_out.s[1] & ~bb_def[b].s[1];
            new_in.v[0] |= new_out.v[0] & ~bb_def[b].v[0];
            new_in.v[1] |= new_out.v[1] & ~bb_def[b].v[1];
            new_in.v[2] |= new_out.v[2] & ~bb_def[b].v[2];
            new_in.v[3] |= new_out.v[3] & ~bb_def[b].v[3];
            new_in.spec |= new_out.spec & ~bb_def[b].spec;
            if (!mask_eq(&new_out, &bb_out[b]) || !mask_eq(&new_in, &bb_in[b]))
            {
                bb_out[b] = new_out;
                bb_in[b] = new_in;
                changed = true;
            }
        }
        if (!changed) break;
    }
    if (changed)
    {
        /* Fixpoint did not converge: fall back conservatively to all-live. */
        for (b = 0; b < num_bbs; ++b)
        {
            mask_set_all(&bb_out[b]);
            mask_set_all(&bb_in[b]);
        }
    }

    /* Backward CFG dataflow for the VGPRs whose pre-write inactive-lane values can
     * actually be observed later. Per block, obs_before = (obs_after & ~K) | T,
     * where a bit is triggered only by a later EXEC modification (register live
     * after it) or a cross-lane read, and killed by an all-lanes-active overwrite.
     * Mere liveness or a same-lane read under unchanged EXEC does not observe
     * inactive-lane values. */
    for (b = 0; b < num_bbs; ++b)
    {
        struct xs_reg_live live = bb_out[b];
        UINT64 k[4], t[4], live_after_v[4], trig[4];
        UINT32 succ[2], nsucc, term_idx, end_i, j;

        term_idx = ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);
        end_i = (term_idx < bb_end[b]) ? (term_idx + 1u) : bb_end[b];
        memset(k, 0, sizeof(k));
        memset(t, 0, sizeof(t));
        for (i = end_i; i-- > bb_first[b];)
        {
            const struct xs_gfx10_inst *in = &insts[i];
            struct xs_reg_live iu, id;
            bool wscc, wvcc, wvgpr;
            UINT16 csdst;
            UINT32 vdst;
            UINT8 fl = out->inst_flags[i];

            inst_use_def(in, prog->wave32, cs_mask_mode, !!(fl & XS_INST_EXEC_ALL),
                    &iu, &id, &wscc, &wvcc, &csdst, &wvgpr, &vdst);
            for (j = 0; j < 4u; ++j)
            {
                live_after_v[j] = live.v[j];
                trig[j] = 0;
            }
            if (inst_exec_may_widen(in))
                for (j = 0; j < 4u; ++j) trig[j] |= live_after_v[j];
            if (inst_is_cross_lane(in))
                for (j = 0; j < 4u; ++j) trig[j] |= iu.v[j];
            for (j = 0; j < 4u; ++j)
            {
                UINT64 kill = (fl & XS_INST_EXEC_ALL) ? id.v[j] : 0;
                k[j] |= kill;
                t[j] = (t[j] & ~kill) | trig[j];
            }
            live.s[0] = (live.s[0] & ~id.s[0]) | iu.s[0];
            live.s[1] = (live.s[1] & ~id.s[1]) | iu.s[1];
            live.v[0] = (live.v[0] & ~id.v[0]) | iu.v[0];
            live.v[1] = (live.v[1] & ~id.v[1]) | iu.v[1];
            live.v[2] = (live.v[2] & ~id.v[2]) | iu.v[2];
            live.v[3] = (live.v[3] & ~id.v[3]) | iu.v[3];
            live.spec = (live.spec & ~id.spec) | iu.spec;
        }
        for (j = 0; j < 4u; ++j)
        {
            obs_kill[b].v[j] = k[j];
            obs_trig[b].v[j] = t[j];
        }
    }
    for (iter = 0; iter < 512u; ++iter)
    {
        changed = false;
        for (b = num_bbs; b-- > 0;)
        {
            UINT32 succ[2], nsucc, j;
            UINT64 new_out[4], new_in[4];
            memset(new_out, 0, sizeof(new_out));
            ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);
            for (i = 0; i < nsucc; ++i)
                for (j = 0; j < 4u; ++j) new_out[j] |= obs_in[succ[i]].v[j];
            for (j = 0; j < 4u; ++j)
                new_in[j] = (new_out[j] & ~obs_kill[b].v[j]) | obs_trig[b].v[j];
            for (j = 0; j < 4u; ++j)
            {
                if (obs_out[b].v[j] != new_out[j] || obs_in[b].v[j] != new_in[j])
                {
                    obs_out[b].v[j] = new_out[j];
                    obs_in[b].v[j] = new_in[j];
                    changed = true;
                }
            }
        }
        if (!changed) break;
    }
    if (changed)
    {
        for (b = 0; b < num_bbs; ++b)
        {
            mask_set_all(&obs_out[b]);
            mask_set_all(&obs_in[b]);
        }
    }

    /* Per-instruction backward walk within each block to compute XS_LIVE_SCC, XS_LIVE_VCC,
     * XS_LIVE_DST, and exact XS_LIVE_OLD_DST (whether inactive lanes can observe old VGPR). */
    for (b = 0; b < num_bbs; ++b)
    {
        UINT32 succ[2], nsucc, term_idx, end_i;
        struct xs_reg_live live = bb_out[b];
        UINT64 obs_v[4];
        memcpy(obs_v, obs_out[b].v, sizeof(obs_v));
        term_idx = ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);
        end_i = (term_idx < bb_end[b]) ? (term_idx + 1u) : bb_end[b];

        for (i = end_i; i-- > bb_first[b];)
        {
            const struct xs_gfx10_inst *in = &insts[i];
            struct xs_reg_live iu, id;
            bool wscc, wvcc, wvgpr;
            UINT16 csdst;
            UINT32 vdst;
            UINT64 live_after_v[4];
            UINT8 fl = out->inst_flags[i];

            inst_use_def(in, prog->wave32, cs_mask_mode, !!(fl & XS_INST_EXEC_ALL),
                    &iu, &id, &wscc, &wvcc, &csdst, &wvgpr, &vdst);

            if (wscc && (live.spec & SPEC_SCC)) fl |= XS_LIVE_SCC;
            if (wvcc && mask_test_sdst(&live, csdst, !prog->wave32)) fl |= XS_LIVE_VCC;
            if (wvgpr)
            {
                if (mask_get_v(&live, vdst)) fl |= XS_LIVE_DST;
                if (!(fl & XS_INST_EXEC_ALL) && ((obs_v[vdst >> 6] >> (vdst & 63u)) & 1ull))
                    fl |= XS_LIVE_OLD_DST;
            }
            else
            {
                UINT64 dm[4];
                UINT32 k;
                bool known = inst_vgpr_dest_mask(in, dm);

                fl |= XS_LIVE_DST;
                if (!known)
                    fl |= XS_LIVE_OLD_DST;
                else if (!(fl & XS_INST_EXEC_ALL))
                {
                    for (k = 0; k < 4u; ++k)
                        if (dm[k] & obs_v[k])
                        {
                            fl |= XS_LIVE_OLD_DST;
                            break;
                        }
                }
            }
            out->inst_flags[i] = fl;

            live_after_v[0] = live.v[0];
            live_after_v[1] = live.v[1];
            live_after_v[2] = live.v[2];
            live_after_v[3] = live.v[3];
            /* Update live = (live & ~id) | iu */
            live.s[0] = (live.s[0] & ~id.s[0]) | iu.s[0];
            live.s[1] = (live.s[1] & ~id.s[1]) | iu.s[1];
            live.v[0] = (live.v[0] & ~id.v[0]) | iu.v[0];
            live.v[1] = (live.v[1] & ~id.v[1]) | iu.v[1];
            live.v[2] = (live.v[2] & ~id.v[2]) | iu.v[2];
            live.v[3] = (live.v[3] & ~id.v[3]) | iu.v[3];
            live.spec = (live.spec & ~id.spec) | iu.spec;

            /* Update obs_v for inactive-lane observation safety:
             * - If EXEC changes here, any currently live VGPR may be observed by newly-active lanes.
             * - If this instruction is cross-lane, any VGPR it reads is observable.
             * - If all lanes are active and unconditionally overwrite vdst, clear obs_v[vdst]. */
            if (fl & XS_INST_EXEC_ALL)
            {
                obs_v[0] &= ~id.v[0];
                obs_v[1] &= ~id.v[1];
                obs_v[2] &= ~id.v[2];
                obs_v[3] &= ~id.v[3];
            }
            if (inst_exec_may_widen(in))
            {
                obs_v[0] |= live_after_v[0];
                obs_v[1] |= live_after_v[1];
                obs_v[2] |= live_after_v[2];
                obs_v[3] |= live_after_v[3];
            }
            if (inst_is_cross_lane(in))
            {
                obs_v[0] |= iu.v[0];
                obs_v[1] |= iu.v[1];
                obs_v[2] |= iu.v[2];
                obs_v[3] |= iu.v[3];
            }
        }
    }

    /* ---- Pass C: Forward Wave-Uniformity Analysis (XS_SPV_ANA_UNIFORM, default ON, kill-switch =0) ----
     * v_readfirstlane_b32 marks its scalar dst non-uniform so waterfall loops keep NonUniform. */
    if (allow_uniform_desc && xs_spv_feature_on("XS_SPV_ANA_UNIFORM"))
    {
        u_reached[0] = true;
        for (iter = 0; iter < 256u; ++iter)
        {
            changed = false;
            for (b = 0; b < num_bbs; ++b)
            {
                UINT64 sv[2];
                bool scc_v, cf_div, br_div = false;
                UINT32 succ[2], nsucc, term_idx, k;

                if (!u_reached[b]) continue;
                sv[0] = u_s_var[b][0];
                sv[1] = u_s_var[b][1];
                scc_v = u_scc_var[b];
                cf_div = u_cf_div[b];
                term_idx = ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);

                for (i = bb_first[b]; i < term_idx; ++i)
                {
                    const struct xs_gfx10_inst *in = &insts[i];
                    switch (in->enc)
                    {
                    case GFX10_ENC_SOP1:
                    {
                        bool wide = (in->op == 0x04u || in->op == 0x06u || in->op == 0x08u || in->op == 0x0au
                                || in->op == 0x0cu || in->op == 0x10u || in->op == 0x14u || in->op == 0x16u
                                || in->op == 0x1cu || in->op == 0x1eu || in->op == 0x1fu
                                || (in->op >= 0x24u && in->op <= 0x2bu)
                                || (in->op >= 0x37u && in->op <= 0x3au));
                        bool v;
                        if (in->op == 0x1fu) v = cf_div; /* s_getpc_b64 */
                        else if (in->op == 0x20u || in->op == 0x21u || in->op == 0x2eu || in->op == 0x2fu
                                || in->op == 0x30u || in->op == 0x31u || in->op == 0x49u)
                        {
                            sv[0] = ~0ull; sv[1] = ~0ull; scc_v = true; cf_div = true; break;
                        }
                        else
                        {
                            v = cf_div || s_mask_op_varying(sv, cs_mask_mode, in->src0, wide);
                            if (in->op == 0x05u || in->op == 0x06u
                                    || (in->op >= 0x1bu && in->op <= 0x1eu)) /* cmov / bitset0/1 RMW dst */
                                v = v || scc_v || s_mask_op_varying(sv, cs_mask_mode, in->dst, wide);
                            if ((in->op >= 0x24u && in->op <= 0x2bu) || (in->op >= 0x37u && in->op <= 0x3au)
                                    || (in->op >= 0x3cu && in->op <= 0x47u))
                                v = v || !cs_mask_mode;
                        }
                        s_mask_set_var(sv, in->dst, wide || in->op == 0x3bu, v);
                        if (in->op == 0x07u || in->op == 0x08u || (in->op >= 0x24u && in->op <= 0x2bu)
                                || (in->op >= 0x37u && in->op <= 0x3au) || (in->op >= 0x3cu && in->op <= 0x47u))
                            scc_v = cs_mask_mode ? v : cf_div; /* uses set_scc_any_nz / subgroup vote when !cs_mask_mode */
                        else if (in->op == 0x09u || in->op == 0x0au || in->op == 0x0fu || in->op == 0x10u)
                            scc_v = v;
                        break;
                    }
                    case GFX10_ENC_SOP2:
                    {
                        bool wide = (in->op == 0x0bu || (in->op >= 0x0fu && in->op <= 0x1du && (in->op & 1u))
                                || in->op == 0x1fu || in->op == 0x21u || in->op == 0x23u || in->op == 0x25u);
                        bool v = cf_div || s_mask_op_varying(sv, cs_mask_mode, in->src0, wide)
                                || s_mask_op_varying(sv, cs_mask_mode, in->src1, wide);
                        if (in->op == 0x04u || in->op == 0x05u || in->op == 0x0au || in->op == 0x0bu)
                            v = v || scc_v;
                        s_mask_set_var(sv, in->dst, wide, v);
                        if (in->op >= 0x0eu && in->op <= 0x1du)
                            scc_v = cs_mask_mode ? v : cf_div; /* !cs_mask_mode uses set_scc_any_nz */
                        else if (in->op <= 0x09u || (in->op >= 0x1eu && in->op <= 0x23u)
                                || in->op == 0x27u || in->op == 0x28u || in->op == 0x2cu)
                            scc_v = v;
                        break;
                    }
                    case GFX10_ENC_SOPK:
                        if (in->op == 0x00u) s_mask_set_var(sv, in->dst, false, cf_div);
                        else if (in->op == 0x02u)
                            s_mask_set_var(sv, in->dst, false, cf_div || scc_v || s_mask_op_varying(sv, cs_mask_mode, in->dst, false));
                        else if (in->op >= 0x03u && in->op <= 0x0eu)
                            scc_v = cf_div || s_mask_op_varying(sv, cs_mask_mode, in->dst, false);
                        else if (in->op == 0x0fu || in->op == 0x10u)
                        {
                            bool v = cf_div || s_mask_op_varying(sv, cs_mask_mode, in->dst, false);
                            s_mask_set_var(sv, in->dst, false, v);
                            if (in->op == 0x0fu) scc_v = v;
                        }
                        else if (in->op == 0x12u) s_mask_set_var(sv, in->dst, false, true);
                        else if (in->op == 0x16u) { sv[0] = ~0ull; sv[1] = ~0ull; scc_v = true; cf_div = true; }
                        break;
                    case GFX10_ENC_SOPC:
                    {
                        bool wide = (in->op == 0x0eu || in->op == 0x0fu || in->op == 0x12u || in->op == 0x13u);
                        bool v = cf_div || s_mask_op_varying(sv, cs_mask_mode, in->src0, wide)
                                || s_mask_op_varying(sv, cs_mask_mode, in->src1, wide);
                        if (!cs_mask_mode && (in->op == 0x00u || in->op == 0x01u || in->op == 0x06u
                                || in->op == 0x07u || in->op == 0x12u || in->op == 0x13u))
                            scc_v = cf_div; /* uses set_scc_all_bool / set_scc_any_bool subgroup vote */
                        else
                            scc_v = v;
                        break;
                    }
                    case GFX10_ENC_SMEM:
                    {
                        UINT32 n = 16u;
                        bool v = cf_div || (in->soffset != GFX10_OP_NULL
                                && s_mask_op_varying(sv, cs_mask_mode, in->soffset, false));
                        for (k = 0; k < 4u; ++k)
                            if (s_mask_op_varying(sv, cs_mask_mode, in->sbase + k, false)) v = true;
                        if (in->op <= 0x04u) n = 1u << in->op;
                        else if (in->op >= 0x08u && in->op <= 0x0cu) n = 1u << (in->op - 0x08u);
                        for (k = 0; k < n; ++k) s_mask_set_var(sv, in->dst + k, false, v);
                        break;
                    }
                    case GFX10_ENC_VOPC:
                        /* In cs_mask_mode, VOPC writes subgroup ballot (uniform under uniform CF);
                         * in !cs_mask_mode, wr_lane_flag writes per-lane bool/mask into SGPR (varying!). */
                        s_mask_set_var(sv, in->dst, !prog->wave32, cf_div || !cs_mask_mode);
                        break;
                    case GFX10_ENC_VOP1:
                        if (in->op == 0x02u) /* v_readfirstlane_b32: uniform under full-wave uniform CF, varying under partial EXEC / waterfall */
                            s_mask_set_var(sv, in->dst - GFX10_OP_VGPR0, false,
                                    cf_div || !(out->inst_flags[i] & XS_INST_EXEC_ALL));
                        break;
                    case GFX10_ENC_VOP3:
                        if (in->op < 0x100u)
                            s_mask_set_var(sv, in->dst, !prog->wave32, cf_div || !cs_mask_mode);
                        else if (in->op == 0x182u) /* v_readfirstlane_b32: uniform under full-wave uniform CF, varying under partial EXEC / waterfall */
                            s_mask_set_var(sv, in->dst >= GFX10_OP_VGPR0 ? in->dst - GFX10_OP_VGPR0 : in->dst, false,
                                    cf_div || !(out->inst_flags[i] & XS_INST_EXEC_ALL));
                        else if (in->op == 0x360u) /* v_readlane_b32: may restore spilled per-lane desc_idx_var without broadcast */
                            s_mask_set_var(sv, in->dst, false, true);
                        else if (in->op == 0x128u || in->op == 0x129u || in->op == 0x12au || in->op == 0x30fu
                                || in->op == 0x310u || in->op == 0x319u || in->op == 0x16du || in->op == 0x16eu
                                || in->op == 0x176u || in->op == 0x177u)
                            s_mask_set_var(sv, in->sdst, !prog->wave32, cf_div || !cs_mask_mode);
                        break;
                    default:
                        break;
                    }
                }

                /* Branch uniformity at terminator */
                if (term_idx < bb_end[b] && insts[term_idx].enc == GFX10_ENC_SOPP)
                {
                    UINT16 bop = insts[term_idx].op;
                    if (bop == 0x04u || bop == 0x05u) /* s_cbranch_scc0/1 */
                        br_div = cf_div || scc_v;
                    else if (cs_mask_mode && (bop == 0x06u || bop == 0x07u || bop == 0x08u || bop == 0x09u))
                        br_div = cf_div; /* cs_mask_mode vcc/exec are subgroup ballots: uniform under uniform CF */
                    else
                        br_div = cf_div; /* !cs_mask_mode uses subgroup votes/ballots */
                }
                else br_div = cf_div;

                for (k = 0; k < nsucc; ++k)
                {
                    UINT32 s = succ[k];
                    bool next_div = br_div;
                    if (!u_reached[s])
                    {
                        u_reached[s] = true;
                        u_s_var[s][0] = sv[0];
                        u_s_var[s][1] = sv[1];
                        u_scc_var[s] = scc_v;
                        u_cf_div[s] = next_div;
                        changed = true;
                    }
                    else
                    {
                        UINT64 n0 = u_s_var[s][0] | sv[0], n1 = u_s_var[s][1] | sv[1];
                        bool ns = u_scc_var[s] || scc_v, nd = u_cf_div[s] || next_div;
                        if (n0 != u_s_var[s][0] || n1 != u_s_var[s][1] || ns != u_scc_var[s] || nd != u_cf_div[s])
                        {
                            u_s_var[s][0] = n0; u_s_var[s][1] = n1;
                            u_scc_var[s] = ns; u_cf_div[s] = nd;
                            changed = true;
                        }
                    }
                }
            }
            if (!changed) break;
        }

        /* Mark XS_INST_SBASE_UNIFORM and XS_INST_SSAMP_UNIFORM per memory instruction (only if converged) */
        if (!changed)
        for (b = 0; b < num_bbs; ++b)
        {
            UINT64 sv[2];
            bool scc_v, cf_div;
            UINT32 succ[2], nsucc, term_idx, k;

            if (!u_reached[b]) continue;
            sv[0] = u_s_var[b][0];
            sv[1] = u_s_var[b][1];
            scc_v = u_scc_var[b];
            cf_div = u_cf_div[b];
            term_idx = ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, succ, &nsucc, NULL);

            for (i = bb_first[b]; i < term_idx; ++i)
            {
                const struct xs_gfx10_inst *in = &insts[i];
                /* An SGPR proved uniform (never written inside a divergent region or loop)
                 * holds the same value across all active lanes even when read under cf_div. */
                if (in->enc == GFX10_ENC_SMEM || in->enc == GFX10_ENC_MUBUF
                        || in->enc == GFX10_ENC_MTBUF || in->enc == GFX10_ENC_MIMG)
                {
                    bool sb_var = false;
                    UINT32 sb_cnt = (in->enc == GFX10_ENC_MIMG) ? 8u : 4u;
                    for (k = 0; k < sb_cnt && in->sbase + k < ANA_MAX_SGPRS; ++k)
                        if (s_mask_op_varying(sv, cs_mask_mode, in->sbase + k, false)) { sb_var = true; break; }
                    if (!sb_var) out->inst_flags[i] |= XS_INST_SBASE_UNIFORM;
                    if (in->enc == GFX10_ENC_MIMG)
                    {
                        bool ss_var = false;
                        for (k = 0; k < 4u && in->ssamp + k < ANA_MAX_SGPRS; ++k)
                            if (s_mask_op_varying(sv, cs_mask_mode, in->ssamp + k, false)) { ss_var = true; break; }
                        if (!ss_var) out->inst_flags[i] |= XS_INST_SSAMP_UNIFORM;
                    }
                }

                /* Advance sv/scc_v across instruction i (same transfer as above) */
                switch (in->enc)
                {
                case GFX10_ENC_SOP1:
                {
                    bool wide = (in->op == 0x04u || in->op == 0x06u || in->op == 0x08u || in->op == 0x0au
                            || in->op == 0x0cu || in->op == 0x10u || in->op == 0x14u || in->op == 0x16u
                            || in->op == 0x1cu || in->op == 0x1eu || in->op == 0x1fu
                            || (in->op >= 0x24u && in->op <= 0x2bu)
                            || (in->op >= 0x37u && in->op <= 0x3au));
                    bool v;
                    if (in->op == 0x1fu) v = cf_div;
                    else if (in->op == 0x2eu || in->op == 0x2fu || in->op == 0x30u || in->op == 0x31u || in->op == 0x49u)
                    { sv[0] = ~0ull; sv[1] = ~0ull; scc_v = true; break; }
                    else
                    {
                        v = cf_div || s_mask_op_varying(sv, cs_mask_mode, in->src0, wide);
                        if (in->op == 0x05u || in->op == 0x06u
                                || (in->op >= 0x1bu && in->op <= 0x1eu)) /* cmov / bitset0/1 RMW dst */
                            v = v || scc_v || s_mask_op_varying(sv, cs_mask_mode, in->dst, wide);
                        if ((in->op >= 0x24u && in->op <= 0x2bu) || (in->op >= 0x37u && in->op <= 0x3au)
                                || (in->op >= 0x3cu && in->op <= 0x47u))
                            v = v || !cs_mask_mode;
                    }
                    s_mask_set_var(sv, in->dst, wide || in->op == 0x3bu, v);
                    if (in->op == 0x07u || in->op == 0x08u || (in->op >= 0x24u && in->op <= 0x2bu)
                            || (in->op >= 0x37u && in->op <= 0x3au) || (in->op >= 0x3cu && in->op <= 0x47u))
                        scc_v = cs_mask_mode ? v : cf_div;
                    else if (in->op == 0x09u || in->op == 0x0au || in->op == 0x0fu || in->op == 0x10u)
                        scc_v = v;
                    break;
                }
                case GFX10_ENC_SOP2:
                {
                    bool wide = (in->op == 0x0bu || (in->op >= 0x0fu && in->op <= 0x1du && (in->op & 1u))
                            || in->op == 0x1fu || in->op == 0x21u || in->op == 0x23u || in->op == 0x25u);
                    bool v = cf_div || s_mask_op_varying(sv, cs_mask_mode, in->src0, wide)
                            || s_mask_op_varying(sv, cs_mask_mode, in->src1, wide);
                    if (in->op == 0x04u || in->op == 0x05u || in->op == 0x0au || in->op == 0x0bu)
                        v = v || scc_v;
                    s_mask_set_var(sv, in->dst, wide, v);
                    if (in->op >= 0x0eu && in->op <= 0x1du) scc_v = cs_mask_mode ? v : cf_div;
                    else if (in->op <= 0x09u || (in->op >= 0x1eu && in->op <= 0x23u)
                            || in->op == 0x27u || in->op == 0x28u || in->op == 0x2cu) scc_v = v;
                    break;
                }
                case GFX10_ENC_SOPK:
                    if (in->op == 0x00u) s_mask_set_var(sv, in->dst, false, cf_div);
                    else if (in->op == 0x02u)
                        s_mask_set_var(sv, in->dst, false, cf_div || scc_v || s_mask_op_varying(sv, cs_mask_mode, in->dst, false));
                    else if (in->op >= 0x03u && in->op <= 0x0eu)
                        scc_v = cf_div || s_mask_op_varying(sv, cs_mask_mode, in->dst, false);
                    else if (in->op == 0x0fu || in->op == 0x10u)
                    {
                        bool v = cf_div || s_mask_op_varying(sv, cs_mask_mode, in->dst, false);
                        s_mask_set_var(sv, in->dst, false, v);
                        if (in->op == 0x0fu) scc_v = v;
                    }
                    else if (in->op == 0x12u) s_mask_set_var(sv, in->dst, false, true);
                    break;
                case GFX10_ENC_SOPC:
                {
                    bool wide = (in->op == 0x0eu || in->op == 0x0fu || in->op == 0x12u || in->op == 0x13u);
                    bool v = cf_div || s_mask_op_varying(sv, cs_mask_mode, in->src0, wide)
                            || s_mask_op_varying(sv, cs_mask_mode, in->src1, wide);
                    if (!cs_mask_mode && (in->op == 0x00u || in->op == 0x01u || in->op == 0x06u
                            || in->op == 0x07u || in->op == 0x12u || in->op == 0x13u))
                        scc_v = cf_div;
                    else scc_v = v;
                    break;
                }
                case GFX10_ENC_SMEM:
                {
                    UINT32 n = 16u;
                    bool v = cf_div || (in->soffset != GFX10_OP_NULL
                            && s_mask_op_varying(sv, cs_mask_mode, in->soffset, false));
                    for (k = 0; k < 4u; ++k)
                        if (s_mask_op_varying(sv, cs_mask_mode, in->sbase + k, false)) v = true;
                    if (in->op <= 0x04u) n = 1u << in->op;
                    else if (in->op >= 0x08u && in->op <= 0x0cu) n = 1u << (in->op - 0x08u);
                    for (k = 0; k < n; ++k) s_mask_set_var(sv, in->dst + k, false, v);
                    break;
                }
                case GFX10_ENC_VOPC:
                    s_mask_set_var(sv, in->dst, !prog->wave32, cf_div || !cs_mask_mode);
                    break;
                case GFX10_ENC_VOP1:
                    if (in->op == 0x02u)
                        s_mask_set_var(sv, in->dst - GFX10_OP_VGPR0, false,
                                cf_div || !(out->inst_flags[i] & XS_INST_EXEC_ALL));
                    break;
                case GFX10_ENC_VOP3:
                    if (in->op < 0x100u)
                        s_mask_set_var(sv, in->dst, !prog->wave32, cf_div || !cs_mask_mode);
                    else if (in->op == 0x182u)
                        s_mask_set_var(sv, in->dst >= GFX10_OP_VGPR0 ? in->dst - GFX10_OP_VGPR0 : in->dst, false,
                                cf_div || !(out->inst_flags[i] & XS_INST_EXEC_ALL));
                    else if (in->op == 0x360u)
                        s_mask_set_var(sv, in->dst, false, true);
                    else if (in->op == 0x128u || in->op == 0x129u || in->op == 0x12au || in->op == 0x30fu
                            || in->op == 0x310u || in->op == 0x319u || in->op == 0x16du || in->op == 0x16eu
                            || in->op == 0x176u || in->op == 0x177u)
                        s_mask_set_var(sv, in->sdst, !prog->wave32, cf_div || !cs_mask_mode);
                    break;
                default:
                    break;
                }
            }
        }
    }

    /* Pass D: Classify !d16 MIMG image_load* instructions whose outputs are strictly consumed
     * by FP32/FP16 float arithmetic/compare ops (enables direct f32 OpImageFetch without slot_meta
     * or 3-way OpSwitch on SRVs). */
    for (i = 0; i < num_insts; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];
        UINT64 tracked[4] = {0, 0, 0, 0};
        UINT32 ncomp = 0, k, j, end_j;
        bool saw_float = false, unsafe = false;

        if (in->enc != GFX10_ENC_MIMG || in->d16 || !(in->op <= 0x05u || in->op == 0x80u))
            continue;
        for (k = 0; k < 4u; ++k)
            if (in->dmask & (1u << k)) ncomp++;
        if (!ncomp) continue;
        for (k = 0; k < ncomp && (UINT32)in->vdata + k < 256u; ++k)
        {
            UINT32 v = (UINT32)in->vdata + k;
            tracked[v >> 6] |= 1ull << (v & 63u);
        }
        end_j = i + 128u;
        if (end_j > num_insts) end_j = num_insts;
        for (j = i + 1u; j < end_j && !unsafe; ++j)
        {
            const struct xs_gfx10_inst *inj = &insts[j];
            struct xs_reg_live iu, id;
            bool wscc, wvcc, wvgpr;
            UINT16 csdst;
            UINT32 vdst;
            bool reads_tracked;

            if (!(tracked[0] | tracked[1] | tracked[2] | tracked[3])) break;
            if (inj->enc == GFX10_ENC_SOPP && (inj->op == 0x01u || inj->op == 0x02u || (inj->op >= 0x04u && inj->op <= 0x09u)) && inj->simm16 < 0)
            {
                /* Backward branch while tracked VGPR still live: stop conservatively. */
                if (!saw_float) unsafe = true;
                break;
            }
            inst_use_def(inj, prog->wave32, cs_mask_mode, true, &iu, &id, &wscc, &wvcc, &csdst, &wvgpr, &vdst);
            reads_tracked = ((iu.v[0] & tracked[0]) | (iu.v[1] & tracked[1])
                    | (iu.v[2] & tracked[2]) | (iu.v[3] & tracked[3])) != 0;
            if (reads_tracked)
            {
                bool is_flt = false, is_pass = false;
                UINT16 op = inj->op;
                if (inj->enc == GFX10_ENC_VOP2)
                {
                    if (op == 0x01u && !inj->sdwa_valid && !inj->abs_mask && !inj->neg_mask && !inj->omod && !inj->clamp)
                        is_pass = true;
                    else if (op == 0x03u || op == 0x04u || op == 0x05u || op == 0x07u || op == 0x08u
                            || op == 0x0fu || op == 0x10u || op == 0x2bu || op == 0x2cu || op == 0x2du || op == 0x2fu)
                        is_flt = true;
                }
                else if (inj->enc == GFX10_ENC_VOP1)
                {
                    if (op == 0x01u && !inj->sdwa_valid)
                    {
                        if (inj->abs_mask || inj->neg_mask || inj->omod || inj->clamp) is_flt = true;
                        else is_pass = true;
                    }
                    else if (op == 0x07u || op == 0x08u || op == 0x0au || op == 0x0cu || op == 0x0du
                            || (op >= 0x20u && op <= 0x25u) || op == 0x27u || op == 0x2au || op == 0x2bu
                            || op == 0x2eu || op == 0x33u || op == 0x35u || op == 0x36u)
                        is_flt = true;
                }
                else if (inj->enc == GFX10_ENC_VOPC)
                {
                    if (op <= 0x1fu || (op >= 0x40u && op <= 0x5fu))
                        is_flt = true;
                }
                else if (inj->enc == GFX10_ENC_VOP3)
                {
                    if (op < 0x100u)
                    {
                        if (op <= 0x1fu || (op >= 0x40u && op <= 0x5fu)) is_flt = true;
                    }
                    else if (op == 0x101u || op == 0x181u)
                    {
                        if (inj->abs_mask || inj->neg_mask || inj->omod || inj->clamp) is_flt = true;
                        else is_pass = true;
                    }
                    else if (op >= 0x100u && op <= 0x13fu)
                    {
                        UINT16 b2 = op - 0x100u;
                        if (b2 == 0x03u || b2 == 0x04u || b2 == 0x05u || b2 == 0x07u || b2 == 0x08u
                                || b2 == 0x0fu || b2 == 0x10u || b2 == 0x2bu || b2 == 0x2cu || b2 == 0x2du || b2 == 0x2fu)
                            is_flt = true;
                    }
                    else if (op >= 0x180u && op <= 0x1ffu)
                    {
                        UINT16 b1 = op - 0x180u;
                        if (b1 == 0x07u || b1 == 0x08u || b1 == 0x0au || b1 == 0x0cu || b1 == 0x0du
                                || (b1 >= 0x20u && b1 <= 0x25u) || b1 == 0x27u || b1 == 0x2au || b1 == 0x2bu
                                || b1 == 0x2eu || b1 == 0x33u || b1 == 0x35u || b1 == 0x36u)
                            is_flt = true;
                    }
                    else if (op == 0x140u || op == 0x141u || op == 0x14bu || op == 0x151u
                            || op == 0x154u || op == 0x157u || op == 0x34bu)
                        is_flt = true;
                }
                else if (inj->enc == GFX10_ENC_VOP3P)
                {
                    if (op == 0x20u || op == 0x21u || op == 0x22u)
                        is_flt = true;
                }

                if (is_flt)
                    saw_float = true;
                else if (is_pass && wvgpr && vdst < 256u)
                    tracked[vdst >> 6] |= 1ull << (vdst & 63u);
                else
                    unsafe = true;
            }
            if (!unsafe && !(reads_tracked && wvgpr && vdst < 256u && ((tracked[vdst >> 6] >> (vdst & 63u)) & 1ull)
                    && ((inj->enc == GFX10_ENC_VOP1 && inj->op == 0x01u)
                        || (inj->enc == GFX10_ENC_VOP2 && inj->op == 0x01u)
                        || (inj->enc == GFX10_ENC_VOP3 && (inj->op == 0x101u || inj->op == 0x181u)))))
            {
                tracked[0] &= ~id.v[0];
                tracked[1] &= ~id.v[1];
                tracked[2] &= ~id.v[2];
                tracked[3] &= ~id.v[3];
            }
        }
        if (saw_float && !unsafe)
            out->inst_flags[i] |= XS_INST_MIMG_FLOAT_ONLY;
    }

    /* Scan for atomics, sub-dword RMW stores, or explicit glc/slc/dlc or cache-invalidation ops:
     * only shaders with explicit cross-invocation UAV visibility requirements need Coherent on UAVs.
     * s_barrier alone synchronizes LDS workgroup traffic and must not force L1 bypass on all UAVs. */
    out->uav_needs_coherent = false;
    guest_order = xs_spv_feature_opt_in("XS_SPV_GUEST_ORDER");
    if (guest_order) mark_view_orders(insts, bb_pcs, bb_first, bb_end, num_bbs, out);
    for (i = 0; i < num_insts; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];
        /* It is coherent by itself and says nothing about the other accesses. Its glc bit asks for the old value. */
        if (guest_order && inst_is_plain_atomic(in)) continue;
        if ((in->enc == GFX10_ENC_MUBUF && (in->glc || ((in->raw[1] >> 22) & 1u)
                        || ((in->raw[0] >> 15) & 1u) /* dlc */
                        || in->op == 0x18u || in->op == 0x19u || in->op == 0x1au || in->op == 0x1bu
                        || in->op == 0x84u || in->op == 0x86u /* sub-dword / d16 RMW store */
                        || in->op == 0x71u || in->op == 0x72u /* buffer_gl0/gl1_inv */
                        || (in->op >= 0x30u && in->op <= 0x5bu)))
                || (in->enc == GFX10_ENC_MTBUF && (in->glc || ((in->raw[1] >> 22) & 1u)
                        || ((in->raw[0] >> 15) & 1u)))
                || (in->enc == GFX10_ENC_MIMG && (in->glc || ((in->raw[0] >> 25) & 1u)
                        || ((in->raw[0] >> 14) & 1u) /* dlc */
                        || (in->op >= 0x0fu && in->op <= 0x1bu))) /* image_atomic_swap..dec */
                || (in->enc == GFX10_ENC_FLAT && (in->glc || ((in->raw[0] >> 17) & 1u)
                        || ((in->raw[0] >> 12) & 1u) /* dlc */
                        || in->op >= 0x30u))
                || (in->enc == GFX10_ENC_SMEM && (in->glc || ((in->raw[0] >> 14) & 1u)
                        || in->op == 0x1fu || in->op == 0x20u))) /* s_gl1_inv / s_dcache_inv */
        {
            out->uav_needs_coherent = true;
            break;
        }
    }

    HeapFree(GetProcessHeap(), 0, bb_in);
    HeapFree(GetProcessHeap(), 0, bb_use);
    HeapFree(GetProcessHeap(), 0, bb_def);
    HeapFree(GetProcessHeap(), 0, obs_in);
    HeapFree(GetProcessHeap(), 0, u_s_var);
    HeapFree(GetProcessHeap(), 0, u_scc_var);
    HeapFree(GetProcessHeap(), 0, u_cf_div);
    HeapFree(GetProcessHeap(), 0, u_reached);
    HeapFree(GetProcessHeap(), 0, ex_in);
    HeapFree(GetProcessHeap(), 0, ex_out);
    HeapFree(GetProcessHeap(), 0, ex_reached);
    return true;
}

void xs_analysis_free(struct xs_analysis *a)
{
    if (!a) return;
    HeapFree(GetProcessHeap(), 0, a->inst_flags);
    HeapFree(GetProcessHeap(), 0, a->bb_live_out);
    memset(a, 0, sizeof(*a));
}

/* Memory another wave could see, or a message or transfer this file does not model. */
static bool inst_reaches_other_waves(const struct xs_gfx10_inst *in)
{
    switch (in->enc)
    {
    case GFX10_ENC_DS:
        /* DS_SWIZZLE_B32 reads a VGPR in the same quad or 32-lane row.
         * Neither mode touches LDS or changes the source lane's upper
         * bits. The destination still participates in the thread ID
         * clobber check below. Keep all other DS operations conservative. */
        return in->op != 0x35u;
    case GFX10_ENC_MUBUF:
        return !(in->op <= 0x03u || (in->op >= 0x08u && in->op <= 0x0fu) || (in->op >= 0x20u && in->op <= 0x25u)
                || (in->op >= 0x80u && in->op <= 0x83u));
    case GFX10_ENC_MTBUF:
        return !(in->op <= 0x03u || (in->op >= 0x08u && in->op <= 0x0bu));
    case GFX10_ENC_MIMG:
        return !(in->op <= 0x05u || in->op == 0x0eu || (in->op >= 0x20u && in->op <= 0x6fu)
                || in->op == 0x80u || (in->op >= 0xa2u && in->op <= 0xbbu));
    case GFX10_ENC_FLAT:
        return !((in->op >= 0x08u && in->op <= 0x0fu) || (in->op >= 0x20u && in->op <= 0x25u));
    case GFX10_ENC_SMEM:
        return !(in->op <= 0x04u || (in->op >= 0x08u && in->op <= 0x0cu));
    case GFX10_ENC_SOPP:
        return (in->op == 0x10u || in->op == 0x11u) && (in->simm16 & 0xfu) != 9u;
    case GFX10_ENC_SOP1:
        return in->op == 0x20u || in->op == 0x21u; /* s_setpc_b64, s_swappc_b64 */
    case GFX10_ENC_SOPK:
        return in->op == 0x16u || in->op == 0x1bu || in->op == 0x1cu; /* s_call_b64, s_subvector_loop_* */
    default:
        return false;
    }
}

/* Over-approximates the VGPRs an instruction writes. */
static bool inst_may_write_vgpr(const struct xs_gfx10_inst *in, UINT32 reg)
{
    UINT64 known[4];
    UINT32 base;

    if (xs_vop1_no_operands(in)) return false;
    switch (in->enc)
    {
    case GFX10_ENC_VOP1:
        if (in->op == 0x02u) return false; /* v_readfirstlane_b32 */
        if ((in->op >= 0x42u && in->op <= 0x48u) || in->op == 0x65u || in->op == 0x68u)
            return true; /* v_movrel*, v_swap_b32, v_swaprel_b32 */
        break;
    case GFX10_ENC_VOP2:
    case GFX10_ENC_VOP3P:
        break;
    case GFX10_ENC_VOP3:
        if (in->op < 0x100u || in->op == 0x182u || in->op == 0x360u) return false; /* compares, v_read*lane_b32 */
        if ((in->op >= 0x1c2u && in->op <= 0x1c8u) || in->op == 0x1e5u || in->op == 0x1e8u) return true;
        break;
    case GFX10_ENC_MUBUF:
    case GFX10_ENC_MTBUF:
    case GFX10_ENC_MIMG:
        /* The texture-fail dword follows the data registers. */
        if (inst_vgpr_dest_mask(in, known))
            return ((known[reg >> 6] >> (reg & 63u)) & 1u)
                    || (reg && ((known[(reg - 1u) >> 6] >> ((reg - 1u) & 63u)) & 1u));
        return true;
    case GFX10_ENC_FLAT:
    case GFX10_ENC_VINTRP:
    case GFX10_ENC_DS:
        return !inst_vgpr_dest_mask(in, known) || ((known[reg >> 6] >> (reg & 63u)) & 1u);
    case GFX10_ENC_SOP1:
    case GFX10_ENC_SOP2:
    case GFX10_ENC_SOPC:
    case GFX10_ENC_SOPK:
    case GFX10_ENC_SOPP:
    case GFX10_ENC_SMEM:
    case GFX10_ENC_VOPC:
    case GFX10_ENC_EXP:
    case GFX10_ENC_XBOX_NOP:
        return false;
    default:
        return true;
    }
    if (in->dst < GFX10_OP_VGPR0) return true;
    /* v_mqsad_u32_u8 has the widest VALU result. */
    base = in->dst - GFX10_OP_VGPR0;
    return reg >= base && reg < base + 4u;
}

/* Over-approximates the VGPRs an instruction writes: returns the first one and sets *written, 0 for none. Narrower
 * than inst_may_write_vgpr(), for registers next to the ones a program computes with. */
UINT32 xs_vgpr_write_range(const struct xs_gfx10_inst *in, UINT32 *written)
{
    UINT32 count = xs_vector_alu_wide(in) ? 2 : 1, base = in->dst;

    *written = 0;
    if (xs_vop1_no_operands(in)) return 0;
    switch (in->enc)
    {
    case GFX10_ENC_VOP1:
        if (in->op == 0x02u) return 0; /* v_readfirstlane_b32 */
        if ((in->op >= 0x42u && in->op <= 0x48u) || in->op == 0x65u || in->op == 0x68u)
            count = ANA_MAX_VGPRS; /* v_movrel*, v_swap_b32, v_swaprel_b32 */
        break;
    case GFX10_ENC_VOP2:
    case GFX10_ENC_VOP3P:
    case GFX10_ENC_VINTRP:
        break;
    case GFX10_ENC_VOP3:
        if (in->op < 0x100u || in->op == 0x182u || in->op == 0x360u) return 0; /* compares, v_read*lane_b32 */
        if ((in->op >= 0x1c2u && in->op <= 0x1c8u) || in->op == 0x1e5u || in->op == 0x1e8u) count = ANA_MAX_VGPRS;
        else if (in->op == 0x175u) count = 4; /* v_mqsad_u32_u8 */
        else if ((in->op >= 0x164u && in->op <= 0x168u) || in->op == 0x172u || in->op == 0x173u)
            count = 2; /* v_add_f64 to v_ldexp_f64, v_qsad_pk_u16_u8, v_mqsad_pk_u16_u8 */
        break;
    case GFX10_ENC_MUBUF:
    case GFX10_ENC_MTBUF:
    case GFX10_ENC_MIMG:
        base = GFX10_OP_VGPR0 + in->vdata;
        count = 5; /* Four components and the texture-fail dword. A store only names what it reads. */
        break;
    case GFX10_ENC_DS:
    case GFX10_ENC_FLAT:
        count = 5;
        break;
    case GFX10_ENC_SOP1:
    case GFX10_ENC_SOP2:
    case GFX10_ENC_SOPC:
    case GFX10_ENC_SOPK:
    case GFX10_ENC_SOPP:
    case GFX10_ENC_SMEM:
    case GFX10_ENC_VOPC:
    case GFX10_ENC_EXP:
    case GFX10_ENC_XBOX_NOP:
        return 0;
    default:
        count = ANA_MAX_VGPRS;
        break;
    }
    if (count == ANA_MAX_VGPRS || base < GFX10_OP_VGPR0)
    {
        *written = ANA_MAX_VGPRS;
        return 0;
    }
    *written = count;
    return base - GFX10_OP_VGPR0;
}

/* Over-approximates the SGPRs an instruction writes: returns the first one and sets *written, 0 for none. A register
 * from 106 up is no SGPR (VCC, M0, EXEC, null). wave32 tells how wide a lane mask is. */
UINT32 xs_sgpr_write_range(const struct xs_gfx10_inst *in, bool wave32, UINT32 *written)
{
    UINT32 base = in->dst, count = 2;

    *written = 0;
    switch (in->enc)
    {
    case GFX10_ENC_SOP1:
        if (in->op == 0x30u || in->op == 0x31u || in->op == 0x49u) /* s_movreld_*, s_movrelsd_2_b32 */
        {
            *written = ANA_MAX_SGPRS;
            return 0;
        }
        /* s_mov_b32 to s_brev_b32 alternate with their 64-bit forms; the counts and scans up to s_bitset0_b32
         * return one register for either source size. From 0x3c on come the saveexec forms with a 32-bit mask. */
        if ((in->op >= 0x03u && in->op <= 0x0bu && (in->op & 1u)) || (in->op >= 0x0du && in->op <= 0x1bu)
                || in->op == 0x1du || in->op == 0x2cu || in->op == 0x2eu || in->op == 0x34u
                || (in->op >= 0x3cu && in->op <= 0x47u)) /* also s_quadmask_b32, s_movrels_b32, s_abs_i32 */
            count = 1;
        break;
    case GFX10_ENC_SOP2:
        /* Arithmetic, min/max and s_cselect_b32, then the even half of the logic and shift pairs, then
         * s_mul_i32, the 32-bit field extracts, s_absdiff_i32 and the packed and high-half forms. */
        if (in->op <= 0x0au || (in->op >= 0x0eu && in->op <= 0x24u && !(in->op & 1u))
                || (in->op >= 0x26u && in->op <= 0x28u) || in->op == 0x2cu || (in->op >= 0x2eu && in->op <= 0x36u))
            count = 1;
        break;
    case GFX10_ENC_SOPK:
        if (in->op == 0x01u || (in->op >= 0x03u && in->op <= 0x0eu)) return 0; /* s_version, s_cmpk_* */
        /* s_movk_i32, s_cmovk_i32, s_addk_i32, s_mulk_i32 and s_getreg_b32 */
        if (in->op <= 0x10u || in->op == 0x12u) count = 1;
        break;
    case GFX10_ENC_SMEM:
        if (in->op <= 0x04u) count = 1u << in->op;
        else if (in->op >= 0x08u && in->op <= 0x0cu) count = 1u << (in->op - 0x08u);
        else if (in->op == 0x20u || in->op == 0x21u) return 0; /* s_dcache_inv, s_dcache_wb */
        else count = 16;
        break;
    case GFX10_ENC_VOP1:
        if (in->op != 0x02u) return 0;
        if (base >= GFX10_OP_VGPR0) base -= GFX10_OP_VGPR0;
        count = 1;
        break;
    case GFX10_ENC_VOP3:
        switch (in->op)
        {
        case 0x128u: case 0x129u: case 0x12au: case 0x16du: case 0x16eu: case 0x176u: case 0x177u:
        case 0x30fu: case 0x310u: case 0x319u: /* the forms with a carry or scale output */
            *written = wave32 ? 1 : 2;
            return in->sdst;
        }
        if (in->op >= 0x100u && in->op != 0x182u && in->op != 0x360u) return 0;
        if (base >= GFX10_OP_VGPR0) base -= GFX10_OP_VGPR0;
        if (in->op >= 0x100u || wave32) count = 1; /* a lane's value, or a 32-bit mask */
        break;
    case GFX10_ENC_VOPC:
        break;
    case GFX10_ENC_SOPC:
    case GFX10_ENC_SOPP:
    case GFX10_ENC_VOP2:
    case GFX10_ENC_VOP3P:
    case GFX10_ENC_VINTRP:
    case GFX10_ENC_MUBUF:
    case GFX10_ENC_MTBUF:
    case GFX10_ENC_MIMG:
    case GFX10_ENC_FLAT:
    case GFX10_ENC_DS:
    case GFX10_ENC_EXP:
    case GFX10_ENC_XBOX_NOP:
        return 0;
    default:
        *written = ANA_MAX_SGPRS;
        return 0;
    }
    *written = count;
    return base;
}

static bool inst_may_write_sgpr(const struct xs_gfx10_inst *in, bool wave32, UINT32 reg)
{
    UINT32 count, base = xs_sgpr_write_range(in, wave32, &count);

    return reg >= base && reg - base < count;
}

/* Inline integer constants 0..64 are operands 128..192, and 193 is -1. */
#define ANA_INLINE_UINT(x) (128u + (x))
#define ANA_INLINE_NEG1    193u

/* A set of registers: the operand numbers below 128, then the 256 VGPRs. */
#define GROUP_WORDS   6u
#define GROUP_VGPR(v) (128u + (v))
#define GROUP_SCC     123u /* stands for SCC; no operand has this number */

/* What the waves of a compute group have in common at some point of the program. For a lane mask the bit of its first
 * register counts. A register without a bit may have any value. */
struct group_state
{
    UINT64 same[GROUP_WORDS]; /* every wave has the same value, and every lane of it in a VGPR */
    UINT64 alike[2]; /* a lane mask that is zero in all waves, or has all lanes each wave began with */
    UINT64 all[2];   /* a lane mask that has all those lanes */
    bool   scc;      /* every wave has the same SCC */
    bool   unwritten; /* the group has not written to a view yet */
};

struct group_branches
{
    const struct xs_gfx10_inst *insts;
    const UINT32 *bb_first, *bb_end;
    UINT32 num_bbs;  /* also the index of the end of the program */
    bool wave32, cs_mask_mode, full_waves;
    UINT32 (*succ)[2], *nsucc, *term, *ipdom;
};

static bool group_get(const UINT64 *bits, UINT32 reg)
{
    return (bits[reg >> 6] >> (reg & 63u)) & 1u;
}

static void group_put(UINT64 *bits, UINT32 reg, bool value)
{
    if (value) bits[reg >> 6] |= 1ull << (reg & 63u);
    else bits[reg >> 6] &= ~(1ull << (reg & 63u));
}

static void group_forget(const struct group_branches *g, struct group_state *st, const UINT64 regs[GROUP_WORDS])
{
    UINT64 masks[2] = {regs[0], regs[1]};
    UINT32 i;

    if (!g->wave32) /* A mask is gone if its second register is. */
    {
        masks[0] |= regs[0] >> 1 | regs[1] << 63;
        masks[1] |= regs[1] >> 1;
    }
    for (i = 0; i < GROUP_WORDS; ++i) st->same[i] &= ~regs[i];
    for (i = 0; i < 2u; ++i)
    {
        st->alike[i] &= ~masks[i];
        st->all[i] &= ~masks[i];
    }
    if (group_get(regs, GROUP_SCC)) st->scc = false;
}

/* The registers that an instruction may write. SCC is left out. */
static void group_writes(const struct group_branches *g, const struct xs_gfx10_inst *in, UINT64 writes[GROUP_WORDS])
{
    struct xs_reg_live use, def;
    bool writes_scc, writes_carry, writes_vgpr;
    UINT32 base, count, vgpr, i;
    UINT64 loads[4];
    UINT16 carry;

    memset(writes, 0, GROUP_WORDS * sizeof(*writes));
    base = xs_sgpr_write_range(in, g->wave32, &count);
    if (base == GFX10_OP_NULL) count = 0; /* The register behind it is EXEC. */
    for (i = 0; i < count && base + i < 128u; ++i) group_put(writes, base + i, true);
    base = xs_vgpr_write_range(in, &count);
    if (in->enc == GFX10_ENC_MUBUF || in->enc == GFX10_ENC_MTBUF)
    {
        /* That counts five registers for any of these. A page-fault status (TFE) goes behind the data. */
        if ((in->op >= 0x04u && in->op <= 0x07u) || (in->enc == GFX10_ENC_MTBUF && in->op >= 0x0cu)
                || (in->enc == GFX10_ENC_MUBUF && ((in->op >= 0x18u && in->op <= 0x1fu)
                || (in->op >= 0x84u && in->op <= 0x87u)))) count = 0; /* stores */
        else if (!(in->raw[1] & (1u << 23)) && inst_vgpr_dest_mask(in, loads))
        {
            for (i = 0; i < 4u; ++i) writes[GROUP_VGPR(0) / 64u + i] = loads[i];
            count = 0;
        }
    }
    for (i = 0; i < count && base + i < ANA_MAX_VGPRS; ++i) group_put(writes, GROUP_VGPR(base + i), true);
    inst_use_def(in, g->wave32, g->cs_mask_mode, false, &use, &def, &writes_scc, &writes_carry, &carry, &writes_vgpr, &vgpr);
    if (def.spec & SPEC_VCC_LO) group_put(writes, GFX10_OP_VCC_LO, true);
    if (def.spec & SPEC_VCC_HI) group_put(writes, GFX10_OP_VCC_HI, true);
    if (inst_modifies_exec(in))
    {
        group_put(writes, GFX10_OP_EXEC_LO, true);
        group_put(writes, GFX10_OP_EXEC_HI, true);
    }
}

static bool group_src_same(const struct group_state *st, UINT16 op, bool wide)
{
    UINT32 reg = op >= GFX10_OP_VGPR0 ? op - GFX10_OP_VGPR0 + GROUP_VGPR(0) : op;

    if (op == GFX10_OP_NULL || op == GFX10_OP_LITERAL || (op >= 128u && op <= 248u)) return true;
    if (op == GFX10_OP_SCC) return st->scc;
    /* EXEC has a bit of its own, the rest is unknown. */
    if (op > GFX10_OP_NULL && (op < GFX10_OP_VGPR0 || op >= GFX10_OP_VGPR0 + ANA_MAX_VGPRS)) return false;
    return group_get(st->same, reg) && (!wide || (reg + 1u < GROUP_WORDS * 64u && group_get(st->same, reg + 1u)));
}

/* Does an instruction compute each lane's result from nothing but that lane's operands, as inst_use_def() has them?
 * Left out are the 64-bit ones and those of which it doesn't tell that they keep half of the old register. */
static bool group_lane_alone(const struct xs_gfx10_inst *in)
{
    UINT32 op = in->op;

    if (in->dpp_mode || xs_vop1_no_operands(in) || xs_vector_alu_wide(in)) return false;
    switch (in->enc)
    {
    case GFX10_ENC_VOP1: /* v_mov_b32, then the 32-bit and the f16 functions */
        return op == 0x01u || (op >= 0x05u && op <= 0x3bu) || op == 0x3fu || (op >= 0x50u && op <= 0x64u);
    case GFX10_ENC_VOP2:
        return op != 0x01u && !(op >= 0x28u && op <= 0x2au); /* a lane mask selects or carries in */
    case GFX10_ENC_VOP3P:
        return true;
    case GFX10_ENC_VOP3:
        if (op >= 0x100u && op < 0x140u) return op != 0x101u && !(op >= 0x128u && op <= 0x12au);
        return (op >= 0x140u && op <= 0x15fu && op != 0x14cu) || (op >= 0x169u && op <= 0x16cu) || op == 0x178u
                || (op >= 0x303u && op <= 0x30eu) || op == 0x311u || op == 0x314u || op == 0x340u
                || (op >= 0x344u && op <= 0x347u) || op == 0x34bu || op == 0x351u || op == 0x354u || op == 0x357u
                || op == 0x35eu || op == 0x35fu || (op >= 0x362u && op <= 0x364u) || op == 0x36du || op == 0x36fu
                || op == 0x371u || op == 0x372u || op == 0x373u || op == 0x375u || op == 0x376u || op == 0x37fu;
    default:
        return false;
    }
}

/* Is the operand a register that group_uses_same() covers, or a constant? EXEC is neither. */
static bool group_src_known(UINT16 op)
{
    return op <= GFX10_OP_VCC_HI || op == GFX10_OP_M0 || op == GFX10_OP_NULL || (op >= 128u && op <= 248u)
            || op == GFX10_OP_SCC || op == GFX10_OP_LITERAL
            || (op >= GFX10_OP_VGPR0 && op < GFX10_OP_VGPR0 + ANA_MAX_VGPRS);
}

/* Is all that an instruction uses the same in every wave? EXEC is up to the caller. */
static bool group_uses_same(const struct group_state *st, const struct xs_reg_live *use)
{
    UINT32 i;

    for (i = 0; i < 4u; ++i) if (use->v[i] & ~st->same[GROUP_VGPR(0) / 64u + i]) return false;
    return !(use->s[0] & ~st->same[0]) && !(use->s[1] & ~st->same[1])
            && (!(use->spec & SPEC_SCC) || st->scc)
            && (!(use->spec & SPEC_VCC_LO) || group_get(st->same, GFX10_OP_VCC_LO))
            && (!(use->spec & SPEC_VCC_HI) || group_get(st->same, GFX10_OP_VCC_HI))
            && (!(use->spec & SPEC_M0) || group_get(st->same, GFX10_OP_M0));
}

static bool group_mask_alike(const struct group_state *st, UINT16 op)
{
    return op == ANA_INLINE_UINT(0) || op == ANA_INLINE_NEG1 || (op < 128u && group_get(st->alike, op));
}

static bool group_mask_all(const struct group_state *st, UINT16 op)
{
    return op == ANA_INLINE_NEG1 || (op < 128u && group_get(st->all, op));
}

static void group_step(const struct group_branches *g, const struct xs_gfx10_inst *in, struct group_state *st)
{
    const UINT32 wide = g->wave32 ? 0u : 1u; /* the logic instructions come in pairs, 32 bits first */
    bool same = false, alike = false, all = false, scc = st->scc, exec_alike = false, exec_all = false;
    /* KNOWN: not all that an instruction may write is sure to get the new value. */
    UINT64 writes[GROUP_WORDS], known[GROUP_WORDS] = {~0ull, ~0ull};
    bool writes_scc, writes_carry, writes_vgpr;
    struct xs_reg_live use, def;
    UINT32 vgpr, i;
    UINT16 carry;

    inst_use_def(in, g->wave32, g->cs_mask_mode, true, &use, &def, &writes_scc, &writes_carry, &carry,
            &writes_vgpr, &vgpr);
    if (in->enc == GFX10_ENC_SOP1 || in->enc == GFX10_ENC_SOP2 || in->enc == GFX10_ENC_SOPK || in->enc == GFX10_ENC_SOPC)
    {
        same = !(use.spec & (SPEC_EXEC_LO | SPEC_EXEC_HI)) && group_uses_same(st, &use)
                && (in->enc == GFX10_ENC_SOPK || (in->enc == GFX10_ENC_SOP1 && in->op == 0x1fu) /* s_getpc_b64 */
                || group_src_known(in->src0))
                && (in->enc == GFX10_ENC_SOPK || in->enc == GFX10_ENC_SOP1 || group_src_known(in->src1));
        known[0] = def.s[0];
        known[1] = def.s[1];
        group_put(known, GFX10_OP_VCC_LO, !!(def.spec & SPEC_VCC_LO));
        group_put(known, GFX10_OP_VCC_HI, !!(def.spec & SPEC_VCC_HI));
        group_put(known, GFX10_OP_M0, !!(def.spec & SPEC_M0));
        /* Other instructions than the plain moves and selects may set SCC. */
        if (def.spec & SPEC_SCC) scc = same;
        else if (!(in->enc == GFX10_ENC_SOP1 && in->op >= 0x03u && in->op <= 0x06u)
                && !(in->enc == GFX10_ENC_SOP2 && (in->op == 0x0au || in->op == 0x0bu || in->op == 0x26u))
                && !(in->enc == GFX10_ENC_SOPK && (in->op == 0x00u || in->op == 0x02u
                || (in->op >= 0x17u && in->op <= 0x1au)))) scc = false;
    }

    switch (in->enc)
    {
    case GFX10_ENC_SOP1:
        if (in->op == 0x03u + wide) /* s_mov */
        {
            alike = group_mask_alike(st, in->src0);
            all = group_mask_all(st, in->src0);
        }
        else if (in->op == (wide ? 0x24u : 0x3cu) || in->op == (wide ? 0x25u : 0x3du)) /* s_and_saveexec, s_or_saveexec */
        {
            bool is_or = (in->op & 1u) != 0;

            alike = group_get(st->alike, GFX10_OP_EXEC_LO);
            all = group_get(st->all, GFX10_OP_EXEC_LO);
            exec_all = is_or ? all || group_mask_all(st, in->src0) : all && group_mask_all(st, in->src0);
            exec_alike = exec_all || (alike && group_mask_alike(st, in->src0));
            same = false;
            scc = exec_alike;
        }
        break;

    case GFX10_ENC_SOP2:
        if (in->op == 0x0eu + wide || in->op == 0x10u + wide) /* s_and, s_or */
        {
            bool all0 = group_mask_all(st, in->src0), all1 = group_mask_all(st, in->src1);

            all = in->op == 0x0eu + wide ? all0 && all1 : all0 || all1;
            alike = all || (group_mask_alike(st, in->src0) && group_mask_alike(st, in->src1));
            if (alike) scc = true;
        }
        else if (g->full_waves && (in->op == 0x12u + wide || in->op == 0x14u + wide)) /* s_xor, s_andn2 */
        {
            alike = group_mask_alike(st, in->src0) && group_mask_alike(st, in->src1);
            if (alike) scc = true;
        }
        else if (in->op == 0x0au + wide && st->scc) /* s_cselect */
        {
            alike = group_mask_alike(st, in->src0) && group_mask_alike(st, in->src1);
            all = group_mask_all(st, in->src0) && group_mask_all(st, in->src1);
        }
        break;

    case GFX10_ENC_SOPC:
        /* s_cmp_eq and s_cmp_lg of a lane mask with zero */
        if ((in->op == (wide ? 0x12u : 0x06u) || in->op == (wide ? 0x13u : 0x07u))
                && ((in->src1 == ANA_INLINE_UINT(0) && group_mask_alike(st, in->src0))
                || (in->src0 == ANA_INLINE_UINT(0) && group_mask_alike(st, in->src1)))) scc = true;
        break;

    case GFX10_ENC_SMEM:
        /* A group that has written may have changed what some of its waves still have to read. */
        same = (in->op <= 0x04u || (in->op >= 0x08u && in->op <= 0x0cu)) && st->unwritten && !in->glc
                && group_src_same(st, in->sbase, true) && group_src_same(st, in->soffset, false)
                && (in->op <= 0x04u || group_src_same(st, in->sbase + 2u, true));
        break;

    case GFX10_ENC_MUBUF:
    case GFX10_ENC_MTBUF:
        /* Loads of whole registers, by every lane. */
        same = (in->op <= 0x03u || (in->enc == GFX10_ENC_MUBUF
                && ((in->op >= 0x08u && in->op <= 0x0fu) || in->op == 0x81u || in->op == 0x83u)))
                && st->unwritten && !in->glc && group_get(st->all, GFX10_OP_EXEC_LO)
                && group_src_known(in->soffset) && group_uses_same(st, &use);
        for (i = 0; i < 4u; ++i) known[GROUP_VGPR(0) / 64u + i] = def.v[i];
        break;

    case GFX10_ENC_VOPC:
    case GFX10_ENC_VOP1:
    case GFX10_ENC_VOP2:
    case GFX10_ENC_VOP3:
    case GFX10_ENC_VOP3P:
        if ((in->enc == GFX10_ENC_VOP1 && in->op == 0x02u)
                || (in->enc == GFX10_ENC_VOP3 && (in->op == 0x182u || in->op == 0x360u))) /* v_read(first)lane_b32 */
        {
            /* v_readlane_b32 may name a lane that a wave never had. */
            same = in->src0 >= GFX10_OP_VGPR0 && group_src_same(st, in->src0, false)
                    && (g->full_waves || in->enc == GFX10_ENC_VOP1 || in->op != 0x360u);
            break;
        }
        if (in->enc != GFX10_ENC_VOPC && !(in->enc == GFX10_ENC_VOP3 && in->op < 0x100u))
        {
            if (in->dst < GFX10_OP_VGPR0 || in->dst >= GFX10_OP_VGPR0 + ANA_MAX_VGPRS) break;
            same = group_lane_alone(in) && group_get(st->all, GFX10_OP_EXEC_LO)
                    && group_uses_same(st, &use) && group_src_known(in->src0)
                    && (in->enc == GFX10_ENC_VOP1 || group_src_known(in->src1))
                    && (in->enc == GFX10_ENC_VOP1 || in->enc == GFX10_ENC_VOP2 || group_src_known(in->src2));
            group_put(known, GROUP_VGPR(in->dst - GFX10_OP_VGPR0), true);
            break;
        }
        {
            /* f64, then i64 with the f64 class test, then u64. The u16 and f16 compares have numbers between them. */
            UINT32 op = in->op & ~0x10u;
            bool wide_src = (op >= 0x20u && op <= 0x2fu) || (op >= 0xa0u && op <= 0xa8u) || (op >= 0xe0u && op <= 0xe7u);

            alike = group_get(st->alike, GFX10_OP_EXEC_LO) && !in->dpp_mode
                    && group_src_same(st, in->src0, wide_src) && group_src_same(st, in->src1, wide_src);
            if (!(in->op & 0x10u)) break;
            exec_alike = alike; /* v_cmpx */
            alike = false;
        }
        break;

    default:
        break;
    }

    if (inst_uses_view(in) && inst_reaches_other_waves(in)) st->unwritten = false;
    else if (in->enc == GFX10_ENC_SMEM && inst_reaches_other_waves(in)) st->unwritten = false;

    group_writes(g, in, writes);
    group_forget(g, st, writes);
    for (i = 0; same && i < GROUP_WORDS; ++i) st->same[i] |= writes[i] & known[i];
    if (in->dst < 128u && group_get(writes, in->dst))
    {
        group_put(st->alike, in->dst, alike);
        group_put(st->all, in->dst, all);
    }
    if (exec_alike || exec_all)
    {
        group_put(st->alike, GFX10_OP_EXEC_LO, exec_alike);
        group_put(st->all, GFX10_OP_EXEC_LO, exec_all);
    }
    st->scc = scc;
}

/* Keep what both hold, in TO. Returns whether that is less than it was. */
static bool group_meet(struct group_state *to, const struct group_state *from)
{
    bool less = (to->scc && !from->scc) || (to->unwritten && !from->unwritten);
    UINT32 i;

    for (i = 0; i < GROUP_WORDS; ++i)
    {
        less |= (to->same[i] & ~from->same[i]) != 0;
        to->same[i] &= from->same[i];
    }
    for (i = 0; i < 2u; ++i)
    {
        less |= (to->alike[i] & ~from->alike[i]) || (to->all[i] & ~from->all[i]);
        to->alike[i] &= from->alike[i];
        to->all[i] &= from->all[i];
    }
    to->scc = to->scc && from->scc;
    to->unwritten = to->unwritten && from->unwritten;
    return less;
}

/* Does every wave of the group leave block b the same way? ST is the state at its start. */
static bool group_block_end(const struct group_branches *g, UINT32 b, struct group_state *st)
{
    bool wide = !g->wave32;
    UINT32 i, op;

    for (i = g->bb_first[b]; i < g->bb_end[b] && i < g->term[b]; ++i) group_step(g, &g->insts[i], st);
    if (g->nsucc[b] < 2u) return true;
    op = g->insts[g->term[b]].op;
    if (op == 0x04u || op == 0x05u) return st->scc;
    if (op == 0x06u || op == 0x07u)
        return group_get(st->alike, GFX10_OP_VCC_LO) || group_src_same(st, GFX10_OP_VCC_LO, wide);
    return group_get(st->alike, GFX10_OP_EXEC_LO);
}

/* The closest block that every way from b to the end of the program comes to, in g->ipdom. */
static bool group_post_dominators(struct group_branches *g)
{
    UINT32 n = g->num_bbs + 1u, top = 0, count = 0, b, i, j, k, *order, *stack, *place, *first, *preds;
    bool changed = true;

    if (!(order = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (n * 6u + 1u) * sizeof(*order)))) return false;
    stack = order + n;
    place = stack + n;
    first = place + n;
    preds = first + n + 1u; /* two edges a block at most */

    for (b = 0; b < g->num_bbs; ++b)
        for (i = 0; i < g->nsucc[b]; ++i) ++first[g->succ[b][i] + 1u];
    for (b = 0; b < n; ++b) first[b + 1u] += first[b];
    for (b = 0; b < g->num_bbs; ++b)
        for (i = 0; i < g->nsucc[b]; ++i) preds[first[g->succ[b][i]] + place[g->succ[b][i]]++] = b;
    memset(place, 0, n * sizeof(*place));

    /* Backwards from the end; PLACE holds the next edge to follow, then the position in the order, the end last. */
    for (b = 0; b < n; ++b) g->ipdom[b] = ~0u;
    stack[top++] = g->num_bbs;
    g->ipdom[g->num_bbs] = g->num_bbs;
    while (top)
    {
        b = stack[top - 1u];
        if (first[b] + place[b] < first[b + 1u])
        {
            k = preds[first[b] + place[b]++];
            if (g->ipdom[k] != ~0u) continue;
            g->ipdom[k] = g->num_bbs;
            stack[top++] = k;
        }
        else
        {
            order[count++] = b;
            --top;
        }
    }
    for (b = 0; b < n; ++b) g->ipdom[b] = ~0u;
    for (i = 0; i < count; ++i) place[order[i]] = i;
    g->ipdom[g->num_bbs] = g->num_bbs;

    while (changed)
    {
        changed = false;
        for (i = count - 1u; i--; )
        {
            UINT32 best = ~0u;

            b = order[i];
            for (j = 0; j < g->nsucc[b]; ++j)
            {
                k = g->succ[b][j];
                if (g->ipdom[k] == ~0u) continue;
                if (best == ~0u) best = k;
                while (best != k)
                {
                    if (place[best] < place[k]) best = g->ipdom[best];
                    else k = g->ipdom[k];
                }
            }
            if (g->ipdom[b] == best) continue;
            g->ipdom[b] = best;
            changed = true;
        }
    }
    HeapFree(GetProcessHeap(), 0, order);
    return true;
}

/* Find the blocks that some waves of a compute group may run more often than others, or not at all, because the waves
 * don't all take the same way at some branch. What a branch decides ends at the first block that both ways come to. The
 * others are run by all waves together, so that an s_barrier in one of them is met by the whole group.
 *
 * All waves agree on a branch if its condition only depends on constants, the root data, the group's number and what the
 * program reads from memory at places those give, before the group itself writes to any. (If another group wrote there
 * meanwhile, the guest's waves would part by chance too.) */
bool xs_find_apart_blocks(const struct xs_fssm_program *prog, const struct xs_gfx10_inst *insts, const UINT32 *bb_pcs,
        const UINT32 *bb_first, const UINT32 *bb_end, UINT32 num_bbs, bool cs_mask_mode, bool *apart)
{
    UINT32 threads = (prog->cs_threads[0] ? prog->cs_threads[0] : 64u) * (prog->cs_threads[1] ? prog->cs_threads[1] : 1u)
            * (prog->cs_threads[2] ? prog->cs_threads[2] : 1u);
    struct group_branches g = {insts, bb_first, bb_end, num_bbs, prog->wave32, cs_mask_mode,
            !(threads % (prog->wave32 ? 32u : 64u))};
    UINT32 b, i, k, top, root, *ints = NULL, *stack, *mark;
    struct group_state *at = NULL, start = {{0}};
    UINT64 (*lost)[GROUP_WORDS] = NULL, (*writes)[GROUP_WORDS];
    bool *split = NULL, *reached, changed = true, ok = false;

    memset(apart, 0, num_bbs * sizeof(*apart));
    ints = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (num_bbs + 1u) * 7u * sizeof(*ints));
    at = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (num_bbs + 1u) * sizeof(*at));
    lost = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 2u * (num_bbs + 1u) * sizeof(*lost));
    split = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 2u * (num_bbs + 1u) * sizeof(*split));
    if (!ints || !at || !lost || !split) goto done;
    writes = lost + num_bbs + 1u;
    reached = split + num_bbs + 1u;
    g.succ = (void *)ints;
    g.nsucc = ints + 2u * (num_bbs + 1u);
    g.term = g.nsucc + num_bbs + 1u;
    g.ipdom = g.term + num_bbs + 1u;
    stack = g.ipdom + num_bbs + 1u;
    mark = stack + num_bbs + 1u;

    for (b = 0; b < num_bbs; ++b)
    {
        const struct xs_gfx10_inst *last;
        UINT32 want = 1;

        ana_block_succs(insts, bb_pcs, bb_first, bb_end, num_bbs, b, g.succ[b], &g.nsucc[b], &g.term[b]);
        last = g.term[b] < bb_end[b] ? &insts[g.term[b]] : NULL;
        if (last && last->op >= 0x04u && last->op <= 0x09u) want = 2;
        while (g.nsucc[b] < want) g.succ[b][g.nsucc[b]++] = num_bbs; /* past the last block, or an s_endpgm */
        if (g.nsucc[b] == 2u && g.succ[b][0] == g.succ[b][1]) g.nsucc[b] = 1;
        for (i = bb_first[b]; i < bb_end[b]; ++i)
        {
            UINT64 w[GROUP_WORDS];

            group_writes(&g, &insts[i], w);
            for (k = 0; k < GROUP_WORDS; ++k) writes[b][k] |= w[k];
        }
    }
    if (!group_post_dominators(&g)) goto done;

    root = ((prog->cs_rsrc2 >> 1) & 0x1fu) + ((prog->cs_rsrc2 >> 7) & 1u) + ((prog->cs_rsrc2 >> 8) & 1u)
            + ((prog->cs_rsrc2 >> 9) & 1u);
    for (i = 0; i < root; ++i) group_put(start.same, i, true);
    group_put(start.alike, GFX10_OP_EXEC_LO, true);
    group_put(start.all, GFX10_OP_EXEC_LO, true);
    start.unwritten = true;

    /* Begin with waves that agree everywhere and take back what the branches found since don't allow. */
    while (changed)
    {
        bool moved = true;

        memset(reached, 0, num_bbs * sizeof(*reached));
        at[0] = start;
        group_forget(&g, &at[0], lost[0]);
        reached[0] = true;
        while (moved)
        {
            moved = false;
            for (b = 0; b < num_bbs; ++b)
            {
                struct group_state st = at[b];

                if (!reached[b]) continue;
                group_block_end(&g, b, &st);
                for (i = 0; i < g.nsucc[b]; ++i)
                {
                    if ((k = g.succ[b][i]) == num_bbs) continue;
                    if (reached[k]) moved |= group_meet(&at[k], &st);
                    else
                    {
                        at[k] = st;
                        group_forget(&g, &at[k], lost[k]);
                        reached[k] = moved = true;
                    }
                }
            }
        }

        changed = false;
        for (b = 0; b < num_bbs; ++b)
        {
            UINT64 w[GROUP_WORDS] = {0, 1ull << (GROUP_SCC - 64u)};
            struct group_state st = at[b];

            if (!reached[b] || split[b] || group_block_end(&g, b, &st)) continue;
            split[b] = changed = true;
            TRACE("waves part behind the block at %#x.\n", bb_pcs[b]);
            top = 0;
            for (k = b;;)
            {
                for (i = 0; i < g.nsucc[k]; ++i)
                {
                    UINT32 to = g.succ[k][i];

                    if (to == num_bbs || to == g.ipdom[b] || mark[to] == b + 1u) continue;
                    mark[to] = b + 1u;
                    stack[top++] = to;
                }
                if (!top) break;
                k = stack[--top];
                apart[k] = true;
                for (i = 0; i < GROUP_WORDS; ++i) w[i] |= writes[k][i];
            }
            for (k = 0; k < num_bbs; ++k)
            {
                if (mark[k] != b + 1u && k != g.ipdom[b]) continue;
                for (i = 0; i < GROUP_WORDS; ++i) lost[k][i] |= w[i];
            }
        }
    }
    ok = true;
done:
    HeapFree(GetProcessHeap(), 0, split);
    HeapFree(GetProcessHeap(), 0, lost);
    HeapFree(GetProcessHeap(), 0, at);
    HeapFree(GetProcessHeap(), 0, ints);
    return ok;
}

bool xs_mesh_waves_independent(const struct xs_gfx10_inst *insts, UINT32 num_insts, UINT32 second_block_pc,
        UINT32 alloc, UINT32 last_dummy, bool wave32)
{
    enum { WAVE_INFO = 1, WAVE_INDEX, LANE_LOW, LANE, THREAD };
    UINT8 skind[ANA_MAX_SGPRS] = {0}, vkind[ANA_MAX_VGPRS] = {0};
    UINT32 i, r, entry_end, compare, thread_reg;
    bool all_lanes = true;

    if (alloc >= num_insts || last_dummy >= num_insts || last_dummy < alloc) return false;

    for (i = 0; i < num_insts; ++i)
        if (inst_reaches_other_waves(&insts[i])) return false;

    /* The program numbers its threads from the wave index in s3[27:24] and the lane it counts with v_mbcnt.
     * Follow that through the entry block, which runs once. */
    skind[3] = WAVE_INFO;
    for (i = 0; i < num_insts && insts[i].pc_dword < second_block_pc; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];
        UINT32 sdst = ~0u, vdst = ~0u;
        UINT8 kind = 0;

        if (in->enc == GFX10_ENC_SOP1 && in->op == (wave32 ? 0x03u : 0x04u) && in->dst == GFX10_OP_EXEC_LO)
            all_lanes = in->src0 == ANA_INLINE_NEG1;
        else if (inst_modifies_exec(in))
            all_lanes = false;

        if (in->enc == GFX10_ENC_SOP2 && in->op == 0x27u /* s_bfe_u32 */ && in->dst < ANA_MAX_SGPRS
                && in->src0 < ANA_MAX_SGPRS && skind[in->src0] == WAVE_INFO
                && in->src1 == GFX10_OP_LITERAL && in->literal == ((4u << 16) | 24u))
        {
            sdst = in->dst;
            kind = WAVE_INDEX;
        }
        else if (in->enc == GFX10_ENC_VOP3 && all_lanes && in->dst >= GFX10_OP_VGPR0
                && in->dst < GFX10_OP_VGPR0 + ANA_MAX_VGPRS && !in->clamp && !in->dpp_mode)
        {
            if (in->op == 0x365u /* v_mbcnt_lo_u32_b32 */ && in->src0 == ANA_INLINE_NEG1
                    && in->src1 == ANA_INLINE_UINT(0))
                kind = wave32 ? LANE : LANE_LOW;
            else if (in->op == 0x366u /* v_mbcnt_hi_u32_b32 */ && !wave32 && in->src0 == ANA_INLINE_NEG1
                    && in->src1 >= GFX10_OP_VGPR0 && in->src1 < GFX10_OP_VGPR0 + ANA_MAX_VGPRS
                    && vkind[in->src1 - GFX10_OP_VGPR0] == LANE_LOW)
                kind = LANE;
            else if (in->op == 0x346u /* v_lshl_add_u32 */ && in->src0 < ANA_MAX_SGPRS
                    && skind[in->src0] == WAVE_INDEX && in->src1 == ANA_INLINE_UINT(wave32 ? 5u : 6u)
                    && in->src2 >= GFX10_OP_VGPR0 && in->src2 < GFX10_OP_VGPR0 + ANA_MAX_VGPRS
                    && vkind[in->src2 - GFX10_OP_VGPR0] == LANE)
                kind = THREAD;
            if (kind) vdst = in->dst - GFX10_OP_VGPR0;
        }

        for (r = 0; r < ANA_MAX_SGPRS; ++r)
            if (skind[r] && inst_may_write_sgpr(in, wave32, r)) skind[r] = 0;
        for (r = 0; r < ANA_MAX_VGPRS; ++r)
            if (vkind[r] && inst_may_write_vgpr(in, r)) vkind[r] = 0;
        if (sdst != ~0u) skind[sdst] = kind;
        if (vdst != ~0u) vkind[vdst] = kind;
    }
    entry_end = i;
    if (!entry_end || entry_end > alloc) return false;

    /* EXEC at the request is what the closest compare before it left: thread 0 of the group. */
    for (compare = alloc; compare-- > entry_end;)
        if (inst_modifies_exec(&insts[compare])) break;
    if (compare < entry_end || compare >= alloc) return false;
    if (insts[compare].enc != GFX10_ENC_VOPC || insts[compare].op != 0xd2u /* v_cmpx_eq_u32 */
            || insts[compare].sdwa_valid || insts[compare].dpp_mode)
        return false;
    if (insts[compare].src0 == ANA_INLINE_UINT(0) && insts[compare].src1 >= GFX10_OP_VGPR0)
        thread_reg = insts[compare].src1 - GFX10_OP_VGPR0;
    else if (insts[compare].src1 == ANA_INLINE_UINT(0) && insts[compare].src0 >= GFX10_OP_VGPR0)
        thread_reg = insts[compare].src0 - GFX10_OP_VGPR0;
    else return false;
    if (thread_reg >= ANA_MAX_VGPRS || vkind[thread_reg] != THREAD) return false;

    for (i = entry_end; i < compare; ++i)
        if (inst_may_write_vgpr(&insts[i], thread_reg)) return false;
    for (i = alloc; i < last_dummy; ++i)
        if (inst_modifies_exec(&insts[i])) return false;

    /* No path enters behind the compare, repeats it, or repeats the entry block. */
    for (i = 0; i < num_insts; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];
        INT64 target;

        if (in->enc != GFX10_ENC_SOPP || !(in->op == 0x02u || (in->op >= 0x04u && in->op <= 0x09u))) continue;
        target = in->has_abs_target ? (INT64)in->abs_target
                : (INT64)in->pc_dword + in->size_dwords + in->simm16;
        if (target < (INT64)second_block_pc) return false;
        if (i >= compare && target <= (INT64)insts[compare].pc_dword) return false;
        if ((i < compare || i > last_dummy) && target > (INT64)insts[compare].pc_dword
                && target <= (INT64)insts[last_dummy].pc_dword)
            return false;
    }
    return true;
}

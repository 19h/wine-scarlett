/*
 * Xbox Series X|S Scarlett Shader Compiler (FSSM RDNA2 -> Vulkan SPIR-V 1.6)
 * Internal definitions — 100% pure C, in-tree inside dlls/d3d12_xs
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

#ifndef __WINE_D3D12_XS_SHADER_PRIVATE_H
#define __WINE_D3D12_XS_SHADER_PRIVATE_H

#include "d3d12_xs_private.h"

/* ============================================================================
 * DXBC / FSSM Parsed Metadata
 * ============================================================================ */

enum xs_hw_stage
{
    XS_STAGE_UNKNOWN = 0,
    XS_STAGE_VS,
    XS_STAGE_PS,
    XS_STAGE_CS,
    XS_STAGE_GS,
    XS_STAGE_HS,
    XS_STAGE_DS,
    XS_STAGE_MS,
    XS_STAGE_AS,
};

enum xs_fssm_root_type
{
    XS_ROOT_CONSTANTS         = 0,
    XS_ROOT_DESCRIPTOR        = 1,
    XS_ROOT_TABLE             = 3,
    XS_ROOT_IMMEDIATE_SAMPLER = 4,
    XS_ROOT_RESOURCE_HEAP     = 5,
    XS_ROOT_SAMPLER_HEAP      = 6,
};

enum xs_fssm_res_type
{
    XS_RES_SRV     = 0,
    XS_RES_SAMPLER = 1,
    XS_RES_CBV     = 2,
    XS_RES_UAV     = 3,
};

enum xs_sig_comp_type
{
    XS_COMP_UNKNOWN = 0,
    XS_COMP_UINT32  = 1,
    XS_COMP_SINT32  = 2,
    XS_COMP_FLOAT32 = 3,
};

#define XS_MAX_SIG_ELEMS   32
#define XS_MAX_ROOT_LAYOUT 4096
#define XS_MAX_USED_RES    4096

struct xs_sig_elem
{
    char   semantic_name[48];
    UINT32 semantic_index;
    UINT32 system_value;
    UINT32 comp_type;     /* xs_sig_comp_type */
    UINT32 reg;
    UINT8  mask;
    UINT8  rw_mask;
    UINT32 stream;
};

struct xs_fssm_root_layout
{
    UINT32 root_type;
    UINT32 table_offset_dwords;
    UINT32 num_sgprs;
    UINT32 base_reg;
    UINT8  first_user_data;
    UINT8  root_slot;
};

struct xs_fssm_used_res
{
    UINT8  res_type;
    UINT8  root_type;
    UINT32 table_offset_dwords;
    UINT32 lower_bound;
    UINT32 stride;
    UINT8  desc_dwords;
    UINT8  first_user_data;
    UINT8  root_slot;
    UINT32 view_dim; /* 0=unknown/root, 1=buffer, 2=1D, 4=2D, 5=2DArray, 6=3D, 7=Cube */
};

#define XS_FSSM_PS_INPUT_FLAT        0x01u
#define XS_FSSM_PS_INPUT_PACKED_F16  0x10u

struct xs_fssm_ps_input
{
    UINT8 usage;
    UINT8 sig_row;
    UINT8 mask;
    UINT8 attr;
    UINT8 default_val;
    UINT8 second_row;
    UINT8 param_slot;
    UINT8 flags; /* bit0=flat, bit1=linear, bit3=fp16, bit4=fp16_packed */
};

struct xs_fssm_vs_input
{
    UINT8 usage;
    UINT8 row;
    UINT8 mask;
    UINT8 vgpr0;
    UINT8 highest_chan;
};

struct xs_fssm_vs_output
{
    UINT8 usage;
    UINT8 row;
    UINT8 param; /* bit7=primitive output in MS */
    UINT8 row2;
    UINT8 slot;
    UINT8 flags;
};

struct xs_fssm_program
{
    enum xs_hw_stage           stage;
    bool                       wave32;
    UINT32                     num_vgprs;
    UINT32                     num_sgprs;
    UINT32                     lds_bytes;
    UINT32                     scratch_per_wave_kib;
    bool                       scratch_size_known;

    /* Code buffer (owned, heap-allocated, with PS MRT 32_ABGR epilogs already patched) */
    UINT32                    *code;
    UINT32                     code_dwords;

    /* Root & resource ABI from FSSM/FSPX (heap-allocated so large bindless tables never truncate) */
    struct xs_fssm_root_layout *root_layout;
    UINT32                      root_layout_count;
    struct xs_fssm_used_res    *used_res;
    UINT32                      used_res_count;

    /* Stage I/O metadata */
    struct xs_sig_elem         inputs[XS_MAX_SIG_ELEMS];
    UINT32                     input_count;
    struct xs_sig_elem         outputs[XS_MAX_SIG_ELEMS];
    UINT32                     output_count;
    struct xs_sig_elem         prim_outputs[XS_MAX_SIG_ELEMS];
    UINT32                     prim_output_count;

    struct xs_fssm_ps_input    ps_inputs[XS_MAX_SIG_ELEMS];
    UINT32                     ps_input_count;
    UINT32                     spi_ps_input_addr;
    UINT32                     db_shader_control;

    struct xs_fssm_vs_input    vs_inputs[XS_MAX_SIG_ELEMS];
    UINT32                     vs_input_count;
    struct xs_fssm_vs_output   vs_outputs[XS_MAX_SIG_ELEMS];
    UINT32                     vs_output_count;
    UINT32                     pa_cl_vs_out_cntl;

    UINT32                     cs_rsrc2;
    UINT32                     cs_threads[3];

    UINT16                     ms_group_lanes;
    UINT16                     ms_max_verts;
    UINT16                     ms_max_prims;
    UINT8                      ms_user_sgprs;
    UINT8                      ms_out_topology; /* 1=line, 2=triangle */

    /* Container identity */
    BYTE                       hash[16];
    UINT32                     water_light_variant;
    UINT32                     irradiance_variant;
    bool                       is_raw_spirv;
    bool                       is_pc_dxbc;

    /* MS: HLSL numthreads product from the container's runtime info (PSV0); 0 = container has none */
    UINT16                     ms_hlsl_threads;
};

UINT32 xs_water_light_variant(const void *blob, SIZE_T size);
UINT32 xs_irradiance_variant(const void *blob, SIZE_T size);

/* Parse DXBC / XDAT / XBCH / FSSM / FSPX shader blob into xs_fssm_program */
bool xs_dxbc_parse_fssm(const void *blob, SIZE_T size, enum xs_hw_stage expected_stage,
        struct xs_fssm_program *out);
bool xs_dxbc_parse_input_sig(const void *blob, SIZE_T size,
        struct xs_sig_elem *elems, UINT32 *count_out);
bool xs_dxbc_is_domain_mesh(const void *blob, SIZE_T size);
UINT32 xs_mesh_output_width(const struct xs_fssm_program *p, UINT32 index);
UINT32 xs_mesh_input_width(const struct xs_fssm_ps_input *input);
bool xs_dxbc_compact_mesh_io(const void *mesh, SIZE_T mesh_size, const void *pixel, SIZE_T pixel_size);
void xs_fssm_free(struct xs_fssm_program *prog);

/* ============================================================================
 * RDNA2 (GFX10_A / GFX10.3) Decoded Instruction Representation
 * ============================================================================ */

enum xs_gfx10_enc
{
    GFX10_ENC_UNKNOWN = 0,
    GFX10_ENC_SOP2,
    GFX10_ENC_SOPK,
    GFX10_ENC_SOP1,
    GFX10_ENC_SOPC,
    GFX10_ENC_SOPP,
    GFX10_ENC_SMEM,
    GFX10_ENC_VOP2,
    GFX10_ENC_VOP1,
    GFX10_ENC_VOPC,
    GFX10_ENC_VINTRP,
    GFX10_ENC_VOP3,
    GFX10_ENC_VOP3P,
    GFX10_ENC_DS,
    GFX10_ENC_MUBUF,
    GFX10_ENC_MTBUF,
    GFX10_ENC_MIMG,
    GFX10_ENC_FLAT,
    GFX10_ENC_EXP,
    GFX10_ENC_XBOX_NOP,
};

/* Standard RDNA2 9-bit operand encoding:
 *   0..105   : SGPR s0..s105
 *   106      : vcc_lo
 *   107      : vcc_hi
 *   124      : m0
 *   126      : exec_lo
 *   127      : exec_hi
 *   128..192 : inline integer 0..64
 *   193..208 : inline integer -1..-16
 *   240..248 : inline float (0.5, -0.5, 1.0, -1.0, 2.0, -2.0, 4.0, -4.0, 1/(2*pi))
 *   253      : scc
 *   255      : 32-bit literal constant (in inst->literal)
 *   256..511 : VGPR v0..v255
 */
#define GFX10_OP_VCC_LO   106u
#define GFX10_OP_VCC_HI   107u
#define GFX10_OP_NULL     125u
#define GFX10_OP_M0       124u
#define GFX10_OP_EXEC_LO  126u
#define GFX10_OP_EXEC_HI  127u
#define GFX10_OP_SCC      253u
#define GFX10_OP_LITERAL  255u
#define GFX10_OP_VGPR0    256u
#define GFX10_OP_DPP_TEMP 0x200u
/* VOP1/VOP2 SDWA sources after byte/word selection (emit_vop_sdwa in shader_spirv.c) */
#define GFX10_OP_SDWA_TEMP0 0x201u
#define GFX10_OP_SDWA_TEMP1 0x202u

struct xs_gfx10_inst
{
    UINT32            pc_dword;    /* word index in code[] */
    UINT8             size_dwords; /* 1, 2, or 3 */
    enum xs_gfx10_enc enc;
    UINT16            op;          /* encoding-specific opcode */

    /* Common decoded fields */
    UINT16            dst;         /* 0..127 SGPR/special or 256..511 VGPR */
    UINT16            sdst;        /* VOP3 secondary scalar dst (carry/cmp) */
    UINT16            src0;
    UINT16            src1;
    UINT16            src2;
    UINT32            literal;
    INT16             simm16;
    bool              has_abs_target; /* far branch (s_getpc/s_add/s_addc/s_setpc idiom) rewritten as s_branch */
    UINT32            abs_target;     /* absolute target dword pc when has_abs_target */
    UINT32            raw[5];
    UINT8             mimg_vaddrs[16];
    UINT8             mimg_nsa_count;

    /* VOP3 / VOP3P modifiers */
    UINT8             abs_mask;    /* bits 0..2 (VOP3 abs / VOP3P neg_hi) */
    UINT8             neg_mask;    /* bits 0..2 */
    UINT8             omod;        /* 0=none, 1=*2, 2=*4, 3=/2 */
    bool              clamp;
    UINT8             op_sel;      /* VOP3/VOP3P half select */
    UINT8             op_sel_hi;

    /* SDWA modifiers (for VOP1/VOP2/VOPC with src0 == 0xf9) */
    bool              sdwa_valid;
    UINT8             sdwa_dst_sel;    /* 0..3 BYTE0..3, 4..5 WORD0..1, 6 DWORD */
    UINT8             sdwa_dst_unused; /* 0 PAD, 1 SEXT, 2 PRESERVE */
    UINT8             sdwa_src0_sel;
    UINT8             sdwa_src1_sel;
    UINT8             sdwa_sext;       /* bit0=src0_sext, bit1=src1_sext */

    /* DPP modifiers (for VOP1/VOP2/VOPC with src0 == 0xfa DPP16, 0xe9 DPP8, 0xea DPP8FI) */
    UINT8             dpp_mode;        /* 0=none, 1=DPP16 (0xfa), 2=DPP8 (0xe9/0xea) */
    UINT32            dpp_ext;         /* raw extension dword w1 */
    bool              dpp_fi;          /* fetch inactive */

    /* VINTRP */
    UINT8             vintrp_attr;
    UINT8             vintrp_chan;

    /* EXP */
    UINT8             exp_target;  /* 0..7 mrt, 8 mrtz, 9 null, 12..15 pos, 20 prim, 32..63 param */
    UINT8             exp_en;
    bool              exp_compr;
    bool              exp_done;
    bool              exp_vm;
    UINT8             exp_vsrc[4];

    /* Memory (SMEM / MUBUF / MTBUF / MIMG / DS / FLAT) */
    UINT8             sbase;       /* SGPR index of descriptor/base */
    UINT8             ssamp;       /* MIMG sampler SGPR index */
    UINT16            sampler_slot; /* Proven direct heap slot + 1 for uniform sampler waterfalls, else 0 */
    UINT8             vaddr;       /* VGPR address/coord start */
    UINT8             vdata;       /* VGPR data start */
    UINT8             vdata2;      /* DS second data VGPR */
    UINT16            soffset;     /* MUBUF/MTBUF scalar offset operand */
    INT32             offset;      /* immediate byte offset */
    UINT8             offset0;     /* DS offset0 */
    UINT8             offset1;     /* DS offset1 */
    UINT8             dmask;       /* MIMG channel mask */
    UINT8             dim;         /* MIMG dim (0=1D,1=2D,2=3D,3=Cube,4=1DArr,5=2DArr,6=2DMS,7=2DMSArr) */
    UINT8             seg;         /* FLAT segment (0=flat, 1=scratch, 2=global) */
    UINT8             tbuf_fmt;    /* MTBUF format */
    bool              idxen;
    bool              offen;
    bool              glc;
    bool              unrm;
    bool              a16;
    bool              d16;
    bool              lwe;
    bool              r128;
};

/* Decode a single instruction at code[pc] (returns number of dwords consumed, >= 1) */
UINT32 xs_gfx10_decode(const UINT32 *code, UINT32 code_dwords, UINT32 pc, struct xs_gfx10_inst *out);

/* Machine-level dataflow analysis results over decoded GFX10.3 instructions */
#define XS_LIVE_SCC           0x01u
#define XS_LIVE_VCC           0x02u
#define XS_LIVE_DST           0x04u
#define XS_LIVE_OLD_DST       0x08u
#define XS_INST_EXEC_ALL      0x10u
#define XS_INST_SBASE_UNIFORM   0x20u
#define XS_INST_SSAMP_UNIFORM   0x40u
#define XS_INST_MIMG_FLOAT_ONLY 0x80u
#define XS_INST_ORDERS_VIEWS    0x80u /* only for s_waitcnt_vscnt */

/* Destination and source fields in these encodings are padding. They
 * neither define a vector register nor consume a scalar or vector input. */
static inline bool xs_vop1_no_operands(const struct xs_gfx10_inst *in)
{
    UINT32 op;

    if (in->enc == GFX10_ENC_VOP1) op = in->op;
    else if (in->enc == GFX10_ENC_VOP3 && in->op >= 0x180u) op = in->op - 0x180u;
    else return false;
    return op == 0x00u || op == 0x1bu || op == 0x41u; /* v_nop, v_pipeflush, v_clrexcp */
}

static inline bool xs_vector_alu_wide(const struct xs_gfx10_inst *in)
{
    if (in->enc == GFX10_ENC_VOP1)
        return (in->op == 0x04u || in->op == 0x06u || in->op == 0x07u || in->op == 0x0fu
                || in->op == 0x10u || in->op == 0x15u || (in->op >= 0x16u && in->op <= 0x1du)
                || in->op == 0x2fu || in->op == 0x30u || in->op == 0x31u || in->op == 0x34u
                || in->op == 0x38u || in->op == 0x39u || in->op == 0x3au || in->op == 0x3du || in->op == 0x3eu);
    if (in->enc == GFX10_ENC_VOP3)
        return (in->op == 0x160u || in->op == 0x170u
                || in->op == 0x176u || in->op == 0x177u || in->op == 0x16du || in->op == 0x16eu
                || in->op == 0x183u || in->op == 0x186u || in->op == 0x187u
                || in->op == 0x18fu || in->op == 0x190u || in->op == 0x195u
                || (in->op >= 0x197u && in->op <= 0x19au)
                || in->op == 0x1afu || in->op == 0x1b1u || in->op == 0x1b4u
                || in->op == 0x1b8u || in->op == 0x1bcu || in->op == 0x1bdu
                || in->op == 0x252u || (in->op >= 0x264u && in->op <= 0x268u)
                || in->op == 0x285u || in->op == 0x286u || in->op == 0x287u
                || (in->op >= 0x289u && in->op <= 0x291u)
                || (in->op >= 0x2ffu && in->op <= 0x301u));
    return false;
}

struct xs_reg_live
{
    UINT64 s[2]; /* SGPR 0..105 */
    UINT64 v[4]; /* VGPR 0..255 */
    UINT32 spec; /* SCC, VCC_LO/HI, EXEC_LO/HI, M0 */
};

struct xs_analysis
{
    UINT8              *inst_flags;  /* [num_insts] XS_LIVE_* | XS_INST_* */
    struct xs_reg_live *bb_live_out; /* [num_bbs] registers live on exit from block b */
    UINT32              num_insts;
    UINT32              num_bbs;
    bool                uav_needs_coherent; /* true if barriers, atomics, or glc/slc memory ops exist */
    bool                orders_views; /* a view is written before a wait for stores or an s_barrier and one used behind it */
};

bool xs_analyze_program(const struct xs_fssm_program *prog, const struct xs_gfx10_inst *insts,
        UINT32 num_insts, const UINT32 *bb_pcs, const UINT32 *bb_first, const UINT32 *bb_end,
        UINT32 num_bbs, bool cs_mask_mode, bool exec_init_partial, bool ever_modifies_exec,
        bool allow_uniform_desc, struct xs_analysis *out);
void xs_analysis_free(struct xs_analysis *a);
bool inst_modifies_exec(const struct xs_gfx10_inst *in);
UINT32 xs_sgpr_write_range(const struct xs_gfx10_inst *in, bool wave32, UINT32 *written);
UINT32 xs_vgpr_write_range(const struct xs_gfx10_inst *in, UINT32 *written);
bool xs_find_apart_blocks(const struct xs_fssm_program *prog, const struct xs_gfx10_inst *insts, const UINT32 *bb_pcs,
        const UINT32 *bb_first, const UINT32 *bb_end, UINT32 num_bbs, bool cs_mask_mode, bool *apart);

/* True when the waves of a mesh group share nothing but the allocation request at insts[alloc], and only the
 * group's thread 0 makes that request (or withdraws it, up to insts[last_dummy]). */
bool xs_mesh_waves_independent(const struct xs_gfx10_inst *insts, UINT32 num_insts, UINT32 second_block_pc,
        UINT32 alloc, UINT32 last_dummy, bool wave32);

#define XS_SPV_OPT_FLAG_HAS_CLASS_CHECK (1u << 0)
#define XS_SPV_OPT_FLAG_PRESERVE_FP (1u << 1)

/* Pure-C in-tree SPIR-V SSA optimizer (Phase 5: mem2reg, GVN/CSE, facts, LICM, DCE, compaction) */
bool xs_spirv_optimize(UINT32 **words_inout, UINT32 *word_count_inout, UINT32 opt_flags);

/* Master legacy switch (XS_SPV_LEGACY_EMIT=1) and per-feature opt-out switches.
 * When XS_SPV_LEGACY_EMIT=1, every new optimization defaults to OFF unless that
 * specific switch is explicitly set to "1". Otherwise each switch defaults to ON
 * unless explicitly set to "0". */
static inline bool xs_spv_legacy_emit(void)
{
    const char *e = getenv("XS_SPV_LEGACY_EMIT");
    return e && !strcmp(e, "1");
}

static inline bool xs_spv_feature_on(const char *env_name)
{
    const char *e = getenv(env_name);
    if (e && e[0]) return strcmp(e, "0") != 0;
    return !xs_spv_legacy_emit();
}

static inline bool xs_spv_feature_opt_in(const char *env_name)
{
    const char *e = getenv(env_name);
    return e && e[0] && strcmp(e, "0") != 0;
}

/* ============================================================================
 * SPIR-V 1.6 Emitter & Persistent Shader Cache
 * ============================================================================ */

enum xs_spirv_gap_kind
{
    XS_GAP_UNHANDLED = 1, /* instruction dropped: result registers keep stale values */
    XS_GAP_STUB      = 2, /* placeholder semantics (e.g. BVH intersect, subroutine call) */
    XS_GAP_APPROX    = 3, /* translated with known semantic differences (e.g. MAD as FMA) */
};

/* Pseudo encoding for translator-level approximations not tied to one instruction */
#define XS_GAP_ENC_TRANSLATOR          0xf0u
#define XS_GAP_OP_LOOP_CAP             1u  /* loop bounded by its stage's iteration cap (no constant trip count proven);
                                            * count = such loops. A lane that reaches the cap leaves the program dead */
#define XS_GAP_OP_ZERO_BUF_READ        2u  /* buffer read, descriptor provenance unknown: returns 0 */
#define XS_GAP_OP_ZERO_BUF_WRITE       3u  /* buffer write dropped */
#define XS_GAP_OP_ZERO_BUF_ATOMIC      4u  /* buffer atomic dropped */
#define XS_GAP_OP_UNKNOWN_IMAGE        5u  /* image descriptor provenance unknown: heap slot 0 used */
#define XS_GAP_OP_MESH_GROUP_LIMIT     6u  /* mesh group over 128 threads: group cut to 128, threads past it never run */

struct xs_spirv_gap
{
    UINT8  kind;      /* enum xs_spirv_gap_kind */
    UINT8  enc;       /* enum gfx10_enc or XS_GAP_ENC_TRANSLATOR */
    UINT16 op;
    UINT32 first_pc;  /* dword PC of the first occurrence */
    UINT32 count;
};

#define XS_SPIRV_MAX_GAPS 32

struct xs_spirv_result
{
    UINT32 *words;
    UINT32  word_count;
    /* Translation report */
    struct xs_spirv_gap gaps[XS_SPIRV_MAX_GAPS];
    UINT32  gap_count;
    UINT32  unhandled_total;  /* number of UNHANDLED gap occurrences */
    UINT32  num_insts;
    UINT32  num_loops;
    UINT32  local_size;       /* CS/MS workgroup invocations */
    UINT32  mesh_out_bytes;   /* MS: per-vertex output bytes x max vertices */
    /* static descriptor-table accesses: (root slot << 24) | (descriptor offset << 4) | prov kind */
    UINT32  table_acc[64];
    UINT32  table_acc_count;
};

extern __thread UINT32 xs_cur_shader_tag; /* container bytes 4..7 of the shader being translated */
bool xs_shader_diag_enabled(UINT32 tag);
bool xs_shader_capture_vertices(UINT32 tag);
bool xs_null_page_probe_enabled(void);
struct xs_primitive_probe
{
    UINT32 base_sgpr;
    UINT32 draw_sgpr;
};

/* A mesh pipeline without a task stage. Record words use the ordinary
 * host push-constant layout, including descriptor-table bases. The raw
 * root SRV at binding zero comes from the per-draw view or bounded address. */
struct xs_mesh_batch_shader
{
    UINT32 descriptor_set;
    UINT32 index_location;
    UINT32 record_dwords;
    bool shared_root_view;
    bool addresses;
    UINT32 address_offset;
};

bool xs_spirv_compile_mesh_batch(const struct xs_fssm_program *prog, const struct xs_root_sig *rs,
        UINT32 a8_rt_mask, const struct xs_mesh_batch_shader *batch, struct xs_spirv_result *out);

#define XS_COMPUTE_BATCH_GROUP_BITS 11u
#define XS_COMPUTE_BATCH_GROUPS (1u << XS_COMPUTE_BATCH_GROUP_BITS)
#define XS_COMPUTE_BATCH_COORD_BITS 13u
#define XS_COMPUTE_BATCH_WIDTH_BITS 4u
#define XS_COMPUTE_BATCH_RECORD_SHIFT (XS_COMPUTE_BATCH_COORD_BITS + 2 * XS_COMPUTE_BATCH_WIDTH_BITS)
#define XS_COMPUTE_GROUP_ID_YZ (3u << 8)
C_ASSERT(XS_COMPUTE_BATCH_RECORD_SHIFT + XS_COMPUTE_BATCH_GROUP_BITS == 32);
bool xs_spirv_compile_compute_batch(const struct xs_fssm_program *prog, const struct xs_root_sig *rs,
        UINT32 a8_rt_mask, struct xs_spirv_result *out);

bool xs_spirv_compile_fssm(const struct xs_fssm_program *prog, const struct xs_root_sig *rs,
        UINT32 a8_rt_mask, struct xs_spirv_result *out);
bool xs_spirv_compile_fssm_probe(const struct xs_fssm_program *prog, const struct xs_root_sig *rs,
        UINT32 a8_rt_mask, const struct xs_primitive_probe *probe, struct xs_spirv_result *out);
bool xs_spirv_build_rectlist_gs(const struct xs_fssm_program *vs_prog,
        const struct xs_fssm_program *ps_prog, struct xs_spirv_result *out);
bool xs_spirv_build_indirect_clamp_cs(struct xs_spirv_result *out);
bool xs_spirv_build_indirect_initializer_cs(struct xs_spirv_result *out);
bool xs_spirv_build_indirect_job_cs(struct xs_spirv_result *out, bool two_sources);
bool xs_spirv_build_detile_cs(struct xs_spirv_result *out);
/* Sparse scatter records encode one bit per byte in the high nibble of
 * the destination dword index, followed by the captured dword. */
#define XS_SPARSE_PATCH_WORD_BITS 28u
#define XS_INDIRECT_JOB_SECOND_SOURCE (1u << 31)
#define XS_INDIRECT_DOMAIN_MESH 4u /* Private GPU argument conversion, not a guest signature type. */
bool xs_spirv_build_sparse_scatter_cs(struct xs_spirv_result *out);
bool xs_spirv_build_linear_upload_cs(struct xs_spirv_result *out);
bool xs_spirv_build_watch_scatter_cs(struct xs_spirv_result *out, bool vector, bool pairs);
bool xs_spirv_build_depth_plane_vs(struct xs_spirv_result *out);
bool xs_spirv_build_depth_plane_ps(bool is_u16, struct xs_spirv_result *out);

/* High-level cached compiler entry points used by xs_pso_materialize() */
void xs_capture_used_compute(struct xs_pso *pso);
void xs_capture_observed_pso(struct xs_pso *pso);
LONG xs_capture_guest_pso(struct xs_pso *pso);
bool xs_shader_compile_stage(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, void **spirv_out, SIZE_T *spirv_size_out);
bool xs_shader_compile_stage_ex(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 a8_rt_mask, void **spirv_out, SIZE_T *spirv_size_out);
bool xs_shader_compile_compute_batch(const void *bytecode, SIZE_T size, const struct xs_root_sig *rs,
        UINT32 flags, void **spirv_out, SIZE_T *spirv_size_out, bool *xyz_out);
bool xs_shader_compile_mesh_batch(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 flags, const struct xs_mesh_batch_shader *batch,
        void **spirv_out, SIZE_T *spirv_size_out);
enum xs_indirect_access
{
    XS_INDIRECT_TEXEL,
    XS_INDIRECT_SSBO,
    XS_INDIRECT_ADDRESS,
    XS_INDIRECT_DOMAIN,
};
bool xs_indirect_stage_read_only(const void *code, SIZE_T bytes, enum xs_indirect_access access);

/* Translation outcome for PSO bookkeeping (XS_STRICT) */
struct xs_shader_info
{
    bool   translated;      /* went through the FSSM translator (not a cache hit / PC DXBC) */
    bool   unsafe;          /* has UNHANDLED gaps */
    UINT32 unhandled_total;
    UINT32 gap_count;
    UINT32 table_acc[64];
    UINT32 table_acc_count;
};

bool xs_shader_compile_stage_info(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 a8_rt_mask, const struct xs_primitive_probe *probe,
        void **spirv_out, SIZE_T *spirv_size_out,
        struct xs_shader_info *info);

bool xs_shader_build_rectlist_gs(const void *vs_bytecode, SIZE_T vs_size,
        const void *ps_bytecode, SIZE_T ps_size, void **gs_spirv_out, SIZE_T *gs_spirv_size_out);

/* Used-PSO preload index & disk shader cache probe (shader_cache.c) */
bool xs_used_pso_has_index(void);
bool xs_used_pso_lookup(UINT64 k0, UINT64 k1);
void xs_used_pso_record(UINT64 k0, UINT64 k1);
bool xs_shader_disk_cache_has(const void *bytecode, SIZE_T size, enum xs_hw_stage stage,
        const struct xs_root_sig *rs, UINT32 a8_rt_mask);

#endif /* __WINE_D3D12_XS_SHADER_PRIVATE_H */

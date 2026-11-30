/*
 * Xbox Series X|S Scarlett RDNA2 (FSSM) -> Vulkan SPIR-V 1.3/1.4 Binary Compiler
 * 100% pure C, in-tree inside dlls/d3d12_xs (zero external compiler dependencies)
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
#include "spirv.h"
#include "GLSL.std.450.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

/* SPV_EXT_mesh_shader constants (in case spirv.h predates EXT_mesh_shader) */
#ifndef SpvCapabilityMeshShadingEXT
#define SpvCapabilityMeshShadingEXT 5283u
#endif
#ifndef SpvExecutionModelMeshEXT
#define SpvExecutionModelMeshEXT 5365u
#endif
#ifndef SpvExecutionModeOutputPrimitivesEXT
#define SpvExecutionModeOutputPrimitivesEXT 5270u
#endif
#ifndef SpvExecutionModeOutputTrianglesEXT
#define SpvExecutionModeOutputTrianglesEXT 5298u
#endif
#ifndef SpvBuiltInPrimitiveTriangleIndicesEXT
#define SpvBuiltInPrimitiveTriangleIndicesEXT 5294u
#endif
#ifndef SpvOpSetMeshOutputsEXT
#define SpvOpSetMeshOutputsEXT 5295u
#endif
#ifndef SpvDecorationPerPrimitiveEXT
#define SpvDecorationPerPrimitiveEXT 5271u
#endif
#ifndef SpvDecorationNonUniform
#define SpvDecorationNonUniform 5300u
#endif
#ifndef SpvCapabilityUniformBufferArrayDynamicIndexing
#define SpvCapabilityUniformBufferArrayDynamicIndexing 28u
#endif
#ifndef SpvCapabilitySampledImageArrayDynamicIndexing
#define SpvCapabilitySampledImageArrayDynamicIndexing 29u
#endif
#ifndef SpvCapabilityStorageImageArrayDynamicIndexing
#define SpvCapabilityStorageImageArrayDynamicIndexing 31u
#endif
#ifndef SpvCapabilityRuntimeDescriptorArray
#define SpvCapabilityRuntimeDescriptorArray 5302u
#endif
#ifndef SpvCapabilityShaderNonUniform
#define SpvCapabilityShaderNonUniform 5301u
#endif
#ifndef SpvCapabilityUniformTexelBufferArrayDynamicIndexing
#define SpvCapabilityUniformTexelBufferArrayDynamicIndexing 5304u
#endif
#ifndef SpvCapabilityStorageTexelBufferArrayDynamicIndexing
#define SpvCapabilityStorageTexelBufferArrayDynamicIndexing 5305u
#endif
#ifndef SpvCapabilityUniformBufferArrayNonUniformIndexing
#define SpvCapabilityUniformBufferArrayNonUniformIndexing 5306u
#endif
#ifndef SpvCapabilitySampledImageArrayNonUniformIndexing
#define SpvCapabilitySampledImageArrayNonUniformIndexing 5307u
#endif
#ifndef SpvCapabilityStorageImageArrayNonUniformIndexing
#define SpvCapabilityStorageImageArrayNonUniformIndexing 5309u
#endif
#ifndef SpvCapabilityUniformTexelBufferArrayNonUniformIndexing
#define SpvCapabilityUniformTexelBufferArrayNonUniformIndexing 5311u
#endif
#ifndef SpvCapabilityStorageTexelBufferArrayNonUniformIndexing
#define SpvCapabilityStorageTexelBufferArrayNonUniformIndexing 5312u
#endif

/* ============================================================================
 * Dynamic SPIR-V Word Buffer
 * ============================================================================ */

struct spv_buf
{
    UINT32 *data;
    UINT32  count;
    UINT32  cap;
};

static bool spv_buf_reserve(struct spv_buf *b, UINT32 extra)
{
    UINT32 need = b->count + extra;
    if (need <= b->cap) return true;
    {
        UINT32 ncap = b->cap ? b->cap * 2u : 256u;
        UINT32 *nd;
        while (ncap < need) ncap *= 2u;
        nd = b->data ? HeapReAlloc(GetProcessHeap(), 0, b->data, ncap * sizeof(UINT32))
                     : HeapAlloc(GetProcessHeap(), 0, ncap * sizeof(UINT32));
        if (!nd) return false;
        b->data = nd;
        b->cap = ncap;
    }
    return true;
}

static void spv_put(struct spv_buf *b, UINT32 w)
{
    if (spv_buf_reserve(b, 1)) b->data[b->count++] = w;
}

static void spv_op(struct spv_buf *b, UINT32 opcode, UINT32 word_count)
{
    spv_put(b, (word_count << 16) | (opcode & 0xffffu));
}

static void spv_op_str(struct spv_buf *b, UINT32 opcode, UINT32 prefix_words,
        const UINT32 *prefix, const char *str)
{
    UINT32 slen = (UINT32)strlen(str) + 1;
    UINT32 swords = (slen + 3u) / 4u;
    UINT32 i;
    spv_op(b, opcode, 1u + prefix_words + swords);
    for (i = 0; i < prefix_words; ++i) spv_put(b, prefix[i]);
    for (i = 0; i < swords; ++i)
    {
        UINT32 w = 0;
        UINT32 j;
        for (j = 0; j < 4; ++j)
        {
            UINT32 idx = i * 4 + j;
            if (idx < slen) w |= ((UINT32)(BYTE)str[idx]) << (j * 8);
        }
        spv_put(b, w);
    }
}

static void spv_buf_free(struct spv_buf *b)
{
    if (b->data) HeapFree(GetProcessHeap(), 0, b->data);
    b->data = NULL;
    b->count = b->cap = 0;
}

/* ============================================================================
 * SGPR Provenance & Compiler Context
 * ============================================================================ */

enum prov_kind
{
    PROV_NONE = 0,
    PROV_ROOT_SRV,      /* Root descriptor SRV: set=root_desc_set, binding=vk_binding */
    PROV_ROOT_UAV,      /* Root descriptor UAV: set=root_desc_set, binding=vk_binding */
    PROV_ROOT_CBV,      /* Root descriptor CBV: set=root_desc_set, binding=vk_binding */
    PROV_DESC_TABLE,    /* Descriptor table base: pc_table_idx + base_dwords */
    PROV_HEAP_SRV,      /* Heap descriptor (mutable set): heap_idx_var or const_idx */
    PROV_HEAP_UAV,      /* Heap descriptor (mutable set): heap_idx_var or const_idx */
    PROV_HEAP_CBV,      /* Heap descriptor (mutable set): heap_idx_var or const_idx */
    PROV_HEAP_SAMPLER,  /* Sampler heap descriptor: heap_idx_var or const_idx */
    PROV_RES_HEAP_BASE, /* Direct ResourceDescriptorHeap base */
    PROV_SMP_HEAP_BASE, /* Direct SamplerDescriptorHeap base */
    PROV_STATIC_SAMPLER,/* Static sampler binding */
};

struct sgpr_prov
{
    enum prov_kind kind;
    UINT32         set;
    UINT32         binding;
    UINT32         root_slot;
    UINT32         pc_table_idx;
    UINT32         static_offset_descs;
    UINT32         dyn_idx_var; /* OpVariable Function uint holding dynamic heap index, or 0 */
    UINT32         stride_bytes;
};

#define MAX_SPV_CONSTS 512
#define MAX_SPV_IFACE  64
#define MAX_SGPRS      106
#define MAX_VGPRS      256
#define MAX_INSTS      16384
#define MAX_BLOCKS     2048

struct spv_const_entry
{
    UINT32 type_id;
    UINT32 val;
    UINT32 id;
};

struct spv_root_var
{
    bool   used;
    UINT32 var_id;
    UINT32 type_kind; /* 0=SRV texelbuf, 1=UAV texelbuf, 2=CBV uniform */
};

struct spv_ctx
{
    const struct xs_fssm_program *prog;
    const struct xs_root_sig     *rs;

    UINT32 next_id;
    struct spv_buf sec_caps;
    struct spv_buf sec_entry;
    struct spv_buf sec_decor;
    struct spv_buf sec_types;
    struct spv_buf sec_locals;
    struct spv_buf sec_body;

    UINT32 glsl_ext_id;
    UINT32 main_fn_id;

    /* Core cached types */
    UINT32 t_void, t_fn_void, t_bool, t_u32, t_i32, t_f32;
    UINT32 t_v2f32, t_v3f32, t_v4f32, t_v2u32, t_v3u32, t_v4u32, t_v4i32;
    UINT32 t_ptr_fn_u32, t_ptr_fn_bool;
    UINT32 t_ptr_in_f32, t_ptr_in_v4f32, t_ptr_in_u32, t_ptr_in_v3u32, t_ptr_in_bool;
    UINT32 t_ptr_out_f32, t_ptr_out_v4f32, t_ptr_out_v4u32, t_ptr_out_v4i32;

    /* Image / sampler / buffer types (allocated lazily on demand) */
    UINT32 t_img_buf_srv, t_ptr_uc_img_buf_srv;
    UINT32 t_img_buf_uav, t_ptr_uc_img_buf_uav;
    UINT32 t_img_2d_srv, t_ptr_uc_img_2d_srv, t_sampled_img_2d;
    UINT32 t_img_2d_uav, t_ptr_uc_img_2d_uav;
    UINT32 t_sampler, t_ptr_uc_sampler;
    UINT32 t_cbv_struct, t_ptr_unif_cbv, t_ptr_unif_u32;

    /* Runtime descriptor arrays (mutable heap + sampler heap, created lazily) */
    UINT32 var_heap_cbv;
    UINT32 var_heap_buf_srv;
    UINT32 var_heap_buf_uav;
    UINT32 var_heap_tex2d_srv;
    UINT32 var_heap_tex2d_uav;
    UINT32 var_heap_sampler;
    UINT32 var_static_samplers[16];
    bool   used_descriptor_indexing;
    bool   used_subgroup_ops;
    bool   used_image_buffer;

    /* Push constant block */
    UINT32 var_pc;
    UINT32 pc_num_dwords;
    UINT32 t_ptr_pc_u32;

    /* Root descriptor variables (Set root_desc_set, Binding 0..15) */
    struct spv_root_var root_vars[16];

    /* Built-in & stage I/O variables */
    UINT32 var_gl_position;
    UINT32 var_vertex_id;
    UINT32 var_instance_id;
    UINT32 var_frag_coord;
    UINT32 var_front_facing;
    UINT32 var_frag_depth;
    UINT32 var_workgroup_id;
    UINT32 var_local_id;
    UINT32 var_local_index;
    UINT32 var_subgroup_lane_id;
    UINT32 var_mesh_prim_indices;

    UINT32 var_vs_in[XS_MAX_SIG_ELEMS];
    UINT32 var_vs_out[XS_MAX_SIG_ELEMS];
    UINT32 var_ps_in[XS_MAX_SIG_ELEMS];
    UINT32 var_ps_out[8];
    UINT32 ps_out_comp_type[8]; /* XS_COMP_* */
    UINT32 ps_out_type_id[8];

    /* EntryPoint interface list */
    UINT32 iface_vars[MAX_SPV_IFACE];
    UINT32 iface_count;

    /* Function-scope register file (SSA-promoted by NVIDIA PTX compiler) */
    UINT32 s_var[MAX_SGPRS]; /* u32 per SGPR */
    UINT32 v_var[MAX_VGPRS]; /* u32 per VGPR */
    UINT32 scc_var;          /* bool */
    UINT32 vcc_var;          /* bool (per-lane VCC) */
    UINT32 exec_var;         /* bool (per-lane EXEC) */
    UINT32 m0_var;           /* u32 */
    UINT32 pc_var;           /* u32 (block index for multi-block switch) */
    UINT32 lds_var;          /* Workgroup u32[] */
    UINT32 lds_dwords;
    UINT32 t_ptr_wg_u32;

    struct sgpr_prov prov[MAX_SGPRS];

    /* Deduplicated constants */
    struct spv_const_entry consts[MAX_SPV_CONSTS];
    UINT32 const_count;
    UINT32 c_true, c_false;

    /* Derived vkd3d set layout */
    UINT32 vk_set_count;
    UINT32 root_desc_set;
    UINT32 static_samp_set;
    UINT32 sampler_heap_set;
    UINT32 mutable_heap_set;
    UINT32 desc_table_pc_word_off;

    /* Control flow tracking */
    UINT32 num_vgpr_alloc;
    UINT32 num_sgpr_alloc;
    bool   is_multi_block;
    UINT32 switch_merge_lbl;
};

static UINT32 alloc_id(struct spv_ctx *c) { return c->next_id++; }

static void add_iface(struct spv_ctx *c, UINT32 var_id)
{
    UINT32 i;
    if (!var_id) return;
    for (i = 0; i < c->iface_count; ++i)
        if (c->iface_vars[i] == var_id) return;
    if (c->iface_count < MAX_SPV_IFACE)
        c->iface_vars[c->iface_count++] = var_id;
}

static void add_cap(struct spv_ctx *c, UINT32 cap)
{
    spv_op(&c->sec_caps, SpvOpCapability, 2);
    spv_put(&c->sec_caps, cap);
}

static void add_ext(struct spv_ctx *c, const char *name)
{
    spv_op_str(&c->sec_caps, SpvOpExtension, 0, NULL, name);
}

static void add_decor(struct spv_ctx *c, UINT32 target, UINT32 decor)
{
    spv_op(&c->sec_decor, SpvOpDecorate, 3);
    spv_put(&c->sec_decor, target);
    spv_put(&c->sec_decor, decor);
}

static void add_decor1(struct spv_ctx *c, UINT32 target, UINT32 decor, UINT32 arg)
{
    spv_op(&c->sec_decor, SpvOpDecorate, 4);
    spv_put(&c->sec_decor, target);
    spv_put(&c->sec_decor, decor);
    spv_put(&c->sec_decor, arg);
}

static void add_mem_decor1(struct spv_ctx *c, UINT32 st, UINT32 mem, UINT32 decor, UINT32 arg)
{
    spv_op(&c->sec_decor, SpvOpMemberDecorate, 5);
    spv_put(&c->sec_decor, st);
    spv_put(&c->sec_decor, mem);
    spv_put(&c->sec_decor, decor);
    spv_put(&c->sec_decor, arg);
}

static UINT32 const_u32(struct spv_ctx *c, UINT32 val)
{
    UINT32 i, id;
    for (i = 0; i < c->const_count; ++i)
        if (c->consts[i].type_id == c->t_u32 && c->consts[i].val == val)
            return c->consts[i].id;
    id = alloc_id(c);
    spv_op(&c->sec_types, SpvOpConstant, 4);
    spv_put(&c->sec_types, c->t_u32);
    spv_put(&c->sec_types, id);
    spv_put(&c->sec_types, val);
    if (c->const_count < MAX_SPV_CONSTS)
    {
        c->consts[c->const_count].type_id = c->t_u32;
        c->consts[c->const_count].val = val;
        c->consts[c->const_count].id = id;
        c->const_count++;
    }
    return id;
}

static UINT32 const_f32_bits(struct spv_ctx *c, UINT32 bits)
{
    UINT32 i, id;
    for (i = 0; i < c->const_count; ++i)
        if (c->consts[i].type_id == c->t_f32 && c->consts[i].val == bits)
            return c->consts[i].id;
    id = alloc_id(c);
    spv_op(&c->sec_types, SpvOpConstant, 4);
    spv_put(&c->sec_types, c->t_f32);
    spv_put(&c->sec_types, id);
    spv_put(&c->sec_types, bits);
    if (c->const_count < MAX_SPV_CONSTS)
    {
        c->consts[c->const_count].type_id = c->t_f32;
        c->consts[c->const_count].val = bits;
        c->consts[c->const_count].id = id;
        c->const_count++;
    }
    return id;
}

static UINT32 emit_unop(struct spv_ctx *c, UINT32 op, UINT32 tid, UINT32 a)
{
    UINT32 id = alloc_id(c);
    spv_op(&c->sec_body, op, 4);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, a);
    return id;
}

static UINT32 emit_binop(struct spv_ctx *c, UINT32 op, UINT32 tid, UINT32 a, UINT32 b)
{
    UINT32 id = alloc_id(c);
    spv_op(&c->sec_body, op, 5);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, a);
    spv_put(&c->sec_body, b);
    return id;
}

static UINT32 emit_triop(struct spv_ctx *c, UINT32 op, UINT32 tid, UINT32 a, UINT32 b, UINT32 d)
{
    UINT32 id = alloc_id(c);
    spv_op(&c->sec_body, op, 6);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, a);
    spv_put(&c->sec_body, b);
    spv_put(&c->sec_body, d);
    return id;
}

static UINT32 emit_glsl1(struct spv_ctx *c, UINT32 inst, UINT32 tid, UINT32 a)
{
    UINT32 id = alloc_id(c);
    spv_op(&c->sec_body, SpvOpExtInst, 6);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, c->glsl_ext_id);
    spv_put(&c->sec_body, inst);
    spv_put(&c->sec_body, a);
    return id;
}

static UINT32 emit_glsl2(struct spv_ctx *c, UINT32 inst, UINT32 tid, UINT32 a, UINT32 b)
{
    UINT32 id = alloc_id(c);
    spv_op(&c->sec_body, SpvOpExtInst, 7);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, c->glsl_ext_id);
    spv_put(&c->sec_body, inst);
    spv_put(&c->sec_body, a);
    spv_put(&c->sec_body, b);
    return id;
}

static UINT32 emit_glsl3(struct spv_ctx *c, UINT32 inst, UINT32 tid, UINT32 a, UINT32 b, UINT32 d)
{
    UINT32 id = alloc_id(c);
    spv_op(&c->sec_body, SpvOpExtInst, 8);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, c->glsl_ext_id);
    spv_put(&c->sec_body, inst);
    spv_put(&c->sec_body, a);
    spv_put(&c->sec_body, b);
    spv_put(&c->sec_body, d);
    return id;
}

static UINT32 emit_load(struct spv_ctx *c, UINT32 tid, UINT32 ptr)
{
    return emit_unop(c, SpvOpLoad, tid, ptr);
}

static void emit_store(struct spv_ctx *c, UINT32 ptr, UINT32 val)
{
    spv_op(&c->sec_body, SpvOpStore, 3);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, val);
}

static UINT32 emit_extract(struct spv_ctx *c, UINT32 tid, UINT32 comp, UINT32 idx)
{
    UINT32 id = alloc_id(c);
    spv_op(&c->sec_body, SpvOpCompositeExtract, 5);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, comp);
    spv_put(&c->sec_body, idx);
    return id;
}

static UINT32 emit_bitcast(struct spv_ctx *c, UINT32 tid, UINT32 val)
{
    return emit_unop(c, SpvOpBitcast, tid, val);
}

static UINT32 alloc_fn_var(struct spv_ctx *c, UINT32 ptr_tid, UINT32 init_id)
{
    UINT32 id = alloc_id(c);
    if (init_id)
    {
        spv_op(&c->sec_locals, SpvOpVariable, 5);
        spv_put(&c->sec_locals, ptr_tid);
        spv_put(&c->sec_locals, id);
        spv_put(&c->sec_locals, SpvStorageClassFunction);
        spv_put(&c->sec_locals, init_id);
    }
    else
    {
        spv_op(&c->sec_locals, SpvOpVariable, 4);
        spv_put(&c->sec_locals, ptr_tid);
        spv_put(&c->sec_locals, id);
        spv_put(&c->sec_locals, SpvStorageClassFunction);
    }
    return id;
}

/* Lazy register variable allocation (keeps SPIR-V minimal and clean!) */
static UINT32 get_s_var(struct spv_ctx *c, UINT32 idx)
{
    if (idx >= MAX_SGPRS) idx = MAX_SGPRS - 1;
    if (!c->s_var[idx]) c->s_var[idx] = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
    return c->s_var[idx];
}

static UINT32 get_v_var(struct spv_ctx *c, UINT32 idx)
{
    if (idx >= MAX_VGPRS) idx = MAX_VGPRS - 1;
    if (!c->v_var[idx]) c->v_var[idx] = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
    return c->v_var[idx];
}

static UINT32 rd_s_u32(struct spv_ctx *c, UINT32 idx) { return emit_load(c, c->t_u32, get_s_var(c, idx)); }
static UINT32 rd_v_u32(struct spv_ctx *c, UINT32 idx) { return emit_load(c, c->t_u32, get_v_var(c, idx)); }
static void wr_s_u32(struct spv_ctx *c, UINT32 idx, UINT32 val)
{
    if (idx == GFX10_OP_NULL) return;
    if (idx == GFX10_OP_M0) { emit_store(c, c->m0_var, val); return; }
    if (idx == GFX10_OP_VCC_LO)
    {
        emit_store(c, c->vcc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, val, const_u32(c, 0)));
        return;
    }
    if (idx == GFX10_OP_EXEC_LO)
    {
        emit_store(c, c->exec_var, emit_binop(c, SpvOpINotEqual, c->t_bool, val, const_u32(c, 0)));
        return;
    }
    if (idx < MAX_SGPRS) emit_store(c, get_s_var(c, idx), val);
}

static void wr_v_u32(struct spv_ctx *c, UINT32 idx, UINT32 val)
{
    UINT32 old, ex, sel;
    if (idx >= MAX_VGPRS) return;
    /* Masked write under per-lane EXEC! */
    old = rd_v_u32(c, idx);
    ex  = emit_load(c, c->t_bool, c->exec_var);
    sel = emit_triop(c, SpvOpSelect, c->t_u32, ex, val, old);
    emit_store(c, get_v_var(c, idx), sel);
}

static void wr_v_f32(struct spv_ctx *c, UINT32 idx, UINT32 fval)
{
    wr_v_u32(c, idx, emit_bitcast(c, c->t_u32, fval));
}

/* Decode any 9-bit RDNA2 operand into a SPIR-V u32 value ID */
static UINT32 rd_op_u32(struct spv_ctx *c, UINT16 op, UINT32 lit)
{
    if (op < MAX_SGPRS) return rd_s_u32(c, op);
    if (op == GFX10_OP_VCC_LO)
        return emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->vcc_var), const_u32(c, 1), const_u32(c, 0));
    if (op == GFX10_OP_EXEC_LO)
        return emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->exec_var), const_u32(c, 1), const_u32(c, 0));
    if (op == GFX10_OP_M0) return emit_load(c, c->t_u32, c->m0_var);
    if (op == GFX10_OP_NULL || op == GFX10_OP_VCC_HI || op == GFX10_OP_EXEC_HI) return const_u32(c, 0);
    if (op >= 128 && op <= 192) return const_u32(c, (UINT32)(op - 128));
    if (op >= 193 && op <= 208) return const_u32(c, (UINT32)(-(INT32)(op - 192)));
    if (op == 240) return const_u32(c, 0x3f000000u); /* 0.5f */
    if (op == 241) return const_u32(c, 0xbf000000u); /* -0.5f */
    if (op == 242) return const_u32(c, 0x3f800000u); /* 1.0f */
    if (op == 243) return const_u32(c, 0xbf800000u); /* -1.0f */
    if (op == 244) return const_u32(c, 0x40000000u); /* 2.0f */
    if (op == 245) return const_u32(c, 0xc0000000u); /* -2.0f */
    if (op == 246) return const_u32(c, 0x40800000u); /* 4.0f */
    if (op == 247) return const_u32(c, 0xc0800000u); /* -4.0f */
    if (op == 248) return const_u32(c, 0x3e22f983u); /* 1/(2*pi) */
    if (op == GFX10_OP_SCC)
        return emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->scc_var), const_u32(c, 1), const_u32(c, 0));
    if (op == GFX10_OP_LITERAL) return const_u32(c, lit);
    if (op >= GFX10_OP_VGPR0 && op < GFX10_OP_VGPR0 + MAX_VGPRS)
        return rd_v_u32(c, op - GFX10_OP_VGPR0);
    return const_u32(c, 0);
}

static UINT32 rd_op_f32(struct spv_ctx *c, UINT16 op, UINT32 lit, bool abs_f, bool neg_f)
{
    UINT32 f = emit_bitcast(c, c->t_f32, rd_op_u32(c, op, lit));
    if (abs_f) f = emit_glsl1(c, GLSLstd450FAbs, c->t_f32, f);
    if (neg_f) f = emit_unop(c, SpvOpFNegate, c->t_f32, f);
    return f;
}

static UINT32 apply_f32_omod_clamp(struct spv_ctx *c, UINT32 f, UINT8 omod, bool clamp)
{
    if (omod == 1) f = emit_binop(c, SpvOpFMul, c->t_f32, f, const_f32_bits(c, 0x40000000u));
    else if (omod == 2) f = emit_binop(c, SpvOpFMul, c->t_f32, f, const_f32_bits(c, 0x40800000u));
    else if (omod == 3) f = emit_binop(c, SpvOpFMul, c->t_f32, f, const_f32_bits(c, 0x3f000000u));
    if (clamp) f = emit_glsl3(c, GLSLstd450FClamp, c->t_f32, f, const_f32_bits(c, 0), const_f32_bits(c, 0x3f800000u));
    return f;
}

/* ============================================================================
 * Lazy Vulkan Descriptor & Push-Constant Binding Allocation (matches libs/vkd3d!)
 * ============================================================================ */

static void ensure_img_buf_srv_type(struct spv_ctx *c)
{
    if (c->t_img_buf_srv) return;
    c->used_image_buffer = true;
    c->t_img_buf_srv = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_buf_srv);
    spv_put(&c->sec_types, c->t_u32);
    spv_put(&c->sec_types, SpvDimBuffer);
    spv_put(&c->sec_types, 0); /* Depth */
    spv_put(&c->sec_types, 0); /* Arrayed */
    spv_put(&c->sec_types, 0); /* MS */
    spv_put(&c->sec_types, 1); /* Sampled=1 (UniformTexelBuffer) */
    spv_put(&c->sec_types, SpvImageFormatUnknown);

    c->t_ptr_uc_img_buf_srv = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_buf_srv);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_buf_srv);
}

static void ensure_img_buf_uav_type(struct spv_ctx *c)
{
    if (c->t_img_buf_uav) return;
    c->used_image_buffer = true;
    c->t_img_buf_uav = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_buf_uav);
    spv_put(&c->sec_types, c->t_u32);
    spv_put(&c->sec_types, SpvDimBuffer);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 2); /* Sampled=2 (StorageTexelBuffer) */
    spv_put(&c->sec_types, SpvImageFormatR32ui);

    c->t_ptr_uc_img_buf_uav = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_buf_uav);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_buf_uav);
}

static void ensure_img_2d_types(struct spv_ctx *c)
{
    if (c->t_img_2d_srv) return;
    c->t_img_2d_srv = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_2d_srv);
    spv_put(&c->sec_types, c->t_f32);
    spv_put(&c->sec_types, SpvDim2D);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 1);
    spv_put(&c->sec_types, SpvImageFormatUnknown);

    c->t_ptr_uc_img_2d_srv = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_2d_srv);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_2d_srv);

    c->t_sampler = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeSampler, 2);
    spv_put(&c->sec_types, c->t_sampler);

    c->t_ptr_uc_sampler = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_sampler);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_sampler);

    c->t_sampled_img_2d = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeSampledImage, 3);
    spv_put(&c->sec_types, c->t_sampled_img_2d);
    spv_put(&c->sec_types, c->t_img_2d_srv);

    c->t_img_2d_uav = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_2d_uav);
    spv_put(&c->sec_types, c->t_f32);
    spv_put(&c->sec_types, SpvDim2D);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 2);
    spv_put(&c->sec_types, SpvImageFormatRgba32f);

    c->t_ptr_uc_img_2d_uav = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_2d_uav);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_2d_uav);
}

static void ensure_cbv_type(struct spv_ctx *c)
{
    UINT32 t_arr, c_4096;
    if (c->t_cbv_struct) return;
    /* Vulkan std140 UBO layout: v4uint[4096] with ArrayStride 16 (64 KiB max D3D12 CBV) */
    c_4096 = const_u32(c, 4096);
    t_arr = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeArray, 4);
    spv_put(&c->sec_types, t_arr);
    spv_put(&c->sec_types, c->t_v4u32);
    spv_put(&c->sec_types, c_4096);
    add_decor1(c, t_arr, SpvDecorationArrayStride, 16);

    c->t_cbv_struct = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeStruct, 3);
    spv_put(&c->sec_types, c->t_cbv_struct);
    spv_put(&c->sec_types, t_arr);
    add_decor(c, c->t_cbv_struct, SpvDecorationBlock);
    add_mem_decor1(c, c->t_cbv_struct, 0, SpvDecorationOffset, 0);

    c->t_ptr_unif_cbv = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_unif_cbv);
    spv_put(&c->sec_types, SpvStorageClassUniform);
    spv_put(&c->sec_types, c->t_cbv_struct);

    c->t_ptr_unif_u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_unif_u32);
    spv_put(&c->sec_types, SpvStorageClassUniform);
    spv_put(&c->sec_types, c->t_u32);
}

static UINT32 ensure_heap_cbv_array(struct spv_ctx *c)
{
    UINT32 t_rta, t_ptr;
    if (c->var_heap_cbv) return c->var_heap_cbv;
    ensure_cbv_type(c);
    c->used_descriptor_indexing = true;

    t_rta = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeRuntimeArray, 3);
    spv_put(&c->sec_types, t_rta);
    spv_put(&c->sec_types, c->t_cbv_struct);

    t_ptr = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, t_ptr);
    spv_put(&c->sec_types, SpvStorageClassUniform);
    spv_put(&c->sec_types, t_rta);

    c->var_heap_cbv = alloc_id(c);
    spv_op(&c->sec_types, SpvOpVariable, 4);
    spv_put(&c->sec_types, t_ptr);
    spv_put(&c->sec_types, c->var_heap_cbv);
    spv_put(&c->sec_types, SpvStorageClassUniform);
    add_decor1(c, c->var_heap_cbv, SpvDecorationDescriptorSet, c->mutable_heap_set);
    add_decor1(c, c->var_heap_cbv, SpvDecorationBinding, 0);
    return c->var_heap_cbv;
}

static UINT32 ensure_static_sampler(struct spv_ctx *c, UINT32 binding)
{
    UINT32 var_id;
    if (binding >= 16) binding = 0;
    if (c->var_static_samplers[binding]) return c->var_static_samplers[binding];
    ensure_img_2d_types(c);

    var_id = alloc_id(c);
    spv_op(&c->sec_types, SpvOpVariable, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_sampler);
    spv_put(&c->sec_types, var_id);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    add_decor1(c, var_id, SpvDecorationDescriptorSet, c->static_samp_set);
    add_decor1(c, var_id, SpvDecorationBinding, binding);
    c->var_static_samplers[binding] = var_id;
    return var_id;
}

static enum prov_kind resolve_table_desc_kind(const struct spv_ctx *c, UINT32 root_slot, UINT32 desc_off_descs,
        bool is_smem_4dw)
{
    UINT32 i;
    /* 1. Check FSSM used_res metadata first (exact compiler resource type) */
    if (c->prog)
    {
        UINT32 off_dw = desc_off_descs * 8u;
        for (i = 0; i < c->prog->used_res_count; ++i)
        {
            const struct xs_fssm_used_res *u = &c->prog->used_res[i];
            if (u->root_slot == root_slot && u->table_offset_dwords == off_dw)
            {
                if (u->res_type == XS_RES_CBV) return PROV_HEAP_CBV;
                if (u->res_type == XS_RES_UAV) return PROV_HEAP_UAV;
                if (u->res_type == XS_RES_SAMPLER) return PROV_HEAP_SAMPLER;
                return PROV_HEAP_SRV;
            }
        }
    }
    /* 2. Check D3D12 Root Signature descriptor table range definitions */
    if (c->rs && root_slot < c->rs->num_params)
    {
        const struct xs_root_param *rp = &c->rs->params[root_slot];
        if (rp->type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
        {
            for (i = 0; i < rp->num_ranges; ++i)
            {
                UINT32 rstart = rp->ranges[i].offset_in_descs;
                UINT32 rcnt = rp->ranges[i].num_descs;
                if (desc_off_descs >= rstart && (rcnt == UINT_MAX || desc_off_descs < rstart + rcnt))
                {
                    switch (rp->ranges[i].range_type)
                    {
                    case D3D12_DESCRIPTOR_RANGE_TYPE_CBV:     return PROV_HEAP_CBV;
                    case D3D12_DESCRIPTOR_RANGE_TYPE_UAV:     return PROV_HEAP_UAV;
                    case D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER: return PROV_HEAP_SAMPLER;
                    default:                                  return PROV_HEAP_SRV;
                    }
                }
            }
            /* Fallback: if single-range or first-range table */
            if (rp->num_ranges == 1)
            {
                switch (rp->ranges[0].range_type)
                {
                case D3D12_DESCRIPTOR_RANGE_TYPE_CBV:     return PROV_HEAP_CBV;
                case D3D12_DESCRIPTOR_RANGE_TYPE_UAV:     return PROV_HEAP_UAV;
                case D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER: return PROV_HEAP_SAMPLER;
                default:                                  return PROV_HEAP_SRV;
                }
            }
        }
    }
    /* 3. Fallback: if any used_res in this root_slot is CBV and we loaded a 4-dword V# */
    if (c->prog && is_smem_4dw)
    {
        for (i = 0; i < c->prog->used_res_count; ++i)
            if (c->prog->used_res[i].root_slot == root_slot && c->prog->used_res[i].res_type == XS_RES_CBV)
                return PROV_HEAP_CBV;
    }
    return PROV_HEAP_SRV;
}

static UINT32 ensure_push_constants(struct spv_ctx *c, UINT32 min_dwords)
{
    UINT32 t_arr, t_st, t_ptr, c_cnt, rs_dwords = 0;
    if (c->var_pc) return c->var_pc;
    if (c->rs)
    {
        UINT32 rs_bytes = c->rs->num_desc_tables
                ? (c->rs->desc_table_pc_offset + c->rs->num_desc_tables * 4u)
                : c->rs->total_pc_const_bytes;
        rs_dwords = (rs_bytes + 3u) / 4u;
    }
    c->pc_num_dwords = rs_dwords ? rs_dwords : 32u;
    if (c->pc_num_dwords < min_dwords) c->pc_num_dwords = min_dwords;
    c_cnt = const_u32(c, c->pc_num_dwords);

    t_arr = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeArray, 4);
    spv_put(&c->sec_types, t_arr);
    spv_put(&c->sec_types, c->t_u32);
    spv_put(&c->sec_types, c_cnt);
    add_decor1(c, t_arr, SpvDecorationArrayStride, 4);

    t_st = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeStruct, 3);
    spv_put(&c->sec_types, t_st);
    spv_put(&c->sec_types, t_arr);
    add_decor(c, t_st, SpvDecorationBlock);
    add_mem_decor1(c, t_st, 0, SpvDecorationOffset, 0);

    t_ptr = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, t_ptr);
    spv_put(&c->sec_types, SpvStorageClassPushConstant);
    spv_put(&c->sec_types, t_st);

    c->t_ptr_pc_u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_pc_u32);
    spv_put(&c->sec_types, SpvStorageClassPushConstant);
    spv_put(&c->sec_types, c->t_u32);

    c->var_pc = alloc_id(c);
    spv_op(&c->sec_types, SpvOpVariable, 4);
    spv_put(&c->sec_types, t_ptr);
    spv_put(&c->sec_types, c->var_pc);
    spv_put(&c->sec_types, SpvStorageClassPushConstant);
    return c->var_pc;
}

static UINT32 load_pc_u32(struct spv_ctx *c, UINT32 word_idx)
{
    UINT32 ptr, c0, cidx;
    ensure_push_constants(c, word_idx + 1);
    c0 = const_u32(c, 0);
    cidx = const_u32(c, word_idx);
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 6);
    spv_put(&c->sec_body, c->t_ptr_pc_u32);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, c->var_pc);
    spv_put(&c->sec_body, c0);
    spv_put(&c->sec_body, cidx);
    return emit_load(c, c->t_u32, ptr);
}

static UINT32 get_root_var(struct spv_ctx *c, UINT32 binding, UINT32 type_kind)
{
    UINT32 var_id, ptr_t;
    if (binding >= 16) binding = 0;
    if (c->root_vars[binding].used) return c->root_vars[binding].var_id;

    if (type_kind == 0) { ensure_img_buf_srv_type(c); ptr_t = c->t_ptr_uc_img_buf_srv; }
    else if (type_kind == 1) { ensure_img_buf_uav_type(c); ptr_t = c->t_ptr_uc_img_buf_uav; }
    else { ensure_cbv_type(c); ptr_t = c->t_ptr_unif_cbv; }

    var_id = alloc_id(c);
    spv_op(&c->sec_types, SpvOpVariable, 4);
    spv_put(&c->sec_types, ptr_t);
    spv_put(&c->sec_types, var_id);
    spv_put(&c->sec_types, (type_kind == 2) ? SpvStorageClassUniform : SpvStorageClassUniformConstant);
    add_decor1(c, var_id, SpvDecorationDescriptorSet, c->root_desc_set);
    add_decor1(c, var_id, SpvDecorationBinding, binding);

    c->root_vars[binding].used = true;
    c->root_vars[binding].var_id = var_id;
    c->root_vars[binding].type_kind = type_kind;
    return var_id;
}

static UINT32 ensure_heap_array(struct spv_ctx *c, UINT32 *var_slot, UINT32 elem_t, UINT32 set)
{
    UINT32 t_rta, t_ptr;
    if (*var_slot) return *var_slot;
    c->used_descriptor_indexing = true;

    t_rta = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeRuntimeArray, 3);
    spv_put(&c->sec_types, t_rta);
    spv_put(&c->sec_types, elem_t);

    t_ptr = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, t_ptr);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, t_rta);

    *var_slot = alloc_id(c);
    spv_op(&c->sec_types, SpvOpVariable, 4);
    spv_put(&c->sec_types, t_ptr);
    spv_put(&c->sec_types, *var_slot);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    add_decor1(c, *var_slot, SpvDecorationDescriptorSet, set);
    add_decor1(c, *var_slot, SpvDecorationBinding, 0);
    return *var_slot;
}

/* Load a single u32 dword from a buffer descriptor at SGPR sbase and byte offset byte_off_id */
static UINT32 emit_buffer_read_u32(struct spv_ctx *c, UINT8 sbase, UINT32 byte_off_id)
{
    const struct sgpr_prov *p = (sbase < MAX_SGPRS) ? &c->prov[sbase] : NULL;
    UINT32 texel_idx = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_off_id, const_u32(c, 2));
    UINT32 idx_i32 = emit_bitcast(c, c->t_i32, texel_idx);

    if (p && p->kind == PROV_ROOT_CBV)
    {
        UINT32 cbv = get_root_var(c, p->binding, 2);
        UINT32 vec_idx = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_off_id, const_u32(c, 4));
        UINT32 comp_idx = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, texel_idx, const_u32(c, 3));
        UINT32 ptr = alloc_id(c);
        spv_op(&c->sec_body, SpvOpAccessChain, 7);
        spv_put(&c->sec_body, c->t_ptr_unif_u32);
        spv_put(&c->sec_body, ptr);
        spv_put(&c->sec_body, cbv);
        spv_put(&c->sec_body, const_u32(c, 0));
        spv_put(&c->sec_body, vec_idx);
        spv_put(&c->sec_body, comp_idx);
        return emit_load(c, c->t_u32, ptr);
    }
    if (p && p->kind == PROV_ROOT_UAV)
    {
        UINT32 uav = get_root_var(c, p->binding, 1);
        UINT32 img = emit_load(c, c->t_img_buf_uav, uav);
        UINT32 v4  = emit_binop(c, SpvOpImageRead, c->t_v4u32, img, idx_i32);
        return emit_extract(c, c->t_u32, v4, 0);
    }
    if (p && (p->kind == PROV_HEAP_CBV || p->kind == PROV_HEAP_SRV || p->kind == PROV_HEAP_UAV || p->kind == PROV_DESC_TABLE))
    {
        enum prov_kind eff_kind = p->kind;
        UINT32 heap_idx = p->dyn_idx_var ? emit_load(c, c->t_u32, p->dyn_idx_var) : const_u32(c, p->static_offset_descs);
        if (p->kind == PROV_DESC_TABLE)
        {
            UINT32 base = load_pc_u32(c, c->desc_table_pc_word_off + p->pc_table_idx);
            heap_idx = emit_binop(c, SpvOpIAdd, c->t_u32, base, const_u32(c, p->static_offset_descs));
            eff_kind = resolve_table_desc_kind(c, p->root_slot, p->static_offset_descs, true);
        }
        if (eff_kind == PROV_HEAP_CBV)
        {
            UINT32 arr = ensure_heap_cbv_array(c);
            UINT32 vec_idx = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_off_id, const_u32(c, 4));
            UINT32 comp_idx = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, texel_idx, const_u32(c, 3));
            UINT32 ptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpAccessChain, 8);
            spv_put(&c->sec_body, c->t_ptr_unif_u32);
            spv_put(&c->sec_body, ptr);
            spv_put(&c->sec_body, arr);
            spv_put(&c->sec_body, heap_idx);
            spv_put(&c->sec_body, const_u32(c, 0));
            spv_put(&c->sec_body, vec_idx);
            spv_put(&c->sec_body, comp_idx);
            return emit_load(c, c->t_u32, ptr);
        }
        if (eff_kind == PROV_HEAP_UAV)
        {
            UINT32 arr, ptr, img, v4;
            ensure_img_buf_uav_type(c);
            arr = ensure_heap_array(c, &c->var_heap_buf_uav, c->t_img_buf_uav, c->mutable_heap_set);
            ptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_uc_img_buf_uav);
            spv_put(&c->sec_body, ptr);
            spv_put(&c->sec_body, arr);
            spv_put(&c->sec_body, heap_idx);
            img = emit_load(c, c->t_img_buf_uav, ptr);
            v4  = emit_binop(c, SpvOpImageRead, c->t_v4u32, img, idx_i32);
            return emit_extract(c, c->t_u32, v4, 0);
        }
        else
        {
            UINT32 arr, ptr, img, v4;
            ensure_img_buf_srv_type(c);
            arr = ensure_heap_array(c, &c->var_heap_buf_srv, c->t_img_buf_srv, c->mutable_heap_set);
            ptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_uc_img_buf_srv);
            spv_put(&c->sec_body, ptr);
            spv_put(&c->sec_body, arr);
            spv_put(&c->sec_body, heap_idx);
            img = emit_load(c, c->t_img_buf_srv, ptr);
            v4  = emit_binop(c, SpvOpImageFetch, c->t_v4u32, img, idx_i32);
            return emit_extract(c, c->t_u32, v4, 0);
        }
    }

    /* Default: Root SRV binding (either tracked or binding 0 fallback if root descs exist) */
    if ((p && p->kind == PROV_ROOT_SRV) || (c->rs && c->rs->has_root_descs))
    {
        UINT32 binding = (p && p->kind == PROV_ROOT_SRV) ? p->binding : 0;
        UINT32 srv = get_root_var(c, binding, 0);
        UINT32 img = emit_load(c, c->t_img_buf_srv, srv);
        UINT32 v4  = emit_binop(c, SpvOpImageFetch, c->t_v4u32, img, idx_i32);
        return emit_extract(c, c->t_u32, v4, 0);
    }
    return const_u32(c, 0);
}

/* Write a single u32 dword to a UAV buffer descriptor at sbase and byte_off_id (guarded by exec_var!) */
static void emit_buffer_write_u32(struct spv_ctx *c, UINT8 sbase, UINT32 byte_off_id, UINT32 val_u32)
{
    const struct sgpr_prov *p = (sbase < MAX_SGPRS) ? &c->prov[sbase] : NULL;
    UINT32 ex = emit_load(c, c->t_bool, c->exec_var);
    UINT32 lbl_then = alloc_id(c), lbl_end = alloc_id(c);
    UINT32 texel_idx, idx_i32, v4, img = 0;

    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, lbl_end);
    spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, ex);
    spv_put(&c->sec_body, lbl_then);
    spv_put(&c->sec_body, lbl_end);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, lbl_then);

    texel_idx = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_off_id, const_u32(c, 2));
    idx_i32 = emit_bitcast(c, c->t_i32, texel_idx);

    v4 = alloc_id(c);
    spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
    spv_put(&c->sec_body, c->t_v4u32);
    spv_put(&c->sec_body, v4);
    spv_put(&c->sec_body, val_u32);
    spv_put(&c->sec_body, const_u32(c, 0));
    spv_put(&c->sec_body, const_u32(c, 0));
    spv_put(&c->sec_body, const_u32(c, 0));

    if (p && (p->kind == PROV_HEAP_UAV || p->kind == PROV_DESC_TABLE))
    {
        UINT32 arr, ptr;
        UINT32 heap_idx = p->dyn_idx_var ? emit_load(c, c->t_u32, p->dyn_idx_var) : const_u32(c, p->static_offset_descs);
        if (p->kind == PROV_DESC_TABLE)
        {
            UINT32 base = load_pc_u32(c, c->desc_table_pc_word_off + p->pc_table_idx);
            heap_idx = emit_binop(c, SpvOpIAdd, c->t_u32, base, const_u32(c, p->static_offset_descs));
        }
        ensure_img_buf_uav_type(c);
        arr = ensure_heap_array(c, &c->var_heap_buf_uav, c->t_img_buf_uav, c->mutable_heap_set);
        ptr = alloc_id(c);
        spv_op(&c->sec_body, SpvOpAccessChain, 5);
        spv_put(&c->sec_body, c->t_ptr_uc_img_buf_uav);
        spv_put(&c->sec_body, ptr);
        spv_put(&c->sec_body, arr);
        spv_put(&c->sec_body, heap_idx);
        img = emit_load(c, c->t_img_buf_uav, ptr);
    }
    else if ((p && p->kind == PROV_ROOT_UAV) || (c->rs && c->rs->has_root_descs))
    {
        UINT32 binding = (p && p->kind == PROV_ROOT_UAV) ? p->binding : 0;
        UINT32 uav = get_root_var(c, binding, 1);
        img = emit_load(c, c->t_img_buf_uav, uav);
    }

    if (img)
    {
        spv_op(&c->sec_body, SpvOpImageWrite, 4);
        spv_put(&c->sec_body, img);
        spv_put(&c->sec_body, idx_i32);
        spv_put(&c->sec_body, v4);
    }

    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, lbl_end);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, lbl_end);
}

/* ============================================================================
 * Instruction Translation (SOP / VOP / VINTRP / SMEM / MUBUF / MIMG / DS / EXP)
 * ============================================================================ */

static void emit_vopc(struct spv_ctx *c, UINT16 op, UINT16 dst_sgpr, UINT16 src0, UINT16 src1,
        UINT32 lit, UINT8 abs_mask, UINT8 neg_mask)
{
    UINT32 res = c->c_false;
    bool is_cmpx = !!(op & 0x10u);
    UINT32 fam = op & 0xe0u;
    UINT32 cmp = op & 0x0fu;

    if (fam == 0x00u) /* f32 compare */
    {
        UINT32 a = rd_op_f32(c, src0, lit, !!(abs_mask & 1), !!(neg_mask & 1));
        UINT32 b = rd_op_f32(c, src1, lit, !!(abs_mask & 2), !!(neg_mask & 2));
        switch (cmp)
        {
        case 0:  res = c->c_false; break;
        case 1:  res = emit_binop(c, SpvOpFOrdLessThan, c->t_bool, a, b); break;
        case 2:  res = emit_binop(c, SpvOpFOrdEqual, c->t_bool, a, b); break;
        case 3:  res = emit_binop(c, SpvOpFOrdLessThanEqual, c->t_bool, a, b); break;
        case 4:  res = emit_binop(c, SpvOpFOrdGreaterThan, c->t_bool, a, b); break;
        case 5:  res = emit_binop(c, SpvOpFOrdNotEqual, c->t_bool, a, b); break;
        case 6:  res = emit_binop(c, SpvOpFOrdGreaterThanEqual, c->t_bool, a, b); break;
        case 7:  res = emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_binop(c, SpvOpLogicalOr, c->t_bool,
                           emit_unop(c, SpvOpIsNan, c->t_bool, a), emit_unop(c, SpvOpIsNan, c->t_bool, b))); break;
        case 8:  res = emit_binop(c, SpvOpLogicalOr, c->t_bool,
                           emit_unop(c, SpvOpIsNan, c->t_bool, a), emit_unop(c, SpvOpIsNan, c->t_bool, b)); break;
        case 9:  res = emit_binop(c, SpvOpFUnordLessThan, c->t_bool, a, b); break;
        case 10: res = emit_binop(c, SpvOpFUnordEqual, c->t_bool, a, b); break;
        case 11: res = emit_binop(c, SpvOpFUnordLessThanEqual, c->t_bool, a, b); break;
        case 12: res = emit_binop(c, SpvOpFUnordGreaterThan, c->t_bool, a, b); break;
        case 13: res = emit_binop(c, SpvOpFUnordNotEqual, c->t_bool, a, b); break;
        case 14: res = emit_binop(c, SpvOpFUnordGreaterThanEqual, c->t_bool, a, b); break;
        case 15: res = c->c_true; break;
        }
    }
    else if (fam == 0x80u) /* i32 compare */
    {
        UINT32 a = emit_bitcast(c, c->t_i32, rd_op_u32(c, src0, lit));
        UINT32 b = emit_bitcast(c, c->t_i32, rd_op_u32(c, src1, lit));
        switch (cmp & 7u)
        {
        case 0: res = c->c_false; break;
        case 1: res = emit_binop(c, SpvOpSLessThan, c->t_bool, a, b); break;
        case 2: res = emit_binop(c, SpvOpIEqual, c->t_bool, a, b); break;
        case 3: res = emit_binop(c, SpvOpSLessThanEqual, c->t_bool, a, b); break;
        case 4: res = emit_binop(c, SpvOpSGreaterThan, c->t_bool, a, b); break;
        case 5: res = emit_binop(c, SpvOpINotEqual, c->t_bool, a, b); break;
        case 6: res = emit_binop(c, SpvOpSGreaterThanEqual, c->t_bool, a, b); break;
        case 7: res = c->c_true; break;
        }
    }
    else /* u32 compare (0xc0) and fallback */
    {
        UINT32 a = rd_op_u32(c, src0, lit);
        UINT32 b = rd_op_u32(c, src1, lit);
        switch (cmp & 7u)
        {
        case 0: res = c->c_false; break;
        case 1: res = emit_binop(c, SpvOpULessThan, c->t_bool, a, b); break;
        case 2: res = emit_binop(c, SpvOpIEqual, c->t_bool, a, b); break;
        case 3: res = emit_binop(c, SpvOpULessThanEqual, c->t_bool, a, b); break;
        case 4: res = emit_binop(c, SpvOpUGreaterThan, c->t_bool, a, b); break;
        case 5: res = emit_binop(c, SpvOpINotEqual, c->t_bool, a, b); break;
        case 6: res = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, a, b); break;
        case 7: res = c->c_true; break;
        }
    }

    /* Active lanes only */
    res = emit_binop(c, SpvOpLogicalAnd, c->t_bool, emit_load(c, c->t_bool, c->exec_var), res);
    if (is_cmpx)
        emit_store(c, c->exec_var, res);
    if (dst_sgpr == GFX10_OP_VCC_LO)
        emit_store(c, c->vcc_var, res);
    else if (dst_sgpr < MAX_SGPRS)
        wr_s_u32(c, dst_sgpr, emit_triop(c, SpvOpSelect, c->t_u32, res, const_u32(c, 1), const_u32(c, 0)));
}

static void emit_vop2_core(struct spv_ctx *c, UINT16 op, UINT16 dst_v, UINT16 src0, UINT16 src1,
        UINT16 src2, UINT32 lit, UINT8 abs_m, UINT8 neg_m, UINT8 omod, bool clamp)
{
    UINT32 a, b, r, fa, fb, fr;
    switch (op)
    {
    case 0x01u: /* v_cndmask_b32 */
    {
        UINT32 cond;
        if (src2 == GFX10_OP_VCC_LO || src2 == 0)
            cond = emit_load(c, c->t_bool, c->vcc_var);
        else
            cond = emit_binop(c, SpvOpINotEqual, c->t_bool, rd_op_u32(c, src2, lit), const_u32(c, 0));
        a = rd_op_u32(c, src0, lit);
        b = rd_op_u32(c, src1, lit);
        wr_v_u32(c, dst_v, emit_triop(c, SpvOpSelect, c->t_u32, cond, b, a));
        break;
    }
    case 0x03u: /* v_add_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_binop(c, SpvOpFAdd, c->t_f32, fa, fb), omod, clamp));
        break;
    case 0x04u: /* v_sub_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_binop(c, SpvOpFSub, c->t_f32, fa, fb), omod, clamp));
        break;
    case 0x05u: /* v_subrev_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_binop(c, SpvOpFSub, c->t_f32, fb, fa), omod, clamp));
        break;
    case 0x07u: /* v_mul_legacy_f32 */
    case 0x08u: /* v_mul_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_binop(c, SpvOpFMul, c->t_f32, fa, fb), omod, clamp));
        break;
    case 0x09u: /* v_mul_i32_i24 */
    case 0x0bu: /* v_mul_u32_u24 */
        a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, src0, lit), const_u32(c, 0xffffffu));
        b = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, src1, lit), const_u32(c, 0xffffffu));
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpIMul, c->t_u32, a, b));
        break;
    case 0x0fu: /* v_min_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl2(c, GLSLstd450FMin, c->t_f32, fa, fb), omod, clamp));
        break;
    case 0x10u: /* v_max_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl2(c, GLSLstd450FMax, c->t_f32, fa, fb), omod, clamp));
        break;
    case 0x11u: /* v_min_i32 */
        a = emit_bitcast(c, c->t_i32, rd_op_u32(c, src0, lit));
        b = emit_bitcast(c, c->t_i32, rd_op_u32(c, src1, lit));
        wr_v_u32(c, dst_v, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMin, c->t_i32, a, b)));
        break;
    case 0x12u: /* v_max_i32 */
        a = emit_bitcast(c, c->t_i32, rd_op_u32(c, src0, lit));
        b = emit_bitcast(c, c->t_i32, rd_op_u32(c, src1, lit));
        wr_v_u32(c, dst_v, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMax, c->t_i32, a, b)));
        break;
    case 0x13u: /* v_min_u32 */
        wr_v_u32(c, dst_v, emit_glsl2(c, GLSLstd450UMin, c->t_u32, rd_op_u32(c, src0, lit), rd_op_u32(c, src1, lit)));
        break;
    case 0x14u: /* v_max_u32 */
        wr_v_u32(c, dst_v, emit_glsl2(c, GLSLstd450UMax, c->t_u32, rd_op_u32(c, src0, lit), rd_op_u32(c, src1, lit)));
        break;
    case 0x16u: /* v_lshrrev_b32 (dst = src1 >> (src0 & 31)) */
        a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, src0, lit), const_u32(c, 31));
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpShiftRightLogical, c->t_u32, rd_op_u32(c, src1, lit), a));
        break;
    case 0x18u: /* v_ashrrev_i32 */
        a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, src0, lit), const_u32(c, 31));
        b = emit_bitcast(c, c->t_i32, rd_op_u32(c, src1, lit));
        wr_v_u32(c, dst_v, emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32, b, a)));
        break;
    case 0x1au: /* v_lshlrev_b32 */
        a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, src0, lit), const_u32(c, 31));
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, rd_op_u32(c, src1, lit), a));
        break;
    case 0x1bu: /* v_and_b32 */
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, src0, lit), rd_op_u32(c, src1, lit)));
        break;
    case 0x1cu: /* v_or_b32 */
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpBitwiseOr, c->t_u32, rd_op_u32(c, src0, lit), rd_op_u32(c, src1, lit)));
        break;
    case 0x1du: /* v_xor_b32 */
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpBitwiseXor, c->t_u32, rd_op_u32(c, src0, lit), rd_op_u32(c, src1, lit)));
        break;
    case 0x1eu: /* v_xnor_b32 */
        wr_v_u32(c, dst_v, emit_unop(c, SpvOpNot, c->t_u32,
                emit_binop(c, SpvOpBitwiseXor, c->t_u32, rd_op_u32(c, src0, lit), rd_op_u32(c, src1, lit))));
        break;
    case 0x06u: /* v_mac_legacy_f32 */
    case 0x1fu: /* v_mac_f32 */
    case 0x2bu: /* v_fmac_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        fr = emit_bitcast(c, c->t_f32, rd_v_u32(c, dst_v));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fb, fr), omod, clamp));
        break;
    case 0x20u: /* v_madmk_f32 */
    case 0x2cu: /* v_fmamk_f32: dst = src0 * lit + src1 */
        fa = rd_op_f32(c, src0, lit, false, false);
        fb = rd_op_f32(c, src1, lit, false, false);
        wr_v_f32(c, dst_v, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, const_f32_bits(c, lit), fb));
        break;
    case 0x21u: /* v_madak_f32 */
    case 0x2du: /* v_fmaak_f32: dst = src0 * src1 + lit */
        fa = rd_op_f32(c, src0, lit, false, false);
        fb = rd_op_f32(c, src1, lit, false, false);
        wr_v_f32(c, dst_v, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fb, const_f32_bits(c, lit)));
        break;
    case 0x25u: /* v_add_nc_u32 */
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpIAdd, c->t_u32, rd_op_u32(c, src0, lit), rd_op_u32(c, src1, lit)));
        break;
    case 0x26u: /* v_sub_nc_u32 */
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpISub, c->t_u32, rd_op_u32(c, src0, lit), rd_op_u32(c, src1, lit)));
        break;
    case 0x27u: /* v_subrev_nc_u32 */
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpISub, c->t_u32, rd_op_u32(c, src1, lit), rd_op_u32(c, src0, lit)));
        break;
    case 0x28u: /* v_add_co_ci_u32 */
    {
        UINT32 cin = emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->vcc_var), const_u32(c, 1), const_u32(c, 0));
        a = rd_op_u32(c, src0, lit);
        b = rd_op_u32(c, src1, lit);
        r = emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIAdd, c->t_u32, a, b), cin);
        wr_v_u32(c, dst_v, r);
        emit_store(c, c->vcc_var, emit_binop(c, SpvOpULessThan, c->t_bool, r, a));
        break;
    }
    case 0x2fu: /* v_cvt_pkrtz_f16_f32 */
    {
        UINT32 v2 = alloc_id(c);
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        spv_op(&c->sec_body, SpvOpCompositeConstruct, 5);
        spv_put(&c->sec_body, c->t_v2f32);
        spv_put(&c->sec_body, v2);
        spv_put(&c->sec_body, fa);
        spv_put(&c->sec_body, fb);
        wr_v_u32(c, dst_v, emit_glsl1(c, GLSLstd450PackHalf2x16, c->t_u32, v2));
        break;
    }
    default:
        break;
    }
}

static void emit_vop1_core(struct spv_ctx *c, UINT16 op, UINT16 dst_v, UINT16 src0,
        UINT32 lit, UINT8 abs_m, UINT8 neg_m, UINT8 omod, bool clamp)
{
    UINT32 a, fa, r;
    switch (op)
    {
    case 0x00u: /* v_nop */ break;
    case 0x01u: /* v_mov_b32 */
        if (abs_m || neg_m || omod || clamp)
            wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1)), omod, clamp));
        else
            wr_v_u32(c, dst_v, rd_op_u32(c, src0, lit));
        break;
    case 0x02u: /* v_readfirstlane_b32 (writes SGPR dst_v!) */
    {
        UINT32 scope = const_u32(c, SpvScopeSubgroup);
        UINT32 sval = rd_op_u32(c, src0, lit);
        c->used_subgroup_ops = true;
        r = alloc_id(c);
        spv_op(&c->sec_body, SpvOpGroupNonUniformBroadcastFirst, 5);
        spv_put(&c->sec_body, c->t_u32);
        spv_put(&c->sec_body, r);
        spv_put(&c->sec_body, scope);
        spv_put(&c->sec_body, sval);
        wr_s_u32(c, dst_v, r);
        break;
    }
    case 0x05u: /* v_cvt_f32_i32 */
        a = emit_bitcast(c, c->t_i32, rd_op_u32(c, src0, lit));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_unop(c, SpvOpConvertSToF, c->t_f32, a), omod, clamp));
        break;
    case 0x06u: /* v_cvt_f32_u32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_unop(c, SpvOpConvertUToF, c->t_f32, rd_op_u32(c, src0, lit)), omod, clamp));
        break;
    case 0x07u: /* v_cvt_u32_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        wr_v_u32(c, dst_v, emit_unop(c, SpvOpConvertFToU, c->t_u32, fa));
        break;
    case 0x08u: /* v_cvt_i32_f32 */
    case 0x0cu: /* v_cvt_rpi_i32_f32 */
    case 0x0du: /* v_cvt_flr_i32_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        if (op == 0x0du) fa = emit_glsl1(c, GLSLstd450Floor, c->t_f32, fa);
        else if (op == 0x0cu) fa = emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, fa);
        wr_v_u32(c, dst_v, emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpConvertFToS, c->t_i32, fa)));
        break;
    case 0x0au: /* v_cvt_f16_f32 */
    {
        UINT32 v2 = alloc_id(c);
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        spv_op(&c->sec_body, SpvOpCompositeConstruct, 5);
        spv_put(&c->sec_body, c->t_v2f32);
        spv_put(&c->sec_body, v2);
        spv_put(&c->sec_body, fa);
        spv_put(&c->sec_body, const_f32_bits(c, 0));
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                emit_glsl1(c, GLSLstd450PackHalf2x16, c->t_u32, v2), const_u32(c, 0xffffu)));
        break;
    }
    case 0x0bu: /* v_cvt_f32_f16 */
    {
        UINT32 v2 = emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, rd_op_u32(c, src0, lit));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_extract(c, c->t_f32, v2, 0), omod, clamp));
        break;
    }
    case 0x11u: case 0x12u: case 0x13u: case 0x14u: /* v_cvt_f32_ubyte0..3 */
        a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                emit_binop(c, SpvOpShiftRightLogical, c->t_u32, rd_op_u32(c, src0, lit), const_u32(c, (op - 0x11u) * 8u)),
                const_u32(c, 0xffu));
        wr_v_f32(c, dst_v, emit_unop(c, SpvOpConvertUToF, c->t_f32, a));
        break;
    case 0x20u: /* v_fract_f32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Fract, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))), omod, clamp));
        break;
    case 0x21u: /* v_trunc_f32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Trunc, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))), omod, clamp));
        break;
    case 0x22u: /* v_ceil_f32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Ceil, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))), omod, clamp));
        break;
    case 0x23u: /* v_rndne_f32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))), omod, clamp));
        break;
    case 0x24u: /* v_floor_f32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Floor, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))), omod, clamp));
        break;
    case 0x25u: /* v_exp_f32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Exp2, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))), omod, clamp));
        break;
    case 0x27u: /* v_log_f32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Log2, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))), omod, clamp));
        break;
    case 0x2au: case 0x2bu: /* v_rcp_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_binop(c, SpvOpFDiv, c->t_f32, const_f32_bits(c, 0x3f800000u), fa), omod, clamp));
        break;
    case 0x2eu: /* v_rsq_f32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450InverseSqrt, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))), omod, clamp));
        break;
    case 0x33u: /* v_sqrt_f32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Sqrt, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))), omod, clamp));
        break;
    case 0x35u: /* v_sin_f32 (RDNA2 input is in cycles: sin(2*pi*x)) */
        fa = emit_binop(c, SpvOpFMul, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1)), const_f32_bits(c, 0x40c90fdbu));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Sin, c->t_f32, fa), omod, clamp));
        break;
    case 0x36u: /* v_cos_f32 */
        fa = emit_binop(c, SpvOpFMul, c->t_f32, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1)), const_f32_bits(c, 0x40c90fdbu));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Cos, c->t_f32, fa), omod, clamp));
        break;
    case 0x37u: /* v_not_b32 */
        wr_v_u32(c, dst_v, emit_unop(c, SpvOpNot, c->t_u32, rd_op_u32(c, src0, lit)));
        break;
    case 0x38u: /* v_bfrev_b32 */
        wr_v_u32(c, dst_v, emit_unop(c, SpvOpBitReverse, c->t_u32, rd_op_u32(c, src0, lit)));
        break;
    case 0x39u: /* v_ffbh_u32 */
        wr_v_u32(c, dst_v, emit_glsl1(c, GLSLstd450FindUMsb, c->t_u32, rd_op_u32(c, src0, lit)));
        break;
    case 0x3au: /* v_ffbl_b32 */
        wr_v_u32(c, dst_v, emit_glsl1(c, GLSLstd450FindILsb, c->t_u32, rd_op_u32(c, src0, lit)));
        break;
    case 0x65u: /* v_swap_b32 */
        if (src0 >= GFX10_OP_VGPR0)
        {
            UINT32 va = rd_v_u32(c, dst_v), vb = rd_v_u32(c, src0 - GFX10_OP_VGPR0);
            wr_v_u32(c, dst_v, vb);
            wr_v_u32(c, src0 - GFX10_OP_VGPR0, va);
        }
        break;
    default:
        break;
    }
}

static void emit_inst(struct spv_ctx *c, const struct xs_gfx10_inst *in)
{
    UINT32 a, b, d, r, fa, fb, fc;

    switch (in->enc)
    {
    case GFX10_ENC_XBOX_NOP:
    case GFX10_ENC_UNKNOWN:
        break;

    case GFX10_ENC_SOP1:
        switch (in->op)
        {
        case 0x03u: /* s_mov_b32 */
            wr_s_u32(c, in->dst, rd_op_u32(c, in->src0, in->literal));
            if (in->dst < MAX_SGPRS && in->src0 < MAX_SGPRS)
                c->prov[in->dst] = c->prov[in->src0];
            break;
        case 0x04u: /* s_mov_b64 */
            if (in->dst == GFX10_OP_EXEC_LO)
            {
                if (in->src0 == GFX10_OP_VCC_LO) emit_store(c, c->exec_var, emit_load(c, c->t_bool, c->vcc_var));
                else emit_store(c, c->exec_var, emit_binop(c, SpvOpINotEqual, c->t_bool, rd_op_u32(c, in->src0, in->literal), const_u32(c, 0)));
            }
            else if (in->dst < MAX_SGPRS - 1)
            {
                wr_s_u32(c, in->dst, rd_op_u32(c, in->src0, in->literal));
                wr_s_u32(c, in->dst + 1, (in->src0 < MAX_SGPRS - 1) ? rd_s_u32(c, in->src0 + 1) : const_u32(c, 0));
                if (in->src0 < MAX_SGPRS) c->prov[in->dst] = c->prov[in->src0];
            }
            break;
        case 0x05u: /* s_cmov_b32 */
            r = emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->scc_var),
                    rd_op_u32(c, in->src0, in->literal), rd_s_u32(c, in->dst));
            wr_s_u32(c, in->dst, r);
            break;
        case 0x07u: /* s_not_b32 */
            r = emit_unop(c, SpvOpNot, c->t_u32, rd_op_u32(c, in->src0, in->literal));
            wr_s_u32(c, in->dst, r);
            emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x0bu: /* s_brev_b32 */
            wr_s_u32(c, in->dst, emit_unop(c, SpvOpBitReverse, c->t_u32, rd_op_u32(c, in->src0, in->literal)));
            break;
        case 0x0fu: /* s_bcnt1_i32_b32 */
            wr_s_u32(c, in->dst, emit_unop(c, SpvOpBitCount, c->t_u32, rd_op_u32(c, in->src0, in->literal)));
            break;
        case 0x13u: /* s_ff1_i32_b32 */
            wr_s_u32(c, in->dst, emit_glsl1(c, GLSLstd450FindILsb, c->t_u32, rd_op_u32(c, in->src0, in->literal)));
            break;
        case 0x15u: /* s_flbit_i32_b32 */
            wr_s_u32(c, in->dst, emit_glsl1(c, GLSLstd450FindUMsb, c->t_u32, rd_op_u32(c, in->src0, in->literal)));
            break;
        case 0x1cu: case 0x1du: /* s_wqm_b64 / s_wqm_b32 (Whole Quad Mode) */
            if (in->dst != GFX10_OP_EXEC_LO)
                wr_s_u32(c, in->dst, rd_op_u32(c, in->src0, in->literal));
            emit_store(c, c->scc_var, c->c_true);
            break;
        case 0x34u: /* s_abs_i32 */
            a = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal));
            wr_s_u32(c, in->dst, emit_bitcast(c, c->t_u32, emit_glsl1(c, GLSLstd450SAbs, c->t_i32, a)));
            break;
        case 0x24u: case 0x3cu: /* s_and_saveexec_b64 / b32 */
        case 0x25u: case 0x3du: /* s_or_saveexec_b64 / b32 */
        case 0x26u: case 0x3eu: /* s_xor_saveexec_b64 / b32 */
        case 0x27u: case 0x3fu: /* s_andn2_saveexec_b64 / b32 */
        {
            UINT32 old_ex = emit_load(c, c->t_bool, c->exec_var);
            UINT32 src_b = (in->src0 == GFX10_OP_VCC_LO)
                    ? emit_load(c, c->t_bool, c->vcc_var)
                    : emit_binop(c, SpvOpINotEqual, c->t_bool, rd_op_u32(c, in->src0, in->literal), const_u32(c, 0));
            UINT32 new_ex = old_ex;
            wr_s_u32(c, in->dst, emit_triop(c, SpvOpSelect, c->t_u32, old_ex, const_u32(c, 1), const_u32(c, 0)));
            if (in->op == 0x24u || in->op == 0x3cu) new_ex = emit_binop(c, SpvOpLogicalAnd, c->t_bool, old_ex, src_b);
            else if (in->op == 0x25u || in->op == 0x3du) new_ex = emit_binop(c, SpvOpLogicalOr, c->t_bool, old_ex, src_b);
            else if (in->op == 0x26u || in->op == 0x3eu) new_ex = emit_binop(c, SpvOpINotEqual, c->t_bool,
                    emit_triop(c, SpvOpSelect, c->t_u32, old_ex, const_u32(c, 1), const_u32(c, 0)),
                    emit_triop(c, SpvOpSelect, c->t_u32, src_b, const_u32(c, 1), const_u32(c, 0)));
            else new_ex = emit_binop(c, SpvOpLogicalAnd, c->t_bool, src_b, emit_unop(c, SpvOpLogicalNot, c->t_bool, old_ex));
            emit_store(c, c->exec_var, new_ex);
            c->used_subgroup_ops = true;
            r = alloc_id(c);
            spv_op(&c->sec_body, SpvOpGroupNonUniformAny, 5);
            spv_put(&c->sec_body, c->t_bool);
            spv_put(&c->sec_body, r);
            spv_put(&c->sec_body, const_u32(c, SpvScopeSubgroup));
            spv_put(&c->sec_body, new_ex);
            emit_store(c, c->scc_var, r);
            break;
        }
        default:
            break;
        }
        break;

    case GFX10_ENC_SOP2:
        a = rd_op_u32(c, in->src0, in->literal);
        b = rd_op_u32(c, in->src1, in->literal);
        switch (in->op)
        {
        case 0x00u: case 0x02u: /* s_add_u32 / i32 */
            r = emit_binop(c, SpvOpIAdd, c->t_u32, a, b);
            wr_s_u32(c, in->dst, r);
            emit_store(c, c->scc_var, emit_binop(c, SpvOpULessThan, c->t_bool, r, a));
            break;
        case 0x01u: case 0x03u: /* s_sub_u32 / i32 */
            r = emit_binop(c, SpvOpISub, c->t_u32, a, b);
            wr_s_u32(c, in->dst, r);
            emit_store(c, c->scc_var, emit_binop(c, SpvOpUGreaterThan, c->t_bool, b, a));
            break;
        case 0x04u: /* s_addc_u32 */
            d = emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->scc_var), const_u32(c, 1), const_u32(c, 0));
            r = emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIAdd, c->t_u32, a, b), d);
            wr_s_u32(c, in->dst, r);
            break;
        case 0x06u: wr_s_u32(c, in->dst, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMin, c->t_i32, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b)))); break;
        case 0x07u: wr_s_u32(c, in->dst, emit_glsl2(c, GLSLstd450UMin, c->t_u32, a, b)); break;
        case 0x08u: wr_s_u32(c, in->dst, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMax, c->t_i32, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b)))); break;
        case 0x09u: wr_s_u32(c, in->dst, emit_glsl2(c, GLSLstd450UMax, c->t_u32, a, b)); break;
        case 0x0au: /* s_cselect_b32 */
            wr_s_u32(c, in->dst, emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->scc_var), a, b));
            break;
        case 0x0eu: case 0x0fu: /* s_and_b32 / b64 */
            if (in->dst == GFX10_OP_EXEC_LO)
            {
                UINT32 ba = emit_binop(c, SpvOpINotEqual, c->t_bool, a, const_u32(c, 0));
                UINT32 bb = emit_binop(c, SpvOpINotEqual, c->t_bool, b, const_u32(c, 0));
                emit_store(c, c->exec_var, emit_binop(c, SpvOpLogicalAnd, c->t_bool, ba, bb));
            }
            else
            {
                r = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, b);
                wr_s_u32(c, in->dst, r);
                emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            }
            break;
        case 0x10u: case 0x11u: /* s_or_b32 / b64 */
            if (in->dst == GFX10_OP_EXEC_LO)
            {
                UINT32 ba = emit_binop(c, SpvOpINotEqual, c->t_bool, a, const_u32(c, 0));
                UINT32 bb = emit_binop(c, SpvOpINotEqual, c->t_bool, b, const_u32(c, 0));
                emit_store(c, c->exec_var, emit_binop(c, SpvOpLogicalOr, c->t_bool, ba, bb));
            }
            else
            {
                r = emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, b);
                wr_s_u32(c, in->dst, r);
                emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            }
            break;
        case 0x12u: case 0x13u: /* s_xor_b32 / b64 */
            if (in->dst == GFX10_OP_EXEC_LO)
            {
                UINT32 ba = emit_binop(c, SpvOpINotEqual, c->t_bool, a, const_u32(c, 0));
                UINT32 bb = emit_binop(c, SpvOpINotEqual, c->t_bool, b, const_u32(c, 0));
                emit_store(c, c->exec_var, emit_binop(c, SpvOpINotEqual, c->t_bool,
                        emit_triop(c, SpvOpSelect, c->t_u32, ba, const_u32(c, 1), const_u32(c, 0)),
                        emit_triop(c, SpvOpSelect, c->t_u32, bb, const_u32(c, 1), const_u32(c, 0))));
            }
            else
            {
                r = emit_binop(c, SpvOpBitwiseXor, c->t_u32, a, b);
                wr_s_u32(c, in->dst, r);
                emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            }
            break;
        case 0x14u: case 0x15u: /* s_andn2_b32 / b64: dst = src0 & ~src1 */
            if (in->dst == GFX10_OP_EXEC_LO)
            {
                UINT32 ba = emit_binop(c, SpvOpINotEqual, c->t_bool, a, const_u32(c, 0));
                UINT32 bb = emit_binop(c, SpvOpINotEqual, c->t_bool, b, const_u32(c, 0));
                emit_store(c, c->exec_var, emit_binop(c, SpvOpLogicalAnd, c->t_bool, ba, emit_unop(c, SpvOpLogicalNot, c->t_bool, bb)));
            }
            else
            {
                r = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, emit_unop(c, SpvOpNot, c->t_u32, b));
                wr_s_u32(c, in->dst, r);
                emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            }
            break;
        case 0x1eu: /* s_lshl_b32 */
            r = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, a, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31)));
            wr_s_u32(c, in->dst, r);
            emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x20u: /* s_lshr_b32 */
            r = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, a, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31)));
            wr_s_u32(c, in->dst, r);
            emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x22u: /* s_ashr_i32 */
            r = emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32,
                    emit_bitcast(c, c->t_i32, a), emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31))));
            wr_s_u32(c, in->dst, r);
            emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x26u: /* s_mul_i32 */
            wr_s_u32(c, in->dst, emit_binop(c, SpvOpIMul, c->t_u32, a, b));
            break;
        case 0x27u: /* s_bfe_u32 */
        {
            UINT32 off = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31));
            UINT32 wid = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpShiftRightLogical, c->t_u32, b, const_u32(c, 16)), const_u32(c, 127));
            r = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, a, off, wid);
            wr_s_u32(c, in->dst, r);
            emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        }
        case 0x28u: /* s_bfe_i32 */
        {
            UINT32 off = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31));
            UINT32 wid = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpShiftRightLogical, c->t_u32, b, const_u32(c, 16)), const_u32(c, 127));
            r = emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, emit_bitcast(c, c->t_i32, a), off, wid));
            wr_s_u32(c, in->dst, r);
            emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        }
        case 0x2eu: case 0x2fu: case 0x30u: case 0x31u: /* s_lshl{1,2,3,4}_add_u32 */
        {
            UINT32 sh = (UINT32)(in->op - 0x2du);
            r = emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, a, const_u32(c, sh)), b);
            wr_s_u32(c, in->dst, r);
            break;
        }
        default:
            break;
        }
        break;

    case GFX10_ENC_SOPK:
        a = rd_s_u32(c, in->dst);
        b = const_u32(c, (UINT32)(INT32)in->simm16);
        switch (in->op)
        {
        case 0x00u: wr_s_u32(c, in->dst, b); break; /* s_movk_i32 */
        case 0x02u: wr_s_u32(c, in->dst, emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->scc_var), b, a)); break;
        case 0x03u: emit_store(c, c->scc_var, emit_binop(c, SpvOpIEqual, c->t_bool, a, b)); break;
        case 0x04u: emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, a, b)); break;
        case 0x05u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSGreaterThan, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x06u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSGreaterThanEqual, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x07u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSLessThan, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x08u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSLessThanEqual, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x09u: emit_store(c, c->scc_var, emit_binop(c, SpvOpIEqual, c->t_bool, a, const_u32(c, (UINT16)in->simm16))); break;
        case 0x0au: emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, a, const_u32(c, (UINT16)in->simm16))); break;
        case 0x0bu: emit_store(c, c->scc_var, emit_binop(c, SpvOpUGreaterThan, c->t_bool, a, const_u32(c, (UINT16)in->simm16))); break;
        case 0x0cu: emit_store(c, c->scc_var, emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, a, const_u32(c, (UINT16)in->simm16))); break;
        case 0x0du: emit_store(c, c->scc_var, emit_binop(c, SpvOpULessThan, c->t_bool, a, const_u32(c, (UINT16)in->simm16))); break;
        case 0x0eu: emit_store(c, c->scc_var, emit_binop(c, SpvOpULessThanEqual, c->t_bool, a, const_u32(c, (UINT16)in->simm16))); break;
        case 0x0fu: wr_s_u32(c, in->dst, emit_binop(c, SpvOpIAdd, c->t_u32, a, b)); break; /* s_addk_i32 */
        case 0x10u: wr_s_u32(c, in->dst, emit_binop(c, SpvOpIMul, c->t_u32, a, b)); break; /* s_mulk_i32 */
        default: break;
        }
        break;

    case GFX10_ENC_SOPC:
        a = rd_op_u32(c, in->src0, in->literal);
        b = rd_op_u32(c, in->src1, in->literal);
        switch (in->op)
        {
        case 0x00u: case 0x06u: emit_store(c, c->scc_var, emit_binop(c, SpvOpIEqual, c->t_bool, a, b)); break;
        case 0x01u: case 0x07u: emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, a, b)); break;
        case 0x02u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSGreaterThan, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x03u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSGreaterThanEqual, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x04u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSLessThan, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x05u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSLessThanEqual, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x08u: emit_store(c, c->scc_var, emit_binop(c, SpvOpUGreaterThan, c->t_bool, a, b)); break;
        case 0x09u: emit_store(c, c->scc_var, emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, a, b)); break;
        case 0x0au: emit_store(c, c->scc_var, emit_binop(c, SpvOpULessThan, c->t_bool, a, b)); break;
        case 0x0bu: emit_store(c, c->scc_var, emit_binop(c, SpvOpULessThanEqual, c->t_bool, a, b)); break;
        case 0x0cu: /* s_bitcmp0_b32 */
            r = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b,
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, const_u32(c, 31))));
            emit_store(c, c->scc_var, emit_binop(c, SpvOpIEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x0du: /* s_bitcmp1_b32 */
            r = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b,
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, const_u32(c, 31))));
            emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        default: break;
        }
        break;

    case GFX10_ENC_SOPP:
        if (in->op == 0x0au) /* s_barrier */
        {
            spv_op(&c->sec_body, SpvOpControlBarrier, 4);
            spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
            spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
            spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsWorkgroupMemoryMask | SpvMemorySemanticsAcquireReleaseMask));
        }
        else if (in->op == 0x10u && c->prog->stage == XS_STAGE_MS && (in->simm16 & 0xf) == 3)
        {
            /* s_sendmsg GS_ALLOC_REQ in MeshEXT -> OpSetMeshOutputsEXT(m0 & 0x3ff, (m0 >> 12) & 0x3ff) */
            UINT32 m0 = emit_load(c, c->t_u32, c->m0_var);
            UINT32 nv = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, m0, const_u32(c, 0x3ffu));
            UINT32 np = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpShiftRightLogical, c->t_u32, m0, const_u32(c, 12)), const_u32(c, 0x3ffu));
            spv_op(&c->sec_body, SpvOpSetMeshOutputsEXT, 3);
            spv_put(&c->sec_body, nv);
            spv_put(&c->sec_body, np);
        }
        break;

    case GFX10_ENC_VOP1:
        emit_vop1_core(c, in->op,
                (in->op == 0x02u) ? (in->dst - GFX10_OP_VGPR0) : (in->dst - GFX10_OP_VGPR0),
                in->src0, in->literal, 0, 0, 0, false);
        break;

    case GFX10_ENC_VOP2:
        emit_vop2_core(c, in->op, in->dst - GFX10_OP_VGPR0, in->src0, in->src1,
                GFX10_OP_VCC_LO, in->literal, 0, 0, 0, false);
        break;

    case GFX10_ENC_VOPC:
        emit_vopc(c, in->op, in->dst, in->src0, in->src1, in->literal, 0, 0);
        break;

    case GFX10_ENC_VOP3:
        if (in->op < 0x100u)
        {
            emit_vopc(c, in->op, in->dst, in->src0, in->src1, in->literal, in->abs_mask, in->neg_mask);
        }
        else if (in->op < 0x140u)
        {
            emit_vop2_core(c, in->op - 0x100u, in->dst - GFX10_OP_VGPR0, in->src0, in->src1, in->src2,
                    in->literal, in->abs_mask, in->neg_mask, in->omod, in->clamp);
        }
        else if (in->op >= 0x180u && in->op < 0x200u)
        {
            emit_vop1_core(c, in->op - 0x180u, in->dst - GFX10_OP_VGPR0, in->src0,
                    in->literal, in->abs_mask, in->neg_mask, in->omod, in->clamp);
        }
        else
        {
            UINT16 dv = (in->dst >= GFX10_OP_VGPR0) ? (in->dst - GFX10_OP_VGPR0) : in->dst;
            switch (in->op)
            {
            case 0x140u: case 0x141u: case 0x14bu: /* v_mad_f32 / v_fma_f32 */
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fb, fc), in->omod, in->clamp));
                break;
            case 0x142u: case 0x143u: /* v_mad_i32_i24 / v_mad_u32_u24 */
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), const_u32(c, 0xffffffu));
                b = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 0xffffffu));
                d = rd_op_u32(c, in->src2, in->literal);
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, a, b), d));
                break;
            case 0x148u: /* v_bfe_u32 */
                wr_v_u32(c, dv, emit_triop(c, SpvOpBitFieldUExtract, c->t_u32,
                        rd_op_u32(c, in->src0, in->literal),
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 31)),
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src2, in->literal), const_u32(c, 31))));
                break;
            case 0x149u: /* v_bfe_i32 */
                wr_v_u32(c, dv, emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                        emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal)),
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 31)),
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src2, in->literal), const_u32(c, 31)))));
                break;
            case 0x14au: /* v_bfi_b32: (src0 & src1) | (~src0 & src2) */
                a = rd_op_u32(c, in->src0, in->literal);
                b = rd_op_u32(c, in->src1, in->literal);
                d = rd_op_u32(c, in->src2, in->literal);
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, b),
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_unop(c, SpvOpNot, c->t_u32, a), d)));
                break;
            case 0x151u: /* v_min3_f32 */
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, emit_glsl2(c, GLSLstd450FMin, c->t_f32,
                        emit_glsl2(c, GLSLstd450FMin, c->t_f32, fa, fb), fc), in->omod, in->clamp));
                break;
            case 0x154u: /* v_max3_f32 */
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, emit_glsl2(c, GLSLstd450FMax, c->t_f32,
                        emit_glsl2(c, GLSLstd450FMax, c->t_f32, fa, fb), fc), in->omod, in->clamp));
                break;
            case 0x157u: /* v_med3_f32 */
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, emit_glsl2(c, GLSLstd450FMax, c->t_f32,
                        emit_glsl2(c, GLSLstd450FMin, c->t_f32, fa, fb),
                        emit_glsl2(c, GLSLstd450FMin, c->t_f32, emit_glsl2(c, GLSLstd450FMax, c->t_f32, fa, fb), fc)),
                        in->omod, in->clamp));
                break;
            case 0x169u: case 0x16bu: /* v_mul_lo_u32 / i32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpIMul, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)));
                break;
            case 0x178u: /* v_xor3_b32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseXor, c->t_u32,
                        emit_binop(c, SpvOpBitwiseXor, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)),
                        rd_op_u32(c, in->src2, in->literal)));
                break;
            case 0x30fu: /* v_add_co_u32 */
                a = rd_op_u32(c, in->src0, in->literal);
                b = rd_op_u32(c, in->src1, in->literal);
                r = emit_binop(c, SpvOpIAdd, c->t_u32, a, b);
                wr_v_u32(c, dv, r);
                if (in->sdst == GFX10_OP_VCC_LO)
                    emit_store(c, c->vcc_var, emit_binop(c, SpvOpULessThan, c->t_bool, r, a));
                break;
            case 0x346u: /* v_lshl_add_u32: (src0 << (src1 & 31)) + src2 */
                a = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, rd_op_u32(c, in->src0, in->literal),
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 31)));
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, a, rd_op_u32(c, in->src2, in->literal)));
                break;
            case 0x347u: /* v_add_lshl_u32: (src0 + src1) << (src2 & 31) */
                a = emit_binop(c, SpvOpIAdd, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal));
                wr_v_u32(c, dv, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, a,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src2, in->literal), const_u32(c, 31))));
                break;
            case 0x360u: /* v_readlane_b32 (writes SGPR in->dst!) */
            {
                UINT32 scope = const_u32(c, SpvScopeSubgroup);
                UINT32 sval = rd_op_u32(c, in->src0, in->literal);
                UINT32 lane = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 31));
                c->used_subgroup_ops = true;
                r = alloc_id(c);
                spv_op(&c->sec_body, SpvOpGroupNonUniformBroadcast, 6);
                spv_put(&c->sec_body, c->t_u32);
                spv_put(&c->sec_body, r);
                spv_put(&c->sec_body, scope);
                spv_put(&c->sec_body, sval);
                spv_put(&c->sec_body, lane);
                wr_s_u32(c, in->dst, r);
                break;
            }
            case 0x36du: /* v_add3_u32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32,
                        emit_binop(c, SpvOpIAdd, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)),
                        rd_op_u32(c, in->src2, in->literal)));
                break;
            case 0x36fu: /* v_lshl_or_b32 */
                a = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, rd_op_u32(c, in->src0, in->literal),
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 31)));
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, rd_op_u32(c, in->src2, in->literal)));
                break;
            case 0x371u: /* v_and_or_b32 */
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal));
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, rd_op_u32(c, in->src2, in->literal)));
                break;
            case 0x372u: /* v_or3_b32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                        emit_binop(c, SpvOpBitwiseOr, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)),
                        rd_op_u32(c, in->src2, in->literal)));
                break;
            case 0x376u: /* v_sub_nc_i32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpISub, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)));
                break;
            case 0x37fu: /* v_add_nc_i32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)));
                break;
            default:
                break;
            }
        }
        break;

    case GFX10_ENC_VINTRP:
        /* v_interp_p1_f32 (0), v_interp_p2_f32 (1), v_interp_mov_f32 (2):
         * In SPIR-V Fragment stage, hardware already interpolates the Location input!
         * So p1 is no-op, and p2 / mov directly load component `chan` of PS input `attr`! */
        if (in->op == 1 || in->op == 2)
        {
            UINT32 var = (in->vintrp_attr < XS_MAX_SIG_ELEMS) ? c->var_ps_in[in->vintrp_attr] : 0;
            if (var)
            {
                UINT32 v4 = emit_load(c, c->t_v4f32, var);
                UINT32 ch = emit_extract(c, c->t_f32, v4, in->vintrp_chan);
                wr_v_f32(c, in->dst - GFX10_OP_VGPR0, ch);
            }
        }
        break;

    case GFX10_ENC_SMEM:
    {
        /* Scalar memory load: either loading descriptors from a table/heap or loading buffer dwords */
        UINT32 nwords = 0;
        if (in->op <= 0x04u) nwords = 1u << in->op;
        else if (in->op >= 0x08u && in->op <= 0x0cu) nwords = 1u << (in->op - 0x08u);

        if (nwords)
        {
            const struct sgpr_prov *bp = (in->sbase < MAX_SGPRS) ? &c->prov[in->sbase] : NULL;
            UINT32 off_id = const_u32(c, (UINT32)in->offset);
            if (in->soffset != GFX10_OP_NULL && in->soffset < MAX_SGPRS)
                off_id = emit_binop(c, SpvOpIAdd, c->t_u32, off_id, rd_s_u32(c, in->soffset));

            if (in->op <= 0x04u && bp
                    && (bp->kind == PROV_DESC_TABLE || bp->kind == PROV_RES_HEAP_BASE || bp->kind == PROV_SMP_HEAP_BASE)
                    && (nwords == 4 || nwords == 8))
            {
                /* Descriptor load from table/heap -> propagate exact CBV/SRV/UAV/SAMPLER provenance! */
                enum prov_kind dst_kind = PROV_HEAP_SRV;
                bool is_smp = (bp->kind == PROV_SMP_HEAP_BASE);
                UINT32 stride_shift, rel_idx, idx_var, heap_idx;
                if (bp->kind == PROV_DESC_TABLE)
                {
                    /* Check if this table is a sampler table first (16B descriptors vs 32B views) */
                    enum prov_kind probe = resolve_table_desc_kind(c, bp->root_slot, bp->static_offset_descs, nwords == 4);
                    if (probe == PROV_HEAP_SAMPLER) is_smp = true;
                }
                stride_shift = is_smp ? 4u : 5u; /* 16B sampler / 32B view */
                rel_idx = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, off_id, const_u32(c, stride_shift));
                heap_idx = rel_idx;
                if (bp->kind == PROV_DESC_TABLE)
                {
                    UINT32 static_desc_off = bp->static_offset_descs + ((UINT32)in->offset >> stride_shift);
                    UINT32 tbase = load_pc_u32(c, c->desc_table_pc_word_off + bp->pc_table_idx);
                    heap_idx = emit_binop(c, SpvOpIAdd, c->t_u32, tbase,
                            emit_binop(c, SpvOpIAdd, c->t_u32, const_u32(c, bp->static_offset_descs), rel_idx));
                    dst_kind = resolve_table_desc_kind(c, bp->root_slot, static_desc_off, nwords == 4);
                }
                else if (is_smp)
                {
                    dst_kind = PROV_HEAP_SAMPLER;
                }
                idx_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
                emit_store(c, idx_var, heap_idx);
                if (in->dst < MAX_SGPRS)
                {
                    c->prov[in->dst].kind = dst_kind;
                    c->prov[in->dst].root_slot = bp->root_slot;
                    c->prov[in->dst].dyn_idx_var = idx_var;
                    c->prov[in->dst].stride_bytes = (dst_kind == PROV_HEAP_CBV || dst_kind == PROV_ROOT_CBV) ? 16u : 0u;
                }
            }
            else
            {
                UINT32 k;
                for (k = 0; k < nwords && (in->dst + k) < MAX_SGPRS; ++k)
                {
                    UINT32 bo = k ? emit_binop(c, SpvOpIAdd, c->t_u32, off_id, const_u32(c, k * 4u)) : off_id;
                    wr_s_u32(c, in->dst + k, emit_buffer_read_u32(c, in->sbase, bo));
                }
            }
        }
        break;
    }

    case GFX10_ENC_MUBUF:
    case GFX10_ENC_MTBUF:
    {
        UINT32 byte_off = const_u32(c, (UINT32)in->offset);
        if (in->soffset != GFX10_OP_NULL)
            byte_off = emit_binop(c, SpvOpIAdd, c->t_u32, byte_off, rd_op_u32(c, in->soffset, 0));
        if (in->idxen && in->offen)
        {
            UINT32 def_stride = (in->sbase < MAX_SGPRS
                    && (c->prov[in->sbase].kind == PROV_HEAP_CBV || c->prov[in->sbase].kind == PROV_ROOT_CBV))
                    ? 16u : 4u;
            UINT32 stride = (in->sbase < MAX_SGPRS && c->prov[in->sbase].stride_bytes)
                    ? c->prov[in->sbase].stride_bytes : def_stride;
            UINT32 idx_b = emit_binop(c, SpvOpIMul, c->t_u32, rd_v_u32(c, in->vaddr), const_u32(c, stride));
            byte_off = emit_binop(c, SpvOpIAdd, c->t_u32, byte_off,
                    emit_binop(c, SpvOpIAdd, c->t_u32, idx_b, rd_v_u32(c, in->vaddr + 1)));
        }
        else if (in->idxen)
        {
            UINT32 def_stride = (in->sbase < MAX_SGPRS
                    && (c->prov[in->sbase].kind == PROV_HEAP_CBV || c->prov[in->sbase].kind == PROV_ROOT_CBV))
                    ? 16u : 4u;
            UINT32 stride = (in->sbase < MAX_SGPRS && c->prov[in->sbase].stride_bytes)
                    ? c->prov[in->sbase].stride_bytes : def_stride;
            byte_off = emit_binop(c, SpvOpIAdd, c->t_u32, byte_off,
                    emit_binop(c, SpvOpIMul, c->t_u32, rd_v_u32(c, in->vaddr), const_u32(c, stride)));
        }
        else if (in->offen)
        {
            byte_off = emit_binop(c, SpvOpIAdd, c->t_u32, byte_off, rd_v_u32(c, in->vaddr));
        }

        if (in->enc == GFX10_ENC_MTBUF || in->op <= 0x0fu)
        {
            UINT32 n = 1;
            if (in->op == 0x01u || in->op == 0x0du) n = 2;
            else if (in->op == 0x02u || in->op == 0x0fu) n = 3;
            else if (in->op == 0x03u || in->op == 0x0eu) n = 4;
            if (in->enc == GFX10_ENC_MTBUF && in->op >= 4 && in->op <= 7)
            {
                UINT32 k, sw = (in->op - 4u) + 1u;
                for (k = 0; k < sw; ++k)
                {
                    UINT32 bo = k ? emit_binop(c, SpvOpIAdd, c->t_u32, byte_off, const_u32(c, k * 4u)) : byte_off;
                    emit_buffer_write_u32(c, in->sbase, bo, rd_v_u32(c, in->vdata + k));
                }
            }
            else if (in->op >= 0x04u && in->op <= 0x07u)
            {
                UINT32 k, sw = (in->op - 0x04u) + 1u;
                for (k = 0; k < sw; ++k)
                {
                    UINT32 bo = k ? emit_binop(c, SpvOpIAdd, c->t_u32, byte_off, const_u32(c, k * 4u)) : byte_off;
                    emit_buffer_write_u32(c, in->sbase, bo, rd_v_u32(c, in->vdata + k));
                }
            }
            else
            {
                UINT32 k;
                for (k = 0; k < n; ++k)
                {
                    UINT32 bo = k ? emit_binop(c, SpvOpIAdd, c->t_u32, byte_off, const_u32(c, k * 4u)) : byte_off;
                    wr_v_u32(c, in->vdata + k, emit_buffer_read_u32(c, in->sbase, bo));
                }
            }
        }
        else if (in->op >= 0x18u && in->op <= 0x1fu)
        {
            UINT32 k, sw = 1;
            if (in->op == 0x1du) sw = 2;
            else if (in->op == 0x1fu) sw = 3;
            else if (in->op == 0x1eu) sw = 4;
            for (k = 0; k < sw; ++k)
            {
                UINT32 bo = k ? emit_binop(c, SpvOpIAdd, c->t_u32, byte_off, const_u32(c, k * 4u)) : byte_off;
                emit_buffer_write_u32(c, in->sbase, bo, rd_v_u32(c, in->vdata + k));
            }
        }
        break;
    }

    case GFX10_ENC_DS:
        if (c->lds_var)
        {
            UINT32 addr = emit_binop(c, SpvOpShiftRightLogical, c->t_u32,
                    emit_binop(c, SpvOpIAdd, c->t_u32, rd_v_u32(c, in->vaddr), const_u32(c, (UINT32)in->offset)),
                    const_u32(c, 2));
            UINT32 ptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_wg_u32);
            spv_put(&c->sec_body, ptr);
            spv_put(&c->sec_body, c->lds_var);
            spv_put(&c->sec_body, addr);
            if (in->op == 0x0du) /* ds_write_b32 */
                emit_store(c, ptr, rd_v_u32(c, in->vdata));
            else if (in->op == 0x36u) /* ds_read_b32 */
                wr_v_u32(c, in->dst - GFX10_OP_VGPR0, emit_load(c, c->t_u32, ptr));
            else if (in->op == 0x00u || in->op == 0x20u) /* ds_add[_rtn]_u32 */
            {
                UINT32 scope = const_u32(c, SpvScopeWorkgroup);
                UINT32 sem0  = const_u32(c, 0);
                UINT32 vval  = rd_v_u32(c, in->vdata);
                r = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAtomicIAdd, 7);
                spv_put(&c->sec_body, c->t_u32);
                spv_put(&c->sec_body, r);
                spv_put(&c->sec_body, ptr);
                spv_put(&c->sec_body, scope);
                spv_put(&c->sec_body, sem0);
                spv_put(&c->sec_body, vval);
                if (in->op == 0x20u) wr_v_u32(c, in->dst - GFX10_OP_VGPR0, r);
            }
        }
        break;

    case GFX10_ENC_MIMG:
    {
        /* Image load/store/sample on mutable heap (2D textures) */
        const struct sgpr_prov *ip = (in->sbase < MAX_SGPRS) ? &c->prov[in->sbase] : NULL;
        const struct sgpr_prov *sp = (in->ssamp < MAX_SGPRS) ? &c->prov[in->ssamp] : NULL;
        UINT32 va0 = in->mimg_nsa_count ? in->mimg_vaddrs[0] : in->vaddr;
        UINT32 va1 = in->mimg_nsa_count ? in->mimg_vaddrs[1] : (in->vaddr + 1);
        UINT32 heap_idx = (ip && ip->dyn_idx_var) ? emit_load(c, c->t_u32, ip->dyn_idx_var) : const_u32(c, ip ? ip->static_offset_descs : 0);

        ensure_img_2d_types(c);
        if (in->op >= 0x20u && in->op <= 0x3fu) /* image_sample* */
        {
            UINT32 tarr = ensure_heap_array(c, &c->var_heap_tex2d_srv, c->t_img_2d_srv, c->mutable_heap_set);
            UINT32 tptr = alloc_id(c), img, smp, simg, uv, res_v4;
            UINT32 k, dst_v = in->vdata;

            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_uc_img_2d_srv); spv_put(&c->sec_body, tptr);
            spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, heap_idx);
            img = emit_load(c, c->t_img_2d_srv, tptr);

            if ((sp && sp->kind == PROV_STATIC_SAMPLER)
                    || ((!sp || sp->kind == PROV_NONE) && c->rs && c->rs->num_static_samplers > 0))
            {
                UINT32 ss_var = ensure_static_sampler(c, (sp && sp->kind == PROV_STATIC_SAMPLER) ? sp->binding : 0u);
                smp = emit_load(c, c->t_sampler, ss_var);
            }
            else
            {
                UINT32 sarr = ensure_heap_array(c, &c->var_heap_sampler, c->t_sampler, c->sampler_heap_set);
                UINT32 smp_idx = (sp && sp->dyn_idx_var) ? emit_load(c, c->t_u32, sp->dyn_idx_var)
                                                         : const_u32(c, sp ? sp->static_offset_descs : 0);
                UINT32 sptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->t_ptr_uc_sampler); spv_put(&c->sec_body, sptr);
                spv_put(&c->sec_body, sarr); spv_put(&c->sec_body, smp_idx);
                smp = emit_load(c, c->t_sampler, sptr);
            }

            simg = emit_binop(c, SpvOpSampledImage, c->t_sampled_img_2d, img, smp);
            {
                UINT32 fu = emit_bitcast(c, c->t_f32, rd_v_u32(c, va0));
                UINT32 fv = emit_bitcast(c, c->t_f32, rd_v_u32(c, va1));
                uv = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 5);
                spv_put(&c->sec_body, c->t_v2f32); spv_put(&c->sec_body, uv);
                spv_put(&c->sec_body, fu);
                spv_put(&c->sec_body, fv);
            }

            res_v4 = alloc_id(c);
            if (c->prog->stage == XS_STAGE_PS && (in->op == 0x20u || in->op == 0x25u))
            {
                spv_op(&c->sec_body, SpvOpImageSampleImplicitLod, 5);
                spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, res_v4);
                spv_put(&c->sec_body, simg); spv_put(&c->sec_body, uv);
            }
            else
            {
                UINT32 lod0 = const_f32_bits(c, 0);
                spv_op(&c->sec_body, SpvOpImageSampleExplicitLod, 7);
                spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, res_v4);
                spv_put(&c->sec_body, simg); spv_put(&c->sec_body, uv);
                spv_put(&c->sec_body, SpvImageOperandsLodMask);
                spv_put(&c->sec_body, lod0);
            }
            for (k = 0; k < 4; ++k)
                if (in->dmask & (1u << k))
                    wr_v_f32(c, dst_v++, emit_extract(c, c->t_f32, res_v4, k));
        }
        else if (in->op <= 0x05u) /* image_load* */
        {
            UINT32 tarr = ensure_heap_array(c, &c->var_heap_tex2d_srv, c->t_img_2d_srv, c->mutable_heap_set);
            UINT32 tptr = alloc_id(c), img, coord, res_v4, k, dst_v = in->vdata;
            UINT32 cx, cy, lod0;
            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_uc_img_2d_srv); spv_put(&c->sec_body, tptr);
            spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, heap_idx);
            img = emit_load(c, c->t_img_2d_srv, tptr);

            cx = rd_v_u32(c, va0);
            cy = rd_v_u32(c, va1);
            coord = alloc_id(c);
            spv_op(&c->sec_body, SpvOpCompositeConstruct, 5);
            spv_put(&c->sec_body, c->t_v2u32); spv_put(&c->sec_body, coord);
            spv_put(&c->sec_body, cx); spv_put(&c->sec_body, cy);

            lod0 = const_u32(c, 0);
            res_v4 = alloc_id(c);
            spv_op(&c->sec_body, SpvOpImageFetch, 7);
            spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, res_v4);
            spv_put(&c->sec_body, img); spv_put(&c->sec_body, coord);
            spv_put(&c->sec_body, SpvImageOperandsLodMask); spv_put(&c->sec_body, lod0);
            for (k = 0; k < 4; ++k)
                if (in->dmask & (1u << k))
                    wr_v_f32(c, dst_v++, emit_extract(c, c->t_f32, res_v4, k));
        }
        else if (in->op >= 0x08u && in->op <= 0x0bu) /* image_store* */
        {
            UINT32 uarr = ensure_heap_array(c, &c->var_heap_tex2d_uav, c->t_img_2d_uav, c->mutable_heap_set);
            UINT32 uptr = alloc_id(c), img, coord, val, k, src_v = in->vdata;
            UINT32 ch[4], cx, cy;
            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_uc_img_2d_uav); spv_put(&c->sec_body, uptr);
            spv_put(&c->sec_body, uarr); spv_put(&c->sec_body, heap_idx);
            img = emit_load(c, c->t_img_2d_uav, uptr);

            cx = rd_v_u32(c, va0);
            cy = rd_v_u32(c, va1);
            coord = alloc_id(c);
            spv_op(&c->sec_body, SpvOpCompositeConstruct, 5);
            spv_put(&c->sec_body, c->t_v2u32); spv_put(&c->sec_body, coord);
            spv_put(&c->sec_body, cx); spv_put(&c->sec_body, cy);

            for (k = 0; k < 4; ++k)
                ch[k] = (in->dmask & (1u << k)) ? emit_bitcast(c, c->t_f32, rd_v_u32(c, src_v++)) : const_f32_bits(c, 0);
            val = alloc_id(c);
            spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
            spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, val);
            spv_put(&c->sec_body, ch[0]); spv_put(&c->sec_body, ch[1]);
            spv_put(&c->sec_body, ch[2]); spv_put(&c->sec_body, ch[3]);

            spv_op(&c->sec_body, SpvOpImageWrite, 4);
            spv_put(&c->sec_body, img); spv_put(&c->sec_body, coord); spv_put(&c->sec_body, val);
        }
        break;
    }

    case GFX10_ENC_EXP:
    {
        UINT32 ch[4], fch[4];
        UINT32 k;
        if (in->exp_compr)
        {
            /* Compressed FP16 export (fallback if unpatched) */
            UINT32 lo = emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, rd_v_u32(c, in->exp_vsrc[0]));
            UINT32 hi = emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, rd_v_u32(c, in->exp_vsrc[2]));
            ch[0] = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, lo, 0));
            ch[1] = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, lo, 1));
            ch[2] = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, hi, 0));
            ch[3] = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, hi, 1));
        }
        else
        {
            for (k = 0; k < 4; ++k)
                ch[k] = (in->exp_en & (1u << k)) ? rd_v_u32(c, in->exp_vsrc[k]) : const_u32(c, 0);
        }

        if (in->exp_target == 12 && c->var_gl_position) /* exp pos0 */
        {
            UINT32 v4;
            for (k = 0; k < 4; ++k) fch[k] = emit_bitcast(c, c->t_f32, ch[k]);
            v4 = alloc_id(c);
            spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
            spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, v4);
            for (k = 0; k < 4; ++k) spv_put(&c->sec_body, fch[k]);
            emit_store(c, c->var_gl_position, v4);
        }
        else if (in->exp_target >= 32 && in->exp_target < 64) /* exp param<n> */
        {
            UINT32 p = in->exp_target - 32u;
            if (p < XS_MAX_SIG_ELEMS && c->var_vs_out[p])
            {
                UINT32 v4;
                for (k = 0; k < 4; ++k) fch[k] = emit_bitcast(c, c->t_f32, ch[k]);
                v4 = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, v4);
                for (k = 0; k < 4; ++k) spv_put(&c->sec_body, fch[k]);
                emit_store(c, c->var_vs_out[p], v4);
            }
        }
        else if (in->exp_target < 8 && c->var_ps_out[in->exp_target]) /* exp mrt<n> */
        {
            UINT32 m = in->exp_target;
            UINT32 ctype = c->ps_out_comp_type[m];
            UINT32 v4;
            for (k = 0; k < 4; ++k)
            {
                if (ctype == XS_COMP_UINT32) fch[k] = ch[k];
                else if (ctype == XS_COMP_SINT32) fch[k] = emit_bitcast(c, c->t_i32, ch[k]);
                else fch[k] = emit_bitcast(c, c->t_f32, ch[k]);
            }
            v4 = alloc_id(c);
            spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
            spv_put(&c->sec_body, c->ps_out_type_id[m]);
            spv_put(&c->sec_body, v4);
            for (k = 0; k < 4; ++k) spv_put(&c->sec_body, fch[k]);
            emit_store(c, c->var_ps_out[m], v4);
        }
        else if (in->exp_target == 8 && c->var_frag_depth) /* exp mrtz */
        {
            emit_store(c, c->var_frag_depth, emit_bitcast(c, c->t_f32, ch[0]));
        }
        break;
    }

    default:
        break;
    }
}

/* ============================================================================
 * Basic-Block Discovery, Stage I/O Setup, and Final SPIR-V Assembly
 * ============================================================================ */

static int find_block_by_pc(const UINT32 *bb_pcs, UINT32 num_bbs, UINT32 pc)
{
    UINT32 i;
    for (i = 0; i < num_bbs; ++i)
        if (bb_pcs[i] == pc) return (int)i;
    return -1;
}

static void add_block_pc(UINT32 *bb_pcs, UINT32 *num_bbs, UINT32 pc, UINT32 max_pc)
{
    UINT32 i, j;
    if (pc >= max_pc || *num_bbs >= MAX_BLOCKS) return;
    for (i = 0; i < *num_bbs; ++i)
    {
        if (bb_pcs[i] == pc) return;
        if (bb_pcs[i] > pc)
        {
            for (j = *num_bbs; j > i; --j) bb_pcs[j] = bb_pcs[j - 1];
            bb_pcs[i] = pc;
            (*num_bbs)++;
            return;
        }
    }
    bb_pcs[(*num_bbs)++] = pc;
}

static void init_core_types(struct spv_ctx *c)
{
    c->t_void = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeVoid, 2); spv_put(&c->sec_types, c->t_void);

    c->t_fn_void = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeFunction, 3); spv_put(&c->sec_types, c->t_fn_void); spv_put(&c->sec_types, c->t_void);

    c->t_bool = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeBool, 2); spv_put(&c->sec_types, c->t_bool);

    c->t_u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeInt, 4); spv_put(&c->sec_types, c->t_u32); spv_put(&c->sec_types, 32); spv_put(&c->sec_types, 0);

    c->t_i32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeInt, 4); spv_put(&c->sec_types, c->t_i32); spv_put(&c->sec_types, 32); spv_put(&c->sec_types, 1);

    c->t_f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeFloat, 3); spv_put(&c->sec_types, c->t_f32); spv_put(&c->sec_types, 32);

    c->t_v2f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeVector, 4); spv_put(&c->sec_types, c->t_v2f32); spv_put(&c->sec_types, c->t_f32); spv_put(&c->sec_types, 2);

    c->t_v3f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeVector, 4); spv_put(&c->sec_types, c->t_v3f32); spv_put(&c->sec_types, c->t_f32); spv_put(&c->sec_types, 3);

    c->t_v4f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeVector, 4); spv_put(&c->sec_types, c->t_v4f32); spv_put(&c->sec_types, c->t_f32); spv_put(&c->sec_types, 4);

    c->t_v2u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeVector, 4); spv_put(&c->sec_types, c->t_v2u32); spv_put(&c->sec_types, c->t_u32); spv_put(&c->sec_types, 2);

    c->t_v3u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeVector, 4); spv_put(&c->sec_types, c->t_v3u32); spv_put(&c->sec_types, c->t_u32); spv_put(&c->sec_types, 3);

    c->t_v4u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeVector, 4); spv_put(&c->sec_types, c->t_v4u32); spv_put(&c->sec_types, c->t_u32); spv_put(&c->sec_types, 4);

    c->t_v4i32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeVector, 4); spv_put(&c->sec_types, c->t_v4i32); spv_put(&c->sec_types, c->t_i32); spv_put(&c->sec_types, 4);

    c->t_ptr_fn_u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_fn_u32); spv_put(&c->sec_types, SpvStorageClassFunction); spv_put(&c->sec_types, c->t_u32);

    c->t_ptr_fn_bool = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_fn_bool); spv_put(&c->sec_types, SpvStorageClassFunction); spv_put(&c->sec_types, c->t_bool);

    c->t_ptr_in_f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_in_f32); spv_put(&c->sec_types, SpvStorageClassInput); spv_put(&c->sec_types, c->t_f32);

    c->t_ptr_in_v4f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_in_v4f32); spv_put(&c->sec_types, SpvStorageClassInput); spv_put(&c->sec_types, c->t_v4f32);

    c->t_ptr_in_u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_in_u32); spv_put(&c->sec_types, SpvStorageClassInput); spv_put(&c->sec_types, c->t_u32);

    c->t_ptr_in_v3u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_in_v3u32); spv_put(&c->sec_types, SpvStorageClassInput); spv_put(&c->sec_types, c->t_v3u32);

    c->t_ptr_in_bool = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_in_bool); spv_put(&c->sec_types, SpvStorageClassInput); spv_put(&c->sec_types, c->t_bool);

    c->t_ptr_out_f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_out_f32); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, c->t_f32);

    c->t_ptr_out_v4f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_out_v4f32); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, c->t_v4f32);

    c->t_ptr_out_v4u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_out_v4u32); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, c->t_v4u32);

    c->t_ptr_out_v4i32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_out_v4i32); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, c->t_v4i32);

    c->c_true = alloc_id(c);
    spv_op(&c->sec_types, SpvOpConstantTrue, 3); spv_put(&c->sec_types, c->t_bool); spv_put(&c->sec_types, c->c_true);

    c->c_false = alloc_id(c);
    spv_op(&c->sec_types, SpvOpConstantFalse, 3); spv_put(&c->sec_types, c->t_bool); spv_put(&c->sec_types, c->c_false);
}

static UINT32 add_global_var(struct spv_ctx *c, UINT32 ptr_tid, UINT32 sc)
{
    UINT32 id = alloc_id(c);
    spv_op(&c->sec_types, SpvOpVariable, 4);
    spv_put(&c->sec_types, ptr_tid);
    spv_put(&c->sec_types, id);
    spv_put(&c->sec_types, sc);
    if (sc == SpvStorageClassInput || sc == SpvStorageClassOutput)
        add_iface(c, id);
    return id;
}

static void seed_stage_and_abi(struct spv_ctx *c)
{
    const struct xs_fssm_program *p = c->prog;
    const struct xs_root_sig *rs = c->rs;
    UINT32 i;

    /* Root signature layout matching libs/vkd3d */
    if (rs)
    {
        c->vk_set_count = rs->vk_set_count;
        c->root_desc_set = rs->root_desc_set;
        c->static_samp_set = rs->static_samp_set;
        c->desc_table_pc_word_off = rs->desc_table_pc_offset / 4u;
    }
    c->sampler_heap_set = c->vk_set_count + 0u;
    c->mutable_heap_set = c->vk_set_count + 2u;

    /* Function state vars */
    c->scc_var  = alloc_fn_var(c, c->t_ptr_fn_bool, c->c_false);
    c->vcc_var  = alloc_fn_var(c, c->t_ptr_fn_bool, c->c_false);
    c->exec_var = alloc_fn_var(c, c->t_ptr_fn_bool, c->c_true);
    c->m0_var   = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));

    /* Optional LDS workgroup memory */
    if (p->lds_bytes > 0)
    {
        UINT32 t_arr, t_ptr, c_lds;
        c->lds_dwords = (p->lds_bytes + 3u) / 4u;
        if (c->lds_dwords > 16384u) c->lds_dwords = 16384u;
        c_lds = const_u32(c, c->lds_dwords);
        t_arr = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeArray, 4);
        spv_put(&c->sec_types, t_arr); spv_put(&c->sec_types, c->t_u32); spv_put(&c->sec_types, c_lds);
        t_ptr = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, t_ptr); spv_put(&c->sec_types, SpvStorageClassWorkgroup); spv_put(&c->sec_types, t_arr);
        c->t_ptr_wg_u32 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, c->t_ptr_wg_u32); spv_put(&c->sec_types, SpvStorageClassWorkgroup); spv_put(&c->sec_types, c->t_u32);
        c->lds_var = add_global_var(c, t_ptr, SpvStorageClassWorkgroup);
    }

    /* Seed user-data SGPR provenance from FSSM root_layout & used_res */
    for (i = 0; i < p->root_layout_count; ++i)
    {
        const struct xs_fssm_root_layout *rl = &p->root_layout[i];
        UINT32 sgpr = rl->first_user_data;
        UINT32 slot = rl->root_slot;
        const struct xs_root_param *rp = (rs && slot < rs->num_params) ? &rs->params[slot] : NULL;

        if (sgpr >= MAX_SGPRS) continue;
        if (rl->root_type == XS_ROOT_CONSTANTS)
        {
            UINT32 k, n = rl->num_sgprs ? rl->num_sgprs : (rp ? rp->num_dwords : 1u);
            UINT32 base_w = rp ? (rp->pc_offset / 4u) : 0u;
            for (k = 0; k < n && (sgpr + k) < MAX_SGPRS; ++k)
                wr_s_u32(c, sgpr + k, load_pc_u32(c, base_w + k));
        }
        else if (rl->root_type == XS_ROOT_DESCRIPTOR)
        {
            enum prov_kind pk = PROV_ROOT_SRV;
            UINT32 bind = rp ? rp->vk_binding : 0u;
            if (rp && rp->type == D3D12_ROOT_PARAMETER_TYPE_CBV) pk = PROV_ROOT_CBV;
            else if (rp && rp->type == D3D12_ROOT_PARAMETER_TYPE_UAV) pk = PROV_ROOT_UAV;
            else
            {
                UINT32 j;
                for (j = 0; j < p->used_res_count; ++j)
                {
                    if (p->used_res[j].root_slot == slot)
                    {
                        if (p->used_res[j].res_type == XS_RES_UAV) pk = PROV_ROOT_UAV;
                        else if (p->used_res[j].res_type == XS_RES_CBV) pk = PROV_ROOT_CBV;
                        break;
                    }
                }
            }
            c->prov[sgpr].kind = pk;
            c->prov[sgpr].set = c->root_desc_set;
            c->prov[sgpr].binding = bind;
            c->prov[sgpr].stride_bytes = 4u;
        }
        else if (rl->root_type == XS_ROOT_TABLE)
        {
            /* Each rl[] entry for XS_ROOT_TABLE describes one range inside root_slot;
             * the shader's SMEM offset is ALREADY relative to the table base SGPR! */
            c->prov[sgpr].kind = PROV_DESC_TABLE;
            c->prov[sgpr].root_slot = slot;
            c->prov[sgpr].pc_table_idx = rp ? rp->table_idx : 0u;
            c->prov[sgpr].static_offset_descs = 0u;
        }
        else if (rl->root_type == XS_ROOT_RESOURCE_HEAP)
        {
            c->prov[sgpr].kind = PROV_RES_HEAP_BASE;
        }
        else if (rl->root_type == XS_ROOT_SAMPLER_HEAP)
        {
            c->prov[sgpr].kind = PROV_SMP_HEAP_BASE;
        }
    }

    /* Stage-specific inputs, outputs, and system live-ins */
    if (p->stage == XS_STAGE_VS)
    {
        c->var_gl_position = add_global_var(c, c->t_ptr_out_v4f32, SpvStorageClassOutput);
        add_decor1(c, c->var_gl_position, SpvDecorationBuiltIn, SpvBuiltInPosition);

        /* VertexIndex -> v0, InstanceIndex -> v3 */
        c->var_vertex_id = add_global_var(c, c->t_ptr_in_u32, SpvStorageClassInput);
        add_decor1(c, c->var_vertex_id, SpvDecorationBuiltIn, SpvBuiltInVertexIndex);
        emit_store(c, get_v_var(c, 0), emit_load(c, c->t_u32, c->var_vertex_id));

        for (i = 0; i < p->vs_input_count; ++i)
        {
            UINT32 loc = p->vs_inputs[i].row;
            UINT32 ivar = add_global_var(c, c->t_ptr_in_v4f32, SpvStorageClassInput);
            UINT32 v4, k;
            add_decor1(c, ivar, SpvDecorationLocation, loc);
            c->var_vs_in[i] = ivar;
            v4 = emit_load(c, c->t_v4f32, ivar);
            for (k = 0; k < 4; ++k)
                if (p->vs_inputs[i].mask & (1u << k))
                    emit_store(c, get_v_var(c, p->vs_inputs[i].vgpr0 + k),
                            emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, v4, k)));
        }

        for (i = 0; i < p->vs_output_count; ++i)
        {
            UINT32 par = p->vs_outputs[i].param;
            UINT32 loc = p->vs_outputs[i].row;
            if (par < XS_MAX_SIG_ELEMS && !c->var_vs_out[par])
            {
                UINT32 ovar = add_global_var(c, c->t_ptr_out_v4f32, SpvStorageClassOutput);
                add_decor1(c, ovar, SpvDecorationLocation, loc);
                c->var_vs_out[par] = ovar;
            }
        }
    }
    else if (p->stage == XS_STAGE_PS)
    {
        for (i = 0; i < p->ps_input_count; ++i)
        {
            UINT32 attr = p->ps_inputs[i].attr;
            UINT32 loc = p->ps_inputs[i].sig_row;
            if (attr < XS_MAX_SIG_ELEMS && !c->var_ps_in[attr])
            {
                UINT32 ivar = add_global_var(c, c->t_ptr_in_v4f32, SpvStorageClassInput);
                add_decor1(c, ivar, SpvDecorationLocation, loc);
                if (p->ps_inputs[i].flags & 1u) add_decor(c, ivar, SpvDecorationFlat);
                else if (p->ps_inputs[i].flags & 2u) add_decor(c, ivar, SpvDecorationNoPerspective);
                c->var_ps_in[attr] = ivar;
            }
        }

        /* FragCoord into v2..v5 if SPI_PS_INPUT_ADDR requests position */
        if (p->spi_ps_input_addr & 0x3c0u)
        {
            UINT32 fc, k;
            c->var_frag_coord = add_global_var(c, c->t_ptr_in_v4f32, SpvStorageClassInput);
            add_decor1(c, c->var_frag_coord, SpvDecorationBuiltIn, SpvBuiltInFragCoord);
            fc = emit_load(c, c->t_v4f32, c->var_frag_coord);
            for (k = 0; k < 4; ++k)
                emit_store(c, get_v_var(c, 2 + k), emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, fc, k)));
        }

        /* MRT outputs matching OSG1 component types */
        for (i = 0; i < p->output_count; ++i)
        {
            const struct xs_sig_elem *o = &p->outputs[i];
            if (o->system_value == 64 || _stricmp(o->semantic_name, "SV_Target") == 0)
            {
                UINT32 m = o->semantic_index;
                if (m < 8 && !c->var_ps_out[m])
                {
                    UINT32 ptr_t = c->t_ptr_out_v4f32;
                    UINT32 val_t = c->t_v4f32;
                    if (o->comp_type == XS_COMP_UINT32) { ptr_t = c->t_ptr_out_v4u32; val_t = c->t_v4u32; }
                    else if (o->comp_type == XS_COMP_SINT32) { ptr_t = c->t_ptr_out_v4i32; val_t = c->t_v4i32; }
                    c->var_ps_out[m] = add_global_var(c, ptr_t, SpvStorageClassOutput);
                    add_decor1(c, c->var_ps_out[m], SpvDecorationLocation, m);
                    c->ps_out_comp_type[m] = o->comp_type;
                    c->ps_out_type_id[m] = val_t;
                }
            }
            else if (o->system_value == 65 || _stricmp(o->semantic_name, "SV_Depth") == 0)
            {
                if (!c->var_frag_depth)
                {
                    c->var_frag_depth = add_global_var(c, c->t_ptr_out_f32, SpvStorageClassOutput);
                    add_decor1(c, c->var_frag_depth, SpvDecorationBuiltIn, SpvBuiltInFragDepth);
                }
            }
        }
        /* Ensure MRT0 exists if OSG1 didn't list one */
        if (!c->var_ps_out[0] && !c->var_frag_depth)
        {
            c->var_ps_out[0] = add_global_var(c, c->t_ptr_out_v4f32, SpvStorageClassOutput);
            add_decor1(c, c->var_ps_out[0], SpvDecorationLocation, 0);
            c->ps_out_comp_type[0] = XS_COMP_FLOAT32;
            c->ps_out_type_id[0] = c->t_v4f32;
        }
    }
    else if (p->stage == XS_STAGE_CS)
    {
        UINT32 lid, wgid, user_sgprs, next_tgid_s;
        c->var_local_id = add_global_var(c, c->t_ptr_in_v3u32, SpvStorageClassInput);
        add_decor1(c, c->var_local_id, SpvDecorationBuiltIn, SpvBuiltInLocalInvocationId);
        lid = emit_load(c, c->t_v3u32, c->var_local_id);
        emit_store(c, get_v_var(c, 0), emit_extract(c, c->t_u32, lid, 0));
        emit_store(c, get_v_var(c, 1), emit_extract(c, c->t_u32, lid, 1));
        emit_store(c, get_v_var(c, 2), emit_extract(c, c->t_u32, lid, 2));

        c->var_workgroup_id = add_global_var(c, c->t_ptr_in_v3u32, SpvStorageClassInput);
        add_decor1(c, c->var_workgroup_id, SpvDecorationBuiltIn, SpvBuiltInWorkgroupId);
        wgid = emit_load(c, c->t_v3u32, c->var_workgroup_id);

        user_sgprs = (p->cs_rsrc2 >> 1) & 0x1fu;
        next_tgid_s = user_sgprs;
        if (p->cs_rsrc2 & (1u << 7)) /* TGID_X_EN */
            wr_s_u32(c, next_tgid_s++, emit_extract(c, c->t_u32, wgid, 0));
        if (p->cs_rsrc2 & (1u << 8)) /* TGID_Y_EN */
            wr_s_u32(c, next_tgid_s++, emit_extract(c, c->t_u32, wgid, 1));
        if (p->cs_rsrc2 & (1u << 9)) /* TGID_Z_EN */
            wr_s_u32(c, next_tgid_s++, emit_extract(c, c->t_u32, wgid, 2));
    }
    else if (p->stage == XS_STAGE_MS)
    {
        UINT32 lid = 0;
        c->var_local_id = add_global_var(c, c->t_ptr_in_v3u32, SpvStorageClassInput);
        add_decor1(c, c->var_local_id, SpvDecorationBuiltIn, SpvBuiltInLocalInvocationId);
        lid = emit_load(c, c->t_v3u32, c->var_local_id);
        emit_store(c, get_v_var(c, 0), emit_extract(c, c->t_u32, lid, 0));
    }
}

bool xs_spirv_compile_fssm(const struct xs_fssm_program *prog, const struct xs_root_sig *rs,
        struct xs_spirv_result *out)
{
    struct spv_ctx *c;
    struct xs_gfx10_inst *insts = NULL;
    UINT32 *bb_pcs = NULL, *bb_lbls = NULL;
    UINT32 num_insts = 0, num_bbs = 0, pc = 0, i;
    UINT32 entry_lbl, spv_ver;
    UINT32 total_words, *words;
    UINT32 pos = 0;
    struct spv_buf fn_hdr = {0};

    if (!prog || !prog->code || !prog->code_dwords || !out)
        return false;
    memset(out, 0, sizeof(*out));

    c = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c));
    insts = HeapAlloc(GetProcessHeap(), 0, MAX_INSTS * sizeof(*insts));
    bb_pcs = HeapAlloc(GetProcessHeap(), 0, MAX_BLOCKS * sizeof(*bb_pcs));
    bb_lbls = HeapAlloc(GetProcessHeap(), 0, MAX_BLOCKS * sizeof(*bb_lbls));
    if (!c || !insts || !bb_pcs || !bb_lbls)
    {
        HeapFree(GetProcessHeap(), 0, c);
        HeapFree(GetProcessHeap(), 0, insts);
        HeapFree(GetProcessHeap(), 0, bb_pcs);
        HeapFree(GetProcessHeap(), 0, bb_lbls);
        return false;
    }

    /* Pass 1: Decode instruction stream */
    {
        UINT32 max_branch_pc = 0;
        while (pc < prog->code_dwords && num_insts < MAX_INSTS)
        {
            struct xs_gfx10_inst *in = &insts[num_insts];
            UINT32 sz = xs_gfx10_decode(prog->code, prog->code_dwords, pc, in);
            num_insts++;
            if (in->enc == GFX10_ENC_SOPP && (in->op == 0x02u || (in->op >= 0x04u && in->op <= 0x09u)))
            {
                INT32 tgt = (INT32)pc + (INT32)sz + (INT32)in->simm16;
                if (tgt >= 0 && (UINT32)tgt < prog->code_dwords && (UINT32)tgt > max_branch_pc)
                    max_branch_pc = (UINT32)tgt;
            }
            pc += sz;
            if (in->enc == GFX10_ENC_SOPP && (in->op == 0x01u || in->op == 0x1fu || in->op == 0x1bu || in->op == 0x1eu))
            {
                if (pc > max_branch_pc) break;
            }
        }
    }

    /* Pass 2: Build sorted basic-block PC table */
    add_block_pc(bb_pcs, &num_bbs, 0, prog->code_dwords);
    for (i = 0; i < num_insts; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];
        if (in->enc == GFX10_ENC_SOPP && (in->op == 0x02u || (in->op >= 0x04u && in->op <= 0x09u)))
        {
            INT32 tgt = (INT32)in->pc_dword + (INT32)in->size_dwords + (INT32)in->simm16;
            if (tgt >= 0) add_block_pc(bb_pcs, &num_bbs, (UINT32)tgt, prog->code_dwords);
            add_block_pc(bb_pcs, &num_bbs, in->pc_dword + in->size_dwords, prog->code_dwords);
        }
        else if (in->enc == GFX10_ENC_SOPP && (in->op == 0x01u || in->op == 0x1fu))
        {
            if (i + 1 < num_insts)
                add_block_pc(bb_pcs, &num_bbs, insts[i + 1].pc_dword, prog->code_dwords);
        }
    }

    /* Initialize SPIR-V builder */
    c->prog = prog;
    c->rs = rs;
    c->next_id = 1;
    c->glsl_ext_id = alloc_id(c);
    c->main_fn_id = alloc_id(c);
    c->is_multi_block = (num_bbs > 1);

    init_core_types(c);
    seed_stage_and_abi(c);

    if (!c->is_multi_block)
    {
        /* Fast straight-line path (single basic block -> zero loop/switch overhead!) */
        for (i = 0; i < num_insts; ++i)
            emit_inst(c, &insts[i]);
        spv_op(&c->sec_body, SpvOpReturn, 1);
    }
    else
    {
        /* Structured Vulkan OpLoopMerge + OpSwitch %pc state machine */
        UINT32 loop_hdr = alloc_id(c), loop_body = alloc_id(c);
        UINT32 switch_merge = alloc_id(c), loop_cont = alloc_id(c), loop_merge = alloc_id(c);
        UINT32 bb_default = alloc_id(c);
        UINT32 b, cur_pc, is_exit;

        c->pc_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
        c->switch_merge_lbl = switch_merge;
        for (b = 0; b < num_bbs; ++b) bb_lbls[b] = alloc_id(c);

        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, loop_hdr);

        /* Loop header: exit when pc == 0xffffffff */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, loop_hdr);
        cur_pc = emit_load(c, c->t_u32, c->pc_var);
        is_exit = emit_binop(c, SpvOpIEqual, c->t_bool, cur_pc, const_u32(c, 0xffffffffu));
        spv_op(&c->sec_body, SpvOpLoopMerge, 4);
        spv_put(&c->sec_body, loop_merge); spv_put(&c->sec_body, loop_cont); spv_put(&c->sec_body, SpvLoopControlMaskNone);
        spv_op(&c->sec_body, SpvOpBranchConditional, 4);
        spv_put(&c->sec_body, is_exit); spv_put(&c->sec_body, loop_merge); spv_put(&c->sec_body, loop_body);

        /* Loop body: OpSwitch %cur_pc */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, loop_body);
        spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
        spv_put(&c->sec_body, switch_merge); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
        spv_op(&c->sec_body, SpvOpSwitch, 3u + num_bbs * 2u);
        spv_put(&c->sec_body, cur_pc);
        spv_put(&c->sec_body, bb_default);
        for (b = 0; b < num_bbs; ++b)
        {
            spv_put(&c->sec_body, b);
            spv_put(&c->sec_body, bb_lbls[b]);
        }

        /* Emit each basic block */
        for (b = 0; b < num_bbs; ++b)
        {
            UINT32 start_pc = bb_pcs[b];
            UINT32 end_pc = (b + 1 < num_bbs) ? bb_pcs[b + 1] : prog->code_dwords;
            bool terminated = false;

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, bb_lbls[b]);

            for (i = 0; i < num_insts; ++i)
            {
                const struct xs_gfx10_inst *in = &insts[i];
                if (in->pc_dword < start_pc) continue;
                if (in->pc_dword >= end_pc) break;

                if (in->enc == GFX10_ENC_SOPP && (in->op == 0x01u || in->op == 0x1fu || in->op == 0x1bu || in->op == 0x1eu))
                {
                    emit_store(c, c->pc_var, const_u32(c, 0xffffffffu));
                    terminated = true;
                    break;
                }
                else if (in->enc == GFX10_ENC_SOPP && in->op == 0x02u) /* s_branch */
                {
                    INT32 tgt_pc = (INT32)in->pc_dword + (INT32)in->size_dwords + (INT32)in->simm16;
                    int tb = (tgt_pc >= 0) ? find_block_by_pc(bb_pcs, num_bbs, (UINT32)tgt_pc) : -1;
                    emit_store(c, c->pc_var, const_u32(c, tb >= 0 ? (UINT32)tb : 0xffffffffu));
                    terminated = true;
                    break;
                }
                else if (in->enc == GFX10_ENC_SOPP && in->op >= 0x04u && in->op <= 0x09u) /* s_cbranch_* */
                {
                    INT32 tgt_pc = (INT32)in->pc_dword + (INT32)in->size_dwords + (INT32)in->simm16;
                    int tb = (tgt_pc >= 0) ? find_block_by_pc(bb_pcs, num_bbs, (UINT32)tgt_pc) : -1;
                    UINT32 fall_b = (b + 1 < num_bbs) ? (b + 1) : 0xffffffffu;
                    UINT32 take_b = (tb >= 0) ? (UINT32)tb : 0xffffffffu;
                    UINT32 cond = c->c_false;

                    if (in->op == 0x04u) cond = emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_load(c, c->t_bool, c->scc_var));
                    else if (in->op == 0x05u) cond = emit_load(c, c->t_bool, c->scc_var);
                    else if (in->op == 0x06u) /* vccz */
                    {
                        UINT32 scope = const_u32(c, SpvScopeSubgroup);
                        UINT32 pred  = emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_load(c, c->t_bool, c->vcc_var));
                        c->used_subgroup_ops = true;
                        cond = alloc_id(c);
                        spv_op(&c->sec_body, SpvOpGroupNonUniformAll, 5);
                        spv_put(&c->sec_body, c->t_bool); spv_put(&c->sec_body, cond);
                        spv_put(&c->sec_body, scope);
                        spv_put(&c->sec_body, pred);
                    }
                    else if (in->op == 0x07u) /* vccnz */
                    {
                        UINT32 scope = const_u32(c, SpvScopeSubgroup);
                        UINT32 pred  = emit_load(c, c->t_bool, c->vcc_var);
                        c->used_subgroup_ops = true;
                        cond = alloc_id(c);
                        spv_op(&c->sec_body, SpvOpGroupNonUniformAny, 5);
                        spv_put(&c->sec_body, c->t_bool); spv_put(&c->sec_body, cond);
                        spv_put(&c->sec_body, scope);
                        spv_put(&c->sec_body, pred);
                    }
                    else if (in->op == 0x08u) /* execz */
                    {
                        UINT32 scope = const_u32(c, SpvScopeSubgroup);
                        UINT32 pred  = emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_load(c, c->t_bool, c->exec_var));
                        c->used_subgroup_ops = true;
                        cond = alloc_id(c);
                        spv_op(&c->sec_body, SpvOpGroupNonUniformAll, 5);
                        spv_put(&c->sec_body, c->t_bool); spv_put(&c->sec_body, cond);
                        spv_put(&c->sec_body, scope);
                        spv_put(&c->sec_body, pred);
                    }
                    else if (in->op == 0x09u) /* execnz */
                    {
                        UINT32 scope = const_u32(c, SpvScopeSubgroup);
                        UINT32 pred  = emit_load(c, c->t_bool, c->exec_var);
                        c->used_subgroup_ops = true;
                        cond = alloc_id(c);
                        spv_op(&c->sec_body, SpvOpGroupNonUniformAny, 5);
                        spv_put(&c->sec_body, c->t_bool); spv_put(&c->sec_body, cond);
                        spv_put(&c->sec_body, scope);
                        spv_put(&c->sec_body, pred);
                    }

                    emit_store(c, c->pc_var, emit_triop(c, SpvOpSelect, c->t_u32, cond,
                            const_u32(c, take_b), const_u32(c, fall_b)));
                    terminated = true;
                    break;
                }
                else
                {
                    emit_inst(c, in);
                }
            }

            if (!terminated)
                emit_store(c, c->pc_var, const_u32(c, (b + 1 < num_bbs) ? (b + 1) : 0xffffffffu));

            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, switch_merge);
        }

        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, bb_default);
        emit_store(c, c->pc_var, const_u32(c, 0xffffffffu));
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, switch_merge);

        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, switch_merge);
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, loop_cont);

        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, loop_cont);
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, loop_hdr);

        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, loop_merge);
        spv_op(&c->sec_body, SpvOpReturn, 1);
    }

    /* Emit ALL Capabilities first, THEN ALL Extensions (strict SPIR-V section order!) */
    add_cap(c, SpvCapabilityShader);
    if (c->used_image_buffer)
    {
        add_cap(c, SpvCapabilitySampledBuffer);
        add_cap(c, SpvCapabilityImageBuffer);
    }
    if (c->used_subgroup_ops)
    {
        add_cap(c, SpvCapabilityGroupNonUniform);
        add_cap(c, SpvCapabilityGroupNonUniformVote);
        add_cap(c, SpvCapabilityGroupNonUniformBallot);
    }
    if (c->used_descriptor_indexing)
    {
        add_cap(c, SpvCapabilityUniformBufferArrayDynamicIndexing);
        add_cap(c, SpvCapabilitySampledImageArrayDynamicIndexing);
        add_cap(c, SpvCapabilityStorageImageArrayDynamicIndexing);
        add_cap(c, SpvCapabilityRuntimeDescriptorArray);
        add_cap(c, SpvCapabilityShaderNonUniform);
        add_cap(c, SpvCapabilityUniformTexelBufferArrayDynamicIndexing);
        add_cap(c, SpvCapabilityStorageTexelBufferArrayDynamicIndexing);
        add_cap(c, SpvCapabilityUniformBufferArrayNonUniformIndexing);
        add_cap(c, SpvCapabilitySampledImageArrayNonUniformIndexing);
        add_cap(c, SpvCapabilityStorageImageArrayNonUniformIndexing);
        add_cap(c, SpvCapabilityUniformTexelBufferArrayNonUniformIndexing);
        add_cap(c, SpvCapabilityStorageTexelBufferArrayNonUniformIndexing);
    }
    if (prog->stage == XS_STAGE_MS)
        add_cap(c, SpvCapabilityMeshShadingEXT);

    if (c->used_descriptor_indexing)
        add_ext(c, "SPV_EXT_descriptor_indexing");
    if (prog->stage == XS_STAGE_MS)
    {
        add_ext(c, "SPV_EXT_mesh_shader");
        /* SPIR-V 1.4 requires all statically referenced global variables in OpEntryPoint */
        add_iface(c, c->var_pc);
        add_iface(c, c->lds_var);
        add_iface(c, c->var_heap_cbv);
        add_iface(c, c->var_heap_buf_srv);
        add_iface(c, c->var_heap_buf_uav);
        add_iface(c, c->var_heap_tex2d_srv);
        add_iface(c, c->var_heap_tex2d_uav);
        add_iface(c, c->var_heap_sampler);
        for (i = 0; i < 16; ++i)
        {
            if (c->root_vars[i].used) add_iface(c, c->root_vars[i].var_id);
            if (c->var_static_samplers[i]) add_iface(c, c->var_static_samplers[i]);
        }
    }

    /* Emit ExtInstImport, MemoryModel, EntryPoint, ExecutionModes */
    spv_op_str(&c->sec_entry, SpvOpExtInstImport, 1, &c->glsl_ext_id, "GLSL.std.450");
    spv_op(&c->sec_entry, SpvOpMemoryModel, 3);
    spv_put(&c->sec_entry, SpvAddressingModelLogical);
    spv_put(&c->sec_entry, SpvMemoryModelGLSL450);

    {
        UINT32 exec_model = SpvExecutionModelGLCompute;
        UINT32 ep_prefix[2];
        if (prog->stage == XS_STAGE_VS) exec_model = SpvExecutionModelVertex;
        else if (prog->stage == XS_STAGE_PS) exec_model = SpvExecutionModelFragment;
        else if (prog->stage == XS_STAGE_MS) exec_model = SpvExecutionModelMeshEXT;

        /* EntryPoint: opcode + exec_model + main_fn_id + "main\0" (2 words) + iface_vars */
        ep_prefix[0] = exec_model;
        ep_prefix[1] = c->main_fn_id;
        spv_op(&c->sec_entry, SpvOpEntryPoint, 1u + 2u + 2u + c->iface_count);
        spv_put(&c->sec_entry, ep_prefix[0]);
        spv_put(&c->sec_entry, ep_prefix[1]);
        spv_put(&c->sec_entry, 0x6e69616du); /* "main" */
        spv_put(&c->sec_entry, 0x00000000u); /* NUL */
        for (i = 0; i < c->iface_count; ++i)
            spv_put(&c->sec_entry, c->iface_vars[i]);

        if (prog->stage == XS_STAGE_PS)
        {
            spv_op(&c->sec_entry, SpvOpExecutionMode, 3);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeOriginUpperLeft);
        }
        else if (prog->stage == XS_STAGE_CS)
        {
            spv_op(&c->sec_entry, SpvOpExecutionMode, 6);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeLocalSize);
            spv_put(&c->sec_entry, prog->cs_threads[0] ? prog->cs_threads[0] : 64u);
            spv_put(&c->sec_entry, prog->cs_threads[1] ? prog->cs_threads[1] : 1u);
            spv_put(&c->sec_entry, prog->cs_threads[2] ? prog->cs_threads[2] : 1u);
        }
        else if (prog->stage == XS_STAGE_MS)
        {
            spv_op(&c->sec_entry, SpvOpExecutionMode, 6);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeLocalSize);
            spv_put(&c->sec_entry, prog->ms_group_lanes ? prog->ms_group_lanes : 32u);
            spv_put(&c->sec_entry, 1u);
            spv_put(&c->sec_entry, 1u);
            spv_op(&c->sec_entry, SpvOpExecutionMode, 4);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeOutputVertices);
            spv_put(&c->sec_entry, prog->ms_max_verts ? prog->ms_max_verts : 64u);
            spv_op(&c->sec_entry, SpvOpExecutionMode, 4);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeOutputPrimitivesEXT);
            spv_put(&c->sec_entry, prog->ms_max_prims ? prog->ms_max_prims : 64u);
            spv_op(&c->sec_entry, SpvOpExecutionMode, 3);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeOutputTrianglesEXT);
        }
    }

    /* Function header */
    entry_lbl = alloc_id(c);
    spv_op(&fn_hdr, SpvOpFunction, 5);
    spv_put(&fn_hdr, c->t_void);
    spv_put(&fn_hdr, c->main_fn_id);
    spv_put(&fn_hdr, SpvFunctionControlMaskNone);
    spv_put(&fn_hdr, c->t_fn_void);
    spv_op(&fn_hdr, SpvOpLabel, 2);
    spv_put(&fn_hdr, entry_lbl);

    /* Final assembly */
    spv_ver = (prog->stage == XS_STAGE_MS) ? 0x00010400u : 0x00010300u;
    total_words = 5u + c->sec_caps.count + c->sec_entry.count + c->sec_decor.count
            + c->sec_types.count + fn_hdr.count + c->sec_locals.count + c->sec_body.count + 1u;

    words = HeapAlloc(GetProcessHeap(), 0, total_words * sizeof(UINT32));
    if (words)
    {
        words[pos++] = 0x07230203u;
        words[pos++] = spv_ver;
        words[pos++] = 0x58534331u; /* Generator: "XSC1" */
        words[pos++] = c->next_id;
        words[pos++] = 0u;

        if (c->sec_caps.count)   { memcpy(words + pos, c->sec_caps.data,   c->sec_caps.count * 4);   pos += c->sec_caps.count; }
        if (c->sec_entry.count)  { memcpy(words + pos, c->sec_entry.data,  c->sec_entry.count * 4);  pos += c->sec_entry.count; }
        if (c->sec_decor.count)  { memcpy(words + pos, c->sec_decor.data,  c->sec_decor.count * 4);  pos += c->sec_decor.count; }
        if (c->sec_types.count)  { memcpy(words + pos, c->sec_types.data,  c->sec_types.count * 4);  pos += c->sec_types.count; }
        if (fn_hdr.count)        { memcpy(words + pos, fn_hdr.data,        fn_hdr.count * 4);        pos += fn_hdr.count; }
        if (c->sec_locals.count) { memcpy(words + pos, c->sec_locals.data, c->sec_locals.count * 4); pos += c->sec_locals.count; }
        if (c->sec_body.count)   { memcpy(words + pos, c->sec_body.data,   c->sec_body.count * 4);   pos += c->sec_body.count; }
        words[pos++] = (1u << 16) | SpvOpFunctionEnd;

        out->words = words;
        out->word_count = pos;
        TRACE("Compiled Scarlett FSSM stage=%u (%u ISA insts, %u BBs) -> SPIR-V (%u bytes)\n",
                prog->stage, num_insts, num_bbs, pos * 4u);
    }

    spv_buf_free(&fn_hdr);
    spv_buf_free(&c->sec_caps);
    spv_buf_free(&c->sec_entry);
    spv_buf_free(&c->sec_decor);
    spv_buf_free(&c->sec_types);
    spv_buf_free(&c->sec_locals);
    spv_buf_free(&c->sec_body);
    HeapFree(GetProcessHeap(), 0, bb_lbls);
    HeapFree(GetProcessHeap(), 0, bb_pcs);
    HeapFree(GetProcessHeap(), 0, insts);
    HeapFree(GetProcessHeap(), 0, c);
    return out->words != NULL;
}

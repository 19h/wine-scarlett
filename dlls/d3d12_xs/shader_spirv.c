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

/* SPV_KHR_fma constants for the older bundled SPIR-V header. */
#ifndef SpvCapabilityFMAKHR
#define SpvCapabilityFMAKHR 6030u
#define SpvOpFmaKHR 4427u
#endif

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
#define SpvBuiltInPrimitiveTriangleIndicesEXT 5296u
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
#ifndef SpvCapabilityStorageImageReadWithoutFormat
#define SpvCapabilityStorageImageReadWithoutFormat 55u
#endif
#ifndef SpvCapabilityStorageImageWriteWithoutFormat
#define SpvCapabilityStorageImageWriteWithoutFormat 56u
#endif
#ifndef SpvCapabilitySignedZeroInfNanPreserve
#define SpvCapabilitySignedZeroInfNanPreserve 4466u
#endif
#ifndef SpvExecutionModeSignedZeroInfNanPreserve
#define SpvExecutionModeSignedZeroInfNanPreserve 4461u
#endif
#ifndef SpvDecorationNoContraction
#define SpvDecorationNoContraction 42u
#endif
#ifndef GLSLstd450NMin
#define GLSLstd450NMin 79u
#endif
#ifndef GLSLstd450NMax
#define GLSLstd450NMax 80u
#endif

/* ============================================================================
 * Dynamic SPIR-V Word Buffer
 * ============================================================================ */

struct spv_buf
{
    UINT32 *data;
    UINT32  count;
    UINT32  cap;
    UINT32  label_gen;
    UINT8   is_main_body;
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
    if (opcode == SpvOpLabel) b->label_gen++;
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
    PROV_SPILL_TABLE,   /* Compute spilled user-data table base (dwords 16+) */
    PROV_CODE_PC,       /* s_getpc_b64 pointer into shader's embedded constant pool */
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
    INT32          static_byte_off; /* constant byte delta added to PROV_SPILL_TABLE */
    bool           has_addr_offset; /* s_var[sgpr] holds accumulated dynamic byte offset from base */
};

#define MAX_SPV_CONSTS      4096
#define SPV_CONST_HASH_MASK 8191
#define MAX_SPV_IFACE       128
#define MAX_SGPRS      106
#define MAX_VGPRS      256
#define MAX_INSTS      131072
#define MAX_BLOCKS     16384
#define MAX_FIXED_TABLE_SLOTS 64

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

struct raw_window_range
{
    UINT32 first, last, row_view;
};

struct spv_ctx
{
    UINT32 table_acc[64], table_acc_count; /* see xs_spirv_result.table_acc */
    const struct xs_fssm_program *prog;
    const struct xs_root_sig     *rs;

    UINT32 next_id;
    struct spv_buf sec_caps;
    struct spv_buf sec_entry;
    struct spv_buf sec_decor;
    struct spv_buf sec_types;
    struct spv_buf sec_funcs;
    struct spv_buf sec_locals;
    struct spv_buf sec_table_bases;
    struct spv_buf sec_draw_record;
    struct spv_buf sec_body;

    UINT32 glsl_ext_id;
    UINT32 main_fn_id;

    /* Cached helper function types & IDs (emitted lazily into sec_funcs) */
    UINT32 t_fn_f32_2, t_fn_f32_3, t_fn_buf_load1[2], t_fn_buf_load4[2], t_fn_buf_store;
    UINT32 fn_raw_window_binding;
    UINT32 t_fn_img_load, t_fn_img_store;
    UINT32 fn_mul_legacy[3], fn_min_f32, fn_max_f32, fn_med3_f32, fn_clamp_f32;
    UINT32 fn_buf_load1[2][2][2][2]; /* SRV/UAV, D16 flag, index-only, non-uniform */
    UINT32 fn_buf_load4[2][2][3][2][2]; /* SRV/UAV, D16 flag, component count minus two, index-only, non-uniform */
    UINT32 fn_buf_store[2][4][2]; /* [D16][width-1][non_uniform] */
    UINT32 fn_img_load[2][8][2], fn_img_store[2][8][2]; /* [is_uav][eff_dim][non_uniform], [is_d16][eff_dim][non_uniform] */

    /* Core cached types */
    UINT32 t_void, t_fn_void, t_bool, t_u32, t_i32, t_f32, t_f64, t_u64;
    UINT32 t_v2f32, t_v3f32, t_v4f32, t_v2u32, t_v3u32, t_v4u32, t_v4i32;
    UINT32 t_f16, t_v2f16;
    bool packed_float16;
    bool packed_float16_fma;
    bool used_fma_khr;
    UINT32 t_st_u32x2, t_st_i32x2;
    UINT32 t_ptr_fn_u32, t_ptr_fn_bool;
    UINT32 t_ptr_in_f32, t_ptr_in_v4f32, t_ptr_in_u32, t_ptr_in_v3u32, t_ptr_in_v4u32, t_ptr_in_v4i32, t_ptr_in_bool;
    UINT32 t_ptr_out_f32, t_ptr_out_v4f32, t_ptr_out_v3u32, t_ptr_out_v4u32, t_ptr_out_v4i32;

    /* Image / sampler / buffer types (allocated lazily on demand) */
    UINT32 t_img_buf_srv, t_ptr_uc_img_buf_srv;
    UINT32 t_img_buf_srv_f32, t_ptr_uc_img_buf_srv_f32;
    UINT32 t_img_buf_srv_i32, t_ptr_uc_img_buf_srv_i32;
    UINT32 t_img_buf_uav, t_ptr_uc_img_buf_uav;
    UINT32 t_img_buf_uav_f32, t_ptr_uc_img_buf_uav_f32;
    UINT32 t_img_buf_uav_u32, t_ptr_uc_img_buf_uav_u32;
    UINT32 t_img_buf_uav_i32, t_ptr_uc_img_buf_uav_i32;
    UINT32 t_img_2d_srv, t_ptr_uc_img_2d_srv, t_sampled_img_2d;
    UINT32 t_img_2d_uav, t_ptr_uc_img_2d_uav;
    UINT32 t_img_2d_uav_u64, t_ptr_uc_img_2d_uav_u64, t_ptr_img_u64;
    UINT32 t_img_dim_srv[8], t_ptr_uc_img_dim_srv[8], t_sampled_img_dim[8];
    UINT32 t_img_dim_srv_u32[8], t_ptr_uc_img_dim_srv_u32[8], t_sampled_img_dim_u32[8];
    UINT32 t_img_dim_srv_i32[8], t_ptr_uc_img_dim_srv_i32[8], t_sampled_img_dim_i32[8];
    UINT32 t_img_dim_uav[8], t_ptr_uc_img_dim_uav[8];
    UINT32 t_img_dim_uav_u32[8], t_ptr_uc_img_dim_uav_u32[8];
    UINT32 t_img_dim_uav_u32_unk[8], t_ptr_uc_img_dim_uav_u32_unk[8];
    UINT32 t_img_dim_uav_i32_unk[8], t_ptr_uc_img_dim_uav_i32_unk[8];
    UINT32 t_sampler, t_ptr_uc_sampler;
    UINT32 t_cbv_struct, t_ptr_unif_cbv, t_ptr_unif_u32, t_ptr_unif_v4u32;

    /* Runtime descriptor arrays (mutable heap + sampler heap, created lazily) */
    UINT32 var_heap_cbv;
    UINT32 var_heap_buf_srv;
    UINT32 var_heap_buf_srv_f32;
    UINT32 var_heap_buf_srv_i32;
    UINT32 var_heap_buf_uav;
    UINT32 var_heap_buf_uav_f32;
    UINT32 var_heap_buf_uav_u32;
    UINT32 var_heap_buf_uav_i32;
    UINT32 var_heap_tex2d_srv;
    UINT32 var_heap_tex2d_uav;
    UINT32 var_heap_tex2d_uav_u64;
    UINT32 var_heap_tex_dim_srv[8];
    UINT32 var_heap_tex_dim_srv_u32[8];
    UINT32 var_heap_tex_dim_srv_i32[8];
    UINT32 var_heap_tex_dim_uav[8];
    UINT32 var_heap_tex_dim_uav_u32[8];
    UINT32 var_heap_tex_dim_uav_u32_unk[8];
    UINT32 var_heap_tex_dim_uav_i32_unk[8];
    UINT32 var_heap_sampler;
    UINT32 var_static_samplers[64];
    bool   used_descriptor_indexing;
    bool   used_subgroup_ops;
    bool   used_quad_ops;
    bool   used_image_buffer;
    bool   used_sampled_1d;
    bool   used_image_1d;
    bool   used_image_query;
    bool   used_storage_ms;
    bool   used_storage_img_read_nofmt;
    bool   used_storage_img_write_nofmt;
    bool   packed_b5_uav;
    bool   image_atomic64;
    bool   used_float64;
    bool   has_image_atomics;

    /* Translation gap tracker: every instruction the translator drops (UNHANDLED), stubs out (STUB)
     * or lowers with known semantic differences (APPROX) is recorded with its first PC. */
    struct xs_spirv_gap gaps[XS_SPIRV_MAX_GAPS];
    UINT32 gap_count;
    UINT32 cur_pc;
    UINT32 diag_tag;
    bool   diag_on;
    bool   null_page_probe;
    UINT32 num_loops;
    UINT32 local_size;
    UINT32 mesh_vert_locs, mesh_prim_locs;
    bool   warned_zero_buf_read;

    /* Push constant block */
    UINT32 var_pc;
    UINT32 pc_num_dwords;
    UINT32 t_ptr_pc_u32;

    /* Root descriptor variables (Set root_desc_set, Binding 0..15) */
    struct spv_root_var root_vars[16];

    /* Built-in & stage I/O variables */
    UINT32 var_gl_position;
    UINT32 var_clip_distance, var_cull_distance;
    UINT32 vs_ccdist_target[2];
    UINT32 var_vertex_id;
    UINT32 var_instance_id;
    UINT32 var_frag_coord;
    UINT32 var_front_facing;
    UINT32 var_frag_depth;
    UINT32 var_workgroup_id;
    UINT32 var_local_id;
    UINT32 var_local_index;
    UINT32 var_subgroup_lane_id;
    UINT32 var_helper_invoc;
    UINT32 var_mesh_verts;
    UINT32 var_mesh_prim_indices;
    UINT32 var_primitive_probe, t_ptr_primitive_probe;
    const struct xs_primitive_probe *primitive_probe;
    const struct xs_mesh_batch_shader *mesh_batch;
    UINT32 compute_batch_dwords;
    UINT32 compute_batch_group_id[3];
    UINT32 draw_index, draw_index_var, draw_index_pointer;
    UINT32 draw_record_base, draw_record_image, draw_record_words[64];
    UINT32 draw_record_address, draw_record_pointer, draw_root_pointer;
    UINT32 t_physical_words, t_physical_word;
    UINT32 compute_batch_ubo, t_ptr_compute_batch_vec;
    UINT32 draw_root_image, draw_root_size, draw_root_offset;
    bool draw_record_invalid;
    UINT32 var_mesh_out[XS_MAX_SIG_ELEMS];
    bool   mesh_out_per_prim[XS_MAX_SIG_ELEMS];
    UINT32 ms_group_lanes;
    UINT32 ms_max_verts;
    UINT32 ms_max_prims;
    UINT32 ms_tid_var;
    /* wave64 mesh: whole-wave votes shared by the two host subgroups of a console wave (emit_w64_pair_vote) */
    UINT32 w64_vote_var, w64_vote_seq_var, w64_vote_pv_var, w64_vote_it_var;
    char dbg_tagbuf[16];
    bool ngg_dummy_pending; /* last MS export was an all-off pos0 (NGG dummy allocation path) */
    bool   ms_wave64;
    bool   cur_block_skip_barrier;
    bool   cur_block_guaranteed;
    bool   cur_block_deferred_barrier;
    UINT32 cs_host_threads;
    UINT32 dpp_src0_val;
    UINT32 dpp_lane_mask;
    UINT32 sdwa_src_val[2];

    UINT32 var_vs_in[XS_MAX_SIG_ELEMS];
    UINT32 var_vs_out[XS_MAX_SIG_ELEMS];
    UINT32 var_ps_in[XS_MAX_SIG_ELEMS];
    bool   ps_in_packed[XS_MAX_SIG_ELEMS];
    UINT32 var_barycentric;
    UINT32 var_ps_out[8];
    UINT32 ps_out_comp_type[8]; /* XS_COMP_* */
    UINT32 ps_out_type_id[8];
    UINT32 a8_rt_mask;          /* bitmask of MRTs backed by DXGI_FORMAT_A8_UNORM (VK_FORMAT_R8_UNORM) */
    UINT32 t_wide_buffer_rows, t_fn_wide_buffer_rows, fn_wide_buffer_srv[2][2]; /* single or grouped, fixed or nonuniform */

    /* EntryPoint interface list */
    UINT32 iface_vars[MAX_SPV_IFACE];
    UINT32 iface_count;

    /* Function-scope register file (SSA-promoted by NVIDIA PTX compiler) */
    bool   cs_mask_mode;     /* CS: EXEC/VCC/masks are real 32-bit/64-bit subgroup ballot masks */
    bool   w64_folded;       /* Wave64 CS on Wave32 GPU: 2 console lanes per host lane */
    UINT32 water_light_variant;
    UINT32 irradiance_branch_count;
    UINT32 irradiance_branch_pcs[8];
    UINT32 w64_half;         /* 0 = lanes 0..31 (v_var), 1 = lanes 32..63 (v_var_hi) */
    UINT32 s_var[MAX_SGPRS]; /* u32 per SGPR */
    UINT32 v_var[MAX_VGPRS]; /* u32 per VGPR (half 0) */
    UINT32 v_var_hi[MAX_VGPRS]; /* u32 per VGPR (half 1 when w64_folded) */
    UINT32 vgpr_limit; /* Allocated register count for M0-relative accesses. */
    UINT32 scc_var;          /* bool */
    UINT32 vcc_var;          /* bool (per-lane VCC when !cs_mask_mode) */
    UINT32 exec_var;         /* bool (per-lane EXEC when !cs_mask_mode) */
    UINT32 exec_lo_var;      /* u32 bitmask (lanes 0..31 when cs_mask_mode) */
    UINT32 exec_hi_var;      /* u32 bitmask (lanes 32..63 when w64_folded) */
    UINT32 vcc_lo_var;       /* u32 bitmask (lanes 0..31 when cs_mask_mode) */
    UINT32 vcc_hi_var;       /* u32 bitmask (lanes 32..63 when w64_folded) */
    UINT32 m0_var;           /* u32 */
    UINT32 pc_var;           /* u32 (block index for multi-block switch) */
    UINT32 loop_iter_var[16]; /* u32 pass counter of the loop being run at each nesting depth (reset on loop entry) */
    UINT32 ps_done_var;      /* bool: this invocation executed a 'done' export (multi-block PS that emitted one) */
    UINT32 lds_var;          /* Workgroup u32[] */
    UINT32 lds_dwords;
    UINT32 lds_pair_lock;    /* Workgroup u32. Not an LDS dword. Covers a 64-bit LDS update. */
    UINT32 t_ptr_wg_u32;
    bool track_lds_alignment;
    UINT32 wg_loop_flag_var;
    UINT32 t_ptr_img_u32;    /* OpTypePointer Image %uint for OpImageTexelPointer */
    UINT32 desc_idx_var[MAX_SGPRS]; /* reused Function u32 var per SGPR for dynamic descriptor index */
    /* Per-basic-block SSA register cache (eliminates redundant OpLoad/OpStore, OpBitcast & descriptor reloads!) */
    bool   ever_modifies_exec;
    bool   exec_init_partial;
    bool   bb_cache_active;
    UINT32 bb_cache_generation;
    UINT32 bb_lane_id;
    UINT32 bb_exec_b[2];
    bool track_exec_constants;
    UINT32 bb_exec_constant_count;
    struct
    {
        UINT32 id, exec, value;
    } bb_exec_constants[16];
    struct
    {
        UINT32 id, exec;
    } bb_lds_aligned[64];
    UINT32 bb_s_id[MAX_SGPRS];
    UINT32 bb_s_f32[MAX_SGPRS];
    bool   bb_s_dirty[MAX_SGPRS];
    UINT32 bb_fixed_desc_idx[MAX_SGPRS];
    UINT32 bb_v_id[2][MAX_VGPRS];
    UINT32 bb_v_f32[2][MAX_VGPRS];
    bool   bb_v_dirty[2][MAX_VGPRS];
    UINT32 fp_mask_exec, fp_mask_count;
    UINT32 fp_mask_old[MAX_VGPRS];
    UINT16 fp_mask_regs[MAX_VGPRS];
    struct
    {
        UINT32 eff_kind;
        UINT32 dyn_idx_var;
        UINT32 static_off;
        UINT32 res_id;
        bool   is_nu;
        struct raw_window_range raw_range;
    } bb_buf_cache[16];
    UINT32 bb_buf_cache_cnt;
    struct
    {
        UINT32 src, src_tid, dst_tid, dst;
    } bb_bcast[64];
    UINT32 bb_bcast_cnt;
    UINT32 bb_bcast_gen;
    UINT32 cur_label_gen;
    struct
    {
        UINT32 id, tid, gen;
    } bb_id_tid[256];
    UINT32 code_data_var;    /* Private constant u32[] for s_getpc_b64 constant pools */
    UINT32 t_ptr_priv_u32;
    UINT32 code_data_start_dw;
    UINT32 code_data_len_dw;
    UINT32 code_end_dw;

    struct sgpr_prov prov[MAX_SGPRS];
    UINT64           v_code_pc[4]; /* VGPR bitmask: holds s_getpc_b64 code-pool byte offset */
    UINT64           v_int_packed[4]; /* VGPR bitmask: holds bit-assembled integer word for R32_UINT image_store */
    UINT32           v_val_id[MAX_VGPRS]; /* Monotonic value-origin ID to detect splatted packed words */
    UINT32           next_val_id;
    UINT32           s_rsrc1_bits[MAX_SGPRS]; /* tracked constant bits in SGPR (RSRC1 stride & inline S# matching) */
    bool             s_const_valid[MAX_SGPRS];
    UINT32           dbg_s_wr_info[MAX_SGPRS];
    struct
    {
        UINT32 pc_dword;
        UINT8  dk;
        UINT8  dim;
        bool   is_uav;
    } t_synth[64];
    UINT32 t_synth_count;
    UINT32 v_records[64];
    UINT32 v_records_count;
    struct
    {
        UINT8            vgpr;
        UINT8            lane;
        UINT32           rsrc1_bits;
        UINT32           desc_idx_var;
        struct sgpr_prov prov;
    } v_spills[256];
    UINT32 v_spill_count;

    /* Deduplicated constants (O(1) open-addressed lookup by (type,val) and by id) */
    struct spv_const_entry consts[MAX_SPV_CONSTS];
    UINT16 const_val_hash[SPV_CONST_HASH_MASK + 1];
    UINT16 const_id_hash[SPV_CONST_HASH_MASK + 1];
    UINT32 const_count;
    UINT32 c_true, c_false;

    /* Derived vkd3d set layout */
    UINT32 vk_set_count;
    UINT32 root_desc_set;
    UINT32 static_samp_set;
    UINT32 sampler_heap_set;
    UINT32 mutable_heap_set;
    UINT32 desc_table_pc_word_off;
    UINT32 xbox_table_base[64];
    struct spv_table_slot
    {
        UINT32 table, offset, id, code, meta_id, meta_code;
        UINT32 meta_local, meta_generation;
    } *table_slots;
    struct spv_table_slot_code
    {
        UINT32 first_word, word_count;
        bool shared;
    } *table_slot_code;
    UINT32 table_slot_count, table_slot_cap;
    UINT32 table_slot_code_count, table_slot_code_cap;
    UINT32 host_table_base_spec;
    bool host_only_table_bases;
    UINT32 stride_buf_img;
    UINT32 raw_meta_img;
    UINT32 fn_translate_heap_idx;
    UINT32 t_fn_u32_u32;
    UINT32 cur_loop_depth;
    bool in_hoistable_slice;
    bool uav_noncoherent;

    /* Control flow tracking */
    UINT32 num_vgpr_alloc;
    UINT32 num_sgpr_alloc;
    bool   is_multi_block;
    UINT32 switch_merge_lbl;

    /* Machine-level dataflow analysis (Phase 1) */
    const struct xs_analysis *ana;
    UINT8  cur_inst_flags;
    UINT32 cur_bb_idx;

    /* Per-feature optimization switches (all default ON; disabled by XS_SPV_LEGACY_EMIT=1 or =0) */
    bool opt_all_stage_fp16;
    bool opt_all_stage_wide_srv;
    bool opt_cfg_forward;
    bool opt_direct_latch;
    bool opt_dl_w64;
    bool opt_dl_noncs;
    bool opt_dl_step;
    bool opt_dl_uncapped;
    bool opt_uncapped_loops;
    bool opt_w64_smart;
    bool opt_hoist_desc;
    bool opt_emit_simplify;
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

static UINT32 add_global_var(struct spv_ctx *c, UINT32 ptr_tid, UINT32 sc);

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

static UINT32 const_insert(struct spv_ctx *c, UINT32 tid, UINT32 val)
{
    UINT32 h = ((val * 2654435761u) ^ (tid * 40503u)) & SPV_CONST_HASH_MASK;
    UINT32 id;
    while (c->const_val_hash[h])
    {
        UINT32 idx = c->const_val_hash[h] - 1u;
        if (c->consts[idx].type_id == tid && c->consts[idx].val == val)
            return c->consts[idx].id;
        h = (h + 1u) & SPV_CONST_HASH_MASK;
    }
    id = alloc_id(c);
    spv_op(&c->sec_types, SpvOpConstant, 4);
    spv_put(&c->sec_types, tid);
    spv_put(&c->sec_types, id);
    spv_put(&c->sec_types, val);
    if (c->const_count < MAX_SPV_CONSTS)
    {
        UINT32 idx = c->const_count++;
        UINT32 ih = (id * 2654435761u) & SPV_CONST_HASH_MASK;
        c->consts[idx].type_id = tid;
        c->consts[idx].val = val;
        c->consts[idx].id = id;
        c->const_val_hash[h] = (UINT16)(idx + 1u);
        while (c->const_id_hash[ih])
            ih = (ih + 1u) & SPV_CONST_HASH_MASK;
        c->const_id_hash[ih] = (UINT16)(idx + 1u);
    }
    return id;
}

static UINT32 const_u32(struct spv_ctx *c, UINT32 val)
{
    return const_insert(c, c->t_u32, val);
}

static UINT32 const_i32(struct spv_ctx *c, INT32 val)
{
    return const_insert(c, c->t_i32, (UINT32)val);
}

static UINT32 const_f32_bits(struct spv_ctx *c, UINT32 bits)
{
    return const_insert(c, c->t_f32, bits);
}

static bool find_const_bits(const struct spv_ctx *c, UINT32 id, UINT32 type, UINT32 *out)
{
    UINT32 ih = (id * 2654435761u) & SPV_CONST_HASH_MASK;
    while (c->const_id_hash[ih])
    {
        UINT32 idx = c->const_id_hash[ih] - 1u;
        if (c->consts[idx].id == id)
        {
            if (c->consts[idx].type_id == type)
            {
                *out = c->consts[idx].val;
                return true;
            }
            return false;
        }
        ih = (ih + 1u) & SPV_CONST_HASH_MASK;
    }
    return false;
}

static bool find_const_u32(const struct spv_ctx *c, UINT32 id, UINT32 *out)
{
    return find_const_bits(c, id, c->t_u32, out);
}

static bool find_any_const_32(const struct spv_ctx *c, UINT32 id, UINT32 *out_bits, UINT32 *out_tid)
{
    UINT32 ih = (id * 2654435761u) & SPV_CONST_HASH_MASK;
    while (c->const_id_hash[ih])
    {
        UINT32 idx = c->const_id_hash[ih] - 1u;
        if (c->consts[idx].id == id)
        {
            UINT32 tid = c->consts[idx].type_id;
            if (tid == c->t_u32 || tid == c->t_i32 || tid == c->t_f32)
            {
                *out_bits = c->consts[idx].val;
                if (out_tid) *out_tid = tid;
                return true;
            }
            return false;
        }
        ih = (ih + 1u) & SPV_CONST_HASH_MASK;
    }
    return false;
}

static inline UINT32 cur_bcast_gen(const struct spv_ctx *c)
{
    return (c->cur_label_gen << 16) ^ c->sec_body.label_gen;
}

static inline void record_id_tid(struct spv_ctx *c, UINT32 id, UINT32 tid)
{
    if (c->bb_cache_active && c->sec_body.is_main_body)
    {
        UINT32 slot = id & 255u;
        c->bb_id_tid[slot].id = id;
        c->bb_id_tid[slot].tid = tid;
        c->bb_id_tid[slot].gen = cur_bcast_gen(c);
    }
}

static inline UINT32 lookup_id_tid(const struct spv_ctx *c, UINT32 id)
{
    if (c->bb_cache_active && c->sec_body.is_main_body)
    {
        UINT32 slot = id & 255u;
        if (c->bb_id_tid[slot].id == id && c->bb_id_tid[slot].gen == cur_bcast_gen(c))
            return c->bb_id_tid[slot].tid;
    }
    return 0;
}

/* A conditional alignment fact is valid only for the enabled lanes of its EXEC predicate. */
static bool lds_address_aligned(const struct spv_ctx *c, UINT32 id, UINT32 exec)
{
    UINT32 i = id % ARRAY_SIZE(c->bb_lds_aligned), value;

    if (find_const_u32(c, id, &value)) return !(value & 7);
    return id && c->bb_lds_aligned[i].id == id && (!c->bb_lds_aligned[i].exec || c->bb_lds_aligned[i].exec == exec);
}

static void record_lds_alignment(struct spv_ctx *c, UINT32 id, UINT32 exec)
{
    UINT32 i = id % ARRAY_SIZE(c->bb_lds_aligned);

    c->bb_lds_aligned[i].id = id;
    c->bb_lds_aligned[i].exec = exec;
}

static UINT32 emit_unop(struct spv_ctx *c, UINT32 op, UINT32 tid, UINT32 a)
{
    UINT32 id;
    if (op == SpvOpLogicalNot && tid == c->t_bool)
    {
        if (a == c->c_true) return c->c_false;
        if (a == c->c_false) return c->c_true;
    }
    id = alloc_id(c);
    spv_op(&c->sec_body, op, 4);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, a);
    record_id_tid(c, id, tid);
    return id;
}

static UINT32 emit_binop(struct spv_ctx *c, UINT32 op, UINT32 tid, UINT32 a, UINT32 b)
{
    UINT32 id;
    if (tid == c->t_bool)
    {
        if (op == SpvOpLogicalAnd)
        {
            if (a == c->c_true) return b;
            if (b == c->c_true) return a;
            if (a == c->c_false || b == c->c_false) return c->c_false;
            if (a == b) return a;
        }
        else if (op == SpvOpLogicalOr)
        {
            if (a == c->c_false) return b;
            if (b == c->c_false) return a;
            if (a == c->c_true || b == c->c_true) return c->c_true;
            if (a == b) return a;
        }
        else if (op == SpvOpIEqual || op == SpvOpINotEqual
                || op == SpvOpULessThan || op == SpvOpUGreaterThanEqual
                || (c->opt_emit_simplify && (op == SpvOpUGreaterThan || op == SpvOpULessThanEqual)))
        {
            UINT32 va, vb;
            if (c->opt_emit_simplify && a == b)
                return (op == SpvOpIEqual || op == SpvOpUGreaterThanEqual || op == SpvOpULessThanEqual)
                        ? c->c_true : c->c_false;
            if (find_const_u32(c, a, &va) && find_const_u32(c, b, &vb))
            {
                bool r = false;
                if (op == SpvOpIEqual) r = (va == vb);
                else if (op == SpvOpINotEqual) r = (va != vb);
                else if (op == SpvOpULessThan) r = (va < vb);
                else if (op == SpvOpUGreaterThan) r = (va > vb);
                else if (op == SpvOpULessThanEqual) r = (va <= vb);
                else r = (va >= vb);
                return r ? c->c_true : c->c_false;
            }
        }
    }
    else if (tid == c->t_u32)
    {
        UINT32 va = 0, vb = 0;
        bool ca = find_const_u32(c, a, &va);
        bool cb = find_const_u32(c, b, &vb);
        if (ca && cb)
        {
            switch (op)
            {
            case SpvOpIAdd:              return const_u32(c, va + vb);
            case SpvOpISub:              return const_u32(c, va - vb);
            case SpvOpIMul:              return const_u32(c, va * vb);
            case SpvOpBitwiseAnd:        return const_u32(c, va & vb);
            case SpvOpBitwiseOr:         return const_u32(c, va | vb);
            case SpvOpBitwiseXor:        return const_u32(c, va ^ vb);
            case SpvOpShiftLeftLogical:  if (vb < 32u) return const_u32(c, va << vb); break;
            case SpvOpShiftRightLogical: if (vb < 32u) return const_u32(c, va >> vb); break;
            default: break;
            }
        }
        else if (op == SpvOpIAdd)
        {
            if (cb && vb == 0u) return a;
            if (ca && va == 0u) return b;
        }
        else if (op == SpvOpISub)
        {
            if (cb && vb == 0u) return a;
            if (a == b) return const_u32(c, 0u);
        }
        else if (op == SpvOpIMul)
        {
            if (cb && vb == 1u) return a;
            if (ca && va == 1u) return b;
            if ((cb && vb == 0u) || (ca && va == 0u)) return const_u32(c, 0u);
        }
        else if (op == SpvOpBitwiseAnd)
        {
            if ((cb && vb == 0u) || (ca && va == 0u)) return const_u32(c, 0u);
            if (cb && vb == 0xffffffffu) return a;
            if (ca && va == 0xffffffffu) return b;
            if (a == b) return a;
        }
        else if (op == SpvOpBitwiseOr)
        {
            if (cb && vb == 0u) return a;
            if (ca && va == 0u) return b;
            if ((cb && vb == 0xffffffffu) || (ca && va == 0xffffffffu)) return const_u32(c, 0xffffffffu);
            if (a == b) return a;
        }
        else if (op == SpvOpBitwiseXor)
        {
            if (cb && vb == 0u) return a;
            if (ca && va == 0u) return b;
            if (a == b) return const_u32(c, 0u);
        }
        else if (op == SpvOpShiftLeftLogical || op == SpvOpShiftRightLogical || op == SpvOpShiftRightArithmetic)
        {
            if (cb && vb == 0u) return a;
            if (ca && va == 0u) return const_u32(c, 0u);
        }
    }
    id = alloc_id(c);
    spv_op(&c->sec_body, op, 5);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, a);
    spv_put(&c->sec_body, b);
    if (c->track_lds_alignment && c->bb_cache_active && tid == c->t_u32)
    {
        UINT32 exec = c->bb_exec_b[c->w64_folded && c->w64_half], shift;

        if (op == SpvOpShiftLeftLogical && find_const_u32(c, b, &shift) && shift >= 3 && shift < 32)
            record_lds_alignment(c, id, 0);
        else if (op == SpvOpIAdd && lds_address_aligned(c, a, exec) && lds_address_aligned(c, b, exec))
            record_lds_alignment(c, id, lds_address_aligned(c, a, 0) && lds_address_aligned(c, b, 0) ? 0 : exec);
    }
    /* Each native arithmetic instruction rounds before its result can be reused.
     * The fused guest opcodes use GLSLstd450Fma explicitly. FDiv cannot contract. */
    if (op == SpvOpFAdd || op == SpvOpFSub || op == SpvOpFMul
            || (!c->opt_emit_simplify && op == SpvOpFDiv))
        add_decor(c, id, SpvDecorationNoContraction);
    record_id_tid(c, id, tid);
    return id;
}

static UINT32 emit_triop(struct spv_ctx *c, UINT32 op, UINT32 tid, UINT32 a, UINT32 b, UINT32 d)
{
    UINT32 id;
    if (op == SpvOpSelect)
    {
        if (b == d) return b;
        if (a == c->c_true) return b;
        if (a == c->c_false) return d;
    }
    id = alloc_id(c);
    spv_op(&c->sec_body, op, 6);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, a);
    spv_put(&c->sec_body, b);
    spv_put(&c->sec_body, d);
    if (c->track_lds_alignment && c->bb_cache_active && op == SpvOpSelect && tid == c->t_u32
            && a == c->bb_exec_b[c->w64_folded && c->w64_half] && lds_address_aligned(c, b, a))
        record_lds_alignment(c, id, lds_address_aligned(c, b, 0) && lds_address_aligned(c, d, 0) ? 0 : a);
    if (c->track_exec_constants && c->bb_cache_active && op == SpvOpSelect && tid == c->t_u32
            && a == c->bb_exec_b[c->w64_folded && c->w64_half])
    {
        UINT32 bits;

        if (find_const_u32(c, b, &bits))
        {
            UINT32 i = c->bb_exec_constant_count++ % ARRAY_SIZE(c->bb_exec_constants);

            c->bb_exec_constants[i].id = id;
            c->bb_exec_constants[i].exec = a;
            c->bb_exec_constants[i].value = bits;
        }
    }
    record_id_tid(c, id, tid);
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
    record_id_tid(c, id, tid);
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
    record_id_tid(c, id, tid);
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
    record_id_tid(c, id, tid);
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

static void emit_distance_export(struct spv_ctx *c, UINT32 var, UINT32 mask,
        UINT32 base, UINT32 channels, const UINT32 values[4])
{
    UINT32 i, index = 0;

    if (!var) return;
    for (i = 0; i < 8; ++i)
    {
        if (!(mask & (1u << i))) continue;
        if (i >= base && i < base + 4 && (channels & (1u << (i - base))))
        {
            UINT32 ptr = alloc_id(c);
            UINT32 element = const_u32(c, index);

            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_out_f32);
            spv_put(&c->sec_body, ptr);
            spv_put(&c->sec_body, var);
            spv_put(&c->sec_body, element);
            emit_store(c, ptr, emit_unop(c, SpvOpBitcast, c->t_f32, values[i - base]));
        }
        ++index;
    }
}

static UINT32 emit_extract(struct spv_ctx *c, UINT32 tid, UINT32 comp, UINT32 idx)
{
    UINT32 id = alloc_id(c);
    spv_op(&c->sec_body, SpvOpCompositeExtract, 5);
    spv_put(&c->sec_body, tid);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, comp);
    spv_put(&c->sec_body, idx);
    record_id_tid(c, id, tid);
    return id;
}

static UINT32 emit_bitcast(struct spv_ctx *c, UINT32 tid, UINT32 val)
{
    UINT32 bits = 0, ctid = 0, src_tid, i, res;
    if (!c->opt_emit_simplify)
        return emit_unop(c, SpvOpBitcast, tid, val);
    if ((tid == c->t_u32 || tid == c->t_i32 || tid == c->t_f32) && find_any_const_32(c, val, &bits, &ctid))
        return (ctid == tid) ? val : const_insert(c, tid, bits);
    if (c->bb_cache_active && c->sec_body.is_main_body && !c->in_hoistable_slice && c->bb_bcast_gen != cur_bcast_gen(c))
    {
        c->bb_bcast_cnt = 0;
        c->bb_bcast_gen = cur_bcast_gen(c);
    }
    src_tid = lookup_id_tid(c, val);
    if (src_tid && src_tid == tid) return val;
    if (c->bb_cache_active && c->sec_body.is_main_body && !c->in_hoistable_slice)
    {
        for (i = 0; i < c->bb_bcast_cnt; ++i)
        {
            if (c->bb_bcast[i].src == val && c->bb_bcast[i].dst_tid == tid)
                return c->bb_bcast[i].dst;
            if (c->bb_bcast[i].dst == val && c->bb_bcast[i].src_tid == tid)
                return c->bb_bcast[i].src;
        }
    }
    res = emit_unop(c, SpvOpBitcast, tid, val);
    if (c->bb_cache_active && c->sec_body.is_main_body && !c->in_hoistable_slice)
    {
        UINT32 slot = (c->bb_bcast_cnt < ARRAY_SIZE(c->bb_bcast)) ? c->bb_bcast_cnt++ : (res & (ARRAY_SIZE(c->bb_bcast) - 1u));
        c->bb_bcast[slot].src = val;
        c->bb_bcast[slot].src_tid = src_tid;
        c->bb_bcast[slot].dst_tid = tid;
        c->bb_bcast[slot].dst = res;
    }
    return res;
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

static UINT32 load_subgroup_lane_id(struct spv_ctx *c);
static UINT32 get_s_var(struct spv_ctx *c, UINT32 idx);
static UINT32 get_v_var(struct spv_ctx *c, UINT32 idx);
static UINT32 rd_op_u32(struct spv_ctx *c, UINT16 op, UINT32 lit);
static UINT32 rd_op_u32_lo64(struct spv_ctx *c, UINT16 op, UINT32 lit);
static UINT32 rd_op_u32_hi(struct spv_ctx *c, UINT16 op, UINT32 lit);

static UINT32 emit_ballot_u32(struct spv_ctx *c, UINT32 pred_b)
{
    UINT32 b4 = alloc_id(c);
    c->used_subgroup_ops = true;
    spv_op(&c->sec_body, SpvOpGroupNonUniformBallot, 5);
    spv_put(&c->sec_body, c->t_v4u32);
    spv_put(&c->sec_body, b4);
    spv_put(&c->sec_body, const_u32(c, SpvScopeSubgroup));
    spv_put(&c->sec_body, pred_b);
    return emit_extract(c, c->t_u32, b4, 0);
}

static UINT32 test_lane_bit(struct spv_ctx *c, UINT32 mask_u32)
{
    UINT32 lane = load_subgroup_lane_id(c);
    /* Always use ShiftRightLogical + BitwiseAnd instead of OpBitFieldUExtract(mask, lane, 1):
     * NVIDIA SM 8.9 miscompiles OpBitFieldUExtract with dynamic SubgroupLocalInvocationId
     * offset on Wave64 EXEC/VCC ballot masks (corrupting MaterialTiles & GenerateMaterialMasks). */
    UINT32 sh  = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, mask_u32, lane);
    UINT32 bit = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, sh, const_u32(c, 1));
    return emit_binop(c, SpvOpINotEqual, c->t_bool, bit, const_u32(c, 0));
}

static inline bool cur_scc_live(const struct spv_ctx *c)
{
    return !c->ana || c->diag_on || (c->cur_inst_flags & XS_LIVE_SCC) != 0;
}

static inline bool cur_vcc_live(const struct spv_ctx *c)
{
    return !c->ana || c->diag_on || (c->cur_inst_flags & XS_LIVE_VCC) != 0;
}

static inline bool cur_exec_all_active(const struct spv_ctx *c)
{
    if (!c->ever_modifies_exec && !c->exec_init_partial) return true;
    return c->ana && !c->diag_on && (c->cur_inst_flags & XS_INST_EXEC_ALL) != 0;
}

static inline bool cur_old_dst_live(const struct spv_ctx *c)
{
    return !c->ana || c->diag_on || (c->cur_inst_flags & XS_LIVE_OLD_DST) != 0;
}

static inline bool cur_sbase_uniform(const struct spv_ctx *c)
{
    return c->ana && !c->diag_on && (c->cur_inst_flags & XS_INST_SBASE_UNIFORM) != 0;
}

static inline bool cur_ssamp_uniform(const struct spv_ctx *c)
{
    return c->ana && !c->diag_on && (c->cur_inst_flags & XS_INST_SSAMP_UNIFORM) != 0;
}

static UINT32 load_exec_bool(struct spv_ctx *c)
{
    UINT32 h = (c->w64_folded && c->w64_half) ? 1u : 0u;
    UINT32 res;
    if (cur_exec_all_active(c))
        return c->c_true;
    if (c->bb_cache_active && c->bb_exec_b[h])
        return c->bb_exec_b[h];
    if (!c->cs_mask_mode)
        res = emit_load(c, c->t_bool, c->exec_var);
    else
        res = test_lane_bit(c, emit_load(c, c->t_u32, h ? c->exec_hi_var : c->exec_lo_var));
    if (c->bb_cache_active)
        c->bb_exec_b[h] = res;
    return res;
}

/* A masked write's true input is visible to lane-local consumers using
 * the same SSA predicate. Keep the merged value for every other reader. */
static bool find_exec_constant(const struct spv_ctx *c, UINT32 id, UINT32 *value)
{
    UINT32 exec = c->bb_exec_b[c->w64_folded && c->w64_half];
    UINT32 i, count;

    if (find_const_u32(c, id, value)) return true;
    if (!c->track_exec_constants || !c->bb_cache_active || c->dpp_lane_mask || !exec) return false;
    count = min(c->bb_exec_constant_count, ARRAY_SIZE(c->bb_exec_constants));
    for (i = 0; i < count; ++i)
    {
        if (c->bb_exec_constants[i].id == id && c->bb_exec_constants[i].exec == exec)
        {
            *value = c->bb_exec_constants[i].value;
            return true;
        }
    }
    return false;
}

static UINT32 emit_exec_shuffle(struct spv_ctx *c, UINT32 value, UINT32 lane, UINT32 inactive)
{
    UINT32 scope = const_u32(c, SpvScopeSubgroup);
    UINT32 exec = load_exec_bool(c);
    UINT32 ballot = alloc_id(c), active = alloc_id(c), result = alloc_id(c);

    /* Check both guest EXEC and subgroup participation. The shuffle result
     * from an inactive host invocation is undefined. */
    c->used_subgroup_ops = true;
    spv_op(&c->sec_body, SpvOpGroupNonUniformBallot, 5);
    spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, ballot);
    spv_put(&c->sec_body, scope); spv_put(&c->sec_body, exec);
    spv_op(&c->sec_body, SpvOpGroupNonUniformBallotBitExtract, 6);
    spv_put(&c->sec_body, c->t_bool); spv_put(&c->sec_body, active);
    spv_put(&c->sec_body, scope); spv_put(&c->sec_body, ballot); spv_put(&c->sec_body, lane);
    spv_op(&c->sec_body, SpvOpGroupNonUniformShuffle, 6);
    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, result);
    spv_put(&c->sec_body, scope); spv_put(&c->sec_body, value); spv_put(&c->sec_body, lane);
    return emit_triop(c, SpvOpSelect, c->t_u32, active, result, inactive);
}

static UINT32 emit_quad_op(struct spv_ctx *c, UINT32 op, UINT32 type, UINT32 value, UINT32 index)
{
    c->used_quad_ops = true;
    return emit_triop(c, op, type, const_u32(c, SpvScopeSubgroup), value, const_u32(c, index));
}

static void set_exec_bool_var(struct spv_ctx *c, UINT32 val_b)
{
    emit_store(c, c->exec_var, val_b);
    c->bb_exec_b[0] = c->bb_cache_active ? val_b : 0;
}

static void set_exec_lo_var(struct spv_ctx *c, UINT32 val_u32)
{
    emit_store(c, c->exec_lo_var, val_u32);
    c->bb_exec_b[0] = (c->bb_cache_active && val_u32 == const_u32(c, 0xffffffffu)) ? c->c_true : 0;
}

static void set_exec_hi_var(struct spv_ctx *c, UINT32 val_u32)
{
    if (c->w64_folded) emit_store(c, c->exec_hi_var, val_u32);
    c->bb_exec_b[1] = (c->bb_cache_active && val_u32 == const_u32(c, 0xffffffffu)) ? c->c_true : 0;
}

static UINT32 get_desc_idx_var(struct spv_ctx *c, UINT32 sgpr)
{
    if (sgpr >= MAX_SGPRS) sgpr = MAX_SGPRS - 1;
    if (!c->desc_idx_var[sgpr])
        c->desc_idx_var[sgpr] = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
    return c->desc_idx_var[sgpr];
}

static UINT32 get_fixed_desc_idx(const struct spv_ctx *c, UINT32 sgpr)
{
    return c->bb_cache_active && sgpr < MAX_SGPRS && c->prov[sgpr].dyn_idx_var
            && c->prov[sgpr].dyn_idx_var == c->desc_idx_var[sgpr] ? c->bb_fixed_desc_idx[sgpr] : 0;
}

static UINT32 store_desc_idx_var(struct spv_ctx *c, UINT32 sgpr, UINT32 val, bool fixed)
{
    UINT32 dv = get_desc_idx_var(c, sgpr);
    UINT32 i;

    emit_store(c, dv, val);
    /* Keep the store for successor blocks. The SSA value is known to
     * dominate only uses in this guest block. */
    if (sgpr < MAX_SGPRS) c->bb_fixed_desc_idx[sgpr] = fixed ? val : 0;
    for (i = 0; i < c->bb_buf_cache_cnt; )
    {
        if (c->bb_buf_cache[i].dyn_idx_var == dv)
            c->bb_buf_cache[i] = c->bb_buf_cache[--c->bb_buf_cache_cnt];
        else
            i++;
    }
    return dv;
}

static UINT32 copy_desc_idx_var(struct spv_ctx *c, UINT32 dst, UINT32 src)
{
    UINT32 fixed = get_fixed_desc_idx(c, src);

    return store_desc_idx_var(c, dst, fixed ? fixed : emit_load(c, c->t_u32, c->prov[src].dyn_idx_var), !!fixed);
}

static void bb_cache_reset(struct spv_ctx *c)
{
    ++c->bb_cache_generation;
    memset(c->bb_s_id, 0, sizeof(c->bb_s_id));
    memset(c->bb_s_f32, 0, sizeof(c->bb_s_f32));
    memset(c->bb_s_dirty, 0, sizeof(c->bb_s_dirty));
    memset(c->bb_fixed_desc_idx, 0, sizeof(c->bb_fixed_desc_idx));
    memset(c->bb_v_id, 0, sizeof(c->bb_v_id));
    memset(c->bb_v_f32, 0, sizeof(c->bb_v_f32));
    memset(c->bb_v_dirty, 0, sizeof(c->bb_v_dirty));
    c->bb_buf_cache_cnt = 0;
    c->bb_bcast_cnt = 0;
    c->cur_label_gen++;
    c->bb_bcast_gen = cur_bcast_gen(c);
    c->bb_exec_b[0] = 0;
    c->bb_exec_b[1] = 0;
    c->bb_exec_constant_count = 0;
    if (c->track_lds_alignment) memset(c->bb_lds_aligned, 0, sizeof(c->bb_lds_aligned));
    c->bb_lane_id = 0;
    c->bb_cache_active = true;
}

static void flush_fp_masks(struct spv_ctx *c)
{
    UINT32 i;

    for (i = 0; i < c->fp_mask_count; ++i)
    {
        UINT32 reg = c->fp_mask_regs[i];

        c->bb_v_f32[0][reg] = emit_triop(c, SpvOpSelect, c->t_f32, c->fp_mask_exec,
                c->bb_v_f32[0][reg], c->fp_mask_old[reg]);
        c->bb_v_id[0][reg] = 0;
        c->fp_mask_old[reg] = 0;
    }
    c->fp_mask_count = 0;
    c->fp_mask_exec = 0;
}

static void bb_cache_flush(struct spv_ctx *c)
{
    UINT32 i, h, saved_half = c->w64_half;
    const struct xs_reg_live *live_out = (c->ana && !c->diag_on && c->cur_bb_idx < c->ana->num_bbs)
            ? &c->ana->bb_live_out[c->cur_bb_idx] : NULL;
    if (!c->bb_cache_active) return;
    flush_fp_masks(c);
    for (i = 0; i < MAX_SGPRS; ++i)
    {
        if (c->bb_s_dirty[i])
        {
            if (!live_out || ((live_out->s[i >> 6] >> (i & 63u)) & 1ull))
                emit_store(c, get_s_var(c, i), c->bb_s_id[i]);
            c->bb_s_dirty[i] = false;
        }
    }
    for (h = 0; h < (c->w64_folded ? 2u : 1u); ++h)
    {
        c->w64_half = h;
        for (i = 0; i < MAX_VGPRS; ++i)
        {
            if (c->bb_v_dirty[h][i])
            {
                if (!live_out || ((live_out->v[i >> 6] >> (i & 63u)) & 1ull))
                {
                    UINT32 uid = c->bb_v_id[h][i];
                    if (!uid && c->bb_v_f32[h][i])
                        uid = emit_bitcast(c, c->t_u32, c->bb_v_f32[h][i]);
                    if (uid)
                        emit_store(c, get_v_var(c, i), uid);
                }
                c->bb_v_dirty[h][i] = false;
            }
        }
    }
    c->w64_half = saved_half;
    c->bb_buf_cache_cnt = 0;
    c->bb_cache_active = false;
}

static UINT32 load_sgpr_mask_bit(struct spv_ctx *c, UINT16 op, UINT32 lit)
{
    if (!c->cs_mask_mode)
    {
        if (op == GFX10_OP_VCC_LO)
            return emit_load(c, c->t_bool, c->vcc_var);
        return emit_binop(c, SpvOpINotEqual, c->t_bool, rd_op_u32(c, op, lit), const_u32(c, 0));
    }
    if (c->prog->wave32)
        return test_lane_bit(c, rd_op_u32(c, op, lit));
    return test_lane_bit(c, (c->w64_folded && c->w64_half) ? rd_op_u32_hi(c, op, lit) : rd_op_u32_lo64(c, op, lit));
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
    UINT32 *arr = (c->w64_folded && c->w64_half) ? c->v_var_hi : c->v_var;
    if (idx >= MAX_VGPRS) idx = MAX_VGPRS - 1;
    if (!arr[idx]) arr[idx] = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
    return arr[idx];
}

static UINT32 rd_s_u32(struct spv_ctx *c, UINT32 idx)
{
    if (idx >= MAX_SGPRS) idx = MAX_SGPRS - 1;
    if (c->bb_cache_active && c->bb_s_id[idx]) return c->bb_s_id[idx];
    {
        UINT32 v = emit_load(c, c->t_u32, get_s_var(c, idx));
        if (c->bb_cache_active) c->bb_s_id[idx] = v;
        return v;
    }
}

static UINT32 rd_s_f32(struct spv_ctx *c, UINT32 idx)
{
    UINT32 u, f, cv;
    if (idx >= MAX_SGPRS) idx = MAX_SGPRS - 1;
    if (c->bb_cache_active && c->bb_s_f32[idx]) return c->bb_s_f32[idx];
    u = rd_s_u32(c, idx);
    f = find_const_u32(c, u, &cv) ? const_f32_bits(c, cv) : emit_bitcast(c, c->t_f32, u);
    if (c->bb_cache_active) c->bb_s_f32[idx] = f;
    return f;
}

static UINT32 rd_v_u32(struct spv_ctx *c, UINT32 idx)
{
    UINT32 h = (c->w64_folded && c->w64_half) ? 1u : 0u;
    if (idx >= MAX_VGPRS) idx = MAX_VGPRS - 1;
    if (c->bb_cache_active)
    {
        if (c->bb_v_id[h][idx]) return c->bb_v_id[h][idx];
        if (c->bb_v_f32[h][idx])
        {
            c->bb_v_id[h][idx] = emit_bitcast(c, c->t_u32, c->bb_v_f32[h][idx]);
            return c->bb_v_id[h][idx];
        }
    }
    {
        UINT32 v = emit_load(c, c->t_u32, get_v_var(c, idx));
        if (c->bb_cache_active) c->bb_v_id[h][idx] = v;
        return v;
    }
}

static UINT32 rd_v_f32(struct spv_ctx *c, UINT32 idx)
{
    UINT32 h = (c->w64_folded && c->w64_half) ? 1u : 0u;
    UINT32 u, f, cv;
    if (idx >= MAX_VGPRS) idx = MAX_VGPRS - 1;
    if (c->bb_cache_active && c->bb_v_f32[h][idx]) return c->bb_v_f32[h][idx];
    u = rd_v_u32(c, idx);
    f = find_const_u32(c, u, &cv) ? const_f32_bits(c, cv) : emit_bitcast(c, c->t_f32, u);
    if (c->bb_cache_active) c->bb_v_f32[h][idx] = f;
    return f;
}

static void wr_s_u32(struct spv_ctx *c, UINT32 idx, UINT32 val)
{
    if (idx == GFX10_OP_NULL) return;
    if (idx == GFX10_OP_M0) { emit_store(c, c->m0_var, val); return; }
    if (c->cs_mask_mode)
    {
        if (idx == GFX10_OP_VCC_LO)  { emit_store(c, c->vcc_lo_var, val); return; }
        if (idx == GFX10_OP_VCC_HI)  { if (c->w64_folded) emit_store(c, c->vcc_hi_var, val); return; }
        if (idx == GFX10_OP_EXEC_LO) { set_exec_lo_var(c, val); return; }
        if (idx == GFX10_OP_EXEC_HI) { set_exec_hi_var(c, val); return; }
    }
    else
    {
        if (idx == GFX10_OP_VCC_LO)
        {
            emit_store(c, c->vcc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, val, const_u32(c, 0)));
            return;
        }
        if (idx == GFX10_OP_EXEC_LO)
        {
            set_exec_bool_var(c, emit_binop(c, SpvOpINotEqual, c->t_bool, val, const_u32(c, 0)));
            return;
        }
    }
    if (idx < MAX_SGPRS)
    {
        c->s_const_valid[idx] = false;
        if (c->bb_cache_active)
        {
            c->bb_s_id[idx] = val;
            c->bb_s_f32[idx] = 0;
            c->bb_s_dirty[idx] = true;
        }
        else
            emit_store(c, get_s_var(c, idx), val);
    }
}

static void wr_s_pair(struct spv_ctx *c, UINT32 idx, UINT32 lo_val, UINT32 hi_val)
{
    if (idx == GFX10_OP_NULL) return;
    wr_s_u32(c, idx, lo_val);
    if (idx == GFX10_OP_VCC_LO)
        wr_s_u32(c, GFX10_OP_VCC_HI, hi_val);
    else if (idx == GFX10_OP_EXEC_LO)
        wr_s_u32(c, GFX10_OP_EXEC_HI, hi_val);
    else if (idx < MAX_SGPRS - 1)
        wr_s_u32(c, idx + 1, hi_val);
}

static void wr_lane_flag(struct spv_ctx *c, UINT16 sdst, UINT32 flag_bool)
{
    if (sdst == GFX10_OP_NULL) return;
    if (!c->cs_mask_mode)
    {
        if (sdst == GFX10_OP_VCC_LO)
            emit_store(c, c->vcc_var, flag_bool);
        else if (sdst < MAX_SGPRS)
            wr_s_u32(c, sdst, emit_triop(c, SpvOpSelect, c->t_u32, flag_bool, const_u32(c, 0xffffffffu), const_u32(c, 0)));
        return;
    }
    {
        UINT32 active_flag = emit_binop(c, SpvOpLogicalAnd, c->t_bool, load_exec_bool(c), flag_bool);
        UINT32 mask = emit_ballot_u32(c, active_flag);
        if (c->w64_folded && c->w64_half)
        {
            if (sdst == GFX10_OP_VCC_LO) wr_s_u32(c, GFX10_OP_VCC_HI, mask);
            else if (sdst == GFX10_OP_EXEC_LO) wr_s_u32(c, GFX10_OP_EXEC_HI, mask);
            else if (sdst < MAX_SGPRS - 1) wr_s_u32(c, sdst + 1, mask);
        }
        else
        {
            wr_s_u32(c, sdst, mask);
        }
    }
}

static inline bool v_code_pc_get(const UINT64 m[4], UINT32 v)
{
    return v < MAX_VGPRS && ((m[v >> 6] >> (v & 63u)) & 1ull);
}

static inline void v_code_pc_set(UINT64 m[4], UINT32 v, bool on)
{
    if (v >= MAX_VGPRS) return;
    if (on) m[v >> 6] |= (1ull << (v & 63u));
    else    m[v >> 6] &= ~(1ull << (v & 63u));
}

static inline bool op_is_code_pc(const struct sgpr_prov *prov, const UINT64 vmask[4], UINT16 op)
{
    if (op < MAX_SGPRS) return prov[op].kind == PROV_CODE_PC;
    if (op >= GFX10_OP_VGPR0) return v_code_pc_get(vmask, (UINT32)(op - GFX10_OP_VGPR0));
    return false;
}

static void wr_v_u32_unmasked(struct spv_ctx *c, UINT32 idx, UINT32 val)
{
    UINT32 h = (c->w64_folded && c->w64_half) ? 1u : 0u;
    if (idx >= MAX_VGPRS) return;
    v_code_pc_set(c->v_code_pc, idx, false);
    v_code_pc_set(c->v_int_packed, idx, false);
    c->v_val_id[idx] = ++c->next_val_id;
    if (c->bb_cache_active)
    {
        c->bb_v_id[h][idx] = val;
        c->bb_v_f32[h][idx] = 0;
        c->bb_v_dirty[h][idx] = true;
    }
    else
        emit_store(c, get_v_var(c, idx), val);
}

static void wr_v_f32_unmasked(struct spv_ctx *c, UINT32 idx, UINT32 fval)
{
    UINT32 h = (c->w64_folded && c->w64_half) ? 1u : 0u;
    if (idx >= MAX_VGPRS) return;
    v_code_pc_set(c->v_code_pc, idx, false);
    v_code_pc_set(c->v_int_packed, idx, false);
    c->v_val_id[idx] = ++c->next_val_id;
    if (c->bb_cache_active)
    {
        c->bb_v_f32[h][idx] = fval;
        c->bb_v_id[h][idx] = 0;
        c->bb_v_dirty[h][idx] = true;
    }
    else
        emit_store(c, get_v_var(c, idx), emit_bitcast(c, c->t_u32, fval));
}

static void wr_v_u32(struct spv_ctx *c, UINT32 idx, UINT32 val)
{
    UINT32 ex, sel;
    if (idx >= MAX_VGPRS) return;
    /* Masked write under per-lane EXEC (and optional DPP row/bank/bound_ctrl lane mask)! */
    if (!c->dpp_lane_mask && !cur_old_dst_live(c))
    {
        wr_v_u32_unmasked(c, idx, val);
        return;
    }
    ex = load_exec_bool(c);
    if (c->dpp_lane_mask)
        ex = (ex == c->c_true) ? c->dpp_lane_mask : emit_binop(c, SpvOpLogicalAnd, c->t_bool, ex, c->dpp_lane_mask);
    if (ex == c->c_true)
    {
        sel = val;
    }
    else
    {
        UINT32 old = rd_v_u32(c, idx);
        sel = emit_triop(c, SpvOpSelect, c->t_u32, ex, val, old);
    }
    wr_v_u32_unmasked(c, idx, sel);
}

static void wr_v_f32(struct spv_ctx *c, UINT32 idx, UINT32 fval)
{
    UINT32 ex, sel;
    if (idx >= MAX_VGPRS) return;
    if (!c->dpp_lane_mask && !cur_old_dst_live(c))
    {
        wr_v_f32_unmasked(c, idx, fval);
        return;
    }
    if (c->fp_mask_exec)
    {
        if (!c->fp_mask_old[idx])
        {
            c->fp_mask_old[idx] = rd_v_f32(c, idx);
            c->fp_mask_regs[c->fp_mask_count++] = idx;
        }
        wr_v_f32_unmasked(c, idx, fval);
        return;
    }
    ex = load_exec_bool(c);
    if (c->dpp_lane_mask)
        ex = (ex == c->c_true) ? c->dpp_lane_mask : emit_binop(c, SpvOpLogicalAnd, c->t_bool, ex, c->dpp_lane_mask);
    if (ex == c->c_true)
    {
        sel = fval;
    }
    else
    {
        UINT32 old_f = rd_v_f32(c, idx);
        sel = emit_triop(c, SpvOpSelect, c->t_f32, ex, fval, old_f);
    }
    wr_v_f32_unmasked(c, idx, sel);
}

/* Decode any 9-bit RDNA2 operand into a SPIR-V u32 value ID */
static UINT32 rd_op_u32(struct spv_ctx *c, UINT16 op, UINT32 lit)
{
    if (op == GFX10_OP_DPP_TEMP) return c->dpp_src0_val;
    if (op == GFX10_OP_SDWA_TEMP0) return c->sdwa_src_val[0];
    if (op == GFX10_OP_SDWA_TEMP1) return c->sdwa_src_val[1];
    if (op < MAX_SGPRS) return rd_s_u32(c, op);
    if (c->cs_mask_mode)
    {
        if (op == GFX10_OP_VCC_LO)  return emit_load(c, c->t_u32, c->vcc_lo_var);
        if (op == GFX10_OP_VCC_HI)  return c->w64_folded ? emit_load(c, c->t_u32, c->vcc_hi_var) : const_u32(c, 0);
        if (op == GFX10_OP_EXEC_LO) return emit_load(c, c->t_u32, c->exec_lo_var);
        if (op == GFX10_OP_EXEC_HI) return c->w64_folded ? emit_load(c, c->t_u32, c->exec_hi_var) : const_u32(c, 0);
        if (op == 251u) /* VCCZ */
        {
            UINT32 v = emit_load(c, c->t_u32, c->vcc_lo_var);
            if (c->w64_folded) v = emit_binop(c, SpvOpBitwiseOr, c->t_u32, v, emit_load(c, c->t_u32, c->vcc_hi_var));
            return emit_triop(c, SpvOpSelect, c->t_u32, emit_binop(c, SpvOpIEqual, c->t_bool, v, const_u32(c, 0)), const_u32(c, 1), const_u32(c, 0));
        }
        if (op == 252u) /* EXECZ */
        {
            UINT32 v = emit_load(c, c->t_u32, c->exec_lo_var);
            if (c->w64_folded) v = emit_binop(c, SpvOpBitwiseOr, c->t_u32, v, emit_load(c, c->t_u32, c->exec_hi_var));
            return emit_triop(c, SpvOpSelect, c->t_u32, emit_binop(c, SpvOpIEqual, c->t_bool, v, const_u32(c, 0)), const_u32(c, 1), const_u32(c, 0));
        }
    }
    else
    {
        if (op == GFX10_OP_VCC_LO)
            return emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->vcc_var), const_u32(c, 0xffffffffu), const_u32(c, 0));
        if (op == GFX10_OP_EXEC_LO)
            return emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->exec_var), const_u32(c, 0xffffffffu), const_u32(c, 0));
        if (op == GFX10_OP_VCC_HI || op == GFX10_OP_EXEC_HI) return const_u32(c, 0);
    }
    if (op == GFX10_OP_M0) return emit_load(c, c->t_u32, c->m0_var);
    if (op == GFX10_OP_NULL) return const_u32(c, 0);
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

/* Floating-point inline immediates have double-precision bits in any 64-bit operand. */
static const UINT64 rdna_inline_float64[] =
{
    0x3fe0000000000000ull, 0xbfe0000000000000ull, /* +/-0.5 */
    0x3ff0000000000000ull, 0xbff0000000000000ull, /* +/-1.0 */
    0x4000000000000000ull, 0xc000000000000000ull, /* +/-2.0 */
    0x4010000000000000ull, 0xc010000000000000ull, /* +/-4.0 */
    0x3fc45f306dc9c882ull,                      /* 1/(2*pi) */
};

static UINT32 rd_op_u32_lo64(struct spv_ctx *c, UINT16 op, UINT32 lit)
{
    if (op >= 240 && op <= 248)
        return const_u32(c, (UINT32)rdna_inline_float64[op - 240]);
    return rd_op_u32(c, op, lit);
}

/* High 32 bits of a 64-bit source. Inline integers sign-extend and literals zero-extend. */
static UINT32 rd_op_u32_hi(struct spv_ctx *c, UINT16 op, UINT32 lit)
{
    (void)lit;
    if (op < MAX_SGPRS - 1) return rd_s_u32(c, op + 1);
    if (c->cs_mask_mode)
    {
        if (op == GFX10_OP_VCC_LO)  return c->w64_folded ? emit_load(c, c->t_u32, c->vcc_hi_var) : const_u32(c, 0);
        if (op == GFX10_OP_EXEC_LO) return c->w64_folded ? emit_load(c, c->t_u32, c->exec_hi_var) : const_u32(c, 0);
    }
    if (op >= 193 && op <= 208) return const_u32(c, 0xffffffffu);
    if (op >= 240 && op <= 248) return const_u32(c, rdna_inline_float64[op - 240] >> 32);
    if (op >= GFX10_OP_VGPR0 && op + 1 < GFX10_OP_VGPR0 + MAX_VGPRS)
        return rd_v_u32(c, (op - GFX10_OP_VGPR0) + 1);
    return const_u32(c, 0);
}

static UINT32 rd_op_f32(struct spv_ctx *c, UINT16 op, UINT32 lit, bool abs_f, bool neg_f)
{
    UINT32 f, cbits = 0;
    bool is_const = false;

    if (op == GFX10_OP_NULL) { cbits = 0u; is_const = true; }
    else if (op >= 128 && op <= 192) { cbits = (UINT32)(op - 128); is_const = true; }
    else if (op >= 193 && op <= 208) { cbits = (UINT32)(-(INT32)(op - 192)); is_const = true; }
    else if (op == 240) { cbits = 0x3f000000u; is_const = true; }
    else if (op == 241) { cbits = 0xbf000000u; is_const = true; }
    else if (op == 242) { cbits = 0x3f800000u; is_const = true; }
    else if (op == 243) { cbits = 0xbf800000u; is_const = true; }
    else if (op == 244) { cbits = 0x40000000u; is_const = true; }
    else if (op == 245) { cbits = 0xc0000000u; is_const = true; }
    else if (op == 246) { cbits = 0x40800000u; is_const = true; }
    else if (op == 247) { cbits = 0xc0800000u; is_const = true; }
    else if (op == 248) { cbits = 0x3e22f983u; is_const = true; }
    else if (op == GFX10_OP_LITERAL) { cbits = lit; is_const = true; }

    if (is_const)
    {
        if (abs_f) cbits &= 0x7fffffffu;
        if (neg_f) cbits ^= 0x80000000u;
        return const_f32_bits(c, cbits);
    }

    if (op >= GFX10_OP_VGPR0 && op < GFX10_OP_VGPR0 + MAX_VGPRS)
        f = rd_v_f32(c, op - GFX10_OP_VGPR0);
    else if (op < MAX_SGPRS)
        f = rd_s_f32(c, op);
    else
        f = emit_bitcast(c, c->t_f32, rd_op_u32(c, op, lit));

    if (abs_f) f = emit_glsl1(c, GLSLstd450FAbs, c->t_f32, f);
    if (neg_f) f = emit_unop(c, SpvOpFNegate, c->t_f32, f);
    return f;
}

static UINT32 ensure_f64_type(struct spv_ctx *c)
{
    c->used_float64 = true;
    if (!c->t_f64)
    {
        c->t_f64 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeFloat, 3);
        spv_put(&c->sec_types, c->t_f64);
        spv_put(&c->sec_types, 64);
    }
    return c->t_f64;
}

static UINT32 rd_op_f64(struct spv_ctx *c, UINT16 op, UINT32 lit, bool abs_f, bool neg_f)
{
    UINT32 t64 = ensure_f64_type(c), f;
    if (op == 128)
    {
        f = emit_unop(c, SpvOpFConvert, t64, rd_op_f32(c, op, lit, false, false));
    }
    else
    {
        UINT32 lo = rd_op_u32_lo64(c, op, lit);
        UINT32 hi = rd_op_u32_hi(c, op, lit);
        UINT32 v2 = alloc_id(c);
        spv_op(&c->sec_body, SpvOpCompositeConstruct, 5);
        spv_put(&c->sec_body, c->t_v2u32); spv_put(&c->sec_body, v2);
        spv_put(&c->sec_body, lo); spv_put(&c->sec_body, hi);
        f = emit_glsl1(c, GLSLstd450PackDouble2x32, t64, v2);
    }
    if (abs_f) f = emit_glsl1(c, GLSLstd450FAbs, t64, f);
    if (neg_f) f = emit_unop(c, SpvOpFNegate, t64, f);
    return f;
}

static void wr_v_f64(struct spv_ctx *c, UINT16 dst_v, UINT32 f64_val)
{
    UINT32 v2 = emit_glsl1(c, GLSLstd450UnpackDouble2x32, c->t_v2u32, f64_val);
    wr_v_u32(c, dst_v, emit_extract(c, c->t_u32, v2, 0));
    wr_v_u32(c, dst_v + 1, emit_extract(c, c->t_u32, v2, 1));
}

/* Emit an OpFunctionCall with n arguments */
static UINT32 emit_fn_call_n(struct spv_ctx *c, UINT32 ret_type, UINT32 fn_id, UINT32 n, const UINT32 *args)
{
    UINT32 id = alloc_id(c), i;
    spv_op(&c->sec_body, SpvOpFunctionCall, 4u + n);
    spv_put(&c->sec_body, ret_type);
    spv_put(&c->sec_body, id);
    spv_put(&c->sec_body, fn_id);
    for (i = 0; i < n; ++i)
        spv_put(&c->sec_body, args[i]);
    return id;
}

/* Bitwise IEEE-754 f32 NaN / zero checks so NVIDIA fast-math cannot fold them away */
static UINT32 emit_f32_is_nan(struct spv_ctx *c, UINT32 f)
{
    UINT32 bits = emit_bitcast(c, c->t_u32, f);
    UINT32 mag = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x7fffffffu));
    return emit_binop(c, SpvOpUGreaterThan, c->t_bool, mag, const_u32(c, 0x7f800000u));
}

static UINT32 emit_f32_magnitude_bits(struct spv_ctx *c, UINT32 f)
{
    UINT32 bits = emit_bitcast(c, c->t_u32, f);
    return emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x7fffffffu));
}

static UINT32 emit_f32_is_zero(struct spv_ctx *c, UINT32 f)
{
    return emit_binop(c, SpvOpIEqual, c->t_bool, emit_f32_magnitude_bits(c, f), const_u32(c, 0));
}

static UINT32 ensure_t_fn_f32_2(struct spv_ctx *c)
{
    if (!c->t_fn_f32_2)
    {
        c->t_fn_f32_2 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeFunction, 5);
        spv_put(&c->sec_types, c->t_fn_f32_2);
        spv_put(&c->sec_types, c->t_f32);
        spv_put(&c->sec_types, c->t_f32);
        spv_put(&c->sec_types, c->t_f32);
    }
    return c->t_fn_f32_2;
}

enum legacy_mul_nonzero
{
    LEGACY_MUL_UNKNOWN,
    LEGACY_MUL_FIRST_NONZERO,
    LEGACY_MUL_SECOND_NONZERO,
};

static UINT32 ensure_fn_mul_legacy(struct spv_ctx *c, enum legacy_mul_nonzero nonzero)
{
    UINT32 *cached = &c->fn_mul_legacy[nonzero];

    if (!*cached)
    {
        UINT32 ft = ensure_t_fn_f32_2(c);
        struct spv_buf saved = c->sec_body;
        UINT32 fn = alloc_id(c), pa = alloc_id(c), pb = alloc_id(c), lbl = alloc_id(c);
        UINT32 z, prod, res;
        c->sec_body = c->sec_funcs;
        spv_op(&c->sec_body, SpvOpFunction, 5);
        spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, SpvFunctionControlMaskNone); spv_put(&c->sec_body, ft);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, pa);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, pb);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl);
        if (nonzero != LEGACY_MUL_UNKNOWN)
            z = emit_f32_is_zero(c, nonzero == LEGACY_MUL_FIRST_NONZERO ? pb : pa);
        else
        {
            UINT32 mag_a = emit_f32_magnitude_bits(c, pa), mag_b = emit_f32_magnitude_bits(c, pb);
            UINT32 smallest = emit_glsl2(c, GLSLstd450UMin, c->t_u32, mag_a, mag_b);

            z = emit_binop(c, SpvOpIEqual, c->t_bool, smallest, const_u32(c, 0));
        }
        prod = emit_binop(c, SpvOpFMul, c->t_f32, pa, pb);
        res = emit_triop(c, SpvOpSelect, c->t_f32, z, const_f32_bits(c, 0u), prod);
        spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, res);
        spv_op(&c->sec_body, SpvOpFunctionEnd, 1);
        c->sec_funcs = c->sec_body;
        c->sec_body = saved;
        *cached = fn;
    }
    return *cached;
}

static UINT32 ensure_fn_min_f32(struct spv_ctx *c)
{
    if (!c->fn_min_f32)
    {
        UINT32 ft = ensure_t_fn_f32_2(c);
        struct spv_buf saved = c->sec_body;
        UINT32 fn = alloc_id(c), pa = alloc_id(c), pb = alloc_id(c), lbl = alloc_id(c);
        UINT32 ba, bb, ma, mb, na, nb, bz, zres, r;
        c->sec_body = c->sec_funcs;
        spv_op(&c->sec_body, SpvOpFunction, 5);
        spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, SpvFunctionControlMaskNone); spv_put(&c->sec_body, ft);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, pa);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, pb);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl);
        ba = emit_bitcast(c, c->t_u32, pa);
        bb = emit_bitcast(c, c->t_u32, pb);
        ma = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, ba, const_u32(c, 0x7fffffffu));
        mb = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bb, const_u32(c, 0x7fffffffu));
        na = emit_binop(c, SpvOpUGreaterThan, c->t_bool, ma, const_u32(c, 0x7f800000u));
        nb = emit_binop(c, SpvOpUGreaterThan, c->t_bool, mb, const_u32(c, 0x7f800000u));
        bz = emit_binop(c, SpvOpIEqual, c->t_bool, emit_binop(c, SpvOpBitwiseOr, c->t_u32, ma, mb), const_u32(c, 0));
        zres = emit_bitcast(c, c->t_f32, emit_binop(c, SpvOpBitwiseOr, c->t_u32, ba, bb));
        r = emit_glsl2(c, GLSLstd450NMin, c->t_f32, pa, pb);
        r = emit_triop(c, SpvOpSelect, c->t_f32, bz, zres, r);
        r = emit_triop(c, SpvOpSelect, c->t_f32, nb, pa, r);
        r = emit_triop(c, SpvOpSelect, c->t_f32, na, pb, r);
        spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, r);
        spv_op(&c->sec_body, SpvOpFunctionEnd, 1);
        c->sec_funcs = c->sec_body;
        c->sec_body = saved;
        c->fn_min_f32 = fn;
    }
    return c->fn_min_f32;
}

static UINT32 ensure_fn_max_f32(struct spv_ctx *c)
{
    if (!c->fn_max_f32)
    {
        UINT32 ft = ensure_t_fn_f32_2(c);
        struct spv_buf saved = c->sec_body;
        UINT32 fn = alloc_id(c), pa = alloc_id(c), pb = alloc_id(c), lbl = alloc_id(c);
        UINT32 ba, bb, ma, mb, na, nb, bz, zres, r;
        c->sec_body = c->sec_funcs;
        spv_op(&c->sec_body, SpvOpFunction, 5);
        spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, SpvFunctionControlMaskNone); spv_put(&c->sec_body, ft);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, pa);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, pb);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl);
        ba = emit_bitcast(c, c->t_u32, pa);
        bb = emit_bitcast(c, c->t_u32, pb);
        ma = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, ba, const_u32(c, 0x7fffffffu));
        mb = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bb, const_u32(c, 0x7fffffffu));
        na = emit_binop(c, SpvOpUGreaterThan, c->t_bool, ma, const_u32(c, 0x7f800000u));
        nb = emit_binop(c, SpvOpUGreaterThan, c->t_bool, mb, const_u32(c, 0x7f800000u));
        bz = emit_binop(c, SpvOpIEqual, c->t_bool, emit_binop(c, SpvOpBitwiseOr, c->t_u32, ma, mb), const_u32(c, 0));
        zres = emit_bitcast(c, c->t_f32, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, ba, bb));
        r = emit_glsl2(c, GLSLstd450NMax, c->t_f32, pa, pb);
        r = emit_triop(c, SpvOpSelect, c->t_f32, bz, zres, r);
        r = emit_triop(c, SpvOpSelect, c->t_f32, nb, pa, r);
        r = emit_triop(c, SpvOpSelect, c->t_f32, na, pb, r);
        spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, r);
        spv_op(&c->sec_body, SpvOpFunctionEnd, 1);
        c->sec_funcs = c->sec_body;
        c->sec_body = saved;
        c->fn_max_f32 = fn;
    }
    return c->fn_max_f32;
}

/* RDNA2 legacy multiply: 0 * anything (including Inf and NaN) == +0.0 */
static UINT32 emit_f32_mul_legacy(struct spv_ctx *c, UINT32 a, UINT32 b)
{
    UINT32 args[2] = {a, b}, bits_a, bits_b;
    enum legacy_mul_nonzero nonzero;
    bool const_a, const_b;

    /* Multiplying a value by itself already gives positive zero for either zero sign. */
    if (a == b) return emit_binop(c, SpvOpFMul, c->t_f32, a, b);
    const_a = find_const_bits(c, a, c->t_f32, &bits_a);
    const_b = find_const_bits(c, b, c->t_f32, &bits_b);
    if ((const_a && !(bits_a & 0x7fffffffu)) || (const_b && !(bits_b & 0x7fffffffu)))
        return const_f32_bits(c, 0);
    if (const_a && const_b) return emit_binop(c, SpvOpFMul, c->t_f32, a, b);
    nonzero = const_a ? LEGACY_MUL_FIRST_NONZERO : const_b ? LEGACY_MUL_SECOND_NONZERO : LEGACY_MUL_UNKNOWN;
    return emit_fn_call_n(c, c->t_f32, ensure_fn_mul_legacy(c, nonzero), 2, args);
}

static inline bool f32_bits_is_nan(UINT32 bits)
{
    return (bits & 0x7fffffffu) > 0x7f800000u;
}

static inline bool f32_bits_less(UINT32 a, UINT32 b)
{
    UINT32 ka = (a & 0x80000000u) ? ~a : (a | 0x80000000u);
    UINT32 kb = (b & 0x80000000u) ? ~b : (b | 0x80000000u);
    return ka < kb;
}

/* RDNA2 v_min_f32 / v_max_f32: returns the non-NaN operand if one is NaN, and orders -0.0 < +0.0 */
static UINT32 emit_f32_min(struct spv_ctx *c, UINT32 a, UINT32 b)
{
    UINT32 args[2], ba = 0, bb = 0;
    bool ca, cb;

    if (!c->opt_emit_simplify)
    {
        args[0] = a; args[1] = b;
        return emit_fn_call_n(c, c->t_f32, ensure_fn_min_f32(c), 2, args);
    }
    if (a == b) return a;
    ca = find_const_bits(c, a, c->t_f32, &ba);
    cb = find_const_bits(c, b, c->t_f32, &bb);
    if (ca && cb)
    {
        if (f32_bits_is_nan(ba)) return b;
        if (f32_bits_is_nan(bb)) return a;
        return f32_bits_less(ba, bb) ? a : b;
    }
    if (ca || cb)
    {
        UINT32 x = ca ? b : a;
        UINT32 k = ca ? a : b;
        UINT32 kb = ca ? ba : bb;
        if (f32_bits_is_nan(kb)) return x;
        /* Non-zero, non-NaN constant: NMin is 100% bit-exact for all 2^32 values of x! */
        if ((kb & 0x7fffffffu) != 0u)
            return emit_glsl2(c, GLSLstd450NMin, c->t_f32, x, k);
        /* min(x, -0.0): result is always <= -0.0 (sign bit 1) for all x including +0.0 and NaN */
        if (kb == 0x80000000u)
            return emit_unop(c, SpvOpFNegate, c->t_f32,
                    emit_glsl1(c, GLSLstd450FAbs, c->t_f32, emit_glsl2(c, GLSLstd450NMin, c->t_f32, x, k)));
        /* min(x, +0.0): only x == -0.0 ties +0.0 and must return -0.0 */
        {
            UINT32 is_neg0 = emit_binop(c, SpvOpIEqual, c->t_bool, emit_bitcast(c, c->t_u32, x), const_u32(c, 0x80000000u));
            return emit_triop(c, SpvOpSelect, c->t_f32, is_neg0, const_f32_bits(c, 0x80000000u),
                    emit_glsl2(c, GLSLstd450NMin, c->t_f32, x, k));
        }
    }
    args[0] = a; args[1] = b;
    return emit_fn_call_n(c, c->t_f32, ensure_fn_min_f32(c), 2, args);
}

static UINT32 emit_f32_max(struct spv_ctx *c, UINT32 a, UINT32 b)
{
    UINT32 args[2], ba = 0, bb = 0;
    bool ca, cb;

    if (!c->opt_emit_simplify)
    {
        args[0] = a; args[1] = b;
        return emit_fn_call_n(c, c->t_f32, ensure_fn_max_f32(c), 2, args);
    }
    if (a == b) return a;
    ca = find_const_bits(c, a, c->t_f32, &ba);
    cb = find_const_bits(c, b, c->t_f32, &bb);
    if (ca && cb)
    {
        if (f32_bits_is_nan(ba)) return b;
        if (f32_bits_is_nan(bb)) return a;
        return f32_bits_less(ba, bb) ? b : a;
    }
    if (ca || cb)
    {
        UINT32 x = ca ? b : a;
        UINT32 k = ca ? a : b;
        UINT32 kb = ca ? ba : bb;
        if (f32_bits_is_nan(kb)) return x;
        /* Non-zero, non-NaN constant: NMax is 100% bit-exact for all 2^32 values of x! */
        if ((kb & 0x7fffffffu) != 0u)
            return emit_glsl2(c, GLSLstd450NMax, c->t_f32, x, k);
        /* max(x, +0.0): result is always >= +0.0 (sign bit 0) for all x including -0.0 and NaN */
        if (kb == 0u)
            return emit_glsl1(c, GLSLstd450FAbs, c->t_f32, emit_glsl2(c, GLSLstd450NMax, c->t_f32, x, k));
        /* max(x, -0.0): only x == +0.0 ties -0.0 and must return +0.0 */
        {
            UINT32 is_pos0 = emit_binop(c, SpvOpIEqual, c->t_bool, emit_bitcast(c, c->t_u32, x), const_u32(c, 0u));
            return emit_triop(c, SpvOpSelect, c->t_f32, is_pos0, const_f32_bits(c, 0u),
                    emit_glsl2(c, GLSLstd450NMax, c->t_f32, x, k));
        }
    }
    args[0] = a; args[1] = b;
    return emit_fn_call_n(c, c->t_f32, ensure_fn_max_f32(c), 2, args);
}

static UINT32 ensure_fn_med3_f32(struct spv_ctx *c)
{
    if (!c->fn_med3_f32)
    {
        UINT32 fn_mn = ensure_fn_min_f32(c);
        UINT32 fn_mx = ensure_fn_max_f32(c);
        struct spv_buf saved;
        UINT32 fn, pa, pb, pd, lbl, any_nan, mn_ab, mx_ab, mn3, mxd, med, res, args[2];
        if (!c->t_fn_f32_3)
        {
            c->t_fn_f32_3 = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypeFunction, 6);
            spv_put(&c->sec_types, c->t_fn_f32_3);
            spv_put(&c->sec_types, c->t_f32);
            spv_put(&c->sec_types, c->t_f32);
            spv_put(&c->sec_types, c->t_f32);
            spv_put(&c->sec_types, c->t_f32);
        }
        saved = c->sec_body;
        fn = alloc_id(c); pa = alloc_id(c); pb = alloc_id(c); pd = alloc_id(c); lbl = alloc_id(c);
        c->sec_body = c->sec_funcs;
        spv_op(&c->sec_body, SpvOpFunction, 5);
        spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, SpvFunctionControlMaskNone); spv_put(&c->sec_body, c->t_fn_f32_3);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, pa);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, pb);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, pd);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl);
        any_nan = emit_binop(c, SpvOpLogicalOr, c->t_bool,
                emit_binop(c, SpvOpLogicalOr, c->t_bool, emit_f32_is_nan(c, pa), emit_f32_is_nan(c, pb)),
                emit_f32_is_nan(c, pd));
        args[0] = pa; args[1] = pb; mn_ab = emit_fn_call_n(c, c->t_f32, fn_mn, 2, args);
        args[0] = pa; args[1] = pb; mx_ab = emit_fn_call_n(c, c->t_f32, fn_mx, 2, args);
        args[0] = mn_ab; args[1] = pd; mn3 = emit_fn_call_n(c, c->t_f32, fn_mn, 2, args);
        args[0] = mx_ab; args[1] = pd; mxd = emit_fn_call_n(c, c->t_f32, fn_mn, 2, args);
        args[0] = mn_ab; args[1] = mxd; med = emit_fn_call_n(c, c->t_f32, fn_mx, 2, args);
        res = emit_triop(c, SpvOpSelect, c->t_f32, any_nan, mn3, med);
        spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, res);
        spv_op(&c->sec_body, SpvOpFunctionEnd, 1);
        c->sec_funcs = c->sec_body;
        c->sec_body = saved;
        c->fn_med3_f32 = fn;
    }
    return c->fn_med3_f32;
}

/* RDNA2 v_med3_f32: if any operand is NaN, returns NaN-skipping min of the three */
static UINT32 emit_f32_med3(struct spv_ctx *c, UINT32 a, UINT32 b, UINT32 d)
{
    UINT32 args[3], ba = 0, bb = 0, bd = 0;
    bool ca, cb, cd;

    if (!c->opt_emit_simplify)
    {
        args[0] = a; args[1] = b; args[2] = d;
        return emit_fn_call_n(c, c->t_f32, ensure_fn_med3_f32(c), 3, args);
    }
    ca = find_const_bits(c, a, c->t_f32, &ba) && !f32_bits_is_nan(ba);
    cb = find_const_bits(c, b, c->t_f32, &bb) && !f32_bits_is_nan(bb);
    cd = find_const_bits(c, d, c->t_f32, &bd) && !f32_bits_is_nan(bd);

    /* When at least two operands are non-NaN constants (c_lo <= c_hi),
     * min(max(x, c_lo), c_hi) is 100% bit-exact even when x is NaN (returns c_lo)! */
    if ((ca && cb) || (ca && cd) || (cb && cd))
    {
        UINT32 x, c0, c1, b0, b1;
        if (ca && cb)      { x = d; c0 = a; b0 = ba; c1 = b; b1 = bb; }
        else if (ca && cd) { x = b; c0 = a; b0 = ba; c1 = d; b1 = bd; }
        else               { x = a; c0 = b; b0 = bb; c1 = d; b1 = bd; }
        if (f32_bits_less(b1, b0)) { UINT32 tc = c0; c0 = c1; c1 = tc; }
        return emit_f32_min(c, emit_f32_max(c, x, c0), c1);
    }
    args[0] = a; args[1] = b; args[2] = d;
    return emit_fn_call_n(c, c->t_f32, ensure_fn_med3_f32(c), 3, args);
}

/* Clamp float pixel exports to [-65024, +65024] and turn NaN into +0.0 */
static UINT32 emit_f32_hdr_clamp(struct spv_ctx *c, UINT32 bits)
{
    UINT32 mag = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x7fffffffu));
    UINT32 sign = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x80000000u));
    UINT32 is_nan = emit_binop(c, SpvOpUGreaterThan, c->t_bool, mag, const_u32(c, 0x7f800000u));
    UINT32 cap = emit_glsl2(c, GLSLstd450UMin, c->t_u32, mag, const_u32(c, 0x477e0000u));

    /* Keep this in integer space so shader floating-point optimisations cannot
     * remove the non-finite handling before blending or storage. */
    bits = emit_binop(c, SpvOpBitwiseOr, c->t_u32, sign, cap);
    return emit_bitcast(c, c->t_f32, emit_triop(c, SpvOpSelect, c->t_u32, is_nan, const_u32(c, 0), bits));
}

static UINT32 emit_div_fixup_f32(struct spv_ctx *c, UINT32 quotient, UINT32 denom, UINT32 numer)
{
    UINT32 zero = const_u32(c, 0), inf = const_u32(c, 0x7f800000u);
    UINT32 abs_mask = const_u32(c, 0x7fffffffu), quiet_bit = const_u32(c, 0x00400000u);
    UINT32 q = emit_bitcast(c, c->t_u32, quotient), d = emit_bitcast(c, c->t_u32, denom);
    UINT32 n = emit_bitcast(c, c->t_u32, numer);
    UINT32 da = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, d, abs_mask);
    UINT32 na = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, n, abs_mask);
    UINT32 dz = emit_binop(c, SpvOpIEqual, c->t_bool, da, zero);
    UINT32 nz = emit_binop(c, SpvOpIEqual, c->t_bool, na, zero);
    UINT32 di = emit_binop(c, SpvOpIEqual, c->t_bool, da, inf);
    UINT32 ni = emit_binop(c, SpvOpIEqual, c->t_bool, na, inf);
    UINT32 sign = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
            emit_binop(c, SpvOpBitwiseXor, c->t_u32, n, d), const_u32(c, 0x80000000u));
    UINT32 invalid = emit_binop(c, SpvOpLogicalOr, c->t_bool,
            emit_binop(c, SpvOpLogicalAnd, c->t_bool, dz, nz),
            emit_binop(c, SpvOpLogicalAnd, c->t_bool, di, ni));
    UINT32 magnitude = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, q, abs_mask);

    /* The finite magnitude comes from the preceding divide sequence. The
     * fixup supplies the sign, exceptional results and NaN payload priority. */
    magnitude = emit_triop(c, SpvOpSelect, c->t_u32,
            emit_binop(c, SpvOpLogicalOr, c->t_bool, di, nz), zero, magnitude);
    magnitude = emit_triop(c, SpvOpSelect, c->t_u32,
            emit_binop(c, SpvOpLogicalOr, c->t_bool, dz, ni), inf, magnitude);
    q = emit_binop(c, SpvOpBitwiseOr, c->t_u32, magnitude, sign);
    q = emit_triop(c, SpvOpSelect, c->t_u32, invalid, const_u32(c, 0xffc00000u), q);
    q = emit_triop(c, SpvOpSelect, c->t_u32, emit_binop(c, SpvOpUGreaterThan, c->t_bool, da, inf),
            emit_binop(c, SpvOpBitwiseOr, c->t_u32, d, quiet_bit), q);
    q = emit_triop(c, SpvOpSelect, c->t_u32, emit_binop(c, SpvOpUGreaterThan, c->t_bool, na, inf),
            emit_binop(c, SpvOpBitwiseOr, c->t_u32, n, quiet_bit), q);
    return emit_bitcast(c, c->t_f32, q);
}

static UINT32 emit_f32_clamp01(struct spv_ctx *c, UINT32 f)
{
    if (!c->fn_clamp_f32)
    {
        UINT32 type = alloc_id(c), fn = alloc_id(c), param = alloc_id(c), label = alloc_id(c);
        struct spv_buf saved = c->sec_body;
        UINT32 bits, zero, capped;

        spv_op(&c->sec_types, SpvOpTypeFunction, 4);
        spv_put(&c->sec_types, type); spv_put(&c->sec_types, c->t_f32); spv_put(&c->sec_types, c->t_f32);
        c->sec_body = c->sec_funcs;
        spv_op(&c->sec_body, SpvOpFunction, 5);
        spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, SpvFunctionControlMaskNone); spv_put(&c->sec_body, type);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, param);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, label);

        /* Above positive infinity in unsigned order are positive NaNs
         * and every negative value, including negative zero. */
        bits = emit_bitcast(c, c->t_u32, param);
        zero = emit_binop(c, SpvOpUGreaterThan, c->t_bool, bits, const_u32(c, 0x7f800000u));
        param = emit_triop(c, SpvOpSelect, c->t_f32, zero, const_f32_bits(c, 0), param);
        /* Keep the floating-point min for the host's FP32 denormal handling. */
        capped = emit_glsl2(c, GLSLstd450NMin, c->t_f32, param, const_f32_bits(c, 0x3f800000u));
        spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, capped);
        spv_op(&c->sec_body, SpvOpFunctionEnd, 1);
        c->sec_funcs = c->sec_body;
        c->sec_body = saved;
        c->fn_clamp_f32 = fn;
    }
    return emit_fn_call_n(c, c->t_f32, c->fn_clamp_f32, 1, &f);
}

static UINT32 apply_f32_omod_clamp(struct spv_ctx *c, UINT32 f, UINT8 omod, bool clamp)
{
    if (omod == 1) f = emit_binop(c, SpvOpFMul, c->t_f32, f, const_f32_bits(c, 0x40000000u));
    else if (omod == 2) f = emit_binop(c, SpvOpFMul, c->t_f32, f, const_f32_bits(c, 0x40800000u));
    else if (omod == 3) f = emit_binop(c, SpvOpFMul, c->t_f32, f, const_f32_bits(c, 0x3f000000u));
    return clamp ? emit_f32_clamp01(c, f) : f;
}

static void note_gap(struct spv_ctx *c, enum xs_spirv_gap_kind kind, UINT32 enc, UINT32 op)
{
    UINT32 i;
    for (i = 0; i < c->gap_count; ++i)
    {
        struct xs_spirv_gap *g = &c->gaps[i];
        if (g->kind == kind && g->enc == enc && g->op == op)
        {
            g->count++;
            return;
        }
    }
    if (c->gap_count < ARRAY_SIZE(c->gaps))
    {
        struct xs_spirv_gap *g = &c->gaps[c->gap_count++];
        g->kind = (UINT8)kind;
        g->enc = (UINT8)enc;
        g->op = (UINT16)op;
        g->first_pc = c->cur_pc;
        g->count = 1;
    }
}

static bool note_zero_fallback(struct spv_ctx *c, UINT32 op)
{
    note_gap(c, XS_GAP_UNHANDLED, XS_GAP_ENC_TRANSLATOR, op);
    return true;
}

static void note_unhandled_op(struct spv_ctx *c, UINT32 enc, UINT32 op)
{
    note_gap(c, XS_GAP_UNHANDLED, enc, op);
}

static UINT32 ensure_v2f16_type(struct spv_ctx *c)
{
    if (!c->t_v2f16)
    {
        c->t_f16 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeFloat, 3);
        spv_put(&c->sec_types, c->t_f16);
        spv_put(&c->sec_types, 16);
        c->t_v2f16 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeVector, 4);
        spv_put(&c->sec_types, c->t_v2f16);
        spv_put(&c->sec_types, c->t_f16);
        spv_put(&c->sec_types, 2);
    }
    return c->t_v2f16;
}

static UINT32 f16_inline_constant(struct spv_ctx *c, UINT16 op)
{
    static const UINT32 bits[] =
    {
        0x3f000000u, 0xbf000000u, 0x3f800000u, 0xbf800000u,
        0x40000000u, 0xc0000000u, 0x40800000u, 0xc0800000u, 0x3e22f983u
    };

    if (op == 128) return const_f32_bits(c, 0);
    if (op >= 240u && op - 240u < ARRAY_SIZE(bits)) return const_f32_bits(c, bits[op - 240u]);
    return 0;
}

static UINT32 unpack_f16_half(struct spv_ctx *c, UINT32 raw, bool hi, bool native)
{
    if (c->packed_float16)
    {
        UINT32 pair = emit_bitcast(c, ensure_v2f16_type(c), raw);
        UINT32 half = emit_extract(c, c->t_f16, pair, hi);

        return native ? half : emit_unop(c, SpvOpFConvert, c->t_f32, half);
    }
    return emit_extract(c, c->t_f32, emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, raw), hi);
}

static UINT32 apply_f16_src_modifiers(struct spv_ctx *c, UINT32 type, UINT32 f, bool abs_f, bool neg_f)
{
    if (abs_f) f = emit_glsl1(c, GLSLstd450FAbs, type, f);
    if (neg_f) f = emit_unop(c, SpvOpFNegate, type, f);
    return f;
}

/* Read an inline-constant-aware GFX10 16-bit float half as f32. */
static UINT32 rd_op_f16(struct spv_ctx *c, UINT16 op, UINT32 lit, bool hi, bool abs_f, bool neg_f)
{
    UINT32 f = f16_inline_constant(c, op);

    if (!f) f = unpack_f16_half(c, rd_op_u32(c, op, lit), hi, false);
    return apply_f16_src_modifiers(c, c->t_f32, f, abs_f, neg_f);
}

static UINT32 emit_float_pair(struct spv_ctx *c, UINT32 type, UINT32 lo, UINT32 hi)
{
    UINT32 v2 = alloc_id(c);
    spv_op(&c->sec_body, SpvOpCompositeConstruct, 5);
    spv_put(&c->sec_body, type);
    spv_put(&c->sec_body, v2);
    spv_put(&c->sec_body, lo);
    spv_put(&c->sec_body, hi);
    return v2;
}

/* Pack two f32 values into a single u32 holding packed FP16x2 via PackHalf2x16 */
static UINT32 pack_f16x2(struct spv_ctx *c, UINT32 flo, UINT32 fhi)
{
    return emit_glsl1(c, GLSLstd450PackHalf2x16, c->t_u32, emit_float_pair(c, c->t_v2f32, flo, fhi));
}

static UINT32 rd_op_f16x2(struct spv_ctx *c, const struct xs_gfx10_inst *in, UINT16 op, UINT32 bit, UINT32 type)
{
    UINT32 lo = !!(in->op_sel & bit), hi = !!(in->op_sel_hi & bit);
    bool neg_lo = !!(in->neg_mask & bit), neg_hi = !!(in->abs_mask & bit);
    UINT32 f = f16_inline_constant(c, op), pair, other, result;

    if (f)
    {
        pair = emit_float_pair(c, c->t_v2f32, f, f);
        if (type != c->t_v2f32) pair = emit_unop(c, SpvOpFConvert, type, pair);
        lo = 0;
        hi = 1;
    }
    else
    {
        UINT32 raw = rd_op_u32(c, op, in->literal);

        if (c->packed_float16)
        {
            pair = emit_bitcast(c, ensure_v2f16_type(c), raw);
            if (type == c->t_v2f32) pair = emit_unop(c, SpvOpFConvert, type, pair);
        }
        else
            pair = emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, raw);
    }

    other = pair;
    if (neg_lo || neg_hi)
        other = emit_unop(c, SpvOpFNegate, type, pair);
    if (!lo && hi && neg_lo == neg_hi)
        return other;

    result = alloc_id(c);
    spv_op(&c->sec_body, SpvOpVectorShuffle, 7);
    spv_put(&c->sec_body, type);
    spv_put(&c->sec_body, result);
    spv_put(&c->sec_body, pair);
    spv_put(&c->sec_body, other);
    spv_put(&c->sec_body, lo + 2 * neg_lo);
    spv_put(&c->sec_body, hi + 2 * neg_hi);
    return result;
}

/* Round the new half only. The other half can hold arbitrary bits. */
static void wr_v_f16_half(struct spv_ctx *c, UINT32 dst_v, UINT32 fval, bool dst_hi)
{
    UINT32 old = rd_v_u32(c, dst_v);
    UINT32 pk = pack_f16x2(c, fval, const_f32_bits(c, 0));
    UINT32 h16 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, pk, const_u32(c, 0xffffu));
    UINT32 res;

    if (dst_hi)
        res = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, old, const_u32(c, 0xffffu)),
                emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, h16, const_u32(c, 16)));
    else
        res = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, old, const_u32(c, 0xffff0000u)), h16);
    wr_v_u32(c, dst_v, res);
}

static UINT32 emit_binary_f16(struct spv_ctx *c, UINT16 op, UINT32 type, UINT32 a, UINT32 b)
{
    if (op == 0x32u) return emit_binop(c, SpvOpFAdd, type, a, b);
    if (op == 0x33u) return emit_binop(c, SpvOpFSub, type, a, b);
    if (op == 0x34u) return emit_binop(c, SpvOpFSub, type, b, a);
    return emit_binop(c, SpvOpFMul, type, a, b);
}

/* Write a scalar u16/i16 (low 16 bits of val_u32) into low or high 16-bit half of VGPR dst_v, preserving the other half */
static void wr_v_u16_half(struct spv_ctx *c, UINT32 dst_v, UINT32 val_u32, bool dst_hi)
{
    UINT32 old = rd_v_u32(c, dst_v);
    UINT32 h16 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, val_u32, const_u32(c, 0xffffu));
    UINT32 res;
    if (dst_hi)
        res = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, old, const_u32(c, 0xffffu)),
                emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, h16, const_u32(c, 16)));
    else
        res = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, old, const_u32(c, 0xffff0000u)),
                h16);
    wr_v_u32(c, dst_v, res);
}

/* Read an unsigned or signed 16-bit half from operand op */
/* Sign-extend the byte at `shift` to 32 bits. The product of two such values
 * fits in the low 32 bits, which is what v_dot4_i32_i8 adds. */
static UINT32 sext_i8(struct spv_ctx *c, UINT32 word, UINT32 shift)
{
    UINT32 field = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
            emit_binop(c, SpvOpShiftRightLogical, c->t_u32, word, shift), const_u32(c, 0xffu));
    UINT32 neg = emit_binop(c, SpvOpINotEqual, c->t_bool,
            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, field, const_u32(c, 0x80u)), const_u32(c, 0));

    return emit_triop(c, SpvOpSelect, c->t_u32, neg,
            emit_binop(c, SpvOpBitwiseOr, c->t_u32, field, const_u32(c, 0xffffff00u)), field);
}

static UINT32 rd_op_u16(struct spv_ctx *c, UINT16 op, UINT32 lit, bool hi, bool sext)
{
    UINT32 raw = rd_op_u32(c, op, lit);
    UINT32 sh = hi ? emit_binop(c, SpvOpShiftRightLogical, c->t_u32, raw, const_u32(c, 16)) : raw;
    if (sext)
    {
        UINT32 s = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, emit_bitcast(c, c->t_i32, sh),
                const_u32(c, 0), const_u32(c, 16));
        return emit_bitcast(c, c->t_u32, s);
    }
    return emit_binop(c, SpvOpBitwiseAnd, c->t_u32, sh, const_u32(c, 0xffffu));
}

/* Apply SDWA source byte/word selection + optional sign extension to a u32 operand */
static UINT32 apply_sdwa_src(struct spv_ctx *c, UINT32 raw, UINT8 sel, bool sext)
{
    UINT32 off, wid;
    if (sel == 6u) return raw; /* DWORD */
    if (sel < 4u) { off = sel * 8u; wid = 8u; }
    else          { off = (sel - 4u) * 16u; wid = 16u; }
    if (sext)
        return emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                emit_bitcast(c, c->t_i32, raw), const_u32(c, off), const_u32(c, wid)));
    return emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, raw, const_u32(c, off), const_u32(c, wid));
}

/* Apply SDWA destination byte/word insertion (PAD/SEXT/PRESERVE) and write to VGPR dst_v */
static void wr_v_sdwa(struct spv_ctx *c, UINT32 dst_v, UINT32 val, UINT8 dst_sel, UINT8 dst_unused)
{
    UINT32 off, wid, mask, shifted, res;
    if (dst_sel == 6u) { wr_v_u32(c, dst_v, val); return; }
    if (dst_sel < 4u) { off = dst_sel * 8u; wid = 8u; mask = 0xffu; }
    else              { off = (dst_sel - 4u) * 16u; wid = 16u; mask = 0xffffu; }
    shifted = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, val, const_u32(c, mask)),
            const_u32(c, off));
    if (dst_unused == 2u) /* PRESERVE */
    {
        UINT32 keep = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_v_u32(c, dst_v), const_u32(c, ~(mask << off)));
        res = emit_binop(c, SpvOpBitwiseOr, c->t_u32, keep, shifted);
    }
    else if (dst_unused == 1u) /* SEXT */
    {
        res = emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                emit_bitcast(c, c->t_i32, val), const_u32(c, 0), const_u32(c, wid)));
        if (off) res = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, res, const_u32(c, off));
    }
    else /* PAD (zeros) */
    {
        res = shifted;
    }
    wr_v_u32(c, dst_v, res);
}

static void ensure_img_2d_types(struct spv_ctx *c);

/* Ensure lazy SPIR-V SRV image types for GFX10 MIMG dim (0=1D,1=2D,2=3D,3=Cube,4=1DArr,5=2DArr,6=2DMS,7=2DMSArr) */
static void ensure_img_dim_srv(struct spv_ctx *c, UINT8 dim)
{
    static const UINT32 spv_dims[8] = {
        SpvDim1D, SpvDim2D, SpvDim3D, SpvDimCube,
        SpvDim1D, SpvDim2D, SpvDim2D, SpvDim2D
    };
    static const UINT32 spv_arr[8]  = { 0, 0, 0, 0, 1, 1, 0, 1 };
    static const UINT32 spv_ms[8]   = { 0, 0, 0, 0, 0, 0, 1, 1 };
    UINT8 d = dim & 7u;

    ensure_img_2d_types(c);
    if (d == 1u)
    {
        c->t_img_dim_srv[1] = c->t_img_2d_srv;
        c->t_ptr_uc_img_dim_srv[1] = c->t_ptr_uc_img_2d_srv;
        c->t_sampled_img_dim[1] = c->t_sampled_img_2d;
        return;
    }
    if (c->t_img_dim_srv[d]) return;

    if (d == 0u || d == 4u) c->used_sampled_1d = true;

    c->t_img_dim_srv[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_dim_srv[d]);
    spv_put(&c->sec_types, c->t_f32);
    spv_put(&c->sec_types, spv_dims[d]);
    spv_put(&c->sec_types, 2); /* Depth=2 (unknown: valid for both normal & Dref sampling!) */
    spv_put(&c->sec_types, spv_arr[d]);
    spv_put(&c->sec_types, spv_ms[d]);
    spv_put(&c->sec_types, 1);
    spv_put(&c->sec_types, SpvImageFormatUnknown);

    c->t_ptr_uc_img_dim_srv[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_dim_srv[d]);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_dim_srv[d]);

    c->t_sampled_img_dim[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeSampledImage, 3);
    spv_put(&c->sec_types, c->t_sampled_img_dim[d]);
    spv_put(&c->sec_types, c->t_img_dim_srv[d]);
}

/* Ensure lazy SPIR-V UAV storage image types for GFX10 MIMG dim */
static void ensure_img_dim_uav(struct spv_ctx *c, UINT8 dim)
{
    static const UINT32 spv_dims[8] = {
        SpvDim1D, SpvDim2D, SpvDim3D, SpvDim2D, /* Cube UAV -> 2DArray */
        SpvDim1D, SpvDim2D, SpvDim2D, SpvDim2D
    };
    static const UINT32 spv_arr[8]  = { 0, 0, 0, 1, 1, 1, 0, 1 };
    static const UINT32 spv_ms[8]   = { 0, 0, 0, 0, 0, 0, 1, 1 };
    UINT8 d = dim & 7u;

    ensure_img_2d_types(c);
    if (d == 1u)
    {
        c->t_img_dim_uav[1] = c->t_img_2d_uav;
        c->t_ptr_uc_img_dim_uav[1] = c->t_ptr_uc_img_2d_uav;
        return;
    }
    if (c->t_img_dim_uav[d]) return;

    if (d == 0u || d == 4u) c->used_image_1d = true;
    if (d == 6u || d == 7u) c->used_storage_ms = true;

    c->t_img_dim_uav[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_dim_uav[d]);
    spv_put(&c->sec_types, c->t_f32);
    spv_put(&c->sec_types, spv_dims[d]);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, spv_arr[d]);
    spv_put(&c->sec_types, spv_ms[d]);
    spv_put(&c->sec_types, 2);
    spv_put(&c->sec_types, SpvImageFormatUnknown);

    c->t_ptr_uc_img_dim_uav[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_dim_uav[d]);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_dim_uav[d]);
}

/* Ensure lazy SPIR-V formatless u32 UAV storage image types for integer/packed image_store */
static void ensure_img_dim_uav_u32_unk(struct spv_ctx *c, UINT8 dim)
{
    static const UINT32 spv_dims[8] = {
        SpvDim1D, SpvDim2D, SpvDim3D, SpvDim2D, /* Cube UAV -> 2DArray */
        SpvDim1D, SpvDim2D, SpvDim2D, SpvDim2D
    };
    static const UINT32 spv_arr[8]  = { 0, 0, 0, 1, 1, 1, 0, 1 };
    static const UINT32 spv_ms[8]   = { 0, 0, 0, 0, 0, 0, 1, 1 };
    UINT8 d = dim & 7u;

    if (c->t_img_dim_uav_u32_unk[d]) return;

    if (d == 0u || d == 4u) c->used_image_1d = true;
    if (d == 6u || d == 7u) c->used_storage_ms = true;

    c->t_img_dim_uav_u32_unk[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_dim_uav_u32_unk[d]);
    spv_put(&c->sec_types, c->t_u32);
    spv_put(&c->sec_types, spv_dims[d]);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, spv_arr[d]);
    spv_put(&c->sec_types, spv_ms[d]);
    spv_put(&c->sec_types, 2);
    spv_put(&c->sec_types, SpvImageFormatUnknown);

    c->t_ptr_uc_img_dim_uav_u32_unk[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_dim_uav_u32_unk[d]);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_dim_uav_u32_unk[d]);
}

/* Ensure lazy SPIR-V integer SRV image types (u32 / i32) for typed MIMG fetch/gather */
static void ensure_img_dim_srv_u32(struct spv_ctx *c, UINT8 dim)
{
    static const UINT32 spv_dims[8] = {
        SpvDim1D, SpvDim2D, SpvDim3D, SpvDimCube,
        SpvDim1D, SpvDim2D, SpvDim2D, SpvDim2D
    };
    static const UINT32 spv_arr[8]  = { 0, 0, 0, 0, 1, 1, 0, 1 };
    static const UINT32 spv_ms[8]   = { 0, 0, 0, 0, 0, 0, 1, 1 };
    UINT8 d = dim & 7u;

    if (c->t_img_dim_srv_u32[d]) return;
    if (d == 0u || d == 4u) c->used_sampled_1d = true;

    c->t_img_dim_srv_u32[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_dim_srv_u32[d]);
    spv_put(&c->sec_types, c->t_u32);
    spv_put(&c->sec_types, spv_dims[d]);
    spv_put(&c->sec_types, 0); /* Depth=0 required for integer Sampled Type */
    spv_put(&c->sec_types, spv_arr[d]);
    spv_put(&c->sec_types, spv_ms[d]);
    spv_put(&c->sec_types, 1);
    spv_put(&c->sec_types, SpvImageFormatUnknown);

    c->t_ptr_uc_img_dim_srv_u32[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_dim_srv_u32[d]);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_dim_srv_u32[d]);

    c->t_sampled_img_dim_u32[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeSampledImage, 3);
    spv_put(&c->sec_types, c->t_sampled_img_dim_u32[d]);
    spv_put(&c->sec_types, c->t_img_dim_srv_u32[d]);
}

static void ensure_img_dim_srv_i32(struct spv_ctx *c, UINT8 dim)
{
    static const UINT32 spv_dims[8] = {
        SpvDim1D, SpvDim2D, SpvDim3D, SpvDimCube,
        SpvDim1D, SpvDim2D, SpvDim2D, SpvDim2D
    };
    static const UINT32 spv_arr[8]  = { 0, 0, 0, 0, 1, 1, 0, 1 };
    static const UINT32 spv_ms[8]   = { 0, 0, 0, 0, 0, 0, 1, 1 };
    UINT8 d = dim & 7u;

    if (c->t_img_dim_srv_i32[d]) return;
    if (d == 0u || d == 4u) c->used_sampled_1d = true;

    c->t_img_dim_srv_i32[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_dim_srv_i32[d]);
    spv_put(&c->sec_types, c->t_i32);
    spv_put(&c->sec_types, spv_dims[d]);
    spv_put(&c->sec_types, 0); /* Depth=0 required for integer Sampled Type */
    spv_put(&c->sec_types, spv_arr[d]);
    spv_put(&c->sec_types, spv_ms[d]);
    spv_put(&c->sec_types, 1);
    spv_put(&c->sec_types, SpvImageFormatUnknown);

    c->t_ptr_uc_img_dim_srv_i32[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_dim_srv_i32[d]);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_dim_srv_i32[d]);

    c->t_sampled_img_dim_i32[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeSampledImage, 3);
    spv_put(&c->sec_types, c->t_sampled_img_dim_i32[d]);
    spv_put(&c->sec_types, c->t_img_dim_srv_i32[d]);
}

/* Ensure lazy SPIR-V formatless i32 UAV storage image types for signed integer image_load/store */
static void ensure_img_dim_uav_i32_unk(struct spv_ctx *c, UINT8 dim)
{
    static const UINT32 spv_dims[8] = {
        SpvDim1D, SpvDim2D, SpvDim3D, SpvDim2D, /* Cube UAV -> 2DArray */
        SpvDim1D, SpvDim2D, SpvDim2D, SpvDim2D
    };
    static const UINT32 spv_arr[8]  = { 0, 0, 0, 1, 1, 1, 0, 1 };
    static const UINT32 spv_ms[8]   = { 0, 0, 0, 0, 0, 0, 1, 1 };
    UINT8 d = dim & 7u;

    if (c->t_img_dim_uav_i32_unk[d]) return;

    if (d == 0u || d == 4u) c->used_image_1d = true;
    if (d == 6u || d == 7u) c->used_storage_ms = true;

    c->t_img_dim_uav_i32_unk[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_dim_uav_i32_unk[d]);
    spv_put(&c->sec_types, c->t_i32);
    spv_put(&c->sec_types, spv_dims[d]);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, spv_arr[d]);
    spv_put(&c->sec_types, spv_ms[d]);
    spv_put(&c->sec_types, 2);
    spv_put(&c->sec_types, SpvImageFormatUnknown);

    c->t_ptr_uc_img_dim_uav_i32_unk[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_dim_uav_i32_unk[d]);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_dim_uav_i32_unk[d]);
}

/* Ensure lazy SPIR-V R32ui UAV storage image types for GFX10 MIMG image_atomic_* */
static void ensure_img_dim_uav_u32(struct spv_ctx *c, UINT8 dim)
{
    static const UINT32 spv_dims[8] = {
        SpvDim1D, SpvDim2D, SpvDim3D, SpvDim2D, /* Cube UAV -> 2DArray */
        SpvDim1D, SpvDim2D, SpvDim2D, SpvDim2D
    };
    static const UINT32 spv_arr[8]  = { 0, 0, 0, 1, 1, 1, 0, 1 };
    static const UINT32 spv_ms[8]   = { 0, 0, 0, 0, 0, 0, 1, 1 };
    UINT8 d = dim & 7u;

    if (c->t_img_dim_uav_u32[d]) return;

    if (d == 0u || d == 4u) c->used_image_1d = true;
    if (d == 6u || d == 7u) c->used_storage_ms = true;

    c->t_img_dim_uav_u32[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_dim_uav_u32[d]);
    spv_put(&c->sec_types, c->t_u32);
    spv_put(&c->sec_types, spv_dims[d]);
    spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, spv_arr[d]);
    spv_put(&c->sec_types, spv_ms[d]);
    spv_put(&c->sec_types, 2);
    spv_put(&c->sec_types, SpvImageFormatR32ui);

    c->t_ptr_uc_img_dim_uav_u32[d] = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_dim_uav_u32[d]);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_dim_uav_u32[d]);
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

static void ensure_img_buf_srv_f32_type(struct spv_ctx *c)
{
    if (c->t_img_buf_srv_f32) return;
    c->used_image_buffer = true;
    c->t_img_buf_srv_f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_buf_srv_f32);
    spv_put(&c->sec_types, c->t_f32);
    spv_put(&c->sec_types, SpvDimBuffer);
    spv_put(&c->sec_types, 0); spv_put(&c->sec_types, 0); spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 1); /* Sampled=1 (UniformTexelBuffer) */
    spv_put(&c->sec_types, SpvImageFormatUnknown);
    c->t_ptr_uc_img_buf_srv_f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_buf_srv_f32);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_buf_srv_f32);
}

static void ensure_img_buf_srv_i32_type(struct spv_ctx *c)
{
    if (c->t_img_buf_srv_i32) return;
    c->used_image_buffer = true;
    c->t_img_buf_srv_i32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_buf_srv_i32);
    spv_put(&c->sec_types, c->t_i32);
    spv_put(&c->sec_types, SpvDimBuffer);
    spv_put(&c->sec_types, 0); spv_put(&c->sec_types, 0); spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 1); /* Sampled=1 (UniformTexelBuffer) */
    spv_put(&c->sec_types, SpvImageFormatUnknown);
    c->t_ptr_uc_img_buf_srv_i32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_buf_srv_i32);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_buf_srv_i32);
}

static void ensure_img_buf_uav_f32_type(struct spv_ctx *c)
{
    if (c->t_img_buf_uav_f32) return;
    c->used_image_buffer = true;
    c->t_img_buf_uav_f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_buf_uav_f32);
    spv_put(&c->sec_types, c->t_f32);
    spv_put(&c->sec_types, SpvDimBuffer);
    spv_put(&c->sec_types, 0); spv_put(&c->sec_types, 0); spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 2); /* Sampled=2 (StorageTexelBuffer) */
    spv_put(&c->sec_types, SpvImageFormatUnknown);
    c->t_ptr_uc_img_buf_uav_f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_buf_uav_f32);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_buf_uav_f32);
}

static void ensure_img_buf_uav_u32_type(struct spv_ctx *c)
{
    if (c->t_img_buf_uav_u32) return;
    c->used_image_buffer = true;
    c->t_img_buf_uav_u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_buf_uav_u32);
    spv_put(&c->sec_types, c->t_u32);
    spv_put(&c->sec_types, SpvDimBuffer);
    spv_put(&c->sec_types, 0); spv_put(&c->sec_types, 0); spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 2); /* Sampled=2 (StorageTexelBuffer) */
    spv_put(&c->sec_types, SpvImageFormatUnknown);
    c->t_ptr_uc_img_buf_uav_u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_buf_uav_u32);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_buf_uav_u32);
}

static void ensure_img_buf_uav_i32_type(struct spv_ctx *c)
{
    if (c->t_img_buf_uav_i32) return;
    c->used_image_buffer = true;
    c->t_img_buf_uav_i32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_buf_uav_i32);
    spv_put(&c->sec_types, c->t_i32);
    spv_put(&c->sec_types, SpvDimBuffer);
    spv_put(&c->sec_types, 0); spv_put(&c->sec_types, 0); spv_put(&c->sec_types, 0);
    spv_put(&c->sec_types, 2); /* Sampled=2 (StorageTexelBuffer) */
    spv_put(&c->sec_types, SpvImageFormatUnknown);
    c->t_ptr_uc_img_buf_uav_i32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_uc_img_buf_uav_i32);
    spv_put(&c->sec_types, SpvStorageClassUniformConstant);
    spv_put(&c->sec_types, c->t_img_buf_uav_i32);
}

static void ensure_img_2d_types(struct spv_ctx *c)
{
    if (c->t_img_2d_srv) return;
    c->t_img_2d_srv = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeImage, 9);
    spv_put(&c->sec_types, c->t_img_2d_srv);
    spv_put(&c->sec_types, c->t_f32);
    spv_put(&c->sec_types, SpvDim2D);
    spv_put(&c->sec_types, 2); /* Depth=2 (unknown: valid for normal & Dref sampling!) */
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
    spv_put(&c->sec_types, SpvImageFormatUnknown);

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

    c->t_ptr_unif_v4u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_unif_v4u32);
    spv_put(&c->sec_types, SpvStorageClassUniform);
    spv_put(&c->sec_types, c->t_v4u32);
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
    if (binding >= 64) binding = 0;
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

D3D12_TEXTURE_ADDRESS_MODE xs_gfx10_sampler_address_mode(UINT32 clamp_bits)
{
    switch (clamp_bits & 7u)
    {
    case 0u: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    case 1u: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    case 2u: case 4u: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    case 6u: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    default: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    }
}

static UINT32 resolve_static_sampler_binding(const struct spv_ctx *c, const struct sgpr_prov *sp,
        UINT32 ssamp, bool is_cmp_op)
{
    UINT32 sbind = 0u, i;
    if (sp && sp->kind == PROV_STATIC_SAMPLER)
        sbind = sp->binding;
    else if (c->rs && c->rs->num_static_samplers > 0
            && ssamp + 3u < MAX_SGPRS && c->s_const_valid[ssamp] && c->s_const_valid[ssamp + 2u])
    {
        /* Inline GFX10 S# constructed via s_mov/s_movk/s_brev: decode hardware sampler bits
         * and match against the root signature's static sampler table. */
        UINT32 w0 = c->s_rsrc1_bits[ssamp];
        UINT32 w2 = c->s_rsrc1_bits[ssamp + 2u];
        UINT32 w3 = c->s_const_valid[ssamp + 3u] ? c->s_rsrc1_bits[ssamp + 3u] : 0u;
        UINT32 au = xs_gfx10_sampler_address_mode(w0);
        UINT32 av = xs_gfx10_sampler_address_mode(w0 >> 3);
        UINT32 aw = xs_gfx10_sampler_address_mode(w0 >> 6);
        UINT32 cmp_bits = (w0 >> 12) & 7u;
        bool want_cmp = is_cmp_op || (cmp_bits != 0u);
        UINT32 want_cmp_fn = cmp_bits + 1u;
        UINT32 mag_bits = (w2 >> 20) & 3u;
        UINT32 min_bits = (w2 >> 22) & 3u;
        UINT32 mip_bits = (w2 >> 26) & 3u;
        bool want_min_lin = (min_bits != 0u);
        bool want_mag_lin = (mag_bits != 0u);
        bool want_mip_lin = (mip_bits == 2u);
        bool want_aniso = (min_bits >= 2u || mag_bits >= 2u);
        UINT32 want_border = (w3 >> 30) & 3u;
        UINT32 ns = c->rs->num_static_samplers;
        int best_score = -1;
        UINT32 best_idx = 0u;
        if (ns > ARRAY_SIZE(c->rs->static_samplers)) ns = ARRAY_SIZE(c->rs->static_samplers);
        for (i = 0; i < ns; ++i)
        {
            const struct xs_static_sampler_info *ss = &c->rs->static_samplers[i];
            bool s_cmp = !!(ss->filter & 0x80u);
            bool s_aniso = !!(ss->filter & 0x40u);
            bool s_min_lin = !!(ss->filter & 0x10u);
            bool s_mag_lin = !!(ss->filter & 0x04u);
            bool s_mip_lin = !!(ss->filter & 0x01u);
            int score = 0;
            if (ss->addr_u == au) score += 20;
            if (ss->addr_v == av) score += 20;
            if (ss->addr_w == aw) score += 10;
            if (s_min_lin == want_min_lin) score += 16;
            if (s_mag_lin == want_mag_lin) score += 16;
            if (s_mip_lin == want_mip_lin) score += 8;
            if (s_aniso == want_aniso) score += 6;
            if (s_cmp == want_cmp) score += 24;
            if (want_cmp && ss->cmp_func == want_cmp_fn) score += 12;
            if (au == D3D12_TEXTURE_ADDRESS_MODE_BORDER || av == D3D12_TEXTURE_ADDRESS_MODE_BORDER)
            {
                if (ss->border_color == want_border) score += 14;
            }
            if (c->prog)
            {
                UINT32 ui;
                for (ui = 0; ui < c->prog->used_res_count; ++ui)
                {
                    const struct xs_fssm_used_res *u = &c->prog->used_res[ui];
                    if (u->res_type == XS_RES_SAMPLER && u->root_type == XS_ROOT_IMMEDIATE_SAMPLER && u->root_slot == i)
                    {
                        score += 2;
                        break;
                    }
                }
            }
            if (score > best_score)
            {
                best_score = score;
                best_idx = i;
            }
        }
        sbind = best_idx;
    }
    else if (c->prog)
    {
        for (i = 0; i < c->prog->used_res_count; ++i)
        {
            const struct xs_fssm_used_res *u = &c->prog->used_res[i];
            if (u->res_type == XS_RES_SAMPLER && u->root_type == XS_ROOT_IMMEDIATE_SAMPLER)
            {
                sbind = u->root_slot;
                break;
            }
        }
    }
    if (c->rs && c->rs->num_static_samplers && sbind >= c->rs->num_static_samplers)
        sbind = 0u;
    return sbind;
}

/* Literal GFX10 S# combinations, all with word 1 = 0x00c00000 (LOD 0 to 12). */
const struct xs_inline_sampler xs_inline_samplers[] =
{
    {0x0000u, 0x18500000u, 0},
    {0x0092u, 0x14500000u, 0},
    {0x0092u, 0x14000000u, 0},
    {0x01b6u, 0x14000000u, 0},
    {0x3092u, 0x18500000u, 0},
    {0x0092u, 0x18500000u, 0},
    {0x0000u, 0x14000000u, 0},
    {0x01b6u, 0x18500000u, 0},
    {0x0000u, 0x14500000u, 0},
    {0x30b6u, 0x18500000u, 0x80000000u},
    {0x00b6u, 0x18500000u, 0x80000000u},
    {0x0180u, 0x14500000u, 0},
    {0x0400u, 0x18f00000u, 0},
    {0x01b6u, 0x14500000u, 0},
    {0x0000u, 0x18503f80u, 0},
    {0x0692u, 0x18f00000u, 0},
    {0x0492u, 0x18f00000u, 0},
    {0x0032u, 0x18500000u, 0},
    {0x0036u, 0x14000000u, 0},
};
C_ASSERT(ARRAY_SIZE(xs_inline_samplers) == WINE_D3D12_SCARLETT_INLINE_SAMPLER_COUNT);

static const struct xs_inline_sampler *find_literal_sampler(const struct spv_ctx *c, UINT32 sgpr, bool compare)
{
    UINT32 i, word0, word2, word3;

    if (sgpr + 3u >= MAX_SGPRS) return NULL;
    for (i = 0; i < 4; ++i)
        if (!c->s_const_valid[sgpr + i]) return NULL;
    if (c->s_rsrc1_bits[sgpr + 1u] != 0x00c00000u) return NULL;
    word0 = c->s_rsrc1_bits[sgpr];
    word2 = c->s_rsrc1_bits[sgpr + 2u];
    word3 = c->s_rsrc1_bits[sgpr + 3u];
    if (!!((word0 >> 12) & 7u) != compare) return NULL;
    for (i = 0; i < ARRAY_SIZE(xs_inline_samplers); ++i)
        if (xs_inline_samplers[i].word0 == word0 && xs_inline_samplers[i].word2 == word2
                && xs_inline_samplers[i].word3 == word3)
            return &xs_inline_samplers[i];
    return NULL;
}

static UINT32 ensure_heap_array(struct spv_ctx *c, UINT32 *var_slot, UINT32 elem_t, UINT32 set);

static UINT32 emit_image_sampler(struct spv_ctx *c, const struct sgpr_prov *sp, UINT32 sgpr,
        bool compare, bool *non_uniform)
{
    UINT32 slot, index, array, pointer, sampler;

    if (sp && sp->kind == PROV_HEAP_SAMPLER)
    {
        bool has_dyn = sp->dyn_idx_var != 0;
        array = ensure_heap_array(c, &c->var_heap_sampler, c->t_sampler, c->sampler_heap_set);
        pointer = alloc_id(c);
        *non_uniform = has_dyn && !cur_ssamp_uniform(c);
        index = has_dyn ? emit_load(c, c->t_u32, sp->dyn_idx_var) : const_u32(c, sp->static_offset_descs);
        index = emit_glsl2(c, GLSLstd450UMin, c->t_u32, index,
                const_u32(c, WINE_D3D12_SCARLETT_INLINE_SAMPLER_BASE - 1u));
    }
    else
    {
        const struct xs_inline_sampler *literal = NULL;

        if (c->rs && c->rs->has_inline_sampler_slots && (!sp || sp->kind != PROV_STATIC_SAMPLER))
            literal = find_literal_sampler(c, sgpr, compare);
        slot = literal ? WINE_D3D12_SCARLETT_INLINE_SAMPLER_BASE + (UINT32)(literal - xs_inline_samplers) : 0u;
        if (!slot && c->rs && c->rs->num_static_samplers)
            return emit_load(c, c->t_sampler, ensure_static_sampler(c, resolve_static_sampler_binding(c, sp, sgpr, compare)));
        array = ensure_heap_array(c, &c->var_heap_sampler, c->t_sampler, c->sampler_heap_set);
        pointer = alloc_id(c);
        index = const_u32(c, slot);
    }

    if (*non_uniform) add_decor(c, index, SpvDecorationNonUniform);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_uc_sampler); spv_put(&c->sec_body, pointer);
    spv_put(&c->sec_body, array); spv_put(&c->sec_body, index);
    if (*non_uniform) add_decor(c, pointer, SpvDecorationNonUniform);
    sampler = emit_load(c, c->t_sampler, pointer);
    if (*non_uniform) add_decor(c, sampler, SpvDecorationNonUniform);
    return sampler;
}

static bool is_desc_table_sampler(const struct spv_ctx *c, UINT32 root_slot)
{
    UINT32 i;
    /* 1. D3D12 Root Signature is authoritative: a descriptor table cannot mix samplers and CBV/SRV/UAVs */
    if (c->rs && root_slot < c->rs->num_params)
    {
        const struct xs_root_param *rp = &c->rs->params[root_slot];
        if (rp->type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && rp->num_ranges > 0)
            return rp->ranges[0].range_type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    }
    /* 2. Fallback to FSSM used_res metadata strictly matching XS_ROOT_TABLE entries */
    if (c->prog)
    {
        bool saw_table = false, saw_non_sampler = false;
        for (i = 0; i < c->prog->used_res_count; ++i)
        {
            const struct xs_fssm_used_res *u = &c->prog->used_res[i];
            if (u->root_type == XS_ROOT_TABLE && u->root_slot == root_slot)
            {
                saw_table = true;
                if (u->res_type != XS_RES_SAMPLER)
                    saw_non_sampler = true;
            }
        }
        if (saw_table)
            return !saw_non_sampler;
    }
    return false;
}

static enum prov_kind resolve_table_desc_kind_impl(const struct spv_ctx *c, UINT32 root_slot, UINT32 desc_off_descs,
        bool is_smem_4dw);
static enum prov_kind resolve_table_desc_kind(const struct spv_ctx *c, UINT32 root_slot, UINT32 desc_off_descs,
        bool is_smem_4dw)
{
    enum prov_kind k = resolve_table_desc_kind_impl(c, root_slot, desc_off_descs, is_smem_4dw);
    struct spv_ctx *mc = (struct spv_ctx *)c;
    UINT32 v = (root_slot << 24) | ((desc_off_descs & 0xfffffu) << 4) | ((UINT32)k & 0xfu), i;
    for (i = 0; i < mc->table_acc_count; ++i) if (mc->table_acc[i] == v) return k;
    if (mc->table_acc_count < ARRAY_SIZE(mc->table_acc)) mc->table_acc[mc->table_acc_count++] = v;
    return k;
}

static enum prov_kind resolve_table_desc_kind_impl(const struct spv_ctx *c, UINT32 root_slot, UINT32 desc_off_descs,
        bool is_smem_4dw)
{
    UINT32 i;
    bool is_smp = is_desc_table_sampler(c, root_slot);
    if (is_smp)
        return PROV_HEAP_SAMPLER;

    /* 1. Check FSSM used_res metadata strictly for XS_ROOT_TABLE entries (never immediate samplers!) */
    if (c->prog)
    {
        UINT32 off_dw = desc_off_descs * 8u;
        for (i = 0; i < c->prog->used_res_count; ++i)
        {
            const struct xs_fssm_used_res *u = &c->prog->used_res[i];
            if (u->root_type == XS_ROOT_TABLE && u->root_slot == root_slot && u->table_offset_dwords == off_dw)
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
    /* 3. Fallback: if any XS_ROOT_TABLE used_res in this root_slot is CBV and we loaded a 4-dword V# */
    if (c->prog && is_smem_4dw)
    {
        for (i = 0; i < c->prog->used_res_count; ++i)
            if (c->prog->used_res[i].root_type == XS_ROOT_TABLE
                    && c->prog->used_res[i].root_slot == root_slot
                    && c->prog->used_res[i].res_type == XS_RES_CBV)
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

static UINT32 emit_push_constant_u32(struct spv_ctx *c, UINT32 word_idx)
{
    UINT32 ptr, c0, cidx;

    c0 = const_u32(c, 0);
    cidx = const_u32(c, word_idx);
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 6);
    spv_put(&c->sec_body, c->t_ptr_pc_u32); spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, c->var_pc); spv_put(&c->sec_body, c0);
    spv_put(&c->sec_body, cidx);
    return emit_load(c, c->t_u32, ptr);
}

static UINT32 emit_pack_u32_n(struct spv_ctx *c, const UINT32 *vals, UINT32 n);

static UINT32 emit_physical_words_pointer(struct spv_ctx *c, UINT32 address)
{
    if (!c->t_physical_words)
    {
        UINT32 array = alloc_id(c), block = alloc_id(c);

        spv_op(&c->sec_types, SpvOpTypeRuntimeArray, 3);
        spv_put(&c->sec_types, array); spv_put(&c->sec_types, c->t_u32);
        add_decor1(c, array, SpvDecorationArrayStride, 4);
        spv_op(&c->sec_types, SpvOpTypeStruct, 3);
        spv_put(&c->sec_types, block); spv_put(&c->sec_types, array);
        add_decor(c, block, SpvDecorationBlock);
        add_mem_decor1(c, block, 0, SpvDecorationOffset, 0);
        spv_op(&c->sec_decor, SpvOpMemberDecorate, 4);
        spv_put(&c->sec_decor, block); spv_put(&c->sec_decor, 0); spv_put(&c->sec_decor, SpvDecorationNonWritable);

        c->t_physical_words = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, c->t_physical_words);
        spv_put(&c->sec_types, SpvStorageClassPhysicalStorageBuffer); spv_put(&c->sec_types, block);
        c->t_physical_word = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, c->t_physical_word);
        spv_put(&c->sec_types, SpvStorageClassPhysicalStorageBuffer); spv_put(&c->sec_types, c->t_u32);
    }
    return emit_bitcast(c, c->t_physical_words, address);
}

static UINT32 emit_physical_word_load(struct spv_ctx *c, UINT32 words, UINT32 index)
{
    UINT32 ptr = alloc_id(c), value = alloc_id(c);

    spv_op(&c->sec_body, SpvOpAccessChain, 6);
    spv_put(&c->sec_body, c->t_physical_word); spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, words); spv_put(&c->sec_body, const_u32(c, 0)); spv_put(&c->sec_body, index);
    spv_op(&c->sec_body, SpvOpLoad, 6);
    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, value);
    spv_put(&c->sec_body, ptr); spv_put(&c->sec_body, SpvMemoryAccessAlignedMask); spv_put(&c->sec_body, 4);
    return value;
}

static void init_draw_record_address(struct spv_ctx *c)
{
    UINT32 words[2], offset = c->mesh_batch->address_offset / 4;

    ensure_push_constants(c, offset + ARRAY_SIZE(words));
    words[0] = emit_push_constant_u32(c, offset);
    words[1] = emit_push_constant_u32(c, offset + 1);
    c->draw_record_address = emit_pack_u32_n(c, words, ARRAY_SIZE(words));
    c->draw_record_pointer = emit_physical_words_pointer(c, c->draw_record_address);
}

static void init_draw_record_image(struct spv_ctx *c)
{
    UINT32 var;

    ensure_img_buf_srv_type(c);
    var = add_global_var(c, c->t_ptr_uc_img_buf_srv, SpvStorageClassUniformConstant);
    add_decor1(c, var, SpvDecorationDescriptorSet, c->compute_batch_dwords ? 0 : c->mesh_batch->descriptor_set);
    add_decor1(c, var, SpvDecorationBinding, c->compute_batch_dwords ? 0 : 1);
    if (c->prog->stage == XS_STAGE_MS) add_iface(c, var);
    c->draw_record_image = emit_load(c, c->t_img_buf_srv, var);
}

static UINT32 fetch_draw_record_word(struct spv_ctx *c, UINT32 offset)
{
    UINT32 texel = emit_binop(c, SpvOpImageFetch, c->t_v4u32,
            c->draw_record_image, emit_bitcast(c, c->t_i32, offset));

    return emit_extract(c, c->t_u32, texel, 0);
}

static UINT32 fetch_compute_batch_vec(struct spv_ctx *c, UINT32 index)
{
    UINT32 ptr = alloc_id(c);

    spv_op(&c->sec_body, SpvOpAccessChain, 6);
    spv_put(&c->sec_body, c->t_ptr_compute_batch_vec); spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, c->compute_batch_ubo); spv_put(&c->sec_body, const_u32(c, 0));
    spv_put(&c->sec_body, index);
    return emit_load(c, c->t_v4u32, ptr);
}

static UINT32 load_draw_record_word(struct spv_ctx *c, UINT32 word_idx)
{
    struct spv_buf saved;
    UINT32 dwords = c->compute_batch_dwords ? c->compute_batch_dwords : c->mesh_batch->record_dwords;
    UINT32 offset;

    if (word_idx >= dwords)
    {
        c->draw_record_invalid = true;
        return const_u32(c, 0);
    }
    if (c->draw_record_words[word_idx]) return c->draw_record_words[word_idx];

    saved = c->sec_body;
    c->sec_body = c->sec_draw_record;
    if (c->compute_batch_ubo)
    {
        UINT32 first = word_idx & ~3u;
        UINT32 vec, i;

        offset = emit_binop(c, SpvOpIAdd, c->t_u32, c->draw_record_base, const_u32(c, first / 4));
        vec = fetch_compute_batch_vec(c, offset);
        for (i = 0; i < 4; ++i)
            c->draw_record_words[first + i] = emit_extract(c, c->t_u32, vec, i);
    }
    else if (c->mesh_batch && c->mesh_batch->addresses)
    {
        if (!c->draw_record_pointer)
        {
            init_draw_record_address(c);
            c->draw_record_base = emit_binop(c, SpvOpIMul, c->t_u32, c->draw_index, const_u32(c, dwords));
        }
        offset = emit_binop(c, SpvOpIAdd, c->t_u32, c->draw_record_base, const_u32(c, word_idx));
        c->draw_record_words[word_idx] = emit_physical_word_load(c, c->draw_record_pointer, offset);
    }
    else
    {
        if (!c->draw_record_image)
        {
            init_draw_record_image(c);
            c->draw_record_base = emit_binop(c, SpvOpIMul, c->t_u32, c->draw_index, const_u32(c, dwords));
        }
        offset = emit_binop(c, SpvOpIAdd, c->t_u32, c->draw_record_base, const_u32(c, word_idx));
        c->draw_record_words[word_idx] = fetch_draw_record_word(c, offset);
    }
    c->sec_draw_record = c->sec_body;
    c->sec_body = saved;
    return c->draw_record_words[word_idx];
}

static UINT32 load_pc_u32(struct spv_ctx *c, UINT32 word_idx)
{
    if (c->mesh_batch || c->compute_batch_dwords) return load_draw_record_word(c, word_idx);
    ensure_push_constants(c, word_idx + 1);
    return emit_push_constant_u32(c, word_idx);
}

static UINT32 get_root_var(struct spv_ctx *c, UINT32 binding, UINT32 type_kind)
{
    UINT32 var_id, ptr_t;
    if (binding >= 16) return 0;
    if (c->root_vars[binding].used)
    {
        if (c->root_vars[binding].type_kind != type_kind)
            return 0;
        return c->root_vars[binding].var_id;
    }

    if (c->rs && c->rs->params)
    {
        UINT32 i;
        for (i = 0; i < c->rs->num_params; ++i)
        {
            const struct xs_root_param *rp = &c->rs->params[i];
            if ((rp->type == D3D12_ROOT_PARAMETER_TYPE_CBV
                    || rp->type == D3D12_ROOT_PARAMETER_TYPE_SRV
                    || rp->type == D3D12_ROOT_PARAMETER_TYPE_UAV)
                    && rp->vk_binding == binding)
            {
                UINT32 expected = (rp->type == D3D12_ROOT_PARAMETER_TYPE_CBV) ? 2u
                        : (rp->type == D3D12_ROOT_PARAMETER_TYPE_UAV) ? 1u : 0u;
                if (expected != type_kind)
                    return 0;
                break;
            }
        }
    }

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
    if (type_kind == 1 && !c->uav_noncoherent)
        add_decor(c, var_id, SpvDecorationCoherent);

    c->root_vars[binding].used = true;
    c->root_vars[binding].var_id = var_id;
    c->root_vars[binding].type_kind = type_kind;
    return var_id;
}

static UINT32 load_draw_root_address(struct spv_ctx *c, UINT32 index)
{
    UINT32 in_bounds, word, zero = const_u32(c, 0);

    if (c->mesh_batch->record_dwords < WINE_D3D12_MESH_BATCH_ADDRESS_DWORDS)
    {
        c->draw_record_invalid = true;
        return zero;
    }
    if (!c->draw_root_pointer)
    {
        UINT32 first = c->mesh_batch->record_dwords - WINE_D3D12_MESH_BATCH_ADDRESS_DWORDS;
        UINT32 words[2], address, nonempty;
        struct spv_buf saved;

        words[0] = load_draw_record_word(c, first);
        words[1] = load_draw_record_word(c, first + 1);
        c->draw_root_size = load_draw_record_word(c, first + 2);
        saved = c->sec_body;
        c->sec_body = c->sec_draw_record;
        address = emit_pack_u32_n(c, words, ARRAY_SIZE(words));
        nonempty = emit_binop(c, SpvOpINotEqual, c->t_bool, c->draw_root_size, zero);
        /* An empty descriptor uses a live record word for the clamped load. */
        address = emit_triop(c, SpvOpSelect, c->t_v2u32, nonempty, address, c->draw_record_address);
        c->draw_root_pointer = emit_physical_words_pointer(c, address);
        c->sec_draw_record = c->sec_body;
        c->sec_body = saved;
    }

    index = emit_bitcast(c, c->t_u32, index);
    in_bounds = emit_binop(c, SpvOpULessThan, c->t_bool, index, c->draw_root_size);
    index = emit_triop(c, SpvOpSelect, c->t_u32, in_bounds, index, zero);
    word = emit_physical_word_load(c, c->draw_root_pointer, index);
    return emit_triop(c, SpvOpSelect, c->t_u32, in_bounds, word, zero);
}

static UINT32 load_draw_root_srv(struct spv_ctx *c, UINT32 index)
{
    UINT32 in_bounds, texel;

    if (c->mesh_batch->addresses) return load_draw_root_address(c, index);
    if (!c->draw_root_image)
    {
        UINT32 length = const_u32(c, WINE_D3D12_MESH_BATCH_VIEW_COUNT);
        UINT32 array = alloc_id(c), pointer = alloc_id(c), var, view, slot = c->draw_index;
        UINT32 packed = c->mesh_batch->shared_root_view
                ? load_draw_record_word(c, c->mesh_batch->record_dwords - 1) : 0;
        struct spv_buf saved = c->sec_body;

        ensure_img_buf_srv_type(c);
        spv_op(&c->sec_types, SpvOpTypeArray, 4);
        spv_put(&c->sec_types, array);
        spv_put(&c->sec_types, c->t_img_buf_srv);
        spv_put(&c->sec_types, length);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, pointer);
        spv_put(&c->sec_types, SpvStorageClassUniformConstant);
        spv_put(&c->sec_types, array);
        var = add_global_var(c, pointer, SpvStorageClassUniformConstant);
        if (c->prog->stage == XS_STAGE_MS) add_iface(c, var);
        add_decor1(c, var, SpvDecorationDescriptorSet, c->mesh_batch->descriptor_set);
        add_decor1(c, var, SpvDecorationBinding, 0);

        c->sec_body = c->sec_draw_record;
        if (packed)
        {
            slot = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, packed, const_u32(c, WINE_D3D12_MESH_BATCH_VIEW_COUNT - 1));
            c->draw_root_offset = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, packed,
                    const_u32(c, WINE_D3D12_MESH_BATCH_VIEW_BITS));
        }
        view = alloc_id(c);
        spv_op(&c->sec_body, SpvOpAccessChain, 5);
        spv_put(&c->sec_body, c->t_ptr_uc_img_buf_srv);
        spv_put(&c->sec_body, view);
        spv_put(&c->sec_body, var);
        spv_put(&c->sec_body, slot);
        c->draw_root_image = emit_load(c, c->t_img_buf_srv, view);
        add_decor(c, view, SpvDecorationNonUniform);
        add_decor(c, c->draw_root_image, SpvDecorationNonUniform);
        c->draw_root_size = emit_unop(c, SpvOpImageQuerySize, c->t_u32, c->draw_root_image);
        if (packed)
            c->draw_root_size = emit_binop(c, SpvOpISub, c->t_u32, c->draw_root_size, c->draw_root_offset);
        c->sec_draw_record = c->sec_body;
        c->sec_body = saved;
        c->used_image_query = true;
        c->used_descriptor_indexing = true;
    }

    /* Update-after-bind descriptors do not necessarily have robust reads.
     * Index zero is safe for a real view and reads zero for a null view. */
    in_bounds = emit_binop(c, SpvOpULessThan, c->t_bool, emit_bitcast(c, c->t_u32, index), c->draw_root_size);
    index = emit_triop(c, SpvOpSelect, c->t_i32, in_bounds, index, emit_bitcast(c, c->t_i32, const_u32(c, 0)));
    if (c->draw_root_offset)
        index = emit_binop(c, SpvOpIAdd, c->t_i32, index, emit_bitcast(c, c->t_i32, c->draw_root_offset));
    texel = emit_binop(c, SpvOpImageFetch, c->t_v4u32, c->draw_root_image, index);
    return emit_triop(c, SpvOpSelect, c->t_u32, in_bounds, emit_extract(c, c->t_u32, texel, 0), const_u32(c, 0));
}

static void ensure_img_buf_srv_type(struct spv_ctx *c);

/* Mirror xs_desc_host_index(): Xbox descriptor indices >= XS_DESC_RING_BASE live in 256-slot pages mapped
 * on demand to host pages; the page table is stored in the stride-table buffer (heap slot XS_DESC_STRIDE_SLOT)
 * at element XS_DESC_STRIDE_SLOT + page. Indices below XS_DESC_RING_BASE are identity-mapped (and small heaps,
 * which have no stride table, never reach the lookup). */
static void ensure_img_buf_uav_type(struct spv_ctx *c);

/* XS_DIAG_TAGS=<hex tag,...> (debug, translation time): shaders with these tags append
 * (tag, xbox heap index, host heap index) of every translated descriptor index to the diagnostic UAV ring
 * at heap slot XS_DESC_DIAG_SLOT (word 0 = counter). */
__thread UINT32 xs_cur_shader_tag;

/* XS_NULL_PAGE_PROBE=1 (debug): pixel shaders append (XS_NULL_PAGE_MARKER, xbox heap index, shader tag) to the
 * diagnostic ring whenever a paged-heap lookup resolves through XS_DESC_NULL_PAGE, i.e. the GPU found the page of
 * a descriptor unmapped when it ran. Instrumented shaders stay out of the translation cache. */
bool xs_null_page_probe_enabled(void)
{
    static int on = -1;
    if (on < 0) on = getenv("XS_NULL_PAGE_PROBE") ? 1 : 0;
    return on;
}

bool xs_shader_diag_enabled(UINT32 tag)
{
    const char *e = getenv("XS_DIAG_TAGS");
    if (e && !strcmp(e, "*")) return true;
    while (e && *e)
    {
        char *end;
        UINT32 t = (UINT32)strtoul(e, &end, 16);
        if (end == e) break;
        if (t == tag) return true;
        e = (*end == ',') ? end + 1 : end;
    }
    return false;
}

static void emit_diag_records(struct spv_ctx *c, UINT32 count, const UINT32 *tags,
        const UINT32 *values, UINT32 detail)
{
    UINT32 arr, ptr, img, tptr, first, i, k;

    ensure_img_buf_uav_type(c);
    if (!c->t_ptr_img_u32)
    {
        c->t_ptr_img_u32 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, c->t_ptr_img_u32);
        spv_put(&c->sec_types, SpvStorageClassImage);
        spv_put(&c->sec_types, c->t_u32);
    }
    arr = ensure_heap_array(c, &c->var_heap_buf_uav, c->t_img_buf_uav, c->mutable_heap_set);
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_uc_img_buf_uav); spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, arr); spv_put(&c->sec_body, const_u32(c, XS_DESC_DIAG_SLOT));
    {
        UINT32 zero_i = emit_bitcast(c, c->t_i32, const_u32(c, 0)), zero_u = const_u32(c, 0);
        tptr = alloc_id(c);
        spv_op(&c->sec_body, SpvOpImageTexelPointer, 6);
        spv_put(&c->sec_body, c->t_ptr_img_u32); spv_put(&c->sec_body, tptr);
        spv_put(&c->sec_body, ptr); spv_put(&c->sec_body, zero_i);
        spv_put(&c->sec_body, zero_u);
    }
    {
        UINT32 scope = const_u32(c, SpvScopeDevice), sem = const_u32(c, 0);
        first = alloc_id(c);
        spv_op(&c->sec_body, SpvOpAtomicIAdd, 7);
        spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, first); spv_put(&c->sec_body, tptr);
        spv_put(&c->sec_body, scope); spv_put(&c->sec_body, sem);
        spv_put(&c->sec_body, const_u32(c, count));
    }
    img = emit_load(c, c->t_img_buf_uav, ptr);
    for (i = 0; i < count; ++i)
    {
        UINT32 slot = i ? emit_binop(c, SpvOpIAdd, c->t_u32, first, const_u32(c, i)) : first;
        UINT32 base, vals[3] = {const_u32(c, tags[i]), values[i], detail};
        slot = emit_binop(c, SpvOpUMod, c->t_u32, slot, const_u32(c, (XS_DIAG_WORDS - 4u) / 3u));
        base = emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, slot, const_u32(c, 3)), const_u32(c, 1));
        for (k = 0; k < 3; ++k)
        {
            UINT32 coord = emit_bitcast(c, c->t_i32, emit_binop(c, SpvOpIAdd, c->t_u32, base, const_u32(c, k)));
            UINT32 v4 = alloc_id(c);
            spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
            spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, v4);
            spv_put(&c->sec_body, vals[k]); spv_put(&c->sec_body, vals[k]); spv_put(&c->sec_body, vals[k]); spv_put(&c->sec_body, vals[k]);
            spv_op(&c->sec_body, SpvOpImageWrite, 4);
            spv_put(&c->sec_body, img);
            spv_put(&c->sec_body, coord);
            spv_put(&c->sec_body, v4);
        }
    }
}

static void emit_diag_record(struct spv_ctx *c, UINT32 xbox_idx, UINT32 host_idx)
{
    emit_diag_records(c, 1, &c->diag_tag, &xbox_idx, host_idx);
}

static UINT32 translate_heap_idx_impl(struct spv_ctx *c, UINT32 x);

static UINT32 translate_heap_idx(struct spv_ctx *c, UINT32 x)
{
    UINT32 h = translate_heap_idx_impl(c, x);
    if (c->diag_on && !getenv("XS_DIAG_NO_XLATE")) emit_diag_record(c, x, h);
    return h;
}

/* x >= threshold ? (stride_buf[table_off + min((x >> 8) - page_sub, max_rel)] << 8 | (x & 255)) : x */
static UINT32 heap_page_lookup(struct spv_ctx *c, UINT32 x, UINT32 table_off, UINT32 page_sub, UINT32 max_rel,
        UINT32 clamp_max, UINT32 enable)
{
    UINT32 var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
    UINT32 lbl_t = alloc_id(c), lbl_m = alloc_id(c);
    UINT32 cond, page, arr, ptr, img, v4, pt, res;

    emit_store(c, var, x);
    cond = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, x, const_u32(c, XS_DESC_RING_BASE));
    if (enable) cond = emit_binop(c, SpvOpLogicalAnd, c->t_bool, enable, cond);
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, cond); spv_put(&c->sec_body, lbl_t); spv_put(&c->sec_body, lbl_m);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_t);
    page = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, x, const_u32(c, XS_DESC_PAGE_SHIFT));
    if (page_sub) page = emit_binop(c, SpvOpISub, c->t_u32, page, const_u32(c, page_sub));
    page = emit_glsl2(c, GLSLstd450UMin, c->t_u32, page, const_u32(c, max_rel));
    ensure_img_buf_srv_type(c);
    arr = ensure_heap_array(c, &c->var_heap_buf_srv, c->t_img_buf_srv, c->mutable_heap_set);
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_uc_img_buf_srv); spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, arr); spv_put(&c->sec_body, const_u32(c, XS_DESC_STRIDE_SLOT));
    img = emit_load(c, c->t_img_buf_srv, ptr);
    v4 = emit_binop(c, SpvOpImageFetch, c->t_v4u32, img, emit_bitcast(c, c->t_i32,
            emit_binop(c, SpvOpIAdd, c->t_u32, page, const_u32(c, table_off))));
    pt = emit_extract(c, c->t_u32, v4, 0);
    if (c->null_page_probe && table_off == XS_DESC_STRIDE_SLOT)
    {
        /* XS_NULL_PAGE_PROBE: report a descriptor index that resolves through an unmapped page */
        UINT32 lbl_n = alloc_id(c), lbl_nm = alloc_id(c), marker = XS_NULL_PAGE_MARKER;
        UINT32 is_null = emit_binop(c, SpvOpIEqual, c->t_bool, pt, const_u32(c, XS_DESC_NULL_PAGE));

        spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
        spv_put(&c->sec_body, lbl_nm); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
        spv_op(&c->sec_body, SpvOpBranchConditional, 4);
        spv_put(&c->sec_body, is_null); spv_put(&c->sec_body, lbl_n); spv_put(&c->sec_body, lbl_nm);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_n);
        emit_diag_records(c, 1, &marker, &x, const_u32(c, c->diag_tag));
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_nm);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_nm);
    }
    res = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, pt, const_u32(c, XS_DESC_PAGE_SHIFT)),
            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, x, const_u32(c, (1u << XS_DESC_PAGE_SHIFT) - 1u)));
    if (clamp_max) res = emit_glsl2(c, GLSLstd450UMin, c->t_u32, res, const_u32(c, clamp_max));
    emit_store(c, var, res);
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
    return emit_load(c, c->t_u32, var);
}

static UINT32 ensure_heap_array(struct spv_ctx *c, UINT32 *var_slot, UINT32 elem_t, UINT32 set);

static UINT32 ensure_fn_translate_heap_idx(struct spv_ctx *c)
{
    struct spv_buf saved;
    UINT32 fn, p_x, lbl_entry, lbl_t, lbl_m, cond, page, arr, ptr, img, v4, pt, res, out;

    if (c->fn_translate_heap_idx) return c->fn_translate_heap_idx;
    if (!c->t_fn_u32_u32)
    {
        c->t_fn_u32_u32 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeFunction, 4);
        spv_put(&c->sec_types, c->t_fn_u32_u32);
        spv_put(&c->sec_types, c->t_u32);
        spv_put(&c->sec_types, c->t_u32);
    }
    ensure_img_buf_srv_type(c);
    arr = ensure_heap_array(c, &c->var_heap_buf_srv, c->t_img_buf_srv, c->mutable_heap_set);

    saved = c->sec_body;
    c->sec_body = c->sec_funcs;
    fn = alloc_id(c); p_x = alloc_id(c);
    lbl_entry = alloc_id(c); lbl_t = alloc_id(c); lbl_m = alloc_id(c);

    spv_op(&c->sec_body, SpvOpFunction, 5);
    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, fn);
    spv_put(&c->sec_body, SpvFunctionControlMaskNone); spv_put(&c->sec_body, c->t_fn_u32_u32);
    spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_x);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_entry);

    cond = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, p_x, const_u32(c, XS_DESC_RING_BASE));
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, cond); spv_put(&c->sec_body, lbl_t); spv_put(&c->sec_body, lbl_m);

    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_t);
    page = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, p_x, const_u32(c, XS_DESC_PAGE_SHIFT));
    page = emit_glsl2(c, GLSLstd450UMin, c->t_u32, page, const_u32(c, XS_DESC_MAX_XBOX_PAGES - 1u));
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_uc_img_buf_srv); spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, arr); spv_put(&c->sec_body, const_u32(c, XS_DESC_STRIDE_SLOT));
    img = emit_load(c, c->t_img_buf_srv, ptr);
    v4 = emit_binop(c, SpvOpImageFetch, c->t_v4u32, img, emit_bitcast(c, c->t_i32,
            emit_binop(c, SpvOpIAdd, c->t_u32, page, const_u32(c, XS_DESC_STRIDE_SLOT))));
    pt = emit_extract(c, c->t_u32, v4, 0);
    res = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, pt, const_u32(c, XS_DESC_PAGE_SHIFT)),
            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, p_x, const_u32(c, (1u << XS_DESC_PAGE_SHIFT) - 1u)));
    res = emit_glsl2(c, GLSLstd450UMin, c->t_u32, res, const_u32(c, XS_DESC_STRIDE_SLOT - 1u));
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
    out = alloc_id(c);
    spv_op(&c->sec_body, SpvOpPhi, 7);
    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, out);
    spv_put(&c->sec_body, p_x); spv_put(&c->sec_body, lbl_entry);
    spv_put(&c->sec_body, res); spv_put(&c->sec_body, lbl_t);
    spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, out);
    spv_op(&c->sec_body, SpvOpFunctionEnd, 1);

    c->sec_funcs = c->sec_body;
    c->sec_body = saved;
    c->fn_translate_heap_idx = fn;
    return fn;
}

/* Xbox heap index -> host heap index (mirrors xs_desc_host_index) */
static UINT32 translate_heap_idx_impl(struct spv_ctx *c, UINT32 x)
{
    if (c->opt_hoist_desc && !c->null_page_probe)
    {
        UINT32 fn = ensure_fn_translate_heap_idx(c);
        UINT32 res = alloc_id(c);
        spv_op(&c->sec_body, SpvOpFunctionCall, 5);
        spv_put(&c->sec_body, c->t_u32);
        spv_put(&c->sec_body, res);
        spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, x);
        record_id_tid(c, res, c->t_u32);
        return res;
    }
    return heap_page_lookup(c, x, XS_DESC_STRIDE_SLOT, 0, XS_DESC_MAX_XBOX_PAGES - 1u, XS_DESC_STRIDE_SLOT - 1u, 0);
}

/* Descriptor-table bases arrive as HOST heap offsets (vkd3d table-offset push constants); map them back to the
 * Xbox index space so base + offset can cross page boundaries before translating forward again. */
static UINT32 table_base_to_xbox(struct spv_ctx *c, UINT32 table_idx)
{
    struct spv_buf saved;
    UINT32 host_base, xbox_base;

    if (c->compute_batch_dwords) return load_pc_u32(c, c->desc_table_pc_word_off + table_idx);
    if (!c->rs || table_idx >= c->rs->num_desc_tables || table_idx >= ARRAY_SIZE(c->xbox_table_base))
    {
        c->host_only_table_bases = true;
        return heap_page_lookup(c, load_pc_u32(c, c->desc_table_pc_word_off + table_idx),
                XS_DESC_REV_BASE, XS_DESC_RING_PAGE0, XS_DESC_POOL_PAGES, 0, 0);
    }
    if (c->xbox_table_base[table_idx]) return c->xbox_table_base[table_idx];

    /* A backend that supplies guest indices specializes away the reverse
     * lookup. The default still consumes host indices from old backends. */
    if (!c->host_table_base_spec)
    {
        c->host_table_base_spec = alloc_id(c);
        spv_op(&c->sec_types, SpvOpSpecConstantTrue, 3);
        spv_put(&c->sec_types, c->t_bool);
        spv_put(&c->sec_types, c->host_table_base_spec);
        add_decor1(c, c->host_table_base_spec, SpvDecorationSpecId, WINE_D3D12_SCARLETT_HOST_TABLE_BASE_SPEC_ID);
    }

    /* A table base and its reverse mapping are fixed for the draw or
     * dispatch. Resolve each used table once before the guest control flow. */
    saved = c->sec_body;
    c->sec_body = c->sec_table_bases;
    host_base = load_pc_u32(c, c->desc_table_pc_word_off + table_idx);
    xbox_base = heap_page_lookup(c, host_base, XS_DESC_REV_BASE, XS_DESC_RING_PAGE0, XS_DESC_POOL_PAGES, 0,
            c->host_table_base_spec);
    c->sec_table_bases = c->sec_body;
    c->sec_body = saved;
    return c->xbox_table_base[table_idx] = xbox_base;
}

static UINT32 heap_idx_const(struct spv_ctx *c, UINT32 idx)
{
    if (c->diag_on) return translate_heap_idx(c, const_u32(c, idx));
    return (idx < XS_DESC_RING_BASE) ? const_u32(c, idx) : translate_heap_idx(c, const_u32(c, idx));
}

static bool has_fixed_table_base(const struct spv_ctx *c, UINT32 table)
{
    return !c->diag_on && c->rs && table < c->rs->num_desc_tables && table < ARRAY_SIZE(c->xbox_table_base);
}

static UINT32 record_table_slot_code(struct spv_ctx *c, UINT32 start, bool shared)
{
    UINT32 index;
    if (c->table_slot_code_count >= c->table_slot_code_cap)
    {
        UINT32 new_cap = c->table_slot_code_cap ? (c->table_slot_code_cap * 2u) : 128u;
        struct spv_table_slot_code *p = c->table_slot_code
                ? HeapReAlloc(GetProcessHeap(), 0, c->table_slot_code, new_cap * sizeof(*p))
                : HeapAlloc(GetProcessHeap(), 0, new_cap * sizeof(*p));
        if (!p) return UINT32_MAX;
        c->table_slot_code = p;
        c->table_slot_code_cap = new_cap;
    }
    index = c->table_slot_code_count++;
    c->table_slot_code[index].first_word = start;
    c->table_slot_code[index].word_count = c->sec_body.count - start;
    c->table_slot_code[index].shared = shared;
    return index;
}

static UINT32 table_slot_to_host(struct spv_ctx *c, UINT32 table, UINT32 offset, bool multiword)
{
    UINT32 base = table_base_to_xbox(c, table), start, id, i, code;
    bool cache = has_fixed_table_base(c, table) && c->sec_body.is_main_body;
    bool saved_hoist;

    if (cache)
    {
        for (i = 0; i < c->table_slot_count; ++i)
        {
            if (c->table_slots[i].table == table && c->table_slots[i].offset == offset)
            {
                if (c->table_slots[i].code != UINT32_MAX)
                    c->table_slot_code[c->table_slots[i].code].shared = true;
                return c->table_slots[i].id;
            }
        }
    }

    saved_hoist = c->in_hoistable_slice;
    if (cache) c->in_hoistable_slice = true;
    start = c->sec_body.count;
    id = translate_heap_idx(c, emit_binop(c, SpvOpIAdd, c->t_u32, base, const_u32(c, offset)));
    c->in_hoistable_slice = saved_hoist;

    if (cache)
    {
        if (c->table_slot_count >= c->table_slot_cap)
        {
            UINT32 new_cap = c->table_slot_cap ? (c->table_slot_cap * 2u) : 64u;
            struct spv_table_slot *p = c->table_slots
                    ? HeapReAlloc(GetProcessHeap(), 0, c->table_slots, new_cap * sizeof(*p))
                    : HeapAlloc(GetProcessHeap(), 0, new_cap * sizeof(*p));
            if (p)
            {
                c->table_slots = p;
                c->table_slot_cap = new_cap;
            }
        }
        if (c->table_slot_count < c->table_slot_cap && (c->opt_hoist_desc || c->table_slot_count < MAX_FIXED_TABLE_SLOTS))
        {
            /* Hoist multiword accesses and any fixed lookup inside a loop out of guest control flow. */
            code = record_table_slot_code(c, start, multiword || (c->opt_hoist_desc && c->cur_loop_depth > 0));
            if (code != UINT32_MAX)
            {
                i = c->table_slot_count++;
                memset(&c->table_slots[i], 0, sizeof(c->table_slots[i]));
                c->table_slots[i].table = table;
                c->table_slots[i].offset = offset;
                c->table_slots[i].id = id;
                c->table_slots[i].code = code;
                c->table_slots[i].meta_code = UINT32_MAX;
            }
        }
    }
    return id;
}

/* Move shared fixed indices and metadata before guest control flow. The
 * slices are recorded in emission order, so an index precedes its metadata
 * and each result dominates all uses. Single-use lookups stay in place. */
static bool hoist_shared_table_slots(struct spv_ctx *c)
{
    struct spv_buf *body = &c->sec_body, *entry = &c->sec_table_bases;
    UINT32 i, read = 0, write = 0, count = 0;

    for (i = 0; i < c->table_slot_code_count; ++i)
        if (c->table_slot_code[i].shared) count += c->table_slot_code[i].word_count;
    if (!count) return true;
    if (!spv_buf_reserve(entry, count)) return false;

    for (i = 0; i < c->table_slot_code_count; ++i)
    {
        UINT32 first = c->table_slot_code[i].first_word, words = c->table_slot_code[i].word_count;

        if (!c->table_slot_code[i].shared) continue;
        memcpy(entry->data + entry->count, body->data + first, words * sizeof(UINT32));
        entry->count += words;
        if (write != read) memmove(body->data + write, body->data + read, (first - read) * sizeof(UINT32));
        write += first - read;
        read = first + words;
    }
    memmove(body->data + write, body->data + read, (body->count - read) * sizeof(UINT32));
    body->count -= count;
    return true;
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
    if (!c->uav_noncoherent && (var_slot == &c->var_heap_buf_uav || var_slot == &c->var_heap_tex2d_uav
            || (var_slot >= &c->var_heap_tex_dim_uav[0] && var_slot < &c->var_heap_tex_dim_uav[8])
            || (var_slot >= &c->var_heap_tex_dim_uav_u32[0] && var_slot < &c->var_heap_tex_dim_uav_u32[8])
            || (var_slot >= &c->var_heap_tex_dim_uav_u32_unk[0] && var_slot < &c->var_heap_tex_dim_uav_u32_unk[8])
            || (var_slot >= &c->var_heap_tex_dim_uav_i32_unk[0] && var_slot < &c->var_heap_tex_dim_uav_i32_unk[8])))
        add_decor(c, *var_slot, SpvDecorationCoherent);
    return *var_slot;
}

enum buffer_read_kind
{
    BUFFER_READ_UNKNOWN,
    BUFFER_READ_CBV,
    BUFFER_READ_SRV,
    BUFFER_READ_UAV,
    BUFFER_READ_DRAW_ROOT,
};

struct buffer_read_source
{
    enum buffer_read_kind kind;
    UINT32 resource, heap_index;
    bool non_uniform;
    struct raw_window_range raw_range;
};

static UINT32 emit_raw_window_coord(struct spv_ctx *c, UINT32 word, struct raw_window_range range);

/* A multi-dword guest instruction selects its source once. Keep the
 * individual accesses so each word retains its own offset and bounds. */
static UINT32 emit_buffer_read_word(struct spv_ctx *c, const struct buffer_read_source *source, UINT32 byte_offset)
{
    UINT32 texel = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_offset, const_u32(c, 2));
    UINT32 index, value;

    if (source->kind == BUFFER_READ_CBV)
    {
        UINT32 vec = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_offset, const_u32(c, 4));
        UINT32 comp = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, texel, const_u32(c, 3));
        UINT32 ptr = alloc_id(c);

        spv_op(&c->sec_body, SpvOpAccessChain, source->heap_index ? 8 : 7);
        spv_put(&c->sec_body, c->t_ptr_unif_u32);
        spv_put(&c->sec_body, ptr);
        spv_put(&c->sec_body, source->resource);
        if (source->heap_index) spv_put(&c->sec_body, source->heap_index);
        spv_put(&c->sec_body, const_u32(c, 0));
        spv_put(&c->sec_body, vec);
        spv_put(&c->sec_body, comp);
        if (source->non_uniform) add_decor(c, ptr, SpvDecorationNonUniform);
        return emit_load(c, c->t_u32, ptr);
    }

    if (source->raw_range.last) texel = emit_raw_window_coord(c, texel, source->raw_range);
    index = emit_bitcast(c, c->t_i32, texel);
    if (source->kind == BUFFER_READ_DRAW_ROOT) return load_draw_root_srv(c, index);
    value = emit_binop(c, source->kind == BUFFER_READ_UAV ? SpvOpImageRead : SpvOpImageFetch,
            c->t_v4u32, source->resource, index);
    return emit_extract(c, c->t_u32, value, 0);
}

static void resolve_buffer_read_source(struct spv_ctx *c, struct buffer_read_source *source, UINT8 sbase, bool multiword)
{
    const struct sgpr_prov *p = (sbase < MAX_SGPRS) ? &c->prov[sbase] : NULL;

    if (p && p->kind == PROV_ROOT_CBV)
    {
        UINT32 cbv = get_root_var(c, p->binding, 2);
        if (cbv)
        {
            *source = (struct buffer_read_source){BUFFER_READ_CBV, cbv};
            return;
        }
    }
    if (p && p->kind == PROV_ROOT_UAV)
    {
        UINT32 uav = get_root_var(c, p->binding, 1);
        if (uav)
        {
            *source = (struct buffer_read_source){BUFFER_READ_UAV, emit_load(c, c->t_img_buf_uav, uav)};
            return;
        }
    }
    if (p && (p->kind == PROV_HEAP_CBV || p->kind == PROV_HEAP_SRV || p->kind == PROV_HEAP_UAV || p->kind == PROV_DESC_TABLE))
    {
        enum prov_kind eff_kind = p->kind;
        UINT32 fixed = get_fixed_desc_idx(c, sbase);
        bool is_dyn = p->dyn_idx_var && !fixed;
        bool is_nu = is_dyn && !cur_sbase_uniform(c);
        bool can_cache = (c->bb_cache_active && p->kind != PROV_DESC_TABLE);
        UINT32 cache_off = is_dyn ? 0u : p->static_offset_descs;
        UINT32 cached = 0, ci;
        UINT32 heap_idx = 0;

        if (can_cache)
        {
            for (ci = 0; ci < c->bb_buf_cache_cnt; ++ci)
            {
                if (c->bb_buf_cache[ci].eff_kind == (UINT32)eff_kind
                        && c->bb_buf_cache[ci].dyn_idx_var == p->dyn_idx_var
                        && c->bb_buf_cache[ci].static_off == cache_off
                        && c->bb_buf_cache[ci].is_nu == is_nu)
                {
                    cached = c->bb_buf_cache[ci].res_id;
                    break;
                }
            }
        }
        if (!cached)
        {
            if (p->kind == PROV_DESC_TABLE)
            {
                heap_idx = table_slot_to_host(c, p->pc_table_idx, p->static_offset_descs, multiword);
                eff_kind = resolve_table_desc_kind(c, p->root_slot, p->static_offset_descs, true);
                is_dyn = false;
                is_nu = false;
            }
            else if (fixed) { heap_idx = fixed; is_nu = false; }
            else heap_idx = is_dyn ? emit_load(c, c->t_u32, p->dyn_idx_var) : heap_idx_const(c, p->static_offset_descs);
            if (is_nu) add_decor(c, heap_idx, SpvDecorationNonUniform);
        }
        if (eff_kind == PROV_HEAP_CBV)
        {
            UINT32 arr = ensure_heap_cbv_array(c);
            if (cached) heap_idx = cached;
            else if (can_cache && is_dyn && c->bb_buf_cache_cnt < ARRAY_SIZE(c->bb_buf_cache))
            {
                ci = c->bb_buf_cache_cnt++;
                c->bb_buf_cache[ci].eff_kind = (UINT32)eff_kind;
                c->bb_buf_cache[ci].dyn_idx_var = p->dyn_idx_var;
                c->bb_buf_cache[ci].static_off = cache_off;
                c->bb_buf_cache[ci].res_id = heap_idx;
                c->bb_buf_cache[ci].is_nu = is_nu;
            }
            *source = (struct buffer_read_source){BUFFER_READ_CBV, arr, heap_idx, is_nu};
        }
        else if (eff_kind == PROV_HEAP_UAV)
        {
            UINT32 img = cached;
            if (!img)
            {
                UINT32 arr, ptr;
                ensure_img_buf_uav_type(c);
                arr = ensure_heap_array(c, &c->var_heap_buf_uav, c->t_img_buf_uav, c->mutable_heap_set);
                ptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->t_ptr_uc_img_buf_uav);
                spv_put(&c->sec_body, ptr);
                spv_put(&c->sec_body, arr);
                spv_put(&c->sec_body, heap_idx);
                if (is_nu) add_decor(c, ptr, SpvDecorationNonUniform);
                img = emit_load(c, c->t_img_buf_uav, ptr);
                if (is_nu) add_decor(c, img, SpvDecorationNonUniform);
                if (can_cache && c->bb_buf_cache_cnt < ARRAY_SIZE(c->bb_buf_cache))
                {
                    ci = c->bb_buf_cache_cnt++;
                    c->bb_buf_cache[ci].eff_kind = (UINT32)eff_kind;
                    c->bb_buf_cache[ci].dyn_idx_var = p->dyn_idx_var;
                    c->bb_buf_cache[ci].static_off = cache_off;
                    c->bb_buf_cache[ci].res_id = img;
                    c->bb_buf_cache[ci].is_nu = is_nu;
                }
            }
            *source = (struct buffer_read_source){BUFFER_READ_UAV, img};
        }
        else
        {
            UINT32 img = cached;
            if (!img)
            {
                UINT32 arr, ptr;
                ensure_img_buf_srv_type(c);
                arr = ensure_heap_array(c, &c->var_heap_buf_srv, c->t_img_buf_srv, c->mutable_heap_set);
                ptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->t_ptr_uc_img_buf_srv);
                spv_put(&c->sec_body, ptr);
                spv_put(&c->sec_body, arr);
                spv_put(&c->sec_body, heap_idx);
                if (is_nu) add_decor(c, ptr, SpvDecorationNonUniform);
                img = emit_load(c, c->t_img_buf_srv, ptr);
                if (is_nu) add_decor(c, img, SpvDecorationNonUniform);
                if (can_cache && c->bb_buf_cache_cnt < ARRAY_SIZE(c->bb_buf_cache))
                {
                    ci = c->bb_buf_cache_cnt++;
                    c->bb_buf_cache[ci].eff_kind = (UINT32)eff_kind;
                    c->bb_buf_cache[ci].dyn_idx_var = p->dyn_idx_var;
                    c->bb_buf_cache[ci].static_off = cache_off;
                    c->bb_buf_cache[ci].res_id = img;
                    c->bb_buf_cache[ci].is_nu = is_nu;
                }
            }
            *source = (struct buffer_read_source){BUFFER_READ_SRV, img};
        }
        return;
    }

    /* Root SRV binding (only when provenance explicitly identifies a root SRV) */
    if (p && p->kind == PROV_ROOT_SRV)
    {
        UINT32 srv;

        if (c->mesh_batch && !p->binding)
        {
            source->kind = BUFFER_READ_DRAW_ROOT;
            return;
        }
        srv = get_root_var(c, p->binding, 0);
        if (srv)
        {
            *source = (struct buffer_read_source){BUFFER_READ_SRV, emit_load(c, c->t_img_buf_srv, srv)};
            return;
        }
    }
    if (note_zero_fallback(c, XS_GAP_OP_ZERO_BUF_READ) && !c->warned_zero_buf_read && c->prog)
    {
        UINT32 k;
        c->warned_zero_buf_read = true;
        WARN("ZERO_BUF_READ hash=%02x%02x%02x%02x stage=%u sbase=s%u prov=%u cs_rsrc2=%#x rl=%u ur=%u rs_p=%u rs_tbl=%u\n",
                c->prog->hash[0], c->prog->hash[1], c->prog->hash[2], c->prog->hash[3],
                c->prog->stage, sbase, p ? (unsigned)p->kind : 0u, c->prog->cs_rsrc2,
                c->prog->root_layout_count, c->prog->used_res_count,
                c->rs ? c->rs->num_params : 0u, c->rs ? c->rs->num_desc_tables : 0u);
        for (k = 0; k < c->prog->root_layout_count && k < 12; ++k)
            if (c->prog->root_layout[k].num_sgprs > 0 || c->prog->root_layout[k].root_type != 4u)
                WARN("  RL[%u]: type=%u ud=%u nsgpr=%u slot=%u toff=%u base=%u\n", k,
                        c->prog->root_layout[k].root_type, c->prog->root_layout[k].first_user_data,
                        c->prog->root_layout[k].num_sgprs, c->prog->root_layout[k].root_slot,
                        c->prog->root_layout[k].table_offset_dwords, c->prog->root_layout[k].base_reg);
        {
            char pbuf[256];
            int ppos = 0;
            UINT32 wi = (sbase < MAX_SGPRS) ? c->dbg_s_wr_info[sbase] : 0u;
            pbuf[0] = 0;
            for (k = 0; k < MAX_SGPRS && ppos < 230; ++k)
                if (c->prov[k].kind != PROV_NONE)
                    ppos += snprintf(pbuf + ppos, sizeof(pbuf) - ppos, " s%u=%u(b%u)",
                            k, (unsigned)c->prov[k].kind, c->prov[k].binding);
            WARN("  ACTIVE_PROV:%s | last_wr(s%u)=enc:%u op:%#x src0:%u\n",
                    pbuf, sbase, wi >> 24, (wi >> 12) & 0xfffu, wi & 0xfffu);
        }
    }
}

static UINT32 emit_buffer_read(struct spv_ctx *c, struct buffer_read_source *source, UINT8 sbase,
        UINT32 byte_offset, bool multiword)
{
    if (source->kind == BUFFER_READ_UNKNOWN) resolve_buffer_read_source(c, source, sbase, multiword);
    if (source->kind == BUFFER_READ_UNKNOWN) return const_u32(c, 0);
    return emit_buffer_read_word(c, source, byte_offset);
}

static UINT32 emit_buffer_read_u32(struct spv_ctx *c, UINT8 sbase, UINT32 byte_offset)
{
    struct buffer_read_source source = {0};

    return emit_buffer_read(c, &source, sbase, byte_offset, false);
}

static void emit_buffer_read_dwords_from_source(struct spv_ctx *c, struct buffer_read_source *source,
        UINT8 sbase, UINT32 byte_offset, UINT32 count, UINT32 *values)
{
    UINT32 k, c_off;

    if (source->kind == BUFFER_READ_UNKNOWN) resolve_buffer_read_source(c, source, sbase, count > 1);
    if (source->kind == BUFFER_READ_UNKNOWN)
    {
        for (k = 0; k < count; ++k) values[k] = const_u32(c, 0);
        return;
    }
    if (source->kind == BUFFER_READ_CBV && count >= 2 && find_const_bits(c, byte_offset, c->t_u32, &c_off))
    {
        UINT32 cur_vec = ~0u, cur_v4 = 0;

        for (k = 0; k < count; ++k)
        {
            UINT32 off = c_off + k * 4u;
            UINT32 vec = off >> 4;
            UINT32 lane = (off >> 2) & 3u;

            if (vec != cur_vec)
            {
                if (k + 1u < count && ((c_off + (k + 1u) * 4u) >> 4) == vec)
                {
                    UINT32 ptr = alloc_id(c);

                    spv_op(&c->sec_body, SpvOpAccessChain, source->heap_index ? 7 : 6);
                    spv_put(&c->sec_body, c->t_ptr_unif_v4u32);
                    spv_put(&c->sec_body, ptr);
                    spv_put(&c->sec_body, source->resource);
                    if (source->heap_index) spv_put(&c->sec_body, source->heap_index);
                    spv_put(&c->sec_body, const_u32(c, 0));
                    spv_put(&c->sec_body, const_u32(c, vec));
                    if (source->non_uniform) add_decor(c, ptr, SpvDecorationNonUniform);
                    cur_v4 = emit_load(c, c->t_v4u32, ptr);
                    cur_vec = vec;
                }
                else
                {
                    values[k] = emit_buffer_read_word(c, source, const_u32(c, off));
                    continue;
                }
            }
            values[k] = emit_extract(c, c->t_u32, cur_v4, lane);
        }
        return;
    }
    for (k = 0; k < count; ++k)
    {
        UINT32 offset = k ? emit_binop(c, SpvOpIAdd, c->t_u32, byte_offset, const_u32(c, k * 4)) : byte_offset;

        values[k] = emit_buffer_read_word(c, source, offset);
    }
}

static void emit_buffer_read_dwords(struct spv_ctx *c, UINT8 sbase, UINT32 byte_offset, UINT32 count, UINT32 *values)
{
    struct buffer_read_source source = {0};

    emit_buffer_read_dwords_from_source(c, &source, sbase, byte_offset, count, values);
}

/* Write a single u32 dword to a UAV buffer descriptor at sbase and byte_off_id (guarded by EXEC!) */
/* GFX10 unified buffer formats (MTBUF FORMAT field / V# word3[18:12]); verified against GXDK disassembly
 * (24=16_16_SNORM, 50=2_10_10_10_UNORM, 56=8_8_8_8_UNORM, 60=8_8_8_8_UINT, 69=16_16_16_16_UINT).
 * bits[] lists component widths from the LSB (x first); type: 0 UNORM 1 SNORM 2 USCALED 3 SSCALED 4 UINT 5 SINT 6 FLOAT */
struct xs_buf_fmt { UINT8 n, bits[4], type; };
static BOOL xs_buf_fmt_info(UINT32 f, struct xs_buf_fmt *o)
{
    memset(o, 0, sizeof(*o));
    if (f >= 1 && f <= 6)   { o->n = 1; o->bits[0] = 8; o->type = (UINT8)(f - 1); return TRUE; }
    if (f >= 7 && f <= 13)  { o->n = 1; o->bits[0] = 16; o->type = (UINT8)(f - 7); return TRUE; }
    if (f >= 14 && f <= 19) { o->n = 2; o->bits[0] = o->bits[1] = 8; o->type = (UINT8)(f - 14); return TRUE; }
    if (f >= 20 && f <= 22) { o->n = 1; o->bits[0] = 32; o->type = (UINT8)(4 + (f - 20)); return TRUE; }
    if (f >= 23 && f <= 29) { o->n = 2; o->bits[0] = o->bits[1] = 16; o->type = (UINT8)(f - 23); return TRUE; }
    if (f >= 30 && f <= 36) { o->n = 3; o->bits[0] = 11; o->bits[1] = 11; o->bits[2] = 10; o->type = (UINT8)(f - 30); return TRUE; }
    if (f >= 37 && f <= 43) { o->n = 3; o->bits[0] = 10; o->bits[1] = 11; o->bits[2] = 11; o->type = (UINT8)(f - 37); return TRUE; }
    if (f >= 44 && f <= 49) { o->n = 4; o->bits[0] = 2; o->bits[1] = o->bits[2] = o->bits[3] = 10; o->type = (UINT8)(f - 44); return TRUE; }
    if (f >= 50 && f <= 55) { o->n = 4; o->bits[0] = o->bits[1] = o->bits[2] = 10; o->bits[3] = 2; o->type = (UINT8)(f - 50); return TRUE; }
    if (f >= 56 && f <= 61) { o->n = 4; o->bits[0] = o->bits[1] = o->bits[2] = o->bits[3] = 8; o->type = (UINT8)(f - 56); return TRUE; }
    if (f >= 62 && f <= 64) { o->n = 2; o->bits[0] = o->bits[1] = 32; o->type = (UINT8)(4 + (f - 62)); return TRUE; }
    if (f >= 65 && f <= 71) { o->n = 4; o->bits[0] = o->bits[1] = o->bits[2] = o->bits[3] = 16; o->type = (UINT8)(f - 65); return TRUE; }
    if (f >= 72 && f <= 74) { o->n = 3; o->bits[0] = o->bits[1] = o->bits[2] = 32; o->type = (UINT8)(4 + (f - 72)); return TRUE; }
    if (f >= 75 && f <= 77) { o->n = 4; o->bits[0] = o->bits[1] = o->bits[2] = o->bits[3] = 32; o->type = (UINT8)(4 + (f - 75)); return TRUE; }
    return FALSE;
}

static UINT32 const_f32_val(struct spv_ctx *c, float v)
{
    UINT32 b;
    memcpy(&b, &v, sizeof(b));
    return const_f32_bits(c, b);
}

/* A UNORM magnitude n / (2^width - 1) has a repeating width-bit fraction.
 * Normalize n, then take 24 significand bits and the first discarded bit.
 * A nonintegral fraction with odd denominator cannot be exactly halfway. */
static UINT32 emit_normalized_magnitude(struct spv_ctx *c, UINT32 n, UINT32 width)
{
    UINT32 tail = 25 % width, mask = (1u << width) - 1;
    UINT32 repeats = ((1u << (25 - tail)) - 1) / mask;
    UINT32 msb, shift, normalized, top, mantissa, exponent, result;

    /* FindUMsb must also yield a valid shift for zero. */
    msb = emit_glsl1(c, GLSLstd450FindUMsb, c->t_u32,
            emit_binop(c, SpvOpBitwiseOr, c->t_u32, n, const_u32(c, 1)));
    shift = emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, width - 1), msb);
    normalized = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, n, shift);
    top = repeats == 1 ? normalized : emit_binop(c, SpvOpIMul, c->t_u32, normalized, const_u32(c, repeats));
    if (tail)
        top = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, top, const_u32(c, tail)),
                emit_binop(c, SpvOpShiftRightLogical, c->t_u32, normalized, const_u32(c, width - tail)));
    mantissa = emit_binop(c, SpvOpShiftRightLogical, c->t_u32,
            emit_binop(c, SpvOpIAdd, c->t_u32, top, const_u32(c, 1)), const_u32(c, 1));
    exponent = emit_binop(c, SpvOpIAdd, c->t_u32, msb, const_u32(c, 126 - width));
    /* Adding the implicit bit also carries the rounded upper endpoint into 1.0. */
    result = emit_binop(c, SpvOpIAdd, c->t_u32, mantissa,
            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, exponent, const_u32(c, 23)));
    return emit_triop(c, SpvOpSelect, c->t_u32,
            emit_binop(c, SpvOpIEqual, c->t_bool, n, const_u32(c, 0)), const_u32(c, 0), result);
}

static UINT32 emit_heap_img_load(struct spv_ctx *c, UINT32 arr, UINT32 ptr_t, UINT32 img_t, UINT32 idx, bool non_uniform)
{
    UINT32 ptr = alloc_id(c), img;
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, ptr_t);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, arr);
    spv_put(&c->sec_body, idx);
    if (non_uniform) add_decor(c, ptr, SpvDecorationNonUniform);
    img = emit_load(c, img_t, ptr);
    if (non_uniform) add_decor(c, img, SpvDecorationNonUniform);
    return img;
}

static UINT32 emit_typed_buffer_slot(struct spv_ctx *c, UINT32 primary, UINT32 meta)
{
    UINT32 off = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
            emit_binop(c, SpvOpShiftRightLogical, c->t_u32, meta, const_u32(c, 16)), const_u32(c, 0x3fffu));
    UINT32 high = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, meta, const_u32(c, 0x3800u));
    UINT32 use_primary, twin;
    off = emit_binop(c, SpvOpBitwiseOr, c->t_u32, off,
            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, high, const_u32(c, 3)));
    use_primary = emit_binop(c, SpvOpIEqual, c->t_bool, off, const_u32(c, 0));
    twin = emit_binop(c, SpvOpIAdd, c->t_u32, const_u32(c, XS_DESC_TYPED_BASE - 1u), off);
    return emit_triop(c, SpvOpSelect, c->t_u32, use_primary, primary, twin);
}

static UINT32 emit_heap_metadata(struct spv_ctx *c, UINT32 index);
static UINT32 emit_heap_metadata_texel(struct spv_ctx *c, UINT32 slot, UINT32 index);

static UINT32 emit_is_raw_window(struct spv_ctx *c, UINT32 meta)
{
    UINT32 tag = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, meta, const_u32(c, XS_SLOT_META_RAW_WINDOW_MASK));

    return emit_binop(c, SpvOpIEqual, c->t_bool, tag, const_u32(c, XS_SLOT_META_RAW_WINDOW_TAG));
}

/* Follow an immutable range only when the slot advertises it. Even in the
 * same shader, an ordinary SRV can be bound through the exact primary. */
static UINT32 ensure_raw_window_binding(struct spv_ctx *c)
{
    UINT32 primary, meta, entry, window_label, merge, is_window, off, high, index, window, bounds;
    UINT32 fn, type, result, exact, shared, words[4];
    struct spv_buf saved;

    if (c->fn_raw_window_binding) return c->fn_raw_window_binding;
    fn = c->fn_raw_window_binding = alloc_id(c);
    type = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeFunction, 5);
    spv_put(&c->sec_types, type); spv_put(&c->sec_types, c->t_v4u32);
    spv_put(&c->sec_types, c->t_u32); spv_put(&c->sec_types, c->t_u32);

    saved = c->sec_body;
    c->sec_body = c->sec_funcs;
    primary = alloc_id(c); meta = alloc_id(c); entry = alloc_id(c);
    window_label = alloc_id(c); merge = alloc_id(c);
    spv_op(&c->sec_body, SpvOpFunction, 5);
    spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, fn);
    spv_put(&c->sec_body, SpvFunctionControlInlineMask); spv_put(&c->sec_body, type);
    spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, primary);
    spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, meta);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, entry);
    words[0] = primary;
    words[1] = const_u32(c, 0);
    words[2] = const_u32(c, UINT32_MAX);
    words[3] = const_u32(c, 0);
    exact = emit_pack_u32_n(c, words, ARRAY_SIZE(words));
    is_window = emit_is_raw_window(c, meta);

    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, merge); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, is_window); spv_put(&c->sec_body, window_label); spv_put(&c->sec_body, merge);

    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, window_label);
    off = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, meta, const_u32(c, 0x3fffu));
    high = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, meta, const_u32(c, 4));
    high = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, high, const_u32(c, 0x1c000u));
    off = emit_binop(c, SpvOpBitwiseOr, c->t_u32, off, high);
    off = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, off, const_u32(c, 1));
    index = emit_binop(c, SpvOpIAdd, c->t_u32, off, const_u32(c, XS_DESC_RAW_RANGE_BASE - 2));
    if (c->a8_rt_mask & XS_SHADER_VECTOR_RAW_METADATA)
    {
        /* Each 16-byte texel contains two complete 8-byte records. The
         * selector chooses the pair without another dependent fetch. */
        UINT32 texel_index = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, index, const_u32(c, 2));
        UINT32 component = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, index, const_u32(c, 2));
        UINT32 texel = emit_heap_metadata_texel(c, XS_DESC_RAW_METADATA_SLOT, texel_index);

        window = emit_binop(c, SpvOpVectorExtractDynamic, c->t_u32, texel, component);
        bounds = emit_binop(c, SpvOpVectorExtractDynamic, c->t_u32, texel,
                emit_binop(c, SpvOpBitwiseOr, c->t_u32, component, const_u32(c, 1)));
    }
    else
    {
        window = emit_heap_metadata(c, index);
        bounds = emit_heap_metadata(c, emit_binop(c, SpvOpIAdd, c->t_u32, index, const_u32(c, 1)));
    }
    words[0] = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, window, const_u32(c, (1u << XS_DESC_RAW_WINDOW_SLOT_BITS) - 1u));
    words[1] = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bounds, const_u32(c, 0xffffu));
    words[2] = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, bounds, const_u32(c, 16));
    words[3] = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, window, const_u32(c, XS_DESC_RAW_WINDOW_SLOT_BITS));
    shared = emit_pack_u32_n(c, words, ARRAY_SIZE(words));
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, merge);

    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, merge);
    result = alloc_id(c);
    spv_op(&c->sec_body, SpvOpPhi, 7);
    spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, result);
    spv_put(&c->sec_body, exact); spv_put(&c->sec_body, entry);
    spv_put(&c->sec_body, shared); spv_put(&c->sec_body, window_label);
    spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, result);
    spv_op(&c->sec_body, SpvOpFunctionEnd, 1);
    c->sec_funcs = c->sec_body;
    c->sec_body = saved;
    return fn;
}

static struct raw_window_range emit_raw_window_binding(struct spv_ctx *c, UINT32 meta, UINT32 *slot)
{
    UINT32 args[] = {*slot, meta};
    UINT32 binding = emit_fn_call_n(c, c->t_v4u32, ensure_raw_window_binding(c), ARRAY_SIZE(args), args);
    struct raw_window_range range = {0};

    *slot = emit_extract(c, c->t_u32, binding, 0);
    range.first = emit_extract(c, c->t_u32, binding, 1);
    range.last = emit_extract(c, c->t_u32, binding, 2);
    if (c->a8_rt_mask & XS_SHADER_WIDE_BUFFER_SRV) range.row_view = emit_extract(c, c->t_u32, binding, 3);
    return range;
}

static UINT32 emit_raw_window_coord(struct spv_ctx *c, UINT32 word, struct raw_window_range range)
{
    UINT32 valid = emit_binop(c, SpvOpULessThanEqual, c->t_bool, word, range.last);
    UINT32 shifted = emit_binop(c, SpvOpIAdd, c->t_u32, word, range.first);

    return emit_triop(c, SpvOpSelect, c->t_u32, valid, shifted, const_u32(c, UINT32_MAX));
}

static UINT32 emit_raw_buffer_dword(struct spv_ctx *c, UINT32 elem, UINT32 byte_off, UINT32 meta)
{
    if (!byte_off)
    {
        UINT32 stride = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, meta, const_u32(c, 0x3fffu));
        UINT32 nonzero = emit_binop(c, SpvOpINotEqual, c->t_bool, stride, const_u32(c, 0));
        UINT32 sub = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, meta, const_u32(c, 14), const_u32(c, 2));
        stride = emit_triop(c, SpvOpSelect, c->t_u32, nonzero, stride, const_u32(c, 4));
        if (c->a8_rt_mask & XS_SHADER_RAW_WINDOW)
            stride = emit_triop(c, SpvOpSelect, c->t_u32, emit_is_raw_window(c, meta), const_u32(c, 4), stride);
        byte_off = emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, elem, stride), sub);
    }
    return emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_off, const_u32(c, 2));
}

static UINT32 emit_raw_buffer_coord(struct spv_ctx *c, UINT32 elem, UINT32 byte_off, UINT32 meta)
{
    return emit_bitcast(c, c->t_i32, emit_raw_buffer_dword(c, elem, byte_off, meta));
}

/* Indexed loads without a separate byte offset can defer raw view addressing
 * until the format is known. Typed views use the original element index. */
static UINT32 ensure_fn_buf_load1(struct spv_ctx *c, bool is_uav, bool d16, bool index_only, bool non_uniform)
{
    UINT32 *cached = &c->fn_buf_load1[is_uav][d16][index_only][non_uniform];

    if (!*cached)
    {
        struct spv_buf saved;
        UINT32 fn, p_heap, p_elem, p_bo, p_meta, lbl_entry, lbl_m, i;
        UINT32 tclass, twin_slot, elem_i32, raw_i32, res;
        UINT32 arr_u32, arr_f32, arr_i32, arr_raw;
        UINT32 *fn_type = &c->t_fn_buf_load1[index_only];

        if (!*fn_type)
        {
            *fn_type = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypeFunction, index_only ? 6 : 7);
            spv_put(&c->sec_types, *fn_type);
            for (i = 0; i < (index_only ? 4u : 5u); ++i) spv_put(&c->sec_types, c->t_u32);
        }

        if (is_uav)
        {
            c->used_storage_img_read_nofmt = true;
            ensure_img_buf_uav_type(c);
            ensure_img_buf_uav_f32_type(c);
            ensure_img_buf_uav_u32_type(c);
            ensure_img_buf_uav_i32_type(c);
            arr_raw = ensure_heap_array(c, &c->var_heap_buf_uav,     c->t_img_buf_uav,     c->mutable_heap_set);
            arr_f32 = ensure_heap_array(c, &c->var_heap_buf_uav_f32, c->t_img_buf_uav_f32, c->mutable_heap_set);
            arr_u32 = ensure_heap_array(c, &c->var_heap_buf_uav_u32, c->t_img_buf_uav_u32, c->mutable_heap_set);
            arr_i32 = ensure_heap_array(c, &c->var_heap_buf_uav_i32, c->t_img_buf_uav_i32, c->mutable_heap_set);
        }
        else
        {
            ensure_img_buf_srv_type(c);
            ensure_img_buf_srv_f32_type(c);
            ensure_img_buf_srv_i32_type(c);
            arr_raw = arr_u32 = ensure_heap_array(c, &c->var_heap_buf_srv,     c->t_img_buf_srv,     c->mutable_heap_set);
            arr_f32           = ensure_heap_array(c, &c->var_heap_buf_srv_f32, c->t_img_buf_srv_f32, c->mutable_heap_set);
            arr_i32           = ensure_heap_array(c, &c->var_heap_buf_srv_i32, c->t_img_buf_srv_i32, c->mutable_heap_set);
            if (c->a8_rt_mask & XS_SHADER_RAW_WINDOW) ensure_raw_window_binding(c);
        }

        saved = c->sec_body;
        c->sec_body = c->sec_funcs;

        fn = alloc_id(c); p_heap = alloc_id(c); p_elem = alloc_id(c);
        p_bo = index_only ? 0u : alloc_id(c); p_meta = alloc_id(c);
        lbl_entry = alloc_id(c); lbl_m = alloc_id(c);

        spv_op(&c->sec_body, SpvOpFunction, 5);
        spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, SpvFunctionControlDontInlineMask); spv_put(&c->sec_body, *fn_type);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_heap);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_elem);
        if (p_bo)
        {
            spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_bo);
        }
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_meta);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_entry);

        tclass = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, p_meta, const_u32(c, 30));
        twin_slot = emit_typed_buffer_slot(c, p_heap, p_meta);
        if (non_uniform)
        {
            add_decor(c, p_heap, SpvDecorationNonUniform);
            add_decor(c, twin_slot, SpvDecorationNonUniform);
        }
        elem_i32 = emit_bitcast(c, c->t_i32, p_elem);
        raw_i32 = p_bo ? emit_raw_buffer_coord(c, p_elem, p_bo, p_meta) : 0u;

        if (!is_uav)
        {
            /* SRV: merge tclass==0 (raw R32_UINT) and tclass==2 (typed UINT) into one u32 fetch block */
            UINT32 lbl_u = alloc_id(c), lbl_f = alloc_id(c), lbl_i = alloc_id(c);
            UINT32 is_t2, slot, coord, img, v4, r_u, r_f, r_i, raw_slot = p_heap;

            spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
            spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
            spv_op(&c->sec_body, SpvOpSwitch, 7);
            spv_put(&c->sec_body, tclass); spv_put(&c->sec_body, lbl_u);
            spv_put(&c->sec_body, XS_TCLASS_FLOAT); spv_put(&c->sec_body, lbl_f);
            spv_put(&c->sec_body, XS_TCLASS_SINT);  spv_put(&c->sec_body, lbl_i);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_u);
            if (!p_bo) raw_i32 = emit_raw_buffer_coord(c, p_elem, 0, p_meta);
            if (c->a8_rt_mask & XS_SHADER_RAW_WINDOW)
            {
                struct raw_window_range range = emit_raw_window_binding(c, p_meta, &raw_slot);
                UINT32 word = emit_bitcast(c, c->t_u32, raw_i32);

                raw_i32 = emit_bitcast(c, c->t_i32, emit_raw_window_coord(c, word, range));
            }
            is_t2 = emit_binop(c, SpvOpIEqual, c->t_bool, tclass, const_u32(c, XS_TCLASS_UINT));
            slot  = emit_triop(c, SpvOpSelect, c->t_u32, is_t2, twin_slot, raw_slot);
            if (non_uniform) add_decor(c, slot, SpvDecorationNonUniform);
            coord = emit_triop(c, SpvOpSelect, c->t_i32, is_t2, elem_i32, raw_i32);
            img   = emit_heap_img_load(c, arr_u32, c->t_ptr_uc_img_buf_srv, c->t_img_buf_srv, slot, non_uniform);
            v4    = emit_binop(c, SpvOpImageFetch, c->t_v4u32, img, coord);
            r_u   = emit_extract(c, c->t_u32, v4, 0);
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_f);
            img   = emit_heap_img_load(c, arr_f32, c->t_ptr_uc_img_buf_srv_f32, c->t_img_buf_srv_f32, twin_slot, non_uniform);
            v4    = emit_binop(c, SpvOpImageFetch, c->t_v4f32, img, elem_i32);
            r_f   = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, v4, 0));
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_i);
            img   = emit_heap_img_load(c, arr_i32, c->t_ptr_uc_img_buf_srv_i32, c->t_img_buf_srv_i32, twin_slot, non_uniform);
            v4    = emit_binop(c, SpvOpImageFetch, c->t_v4i32, img, elem_i32);
            r_i   = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_i32, v4, 0));
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
            res = alloc_id(c);
            spv_op(&c->sec_body, SpvOpPhi, 9);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, res);
            spv_put(&c->sec_body, r_u); spv_put(&c->sec_body, lbl_u);
            spv_put(&c->sec_body, r_f); spv_put(&c->sec_body, lbl_f);
            spv_put(&c->sec_body, r_i); spv_put(&c->sec_body, lbl_i);
        }
        else
        {
            /* UAV: separate R32ui raw view (tclass==0) from Unknown typed views (tclass==1,2,3) */
            UINT32 lbl_r = alloc_id(c), lbl_f = alloc_id(c), lbl_u = alloc_id(c), lbl_i = alloc_id(c);
            UINT32 img, v4, r_r, r_f, r_u, r_i;

            spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
            spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
            spv_op(&c->sec_body, SpvOpSwitch, 9);
            spv_put(&c->sec_body, tclass); spv_put(&c->sec_body, lbl_r);
            spv_put(&c->sec_body, XS_TCLASS_FLOAT); spv_put(&c->sec_body, lbl_f);
            spv_put(&c->sec_body, XS_TCLASS_UINT);  spv_put(&c->sec_body, lbl_u);
            spv_put(&c->sec_body, XS_TCLASS_SINT);  spv_put(&c->sec_body, lbl_i);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_r);
            if (!p_bo) raw_i32 = emit_raw_buffer_coord(c, p_elem, 0, p_meta);
            img = emit_heap_img_load(c, arr_raw, c->t_ptr_uc_img_buf_uav, c->t_img_buf_uav, p_heap, non_uniform);
            v4  = emit_binop(c, SpvOpImageRead, c->t_v4u32, img, raw_i32);
            r_r = emit_extract(c, c->t_u32, v4, 0);
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_f);
            img = emit_heap_img_load(c, arr_f32, c->t_ptr_uc_img_buf_uav_f32, c->t_img_buf_uav_f32, twin_slot, non_uniform);
            v4  = emit_binop(c, SpvOpImageRead, c->t_v4f32, img, elem_i32);
            r_f = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, v4, 0));
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_u);
            img = emit_heap_img_load(c, arr_u32, c->t_ptr_uc_img_buf_uav_u32, c->t_img_buf_uav_u32, twin_slot, non_uniform);
            v4  = emit_binop(c, SpvOpImageRead, c->t_v4u32, img, elem_i32);
            r_u = emit_extract(c, c->t_u32, v4, 0);
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_i);
            img = emit_heap_img_load(c, arr_i32, c->t_ptr_uc_img_buf_uav_i32, c->t_img_buf_uav_i32, twin_slot, non_uniform);
            v4  = emit_binop(c, SpvOpImageRead, c->t_v4i32, img, elem_i32);
            r_i = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_i32, v4, 0));
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
            res = alloc_id(c);
            spv_op(&c->sec_body, SpvOpPhi, 11);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, res);
            spv_put(&c->sec_body, r_r); spv_put(&c->sec_body, lbl_r);
            spv_put(&c->sec_body, r_f); spv_put(&c->sec_body, lbl_f);
            spv_put(&c->sec_body, r_u); spv_put(&c->sec_body, lbl_u);
            spv_put(&c->sec_body, r_i); spv_put(&c->sec_body, lbl_i);
        }

        /* Keep the same packing operation after merging the format paths. */
        if (d16)
        {
            UINT32 is_float = emit_binop(c, SpvOpIEqual, c->t_bool, tclass, const_u32(c, XS_TCLASS_FLOAT));
            UINT32 value = emit_bitcast(c, c->t_f32, res);
            UINT32 mask = const_u32(c, 0xffffu);
            UINT32 pk_f = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, pack_f16x2(c, value, const_f32_bits(c, 0)), mask);
            UINT32 pk_i = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, res, mask);

            res = emit_triop(c, SpvOpSelect, c->t_u32, is_float, pk_f, pk_i);
        }
        spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, res);
        spv_op(&c->sec_body, SpvOpFunctionEnd, 1);

        c->sec_funcs = c->sec_body;
        c->sec_body = saved;
        *cached = fn;
    }
    return *cached;
}

static UINT32 emit_pack_u32_n(struct spv_ctx *c, const UINT32 *vals, UINT32 n);

/* A D16 format load returns packed dwords. Keep half conversion after the
 * format paths join, with the same float and integer conversions as scalar loads. */
static UINT32 emit_pack_d16_load_result(struct spv_ctx *c, UINT32 res, UINT32 tclass, UINT32 width)
{
    UINT32 is_raw = emit_binop(c, SpvOpIEqual, c->t_bool, tclass, const_u32(c, XS_TCLASS_RAW));
    UINT32 is_flt = emit_binop(c, SpvOpIEqual, c->t_bool, tclass, const_u32(c, XS_TCLASS_FLOAT));
    UINT32 mask = const_u32(c, 0xffffu), words[4], k;

    for (k = 0; k < (width + 1u) / 2u; ++k)
    {
        bool pair = k * 2u + 1u < width;
        UINT32 raw = emit_extract(c, c->t_u32, res, k);
        UINT32 lo = emit_extract(c, c->t_u32, res, k * 2u);
        UINT32 hi = pair ? emit_extract(c, c->t_u32, res, k * 2u + 1u) : const_u32(c, 0);
        UINT32 pk_i = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lo, mask);
        UINT32 flo = emit_bitcast(c, c->t_f32, lo), fhi = emit_bitcast(c, c->t_f32, hi);
        UINT32 pk_f = pack_f16x2(c, flo, fhi);

        if (pair)
            pk_i = emit_binop(c, SpvOpBitwiseOr, c->t_u32, pk_i,
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, hi, const_u32(c, 16)));
        else
        {
            raw = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, raw, mask);
            pk_f = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, pk_f, mask);
        }
        words[k] = emit_triop(c, SpvOpSelect, c->t_u32, is_raw, raw,
                emit_triop(c, SpvOpSelect, c->t_u32, is_flt, pk_f, pk_i));
    }
    for (; k < ARRAY_SIZE(words); ++k) words[k] = const_u32(c, 0);
    return emit_pack_u32_n(c, words, ARRAY_SIZE(words));
}

/* Each MUBUF format opcode fixes the number of dwords read from raw views.
 * Typed views still fetch one texel and apply the guest opcode's packing.
 * Signature: (heap_idx, elem_idx, [byte_off,] slot_meta) -> v4u32. */
static UINT32 ensure_fn_buf_load4(struct spv_ctx *c, bool is_uav, bool is_d16,
        UINT32 width, bool index_only, bool non_uniform)
{
    UINT32 *helper = &c->fn_buf_load4[is_uav][is_d16][width - 2][index_only][non_uniform];

    if (!*helper)
    {
        struct spv_buf saved;
        UINT32 fn, p_heap, p_elem, p_bo, p_meta, lbl_entry, lbl_r, lbl_f, lbl_u, lbl_i, lbl_m;
        UINT32 tclass, twin_slot, elem_i32, base_dw, img, d[4], r_r, r_f, r_u, r_i, res, k;
        UINT32 raw_width = is_d16 ? (width + 1u) / 2u : width;
        UINT32 arr_raw, arr_f32, arr_u32, arr_i32;
        UINT32 op_read = is_uav ? SpvOpImageRead : SpvOpImageFetch;
        UINT32 *fn_type = &c->t_fn_buf_load4[index_only];

        if (!*fn_type)
        {
            *fn_type = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypeFunction, index_only ? 6 : 7);
            spv_put(&c->sec_types, *fn_type);
            spv_put(&c->sec_types, c->t_v4u32);
            for (k = 0; k < (index_only ? 3u : 4u); ++k) spv_put(&c->sec_types, c->t_u32);
        }

        if (is_uav)
        {
            c->used_storage_img_read_nofmt = true;
            ensure_img_buf_uav_type(c);
            ensure_img_buf_uav_f32_type(c);
            ensure_img_buf_uav_u32_type(c);
            ensure_img_buf_uav_i32_type(c);
            arr_raw = ensure_heap_array(c, &c->var_heap_buf_uav,     c->t_img_buf_uav,     c->mutable_heap_set);
            arr_f32 = ensure_heap_array(c, &c->var_heap_buf_uav_f32, c->t_img_buf_uav_f32, c->mutable_heap_set);
            arr_u32 = ensure_heap_array(c, &c->var_heap_buf_uav_u32, c->t_img_buf_uav_u32, c->mutable_heap_set);
            arr_i32 = ensure_heap_array(c, &c->var_heap_buf_uav_i32, c->t_img_buf_uav_i32, c->mutable_heap_set);
        }
        else
        {
            ensure_img_buf_srv_type(c);
            ensure_img_buf_srv_f32_type(c);
            ensure_img_buf_srv_i32_type(c);
            arr_raw = arr_u32 = ensure_heap_array(c, &c->var_heap_buf_srv,     c->t_img_buf_srv,     c->mutable_heap_set);
            arr_f32           = ensure_heap_array(c, &c->var_heap_buf_srv_f32, c->t_img_buf_srv_f32, c->mutable_heap_set);
            arr_i32           = ensure_heap_array(c, &c->var_heap_buf_srv_i32, c->t_img_buf_srv_i32, c->mutable_heap_set);
            if (c->a8_rt_mask & XS_SHADER_RAW_WINDOW) ensure_raw_window_binding(c);
        }

        saved = c->sec_body;
        c->sec_body = c->sec_funcs;

        fn = alloc_id(c); p_heap = alloc_id(c); p_elem = alloc_id(c);
        p_bo = index_only ? 0u : alloc_id(c); p_meta = alloc_id(c);
        lbl_entry = alloc_id(c); lbl_r = alloc_id(c); lbl_f = alloc_id(c); lbl_u = alloc_id(c); lbl_i = alloc_id(c); lbl_m = alloc_id(c);

        spv_op(&c->sec_body, SpvOpFunction, 5);
        spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, SpvFunctionControlDontInlineMask); spv_put(&c->sec_body, *fn_type);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_heap);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_elem);
        if (p_bo)
        {
            spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_bo);
        }
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_meta);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_entry);

        tclass = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, p_meta, const_u32(c, 30));
        twin_slot = emit_typed_buffer_slot(c, p_heap, p_meta);
        if (non_uniform)
        {
            add_decor(c, p_heap, SpvDecorationNonUniform);
            add_decor(c, twin_slot, SpvDecorationNonUniform);
        }
        elem_i32 = emit_bitcast(c, c->t_i32, p_elem);

        spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
        spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
        spv_op(&c->sec_body, SpvOpSwitch, 9);
        spv_put(&c->sec_body, tclass); spv_put(&c->sec_body, lbl_r);
        spv_put(&c->sec_body, XS_TCLASS_FLOAT); spv_put(&c->sec_body, lbl_f);
        spv_put(&c->sec_body, XS_TCLASS_UINT);  spv_put(&c->sec_body, lbl_u);
        spv_put(&c->sec_body, XS_TCLASS_SINT);  spv_put(&c->sec_body, lbl_i);

        /* Raw/structured (tclass == 0): packed D16 data already occupies dwords. */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_r);
        {
            struct raw_window_range range = {0};
            UINT32 raw_slot = p_heap;

            if (!is_uav && (c->a8_rt_mask & XS_SHADER_RAW_WINDOW))
                range = emit_raw_window_binding(c, p_meta, &raw_slot);
            img = emit_heap_img_load(c, arr_raw, is_uav ? c->t_ptr_uc_img_buf_uav : c->t_ptr_uc_img_buf_srv,
                    is_uav ? c->t_img_buf_uav : c->t_img_buf_srv, raw_slot, non_uniform);
            base_dw = emit_raw_buffer_dword(c, p_elem, p_bo, p_meta);
            for (k = 0; k < raw_width; ++k)
            {
                UINT32 dw = k ? emit_binop(c, SpvOpIAdd, c->t_u32, base_dw, const_u32(c, k)) : base_dw;
                UINT32 ci, v4;

                if (range.last) dw = emit_raw_window_coord(c, dw, range);
                ci = emit_bitcast(c, c->t_i32, dw);
                v4 = emit_binop(c, op_read, c->t_v4u32, img, ci);
                d[k] = emit_extract(c, c->t_u32, v4, 0);
            }
        }
        for (; k < ARRAY_SIZE(d); ++k) d[k] = const_u32(c, 0);
        r_r = emit_pack_u32_n(c, d, ARRAY_SIZE(d));
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        /* Hardware typed FLOAT / UNORM / SNORM / SRGB (1 instruction) */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_f);
        img = emit_heap_img_load(c, arr_f32, is_uav ? c->t_ptr_uc_img_buf_uav_f32 : c->t_ptr_uc_img_buf_srv_f32,
                is_uav ? c->t_img_buf_uav_f32 : c->t_img_buf_srv_f32, twin_slot, non_uniform);
        r_f = emit_bitcast(c, c->t_v4u32, emit_binop(c, op_read, c->t_v4f32, img, elem_i32));
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        /* Hardware typed UINT (1 instruction) */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_u);
        img = emit_heap_img_load(c, arr_u32, is_uav ? c->t_ptr_uc_img_buf_uav_u32 : c->t_ptr_uc_img_buf_srv,
                is_uav ? c->t_img_buf_uav_u32 : c->t_img_buf_srv, twin_slot, non_uniform);
        r_u = emit_binop(c, op_read, c->t_v4u32, img, elem_i32);
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        /* Hardware typed SINT (1 instruction) */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_i);
        img = emit_heap_img_load(c, arr_i32, is_uav ? c->t_ptr_uc_img_buf_uav_i32 : c->t_ptr_uc_img_buf_srv_i32,
                is_uav ? c->t_img_buf_uav_i32 : c->t_img_buf_srv_i32, twin_slot, non_uniform);
        r_i = emit_bitcast(c, c->t_v4u32, emit_binop(c, op_read, c->t_v4i32, img, elem_i32));
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
        res = alloc_id(c);
        spv_op(&c->sec_body, SpvOpPhi, 11);
        spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, res);
        spv_put(&c->sec_body, r_r); spv_put(&c->sec_body, lbl_r);
        spv_put(&c->sec_body, r_f); spv_put(&c->sec_body, lbl_f);
        spv_put(&c->sec_body, r_u); spv_put(&c->sec_body, lbl_u);
        spv_put(&c->sec_body, r_i); spv_put(&c->sec_body, lbl_i);
        if (is_d16) res = emit_pack_d16_load_result(c, res, tclass, width);
        spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, res);
        spv_op(&c->sec_body, SpvOpFunctionEnd, 1);

        c->sec_funcs = c->sec_body;
        c->sec_body = saved;
        *helper = fn;
    }
    return *helper;
}

/* Hardware typed-buffer twin store helper for MUBUF buffer_store_format_* (is_d16=false) and _d16_* (is_d16=true).
 * Caller MUST guard the call with EXEC when exec != true!
 * The opcode fixes the width. Full dwords never need a halfword atomic update.
 *   signature: (heap_idx, elem_idx, byte_off, slot_meta, v0, v1, v2, v3) -> void */
static UINT32 ensure_fn_buf_store(struct spv_ctx *c, bool is_d16, UINT32 width, bool non_uniform)
{
    UINT32 *helper = &c->fn_buf_store[is_d16][width - 1][non_uniform ? 1 : 0];

    if (!*helper)
    {
        bool partial = is_d16 && (width & 1);
        struct spv_buf saved;
        UINT32 fn, p_heap, p_elem, p_bo, p_meta, p_v[4];
        UINT32 lbl_entry, lbl_r, lbl_f, lbl_u, lbl_i, lbl_m;
        UINT32 tclass, twin_slot, elem_i32, img, k;
        UINT32 arr_raw, arr_f32, arr_u32, arr_i32;

        if (!c->t_fn_buf_store)
        {
            c->t_fn_buf_store = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypeFunction, 11);
            spv_put(&c->sec_types, c->t_fn_buf_store);
            spv_put(&c->sec_types, c->t_void);
            for (k = 0; k < 8; ++k) spv_put(&c->sec_types, c->t_u32);
        }

        c->used_storage_img_write_nofmt = true;
        ensure_img_buf_uav_type(c);
        ensure_img_buf_uav_f32_type(c);
        ensure_img_buf_uav_u32_type(c);
        ensure_img_buf_uav_i32_type(c);
        arr_raw = ensure_heap_array(c, &c->var_heap_buf_uav,     c->t_img_buf_uav,     c->mutable_heap_set);
        arr_f32 = ensure_heap_array(c, &c->var_heap_buf_uav_f32, c->t_img_buf_uav_f32, c->mutable_heap_set);
        arr_u32 = ensure_heap_array(c, &c->var_heap_buf_uav_u32, c->t_img_buf_uav_u32, c->mutable_heap_set);
        arr_i32 = ensure_heap_array(c, &c->var_heap_buf_uav_i32, c->t_img_buf_uav_i32, c->mutable_heap_set);
        if (partial && !c->t_ptr_img_u32)
        {
            c->t_ptr_img_u32 = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypePointer, 4);
            spv_put(&c->sec_types, c->t_ptr_img_u32);
            spv_put(&c->sec_types, SpvStorageClassImage);
            spv_put(&c->sec_types, c->t_u32);
        }

        saved = c->sec_body;
        c->sec_body = c->sec_funcs;

        fn = alloc_id(c); p_heap = alloc_id(c); p_elem = alloc_id(c); p_bo = alloc_id(c); p_meta = alloc_id(c);
        for (k = 0; k < 4; ++k) p_v[k] = alloc_id(c);
        lbl_entry = alloc_id(c); lbl_r = alloc_id(c); lbl_f = alloc_id(c); lbl_u = alloc_id(c); lbl_i = alloc_id(c); lbl_m = alloc_id(c);

        spv_op(&c->sec_body, SpvOpFunction, 5);
        spv_put(&c->sec_body, c->t_void); spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, SpvFunctionControlDontInlineMask); spv_put(&c->sec_body, c->t_fn_buf_store);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_heap);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_elem);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_bo);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_meta);
        for (k = 0; k < 4; ++k)
        {
            spv_op(&c->sec_body, SpvOpFunctionParameter, 3);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_v[k]);
        }
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_entry);

        tclass = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, p_meta, const_u32(c, 30));
        twin_slot = emit_typed_buffer_slot(c, p_heap, p_meta);
        if (non_uniform)
        {
            add_decor(c, p_heap, SpvDecorationNonUniform);
            add_decor(c, twin_slot, SpvDecorationNonUniform);
        }
        elem_i32 = emit_bitcast(c, c->t_i32, p_elem);

        spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
        spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
        spv_op(&c->sec_body, SpvOpSwitch, 9);
        spv_put(&c->sec_body, tclass); spv_put(&c->sec_body, lbl_r);
        spv_put(&c->sec_body, XS_TCLASS_FLOAT); spv_put(&c->sec_body, lbl_f);
        spv_put(&c->sec_body, XS_TCLASS_UINT);  spv_put(&c->sec_body, lbl_u);
        spv_put(&c->sec_body, XS_TCLASS_SINT);  spv_put(&c->sec_body, lbl_i);

        /* Raw / structured (tclass == 0) */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_r);
        {
            UINT32 base_dw = is_d16 ? 0 : emit_binop(c, SpvOpShiftRightLogical, c->t_u32, p_bo, const_u32(c, 2));
            UINT32 words = is_d16 ? (width + 1) / 2 : width;
            UINT32 ptr_raw = alloc_id(c);

            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_uc_img_buf_uav); spv_put(&c->sec_body, ptr_raw);
            spv_put(&c->sec_body, arr_raw); spv_put(&c->sec_body, p_heap);
            if (non_uniform) add_decor(c, ptr_raw, SpvDecorationNonUniform);
            img = emit_load(c, c->t_img_buf_uav, ptr_raw);
            if (non_uniform) add_decor(c, img, SpvDecorationNonUniform);
            for (k = 0; k < words; ++k)
            {
                UINT32 bo = p_bo, dw = base_dw, coord;

                if (is_d16)
                {
                    if (k) bo = emit_binop(c, SpvOpIAdd, c->t_u32, p_bo, const_u32(c, k * 4));
                    dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, bo, const_u32(c, 2));
                }
                else if (k)
                    dw = emit_binop(c, SpvOpIAdd, c->t_u32, base_dw, const_u32(c, k));
                coord = emit_bitcast(c, c->t_i32, dw);
                if (partial && k + 1 == words)
                {
                    UINT32 shift = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bo, const_u32(c, 2)), const_u32(c, 3));
                    UINT32 clear = emit_unop(c, SpvOpNot, c->t_u32,
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 0xffff), shift));
                    UINT32 insert = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, p_v[k], const_u32(c, 0xffff)), shift);
                    UINT32 texel_ptr = alloc_id(c);

                    spv_op(&c->sec_body, SpvOpImageTexelPointer, 6);
                    spv_put(&c->sec_body, c->t_ptr_img_u32); spv_put(&c->sec_body, texel_ptr);
                    spv_put(&c->sec_body, ptr_raw); spv_put(&c->sec_body, coord); spv_put(&c->sec_body, const_u32(c, 0));
                    spv_op(&c->sec_body, SpvOpAtomicAnd, 7);
                    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, alloc_id(c)); spv_put(&c->sec_body, texel_ptr);
                    spv_put(&c->sec_body, const_u32(c, SpvScopeDevice)); spv_put(&c->sec_body, const_u32(c, 0));
                    spv_put(&c->sec_body, clear);
                    spv_op(&c->sec_body, SpvOpAtomicOr, 7);
                    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, alloc_id(c)); spv_put(&c->sec_body, texel_ptr);
                    spv_put(&c->sec_body, const_u32(c, SpvScopeDevice)); spv_put(&c->sec_body, const_u32(c, 0));
                    spv_put(&c->sec_body, insert);
                }
                else
                {
                    UINT32 v4 = alloc_id(c);

                    spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                    spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, v4);
                    spv_put(&c->sec_body, p_v[k]); spv_put(&c->sec_body, const_u32(c, 0));
                    spv_put(&c->sec_body, const_u32(c, 0)); spv_put(&c->sec_body, const_u32(c, 0));
                    spv_op(&c->sec_body, SpvOpImageWrite, 4);
                    spv_put(&c->sec_body, img); spv_put(&c->sec_body, coord); spv_put(&c->sec_body, v4);
                }
            }
        }
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        /* Hardware typed FLOAT / UNORM / SNORM (1 OpImageWrite) */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_f);
        {
            UINT32 v4f;
            img = emit_heap_img_load(c, arr_f32, c->t_ptr_uc_img_buf_uav_f32, c->t_img_buf_uav_f32, twin_slot, non_uniform);
            if (!is_d16)
            {
                UINT32 v4u = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, v4u);
                for (k = 0; k < 4; ++k) spv_put(&c->sec_body, p_v[k]);
                v4f = emit_bitcast(c, c->t_v4f32, v4u);
            }
            else
            {
                UINT32 h01 = emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, p_v[0]);
                UINT32 h23 = emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, p_v[1]);
                UINT32 c0 = emit_extract(c, c->t_f32, h01, 0), c1 = emit_extract(c, c->t_f32, h01, 1);
                UINT32 c2 = emit_extract(c, c->t_f32, h23, 0), c3 = emit_extract(c, c->t_f32, h23, 1);
                v4f = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, v4f);
                spv_put(&c->sec_body, c0); spv_put(&c->sec_body, c1); spv_put(&c->sec_body, c2); spv_put(&c->sec_body, c3);
            }
            spv_op(&c->sec_body, SpvOpImageWrite, 4);
            spv_put(&c->sec_body, img); spv_put(&c->sec_body, elem_i32); spv_put(&c->sec_body, v4f);
        }
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        /* Hardware typed UINT (1 OpImageWrite) */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_u);
        {
            UINT32 v4u = alloc_id(c);
            img = emit_heap_img_load(c, arr_u32, c->t_ptr_uc_img_buf_uav_u32, c->t_img_buf_uav_u32, twin_slot, non_uniform);
            if (!is_d16)
            {
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, v4u);
                for (k = 0; k < 4; ++k) spv_put(&c->sec_body, p_v[k]);
            }
            else
            {
                UINT32 c0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, p_v[0], const_u32(c, 0xffffu));
                UINT32 c1 = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, p_v[0], const_u32(c, 16));
                UINT32 c2 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, p_v[1], const_u32(c, 0xffffu));
                UINT32 c3 = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, p_v[1], const_u32(c, 16));
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, v4u);
                spv_put(&c->sec_body, c0); spv_put(&c->sec_body, c1); spv_put(&c->sec_body, c2); spv_put(&c->sec_body, c3);
            }
            spv_op(&c->sec_body, SpvOpImageWrite, 4);
            spv_put(&c->sec_body, img); spv_put(&c->sec_body, elem_i32); spv_put(&c->sec_body, v4u);
        }
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        /* Hardware typed SINT (1 OpImageWrite) */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_i);
        {
            UINT32 v4i;
            img = emit_heap_img_load(c, arr_i32, c->t_ptr_uc_img_buf_uav_i32, c->t_img_buf_uav_i32, twin_slot, non_uniform);
            if (!is_d16)
            {
                UINT32 v4u = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, v4u);
                for (k = 0; k < 4; ++k) spv_put(&c->sec_body, p_v[k]);
                v4i = emit_bitcast(c, c->t_v4i32, v4u);
            }
            else
            {
                UINT32 s0 = emit_bitcast(c, c->t_i32, p_v[0]), s1 = emit_bitcast(c, c->t_i32, p_v[1]);
                UINT32 c0 = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, s0, const_u32(c, 0),  const_u32(c, 16));
                UINT32 c1 = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, s0, const_u32(c, 16), const_u32(c, 16));
                UINT32 c2 = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, s1, const_u32(c, 0),  const_u32(c, 16));
                UINT32 c3 = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, s1, const_u32(c, 16), const_u32(c, 16));
                v4i = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                spv_put(&c->sec_body, c->t_v4i32); spv_put(&c->sec_body, v4i);
                spv_put(&c->sec_body, c0); spv_put(&c->sec_body, c1); spv_put(&c->sec_body, c2); spv_put(&c->sec_body, c3);
            }
            spv_op(&c->sec_body, SpvOpImageWrite, 4);
            spv_put(&c->sec_body, img); spv_put(&c->sec_body, elem_i32); spv_put(&c->sec_body, v4i);
        }
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
        spv_op(&c->sec_body, SpvOpReturn, 1);
        spv_op(&c->sec_body, SpvOpFunctionEnd, 1);

        c->sec_funcs = c->sec_body;
        c->sec_body = saved;
        *helper = fn;
    }
    return *helper;
}

static UINT32 emit_pack_u32_n(struct spv_ctx *c, const UINT32 *vals, UINT32 n)
{
    UINT32 id, i;
    if (n == 1u) return vals[0];
    id = alloc_id(c);
    spv_op(&c->sec_body, SpvOpCompositeConstruct, 3u + n);
    spv_put(&c->sec_body, (n == 2u) ? c->t_v2u32 : (n == 3u) ? c->t_v3u32 : c->t_v4u32);
    spv_put(&c->sec_body, id);
    for (i = 0; i < n; ++i) spv_put(&c->sec_body, vals[i]);
    return id;
}

static UINT32 emit_img_op_read(struct spv_ctx *c, bool is_uav, bool is_ms, UINT32 res_t,
        UINT32 img, UINT32 coord_vec, UINT32 aux)
{
    UINT32 res = alloc_id(c);
    if (is_uav)
    {
        if (is_ms)
        {
            spv_op(&c->sec_body, SpvOpImageRead, 7);
            spv_put(&c->sec_body, res_t); spv_put(&c->sec_body, res);
            spv_put(&c->sec_body, img); spv_put(&c->sec_body, coord_vec);
            spv_put(&c->sec_body, SpvImageOperandsSampleMask); spv_put(&c->sec_body, aux);
        }
        else
        {
            spv_op(&c->sec_body, SpvOpImageRead, 5);
            spv_put(&c->sec_body, res_t); spv_put(&c->sec_body, res);
            spv_put(&c->sec_body, img); spv_put(&c->sec_body, coord_vec);
        }
    }
    else
    {
        spv_op(&c->sec_body, SpvOpImageFetch, 7);
        spv_put(&c->sec_body, res_t); spv_put(&c->sec_body, res);
        spv_put(&c->sec_body, img); spv_put(&c->sec_body, coord_vec);
        spv_put(&c->sec_body, is_ms ? SpvImageOperandsSampleMask : SpvImageOperandsLodMask);
        spv_put(&c->sec_body, aux);
    }
    return res;
}

static const UINT32 packed_b5_channel_shift[] = {10, 5, 0, 15};

static UINT32 emit_img_tclass(struct spv_ctx *c, UINT32 slot_meta, bool packed_b5)
{
    UINT32 tclass = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, slot_meta, const_u32(c, 30));

    if (packed_b5)
    {
        UINT32 packed = emit_binop(c, SpvOpIEqual, c->t_bool, slot_meta, const_u32(c, XS_SLOT_META_PACKED_B5));
        tclass = emit_triop(c, SpvOpSelect, c->t_u32, packed, const_u32(c, XS_TCLASS_PACKED_B5), tclass);
    }

    return tclass;
}

static UINT32 emit_unpack_b5(struct spv_ctx *c, UINT32 texel)
{
    UINT32 i, channels[4];

    for (i = 0; i < ARRAY_SIZE(channels); ++i)
    {
        UINT32 channel = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, texel,
                const_u32(c, packed_b5_channel_shift[i]), const_u32(c, i == 3 ? 1 : 5));
        channel = emit_unop(c, SpvOpConvertUToF, c->t_f32, channel);
        if (i != 3)
            channel = emit_binop(c, SpvOpFDiv, c->t_f32, channel, const_f32_val(c, 31.0f));
        channels[i] = emit_bitcast(c, c->t_u32, channel);
    }

    return emit_pack_u32_n(c, channels, ARRAY_SIZE(channels));
}

/* Typed texture load helper for MIMG image_load* / image_msaa_load:
 * Dispatches on tclass = slot_meta >> 30 (default=%float, UINT=%uint, SINT=%int) so NVIDIA Vulkan
 * never flushes subnormal integer bit patterns (e.g. R32_UINT / R8_UINT / stencil) through %v4float.
 *   signature: (heap_idx, c0, c1, c2, aux_lod_or_sample, slot_meta) -> v4u32 */
static UINT32 ensure_fn_img_load(struct spv_ctx *c, UINT8 eff_dim, bool is_uav, bool non_uniform)
{
    UINT8 d = eff_dim & 7u;
    UINT32 u = is_uav ? 1u : 0u;
    UINT32 nu = non_uniform ? 1u : 0u;
    if (!c->fn_img_load[u][d][nu])
    {
        struct spv_buf saved;
        bool is_ms = (d == 6u || d == 7u);
        bool packed_b5 = is_uav && !is_ms && c->packed_b5_uav;
        UINT32 coord_cnt = (d == 0u) ? 1u : (d == 1u || d == 4u || d == 6u) ? 2u : 3u;
        UINT32 fn, p_heap, p_c[3], p_aux, p_meta;
        UINT32 lbl_entry, lbl_f, lbl_u, lbl_i, lbl_m, lbl_packed = 0;
        UINT32 tclass, coord_vec, img, r_f, r_u, r_i, r_packed = 0, res, k;
        UINT32 arr_f32, arr_u32, arr_i32;

        if (!c->t_fn_img_load)
        {
            c->t_fn_img_load = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypeFunction, 9);
            spv_put(&c->sec_types, c->t_fn_img_load);
            spv_put(&c->sec_types, c->t_v4u32);
            for (k = 0; k < 6; ++k) spv_put(&c->sec_types, c->t_u32);
        }

        if (is_uav)
        {
            c->used_storage_img_read_nofmt = true;
            ensure_img_dim_uav(c, d);
            ensure_img_dim_uav_u32_unk(c, d);
            ensure_img_dim_uav_i32_unk(c, d);
            arr_f32 = ensure_heap_array(c, &c->var_heap_tex_dim_uav[d],         c->t_img_dim_uav[d],         c->mutable_heap_set);
            arr_u32 = ensure_heap_array(c, &c->var_heap_tex_dim_uav_u32_unk[d], c->t_img_dim_uav_u32_unk[d], c->mutable_heap_set);
            arr_i32 = ensure_heap_array(c, &c->var_heap_tex_dim_uav_i32_unk[d], c->t_img_dim_uav_i32_unk[d], c->mutable_heap_set);
        }
        else
        {
            ensure_img_dim_srv(c, d);
            ensure_img_dim_srv_u32(c, d);
            ensure_img_dim_srv_i32(c, d);
            arr_f32 = ensure_heap_array(c, &c->var_heap_tex_dim_srv[d],     c->t_img_dim_srv[d],     c->mutable_heap_set);
            arr_u32 = ensure_heap_array(c, &c->var_heap_tex_dim_srv_u32[d], c->t_img_dim_srv_u32[d], c->mutable_heap_set);
            arr_i32 = ensure_heap_array(c, &c->var_heap_tex_dim_srv_i32[d], c->t_img_dim_srv_i32[d], c->mutable_heap_set);
        }

        saved = c->sec_body;
        c->sec_body = c->sec_funcs;

        fn = alloc_id(c); p_heap = alloc_id(c);
        for (k = 0; k < 3; ++k) p_c[k] = alloc_id(c);
        p_aux = alloc_id(c); p_meta = alloc_id(c);
        lbl_entry = alloc_id(c); lbl_f = alloc_id(c); lbl_u = alloc_id(c); lbl_i = alloc_id(c); lbl_m = alloc_id(c);
        if (packed_b5) lbl_packed = alloc_id(c);

        spv_op(&c->sec_body, SpvOpFunction, 5);
        spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, SpvFunctionControlDontInlineMask); spv_put(&c->sec_body, c->t_fn_img_load);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_heap);
        for (k = 0; k < 3; ++k)
        {
            spv_op(&c->sec_body, SpvOpFunctionParameter, 3);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_c[k]);
        }
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_aux);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_meta);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_entry);

        tclass = emit_img_tclass(c, p_meta, packed_b5);
        if (non_uniform) add_decor(c, p_heap, SpvDecorationNonUniform);
        coord_vec = emit_pack_u32_n(c, p_c, coord_cnt);

        spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
        spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
        spv_op(&c->sec_body, SpvOpSwitch, packed_b5 ? 9 : 7);
        spv_put(&c->sec_body, tclass); spv_put(&c->sec_body, lbl_f);
        spv_put(&c->sec_body, XS_TCLASS_UINT); spv_put(&c->sec_body, lbl_u);
        spv_put(&c->sec_body, XS_TCLASS_SINT); spv_put(&c->sec_body, lbl_i);
        if (packed_b5)
        {
            spv_put(&c->sec_body, XS_TCLASS_PACKED_B5); spv_put(&c->sec_body, lbl_packed);
        }

        /* Default: FLOAT / UNORM / SNORM / SRGB / depth */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_f);
        img = emit_heap_img_load(c, arr_f32,
                is_uav ? c->t_ptr_uc_img_dim_uav[d] : c->t_ptr_uc_img_dim_srv[d],
                is_uav ? c->t_img_dim_uav[d] : c->t_img_dim_srv[d], p_heap, non_uniform);
        r_f = emit_bitcast(c, c->t_v4u32, emit_img_op_read(c, is_uav, is_ms, c->t_v4f32, img, coord_vec, p_aux));
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        /* UINT (including X24_TYPELESS_G8_UINT / X32_TYPELESS_G8X24_UINT stencil) */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_u);
        img = emit_heap_img_load(c, arr_u32,
                is_uav ? c->t_ptr_uc_img_dim_uav_u32_unk[d] : c->t_ptr_uc_img_dim_srv_u32[d],
                is_uav ? c->t_img_dim_uav_u32_unk[d] : c->t_img_dim_srv_u32[d], p_heap, non_uniform);
        r_u = emit_img_op_read(c, is_uav, is_ms, c->t_v4u32, img, coord_vec, p_aux);
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        /* SINT */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_i);
        img = emit_heap_img_load(c, arr_i32,
                is_uav ? c->t_ptr_uc_img_dim_uav_i32_unk[d] : c->t_ptr_uc_img_dim_srv_i32[d],
                is_uav ? c->t_img_dim_uav_i32_unk[d] : c->t_img_dim_srv_i32[d], p_heap, non_uniform);
        r_i = emit_bitcast(c, c->t_v4u32, emit_img_op_read(c, is_uav, is_ms, c->t_v4i32, img, coord_vec, p_aux));
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        if (packed_b5)
        {
            UINT32 raw;

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_packed);
            img = emit_heap_img_load(c, arr_u32, c->t_ptr_uc_img_dim_uav_u32_unk[d],
                    c->t_img_dim_uav_u32_unk[d], p_heap, non_uniform);
            raw = emit_img_op_read(c, true, false, c->t_v4u32, img, coord_vec, p_aux);
            r_packed = emit_unpack_b5(c, emit_extract(c, c->t_u32, raw, 0));
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);
        }

        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
        res = alloc_id(c);
        spv_op(&c->sec_body, SpvOpPhi, packed_b5 ? 11 : 9);
        spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, res);
        spv_put(&c->sec_body, r_f); spv_put(&c->sec_body, lbl_f);
        spv_put(&c->sec_body, r_u); spv_put(&c->sec_body, lbl_u);
        spv_put(&c->sec_body, r_i); spv_put(&c->sec_body, lbl_i);
        if (packed_b5)
        {
            spv_put(&c->sec_body, r_packed); spv_put(&c->sec_body, lbl_packed);
        }
        spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, res);
        spv_op(&c->sec_body, SpvOpFunctionEnd, 1);

        c->sec_funcs = c->sec_body;
        c->sec_body = saved;
        c->fn_img_load[u][d][nu] = fn;
    }
    return c->fn_img_load[u][d][nu];
}

static void emit_img_op_write(struct spv_ctx *c, bool is_ms, UINT32 img, UINT32 coord_vec, UINT32 val, UINT32 sample_id)
{
    if (is_ms)
    {
        spv_op(&c->sec_body, SpvOpImageWrite, 6);
        spv_put(&c->sec_body, img); spv_put(&c->sec_body, coord_vec); spv_put(&c->sec_body, val);
        spv_put(&c->sec_body, SpvImageOperandsSampleMask); spv_put(&c->sec_body, sample_id);
    }
    else
    {
        spv_op(&c->sec_body, SpvOpImageWrite, 4);
        spv_put(&c->sec_body, img); spv_put(&c->sec_body, coord_vec); spv_put(&c->sec_body, val);
    }
}

static UINT32 emit_pack_b5(struct spv_ctx *c, const UINT32 channels[4], bool is_d16)
{
    UINT32 packed = const_u32(c, 0), i;

    for (i = 0; i < 4; ++i)
    {
        UINT32 value = is_d16 ? emit_extract(c, c->t_f32,
                emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, channels[i]), 0)
                : emit_bitcast(c, c->t_f32, channels[i]);
        value = emit_glsl3(c, GLSLstd450NClamp, c->t_f32, value,
                const_f32_val(c, 0.0f), const_f32_val(c, 1.0f));
        if (i != 3)
            value = emit_binop(c, SpvOpFMul, c->t_f32, value, const_f32_val(c, 31.0f));
        value = emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, value);
        value = emit_unop(c, SpvOpConvertFToU, c->t_u32, value);
        value = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, value, const_u32(c, packed_b5_channel_shift[i]));
        packed = emit_binop(c, SpvOpBitwiseOr, c->t_u32, packed, value);
    }

    return packed;
}

/* Typed texture store helper for MIMG image_store* (is_d16=false) and image_store*_d16 (is_d16=true).
 * Caller MUST guard the call with EXEC when exec != true!
 * For is_d16=true, caller passes each channel's raw 16-bit half in the low 16 bits of v0..v3.
 *   signature: (heap_idx, c0, c1, c2, sample_id, v0, v1, v2, v3, slot_meta) -> void */
static UINT32 ensure_fn_img_store(struct spv_ctx *c, UINT8 eff_dim, bool is_d16, bool non_uniform)
{
    UINT8 d = eff_dim & 7u;
    UINT32 di = is_d16 ? 1u : 0u;
    UINT32 nu = non_uniform ? 1u : 0u;
    if (!c->fn_img_store[di][d][nu])
    {
        struct spv_buf saved;
        bool is_ms = (d == 6u || d == 7u);
        bool packed_b5 = !is_ms && c->packed_b5_uav;
        UINT32 coord_cnt = (d == 0u) ? 1u : (d == 1u || d == 4u || d == 6u) ? 2u : 3u;
        UINT32 fn, p_heap, p_c[3], p_sample, p_v[4], p_meta;
        UINT32 lbl_entry, lbl_f, lbl_u, lbl_i, lbl_m, lbl_packed = 0;
        UINT32 tclass, coord_vec, img, k;
        UINT32 arr_f32, arr_u32, arr_i32;

        if (!c->t_fn_img_store)
        {
            c->t_fn_img_store = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypeFunction, 13);
            spv_put(&c->sec_types, c->t_fn_img_store);
            spv_put(&c->sec_types, c->t_void);
            for (k = 0; k < 10; ++k) spv_put(&c->sec_types, c->t_u32);
        }

        c->used_storage_img_write_nofmt = true;
        ensure_img_dim_uav(c, d);
        ensure_img_dim_uav_u32_unk(c, d);
        ensure_img_dim_uav_i32_unk(c, d);
        arr_f32 = ensure_heap_array(c, &c->var_heap_tex_dim_uav[d],         c->t_img_dim_uav[d],         c->mutable_heap_set);
        arr_u32 = ensure_heap_array(c, &c->var_heap_tex_dim_uav_u32_unk[d], c->t_img_dim_uav_u32_unk[d], c->mutable_heap_set);
        arr_i32 = ensure_heap_array(c, &c->var_heap_tex_dim_uav_i32_unk[d], c->t_img_dim_uav_i32_unk[d], c->mutable_heap_set);

        saved = c->sec_body;
        c->sec_body = c->sec_funcs;

        fn = alloc_id(c); p_heap = alloc_id(c);
        for (k = 0; k < 3; ++k) p_c[k] = alloc_id(c);
        p_sample = alloc_id(c);
        for (k = 0; k < 4; ++k) p_v[k] = alloc_id(c);
        p_meta = alloc_id(c);
        lbl_entry = alloc_id(c); lbl_f = alloc_id(c); lbl_u = alloc_id(c); lbl_i = alloc_id(c); lbl_m = alloc_id(c);
        if (packed_b5) lbl_packed = alloc_id(c);

        spv_op(&c->sec_body, SpvOpFunction, 5);
        spv_put(&c->sec_body, c->t_void); spv_put(&c->sec_body, fn);
        spv_put(&c->sec_body, SpvFunctionControlDontInlineMask); spv_put(&c->sec_body, c->t_fn_img_store);
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_heap);
        for (k = 0; k < 3; ++k)
        {
            spv_op(&c->sec_body, SpvOpFunctionParameter, 3);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_c[k]);
        }
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_sample);
        for (k = 0; k < 4; ++k)
        {
            spv_op(&c->sec_body, SpvOpFunctionParameter, 3);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_v[k]);
        }
        spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, p_meta);
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_entry);

        tclass = emit_img_tclass(c, p_meta, packed_b5);
        if (non_uniform) add_decor(c, p_heap, SpvDecorationNonUniform);
        coord_vec = emit_pack_u32_n(c, p_c, coord_cnt);

        spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
        spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
        spv_op(&c->sec_body, SpvOpSwitch, packed_b5 ? 9 : 7);
        spv_put(&c->sec_body, tclass); spv_put(&c->sec_body, lbl_f);
        spv_put(&c->sec_body, XS_TCLASS_UINT); spv_put(&c->sec_body, lbl_u);
        spv_put(&c->sec_body, XS_TCLASS_SINT); spv_put(&c->sec_body, lbl_i);
        if (packed_b5)
        {
            spv_put(&c->sec_body, XS_TCLASS_PACKED_B5); spv_put(&c->sec_body, lbl_packed);
        }

        /* Default: FLOAT / UNORM / SNORM */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_f);
        {
            UINT32 v4f;
            img = emit_heap_img_load(c, arr_f32, c->t_ptr_uc_img_dim_uav[d], c->t_img_dim_uav[d], p_heap, non_uniform);
            if (!is_d16)
            {
                v4f = emit_bitcast(c, c->t_v4f32, emit_pack_u32_n(c, p_v, 4u));
            }
            else
            {
                UINT32 fc[4];
                for (k = 0; k < 4; ++k)
                    fc[k] = emit_extract(c, c->t_f32, emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, p_v[k]), 0);
                v4f = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, v4f);
                for (k = 0; k < 4; ++k) spv_put(&c->sec_body, fc[k]);
            }
            emit_img_op_write(c, is_ms, img, coord_vec, v4f, p_sample);
        }
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        /* UINT */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_u);
        {
            UINT32 v4u = emit_pack_u32_n(c, p_v, 4u);
            img = emit_heap_img_load(c, arr_u32, c->t_ptr_uc_img_dim_uav_u32_unk[d], c->t_img_dim_uav_u32_unk[d], p_heap, non_uniform);
            emit_img_op_write(c, is_ms, img, coord_vec, v4u, p_sample);
        }
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        /* SINT */
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_i);
        {
            UINT32 v4i;
            img = emit_heap_img_load(c, arr_i32, c->t_ptr_uc_img_dim_uav_i32_unk[d], c->t_img_dim_uav_i32_unk[d], p_heap, non_uniform);
            if (!is_d16)
            {
                v4i = emit_bitcast(c, c->t_v4i32, emit_pack_u32_n(c, p_v, 4u));
            }
            else
            {
                UINT32 ic[4];
                for (k = 0; k < 4; ++k)
                    ic[k] = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                            emit_bitcast(c, c->t_i32, p_v[k]), const_u32(c, 0), const_u32(c, 16));
                v4i = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                spv_put(&c->sec_body, c->t_v4i32); spv_put(&c->sec_body, v4i);
                for (k = 0; k < 4; ++k) spv_put(&c->sec_body, ic[k]);
            }
            emit_img_op_write(c, is_ms, img, coord_vec, v4i, p_sample);
        }
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

        if (packed_b5)
        {
            UINT32 channels[4];

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_packed);
            channels[0] = emit_pack_b5(c, p_v, is_d16);
            channels[1] = channels[2] = channels[3] = const_u32(c, 0);
            img = emit_heap_img_load(c, arr_u32, c->t_ptr_uc_img_dim_uav_u32_unk[d],
                    c->t_img_dim_uav_u32_unk[d], p_heap, non_uniform);
            emit_img_op_write(c, false, img, coord_vec, emit_pack_u32_n(c, channels, 4), p_sample);
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);
        }

        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
        spv_op(&c->sec_body, SpvOpReturn, 1);
        spv_op(&c->sec_body, SpvOpFunctionEnd, 1);

        c->sec_funcs = c->sec_body;
        c->sec_body = saved;
        c->fn_img_store[di][d][nu] = fn;
    }
    return c->fn_img_store[di][d][nu];
}

/* Typed buffer load (tbuffer_load_format_* / tbuffer_load_format_d16_*): fetch the element at byte_off
 * and convert each requested component with exact rounded UNORM/SNORM quotients and 10/11-bit float widening. */
static void emit_typed_buffer_load(struct spv_ctx *c, UINT8 sbase, UINT32 byte_off, UINT32 fmt, UINT32 nreq, UINT32 vdata, bool is_d16)
{
    struct xs_buf_fmt bf;
    UINT32 k, total = 0, dw[4] = {0}, ch[4] = {0}, ndw, shift_id = 0;
    BOOL is_int;
    if (!xs_buf_fmt_info(fmt, &bf))
    {
        UINT32 regs = is_d16 ? ((nreq + 1u) / 2u) : nreq;
        note_gap(c, XS_GAP_APPROX, GFX10_ENC_MTBUF, 0x100u | fmt);
        emit_buffer_read_dwords(c, sbase, byte_off, regs, dw);
        for (k = 0; k < regs; ++k) wr_v_u32(c, vdata + k, dw[k]);
        return;
    }
    is_int = (bf.type == 4 || bf.type == 5);
    for (k = 0; k < bf.n; ++k) total += bf.bits[k];
    ndw = (total + 31u) / 32u;
    emit_buffer_read_dwords(c, sbase, byte_off, ndw, dw);
    if (total < 32u) /* sub-dword element: may start at any byte (buffer reads are dword aligned) */
    {
        shift_id = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, byte_off, const_u32(c, 3)), const_u32(c, 3));
        dw[0] = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, dw[0], shift_id);
    }
    for (k = 0; k < nreq; ++k)
    {
        UINT32 r;
        if (k >= bf.n)
        {
            r = const_u32(c, k == 3 ? (is_int ? 1u : 0x3f800000u) : 0u);
        }
        else
        {
            UINT32 b = bf.bits[k], bitoff = 0, j, word, lo, raw;
            BOOL sgn = (bf.type == 1 || bf.type == 3 || bf.type == 5);
            for (j = 0; j < k; ++j) bitoff += bf.bits[j];
            word = bitoff / 32u; lo = bitoff % 32u;
            if (b == 32u)
                raw = dw[word];
            else if (sgn)
                raw = emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                        emit_bitcast(c, c->t_i32, dw[word]), const_u32(c, lo), const_u32(c, b)));
            else
                raw = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, dw[word], const_u32(c, lo), const_u32(c, b));
            switch (bf.type)
            {
            case 0: /* UNORM: exact rounded quotient */
                r = emit_normalized_magnitude(c, raw, b);
                break;
            case 1: /* SNORM: exact rounded quotient with lowest two codes -> -1.0 */
            {
                UINT32 sx = emit_bitcast(c, c->t_i32, raw);
                UINT32 is_n = emit_binop(c, SpvOpSLessThan, c->t_bool, sx, const_i32(c, 0));
                UINT32 mag = emit_bitcast(c, c->t_u32,
                        emit_triop(c, SpvOpSelect, c->t_i32, is_n, emit_unop(c, SpvOpSNegate, c->t_i32, sx), sx));
                UINT32 sign = emit_triop(c, SpvOpSelect, c->t_u32, is_n, const_u32(c, 0x80000000u), const_u32(c, 0));
                mag = emit_glsl2(c, GLSLstd450UMin, c->t_u32, mag, const_u32(c, (1u << (b - 1)) - 1));
                r = emit_binop(c, SpvOpBitwiseOr, c->t_u32, sign, emit_normalized_magnitude(c, mag, b - 1));
                break;
            }
            case 2: r = emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpConvertUToF, c->t_f32, raw)); break;
            case 3: r = emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpConvertSToF, c->t_f32, emit_bitcast(c, c->t_i32, raw))); break;
            case 4: case 5: r = raw; break;
            default: /* FLOAT */
                if (b == 32u) r = raw;
                else if (b == 16u)
                    r = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, raw), 0));
                else if (b == 11u || b == 10u)
                {
                    UINT32 h = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, raw, const_u32(c, b == 11u ? 4u : 5u));
                    r = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, h), 0));
                }
                else
                {
                    note_gap(c, XS_GAP_APPROX, GFX10_ENC_MTBUF, 0x100u | fmt);
                    r = raw;
                }
                break;
            }
        }
        ch[k] = r;
    }
    if (!is_d16)
    {
        for (k = 0; k < nreq; ++k) wr_v_u32(c, vdata + k, ch[k]);
    }
    else
    {
        UINT32 regs = (nreq + 1u) / 2u;
        for (k = 0; k < regs; ++k)
        {
            UINT32 c0 = ch[k * 2u];
            UINT32 c1 = (k * 2u + 1u < nreq) ? ch[k * 2u + 1u] : const_u32(c, 0);
            UINT32 pk;
            if (is_int)
            {
                pk = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, c0, const_u32(c, 0xffffu));
                if (k * 2u + 1u < nreq)
                    pk = emit_binop(c, SpvOpBitwiseOr, c->t_u32, pk,
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, c1, const_u32(c, 16)));
            }
            else
            {
                UINT32 f0 = emit_bitcast(c, c->t_f32, c0);
                UINT32 f1 = emit_bitcast(c, c->t_f32, c1);
                UINT32 v2 = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 5);
                spv_put(&c->sec_body, c->t_v2f32); spv_put(&c->sec_body, v2);
                spv_put(&c->sec_body, f0);
                spv_put(&c->sec_body, f1);
                pk = emit_glsl1(c, GLSLstd450PackHalf2x16, c->t_u32, v2);
                if (k * 2u + 1u >= nreq)
                    pk = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, pk, const_u32(c, 0xffffu));
            }
            wr_v_u32(c, vdata + k, pk);
        }
    }
}

static void emit_buffer_write_dwords(struct spv_ctx *c, UINT8 sbase, UINT32 byte_offset,
        UINT32 count, UINT32 vdata, const UINT32 *ssa_vals)
{
    const struct sgpr_prov *p = (sbase < MAX_SGPRS) ? &c->prov[sbase] : NULL;
    UINT32 img = 0, guard, next = 0, k;
    UINT32 values[4];

    if (!count) return;
    /* Fetch source registers outside the EXEC branch. The emitter can
     * forward these values to successor instructions in the guest block.
     * ssa_vals supplies already-computed dwords for a 64-bit atomic update. */
    for (k = 0; k < count; ++k) values[k] = ssa_vals ? ssa_vals[k] : rd_v_u32(c, vdata + k);
    guard = load_exec_bool(c);

    if (p && (p->kind == PROV_HEAP_UAV || p->kind == PROV_HEAP_SRV || p->kind == PROV_DESC_TABLE))
    {
        UINT32 fixed = get_fixed_desc_idx(c, sbase);
        bool is_dyn = p->dyn_idx_var && !fixed;
        bool is_nu = is_dyn && !cur_sbase_uniform(c);
        bool can_cache = (c->bb_cache_active && p->kind != PROV_DESC_TABLE);
        UINT32 cache_off = is_dyn ? 0u : p->static_offset_descs;
        UINT32 ci;
        if (can_cache)
        {
            for (ci = 0; ci < c->bb_buf_cache_cnt; ++ci)
            {
                if (c->bb_buf_cache[ci].eff_kind == (UINT32)PROV_HEAP_UAV
                        && c->bb_buf_cache[ci].dyn_idx_var == p->dyn_idx_var
                        && c->bb_buf_cache[ci].static_off == cache_off
                        && c->bb_buf_cache[ci].is_nu == is_nu)
                {
                    img = c->bb_buf_cache[ci].res_id;
                    break;
                }
            }
        }
        if (!img)
        {
            UINT32 arr, ptr, heap_idx;
            if (p->kind == PROV_DESC_TABLE)
            {
                heap_idx = table_slot_to_host(c, p->pc_table_idx, p->static_offset_descs, count > 1);
                is_dyn = false;
                is_nu = false;
            }
            else if (fixed) { heap_idx = fixed; is_nu = false; }
            else heap_idx = is_dyn ? emit_load(c, c->t_u32, p->dyn_idx_var) : heap_idx_const(c, p->static_offset_descs);
            if (is_nu) add_decor(c, heap_idx, SpvDecorationNonUniform);
            ensure_img_buf_uav_type(c);
            arr = ensure_heap_array(c, &c->var_heap_buf_uav, c->t_img_buf_uav, c->mutable_heap_set);
            ptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_uc_img_buf_uav);
            spv_put(&c->sec_body, ptr);
            spv_put(&c->sec_body, arr);
            spv_put(&c->sec_body, heap_idx);
            if (is_nu) add_decor(c, ptr, SpvDecorationNonUniform);
            img = emit_load(c, c->t_img_buf_uav, ptr);
            if (is_nu) add_decor(c, img, SpvDecorationNonUniform);
            if (can_cache && c->bb_buf_cache_cnt < ARRAY_SIZE(c->bb_buf_cache))
            {
                ci = c->bb_buf_cache_cnt++;
                c->bb_buf_cache[ci].eff_kind = (UINT32)PROV_HEAP_UAV;
                c->bb_buf_cache[ci].dyn_idx_var = p->dyn_idx_var;
                c->bb_buf_cache[ci].static_off = cache_off;
                c->bb_buf_cache[ci].res_id = img;
                c->bb_buf_cache[ci].is_nu = is_nu;
            }
        }
    }
    else if (p && p->kind == PROV_ROOT_UAV)
    {
        UINT32 uav = get_root_var(c, p->binding, 1);
        if (uav)
            img = emit_load(c, c->t_img_buf_uav, uav);
    }
    else
    {
        for (k = 0; k < count; ++k)
        {
            if (note_zero_fallback(c, XS_GAP_OP_ZERO_BUF_WRITE) && !c->warned_zero_buf_read && c->prog)
            {
                c->warned_zero_buf_read = true;
                WARN("ZERO_BUF_WRITE hash=%02x%02x%02x%02x stage=%u sbase=s%u prov=%u cs_rsrc2=%#x rl=%u rs_p=%u\n",
                        c->prog->hash[0], c->prog->hash[1], c->prog->hash[2], c->prog->hash[3],
                        c->prog->stage, sbase, p ? (unsigned)p->kind : 0u, c->prog->cs_rsrc2,
                        c->prog->root_layout_count, c->rs ? c->rs->num_params : 0u);
            }
        }
    }

    if (!img)
        return;

    if (guard != c->c_true)
    {
        UINT32 active = alloc_id(c);

        next = alloc_id(c);
        spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
        spv_put(&c->sec_body, next);
        spv_put(&c->sec_body, SpvSelectionControlMaskNone);
        spv_op(&c->sec_body, SpvOpBranchConditional, 4);
        spv_put(&c->sec_body, guard);
        spv_put(&c->sec_body, active);
        spv_put(&c->sec_body, next);
        spv_op(&c->sec_body, SpvOpLabel, 2);
        spv_put(&c->sec_body, active);
    }
    for (k = 0; k < count; ++k)
    {
        UINT32 offset = k ? emit_binop(c, SpvOpIAdd, c->t_u32, byte_offset, const_u32(c, k * 4)) : byte_offset;
        UINT32 texel = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, offset, const_u32(c, 2));
        UINT32 index = emit_bitcast(c, c->t_i32, texel), v4 = alloc_id(c);

        spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
        spv_put(&c->sec_body, c->t_v4u32);
        spv_put(&c->sec_body, v4);
        spv_put(&c->sec_body, values[k]);
        spv_put(&c->sec_body, const_u32(c, 0));
        spv_put(&c->sec_body, const_u32(c, 0));
        spv_put(&c->sec_body, const_u32(c, 0));
        spv_op(&c->sec_body, SpvOpImageWrite, 4);
        spv_put(&c->sec_body, img);
        spv_put(&c->sec_body, index);
        spv_put(&c->sec_body, v4);
    }
    if (next)
    {
        spv_op(&c->sec_body, SpvOpBranch, 2);
        spv_put(&c->sec_body, next);
        spv_op(&c->sec_body, SpvOpLabel, 2);
        spv_put(&c->sec_body, next);
    }
}

/* Atomic 32-bit operation on a UAV R32_UINT texel buffer (guarded by EXEC!) */
static void emit_buffer_atomic_u32(struct spv_ctx *c, UINT8 sbase, UINT32 byte_off_id,
        UINT32 spv_op_code, UINT32 val_u32, bool is_cas, UINT32 cmp_u32, bool return_old, UINT32 dst_v)
{
    const struct sgpr_prov *p = (sbase < MAX_SGPRS) ? &c->prov[sbase] : NULL;
    UINT32 ex = load_exec_bool(c);
    UINT32 res_var = return_old ? alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0)) : 0;
    UINT32 lbl_then = alloc_id(c), lbl_end = alloc_id(c);
    UINT32 texel_idx, idx_i32, ptr_img = 0;

    if (!c->t_ptr_img_u32)
    {
        c->t_ptr_img_u32 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, c->t_ptr_img_u32);
        spv_put(&c->sec_types, SpvStorageClassImage);
        spv_put(&c->sec_types, c->t_u32);
    }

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

    if (p && (p->kind == PROV_HEAP_UAV || p->kind == PROV_HEAP_SRV || p->kind == PROV_DESC_TABLE))
    {
        UINT32 arr, heap_idx, fixed = get_fixed_desc_idx(c, sbase);
        bool is_dyn = p->dyn_idx_var && !fixed;
        bool is_nu = is_dyn && !cur_sbase_uniform(c);
        if (p->kind == PROV_DESC_TABLE)
        {
            heap_idx = table_slot_to_host(c, p->pc_table_idx, p->static_offset_descs, false);
            is_dyn = false;
            is_nu = false;
        }
        else if (fixed) { heap_idx = fixed; is_nu = false; }
        else heap_idx = is_dyn ? emit_load(c, c->t_u32, p->dyn_idx_var) : heap_idx_const(c, p->static_offset_descs);
        if (is_nu) add_decor(c, heap_idx, SpvDecorationNonUniform);
        ensure_img_buf_uav_type(c);
        arr = ensure_heap_array(c, &c->var_heap_buf_uav, c->t_img_buf_uav, c->mutable_heap_set);
        ptr_img = alloc_id(c);
        spv_op(&c->sec_body, SpvOpAccessChain, 5);
        spv_put(&c->sec_body, c->t_ptr_uc_img_buf_uav);
        spv_put(&c->sec_body, ptr_img);
        spv_put(&c->sec_body, arr);
        spv_put(&c->sec_body, heap_idx);
        if (is_nu) add_decor(c, ptr_img, SpvDecorationNonUniform);
    }
    else if (p && p->kind == PROV_ROOT_UAV)
    {
        ptr_img = get_root_var(c, p->binding, 1);
    }
    else if (note_zero_fallback(c, XS_GAP_OP_ZERO_BUF_ATOMIC) && !c->warned_zero_buf_read && c->prog)
    {
        c->warned_zero_buf_read = true;
        WARN("ZERO_BUF_ATOMIC hash=%02x%02x%02x%02x stage=%u sbase=s%u prov=%u cs_rsrc2=%#x rl=%u rs_p=%u\n",
                c->prog->hash[0], c->prog->hash[1], c->prog->hash[2], c->prog->hash[3],
                c->prog->stage, sbase, p ? (unsigned)p->kind : 0u, c->prog->cs_rsrc2,
                c->prog->root_layout_count, c->rs ? c->rs->num_params : 0u);
    }

    if (ptr_img)
    {
        UINT32 tptr = alloc_id(c);
        UINT32 r = alloc_id(c);
        spv_op(&c->sec_body, SpvOpImageTexelPointer, 6);
        spv_put(&c->sec_body, c->t_ptr_img_u32);
        spv_put(&c->sec_body, tptr);
        spv_put(&c->sec_body, ptr_img);
        spv_put(&c->sec_body, idx_i32);
        spv_put(&c->sec_body, const_u32(c, 0));

        if (is_cas)
        {
            spv_op(&c->sec_body, SpvOpAtomicCompareExchange, 9);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, r);
            spv_put(&c->sec_body, tptr);
            spv_put(&c->sec_body, const_u32(c, SpvScopeDevice));
            spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsAcquireReleaseMask | SpvMemorySemanticsImageMemoryMask));
            spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsAcquireMask | SpvMemorySemanticsImageMemoryMask));
            spv_put(&c->sec_body, val_u32);
            spv_put(&c->sec_body, cmp_u32);
        }
        else
        {
            spv_op(&c->sec_body, spv_op_code, 7);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, r);
            spv_put(&c->sec_body, tptr);
            spv_put(&c->sec_body, const_u32(c, SpvScopeDevice));
            spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsAcquireReleaseMask | SpvMemorySemanticsImageMemoryMask));
            spv_put(&c->sec_body, val_u32);
        }
        if (return_old) emit_store(c, res_var, r);
    }

    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, lbl_end);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, lbl_end);
    if (return_old) wr_v_u32(c, dst_v, emit_load(c, c->t_u32, res_var));
}

/* ============================================================================
 * Instruction Translation (SOP / VOP / VINTRP / SMEM / MUBUF / MIMG / DS / EXP)
 * ============================================================================ */

static UINT32 emit_f32_cmp(struct spv_ctx *c, UINT32 cmp, UINT32 a, UINT32 b)
{
    switch (cmp & 0xfu)
    {
    case 0:  return c->c_false;
    case 1:  return emit_binop(c, SpvOpFOrdLessThan, c->t_bool, a, b);
    case 2:  return emit_binop(c, SpvOpFOrdEqual, c->t_bool, a, b);
    case 3:  return emit_binop(c, SpvOpFOrdLessThanEqual, c->t_bool, a, b);
    case 4:  return emit_binop(c, SpvOpFOrdGreaterThan, c->t_bool, a, b);
    case 5:  return emit_binop(c, SpvOpFOrdNotEqual, c->t_bool, a, b);
    case 6:  return emit_binop(c, SpvOpFOrdGreaterThanEqual, c->t_bool, a, b);
    case 7:  return emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_binop(c, SpvOpLogicalOr, c->t_bool,
                     emit_f32_is_nan(c, a), emit_f32_is_nan(c, b)));
    case 8:  return emit_binop(c, SpvOpLogicalOr, c->t_bool,
                     emit_f32_is_nan(c, a), emit_f32_is_nan(c, b));
    case 9:  return emit_binop(c, SpvOpFUnordLessThan, c->t_bool, a, b);
    case 10: return emit_binop(c, SpvOpFUnordEqual, c->t_bool, a, b);
    case 11: return emit_binop(c, SpvOpFUnordLessThanEqual, c->t_bool, a, b);
    case 12: return emit_binop(c, SpvOpFUnordGreaterThan, c->t_bool, a, b);
    case 13: return emit_binop(c, SpvOpFUnordNotEqual, c->t_bool, a, b);
    case 14: return emit_binop(c, SpvOpFUnordGreaterThanEqual, c->t_bool, a, b);
    default: return c->c_true;
    }
}

static UINT32 emit_f32_class(struct spv_ctx *c, UINT32 f, UINT32 mask_u32)
{
    /* IEEE class bitmask: 0=sNaN,1=qNaN,2=-inf,3=-norm,4=-sub,5=-0,6=+0,7=+sub,8=+norm,9=+inf */
    UINT32 bits = emit_bitcast(c, c->t_u32, f);
    UINT32 mag = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x7fffffffu));
    UINT32 is_nan = emit_binop(c, SpvOpUGreaterThan, c->t_bool, mag, const_u32(c, 0x7f800000u));
    UINT32 is_inf = emit_binop(c, SpvOpIEqual, c->t_bool, mag, const_u32(c, 0x7f800000u));
    UINT32 is_neg = emit_binop(c, SpvOpINotEqual, c->t_bool,
            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x80000000u)), const_u32(c, 0));
    UINT32 is_zero = emit_binop(c, SpvOpIEqual, c->t_bool, mag, const_u32(c, 0));
    UINT32 cls = const_u32(c, 0);
    /* Build matching class bit for f */
    cls = emit_triop(c, SpvOpSelect, c->t_u32, is_nan, const_u32(c, 0x3u), cls);
    cls = emit_triop(c, SpvOpSelect, c->t_u32, emit_binop(c, SpvOpLogicalAnd, c->t_bool, is_inf, is_neg),
            const_u32(c, 1u << 2), cls);
    cls = emit_triop(c, SpvOpSelect, c->t_u32, emit_binop(c, SpvOpLogicalAnd, c->t_bool, is_inf,
            emit_unop(c, SpvOpLogicalNot, c->t_bool, is_neg)), const_u32(c, 1u << 9), cls);
    cls = emit_triop(c, SpvOpSelect, c->t_u32, emit_binop(c, SpvOpLogicalAnd, c->t_bool, is_zero, is_neg),
            const_u32(c, 1u << 5), cls);
    cls = emit_triop(c, SpvOpSelect, c->t_u32, emit_binop(c, SpvOpLogicalAnd, c->t_bool, is_zero,
            emit_unop(c, SpvOpLogicalNot, c->t_bool, is_neg)), const_u32(c, 1u << 6), cls);
    {
        UINT32 is_fin_nz = emit_unop(c, SpvOpLogicalNot, c->t_bool,
                emit_binop(c, SpvOpLogicalOr, c->t_bool, is_nan,
                emit_binop(c, SpvOpLogicalOr, c->t_bool, is_inf, is_zero)));
        UINT32 norm_bit = emit_triop(c, SpvOpSelect, c->t_u32, is_neg, const_u32(c, (1u << 3) | (1u << 4)),
                const_u32(c, (1u << 7) | (1u << 8)));
        cls = emit_triop(c, SpvOpSelect, c->t_u32, is_fin_nz, norm_bit, cls);
    }
    return emit_binop(c, SpvOpINotEqual, c->t_bool, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, cls, mask_u32), const_u32(c, 0));
}

static UINT32 eval_vopc_bool(struct spv_ctx *c, UINT16 op, UINT16 src0, UINT16 src1,
        UINT32 lit, UINT8 abs_mask, UINT8 neg_mask, UINT8 op_sel, const struct xs_gfx10_inst *in)
{
    UINT32 res = c->c_false;
    UINT32 base_op = op & ~0x10u; /* collapse cmpx -> cmp */
    UINT32 cmp = base_op & 0x0fu;

    if (base_op <= 0x0fu) /* f32 compare (0x00..0x0f, 0x10..0x1f) */
    {
        UINT32 a = rd_op_f32(c, src0, lit, !!(abs_mask & 1), !!(neg_mask & 1));
        UINT32 b = rd_op_f32(c, src1, lit, !!(abs_mask & 2), !!(neg_mask & 2));
        res = emit_f32_cmp(c, cmp, a, b);
    }
    else if (base_op == 0x88u) /* v_cmp[x]_class_f32 */
    {
        UINT32 a = rd_op_f32(c, src0, lit, !!(abs_mask & 1), !!(neg_mask & 1));
        UINT32 b = rd_op_u32(c, src1, lit);
        res = emit_f32_class(c, a, b);
    }
    else if (base_op == 0x8fu) /* v_cmp[x]_class_f16 */
    {
        UINT32 a = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_mask & 1), !!(neg_mask & 1));
        UINT32 b = rd_op_u32(c, src1, lit);
        res = emit_f32_class(c, a, b);
    }
    else if ((base_op >= 0xc8u && base_op <= 0xcfu) || (base_op >= 0xe8u && base_op <= 0xefu)) /* f16 compare */
    {
        UINT32 a = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_mask & 1), !!(neg_mask & 1));
        UINT32 b = rd_op_f16(c, src1, lit, !!(op_sel & 2), !!(abs_mask & 2), !!(neg_mask & 2));
        UINT32 fcmp = (base_op >= 0xe8u) ? (8u + (base_op - 0xe8u)) : (base_op - 0xc8u);
        res = emit_f32_cmp(c, fcmp, a, b);
    }
    else if (base_op >= 0x80u && base_op <= 0x87u) /* i32 compare */
    {
        UINT32 ra = rd_op_u32(c, src0, lit);
        UINT32 rb = rd_op_u32(c, src1, lit);
        if (in && in->sdwa_valid)
        {
            ra = apply_sdwa_src(c, ra, in->sdwa_src0_sel, !!(in->sdwa_sext & 1));
            rb = apply_sdwa_src(c, rb, in->sdwa_src1_sel, !!(in->sdwa_sext & 2));
        }
        {
            UINT32 a = emit_bitcast(c, c->t_i32, ra);
            UINT32 b = emit_bitcast(c, c->t_i32, rb);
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
    }
    else if (base_op >= 0x89u && base_op <= 0x8eu) /* i16 compare */
    {
        UINT32 a = emit_bitcast(c, c->t_i32, rd_op_u16(c, src0, lit, !!(op_sel & 1), true));
        UINT32 b = emit_bitcast(c, c->t_i32, rd_op_u16(c, src1, lit, !!(op_sel & 2), true));
        switch (base_op - 0x88u)
        {
        case 1: res = emit_binop(c, SpvOpSLessThan, c->t_bool, a, b); break;
        case 2: res = emit_binop(c, SpvOpIEqual, c->t_bool, a, b); break;
        case 3: res = emit_binop(c, SpvOpSLessThanEqual, c->t_bool, a, b); break;
        case 4: res = emit_binop(c, SpvOpSGreaterThan, c->t_bool, a, b); break;
        case 5: res = emit_binop(c, SpvOpINotEqual, c->t_bool, a, b); break;
        case 6: res = emit_binop(c, SpvOpSGreaterThanEqual, c->t_bool, a, b); break;
        }
    }
    else if (base_op >= 0xa9u && base_op <= 0xaeu) /* u16 compare */
    {
        UINT32 a = rd_op_u16(c, src0, lit, !!(op_sel & 1), false);
        UINT32 b = rd_op_u16(c, src1, lit, !!(op_sel & 2), false);
        switch (base_op - 0xa8u)
        {
        case 1: res = emit_binop(c, SpvOpULessThan, c->t_bool, a, b); break;
        case 2: res = emit_binop(c, SpvOpIEqual, c->t_bool, a, b); break;
        case 3: res = emit_binop(c, SpvOpULessThanEqual, c->t_bool, a, b); break;
        case 4: res = emit_binop(c, SpvOpUGreaterThan, c->t_bool, a, b); break;
        case 5: res = emit_binop(c, SpvOpINotEqual, c->t_bool, a, b); break;
        case 6: res = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, a, b); break;
        }
    }
    else if ((base_op >= 0xa0u && base_op <= 0xa7u) || (base_op >= 0xe0u && base_op <= 0xe7u))
    {
        UINT32 lo_a = rd_op_u32_lo64(c, src0, lit), lo_b = rd_op_u32_lo64(c, src1, lit);
        UINT32 hi_a = rd_op_u32_hi(c, src0, lit), hi_b = rd_op_u32_hi(c, src1, lit);
        UINT32 hi_equal = emit_binop(c, SpvOpIEqual, c->t_bool, hi_a, hi_b);
        bool signed_compare = base_op < 0xe0u;
        if (signed_compare)
        {
            hi_a = emit_bitcast(c, c->t_i32, hi_a);
            hi_b = emit_bitcast(c, c->t_i32, hi_b);
        }
        switch (cmp & 7u)
        {
        case 0: res = c->c_false; break;
        case 1: case 3: case 4: case 6:
        {
            bool greater = cmp == 4 || cmp == 6;
            bool equal = cmp == 3 || cmp == 6;
            SpvOp hi_op = greater
                    ? (signed_compare ? SpvOpSGreaterThan : SpvOpUGreaterThan)
                    : (signed_compare ? SpvOpSLessThan : SpvOpULessThan);
            SpvOp lo_op = greater
                    ? (equal ? SpvOpUGreaterThanEqual : SpvOpUGreaterThan)
                    : (equal ? SpvOpULessThanEqual : SpvOpULessThan);
            res = emit_triop(c, SpvOpSelect, c->t_bool, hi_equal,
                    emit_binop(c, lo_op, c->t_bool, lo_a, lo_b), emit_binop(c, hi_op, c->t_bool, hi_a, hi_b));
            break;
        }
        case 2: case 5:
            res = emit_binop(c, SpvOpLogicalAnd, c->t_bool, hi_equal,
                    emit_binop(c, SpvOpIEqual, c->t_bool, lo_a, lo_b));
            if (cmp == 5) res = emit_unop(c, SpvOpLogicalNot, c->t_bool, res);
            break;
        case 7: res = c->c_true; break;
        }
    }
    else /* u32 compare (0xc0..0xc7) and fallback */
    {
        UINT32 a = rd_op_u32(c, src0, lit);
        UINT32 b = rd_op_u32(c, src1, lit);
        if (in && in->sdwa_valid)
        {
            a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1));
            b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2));
        }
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
    return emit_binop(c, SpvOpLogicalAnd, c->t_bool, load_exec_bool(c), res);
}

/* Resolve host descriptor heap index (and effective SRV/UAV kind) for a heap or descriptor-table sbase.
 * Returns 0 if sbase is not backed by the mutable descriptor heap (e.g. root SRV/UAV/CBV). */
static UINT32 emit_heap_desc_idx(struct spv_ctx *c, UINT32 sbase, enum prov_kind *eff_kind_out)
{
    const struct sgpr_prov *p = (sbase < MAX_SGPRS) ? &c->prov[sbase] : NULL;
    enum prov_kind eff_kind;
    bool is_dyn, can_cache;
    UINT32 cache_off, ci, desc_idx, fixed;

    if (!p || (p->kind != PROV_HEAP_SRV && p->kind != PROV_HEAP_UAV && p->kind != PROV_DESC_TABLE))
        return 0;

    eff_kind = p->kind;
    is_dyn = (p->dyn_idx_var != 0);
    can_cache = (c->bb_cache_active && p->kind != PROV_DESC_TABLE);
    cache_off = is_dyn ? 0u : p->static_offset_descs;

    if (p->kind == PROV_DESC_TABLE)
        eff_kind = resolve_table_desc_kind(c, p->root_slot, p->static_offset_descs, true);
    if (eff_kind_out)
        *eff_kind_out = eff_kind;

    if (can_cache)
    {
        for (ci = 0; ci < c->bb_buf_cache_cnt; ++ci)
        {
            if (c->bb_buf_cache[ci].eff_kind == 0x101u
                    && c->bb_buf_cache[ci].dyn_idx_var == p->dyn_idx_var
                    && c->bb_buf_cache[ci].static_off == cache_off)
                return c->bb_buf_cache[ci].res_id;
        }
    }

    fixed = get_fixed_desc_idx(c, sbase);
    if (p->kind == PROV_DESC_TABLE)
        desc_idx = table_slot_to_host(c, p->pc_table_idx, p->static_offset_descs, false);
    else if (fixed)
        desc_idx = fixed;
    else
        desc_idx = is_dyn ? emit_load(c, c->t_u32, p->dyn_idx_var) : heap_idx_const(c, p->static_offset_descs);

    if (can_cache && c->bb_buf_cache_cnt < ARRAY_SIZE(c->bb_buf_cache))
    {
        ci = c->bb_buf_cache_cnt++;
        c->bb_buf_cache[ci].eff_kind = 0x101u;
        c->bb_buf_cache[ci].dyn_idx_var = p->dyn_idx_var;
        c->bb_buf_cache[ci].static_off = cache_off;
        c->bb_buf_cache[ci].res_id = desc_idx;
    }
    return desc_idx;
}

static UINT32 ensure_stride_buf_img(struct spv_ctx *c, UINT32 slot)
{
    UINT32 arr, ptr, img;

    ensure_img_buf_srv_type(c);
    arr = ensure_heap_array(c, &c->var_heap_buf_srv, c->t_img_buf_srv, c->mutable_heap_set);
    if (c->sec_body.is_main_body && (slot == XS_DESC_STRIDE_SLOT || slot == XS_DESC_RAW_METADATA_SLOT))
    {
        UINT32 *cached = (slot == XS_DESC_STRIDE_SLOT) ? &c->stride_buf_img : &c->raw_meta_img;
        if (!*cached)
        {
            struct spv_buf saved = c->sec_body;
            c->sec_body = c->sec_table_bases;
            ptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_uc_img_buf_srv);
            spv_put(&c->sec_body, ptr);
            spv_put(&c->sec_body, arr);
            spv_put(&c->sec_body, const_u32(c, slot));
            *cached = emit_load(c, c->t_img_buf_srv, ptr);
            c->sec_table_bases = c->sec_body;
            c->sec_body = saved;
        }
        return *cached;
    }
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_uc_img_buf_srv);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, arr);
    spv_put(&c->sec_body, const_u32(c, slot));
    img = emit_load(c, c->t_img_buf_srv, ptr);
    return img;
}

static UINT32 emit_heap_metadata_texel(struct spv_ctx *c, UINT32 slot, UINT32 index)
{
    UINT32 img = ensure_stride_buf_img(c, slot);
    UINT32 idx_i32 = emit_bitcast(c, c->t_i32, index);

    return emit_binop(c, SpvOpImageFetch, c->t_v4u32, img, idx_i32);
}

static UINT32 emit_heap_metadata(struct spv_ctx *c, UINT32 index)
{
    return emit_extract(c, c->t_u32, emit_heap_metadata_texel(c, XS_DESC_STRIDE_SLOT, index), 0);
}

static UINT32 emit_fixed_slot_metadata(struct spv_ctx *c, UINT32 index)
{
    UINT32 i;

    for (i = 0; i < c->table_slot_count; ++i)
    {
        struct spv_table_slot *slot = &c->table_slots[i];
        UINT32 start;

        if (slot->id != index) continue;
        if (slot->meta_id)
        {
            if (c->bb_cache_active && slot->meta_generation == c->bb_cache_generation)
                return slot->meta_local;
            if (slot->code != UINT32_MAX) c->table_slot_code[slot->code].shared = true;
            if (slot->meta_code != UINT32_MAX) c->table_slot_code[slot->meta_code].shared = true;
            /* Keep each block's consumers on a local SSA value. A shared
             * metadata result can otherwise feed thousands of operations. */
            slot->meta_local = emit_unop(c, SpvOpCopyObject, c->t_u32, slot->meta_id);
        }
        else
        {
            bool saved_hoist = c->in_hoistable_slice;
            bool hoist_now = c->opt_hoist_desc && (c->cur_loop_depth > 0);
            if (c->sec_body.is_main_body) c->in_hoistable_slice = true;
            start = c->sec_body.count;
            slot->meta_id = slot->meta_local = emit_heap_metadata(c, index);
            c->in_hoistable_slice = saved_hoist;
            slot->meta_code = record_table_slot_code(c, start, hoist_now);
            if (hoist_now && slot->code != UINT32_MAX)
                c->table_slot_code[slot->code].shared = true;
        }
        slot->meta_generation = c->bb_cache_active ? c->bb_cache_generation : 0;
        return slot->meta_local;
    }
    return emit_heap_metadata(c, index);
}

/* Fixed tables can share metadata across blocks. A runtime index only
 * reuses its metadata within the current block. */
static UINT32 emit_heap_slot_meta(struct spv_ctx *c, UINT32 sbase)
{
    const struct sgpr_prov *p = (sbase < MAX_SGPRS) ? &c->prov[sbase] : NULL;
    bool is_dyn, can_cache;
    UINT32 cache_off, ci, desc_idx, meta;

    if (!p || (p->kind != PROV_HEAP_SRV && p->kind != PROV_HEAP_UAV && p->kind != PROV_DESC_TABLE))
        return 0;

    if (p->kind == PROV_DESC_TABLE)
        return emit_fixed_slot_metadata(c, emit_heap_desc_idx(c, sbase, NULL));
    if ((desc_idx = get_fixed_desc_idx(c, sbase)))
        return emit_fixed_slot_metadata(c, desc_idx);

    is_dyn = (p->dyn_idx_var != 0);
    can_cache = c->bb_cache_active;
    cache_off = is_dyn ? 0u : p->static_offset_descs;

    if (can_cache)
    {
        for (ci = 0; ci < c->bb_buf_cache_cnt; ++ci)
        {
            if (c->bb_buf_cache[ci].eff_kind == 0x100u
                    && c->bb_buf_cache[ci].dyn_idx_var == p->dyn_idx_var
                    && c->bb_buf_cache[ci].static_off == cache_off)
                return c->bb_buf_cache[ci].res_id;
        }
    }

    desc_idx = emit_heap_desc_idx(c, sbase, NULL);
    if (!desc_idx) return 0;

    meta = emit_heap_metadata(c, desc_idx);

    if (can_cache && c->bb_buf_cache_cnt < ARRAY_SIZE(c->bb_buf_cache))
    {
        ci = c->bb_buf_cache_cnt++;
        c->bb_buf_cache[ci].eff_kind = 0x100u;
        c->bb_buf_cache[ci].dyn_idx_var = p->dyn_idx_var;
        c->bb_buf_cache[ci].static_off = cache_off;
        c->bb_buf_cache[ci].res_id = meta;
    }
    return meta;
}

/* Indexed loads already read slot metadata for their byte stride. Use
 * that same lookup to find a range without adding a metadata dependency
 * to root descriptors, offset-only loads or small descriptor heaps. */
static void resolve_window_read_source(struct spv_ctx *c, struct buffer_read_source *source, UINT32 sbase, UINT32 meta)
{
    const struct sgpr_prov *p;
    enum prov_kind kind;
    UINT32 slot, array, i;
    bool non_uniform;

    if (!(c->a8_rt_mask & XS_SHADER_RAW_WINDOW) || !meta) return;
    slot = emit_heap_desc_idx(c, sbase, &kind);
    if (!slot || kind != PROV_HEAP_SRV) return;

    p = &c->prov[sbase];
    source->kind = BUFFER_READ_SRV;
    /* A cached window must have the same metadata SSA value. A later
     * descriptor assignment or a different block can select a new range. */
    if (c->bb_cache_active)
    {
        for (i = 0; i < c->bb_buf_cache_cnt; ++i)
        {
            if (c->bb_buf_cache[i].eff_kind == 0x102u && c->bb_buf_cache[i].dyn_idx_var == p->dyn_idx_var
                    && c->bb_buf_cache[i].static_off == meta)
            {
                source->resource = c->bb_buf_cache[i].res_id;
                source->raw_range = c->bb_buf_cache[i].raw_range;
                return;
            }
        }
    }

    non_uniform = p->dyn_idx_var && !get_fixed_desc_idx(c, sbase) && !cur_sbase_uniform(c);
    ensure_img_buf_srv_type(c);
    array = ensure_heap_array(c, &c->var_heap_buf_srv, c->t_img_buf_srv, c->mutable_heap_set);
    source->raw_range = emit_raw_window_binding(c, meta, &slot);
    source->resource = emit_heap_img_load(c, array, c->t_ptr_uc_img_buf_srv, c->t_img_buf_srv, slot, non_uniform);
    if (c->bb_cache_active && c->bb_buf_cache_cnt < ARRAY_SIZE(c->bb_buf_cache))
    {
        i = c->bb_buf_cache_cnt++;
        c->bb_buf_cache[i].eff_kind = 0x102u;
        c->bb_buf_cache[i].dyn_idx_var = p->dyn_idx_var;
        c->bb_buf_cache[i].static_off = meta;
        c->bb_buf_cache[i].res_id = source->resource;
        c->bb_buf_cache[i].raw_range = source->raw_range;
    }
}

static UINT32 emit_wide_buffer_srv_view(struct spv_ctx *c, UINT32 array, UINT32 slot, bool non_uniform)
{
    UINT32 ptr = alloc_id(c);

    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_uc_img_buf_srv); spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, array); spv_put(&c->sec_body, slot);
    if (non_uniform) add_decor(c, ptr, SpvDecorationNonUniform);
    ptr = emit_load(c, c->t_img_buf_srv, ptr);
    if (non_uniform) add_decor(c, ptr, SpvDecorationNonUniform);
    return ptr;
}

static void emit_wide_buffer_srv_return(struct spv_ctx *c, const UINT32 *values, UINT32 count)
{
    UINT32 i, value = values[0];

    if (count > 1)
    {
        value = alloc_id(c);
        spv_op(&c->sec_body, SpvOpCompositeConstruct, 3 + count);
        spv_put(&c->sec_body, c->t_wide_buffer_rows); spv_put(&c->sec_body, value);
        for (i = 0; i < count; ++i) spv_put(&c->sec_body, values[i]);
    }
    spv_op(&c->sec_body, SpvOpReturnValue, 2); spv_put(&c->sec_body, value);
}

static UINT32 emit_stride_from_meta(struct spv_ctx *c, UINT32 meta);

static void emit_raw_window_rows(struct spv_ctx *c, UINT32 array, const struct raw_window_range *range,
        UINT32 elem, UINT32 row_offset, bool non_uniform, UINT32 count)
{
    UINT32 row_label = alloc_id(c), scalar_label = alloc_id(c), values[3];
    UINT32 has_view, aligned, usable, view, img, row, first, last, i;

    has_view = emit_binop(c, SpvOpINotEqual, c->t_bool, range->row_view, const_u32(c, 0));
    aligned = emit_binop(c, SpvOpIEqual, c->t_bool,
            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, elem, const_u32(c, 3u)), const_u32(c, 0));
    usable = emit_binop(c, SpvOpLogicalAnd, c->t_bool, has_view, aligned);
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, scalar_label); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, usable); spv_put(&c->sec_body, row_label); spv_put(&c->sec_body, scalar_label);

    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, row_label);
    view = emit_binop(c, SpvOpIAdd, c->t_u32, range->row_view, const_u32(c, XS_DESC_TYPED_BASE + XS_DESC_WIDE_BASE - 1));
    img = emit_wide_buffer_srv_view(c, array, view, non_uniform);
    /* A raw range always has a four-byte stride and zero sub-offset.
     * The low 28 row bits match the wrapped 32-bit byte address. */
    row = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, elem, const_u32(c, 2));
    row = emit_binop(c, SpvOpIAdd, c->t_u32, row, row_offset);
    row = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, row, const_u32(c, UINT32_MAX >> 4));
    first = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, range->first, const_u32(c, 2));
    last = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, range->last, const_u32(c, 2));
    for (i = 0; i < count; ++i)
    {
        UINT32 index = row, valid, coord;

        if (i)
        {
            index = emit_binop(c, SpvOpIAdd, c->t_u32, row, const_u32(c, i));
            index = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, index, const_u32(c, UINT32_MAX >> 4));
        }
        /* The record is allocated only for complete aligned rows. Check
         * the logical row before adding the window's physical offset. */
        valid = emit_binop(c, SpvOpULessThanEqual, c->t_bool, index, last);
        coord = emit_binop(c, SpvOpIAdd, c->t_u32, index, first);
        coord = emit_triop(c, SpvOpSelect, c->t_u32, valid, coord, const_u32(c, UINT32_MAX));
        values[i] = emit_binop(c, SpvOpImageFetch, c->t_v4u32, img, emit_bitcast(c, c->t_i32, coord));
    }
    emit_wide_buffer_srv_return(c, values, count);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, scalar_label);
}

static UINT32 ensure_wide_buffer_srv(struct spv_ctx *c, bool non_uniform, bool grouped)
{
    bool robust = !!(c->a8_rt_mask & XS_SHADER_WIDE_BUFFER_ROBUST_READS);
    UINT32 fn, array, slot, elem, row_offset, meta, wide, usable, img, row, size, index, i, j;
    UINT32 wide_label, fetch_label = 0, short_label = 0, fallback, values[3];
    UINT32 count = grouped ? ARRAY_SIZE(values) : 1, return_type, stride, offset, sub_off;
    UINT32 *fn_type = grouped ? &c->t_fn_wide_buffer_rows : &c->t_fn_buf_load4[0];
    struct raw_window_range range = {0};
    struct spv_buf saved;

    if (c->fn_wide_buffer_srv[grouped][non_uniform]) return c->fn_wide_buffer_srv[grouped][non_uniform];
    if (c->a8_rt_mask & XS_SHADER_RAW_WINDOW) ensure_raw_window_binding(c);
    ensure_img_buf_srv_type(c);
    array = ensure_heap_array(c, &c->var_heap_buf_srv, c->t_img_buf_srv, c->mutable_heap_set);
    c->used_image_query |= !robust;
    fn = c->fn_wide_buffer_srv[grouped][non_uniform] = alloc_id(c);
    if (grouped && !c->t_wide_buffer_rows)
    {
        c->t_wide_buffer_rows = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeStruct, 2 + count);
        spv_put(&c->sec_types, c->t_wide_buffer_rows);
        for (i = 0; i < count; ++i) spv_put(&c->sec_types, c->t_v4u32);
    }
    return_type = grouped ? c->t_wide_buffer_rows : c->t_v4u32;
    if (!*fn_type)
    {
        *fn_type = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeFunction, 7);
        spv_put(&c->sec_types, *fn_type); spv_put(&c->sec_types, return_type);
        for (i = 0; i < 4; ++i) spv_put(&c->sec_types, c->t_u32);
    }

    saved = c->sec_body;
    c->sec_body = c->sec_funcs;
    slot = alloc_id(c); elem = alloc_id(c); row_offset = alloc_id(c); meta = alloc_id(c);
    wide_label = alloc_id(c); fallback = alloc_id(c);
    if (!robust)
    {
        fetch_label = alloc_id(c);
        short_label = alloc_id(c);
    }
    spv_op(&c->sec_body, SpvOpFunction, 5);
    spv_put(&c->sec_body, return_type); spv_put(&c->sec_body, fn);
    spv_put(&c->sec_body, SpvFunctionControlDontInlineMask); spv_put(&c->sec_body, *fn_type);
    spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, slot);
    spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, elem);
    spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, row_offset);
    spv_op(&c->sec_body, SpvOpFunctionParameter, 3); spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, meta);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, alloc_id(c));

    wide = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, meta, const_u32(c, XS_DESC_WIDE_SHIFT));
    /* A nonzero typed class also occupies the top two bits of wide. */
    usable = emit_binop(c, SpvOpULessThan, c->t_bool,
            emit_binop(c, SpvOpISub, c->t_u32, wide, const_u32(c, 1)), const_u32(c, XS_DESC_WIDE_SLOTS));
    if (c->a8_rt_mask & XS_SHADER_RAW_WINDOW)
        usable = emit_binop(c, SpvOpLogicalAnd, c->t_bool, usable,
                emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_is_raw_window(c, meta)));
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, fallback); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, usable); spv_put(&c->sec_body, wide_label); spv_put(&c->sec_body, fallback);

    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, wide_label);
    index = emit_binop(c, SpvOpIAdd, c->t_u32, wide, const_u32(c, XS_DESC_TYPED_BASE + XS_DESC_WIDE_BASE - 1));
    img = emit_wide_buffer_srv_view(c, array, index, non_uniform);
    size = robust ? 0 : emit_unop(c, SpvOpImageQuerySize, c->t_u32, img);
    /* A wide slot has a 16-byte-aligned stride and zero sub-dword offset.
     * Mask the row coordinate to preserve guest 32-bit byte-address wrap. */
    stride = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, meta, const_u32(c, 4), const_u32(c, 10));
    row = emit_binop(c, SpvOpIMul, c->t_u32, elem, stride);
    row = emit_binop(c, SpvOpIAdd, c->t_u32, row, row_offset);
    row = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, row, const_u32(c, UINT32_MAX >> 4));
    if (!robust)
    {
        index = row;
        if (grouped)
        {
            /* A wrapping group needs the scalar path on this device. */
            index = emit_binop(c, SpvOpIAdd, c->t_u32, row, const_u32(c, count - 1));
            index = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, index, const_u32(c, UINT32_MAX >> 4));
        }
        usable = emit_binop(c, SpvOpULessThan, c->t_bool, index, size);
        if (grouped) usable = emit_binop(c, SpvOpLogicalAnd, c->t_bool, usable,
                emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, index, row));
        spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
        spv_put(&c->sec_body, short_label); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
        spv_op(&c->sec_body, SpvOpBranchConditional, 4);
        spv_put(&c->sec_body, usable); spv_put(&c->sec_body, fetch_label); spv_put(&c->sec_body, short_label);

        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, fetch_label);
    }
    for (i = 0; i < count; ++i)
    {
        index = i ? emit_binop(c, SpvOpIAdd, c->t_u32, row, const_u32(c, i)) : row;
        /* Native bounds checks cover each row. Retain the 28 bits of the
         * texel coordinate corresponding to the wrapped 32-bit byte offset. */
        if (robust && i) index = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, index, const_u32(c, UINT32_MAX >> 4));
        values[i] = emit_binop(c, SpvOpImageFetch, c->t_v4u32, img, emit_bitcast(c, c->t_i32, index));
    }
    emit_wide_buffer_srv_return(c, values, count);
    if (!robust)
    {
        spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, short_label);
        spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, fallback);
    }

    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, fallback);
    if (c->a8_rt_mask & XS_SHADER_RAW_WINDOW)
    {
        range = emit_raw_window_binding(c, meta, &slot);
        emit_raw_window_rows(c, array, &range, elem, row_offset, non_uniform, count);
    }
    stride = emit_stride_from_meta(c, meta);
    sub_off = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, meta, const_u32(c, 14), const_u32(c, 2));
    offset = emit_binop(c, SpvOpIMul, c->t_u32, elem, stride);
    offset = emit_binop(c, SpvOpIAdd, c->t_u32, offset,
            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, row_offset, const_u32(c, 4)));
    offset = emit_binop(c, SpvOpIAdd, c->t_u32, offset, sub_off);
    img = emit_wide_buffer_srv_view(c, array, slot, non_uniform);
    for (i = 0; i < count; ++i)
    {
        struct buffer_read_source source = {.kind = BUFFER_READ_SRV, .resource = img, .raw_range = range};
        UINT32 words[4];

        for (j = 0; j < ARRAY_SIZE(words); ++j)
        {
            UINT32 delta = i * 16 + j * 4;
            UINT32 address = delta ? emit_binop(c, SpvOpIAdd, c->t_u32, offset, const_u32(c, delta)) : offset;

            words[j] = emit_buffer_read_word(c, &source, address);
        }
        values[i] = alloc_id(c);
        spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
        spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, values[i]);
        for (j = 0; j < ARRAY_SIZE(words); ++j) spv_put(&c->sec_body, words[j]);
    }
    emit_wide_buffer_srv_return(c, values, count);
    spv_op(&c->sec_body, SpvOpFunctionEnd, 1);
    c->sec_funcs = c->sec_body;
    c->sec_body = saved;
    return fn;
}

static UINT32 emit_stride_from_meta(struct spv_ctx *c, UINT32 meta)
{
    UINT32 st, ok, typed, mask;
    if (!meta) return const_u32(c, 4);
    typed = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, meta, const_u32(c, 1u << 30));
    mask = emit_triop(c, SpvOpSelect, c->t_u32, typed, const_u32(c, 0x7ffu), const_u32(c, 0x3fffu));
    st = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, meta, mask);
    ok = emit_binop(c, SpvOpINotEqual, c->t_bool, st, const_u32(c, 0));
    if (c->a8_rt_mask & XS_SHADER_RAW_WINDOW)
        ok = emit_binop(c, SpvOpLogicalAnd, c->t_bool, ok,
                emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_is_raw_window(c, meta)));
    return emit_triop(c, SpvOpSelect, c->t_u32, ok, st, const_u32(c, 4));
}

static bool typed_buffer_slot_is_uniform(const struct spv_ctx *c, UINT32 sbase)
{
    const struct sgpr_prov *p = &c->prov[sbase];

    /* A fixed descriptor and its metadata are uniform even when lanes
     * fetch different elements. Preserve the existing lowering for batch
     * records and for indices restored from mutable scalar registers. */
    if (c->diag_on || c->mesh_batch || c->compute_batch_dwords) return false;
    if (cur_sbase_uniform(c)) return true;
    if (p->kind == PROV_DESC_TABLE) return has_fixed_table_base(c, p->pc_table_idx);
    return !p->dyn_idx_var || get_fixed_desc_idx(c, sbase);
}

static UINT32 emit_typed_buffer_load1(struct spv_ctx *c, enum prov_kind kind, bool d16,
        UINT32 heap_idx, UINT32 elem_idx, UINT32 byte_off, UINT32 meta, bool non_uniform)
{
    UINT32 args[4] = {heap_idx, elem_idx, meta, meta};
    bool index_only = !byte_off;
    UINT32 fn = ensure_fn_buf_load1(c, kind == PROV_HEAP_UAV, d16, index_only, non_uniform);

    if (byte_off) args[2] = byte_off;
    return emit_fn_call_n(c, c->t_u32, fn, index_only ? 3 : 4, args);
}

static void emit_typed_mubuf_format_load(struct spv_ctx *c, UINT32 sbase, enum prov_kind kind,
        UINT32 heap_idx, UINT32 elem_idx, UINT32 byte_off, UINT32 slot_meta, UINT32 nreq, UINT32 vdata, bool is_d16)
{
    UINT32 args[4] = {heap_idx, elem_idx, slot_meta, slot_meta};
    UINT32 regs = is_d16 ? (nreq + 1u) / 2u : nreq;
    UINT32 fn, res, k;
    bool non_uniform = !typed_buffer_slot_is_uniform(c, sbase);

    if (nreq == 1u)
    {
        wr_v_u32(c, vdata, emit_typed_buffer_load1(c, kind, is_d16, heap_idx, elem_idx, byte_off, slot_meta, non_uniform));
        return;
    }

    fn = ensure_fn_buf_load4(c, kind == PROV_HEAP_UAV, is_d16, nreq, !byte_off, non_uniform);
    if (byte_off) args[2] = byte_off;
    res = emit_fn_call_n(c, c->t_v4u32, fn, byte_off ? 4 : 3, args);
    for (k = 0; k < regs; ++k)
        wr_v_u32(c, vdata + k, emit_extract(c, c->t_u32, res, k));
}

/* MUBUF buffer_load_format_{x,xy,xyz,xyzw} and buffer_load_format_d16_{x,xy,xyz,xyzw} */
static void emit_mubuf_format_load(struct spv_ctx *c, UINT8 sbase, UINT32 elem_idx, UINT32 byte_off,
        UINT32 slot_meta, UINT32 nreq, UINT32 vdata, bool is_d16)
{
    enum prov_kind eff_kind = PROV_NONE;
    UINT32 heap_idx = slot_meta ? emit_heap_desc_idx(c, sbase, &eff_kind) : 0u;
    if (heap_idx)
        emit_typed_mubuf_format_load(c, sbase, eff_kind, heap_idx, elem_idx, byte_off, slot_meta, nreq, vdata, is_d16);
    else
    {
        UINT32 regs = is_d16 ? ((nreq + 1u) / 2u) : nreq;
        UINT32 words[4], k;

        emit_buffer_read_dwords(c, sbase, byte_off, regs, words);
        for (k = 0; k < regs; ++k)
        {
            UINT32 dw = words[k];
            if (is_d16 && k * 2u + 1u >= nreq)
                dw = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, dw, const_u32(c, 0xffffu));
            wr_v_u32(c, vdata + k, dw);
        }
    }
}

/* MUBUF buffer_store_format_{x,xy,xyz,xyzw} and buffer_store_format_d16_{x,xy,xyz,xyzw} */
static void emit_mubuf_format_store(struct spv_ctx *c, UINT8 sbase, UINT32 elem_idx, UINT32 byte_off,
        UINT32 slot_meta, UINT32 sw, UINT32 vdata, bool is_d16)
{
    UINT32 heap_idx = slot_meta ? emit_heap_desc_idx(c, sbase, NULL) : 0u;
    UINT32 k;

    if (!slot_meta || !heap_idx)
    {
        UINT32 words = is_d16 ? sw / 2u : sw;

        emit_buffer_write_dwords(c, sbase, byte_off, words, vdata, NULL);
        if (is_d16 && (sw & 1u))
        {
            UINT32 bo = words ? emit_binop(c, SpvOpIAdd, c->t_u32, byte_off, const_u32(c, words * 4u)) : byte_off;
            UINT32 sh = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bo, const_u32(c, 2u)), const_u32(c, 3));
            UINT32 m0 = const_u32(c, 0xffffu);
            UINT32 clr = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, m0, sh));
            UINT32 ins = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_v_u32(c, vdata + words), m0), sh);

            emit_buffer_atomic_u32(c, sbase, bo, SpvOpAtomicAnd, clr, false, 0, false, 0);
            emit_buffer_atomic_u32(c, sbase, bo, SpvOpAtomicOr, ins, false, 0, false, 0);
        }
        return;
    }

    {
        UINT32 args[8], ex = load_exec_bool(c), fn_id;
        UINT32 nregs = is_d16 ? ((sw + 1u) / 2u) : sw;
        args[0] = heap_idx;
        args[1] = elem_idx;
        args[2] = byte_off;
        args[3] = slot_meta;
        for (k = 0; k < 4; ++k)
            args[4 + k] = (k < nregs) ? rd_v_u32(c, vdata + k) : const_u32(c, 0);
        fn_id = ensure_fn_buf_store(c, is_d16, sw, !typed_buffer_slot_is_uniform(c, sbase));

        if (ex == c->c_true)
        {
            emit_fn_call_n(c, c->t_void, fn_id, ARRAY_SIZE(args), args);
        }
        else
        {
            UINT32 lbl_t = alloc_id(c), lbl_e = alloc_id(c);
            spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
            spv_put(&c->sec_body, lbl_e); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
            spv_op(&c->sec_body, SpvOpBranchConditional, 4);
            spv_put(&c->sec_body, ex); spv_put(&c->sec_body, lbl_t); spv_put(&c->sec_body, lbl_e);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_t);
            emit_fn_call_n(c, c->t_void, fn_id, ARRAY_SIZE(args), args);
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_e);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_e);
        }
    }
}

static void prepare_dpp_src0(struct spv_ctx *c, const struct xs_gfx10_inst *in)
{
    UINT32 scope = const_u32(c, SpvScopeSubgroup);
    UINT32 lane, raw_x, src_lane, in_bounds = 0, src_active = 0, valid = 0;
    UINT32 safe_src, shuf, lane_mask = 0;
    bool zero_invalid = false;
    UINT8 row_mask = 0xfu, bank_mask = 0xfu;

    /* With FI set, these full-mask permutations read the neighboring quad
     * lane even if its guest EXEC bit is clear. A fragment quad operation
     * also makes Vulkan provide helper invocations at primitive edges. */
    if (c->prog->stage == XS_STAGE_PS && in->dpp_mode == 1 && in->dpp_fi && (in->dpp_ext >> 24) == 0xffu)
    {
        UINT32 ctrl = (in->dpp_ext >> 8) & 0x1ffu, direction;
        switch (ctrl)
        {
            case 0xb1u: direction = 0; break; /* 1, 0, 3, 2 */
            case 0x4eu: direction = 1; break; /* 2, 3, 0, 1 */
            case 0x1bu: direction = 2; break; /* 3, 2, 1, 0 */
            default: direction = 3; break;
        }
        if (direction < 3)
        {
            c->dpp_src0_val = emit_quad_op(c, SpvOpGroupNonUniformQuadSwap, c->t_u32,
                    rd_op_u32(c, in->src0, in->literal), direction);
            c->dpp_lane_mask = 0;
            return;
        }
    }

    lane = src_lane = load_subgroup_lane_id(c);
    raw_x = rd_op_u32(c, in->src0, in->literal);
    c->used_subgroup_ops = true;

    if (in->dpp_mode == 2) /* DPP8 (0xe9 / 0xea) */
    {
        UINT32 sel = in->dpp_ext >> 8;
        UINT32 p   = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lane, const_u32(c, 7));
        UINT32 sh  = emit_binop(c, SpvOpIMul, c->t_u32, p, const_u32(c, 3));
        UINT32 pk  = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                emit_binop(c, SpvOpShiftRightLogical, c->t_u32, const_u32(c, sel), sh), const_u32(c, 7));
        UINT32 base = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lane, const_u32(c, ~7u));
        src_lane = emit_binop(c, SpvOpBitwiseOr, c->t_u32, base, pk);
        zero_invalid = true;
    }
    else /* DPP16 (0xfa) */
    {
        UINT32 ctrl = (in->dpp_ext >> 8) & 0x1ffu;
        UINT32 row  = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lane, const_u32(c, ~15u));
        UINT32 pos  = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lane, const_u32(c, 15));
        UINT32 n    = ctrl & 15u;
        zero_invalid = !!(in->dpp_ext & (1u << 19));
        bank_mask    = (UINT8)((in->dpp_ext >> 24) & 0xfu);
        row_mask     = (UINT8)((in->dpp_ext >> 28) & 0xfu);

        if (ctrl <= 0xffu) /* quad_perm */
        {
            UINT32 p  = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lane, const_u32(c, 3));
            UINT32 sh = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, p, const_u32(c, 1));
            UINT32 pk = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpShiftRightLogical, c->t_u32, const_u32(c, ctrl), sh), const_u32(c, 3));
            UINT32 base = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lane, const_u32(c, ~3u));
            src_lane = emit_binop(c, SpvOpBitwiseOr, c->t_u32, base, pk);
        }
        else if (ctrl >= 0x101u && ctrl <= 0x10fu) /* row_shl:n */
        {
            src_lane  = emit_binop(c, SpvOpIAdd, c->t_u32, lane, const_u32(c, n));
            in_bounds = emit_binop(c, SpvOpULessThan, c->t_bool, pos, const_u32(c, 16u - n));
        }
        else if (ctrl >= 0x111u && ctrl <= 0x11fu) /* row_shr:n */
        {
            src_lane  = emit_binop(c, SpvOpISub, c->t_u32, lane, const_u32(c, n));
            in_bounds = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, pos, const_u32(c, n));
        }
        else if (ctrl >= 0x121u && ctrl <= 0x12fu) /* row_ror:n */
        {
            UINT32 t = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpISub, c->t_u32, pos, const_u32(c, n)), const_u32(c, 15));
            src_lane = emit_binop(c, SpvOpBitwiseOr, c->t_u32, row, t);
        }
        else if (ctrl == 0x140u || ctrl == 0x141u) /* row_mirror / row_half_mirror */
        {
            src_lane = emit_binop(c, SpvOpBitwiseXor, c->t_u32, lane, const_u32(c, ctrl == 0x140u ? 15u : 7u));
        }
        else if (ctrl >= 0x150u && ctrl <= 0x15fu) /* row_share:n */
        {
            src_lane = emit_binop(c, SpvOpBitwiseOr, c->t_u32, row, const_u32(c, n));
        }
        else if (ctrl >= 0x160u && ctrl <= 0x16fu) /* row_xmask:n */
        {
            src_lane = emit_binop(c, SpvOpBitwiseXor, c->t_u32, lane, const_u32(c, n));
        }
    }

    if (!in->dpp_fi)
    {
        UINT32 safe_s = in_bounds ? emit_triop(c, SpvOpSelect, c->t_u32, in_bounds, src_lane, lane) : src_lane;
        if (c->cs_mask_mode)
        {
            UINT32 h = (c->w64_folded && c->w64_half) ? 1u : 0u;
            UINT32 ex_w = emit_load(c, c->t_u32, h ? c->exec_hi_var : c->exec_lo_var);
            UINT32 bit = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpShiftRightLogical, c->t_u32, ex_w, safe_s), const_u32(c, 1));
            src_active = emit_binop(c, SpvOpINotEqual, c->t_bool, bit, const_u32(c, 0));
        }
        else
        {
            UINT32 ex_b = load_exec_bool(c);
            if (ex_b != c->c_true)
            {
                UINT32 ex_u = emit_triop(c, SpvOpSelect, c->t_u32, ex_b, const_u32(c, 1), const_u32(c, 0));
                UINT32 sh_e = alloc_id(c);
                spv_op(&c->sec_body, SpvOpGroupNonUniformShuffle, 6);
                spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, sh_e);
                spv_put(&c->sec_body, scope); spv_put(&c->sec_body, ex_u); spv_put(&c->sec_body, safe_s);
                src_active = emit_binop(c, SpvOpINotEqual, c->t_bool, sh_e, const_u32(c, 0));
            }
        }
    }

    if (in_bounds && src_active)
        valid = emit_binop(c, SpvOpLogicalAnd, c->t_bool, in_bounds, src_active);
    else
        valid = in_bounds ? in_bounds : src_active;

    safe_src = valid ? emit_triop(c, SpvOpSelect, c->t_u32, valid, src_lane, lane) : src_lane;
    shuf = alloc_id(c);
    spv_op(&c->sec_body, SpvOpGroupNonUniformShuffle, 6);
    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, shuf);
    spv_put(&c->sec_body, scope); spv_put(&c->sec_body, raw_x); spv_put(&c->sec_body, safe_src);

    if (valid)
    {
        if (zero_invalid)
            shuf = emit_triop(c, SpvOpSelect, c->t_u32, valid, shuf, const_u32(c, 0));
        else
            lane_mask = valid;
    }

    if (row_mask != 0xfu || bank_mask != 0xfu)
    {
        UINT32 ri = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, lane, const_u32(c, 4));
        UINT32 bi = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                emit_binop(c, SpvOpShiftRightLogical, c->t_u32, lane, const_u32(c, 2)), const_u32(c, 3));
        UINT32 rb, bb, mb;
        if (c->w64_folded && c->w64_half)
            ri = emit_binop(c, SpvOpIAdd, c->t_u32, ri, const_u32(c, 2));
        rb = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, const_u32(c, row_mask), ri);
        bb = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, const_u32(c, bank_mask), bi);
        mb = emit_binop(c, SpvOpINotEqual, c->t_bool,
                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rb, bb), const_u32(c, 1)),
                const_u32(c, 0));
        lane_mask = lane_mask ? emit_binop(c, SpvOpLogicalAnd, c->t_bool, lane_mask, mb) : mb;
    }

    c->dpp_src0_val  = shuf;
    c->dpp_lane_mask = lane_mask;
}

static void emit_vopc(struct spv_ctx *c, UINT16 op, UINT16 dst_sgpr, UINT16 src0, UINT16 src1,
        UINT32 lit, UINT8 abs_mask, UINT8 neg_mask, UINT8 op_sel, const struct xs_gfx10_inst *in)
{
    bool is_cmpx = !!(op & 0x10u);
    if (!c->cs_mask_mode)
    {
        UINT16 s0 = src0;
        UINT32 res, ex;
        if (in && in->dpp_mode) { prepare_dpp_src0(c, in); s0 = GFX10_OP_DPP_TEMP; }
        res = eval_vopc_bool(c, op, s0, src1, lit, abs_mask, neg_mask, op_sel, in);
        if (c->dpp_lane_mask)
            res = emit_binop(c, SpvOpLogicalAnd, c->t_bool, res, c->dpp_lane_mask);
        c->dpp_src0_val = 0; c->dpp_lane_mask = 0;
        ex = load_exec_bool(c);
        if (ex != c->c_true)
            res = emit_binop(c, SpvOpLogicalAnd, c->t_bool, ex, res);
        if (is_cmpx)
            set_exec_bool_var(c, res);
        if (dst_sgpr == GFX10_OP_VCC_LO)
            emit_store(c, c->vcc_var, res);
        else if (dst_sgpr < MAX_SGPRS)
            wr_s_u32(c, dst_sgpr, emit_triop(c, SpvOpSelect, c->t_u32, res, const_u32(c, 0xffffffffu), const_u32(c, 0)));
    }
    else
    {
        UINT32 m0, m1 = const_u32(c, 0), r0, r1, ex0;
        UINT16 s0;
        c->w64_half = 0;
        s0 = src0;
        if (in && in->dpp_mode) { prepare_dpp_src0(c, in); s0 = GFX10_OP_DPP_TEMP; }
        r0 = eval_vopc_bool(c, op, s0, src1, lit, abs_mask, neg_mask, op_sel, in);
        if (c->dpp_lane_mask)
            r0 = emit_binop(c, SpvOpLogicalAnd, c->t_bool, r0, c->dpp_lane_mask);
        c->dpp_src0_val = 0; c->dpp_lane_mask = 0;
        ex0 = load_exec_bool(c);
        if (ex0 != c->c_true)
            r0 = emit_binop(c, SpvOpLogicalAnd, c->t_bool, ex0, r0);
        m0 = emit_ballot_u32(c, r0);
        if (c->w64_folded)
        {
            UINT32 ex1;
            c->w64_half = 1;
            s0 = src0;
            if (in && in->dpp_mode) { prepare_dpp_src0(c, in); s0 = GFX10_OP_DPP_TEMP; }
            r1 = eval_vopc_bool(c, op, s0, src1, lit, abs_mask, neg_mask, op_sel, in);
            if (c->dpp_lane_mask)
                r1 = emit_binop(c, SpvOpLogicalAnd, c->t_bool, r1, c->dpp_lane_mask);
            c->dpp_src0_val = 0; c->dpp_lane_mask = 0;
            ex1 = load_exec_bool(c);
            if (ex1 != c->c_true)
                r1 = emit_binop(c, SpvOpLogicalAnd, c->t_bool, ex1, r1);
            m1 = emit_ballot_u32(c, r1);
            c->w64_half = 0;
        }
        if (is_cmpx)
        {
            if (c->w64_folded)
                wr_s_pair(c, GFX10_OP_EXEC_LO, m0, m1);
            else
                wr_s_u32(c, GFX10_OP_EXEC_LO, m0);
        }
        if (dst_sgpr != GFX10_OP_NULL && !(is_cmpx && dst_sgpr == GFX10_OP_EXEC_LO))
        {
            /* In Wave32 mode, GFX10 v_cmp_* writes ONLY one 32-bit SGPR; never clobber dst_sgpr + 1! */
            if (c->w64_folded || !c->prog->wave32)
                wr_s_pair(c, dst_sgpr, m0, m1);
            else
                wr_s_u32(c, dst_sgpr, m0);
        }
    }
}

/* Byte offsets of the full-EXEC FP32 sum trees in the two water-light shaders.
 * Each tree spans 0x50 bytes, from saving EXEC through its final lane read. */
static int water_light_tree(UINT32 variant, UINT32 pc_dword)
{
    static const UINT16 tiled[] = {0x0570, 0x06a0, 0x2ac4, 0x2b18, 0x2b6c, 0x2c98, 0x2cec,
            0x2d40, 0x2ed8, 0x2f2c, 0x2f80, 0x30b4, 0x3108, 0x315c, 0x335c, 0x33b0,
            0x3404, 0x3538, 0x358c, 0x35e0};
    static const UINT16 local_lights[] = {0x0580, 0x06b0, 0x4a40, 0x4a94, 0x4ae8, 0x4c24,
            0x4c78, 0x4ccc, 0x4e50, 0x4ea4, 0x4ef8, 0x502c, 0x5080, 0x50d4, 0x52d0,
            0x5324, 0x5378, 0x54ac, 0x5500, 0x5554};
    const UINT16 *starts;
    UINT32 i, count, pc;

    starts = variant == 1 ? tiled : local_lights;
    count = variant == 1 ? ARRAY_SIZE(tiled) : ARRAY_SIZE(local_lights);
    pc = pc_dword * sizeof(UINT32);
    for (i = 0; i < count; ++i)
        if (pc > starts[i] && pc < starts[i] + 0x50u) return i;
    return -1;
}

static bool verify_water_light_trees(const struct spv_ctx *c, const struct xs_gfx10_inst *insts, UINT32 count)
{
    UINT8 adds[20] = {0};
    UINT32 i;

    if (!c->w64_folded) return false;
    for (i = 0; i < count; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];
        int tree = water_light_tree(c->prog->water_light_variant, in->pc_dword);

        /* This immediate writes only the FP64/FP16 rounding field. Other
         * hardware MODE writes and indirect calls make the FP32 mode unknown. */
        if ((in->enc == GFX10_ENC_SOPK && (in->op == 0x13u
                || (in->op == 0x15u && ((UINT16)in->simm16 != 0x0881u || in->literal))))
                || (in->enc == GFX10_ENC_SOP1 && in->op == 0x21u)
                || (in->enc == GFX10_ENC_SOPP && (in->op == 0x24u || in->op == 0x25u)))
            return false;
        if (tree < 0) continue;
        if ((in->enc == GFX10_ENC_VOP2 && in->op == 0x03u)
                || (in->enc == GFX10_ENC_VOP3 && in->op == 0x103u))
            adds[tree]++;
    }
    for (i = 0; i < ARRAY_SIZE(adds); ++i)
        if (adds[i] != 6) return false;
    return true;
}

static UINT32 emit_fp32_flush_subnormal(struct spv_ctx *c, UINT32 bits)
{
    UINT32 exponent = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x7f800000u));
    UINT32 tiny = emit_binop(c, SpvOpIEqual, c->t_bool, exponent, const_u32(c, 0));
    UINT32 sign = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x80000000u));
    return emit_triop(c, SpvOpSelect, c->t_u32, tiny, sign, bits);
}

/* The water trees use ordered, non-IEEE FP32 addition with round-to-nearest
 * and signed flush-to-zero. The guest DPP and lane reads already execute in
 * program order through the folded wave. */
static UINT32 emit_water_light_add(struct spv_ctx *c, UINT32 fa, UINT32 fb)
{
    UINT32 a = emit_fp32_flush_subnormal(c, emit_bitcast(c, c->t_u32, fa));
    UINT32 b = emit_fp32_flush_subnormal(c, emit_bitcast(c, c->t_u32, fb));
    UINT32 abs = const_u32(c, 0x7fffffffu), inf = const_u32(c, 0x7f800000u);
    UINT32 am = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, abs);
    UINT32 bm = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, abs);
    UINT32 more_a = emit_binop(c, SpvOpUGreaterThan, c->t_bool, am, bm);
    UINT32 more_b = emit_binop(c, SpvOpUGreaterThan, c->t_bool, bm, am);
    UINT32 winner = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, b);
    UINT32 r, zero, opposite, a_inf, b_inf, a_nan, b_nan, invalid;

    winner = emit_triop(c, SpvOpSelect, c->t_u32, more_b, b, winner);
    winner = emit_triop(c, SpvOpSelect, c->t_u32, more_a, a, winner);
    winner = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, winner, const_u32(c, 0x80000000u));

    r = emit_binop(c, SpvOpFAdd, c->t_f32, emit_bitcast(c, c->t_f32, a), emit_bitcast(c, c->t_f32, b));
    r = emit_fp32_flush_subnormal(c, emit_bitcast(c, c->t_u32, r));
    zero = emit_binop(c, SpvOpIEqual, c->t_bool, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, r, abs), const_u32(c, 0));
    r = emit_triop(c, SpvOpSelect, c->t_u32, zero, winner, r);

    a_inf = emit_binop(c, SpvOpIEqual, c->t_bool, am, inf);
    b_inf = emit_binop(c, SpvOpIEqual, c->t_bool, bm, inf);
    opposite = emit_binop(c, SpvOpINotEqual, c->t_bool, a, b);
    invalid = emit_binop(c, SpvOpLogicalAnd, c->t_bool, emit_binop(c, SpvOpLogicalAnd, c->t_bool, a_inf, b_inf), opposite);
    r = emit_triop(c, SpvOpSelect, c->t_u32, invalid, const_u32(c, 0xffc00000u), r);

    a_nan = emit_binop(c, SpvOpUGreaterThan, c->t_bool, am, inf);
    b_nan = emit_binop(c, SpvOpUGreaterThan, c->t_bool, bm, inf);
    r = emit_triop(c, SpvOpSelect, c->t_u32, b_nan, b, r);
    r = emit_triop(c, SpvOpSelect, c->t_u32, a_nan, a, r);
    return emit_bitcast(c, c->t_f32, r);
}

static void emit_vop2_core(struct spv_ctx *c, UINT16 op, UINT16 dst_v, UINT16 sdst, UINT16 src0, UINT16 src1,
        UINT16 src2, UINT32 lit, UINT8 abs_m, UINT8 neg_m, UINT8 omod, bool clamp, UINT8 op_sel,
        const struct xs_gfx10_inst *in)
{
    UINT32 a, b, r, fa, fb, fr;
    bool sdwa = (in && in->sdwa_valid);

    switch (op)
    {
    case 0x01u: /* v_cndmask_b32 */
    {
        bool is_pc = !sdwa && !abs_m && !neg_m && op_is_code_pc(c->prov, c->v_code_pc, src0)
                && op_is_code_pc(c->prov, c->v_code_pc, src1);
        UINT32 cond = load_sgpr_mask_bit(c, src2, lit);
        a = rd_op_u32(c, src0, lit);
        b = rd_op_u32(c, src1, lit);
        if (sdwa)
        {
            a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1));
            b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2));
        }
        /* These modifiers act on the sign bit of each selected source, including zero and NaN. */
        if (abs_m & 1) a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, const_u32(c, 0x7fffffffu));
        if (abs_m & 2) b = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 0x7fffffffu));
        if (neg_m & 1) a = emit_binop(c, SpvOpBitwiseXor, c->t_u32, a, const_u32(c, 0x80000000u));
        if (neg_m & 2) b = emit_binop(c, SpvOpBitwiseXor, c->t_u32, b, const_u32(c, 0x80000000u));
        r = emit_triop(c, SpvOpSelect, c->t_u32, cond, b, a);
        if (sdwa)
            wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused);
        else
            wr_v_u32(c, dst_v, r);
        if (is_pc) v_code_pc_set(c->v_code_pc, dst_v, true);
        break;
    }
    case 0x02u: /* v_dot2c_f32_f16: dst += src0.lo*src1.lo + src0.hi*src1.hi */
    {
        UINT32 a0 = rd_op_f16(c, src0, lit, false, false, false);
        UINT32 a1 = rd_op_f16(c, src0, lit, true,  false, false);
        UINT32 b0 = rd_op_f16(c, src1, lit, false, false, false);
        UINT32 b1 = rd_op_f16(c, src1, lit, true,  false, false);
        fr = emit_bitcast(c, c->t_f32, rd_v_u32(c, dst_v));
        fr = emit_glsl3(c, GLSLstd450Fma, c->t_f32, a0, b0, fr);
        fr = emit_glsl3(c, GLSLstd450Fma, c->t_f32, a1, b1, fr);
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, fr, omod, clamp));
        break;
    }
    case 0x03u: /* v_add_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        fr = c->water_light_variant && water_light_tree(c->water_light_variant, c->cur_pc) >= 0
                ? emit_water_light_add(c, fa, fb)
                : emit_binop(c, SpvOpFAdd, c->t_f32, fa, fb);
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, fr, omod, clamp));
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
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        /* A zero operand in a plain product can yield signed zero or NaN.
         * The output multiplier is positive and the clamp maps both to +0. */
        fr = clamp ? emit_binop(c, SpvOpFMul, c->t_f32, fa, fb) : emit_f32_mul_legacy(c, fa, fb);
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, fr, omod, clamp));
        break;
    case 0x08u: /* v_mul_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_binop(c, SpvOpFMul, c->t_f32, fa, fb), omod, clamp));
        break;
    case 0x09u: /* v_mul_i32_i24 */
        a = emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                emit_bitcast(c, c->t_i32, rd_op_u32(c, src0, lit)), const_u32(c, 0), const_u32(c, 24)));
        b = emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                emit_bitcast(c, c->t_i32, rd_op_u32(c, src1, lit)), const_u32(c, 0), const_u32(c, 24)));
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpIMul, c->t_u32, a, b));
        break;
    case 0x0bu: /* v_mul_u32_u24 */
        a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, src0, lit), const_u32(c, 0xffffffu));
        b = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, src1, lit), const_u32(c, 0xffffffu));
        wr_v_u32(c, dst_v, emit_binop(c, SpvOpIMul, c->t_u32, a, b));
        break;
    case 0x0au: /* v_mul_hi_i32_i24: bits 63:32 of the 48-bit product of two signed 24-bit values */
    {
        UINT32 ext;
        a = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                emit_bitcast(c, c->t_i32, rd_op_u32(c, src0, lit)), const_u32(c, 0), const_u32(c, 24));
        b = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                emit_bitcast(c, c->t_i32, rd_op_u32(c, src1, lit)), const_u32(c, 0), const_u32(c, 24));
        ext = emit_binop(c, SpvOpSMulExtended, c->t_st_i32x2, a, b);
        wr_v_u32(c, dst_v, emit_bitcast(c, c->t_u32, emit_extract(c, c->t_i32, ext, 1)));
        break;
    }
    case 0x0cu: /* v_mul_hi_u32_u24: bits 63:32 of the 48-bit product of two unsigned 24-bit values */
    {
        UINT32 ext;
        a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, src0, lit), const_u32(c, 0xffffffu));
        b = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, src1, lit), const_u32(c, 0xffffffu));
        ext = emit_binop(c, SpvOpUMulExtended, c->t_st_u32x2, a, b);
        wr_v_u32(c, dst_v, emit_extract(c, c->t_u32, ext, 1));
        break;
    }
    case 0x0du: /* v_dot4c_i32_i8: D += the sum of the four products of the signed bytes of src0 and src1 */
    {
        UINT32 k, sum = rd_v_u32(c, dst_v);
        a = emit_bitcast(c, c->t_i32, rd_op_u32(c, src0, lit));
        b = emit_bitcast(c, c->t_i32, rd_op_u32(c, src1, lit));
        for (k = 0; k < 4; ++k)
        {
            UINT32 ab = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, a, const_u32(c, k * 8u), const_u32(c, 8));
            UINT32 bb = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, b, const_u32(c, k * 8u), const_u32(c, 8));
            sum = emit_binop(c, SpvOpIAdd, c->t_u32, sum,
                    emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpIMul, c->t_i32, ab, bb)));
        }
        wr_v_u32(c, dst_v, sum);
        break;
    }
    case 0x0fu: /* v_min_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_f32_min(c, fa, fb), omod, clamp));
        break;
    case 0x10u: /* v_max_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_f32_max(c, fa, fb), omod, clamp));
        break;
    case 0x11u: /* v_min_i32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMin, c->t_i32, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b)));
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x12u: /* v_max_i32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMax, c->t_i32, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b)));
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x13u: /* v_min_u32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_glsl2(c, GLSLstd450UMin, c->t_u32, a, b);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x14u: /* v_max_u32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_glsl2(c, GLSLstd450UMax, c->t_u32, a, b);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x16u: /* v_lshrrev_b32 (dst = src1 >> (src0 & 31)) */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, b, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, const_u32(c, 31)));
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x18u: /* v_ashrrev_i32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32, emit_bitcast(c, c->t_i32, b),
                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, const_u32(c, 31))));
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x1au: /* v_lshlrev_b32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, b, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, const_u32(c, 31)));
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x1bu: /* v_and_b32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, b);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x1cu: /* v_or_b32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, b);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        v_code_pc_set(c->v_int_packed, dst_v, true);
        break;
    case 0x1du: /* v_xor_b32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_binop(c, SpvOpBitwiseXor, c->t_u32, a, b);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x1eu: /* v_xnor_b32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpBitwiseXor, c->t_u32, a, b));
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x06u: /* v_mac_legacy_f32 */
    case 0x1fu: /* v_mac_f32 */
    case 0x2bu: /* v_fmac_f32 */
    {
        UINT32 res_f;
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        fr = rd_op_f32(c, (UINT16)(GFX10_OP_VGPR0 + dst_v), 0, !!(abs_m & 4), !!(neg_m & 4));
        if (op == 0x2bu)
            res_f = emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fb, fr);
        else
        {
            UINT32 prod = (op == 0x06u) ? emit_f32_mul_legacy(c, fa, fb) : emit_binop(c, SpvOpFMul, c->t_f32, fa, fb);
            res_f = emit_binop(c, SpvOpFAdd, c->t_f32, prod, fr);
        }
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, res_f, omod, clamp));
        break;
    }
    case 0x20u: /* v_madmk_f32: unfused src0 * lit + src1 */
    {
        UINT32 prod, sum;
        fa = rd_op_f32(c, src0, lit, false, false);
        fb = rd_op_f32(c, src1, lit, false, false);
        prod = emit_binop(c, SpvOpFMul, c->t_f32, fa, const_f32_bits(c, lit));
        sum = emit_binop(c, SpvOpFAdd, c->t_f32, prod, fb);
        wr_v_f32(c, dst_v, sum);
        break;
    }
    case 0x2cu: /* v_fmamk_f32: dst = src0 * lit + src1 */
        fa = rd_op_f32(c, src0, lit, false, false);
        fb = rd_op_f32(c, src1, lit, false, false);
        wr_v_f32(c, dst_v, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, const_f32_bits(c, lit), fb));
        break;
    case 0x21u: /* v_madak_f32: unfused src0 * src1 + lit */
    {
        UINT32 prod, sum;
        fa = rd_op_f32(c, src0, lit, false, false);
        fb = rd_op_f32(c, src1, lit, false, false);
        prod = emit_binop(c, SpvOpFMul, c->t_f32, fa, fb);
        sum = emit_binop(c, SpvOpFAdd, c->t_f32, prod, const_f32_bits(c, lit));
        wr_v_f32(c, dst_v, sum);
        break;
    }
    case 0x2du: /* v_fmaak_f32: dst = src0 * src1 + lit */
        fa = rd_op_f32(c, src0, lit, false, false);
        fb = rd_op_f32(c, src1, lit, false, false);
        wr_v_f32(c, dst_v, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fb, const_f32_bits(c, lit)));
        break;
    case 0x25u: /* v_add_nc_u32 */
    {
        bool is_pc = !sdwa && (op_is_code_pc(c->prov, c->v_code_pc, src0)
                || op_is_code_pc(c->prov, c->v_code_pc, src1));
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_binop(c, SpvOpIAdd, c->t_u32, a, b);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        if (is_pc) v_code_pc_set(c->v_code_pc, dst_v, true);
        break;
    }
    case 0x26u: /* v_sub_nc_u32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_binop(c, SpvOpISub, c->t_u32, a, b);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x27u: /* v_subrev_nc_u32 */
        a = rd_op_u32(c, src0, lit); b = rd_op_u32(c, src1, lit);
        if (sdwa) { a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1)); b = apply_sdwa_src(c, b, in->sdwa_src1_sel, !!(in->sdwa_sext & 2)); }
        r = emit_binop(c, SpvOpISub, c->t_u32, b, a);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x28u: /* v_add_co_ci_u32 */
    {
        UINT32 cin_b = load_sgpr_mask_bit(c, src2, lit);
        UINT32 cin = emit_triop(c, SpvOpSelect, c->t_u32, cin_b, const_u32(c, 1), const_u32(c, 0));
        UINT32 s1;
        a = rd_op_u32(c, src0, lit);
        b = rd_op_u32(c, src1, lit);
        s1 = emit_binop(c, SpvOpIAdd, c->t_u32, a, b);
        r  = emit_binop(c, SpvOpIAdd, c->t_u32, s1, cin);
        wr_v_u32(c, dst_v, r);
        if (cur_vcc_live(c))
        {
            UINT32 ov1 = emit_binop(c, SpvOpULessThan, c->t_bool, s1, a);
            UINT32 ov2 = emit_binop(c, SpvOpULessThan, c->t_bool, r, s1);
            wr_lane_flag(c, sdst, emit_binop(c, SpvOpLogicalOr, c->t_bool, ov1, ov2));
        }
        break;
    }
    case 0x29u: /* v_sub_co_ci_u32: src0 - src1 - cin */
    {
        UINT32 bin_b = load_sgpr_mask_bit(c, src2, lit);
        UINT32 bin = emit_triop(c, SpvOpSelect, c->t_u32, bin_b, const_u32(c, 1), const_u32(c, 0));
        UINT32 d1;
        a = rd_op_u32(c, src0, lit);
        b = rd_op_u32(c, src1, lit);
        d1 = emit_binop(c, SpvOpISub, c->t_u32, a, b);
        r  = emit_binop(c, SpvOpISub, c->t_u32, d1, bin);
        wr_v_u32(c, dst_v, r);
        if (cur_vcc_live(c))
        {
            UINT32 bw1 = emit_binop(c, SpvOpUGreaterThan, c->t_bool, b, a);
            UINT32 bw2 = emit_binop(c, SpvOpUGreaterThan, c->t_bool, bin, d1);
            wr_lane_flag(c, sdst, emit_binop(c, SpvOpLogicalOr, c->t_bool, bw1, bw2));
        }
        break;
    }
    case 0x2au: /* v_subrev_co_ci_u32: src1 - src0 - cin */
    {
        UINT32 bin_b = load_sgpr_mask_bit(c, src2, lit);
        UINT32 bin = emit_triop(c, SpvOpSelect, c->t_u32, bin_b, const_u32(c, 1), const_u32(c, 0));
        UINT32 d1;
        a = rd_op_u32(c, src0, lit);
        b = rd_op_u32(c, src1, lit);
        d1 = emit_binop(c, SpvOpISub, c->t_u32, b, a);
        r  = emit_binop(c, SpvOpISub, c->t_u32, d1, bin);
        wr_v_u32(c, dst_v, r);
        if (cur_vcc_live(c))
        {
            UINT32 bw1 = emit_binop(c, SpvOpUGreaterThan, c->t_bool, a, b);
            UINT32 bw2 = emit_binop(c, SpvOpUGreaterThan, c->t_bool, bin, d1);
            wr_lane_flag(c, sdst, emit_binop(c, SpvOpLogicalOr, c->t_bool, bw1, bw2));
        }
        break;
    }
    case 0x2fu: /* v_cvt_pkrtz_f16_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f32(c, src1, lit, !!(abs_m & 2), !!(neg_m & 2));
        wr_v_u32(c, dst_v, pack_f16x2(c, fa, fb));
        break;
    case 0x32u: /* v_add_f16 */
    case 0x33u: /* v_sub_f16 */
    case 0x34u: /* v_subrev_f16 */
    case 0x35u: /* v_mul_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f16(c, src1, lit, !!(op_sel & 2), !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_binary_f16(c, op, c->t_f32, fa, fb),
                omod, clamp), !!(op_sel & 8));
        break;
    case 0x36u: /* v_fmac_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f16(c, src1, lit, !!(op_sel & 2), !!(abs_m & 2), !!(neg_m & 2));
        fr = rd_op_f16(c, GFX10_OP_VGPR0 + dst_v, 0, !!(op_sel & 8), false, false);
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fb, fr), omod, clamp), !!(op_sel & 8));
        break;
    case 0x37u: /* v_fmamk_f16: dst.lo = src0.lo * lit_f16 + src1.lo */
    {
        UINT32 fl = emit_extract(c, c->t_f32, emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, const_u32(c, lit)), 0);
        fa = rd_op_f16(c, src0, lit, false, false, false);
        fb = rd_op_f16(c, src1, lit, false, false, false);
        wr_v_f16_half(c, dst_v, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fl, fb), false);
        break;
    }
    case 0x38u: /* v_fmaak_f16: dst.lo = src0.lo * src1.lo + lit_f16 */
    {
        UINT32 fl = emit_extract(c, c->t_f32, emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, const_u32(c, lit)), 0);
        fa = rd_op_f16(c, src0, lit, false, false, false);
        fb = rd_op_f16(c, src1, lit, false, false, false);
        wr_v_f16_half(c, dst_v, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fb, fl), false);
        break;
    }
    case 0x39u: /* v_max_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f16(c, src1, lit, !!(op_sel & 2), !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_f32_max(c, fa, fb), omod, clamp), !!(op_sel & 8));
        break;
    case 0x3au: /* v_min_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        fb = rd_op_f16(c, src1, lit, !!(op_sel & 2), !!(abs_m & 2), !!(neg_m & 2));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_f32_min(c, fa, fb), omod, clamp), !!(op_sel & 8));
        break;
    case 0x3bu: /* v_ldexp_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        b  = emit_bitcast(c, c->t_i32, rd_op_u16(c, src1, lit, !!(op_sel & 2), true));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_glsl2(c, GLSLstd450Ldexp, c->t_f32, fa, b), omod, clamp), !!(op_sel & 8));
        break;
    case 0x3cu: /* v_pk_fmac_f16: dst.lo += src0.lo*src1.lo; dst.hi += src0.hi*src1.hi */
    {
        UINT32 a0 = rd_op_f16(c, src0, lit, false, false, false);
        UINT32 a1 = rd_op_f16(c, src0, lit, true,  false, false);
        UINT32 b0 = rd_op_f16(c, src1, lit, false, false, false);
        UINT32 b1 = rd_op_f16(c, src1, lit, true,  false, false);
        UINT32 d0 = rd_op_f16(c, GFX10_OP_VGPR0 + dst_v, 0, false, false, false);
        UINT32 d1 = rd_op_f16(c, GFX10_OP_VGPR0 + dst_v, 0, true,  false, false);
        wr_v_u32(c, dst_v, pack_f16x2(c,
                emit_glsl3(c, GLSLstd450Fma, c->t_f32, a0, b0, d0),
                emit_glsl3(c, GLSLstd450Fma, c->t_f32, a1, b1, d1)));
        break;
    }
    default:
        note_unhandled_op(c, GFX10_ENC_VOP2, op);
        break;
    }
}

static UINT32 read_relative_vgpr(struct spv_ctx *c, UINT32 base, UINT32 offset)
{
    UINT32 vals[MAX_VGPRS];
    UINT32 count = (base < c->vgpr_limit) ? (c->vgpr_limit - base) : 0u;
    UINT32 i, bit = 0, out_of_range, res;

    if (!c->opt_emit_simplify)
    {
        UINT32 value = rd_v_u32(c, base), reg;
        for (reg = base + 1; reg < c->vgpr_limit; ++reg)
        {
            UINT32 matches = emit_binop(c, SpvOpIEqual, c->t_bool, offset, const_u32(c, reg - base));
            value = emit_triop(c, SpvOpSelect, c->t_u32, matches, rd_v_u32(c, reg), value);
        }
        return value;
    }

    if (count == 0u) return rd_v_u32(c, base);
    if (count == 1u) return rd_v_u32(c, base);

    /* Balanced binary mux tree (O(log2 N) depth instead of 256-deep linear OpSelect chain),
     * preserving exact v[base] fallback when offset >= count. */
    for (i = 0; i < count; ++i) vals[i] = rd_v_u32(c, base + i);
    while (count > 1u)
    {
        UINT32 bit_set = emit_binop(c, SpvOpINotEqual, c->t_bool,
                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, offset, const_u32(c, 1u << bit)), const_u32(c, 0));
        UINT32 next_count = 0;
        for (i = 0; i < count; i += 2u)
        {
            if (i + 1u < count)
                vals[next_count++] = emit_triop(c, SpvOpSelect, c->t_u32, bit_set, vals[i + 1u], vals[i]);
            else
                vals[next_count++] = vals[i];
        }
        count = next_count;
        bit++;
    }
    res = vals[0];
    if (base < c->vgpr_limit)
    {
        out_of_range = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, offset, const_u32(c, c->vgpr_limit - base));
        res = emit_triop(c, SpvOpSelect, c->t_u32, out_of_range, rd_v_u32(c, base), res);
    }
    return res;
}

static void write_relative_vgpr(struct spv_ctx *c, UINT32 base, UINT32 offset, UINT32 value)
{
    UINT32 reg;

    /* A register reached only through M0 can still carry a live value between blocks. */
    for (reg = base; reg < c->vgpr_limit; ++reg)
    {
        UINT32 matches = emit_binop(c, SpvOpIEqual, c->t_bool, offset, const_u32(c, reg - base));
        wr_v_u32(c, reg, emit_triop(c, SpvOpSelect, c->t_u32, matches, value, rd_v_u32(c, reg)));
    }
}

static UINT32 emit_nonfinite_result(struct spv_ctx *c, UINT32 source, UINT32 result)
{
    UINT32 bits = emit_bitcast(c, c->t_u32, source);
    UINT32 magnitude = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x7fffffffu));
    UINT32 nonfinite = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, magnitude, const_u32(c, 0x7f800000u));
    UINT32 nan = emit_binop(c, SpvOpBitwiseOr, c->t_u32, bits, const_u32(c, 0x00400000u));
    return emit_triop(c, SpvOpSelect, c->t_f32, nonfinite, emit_bitcast(c, c->t_f32, nan), result);
}

static UINT32 emit_guest_fract(struct spv_ctx *c, UINT32 source, bool half)
{
    UINT32 result = emit_glsl1(c, GLSLstd450Fract, c->t_f32, source);
    UINT32 bits = emit_bitcast(c, c->t_u32, result);
    UINT32 threshold = const_u32(c, half ? 0x3f7ff000u : 0x3f800000u);
    UINT32 below_one = const_f32_bits(c, half ? 0x3f7fe000u : 0x3f7fffffu);
    UINT32 reaches_one = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, bits, threshold);
    UINT32 in_range = emit_binop(c, SpvOpULessThanEqual, c->t_bool, bits, const_u32(c, 0x3f800000u));

    /* In the half case, cap at the midpoint that rounds to 1.0 when packed.
     * Test the bits so a driver cannot turn the select into a NaN-skipping min. */
    reaches_one = emit_binop(c, SpvOpLogicalAnd, c->t_bool, reaches_one, in_range);
    result = emit_triop(c, SpvOpSelect, c->t_f32, reaches_one, below_one, result);
    return emit_nonfinite_result(c, source, result);
}

/* Reduce in turns while the fractional part is still exact. */
static UINT32 emit_guest_trig(struct spv_ctx *c, UINT32 source, bool cosine)
{
    UINT32 whole = emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, source);
    UINT32 part = emit_binop(c, SpvOpFSub, c->t_f32, source, whole);
    UINT32 angle = emit_binop(c, SpvOpFMul, c->t_f32, part, const_f32_bits(c, 0x40c90fdbu));
    UINT32 result = emit_glsl1(c, cosine ? GLSLstd450Cos : GLSLstd450Sin, c->t_f32, angle);
    UINT32 magnitude = emit_glsl1(c, GLSLstd450FAbs, c->t_f32, part);
    UINT32 zero_at = const_f32_bits(c, cosine ? 0x3e800000u : 0x3f000000u);
    UINT32 exact_zero = emit_binop(c, SpvOpFOrdEqual, c->t_bool, magnitude, zero_at);
    UINT32 zero = const_f32_bits(c, 0);

    result = emit_triop(c, SpvOpSelect, c->t_f32, exact_zero, zero, result);
    if (!cosine)
        result = emit_triop(c, SpvOpSelect, c->t_f32, emit_f32_is_zero(c, source), source, result);
    return emit_nonfinite_result(c, source, result);
}

static UINT32 emit_guest_norm16(struct spv_ctx *c, UINT16 op, UINT32 literal,
        bool high, bool absolute, bool negate, bool signed_result)
{
    static const UINT16 inline_float[] = {0x3800, 0xb800, 0x3c00, 0xbc00,
            0x4000, 0xc000, 0x4400, 0xc400, 0x3118};
    UINT32 zero = const_u32(c, 0), one = const_u32(c, 1);
    UINT32 scale = const_u32(c, signed_result ? 32767 : 65535);
    UINT32 bits, negative, magnitude, exponent, fraction, subnormal;
    UINT32 mantissa, shift, product, quotient, remainder, halfway, odd, round_up, clamp;

    if (op >= 240 && op < 240 + ARRAY_SIZE(inline_float))
        bits = const_u32(c, inline_float[op - 240]);
    else
    {
        bits = rd_op_u32(c, op, literal);
        if (high)
            bits = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, bits, const_u32(c, 16));
        bits = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0xffffu));
    }
    if (absolute)
        bits = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x7fffu));
    if (negate)
        bits = emit_binop(c, SpvOpBitwiseXor, c->t_u32, bits, const_u32(c, 0x8000u));

    negative = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, bits, const_u32(c, 0x8000u));
    magnitude = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bits, const_u32(c, 0x7fffu));
    exponent = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, magnitude, const_u32(c, 10));
    fraction = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, magnitude, const_u32(c, 0x3ffu));
    subnormal = emit_binop(c, SpvOpIEqual, c->t_bool, exponent, zero);
    mantissa = emit_binop(c, SpvOpBitwiseOr, c->t_u32, fraction, const_u32(c, 0x400u));
    mantissa = emit_triop(c, SpvOpSelect, c->t_u32, subnormal, fraction, mantissa);

    /* For |x| < 1, |x| = mantissa / 2^shift. Bound the shift for
     * saturated inputs too, since SPIR-V still evaluates their product. */
    exponent = emit_glsl2(c, GLSLstd450UMax, c->t_u32, exponent, one);
    exponent = emit_glsl2(c, GLSLstd450UMin, c->t_u32, exponent, const_u32(c, 14));
    shift = emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 25), exponent);
    product = emit_binop(c, SpvOpIMul, c->t_u32, mantissa, scale);
    quotient = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, product, shift);
    remainder = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, quotient, shift);
    remainder = emit_binop(c, SpvOpISub, c->t_u32, product, remainder);
    halfway = emit_binop(c, SpvOpISub, c->t_u32, shift, one);
    halfway = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, one, halfway);
    /* With an odd quotient, moving the tie threshold down by one
     * includes equality in the round-up case. */
    odd = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, quotient, one);
    halfway = emit_binop(c, SpvOpISub, c->t_u32, halfway, odd);
    round_up = emit_binop(c, SpvOpUGreaterThan, c->t_bool, remainder, halfway);
    quotient = emit_binop(c, SpvOpIAdd, c->t_u32, quotient,
            emit_triop(c, SpvOpSelect, c->t_u32, round_up, one, zero));

    clamp = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, magnitude, const_u32(c, 0x3c00u));
    quotient = emit_triop(c, SpvOpSelect, c->t_u32, clamp, scale, quotient);
    clamp = emit_binop(c, SpvOpUGreaterThan, c->t_bool, magnitude, const_u32(c, 0x7c00u));
    quotient = emit_triop(c, SpvOpSelect, c->t_u32, clamp, zero, quotient);
    return emit_triop(c, SpvOpSelect, c->t_u32, negative,
            signed_result ? emit_binop(c, SpvOpISub, c->t_u32, zero, quotient) : zero, quotient);
}

static void emit_vop1_core(struct spv_ctx *c, UINT16 op, UINT16 dst_v, UINT16 src0,
        UINT32 lit, UINT8 abs_m, UINT8 neg_m, UINT8 omod, bool clamp, UINT8 op_sel,
        const struct xs_gfx10_inst *in)
{
    UINT32 a, fa, r;
    bool sdwa = (in && in->sdwa_valid);
    switch (op)
    {
    case 0x00u: /* v_nop */
    case 0x1bu: /* v_pipeflush */
    case 0x41u: /* v_clrexcp */
        break;
    case 0x01u: /* v_mov_b32 */
    {
        bool plain = (!sdwa && !abs_m && !neg_m && !omod && !clamp);
        bool is_pc = plain && op_is_code_pc(c->prov, c->v_code_pc, src0);
        bool src_is_vgpr = (plain && src0 >= GFX10_OP_VGPR0 && src0 < GFX10_OP_VGPR0 + MAX_VGPRS);
        UINT32 src_v = src_is_vgpr ? (UINT32)(src0 - GFX10_OP_VGPR0) : 0;
        bool src_packed = src_is_vgpr && v_code_pc_get(c->v_int_packed, src_v);
        UINT32 src_vid = src_is_vgpr ? c->v_val_id[src_v] : 0;
        if (sdwa)
        {
            a = apply_sdwa_src(c, rd_op_u32(c, src0, lit), in->sdwa_src0_sel, !!(in->sdwa_sext & 1));
            wr_v_sdwa(c, dst_v, a, in->sdwa_dst_sel, in->sdwa_dst_unused);
        }
        else if (abs_m || neg_m || omod || clamp)
            wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1)), omod, clamp));
        else
            wr_v_u32(c, dst_v, rd_op_u32(c, src0, lit));
        if (is_pc) v_code_pc_set(c->v_code_pc, dst_v, true);
        if (src_is_vgpr && dst_v < MAX_VGPRS)
        {
            if (src_packed) v_code_pc_set(c->v_int_packed, dst_v, true);
            if (src_vid) c->v_val_id[dst_v] = src_vid;
        }
        break;
    }
    case 0x02u: /* v_readfirstlane_b32 (writes SGPR dst_v! Reads lowest active lane under EXEC!) */
    {
        bool is_pc = op_is_code_pc(c->prov, c->v_code_pc, src0);
        UINT32 scope = const_u32(c, SpvScopeSubgroup);
        c->used_subgroup_ops = true;
        if (c->w64_folded)
        {
            UINT32 ex_lo = emit_load(c, c->t_u32, c->exec_lo_var);
            UINT32 ex_hi = emit_load(c, c->t_u32, c->exec_hi_var);
            UINT32 has_lo = emit_binop(c, SpvOpINotEqual, c->t_bool, ex_lo, const_u32(c, 0));
            UINT32 has_hi = emit_binop(c, SpvOpINotEqual, c->t_bool, ex_hi, const_u32(c, 0));
            UINT32 fl_lo = emit_triop(c, SpvOpSelect, c->t_u32, has_lo,
                    emit_glsl1(c, GLSLstd450FindILsb, c->t_u32, ex_lo), const_u32(c, 0));
            UINT32 fl_hi = emit_triop(c, SpvOpSelect, c->t_u32, has_hi,
                    emit_glsl1(c, GLSLstd450FindILsb, c->t_u32, ex_hi), const_u32(c, 0));
            UINT32 v0, v1, sh0, sh1;
            c->w64_half = 0; v0 = rd_op_u32(c, src0, lit);
            c->w64_half = 1; v1 = rd_op_u32(c, src0, lit);
            c->w64_half = 0;
            sh0 = alloc_id(c);
            spv_op(&c->sec_body, SpvOpGroupNonUniformShuffle, 6);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, sh0);
            spv_put(&c->sec_body, scope); spv_put(&c->sec_body, v0); spv_put(&c->sec_body, fl_lo);
            sh1 = alloc_id(c);
            spv_op(&c->sec_body, SpvOpGroupNonUniformShuffle, 6);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, sh1);
            spv_put(&c->sec_body, scope); spv_put(&c->sec_body, v1); spv_put(&c->sec_body, fl_hi);
            r = emit_triop(c, SpvOpSelect, c->t_u32, has_lo, sh0, sh1);
            wr_s_u32(c, dst_v, r);
        }
        else if (cur_exec_all_active(c))
        {
            UINT32 sval = rd_op_u32(c, src0, lit);
            r = alloc_id(c);
            spv_op(&c->sec_body, SpvOpGroupNonUniformBroadcastFirst, 5);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, r);
            spv_put(&c->sec_body, scope); spv_put(&c->sec_body, sval);
            wr_s_u32(c, dst_v, r);
        }
        else
        {
            UINT32 ex_lo = c->cs_mask_mode ? emit_load(c, c->t_u32, c->exec_lo_var)
                                           : emit_ballot_u32(c, emit_load(c, c->t_bool, c->exec_var));
            UINT32 has_lo = emit_binop(c, SpvOpINotEqual, c->t_bool, ex_lo, const_u32(c, 0));
            UINT32 fl_lo = emit_triop(c, SpvOpSelect, c->t_u32, has_lo,
                    emit_glsl1(c, GLSLstd450FindILsb, c->t_u32, ex_lo), const_u32(c, 0));
            UINT32 sval = rd_op_u32(c, src0, lit);
            r = alloc_id(c);
            spv_op(&c->sec_body, SpvOpGroupNonUniformShuffle, 6);
            spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, r);
            spv_put(&c->sec_body, scope); spv_put(&c->sec_body, sval); spv_put(&c->sec_body, fl_lo);
            wr_s_u32(c, dst_v, r);
        }
        if (is_pc && dst_v < MAX_SGPRS)
        {
            memset(&c->prov[dst_v], 0, sizeof(c->prov[dst_v]));
            c->prov[dst_v].kind = PROV_CODE_PC;
            c->prov[dst_v].has_addr_offset = true;
        }
        break;
    }
    case 0x03u: /* v_cvt_i32_f64 */
        wr_v_u32(c, dst_v, emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpConvertFToS, c->t_i32,
                rd_op_f64(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1)))));
        break;
    case 0x04u: /* v_cvt_f64_i32 */
        wr_v_f64(c, dst_v, emit_unop(c, SpvOpConvertSToF, ensure_f64_type(c),
                emit_bitcast(c, c->t_i32, rd_op_u32(c, src0, lit))));
        break;
    case 0x05u: /* v_cvt_f32_i32 */
        a = rd_op_u32(c, src0, lit);
        if (sdwa) a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_unop(c, SpvOpConvertSToF, c->t_f32, emit_bitcast(c, c->t_i32, a)), omod, clamp));
        break;
    case 0x06u: /* v_cvt_f32_u32 */
        a = rd_op_u32(c, src0, lit);
        if (sdwa) a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_unop(c, SpvOpConvertUToF, c->t_f32, a), omod, clamp));
        break;
    case 0x07u: /* v_cvt_u32_f32 (RDNA2 saturates [0, 0xffffffff] and maps NaN -> 0) */
    {
        UINT32 is_nan, lo_oob, hi_oob, safe_f;
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        is_nan = emit_f32_is_nan(c, fa);
        lo_oob = emit_binop(c, SpvOpLogicalOr, c->t_bool, is_nan,
                emit_binop(c, SpvOpFOrdLessThanEqual, c->t_bool, fa, const_f32_bits(c, 0u)));
        hi_oob = emit_binop(c, SpvOpFOrdGreaterThanEqual, c->t_bool, fa, const_f32_bits(c, 0x4f800000u));
        safe_f = emit_triop(c, SpvOpSelect, c->t_f32,
                emit_binop(c, SpvOpLogicalOr, c->t_bool, lo_oob, hi_oob), const_f32_bits(c, 0u), fa);
        r = emit_unop(c, SpvOpConvertFToU, c->t_u32, safe_f);
        r = emit_triop(c, SpvOpSelect, c->t_u32, hi_oob, const_u32(c, 0xffffffffu), r);
        r = emit_triop(c, SpvOpSelect, c->t_u32, lo_oob, const_u32(c, 0u), r);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    }
    case 0x08u: /* v_cvt_i32_f32 */
    case 0x0cu: /* v_cvt_rpi_i32_f32 */
    case 0x0du: /* v_cvt_flr_i32_f32 */
    {
        UINT32 is_nan, lo_oob, hi_oob, safe_f;
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        if (op == 0x0du)
            fa = emit_glsl1(c, GLSLstd450Floor, c->t_f32, fa);
        else if (op == 0x0cu)
        {
            /* Exact floor(x + 0.5) ties-up without intermediate f32 rounding */
            UINT32 fl = emit_glsl1(c, GLSLstd450Floor, c->t_f32, fa);
            UINT32 fr = emit_binop(c, SpvOpFSub, c->t_f32, fa, fl);
            UINT32 up = emit_binop(c, SpvOpFOrdGreaterThanEqual, c->t_bool, fr, const_f32_bits(c, 0x3f000000u));
            fa = emit_triop(c, SpvOpSelect, c->t_f32, up, emit_binop(c, SpvOpFAdd, c->t_f32, fl, const_f32_bits(c, 0x3f800000u)), fl);
        }
        is_nan = emit_f32_is_nan(c, fa);
        lo_oob = emit_binop(c, SpvOpFOrdLessThanEqual, c->t_bool, fa, const_f32_bits(c, 0xcf000000u));
        hi_oob = emit_binop(c, SpvOpFOrdGreaterThanEqual, c->t_bool, fa, const_f32_bits(c, 0x4f000000u));
        safe_f = emit_triop(c, SpvOpSelect, c->t_f32,
                emit_binop(c, SpvOpLogicalOr, c->t_bool, is_nan, emit_binop(c, SpvOpLogicalOr, c->t_bool, lo_oob, hi_oob)),
                const_f32_bits(c, 0u), fa);
        r = emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpConvertFToS, c->t_i32, safe_f));
        r = emit_triop(c, SpvOpSelect, c->t_u32, hi_oob, const_u32(c, 0x7fffffffu), r);
        r = emit_triop(c, SpvOpSelect, c->t_u32, lo_oob, const_u32(c, 0x80000000u), r);
        r = emit_triop(c, SpvOpSelect, c->t_u32, is_nan, const_u32(c, 0u), r);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    }
    case 0x0au: /* v_cvt_f16_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        fa = apply_f32_omod_clamp(c, fa, omod, clamp);
        if (sdwa) wr_v_sdwa(c, dst_v, pack_f16x2(c, fa, const_f32_bits(c, 0)), in->sdwa_dst_sel, in->sdwa_dst_unused);
        else wr_v_f16_half(c, dst_v, fa, !!(op_sel & 8));
        break;
    case 0x0bu: /* v_cvt_f32_f16 */
    {
        bool hi = !!(op_sel & 1);
        if (sdwa && in->sdwa_src0_sel == 5u) hi = true;
        fa = rd_op_f16(c, src0, lit, hi, !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, fa, omod, clamp));
        break;
    }
    case 0x0eu: /* v_cvt_off_f32_i4 */
        a = rd_op_u32(c, src0, lit);
        if (sdwa) a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1));
        a = emit_bitcast(c, c->t_i32, a);
        a = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, a, const_u32(c, 0), const_u32(c, 4));
        fa = emit_unop(c, SpvOpConvertSToF, c->t_f32, a);
        fa = emit_binop(c, SpvOpFMul, c->t_f32, fa, const_f32_bits(c, 0x3d800000u));
        fa = apply_f32_omod_clamp(c, fa, omod, clamp);
        if (sdwa) wr_v_sdwa(c, dst_v, emit_bitcast(c, c->t_u32, fa), in->sdwa_dst_sel, in->sdwa_dst_unused);
        else wr_v_f32(c, dst_v, fa);
        break;
    case 0x0fu: /* v_cvt_f32_f64 */
        fa = emit_unop(c, SpvOpFConvert, c->t_f32, rd_op_f64(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1)));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, fa, omod, clamp));
        break;
    case 0x10u: /* v_cvt_f64_f32 */
        wr_v_f64(c, dst_v, emit_unop(c, SpvOpFConvert, ensure_f64_type(c),
                rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))));
        break;
    case 0x11u: case 0x12u: case 0x13u: case 0x14u: /* v_cvt_f32_ubyte0..3 */
        a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                emit_binop(c, SpvOpShiftRightLogical, c->t_u32, rd_op_u32(c, src0, lit), const_u32(c, (op - 0x11u) * 8u)),
                const_u32(c, 0xffu));
        wr_v_f32(c, dst_v, emit_unop(c, SpvOpConvertUToF, c->t_f32, a));
        break;
    case 0x15u: /* v_cvt_u32_f64 */
        wr_v_u32(c, dst_v, emit_unop(c, SpvOpConvertFToU, c->t_u32,
                rd_op_f64(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1))));
        break;
    case 0x16u: /* v_cvt_f64_u32 */
        wr_v_f64(c, dst_v, emit_unop(c, SpvOpConvertUToF, ensure_f64_type(c), rd_op_u32(c, src0, lit)));
        break;
    case 0x20u: /* v_fract_f32 */
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_guest_fract(c, rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1)), false), omod, clamp));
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
    case 0x2au: case 0x2bu: /* v_rcp_f32 / v_rcp_iflag_f32 */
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
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_guest_trig(c, fa, false), omod, clamp));
        break;
    case 0x36u: /* v_cos_f32 */
        fa = rd_op_f32(c, src0, lit, !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f32(c, dst_v, apply_f32_omod_clamp(c, emit_guest_trig(c, fa, true), omod, clamp));
        break;
    case 0x37u: /* v_not_b32 */
        a = rd_op_u32(c, src0, lit);
        if (sdwa) a = apply_sdwa_src(c, a, in->sdwa_src0_sel, !!(in->sdwa_sext & 1));
        r = emit_unop(c, SpvOpNot, c->t_u32, a);
        if (sdwa) wr_v_sdwa(c, dst_v, r, in->sdwa_dst_sel, in->sdwa_dst_unused); else wr_v_u32(c, dst_v, r);
        break;
    case 0x38u: /* v_bfrev_b32 */
        wr_v_u32(c, dst_v, emit_unop(c, SpvOpBitReverse, c->t_u32, rd_op_u32(c, src0, lit)));
        break;
    case 0x39u: /* v_ffbh_u32 (leading zero count: 31 - FindUMsb, or -1 if 0) */
    {
        UINT32 msb = emit_glsl1(c, GLSLstd450FindUMsb, c->t_u32, rd_op_u32(c, src0, lit));
        UINT32 ok = emit_binop(c, SpvOpINotEqual, c->t_bool, msb, const_u32(c, 0xffffffffu));
        wr_v_u32(c, dst_v, emit_triop(c, SpvOpSelect, c->t_u32, ok,
                emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 31), msb), const_u32(c, 0xffffffffu)));
        break;
    }
    case 0x3au: /* v_ffbl_b32 */
        wr_v_u32(c, dst_v, emit_glsl1(c, GLSLstd450FindILsb, c->t_u32, rd_op_u32(c, src0, lit)));
        break;
    case 0x3bu: /* v_ffbh_i32 (leading sign-bit count: 31 - FindSMsb, or -1 if 0 or -1) */
    {
        UINT32 msb = emit_bitcast(c, c->t_u32, emit_glsl1(c, GLSLstd450FindSMsb, c->t_i32,
                emit_bitcast(c, c->t_i32, rd_op_u32(c, src0, lit))));
        UINT32 ok = emit_binop(c, SpvOpINotEqual, c->t_bool, msb, const_u32(c, 0xffffffffu));
        wr_v_u32(c, dst_v, emit_triop(c, SpvOpSelect, c->t_u32, ok,
                emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 31), msb), const_u32(c, 0xffffffffu)));
        break;
    }
    case 0x42u: /* v_movreld_b32: v[dst_v + (m0 & 0xff)] = src0 */
    {
        UINT32 m0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_load(c, c->t_u32, c->m0_var), const_u32(c, 0xffu));
        write_relative_vgpr(c, dst_v, m0, rd_op_u32(c, src0, lit));
        break;
    }
    case 0x43u: /* v_movrels_b32: v[dst_v] = v[src_base + (m0 & 0xff)] */
        if (src0 >= GFX10_OP_VGPR0)
        {
            UINT32 m0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_load(c, c->t_u32, c->m0_var), const_u32(c, 0xffu));
            wr_v_u32(c, dst_v, read_relative_vgpr(c, src0 - GFX10_OP_VGPR0, m0));
        }
        else
            wr_v_u32(c, dst_v, rd_op_u32(c, src0, lit));
        break;
    case 0x44u: /* v_movrelsd_b32 */
    case 0x48u: /* v_movrelsd_2_b32: v[dst_v + (m0 & 0xff)] = v[src_base + (m0 & 0xff)] */
        if (src0 >= GFX10_OP_VGPR0)
        {
            UINT32 m0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_load(c, c->t_u32, c->m0_var), const_u32(c, 0xffu));
            write_relative_vgpr(c, dst_v, m0, read_relative_vgpr(c, src0 - GFX10_OP_VGPR0, m0));
        }
        break;
    case 0x50u: /* v_cvt_f16_u16 */
        a = rd_op_u16(c, src0, lit, !!(op_sel & 1), false);
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_unop(c, SpvOpConvertUToF, c->t_f32, a), omod, clamp), !!(op_sel & 8));
        break;
    case 0x51u: /* v_cvt_f16_i16 */
        a = rd_op_u16(c, src0, lit, !!(op_sel & 1), true);
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_unop(c, SpvOpConvertSToF, c->t_f32, emit_bitcast(c, c->t_i32, a)), omod, clamp), !!(op_sel & 8));
        break;
    case 0x52u: /* v_cvt_u16_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_u16_half(c, dst_v, emit_unop(c, SpvOpConvertFToU, c->t_u32, fa), !!(op_sel & 8));
        break;
    case 0x53u: /* v_cvt_i16_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_u16_half(c, dst_v, emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpConvertFToS, c->t_i32, fa)), !!(op_sel & 8));
        break;
    case 0x54u: /* v_rcp_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_binop(c, SpvOpFDiv, c->t_f32, const_f32_bits(c, 0x3f800000u), fa), omod, clamp), !!(op_sel & 8));
        break;
    case 0x55u: /* v_sqrt_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Sqrt, c->t_f32, fa), omod, clamp), !!(op_sel & 8));
        break;
    case 0x56u: /* v_rsq_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450InverseSqrt, c->t_f32, fa), omod, clamp), !!(op_sel & 8));
        break;
    case 0x57u: /* v_log_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Log2, c->t_f32, fa), omod, clamp), !!(op_sel & 8));
        break;
    case 0x58u: /* v_exp_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Exp2, c->t_f32, fa), omod, clamp), !!(op_sel & 8));
        break;
    case 0x5bu: /* v_floor_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Floor, c->t_f32, fa), omod, clamp), !!(op_sel & 8));
        break;
    case 0x5cu: /* v_ceil_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Ceil, c->t_f32, fa), omod, clamp), !!(op_sel & 8));
        break;
    case 0x5du: /* v_trunc_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450Trunc, c->t_f32, fa), omod, clamp), !!(op_sel & 8));
        break;
    case 0x5eu: /* v_rndne_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, fa), omod, clamp), !!(op_sel & 8));
        break;
    case 0x5fu: /* v_fract_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_guest_fract(c, fa, true), omod, clamp), !!(op_sel & 8));
        break;
    case 0x60u: /* v_sin_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_guest_trig(c, fa, false), omod, clamp), !!(op_sel & 8));
        break;
    case 0x61u: /* v_cos_f16 */
        fa = rd_op_f16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1));
        wr_v_f16_half(c, dst_v, apply_f32_omod_clamp(c, emit_guest_trig(c, fa, true), omod, clamp), !!(op_sel & 8));
        break;
    case 0x63u: case 0x64u: /* v_cvt_norm_i16_f16 / v_cvt_norm_u16_f16 */
        r = emit_guest_norm16(c, src0, lit, !!(op_sel & 1), !!(abs_m & 1), !!(neg_m & 1), op == 0x63u);
        wr_v_u16_half(c, dst_v, r, !!(op_sel & 8));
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
        note_unhandled_op(c, GFX10_ENC_VOP1, op);
        break;
    }
}

static UINT32 ensure_code_data_var(struct spv_ctx *c)
{
    UINT32 start, len, k, t_arr, t_ptr, init_id;
    UINT32 *elem_ids;
    if (c->code_data_var) return c->code_data_var;
    if (!c->prog || !c->prog->code || !c->prog->code_dwords) return 0;

    start = (c->prog->code_dwords > 4096u && c->code_end_dw < c->prog->code_dwords) ? c->code_end_dw : 0u;
    len = c->prog->code_dwords - start;
    if (!len) { start = 0; len = c->prog->code_dwords; }
    if (len > 16384u) len = 16384u;

    elem_ids = HeapAlloc(GetProcessHeap(), 0, len * sizeof(UINT32));
    if (!elem_ids) return 0;
    for (k = 0; k < len; ++k)
        elem_ids[k] = const_u32(c, c->prog->code[start + k]);

    {
        UINT32 c_len = const_u32(c, len);
        t_arr = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeArray, 4);
        spv_put(&c->sec_types, t_arr);
        spv_put(&c->sec_types, c->t_u32);
        spv_put(&c->sec_types, c_len);
    }

    init_id = alloc_id(c);
    spv_op(&c->sec_types, SpvOpConstantComposite, 3u + len);
    spv_put(&c->sec_types, t_arr);
    spv_put(&c->sec_types, init_id);
    for (k = 0; k < len; ++k)
        spv_put(&c->sec_types, elem_ids[k]);
    HeapFree(GetProcessHeap(), 0, elem_ids);

    t_ptr = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, t_ptr);
    spv_put(&c->sec_types, SpvStorageClassPrivate);
    spv_put(&c->sec_types, t_arr);

    c->t_ptr_priv_u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->t_ptr_priv_u32);
    spv_put(&c->sec_types, SpvStorageClassPrivate);
    spv_put(&c->sec_types, c->t_u32);

    c->code_data_var = alloc_id(c);
    spv_op(&c->sec_types, SpvOpVariable, 5);
    spv_put(&c->sec_types, t_ptr);
    spv_put(&c->sec_types, c->code_data_var);
    spv_put(&c->sec_types, SpvStorageClassPrivate);
    spv_put(&c->sec_types, init_id);

    c->code_data_start_dw = start;
    c->code_data_len_dw = len;
    return c->code_data_var;
}

static UINT32 emit_code_pool_load_u32(struct spv_ctx *c, UINT32 cvar, UINT32 byte_off_id)
{
    UINT32 dw, ptr;
    if (!cvar) return const_u32(c, 0);
    dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_off_id, const_u32(c, 2));
    if (c->code_data_start_dw)
        dw = emit_binop(c, SpvOpISub, c->t_u32, dw, const_u32(c, c->code_data_start_dw));
    dw = emit_glsl2(c, GLSLstd450UMin, c->t_u32, dw,
            const_u32(c, c->code_data_len_dw ? (c->code_data_len_dw - 1u) : 0u));
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_priv_u32);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, cvar);
    spv_put(&c->sec_body, dw);
    return emit_load(c, c->t_u32, ptr);
}

static UINT32 lds_load_word(struct spv_ctx *c, UINT32 index)
{
    UINT32 ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_wg_u32);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, c->lds_var);
    spv_put(&c->sec_body, index);
    return emit_load(c, c->t_u32, ptr);
}

static UINT32 lds_read_dw(struct spv_ctx *c, UINT32 byte_addr)
{
    UINT32 dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_addr, const_u32(c, 2));
    UINT32 safe_dw = emit_glsl2(c, GLSLstd450UMin, c->t_u32, dw, const_u32(c, c->lds_dwords ? (c->lds_dwords - 1u) : 0u));

    return lds_load_word(c, safe_dw);
}

static void lds_read_aligned_pair(struct spv_ctx *c, UINT32 byte_addr, UINT32 exec, UINT32 *lo, UINT32 *hi)
{
    UINT32 dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_addr, const_u32(c, 2));
    UINT32 first = emit_glsl2(c, GLSLstd450UMin, c->t_u32, dw, const_u32(c, c->lds_dwords - 1u));
    UINT32 second = emit_binop(c, SpvOpBitwiseOr, c->t_u32, first, const_u32(c, 1));

    /* A clamped pair starts at an even index or clamps to the odd last word.
     * Without an alignment fact for inactive lanes, read the first word twice. */
    if (exec) second = emit_triop(c, SpvOpSelect, c->t_u32, exec, second, first);
    *lo = lds_load_word(c, first);
    *hi = lds_load_word(c, second);
}

static void lds_write_dw(struct spv_ctx *c, UINT32 byte_addr, UINT32 val)
{
    UINT32 dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_addr, const_u32(c, 2));
    UINT32 in_b = emit_binop(c, SpvOpULessThan, c->t_bool, dw, const_u32(c, c->lds_dwords));
    UINT32 do_w = emit_binop(c, SpvOpLogicalAnd, c->t_bool, load_exec_bool(c), in_b);
    UINT32 lbl_w = alloc_id(c), lbl_e = alloc_id(c), ptr;
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, lbl_e); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, do_w); spv_put(&c->sec_body, lbl_w); spv_put(&c->sec_body, lbl_e);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_w);
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_wg_u32);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, c->lds_var);
    spv_put(&c->sec_body, dw);
    emit_store(c, ptr, val);
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_e);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_e);
}

/* An aligned pair cannot straddle the end of an even-sized LDS allocation,
 * including when the byte address was formed with wrapping addition. */
static void lds_write_aligned_pair(struct spv_ctx *c, UINT32 byte_addr, UINT32 lo, UINT32 hi, UINT32 exec)
{
    UINT32 dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_addr, const_u32(c, 2));
    UINT32 bound = emit_binop(c, SpvOpULessThan, c->t_bool, dw, const_u32(c, c->lds_dwords));
    UINT32 enabled = emit_binop(c, SpvOpLogicalAnd, c->t_bool, exec, bound);
    UINT32 write = alloc_id(c), end = alloc_id(c), i;

    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, end); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, enabled); spv_put(&c->sec_body, write); spv_put(&c->sec_body, end);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, write);
    for (i = 0; i < 2; ++i)
    {
        UINT32 index = i ? emit_binop(c, SpvOpIAdd, c->t_u32, dw, const_u32(c, 1)) : dw;
        UINT32 ptr = alloc_id(c);

        spv_op(&c->sec_body, SpvOpAccessChain, 5);
        spv_put(&c->sec_body, c->t_ptr_wg_u32); spv_put(&c->sec_body, ptr);
        spv_put(&c->sec_body, c->lds_var); spv_put(&c->sec_body, index);
        emit_store(c, ptr, i ? hi : lo);
    }
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, end);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, end);
}

static void lds_atomic_dw(struct spv_ctx *c, UINT32 spv_op_code, UINT32 byte_addr, UINT32 val,
        bool is_cmp, UINT32 cmp_val, bool has_rtn, UINT32 dst_v)
{
    UINT32 dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_addr, const_u32(c, 2));
    UINT32 in_b = emit_binop(c, SpvOpULessThan, c->t_bool, dw, const_u32(c, c->lds_dwords));
    UINT32 do_w = emit_binop(c, SpvOpLogicalAnd, c->t_bool, load_exec_bool(c), in_b);
    UINT32 res_var = has_rtn ? alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0)) : 0;
    UINT32 lbl_w = alloc_id(c), lbl_e = alloc_id(c), ptr, r;
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, lbl_e); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, do_w); spv_put(&c->sec_body, lbl_w); spv_put(&c->sec_body, lbl_e);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_w);
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_wg_u32);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, c->lds_var);
    spv_put(&c->sec_body, dw);
    r = alloc_id(c);
    if (is_cmp)
    {
        spv_op(&c->sec_body, SpvOpAtomicCompareExchange, 9);
        spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, r);
        spv_put(&c->sec_body, ptr);
        spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
        spv_put(&c->sec_body, const_u32(c, 0));
        spv_put(&c->sec_body, const_u32(c, 0));
        spv_put(&c->sec_body, val);
        spv_put(&c->sec_body, cmp_val);
    }
    else
    {
        spv_op(&c->sec_body, spv_op_code, 7);
        spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, r);
        spv_put(&c->sec_body, ptr);
        spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
        spv_put(&c->sec_body, const_u32(c, 0));
        spv_put(&c->sec_body, val);
    }
    if (has_rtn) emit_store(c, res_var, r);
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_e);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_e);
    if (has_rtn) wr_v_u32(c, dst_v, emit_load(c, c->t_u32, res_var));
}

static bool eval_imm_u32(UINT16 op, UINT32 lit, UINT32 *out)
{
    if (op >= 128u && op <= 192u) { *out = (UINT32)(op - 128u); return true; }
    if (op >= 193u && op <= 208u) { *out = (UINT32)(-(INT32)(op - 192u)); return true; }
    if (op == GFX10_OP_LITERAL) { *out = lit; return true; }
    return false;
}

static void copy_sgpr_prov(struct spv_ctx *c, UINT32 dst, UINT32 src)
{
    if (dst >= MAX_SGPRS || src >= MAX_SGPRS) return;
    c->prov[dst] = c->prov[src];
    if (c->prov[src].dyn_idx_var && dst != src)
        c->prov[dst].dyn_idx_var = copy_desc_idx_var(c, dst, src);
}

static bool is_addr_base_prov(enum prov_kind k)
{
    return k == PROV_DESC_TABLE || k == PROV_RES_HEAP_BASE || k == PROV_SMP_HEAP_BASE
            || k == PROV_ROOT_CBV || k == PROV_ROOT_SRV || k == PROV_ROOT_UAV
            || k == PROV_SPILL_TABLE || k == PROV_CODE_PC;
}

static void propagate_addr_prov(struct spv_ctx *c, UINT16 dst, UINT16 src0, UINT16 src1, UINT32 lit)
{
    UINT32 imm = 0;
    if (dst >= MAX_SGPRS) return;
    if (src1 < MAX_SGPRS && c->prov[src1].kind == PROV_CODE_PC)
    {
        c->prov[dst] = c->prov[src1];
        c->prov[dst].has_addr_offset = true;
        if (eval_imm_u32(src0, lit, &imm))
            c->prov[dst].static_byte_off += (INT32)imm;
    }
    else if (src0 < MAX_SGPRS && is_addr_base_prov(c->prov[src0].kind))
    {
        c->prov[dst] = c->prov[src0];
        c->prov[dst].has_addr_offset = true;
        if (eval_imm_u32(src1, lit, &imm))
            c->prov[dst].static_byte_off += (INT32)imm;
    }
    else if (src1 < MAX_SGPRS && is_addr_base_prov(c->prov[src1].kind))
    {
        c->prov[dst] = c->prov[src1];
        c->prov[dst].has_addr_offset = true;
        if (eval_imm_u32(src0, lit, &imm))
            c->prov[dst].static_byte_off += (INT32)imm;
    }
}

static void seed_root_param_sgpr(struct spv_ctx *c, const struct xs_fssm_root_layout *rl,
        UINT32 dst_sgpr, UINT32 dword_off, bool single_dword)
{
    const struct xs_fssm_program *p = c->prog;
    const struct xs_root_sig *rs = c->rs;
    UINT32 slot = rl->root_slot;
    const struct xs_root_param *rp = (rs && slot < rs->num_params) ? &rs->params[slot] : NULL;

    if (dst_sgpr >= MAX_SGPRS) return;
    if (rl->root_type == XS_ROOT_CONSTANTS)
    {
        UINT32 base_w = rp ? (rp->pc_offset / 4u) : 0u;
        if (single_dword)
        {
            wr_s_u32(c, dst_sgpr, load_pc_u32(c, base_w + dword_off));
            memset(&c->prov[dst_sgpr], 0, sizeof(c->prov[dst_sgpr]));
        }
        else
        {
            UINT32 k, n = rl->num_sgprs ? rl->num_sgprs : (rp ? rp->num_dwords : 1u);
            for (k = 0; k < n && (dst_sgpr + k) < MAX_SGPRS; ++k)
                wr_s_u32(c, dst_sgpr + k, load_pc_u32(c, base_w + k));
        }
    }
    else if (dword_off == 0)
    {
        if (rl->root_type == XS_ROOT_DESCRIPTOR)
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
                    if (p->used_res[j].root_type == XS_ROOT_DESCRIPTOR && p->used_res[j].root_slot == slot)
                    {
                        if (p->used_res[j].res_type == XS_RES_UAV) pk = PROV_ROOT_UAV;
                        else if (p->used_res[j].res_type == XS_RES_CBV) pk = PROV_ROOT_CBV;
                        break;
                    }
                }
            }
            memset(&c->prov[dst_sgpr], 0, sizeof(c->prov[dst_sgpr]));
            c->prov[dst_sgpr].kind = pk;
            c->prov[dst_sgpr].set = c->root_desc_set;
            c->prov[dst_sgpr].binding = bind;
            c->prov[dst_sgpr].stride_bytes = 4u;
            c->s_rsrc1_bits[dst_sgpr] = 0;
            if (dst_sgpr + 1 < MAX_SGPRS) c->s_rsrc1_bits[dst_sgpr + 1] = 0;
            if (single_dword) wr_s_u32(c, dst_sgpr, const_u32(c, 0));
        }
        else if (rl->root_type == XS_ROOT_TABLE)
        {
            memset(&c->prov[dst_sgpr], 0, sizeof(c->prov[dst_sgpr]));
            c->prov[dst_sgpr].kind = PROV_DESC_TABLE;
            c->prov[dst_sgpr].root_slot = slot;
            c->prov[dst_sgpr].pc_table_idx = rp ? rp->table_idx : 0u;
            c->prov[dst_sgpr].static_offset_descs = 0u;
            if (single_dword) wr_s_u32(c, dst_sgpr, const_u32(c, 0));
        }
        else if (rl->root_type == XS_ROOT_IMMEDIATE_SAMPLER)
        {
            if (rl->num_sgprs > 0)
            {
                memset(&c->prov[dst_sgpr], 0, sizeof(c->prov[dst_sgpr]));
                c->prov[dst_sgpr].kind = PROV_STATIC_SAMPLER;
                c->prov[dst_sgpr].set = c->static_samp_set;
                c->prov[dst_sgpr].binding = slot;
            }
        }
        else if (rl->root_type == XS_ROOT_RESOURCE_HEAP)
        {
            memset(&c->prov[dst_sgpr], 0, sizeof(c->prov[dst_sgpr]));
            c->prov[dst_sgpr].kind = PROV_RES_HEAP_BASE;
            if (single_dword) wr_s_u32(c, dst_sgpr, const_u32(c, 0));
        }
        else if (rl->root_type == XS_ROOT_SAMPLER_HEAP)
        {
            memset(&c->prov[dst_sgpr], 0, sizeof(c->prov[dst_sgpr]));
            c->prov[dst_sgpr].kind = PROV_SMP_HEAP_BASE;
            if (single_dword) wr_s_u32(c, dst_sgpr, const_u32(c, 0));
        }
    }
}

static UINT32 load_subgroup_lane_id(struct spv_ctx *c)
{
    UINT32 v;
    if (c->bb_cache_active && c->bb_lane_id)
        return c->bb_lane_id;
    c->used_subgroup_ops = true;
    if (!c->var_subgroup_lane_id)
    {
        c->var_subgroup_lane_id = add_global_var(c, c->t_ptr_in_u32, SpvStorageClassInput);
        add_decor1(c, c->var_subgroup_lane_id, SpvDecorationBuiltIn, SpvBuiltInSubgroupLocalInvocationId);
        if (c->prog && c->prog->stage == XS_STAGE_PS)
            add_decor(c, c->var_subgroup_lane_id, SpvDecorationFlat);
    }
    v = emit_load(c, c->t_u32, c->var_subgroup_lane_id);
    if (c->bb_cache_active) c->bb_lane_id = v;
    return v;
}

static void set_scc_any_bool(struct spv_ctx *c, UINT32 pred_b)
{
    UINT32 any_b;
    if (!cur_scc_live(c)) return;
    c->used_subgroup_ops = true;
    any_b = alloc_id(c);
    spv_op(&c->sec_body, SpvOpGroupNonUniformAny, 5);
    spv_put(&c->sec_body, c->t_bool);
    spv_put(&c->sec_body, any_b);
    spv_put(&c->sec_body, const_u32(c, SpvScopeSubgroup));
    spv_put(&c->sec_body, pred_b);
    emit_store(c, c->scc_var, any_b);
}

static void set_scc_all_bool(struct spv_ctx *c, UINT32 pred_b)
{
    UINT32 all_b;
    if (!cur_scc_live(c)) return;
    c->used_subgroup_ops = true;
    all_b = alloc_id(c);
    spv_op(&c->sec_body, SpvOpGroupNonUniformAll, 5);
    spv_put(&c->sec_body, c->t_bool);
    spv_put(&c->sec_body, all_b);
    spv_put(&c->sec_body, const_u32(c, SpvScopeSubgroup));
    spv_put(&c->sec_body, pred_b);
    emit_store(c, c->scc_var, all_b);
}

static void set_scc_any_nz(struct spv_ctx *c, UINT32 val_u32)
{
    if (!cur_scc_live(c)) return;
    set_scc_any_bool(c, emit_binop(c, SpvOpINotEqual, c->t_bool, val_u32, const_u32(c, 0)));
}

static UINT32 emit_interp_packed_f16(struct spv_ctx *c, UINT32 var, UINT32 chan, bool high)
{
    UINT32 bary = emit_load(c, c->t_v3f32, c->var_barycentric);
    UINT32 vertex, result = 0;

    /* Each vertex carries two half-floats in the bits of a single interface component. */
    for (vertex = 0; vertex < 3; ++vertex)
    {
        UINT32 vertex_index = const_u32(c, vertex);
        UINT32 component = const_u32(c, chan);
        UINT32 ptr = alloc_id(c);
        UINT32 bits, halves, value, weight;

        spv_op(&c->sec_body, SpvOpAccessChain, 6);
        spv_put(&c->sec_body, c->t_ptr_in_f32);
        spv_put(&c->sec_body, ptr);
        spv_put(&c->sec_body, var);
        spv_put(&c->sec_body, vertex_index);
        spv_put(&c->sec_body, component);
        bits = emit_bitcast(c, c->t_u32, emit_load(c, c->t_f32, ptr));
        halves = emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, bits);
        value = emit_extract(c, c->t_f32, halves, high);
        weight = emit_extract(c, c->t_f32, bary, vertex);
        result = vertex ? emit_glsl3(c, GLSLstd450Fma, c->t_f32, value, weight, result)
                : emit_binop(c, SpvOpFMul, c->t_f32, value, weight);
    }

    return result;
}

static void set_scc_signed_overflow(struct spv_ctx *c, UINT32 a, UINT32 b, UINT32 result, bool subtract)
{
    UINT32 input_signs, changed_sign, overflow;
    if (!cur_scc_live(c)) return;
    input_signs = emit_binop(c, SpvOpBitwiseXor, c->t_u32, a, b);
    changed_sign = emit_binop(c, SpvOpBitwiseXor, c->t_u32, a, result);

    /* Addition overflows with equal input signs, subtraction with opposite signs. */
    if (!subtract) input_signs = emit_unop(c, SpvOpNot, c->t_u32, input_signs);
    overflow = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, input_signs, changed_sign);
    emit_store(c, c->scc_var, emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, overflow, const_u32(c, 0x80000000u)));
}

static void set_exec_and_scc(struct spv_ctx *c, UINT32 new_ex)
{
    set_exec_bool_var(c, new_ex);
    set_scc_any_bool(c, new_ex);
}

static UINT8 mimg_vgpr(const struct xs_gfx10_inst *in, UINT32 idx)
{
    if (in->mimg_nsa_count > 0 && idx < in->mimg_nsa_count)
        return in->mimg_vaddrs[idx];
    return (UINT8)(in->vaddr + idx);
}

static UINT32 mimg_rd_u32(struct spv_ctx *c, const struct xs_gfx10_inst *in, UINT32 *slot)
{
    UINT32 v = rd_v_u32(c, mimg_vgpr(in, *slot));
    (*slot)++;
    return v;
}

static UINT32 mimg_rd_f32(struct spv_ctx *c, const struct xs_gfx10_inst *in, UINT32 *slot)
{
    return emit_bitcast(c, c->t_f32, mimg_rd_u32(c, in, slot));
}

static UINT32 mimg_rd_f16(struct spv_ctx *c, const struct xs_gfx10_inst *in, UINT32 *slot, UINT32 *half)
{
    UINT32 raw = rd_v_u32(c, mimg_vgpr(in, *slot));
    UINT32 v2 = emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, raw);
    UINT32 res = emit_extract(c, c->t_f32, v2, *half);
    if (*half) { *half = 0; (*slot)++; } else { *half = 1; }
    return res;
}

static UINT32 mimg_rd_u16(struct spv_ctx *c, const struct xs_gfx10_inst *in, UINT32 *slot, UINT32 *half)
{
    UINT32 raw = rd_v_u32(c, mimg_vgpr(in, *slot));
    UINT32 res = *half ? emit_binop(c, SpvOpShiftRightLogical, c->t_u32, raw, const_u32(c, 16))
                       : emit_binop(c, SpvOpBitwiseAnd, c->t_u32, raw, const_u32(c, 0xffffu));
    if (*half) { *half = 0; (*slot)++; } else { *half = 1; }
    return res;
}

/* Cube instructions supply two face coordinates biased by 1.5 and a face id.
 * Vulkan samples a direction. Its explicit gradients are changes of that same
 * direction, with zero component along the selected face normal. */
static void mimg_cube_direction(struct spv_ctx *c, UINT32 values[3], UINT32 face,
        bool gradient)
{
    UINT32 two = const_f32_val(c, 2.0f);
    UINT32 u = emit_binop(c, SpvOpFMul, c->t_f32, values[0], two);
    UINT32 v = emit_binop(c, SpvOpFMul, c->t_f32, values[1], two);
    UINT32 xface = emit_binop(c, SpvOpULessThan, c->t_bool, face, const_u32(c, 2));
    UINT32 yface = emit_binop(c, SpvOpULessThan, c->t_bool, face, const_u32(c, 4));
    UINT32 neg = emit_binop(c, SpvOpINotEqual, c->t_bool, const_u32(c, 0),
            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, face, const_u32(c, 1)));
    UINT32 normal, signed_u, signed_v, minus_v;

    if (!gradient)
    {
        u = emit_binop(c, SpvOpFSub, c->t_f32, u, const_f32_val(c, 3.0f));
        v = emit_binop(c, SpvOpFSub, c->t_f32, v, const_f32_val(c, 3.0f));
    }
    normal = gradient ? const_f32_bits(c, 0) : emit_triop(c, SpvOpSelect, c->t_f32, neg,
            const_f32_val(c, -1.0f), const_f32_val(c, 1.0f));
    minus_v = emit_unop(c, SpvOpFNegate, c->t_f32, v);
    signed_v = emit_triop(c, SpvOpSelect, c->t_f32, neg, minus_v, v);
    signed_u = emit_triop(c, SpvOpSelect, c->t_f32, neg, emit_unop(c, SpvOpFNegate, c->t_f32, u), u);
    values[0] = emit_triop(c, SpvOpSelect, c->t_f32, xface, normal,
            emit_triop(c, SpvOpSelect, c->t_f32, yface, u, signed_u));
    values[1] = emit_triop(c, SpvOpSelect, c->t_f32, xface, minus_v,
            emit_triop(c, SpvOpSelect, c->t_f32, yface, normal, minus_v));
    values[2] = emit_triop(c, SpvOpSelect, c->t_f32, xface, emit_unop(c, SpvOpFNegate, c->t_f32, signed_u),
            emit_triop(c, SpvOpSelect, c->t_f32, yface, signed_v, normal));
}

static UINT32 mimg_pack_f32(struct spv_ctx *c, const UINT32 *vals, UINT32 n)
{
    UINT32 id;
    if (n == 1) return vals[0];
    id = alloc_id(c);
    spv_op(&c->sec_body, SpvOpCompositeConstruct, 3u + n);
    spv_put(&c->sec_body, (n == 2) ? c->t_v2f32 : (n == 3) ? c->t_v3f32 : c->t_v4f32);
    spv_put(&c->sec_body, id);
    { UINT32 i; for (i = 0; i < n; ++i) spv_put(&c->sec_body, vals[i]); }
    return id;
}

static UINT32 mimg_pack_u32(struct spv_ctx *c, const UINT32 *vals, UINT32 n)
{
    UINT32 id;
    if (n == 1) return vals[0];
    id = alloc_id(c);
    spv_op(&c->sec_body, SpvOpCompositeConstruct, 3u + n);
    spv_put(&c->sec_body, (n == 2) ? c->t_v2u32 : (n == 3) ? c->t_v3u32 : c->t_v4u32);
    spv_put(&c->sec_body, id);
    { UINT32 i; for (i = 0; i < n; ++i) spv_put(&c->sec_body, vals[i]); }
    return id;
}

static void emit_image_atomic_umax64(struct spv_ctx *c, const struct xs_gfx10_inst *in,
        UINT32 heap_idx, UINT32 coord_vec)
{
    UINT32 meta = emit_heap_metadata(c, heap_idx);
    UINT32 alias = emit_typed_buffer_slot(c, heap_idx, meta);
    UINT32 has_alias = emit_binop(c, SpvOpINotEqual, c->t_bool, alias, heap_idx);
    UINT32 typed = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, meta, const_u32(c, 1u << 30));
    UINT32 active = emit_binop(c, SpvOpLogicalAnd, c->t_bool, load_exec_bool(c),
            emit_binop(c, SpvOpLogicalAnd, c->t_bool, typed, has_alias));
    UINT32 body = alloc_id(c), end = alloc_id(c), array, view, texel, value, old, words[2];
    UINT32 returned[2] = {0};
    unsigned int i;

    if (!c->t_u64)
    {
        c->t_u64 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeInt, 4);
        spv_put(&c->sec_types, c->t_u64);
        spv_put(&c->sec_types, 64);
        spv_put(&c->sec_types, 0);

        c->t_img_2d_uav_u64 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeImage, 9);
        spv_put(&c->sec_types, c->t_img_2d_uav_u64);
        spv_put(&c->sec_types, c->t_u64);
        spv_put(&c->sec_types, SpvDim2D);
        spv_put(&c->sec_types, 0);
        spv_put(&c->sec_types, 0);
        spv_put(&c->sec_types, 0);
        spv_put(&c->sec_types, 2);
        spv_put(&c->sec_types, SpvImageFormatR64ui);

        c->t_ptr_uc_img_2d_uav_u64 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, c->t_ptr_uc_img_2d_uav_u64);
        spv_put(&c->sec_types, SpvStorageClassUniformConstant);
        spv_put(&c->sec_types, c->t_img_2d_uav_u64);

        c->t_ptr_img_u64 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, c->t_ptr_img_u64);
        spv_put(&c->sec_types, SpvStorageClassImage);
        spv_put(&c->sec_types, c->t_u64);
    }

    if (in->glc)
        for (i = 0; i < ARRAY_SIZE(returned); ++i)
        {
            returned[i] = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
            emit_store(c, returned[i], const_u32(c, 0));
        }

    words[0] = rd_v_u32(c, in->vdata);
    words[1] = rd_v_u32(c, in->vdata + 1);
    value = emit_bitcast(c, c->t_u64, mimg_pack_u32(c, words, 2));

    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, end);
    spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, active);
    spv_put(&c->sec_body, body);
    spv_put(&c->sec_body, end);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, body);

    array = ensure_heap_array(c, &c->var_heap_tex2d_uav_u64, c->t_img_2d_uav_u64, c->mutable_heap_set);
    view = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_uc_img_2d_uav_u64);
    spv_put(&c->sec_body, view);
    spv_put(&c->sec_body, array);
    spv_put(&c->sec_body, alias);

    texel = alloc_id(c);
    spv_op(&c->sec_body, SpvOpImageTexelPointer, 6);
    spv_put(&c->sec_body, c->t_ptr_img_u64);
    spv_put(&c->sec_body, texel);
    spv_put(&c->sec_body, view);
    spv_put(&c->sec_body, coord_vec);
    spv_put(&c->sec_body, const_u32(c, 0));
    add_decor(c, view, SpvDecorationNonUniform);
    add_decor(c, texel, SpvDecorationNonUniform);

    old = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAtomicUMax, 7);
    spv_put(&c->sec_body, c->t_u64);
    spv_put(&c->sec_body, old);
    spv_put(&c->sec_body, texel);
    spv_put(&c->sec_body, const_u32(c, SpvScopeDevice));
    spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsAcquireReleaseMask | SpvMemorySemanticsImageMemoryMask));
    spv_put(&c->sec_body, value);

    if (in->glc)
    {
        UINT32 pair = emit_bitcast(c, c->t_v2u32, old);
        for (i = 0; i < ARRAY_SIZE(returned); ++i)
            emit_store(c, returned[i], emit_extract(c, c->t_u32, pair, i));
    }
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, end);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, end);
    if (in->glc)
        for (i = 0; i < ARRAY_SIZE(returned); ++i)
            wr_v_u32(c, in->vdata + i, emit_load(c, c->t_u32, returned[i]));
}

/* GFX10's explicit-level gather reads the four texels around the sample at
 * the chosen mip. Vulkan's regular gather cannot take a Lod operand. Use
 * fetches for the literal zero-border sampler used by the depth pyramid. */
static UINT32 mimg_gather_lod_2d(struct spv_ctx *c, UINT32 img, UINT32 vector_type, UINT32 scalar_type,
        const UINT32 coords[2], UINT32 component, UINT32 lod, UINT32 offset, bool unnormalized)
{
    static const unsigned int tap_offsets[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    UINT32 levels = alloc_id(c), size = alloc_id(c), texel_coords[2][2], border[2][2], values[4];
    UINT32 result = alloc_id(c), zero = const_i32(c, 0), one = const_i32(c, 1);
    unsigned int tap, axis, neighbor;

    c->used_image_query = true;
    spv_op(&c->sec_body, SpvOpImageQueryLevels, 4);
    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, levels); spv_put(&c->sec_body, img);
    levels = emit_glsl2(c, GLSLstd450UMax, c->t_u32, levels, const_u32(c, 1));
    levels = emit_binop(c, SpvOpISub, c->t_u32, levels, const_u32(c, 1));
    lod = emit_glsl3(c, GLSLstd450NClamp, c->t_f32, lod, const_f32_bits(c, 0), const_f32_val(c, 12.0f));
    lod = emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, lod);
    lod = emit_unop(c, SpvOpConvertFToU, c->t_u32, lod);
    lod = emit_glsl2(c, GLSLstd450UMin, c->t_u32, lod, levels);

    spv_op(&c->sec_body, SpvOpImageQuerySizeLod, 5);
    spv_put(&c->sec_body, c->t_v2u32); spv_put(&c->sec_body, size);
    spv_put(&c->sec_body, img); spv_put(&c->sec_body, lod);
    for (axis = 0; axis < 2; ++axis)
    {
        UINT32 extent = emit_bitcast(c, c->t_i32, emit_extract(c, c->t_u32, size, axis));
        UINT32 extent_f = emit_unop(c, SpvOpConvertSToF, c->t_f32, extent);
        UINT32 last = emit_glsl2(c, GLSLstd450SMax, c->t_i32, zero,
                emit_binop(c, SpvOpISub, c->t_i32, extent, one));
        UINT32 position = coords[axis];
        UINT32 base;

        if (!unnormalized) position = emit_binop(c, SpvOpFMul, c->t_f32, position, extent_f);
        position = emit_binop(c, SpvOpFSub, c->t_f32, position, const_f32_val(c, 0.5f));
        /* Bound the float before converting it. Large out-of-range values
         * still select the border after the signed six-bit offset. */
        position = emit_glsl3(c, GLSLstd450NClamp, c->t_f32, position, const_f32_val(c, -64.0f),
                emit_binop(c, SpvOpFAdd, c->t_f32, extent_f, const_f32_val(c, 64.0f)));
        position = emit_glsl1(c, GLSLstd450Floor, c->t_f32, position);
        base = emit_unop(c, SpvOpConvertFToS, c->t_i32, position);
        if (offset)
        {
            UINT32 delta = emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, emit_bitcast(c, c->t_i32, offset),
                    const_u32(c, axis * 8), const_u32(c, 6));
            base = emit_binop(c, SpvOpIAdd, c->t_i32, base, delta);
        }
        for (neighbor = 0; neighbor < 2; ++neighbor)
        {
            UINT32 point = neighbor ? emit_binop(c, SpvOpIAdd, c->t_i32, base, one) : base;
            UINT32 clamped = emit_glsl3(c, GLSLstd450SClamp, c->t_i32, point, zero, last);

            border[axis][neighbor] = emit_binop(c, SpvOpINotEqual, c->t_bool, point, clamped);
            texel_coords[axis][neighbor] = emit_bitcast(c, c->t_u32, clamped);
        }
    }

    for (tap = 0; tap < ARRAY_SIZE(tap_offsets); ++tap)
    {
        unsigned int x = tap_offsets[tap][0], y = tap_offsets[tap][1];
        UINT32 position[] = {texel_coords[0][x], texel_coords[1][y]};
        UINT32 is_border = emit_binop(c, SpvOpLogicalOr, c->t_bool, border[0][x], border[1][y]);
        UINT32 texel = emit_img_op_read(c, false, false, vector_type, img, mimg_pack_u32(c, position, 2), lod);

        values[tap] = emit_triop(c, SpvOpSelect, scalar_type, is_border,
                emit_bitcast(c, scalar_type, const_u32(c, 0)), emit_extract(c, scalar_type, texel, component));
    }

    spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
    spv_put(&c->sec_body, vector_type); spv_put(&c->sec_body, result);
    for (tap = 0; tap < ARRAY_SIZE(values); ++tap) spv_put(&c->sec_body, values[tap]);
    return result;
}

static UINT32 mimg_gather(struct spv_ctx *c, UINT32 img, UINT32 smp, UINT32 sampled_type,
        UINT32 vector_type, UINT32 coord_vec, UINT32 component, bool non_uniform)
{
    UINT32 sampled = emit_binop(c, SpvOpSampledImage, sampled_type, img, smp);
    UINT32 result = alloc_id(c);

    if (non_uniform) add_decor(c, sampled, SpvDecorationNonUniform);
    spv_op(&c->sec_body, SpvOpImageGather, 6);
    spv_put(&c->sec_body, vector_type); spv_put(&c->sec_body, result);
    spv_put(&c->sec_body, sampled); spv_put(&c->sec_body, coord_vec); spv_put(&c->sec_body, const_u32(c, component));
    return result;
}

static void mimg_write_f32_results(struct spv_ctx *c, const struct xs_gfx10_inst *in,
        const UINT32 *vals, UINT32 ncomp)
{
    UINT32 j;
    if (!in->d16)
    {
        for (j = 0; j < ncomp; ++j)
            wr_v_f32(c, in->vdata + j, vals[j]);
    }
    else
    {
        for (j = 0; j < ncomp; j += 2)
        {
            UINT32 lo = vals[j];
            UINT32 hi = (j + 1 < ncomp) ? vals[j + 1] : const_f32_bits(c, 0);
            wr_v_u32(c, in->vdata + (j / 2), pack_f16x2(c, lo, hi));
        }
    }
}

/* Write raw 32-bit u32 results (from typed image_load / image_gather4) into VGPRs without
 * touching float registers on !d16, and dispatching FP16 vs u16/i16 packing on d16 via slot_meta. */
static void mimg_write_u32_results(struct spv_ctx *c, const struct xs_gfx10_inst *in,
        const UINT32 *vals, UINT32 ncomp, UINT32 slot_meta)
{
    UINT32 j;
    if (!in->d16)
    {
        for (j = 0; j < ncomp; ++j)
            wr_v_u32(c, in->vdata + j, vals[j]);
    }
    else
    {
        UINT32 is_int = slot_meta
                ? emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool,
                        emit_binop(c, SpvOpShiftRightLogical, c->t_u32, slot_meta, const_u32(c, 30)),
                        const_u32(c, XS_TCLASS_UINT))
                : c->c_false;
        for (j = 0; j < ncomp; j += 2)
        {
            UINT32 lo = vals[j];
            UINT32 hi = (j + 1 < ncomp) ? vals[j + 1] : const_u32(c, 0);
            UINT32 pk_f = pack_f16x2(c, emit_bitcast(c, c->t_f32, lo), emit_bitcast(c, c->t_f32, hi));
            if (is_int == c->c_false)
            {
                wr_v_u32(c, in->vdata + (j / 2), pk_f);
            }
            else
            {
                UINT32 pk_i = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lo, const_u32(c, 0xffffu));
                if (j + 1 < ncomp)
                    pk_i = emit_binop(c, SpvOpBitwiseOr, c->t_u32, pk_i,
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, hi, const_u32(c, 16)));
                wr_v_u32(c, in->vdata + (j / 2), emit_triop(c, SpvOpSelect, c->t_u32, is_int, pk_i, pk_f));
            }
        }
    }
}

/* Pixel stage: the invocation produces no pixel (colour, depth, coverage) unless keep_b holds. */
static void emit_ps_kill_unless(struct spv_ctx *c, UINT32 keep_b)
{
    UINT32 lbl_kill = alloc_id(c), lbl_cont = alloc_id(c);
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, lbl_cont); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, keep_b); spv_put(&c->sec_body, lbl_cont); spv_put(&c->sec_body, lbl_kill);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_kill);
    spv_op(&c->sec_body, SpvOpKill, 1);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_cont);
}

static void emit_ps_quad_mask(struct spv_ctx *c)
{
    UINT32 mask = (c->a8_rt_mask & XS_SHADER_QUAD_MASK_FLAGS) >> XS_SHADER_QUAD_MASK_SHIFT;
    UINT32 coord, x, y, pixel, coverage;

    if (c->prog->stage != XS_STAGE_PS || !mask) return;
    if (!c->var_frag_coord)
    {
        c->var_frag_coord = add_global_var(c, c->t_ptr_in_v4f32, SpvStorageClassInput);
        add_decor1(c, c->var_frag_coord, SpvDecorationBuiltIn, SpvBuiltInFragCoord);
    }

    /* Test parity after shader execution so uncovered pixels can provide derivatives to their quad. */
    coord = emit_load(c, c->t_v4f32, c->var_frag_coord);
    x = emit_unop(c, SpvOpConvertFToU, c->t_u32, emit_extract(c, c->t_f32, coord, 0));
    y = emit_unop(c, SpvOpConvertFToU, c->t_u32, emit_extract(c, c->t_f32, coord, 1));
    x = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, x, const_u32(c, 1));
    y = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, y, const_u32(c, 1));
    pixel = emit_binop(c, SpvOpIAdd, c->t_u32, x,
            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, y, const_u32(c, 1)));
    coverage = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, const_u32(c, mask), pixel);
    coverage = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, coverage, const_u32(c, 1));
    emit_ps_kill_unless(c, emit_binop(c, SpvOpINotEqual, c->t_bool, coverage, const_u32(c, 0)));
}

static void emit_mesh_primitive_probe(struct spv_ctx *c, UINT32 tid, UINT32 base, UINT32 draw)
{
    UINT32 wg = emit_load(c, c->t_v3u32, c->var_workgroup_id);
    UINT32 x = emit_extract(c, c->t_u32, wg, 0), y = emit_extract(c, c->t_u32, wg, 1);
    UINT32 z = emit_extract(c, c->t_u32, wg, 2);
    UINT32 fits, id, ptr;

    /* RGBA stores a little-endian word: marker:1, base in dwords:10, draw:6, group X:8, primitive:7. */
    id = emit_binop(c, SpvOpBitwiseOr, c->t_u32, tid, const_u32(c, 0x80000000u));
    id = emit_binop(c, SpvOpBitwiseOr, c->t_u32, id,
            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, x, const_u32(c, 7)));
    id = emit_binop(c, SpvOpBitwiseOr, c->t_u32, id,
            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, draw, const_u32(c, 15)));
    id = emit_binop(c, SpvOpBitwiseOr, c->t_u32, id,
            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, base, const_u32(c, 19)));
    fits = emit_binop(c, SpvOpIEqual, c->t_bool,
            emit_binop(c, SpvOpBitwiseOr, c->t_u32, y, z), const_u32(c, 0));
    fits = emit_binop(c, SpvOpLogicalAnd, c->t_bool, fits,
            emit_binop(c, SpvOpULessThan, c->t_bool, x, const_u32(c, 256)));
    fits = emit_binop(c, SpvOpLogicalAnd, c->t_bool, fits,
            emit_binop(c, SpvOpULessThan, c->t_bool, draw, const_u32(c, 64)));
    fits = emit_binop(c, SpvOpLogicalAnd, c->t_bool, fits,
            emit_binop(c, SpvOpULessThan, c->t_bool, tid, const_u32(c, 128)));
    fits = emit_binop(c, SpvOpLogicalAnd, c->t_bool, fits,
            emit_binop(c, SpvOpIEqual, c->t_bool,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, base, const_u32(c, ~4092u)), const_u32(c, 0)));
    id = emit_triop(c, SpvOpSelect, c->t_u32, fits, id, const_u32(c, ~0u));
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_primitive_probe); spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, c->var_primitive_probe); spv_put(&c->sec_body, tid);
    emit_store(c, ptr, id);
}

static void emit_wg_control_barrier(struct spv_ctx *c);

/* XS_MS_W64_VOTE=1 turns the wave64 mesh pair votes on (work in progress: off, each host subgroup decides on
 * its own). */
static bool w64_pair_votes_enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *e = getenv("XS_MS_W64_VOTE");
        on = e && strcmp(e, "0");
    }
    return on != 0;
}

/* A wave64 mesh program runs each console wave as two host subgroups of 32 lanes (unfolded). A whole-wave
 * decision (s_cbranch_execz/execnz/vccz/vccnz) taken per subgroup can differ between the halves: a half whose
 * own lanes are all off jumps over scalar code the console wave runs, and its lanes later compute with what it
 * skipped (the head mesh program lost the positions of its lower half that way). So each half publishes its
 * subgroup vote, tagged with a per-lane sequence number of votes, in workgroup memory and waits for the other
 * half's vote of the same number; the result is the console's: all (both) or any (either). Slots alternate by
 * sequence parity, so a half that runs ahead cannot overwrite a vote the other has not read. Host warps are
 * scheduled independently, so the wait ends; it is bounded anyway, falling back to the half's own vote. */
static UINT32 emit_w64_pair_vote(struct spv_ctx *c, UINT32 local, bool all)
{
    UINT32 tid, seq, wave, half, slot, partner, val, ptr_me, ptr_pa, pv, it, done, other, res;
    UINT32 hdr = alloc_id(c), body = alloc_id(c), cont = alloc_id(c), merge = alloc_id(c);

    tid = emit_load(c, c->t_u32, c->ms_tid_var);
    seq = emit_binop(c, SpvOpIAdd, c->t_u32, emit_load(c, c->t_u32, c->w64_vote_seq_var), const_u32(c, 1));
    emit_store(c, c->w64_vote_seq_var, seq);
    wave = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, tid, const_u32(c, 6));
    half = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_binop(c, SpvOpShiftRightLogical, c->t_u32, tid,
            const_u32(c, 5)), const_u32(c, 1));
    slot = emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
            emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, wave, const_u32(c, 1)),
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, seq, const_u32(c, 1))), const_u32(c, 1)), half);
    partner = emit_binop(c, SpvOpBitwiseXor, c->t_u32, slot, const_u32(c, 1));
    val = emit_binop(c, SpvOpBitwiseOr, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, seq, const_u32(c, 1)),
            emit_triop(c, SpvOpSelect, c->t_u32, local, const_u32(c, 1), const_u32(c, 0)));

    ptr_me = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_wg_u32); spv_put(&c->sec_body, ptr_me); spv_put(&c->sec_body, c->w64_vote_var);
    spv_put(&c->sec_body, slot);
    spv_op(&c->sec_body, SpvOpAtomicStore, 5);
    spv_put(&c->sec_body, ptr_me); spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
    spv_put(&c->sec_body, const_u32(c, 0)); spv_put(&c->sec_body, val);
    ptr_pa = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_wg_u32); spv_put(&c->sec_body, ptr_pa); spv_put(&c->sec_body, c->w64_vote_var);
    spv_put(&c->sec_body, partner);
    emit_store(c, c->w64_vote_it_var, const_u32(c, 0));
    emit_store(c, c->w64_vote_pv_var, const_u32(c, 0));

    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, hdr);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, hdr);
    spv_op(&c->sec_body, SpvOpLoopMerge, 4);
    spv_put(&c->sec_body, merge); spv_put(&c->sec_body, cont); spv_put(&c->sec_body, SpvLoopControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, body);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, body);
    pv = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAtomicLoad, 6);
    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, pv); spv_put(&c->sec_body, ptr_pa);
    spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup)); spv_put(&c->sec_body, const_u32(c, 0));
    emit_store(c, c->w64_vote_pv_var, pv);
    it = emit_binop(c, SpvOpIAdd, c->t_u32, emit_load(c, c->t_u32, c->w64_vote_it_var), const_u32(c, 1));
    emit_store(c, c->w64_vote_it_var, it);
    done = emit_binop(c, SpvOpLogicalOr, c->t_bool,
            emit_binop(c, SpvOpIEqual, c->t_bool, emit_binop(c, SpvOpShiftRightLogical, c->t_u32, pv, const_u32(c, 1)),
                    seq),
            emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, it, const_u32(c, 1u << 20)));
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, done); spv_put(&c->sec_body, merge); spv_put(&c->sec_body, cont);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, cont);
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, hdr);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, merge);

    pv = emit_load(c, c->t_u32, c->w64_vote_pv_var);
    /* the partner's vote when it arrived, otherwise (bounded wait ran out) this half's own */
    other = emit_triop(c, SpvOpSelect, c->t_bool,
            emit_binop(c, SpvOpIEqual, c->t_bool, emit_binop(c, SpvOpShiftRightLogical, c->t_u32, pv, const_u32(c, 1)), seq),
            emit_binop(c, SpvOpINotEqual, c->t_bool, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, pv, const_u32(c, 1)),
                    const_u32(c, 0)),
            local);
    res = emit_binop(c, all ? SpvOpLogicalAnd : SpvOpLogicalOr, c->t_bool, local, other);
    return res;
}

/* XS_SDWA_GENERIC=0: SDWA only where an opcode handler applies it itself (before d75cbece833) */
static bool sdwa_generic(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *e = getenv("XS_SDWA_GENERIC");
        on = !e || strcmp(e, "0");
    }
    return on != 0;
}

/* Whether a VOP1 (vop2 false) or VOP2 opcode writes a 16-bit result. With SDWA dst_sel DWORD such a result
 * fills bits 15:0 and dst_unused decides bits 31:16, as for dst_sel WORD_0. */
static bool sdwa_16bit_result(bool vop2, UINT16 op)
{
    if (vop2) return op >= 0x32u && op <= 0x3bu; /* v_add_f16 .. v_ldexp_f16 */
    return op == 0x0au /* v_cvt_f16_f32 */ || (op >= 0x50u && op <= 0x61u); /* v_cvt_f16_u16 .. v_cos_f16 */
}

/* VOP1/VOP2 with SDWA, for every opcode: the sources are selected (byte/word, zero or sign extended) before the
 * operation and handed to it as pseudo operands, the operation runs as without SDWA, and its result is put into
 * dst_sel with dst_unused deciding the other bits. Opcode handlers that knew SDWA themselves see it cleared. */
static void emit_vop_sdwa(struct spv_ctx *c, const struct xs_gfx10_inst *in, bool vop2)
{
    struct xs_gfx10_inst plain = *in;
    UINT16 dst = in->dst - GFX10_OP_VGPR0;
    UINT32 old, res, off, mask, field, merged;
    UINT8 sel = in->sdwa_dst_sel;

    if (vop2 && in->op >= 0x32u && in->op <= 0x35u && sel >= 4u && sel <= 6u
            && (in->sdwa_dst_unused == 0u || in->sdwa_dst_unused == 2u)
            && in->sdwa_src0_sel >= 4u && in->sdwa_src0_sel <= 6u
            && in->sdwa_src1_sel >= 4u && in->sdwa_src1_sel <= 6u)
    {
        bool native = c->packed_float16_fma && !in->omod && !in->clamp;
        UINT32 a = unpack_f16_half(c, rd_op_u32(c, in->src0, in->literal), in->sdwa_src0_sel == 5u, native);
        UINT32 b = unpack_f16_half(c, rd_op_u32(c, in->src1, in->literal), in->sdwa_src1_sel == 5u, native);
        UINT32 type = native ? c->t_f16 : c->t_f32;

        a = apply_f16_src_modifiers(c, type, a, in->abs_mask & 1, in->neg_mask & 1);
        b = apply_f16_src_modifiers(c, type, b, in->abs_mask & 2, in->neg_mask & 2);
        res = emit_binary_f16(c, in->op, type, a, b);
        if (native)
        {
            UINT32 zero = const_insert(c, type, 0);
            UINT32 pair = emit_float_pair(c, c->t_v2f16, res, zero);

            wr_v_sdwa(c, dst, emit_bitcast(c, c->t_u32, pair), sel == 5u ? 5u : 4u, in->sdwa_dst_unused);
            return;
        }
        res = apply_f32_omod_clamp(c, res, in->omod, in->clamp);
        if (in->sdwa_dst_unused == 2u)
            wr_v_f16_half(c, dst, res, sel == 5u);
        else
        {
            UINT32 zero = const_f32_bits(c, 0);

            wr_v_u32(c, dst, sel == 5u ? pack_f16x2(c, zero, res) : pack_f16x2(c, res, zero));
        }
        return;
    }

    plain.sdwa_valid = false;
    c->sdwa_src_val[0] = apply_sdwa_src(c, rd_op_u32(c, in->src0, in->literal), in->sdwa_src0_sel,
            !!(in->sdwa_sext & 1));
    if (vop2)
        c->sdwa_src_val[1] = apply_sdwa_src(c, rd_op_u32(c, in->src1, in->literal), in->sdwa_src1_sel,
                !!(in->sdwa_sext & 2));
    old = rd_v_u32(c, dst);
    if (vop2)
        emit_vop2_core(c, in->op, dst, GFX10_OP_VCC_LO, GFX10_OP_SDWA_TEMP0, GFX10_OP_SDWA_TEMP1,
                GFX10_OP_VCC_LO, in->literal, in->abs_mask, in->neg_mask, in->omod, in->clamp, 0, &plain);
    else
        emit_vop1_core(c, in->op, dst, GFX10_OP_SDWA_TEMP0,
                in->literal, in->abs_mask, in->neg_mask, in->omod, in->clamp, 0, &plain);
    res = rd_v_u32(c, dst);
    if (sel == 6u && sdwa_16bit_result(vop2, in->op)) sel = 4u;
    if (sel != 6u)
    {
        if (sel < 4u) { off = sel * 8u; mask = 0xffu; }
        else          { off = (sel - 4u) * 16u; mask = 0xffffu; }
        field = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, res, const_u32(c, mask)), const_u32(c, off));
        if (in->sdwa_dst_unused == 2u) /* PRESERVE: the bits outside the field keep the old value */
            merged = emit_binop(c, SpvOpBitwiseOr, c->t_u32, field,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, old, const_u32(c, ~(mask << off))));
        else if (in->sdwa_dst_unused == 1u) /* SEXT: the field's sign above it, zeros below */
        {
            merged = emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                    emit_bitcast(c, c->t_i32, res), const_u32(c, 0), const_u32(c, mask == 0xffu ? 8u : 16u)));
            if (off) merged = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, merged, const_u32(c, off));
        }
        else /* PAD */
            merged = field;
        /* the operation wrote only the lanes in EXEC; the others still hold old, and so does merged's source */
        wr_v_u32(c, dst, merged);
    }
}

static bool can_group_buffer_rows(const struct xs_gfx10_inst *in, UINT32 remaining)
{
    UINT32 i;

    if (remaining < 3 || in->glc) return false;
    for (i = 1; i < 3; ++i)
    {
        /* A previous row may not overwrite the next row's address. All
         * operands, including the byte offset progression, are otherwise fixed. */
        if ((UINT32)(in->vaddr - in[i - 1].vdata) < 4 || in[i].enc != GFX10_ENC_MUBUF
                || in[i].op != in->op || !in[i].idxen || in[i].offen || in[i].glc
                || in[i].vaddr != in->vaddr || in[i].sbase != in->sbase || in[i].soffset != in->soffset
                || in[i].offset != in->offset + 16 * (INT32)i
                || in[i].pc_dword != in[i - 1].pc_dword + in[i - 1].size_dwords)
            return false;
    }
    return true;
}

static void emit_scalar_buffer_rows(struct spv_ctx *c, const struct xs_gfx10_inst *in, UINT32 byte_offset, UINT32 meta)
{
    struct buffer_read_source source = {0};
    UINT32 rows[12], old[12], exec = c->c_true, i, k;
    bool guarded;

    if ((c->a8_rt_mask & XS_SHADER_BUFFER_EXEC_GUARD) && !c->dpp_lane_mask)
        exec = load_exec_bool(c);
    resolve_window_read_source(c, &source, in->sbase, meta);
    if (exec != c->c_true && source.kind == BUFFER_READ_UNKNOWN)
        resolve_buffer_read_source(c, &source, in->sbase, true);
    guarded = exec != c->c_true && source.kind == BUFFER_READ_SRV;
    if (guarded)
    {
        UINT32 active = alloc_id(c), inactive = alloc_id(c), merge = alloc_id(c);

        /* The buffer view and all old register values dominate the
         * guard. Only the data fetches run in the active lanes. */
        for (i = 0; i < 3; ++i)
            for (k = 0; k < 4; ++k)
                old[4 * i + k] = rd_v_u32(c, in[i].vdata + k);
        spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
        spv_put(&c->sec_body, merge);
        spv_put(&c->sec_body, SpvSelectionControlMaskNone);
        spv_op(&c->sec_body, SpvOpBranchConditional, 4);
        spv_put(&c->sec_body, exec);
        spv_put(&c->sec_body, active);
        spv_put(&c->sec_body, inactive);

        spv_op(&c->sec_body, SpvOpLabel, 2);
        spv_put(&c->sec_body, active);
        for (i = 0; i < ARRAY_SIZE(rows); ++i)
        {
            UINT32 offset = i ? emit_binop(c, SpvOpIAdd, c->t_u32, byte_offset, const_u32(c, i * 4)) : byte_offset;

            rows[i] = emit_buffer_read_word(c, &source, offset);
        }
        spv_op(&c->sec_body, SpvOpBranch, 2);
        spv_put(&c->sec_body, merge);

        spv_op(&c->sec_body, SpvOpLabel, 2);
        spv_put(&c->sec_body, inactive);
        spv_op(&c->sec_body, SpvOpBranch, 2);
        spv_put(&c->sec_body, merge);

        spv_op(&c->sec_body, SpvOpLabel, 2);
        spv_put(&c->sec_body, merge);
        for (i = 0; i < ARRAY_SIZE(rows); ++i)
        {
            UINT32 value = alloc_id(c);

            spv_op(&c->sec_body, SpvOpPhi, 7);
            spv_put(&c->sec_body, c->t_u32);
            spv_put(&c->sec_body, value);
            spv_put(&c->sec_body, rows[i]);
            spv_put(&c->sec_body, active);
            spv_put(&c->sec_body, old[i]);
            spv_put(&c->sec_body, inactive);
            rows[i] = value;
        }
    }
    else if (source.raw_range.last)
        emit_buffer_read_dwords_from_source(c, &source, in->sbase, byte_offset, ARRAY_SIZE(rows), rows);
    else emit_buffer_read_dwords(c, in->sbase, byte_offset, ARRAY_SIZE(rows), rows);

    for (i = 0; i < 3; ++i)
    {
        c->cur_pc = in[i].pc_dword;
        for (k = 0; k < 4; ++k)
        {
            if (guarded) wr_v_u32_unmasked(c, in[i].vdata + k, rows[4 * i + k]);
            else wr_v_u32(c, in[i].vdata + k, rows[4 * i + k]);
        }
    }
}

enum u64_atomic_op
{
    U64_ADD, U64_AND, U64_OR, U64_XOR,
    U64_UMIN, U64_UMAX, U64_SMIN, U64_SMAX,
    U64_SWAP, U64_CAS
};

static UINT32 u32_signed_less(struct spv_ctx *c, UINT32 a, UINT32 b)
{
    UINT32 ax = emit_binop(c, SpvOpBitwiseXor, c->t_u32, a, const_u32(c, 0x80000000u));
    UINT32 bx = emit_binop(c, SpvOpBitwiseXor, c->t_u32, b, const_u32(c, 0x80000000u));

    return emit_binop(c, SpvOpULessThan, c->t_bool, ax, bx);
}

/* Two-dword form of a 64-bit atomic. The R32 buffer image and the u32 LDS
 * array cannot take a single 64-bit atomic; both halves share those paths. */
static void u64_atomic_combine(struct spv_ctx *c, enum u64_atomic_op kind,
        UINT32 old_lo, UINT32 old_hi, UINT32 data_lo, UINT32 data_hi,
        UINT32 cmp_lo, UINT32 cmp_hi, UINT32 *new_lo, UINT32 *new_hi)
{
    UINT32 take, hi_less, hi_eq, lo_less;

    switch (kind)
    {
    case U64_ADD:
    {
        UINT32 sum_lo = emit_binop(c, SpvOpIAdd, c->t_u32, old_lo, data_lo);
        UINT32 carry = emit_binop(c, SpvOpULessThan, c->t_bool, sum_lo, old_lo);
        UINT32 carry_u = emit_triop(c, SpvOpSelect, c->t_u32, carry, const_u32(c, 1), const_u32(c, 0));

        *new_lo = sum_lo;
        *new_hi = emit_binop(c, SpvOpIAdd, c->t_u32,
                emit_binop(c, SpvOpIAdd, c->t_u32, old_hi, data_hi), carry_u);
        return;
    }
    case U64_AND:
        *new_lo = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, old_lo, data_lo);
        *new_hi = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, old_hi, data_hi);
        return;
    case U64_OR:
        *new_lo = emit_binop(c, SpvOpBitwiseOr, c->t_u32, old_lo, data_lo);
        *new_hi = emit_binop(c, SpvOpBitwiseOr, c->t_u32, old_hi, data_hi);
        return;
    case U64_XOR:
        *new_lo = emit_binop(c, SpvOpBitwiseXor, c->t_u32, old_lo, data_lo);
        *new_hi = emit_binop(c, SpvOpBitwiseXor, c->t_u32, old_hi, data_hi);
        return;
    case U64_SWAP:
        *new_lo = data_lo;
        *new_hi = data_hi;
        return;
    case U64_CAS:
        take = emit_binop(c, SpvOpLogicalAnd, c->t_bool,
                emit_binop(c, SpvOpIEqual, c->t_bool, old_lo, cmp_lo),
                emit_binop(c, SpvOpIEqual, c->t_bool, old_hi, cmp_hi));
        *new_lo = emit_triop(c, SpvOpSelect, c->t_u32, take, data_lo, old_lo);
        *new_hi = emit_triop(c, SpvOpSelect, c->t_u32, take, data_hi, old_hi);
        return;
    case U64_UMIN:
    case U64_SMIN:
    case U64_UMAX:
    case U64_SMAX:
    {
        UINT32 lo_eq, eq, less;

        hi_less = (kind == U64_SMIN || kind == U64_SMAX) ? u32_signed_less(c, data_hi, old_hi)
                : emit_binop(c, SpvOpULessThan, c->t_bool, data_hi, old_hi);
        hi_eq = emit_binop(c, SpvOpIEqual, c->t_bool, data_hi, old_hi);
        lo_less = emit_binop(c, SpvOpULessThan, c->t_bool, data_lo, old_lo);
        lo_eq = emit_binop(c, SpvOpIEqual, c->t_bool, data_lo, old_lo);
        less = emit_binop(c, SpvOpLogicalOr, c->t_bool, hi_less,
                emit_binop(c, SpvOpLogicalAnd, c->t_bool, hi_eq, lo_less));
        eq = emit_binop(c, SpvOpLogicalAnd, c->t_bool, hi_eq, lo_eq);
        take = (kind == U64_UMAX || kind == U64_SMAX)
                ? emit_binop(c, SpvOpLogicalAnd, c->t_bool,
                        emit_unop(c, SpvOpLogicalNot, c->t_bool, less),
                        emit_unop(c, SpvOpLogicalNot, c->t_bool, eq))
                : less;
        *new_lo = emit_triop(c, SpvOpSelect, c->t_u32, take, data_lo, old_lo);
        *new_hi = emit_triop(c, SpvOpSelect, c->t_u32, take, data_hi, old_hi);
        return;
    }
    }
}

/* Device-scope atomic on one R32ui buffer texel. ImageMemory is included so the
 * update orders image accesses for every workgroup, not just this one. */
static UINT32 emit_buffer_word_atomic(struct spv_ctx *c, UINT8 sbase, UINT32 byte_off,
        UINT32 opcode, UINT32 val, UINT32 cmp, bool is_cas, bool is_load)
{
    const struct sgpr_prov *p = (sbase < MAX_SGPRS) ? &c->prov[sbase] : NULL;
    UINT32 texel_idx, idx_i32, ptr_img = 0;
    UINT32 scope, sem_eq, sem_acq, sem_fail, sample, tptr, result;

    if (!c->t_ptr_img_u32)
    {
        c->t_ptr_img_u32 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, c->t_ptr_img_u32);
        spv_put(&c->sec_types, SpvStorageClassImage);
        spv_put(&c->sec_types, c->t_u32);
    }

    scope = const_u32(c, SpvScopeDevice);
    sem_eq = const_u32(c, SpvMemorySemanticsAcquireReleaseMask | SpvMemorySemanticsImageMemoryMask);
    sem_acq = const_u32(c, SpvMemorySemanticsAcquireMask | SpvMemorySemanticsImageMemoryMask);
    sem_fail = sem_acq;
    sample = const_u32(c, 0);
    texel_idx = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_off, const_u32(c, 2));
    idx_i32 = emit_bitcast(c, c->t_i32, texel_idx);

    if (p && (p->kind == PROV_HEAP_UAV || p->kind == PROV_HEAP_SRV || p->kind == PROV_DESC_TABLE))
    {
        UINT32 arr, heap_idx, fixed = get_fixed_desc_idx(c, sbase);
        bool is_dyn = p->dyn_idx_var && !fixed;
        bool is_nu = is_dyn && !cur_sbase_uniform(c);
        if (p->kind == PROV_DESC_TABLE)
        {
            heap_idx = table_slot_to_host(c, p->pc_table_idx, p->static_offset_descs, false);
            is_dyn = false;
            is_nu = false;
        }
        else if (fixed) { heap_idx = fixed; is_nu = false; }
        else heap_idx = is_dyn ? emit_load(c, c->t_u32, p->dyn_idx_var) : heap_idx_const(c, p->static_offset_descs);
        if (is_nu) add_decor(c, heap_idx, SpvDecorationNonUniform);
        ensure_img_buf_uav_type(c);
        arr = ensure_heap_array(c, &c->var_heap_buf_uav, c->t_img_buf_uav, c->mutable_heap_set);
        ptr_img = alloc_id(c);
        spv_op(&c->sec_body, SpvOpAccessChain, 5);
        spv_put(&c->sec_body, c->t_ptr_uc_img_buf_uav);
        spv_put(&c->sec_body, ptr_img);
        spv_put(&c->sec_body, arr);
        spv_put(&c->sec_body, heap_idx);
        if (is_nu) add_decor(c, ptr_img, SpvDecorationNonUniform);
    }
    else if (p && p->kind == PROV_ROOT_UAV)
        ptr_img = get_root_var(c, p->binding, 1);
    else if (note_zero_fallback(c, XS_GAP_OP_ZERO_BUF_ATOMIC) && !c->warned_zero_buf_read && c->prog)
    {
        c->warned_zero_buf_read = true;
        WARN("ZERO_BUF_ATOMIC hash=%02x%02x%02x%02x stage=%u sbase=s%u prov=%u cs_rsrc2=%#x rl=%u rs_p=%u\n",
                c->prog->hash[0], c->prog->hash[1], c->prog->hash[2], c->prog->hash[3],
                c->prog->stage, sbase, p ? (unsigned)p->kind : 0u, c->prog->cs_rsrc2,
                c->prog->root_layout_count, c->rs ? c->rs->num_params : 0u);
    }
    if (!ptr_img) return 0;

    tptr = alloc_id(c);
    result = alloc_id(c);
    spv_op(&c->sec_body, SpvOpImageTexelPointer, 6);
    spv_put(&c->sec_body, c->t_ptr_img_u32);
    spv_put(&c->sec_body, tptr);
    spv_put(&c->sec_body, ptr_img);
    spv_put(&c->sec_body, idx_i32);
    spv_put(&c->sec_body, sample);
    if (is_load)
    {
        spv_op(&c->sec_body, SpvOpAtomicLoad, 6);
        spv_put(&c->sec_body, c->t_u32);
        spv_put(&c->sec_body, result);
        spv_put(&c->sec_body, tptr);
        spv_put(&c->sec_body, scope);
        spv_put(&c->sec_body, sem_acq);
    }
    else if (is_cas)
    {
        spv_op(&c->sec_body, SpvOpAtomicCompareExchange, 9);
        spv_put(&c->sec_body, c->t_u32);
        spv_put(&c->sec_body, result);
        spv_put(&c->sec_body, tptr);
        spv_put(&c->sec_body, scope);
        spv_put(&c->sec_body, sem_eq);
        spv_put(&c->sec_body, sem_fail);
        spv_put(&c->sec_body, val);
        spv_put(&c->sec_body, cmp);
    }
    else
    {
        spv_op(&c->sec_body, opcode, 7);
        spv_put(&c->sec_body, c->t_u32);
        spv_put(&c->sec_body, result);
        spv_put(&c->sec_body, tptr);
        spv_put(&c->sec_body, scope);
        spv_put(&c->sec_body, sem_eq);
        spv_put(&c->sec_body, val);
    }
    return result;
}

/* Pointer to the zeroed R32 lock in the mutable heap the pipeline layout already binds. */
static UINT32 emit_image_lock_ptr(struct spv_ctx *c)
{
    UINT32 arr, ptr, idx, zero, coord, tptr;

    ensure_img_buf_uav_type(c);
    if (!c->t_ptr_img_u32)
    {
        c->t_ptr_img_u32 = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, c->t_ptr_img_u32);
        spv_put(&c->sec_types, SpvStorageClassImage);
        spv_put(&c->sec_types, c->t_u32);
    }
    arr = ensure_heap_array(c, &c->var_heap_buf_uav, c->t_img_buf_uav, c->mutable_heap_set);
    idx = const_u32(c, XS_DESC_PAIR_LOCK_SLOT);
    ptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_uc_img_buf_uav);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, arr);
    spv_put(&c->sec_body, idx);
    zero = const_u32(c, 0);
    coord = emit_bitcast(c, c->t_i32, zero);
    tptr = alloc_id(c);
    spv_op(&c->sec_body, SpvOpImageTexelPointer, 6);
    spv_put(&c->sec_body, c->t_ptr_img_u32);
    spv_put(&c->sec_body, tptr);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, coord);
    spv_put(&c->sec_body, zero);
    return tptr;
}

/* Returns the previous lock value. Zero means this invocation holds it. */
static UINT32 emit_image_lock_cas(struct spv_ctx *c)
{
    UINT32 scope = const_u32(c, SpvScopeDevice);
    UINT32 sem_eq = const_u32(c, SpvMemorySemanticsAcquireReleaseMask | SpvMemorySemanticsImageMemoryMask);
    UINT32 sem_fail = const_u32(c, SpvMemorySemanticsAcquireMask | SpvMemorySemanticsImageMemoryMask);
    UINT32 zero = const_u32(c, 0);
    UINT32 one = const_u32(c, 1);
    UINT32 tptr = emit_image_lock_ptr(c);
    UINT32 result = alloc_id(c);

    spv_op(&c->sec_body, SpvOpAtomicCompareExchange, 9);
    spv_put(&c->sec_body, c->t_u32);
    spv_put(&c->sec_body, result);
    spv_put(&c->sec_body, tptr);
    spv_put(&c->sec_body, scope);
    spv_put(&c->sec_body, sem_eq);
    spv_put(&c->sec_body, sem_fail);
    spv_put(&c->sec_body, one);
    spv_put(&c->sec_body, zero);
    return result;
}

static void emit_image_lock_release(struct spv_ctx *c)
{
    UINT32 scope = const_u32(c, SpvScopeDevice);
    UINT32 sem = const_u32(c, SpvMemorySemanticsReleaseMask | SpvMemorySemanticsImageMemoryMask);
    UINT32 zero = const_u32(c, 0);
    UINT32 tptr = emit_image_lock_ptr(c);

    spv_op(&c->sec_body, SpvOpAtomicStore, 5);
    spv_put(&c->sec_body, tptr);
    spv_put(&c->sec_body, scope);
    spv_put(&c->sec_body, sem);
    spv_put(&c->sec_body, zero);
}

static void emit_buffer_atomic_x2(struct spv_ctx *c, const struct xs_gfx10_inst *in,
        UINT32 byte_off, enum u64_atomic_op kind)
{
    UINT32 data_lo = rd_v_u32(c, in->vdata);
    UINT32 data_hi = rd_v_u32(c, in->vdata + 1);
    UINT32 cmp_lo = kind == U64_CAS ? rd_v_u32(c, in->vdata + 2) : const_u32(c, 0);
    UINT32 cmp_hi = kind == U64_CAS ? rd_v_u32(c, in->vdata + 3) : const_u32(c, 0);
    UINT32 ex = load_exec_bool(c);
    UINT32 yes = alloc_id(c), end = alloc_id(c);
    UINT32 hdr = alloc_id(c), body = alloc_id(c), cont = alloc_id(c), done = alloc_id(c);
    UINT32 held = alloc_id(c), after_try = alloc_id(c);
    UINT32 prev_lo_var, prev_hi_var, got, acquired;
    UINT32 old_lo, old_hi, new_lo, new_hi;
    UINT32 stored[2];

    /* Both payload texels are ordinary image writes while the device lock is held.
     * A CAS of the low texel alone is a value another workgroup can publish from. */
    prev_lo_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
    prev_hi_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
    c->bb_buf_cache_cnt = 0;

    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, end);
    spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, ex);
    spv_put(&c->sec_body, yes);
    spv_put(&c->sec_body, end);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, yes);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, hdr);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, hdr);
    spv_op(&c->sec_body, SpvOpLoopMerge, 4);
    spv_put(&c->sec_body, done);
    spv_put(&c->sec_body, cont);
    spv_put(&c->sec_body, SpvLoopControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, body);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, body);
    got = emit_image_lock_cas(c);
    acquired = emit_binop(c, SpvOpIEqual, c->t_bool, got, const_u32(c, 0));
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, after_try);
    spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, acquired);
    spv_put(&c->sec_body, held);
    spv_put(&c->sec_body, after_try);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, held);
    c->bb_buf_cache_cnt = 0;
    old_lo = emit_buffer_word_atomic(c, in->sbase, byte_off, 0, 0, 0, false, true);
    old_hi = emit_buffer_word_atomic(c, in->sbase,
            emit_binop(c, SpvOpIAdd, c->t_u32, byte_off, const_u32(c, 4)), 0, 0, 0, false, true);
    if (!old_lo || !old_hi)
    {
        emit_image_lock_release(c);
        spv_op(&c->sec_body, SpvOpBranch, 2);
        spv_put(&c->sec_body, after_try);
        spv_op(&c->sec_body, SpvOpLabel, 2);
        spv_put(&c->sec_body, after_try);
        spv_op(&c->sec_body, SpvOpBranchConditional, 4);
        spv_put(&c->sec_body, acquired);
        spv_put(&c->sec_body, done);
        spv_put(&c->sec_body, cont);
        spv_op(&c->sec_body, SpvOpLabel, 2);
        spv_put(&c->sec_body, cont);
        spv_op(&c->sec_body, SpvOpBranch, 2);
        spv_put(&c->sec_body, hdr);
        spv_op(&c->sec_body, SpvOpLabel, 2);
        spv_put(&c->sec_body, done);
        spv_op(&c->sec_body, SpvOpBranch, 2);
        spv_put(&c->sec_body, end);
        spv_op(&c->sec_body, SpvOpLabel, 2);
        spv_put(&c->sec_body, end);
        return;
    }
    u64_atomic_combine(c, kind, old_lo, old_hi, data_lo, data_hi, cmp_lo, cmp_hi, &new_lo, &new_hi);
    stored[0] = new_lo;
    stored[1] = new_hi;
    c->bb_buf_cache_cnt = 0;
    emit_buffer_write_dwords(c, in->sbase, byte_off, 2, 0, stored);
    emit_store(c, prev_lo_var, old_lo);
    emit_store(c, prev_hi_var, old_hi);
    emit_image_lock_release(c);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, after_try);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, after_try);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, acquired);
    spv_put(&c->sec_body, done);
    spv_put(&c->sec_body, cont);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, cont);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, hdr);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, done);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, end);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, end);
    /* The VGPR select has to be emitted in this merge. Defining it in the loop
     * merge leaves an SSA value that the exec-false path does not dominate. */
    if (in->glc)
    {
        wr_v_u32(c, in->vdata, emit_load(c, c->t_u32, prev_lo_var));
        wr_v_u32(c, in->vdata + 1, emit_load(c, c->t_u32, prev_hi_var));
    }
    c->bb_buf_cache_cnt = 0;
}

static void lds_store_word(struct spv_ctx *c, UINT32 index, UINT32 val)
{
    UINT32 ptr = alloc_id(c);

    spv_op(&c->sec_body, SpvOpAccessChain, 5);
    spv_put(&c->sec_body, c->t_ptr_wg_u32);
    spv_put(&c->sec_body, ptr);
    spv_put(&c->sec_body, c->lds_var);
    spv_put(&c->sec_body, index);
    emit_store(c, ptr, val);
}

static void lds_load_u64(struct spv_ctx *c, UINT32 byte_addr, UINT32 *lo, UINT32 *hi)
{
    UINT32 dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_addr, const_u32(c, 2));
    UINT32 hi_dw = emit_binop(c, SpvOpIAdd, c->t_u32, dw, const_u32(c, 1));
    UINT32 lim = const_u32(c, c->lds_dwords ? c->lds_dwords - 1u : 0u);

    /* Same u32 words ds_read_b32 loads. Clamp OOB addresses like lds_read_dw. */
    *lo = lds_load_word(c, emit_glsl2(c, GLSLstd450UMin, c->t_u32, dw, lim));
    *hi = lds_load_word(c, emit_glsl2(c, GLSLstd450UMin, c->t_u32, hi_dw, lim));
}

static void lds_store_u64(struct spv_ctx *c, UINT32 byte_addr, UINT32 lo, UINT32 hi)
{
    UINT32 dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_addr, const_u32(c, 2));
    UINT32 hi_dw = emit_binop(c, SpvOpIAdd, c->t_u32, dw, const_u32(c, 1));
    UINT32 ex = load_exec_bool(c);
    UINT32 in_b = emit_binop(c, SpvOpULessThan, c->t_bool, hi_dw, const_u32(c, c->lds_dwords));
    UINT32 cond = emit_binop(c, SpvOpLogicalAnd, c->t_bool, ex, in_b);
    UINT32 yes = alloc_id(c), end = alloc_id(c);

    /* Inactive or OOB lanes keep the previous LDS word, same as lds_write_dw. */
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, end);
    spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, cond);
    spv_put(&c->sec_body, yes);
    spv_put(&c->sec_body, end);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, yes);
    lds_store_word(c, dw, lo);
    lds_store_word(c, hi_dw, hi);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, end);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, end);
}

static UINT32 ensure_lds_pair_lock(struct spv_ctx *c)
{
    UINT32 ptr;

    if (c->lds_pair_lock) return c->lds_pair_lock;
    ptr = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, ptr);
    spv_put(&c->sec_types, SpvStorageClassWorkgroup);
    spv_put(&c->sec_types, c->t_u32);
    c->lds_pair_lock = add_global_var(c, ptr, SpvStorageClassWorkgroup);
    return c->lds_pair_lock;
}

static UINT32 emit_wg_lock_cas(struct spv_ctx *c, UINT32 lock_ptr)
{
    UINT32 scope = const_u32(c, SpvScopeWorkgroup);
    UINT32 sem_eq = const_u32(c, SpvMemorySemanticsAcquireReleaseMask | SpvMemorySemanticsWorkgroupMemoryMask);
    UINT32 sem_fail = const_u32(c, SpvMemorySemanticsAcquireMask | SpvMemorySemanticsWorkgroupMemoryMask);
    UINT32 zero = const_u32(c, 0);
    UINT32 one = const_u32(c, 1);
    UINT32 result = alloc_id(c);

    spv_op(&c->sec_body, SpvOpAtomicCompareExchange, 9);
    spv_put(&c->sec_body, c->t_u32);
    spv_put(&c->sec_body, result);
    spv_put(&c->sec_body, lock_ptr);
    spv_put(&c->sec_body, scope);
    spv_put(&c->sec_body, sem_eq);
    spv_put(&c->sec_body, sem_fail);
    spv_put(&c->sec_body, one);
    spv_put(&c->sec_body, zero);
    return result;
}

static void emit_wg_lock_release(struct spv_ctx *c, UINT32 lock_ptr)
{
    UINT32 scope = const_u32(c, SpvScopeWorkgroup);
    UINT32 sem = const_u32(c, SpvMemorySemanticsReleaseMask | SpvMemorySemanticsWorkgroupMemoryMask);
    UINT32 zero = const_u32(c, 0);

    spv_op(&c->sec_body, SpvOpAtomicStore, 5);
    spv_put(&c->sec_body, lock_ptr);
    spv_put(&c->sec_body, scope);
    spv_put(&c->sec_body, sem);
    spv_put(&c->sec_body, zero);
}

static void emit_lds_atomic_u64(struct spv_ctx *c, UINT32 byte_addr, enum u64_atomic_op kind,
        UINT32 data_lo, UINT32 data_hi, UINT32 cmp_lo, UINT32 cmp_hi, bool ret, UINT32 dst_v)
{
    UINT32 ex = load_exec_bool(c);
    UINT32 dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_addr, const_u32(c, 2));
    UINT32 limit = const_u32(c, c->lds_dwords > 1u ? c->lds_dwords - 1u : 0u);
    UINT32 in_b = emit_binop(c, SpvOpULessThan, c->t_bool, dw, limit);
    UINT32 gate = emit_binop(c, SpvOpLogicalAnd, c->t_bool, ex, in_b);
    UINT32 lock = ensure_lds_pair_lock(c);
    UINT32 yes = alloc_id(c), lend = alloc_id(c);
    UINT32 hdr = alloc_id(c), body = alloc_id(c), cont = alloc_id(c), done = alloc_id(c);
    UINT32 held = alloc_id(c), after_try = alloc_id(c);
    UINT32 got, acquired, seen_lo, seen_hi, new_lo, new_hi, hi_dw;
    UINT32 prev_lo_var = 0, prev_hi_var = 0;

    if (ret)
    {
        prev_lo_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
        prev_hi_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
    }

    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, lend);
    spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, gate);
    spv_put(&c->sec_body, yes);
    spv_put(&c->sec_body, lend);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, yes);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, hdr);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, hdr);
    spv_op(&c->sec_body, SpvOpLoopMerge, 4);
    spv_put(&c->sec_body, done);
    spv_put(&c->sec_body, cont);
    spv_put(&c->sec_body, SpvLoopControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, body);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, body);
    got = emit_wg_lock_cas(c, lock);
    acquired = emit_binop(c, SpvOpIEqual, c->t_bool, got, const_u32(c, 0));
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, after_try);
    spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, acquired);
    spv_put(&c->sec_body, held);
    spv_put(&c->sec_body, after_try);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, held);
    seen_lo = lds_load_word(c, dw);
    hi_dw = emit_binop(c, SpvOpIAdd, c->t_u32, dw, const_u32(c, 1));
    seen_hi = lds_load_word(c, hi_dw);
    u64_atomic_combine(c, kind, seen_lo, seen_hi, data_lo, data_hi, cmp_lo, cmp_hi, &new_lo, &new_hi);
    lds_store_word(c, dw, new_lo);
    lds_store_word(c, hi_dw, new_hi);
    if (ret)
    {
        emit_store(c, prev_lo_var, seen_lo);
        emit_store(c, prev_hi_var, seen_hi);
    }
    emit_wg_lock_release(c, lock);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, after_try);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, after_try);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, acquired);
    spv_put(&c->sec_body, done);
    spv_put(&c->sec_body, cont);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, cont);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, hdr);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, done);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, lend);

    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, lend);
    if (ret)
    {
        wr_v_u32(c, dst_v, emit_load(c, c->t_u32, prev_lo_var));
        wr_v_u32(c, dst_v + 1, emit_load(c, c->t_u32, prev_hi_var));
    }
}

static UINT32 emit_inst_one(struct spv_ctx *c, const struct xs_gfx10_inst *in, UINT32 remaining)
{
    UINT32 a, b, d, r, fa, fb, fc;

    c->cur_pc = in->pc_dword;
    switch (in->enc)
    {
    case GFX10_ENC_XBOX_NOP:
        break;
    case GFX10_ENC_UNKNOWN:
        note_gap(c, XS_GAP_UNHANDLED, GFX10_ENC_UNKNOWN, (UINT32)(in->raw[0] >> 16));
        break;

    case GFX10_ENC_SOP1:
        if (in->dst < MAX_SGPRS)
            c->dbg_s_wr_info[in->dst] = ((UINT32)in->enc << 24) | ((UINT32)in->op << 12) | (in->src0 & 0xfffu);
        switch (in->op)
        {
        case 0x03u: /* s_mov_b32 */
        {
            bool src_cv = (in->src0 < MAX_SGPRS) ? c->s_const_valid[in->src0] : false;
            UINT32 src_cb = (in->src0 < MAX_SGPRS) ? c->s_rsrc1_bits[in->src0] : 0u;
            wr_s_u32(c, in->dst, rd_op_u32(c, in->src0, in->literal));
            if (in->dst < MAX_SGPRS)
            {
                UINT32 imm_v = 0;
                if (in->src0 < MAX_SGPRS)
                {
                    if (c->prov[in->src0].kind != PROV_NONE || !c->is_multi_block)
                    {
                        c->prov[in->dst] = c->prov[in->src0];
                        if (c->prov[in->src0].dyn_idx_var && in->dst != in->src0)
                            c->prov[in->dst].dyn_idx_var = copy_desc_idx_var(c, in->dst, in->src0);
                    }
                    c->s_rsrc1_bits[in->dst] = src_cb;
                    c->s_const_valid[in->dst] = src_cv;
                }
                else
                {
                    memset(&c->prov[in->dst], 0, sizeof(c->prov[in->dst]));
                    if (eval_imm_u32(in->src0, in->literal, &imm_v))
                    {
                        c->s_rsrc1_bits[in->dst] = imm_v;
                        c->s_const_valid[in->dst] = true;
                    }
                    else
                    {
                        c->s_rsrc1_bits[in->dst] = 0u;
                    }
                }
            }
            break;
        }
        case 0x04u: /* s_mov_b64 */
            if (c->cs_mask_mode)
            {
                bool src_cv0 = (in->src0 < MAX_SGPRS) ? c->s_const_valid[in->src0] : false;
                bool src_cv1 = (in->src0 + 1u < MAX_SGPRS) ? c->s_const_valid[in->src0 + 1u] : false;
                UINT32 src_cb0 = (in->src0 < MAX_SGPRS) ? c->s_rsrc1_bits[in->src0] : 0u;
                UINT32 src_cb1 = (in->src0 + 1u < MAX_SGPRS) ? c->s_rsrc1_bits[in->src0 + 1u] : 0u;
                UINT32 lo = rd_op_u32_lo64(c, in->src0, in->literal);
                UINT32 hi = rd_op_u32_hi(c, in->src0, in->literal);
                wr_s_pair(c, in->dst, lo, hi);
                if (in->dst < MAX_SGPRS)
                {
                    if (in->src0 < MAX_SGPRS)
                    {
                        c->prov[in->dst] = c->prov[in->src0];
                        c->s_rsrc1_bits[in->dst] = src_cb0;
                        c->s_const_valid[in->dst] = src_cv0;
                        if (in->dst + 1 < MAX_SGPRS && in->src0 + 1 < MAX_SGPRS)
                        {
                            c->s_rsrc1_bits[in->dst + 1] = src_cb1;
                            c->s_const_valid[in->dst + 1] = src_cv1;
                        }
                        if (c->prov[in->src0].dyn_idx_var && in->dst != in->src0)
                            c->prov[in->dst].dyn_idx_var = copy_desc_idx_var(c, in->dst, in->src0);
                    }
                    else
                    {
                        memset(&c->prov[in->dst], 0, sizeof(c->prov[in->dst]));
                        if (in->dst + 1 < MAX_SGPRS)
                            memset(&c->prov[in->dst + 1], 0, sizeof(c->prov[in->dst + 1]));
                    }
                }
            }
            else if (in->dst == GFX10_OP_EXEC_LO)
            {
                if (in->src0 == GFX10_OP_VCC_LO) set_exec_bool_var(c, emit_load(c, c->t_bool, c->vcc_var));
                else set_exec_bool_var(c, emit_binop(c, SpvOpINotEqual, c->t_bool, rd_op_u32_lo64(c, in->src0, in->literal), const_u32(c, 0)));
            }
            else if (in->dst < MAX_SGPRS - 1)
            {
                UINT32 lo = rd_op_u32_lo64(c, in->src0, in->literal);
                UINT32 hi = rd_op_u32_hi(c, in->src0, in->literal);
                wr_s_pair(c, in->dst, lo, hi);
                if (in->src0 < MAX_SGPRS)
                {
                    c->prov[in->dst] = c->prov[in->src0];
                    c->s_rsrc1_bits[in->dst] = c->s_rsrc1_bits[in->src0];
                    if (in->src0 + 1 < MAX_SGPRS) c->s_rsrc1_bits[in->dst + 1] = c->s_rsrc1_bits[in->src0 + 1];
                }
            }
            break;
        case 0x05u: /* s_cmov_b32 */
            r = emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->scc_var),
                    rd_op_u32(c, in->src0, in->literal), rd_s_u32(c, in->dst));
            wr_s_u32(c, in->dst, r);
            if (in->dst < MAX_SGPRS && in->src0 < MAX_SGPRS && c->prov[in->src0].kind != PROV_NONE
                    && c->prov[in->dst].kind == PROV_NONE)
                copy_sgpr_prov(c, in->dst, in->src0);
            break;
        case 0x06u: /* s_cmov_b64 */
        {
            UINT32 cond = emit_load(c, c->t_bool, c->scc_var);
            UINT32 lo = emit_triop(c, SpvOpSelect, c->t_u32, cond,
                    rd_op_u32_lo64(c, in->src0, in->literal), rd_op_u32(c, in->dst, 0));
            UINT32 hi = emit_triop(c, SpvOpSelect, c->t_u32, cond,
                    rd_op_u32_hi(c, in->src0, in->literal), rd_op_u32_hi(c, in->dst, 0));
            wr_s_pair(c, in->dst, lo, hi);
            if (in->dst < MAX_SGPRS && in->src0 < MAX_SGPRS && c->prov[in->src0].kind != PROV_NONE
                    && c->prov[in->dst].kind == PROV_NONE)
                copy_sgpr_prov(c, in->dst, in->src0);
            break;
        }
        case 0x07u: /* s_not_b32 */
            r = emit_unop(c, SpvOpNot, c->t_u32, rd_op_u32(c, in->src0, in->literal));
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c))
            {
                if (c->cs_mask_mode) emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
                else set_scc_any_nz(c, r);
            }
            break;
        case 0x08u: /* s_not_b64 */
            if (c->cs_mask_mode)
            {
                UINT32 lo = emit_unop(c, SpvOpNot, c->t_u32, rd_op_u32_lo64(c, in->src0, in->literal));
                UINT32 hi = emit_unop(c, SpvOpNot, c->t_u32, rd_op_u32_hi(c, in->src0, in->literal));
                wr_s_pair(c, in->dst, lo, hi);
                if (cur_scc_live(c))
                    emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool,
                            c->w64_folded ? emit_binop(c, SpvOpBitwiseOr, c->t_u32, lo, hi) : lo, const_u32(c, 0)));
            }
            else
            {
                r = emit_unop(c, SpvOpNot, c->t_u32, rd_op_u32_lo64(c, in->src0, in->literal));
                wr_s_u32(c, in->dst, r);
                set_scc_any_nz(c, r);
            }
            break;
        case 0x09u: case 0x0au: /* s_wqm_b32 / s_wqm_b64 (Whole Quad Mode) */
            if (c->cs_mask_mode)
            {
                a = in->op == 0x0au ? rd_op_u32_lo64(c, in->src0, in->literal) : rd_op_u32(c, in->src0, in->literal);
                if (in->op == 0x0au)
                {
                    UINT32 hi = rd_op_u32_hi(c, in->src0, in->literal);
                    wr_s_pair(c, in->dst, a, hi);
                    if (cur_scc_live(c))
                        emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool,
                                c->w64_folded ? emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, hi) : a, const_u32(c, 0)));
                }
                else
                {
                    wr_s_u32(c, in->dst, a);
                    if (cur_scc_live(c))
                        emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, a, const_u32(c, 0)));
                }
            }
            else
            {
                if (in->dst != GFX10_OP_EXEC_LO)
                    wr_s_u32(c, in->dst, in->op == 0x0au
                            ? rd_op_u32_lo64(c, in->src0, in->literal) : rd_op_u32(c, in->src0, in->literal));
                if (cur_scc_live(c))
                    emit_store(c, c->scc_var, c->c_true);
            }
            break;
        case 0x0bu: /* s_brev_b32 */
        {
            UINT32 imm_v = 0;
            bool has_c = false;
            if (in->src0 < MAX_SGPRS)
            {
                has_c = c->s_const_valid[in->src0];
                imm_v = c->s_rsrc1_bits[in->src0];
            }
            else
                has_c = eval_imm_u32(in->src0, in->literal, &imm_v);
            wr_s_u32(c, in->dst, emit_unop(c, SpvOpBitReverse, c->t_u32, rd_op_u32(c, in->src0, in->literal)));
            if (in->dst < MAX_SGPRS && has_c)
            {
                UINT32 rev = 0, bi;
                for (bi = 0; bi < 32u; ++bi)
                    if (imm_v & (1u << bi)) rev |= (1u << (31u - bi));
                c->s_rsrc1_bits[in->dst] = rev;
                c->s_const_valid[in->dst] = true;
            }
            break;
        }
        case 0x0fu: /* s_bcnt1_i32_b32 */
            r = emit_unop(c, SpvOpBitCount, c->t_u32, rd_op_u32(c, in->src0, in->literal));
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x10u: /* s_bcnt1_i32_b64 */
        {
            UINT32 lo = emit_unop(c, SpvOpBitCount, c->t_u32, rd_op_u32_lo64(c, in->src0, in->literal));
            UINT32 hi = emit_unop(c, SpvOpBitCount, c->t_u32, rd_op_u32_hi(c, in->src0, in->literal));
            r = emit_binop(c, SpvOpIAdd, c->t_u32, lo, hi);
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        }
        case 0x13u: /* s_ff1_i32_b32 */
            wr_s_u32(c, in->dst, emit_glsl1(c, GLSLstd450FindILsb, c->t_u32, rd_op_u32(c, in->src0, in->literal)));
            break;
        case 0x14u: /* s_ff1_i32_b64 */
        {
            UINT32 fl = emit_glsl1(c, GLSLstd450FindILsb, c->t_u32, rd_op_u32_lo64(c, in->src0, in->literal));
            UINT32 fh = emit_glsl1(c, GLSLstd450FindILsb, c->t_u32, rd_op_u32_hi(c, in->src0, in->literal));
            UINT32 hi_ok = emit_binop(c, SpvOpINotEqual, c->t_bool, fh, const_u32(c, 0xffffffffu));
            UINT32 hi_pos = emit_triop(c, SpvOpSelect, c->t_u32, hi_ok,
                    emit_binop(c, SpvOpIAdd, c->t_u32, fh, const_u32(c, 32)), const_u32(c, 0xffffffffu));
            UINT32 lo_ok = emit_binop(c, SpvOpINotEqual, c->t_bool, fl, const_u32(c, 0xffffffffu));
            wr_s_u32(c, in->dst, emit_triop(c, SpvOpSelect, c->t_u32, lo_ok, fl, hi_pos));
            break;
        }
        case 0x15u: /* s_flbit_i32_b32 (leading zero count: 31 - FindUMsb, or -1 if 0) */
        {
            UINT32 msb = emit_glsl1(c, GLSLstd450FindUMsb, c->t_u32, rd_op_u32(c, in->src0, in->literal));
            UINT32 ok = emit_binop(c, SpvOpINotEqual, c->t_bool, msb, const_u32(c, 0xffffffffu));
            wr_s_u32(c, in->dst, emit_triop(c, SpvOpSelect, c->t_u32, ok,
                    emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 31), msb), const_u32(c, 0xffffffffu)));
            break;
        }
        case 0x16u: /* s_flbit_i32_b64 (leading zero count from bit 63 down) */
        {
            UINT32 mh = emit_glsl1(c, GLSLstd450FindUMsb, c->t_u32, rd_op_u32_hi(c, in->src0, in->literal));
            UINT32 ml = emit_glsl1(c, GLSLstd450FindUMsb, c->t_u32, rd_op_u32_lo64(c, in->src0, in->literal));
            UINT32 hi_ok = emit_binop(c, SpvOpINotEqual, c->t_bool, mh, const_u32(c, 0xffffffffu));
            UINT32 lo_ok = emit_binop(c, SpvOpINotEqual, c->t_bool, ml, const_u32(c, 0xffffffffu));
            UINT32 lo_res = emit_triop(c, SpvOpSelect, c->t_u32, lo_ok,
                    emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 63), ml), const_u32(c, 0xffffffffu));
            wr_s_u32(c, in->dst, emit_triop(c, SpvOpSelect, c->t_u32, hi_ok,
                    emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 31), mh), lo_res));
            break;
        }
        case 0x17u: /* s_flbit_i32 (leading sign-bit count: 31 - FindSMsb, or -1 if 0 or -1) */
        {
            UINT32 msb = emit_bitcast(c, c->t_u32, emit_glsl1(c, GLSLstd450FindSMsb, c->t_i32,
                    emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal))));
            UINT32 ok = emit_binop(c, SpvOpINotEqual, c->t_bool, msb, const_u32(c, 0xffffffffu));
            wr_s_u32(c, in->dst, emit_triop(c, SpvOpSelect, c->t_u32, ok,
                    emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 31), msb), const_u32(c, 0xffffffffu)));
            break;
        }
        case 0x19u: /* s_sext_i32_i8 */
            wr_s_u32(c, in->dst, emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                    emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal)), const_u32(c, 0), const_u32(c, 8))));
            break;
        case 0x1au: /* s_sext_i32_i16 */
            wr_s_u32(c, in->dst, emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                    emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal)), const_u32(c, 0), const_u32(c, 16))));
            break;
        case 0x1bu: /* s_bitset0_b32 */
        {
            UINT32 bit_imm = 0;
            a = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1),
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), const_u32(c, 31)));
            wr_s_u32(c, in->dst, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_s_u32(c, in->dst), emit_unop(c, SpvOpNot, c->t_u32, a)));
            if (in->dst < MAX_SGPRS && eval_imm_u32(in->src0, in->literal, &bit_imm))
                c->s_rsrc1_bits[in->dst] &= ~(1u << (bit_imm & 31u));
            break;
        }
        case 0x1du: /* s_bitset1_b32 */
        {
            UINT32 bit_imm = 0;
            a = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1),
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), const_u32(c, 31)));
            wr_s_u32(c, in->dst, emit_binop(c, SpvOpBitwiseOr, c->t_u32, rd_s_u32(c, in->dst), a));
            if (in->dst < MAX_SGPRS && eval_imm_u32(in->src0, in->literal, &bit_imm))
                c->s_rsrc1_bits[in->dst] |= (1u << (bit_imm & 31u));
            break;
        }
        case 0x1fu: /* s_getpc_b64: returns byte offset of next instruction in shader code */
            if (in->dst < MAX_SGPRS)
            {
                wr_s_u32(c, in->dst, const_u32(c, (in->pc_dword + in->size_dwords) * 4u));
                if (in->dst + 1 < MAX_SGPRS)
                {
                    wr_s_u32(c, in->dst + 1, const_u32(c, 0));
                    memset(&c->prov[in->dst + 1], 0, sizeof(c->prov[in->dst + 1]));
                }
                memset(&c->prov[in->dst], 0, sizeof(c->prov[in->dst]));
                c->prov[in->dst].kind = PROV_CODE_PC;
                c->prov[in->dst].has_addr_offset = true;
            }
            break;
        case 0x20u: case 0x21u: /* s_setpc_b64 / s_swappc_b64 (VS fetch shader stub) */
            note_gap(c, c->prog->stage == XS_STAGE_VS ? XS_GAP_APPROX : XS_GAP_STUB, GFX10_ENC_SOP1, in->op);
            break;
        case 0x34u: /* s_abs_i32 */
            a = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal));
            wr_s_u32(c, in->dst, emit_bitcast(c, c->t_u32, emit_glsl1(c, GLSLstd450SAbs, c->t_i32, a)));
            break;
        case 0x24u: case 0x3cu: /* s_and_saveexec_b64 / b32 */
        case 0x25u: case 0x3du: /* s_or_saveexec_b64 / b32 */
        case 0x26u: case 0x3eu: /* s_xor_saveexec_b64 / b32 */
        case 0x27u: case 0x3fu: /* s_andn2_saveexec_b64 / b32 */
        case 0x28u: case 0x40u: /* s_orn2_saveexec_b64 / b32 */
        case 0x29u: case 0x41u: /* s_nand_saveexec_b64 / b32 */
        case 0x2au: case 0x42u: /* s_nor_saveexec_b64 / b32 */
        case 0x2bu: case 0x43u: /* s_xnor_saveexec_b64 / b32 */
        case 0x37u: case 0x44u: /* s_andn1_saveexec_b64 / b32 */
        case 0x38u: case 0x45u: /* s_orn1_saveexec_b64 / b32 */
        case 0x39u: case 0x46u: /* s_andn1_wrexec_b64 / b32 */
        case 0x3au: case 0x47u: /* s_andn2_wrexec_b64 / b32 */
        {
            bool is_wrexec = (in->op == 0x39u || in->op == 0x3au || in->op == 0x46u || in->op == 0x47u);
            bool is_b64 = in->op <= 0x3au;
            if (c->cs_mask_mode)
            {
                UINT32 old_lo = emit_load(c, c->t_u32, c->exec_lo_var);
                UINT32 src_lo = is_b64 ? rd_op_u32_lo64(c, in->src0, in->literal) : rd_op_u32(c, in->src0, in->literal);
                UINT32 old_hi = (is_b64 && c->w64_folded) ? emit_load(c, c->t_u32, c->exec_hi_var) : const_u32(c, 0);
                UINT32 src_hi = (is_b64 && c->w64_folded) ? rd_op_u32_hi(c, in->src0, in->literal) : const_u32(c, 0);
                UINT32 new_lo, new_hi = const_u32(c, 0);
                int k;
                for (k = 0; k < ((is_b64 && c->w64_folded) ? 2 : 1); ++k)
                {
                    UINT32 sv = k ? src_hi : src_lo;
                    UINT32 ov = k ? old_hi : old_lo;
                    UINT32 nv;
                    if (in->op == 0x24u || in->op == 0x3cu)
                        nv = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, sv, ov);
                    else if (in->op == 0x25u || in->op == 0x3du)
                        nv = emit_binop(c, SpvOpBitwiseOr, c->t_u32, sv, ov);
                    else if (in->op == 0x26u || in->op == 0x3eu)
                        nv = emit_binop(c, SpvOpBitwiseXor, c->t_u32, sv, ov);
                    else if (in->op == 0x27u || in->op == 0x3fu || in->op == 0x3au || in->op == 0x47u) /* src & ~exec */
                        nv = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, sv, emit_unop(c, SpvOpNot, c->t_u32, ov));
                    else if (in->op == 0x28u || in->op == 0x40u) /* src | ~exec */
                        nv = emit_binop(c, SpvOpBitwiseOr, c->t_u32, sv, emit_unop(c, SpvOpNot, c->t_u32, ov));
                    else if (in->op == 0x29u || in->op == 0x41u) /* ~(src & exec) */
                        nv = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, sv, ov));
                    else if (in->op == 0x2au || in->op == 0x42u) /* ~(src | exec) */
                        nv = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpBitwiseOr, c->t_u32, sv, ov));
                    else if (in->op == 0x2bu || in->op == 0x43u) /* ~(src ^ exec) */
                        nv = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpBitwiseXor, c->t_u32, sv, ov));
                    else if (in->op == 0x37u || in->op == 0x44u || in->op == 0x39u || in->op == 0x46u) /* ~src & exec */
                        nv = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_unop(c, SpvOpNot, c->t_u32, sv), ov);
                    else /* ~src | exec */
                        nv = emit_binop(c, SpvOpBitwiseOr, c->t_u32, emit_unop(c, SpvOpNot, c->t_u32, sv), ov);
                    if (k) new_hi = nv; else new_lo = nv;
                }
                if (is_b64)
                {
                    wr_s_pair(c, in->dst, is_wrexec ? new_lo : old_lo, is_wrexec ? new_hi : old_hi);
                    set_exec_lo_var(c, new_lo);
                    if (c->w64_folded) set_exec_hi_var(c, new_hi);
                    if (cur_scc_live(c))
                        emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool,
                                c->w64_folded ? emit_binop(c, SpvOpBitwiseOr, c->t_u32, new_lo, new_hi) : new_lo,
                                const_u32(c, 0)));
                }
                else
                {
                    wr_s_u32(c, in->dst, is_wrexec ? new_lo : old_lo);
                    set_exec_lo_var(c, new_lo);
                    if (cur_scc_live(c))
                        emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, new_lo, const_u32(c, 0)));
                }
                break;
            }
            {
                UINT32 old_ex = emit_load(c, c->t_bool, c->exec_var);
                UINT32 src_b = (in->src0 == GFX10_OP_VCC_LO)
                        ? emit_load(c, c->t_bool, c->vcc_var)
                        : emit_binop(c, SpvOpINotEqual, c->t_bool,
                                is_b64 ? rd_op_u32_lo64(c, in->src0, in->literal) : rd_op_u32(c, in->src0, in->literal),
                                const_u32(c, 0));
                UINT32 not_src = emit_unop(c, SpvOpLogicalNot, c->t_bool, src_b);
                UINT32 not_old = emit_unop(c, SpvOpLogicalNot, c->t_bool, old_ex);
                UINT32 new_ex = old_ex;

                if (in->op == 0x24u || in->op == 0x3cu)
                    new_ex = emit_binop(c, SpvOpLogicalAnd, c->t_bool, src_b, old_ex);
                else if (in->op == 0x25u || in->op == 0x3du)
                    new_ex = emit_binop(c, SpvOpLogicalOr, c->t_bool, src_b, old_ex);
                else if (in->op == 0x26u || in->op == 0x3eu)
                    new_ex = emit_binop(c, SpvOpLogicalNotEqual, c->t_bool, src_b, old_ex);
                else if (in->op == 0x27u || in->op == 0x3fu || in->op == 0x3au || in->op == 0x47u) /* andn2: src & ~exec */
                    new_ex = emit_binop(c, SpvOpLogicalAnd, c->t_bool, src_b, not_old);
                else if (in->op == 0x28u || in->op == 0x40u) /* orn2: src | ~exec */
                    new_ex = emit_binop(c, SpvOpLogicalOr, c->t_bool, src_b, not_old);
                else if (in->op == 0x29u || in->op == 0x41u) /* nand: ~(src & exec) */
                    new_ex = emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_binop(c, SpvOpLogicalAnd, c->t_bool, src_b, old_ex));
                else if (in->op == 0x2au || in->op == 0x42u) /* nor: ~(src | exec) */
                    new_ex = emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_binop(c, SpvOpLogicalOr, c->t_bool, src_b, old_ex));
                else if (in->op == 0x2bu || in->op == 0x43u) /* xnor: src == exec */
                    new_ex = emit_binop(c, SpvOpLogicalEqual, c->t_bool, src_b, old_ex);
                else if (in->op == 0x37u || in->op == 0x44u || in->op == 0x39u || in->op == 0x46u) /* andn1: ~src & exec */
                    new_ex = emit_binop(c, SpvOpLogicalAnd, c->t_bool, not_src, old_ex);
                else /* 0x38, 0x45: orn1: ~src | exec */
                    new_ex = emit_binop(c, SpvOpLogicalOr, c->t_bool, not_src, old_ex);

                wr_s_u32(c, in->dst, emit_triop(c, SpvOpSelect, c->t_u32,
                        is_wrexec ? new_ex : old_ex, const_u32(c, 0xffffffffu), const_u32(c, 0)));
                set_exec_and_scc(c, new_ex);
                break;
            }
        }
        default:
            note_unhandled_op(c, GFX10_ENC_SOP1, in->op);
            break;
        }
        break;

    case GFX10_ENC_SOP2:
    {
        bool wide = in->op == 0x0bu || (in->op >= 0x0fu && in->op <= 0x1du && (in->op & 1u));
        if (in->dst < MAX_SGPRS)
            c->dbg_s_wr_info[in->dst] = ((UINT32)in->enc << 24) | ((UINT32)in->op << 12) | (in->src0 & 0xfffu);
        a = wide || in->op == 0x1fu || in->op == 0x21u
                ? rd_op_u32_lo64(c, in->src0, in->literal) : rd_op_u32(c, in->src0, in->literal);
        b = wide ? rd_op_u32_lo64(c, in->src1, in->literal) : rd_op_u32(c, in->src1, in->literal);
        switch (in->op)
        {
        case 0x00u: /* s_add_u32 */
            r = emit_binop(c, SpvOpIAdd, c->t_u32, a, b);
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpULessThan, c->t_bool, r, a));
            propagate_addr_prov(c, in->dst, in->src0, in->src1, in->literal);
            break;
        case 0x01u: /* s_sub_u32 */
            r = emit_binop(c, SpvOpISub, c->t_u32, a, b);
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpUGreaterThan, c->t_bool, b, a));
            break;
        case 0x02u: case 0x03u: /* s_add_i32 / s_sub_i32 */
        {
            bool sub = in->op == 0x03u;
            r = emit_binop(c, sub ? SpvOpISub : SpvOpIAdd, c->t_u32, a, b);
            wr_s_u32(c, in->dst, r);
            set_scc_signed_overflow(c, a, b, r, sub);
            if (!sub) propagate_addr_prov(c, in->dst, in->src0, in->src1, in->literal);
            break;
        }
        case 0x04u: /* s_addc_u32 */
        {
            UINT32 sum = emit_binop(c, SpvOpIAdd, c->t_u32, a, b);
            d = emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->scc_var), const_u32(c, 1), const_u32(c, 0));
            r = emit_binop(c, SpvOpIAdd, c->t_u32, sum, d);
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c))
            {
                UINT32 carry = emit_binop(c, SpvOpULessThan, c->t_bool, sum, a);
                emit_store(c, c->scc_var, emit_binop(c, SpvOpLogicalOr, c->t_bool, carry,
                        emit_binop(c, SpvOpULessThan, c->t_bool, r, sum)));
            }
            break;
        }
        case 0x05u: /* s_subb_u32 */
        {
            UINT32 diff = emit_binop(c, SpvOpISub, c->t_u32, a, b);
            d = emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->scc_var), const_u32(c, 1), const_u32(c, 0));
            r = emit_binop(c, SpvOpISub, c->t_u32, diff, d);
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c))
            {
                UINT32 borrow = emit_binop(c, SpvOpULessThan, c->t_bool, a, b);
                emit_store(c, c->scc_var, emit_binop(c, SpvOpLogicalOr, c->t_bool, borrow,
                        emit_binop(c, SpvOpULessThan, c->t_bool, diff, d)));
            }
            break;
        }
        case 0x06u: /* s_min_i32: SCC = (a < b) */
        {
            UINT32 ia = emit_bitcast(c, c->t_i32, a), ib = emit_bitcast(c, c->t_i32, b);
            wr_s_u32(c, in->dst, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMin, c->t_i32, ia, ib)));
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpSLessThan, c->t_bool, ia, ib));
            break;
        }
        case 0x07u: /* s_min_u32: SCC = (a < b) */
            wr_s_u32(c, in->dst, emit_glsl2(c, GLSLstd450UMin, c->t_u32, a, b));
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpULessThan, c->t_bool, a, b));
            break;
        case 0x08u: /* s_max_i32: SCC = (a > b) */
        {
            UINT32 ia = emit_bitcast(c, c->t_i32, a), ib = emit_bitcast(c, c->t_i32, b);
            wr_s_u32(c, in->dst, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMax, c->t_i32, ia, ib)));
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpSGreaterThan, c->t_bool, ia, ib));
            break;
        }
        case 0x09u: /* s_max_u32: SCC = (a > b) */
            wr_s_u32(c, in->dst, emit_glsl2(c, GLSLstd450UMax, c->t_u32, a, b));
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpUGreaterThan, c->t_bool, a, b));
            break;
        case 0x0au: /* s_cselect_b32 */
            wr_s_u32(c, in->dst, emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->scc_var), a, b));
            if (in->dst < MAX_SGPRS)
            {
                if (in->src0 < MAX_SGPRS && c->prov[in->src0].kind != PROV_NONE)
                    copy_sgpr_prov(c, in->dst, in->src0);
                else if (in->src1 < MAX_SGPRS && c->prov[in->src1].kind != PROV_NONE)
                    copy_sgpr_prov(c, in->dst, in->src1);
            }
            break;
        case 0x0bu: /* s_cselect_b64 */
            if (c->cs_mask_mode)
            {
                UINT32 cond = emit_load(c, c->t_bool, c->scc_var);
                UINT32 a_hi = rd_op_u32_hi(c, in->src0, in->literal);
                UINT32 b_hi = rd_op_u32_hi(c, in->src1, in->literal);
                wr_s_pair(c, in->dst,
                        emit_triop(c, SpvOpSelect, c->t_u32, cond, a, b),
                        emit_triop(c, SpvOpSelect, c->t_u32, cond, a_hi, b_hi));
            }
            else
                wr_s_u32(c, in->dst, emit_triop(c, SpvOpSelect, c->t_u32, emit_load(c, c->t_bool, c->scc_var), a, b));
            if (in->dst < MAX_SGPRS)
            {
                if (in->src0 < MAX_SGPRS && c->prov[in->src0].kind != PROV_NONE)
                    copy_sgpr_prov(c, in->dst, in->src0);
                else if (in->src1 < MAX_SGPRS && c->prov[in->src1].kind != PROV_NONE)
                    copy_sgpr_prov(c, in->dst, in->src1);
            }
            break;
        case 0x0eu: case 0x0fu: /* s_and_b32 / b64 */
        case 0x10u: case 0x11u: /* s_or_b32 / b64 */
        case 0x12u: case 0x13u: /* s_xor_b32 / b64 */
        case 0x14u: case 0x15u: /* s_andn2_b32 / b64: dst = src0 & ~src1 */
        case 0x16u: case 0x17u: /* s_orn2_b32 / b64 */
        case 0x18u: case 0x19u: /* s_nand_b32 / b64 */
        case 0x1au: case 0x1bu: /* s_nor_b32 / b64 */
        case 0x1cu: case 0x1du: /* s_xnor_b32 / b64 */
        {
            if (c->cs_mask_mode)
            {
                bool is_b64 = !!(in->op & 1u);
                UINT32 op_base = in->op & ~1u;
                UINT32 a_hi = is_b64 ? rd_op_u32_hi(c, in->src0, in->literal) : const_u32(c, 0);
                UINT32 b_hi = is_b64 ? rd_op_u32_hi(c, in->src1, in->literal) : const_u32(c, 0);
                UINT32 r_lo = const_u32(c, 0), r_hi = const_u32(c, 0);
                int k;
                for (k = 0; k < (is_b64 ? 2 : 1); ++k)
                {
                    UINT32 av = k ? a_hi : a;
                    UINT32 bv = k ? b_hi : b;
                    UINT32 rv;
                    if (op_base == 0x0eu) rv = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, av, bv);
                    else if (op_base == 0x10u) rv = emit_binop(c, SpvOpBitwiseOr, c->t_u32, av, bv);
                    else if (op_base == 0x12u) rv = emit_binop(c, SpvOpBitwiseXor, c->t_u32, av, bv);
                    else if (op_base == 0x14u) rv = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, av, emit_unop(c, SpvOpNot, c->t_u32, bv));
                    else if (op_base == 0x16u) rv = emit_binop(c, SpvOpBitwiseOr, c->t_u32, av, emit_unop(c, SpvOpNot, c->t_u32, bv));
                    else if (op_base == 0x18u) rv = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, av, bv));
                    else if (op_base == 0x1au) rv = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpBitwiseOr, c->t_u32, av, bv));
                    else rv = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpBitwiseXor, c->t_u32, av, bv));
                    if (k) r_hi = rv; else r_lo = rv;
                }
                if (is_b64)
                {
                    wr_s_pair(c, in->dst, r_lo, r_hi);
                    if (cur_scc_live(c))
                        emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool,
                                emit_binop(c, SpvOpBitwiseOr, c->t_u32, r_lo, r_hi), const_u32(c, 0)));
                }
                else
                {
                    wr_s_u32(c, in->dst, r_lo);
                    if (cur_scc_live(c))
                        emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r_lo, const_u32(c, 0)));
                    if (in->dst < MAX_SGPRS && (op_base == 0x0eu || op_base == 0x10u))
                    {
                        UINT32 imm_v = 0;
                        UINT32 b0 = (in->src0 < MAX_SGPRS) ? c->s_rsrc1_bits[in->src0] : 0u;
                        UINT32 b1 = (in->src1 < MAX_SGPRS) ? c->s_rsrc1_bits[in->src1] : 0u;
                        if (in->src0 < MAX_SGPRS && eval_imm_u32(in->src1, in->literal, &imm_v))
                        {
                            c->s_rsrc1_bits[in->dst] = (op_base == 0x10u) ? (b0 | imm_v) : (b0 & imm_v);
                            if (c->prov[in->src0].kind != PROV_NONE) copy_sgpr_prov(c, in->dst, in->src0);
                        }
                        else if (in->src1 < MAX_SGPRS && eval_imm_u32(in->src0, in->literal, &imm_v))
                        {
                            c->s_rsrc1_bits[in->dst] = (op_base == 0x10u) ? (b1 | imm_v) : (b1 & imm_v);
                            if (c->prov[in->src1].kind != PROV_NONE) copy_sgpr_prov(c, in->dst, in->src1);
                        }
                        else c->s_rsrc1_bits[in->dst] = (op_base == 0x10u) ? (b0 | b1) : (b0 & b1);
                    }
                }
                break;
            }
            if (in->dst == GFX10_OP_EXEC_LO && (in->op <= 0x15u))
            {
                UINT32 ba = emit_binop(c, SpvOpINotEqual, c->t_bool, a, const_u32(c, 0));
                UINT32 bb = emit_binop(c, SpvOpINotEqual, c->t_bool, b, const_u32(c, 0));
                UINT32 op_base = in->op & ~1u;
                if (op_base == 0x0eu) set_exec_and_scc(c, emit_binop(c, SpvOpLogicalAnd, c->t_bool, ba, bb));
                else if (op_base == 0x10u) set_exec_and_scc(c, emit_binop(c, SpvOpLogicalOr, c->t_bool, ba, bb));
                else if (op_base == 0x12u) set_exec_and_scc(c, emit_binop(c, SpvOpLogicalNotEqual, c->t_bool, ba, bb));
                else set_exec_and_scc(c, emit_binop(c, SpvOpLogicalAnd, c->t_bool, ba, emit_unop(c, SpvOpLogicalNot, c->t_bool, bb)));
            }
            else
            {
                UINT32 op_base = in->op & ~1u;
                if (op_base == 0x0eu) r = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, b);
                else if (op_base == 0x10u) r = emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, b);
                else if (op_base == 0x12u) r = emit_binop(c, SpvOpBitwiseXor, c->t_u32, a, b);
                else if (op_base == 0x14u) r = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, emit_unop(c, SpvOpNot, c->t_u32, b));
                else if (op_base == 0x16u) r = emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, emit_unop(c, SpvOpNot, c->t_u32, b));
                else if (op_base == 0x18u) r = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, b));
                else if (op_base == 0x1au) r = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, b));
                else r = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpBitwiseXor, c->t_u32, a, b));
                wr_s_u32(c, in->dst, r);
                set_scc_any_nz(c, r);
                if (in->dst < MAX_SGPRS && (op_base == 0x0eu || op_base == 0x10u))
                {
                    UINT32 imm_v = 0;
                    UINT32 b0 = (in->src0 < MAX_SGPRS) ? c->s_rsrc1_bits[in->src0] : 0u;
                    UINT32 b1 = (in->src1 < MAX_SGPRS) ? c->s_rsrc1_bits[in->src1] : 0u;
                    if (in->src0 < MAX_SGPRS && eval_imm_u32(in->src1, in->literal, &imm_v))
                    {
                        c->s_rsrc1_bits[in->dst] = (op_base == 0x10u) ? (b0 | imm_v) : (b0 & imm_v);
                        if (c->prov[in->src0].kind != PROV_NONE) copy_sgpr_prov(c, in->dst, in->src0);
                    }
                    else if (in->src1 < MAX_SGPRS && eval_imm_u32(in->src0, in->literal, &imm_v))
                    {
                        c->s_rsrc1_bits[in->dst] = (op_base == 0x10u) ? (b1 | imm_v) : (b1 & imm_v);
                        if (c->prov[in->src1].kind != PROV_NONE) copy_sgpr_prov(c, in->dst, in->src1);
                    }
                    else c->s_rsrc1_bits[in->dst] = (op_base == 0x10u) ? (b0 | b1) : (b0 & b1);
                }
            }
            break;
        }
        case 0x1eu: /* s_lshl_b32 */
            r = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, a, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31)));
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x1fu: /* s_lshl_b64 */
        {
            UINT32 hi = rd_op_u32_hi(c, in->src0, in->literal);
            UINT32 sh = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 63));
            UINT32 sh32 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, sh, const_u32(c, 31));
            UINT32 is_big = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, sh, const_u32(c, 32));
            UINT32 is_zero = emit_binop(c, SpvOpIEqual, c->t_bool, sh32, const_u32(c, 0));
            UINT32 inv = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 32), sh32), const_u32(c, 31));
            UINT32 lo_s = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, a, sh32);
            UINT32 hi_s = emit_triop(c, SpvOpSelect, c->t_u32, is_zero, hi,
                    emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, hi, sh32),
                            emit_binop(c, SpvOpShiftRightLogical, c->t_u32, a, inv)));
            UINT32 lo_r = emit_triop(c, SpvOpSelect, c->t_u32, is_big, const_u32(c, 0), lo_s);
            UINT32 hi_r = emit_triop(c, SpvOpSelect, c->t_u32, is_big, lo_s, hi_s);
            wr_s_pair(c, in->dst, lo_r, hi_r);
            if (cur_scc_live(c))
                emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool,
                        emit_binop(c, SpvOpBitwiseOr, c->t_u32, lo_r, hi_r), const_u32(c, 0)));
            break;
        }
        case 0x20u: /* s_lshr_b32 */
            r = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, a, emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31)));
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x21u: /* s_lshr_b64 */
        {
            UINT32 hi = rd_op_u32_hi(c, in->src0, in->literal);
            UINT32 sh = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 63));
            UINT32 sh32 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, sh, const_u32(c, 31));
            UINT32 is_big = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, sh, const_u32(c, 32));
            UINT32 is_zero = emit_binop(c, SpvOpIEqual, c->t_bool, sh32, const_u32(c, 0));
            UINT32 inv = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 32), sh32), const_u32(c, 31));
            UINT32 hi_s = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, hi, sh32);
            UINT32 lo_s = emit_triop(c, SpvOpSelect, c->t_u32, is_zero, a,
                    emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                            emit_binop(c, SpvOpShiftRightLogical, c->t_u32, a, sh32),
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, hi, inv)));
            UINT32 lo_r = emit_triop(c, SpvOpSelect, c->t_u32, is_big, hi_s, lo_s);
            UINT32 hi_r = emit_triop(c, SpvOpSelect, c->t_u32, is_big, const_u32(c, 0), hi_s);
            wr_s_pair(c, in->dst, lo_r, hi_r);
            if (cur_scc_live(c))
                emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool,
                        emit_binop(c, SpvOpBitwiseOr, c->t_u32, lo_r, hi_r), const_u32(c, 0)));
            break;
        }
        case 0x22u: /* s_ashr_i32 */
            r = emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32,
                    emit_bitcast(c, c->t_i32, a), emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31))));
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x23u: /* s_ashr_i64 */
        {
            UINT32 hi = rd_op_u32_hi(c, in->src0, in->literal);
            UINT32 sh = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 63));
            UINT32 sh32 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, sh, const_u32(c, 31));
            UINT32 is_big = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, sh, const_u32(c, 32));
            UINT32 is_zero = emit_binop(c, SpvOpIEqual, c->t_bool, sh32, const_u32(c, 0));
            UINT32 inv = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 32), sh32), const_u32(c, 31));
            UINT32 hi_s = emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32,
                    emit_bitcast(c, c->t_i32, hi), sh32));
            UINT32 sign = emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32,
                    emit_bitcast(c, c->t_i32, hi), const_u32(c, 31)));
            UINT32 lo_s = emit_triop(c, SpvOpSelect, c->t_u32, is_zero, a,
                    emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                            emit_binop(c, SpvOpShiftRightLogical, c->t_u32, a, sh32),
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, hi, inv)));
            UINT32 lo_r = emit_triop(c, SpvOpSelect, c->t_u32, is_big, hi_s, lo_s);
            UINT32 hi_r = emit_triop(c, SpvOpSelect, c->t_u32, is_big, sign, hi_s);
            wr_s_pair(c, in->dst, lo_r, hi_r);
            if (cur_scc_live(c))
                emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool,
                        emit_binop(c, SpvOpBitwiseOr, c->t_u32, lo_r, hi_r), const_u32(c, 0)));
            break;
        }
        case 0x24u: /* s_bfm_b32: ((1 << (src0 & 31)) - 1) << (src1 & 31) */
        {
            UINT32 cnt = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, const_u32(c, 31));
            UINT32 sh  = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31));
            UINT32 m   = emit_binop(c, SpvOpISub, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), cnt), const_u32(c, 1));
            wr_s_u32(c, in->dst, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, m, sh));
            break;
        }
        case 0x25u: /* s_bfm_b64: ((1 << (src0 & 63)) - 1) << (src1 & 63); width 0 is 0 */
        {
            UINT32 w = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, const_u32(c, 63));
            UINT32 o = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 63));
            UINT32 w_hi = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, w, const_u32(c, 32));
            UINT32 w_gt = emit_binop(c, SpvOpUGreaterThan, c->t_bool, w, const_u32(c, 32));
            UINT32 w_lo_cnt = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, w, const_u32(c, 31));
            UINT32 ones_lo = emit_binop(c, SpvOpISub, c->t_u32,
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), w_lo_cnt), const_u32(c, 1));
            UINT32 hi_cnt = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpISub, c->t_u32, w, const_u32(c, 32)), const_u32(c, 31));
            UINT32 ones_hi_raw = emit_binop(c, SpvOpISub, c->t_u32,
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), hi_cnt), const_u32(c, 1));
            UINT32 lo_ones = emit_triop(c, SpvOpSelect, c->t_u32, w_hi, const_u32(c, 0xffffffffu), ones_lo);
            UINT32 hi_ones = emit_triop(c, SpvOpSelect, c->t_u32, w_gt, ones_hi_raw, const_u32(c, 0));
            UINT32 o_hi = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, o, const_u32(c, 32));
            UINT32 o_nz = emit_binop(c, SpvOpINotEqual, c->t_bool, o, const_u32(c, 0));
            UINT32 o_lo = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, o, const_u32(c, 31));
            UINT32 inv_sel = emit_binop(c, SpvOpLogicalOr, c->t_bool, o_hi,
                    emit_unop(c, SpvOpLogicalNot, c->t_bool, o_nz));
            UINT32 inv = emit_triop(c, SpvOpSelect, c->t_u32, inv_sel, const_u32(c, 1),
                    emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 32), o));
            UINT32 moved_lo = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, lo_ones, o_lo);
            UINT32 carry = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, lo_ones, inv);
            UINT32 moved_hi = emit_binop(c, SpvOpBitwiseOr, c->t_u32, carry,
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, hi_ones, o_lo));
            UINT32 lo_lt = emit_triop(c, SpvOpSelect, c->t_u32, o_nz, moved_lo, lo_ones);
            UINT32 hi_lt = emit_triop(c, SpvOpSelect, c->t_u32, o_nz, moved_hi, hi_ones);
            UINT32 o_m32 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpISub, c->t_u32, o, const_u32(c, 32)), const_u32(c, 31));
            UINT32 hi_ge = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, lo_ones, o_m32);
            UINT32 lo = emit_triop(c, SpvOpSelect, c->t_u32, o_hi, const_u32(c, 0), lo_lt);
            UINT32 hi = emit_triop(c, SpvOpSelect, c->t_u32, o_hi, hi_ge, hi_lt);

            wr_s_pair(c, in->dst, lo, hi);
            break;
        }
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
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        }
        case 0x28u: /* s_bfe_i32 */
        {
            UINT32 off = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31));
            UINT32 wid = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpShiftRightLogical, c->t_u32, b, const_u32(c, 16)), const_u32(c, 127));
            r = emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, emit_bitcast(c, c->t_i32, a), off, wid));
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        }
        case 0x2cu: /* s_absdiff_i32 */
            r = emit_bitcast(c, c->t_u32, emit_glsl1(c, GLSLstd450SAbs, c->t_i32,
                    emit_binop(c, SpvOpISub, c->t_i32, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))));
            wr_s_u32(c, in->dst, r);
            if (cur_scc_live(c)) emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x2eu: case 0x2fu: case 0x30u: case 0x31u: /* s_lshl{1,2,3,4}_add_u32 */
        {
            UINT32 sh = (UINT32)(in->op - 0x2du);
            r = emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, a, const_u32(c, sh)), b);
            wr_s_u32(c, in->dst, r);
            propagate_addr_prov(c, in->dst, GFX10_OP_NULL, in->src1, in->literal);
            break;
        }
        case 0x32u: /* s_pack_ll_b32_b16 */
            wr_s_u32(c, in->dst, emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, const_u32(c, 0xffffu)),
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, b, const_u32(c, 16))));
            break;
        case 0x33u: /* s_pack_lh_b32_b16 */
            wr_s_u32(c, in->dst, emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a, const_u32(c, 0xffffu)),
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 0xffff0000u))));
            break;
        case 0x34u: /* s_pack_hh_b32_b16 */
            wr_s_u32(c, in->dst, emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                    emit_binop(c, SpvOpShiftRightLogical, c->t_u32, a, const_u32(c, 16)),
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 0xffff0000u))));
            break;
        case 0x35u: /* s_mul_hi_u32 */
        {
            UINT32 ext = emit_binop(c, SpvOpUMulExtended, c->t_st_u32x2, a, b);
            wr_s_u32(c, in->dst, emit_extract(c, c->t_u32, ext, 1));
            break;
        }
        case 0x36u: /* s_mul_hi_i32 */
        {
            UINT32 ext = emit_binop(c, SpvOpSMulExtended, c->t_st_i32x2,
                    emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b));
            wr_s_u32(c, in->dst, emit_bitcast(c, c->t_u32, emit_extract(c, c->t_i32, ext, 1)));
            break;
        }
        default:
            note_unhandled_op(c, GFX10_ENC_SOP2, in->op);
            break;
        }
        break;
    }

    case GFX10_ENC_SOPK:
        if (in->dst < MAX_SGPRS)
            c->dbg_s_wr_info[in->dst] = ((UINT32)in->enc << 24) | ((UINT32)in->op << 12) | ((UINT32)(UINT16)in->simm16 & 0xfffu);
        a = rd_s_u32(c, in->dst);
        b = const_u32(c, (UINT32)(INT32)in->simm16);
        switch (in->op)
        {
        case 0x00u: /* s_movk_i32 */
            wr_s_u32(c, in->dst, b);
            if (in->dst < MAX_SGPRS)
            {
                if (!c->is_multi_block)
                    memset(&c->prov[in->dst], 0, sizeof(c->prov[in->dst]));
                c->s_rsrc1_bits[in->dst] = (UINT32)(INT32)in->simm16;
                c->s_const_valid[in->dst] = true;
            }
            break;
        case 0x01u: break; /* s_version */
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
        case 0x0fu: /* s_addk_i32 */
            r = emit_binop(c, SpvOpIAdd, c->t_u32, a, b);
            wr_s_u32(c, in->dst, r);
            set_scc_signed_overflow(c, a, b, r, false);
            if (in->dst < MAX_SGPRS && is_addr_base_prov(c->prov[in->dst].kind))
            {
                c->prov[in->dst].has_addr_offset = true;
                c->prov[in->dst].static_byte_off += (INT32)in->simm16;
            }
            break;
        case 0x10u: wr_s_u32(c, in->dst, emit_binop(c, SpvOpIMul, c->t_u32, a, b)); break; /* s_mulk_i32 */
        case 0x17u: case 0x18u: case 0x19u: case 0x1au: break; /* s_waitcnt_* */
        case 0x13u: case 0x15u: /* s_setreg_b32 / s_setreg_imm32_b32: hardware mode writes are not modelled */
            note_gap(c, XS_GAP_APPROX, GFX10_ENC_SOPK, in->op | (((UINT32)in->simm16 & 0x3fu) << 8));
            break;
        case 0x12u: /* s_getreg_b32: destination SGPR left stale */
            note_gap(c, XS_GAP_UNHANDLED, GFX10_ENC_SOPK, in->op | (((UINT32)in->simm16 & 0x3fu) << 8));
            break;
        default: note_unhandled_op(c, GFX10_ENC_SOPK, in->op); break;
        }
        break;

    case GFX10_ENC_SOPC:
    {
        bool pair_compare = in->op == 0x12u || in->op == 0x13u;
        if (!cur_scc_live(c) && (in->op <= 0x0fu || in->op == 0x12u || in->op == 0x13u))
            break;
        a = pair_compare || in->op == 0x0eu || in->op == 0x0fu
                ? rd_op_u32_lo64(c, in->src0, in->literal) : rd_op_u32(c, in->src0, in->literal);
        b = pair_compare ? rd_op_u32_lo64(c, in->src1, in->literal) : rd_op_u32(c, in->src1, in->literal);
        switch (in->op)
        {
        case 0x00u: case 0x06u: /* s_cmp_eq_i32 / u32 */
            if (c->cs_mask_mode) emit_store(c, c->scc_var, emit_binop(c, SpvOpIEqual, c->t_bool, a, b));
            else set_scc_all_bool(c, emit_binop(c, SpvOpIEqual, c->t_bool, a, b));
            break;
        case 0x01u: case 0x07u: /* s_cmp_lg_i32 / u32 */
            if (c->cs_mask_mode) emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, a, b));
            else set_scc_any_bool(c, emit_binop(c, SpvOpINotEqual, c->t_bool, a, b));
            break;
        case 0x12u: /* s_cmp_eq_u64 (RDNA numbering; 0x10/0x11 were s_setvskip/s_set_gpr_idx_on on GCN) */
        {
            UINT32 eq_lo = emit_binop(c, SpvOpIEqual, c->t_bool, a, b);
            UINT32 eq_hi = emit_binop(c, SpvOpIEqual, c->t_bool,
                    rd_op_u32_hi(c, in->src0, in->literal), rd_op_u32_hi(c, in->src1, in->literal));
            UINT32 eq = emit_binop(c, SpvOpLogicalAnd, c->t_bool, eq_lo, eq_hi);
            if (c->cs_mask_mode) emit_store(c, c->scc_var, eq);
            else set_scc_all_bool(c, eq);
            break;
        }
        case 0x13u: /* s_cmp_lg_u64 */
        {
            UINT32 ne_lo = emit_binop(c, SpvOpINotEqual, c->t_bool, a, b);
            UINT32 ne_hi = emit_binop(c, SpvOpINotEqual, c->t_bool,
                    rd_op_u32_hi(c, in->src0, in->literal), rd_op_u32_hi(c, in->src1, in->literal));
            UINT32 ne = emit_binop(c, SpvOpLogicalOr, c->t_bool, ne_lo, ne_hi);
            if (c->cs_mask_mode) emit_store(c, c->scc_var, ne);
            else set_scc_any_bool(c, ne);
            break;
        }
        case 0x02u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSGreaterThan, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x03u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSGreaterThanEqual, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x04u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSLessThan, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x05u: emit_store(c, c->scc_var, emit_binop(c, SpvOpSLessThanEqual, c->t_bool, emit_bitcast(c, c->t_i32, a), emit_bitcast(c, c->t_i32, b))); break;
        case 0x08u: emit_store(c, c->scc_var, emit_binop(c, SpvOpUGreaterThan, c->t_bool, a, b)); break;
        case 0x09u: emit_store(c, c->scc_var, emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, a, b)); break;
        case 0x0au: emit_store(c, c->scc_var, emit_binop(c, SpvOpULessThan, c->t_bool, a, b)); break;
        case 0x0bu: emit_store(c, c->scc_var, emit_binop(c, SpvOpULessThanEqual, c->t_bool, a, b)); break;
        case 0x0cu: /* s_bitcmp0_b32: SCC = ((src0 & (1 << (src1 & 31))) == 0) */
            r = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a,
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31))));
            emit_store(c, c->scc_var, emit_binop(c, SpvOpIEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x0du: /* s_bitcmp1_b32: SCC = ((src0 & (1 << (src1 & 31))) != 0) */
            r = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, a,
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 31))));
            emit_store(c, c->scc_var, emit_binop(c, SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        case 0x0eu: /* s_bitcmp0_b64 */
        case 0x0fu: /* s_bitcmp1_b64 */
        {
            UINT32 a_hi = rd_op_u32_hi(c, in->src0, in->literal);
            UINT32 bit = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, b, const_u32(c, 63));
            UINT32 is_hi = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, bit, const_u32(c, 32));
            UINT32 word = emit_triop(c, SpvOpSelect, c->t_u32, is_hi, a_hi, a);
            UINT32 sh = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bit, const_u32(c, 31));
            r = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, word, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), sh));
            emit_store(c, c->scc_var, emit_binop(c, (in->op == 0x0eu) ? SpvOpIEqual : SpvOpINotEqual, c->t_bool, r, const_u32(c, 0)));
            break;
        }
        default: note_unhandled_op(c, GFX10_ENC_SOPC, in->op); break;
        }
        break;
    }

    case GFX10_ENC_SOPP:
        switch (in->op)
        {
        case 0x00u: case 0x01u: case 0x02u: case 0x04u: case 0x05u: case 0x06u: case 0x07u: case 0x08u:
        case 0x09u: case 0x0au: case 0x0cu: case 0x0eu: case 0x0fu: case 0x13u: case 0x14u: case 0x15u:
        case 0x16u: case 0x17u: case 0x18u: case 0x19u: case 0x1au: case 0x1bu: case 0x1eu: case 0x1fu:
        case 0x20u: case 0x21u: case 0x23u: case 0x28u:
            break; /* nop/endpgm/branches/barrier/waitcnt/sleep/prio/cache/perf/trace/prefetch/clause/depctr */
        case 0x10u: case 0x11u: /* s_sendmsg / s_sendmsghalt: only GS_ALLOC_REQ (9) is modelled */
            if ((in->simm16 & 0xf) != 9) note_gap(c, XS_GAP_APPROX, GFX10_ENC_SOPP, 0x1000u | (in->simm16 & 0xffu));
            break;
        case 0x24u: case 0x25u: /* s_round_mode / s_denorm_mode: float mode changes ignored */
            note_gap(c, XS_GAP_APPROX, GFX10_ENC_SOPP, in->op);
            break;
        default: /* s_sethalt, s_setkill, s_trap, ... */
            note_unhandled_op(c, GFX10_ENC_SOPP, in->op);
            break;
        }
        if (in->op == 0x0au) /* s_barrier */
        {
            /* In MeshEXT without LDS (or inside single-wave GS_ALLOC_REQ blocks), s_barrier
             * only synchronizes console allocation requests and would deadlock host workgroups! */
            if (c->prog->stage == XS_STAGE_MS && (!c->lds_var || c->cur_block_skip_barrier))
            {
                note_gap(c, XS_GAP_APPROX, GFX10_ENC_SOPP, 0x0au);
                break;
            }
            if ((c->prog->stage == XS_STAGE_CS && c->cs_host_threads > 0u && c->cs_host_threads <= 32u)
                    || (c->prog->stage == XS_STAGE_MS && c->ms_group_lanes > 0u && c->ms_group_lanes <= 32u))
            {
                /* Single host warp (including all 64-thread Wave64-folded shaders): subgroup sync + LDS fence */
                spv_op(&c->sec_body, SpvOpControlBarrier, 4);
                spv_put(&c->sec_body, const_u32(c, SpvScopeSubgroup));
                spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
                spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsWorkgroupMemoryMask | SpvMemorySemanticsAcquireReleaseMask));
                break;
            }
            if (c->is_multi_block && (c->prog->stage == XS_STAGE_CS || c->prog->stage == XS_STAGE_MS)
                    && !c->cur_block_guaranteed)
            {
                /* Defer to after the CFG block's merge label (paired with pre-barrier before the guard)
                 * so all warps (including early-exited ones) reach BAR.SYNC in lockstep and never deadlock! */
                c->cur_block_deferred_barrier = true;
                break;
            }
            spv_op(&c->sec_body, SpvOpControlBarrier, 4);
            spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
            spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
            spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsWorkgroupMemoryMask | SpvMemorySemanticsAcquireReleaseMask));
        }
        /* s_sendmsg(GS_ALLOC_REQ=9) in MeshEXT is satisfied uniformly at entry via OpSetMeshOutputsEXT */
        break;

    case GFX10_ENC_VOP1:
    {
        UINT16 s0 = in->src0;
        if (in->sdwa_valid && !in->dpp_mode && sdwa_generic())
        {
            emit_vop_sdwa(c, in, false);
            break;
        }
        if (in->dpp_mode) { prepare_dpp_src0(c, in); s0 = GFX10_OP_DPP_TEMP; }
        emit_vop1_core(c, in->op, in->dst - GFX10_OP_VGPR0, s0,
                in->literal, in->abs_mask, in->neg_mask, in->omod, in->clamp, 0, in);
        c->dpp_src0_val = 0; c->dpp_lane_mask = 0;
        break;
    }

    case GFX10_ENC_VOP2:
    {
        UINT16 s0 = in->src0;
        if (in->sdwa_valid && !in->dpp_mode && sdwa_generic())
        {
            emit_vop_sdwa(c, in, true);
            break;
        }
        if (in->dpp_mode) { prepare_dpp_src0(c, in); s0 = GFX10_OP_DPP_TEMP; }
        emit_vop2_core(c, in->op, in->dst - GFX10_OP_VGPR0, GFX10_OP_VCC_LO, s0, in->src1,
                GFX10_OP_VCC_LO, in->literal, in->abs_mask, in->neg_mask, in->omod, in->clamp, 0, in);
        c->dpp_src0_val = 0; c->dpp_lane_mask = 0;
        break;
    }

    case GFX10_ENC_VOPC:
        emit_vopc(c, in->op, in->dst, in->src0, in->src1, in->literal, in->abs_mask, in->neg_mask, 0, in);
        break;

    case GFX10_ENC_VOP3:
        if (in->op < 0x100u)
        {
            emit_vopc(c, in->op, in->dst, in->src0, in->src1, in->literal, in->abs_mask, in->neg_mask, in->op_sel, NULL);
        }
        else if (in->op < 0x140u)
        {
            emit_vop2_core(c, in->op - 0x100u, in->dst - GFX10_OP_VGPR0, in->sdst, in->src0, in->src1, in->src2,
                    in->literal, in->abs_mask, in->neg_mask, in->omod, in->clamp, in->op_sel, NULL);
        }
        else if (in->op >= 0x180u && in->op < 0x200u)
        {
            emit_vop1_core(c, in->op - 0x180u, in->dst - GFX10_OP_VGPR0, in->src0,
                    in->literal, in->abs_mask, in->neg_mask, in->omod, in->clamp, in->op_sel, NULL);
        }
        else
        {
            UINT16 dv = (in->dst >= GFX10_OP_VGPR0) ? (in->dst - GFX10_OP_VGPR0) : in->dst;
            switch (in->op)
            {
            case 0x140u: case 0x141u: case 0x14bu: /* v_mad_legacy_f32 / v_mad_f32 / v_fma_f32 */
            {
                UINT32 res_f;
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                if (in->op == 0x14bu)
                    res_f = emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fb, fc);
                else
                {
                    UINT32 prod = (in->op == 0x140u) ? emit_f32_mul_legacy(c, fa, fb) : emit_binop(c, SpvOpFMul, c->t_f32, fa, fb);
                    res_f = emit_binop(c, SpvOpFAdd, c->t_f32, prod, fc);
                }
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, res_f, in->omod, in->clamp));
                break;
            }
            case 0x142u: /* v_mad_i32_i24 */
                a = emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                        emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal)), const_u32(c, 0), const_u32(c, 24)));
                b = emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                        emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src1, in->literal)), const_u32(c, 0), const_u32(c, 24)));
                d = rd_op_u32(c, in->src2, in->literal);
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, a, b), d));
                break;
            case 0x143u: /* v_mad_u32_u24 */
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), const_u32(c, 0xffffffu));
                b = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 0xffffffu));
                d = rd_op_u32(c, in->src2, in->literal);
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, a, b), d));
                break;
            case 0x144u: /* v_cubeid_f32 */
            case 0x145u: /* v_cubesc_f32 */
            case 0x146u: /* v_cubetc_f32 */
            case 0x147u: /* v_cubema_f32 */
            {
                UINT32 fx = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                UINT32 fy = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                UINT32 fz = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                UINT32 ax = emit_glsl1(c, GLSLstd450FAbs, c->t_f32, fx);
                UINT32 ay = emit_glsl1(c, GLSLstd450FAbs, c->t_f32, fy);
                UINT32 az = emit_glsl1(c, GLSLstd450FAbs, c->t_f32, fz);
                UINT32 zmaj = emit_binop(c, SpvOpLogicalAnd, c->t_bool,
                        emit_binop(c, SpvOpFOrdGreaterThanEqual, c->t_bool, az, ax),
                        emit_binop(c, SpvOpFOrdGreaterThanEqual, c->t_bool, az, ay));
                UINT32 ymaj = emit_binop(c, SpvOpFOrdGreaterThanEqual, c->t_bool, ay, ax);
                UINT32 zf = const_f32_bits(c, 0);
                UINT32 res_f;
                if (in->op == 0x144u) /* cubeid */
                {
                    UINT32 nz = emit_binop(c, SpvOpFOrdLessThan, c->t_bool, fz, zf);
                    UINT32 ny = emit_binop(c, SpvOpFOrdLessThan, c->t_bool, fy, zf);
                    UINT32 nx = emit_binop(c, SpvOpFOrdLessThan, c->t_bool, fx, zf);
                    UINT32 vz = emit_triop(c, SpvOpSelect, c->t_f32, nz, const_f32_bits(c, 0x40a00000u), const_f32_bits(c, 0x40800000u)); /* 5 : 4 */
                    UINT32 vy = emit_triop(c, SpvOpSelect, c->t_f32, ny, const_f32_bits(c, 0x40400000u), const_f32_bits(c, 0x40000000u)); /* 3 : 2 */
                    UINT32 vx = emit_triop(c, SpvOpSelect, c->t_f32, nx, const_f32_bits(c, 0x3f800000u), const_f32_bits(c, 0x00000000u)); /* 1 : 0 */
                    res_f = emit_triop(c, SpvOpSelect, c->t_f32, zmaj, vz, emit_triop(c, SpvOpSelect, c->t_f32, ymaj, vy, vx));
                }
                else if (in->op == 0x145u) /* cubesc */
                {
                    UINT32 nz = emit_binop(c, SpvOpFOrdLessThan, c->t_bool, fz, zf);
                    UINT32 nx = emit_binop(c, SpvOpFOrdLessThan, c->t_bool, fx, zf);
                    UINT32 vz = emit_triop(c, SpvOpSelect, c->t_f32, nz, emit_unop(c, SpvOpFNegate, c->t_f32, fx), fx);
                    UINT32 vx = emit_triop(c, SpvOpSelect, c->t_f32, nx, fz, emit_unop(c, SpvOpFNegate, c->t_f32, fz));
                    res_f = emit_triop(c, SpvOpSelect, c->t_f32, zmaj, vz, emit_triop(c, SpvOpSelect, c->t_f32, ymaj, fx, vx));
                }
                else if (in->op == 0x146u) /* cubetc */
                {
                    UINT32 ny = emit_binop(c, SpvOpFOrdLessThan, c->t_bool, fy, zf);
                    UINT32 my = emit_unop(c, SpvOpFNegate, c->t_f32, fy);
                    UINT32 vy = emit_triop(c, SpvOpSelect, c->t_f32, ny, emit_unop(c, SpvOpFNegate, c->t_f32, fz), fz);
                    res_f = emit_triop(c, SpvOpSelect, c->t_f32, zmaj, my, emit_triop(c, SpvOpSelect, c->t_f32, ymaj, vy, my));
                }
                else /* 0x147: cubema = 2 * major */
                {
                    UINT32 maj = emit_triop(c, SpvOpSelect, c->t_f32, zmaj, fz, emit_triop(c, SpvOpSelect, c->t_f32, ymaj, fy, fx));
                    res_f = emit_binop(c, SpvOpFMul, c->t_f32, maj, const_f32_bits(c, 0x40000000u));
                }
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, res_f, in->omod, in->clamp));
                break;
            }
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
                v_code_pc_set(c->v_int_packed, dv, true);
                break;
            case 0x14eu: /* v_alignbit_b32: ((src0:src1) >> (src2 & 31)) */
            {
                UINT32 hi = rd_op_u32(c, in->src0, in->literal);
                UINT32 lo = rd_op_u32(c, in->src1, in->literal);
                UINT32 sh = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src2, in->literal), const_u32(c, 31));
                UINT32 is0 = emit_binop(c, SpvOpIEqual, c->t_bool, sh, const_u32(c, 0));
                UINT32 inv = emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 32), sh);
                UINT32 nz = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                        emit_binop(c, SpvOpShiftRightLogical, c->t_u32, lo, sh),
                        emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, hi, inv));
                wr_v_u32(c, dv, emit_triop(c, SpvOpSelect, c->t_u32, is0, lo, nz));
                break;
            }
            case 0x14fu: /* v_alignbyte_b32: ((src0:src1) >> ((src2 & 3) * 8)) */
            {
                UINT32 hi = rd_op_u32(c, in->src0, in->literal);
                UINT32 lo = rd_op_u32(c, in->src1, in->literal);
                UINT32 sh = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src2, in->literal), const_u32(c, 3)),
                        const_u32(c, 3));
                UINT32 is0 = emit_binop(c, SpvOpIEqual, c->t_bool, sh, const_u32(c, 0));
                UINT32 inv = emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 32), sh);
                UINT32 nz = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                        emit_binop(c, SpvOpShiftRightLogical, c->t_u32, lo, sh),
                        emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, hi, inv));
                wr_v_u32(c, dv, emit_triop(c, SpvOpSelect, c->t_u32, is0, lo, nz));
                break;
            }
            case 0x151u: /* v_min3_f32 */
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, emit_f32_min(c, emit_f32_min(c, fa, fb), fc), in->omod, in->clamp));
                break;
            case 0x152u: /* v_min3_i32 */
                a = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal));
                b = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src1, in->literal));
                d = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src2, in->literal));
                wr_v_u32(c, dv, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMin, c->t_i32,
                        emit_glsl2(c, GLSLstd450SMin, c->t_i32, a, b), d)));
                break;
            case 0x153u: /* v_min3_u32 */
                wr_v_u32(c, dv, emit_glsl2(c, GLSLstd450UMin, c->t_u32,
                        emit_glsl2(c, GLSLstd450UMin, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)),
                        rd_op_u32(c, in->src2, in->literal)));
                break;
            case 0x154u: /* v_max3_f32 */
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, emit_f32_max(c, emit_f32_max(c, fa, fb), fc), in->omod, in->clamp));
                break;
            case 0x155u: /* v_max3_i32 */
                a = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal));
                b = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src1, in->literal));
                d = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src2, in->literal));
                wr_v_u32(c, dv, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMax, c->t_i32,
                        emit_glsl2(c, GLSLstd450SMax, c->t_i32, a, b), d)));
                break;
            case 0x156u: /* v_max3_u32 */
                wr_v_u32(c, dv, emit_glsl2(c, GLSLstd450UMax, c->t_u32,
                        emit_glsl2(c, GLSLstd450UMax, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)),
                        rd_op_u32(c, in->src2, in->literal)));
                break;
            case 0x157u: /* v_med3_f32 */
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, emit_f32_med3(c, fa, fb, fc), in->omod, in->clamp));
                break;
            case 0x158u: /* v_med3_i32 */
                a = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal));
                b = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src1, in->literal));
                d = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src2, in->literal));
                wr_v_u32(c, dv, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMax, c->t_i32,
                        emit_glsl2(c, GLSLstd450SMin, c->t_i32, a, b),
                        emit_glsl2(c, GLSLstd450SMin, c->t_i32, emit_glsl2(c, GLSLstd450SMax, c->t_i32, a, b), d))));
                break;
            case 0x159u: /* v_med3_u32 */
                a = rd_op_u32(c, in->src0, in->literal);
                b = rd_op_u32(c, in->src1, in->literal);
                d = rd_op_u32(c, in->src2, in->literal);
                wr_v_u32(c, dv, emit_glsl2(c, GLSLstd450UMax, c->t_u32,
                        emit_glsl2(c, GLSLstd450UMin, c->t_u32, a, b),
                        emit_glsl2(c, GLSLstd450UMin, c->t_u32, emit_glsl2(c, GLSLstd450UMax, c->t_u32, a, b), d)));
                break;
            case 0x15eu: /* v_cvt_pk_u8_f32: round-to-nearest-even then saturate 0..255 into byte lane src1 of src2 */
            {
                UINT32 raw = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                UINT32 rnd = emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, raw);
                UINT32 cl = emit_f32_min(c, emit_f32_max(c, rnd, const_f32_bits(c, 0u)), const_f32_bits(c, 0x437f0000u));
                UINT32 u8v = emit_unop(c, SpvOpConvertFToU, c->t_u32, cl);
                UINT32 sh = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 3)),
                        const_u32(c, 3));
                UINT32 mask = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 0xffu), sh));
                UINT32 base = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src2, in->literal), mask);
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, base,
                        emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, u8v, sh)));
                v_code_pc_set(c->v_int_packed, dv, true);
                break;
            }
            case 0x15fu: /* v_div_fixup_f32 */
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, emit_div_fixup_f32(c, fa, fb, fc), in->omod, in->clamp));
                break;
            case 0x169u: case 0x16bu: /* v_mul_lo_u32 / i32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpIMul, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)));
                break;
            case 0x16au: /* v_mul_hi_u32 */
            {
                UINT32 ext = emit_binop(c, SpvOpUMulExtended, c->t_st_u32x2,
                        rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal));
                wr_v_u32(c, dv, emit_extract(c, c->t_u32, ext, 1));
                break;
            }
            case 0x16cu: /* v_mul_hi_i32 */
            {
                UINT32 ext = emit_binop(c, SpvOpSMulExtended, c->t_st_i32x2,
                        emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src0, in->literal)),
                        emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src1, in->literal)));
                wr_v_u32(c, dv, emit_bitcast(c, c->t_u32, emit_extract(c, c->t_i32, ext, 1)));
                break;
            }
            case 0x164u: /* v_add_f64 */
            case 0x165u: /* v_mul_f64 */
            case 0x166u: /* v_min_f64 */
            case 0x167u: /* v_max_f64 */
            {
                UINT32 t64 = ensure_f64_type(c);
                UINT32 da = rd_op_f64(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                UINT32 db = rd_op_f64(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                UINT32 dr;
                if (in->op == 0x164u) dr = emit_binop(c, SpvOpFAdd, t64, da, db);
                else if (in->op == 0x165u) dr = emit_binop(c, SpvOpFMul, t64, da, db);
                else if (in->op == 0x166u) dr = emit_glsl2(c, GLSLstd450FMin, t64, da, db);
                else dr = emit_glsl2(c, GLSLstd450FMax, t64, da, db);
                wr_v_f64(c, dv, dr);
                break;
            }
            case 0x16du: /* v_div_scale_f32: dst = src0, sdst = false */
                wr_v_f32(c, dv, rd_op_f32(c, in->src0, in->literal, false, false));
                if (cur_vcc_live(c)) wr_lane_flag(c, in->sdst, c->c_false);
                break;
            case 0x16fu: /* v_div_fmas_f32: fma(src0, src1, src2) */
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f32(c, in->src2, in->literal, !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fb, fc), in->omod, in->clamp));
                break;
            case 0x176u: /* v_mad_u64_u32: {v[dst],v[dst+1]} = (u64)src0 * src1 + {src2_lo, src2_hi}; sdst = carry */
            case 0x177u: /* v_mad_i64_i32 */
            {
                UINT32 m0 = rd_op_u32(c, in->src0, in->literal);
                UINT32 m1 = rd_op_u32(c, in->src1, in->literal);
                UINT32 c0 = rd_op_u32_lo64(c, in->src2, in->literal);
                UINT32 c1 = rd_op_u32_hi(c, in->src2, in->literal);
                UINT32 prod, plo, phi, slo, cy0, cy0_u, shi0, shi;
                if (in->op == 0x177u)
                {
                    prod = emit_binop(c, SpvOpSMulExtended, c->t_st_i32x2,
                            emit_bitcast(c, c->t_i32, m0), emit_bitcast(c, c->t_i32, m1));
                    plo = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_i32, prod, 0));
                    phi = emit_bitcast(c, c->t_u32, emit_extract(c, c->t_i32, prod, 1));
                }
                else
                {
                    prod = emit_binop(c, SpvOpUMulExtended, c->t_st_u32x2, m0, m1);
                    plo = emit_extract(c, c->t_u32, prod, 0);
                    phi = emit_extract(c, c->t_u32, prod, 1);
                }
                slo = emit_binop(c, SpvOpIAdd, c->t_u32, plo, c0);
                cy0 = emit_binop(c, SpvOpULessThan, c->t_bool, slo, plo);
                cy0_u = emit_triop(c, SpvOpSelect, c->t_u32, cy0, const_u32(c, 1), const_u32(c, 0));
                shi0 = emit_binop(c, SpvOpIAdd, c->t_u32, phi, c1);
                shi = emit_binop(c, SpvOpIAdd, c->t_u32, shi0, cy0_u);
                wr_v_u32(c, dv, slo);
                wr_v_u32(c, dv + 1, shi);
                if (cur_vcc_live(c))
                {
                    UINT32 cy1 = emit_binop(c, SpvOpULessThan, c->t_bool, shi0, phi);
                    UINT32 cy2 = emit_binop(c, SpvOpULessThan, c->t_bool, shi, shi0);
                    wr_lane_flag(c, in->sdst, emit_binop(c, SpvOpLogicalOr, c->t_bool, cy1, cy2));
                }
                break;
            }
            case 0x178u: /* v_xor3_b32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseXor, c->t_u32,
                        emit_binop(c, SpvOpBitwiseXor, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)),
                        rd_op_u32(c, in->src2, in->literal)));
                break;
            case 0x303u: case 0x30du: /* v_add_nc_u16 / i16 */
                a = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false);
                b = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), false);
                wr_v_u16_half(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, a, b), !!(in->op_sel & 8));
                break;
            case 0x304u: case 0x30eu: /* v_sub_nc_u16 / i16 */
                a = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false);
                b = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), false);
                wr_v_u16_half(c, dv, emit_binop(c, SpvOpISub, c->t_u32, a, b), !!(in->op_sel & 8));
                break;
            case 0x305u: /* v_mul_lo_u16 */
                a = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false);
                b = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), false);
                wr_v_u16_half(c, dv, emit_binop(c, SpvOpIMul, c->t_u32, a, b), !!(in->op_sel & 8));
                break;
            case 0x307u: /* v_lshrrev_b16 */
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false), const_u32(c, 15));
                b = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), false);
                wr_v_u16_half(c, dv, emit_binop(c, SpvOpShiftRightLogical, c->t_u32, b, a), !!(in->op_sel & 8));
                break;
            case 0x308u: /* v_ashrrev_i16 */
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false), const_u32(c, 15));
                b = emit_bitcast(c, c->t_i32, rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), true));
                wr_v_u16_half(c, dv, emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32, b, a)), !!(in->op_sel & 8));
                break;
            case 0x309u: /* v_max_u16 */
                a = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false);
                b = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), false);
                wr_v_u16_half(c, dv, emit_glsl2(c, GLSLstd450UMax, c->t_u32, a, b), !!(in->op_sel & 8));
                break;
            case 0x30au: /* v_max_i16 */
                a = emit_bitcast(c, c->t_i32, rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), true));
                b = emit_bitcast(c, c->t_i32, rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), true));
                wr_v_u16_half(c, dv, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMax, c->t_i32, a, b)), !!(in->op_sel & 8));
                break;
            case 0x30bu: /* v_min_u16 */
                a = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false);
                b = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), false);
                wr_v_u16_half(c, dv, emit_glsl2(c, GLSLstd450UMin, c->t_u32, a, b), !!(in->op_sel & 8));
                break;
            case 0x30cu: /* v_min_i16 */
                a = emit_bitcast(c, c->t_i32, rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), true));
                b = emit_bitcast(c, c->t_i32, rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), true));
                wr_v_u16_half(c, dv, emit_bitcast(c, c->t_u32, emit_glsl2(c, GLSLstd450SMin, c->t_i32, a, b)), !!(in->op_sel & 8));
                break;
            case 0x30fu: /* v_add_co_u32 */
            {
                bool is_pc = op_is_code_pc(c->prov, c->v_code_pc, in->src0)
                        || op_is_code_pc(c->prov, c->v_code_pc, in->src1);
                a = rd_op_u32(c, in->src0, in->literal);
                b = rd_op_u32(c, in->src1, in->literal);
                r = emit_binop(c, SpvOpIAdd, c->t_u32, a, b);
                wr_v_u32(c, dv, r);
                if (cur_vcc_live(c)) wr_lane_flag(c, in->sdst, emit_binop(c, SpvOpULessThan, c->t_bool, r, a));
                if (is_pc) v_code_pc_set(c->v_code_pc, dv, true);
                break;
            }
            case 0x310u: /* v_sub_co_u32 */
                a = rd_op_u32(c, in->src0, in->literal);
                b = rd_op_u32(c, in->src1, in->literal);
                r = emit_binop(c, SpvOpISub, c->t_u32, a, b);
                wr_v_u32(c, dv, r);
                if (cur_vcc_live(c)) wr_lane_flag(c, in->sdst, emit_binop(c, SpvOpUGreaterThan, c->t_bool, b, a));
                break;
            case 0x311u: /* v_pack_b32_f16: dst = pack(src0[op_sel0], src1[op_sel1]) */
                fa = rd_op_f16(c, in->src0, in->literal, !!(in->op_sel & 1), !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f16(c, in->src1, in->literal, !!(in->op_sel & 2), !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                wr_v_u32(c, dv, pack_f16x2(c, fa, fb));
                break;
            case 0x312u: /* v_cvt_pknorm_i16_f16 */
                fa = emit_glsl3(c, GLSLstd450FClamp, c->t_f32, rd_op_f16(c, in->src0, in->literal, !!(in->op_sel & 1), !!(in->abs_mask & 1), !!(in->neg_mask & 1)),
                        const_f32_bits(c, 0xbf800000u), const_f32_bits(c, 0x3f800000u));
                fb = emit_glsl3(c, GLSLstd450FClamp, c->t_f32, rd_op_f16(c, in->src1, in->literal, !!(in->op_sel & 2), !!(in->abs_mask & 2), !!(in->neg_mask & 2)),
                        const_f32_bits(c, 0xbf800000u), const_f32_bits(c, 0x3f800000u));
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpConvertFToS, c->t_i32,
                        emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, emit_binop(c, SpvOpFMul, c->t_f32, fa, const_f32_bits(c, 0x46fffe00u))))), const_u32(c, 0xffffu));
                b = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpConvertFToS, c->t_i32,
                        emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, emit_binop(c, SpvOpFMul, c->t_f32, fb, const_f32_bits(c, 0x46fffe00u))))), const_u32(c, 16));
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, b));
                break;
            case 0x313u: /* v_cvt_pknorm_u16_f16 */
                fa = emit_glsl3(c, GLSLstd450FClamp, c->t_f32, rd_op_f16(c, in->src0, in->literal, !!(in->op_sel & 1), !!(in->abs_mask & 1), !!(in->neg_mask & 1)),
                        const_f32_bits(c, 0), const_f32_bits(c, 0x3f800000u));
                fb = emit_glsl3(c, GLSLstd450FClamp, c->t_f32, rd_op_f16(c, in->src1, in->literal, !!(in->op_sel & 2), !!(in->abs_mask & 2), !!(in->neg_mask & 2)),
                        const_f32_bits(c, 0), const_f32_bits(c, 0x3f800000u));
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_unop(c, SpvOpConvertFToU, c->t_u32,
                        emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, emit_binop(c, SpvOpFMul, c->t_f32, fa, const_f32_bits(c, 0x477fff00u)))), const_u32(c, 0xffffu));
                b = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, emit_unop(c, SpvOpConvertFToU, c->t_u32,
                        emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, emit_binop(c, SpvOpFMul, c->t_f32, fb, const_f32_bits(c, 0x477fff00u)))), const_u32(c, 16));
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, b));
                break;
            case 0x314u: /* v_lshlrev_b16 */
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false), const_u32(c, 15));
                b = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), false);
                wr_v_u16_half(c, dv, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, b, a), !!(in->op_sel & 8));
                break;
            case 0x319u: /* v_subrev_co_u32 */
                a = rd_op_u32(c, in->src0, in->literal);
                b = rd_op_u32(c, in->src1, in->literal);
                r = emit_binop(c, SpvOpISub, c->t_u32, b, a);
                wr_v_u32(c, dv, r);
                if (cur_vcc_live(c)) wr_lane_flag(c, in->sdst, emit_binop(c, SpvOpUGreaterThan, c->t_bool, a, b));
                break;
            case 0x340u: case 0x35eu: /* v_mad_u16 / v_mad_i16 */
                a = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), in->op == 0x35eu);
                b = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), in->op == 0x35eu);
                d = rd_op_u16(c, in->src2, in->literal, !!(in->op_sel & 4), in->op == 0x35eu);
                wr_v_u16_half(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, a, b), d), !!(in->op_sel & 8));
                break;
            case 0x342u: /* v_interp_p1ll_f16 (first half -> handled by p2_f16) */
            case 0x343u: /* v_interp_p1lv_f16 */
                break;
            case 0x344u: /* v_perm_b32: permute 4 bytes from (src0:src1) selected by src2 */
            {
                UINT32 hi = rd_op_u32(c, in->src0, in->literal);
                UINT32 lo = rd_op_u32(c, in->src1, in->literal);
                UINT32 sel = rd_op_u32(c, in->src2, in->literal);
                UINT32 acc = const_u32(c, 0);
                UINT32 lane, selectors;
                if (find_exec_constant(c, sel, &selectors))
                {
                    UINT32 width;

                    for (lane = 0; lane < 4; lane += width)
                    {
                        UINT32 s = (selectors >> (lane * 8)) & 0xffu, byte;

                        width = 1;
                        if (s < 8)
                        {
                            UINT32 word = s < 4 ? lo : hi;

                            while (lane + width < 4 && (s & 3) + width < 4
                                    && ((selectors >> ((lane + width) * 8)) & 0xffu) == s + width)
                                ++width;
                            byte = width == 4 ? word : emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, word,
                                    const_u32(c, (s & 3) * 8), const_u32(c, width * 8));
                        }
                        else if (s < 12)
                        {
                            UINT32 sign = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, s < 10 ? lo : hi,
                                    const_u32(c, (s & 1) * 16 + 15), const_u32(c, 1));
                            byte = emit_binop(c, SpvOpIMul, c->t_u32, sign, const_u32(c, 0xff));
                        }
                        else if (s == 12) continue;
                        else byte = const_u32(c, 0xff);
                        if (lane) byte = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, byte, const_u32(c, lane * 8));
                        acc = emit_binop(c, SpvOpBitwiseOr, c->t_u32, acc, byte);
                    }
                    wr_v_u32(c, dv, acc);
                    break;
                }
                for (lane = 0; lane < 4; ++lane)
                {
                    UINT32 s = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, sel, const_u32(c, lane * 8u), const_u32(c, 8));
                    UINT32 is_const0 = emit_binop(c, SpvOpIEqual, c->t_bool, s, const_u32(c, 0x0cu));
                    UINT32 is_constff = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, s, const_u32(c, 0x0du));
                    /* Selectors 8..11 sign-extend bytes 1,3,5,7 of the concatenated operands. */
                    UINT32 special = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, s, const_u32(c, 8));
                    UINT32 pick = emit_triop(c, SpvOpSelect, c->t_u32, special,
                            emit_binop(c, SpvOpIAdd, c->t_u32,
                                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, s, const_u32(c, 1)), const_u32(c, 1)), s);
                    UINT32 is_hi = emit_binop(c, SpvOpINotEqual, c->t_bool,
                            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, pick, const_u32(c, 4)), const_u32(c, 0));
                    UINT32 bidx = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, pick, const_u32(c, 3));
                    UINT32 bsh = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, bidx, const_u32(c, 3));
                    UINT32 srcw = emit_triop(c, SpvOpSelect, c->t_u32, is_hi, hi, lo);
                    UINT32 bv = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                            emit_binop(c, SpvOpShiftRightLogical, c->t_u32, srcw, bsh), const_u32(c, 0xffu));
                    /* Sign-extension selectors 8..11 */
                    UINT32 sbit = emit_binop(c, SpvOpINotEqual, c->t_bool,
                            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, bv, const_u32(c, 0x80u)), const_u32(c, 0));
                    bv = emit_triop(c, SpvOpSelect, c->t_u32, special,
                            emit_triop(c, SpvOpSelect, c->t_u32, sbit, const_u32(c, 0xffu), const_u32(c, 0)), bv);
                    bv = emit_triop(c, SpvOpSelect, c->t_u32, is_const0, const_u32(c, 0), bv);
                    bv = emit_triop(c, SpvOpSelect, c->t_u32, is_constff, const_u32(c, 0xffu), bv);
                    if (lane) bv = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, bv, const_u32(c, lane * 8u));
                    acc = emit_binop(c, SpvOpBitwiseOr, c->t_u32, acc, bv);
                }
                wr_v_u32(c, dv, acc);
                break;
            }
            case 0x345u: /* v_xad_u32: (src0 ^ src1) + src2 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32,
                        emit_binop(c, SpvOpBitwiseXor, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)),
                        rd_op_u32(c, in->src2, in->literal)));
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
            case 0x34bu: /* v_fma_f16 */
                fa = rd_op_f16(c, in->src0, in->literal, !!(in->op_sel & 1), !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f16(c, in->src1, in->literal, !!(in->op_sel & 2), !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f16(c, in->src2, in->literal, !!(in->op_sel & 4), !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f16_half(c, dv, apply_f32_omod_clamp(c, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fa, fb, fc), in->omod, in->clamp), !!(in->op_sel & 8));
                break;
            case 0x351u: /* v_min3_f16 */
                fa = rd_op_f16(c, in->src0, in->literal, !!(in->op_sel & 1), !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f16(c, in->src1, in->literal, !!(in->op_sel & 2), !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f16(c, in->src2, in->literal, !!(in->op_sel & 4), !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f16_half(c, dv, apply_f32_omod_clamp(c, emit_f32_min(c, emit_f32_min(c, fa, fb), fc), in->omod, in->clamp), !!(in->op_sel & 8));
                break;
            case 0x354u: /* v_max3_f16 */
                fa = rd_op_f16(c, in->src0, in->literal, !!(in->op_sel & 1), !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f16(c, in->src1, in->literal, !!(in->op_sel & 2), !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f16(c, in->src2, in->literal, !!(in->op_sel & 4), !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f16_half(c, dv, apply_f32_omod_clamp(c, emit_f32_max(c, emit_f32_max(c, fa, fb), fc), in->omod, in->clamp), !!(in->op_sel & 8));
                break;
            case 0x357u: /* v_med3_f16 */
                fa = rd_op_f16(c, in->src0, in->literal, !!(in->op_sel & 1), !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                fb = rd_op_f16(c, in->src1, in->literal, !!(in->op_sel & 2), !!(in->abs_mask & 2), !!(in->neg_mask & 2));
                fc = rd_op_f16(c, in->src2, in->literal, !!(in->op_sel & 4), !!(in->abs_mask & 4), !!(in->neg_mask & 4));
                wr_v_f16_half(c, dv, apply_f32_omod_clamp(c, emit_f32_med3(c, fa, fb, fc), in->omod, in->clamp), !!(in->op_sel & 8));
                break;
            case 0x35au: /* v_interp_p2_f16 */
            {
                UINT32 attr = in->src0 & 0x3fu;
                UINT32 chan = (in->src0 >> 6) & 0x3u;
                UINT32 var = (attr < XS_MAX_SIG_ELEMS) ? c->var_ps_in[attr] : 0;
                if (var)
                {
                    UINT32 ch = c->ps_in_packed[attr] ? emit_interp_packed_f16(c, var, chan, !!(in->src0 & 0x100u))
                            : emit_extract(c, c->t_f32, emit_load(c, c->t_v4f32, var), chan);
                    wr_v_f16_half(c, dv, apply_f32_omod_clamp(c, ch, in->omod, in->clamp), !!(in->op_sel & 8));
                }
                break;
            }
            case 0x35fu: /* v_div_fixup_f16 */
                wr_v_f16_half(c, dv, apply_f32_omod_clamp(c,
                        rd_op_f16(c, in->src0, in->literal, !!(in->op_sel & 1), !!(in->abs_mask & 1), !!(in->neg_mask & 1)),
                        in->omod, in->clamp), !!(in->op_sel & 8));
                break;
            case 0x360u: /* v_readlane_b32 (writes SGPR in->dst!) */
            {
                UINT32 scope = const_u32(c, SpvScopeSubgroup);
                UINT32 lane_raw = rd_op_u32(c, in->src1, in->literal);
                UINT32 lane = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lane_raw, const_u32(c, 31));
                c->used_subgroup_ops = true;
                if (c->w64_folded)
                {
                    UINT32 v0, v1, sh0, sh1, is_hi;
                    c->w64_half = 0; v0 = rd_op_u32(c, in->src0, in->literal);
                    c->w64_half = 1; v1 = rd_op_u32(c, in->src0, in->literal);
                    c->w64_half = 0;
                    sh0 = alloc_id(c);
                    spv_op(&c->sec_body, SpvOpGroupNonUniformShuffle, 6);
                    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, sh0);
                    spv_put(&c->sec_body, scope); spv_put(&c->sec_body, v0); spv_put(&c->sec_body, lane);
                    sh1 = alloc_id(c);
                    spv_op(&c->sec_body, SpvOpGroupNonUniformShuffle, 6);
                    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, sh1);
                    spv_put(&c->sec_body, scope); spv_put(&c->sec_body, v1); spv_put(&c->sec_body, lane);
                    is_hi = emit_binop(c, SpvOpINotEqual, c->t_bool,
                            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lane_raw, const_u32(c, 32)), const_u32(c, 0));
                    r = emit_triop(c, SpvOpSelect, c->t_u32, is_hi, sh1, sh0);
                }
                else
                {
                    UINT32 sval = rd_op_u32(c, in->src0, in->literal);
                    r = alloc_id(c);
                    spv_op(&c->sec_body, SpvOpGroupNonUniformShuffle, 6);
                    spv_put(&c->sec_body, c->t_u32);
                    spv_put(&c->sec_body, r);
                    spv_put(&c->sec_body, scope);
                    spv_put(&c->sec_body, sval);
                    spv_put(&c->sec_body, lane);
                }
                wr_s_u32(c, in->dst, r);
                if (in->dst < MAX_SGPRS)
                    c->dbg_s_wr_info[in->dst] = ((UINT32)in->enc << 24) | ((UINT32)in->op << 12) | (in->src0 & 0xfffu);
                /* Restore SGPR spill provenance & RSRC1 bits if reading a known constant VGPR lane (0..63) */
                if (in->dst < MAX_SGPRS && in->src0 >= GFX10_OP_VGPR0 && in->src1 >= 128u && in->src1 <= 191u)
                {
                    UINT8 sv = (UINT8)(in->src0 - GFX10_OP_VGPR0);
                    UINT8 ln = (UINT8)(in->src1 - 128u);
                    UINT32 k;
                    for (k = 0; k < c->v_spill_count; ++k)
                    {
                        if (c->v_spills[k].vgpr == sv && c->v_spills[k].lane == ln)
                        {
                            c->prov[in->dst] = c->v_spills[k].prov;
                            c->s_rsrc1_bits[in->dst] = c->v_spills[k].rsrc1_bits;
                            if (c->prov[in->dst].dyn_idx_var)
                                c->prov[in->dst].dyn_idx_var = store_desc_idx_var(c, in->dst,
                                        emit_load(c, c->t_u32, c->v_spills[k].desc_idx_var), false);
                            break;
                        }
                    }
                }
                break;
            }
            case 0x361u: /* v_writelane_b32: writes src0 ONLY into target lane of dv (ignores EXEC!) */
            {
                UINT32 new_val = rd_op_u32(c, in->src0, in->literal);
                UINT32 lane_raw = rd_op_u32(c, in->src1, in->literal);
                UINT32 tgt_lane = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lane_raw, const_u32(c, 31));
                UINT32 my_lane = load_subgroup_lane_id(c);
                UINT32 lane_eq = emit_binop(c, SpvOpIEqual, c->t_bool, my_lane, tgt_lane);
                if (c->w64_folded)
                {
                    UINT32 is_hi = emit_binop(c, SpvOpINotEqual, c->t_bool,
                            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lane_raw, const_u32(c, 32)), const_u32(c, 0));
                    UINT32 m0 = emit_binop(c, SpvOpLogicalAnd, c->t_bool, emit_unop(c, SpvOpLogicalNot, c->t_bool, is_hi), lane_eq);
                    UINT32 m1 = emit_binop(c, SpvOpLogicalAnd, c->t_bool, is_hi, lane_eq);
                    c->w64_half = 0;
                    wr_v_u32_unmasked(c, dv, emit_triop(c, SpvOpSelect, c->t_u32, m0, new_val, rd_v_u32(c, dv)));
                    c->w64_half = 1;
                    wr_v_u32_unmasked(c, dv, emit_triop(c, SpvOpSelect, c->t_u32, m1, new_val, rd_v_u32(c, dv)));
                    c->w64_half = 0;
                }
                else
                {
                    wr_v_u32_unmasked(c, dv, emit_triop(c, SpvOpSelect, c->t_u32, lane_eq, new_val, rd_v_u32(c, dv)));
                }
                /* Track static-lane SGPR spill provenance & RSRC1 bits so v_readlane_b32 restores descriptor bindings */
                if (in->src0 < MAX_SGPRS && in->src1 >= 128u && in->src1 <= 191u
                        && (c->prov[in->src0].kind != PROV_NONE || c->s_rsrc1_bits[in->src0] != 0))
                {
                    UINT8 ln = (UINT8)(in->src1 - 128u);
                    UINT32 k;
                    for (k = 0; k < c->v_spill_count; ++k)
                        if (c->v_spills[k].vgpr == (UINT8)dv && c->v_spills[k].lane == ln)
                            break;
                    if (k < ARRAY_SIZE(c->v_spills))
                    {
                        UINT32 src_idx_var = c->prov[in->src0].dyn_idx_var;
                        c->v_spills[k].vgpr = (UINT8)dv;
                        c->v_spills[k].lane = ln;
                        c->v_spills[k].prov = c->prov[in->src0];
                        c->v_spills[k].rsrc1_bits = c->s_rsrc1_bits[in->src0];
                        if (k == c->v_spill_count)
                            ++c->v_spill_count;
                        if (src_idx_var)
                        {
                            /* The SGPR can hold a different descriptor by the time the lane is read. */
                            if (!c->v_spills[k].desc_idx_var)
                                c->v_spills[k].desc_idx_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
                            emit_store(c, c->v_spills[k].desc_idx_var, emit_load(c, c->t_u32, src_idx_var));
                        }
                    }
                }
                break;
            }
            case 0x362u: /* v_ldexp_f32 */
                fa = rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1));
                b  = emit_bitcast(c, c->t_i32, rd_op_u32(c, in->src1, in->literal));
                wr_v_f32(c, dv, apply_f32_omod_clamp(c, emit_glsl2(c, GLSLstd450Ldexp, c->t_f32, fa, b), in->omod, in->clamp));
                break;
            case 0x365u: /* v_mbcnt_lo_u32_b32: bitcount(src0 & lo_lt_mask) + src1 */
            {
                UINT32 my_lane, lt_mask, masked, cnt;
                if (c->w64_folded)
                {
                    if (c->w64_half)
                    {
                        /* Lanes 32..63: ALL 32 bits of src0 (lanes 0..31) are strictly below! */
                        cnt = emit_unop(c, SpvOpBitCount, c->t_u32, rd_op_u32(c, in->src0, in->literal));
                    }
                    else
                    {
                        my_lane = load_subgroup_lane_id(c);
                        lt_mask = emit_binop(c, SpvOpISub, c->t_u32,
                                emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), my_lane),
                                const_u32(c, 1));
                        masked = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), lt_mask);
                        cnt = emit_unop(c, SpvOpBitCount, c->t_u32, masked);
                    }
                    wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, cnt, rd_op_u32(c, in->src1, in->literal)));
                    break;
                }
                if (c->prog->stage == XS_STAGE_MS && c->ms_tid_var)
                {
                    UINT32 tid = emit_load(c, c->t_u32, c->ms_tid_var);
                    my_lane = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, tid, const_u32(c, c->ms_wave64 ? 63u : 31u));
                    if (c->ms_wave64)
                    {
                        UINT32 is_hi = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, my_lane, const_u32(c, 32));
                        UINT32 lo_part = emit_binop(c, SpvOpISub, c->t_u32,
                                emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1),
                                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, my_lane, const_u32(c, 31))),
                                const_u32(c, 1));
                        lt_mask = emit_triop(c, SpvOpSelect, c->t_u32, is_hi, const_u32(c, 0xffffffffu), lo_part);
                    }
                    else
                    {
                        lt_mask = emit_binop(c, SpvOpISub, c->t_u32,
                                emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), my_lane),
                                const_u32(c, 1));
                    }
                }
                else
                {
                    my_lane = load_subgroup_lane_id(c);
                    lt_mask = emit_binop(c, SpvOpISub, c->t_u32,
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), my_lane),
                            const_u32(c, 1));
                }
                masked = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), lt_mask);
                cnt = emit_unop(c, SpvOpBitCount, c->t_u32, masked);
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, cnt, rd_op_u32(c, in->src1, in->literal)));
                break;
            }
            case 0x366u: /* v_mbcnt_hi_u32_b32: bitcount(src0 & hi_lt_mask) + src1 */
            {
                UINT32 my_lane, is_hi, hi_lane, hi_mask, masked, cnt;
                if (c->w64_folded)
                {
                    if (!c->w64_half)
                    {
                        /* Lanes 0..31: ZERO bits of hi (lanes 32..63) are below us! */
                        wr_v_u32(c, dv, rd_op_u32(c, in->src1, in->literal));
                    }
                    else
                    {
                        my_lane = load_subgroup_lane_id(c);
                        hi_mask = emit_binop(c, SpvOpISub, c->t_u32,
                                emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), my_lane),
                                const_u32(c, 1));
                        masked = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), hi_mask);
                        cnt = emit_unop(c, SpvOpBitCount, c->t_u32, masked);
                        wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, cnt, rd_op_u32(c, in->src1, in->literal)));
                    }
                    break;
                }
                if (c->prog->stage == XS_STAGE_MS && c->ms_tid_var)
                {
                    UINT32 tid = emit_load(c, c->t_u32, c->ms_tid_var);
                    my_lane = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, tid, const_u32(c, c->ms_wave64 ? 63u : 31u));
                }
                else
                {
                    my_lane = load_subgroup_lane_id(c);
                }
                is_hi = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, my_lane, const_u32(c, 32));
                hi_lane = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                        emit_binop(c, SpvOpISub, c->t_u32, my_lane, const_u32(c, 32)), const_u32(c, 31));
                hi_mask = emit_triop(c, SpvOpSelect, c->t_u32, is_hi,
                        emit_binop(c, SpvOpISub, c->t_u32,
                                emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), hi_lane),
                                const_u32(c, 1)),
                        const_u32(c, 0));
                masked = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), hi_mask);
                cnt = emit_unop(c, SpvOpBitCount, c->t_u32, masked);
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, cnt, rd_op_u32(c, in->src1, in->literal)));
                break;
            }
            case 0x377u: /* v_permlane16_b32 */
            case 0x378u: /* v_permlanex16_b32 */
            {
                UINT32 scope = const_u32(c, SpvScopeSubgroup);
                UINT32 x = rd_op_u32(c, in->src0, in->literal);
                UINT32 lo = rd_op_u32(c, in->src1, in->literal);
                UINT32 hi = rd_op_u32(c, in->src2, in->literal);
                UINT32 my_lane, pos, lower, packed, shift, pick, row, src_lane;
                c->used_subgroup_ops = true;
                my_lane = load_subgroup_lane_id(c);
                pos = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, my_lane, const_u32(c, 15));
                lower = emit_binop(c, SpvOpULessThan, c->t_bool, pos, const_u32(c, 8));
                packed = emit_triop(c, SpvOpSelect, c->t_u32, lower, lo, hi);
                shift = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, pos, const_u32(c, 7)), const_u32(c, 2));
                pick = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                        emit_binop(c, SpvOpShiftRightLogical, c->t_u32, packed, shift), const_u32(c, 15));
                row = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, my_lane, const_u32(c, ~15u));
                if (in->op == 0x378u)
                    row = emit_binop(c, SpvOpBitwiseXor, c->t_u32, row, const_u32(c, 16));
                src_lane = emit_binop(c, SpvOpBitwiseOr, c->t_u32, row, pick);
                /* OP_SEL carries fetch-inactive and bound control for these opcodes. */
                if (in->op_sel & 1)
                    r = emit_triop(c, SpvOpGroupNonUniformShuffle, c->t_u32, scope, x, src_lane);
                else
                    r = emit_exec_shuffle(c, x, src_lane,
                            (in->op_sel & 2) ? const_u32(c, 0) : rd_v_u32(c, dv));
                wr_v_u32(c, dv, r);
                break;
            }
            case 0x2ffu: /* v_lshlrev_b64 */
            {
                UINT32 sh   = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), const_u32(c, 63));
                UINT32 lo   = rd_op_u32_lo64(c, in->src1, in->literal);
                UINT32 hi   = rd_op_u32_hi(c, in->src1, in->literal);
                UINT32 sh32 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, sh, const_u32(c, 31));
                UINT32 is_big = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, sh, const_u32(c, 32));
                UINT32 is_z = emit_binop(c, SpvOpIEqual, c->t_bool, sh32, const_u32(c, 0));
                UINT32 rsh  = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 32), sh32), const_u32(c, 31));
                UINT32 lo_s = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, lo, sh32);
                UINT32 hi_s = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                        emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, hi, sh32),
                        emit_triop(c, SpvOpSelect, c->t_u32, is_z, const_u32(c, 0),
                                emit_binop(c, SpvOpShiftRightLogical, c->t_u32, lo, rsh)));
                wr_v_u32(c, dv, emit_triop(c, SpvOpSelect, c->t_u32, is_big, const_u32(c, 0), lo_s));
                wr_v_u32(c, dv + 1, emit_triop(c, SpvOpSelect, c->t_u32, is_big, lo_s, hi_s));
                break;
            }
            case 0x300u: /* v_lshrrev_b64 */
            case 0x301u: /* v_ashrrev_i64 */
            {
                UINT32 sh   = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), const_u32(c, 63));
                UINT32 lo   = rd_op_u32_lo64(c, in->src1, in->literal);
                UINT32 hi   = rd_op_u32_hi(c, in->src1, in->literal);
                UINT32 sh32 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, sh, const_u32(c, 31));
                UINT32 is_big = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, sh, const_u32(c, 32));
                UINT32 is_z = emit_binop(c, SpvOpIEqual, c->t_bool, sh32, const_u32(c, 0));
                UINT32 lsh  = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, 32), sh32), const_u32(c, 31));
                UINT32 hi_s = (in->op == 0x301u)
                        ? emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32, emit_bitcast(c, c->t_i32, hi), sh32))
                        : emit_binop(c, SpvOpShiftRightLogical, c->t_u32, hi, sh32);
                UINT32 lo_s = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                        emit_binop(c, SpvOpShiftRightLogical, c->t_u32, lo, sh32),
                        emit_triop(c, SpvOpSelect, c->t_u32, is_z, const_u32(c, 0),
                                emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, hi, lsh)));
                UINT32 hi_big = (in->op == 0x301u)
                        ? emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32, emit_bitcast(c, c->t_i32, hi), const_u32(c, 31)))
                        : const_u32(c, 0);
                wr_v_u32(c, dv, emit_triop(c, SpvOpSelect, c->t_u32, is_big, hi_s, lo_s));
                wr_v_u32(c, dv + 1, emit_triop(c, SpvOpSelect, c->t_u32, is_big, hi_big, hi_s));
                break;
            }
            case 0x363u: /* v_bfm_b32 */
            {
                UINT32 cnt = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), const_u32(c, 31));
                UINT32 sh  = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 31));
                UINT32 m   = emit_binop(c, SpvOpISub, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, const_u32(c, 1), cnt), const_u32(c, 1));
                wr_v_u32(c, dv, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, m, sh));
                break;
            }
            case 0x364u: /* v_bcnt_u32_b32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32,
                        emit_unop(c, SpvOpBitCount, c->t_u32, rd_op_u32(c, in->src0, in->literal)),
                        rd_op_u32(c, in->src1, in->literal)));
                break;
            case 0x368u: /* v_cvt_pknorm_i16_f32 */
                fa = emit_glsl3(c, GLSLstd450FClamp, c->t_f32, rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1)),
                        const_f32_bits(c, 0xbf800000u), const_f32_bits(c, 0x3f800000u));
                fb = emit_glsl3(c, GLSLstd450FClamp, c->t_f32, rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2)),
                        const_f32_bits(c, 0xbf800000u), const_f32_bits(c, 0x3f800000u));
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpConvertFToS, c->t_i32,
                        emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, emit_binop(c, SpvOpFMul, c->t_f32, fa, const_f32_bits(c, 0x46fffe00u))))), const_u32(c, 0xffffu));
                b = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpConvertFToS, c->t_i32,
                        emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, emit_binop(c, SpvOpFMul, c->t_f32, fb, const_f32_bits(c, 0x46fffe00u))))), const_u32(c, 16));
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, b));
                break;
            case 0x369u: /* v_cvt_pknorm_u16_f32 */
                fa = emit_glsl3(c, GLSLstd450FClamp, c->t_f32, rd_op_f32(c, in->src0, in->literal, !!(in->abs_mask & 1), !!(in->neg_mask & 1)),
                        const_f32_bits(c, 0), const_f32_bits(c, 0x3f800000u));
                fb = emit_glsl3(c, GLSLstd450FClamp, c->t_f32, rd_op_f32(c, in->src1, in->literal, !!(in->abs_mask & 2), !!(in->neg_mask & 2)),
                        const_f32_bits(c, 0), const_f32_bits(c, 0x3f800000u));
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_unop(c, SpvOpConvertFToU, c->t_u32,
                        emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, emit_binop(c, SpvOpFMul, c->t_f32, fa, const_f32_bits(c, 0x477fff00u)))), const_u32(c, 0xffffu));
                b = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, emit_unop(c, SpvOpConvertFToU, c->t_u32,
                        emit_glsl1(c, GLSLstd450RoundEven, c->t_f32, emit_binop(c, SpvOpFMul, c->t_f32, fb, const_f32_bits(c, 0x477fff00u)))), const_u32(c, 16));
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, b));
                break;
            case 0x36au: case 0x36bu: /* v_cvt_pk_u16_u32 / v_cvt_pk_i16_i32 */
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), const_u32(c, 0xffffu));
                b = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 16));
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, b));
                v_code_pc_set(c->v_int_packed, dv, true);
                break;
            case 0x36du: /* v_add3_u32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32,
                        emit_binop(c, SpvOpIAdd, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)),
                        rd_op_u32(c, in->src2, in->literal)));
                break;
            case 0x36fu: /* v_lshl_or_b32 */
                a = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, rd_op_u32(c, in->src0, in->literal),
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src1, in->literal), const_u32(c, 31)));
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, rd_op_u32(c, in->src2, in->literal)));
                v_code_pc_set(c->v_int_packed, dv, true);
                break;
            case 0x371u: /* v_and_or_b32 */
                a = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal));
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, a, rd_op_u32(c, in->src2, in->literal)));
                v_code_pc_set(c->v_int_packed, dv, true);
                break;
            case 0x372u: /* v_or3_b32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                        emit_binop(c, SpvOpBitwiseOr, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)),
                        rd_op_u32(c, in->src2, in->literal)));
                v_code_pc_set(c->v_int_packed, dv, true);
                break;
            case 0x373u: case 0x375u: /* v_mad_u32_u16 / v_mad_i32_i16 */
                a = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), in->op == 0x375u);
                b = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), in->op == 0x375u);
                d = rd_op_u32(c, in->src2, in->literal);
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, a, b), d));
                break;
            case 0x376u: /* v_sub_nc_i32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpISub, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)));
                break;
            case 0x37fu: /* v_add_nc_i32 */
                wr_v_u32(c, dv, emit_binop(c, SpvOpIAdd, c->t_u32, rd_op_u32(c, in->src0, in->literal), rd_op_u32(c, in->src1, in->literal)));
                break;
            case 0x171u: /* v_msad_u8: acc + SAD of bytes, skipping a reference byte of zero */
            {
                UINT32 src = rd_op_u32(c, in->src0, in->literal);
                UINT32 ref = rd_op_u32(c, in->src1, in->literal);
                UINT32 acc = rd_op_u32(c, in->src2, in->literal);
                UINT32 k;

                for (k = 0; k < 4; ++k)
                {
                    UINT32 sh = const_u32(c, k * 8u);
                    UINT32 sb = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                            emit_binop(c, SpvOpShiftRightLogical, c->t_u32, src, sh), const_u32(c, 0xffu));
                    UINT32 rb = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                            emit_binop(c, SpvOpShiftRightLogical, c->t_u32, ref, sh), const_u32(c, 0xffu));
                    UINT32 sb_ge = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, sb, rb);
                    UINT32 diff = emit_triop(c, SpvOpSelect, c->t_u32, sb_ge,
                            emit_binop(c, SpvOpISub, c->t_u32, sb, rb),
                            emit_binop(c, SpvOpISub, c->t_u32, rb, sb));
                    UINT32 live = emit_binop(c, SpvOpINotEqual, c->t_bool, rb, const_u32(c, 0));
                    acc = emit_binop(c, SpvOpIAdd, c->t_u32, acc,
                            emit_triop(c, SpvOpSelect, c->t_u32, live, diff, const_u32(c, 0)));
                }
                wr_v_u32(c, dv, acc);
                break;
            }
            default:
                note_unhandled_op(c, GFX10_ENC_VOP3, in->op);
                break;
            }
        }
        break;

    case GFX10_ENC_VOP3P:
    {
        UINT16 dv = (in->dst >= GFX10_OP_VGPR0) ? (in->dst - GFX10_OP_VGPR0) : in->dst;
        switch (in->op)
        {
        case 0x00u: case 0x09u: /* v_pk_mad_i16 / v_pk_mad_u16 */
        {
            bool sgn = (in->op == 0x00u);
            UINT32 a0 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), sgn);
            UINT32 a1 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel_hi & 1), sgn);
            UINT32 b0 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), sgn);
            UINT32 b1 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel_hi & 2), sgn);
            UINT32 c0 = rd_op_u16(c, in->src2, in->literal, !!(in->op_sel & 4), sgn);
            UINT32 c1 = rd_op_u16(c, in->src2, in->literal, !!(in->op_sel_hi & 4), sgn);
            UINT32 r0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, a0, b0), c0), const_u32(c, 0xffffu));
            UINT32 r1 = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, a1, b1), c1), const_u32(c, 16));
            wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, r0, r1));
            break;
        }
        case 0x01u: /* v_pk_mul_lo_u16 */
        {
            UINT32 a0 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false);
            UINT32 a1 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel_hi & 1), false);
            UINT32 b0 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), false);
            UINT32 b1 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel_hi & 2), false);
            UINT32 r0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, a0, b0), const_u32(c, 0xffffu));
            UINT32 r1 = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, a1, b1), const_u32(c, 16));
            wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, r0, r1));
            break;
        }
        case 0x02u: case 0x0au: /* v_pk_add_i16 / v_pk_add_u16 */
        {
            UINT32 a0 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false);
            UINT32 a1 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel_hi & 1), false);
            UINT32 b0 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), false);
            UINT32 b1 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel_hi & 2), false);
            UINT32 r0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_binop(c, SpvOpIAdd, c->t_u32, a0, b0), const_u32(c, 0xffffu));
            UINT32 r1 = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, emit_binop(c, SpvOpIAdd, c->t_u32, a1, b1), const_u32(c, 16));
            wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, r0, r1));
            break;
        }
        case 0x03u: case 0x0bu: /* v_pk_sub_i16 / v_pk_sub_u16 */
        {
            UINT32 a0 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false);
            UINT32 a1 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel_hi & 1), false);
            UINT32 b0 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), false);
            UINT32 b1 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel_hi & 2), false);
            UINT32 r0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_binop(c, SpvOpISub, c->t_u32, a0, b0), const_u32(c, 0xffffu));
            UINT32 r1 = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, emit_binop(c, SpvOpISub, c->t_u32, a1, b1), const_u32(c, 16));
            wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, r0, r1));
            break;
        }
        case 0x04u: case 0x05u: case 0x06u: /* v_pk_lshlrev_b16 / lshrrev_b16 / ashrrev_i16 */
        {
            bool sgn = (in->op == 0x06u);
            UINT32 s0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), false), const_u32(c, 15));
            UINT32 s1 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_op_u16(c, in->src0, in->literal, !!(in->op_sel_hi & 1), false), const_u32(c, 15));
            UINT32 v0 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), sgn);
            UINT32 v1 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel_hi & 2), sgn);
            UINT32 r0, r1;
            if (in->op == 0x04u)
            {
                r0 = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, v0, s0);
                r1 = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, v1, s1);
            }
            else if (in->op == 0x05u)
            {
                r0 = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, v0, s0);
                r1 = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, v1, s1);
            }
            else
            {
                r0 = emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32, emit_bitcast(c, c->t_i32, v0), s0));
                r1 = emit_bitcast(c, c->t_u32, emit_binop(c, SpvOpShiftRightArithmetic, c->t_i32, emit_bitcast(c, c->t_i32, v1), s1));
            }
            wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, r0, const_u32(c, 0xffffu)),
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, r1, const_u32(c, 16))));
            break;
        }
        case 0x07u: case 0x08u: case 0x0cu: case 0x0du: /* v_pk_{max,min}_{i16,u16} */
        {
            bool sgn = (in->op == 0x07u || in->op == 0x08u);
            UINT32 gl = (in->op == 0x07u) ? GLSLstd450SMax : (in->op == 0x08u) ? GLSLstd450SMin
                      : (in->op == 0x0cu) ? GLSLstd450UMax : GLSLstd450UMin;
            UINT32 a0 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), sgn);
            UINT32 a1 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel_hi & 1), sgn);
            UINT32 b0 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), sgn);
            UINT32 b1 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel_hi & 2), sgn);
            UINT32 r0 = sgn ? emit_bitcast(c, c->t_u32, emit_glsl2(c, gl, c->t_i32, emit_bitcast(c, c->t_i32, a0), emit_bitcast(c, c->t_i32, b0)))
                            : emit_glsl2(c, gl, c->t_u32, a0, b0);
            UINT32 r1 = sgn ? emit_bitcast(c, c->t_u32, emit_glsl2(c, gl, c->t_i32, emit_bitcast(c, c->t_i32, a1), emit_bitcast(c, c->t_i32, b1)))
                            : emit_glsl2(c, gl, c->t_u32, a1, b1);
            wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, r0, const_u32(c, 0xffffu)),
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, r1, const_u32(c, 16))));
            break;
        }
        case 0x0eu: /* v_pk_fma_f16 */
        case 0x0fu: /* v_pk_add_f16 */
        case 0x10u: /* v_pk_mul_f16 */
        {
            bool fma = in->op == 0x0eu;
            /* Keep mixed packed arithmetic on one width. The native path
             * needs an FMA with a single rounding at FP16 precision.
             * The inline inverse of 2 pi retains its existing FP32 value. */
            bool native = c->packed_float16_fma && !in->clamp && in->src0 != 248 && in->src1 != 248
                    && (!fma || in->src2 != 248);
            UINT32 type = native ? ensure_v2f16_type(c) : c->t_v2f32;
            UINT32 a = rd_op_f16x2(c, in, in->src0, 1, type);
            UINT32 b = rd_op_f16x2(c, in, in->src1, 2, type);
            UINT32 r;

            if (fma)
            {
                UINT32 d = rd_op_f16x2(c, in, in->src2, 4, type);

                if (native)
                {
                    c->used_fma_khr = true;
                    r = emit_triop(c, SpvOpFmaKHR, type, a, b, d);
                }
                else r = emit_glsl3(c, GLSLstd450Fma, type, a, b, d);
            }
            else
                r = emit_binop(c, in->op == 0x0fu ? SpvOpFAdd : SpvOpFMul, type, a, b);
            if (in->clamp)
            {
                UINT32 lo = apply_f32_omod_clamp(c, emit_extract(c, c->t_f32, r, 0), 0, true);
                UINT32 hi = apply_f32_omod_clamp(c, emit_extract(c, c->t_f32, r, 1), 0, true);
                r = emit_float_pair(c, c->t_v2f32, lo, hi);
            }
            if (native)
                r = emit_bitcast(c, c->t_u32, r);
            else if (c->packed_float16)
                r = emit_bitcast(c, c->t_u32, emit_unop(c, SpvOpFConvert, ensure_v2f16_type(c), r));
            else
                r = emit_glsl1(c, GLSLstd450PackHalf2x16, c->t_u32, r);
            wr_v_u32(c, dv, r);
            break;
        }
        case 0x11u: /* v_pk_min_f16 */
        case 0x12u: /* v_pk_max_f16 */
        {
            UINT32 a0 = rd_op_f16(c, in->src0, in->literal, !!(in->op_sel & 1),    false, !!(in->neg_mask & 1));
            UINT32 a1 = rd_op_f16(c, in->src0, in->literal, !!(in->op_sel_hi & 1), false, !!(in->abs_mask & 1));
            UINT32 b0 = rd_op_f16(c, in->src1, in->literal, !!(in->op_sel & 2),    false, !!(in->neg_mask & 2));
            UINT32 b1 = rd_op_f16(c, in->src1, in->literal, !!(in->op_sel_hi & 2), false, !!(in->abs_mask & 2));
            UINT32 r0, r1;
            if (in->op == 0x11u)      { r0 = emit_f32_min(c, a0, b0); r1 = emit_f32_min(c, a1, b1); }
            else                      { r0 = emit_f32_max(c, a0, b0); r1 = emit_f32_max(c, a1, b1); }
            r0 = apply_f32_omod_clamp(c, r0, 0, in->clamp);
            r1 = apply_f32_omod_clamp(c, r1, 0, in->clamp);
            wr_v_u32(c, dv, pack_f16x2(c, r0, r1));
            break;
        }
        case 0x13u: /* v_dot2_f32_f16 */
        {
            UINT32 a0 = rd_op_f16(c, in->src0, in->literal, !!(in->op_sel & 1),    false, !!(in->neg_mask & 1));
            UINT32 a1 = rd_op_f16(c, in->src0, in->literal, !!(in->op_sel_hi & 1), false, !!(in->abs_mask & 1));
            UINT32 b0 = rd_op_f16(c, in->src1, in->literal, !!(in->op_sel & 2),    false, !!(in->neg_mask & 2));
            UINT32 b1 = rd_op_f16(c, in->src1, in->literal, !!(in->op_sel_hi & 2), false, !!(in->abs_mask & 2));
            UINT32 c0 = rd_op_f32(c, in->src2, in->literal, false, !!(in->neg_mask & 4));
            UINT32 acc = emit_glsl3(c, GLSLstd450Fma, c->t_f32, a1, b1, emit_glsl3(c, GLSLstd450Fma, c->t_f32, a0, b0, c0));
            wr_v_f32(c, dv, apply_f32_omod_clamp(c, acc, 0, in->clamp));
            break;
        }
        case 0x14u: case 0x15u: /* v_dot2_i32_i16 / v_dot2_u32_u16 */
        {
            bool sgn = (in->op == 0x14u);
            UINT32 a0 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel & 1), sgn);
            UINT32 a1 = rd_op_u16(c, in->src0, in->literal, !!(in->op_sel_hi & 1), sgn);
            UINT32 b0 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel & 2), sgn);
            UINT32 b1 = rd_op_u16(c, in->src1, in->literal, !!(in->op_sel_hi & 2), sgn);
            UINT32 c0 = rd_op_u32(c, in->src2, in->literal);
            UINT32 acc = emit_binop(c, SpvOpIAdd, c->t_u32, c0,
                    emit_binop(c, SpvOpIAdd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, a0, b0), emit_binop(c, SpvOpIMul, c->t_u32, a1, b1)));
            wr_v_u32(c, dv, acc);
            break;
        }
        case 0x16u: /* v_dot4_i32_i8: sum of four signed byte products plus src2 */
        {
            UINT32 src0 = rd_op_u32(c, in->src0, in->literal);
            UINT32 src1 = rd_op_u32(c, in->src1, in->literal);
            UINT32 acc = rd_op_u32(c, in->src2, in->literal);
            UINT32 k;

            for (k = 0; k < 4; ++k)
            {
                UINT32 sh = const_u32(c, k * 8u);
                UINT32 ab = sext_i8(c, src0, sh);
                UINT32 bb = sext_i8(c, src1, sh);
                acc = emit_binop(c, SpvOpIAdd, c->t_u32, acc, emit_binop(c, SpvOpIMul, c->t_u32, ab, bb));
            }
            wr_v_u32(c, dv, acc);
            break;
        }
        case 0x20u: /* v_fma_mix_f32 */
        case 0x21u: /* v_fma_mixlo_f16 */
        case 0x22u: /* v_fma_mixhi_f16 */
        {
            /* Each src[i] is f16 if (op_sel_hi & (1<<i)) else f32; op_sel[i] picks hi half; abs_mask[i] is ABS; neg_mask[i] is NEG! */
            UINT16 srcs[3] = { in->src0, in->src1, in->src2 };
            UINT32 fv[3];
            UINT32 k;
            for (k = 0; k < 3; ++k)
            {
                if (in->op_sel_hi & (1u << k))
                    fv[k] = rd_op_f16(c, srcs[k], in->literal, !!(in->op_sel & (1u << k)),
                            !!(in->abs_mask & (1u << k)), !!(in->neg_mask & (1u << k)));
                else
                    fv[k] = rd_op_f32(c, srcs[k], in->literal,
                            !!(in->abs_mask & (1u << k)), !!(in->neg_mask & (1u << k)));
            }
            r = apply_f32_omod_clamp(c, emit_glsl3(c, GLSLstd450Fma, c->t_f32, fv[0], fv[1], fv[2]), 0, in->clamp);
            if (in->op == 0x20u)      wr_v_f32(c, dv, r);
            else if (in->op == 0x21u) wr_v_f16_half(c, dv, r, false);
            else                      wr_v_f16_half(c, dv, r, true);
            break;
        }
        default:
            note_unhandled_op(c, GFX10_ENC_VOP3P, in->op);
            break;
        }
        break;
    }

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
        else if (in->op != 0x1fu && in->op != 0x20u) /* s_gl1_inv / s_dcache_inv are no-ops here */
            note_unhandled_op(c, GFX10_ENC_SMEM, in->op); /* s_memtime, s_memrealtime, s_atc_probe, ... */

        if (nwords)
        {
            const struct sgpr_prov *bp = (in->sbase < MAX_SGPRS) ? &c->prov[in->sbase] : NULL;
            UINT32 off_id = const_u32(c, (UINT32)in->offset);
            if (in->soffset != GFX10_OP_NULL && in->soffset < MAX_SGPRS)
                off_id = emit_binop(c, SpvOpIAdd, c->t_u32, off_id, rd_s_u32(c, in->soffset));
            if (bp && bp->has_addr_offset)
                off_id = emit_binop(c, SpvOpIAdd, c->t_u32, off_id, rd_s_u32(c, in->sbase));

            if (in->op <= 0x04u && bp && bp->kind == PROV_CODE_PC)
            {
                /* Scalar load from constant table embedded in shader's own code via s_getpc_b64 */
                UINT32 cvar = ensure_code_data_var(c);
                UINT32 k;
                for (k = 0; k < nwords && (in->dst + k) < MAX_SGPRS; ++k)
                {
                    UINT32 bo = k ? emit_binop(c, SpvOpIAdd, c->t_u32, off_id, const_u32(c, k * 4u)) : off_id;
                    if (cvar)
                    {
                        UINT32 dw = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, bo, const_u32(c, 2));
                        if (c->code_data_start_dw)
                            dw = emit_binop(c, SpvOpISub, c->t_u32, dw, const_u32(c, c->code_data_start_dw));
                        dw = emit_glsl2(c, GLSLstd450UMin, c->t_u32, dw,
                                const_u32(c, c->code_data_len_dw ? (c->code_data_len_dw - 1u) : 0u));
                        {
                            UINT32 ptr = alloc_id(c);
                            spv_op(&c->sec_body, SpvOpAccessChain, 5);
                            spv_put(&c->sec_body, c->t_ptr_priv_u32);
                            spv_put(&c->sec_body, ptr);
                            spv_put(&c->sec_body, cvar);
                            spv_put(&c->sec_body, dw);
                            wr_s_u32(c, in->dst + k, emit_load(c, c->t_u32, ptr));
                        }
                    }
                    else
                        wr_s_u32(c, in->dst + k, const_u32(c, 0));
                    memset(&c->prov[in->dst + k], 0, sizeof(c->prov[in->dst + k]));
                }
            }
            else if (in->op <= 0x04u && bp && bp->kind == PROV_SPILL_TABLE
                    && (in->offset + bp->static_byte_off) >= 0 && ((in->offset + bp->static_byte_off) & 3) == 0
                    && (in->soffset == GFX10_OP_NULL || in->soffset == 128u))
            {
                /* Compute spilled user-data table load: byte offset 4*(N - 16) -> user-data index N */
                INT32 eff_off = in->offset + bp->static_byte_off;
                UINT32 k, rli;
                for (k = 0; k < nwords && (in->dst + k) < MAX_SGPRS; ++k)
                {
                    UINT32 ud = 16u + ((UINT32)eff_off >> 2) + k;
                    memset(&c->prov[in->dst + k], 0, sizeof(c->prov[in->dst + k]));
                    c->s_rsrc1_bits[in->dst + k] = 0;
                    c->dbg_s_wr_info[in->dst + k] = ((UINT32)in->enc << 24) | ((UINT32)in->op << 12) | (in->sbase & 0xfffu);
                    for (rli = 0; rli < c->prog->root_layout_count; ++rli)
                    {
                        const struct xs_fssm_root_layout *rl = &c->prog->root_layout[rli];
                        if (rl->num_sgprs > 0 && ud >= rl->first_user_data && ud < rl->first_user_data + rl->num_sgprs)
                        {
                            seed_root_param_sgpr(c, rl, in->dst + k, ud - rl->first_user_data, true);
                            break;
                        }
                    }
                }
            }
            else if (in->op <= 0x04u && bp
                    && (bp->kind == PROV_DESC_TABLE || bp->kind == PROV_RES_HEAP_BASE || bp->kind == PROV_SMP_HEAP_BASE)
                    && (nwords == 4 || nwords == 8 || nwords == 16))
            {
                /* Descriptor load from table/heap -> propagate exact CBV/SRV/UAV/SAMPLER provenance! */
                struct sgpr_prov base = *bp;
                bool is_smp = (base.kind == PROV_SMP_HEAP_BASE);
                UINT32 stride_shift, sgpr_stride, n_descs, rel_idx, heap_idx0 = 0, dk;
                UINT32 static_desc_off0 = 0, literal_offset = 0, k;
                bool fixed_slot;
                if (base.kind == PROV_DESC_TABLE)
                    is_smp = is_desc_table_sampler(c, base.root_slot);
                stride_shift = is_smp ? 4u : 5u; /* 16B sampler / 32B view */
                sgpr_stride  = is_smp ? 4u : 8u; /* 4 SGPRs sampler / 8 SGPRs view */
                n_descs      = (nwords <= sgpr_stride) ? 1u : (nwords / sgpr_stride);
                if (base.kind == PROV_DESC_TABLE)
                    static_desc_off0 = base.static_offset_descs + ((UINT32)in->offset >> stride_shift);
                fixed_slot = base.kind == PROV_DESC_TABLE && !is_smp && find_const_u32(c, off_id, &literal_offset);
                if (!fixed_slot)
                {
                    rel_idx = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, off_id, const_u32(c, stride_shift));
                    heap_idx0 = rel_idx;
                    if (base.kind == PROV_DESC_TABLE)
                        heap_idx0 = emit_binop(c, SpvOpIAdd, c->t_u32, table_base_to_xbox(c, base.pc_table_idx),
                                emit_binop(c, SpvOpIAdd, c->t_u32, const_u32(c, base.static_offset_descs), rel_idx));
                }
                /* The load replaces every destination SGPR, including a previous V# stride.
                 * The address pair itself can lie inside the destination. */
                for (k = 0; k < nwords && in->dst + k < MAX_SGPRS; ++k)
                {
                    memset(&c->prov[in->dst + k], 0, sizeof(c->prov[0]));
                    c->s_rsrc1_bits[in->dst + k] = 0;
                    c->s_const_valid[in->dst + k] = false;
                }
                for (dk = 0; dk < n_descs; ++dk)
                {
                    UINT32 dst_s = in->dst + dk * sgpr_stride;
                    enum prov_kind dst_kind = is_smp ? PROV_HEAP_SAMPLER : PROV_HEAP_SRV;
                    UINT32 hidx, idx_var;
                    if (dst_s >= MAX_SGPRS) break;
                    if (base.kind == PROV_DESC_TABLE)
                        dst_kind = resolve_table_desc_kind(c, base.root_slot, static_desc_off0 + dk, nwords == 4);
                    if (fixed_slot)
                    {
                        hidx = table_slot_to_host(c, base.pc_table_idx,
                                base.static_offset_descs + (literal_offset >> stride_shift) + dk, false);
                    }
                    else
                    {
                        hidx = dk ? emit_binop(c, SpvOpIAdd, c->t_u32, heap_idx0, const_u32(c, dk)) : heap_idx0;
                        if (!is_smp)
                            hidx = translate_heap_idx(c, hidx);
                        else
                            hidx = emit_glsl2(c, GLSLstd450UMin, c->t_u32, hidx, const_u32(c, 2047u));
                    }
                    idx_var = store_desc_idx_var(c, dst_s, hidx, fixed_slot && has_fixed_table_base(c, base.pc_table_idx));
                    c->prov[dst_s].kind = dst_kind;
                    c->prov[dst_s].root_slot = base.root_slot;
                    c->prov[dst_s].dyn_idx_var = idx_var;
                    c->prov[dst_s].stride_bytes = (dst_kind == PROV_HEAP_CBV || dst_kind == PROV_ROOT_CBV) ? 16u : 0u;
                    if (!is_smp && nwords == 4 && dst_s + 2u < MAX_SGPRS)
                    {
                        for (k = 0; k < c->v_records_count; ++k)
                        {
                            UINT32 index;
                            if (c->v_records[k] != in->pc_dword) continue;
                            index = emit_glsl2(c, GLSLstd450UMin, c->t_u32, hidx, const_u32(c, XS_DESC_TYPED_BASE - 1u));
                            index = emit_binop(c, SpvOpIAdd, c->t_u32, index, const_u32(c, XS_DESC_RECORDS_BASE));
                            wr_s_u32(c, dst_s + 2u, emit_heap_metadata(c, index));
                            break;
                        }
                    }
                    if (!is_smp && dst_kind != PROV_HEAP_CBV && dst_kind != PROV_ROOT_CBV && c->t_synth_count > 0)
                    {
                        UINT32 ti;
                        for (ti = 0; ti < c->t_synth_count; ++ti)
                        {
                            if (c->t_synth[ti].pc_dword == in->pc_dword && c->t_synth[ti].dk == (UINT8)dk)
                            {
                                /* Synthesize RDNA2 GFX10 T# descriptor words 1..4 so GetDimensions() works! */
                                bool synth_uav = (dst_kind == PROV_HEAP_UAV || c->t_synth[ti].is_uav);
                                UINT8 eff_dim = c->t_synth[ti].dim & 7u;
                                bool is_ms;
                                UINT32 qcnt, qtype, qidx, tarr, tptr, img, qsz, lvls;
                                UINT32 w_dim, h_dim, d_dim, wm1, hm1, dm1, lm1, w1, w2, w3, w4;

                                if (synth_uav && eff_dim == 3u) eff_dim = 5u;
                                is_ms = (eff_dim == 6u || eff_dim == 7u);
                                qcnt = (eff_dim == 0u) ? 1u : (eff_dim == 2u || eff_dim == 5u || eff_dim == 7u) ? 3u : 2u;
                                qtype = (qcnt == 1u) ? c->t_u32 : (qcnt == 2u) ? c->t_v2u32 : c->t_v3u32;

                                c->used_image_query = true;
                                qidx = emit_load(c, c->t_u32, idx_var);
                                add_decor(c, qidx, SpvDecorationNonUniform);
                                if (synth_uav)
                                {
                                    ensure_img_dim_uav(c, eff_dim);
                                    tarr = ensure_heap_array(c, &c->var_heap_tex_dim_uav[eff_dim],
                                            c->t_img_dim_uav[eff_dim], c->mutable_heap_set);
                                    tptr = alloc_id(c);
                                    spv_op(&c->sec_body, SpvOpAccessChain, 5);
                                    spv_put(&c->sec_body, c->t_ptr_uc_img_dim_uav[eff_dim]); spv_put(&c->sec_body, tptr);
                                    spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, qidx);
                                    add_decor(c, tptr, SpvDecorationNonUniform);
                                    img = emit_load(c, c->t_img_dim_uav[eff_dim], tptr);
                                    add_decor(c, img, SpvDecorationNonUniform);
                                }
                                else
                                {
                                    ensure_img_dim_srv(c, eff_dim);
                                    tarr = ensure_heap_array(c, &c->var_heap_tex_dim_srv[eff_dim],
                                            c->t_img_dim_srv[eff_dim], c->mutable_heap_set);
                                    tptr = alloc_id(c);
                                    spv_op(&c->sec_body, SpvOpAccessChain, 5);
                                    spv_put(&c->sec_body, c->t_ptr_uc_img_dim_srv[eff_dim]); spv_put(&c->sec_body, tptr);
                                    spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, qidx);
                                    add_decor(c, tptr, SpvDecorationNonUniform);
                                    img = emit_load(c, c->t_img_dim_srv[eff_dim], tptr);
                                    add_decor(c, img, SpvDecorationNonUniform);
                                }

                                qsz = alloc_id(c);
                                if (is_ms || synth_uav)
                                {
                                    spv_op(&c->sec_body, SpvOpImageQuerySize, 4);
                                    spv_put(&c->sec_body, qtype); spv_put(&c->sec_body, qsz); spv_put(&c->sec_body, img);
                                    lvls = const_u32(c, 1);
                                }
                                else
                                {
                                    spv_op(&c->sec_body, SpvOpImageQuerySizeLod, 5);
                                    spv_put(&c->sec_body, qtype); spv_put(&c->sec_body, qsz);
                                    spv_put(&c->sec_body, img); spv_put(&c->sec_body, const_u32(c, 0));
                                    lvls = alloc_id(c);
                                    spv_op(&c->sec_body, SpvOpImageQueryLevels, 4);
                                    spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, lvls); spv_put(&c->sec_body, img);
                                }
                                w_dim = (qcnt == 1u) ? qsz : emit_extract(c, c->t_u32, qsz, 0);
                                h_dim = (qcnt >= 2u) ? emit_extract(c, c->t_u32, qsz, 1) : const_u32(c, 1);
                                d_dim = (qcnt >= 3u) ? emit_extract(c, c->t_u32, qsz, 2)
                                        : (eff_dim == 3u ? const_u32(c, 6) : const_u32(c, 1));
                                wm1 = emit_binop(c, SpvOpISub, c->t_u32,
                                        emit_glsl2(c, GLSLstd450UMax, c->t_u32, w_dim, const_u32(c, 1)), const_u32(c, 1));
                                hm1 = emit_binop(c, SpvOpISub, c->t_u32,
                                        emit_glsl2(c, GLSLstd450UMax, c->t_u32, h_dim, const_u32(c, 1)), const_u32(c, 1));
                                dm1 = emit_binop(c, SpvOpISub, c->t_u32,
                                        emit_glsl2(c, GLSLstd450UMax, c->t_u32, d_dim, const_u32(c, 1)), const_u32(c, 1));
                                lm1 = emit_binop(c, SpvOpISub, c->t_u32,
                                        emit_glsl2(c, GLSLstd450UMax, c->t_u32, lvls, const_u32(c, 1)), const_u32(c, 1));
                                w1 = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, wm1, const_u32(c, 3u)), const_u32(c, 30u));
                                w2 = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                                                emit_binop(c, SpvOpShiftRightLogical, c->t_u32, wm1, const_u32(c, 2u)),
                                                const_u32(c, 0xfffu)),
                                        emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                                                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, hm1, const_u32(c, 0x3fffu)),
                                                const_u32(c, 14u)));
                                w3 = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, lm1, const_u32(c, 0xfu)), const_u32(c, 16u));
                                w4 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, dm1, const_u32(c, 0x1fffu));
                                if (dst_s + 1u < MAX_SGPRS) wr_s_u32(c, dst_s + 1u, w1);
                                if (dst_s + 2u < MAX_SGPRS) wr_s_u32(c, dst_s + 2u, w2);
                                if (dst_s + 3u < MAX_SGPRS) wr_s_u32(c, dst_s + 3u, w3);
                                if (dst_s + 4u < MAX_SGPRS) wr_s_u32(c, dst_s + 4u, w4);
                                break;
                            }
                        }
                    }
                }
            }
            else
            {
                UINT32 words[16], k, count = min(nwords, MAX_SGPRS - min(in->dst, MAX_SGPRS));

                emit_buffer_read_dwords(c, in->sbase, off_id, count, words);
                for (k = 0; k < count; ++k) wr_s_u32(c, in->dst + k, words[k]);
            }
        }
        break;
    }

    case GFX10_ENC_MUBUF:
    case GFX10_ENC_MTBUF:
    {
        const struct sgpr_prov *bp = (in->sbase < MAX_SGPRS) ? &c->prov[in->sbase] : NULL;
        UINT32 rsrc1_stride = (in->sbase + 1 < MAX_SGPRS)
                ? ((c->s_rsrc1_bits[in->sbase + 1] >> 16) & 0x3fffu) : 0u;
        UINT32 static_stride = rsrc1_stride ? rsrc1_stride
                : ((bp && bp->stride_bytes) ? bp->stride_bytes : 0u);
        bool is_cbv_prov = (bp && (bp->kind == PROV_HEAP_CBV || bp->kind == PROV_ROOT_CBV));
        bool is_mubuf_fmt_load  = (in->enc == GFX10_ENC_MUBUF && (in->op <= 3u || (in->op >= 0x80u && in->op <= 0x83u)));
        bool is_mubuf_fmt_store = (in->enc == GFX10_ENC_MUBUF && ((in->op >= 4u && in->op <= 7u) || (in->op >= 0x84u && in->op <= 0x87u)));
        /* Typed buffers have element size <= 16 bytes and live in the descriptor heap; large StructuredBuffers
         * (e.g. rsrc1_stride=192 in CS_ScreenProbes_ActivateProbes), CBVs, and root descriptors skip typed twins. */
        bool can_be_typed = (bp && (bp->kind == PROV_HEAP_SRV || bp->kind == PROV_HEAP_UAV || bp->kind == PROV_DESC_TABLE))
                && (static_stride == 0 || static_stride <= 16u);
        bool indexed_rows = in->enc == GFX10_ENC_MUBUF && in->op == 0x0eu && in->idxen && !in->offen
                && !(in->offset & 15) && bp && !bp->has_addr_offset
                && (in->soffset == 128u || in->soffset == GFX10_OP_NULL);
        UINT32 slot_meta = 0, stride_id = 0, raw_idx = 0, extra_bo = const_u32(c, (UINT32)in->offset);
        bool has_extra = (in->offset != 0);
        UINT32 byte_off, elem_idx = 0;

        if ((in->idxen && !static_stride && !is_cbv_prov)
                || ((is_mubuf_fmt_load || is_mubuf_fmt_store) && can_be_typed)
                || in->enc == GFX10_ENC_MTBUF)
            slot_meta = emit_heap_slot_meta(c, in->sbase);

        if ((c->a8_rt_mask & XS_SHADER_WIDE_BUFFER_SRV) && indexed_rows && slot_meta)
        {
            enum prov_kind kind;
            UINT32 slot = emit_heap_desc_idx(c, in->sbase, &kind);

            if (slot && kind == PROV_HEAP_SRV)
            {
                bool non_uniform = bp->dyn_idx_var && !get_fixed_desc_idx(c, in->sbase) && !cur_sbase_uniform(c);
                bool grouped = can_group_buffer_rows(in, remaining);
                UINT32 fn = ensure_wide_buffer_srv(c, non_uniform, grouped);
                UINT32 row_offset = const_u32(c, (UINT32)in->offset >> 4);
                UINT32 args[] = {slot, rd_v_u32(c, in->vaddr), row_offset, slot_meta};
                UINT32 count = grouped ? 3 : 1, i, k, result;

                result = emit_fn_call_n(c, grouped ? c->t_wide_buffer_rows : c->t_v4u32, fn, ARRAY_SIZE(args), args);
                for (i = 0; i < count; ++i)
                {
                    UINT32 row = grouped ? emit_extract(c, c->t_v4u32, result, i) : result;

                    c->cur_pc = in[i].pc_dword;
                    for (k = 0; k < 4; ++k) wr_v_u32(c, in[i].vdata + k, emit_extract(c, c->t_u32, row, k));
                }
                return count;
            }
        }

        if (bp && bp->has_addr_offset)
        {
            UINT32 sa = rd_s_u32(c, in->sbase);
            extra_bo = has_extra ? emit_binop(c, SpvOpIAdd, c->t_u32, extra_bo, sa) : sa;
            has_extra = true;
        }
        if (in->soffset != GFX10_OP_NULL && in->soffset != 128u) /* 128 = inline constant 0 */
        {
            UINT32 so = rd_op_u32(c, in->soffset, 0);
            extra_bo = has_extra ? emit_binop(c, SpvOpIAdd, c->t_u32, extra_bo, so) : so;
            has_extra = true;
        }
        if (in->offen)
        {
            UINT32 vo = rd_v_u32(c, in->idxen ? (in->vaddr + 1) : in->vaddr);
            extra_bo = has_extra ? emit_binop(c, SpvOpIAdd, c->t_u32, extra_bo, vo) : vo;
            has_extra = true;
        }

        if (is_mubuf_fmt_load && can_be_typed && slot_meta && in->idxen && !has_extra && !static_stride)
        {
            enum prov_kind kind;
            UINT32 heap_idx = emit_heap_desc_idx(c, in->sbase, &kind);

            if (heap_idx)
            {
                bool is_d16 = in->op >= 0x80u;
                UINT32 n = (in->op & 3u) + 1u;

                elem_idx = rd_v_u32(c, in->vaddr);
                emit_typed_mubuf_format_load(c, in->sbase, kind, heap_idx, elem_idx, 0, slot_meta, n, in->vdata, is_d16);
                break;
            }
        }

        if (in->idxen || ((is_mubuf_fmt_load || is_mubuf_fmt_store) && can_be_typed && has_extra))
        {
            if (static_stride)
                stride_id = const_u32(c, static_stride);
            else if (is_cbv_prov)
                stride_id = const_u32(c, 16u);
            else if (slot_meta)
                stride_id = emit_stride_from_meta(c, slot_meta);
            else
                stride_id = const_u32(c, 4u);
        }

        if (in->idxen)
        {
            UINT32 idx_b;
            raw_idx = rd_v_u32(c, in->vaddr);
            idx_b = emit_binop(c, SpvOpIMul, c->t_u32, raw_idx, stride_id);
            byte_off = has_extra ? emit_binop(c, SpvOpIAdd, c->t_u32, extra_bo, idx_b) : idx_b;
        }
        else
        {
            raw_idx = const_u32(c, 0);
            byte_off = extra_bo;
        }

        if ((is_mubuf_fmt_load || is_mubuf_fmt_store) && can_be_typed)
        {
            if (has_extra)
            {
                UINT32 extra_el = emit_binop(c, SpvOpUDiv, c->t_u32, extra_bo, stride_id);
                elem_idx = in->idxen ? emit_binop(c, SpvOpIAdd, c->t_u32, raw_idx, extra_el) : extra_el;
            }
            else
            {
                elem_idx = raw_idx;
            }
        }

        /* Add sub-dword view start offset (only nonzero for unaligned FirstElement on raw/MTBUF R8/R16 views) */
        if (slot_meta)
        {
            UINT32 sub_off = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpShiftRightLogical, c->t_u32, slot_meta, const_u32(c, 14)), const_u32(c, 3));
            byte_off = emit_binop(c, SpvOpIAdd, c->t_u32, byte_off, sub_off);
        }

        if (is_mubuf_fmt_load)
        {
            bool is_d16 = (in->op >= 0x80u);
            UINT32 n = is_d16 ? ((in->op - 0x80u) + 1u) : (in->op + 1u);
            emit_mubuf_format_load(c, in->sbase, elem_idx, byte_off, can_be_typed ? slot_meta : 0u, n, in->vdata, is_d16);
        }
        else if (is_mubuf_fmt_store)
        {
            bool is_d16 = (in->op >= 0x84u);
            UINT32 sw = is_d16 ? ((in->op - 0x84u) + 1u) : ((in->op - 4u) + 1u);
            emit_mubuf_format_store(c, in->sbase, elem_idx, byte_off, can_be_typed ? slot_meta : 0u, sw, in->vdata, is_d16);
        }
        else if (in->enc == GFX10_ENC_MUBUF && in->op >= 0x08u && in->op <= 0x0bu)
        {
            /* buffer_load_ubyte / sbyte / ushort / sshort */
            struct buffer_read_source source = {0};
            bool is_byte = (in->op == 0x08u || in->op == 0x09u);
            bool is_sgn  = (in->op == 0x09u || in->op == 0x0bu);
            UINT32 dw, sh, wid;

            resolve_window_read_source(c, &source, in->sbase, slot_meta);
            dw = emit_buffer_read(c, &source, in->sbase, byte_off, false);
            sh = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, byte_off, const_u32(c, is_byte ? 3u : 2u)), const_u32(c, 3));
            wid = const_u32(c, is_byte ? 8u : 16u);
            if (is_sgn)
                r = emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, emit_bitcast(c, c->t_i32, dw), sh, wid));
            else
                r = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, dw, sh, wid);
            wr_v_u32(c, in->vdata, r);
        }
        else if (in->enc == GFX10_ENC_MTBUF)
        {
            if (in->op <= 3u)
                emit_typed_buffer_load(c, in->sbase, byte_off, in->tbuf_fmt, in->op + 1u, in->vdata, false);
            else if (in->op >= 8u && in->op <= 11u)
                emit_typed_buffer_load(c, in->sbase, byte_off, in->tbuf_fmt, (in->op - 8u) + 1u, in->vdata, true);
            else if (in->op >= 4u && in->op <= 7u)
            {
                emit_buffer_write_dwords(c, in->sbase, byte_off, in->op - 3u, in->vdata, NULL);
            }
            else
            {
                note_gap(c, XS_GAP_APPROX, GFX10_ENC_MTBUF, in->op);
            }
        }
        else if (in->op >= 0x0cu && in->op <= 0x0fu)
        {
            struct buffer_read_source source = {0};
            UINT32 words[4], k, n = 1;

            if (in->op == 0x0du) n = 2;
            else if (in->op == 0x0fu) n = 3;
            else if (in->op == 0x0eu) n = 4;
            if ((c->prog->stage == XS_STAGE_CS || c->opt_all_stage_wide_srv)
                    && indexed_rows && can_group_buffer_rows(in, remaining)
                    && (bp->kind == PROV_HEAP_SRV || (bp->kind == PROV_DESC_TABLE
                    && resolve_table_desc_kind_impl(c, bp->root_slot, bp->static_offset_descs, true) == PROV_HEAP_SRV)))
            {
                emit_scalar_buffer_rows(c, in, byte_off, slot_meta);
                return 3;
            }
            resolve_window_read_source(c, &source, in->sbase, slot_meta);
            emit_buffer_read_dwords_from_source(c, &source, in->sbase, byte_off, n, words);
            for (k = 0; k < n; ++k) wr_v_u32(c, in->vdata + k, words[k]);
        }
        else if (in->op == 0x18u || in->op == 0x1au) /* buffer_store_byte / short */
        {
            bool is_byte = (in->op == 0x18u);
            UINT32 sh = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, byte_off, const_u32(c, is_byte ? 3u : 2u)), const_u32(c, 3));
            UINT32 m0 = const_u32(c, is_byte ? 0xffu : 0xffffu);
            UINT32 clr = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, m0, sh));
            UINT32 ins = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                    emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_v_u32(c, in->vdata), m0), sh);
            emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicAnd, clr, false, 0, false, 0);
            emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicOr,  ins, false, 0, false, 0);
        }
        else if (in->op >= 0x1cu && in->op <= 0x1fu)
        {
            UINT32 sw = 1;
            if (in->op == 0x1du) sw = 2;
            else if (in->op == 0x1fu) sw = 3;
            else if (in->op == 0x1eu) sw = 4;
            emit_buffer_write_dwords(c, in->sbase, byte_off, sw, in->vdata, NULL);
        }
        else if (in->op >= 0x30u && in->op <= 0x3bu) /* buffer_atomic_* (32-bit) */
        {
            bool rtn = in->glc;
            switch (in->op)
            {
            case 0x30u: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicExchange, rd_v_u32(c, in->vdata), false, 0, rtn, in->vdata); break;
            case 0x31u: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicCompareExchange, rd_v_u32(c, in->vdata), true, rd_v_u32(c, in->vdata + 1), rtn, in->vdata); break;
            case 0x32u: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicIAdd, rd_v_u32(c, in->vdata), false, 0, rtn, in->vdata); break;
            case 0x33u: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicISub, rd_v_u32(c, in->vdata), false, 0, rtn, in->vdata); break;
            case 0x35u: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicSMin, rd_v_u32(c, in->vdata), false, 0, rtn, in->vdata); break;
            case 0x36u: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicUMin, rd_v_u32(c, in->vdata), false, 0, rtn, in->vdata); break;
            case 0x37u: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicSMax, rd_v_u32(c, in->vdata), false, 0, rtn, in->vdata); break;
            case 0x38u: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicUMax, rd_v_u32(c, in->vdata), false, 0, rtn, in->vdata); break;
            case 0x39u: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicAnd,  rd_v_u32(c, in->vdata), false, 0, rtn, in->vdata); break;
            case 0x3au: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicOr,   rd_v_u32(c, in->vdata), false, 0, rtn, in->vdata); break;
            case 0x3bu: emit_buffer_atomic_u32(c, in->sbase, byte_off, SpvOpAtomicXor,  rd_v_u32(c, in->vdata), false, 0, rtn, in->vdata); break;
            default: note_unhandled_op(c, in->enc, in->op); break;
            }
        }
        else if (in->enc == GFX10_ENC_MUBUF &&
                (in->op == 0x50u || in->op == 0x51u || in->op == 0x52u ||
                 (in->op >= 0x55u && in->op <= 0x5bu)))
        {
            enum u64_atomic_op kind = U64_ADD;

            switch (in->op)
            {
            case 0x50u: kind = U64_SWAP; break;
            case 0x51u: kind = U64_CAS; break;
            case 0x52u: kind = U64_ADD; break;
            case 0x55u: kind = U64_SMIN; break;
            case 0x56u: kind = U64_UMIN; break;
            case 0x57u: kind = U64_SMAX; break;
            case 0x58u: kind = U64_UMAX; break;
            case 0x59u: kind = U64_AND; break;
            case 0x5au: kind = U64_OR; break;
            default:    kind = U64_XOR; break;
            }
            emit_buffer_atomic_x2(c, in, byte_off, kind);
        }
        else if (in->op == 0x71u || in->op == 0x72u) /* buffer_gl0_inv / buffer_gl1_inv (cache invalidate nop) */
        {
            break;
        }
        else
        {
            note_unhandled_op(c, in->enc, in->op);
        }
        break;
    }

    case GFX10_ENC_DS:
    {
        UINT32 dv = (in->dst >= GFX10_OP_VGPR0) ? (in->dst - GFX10_OP_VGPR0) : 0u;
        if (in->op == 0x35u) /* ds_swizzle_b32 (cross-lane shuffle, no LDS needed) */
        {
            UINT32 off = (UINT32)in->offset & 0xffffu;
            UINT32 quad_index = off & 3u;
            UINT32 my_lane, x, src_lane;

            if (c->prog->stage == XS_STAGE_PS && (off & 0x8000u) && (off & 0xffu) == quad_index * 0x55u)
            {
                UINT32 exec = load_exec_bool(c);
                UINT32 value = emit_quad_op(c, SpvOpGroupNonUniformQuadBroadcast, c->t_u32,
                        rd_v_u32(c, in->vaddr), quad_index);
                if (exec != c->c_true)
                {
                    UINT32 active = emit_quad_op(c, SpvOpGroupNonUniformQuadBroadcast, c->t_bool, exec, quad_index);
                    value = emit_triop(c, SpvOpSelect, c->t_u32, active, value, const_u32(c, 0));
                }
                wr_v_u32(c, dv, value);
                break;
            }

            my_lane = load_subgroup_lane_id(c);
            x = rd_v_u32(c, in->vaddr);
            if (off & 0x8000u)
            {
                UINT32 sel = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, my_lane, const_u32(c, 3));
                UINT32 sh  = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, sel, const_u32(c, 1));
                UINT32 pk  = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                        emit_binop(c, SpvOpShiftRightLogical, c->t_u32, const_u32(c, off & 0xffu), sh), const_u32(c, 3));
                src_lane = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, my_lane, const_u32(c, ~3u)), pk);
            }
            else
            {
                UINT32 am = off & 0x1fu, om = (off >> 5) & 0x1fu, xm = (off >> 10) & 0x1fu;
                src_lane = emit_binop(c, SpvOpBitwiseXor, c->t_u32,
                        emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                                emit_binop(c, SpvOpBitwiseAnd, c->t_u32, my_lane, const_u32(c, am)),
                                const_u32(c, om)),
                        const_u32(c, xm));
                src_lane = emit_binop(c, SpvOpBitwiseOr, c->t_u32, src_lane,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, my_lane, const_u32(c, ~31u)));
            }
            wr_v_u32(c, dv, emit_exec_shuffle(c, x, src_lane, const_u32(c, 0)));
            break;
        }
        if (in->op == 0xb3u) /* ds_bpermute_b32: gather vdata from lane ((vaddr + offset) >> 2) */
        {
            UINT32 at = emit_binop(c, SpvOpIAdd, c->t_u32, rd_v_u32(c, in->vaddr), const_u32(c, in->offset0));
            UINT32 src_lane = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpShiftRightLogical, c->t_u32, at, const_u32(c, 2)), const_u32(c, 31));
            UINT32 half_base = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, load_subgroup_lane_id(c), const_u32(c, ~31u));

            /* Wave64 executes this instruction independently in each half. */
            src_lane = emit_binop(c, SpvOpBitwiseOr, c->t_u32, half_base, src_lane);
            wr_v_u32(c, dv, emit_exec_shuffle(c, rd_v_u32(c, in->vdata), src_lane, const_u32(c, 0)));
            break;
        }
        if (in->op == 0x14u) /* ds_nop */
            break;

        if (c->lds_var)
        {
            UINT32 va = rd_v_u32(c, in->vaddr);
            UINT32 ba = emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset));
            UINT32 k;
            switch (in->op)
            {
            case 0x0du: /* ds_write_b32 */
                lds_write_dw(c, ba, rd_v_u32(c, in->vdata));
                break;
            case 0x0eu: /* ds_write2_b32 */
            case 0x0fu: /* ds_write2st64_b32 */
            {
                UINT32 sc = (in->op == 0x0fu) ? 256u : 4u;
                UINT32 exec = c->bb_exec_b[c->w64_folded && c->w64_half];

                if (c->track_lds_alignment && !(c->lds_dwords & 1) && sc == 4u
                        && !(in->offset0 & 1) && in->offset0 + 1u == in->offset1 && lds_address_aligned(c, va, exec))
                {
                    UINT32 addr = emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset0 * sc));

                    lds_write_aligned_pair(c, addr, rd_v_u32(c, in->vdata), rd_v_u32(c, in->vdata2), load_exec_bool(c));
                    break;
                }
                lds_write_dw(c, emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset0 * sc)), rd_v_u32(c, in->vdata));
                lds_write_dw(c, emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset1 * sc)), rd_v_u32(c, in->vdata2));
                break;
            }
            case 0x1eu: /* ds_write_b8 */
            case 0x1fu: /* ds_write_b16 */
            case 0xa0u: /* ds_write_b8_d16_hi */
            case 0xa1u: /* ds_write_b16_d16_hi */
            {
                bool is_b8 = (in->op == 0x1eu || in->op == 0xa0u);
                bool is_hi = (in->op == 0xa0u || in->op == 0xa1u);
                UINT32 sh = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, ba, const_u32(c, is_b8 ? 3u : 2u)), const_u32(c, 3));
                UINT32 m0 = const_u32(c, is_b8 ? 0xffu : 0xffffu);
                UINT32 clr = emit_unop(c, SpvOpNot, c->t_u32, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, m0, sh));
                UINT32 src = rd_v_u32(c, in->vdata);
                UINT32 ins;
                if (is_hi) src = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, src, const_u32(c, 16));
                ins = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, src, m0), sh);
                lds_atomic_dw(c, SpvOpAtomicAnd, ba, clr, false, 0, false, 0);
                lds_atomic_dw(c, SpvOpAtomicOr,  ba, ins, false, 0, false, 0);
                break;
            }
            case 0x4du: /* ds_write_b64 */
                lds_store_u64(c, ba, rd_v_u32(c, in->vdata), rd_v_u32(c, in->vdata + 1));
                break;
            case 0x4eu: /* ds_write2_b64 */
            case 0x4fu: /* ds_write2st64_b64 */
            {
                UINT32 sc = (in->op == 0x4fu) ? 512u : 8u;
                UINT32 a0 = emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset0 * sc));
                UINT32 a1 = emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset1 * sc));
                lds_store_u64(c, a0, rd_v_u32(c, in->vdata), rd_v_u32(c, in->vdata + 1));
                lds_store_u64(c, a1, rd_v_u32(c, in->vdata2), rd_v_u32(c, in->vdata2 + 1));
                break;
            }
            case 0xdeu: /* ds_write_b96 */
            case 0xdfu: /* ds_write_b128 */
            {
                UINT32 nw = (in->op == 0xdeu) ? 3u : 4u;
                for (k = 0; k < nw; ++k)
                    lds_write_dw(c, k ? emit_binop(c, SpvOpIAdd, c->t_u32, ba, const_u32(c, k * 4u)) : ba, rd_v_u32(c, in->vdata + k));
                break;
            }
            case 0x36u: /* ds_read_b32 */
                wr_v_u32(c, dv, lds_read_dw(c, ba));
                break;
            case 0x37u: /* ds_read2_b32 */
            case 0x38u: /* ds_read2st64_b32 */
            {
                UINT32 sc = (in->op == 0x38u) ? 256u : 4u;
                UINT32 exec = c->bb_exec_b[c->w64_folded && c->w64_half], r0, r1;

                if (c->track_lds_alignment && !(c->lds_dwords & 1) && sc == 4u
                        && !(in->offset0 & 1) && in->offset0 + 1u == in->offset1 && lds_address_aligned(c, va, exec))
                {
                    UINT32 addr = emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset0 * sc));
                    lds_read_aligned_pair(c, addr, lds_address_aligned(c, va, 0) ? 0 : exec, &r0, &r1);
                }
                else
                {
                    r0 = lds_read_dw(c, emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset0 * sc)));
                    r1 = lds_read_dw(c, emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset1 * sc)));
                }
                wr_v_u32(c, dv, r0);
                wr_v_u32(c, dv + 1, r1);
                break;
            }
            case 0x39u: case 0x3au: case 0x3bu: case 0x3cu: /* ds_read_{i8,u8,i16,u16} */
            case 0xa4u: case 0xa5u: case 0xa6u: case 0xa7u: /* ds_read_{i8,u8,i16,u16}_d16_hi */
            {
                bool is_hi = (in->op >= 0xa4u);
                bool is_b8 = (in->op == 0x39u || in->op == 0x3au || in->op == 0xa4u || in->op == 0xa5u);
                bool is_signed = (in->op == 0x39u || in->op == 0x3bu || in->op == 0xa4u || in->op == 0xa6u);
                UINT32 word = lds_read_dw(c, ba);
                UINT32 sh = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, ba, const_u32(c, is_b8 ? 3u : 2u)), const_u32(c, 3));
                UINT32 wid = const_u32(c, is_b8 ? 8u : 16u);
                UINT32 val = is_signed
                        ? emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32, emit_bitcast(c, c->t_i32, word), sh, wid))
                        : emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, word, sh, wid);
                if (is_hi)
                {
                    UINT32 old = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_v_u32(c, dv), const_u32(c, 0xffffu));
                    UINT32 hi  = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, val, const_u32(c, 0xffffu)), const_u32(c, 16));
                    wr_v_u32(c, dv, emit_binop(c, SpvOpBitwiseOr, c->t_u32, old, hi));
                }
                else
                {
                    wr_v_u32(c, dv, val);
                }
                break;
            }
            case 0x76u: /* ds_read_b64 */
            {
                UINT32 r0, r1;
                lds_load_u64(c, ba, &r0, &r1);
                wr_v_u32(c, dv, r0);
                wr_v_u32(c, dv + 1, r1);
                break;
            }
            case 0x77u: /* ds_read2_b64 */
            case 0x78u: /* ds_read2st64_b64 */
            {
                UINT32 sc = (in->op == 0x78u) ? 512u : 8u;
                UINT32 a0 = emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset0 * sc));
                UINT32 a1 = emit_binop(c, SpvOpIAdd, c->t_u32, va, const_u32(c, (UINT32)in->offset1 * sc));
                UINT32 q0, q1, q2, q3;
                lds_load_u64(c, a0, &q0, &q1);
                lds_load_u64(c, a1, &q2, &q3);
                wr_v_u32(c, dv + 0, q0); wr_v_u32(c, dv + 1, q1);
                wr_v_u32(c, dv + 2, q2); wr_v_u32(c, dv + 3, q3);
                break;
            }
            case 0xfeu: /* ds_read_b96 */
            case 0xffu: /* ds_read_b128 */
            {
                UINT32 nw = (in->op == 0xfeu) ? 3u : 4u, vals[4];
                for (k = 0; k < nw; ++k)
                    vals[k] = lds_read_dw(c, k ? emit_binop(c, SpvOpIAdd, c->t_u32, ba, const_u32(c, k * 4u)) : ba);
                for (k = 0; k < nw; ++k)
                    wr_v_u32(c, dv + k, vals[k]);
                break;
            }
            case 0x00u: case 0x20u: lds_atomic_dw(c, SpvOpAtomicIAdd, ba, rd_v_u32(c, in->vdata), false, 0, in->op == 0x20u, dv); break;
            case 0x01u: case 0x21u: lds_atomic_dw(c, SpvOpAtomicISub, ba, rd_v_u32(c, in->vdata), false, 0, in->op == 0x21u, dv); break;
            case 0x05u: case 0x25u: lds_atomic_dw(c, SpvOpAtomicSMin, ba, rd_v_u32(c, in->vdata), false, 0, in->op == 0x25u, dv); break;
            case 0x06u: case 0x26u: lds_atomic_dw(c, SpvOpAtomicSMax, ba, rd_v_u32(c, in->vdata), false, 0, in->op == 0x26u, dv); break;
            case 0x07u: case 0x27u: lds_atomic_dw(c, SpvOpAtomicUMin, ba, rd_v_u32(c, in->vdata), false, 0, in->op == 0x27u, dv); break;
            case 0x08u: case 0x28u: lds_atomic_dw(c, SpvOpAtomicUMax, ba, rd_v_u32(c, in->vdata), false, 0, in->op == 0x28u, dv); break;
            case 0x09u: case 0x29u: lds_atomic_dw(c, SpvOpAtomicAnd,  ba, rd_v_u32(c, in->vdata), false, 0, in->op == 0x29u, dv); break;
            case 0x0au: case 0x2au: lds_atomic_dw(c, SpvOpAtomicOr,   ba, rd_v_u32(c, in->vdata), false, 0, in->op == 0x2au, dv); break;
            case 0x0bu: case 0x2bu: lds_atomic_dw(c, SpvOpAtomicXor,  ba, rd_v_u32(c, in->vdata), false, 0, in->op == 0x2bu, dv); break;
            case 0x2du: lds_atomic_dw(c, SpvOpAtomicExchange, ba, rd_v_u32(c, in->vdata), false, 0, true, dv); break;
            case 0x10u: case 0x30u: lds_atomic_dw(c, SpvOpAtomicCompareExchange, ba, rd_v_u32(c, in->vdata2), true, rd_v_u32(c, in->vdata), in->op == 0x30u, dv); break;
            case 0x40u: case 0x45u: case 0x46u: case 0x47u: case 0x48u:
            case 0x49u: case 0x4au: case 0x4bu: case 0x50u:
            case 0x60u: case 0x65u: case 0x66u: case 0x67u: case 0x68u:
            case 0x69u: case 0x6au: case 0x6bu: case 0x6du: case 0x70u:
            {
                enum u64_atomic_op kind = U64_ADD;
                UINT32 data_lo, data_hi, cmp_lo = const_u32(c, 0), cmp_hi = const_u32(c, 0);
                bool ret = (in->op >= 0x60u);
                /* 0x60–0x6b and 0x70 are the returning forms of 0x40–0x4b and 0x50.
                 * 0x6d is ds_wrxchg_rtn_b64 and is not that encoding. */
                UINT32 base = ((in->op >= 0x60u && in->op <= 0x6bu) || in->op == 0x70u)
                        ? (in->op - 0x20u) : in->op;

                switch (base)
                {
                case 0x40u: kind = U64_ADD; break;
                case 0x45u: kind = U64_SMIN; break;
                case 0x46u: kind = U64_SMAX; break;
                case 0x47u: kind = U64_UMIN; break;
                case 0x48u: kind = U64_UMAX; break;
                case 0x49u: kind = U64_AND; break;
                case 0x4au: kind = U64_OR; break;
                case 0x4bu: kind = U64_XOR; break;
                case 0x50u: kind = U64_CAS; break;
                default:    kind = U64_SWAP; break;
                }
                if (kind == U64_CAS)
                {
                    cmp_lo = rd_v_u32(c, in->vdata);
                    cmp_hi = rd_v_u32(c, in->vdata + 1);
                    data_lo = rd_v_u32(c, in->vdata2);
                    data_hi = rd_v_u32(c, in->vdata2 + 1);
                }
                else
                {
                    data_lo = rd_v_u32(c, in->vdata);
                    data_hi = rd_v_u32(c, in->vdata + 1);
                }
                emit_lds_atomic_u64(c, ba, kind, data_lo, data_hi, cmp_lo, cmp_hi, ret, dv);
                break;
            }
            default:
                note_unhandled_op(c, GFX10_ENC_DS, in->op);
                break;
            }
        }
        break;
    }

    case GFX10_ENC_MIMG:
    {
        /* Full GFX10 MIMG: sample*, gather4*, load*, store*, get_resinfo, get_lod
         * Handles exact vaddr layout ([offset],[bias],[zcompare],[derivs],coords,[lod],[clamp]),
         * all dims 0..7 (1D/2D/3D/Cube/1DArr/2DArr/2DMS/2DMSArr), a16, g16, d16, unrm, NonUniform! */
        const struct sgpr_prov *ip = (in->sbase < MAX_SGPRS) ? &c->prov[in->sbase] : NULL;
        const struct sgpr_prov *sp = (in->ssamp < MAX_SGPRS) ? &c->prov[in->ssamp] : NULL;
        UINT32 fixed = get_fixed_desc_idx(c, in->sbase);
        bool img_has_dyn = ip && ip->dyn_idx_var && !fixed;
        bool img_dyn = img_has_dyn && !cur_sbase_uniform(c);
        UINT32 heap_idx, slot = 0, half = 0;

        /* The register-only BVH fallback has no image descriptor to resolve. */
        if (in->op == 0xe6u || in->op == 0xe7u) /* image_bvh_intersect_ray / image_bvh64_intersect_ray */
        {
            static const UINT32 miss_bits[4] = { 0x7f800000u, 0x3f800000u, 0x00000000u, 0x00000000u };
            UINT32 ptr_lo = rd_v_u32(c, in->vaddr);
            UINT32 node_kind = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, ptr_lo, const_u32(c, 7));
            UINT32 is_non_tri = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, node_kind, const_u32(c, 4));
            UINT32 k;
            note_gap(c, XS_GAP_STUB, GFX10_ENC_MIMG, in->op);
            for (k = 0; k < 4; ++k)
                wr_v_u32(c, in->vdata + k, emit_triop(c, SpvOpSelect, c->t_u32, is_non_tri,
                        const_u32(c, 0xffffffffu), const_u32(c, miss_bits[k])));
            break;
        }

        heap_idx = fixed ? fixed : img_has_dyn ? emit_load(c, c->t_u32, ip->dyn_idx_var)
                           : (ip ? heap_idx_const(c, ip->static_offset_descs) : const_u32(c, 0));
        if (img_dyn) add_decor(c, heap_idx, SpvDecorationNonUniform);
        if (!ip || (ip->kind != PROV_HEAP_SRV && ip->kind != PROV_HEAP_UAV && !ip->dyn_idx_var))
            note_zero_fallback(c, XS_GAP_OP_UNKNOWN_IMAGE);

        if ((in->op == 0x60u && c->prog->stage == XS_STAGE_PS && in->dim < 6u)
                || (in->op >= 0x20u && in->op <= 0x3fu) || (in->op >= 0x68u && in->op <= 0x6fu)
                || (in->op >= 0xa2u && in->op <= 0xbbu)) /* image_sample* */
        {
            UINT8 eff_dim = in->dim & 7u;
            UINT32 coord_cnt, grad_dim, spatial_cnt;
            bool is_std = (in->op >= 0x20u && in->op <= 0x3fu);
            bool is_cd  = (in->op >= 0x68u && in->op <= 0x6fu);
            bool is_g16 = (in->op >= 0xa2u && in->op <= 0xbbu);
            UINT32 sub  = in->op & 7u;
            bool has_o  = (is_std && in->op >= 0x30u) || (is_cd && in->op >= 0x6cu) || (is_g16 && in->op >= 0xb2u);
            bool has_c  = (is_std && !!(in->op & 0x08u)) || (is_cd && !!(in->op & 0x02u)) || (is_g16 && !!(in->op & 0x08u));
            bool has_b  = is_std && (sub == 5u || sub == 6u);
            bool has_d  = (is_std && (sub == 2u || sub == 3u)) || is_cd || is_g16;
            bool has_l  = is_std && (sub == 4u);
            bool is_lz  = is_std && (sub == 7u);
            bool has_cl = (is_std && (sub == 1u || sub == 3u || sub == 6u)) || ((is_cd || is_g16) && !!(in->op & 1u));
            UINT32 bias = 0, zref = 0, lod = 0;
            UINT32 dx[3] = {0}, dy[3] = {0}, coords[3] = {0};
            UINT32 tarr, tptr, img, smp, simg, coord_vec, res, k;
            bool smp_dyn = false;
            UINT32 vals[4], ncomp = 0;

            if (eff_dim == 6u) eff_dim = 1u;
            else if (eff_dim == 7u) eff_dim = 5u;
            coord_cnt   = (eff_dim == 0u) ? 1u : (eff_dim == 1u || eff_dim == 4u) ? 2u : 3u;
            grad_dim    = (eff_dim == 0u || eff_dim == 4u) ? 1u : (eff_dim == 1u || eff_dim == 5u) ? 2u : 3u;
            spatial_cnt = (eff_dim == 0u || eff_dim == 4u) ? 1u : (eff_dim == 1u || eff_dim == 5u) ? 2u : (eff_dim == 2u) ? 3u : 0u;

            ensure_img_dim_srv(c, eff_dim);
            tarr = ensure_heap_array(c, &c->var_heap_tex_dim_srv[eff_dim], c->t_img_dim_srv[eff_dim], c->mutable_heap_set);
            tptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_uc_img_dim_srv[eff_dim]); spv_put(&c->sec_body, tptr);
            spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, heap_idx);
            if (img_dyn) add_decor(c, tptr, SpvDecorationNonUniform);
            img = emit_load(c, c->t_img_dim_srv[eff_dim], tptr);
            if (img_dyn) add_decor(c, img, SpvDecorationNonUniform);

            smp = emit_image_sampler(c, sp, in->ssamp, has_c, &smp_dyn);

            simg = emit_binop(c, SpvOpSampledImage, c->t_sampled_img_dim[eff_dim], img, smp);
            if (img_dyn || smp_dyn) add_decor(c, simg, SpvDecorationNonUniform);

            /* Parse GFX10 vaddr components in strict hardware order */
            if (has_o) (void)mimg_rd_u32(c, in, &slot); /* Vulkan forbids dynamic Offset */
            if (has_b) bias = mimg_rd_f32(c, in, &slot);
            if (has_c) zref = mimg_rd_f32(c, in, &slot);
            if (has_d)
            {
                if (eff_dim == 3u) grad_dim = 2;
                if (in->a16 || is_g16)
                {
                    for (k = 0; k < grad_dim; ++k) dx[k] = mimg_rd_f16(c, in, &slot, &half);
                    for (k = 0; k < grad_dim; ++k) dy[k] = mimg_rd_f16(c, in, &slot, &half);
                    if (!in->a16 && half) { slot++; half = 0; }
                }
                else
                {
                    for (k = 0; k < grad_dim; ++k) dx[k] = mimg_rd_f32(c, in, &slot);
                    for (k = 0; k < grad_dim; ++k) dy[k] = mimg_rd_f32(c, in, &slot);
                }
            }
            for (k = 0; k < coord_cnt; ++k)
                coords[k] = in->a16 ? mimg_rd_f16(c, in, &slot, &half) : mimg_rd_f32(c, in, &slot);
            if (has_l)  lod = in->a16 ? mimg_rd_f16(c, in, &slot, &half) : mimg_rd_f32(c, in, &slot);
            if (has_cl) (void)(in->a16 ? mimg_rd_f16(c, in, &slot, &half) : mimg_rd_f32(c, in, &slot));

            if (eff_dim == 3u)
            {
                UINT32 face = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                        emit_unop(c, SpvOpConvertFToU, c->t_u32, coords[2]), const_u32(c, 7));
                face = emit_glsl2(c, GLSLstd450UMin, c->t_u32, face, const_u32(c, 5));
                mimg_cube_direction(c, coords, face, false);
                if (has_d)
                {
                    mimg_cube_direction(c, dx, face, true);
                    mimg_cube_direction(c, dy, face, true);
                    grad_dim = 3;
                }
            }

            /* Unnormalized texel coordinates -> normalize to [0..1] via ImageQuerySizeLod */
            if (in->unrm && spatial_cnt > 0)
            {
                UINT32 qtype = (coord_cnt == 1u) ? c->t_u32 : (coord_cnt == 2u) ? c->t_v2u32 : c->t_v3u32;
                UINT32 qsz = alloc_id(c);
                c->used_image_query = true;
                spv_op(&c->sec_body, SpvOpImageQuerySizeLod, 5);
                spv_put(&c->sec_body, qtype); spv_put(&c->sec_body, qsz);
                spv_put(&c->sec_body, img); spv_put(&c->sec_body, const_u32(c, 0));
                for (k = 0; k < spatial_cnt; ++k)
                {
                    UINT32 dim_u = (coord_cnt == 1u) ? qsz : emit_extract(c, c->t_u32, qsz, k);
                    UINT32 dim_f = emit_glsl2(c, GLSLstd450FMax, c->t_f32,
                            emit_unop(c, SpvOpConvertUToF, c->t_f32, dim_u), const_f32_bits(c, 0x3f800000u));
                    coords[k] = emit_binop(c, SpvOpFDiv, c->t_f32, coords[k], dim_f);
                }
            }

            if (in->op == 0x60u)
            {
                /* LOD derivatives use only the spatial coordinates, excluding the array layer. */
                coord_vec = mimg_pack_f32(c, coords, grad_dim);
                c->used_image_query = true;
                res = emit_binop(c, SpvOpImageQueryLod, c->t_v2f32, simg, coord_vec);
                for (k = 0; k < 4; ++k)
                    if (in->dmask & (1u << k))
                        vals[ncomp++] = k < 2 ? emit_extract(c, c->t_f32, res, k) : const_f32_bits(c, 0);
                mimg_write_f32_results(c, in, vals, ncomp);
                break;
            }
            coord_vec = mimg_pack_f32(c, coords, coord_cnt);
            res = alloc_id(c);
            if (has_d)
            {
                UINT32 dxv = mimg_pack_f32(c, dx, grad_dim);
                UINT32 dyv = mimg_pack_f32(c, dy, grad_dim);
                if (has_c)
                {
                    spv_op(&c->sec_body, SpvOpImageSampleDrefExplicitLod, 9);
                    spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, res);
                    spv_put(&c->sec_body, simg); spv_put(&c->sec_body, coord_vec); spv_put(&c->sec_body, zref);
                    spv_put(&c->sec_body, SpvImageOperandsGradMask); spv_put(&c->sec_body, dxv); spv_put(&c->sec_body, dyv);
                }
                else
                {
                    spv_op(&c->sec_body, SpvOpImageSampleExplicitLod, 8);
                    spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, res);
                    spv_put(&c->sec_body, simg); spv_put(&c->sec_body, coord_vec);
                    spv_put(&c->sec_body, SpvImageOperandsGradMask); spv_put(&c->sec_body, dxv); spv_put(&c->sec_body, dyv);
                }
            }
            else if (has_l || is_lz || c->prog->stage != XS_STAGE_PS)
            {
                UINT32 lod_val = has_l ? lod : const_f32_bits(c, 0);
                if (has_c)
                {
                    spv_op(&c->sec_body, SpvOpImageSampleDrefExplicitLod, 8);
                    spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, res);
                    spv_put(&c->sec_body, simg); spv_put(&c->sec_body, coord_vec); spv_put(&c->sec_body, zref);
                    spv_put(&c->sec_body, SpvImageOperandsLodMask); spv_put(&c->sec_body, lod_val);
                }
                else
                {
                    spv_op(&c->sec_body, SpvOpImageSampleExplicitLod, 7);
                    spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, res);
                    spv_put(&c->sec_body, simg); spv_put(&c->sec_body, coord_vec);
                    spv_put(&c->sec_body, SpvImageOperandsLodMask); spv_put(&c->sec_body, lod_val);
                }
            }
            else if (has_b)
            {
                if (has_c)
                {
                    spv_op(&c->sec_body, SpvOpImageSampleDrefImplicitLod, 8);
                    spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, res);
                    spv_put(&c->sec_body, simg); spv_put(&c->sec_body, coord_vec); spv_put(&c->sec_body, zref);
                    spv_put(&c->sec_body, SpvImageOperandsBiasMask); spv_put(&c->sec_body, bias);
                }
                else
                {
                    spv_op(&c->sec_body, SpvOpImageSampleImplicitLod, 7);
                    spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, res);
                    spv_put(&c->sec_body, simg); spv_put(&c->sec_body, coord_vec);
                    spv_put(&c->sec_body, SpvImageOperandsBiasMask); spv_put(&c->sec_body, bias);
                }
            }
            else
            {
                if (has_c)
                {
                    spv_op(&c->sec_body, SpvOpImageSampleDrefImplicitLod, 6);
                    spv_put(&c->sec_body, c->t_f32); spv_put(&c->sec_body, res);
                    spv_put(&c->sec_body, simg); spv_put(&c->sec_body, coord_vec); spv_put(&c->sec_body, zref);
                }
                else
                {
                    spv_op(&c->sec_body, SpvOpImageSampleImplicitLod, 5);
                    spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, res);
                    spv_put(&c->sec_body, simg); spv_put(&c->sec_body, coord_vec);
                }
            }

            for (k = 0; k < 4; ++k)
                if (in->dmask & (1u << k))
                    vals[ncomp++] = has_c ? ((k == 0) ? res : const_f32_bits(c, 0)) : emit_extract(c, c->t_f32, res, k);
            if (has_l && !has_c && !in->d16)
            {
                /* Carry sampled bits across the guest EXEC merge. */
                for (k = 0; k < ncomp; ++k)
                    wr_v_u32(c, in->vdata + k, emit_bitcast(c, c->t_u32, vals[k]));
            }
            else
                mimg_write_f32_results(c, in, vals, ncomp);
        }
        else if (in->op >= 0x40u && in->op <= 0x5fu) /* image_gather4* */
        {
            UINT8 eff_dim = in->dim & 7u;
            UINT32 coord_cnt, spatial_cnt, sub = in->op & 7u;
            bool has_o = (in->op >= 0x50u);
            bool has_c = !!(in->op & 0x08u);
            bool has_b = (sub == 5u || sub == 6u);
            bool has_l = (sub == 4u);
            bool has_cl = (sub == 1u || sub == 6u);
            UINT32 zref = 0, lod = 0, offset = 0, coords[3] = {0}, vals[4];
            UINT32 tarr, tptr, img = 0, smp = 0, simg, coord_vec = 0, res, k, comp = 0;
            UINT32 slot_meta = (!has_c) ? emit_heap_slot_meta(c, in->sbase) : 0u;
            const struct xs_inline_sampler *literal = has_l && !has_c && eff_dim == 1u
                    ? find_literal_sampler(c, in->ssamp, false) : NULL;
            bool fetch_lod = literal && !(literal->word2 & 0x3fffu) && !literal->word3
                    && xs_gfx10_sampler_address_mode(literal->word0) == D3D12_TEXTURE_ADDRESS_MODE_BORDER
                    && xs_gfx10_sampler_address_mode(literal->word0 >> 3) == D3D12_TEXTURE_ADDRESS_MODE_BORDER;
            bool smp_dyn = false;

            if (eff_dim != 1u && eff_dim != 3u && eff_dim != 5u) eff_dim = 1u;
            coord_cnt   = (eff_dim == 1u) ? 2u : 3u;
            spatial_cnt = (eff_dim == 1u || eff_dim == 5u) ? 2u : 0u;

            ensure_img_2d_types(c); /* initializes c->t_sampler / c->t_ptr_uc_sampler */
            if (has_c || !slot_meta || (in->unrm && spatial_cnt > 0 && !fetch_lod))
            {
                ensure_img_dim_srv(c, eff_dim);
                tarr = ensure_heap_array(c, &c->var_heap_tex_dim_srv[eff_dim], c->t_img_dim_srv[eff_dim], c->mutable_heap_set);
                tptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->t_ptr_uc_img_dim_srv[eff_dim]); spv_put(&c->sec_body, tptr);
                spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, heap_idx);
                if (img_dyn) add_decor(c, tptr, SpvDecorationNonUniform);
                img = emit_load(c, c->t_img_dim_srv[eff_dim], tptr);
                if (img_dyn) add_decor(c, img, SpvDecorationNonUniform);
            }

            if (!fetch_lod) smp = emit_image_sampler(c, sp, in->ssamp, has_c, &smp_dyn);

            if (has_o) offset = mimg_rd_u32(c, in, &slot);
            if (has_b) (void)mimg_rd_f32(c, in, &slot);
            if (has_c) zref = mimg_rd_f32(c, in, &slot);
            for (k = 0; k < coord_cnt; ++k)
                coords[k] = in->a16 ? mimg_rd_f16(c, in, &slot, &half) : mimg_rd_f32(c, in, &slot);
            if (has_l) lod = in->a16 ? mimg_rd_f16(c, in, &slot, &half) : mimg_rd_f32(c, in, &slot);
            if (has_cl) (void)(in->a16 ? mimg_rd_f16(c, in, &slot, &half) : mimg_rd_f32(c, in, &slot));

            if (!fetch_lod && in->unrm && spatial_cnt > 0)
            {
                UINT32 qtype = (coord_cnt == 2u) ? c->t_v2u32 : c->t_v3u32;
                UINT32 qsz = alloc_id(c);
                c->used_image_query = true;
                spv_op(&c->sec_body, SpvOpImageQuerySizeLod, 5);
                spv_put(&c->sec_body, qtype); spv_put(&c->sec_body, qsz);
                spv_put(&c->sec_body, img); spv_put(&c->sec_body, const_u32(c, 0));
                for (k = 0; k < spatial_cnt; ++k)
                {
                    UINT32 dim_u = emit_extract(c, c->t_u32, qsz, k);
                    UINT32 dim_f = emit_glsl2(c, GLSLstd450FMax, c->t_f32,
                            emit_unop(c, SpvOpConvertUToF, c->t_f32, dim_u), const_f32_bits(c, 0x3f800000u));
                    coords[k] = emit_binop(c, SpvOpFDiv, c->t_f32, coords[k], dim_f);
                }
            }

            for (k = 0; k < 4; ++k) if (in->dmask & (1u << k)) { comp = k; break; }
            if (!fetch_lod) coord_vec = mimg_pack_f32(c, coords, coord_cnt);
            if (has_c)
            {
                simg = emit_binop(c, SpvOpSampledImage, c->t_sampled_img_dim[eff_dim], img, smp);
                if (img_dyn || smp_dyn) add_decor(c, simg, SpvDecorationNonUniform);
                res = alloc_id(c);
                spv_op(&c->sec_body, SpvOpImageDrefGather, 6);
                spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, res);
                spv_put(&c->sec_body, simg); spv_put(&c->sec_body, coord_vec); spv_put(&c->sec_body, zref);
                for (k = 0; k < 4; ++k) vals[k] = emit_extract(c, c->t_f32, res, k);
                mimg_write_f32_results(c, in, vals, 4);
            }
            else if (slot_meta)
            {
                UINT32 tclass = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, slot_meta, const_u32(c, 30));
                UINT32 lbl_f = alloc_id(c), lbl_u = alloc_id(c), lbl_i = alloc_id(c), lbl_m = alloc_id(c);
                UINT32 r_f, r_u, r_i, g_img, g_res;

                ensure_img_dim_srv(c, eff_dim);
                ensure_img_dim_srv_u32(c, eff_dim);
                ensure_img_dim_srv_i32(c, eff_dim);

                spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
                spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
                spv_op(&c->sec_body, SpvOpSwitch, 7);
                spv_put(&c->sec_body, tclass); spv_put(&c->sec_body, lbl_f);
                spv_put(&c->sec_body, XS_TCLASS_UINT); spv_put(&c->sec_body, lbl_u);
                spv_put(&c->sec_body, XS_TCLASS_SINT); spv_put(&c->sec_body, lbl_i);

                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_f);
                if (!img)
                {
                    tarr = ensure_heap_array(c, &c->var_heap_tex_dim_srv[eff_dim], c->t_img_dim_srv[eff_dim], c->mutable_heap_set);
                    tptr = alloc_id(c);
                    spv_op(&c->sec_body, SpvOpAccessChain, 5);
                    spv_put(&c->sec_body, c->t_ptr_uc_img_dim_srv[eff_dim]); spv_put(&c->sec_body, tptr);
                    spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, heap_idx);
                    if (img_dyn) add_decor(c, tptr, SpvDecorationNonUniform);
                    g_img = emit_load(c, c->t_img_dim_srv[eff_dim], tptr);
                    if (img_dyn) add_decor(c, g_img, SpvDecorationNonUniform);
                }
                else g_img = img;
                g_res = fetch_lod ? mimg_gather_lod_2d(c, g_img, c->t_v4f32, c->t_f32, coords, comp, lod, offset, in->unrm)
                        : mimg_gather(c, g_img, smp, c->t_sampled_img_dim[eff_dim], c->t_v4f32, coord_vec, comp, img_dyn || smp_dyn);
                r_f = emit_bitcast(c, c->t_v4u32, g_res);
                spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_u);
                tarr = ensure_heap_array(c, &c->var_heap_tex_dim_srv_u32[eff_dim], c->t_img_dim_srv_u32[eff_dim], c->mutable_heap_set);
                tptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->t_ptr_uc_img_dim_srv_u32[eff_dim]); spv_put(&c->sec_body, tptr);
                spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, heap_idx);
                if (img_dyn) add_decor(c, tptr, SpvDecorationNonUniform);
                g_img = emit_load(c, c->t_img_dim_srv_u32[eff_dim], tptr);
                if (img_dyn) add_decor(c, g_img, SpvDecorationNonUniform);
                r_u = fetch_lod ? mimg_gather_lod_2d(c, g_img, c->t_v4u32, c->t_u32, coords, comp, lod, offset, in->unrm)
                        : mimg_gather(c, g_img, smp, c->t_sampled_img_dim_u32[eff_dim], c->t_v4u32, coord_vec, comp, img_dyn || smp_dyn);
                spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_i);
                tarr = ensure_heap_array(c, &c->var_heap_tex_dim_srv_i32[eff_dim], c->t_img_dim_srv_i32[eff_dim], c->mutable_heap_set);
                tptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->t_ptr_uc_img_dim_srv_i32[eff_dim]); spv_put(&c->sec_body, tptr);
                spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, heap_idx);
                if (img_dyn) add_decor(c, tptr, SpvDecorationNonUniform);
                g_img = emit_load(c, c->t_img_dim_srv_i32[eff_dim], tptr);
                if (img_dyn) add_decor(c, g_img, SpvDecorationNonUniform);
                g_res = fetch_lod ? mimg_gather_lod_2d(c, g_img, c->t_v4i32, c->t_i32, coords, comp, lod, offset, in->unrm)
                        : mimg_gather(c, g_img, smp, c->t_sampled_img_dim_i32[eff_dim], c->t_v4i32, coord_vec, comp, img_dyn || smp_dyn);
                r_i = emit_bitcast(c, c->t_v4u32, g_res);
                spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);

                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
                res = alloc_id(c);
                spv_op(&c->sec_body, SpvOpPhi, 9);
                spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, res);
                spv_put(&c->sec_body, r_f); spv_put(&c->sec_body, lbl_f);
                spv_put(&c->sec_body, r_u); spv_put(&c->sec_body, lbl_u);
                spv_put(&c->sec_body, r_i); spv_put(&c->sec_body, lbl_i);
                for (k = 0; k < 4; ++k) vals[k] = emit_extract(c, c->t_u32, res, k);
                mimg_write_u32_results(c, in, vals, 4, slot_meta);
            }
            else
            {
                res = fetch_lod ? mimg_gather_lod_2d(c, img, c->t_v4f32, c->t_f32, coords, comp, lod, offset, in->unrm)
                        : mimg_gather(c, img, smp, c->t_sampled_img_dim[eff_dim], c->t_v4f32, coord_vec, comp, img_dyn || smp_dyn);
                for (k = 0; k < 4; ++k) vals[k] = emit_extract(c, c->t_f32, res, k);
                mimg_write_f32_results(c, in, vals, 4);
            }
        }
        else if (in->op <= 0x05u || in->op == 0x80u) /* image_load* / image_msaa_load */
        {
            UINT8 eff_dim = in->dim & 7u;
            bool is_ms, has_mip, is_uav = (ip && ip->kind == PROV_HEAP_UAV);
            UINT32 coord_cnt, coords[3], sample_id = 0, lod = 0;
            UINT32 slot_meta, args[6], res_v4, k, vals[4], ncomp = 0;

            if (eff_dim == 3u) eff_dim = 5u; /* Cube fetch -> 2DArray */
            if (in->op == 0x80u && eff_dim != 6u && eff_dim != 7u) eff_dim = 6u;
            is_ms = (eff_dim == 6u || eff_dim == 7u);
            has_mip = !is_ms && (in->op == 0x01u || in->op == 0x04u || in->op == 0x05u);
            coord_cnt = (eff_dim == 0u) ? 1u : (eff_dim == 1u || eff_dim == 4u || eff_dim == 6u) ? 2u : 3u;

            coords[0] = coords[1] = coords[2] = const_u32(c, 0);
            for (k = 0; k < coord_cnt; ++k)
                coords[k] = in->a16 ? mimg_rd_u16(c, in, &slot, &half) : mimg_rd_u32(c, in, &slot);
            if (is_ms)
                sample_id = in->a16 ? mimg_rd_u16(c, in, &slot, &half) : mimg_rd_u32(c, in, &slot);
            else if (has_mip)
                lod = in->a16 ? mimg_rd_u16(c, in, &slot, &half) : mimg_rd_u32(c, in, &slot);
            else
                lod = const_u32(c, 0);

            slot_meta = emit_heap_slot_meta(c, in->sbase);
            args[0] = heap_idx;
            args[1] = coords[0];
            args[2] = coords[1];
            args[3] = coords[2];
            args[4] = is_ms ? sample_id : lod;
            args[5] = slot_meta ? slot_meta : const_u32(c, 0);
            res_v4 = emit_fn_call_n(c, c->t_v4u32, ensure_fn_img_load(c, eff_dim, is_uav, img_dyn), 6, args);

            for (k = 0; k < 4; ++k)
                if (in->dmask & (1u << k))
                    vals[ncomp++] = emit_extract(c, c->t_u32, res_v4, k);
            mimg_write_u32_results(c, in, vals, ncomp, slot_meta);
        }
        else if (in->op >= 0x08u && in->op <= 0x0bu) /* image_store* */
        {
            UINT8 eff_dim = in->dim & 7u;
            bool is_ms;
            UINT32 coord_cnt, coords[3], sample_id, ch[4], k, j = 0;
            UINT32 slot_meta, args[10], fn_id;
            UINT32 ex = load_exec_bool(c);

            if (eff_dim == 3u) eff_dim = 5u;
            is_ms = (eff_dim == 6u || eff_dim == 7u);
            coord_cnt = (eff_dim == 0u) ? 1u : (eff_dim == 1u || eff_dim == 4u || eff_dim == 6u) ? 2u : 3u;

            coords[0] = coords[1] = coords[2] = const_u32(c, 0);
            for (k = 0; k < coord_cnt; ++k)
                coords[k] = in->a16 ? mimg_rd_u16(c, in, &slot, &half) : mimg_rd_u32(c, in, &slot);
            sample_id = is_ms
                    ? (in->a16 ? mimg_rd_u16(c, in, &slot, &half) : mimg_rd_u32(c, in, &slot))
                    : const_u32(c, 0);

            for (k = 0; k < 4; ++k)
            {
                if (in->dmask & (1u << k))
                {
                    if (in->d16)
                    {
                        UINT32 raw = rd_v_u32(c, in->vdata + (j / 2));
                        ch[k] = (j & 1u)
                                ? emit_binop(c, SpvOpShiftRightLogical, c->t_u32, raw, const_u32(c, 16))
                                : emit_binop(c, SpvOpBitwiseAnd, c->t_u32, raw, const_u32(c, 0xffffu));
                    }
                    else
                    {
                        ch[k] = rd_v_u32(c, in->vdata + j);
                    }
                    j++;
                }
                else
                {
                    ch[k] = const_u32(c, 0);
                }
            }

            slot_meta = emit_heap_slot_meta(c, in->sbase);
            args[0] = heap_idx;
            args[1] = coords[0];
            args[2] = coords[1];
            args[3] = coords[2];
            args[4] = sample_id;
            args[5] = ch[0];
            args[6] = ch[1];
            args[7] = ch[2];
            args[8] = ch[3];
            args[9] = slot_meta ? slot_meta : const_u32(c, 0);
            fn_id = ensure_fn_img_store(c, eff_dim, in->d16 != 0, img_dyn);

            if (ex == c->c_true)
            {
                emit_fn_call_n(c, c->t_void, fn_id, 10, args);
            }
            else
            {
                UINT32 lbl_then = alloc_id(c), lbl_end = alloc_id(c);
                spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
                spv_put(&c->sec_body, lbl_end); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
                spv_op(&c->sec_body, SpvOpBranchConditional, 4);
                spv_put(&c->sec_body, ex); spv_put(&c->sec_body, lbl_then); spv_put(&c->sec_body, lbl_end);
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_then);
                emit_fn_call_n(c, c->t_void, fn_id, 10, args);
                spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_end);
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_end);
            }
        }
        else if (in->op == 0x0eu) /* image_get_resinfo */
        {
            UINT8 eff_dim = in->dim & 7u;
            bool is_uav = (ip && ip->kind == PROV_HEAP_UAV);
            bool is_ms = (eff_dim == 6u || eff_dim == 7u);
            UINT32 qcnt, qtype;
            UINT32 mip = in->a16 ? mimg_rd_u16(c, in, &slot, &half) : mimg_rd_u32(c, in, &slot);
            UINT32 tarr, tptr, img, qsz, lvls, info[4], k, dst_v = in->vdata;

            if (is_uav && eff_dim == 3u) eff_dim = 5u;
            qcnt = (eff_dim == 0u) ? 1u : (eff_dim == 2u || eff_dim == 5u || eff_dim == 7u) ? 3u : 2u;
            qtype = (qcnt == 1u) ? c->t_u32 : (qcnt == 2u) ? c->t_v2u32 : c->t_v3u32;

            c->used_image_query = true;
            if (is_uav)
            {
                ensure_img_dim_uav(c, eff_dim);
                tarr = ensure_heap_array(c, &c->var_heap_tex_dim_uav[eff_dim], c->t_img_dim_uav[eff_dim], c->mutable_heap_set);
                tptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->t_ptr_uc_img_dim_uav[eff_dim]); spv_put(&c->sec_body, tptr);
                spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, heap_idx);
                if (img_dyn) add_decor(c, tptr, SpvDecorationNonUniform);
                img = emit_load(c, c->t_img_dim_uav[eff_dim], tptr);
                if (img_dyn) add_decor(c, img, SpvDecorationNonUniform);
            }
            else
            {
                ensure_img_dim_srv(c, eff_dim);
                tarr = ensure_heap_array(c, &c->var_heap_tex_dim_srv[eff_dim], c->t_img_dim_srv[eff_dim], c->mutable_heap_set);
                tptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->t_ptr_uc_img_dim_srv[eff_dim]); spv_put(&c->sec_body, tptr);
                spv_put(&c->sec_body, tarr); spv_put(&c->sec_body, heap_idx);
                if (img_dyn) add_decor(c, tptr, SpvDecorationNonUniform);
                img = emit_load(c, c->t_img_dim_srv[eff_dim], tptr);
                if (img_dyn) add_decor(c, img, SpvDecorationNonUniform);
            }

            qsz = alloc_id(c);
            if (is_ms || is_uav)
            {
                spv_op(&c->sec_body, SpvOpImageQuerySize, 4);
                spv_put(&c->sec_body, qtype); spv_put(&c->sec_body, qsz); spv_put(&c->sec_body, img);
                lvls = const_u32(c, 1);
            }
            else
            {
                spv_op(&c->sec_body, SpvOpImageQuerySizeLod, 5);
                spv_put(&c->sec_body, qtype); spv_put(&c->sec_body, qsz);
                spv_put(&c->sec_body, img); spv_put(&c->sec_body, mip);
                lvls = alloc_id(c);
                spv_op(&c->sec_body, SpvOpImageQueryLevels, 4);
                spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, lvls); spv_put(&c->sec_body, img);
            }
            info[0] = (qcnt == 1u) ? qsz : emit_extract(c, c->t_u32, qsz, 0);
            info[1] = (qcnt >= 2u) ? emit_extract(c, c->t_u32, qsz, 1) : const_u32(c, 1);
            info[2] = (qcnt >= 3u) ? emit_extract(c, c->t_u32, qsz, 2) : (eff_dim == 3u ? const_u32(c, 6) : const_u32(c, 1));
            info[3] = lvls;
            for (k = 0; k < 4; ++k)
                if (in->dmask & (1u << k))
                    wr_v_u32(c, dst_v++, info[k]);
        }
        else if (in->op >= 0x0fu && in->op <= 0x1au && in->op != 0x13u) /* image_atomic_* */
        {
            UINT8 eff_dim = in->dim & 7u;
            bool is_ms, is_cas = (in->op == 0x10u), return_old = in->glc;
            UINT32 coord_cnt, coords[3] = {0}, sample_id = 0, k;
            UINT32 uarr, uptr, tptr, coord_vec, val_u32, cmp_u32 = 0, atomic_op = 0;
            UINT32 ex = load_exec_bool(c);
            UINT32 res_var = return_old ? alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0)) : 0;
            UINT32 lbl_then = alloc_id(c), lbl_end = alloc_id(c);

            switch (in->op)
            {
            case 0x0fu: atomic_op = SpvOpAtomicExchange; break;
            case 0x10u: atomic_op = SpvOpAtomicCompareExchange; break;
            case 0x11u: atomic_op = SpvOpAtomicIAdd; break;
            case 0x12u: atomic_op = SpvOpAtomicISub; break;
            case 0x14u: atomic_op = SpvOpAtomicSMin; break;
            case 0x15u: atomic_op = SpvOpAtomicUMin; break;
            case 0x16u: atomic_op = SpvOpAtomicSMax; break;
            case 0x17u: atomic_op = SpvOpAtomicUMax; break;
            case 0x18u: atomic_op = SpvOpAtomicAnd; break;
            case 0x19u: atomic_op = SpvOpAtomicOr; break;
            case 0x1au: atomic_op = SpvOpAtomicXor; break;
            }

            if (eff_dim == 3u) eff_dim = 5u;
            is_ms = (eff_dim == 6u || eff_dim == 7u);
            coord_cnt = (eff_dim == 0u) ? 1u : (eff_dim == 1u || eff_dim == 4u || eff_dim == 6u) ? 2u : 3u;
            for (k = 0; k < coord_cnt; ++k)
                coords[k] = in->a16 ? mimg_rd_u16(c, in, &slot, &half) : mimg_rd_u32(c, in, &slot);
            if (is_ms)
                sample_id = in->a16 ? mimg_rd_u16(c, in, &slot, &half) : mimg_rd_u32(c, in, &slot);
            coord_vec = mimg_pack_u32(c, coords, coord_cnt);

            if (in->dmask == (is_cas ? 0xfu : 0x3u))
            {
                if (c->image_atomic64 && in->op == 0x17u && eff_dim == 1u)
                    emit_image_atomic_umax64(c, in, heap_idx, coord_vec);
                else
                    note_gap(c, XS_GAP_STUB, GFX10_ENC_MIMG, in->op);
                break;
            }

            val_u32 = rd_v_u32(c, in->vdata);
            if (is_cas) cmp_u32 = rd_v_u32(c, in->vdata + 1);

            if (!c->t_ptr_img_u32)
            {
                c->t_ptr_img_u32 = alloc_id(c);
                spv_op(&c->sec_types, SpvOpTypePointer, 4);
                spv_put(&c->sec_types, c->t_ptr_img_u32);
                spv_put(&c->sec_types, SpvStorageClassImage);
                spv_put(&c->sec_types, c->t_u32);
            }

            spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
            spv_put(&c->sec_body, lbl_end); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
            spv_op(&c->sec_body, SpvOpBranchConditional, 4);
            spv_put(&c->sec_body, ex); spv_put(&c->sec_body, lbl_then); spv_put(&c->sec_body, lbl_end);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_then);

            ensure_img_dim_uav_u32(c, eff_dim);
            uarr = ensure_heap_array(c, &c->var_heap_tex_dim_uav_u32[eff_dim], c->t_img_dim_uav_u32[eff_dim], c->mutable_heap_set);
            uptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_uc_img_dim_uav_u32[eff_dim]); spv_put(&c->sec_body, uptr);
            spv_put(&c->sec_body, uarr); spv_put(&c->sec_body, heap_idx);
            if (img_dyn) add_decor(c, uptr, SpvDecorationNonUniform);

            tptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpImageTexelPointer, 6);
            spv_put(&c->sec_body, c->t_ptr_img_u32); spv_put(&c->sec_body, tptr);
            spv_put(&c->sec_body, uptr); spv_put(&c->sec_body, coord_vec);
            spv_put(&c->sec_body, is_ms ? sample_id : const_u32(c, 0));

            r = alloc_id(c);
            if (is_cas)
            {
                spv_op(&c->sec_body, SpvOpAtomicCompareExchange, 9);
                spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, r);
                spv_put(&c->sec_body, tptr);
                spv_put(&c->sec_body, const_u32(c, SpvScopeDevice));
                spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsAcquireReleaseMask | SpvMemorySemanticsImageMemoryMask));
                spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsAcquireMask | SpvMemorySemanticsImageMemoryMask));
                spv_put(&c->sec_body, val_u32);
                spv_put(&c->sec_body, cmp_u32);
            }
            else
            {
                spv_op(&c->sec_body, atomic_op, 7);
                spv_put(&c->sec_body, c->t_u32); spv_put(&c->sec_body, r);
                spv_put(&c->sec_body, tptr);
                spv_put(&c->sec_body, const_u32(c, SpvScopeDevice));
                spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsAcquireReleaseMask | SpvMemorySemanticsImageMemoryMask));
                spv_put(&c->sec_body, val_u32);
            }
            if (return_old) emit_store(c, res_var, r);

            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_end);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_end);
            if (return_old) wr_v_u32(c, in->vdata, emit_load(c, c->t_u32, res_var));
        }
        else if (in->op == 0x60u) /* image_get_lod */
        {
            UINT32 k, dst_v = in->vdata;
            note_gap(c, XS_GAP_APPROX, GFX10_ENC_MIMG, in->op);
            for (k = 0; k < 4; ++k)
                if (in->dmask & (1u << k))
                    wr_v_f32(c, dst_v++, const_f32_bits(c, 0));
        }
        else
        {
            note_unhandled_op(c, GFX10_ENC_MIMG, in->op);
        }
        break;
    }

    case GFX10_ENC_EXP:
    {
        UINT32 ch[4], fch[4];
        UINT32 target = in->exp_target;
        bool low_distance = c->vs_ccdist_target[0] == target && target >= 13;
        bool high_distance = c->vs_ccdist_target[1] == target && target >= 13;
        UINT32 k;
        {
            bool ps = (c->prog->stage == XS_STAGE_PS);
            if (target >= 13u && target <= 15u)
            {
                if (!low_distance && !high_distance)
                    note_gap(c, XS_GAP_APPROX, GFX10_ENC_EXP, target);
            }
            else if (!(target == 9u || target == 12u || (target >= 32u && target < 64u)
                    || (target == 20u && c->prog->stage == XS_STAGE_MS) || (ps && target <= 8u)))
                note_gap(c, XS_GAP_UNHANDLED, GFX10_ENC_EXP, target);
        }
        if (in->exp_compr)
        {
            /* GFX10 compressed FP16 export: vsrc[0]={R,G} (en[1:0]), vsrc[1]={B,A} (en[3:2])! */
            UINT32 lo = (in->exp_en & 0x3u)
                    ? emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, rd_v_u32(c, in->exp_vsrc[0])) : 0;
            UINT32 hi = (in->exp_en & 0xcu)
                    ? emit_glsl1(c, GLSLstd450UnpackHalf2x16, c->t_v2f32, rd_v_u32(c, in->exp_vsrc[1])) : 0;
            ch[0] = (in->exp_en & 0x1u) ? emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, lo, 0)) : const_u32(c, 0);
            ch[1] = (in->exp_en & 0x2u) ? emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, lo, 1)) : const_u32(c, 0);
            ch[2] = (in->exp_en & 0x4u) ? emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, hi, 0)) : const_u32(c, 0);
            ch[3] = (in->exp_en & 0x8u) ? emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, hi, 1)) : const_u32(c, 0);
        }
        else
        {
            for (k = 0; k < 4; ++k)
                ch[k] = (in->exp_en & (1u << k)) ? rd_v_u32(c, in->exp_vsrc[k]) : const_u32(c, 0);
        }

        if (c->prog->stage == XS_STAGE_MS && !in->exp_en && in->exp_target != 20)
        {
            /* All channels off (e.g. the NGG dummy "exp pos0, off, off, off, off done" that pairs with a null
             * primitive): no data is exported; writing zeros would plant a w=0 vertex. */
            if (in->exp_target == 12) c->ngg_dummy_pending = true;
        }
        else if (c->prog->stage == XS_STAGE_MS && in->exp_target == 20 && getenv("XS_MS_NOPRIM_TAGS")
                && strstr(getenv("XS_MS_NOPRIM_TAGS"), (sprintf(c->dbg_tagbuf, "%08x", xs_cur_shader_tag), c->dbg_tagbuf)))
        {
            /* debug: drop all primitive exports (geometry computed but never rasterised) */
        }
        else if (c->prog->stage == XS_STAGE_MS && in->exp_target == 20 && c->ngg_dummy_pending)
        {
            /* NGG zero-output allocation idiom (GS_ALLOC_REQ 1/1 + all-off pos0 + null prim): the null primitive
             * is already represented by the degenerate initialisation. Emitting this (never-executed) store
             * makes NVIDIA hang the workgroup (DepthSkin 76eb3493, Xid 109). */
            c->ngg_dummy_pending = false;
        }
        else if (c->prog->stage == XS_STAGE_MS)
        {
            UINT32 tid = emit_load(c, c->t_u32, c->ms_tid_var);
            UINT32 ex = emit_load(c, c->t_bool, c->exec_var);
            if (in->exp_target == 12 && c->var_mesh_verts) /* exp pos0 -> gl_MeshVerticesEXT[tid].gl_Position */
            {
                UINT32 in_bounds = emit_binop(c, SpvOpULessThan, c->t_bool, tid, const_u32(c, c->ms_max_verts));
                UINT32 do_wr = emit_binop(c, SpvOpLogicalAnd, c->t_bool, ex, in_bounds);
                UINT32 lbl_wr = alloc_id(c), lbl_end = alloc_id(c), v4, ptr;
                for (k = 0; k < 4; ++k) fch[k] = emit_bitcast(c, c->t_f32, ch[k]);
                if (getenv("XS_MS_SANITIZE_POS")) /* debug: non-finite / |v| > 1e7 -> (0,0,0,1) */
                {
                    UINT32 bad = c->c_false;
                    for (k = 0; k < 4; ++k)
                    {
                        UINT32 a = emit_glsl1(c, GLSLstd450FAbs, c->t_f32, fch[k]);
                        UINT32 ok = emit_binop(c, SpvOpFOrdLessThan, c->t_bool, a, const_f32_val(c, 1.0e7f)); /* false for NaN */
                        bad = emit_binop(c, SpvOpLogicalOr, c->t_bool, bad, emit_unop(c, SpvOpLogicalNot, c->t_bool, ok));
                    }
                    for (k = 0; k < 4; ++k)
                        fch[k] = emit_triop(c, SpvOpSelect, c->t_f32, bad, const_f32_val(c, k == 3 ? 1.0f : 0.0f), fch[k]);
                }
                v4 = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, v4);
                for (k = 0; k < 4; ++k) spv_put(&c->sec_body, fch[k]);
                spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
                spv_put(&c->sec_body, lbl_end); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
                spv_op(&c->sec_body, SpvOpBranchConditional, 4);
                spv_put(&c->sec_body, do_wr); spv_put(&c->sec_body, lbl_wr); spv_put(&c->sec_body, lbl_end);
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_wr);
                ptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 6);
                spv_put(&c->sec_body, c->t_ptr_out_v4f32); spv_put(&c->sec_body, ptr);
                spv_put(&c->sec_body, c->var_mesh_verts); spv_put(&c->sec_body, tid); spv_put(&c->sec_body, const_u32(c, 0));
                emit_store(c, ptr, v4);
                spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_end);
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_end);
            }
            else if (in->exp_target >= 32 && in->exp_target < 64) /* exp param<n> */
            {
                UINT32 p = in->exp_target - 32u;
                if (p < XS_MAX_SIG_ELEMS && c->var_mesh_out[p])
                {
                    UINT32 lim = c->mesh_out_per_prim[p] ? c->ms_max_prims : c->ms_max_verts;
                    UINT32 in_bounds = emit_binop(c, SpvOpULessThan, c->t_bool, tid, const_u32(c, lim));
                    UINT32 do_wr = emit_binop(c, SpvOpLogicalAnd, c->t_bool, ex, in_bounds);
                    UINT32 lbl_wr = alloc_id(c), lbl_end = alloc_id(c), v4, ptr;
                    for (k = 0; k < 4; ++k) fch[k] = emit_bitcast(c, c->t_f32, ch[k]);
                    v4 = alloc_id(c);
                    spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
                    spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, v4);
                    for (k = 0; k < 4; ++k) spv_put(&c->sec_body, fch[k]);
                    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
                    spv_put(&c->sec_body, lbl_end); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
                    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
                    spv_put(&c->sec_body, do_wr); spv_put(&c->sec_body, lbl_wr); spv_put(&c->sec_body, lbl_end);
                    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_wr);
                    ptr = alloc_id(c);
                    spv_op(&c->sec_body, SpvOpAccessChain, 5);
                    spv_put(&c->sec_body, c->t_ptr_out_v4f32); spv_put(&c->sec_body, ptr);
                    spv_put(&c->sec_body, c->var_mesh_out[p]); spv_put(&c->sec_body, tid);
                    emit_store(c, ptr, v4);
                    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_end);
                    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_end);
                }
            }
            else if (in->exp_target == 20 && c->var_mesh_prim_indices) /* exp prim */
            {
                UINT32 in_bounds = emit_binop(c, SpvOpULessThan, c->t_bool, tid, const_u32(c, c->ms_max_prims));
                UINT32 pw = ch[0];
                UINT32 culled = emit_binop(c, SpvOpINotEqual, c->t_bool,
                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, pw, const_u32(c, 0x80000000u)), const_u32(c, 0));
                /* ms_max_verts is min(declared maximum, lanes): no lane writes a vertex at or past it */
                UINT32 vert_lim = const_u32(c, c->ms_max_verts);
                UINT32 i0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, pw, const_u32(c, 0x1ffu));
                UINT32 i1 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                        emit_binop(c, SpvOpShiftRightLogical, c->t_u32, pw, const_u32(c, 10)), const_u32(c, 0x1ffu));
                UINT32 i2 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                        emit_binop(c, SpvOpShiftRightLogical, c->t_u32, pw, const_u32(c, 20)), const_u32(c, 0x1ffu));
                UINT32 oob, do_wr, lbl_wr = alloc_id(c), lbl_end = alloc_id(c), v3, ptr;
                UINT32 probe_base = 0, probe_draw = 0;
                if (c->var_primitive_probe)
                {
                    probe_base = rd_s_u32(c, c->primitive_probe->base_sgpr);
                    probe_draw = rd_s_u32(c, c->primitive_probe->draw_sgpr);
                }
                /* A primitive that names a vertex nobody can have written is dropped like a null primitive.
                 * Clamping the index instead drew it to an unrelated vertex: a long stray triangle. */
                oob = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, i0, vert_lim);
                oob = emit_binop(c, SpvOpLogicalOr, c->t_bool, oob, emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, i1, vert_lim));
                oob = emit_binop(c, SpvOpLogicalOr, c->t_bool, oob, emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, i2, vert_lim));
                culled = emit_binop(c, SpvOpLogicalOr, c->t_bool, culled, oob);
                /* Null primitive (bit 31): leave the slot at its degenerate (0,0,0) initialisation instead of
                 * writing it; NGG emits these in the dummy "1 vertex / 1 null prim" allocation path. */
                do_wr = emit_binop(c, SpvOpLogicalAnd, c->t_bool, emit_binop(c, SpvOpLogicalAnd, c->t_bool, ex, in_bounds),
                        emit_unop(c, SpvOpLogicalNot, c->t_bool, culled));
                i0 = emit_triop(c, SpvOpSelect, c->t_u32, culled, const_u32(c, 0), i0);
                i1 = emit_triop(c, SpvOpSelect, c->t_u32, culled, const_u32(c, 0), i1);
                i2 = emit_triop(c, SpvOpSelect, c->t_u32, culled, const_u32(c, 0), i2);
                v3 = alloc_id(c);
                spv_op(&c->sec_body, SpvOpCompositeConstruct, 6);
                spv_put(&c->sec_body, c->t_v3u32); spv_put(&c->sec_body, v3);
                spv_put(&c->sec_body, i0); spv_put(&c->sec_body, i1); spv_put(&c->sec_body, i2);
                spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
                spv_put(&c->sec_body, lbl_end); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
                spv_op(&c->sec_body, SpvOpBranchConditional, 4);
                spv_put(&c->sec_body, do_wr); spv_put(&c->sec_body, lbl_wr); spv_put(&c->sec_body, lbl_end);
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_wr);
                ptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->t_ptr_out_v3u32); spv_put(&c->sec_body, ptr);
                spv_put(&c->sec_body, c->var_mesh_prim_indices); spv_put(&c->sec_body, tid);
                emit_store(c, ptr, v3);
                if (c->var_primitive_probe) emit_mesh_primitive_probe(c, tid, probe_base, probe_draw);
                spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_end);
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_end);
            }
        }
        else if (in->exp_target == 12 && c->var_gl_position) /* exp pos0 */
        {
            UINT32 v4;
            for (k = 0; k < 4; ++k) fch[k] = emit_bitcast(c, c->t_f32, ch[k]);
            v4 = alloc_id(c);
            spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
            spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, v4);
            for (k = 0; k < 4; ++k) spv_put(&c->sec_body, fch[k]);
            emit_store(c, c->var_gl_position, v4);
        }
        else if (low_distance || high_distance)
        {
            UINT32 out_cntl = c->prog->pa_cl_vs_out_cntl;
            UINT32 base = high_distance ? 4 : 0;

            emit_distance_export(c, c->var_clip_distance, out_cntl & 0xffu, base, in->exp_en, ch);
            emit_distance_export(c, c->var_cull_distance, (out_cntl >> 8) & 0xffu, base, in->exp_en, ch);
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
                else fch[k] = emit_f32_hdr_clamp(c, ch[k]);
            }
            if (c->a8_rt_mask & (1u << m))
            {
                /* DXGI_FORMAT_A8_UNORM is backed by VK_FORMAT_R8_UNORM in Vulkan:
                 * replicate .w (alpha) across .xyz so R8_UNORM stores alpha and blending matches D3D12. */
                fch[0] = fch[3];
                fch[1] = fch[3];
                fch[2] = fch[3];
            }
            v4 = alloc_id(c);
            spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
            spv_put(&c->sec_body, c->ps_out_type_id[m]);
            spv_put(&c->sec_body, v4);
            for (k = 0; k < 4; ++k) spv_put(&c->sec_body, fch[k]);
            if (m == 1 && c->var_primitive_probe)
                v4 = emit_glsl1(c, GLSLstd450UnpackUnorm4x8, c->t_v4f32,
                        emit_load(c, c->t_u32, c->var_primitive_probe));
            emit_store(c, c->var_ps_out[m], v4);
        }
        else if (in->exp_target == 8 && c->var_frag_depth) /* exp mrtz */
        {
            emit_store(c, c->var_frag_depth, emit_bitcast(c, c->t_f32, ch[0]));
        }

        /* RDNA2 PS discard/clip clears EXEC and terminates at exp ... done -> emit OpKill! */
        if (c->prog->stage == XS_STAGE_PS && in->exp_done)
        {
            emit_ps_kill_unless(c, emit_load(c, c->t_bool, c->exec_var));
            /* The lane is still here, so it has made its final export. In a multi-block program the pc machine can
             * leave without ever running this block (branch to a target that is no block): the program end then
             * finds the flag clear and discards (xs_spirv_compile_fssm). A lane stopped by a loop cap does not get
             * that far, it is discarded where the loop ends (emit_cfg_region). Straight-line programs always get
             * here and need no flag. The variable exists only once a 'done' export has really been emitted, so a
             * program without one never gets the end-of-program discard. */
            if (c->is_multi_block)
            {
                if (!c->ps_done_var)
                    c->ps_done_var = alloc_fn_var(c, c->t_ptr_fn_bool, c->c_false);
                emit_store(c, c->ps_done_var, c->c_true);
            }
        }
        break;
    }

    case GFX10_ENC_FLAT:
    {
        UINT32 n = 0, k;
        UINT32 vd = (UINT32)(in->dst - GFX10_OP_VGPR0);
        bool is_code_pc = (in->seg == 2u) && ((in->sbase < MAX_SGPRS && c->prov[in->sbase].kind == PROV_CODE_PC)
                || ((in->sbase == 0x7du || in->sbase == 0x7fu) && v_code_pc_get(c->v_code_pc, in->vaddr)));

        switch (in->op)
        {
        case 8: case 9: case 10: case 11: case 12: n = 1; break;    /* load ubyte/sbyte/ushort/sshort/dword */
        case 13: n = 2; break;                                      /* load dwordx2 */
        case 14: n = 4; break;                                      /* load dwordx4 */
        case 15: n = 3; break;                                      /* load dwordx3 */
        case 24: case 26: case 28: case 29: case 30: case 31: break; /* stores: dropped */
        default:
            if (in->op >= 48 && in->op <= 64) n = in->glc ? 1 : 0;       /* 32-bit atomics return the old value */
            else if (in->op >= 80 && in->op <= 96) n = in->glc ? 2 : 0;  /* 64-bit atomics */
            else { note_gap(c, XS_GAP_UNHANDLED, in->enc, in->op); break; }
            break;
        }

        if (is_code_pc && in->op >= 8u && in->op <= 15u)
        {
            /* PC-relative constant pool read embedded after s_endpgm (C1/C2/C3: ACES LUT, mesh/foliage/hair tables,
             * volumetric scattering reconstruct, DoF, alpha blur, temporal resolve). */
            UINT32 cvar = ensure_code_data_var(c);
            UINT32 base_bo = (in->sbase < MAX_SGPRS)
                    ? emit_binop(c, SpvOpIAdd, c->t_u32, rd_s_u32(c, in->sbase), rd_v_u32(c, in->vaddr))
                    : rd_v_u32(c, in->vaddr);
            if (in->offset)
                base_bo = emit_binop(c, SpvOpIAdd, c->t_u32, base_bo, const_u32(c, (UINT32)in->offset));
            if (in->op >= 12u)
            {
                UINT32 vals[4];
                for (k = 0; k < n; ++k)
                {
                    UINT32 bo = k ? emit_binop(c, SpvOpIAdd, c->t_u32, base_bo, const_u32(c, k * 4u)) : base_bo;
                    vals[k] = emit_code_pool_load_u32(c, cvar, bo);
                }
                for (k = 0; k < n; ++k)
                    wr_v_u32(c, vd + k, vals[k]);
            }
            else
            {
                UINT32 w = emit_code_pool_load_u32(c, cvar, base_bo);
                bool is_16 = (in->op == 10u || in->op == 11u);
                bool is_signed = (in->op == 9u || in->op == 11u);
                UINT32 byte_pos = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, base_bo, const_u32(c, is_16 ? 2u : 3u));
                UINT32 bit_off = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, byte_pos, const_u32(c, 3));
                UINT32 width = const_u32(c, is_16 ? 16u : 8u);
                UINT32 val = is_signed
                        ? emit_bitcast(c, c->t_u32, emit_triop(c, SpvOpBitFieldSExtract, c->t_i32,
                                emit_bitcast(c, c->t_i32, w), bit_off, width))
                        : emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, w, bit_off, width);
                wr_v_u32(c, vd, val);
            }
            break;
        }

        /* Non-code-pool flat_/global_/scratch_* (ray tracing BVH/instance traversal by raw 40-bit address):
         * every such page counts as absent so a load reads zero, a store is dropped, an atomic returns zero. */
        note_gap(c, XS_GAP_STUB, in->enc, in->op);
        for (k = 0; k < n; ++k)
            wr_v_u32(c, vd + k, const_u32(c, 0));
        break;
    }

    default:
        note_gap(c, XS_GAP_UNHANDLED, in->enc, in->op);
        break;
    }
    return 1;
}

/* These operations read only the current lane, write one complete float,
 * and leave EXEC alone. Join their active values until another operation
 * can observe a lane's old value. DPP and SDWA use the ordinary path. */
static bool uses_lane_local_fp(const struct xs_gfx10_inst *in)
{
    UINT32 op = in->op;

    if (in->dpp_mode || in->sdwa_valid) return false;
    if (in->enc == GFX10_ENC_VOP3)
    {
        if (op == 0x140u || op == 0x141u || op == 0x14bu) return true;
        if (op < 0x100u || op >= 0x140u) return false;
        op -= 0x100u;
    }
    else if (in->enc != GFX10_ENC_VOP2) return false;

    return (op >= 0x03u && op <= 0x08u) || op == 0x1fu || op == 0x20u || op == 0x21u
            || op == 0x2bu || op == 0x2cu;
}

static UINT32 emit_exec_buffer_run(struct spv_ctx *c, const struct xs_gfx10_inst *in, UINT32 remaining)
{
    UINT32 types[MAX_VGPRS] = {0}, before[MAX_VGPRS], after[MAX_VGPRS];
    UINT32 i, j, end, fp_count = 0, exec, active, inactive, active_end, merge, first_id, buffer_count;
    const struct sgpr_prov *prov;

    if (in->enc != GFX10_ENC_MUBUF || in->op != 0x0eu || !in->idxen || in->offen || (in->offset & 15)
            || (in->soffset != 128u && in->soffset != GFX10_OP_NULL) || in->sbase >= MAX_SGPRS
            || !can_group_buffer_rows(in, remaining)) return 0;
    if (cur_exec_all_active(c)) return 0;
    prov = &c->prov[in->sbase];
    if (prov->has_addr_offset || (prov->kind != PROV_HEAP_SRV && (prov->kind != PROV_DESC_TABLE
            || resolve_table_desc_kind_impl(c, prov->root_slot, prov->static_offset_descs, true) != PROV_HEAP_SRV)))
        return 0;

    for (i = 0; i < 3; ++i)
    {
        if (in[i].vdata + 4u > MAX_VGPRS) return 0;
        for (j = 0; j < 4; ++j) types[in[i].vdata + j] = c->t_u32;
    }
    for (end = 3; end < remaining; ++end)
    {
        if (uses_lane_local_fp(&in[end]) && (UINT32)(in[end].dst - GFX10_OP_VGPR0) < MAX_VGPRS)
        {
            types[in[end].dst - GFX10_OP_VGPR0] = c->t_f32;
            ++fp_count;
        }
        else if (in[end].enc != GFX10_ENC_SOPP || in[end].op != 0x0cu) break; /* s_waitcnt */
    }
    if (fp_count < 8 || (exec = load_exec_bool(c)) == c->c_true) return 0;

    /* Each instruction is lane-local and leaves EXEC unchanged. Only
     * the VGPRs written by the active branch need a merge value. */
    flush_fp_masks(c);
    for (i = 0; i < MAX_VGPRS; ++i)
        if (types[i]) before[i] = types[i] == c->t_u32 ? rd_v_u32(c, i) : rd_v_f32(c, i);
    first_id = c->next_id;
    buffer_count = c->bb_buf_cache_cnt;
    active = alloc_id(c);
    inactive = alloc_id(c);
    active_end = alloc_id(c);
    merge = alloc_id(c);
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, merge); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, exec); spv_put(&c->sec_body, active); spv_put(&c->sec_body, inactive);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, active);
    c->bb_exec_b[0] = c->c_true;
    {
        UINT8 saved_flags = c->cur_inst_flags;
        for (i = 0; i < end; )
        {
            if (i > 0u) c->cur_inst_flags = XS_LIVE_SCC | XS_LIVE_VCC | XS_LIVE_DST | XS_LIVE_OLD_DST;
            i += emit_inst_one(c, &in[i], end - i);
        }
        c->cur_inst_flags = saved_flags;
    }
    for (i = 0; i < MAX_VGPRS; ++i)
        if (types[i]) after[i] = types[i] == c->t_u32 ? rd_v_u32(c, i) : rd_v_f32(c, i);
    /* A buffer helper can emit its own control flow. End the active
     * region at a known predecessor of the merge. */
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, active_end);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, active_end);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, merge);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, inactive);
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, merge);
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, merge);

    /* Retain dominating values. Loads and casts first cached in the
     * active branch must be created again when read after the merge. */
    for (i = 0; i < MAX_SGPRS; ++i)
    {
        if (c->bb_s_id[i] >= first_id) c->bb_s_id[i] = 0;
        if (c->bb_s_f32[i] >= first_id) c->bb_s_f32[i] = 0;
    }
    if (c->bb_lane_id >= first_id) c->bb_lane_id = 0;
    c->bb_buf_cache_cnt = buffer_count;
    ++c->bb_cache_generation;
    c->bb_exec_b[0] = exec;
    for (i = 0; i < MAX_VGPRS; ++i)
    {
        if (types[i])
        {
            UINT32 value = alloc_id(c);

            spv_op(&c->sec_body, SpvOpPhi, 7);
            spv_put(&c->sec_body, types[i]); spv_put(&c->sec_body, value);
            spv_put(&c->sec_body, after[i]); spv_put(&c->sec_body, active_end);
            spv_put(&c->sec_body, before[i]); spv_put(&c->sec_body, inactive);
            if (types[i] == c->t_u32) wr_v_u32_unmasked(c, i, value);
            else wr_v_f32_unmasked(c, i, value);
        }
        else
        {
            if (c->bb_v_id[0][i] >= first_id) c->bb_v_id[0][i] = 0;
            if (c->bb_v_f32[0][i] >= first_id) c->bb_v_f32[0][i] = 0;
        }
    }
    return end;
}

static UINT32 emit_inst(struct spv_ctx *c, const struct xs_gfx10_inst *in, UINT32 remaining)
{
    UINT32 count;

    if ((c->a8_rt_mask & XS_SHADER_BUFFER_EXEC_GUARD) && c->prog->stage == XS_STAGE_CS && c->bb_cache_active
            && !c->w64_folded && !c->diag_on && (count = emit_exec_buffer_run(c, in, remaining)))
        return count;
    if (c->prog->stage == XS_STAGE_CS && c->bb_cache_active && !c->w64_folded && !c->diag_on
            && uses_lane_local_fp(in))
    {
        UINT32 exec = load_exec_bool(c);

        if (exec != c->c_true) c->fp_mask_exec = exec;
    }
    else if (c->fp_mask_exec) flush_fp_masks(c);

    if (c->diag_on)
    {
        /* XS_PROBE=<hex tag>:<byte off>:<sgpr>[,<sgpr>..] (diagnostic, needs XS_DIAG_TAGS): before the instruction
         * at that offset, invocation 0 (MS/CS: local id 0) records (0xD1A9xxxx | sgpr, value, pc) into the diag ring.
         * VGPRs are given as 256+n. 2000+s and 2200+s select the host heap index and
         * slot metadata of the descriptor in SGPR s. XS_PROBE_PIXEL=x,y selects a PS pixel.
         * XS_PROBE_GROUP=x selects every invocation in a mesh workgroup, including inactive lanes.
         * Register 1001 records whether the current lane is active. */
        static __thread struct
        {
            UINT32 registers[16], count;
            UINT32 filter_vgpr, filter_mask, filter_value;
        } probes[32];
        static __thread UINT32 parsed_tag, p_offs[32], p_probe[32], n_offs, pixel_x, pixel_y, group_x;
        static __thread bool pixel_selected, group_selected, p_init;
        UINT32 oi, p_off = in->pc_dword * 4u;

        remaining = 1;
        if (!p_init || parsed_tag != xs_cur_shader_tag)
        {
            const char *e = getenv("XS_PROBE");
            const char *pixel = getenv("XS_PROBE_PIXEL");
            const char *group = getenv("XS_PROBE_GROUP");
            UINT32 probe_count = 0;
            char *end;
            parsed_tag = xs_cur_shader_tag;
            n_offs = 0;
            pixel_selected = pixel && sscanf(pixel, "%u,%u", &pixel_x, &pixel_y) == 2;
            group_selected = group && sscanf(group, "%u", &group_x) == 1;
            /* A shader may use different register lists and filters at separate checkpoints. */
            while (e && *e && n_offs < ARRAY_SIZE(p_offs))
            {
                const char *q, *next = strchr(e, ';');
                UINT32 first = n_offs, count = 0;
                UINT32 tag = strtoul(e, &end, 16);
                if (end == e || *end != ':' || tag != xs_cur_shader_tag)
                {
                    e = next ? next + 1 : NULL;
                    continue;
                }
                q = end + 1;
                for (;;)
                {
                    p_offs[n_offs] = (UINT32)strtoul(q, &end, 0);
                    if (end == q) break;
                    p_probe[n_offs++] = probe_count;
                    q = end;
                    if (*q != '/' || n_offs == ARRAY_SIZE(p_offs)) break;
                    ++q;
                }
                while ((*q == ':' || *q == ',') && count < ARRAY_SIZE(probes[0].registers))
                {
                    ++q;
                    probes[probe_count].registers[count] = (UINT32)strtoul(q, &end, 0);
                    if (end == q) break;
                    ++count;
                    q = end;
                }
                if (count && first < n_offs)
                {
                    probes[probe_count].count = count;
                    probes[probe_count].filter_mask = probes[probe_count].filter_value = 0;
                    /* %VGPR/mask[=value] matches a guest value in active lanes. */
                    if (*q == '%')
                    {
                        UINT32 vgpr = strtoul(q + 1, &end, 0);
                        if (end != q + 1 && *end == '/' && vgpr < MAX_VGPRS)
                        {
                            probes[probe_count].filter_vgpr = vgpr;
                            probes[probe_count].filter_mask = strtoul(end + 1, &end, 0);
                            if (*end == '=') probes[probe_count].filter_value = strtoul(end + 1, NULL, 0);
                        }
                    }
                    ++probe_count;
                }
                else n_offs = first;
                e = next ? next + 1 : NULL;
            }
            p_init = 1;
        }
        for (oi = 0; oi < n_offs && p_offs[oi] != p_off; ++oi) {}
        if (oi < n_offs)
        {
            UINT32 probe = p_probe[oi], n_regs = probes[probe].count;
            const UINT32 *p_regs = probes[probe].registers;
            UINT32 k, cond, lbl_t = alloc_id(c), lbl_m = alloc_id(c), lid0, vals[16], tags[16];
            for (k = 0; k < n_regs; ++k) /* read before branching: register reads may be cached as SSA ids */
            {
                if ((p_regs[k] >= 30000u && p_regs[k] < 30000u + 128u * 128u)
                        || (p_regs[k] >= 47000u && p_regs[k] < 47000u + 128u * 128u))
                {
                    /* Read a dword through the descriptor in S[base:base+3] at byte offset S[addr].
                     * The second range reads the following dword, e.g. a buffer header's signature. */
                    bool second = p_regs[k] >= 47000u;
                    UINT32 spec = p_regs[k] - (second ? 47000u : 30000u);
                    UINT32 off = rd_s_u32(c, spec % 128u);
                    if (second) off = emit_binop(c, SpvOpIAdd, c->t_u32, off, const_u32(c, 4));
                    vals[k] = emit_buffer_read_u32(c, spec / 128u, off);
                }
                else if (p_regs[k] == 1500u || p_regs[k] == 1501u)
                {
                    /* Compare an R16_UINT load via the primary and typed views at the same element. */
                    vals[k] = const_u32(c, ~0u);
                    if (in->enc == GFX10_ENC_MUBUF && !in->op && in->idxen && !in->offen && !in->offset
                            && (in->soffset == GFX10_OP_NULL || in->soffset == 128u) && in->sbase < MAX_SGPRS
                            && !c->prov[in->sbase].has_addr_offset)
                    {
                        enum prov_kind kind;
                        UINT32 slot = emit_heap_desc_idx(c, in->sbase, &kind);
                        UINT32 meta = emit_heap_slot_meta(c, in->sbase);
                        if (slot && meta && kind == PROV_HEAP_SRV)
                        {
                            UINT32 idx = rd_v_u32(c, in->vaddr);
                            UINT32 bo = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, idx, const_u32(c, 1));
                            if (p_regs[k] == 1500u)
                            {
                                UINT32 sub = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, meta,
                                        const_u32(c, 14), const_u32(c, 2));
                                UINT32 off = emit_binop(c, SpvOpIAdd, c->t_u32, bo, sub);
                                UINT32 shift = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                                        emit_binop(c, SpvOpBitwiseAnd, c->t_u32, off, const_u32(c, 2)), const_u32(c, 3));
                                vals[k] = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32,
                                        emit_buffer_read_u32(c, in->sbase, off), shift, const_u32(c, 16));
                            }
                            else
                            {
                                UINT32 args[4] = {slot, idx, bo, meta};
                                vals[k] = emit_fn_call_n(c, c->t_u32, ensure_fn_buf_load1(c, false, false, false, true), 4, args);
                            }
                        }
                    }
                }
                else if (p_regs[k] >= 10000u && p_regs[k] < 10000u + 128u * 128u) /* (s_a << 16) | (s_b & 0xffff) */
                    vals[k] = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, rd_s_u32(c, (p_regs[k] - 10000u) / 128u), const_u32(c, 16)),
                            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, rd_s_u32(c, (p_regs[k] - 10000u) % 128u), const_u32(c, 0xffffu)));
                else if (p_regs[k] >= 2000u && p_regs[k] < 2000u + MAX_SGPRS)
                {
                    vals[k] = emit_heap_desc_idx(c, p_regs[k] - 2000u, NULL);
                    if (!vals[k]) vals[k] = const_u32(c, ~0u);
                }
                else if (p_regs[k] >= 2200u && p_regs[k] < 2200u + MAX_SGPRS)
                {
                    vals[k] = emit_heap_slot_meta(c, p_regs[k] - 2200u);
                    if (!vals[k]) vals[k] = const_u32(c, ~0u);
                }
                else if (p_regs[k] >= 1100u && p_regs[k] < 1200u && c->ms_tid_var && c->var_workgroup_id)
                    /* (s<n> & 0xffff) << 16 | WorkgroupId.x << 8 | local id: identifies the draw by a per-draw SGPR */
                    vals[k] = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, rd_s_u32(c, p_regs[k] - 1100u), const_u32(c, 16)),
                            emit_binop(c, SpvOpBitwiseOr, c->t_u32, emit_load(c, c->t_u32, c->ms_tid_var),
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, emit_extract(c, c->t_u32,
                                    emit_load(c, c->t_v3u32, c->var_workgroup_id), 0), const_u32(c, 8))));
                else if (p_regs[k] == 1000u && c->ms_tid_var && c->var_workgroup_id) /* (WorkgroupId.x << 16) | local id */
                    vals[k] = emit_binop(c, SpvOpBitwiseOr, c->t_u32, emit_load(c, c->t_u32, c->ms_tid_var),
                            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, emit_extract(c, c->t_u32,
                                    emit_load(c, c->t_v3u32, c->var_workgroup_id), 0), const_u32(c, 16)));
                else if (p_regs[k] == 1001u)
                    vals[k] = emit_triop(c, SpvOpSelect, c->t_u32, load_exec_bool(c), const_u32(c, 1), const_u32(c, 0));
                else
                    vals[k] = p_regs[k] >= 256u ? rd_v_u32(c, p_regs[k] - 256u) : rd_s_u32(c, p_regs[k]);
            }
            if (group_selected && c->ms_tid_var && c->var_workgroup_id)
            {
                UINT32 x = emit_extract(c, c->t_u32, emit_load(c, c->t_v3u32, c->var_workgroup_id), 0);
                cond = emit_binop(c, SpvOpIEqual, c->t_bool, x, const_u32(c, group_x));
            }
            else if (probes[probe].filter_mask)
            {
                UINT32 bits = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                        rd_v_u32(c, probes[probe].filter_vgpr), const_u32(c, probes[probe].filter_mask));
                cond = emit_binop(c, SpvOpLogicalAnd, c->t_bool, load_exec_bool(c),
                        emit_binop(c, SpvOpIEqual, c->t_bool, bits, const_u32(c, probes[probe].filter_value)));
            }
            else if (pixel_selected && c->prog->stage == XS_STAGE_PS)
            {
                UINT32 fc, x, y;
                if (!c->var_frag_coord)
                {
                    c->var_frag_coord = add_global_var(c, c->t_ptr_in_v4f32, SpvStorageClassInput);
                    add_decor1(c, c->var_frag_coord, SpvDecorationBuiltIn, SpvBuiltInFragCoord);
                }
                fc = emit_load(c, c->t_v4f32, c->var_frag_coord);
                x = emit_unop(c, SpvOpConvertFToU, c->t_u32, emit_extract(c, c->t_f32, fc, 0));
                y = emit_unop(c, SpvOpConvertFToU, c->t_u32, emit_extract(c, c->t_f32, fc, 1));
                cond = emit_binop(c, SpvOpLogicalAnd, c->t_bool,
                        emit_binop(c, SpvOpIEqual, c->t_bool, x, const_u32(c, pixel_x)),
                        emit_binop(c, SpvOpIEqual, c->t_bool, y, const_u32(c, pixel_y)));
                cond = emit_binop(c, SpvOpLogicalAnd, c->t_bool, cond, load_exec_bool(c));
            }
            else
            {
                if (c->ms_tid_var) lid0 = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_load(c, c->t_u32, c->ms_tid_var),
                        const_u32(c, getenv("XS_PROBE_ALLWAVES") ? 31u : 0xffffffffu));
                else lid0 = rd_v_u32(c, 0);
                cond = getenv("XS_PROBE_ALLLANES") ? load_exec_bool(c) : emit_binop(c, SpvOpIEqual, c->t_bool, lid0, const_u32(c, 0));
                if (!getenv("XS_PROBE_ALLLANES") && getenv("XS_PROBE_ACTIVE"))
                    cond = emit_binop(c, SpvOpLogicalAnd, c->t_bool, cond, load_exec_bool(c));
            }
            spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
            spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
            spv_op(&c->sec_body, SpvOpBranchConditional, 4);
            spv_put(&c->sec_body, cond); spv_put(&c->sec_body, lbl_t); spv_put(&c->sec_body, lbl_m);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_t);
            for (k = 0; k < n_regs; ++k)
            {
                tags[k] = 0xD1A90000u | p_regs[k];
            }
            emit_diag_records(c, n_regs, tags, vals, const_u32(c, p_off));
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
        }
    }
    {
        /* XS_CUT=<hex tag>:<byte offset> (diagnostic): drop every instruction at/after that GXDK byte offset */
        /* XS_CUT=<hex tag>:=<off>,<off>-<off>,... skips exactly the instructions at those byte offsets / ranges */
        static UINT32 cut_tag, cut_off, skip_lo[64], skip_hi[64], n_skip;
        static int init;
        UINT32 k;
        if (!init)
        {
            const char *e = getenv("XS_CUT");
            if (e && strchr(e, ':'))
            {
                const char *q = strchr(e, ':') + 1;
                cut_tag = (UINT32)strtoul(e, NULL, 16);
                if (*q == '=')
                {
                    char *end;
                    cut_off = ~0u; ++q;
                    while (*q && n_skip < 64)
                    {
                        skip_lo[n_skip] = skip_hi[n_skip] = (UINT32)strtoul(q, &end, 0);
                        if (end == q) break;
                        q = end;
                        if (*q == '-') { skip_hi[n_skip] = (UINT32)strtoul(q + 1, &end, 0); q = end; }
                        n_skip++;
                        if (*q == ',') ++q;
                    }
                }
                else cut_off = (UINT32)strtoul(q, NULL, 0);
            }
            init = 1;
        }
        if (cut_tag && cut_tag == xs_cur_shader_tag)
        {
            remaining = 1;
            if (in->pc_dword * 4u >= cut_off) return 1;
            for (k = 0; k < n_skip; ++k)
                if (in->pc_dword * 4u >= skip_lo[k] && in->pc_dword * 4u <= skip_hi[k]) return 1;
        }
    }
    if (c->w64_folded)
    {
        bool run_twice = false;
        switch (in->enc)
        {
        case GFX10_ENC_VOP1:
            run_twice = (in->op != 0x02u); /* v_readfirstlane_b32 handles both halves */
            break;
        case GFX10_ENC_VOP2:
        case GFX10_ENC_VOP3P:
        case GFX10_ENC_MUBUF:
        case GFX10_ENC_MTBUF:
        case GFX10_ENC_MIMG:
        case GFX10_ENC_FLAT:
            run_twice = true;
            break;
        case GFX10_ENC_VOP3:
            run_twice = (in->op >= 0x100u && in->op != 0x182u && in->op != 0x360u && in->op != 0x361u);
            break;
        case GFX10_ENC_DS:
            run_twice = (in->op != 0x14u);
            break;
        default:
            run_twice = false;
            break;
        }
        if (run_twice)
        {
            UINT64 saved_vcode[4], saved_vint[4];
            UINT32 saved_vval[MAX_VGPRS];
            bool is_ds_write = (in->enc == GFX10_ENC_DS
                    && !(in->op >= 0x35u && in->op <= 0x3cu)
                    && !(in->op >= 0x76u && in->op <= 0x78u)
                    && !(in->op >= 0xa4u && in->op <= 0xa7u)
                    && in->op != 0xb3u && in->op != 0xfeu && in->op != 0xffu);
            memcpy(saved_vcode, c->v_code_pc, sizeof(saved_vcode));
            memcpy(saved_vint, c->v_int_packed, sizeof(saved_vint));
            memcpy(saved_vval, c->v_val_id, sizeof(saved_vval));
            c->w64_half = 0; emit_inst_one(c, in, 1);
            memcpy(c->v_code_pc, saved_vcode, sizeof(saved_vcode));
            memcpy(c->v_int_packed, saved_vint, sizeof(saved_vint));
            memcpy(c->v_val_id, saved_vval, sizeof(saved_vval));
            c->w64_half = 1; emit_inst_one(c, in, 1);
            c->w64_half = 0;
            if (is_ds_write)
            {
                /* Reconverge folded Wave64 subgroup and make LDS writes visible across both
                 * halves on SM 8.9 ITS even when Xbox compiler elided s_barrier. */
                spv_op(&c->sec_body, SpvOpControlBarrier, 4);
                spv_put(&c->sec_body, const_u32(c, SpvScopeSubgroup));
                spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
                spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsWorkgroupMemoryMask | SpvMemorySemanticsAcquireReleaseMask));
            }
            return 1;
        }
    }
    c->w64_half = 0;
    return emit_inst_one(c, in, remaining);
}

/* ============================================================================
 * Basic-Block Discovery, Stage I/O Setup, and Final SPIR-V Assembly
 * ============================================================================ */

/* Target dword pc of an SOPP branch (or of a recognised far branch) */
static INT32 branch_target(const struct xs_gfx10_inst *in)
{
    if (in->has_abs_target) return (INT32)in->abs_target;
    return (INT32)in->pc_dword + (INT32)in->size_dwords + (INT32)in->simm16;
}

/* Far branches beyond the 16-bit SOPP range are emitted by the Scarlett compiler as
 *   s_getpc_b64 s[n:n+1]; s_add_u32 sn, sn, lit (or s_sub_u32); s_addc_u32 sn+1, sn+1, 0 (or s_subb_u32);
 *   s_setpc_b64 s[n:n+1]
 * with a static PC-relative target. Rewrite the s_setpc_b64 at insts[i] into an s_branch. */
static bool rewrite_far_branch(struct xs_gfx10_inst *insts, UINT32 i, UINT32 code_dwords)
{
    struct xs_gfx10_inst *sp = &insts[i], *gp, *ap, *cp;
    INT64 tgt_bytes;
    UINT32 r;

    if (i < 3 || sp->enc != GFX10_ENC_SOP1 || sp->op != 0x20u) return false;
    gp = &insts[i - 3]; ap = &insts[i - 2]; cp = &insts[i - 1];
    r = sp->src0;
    if (gp->enc != GFX10_ENC_SOP1 || gp->op != 0x1fu || gp->dst != r) return false;
    if (ap->enc != GFX10_ENC_SOP2 || (ap->op != 0x00u && ap->op != 0x01u) || ap->dst != r || ap->src0 != r
            || ap->src1 != GFX10_OP_LITERAL) return false;
    if (cp->enc != GFX10_ENC_SOP2 || cp->op != (ap->op == 0x00u ? 0x04u : 0x05u) || cp->dst != r + 1
            || cp->src0 != r + 1 || cp->src1 != 128u /* inline 0 */) return false;
    tgt_bytes = (INT64)(gp->pc_dword + gp->size_dwords) * 4;
    tgt_bytes += (ap->op == 0x00u) ? (INT64)ap->literal : -(INT64)ap->literal;
    if (tgt_bytes < 0 || (tgt_bytes & 3) || (UINT64)(tgt_bytes / 4) >= code_dwords) return false;
    sp->enc = GFX10_ENC_SOPP;
    sp->op = 0x02u; /* s_branch */
    sp->has_abs_target = true;
    sp->abs_target = (UINT32)(tgt_bytes / 4);
    return true;
}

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

    c->t_st_u32x2 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeStruct, 4); spv_put(&c->sec_types, c->t_st_u32x2); spv_put(&c->sec_types, c->t_u32); spv_put(&c->sec_types, c->t_u32);

    c->t_st_i32x2 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeStruct, 4); spv_put(&c->sec_types, c->t_st_i32x2); spv_put(&c->sec_types, c->t_i32); spv_put(&c->sec_types, c->t_i32);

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

    c->t_ptr_in_v4u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_in_v4u32); spv_put(&c->sec_types, SpvStorageClassInput); spv_put(&c->sec_types, c->t_v4u32);

    c->t_ptr_in_v4i32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_in_v4i32); spv_put(&c->sec_types, SpvStorageClassInput); spv_put(&c->sec_types, c->t_v4i32);

    c->t_ptr_in_bool = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_in_bool); spv_put(&c->sec_types, SpvStorageClassInput); spv_put(&c->sec_types, c->t_bool);

    c->t_ptr_out_f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_out_f32); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, c->t_f32);

    c->t_ptr_out_v4f32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_out_v4f32); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, c->t_v4f32);

    c->t_ptr_out_v3u32 = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4); spv_put(&c->sec_types, c->t_ptr_out_v3u32); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, c->t_v3u32);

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

static UINT32 declare_distance_output(struct spv_ctx *c, UINT32 mask, SpvBuiltIn builtin)
{
    UINT32 count = 0, length, array, pointer, var;

    if (!mask) return 0;
    for (; mask; mask &= mask - 1) ++count;
    length = const_u32(c, count);
    array = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypeArray, 4);
    spv_put(&c->sec_types, array);
    spv_put(&c->sec_types, c->t_f32);
    spv_put(&c->sec_types, length);
    pointer = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, pointer);
    spv_put(&c->sec_types, SpvStorageClassOutput);
    spv_put(&c->sec_types, array);
    var = add_global_var(c, pointer, SpvStorageClassOutput);
    add_decor1(c, var, SpvDecorationBuiltIn, builtin);
    return var;
}

static void declare_vs_distance_outputs(struct spv_ctx *c)
{
    UINT32 out_cntl = c->prog->pa_cl_vs_out_cntl;
    UINT32 target = 13;

    /* Position exports after POS0 are packed in hardware order: misc, then two distance vectors. */
    if (out_cntl & (1u << 21)) ++target; /* VS_OUT_MISC_VEC_ENA */
    if (out_cntl & (1u << 22)) c->vs_ccdist_target[0] = target++; /* VS_OUT_CCDIST0_VEC_ENA */
    if (out_cntl & (1u << 23)) c->vs_ccdist_target[1] = target; /* VS_OUT_CCDIST1_VEC_ENA */
    if (c->vs_ccdist_target[0] || c->vs_ccdist_target[1])
    {
        c->var_clip_distance = declare_distance_output(c, out_cntl & 0xffu, SpvBuiltInClipDistance);
        c->var_cull_distance = declare_distance_output(c, (out_cntl >> 8) & 0xffu, SpvBuiltInCullDistance);
    }
}

static void init_draw_record(struct spv_ctx *c)
{
    UINT32 input = add_global_var(c, c->t_ptr_in_u32, SpvStorageClassInput);
    struct spv_buf saved = c->sec_body;

    if (c->prog->stage == XS_STAGE_MS)
        add_decor1(c, input, SpvDecorationBuiltIn, SpvBuiltInDrawIndex);
    else
    {
        c->draw_index_var = input;
        add_decor(c, input, SpvDecorationPerPrimitiveEXT);
        add_decor(c, input, SpvDecorationFlat);
    }
    c->sec_body = c->sec_draw_record;
    c->draw_index = emit_load(c, c->t_u32, input);
    c->sec_draw_record = c->sec_body;
    c->sec_body = saved;
}

static void init_mesh_draw_index_output(struct spv_ctx *c, UINT32 max_prims)
{
    UINT32 array = alloc_id(c), pointer = alloc_id(c);

    spv_op(&c->sec_types, SpvOpTypeArray, 4);
    spv_put(&c->sec_types, array);
    spv_put(&c->sec_types, c->t_u32);
    spv_put(&c->sec_types, max_prims);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, pointer);
    spv_put(&c->sec_types, SpvStorageClassOutput);
    spv_put(&c->sec_types, array);
    c->draw_index_pointer = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, c->draw_index_pointer);
    spv_put(&c->sec_types, SpvStorageClassOutput);
    spv_put(&c->sec_types, c->t_u32);
    c->draw_index_var = add_global_var(c, pointer, SpvStorageClassOutput);
    add_decor(c, c->draw_index_var, SpvDecorationPerPrimitiveEXT);
    c->mesh_prim_locs++;
}

static void init_compute_dispatch_record(struct spv_ctx *c)
{
    struct spv_buf saved = c->sec_body;
    UINT32 physical_id, group, record;
    bool cbv = c->rs->compute_batch_cbv;

    c->var_workgroup_id = add_global_var(c, c->t_ptr_in_v3u32, SpvStorageClassInput);
    add_decor1(c, c->var_workgroup_id, SpvDecorationBuiltIn, SpvBuiltInWorkgroupId);
    c->sec_body = c->sec_draw_record;
    physical_id = emit_load(c, c->t_v3u32, c->var_workgroup_id);
    if (cbv)
    {
        UINT32 vec, lane;

        ensure_cbv_type(c);
        c->t_ptr_compute_batch_vec = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, c->t_ptr_compute_batch_vec);
        spv_put(&c->sec_types, SpvStorageClassUniform); spv_put(&c->sec_types, c->t_v4u32);
        c->compute_batch_ubo = add_global_var(c, c->t_ptr_unif_cbv, SpvStorageClassUniform);
        add_decor1(c, c->compute_batch_ubo, SpvDecorationDescriptorSet, 0);
        add_decor1(c, c->compute_batch_ubo, SpvDecorationBinding, 0);
        group = emit_extract(c, c->t_u32, physical_id, 0);
        vec = fetch_compute_batch_vec(c, emit_binop(c, SpvOpShiftRightLogical, c->t_u32, group, const_u32(c, 2)));
        lane = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, group, const_u32(c, 3));
        record = emit_binop(c, SpvOpVectorExtractDynamic, c->t_u32, vec, lane);
    }
    else
    {
        init_draw_record_image(c);
        record = fetch_draw_record_word(c, emit_extract(c, c->t_u32, physical_id, 0));
    }
    if (c->prog->cs_rsrc2 & XS_COMPUTE_GROUP_ID_YZ)
    {
        UINT32 width_x, width_y, offset_z, width_z, index;
        UINT32 scale = cbv ? 4 : 1;

        index = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, record, const_u32(c, XS_COMPUTE_BATCH_RECORD_SHIFT));
        c->draw_record_base = emit_binop(c, SpvOpIMul, c->t_u32, index, const_u32(c, c->compute_batch_dwords / scale));
        c->draw_record_base = emit_binop(c, SpvOpIAdd, c->t_u32, c->draw_record_base,
                const_u32(c, XS_COMPUTE_BATCH_GROUPS / scale));
        width_x = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, record,
                const_u32(c, XS_COMPUTE_BATCH_COORD_BITS), const_u32(c, XS_COMPUTE_BATCH_WIDTH_BITS));
        width_y = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, record,
                const_u32(c, XS_COMPUTE_BATCH_COORD_BITS + XS_COMPUTE_BATCH_WIDTH_BITS),
                const_u32(c, XS_COMPUTE_BATCH_WIDTH_BITS));
        if (c->prog->cs_rsrc2 & (1u << 7))
            c->compute_batch_group_id[0] = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, record, const_u32(c, 0), width_x);
        if (c->prog->cs_rsrc2 & (1u << 8))
            c->compute_batch_group_id[1] = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, record, width_x, width_y);
        if (c->prog->cs_rsrc2 & (1u << 9))
        {
            offset_z = emit_binop(c, SpvOpIAdd, c->t_u32, width_x, width_y);
            width_z = emit_binop(c, SpvOpISub, c->t_u32, const_u32(c, XS_COMPUTE_BATCH_COORD_BITS), offset_z);
            c->compute_batch_group_id[2] = emit_triop(c, SpvOpBitFieldUExtract, c->t_u32, record, offset_z, width_z);
        }
    }
    else
    {
        c->draw_record_base = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, record,
                const_u32(c, XS_COMPUTE_BATCH_GROUP_BITS + (cbv ? 2 : 0)));
        c->compute_batch_group_id[0] = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, record,
                const_u32(c, XS_COMPUTE_BATCH_GROUPS - 1));
    }
    c->sec_draw_record = c->sec_body;
    c->sec_body = saved;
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
        if (c->compute_batch_dwords)
        {
            /* The alternate root signature appends one root SRV. Its set
             * precedes the original static samplers and heap sets. */
            ++c->vk_set_count;
            ++c->static_samp_set;
        }
    }
    c->sampler_heap_set = c->vk_set_count + 0u;
    c->mutable_heap_set = c->vk_set_count + 2u;

    /* Function state vars */
    c->scc_var  = alloc_fn_var(c, c->t_ptr_fn_bool, c->c_false);
    c->vcc_var  = alloc_fn_var(c, c->t_ptr_fn_bool, c->c_false);
    c->exec_var = alloc_fn_var(c, c->t_ptr_fn_bool, c->c_true);
    if (c->cs_mask_mode)
    {
        c->exec_lo_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0xffffffffu));
        c->exec_hi_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, c->w64_folded ? 0xffffffffu : 0u));
        c->vcc_lo_var  = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
        c->vcc_hi_var  = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
    }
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

    /* Seed user-data SGPR provenance from FSSM/FSPX root_layout & used_res.
     * Merged/NGG stages (MS/GS/HS/DS) reserve s0..s7 for system SGPRs, so user data starts at s8! */
    {
        UINT32 ud_base = (p->stage == XS_STAGE_MS || p->stage == XS_STAGE_GS
                || p->stage == XS_STAGE_HS || p->stage == XS_STAGE_DS) ? 8u : 0u;
        UINT32 cs_user_sgprs = (p->stage == XS_STAGE_CS) ? ((p->cs_rsrc2 >> 1) & 0x1fu) : 0u;
        bool cs_has_spill_table = false;

        if (p->stage == XS_STAGE_CS && cs_user_sgprs >= 2u)
        {
            UINT32 min_spilled = 0xffffffffu;
            for (i = 0; i < p->root_layout_count; ++i)
            {
                const struct xs_fssm_root_layout *rl = &p->root_layout[i];
                if (rl->num_sgprs > 0 && rl->first_user_data >= cs_user_sgprs && rl->first_user_data < min_spilled)
                    min_spilled = rl->first_user_data;
            }
            if (min_spilled == 16u)
            {
                cs_has_spill_table = true;
                c->prov[0].kind = PROV_SPILL_TABLE;
            }
        }

        for (i = 0; i < p->root_layout_count; ++i)
        {
            const struct xs_fssm_root_layout *rl = &p->root_layout[i];
            if (cs_has_spill_table && rl->first_user_data >= cs_user_sgprs)
                continue;
            seed_root_param_sgpr(c, rl, ud_base + rl->first_user_data, 0, false);
        }

        /* Fallback: seed any user-data SGPR listed in used_res[] that wasn't already covered */
        for (i = 0; i < p->used_res_count; ++i)
        {
            const struct xs_fssm_used_res *u = &p->used_res[i];
            UINT32 sgpr = ud_base + u->first_user_data;
            struct xs_fssm_root_layout syn;
            if (sgpr >= MAX_SGPRS || c->prov[sgpr].kind != PROV_NONE) continue;
            if (cs_has_spill_table && u->first_user_data >= cs_user_sgprs) continue;
            if (u->root_type == XS_ROOT_IMMEDIATE_SAMPLER) continue;
            if (u->root_type == XS_ROOT_CONSTANTS && c->s_var[sgpr]) continue;
            memset(&syn, 0, sizeof(syn));
            syn.root_type = u->root_type;
            syn.first_user_data = u->first_user_data;
            syn.root_slot = u->root_slot;
            syn.base_reg = u->lower_bound;
            syn.num_sgprs = (u->root_type == XS_ROOT_DESCRIPTOR) ? 2u
                          : (u->root_type == XS_ROOT_CONSTANTS) ? u->desc_dwords
                          : 1u;
            seed_root_param_sgpr(c, &syn, sgpr, 0, false);
        }
    }

    /* Stage-specific inputs, outputs, and system live-ins */
    if (p->stage == XS_STAGE_VS)
    {
        c->var_gl_position = add_global_var(c, c->t_ptr_out_v4f32, SpvStorageClassOutput);
        add_decor1(c, c->var_gl_position, SpvDecorationBuiltIn, SpvBuiltInPosition);
        /* The console runs the same instructions for a position in every pass, so a depth prepass and a later
         * EQUAL-tested pass agree bit for bit; the host compiler may schedule the two pipelines differently. */
        add_decor(c, c->var_gl_position, SpvDecorationInvariant);
        declare_vs_distance_outputs(c);

        /* VertexIndex -> v0, InstanceIndex -> v3 */
        c->var_vertex_id = add_global_var(c, c->t_ptr_in_u32, SpvStorageClassInput);
        add_decor1(c, c->var_vertex_id, SpvDecorationBuiltIn, SpvBuiltInVertexIndex);
        emit_store(c, get_v_var(c, 0), emit_load(c, c->t_u32, c->var_vertex_id));

        c->var_instance_id = add_global_var(c, c->t_ptr_in_u32, SpvStorageClassInput);
        add_decor1(c, c->var_instance_id, SpvDecorationBuiltIn, SpvBuiltInInstanceIndex);
        emit_store(c, get_v_var(c, 3), emit_load(c, c->t_u32, c->var_instance_id));

        for (i = 0; i < p->vs_input_count; ++i)
        {
            UINT32 loc = p->vs_inputs[i].row;
            UINT32 comp_type = 3u; /* default FLOAT32 */
            UINT32 j, ivar, v4, k;

            for (j = 0; j < p->input_count; ++j)
            {
                if (p->inputs[j].system_value == 0 && p->inputs[j].reg == loc)
                {
                    comp_type = p->inputs[j].comp_type;
                    break;
                }
            }

            if (comp_type == 1u)
            {
                ivar = add_global_var(c, c->t_ptr_in_v4u32, SpvStorageClassInput);
                add_decor1(c, ivar, SpvDecorationLocation, loc);
                c->var_vs_in[i] = ivar;
                v4 = emit_load(c, c->t_v4u32, ivar);
                for (k = 0; k < 4; ++k)
                    if (p->vs_inputs[i].mask & (1u << k))
                        emit_store(c, get_v_var(c, p->vs_inputs[i].vgpr0 + k),
                                emit_extract(c, c->t_u32, v4, k));
            }
            else if (comp_type == 2u)
            {
                ivar = add_global_var(c, c->t_ptr_in_v4i32, SpvStorageClassInput);
                add_decor1(c, ivar, SpvDecorationLocation, loc);
                c->var_vs_in[i] = ivar;
                v4 = emit_load(c, c->t_v4i32, ivar);
                for (k = 0; k < 4; ++k)
                    if (p->vs_inputs[i].mask & (1u << k))
                        emit_store(c, get_v_var(c, p->vs_inputs[i].vgpr0 + k),
                                emit_bitcast(c, c->t_u32, emit_extract(c, c->t_i32, v4, k)));
            }
            else
            {
                ivar = add_global_var(c, c->t_ptr_in_v4f32, SpvStorageClassInput);
                add_decor1(c, ivar, SpvDecorationLocation, loc);
                c->var_vs_in[i] = ivar;
                v4 = emit_load(c, c->t_v4f32, ivar);
                for (k = 0; k < 4; ++k)
                    if (p->vs_inputs[i].mask & (1u << k))
                        emit_store(c, get_v_var(c, p->vs_inputs[i].vgpr0 + k),
                                emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, v4, k)));
            }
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
        UINT32 packed_ptr = 0;

        for (i = 0; i < p->ps_input_count; ++i)
        {
            UINT32 attr = p->ps_inputs[i].attr;
            UINT32 loc = p->ps_inputs[i].sig_row;
            if (attr < XS_MAX_SIG_ELEMS && !c->var_ps_in[attr])
            {
                bool packed = c->ps_in_packed[attr];
                UINT32 ivar;

                if (packed && !packed_ptr)
                {
                    UINT32 length = const_u32(c, 3);
                    UINT32 array_type = alloc_id(c);
                    UINT32 bary_ptr = alloc_id(c);

                    spv_op(&c->sec_types, SpvOpTypeArray, 4);
                    spv_put(&c->sec_types, array_type);
                    spv_put(&c->sec_types, c->t_v4f32);
                    spv_put(&c->sec_types, length);
                    packed_ptr = alloc_id(c);
                    spv_op(&c->sec_types, SpvOpTypePointer, 4);
                    spv_put(&c->sec_types, packed_ptr);
                    spv_put(&c->sec_types, SpvStorageClassInput);
                    spv_put(&c->sec_types, array_type);
                    spv_op(&c->sec_types, SpvOpTypePointer, 4);
                    spv_put(&c->sec_types, bary_ptr);
                    spv_put(&c->sec_types, SpvStorageClassInput);
                    spv_put(&c->sec_types, c->t_v3f32);
                    c->var_barycentric = add_global_var(c, bary_ptr, SpvStorageClassInput);
                    add_decor1(c, c->var_barycentric, SpvDecorationBuiltIn, SpvBuiltInBaryCoordKHR);
                }

                ivar = add_global_var(c, packed ? packed_ptr : c->t_ptr_in_v4f32, SpvStorageClassInput);
                add_decor1(c, ivar, SpvDecorationLocation, loc);
                if (packed)
                    add_decor(c, ivar, SpvDecorationPerVertexKHR);
                else if (p->ps_inputs[i].flags & XS_FSSM_PS_INPUT_FLAT)
                    add_decor(c, ivar, SpvDecorationFlat);
                c->var_ps_in[attr] = ivar;
            }
        }

        /* Exact AMD GFX10 SPI_PS_INPUT_ADDR VGPR walk (bits 0..15 in hardware order) */
        {
            UINT32 addr = p->spi_ps_input_addr;
            UINT32 vg = 0;
            UINT32 fc = 0;
            if (addr & (1u << 0)) vg += 2; /* PERSP_SAMPLE_ENA */
            if (addr & (1u << 1)) vg += 2; /* PERSP_CENTER_ENA */
            if (addr & (1u << 2)) vg += 2; /* PERSP_CENTROID_ENA */
            if (addr & (1u << 3)) vg += 3; /* PERSP_PULL_MODEL_ENA */
            if (addr & (1u << 4)) vg += 2; /* LINEAR_SAMPLE_ENA */
            if (addr & (1u << 5)) vg += 2; /* LINEAR_CENTER_ENA */
            if (addr & (1u << 6)) vg += 2; /* LINEAR_CENTROID_ENA */
            if (addr & (1u << 7)) vg += 1; /* LINE_STIPPLE_TEX_ENA */
            if (addr & 0x8f00u)
            {
                c->var_frag_coord = add_global_var(c, c->t_ptr_in_v4f32, SpvStorageClassInput);
                add_decor1(c, c->var_frag_coord, SpvDecorationBuiltIn, SpvBuiltInFragCoord);
                fc = emit_load(c, c->t_v4f32, c->var_frag_coord);
            }
            if (addr & (1u << 8))  emit_store(c, get_v_var(c, vg++), emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, fc, 0)));
            if (addr & (1u << 9))  emit_store(c, get_v_var(c, vg++), emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, fc, 1)));
            if (addr & (1u << 10)) emit_store(c, get_v_var(c, vg++), emit_bitcast(c, c->t_u32, emit_extract(c, c->t_f32, fc, 2)));
            if (addr & (1u << 11))
            {
                /* POS_W_FLOAT_ENA: the register holds w itself (what a D3D pixel shader reads as SV_Position.w),
                 * while the host FragCoord.w is 1/w, so take the reciprocal here (same FDiv as v_rcp_f32).
                 * x, y (pixel centres, +0.5) and z (window depth) above mean the same on both sides. */
                UINT32 rhw = emit_extract(c, c->t_f32, fc, 3);
                emit_store(c, get_v_var(c, vg++), emit_bitcast(c, c->t_u32,
                        emit_binop(c, SpvOpFDiv, c->t_f32, const_f32_bits(c, 0x3f800000u), rhw)));
            }
            if (addr & (1u << 12)) /* FRONT_FACE_ENA */
            {
                UINT32 ff;
                c->var_front_facing = add_global_var(c, c->t_ptr_in_bool, SpvStorageClassInput);
                add_decor1(c, c->var_front_facing, SpvDecorationBuiltIn, SpvBuiltInFrontFacing);
                ff = emit_load(c, c->t_bool, c->var_front_facing);
                emit_store(c, get_v_var(c, vg++), emit_triop(c, SpvOpSelect, c->t_u32, ff, const_u32(c, 1), const_u32(c, 0)));
            }
            if (addr & (1u << 13)) emit_store(c, get_v_var(c, vg++), const_u32(c, 0)); /* ANCILLARY_ENA */
            if (addr & (1u << 14)) emit_store(c, get_v_var(c, vg++), const_u32(c, 1)); /* SAMPLE_COVERAGE_ENA */
            if (addr & (1u << 15)) /* POS_FIXED_PT_ENA: (uint(y) << 16) | uint(x) */
            {
                UINT32 px = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                        emit_unop(c, SpvOpConvertFToU, c->t_u32, emit_extract(c, c->t_f32, fc, 0)), const_u32(c, 0xffffu));
                UINT32 py = emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                        emit_unop(c, SpvOpConvertFToU, c->t_u32, emit_extract(c, c->t_f32, fc, 1)), const_u32(c, 16));
                emit_store(c, get_v_var(c, vg++), emit_binop(c, SpvOpBitwiseOr, c->t_u32, px, py));
            }
        }

        /* MRT outputs matching OSG1 component types */
        for (i = 0; i < p->output_count; ++i)
        {
            const struct xs_sig_elem *o = &p->outputs[i];
            if (o->system_value == 64 || _stricmp(o->semantic_name, "SV_Target") == 0)
            {
                UINT32 m = o->semantic_index;
                if ((c->a8_rt_mask & 0x80000000u) && m >= 2) continue; /* dual-source: only SV_Target0/1 exist */
                if (m < 8 && !c->var_ps_out[m])
                {
                    UINT32 ptr_t = c->t_ptr_out_v4f32;
                    UINT32 val_t = c->t_v4f32;
                    if (o->comp_type == XS_COMP_UINT32) { ptr_t = c->t_ptr_out_v4u32; val_t = c->t_v4u32; }
                    else if (o->comp_type == XS_COMP_SINT32) { ptr_t = c->t_ptr_out_v4i32; val_t = c->t_v4i32; }
                    c->var_ps_out[m] = add_global_var(c, ptr_t, SpvStorageClassOutput);
                    if ((c->a8_rt_mask & 0x80000000u) && m == 1)
                    {
                        /* dual-source blending: SV_Target1 is the second source of attachment 0 */
                        add_decor1(c, c->var_ps_out[m], SpvDecorationLocation, 0);
                        add_decor1(c, c->var_ps_out[m], SpvDecorationIndex, 1);
                    }
                    else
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
        if (c->primitive_probe && c->var_ps_out[1] && c->ps_out_type_id[1] == c->t_v4f32
                && !(c->a8_rt_mask & 0x80000002u))
        {
            c->var_primitive_probe = add_global_var(c, c->t_ptr_in_u32, SpvStorageClassInput);
            add_decor1(c, c->var_primitive_probe, SpvDecorationBuiltIn, SpvBuiltInPrimitiveId);
            add_decor(c, c->var_primitive_probe, SpvDecorationFlat);
        }
    }
    else if (p->stage == XS_STAGE_CS)
    {
        UINT32 lid, wgid = 0, user_sgprs, next_tgid_s;
        UINT32 tx = p->cs_threads[0] ? p->cs_threads[0] : 64u;
        UINT32 ty = p->cs_threads[1] ? p->cs_threads[1] : 1u;
        UINT32 tz = p->cs_threads[2] ? p->cs_threads[2] : 1u;
        UINT32 total = tx * ty * tz;

        c->var_local_id = add_global_var(c, c->t_ptr_in_v3u32, SpvStorageClassInput);
        add_decor1(c, c->var_local_id, SpvDecorationBuiltIn, SpvBuiltInLocalInvocationId);
        lid = emit_load(c, c->t_v3u32, c->var_local_id);

        if (c->w64_folded)
        {
            /* Folded Wave64 CS: 1 host 32-lane warp = 1 console 64-lane wave.
             * Host thread h runs console threads tid0 = (h/32)*64 + (h%32) and tid1 = tid0 + 32. */
            UINT32 hx = emit_extract(c, c->t_u32, lid, 0);
            UINT32 wave = emit_binop(c, SpvOpShiftRightLogical, c->t_u32, hx, const_u32(c, 5));
            UINT32 lane = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, hx, const_u32(c, 31));
            UINT32 tid0 = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, wave, const_u32(c, 6)), lane);
            UINT32 tid1 = emit_binop(c, SpvOpIAdd, c->t_u32, tid0, const_u32(c, 32));
            UINT32 h;
            for (h = 0; h < 2; ++h)
            {
                UINT32 tid = h ? tid1 : tid0;
                c->w64_half = h;
                if (ty == 1u && tz == 1u)
                {
                    emit_store(c, get_v_var(c, 0), tid);
                    emit_store(c, get_v_var(c, 1), const_u32(c, 0));
                    emit_store(c, get_v_var(c, 2), const_u32(c, 0));
                }
                else
                {
                    UINT32 gx = emit_binop(c, SpvOpUMod, c->t_u32, tid, const_u32(c, tx));
                    UINT32 qx = emit_binop(c, SpvOpUDiv, c->t_u32, tid, const_u32(c, tx));
                    UINT32 gy = (tz == 1u) ? qx : emit_binop(c, SpvOpUMod, c->t_u32, qx, const_u32(c, ty));
                    UINT32 gz = (tz == 1u) ? const_u32(c, 0) : emit_binop(c, SpvOpUDiv, c->t_u32, qx, const_u32(c, ty));
                    emit_store(c, get_v_var(c, 0), gx);
                    emit_store(c, get_v_var(c, 1), gy);
                    emit_store(c, get_v_var(c, 2), gz);
                }
            }
            c->w64_half = 0;
            if ((total & 63u) != 0)
            {
                c->exec_init_partial = true;
                emit_store(c, c->exec_lo_var, emit_ballot_u32(c, emit_binop(c, SpvOpULessThan, c->t_bool, tid0, const_u32(c, total))));
                emit_store(c, c->exec_hi_var, emit_ballot_u32(c, emit_binop(c, SpvOpULessThan, c->t_bool, tid1, const_u32(c, total))));
            }
        }
        else
        {
            emit_store(c, get_v_var(c, 0), emit_extract(c, c->t_u32, lid, 0));
            emit_store(c, get_v_var(c, 1), emit_extract(c, c->t_u32, lid, 1));
            emit_store(c, get_v_var(c, 2), emit_extract(c, c->t_u32, lid, 2));
            if (c->cs_mask_mode && (total & 31u) != 0)
            {
                c->exec_init_partial = true;
                emit_store(c, c->exec_lo_var, emit_ballot_u32(c, c->c_true));
            }
        }

        if (!c->compute_batch_dwords)
        {
            c->var_workgroup_id = add_global_var(c, c->t_ptr_in_v3u32, SpvStorageClassInput);
            add_decor1(c, c->var_workgroup_id, SpvDecorationBuiltIn, SpvBuiltInWorkgroupId);
            wgid = emit_load(c, c->t_v3u32, c->var_workgroup_id);
        }

        user_sgprs = (p->cs_rsrc2 >> 1) & 0x1fu;
        next_tgid_s = user_sgprs;
        if (p->cs_rsrc2 & (1u << 7)) /* TGID_X_EN */
            wr_s_u32(c, next_tgid_s++, c->compute_batch_dwords
                    ? c->compute_batch_group_id[0] : emit_extract(c, c->t_u32, wgid, 0));
        if (p->cs_rsrc2 & (1u << 8)) /* TGID_Y_EN */
            wr_s_u32(c, next_tgid_s++, c->compute_batch_dwords
                    ? c->compute_batch_group_id[1] : emit_extract(c, c->t_u32, wgid, 1));
        if (p->cs_rsrc2 & (1u << 9)) /* TGID_Z_EN */
            wr_s_u32(c, next_tgid_s++, c->compute_batch_dwords
                    ? c->compute_batch_group_id[2] : emit_extract(c, c->t_u32, wgid, 2));
        if (p->cs_rsrc2 & (1u << 10)) /* TG_SIZE_EN */
        {
            UINT32 wave_sz = p->wave32 ? 32u : 64u;
            UINT32 num_waves = (total + wave_sz - 1u) / wave_sz;
            UINT32 hx = emit_extract(c, c->t_u32, lid, 0);
            UINT32 wid = c->w64_folded ? emit_binop(c, SpvOpShiftRightLogical, c->t_u32, hx, const_u32(c, 5))
                                       : emit_binop(c, SpvOpShiftRightLogical, c->t_u32, hx, const_u32(c, 5));
            UINT32 tginfo = emit_binop(c, SpvOpBitwiseOr, c->t_u32,
                    const_u32(c, num_waves & 0x3fu),
                    emit_binop(c, SpvOpShiftLeftLogical, c->t_u32,
                            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, wid, const_u32(c, 0x3fu)), const_u32(c, 20)));
            wr_s_u32(c, next_tgid_s++, tginfo);
        }
    }
    else if (p->stage == XS_STAGE_MS)
    {
        /* The console launches whole waves: a wave64 program runs with all 64 lanes on even when the stage
         * record's (HLSL) thread count is 32, and its upper half has vertices and primitives of its own to
         * export. So the host group is the thread count rounded up to the program's wave size. */
        UINT32 wave_sz = c->ms_wave64 ? 64u : 32u;
        UINT32 hlsl_threads = p->ms_hlsl_threads ? p->ms_hlsl_threads : (p->ms_group_lanes ? p->ms_group_lanes : 32u);
        UINT32 lanes = ((p->ms_group_lanes ? p->ms_group_lanes : 32u) + wave_sz - 1u) & ~(wave_sz - 1u);
        UINT32 max_v = p->ms_max_verts ? p->ms_max_verts : 64u;
        UINT32 max_p = p->ms_max_prims ? p->ms_max_prims : 64u;
        UINT32 stride, lid, tid, wgid, wgx, wave_shift, wave_id, c_max_v, c_max_p;
        UINT32 t_pv_st, t_pv_arr, t_ptr_pv_arr;
        UINT32 t_pi_arr, t_ptr_pi_arr;
        UINT32 t_v4_varr, t_ptr_v4_varr, t_v4_parr, t_ptr_v4_parr;
        UINT32 def_pos, def_tri, off;

        if (max_v > 256u) max_v = 256u;
        if (max_p > 256u) max_p = 256u;
        /* The v5 stride is in HLSL terms (numthreads product from the container's runtime info when it has
         * one; the stage record holds the same count), not in launched lanes. */
        stride = hlsl_threads;
        if (max_v > stride) stride = max_v;
        if (max_p > stride) stride = max_p;
        /* A mesh group is at most 128 threads, on the console and on the host; more can only be a misread
         * stage record. Keep the module creatable and mark the program instead of declaring a group no
         * device accepts. */
        if (lanes > 128u)
        {
            note_gap(c, XS_GAP_UNHANDLED, XS_GAP_ENC_TRANSLATOR, XS_GAP_OP_MESH_GROUP_LIMIT);
            lanes = 128u;
        }
        /* Lane n exports only vertex n and primitive n, so outputs past the lane count are never written:
         * declaring them only spends the host's mesh output memory (32 KiB on NVIDIA). */
        if (max_v > lanes) max_v = lanes;
        if (max_p > lanes) max_p = lanes;
        c->ms_group_lanes = lanes;
        c->ms_max_verts = max_v;
        c->ms_max_prims = max_p;

        c->var_local_id = add_global_var(c, c->t_ptr_in_v3u32, SpvStorageClassInput);
        add_decor1(c, c->var_local_id, SpvDecorationBuiltIn, SpvBuiltInLocalInvocationId);
        lid = emit_load(c, c->t_v3u32, c->var_local_id);
        tid = emit_extract(c, c->t_u32, lid, 0);
        c->ms_tid_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
        emit_store(c, c->ms_tid_var, tid);
        emit_store(c, get_v_var(c, 0), tid);

        if (c->ms_wave64 && !c->w64_folded && w64_pair_votes_enabled())
        {
            /* Per console wave of the group: two parities x two halves, each word (sequence << 1) | vote */
            UINT32 n = (lanes / 64u) * 4u, c_n = const_u32(c, n ? n : 4u), t_arr, t_ptr;
            if (!c->t_ptr_wg_u32)
            {
                c->t_ptr_wg_u32 = alloc_id(c);
                spv_op(&c->sec_types, SpvOpTypePointer, 4);
                spv_put(&c->sec_types, c->t_ptr_wg_u32); spv_put(&c->sec_types, SpvStorageClassWorkgroup);
                spv_put(&c->sec_types, c->t_u32);
            }
            t_arr = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypeArray, 4);
            spv_put(&c->sec_types, t_arr); spv_put(&c->sec_types, c->t_u32); spv_put(&c->sec_types, c_n);
            t_ptr = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypePointer, 4);
            spv_put(&c->sec_types, t_ptr); spv_put(&c->sec_types, SpvStorageClassWorkgroup); spv_put(&c->sec_types, t_arr);
            c->w64_vote_var = add_global_var(c, t_ptr, SpvStorageClassWorkgroup);
            c->w64_vote_seq_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
            c->w64_vote_pv_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
            c->w64_vote_it_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
            /* Workgroup memory starts undefined: clear every word (sequence 0 is never voted) before any lane
             * can vote. Entry is straight-line code for the whole group, so the barrier is uniform. */
            {
                /* the index first: an instruction emitted while this one is being written would land inside it */
                UINT32 idx = emit_binop(c, SpvOpUMod, c->t_u32, tid, c_n), ptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->t_ptr_wg_u32); spv_put(&c->sec_body, ptr); spv_put(&c->sec_body, c->w64_vote_var);
                spv_put(&c->sec_body, idx);
                spv_op(&c->sec_body, SpvOpAtomicStore, 5);
                spv_put(&c->sec_body, ptr); spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
                spv_put(&c->sec_body, const_u32(c, 0)); spv_put(&c->sec_body, const_u32(c, 0));
                emit_wg_control_barrier(c);
            }
        }

        /* v5 = WorkgroupId.x * mesh_stride (Scarlett NGG MeshGroup ABI) */
        c->var_workgroup_id = add_global_var(c, c->t_ptr_in_v3u32, SpvStorageClassInput);
        add_decor1(c, c->var_workgroup_id, SpvDecorationBuiltIn, SpvBuiltInWorkgroupId);
        wgid = emit_load(c, c->t_v3u32, c->var_workgroup_id);
        wgx = emit_extract(c, c->t_u32, wgid, 0);
        emit_store(c, get_v_var(c, 5), emit_binop(c, SpvOpIMul, c->t_u32, wgx, const_u32(c, stride)));

        /* s3 = MergedWaveInfo: wave index in bits 24..27 */
        if (c->prov[3].kind == PROV_NONE)
        {
            wave_shift = c->ms_wave64 ? 6u : 5u;
            wave_id = emit_binop(c, SpvOpBitwiseAnd, c->t_u32,
                    emit_binop(c, SpvOpShiftRightLogical, c->t_u32, tid, const_u32(c, wave_shift)),
                    const_u32(c, 0xfu));
            wr_s_u32(c, 3, emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, wave_id, const_u32(c, 24)));
        }

        /* The array lengths have to exist before the type instructions naming them are begun: a constant
         * first requested in the middle of one is emitted inside it (a module that does not parse). That
         * happens as soon as a maximum is not also the stride, e.g. 20 vertices and 10 primitives. */
        c_max_v = const_u32(c, max_v);
        c_max_p = const_u32(c, max_p);

        /* gl_MeshPerVertexEXT[max_v] { BuiltIn Position } */
        t_pv_st = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeStruct, 3);
        spv_put(&c->sec_types, t_pv_st); spv_put(&c->sec_types, c->t_v4f32);
        add_decor(c, t_pv_st, SpvDecorationBlock);
        add_mem_decor1(c, t_pv_st, 0, SpvDecorationBuiltIn, SpvBuiltInPosition);
        /* invariant position across pipelines, as for vertex shaders */
        spv_op(&c->sec_decor, SpvOpMemberDecorate, 4);
        spv_put(&c->sec_decor, t_pv_st);
        spv_put(&c->sec_decor, 0);
        spv_put(&c->sec_decor, SpvDecorationInvariant);

        t_pv_arr = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeArray, 4);
        spv_put(&c->sec_types, t_pv_arr); spv_put(&c->sec_types, t_pv_st); spv_put(&c->sec_types, c_max_v);
        t_ptr_pv_arr = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, t_ptr_pv_arr); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, t_pv_arr);
        c->var_mesh_verts = add_global_var(c, t_ptr_pv_arr, SpvStorageClassOutput);

        /* PrimitiveTriangleIndicesEXT[max_p] */
        t_pi_arr = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypeArray, 4);
        spv_put(&c->sec_types, t_pi_arr); spv_put(&c->sec_types, c->t_v3u32); spv_put(&c->sec_types, c_max_p);
        t_ptr_pi_arr = alloc_id(c);
        spv_op(&c->sec_types, SpvOpTypePointer, 4);
        spv_put(&c->sec_types, t_ptr_pi_arr); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, t_pi_arr);
        c->var_mesh_prim_indices = add_global_var(c, t_ptr_pi_arr, SpvStorageClassOutput);
        add_decor1(c, c->var_mesh_prim_indices, SpvDecorationBuiltIn, SpvBuiltInPrimitiveTriangleIndicesEXT);
        if (c->mesh_batch && c->mesh_batch->index_location != UINT_MAX)
            init_mesh_draw_index_output(c, c_max_p);
        if (c->primitive_probe)
        {
            UINT32 arr = alloc_id(c), ptr = alloc_id(c);
            c->t_ptr_primitive_probe = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypeArray, 4);
            spv_put(&c->sec_types, arr); spv_put(&c->sec_types, c->t_u32); spv_put(&c->sec_types, c_max_p);
            spv_op(&c->sec_types, SpvOpTypePointer, 4);
            spv_put(&c->sec_types, ptr); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, arr);
            spv_op(&c->sec_types, SpvOpTypePointer, 4);
            spv_put(&c->sec_types, c->t_ptr_primitive_probe);
            spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, c->t_u32);
            c->var_primitive_probe = add_global_var(c, ptr, SpvStorageClassOutput);
            add_decor1(c, c->var_primitive_probe, SpvDecorationBuiltIn, SpvBuiltInPrimitiveId);
            add_decor(c, c->var_primitive_probe, SpvDecorationPerPrimitiveEXT);
        }

        /* Per-vertex and per-primitive attribute output arrays */
        t_v4_varr = 0; t_ptr_v4_varr = 0;
        t_v4_parr = 0; t_ptr_v4_parr = 0;
        for (i = 0; i < p->vs_output_count; ++i)
        {
            bool per_prim = !!(p->vs_outputs[i].param & 0x80u);
            UINT32 par = p->vs_outputs[i].param & 0x7fu;
            UINT32 loc = p->vs_outputs[i].row;
            if (getenv("XS_MS_DENSE_LOC")) /* experiment: dense per-vertex locations (PS linkage NOT adjusted) */
            {
                UINT32 j, mask = 0;
                for (j = 0; j < p->vs_output_count; ++j)
                    if (!(p->vs_outputs[j].param & 0x80u) && p->vs_outputs[j].row < 32) mask |= 1u << p->vs_outputs[j].row;
                if (loc < 32) { UINT32 below = mask & ((1u << loc) - 1u), n = 0; while (below) { n += below & 1u; below >>= 1; } loc = n; }
            }
            if (par < XS_MAX_SIG_ELEMS && !c->var_mesh_out[par])
            {
                UINT32 ptr_t;
                if (per_prim)
                {
                    if (!t_ptr_v4_parr)
                    {
                        t_v4_parr = alloc_id(c);
                        spv_op(&c->sec_types, SpvOpTypeArray, 4);
                        spv_put(&c->sec_types, t_v4_parr); spv_put(&c->sec_types, c->t_v4f32); spv_put(&c->sec_types, c_max_p);
                        t_ptr_v4_parr = alloc_id(c);
                        spv_op(&c->sec_types, SpvOpTypePointer, 4);
                        spv_put(&c->sec_types, t_ptr_v4_parr); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, t_v4_parr);
                    }
                    ptr_t = t_ptr_v4_parr;
                }
                else
                {
                    if (!t_ptr_v4_varr)
                    {
                        t_v4_varr = alloc_id(c);
                        spv_op(&c->sec_types, SpvOpTypeArray, 4);
                        spv_put(&c->sec_types, t_v4_varr); spv_put(&c->sec_types, c->t_v4f32); spv_put(&c->sec_types, c_max_v);
                        t_ptr_v4_varr = alloc_id(c);
                        spv_op(&c->sec_types, SpvOpTypePointer, 4);
                        spv_put(&c->sec_types, t_ptr_v4_varr); spv_put(&c->sec_types, SpvStorageClassOutput); spv_put(&c->sec_types, t_v4_varr);
                    }
                    ptr_t = t_ptr_v4_varr;
                }
                c->var_mesh_out[par] = add_global_var(c, ptr_t, SpvStorageClassOutput);
                if (per_prim) c->mesh_prim_locs++; else c->mesh_vert_locs++;
                add_decor1(c, c->var_mesh_out[par], SpvDecorationLocation, loc);
                if (per_prim) add_decor(c, c->var_mesh_out[par], SpvDecorationPerPrimitiveEXT);
                c->mesh_out_per_prim[par] = per_prim;
            }
        }

        /* Uniform OpSetMeshOutputsEXT at shader entry (guaranteed uniform across entire workgroup!) */
        spv_op(&c->sec_body, SpvOpSetMeshOutputsEXT, 3);
        spv_put(&c->sec_body, const_u32(c, max_v));
        spv_put(&c->sec_body, const_u32(c, max_p));

        /* Initialize unused primitive indices to degenerate (0,0,0) and positions to (0,0,0,1) */
        def_tri = alloc_id(c);
        spv_op(&c->sec_body, SpvOpCompositeConstruct, 6);
        spv_put(&c->sec_body, c->t_v3u32); spv_put(&c->sec_body, def_tri);
        spv_put(&c->sec_body, const_u32(c, 0)); spv_put(&c->sec_body, const_u32(c, 0)); spv_put(&c->sec_body, const_u32(c, 0));

        def_pos = alloc_id(c);
        spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
        spv_put(&c->sec_body, c->t_v4f32); spv_put(&c->sec_body, def_pos);
        spv_put(&c->sec_body, const_f32_bits(c, 0)); spv_put(&c->sec_body, const_f32_bits(c, 0));
        spv_put(&c->sec_body, const_f32_bits(c, 0)); spv_put(&c->sec_body, const_f32_bits(c, 0x3f800000u));

        for (off = 0; off < max_p; off += lanes)
        {
            UINT32 idx = off ? emit_binop(c, SpvOpIAdd, c->t_u32, tid, const_u32(c, off)) : tid;
            UINT32 cond = emit_binop(c, SpvOpULessThan, c->t_bool, idx, const_u32(c, max_p));
            UINT32 lbl_w = alloc_id(c), lbl_e = alloc_id(c), ptr;
            spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
            spv_put(&c->sec_body, lbl_e); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
            spv_op(&c->sec_body, SpvOpBranchConditional, 4);
            spv_put(&c->sec_body, cond); spv_put(&c->sec_body, lbl_w); spv_put(&c->sec_body, lbl_e);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_w);
            ptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpAccessChain, 5);
            spv_put(&c->sec_body, c->t_ptr_out_v3u32); spv_put(&c->sec_body, ptr);
            spv_put(&c->sec_body, c->var_mesh_prim_indices); spv_put(&c->sec_body, idx);
            emit_store(c, ptr, def_tri);
            if (c->draw_index_var)
            {
                ptr = alloc_id(c);
                spv_op(&c->sec_body, SpvOpAccessChain, 5);
                spv_put(&c->sec_body, c->draw_index_pointer);
                spv_put(&c->sec_body, ptr);
                spv_put(&c->sec_body, c->draw_index_var);
                spv_put(&c->sec_body, idx);
                emit_store(c, ptr, c->draw_index);
            }
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_e);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_e);
        }
        for (off = 0; off < max_v; off += lanes)
        {
            UINT32 idx = off ? emit_binop(c, SpvOpIAdd, c->t_u32, tid, const_u32(c, off)) : tid;
            UINT32 cond = emit_binop(c, SpvOpULessThan, c->t_bool, idx, const_u32(c, max_v));
            UINT32 lbl_w = alloc_id(c), lbl_e = alloc_id(c), ptr;
            spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
            spv_put(&c->sec_body, lbl_e); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
            spv_op(&c->sec_body, SpvOpBranchConditional, 4);
            spv_put(&c->sec_body, cond); spv_put(&c->sec_body, lbl_w); spv_put(&c->sec_body, lbl_e);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_w);
            ptr = alloc_id(c);
            spv_op(&c->sec_body, SpvOpAccessChain, 6);
            spv_put(&c->sec_body, c->t_ptr_out_v4f32); spv_put(&c->sec_body, ptr);
            spv_put(&c->sec_body, c->var_mesh_verts); spv_put(&c->sec_body, idx); spv_put(&c->sec_body, const_u32(c, 0));
            emit_store(c, ptr, def_pos);
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_e);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_e);
        }
        {
            /* XS_MS_EMPTY_TAGS=<hex>[,..] (diagnostic): return right after output init (body unreachable) */
            const char *e = getenv("XS_MS_EMPTY_TAGS");
            char tg[16];
            sprintf(tg, "%08x", xs_cur_shader_tag);
            if (e && strstr(e, tg))
            {
                UINT32 dead = alloc_id(c);
                spv_op(&c->sec_body, SpvOpReturn, 1);
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, dead);
            }
        }
    }
}

struct spv_cfg_forward_block
{
    UINT32 postdom;
    UINT32 region_end;
    UINT32 taken_start; /* Nonzero when emitting the condition directly. */
    UINT32 first_pred;
    UINT32 last_pred;
};

struct spv_cfg_ctx
{
    const struct xs_gfx10_inst *insts;
    UINT32                      num_insts;
    const UINT32               *bb_pcs;
    UINT32                      num_bbs;
    const UINT32               *bb_first_inst;
    const UINT32               *bb_end_inst;
    const UINT32               *be_src;
    const UINT32               *be_dst;
    UINT32                      num_bes;
    struct sgpr_prov           *bb_in_prov;  /* [num_bbs * MAX_SGPRS] */
    UINT64                     *bb_in_vcode; /* [num_bbs * 4]: VGPR code-pool bitmask */
    bool                       *bb_reached;  /* [num_bbs] */
    struct spv_cfg_forward_block *forward;
};

struct spv_loop_span { UINT32 lo, hi; };

static void sim_seed_root_param_prov(struct spv_ctx *c, const struct xs_fssm_root_layout *rl,
        UINT32 dst_sgpr, UINT32 dword_off, struct sgpr_prov *prov)
{
    const struct xs_fssm_program *p = c->prog;
    const struct xs_root_sig *rs = c->rs;
    UINT32 slot = rl->root_slot;
    const struct xs_root_param *rp = (rs && slot < rs->num_params) ? &rs->params[slot] : NULL;

    if (dst_sgpr >= MAX_SGPRS) return;
    if (rl->root_type == XS_ROOT_CONSTANTS)
    {
        memset(&prov[dst_sgpr], 0, sizeof(prov[dst_sgpr]));
    }
    else if (dword_off == 0)
    {
        if (rl->root_type == XS_ROOT_DESCRIPTOR)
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
                    if (p->used_res[j].root_type == XS_ROOT_DESCRIPTOR && p->used_res[j].root_slot == slot)
                    {
                        if (p->used_res[j].res_type == XS_RES_UAV) pk = PROV_ROOT_UAV;
                        else if (p->used_res[j].res_type == XS_RES_CBV) pk = PROV_ROOT_CBV;
                        break;
                    }
                }
            }
            memset(&prov[dst_sgpr], 0, sizeof(prov[dst_sgpr]));
            prov[dst_sgpr].kind = pk;
            prov[dst_sgpr].set = c->root_desc_set;
            prov[dst_sgpr].binding = bind;
            prov[dst_sgpr].stride_bytes = 4u;
        }
        else if (rl->root_type == XS_ROOT_TABLE)
        {
            memset(&prov[dst_sgpr], 0, sizeof(prov[dst_sgpr]));
            prov[dst_sgpr].kind = PROV_DESC_TABLE;
            prov[dst_sgpr].root_slot = slot;
            prov[dst_sgpr].pc_table_idx = rp ? rp->table_idx : 0u;
            prov[dst_sgpr].static_offset_descs = 0u;
        }
        else if (rl->root_type == XS_ROOT_IMMEDIATE_SAMPLER)
        {
            if (rl->num_sgprs > 0)
            {
                memset(&prov[dst_sgpr], 0, sizeof(prov[dst_sgpr]));
                prov[dst_sgpr].kind = PROV_STATIC_SAMPLER;
                prov[dst_sgpr].set = c->static_samp_set;
                prov[dst_sgpr].binding = slot;
            }
        }
        else if (rl->root_type == XS_ROOT_RESOURCE_HEAP)
        {
            memset(&prov[dst_sgpr], 0, sizeof(prov[dst_sgpr]));
            prov[dst_sgpr].kind = PROV_RES_HEAP_BASE;
        }
        else if (rl->root_type == XS_ROOT_SAMPLER_HEAP)
        {
            memset(&prov[dst_sgpr], 0, sizeof(prov[dst_sgpr]));
            prov[dst_sgpr].kind = PROV_SMP_HEAP_BASE;
        }
    }
}

/* Forward CFG dataflow analysis for SGPR descriptor provenance.
 * Prevents dead/epilogue blocks (e.g. s_endpgm blocks clobbering root table SGPRs like s[4:5])
 * from poisoning provenance in later cold/out-of-line blocks! */
static void compute_cfg_provenance(struct spv_ctx *c, struct spv_cfg_ctx *cfg)
{
    UINT32 nb = cfg->num_bbs, iter, b;
    struct sgpr_prov entry_prov[MAX_SGPRS];
    struct sgpr_prov cur[MAX_SGPRS];
    UINT64 vcur[4];
    bool changed = true;

    if (!nb || !cfg->bb_in_prov || !cfg->bb_reached) return;

    memcpy(entry_prov, c->prov, sizeof(entry_prov));
    memcpy(cfg->bb_in_prov, c->prov, MAX_SGPRS * sizeof(struct sgpr_prov));
    if (cfg->bb_in_vcode) memset(cfg->bb_in_vcode, 0, (SIZE_T)nb * 4u * sizeof(UINT64));
    memset(cfg->bb_reached, 0, nb * sizeof(bool));
    cfg->bb_reached[0] = true;

    for (iter = 0; iter < 32u && changed; ++iter)
    {
        changed = false;
        for (b = 0; b < nb; ++b)
        {
            UINT32 i, i0 = cfg->bb_first_inst[b], i1 = cfg->bb_end_inst[b];
            UINT32 succ[2] = { 0xffffffffu, 0xffffffffu };
            UINT32 nsucc = 0, si;
            bool terminated = false;

            if (!cfg->bb_reached[b]) continue;
            memcpy(cur, cfg->bb_in_prov + (SIZE_T)b * MAX_SGPRS, sizeof(cur));
            if (cfg->bb_in_vcode) memcpy(vcur, cfg->bb_in_vcode + (SIZE_T)b * 4u, sizeof(vcur));
            else memset(vcur, 0, sizeof(vcur));

            for (i = i0; i < i1; ++i)
            {
                const struct xs_gfx10_inst *in = &cfg->insts[i];
                if (in->enc == GFX10_ENC_SOPP)
                {
                    if (in->op == 0x01u || in->op == 0x1fu || in->op == 0x1bu || in->op == 0x1eu)
                    {
                        terminated = true;
                        break;
                    }
                    else if (in->op == 0x02u)
                    {
                        INT32 tgt = branch_target(in);
                        int tb = (tgt >= 0) ? find_block_by_pc(cfg->bb_pcs, nb, (UINT32)tgt) : -1;
                        if (tb >= 0) succ[nsucc++] = (UINT32)tb;
                        terminated = true;
                        break;
                    }
                    else if (in->op >= 0x04u && in->op <= 0x09u)
                    {
                        INT32 tgt = branch_target(in);
                        int tb = (tgt >= 0) ? find_block_by_pc(cfg->bb_pcs, nb, (UINT32)tgt) : -1;
                        if (tb >= 0) succ[nsucc++] = (UINT32)tb;
                        if (b + 1 < nb) succ[nsucc++] = b + 1;
                        terminated = true;
                        break;
                    }
                }
                else if (in->enc == GFX10_ENC_SOP1)
                {
                    if ((in->op == 0x03u || in->op == 0x04u) && in->dst < MAX_SGPRS)
                    {
                        if (in->src0 < MAX_SGPRS && cur[in->src0].kind != PROV_NONE)
                        {
                            cur[in->dst] = cur[in->src0];
                            if (cur[in->dst].dyn_idx_var) cur[in->dst].dyn_idx_var = 1u;
                        }
                        else if (in->src0 >= MAX_SGPRS)
                        {
                            memset(&cur[in->dst], 0, sizeof(cur[0]));
                            if (in->op == 0x04u && in->dst + 1 < MAX_SGPRS)
                                memset(&cur[in->dst + 1], 0, sizeof(cur[0]));
                        }
                    }
                    else if ((in->op == 0x05u || in->op == 0x06u) && in->dst < MAX_SGPRS && in->src0 < MAX_SGPRS
                            && cur[in->src0].kind != PROV_NONE && cur[in->dst].kind == PROV_NONE)
                    {
                        cur[in->dst] = cur[in->src0];
                        if (cur[in->dst].dyn_idx_var) cur[in->dst].dyn_idx_var = 1u;
                    }
                    else if (in->op == 0x1fu && in->dst < MAX_SGPRS) /* s_getpc_b64 */
                    {
                        if (in->dst + 1 < MAX_SGPRS) memset(&cur[in->dst + 1], 0, sizeof(cur[0]));
                        memset(&cur[in->dst], 0, sizeof(cur[0]));
                        cur[in->dst].kind = PROV_CODE_PC;
                        cur[in->dst].has_addr_offset = true;
                    }
                }
                else if (in->enc == GFX10_ENC_SOP2 && in->dst < MAX_SGPRS)
                {
                    UINT32 imm = 0;
                    if (in->op == 0x00u || in->op == 0x02u || in->op == 0x04u)
                    {
                        if (in->src1 < MAX_SGPRS && cur[in->src1].kind == PROV_CODE_PC)
                        {
                            cur[in->dst] = cur[in->src1];
                            cur[in->dst].has_addr_offset = true;
                            if (eval_imm_u32(in->src0, in->literal, &imm))
                                cur[in->dst].static_byte_off += (INT32)imm;
                        }
                        else if (in->src0 < MAX_SGPRS && is_addr_base_prov(cur[in->src0].kind))
                        {
                            cur[in->dst] = cur[in->src0];
                            cur[in->dst].has_addr_offset = true;
                            if (eval_imm_u32(in->src1, in->literal, &imm))
                                cur[in->dst].static_byte_off += (INT32)imm;
                        }
                        else if (in->src1 < MAX_SGPRS && is_addr_base_prov(cur[in->src1].kind))
                        {
                            cur[in->dst] = cur[in->src1];
                            cur[in->dst].has_addr_offset = true;
                            if (eval_imm_u32(in->src0, in->literal, &imm))
                                cur[in->dst].static_byte_off += (INT32)imm;
                        }
                    }
                    else if (in->op == 0x0au || in->op == 0x0bu)
                    {
                        if (in->src0 < MAX_SGPRS && cur[in->src0].kind != PROV_NONE)
                            cur[in->dst] = cur[in->src0];
                        else if (in->src1 < MAX_SGPRS && cur[in->src1].kind != PROV_NONE)
                            cur[in->dst] = cur[in->src1];
                        if (cur[in->dst].dyn_idx_var) cur[in->dst].dyn_idx_var = 1u;
                    }
                    else if (in->op == 0x0eu || in->op == 0x10u)
                    {
                        if (in->src0 < MAX_SGPRS && eval_imm_u32(in->src1, in->literal, &imm) && cur[in->src0].kind != PROV_NONE)
                            cur[in->dst] = cur[in->src0];
                        else if (in->src1 < MAX_SGPRS && eval_imm_u32(in->src0, in->literal, &imm) && cur[in->src1].kind != PROV_NONE)
                            cur[in->dst] = cur[in->src1];
                        if (cur[in->dst].dyn_idx_var) cur[in->dst].dyn_idx_var = 1u;
                    }
                }
                else if (in->enc == GFX10_ENC_SOPK && in->op == 0x0fu && in->dst < MAX_SGPRS)
                {
                    if (is_addr_base_prov(cur[in->dst].kind))
                    {
                        cur[in->dst].has_addr_offset = true;
                        cur[in->dst].static_byte_off += (INT32)in->simm16;
                    }
                }
                else if (in->enc == GFX10_ENC_SMEM && in->op <= 0x04u)
                {
                    UINT32 nwords = 1u << in->op;
                    const struct sgpr_prov *bp = (in->sbase < MAX_SGPRS) ? &cur[in->sbase] : NULL;
                    if (bp && bp->kind == PROV_CODE_PC)
                    {
                        UINT32 k;
                        for (k = 0; k < nwords && (in->dst + k) < MAX_SGPRS; ++k)
                            memset(&cur[in->dst + k], 0, sizeof(cur[0]));
                    }
                    else if (bp && bp->kind == PROV_SPILL_TABLE
                            && (in->offset + bp->static_byte_off) >= 0 && ((in->offset + bp->static_byte_off) & 3) == 0
                            && (in->soffset == GFX10_OP_NULL || in->soffset == 128u))
                    {
                        INT32 eff_off = in->offset + bp->static_byte_off;
                        UINT32 k, rli;
                        for (k = 0; k < nwords && (in->dst + k) < MAX_SGPRS; ++k)
                        {
                            UINT32 ud = 16u + ((UINT32)eff_off >> 2) + k;
                            memset(&cur[in->dst + k], 0, sizeof(cur[0]));
                            for (rli = 0; rli < c->prog->root_layout_count; ++rli)
                            {
                                const struct xs_fssm_root_layout *rl = &c->prog->root_layout[rli];
                                if (rl->num_sgprs > 0 && ud >= rl->first_user_data && ud < rl->first_user_data + rl->num_sgprs)
                                {
                                    sim_seed_root_param_prov(c, rl, in->dst + k, ud - rl->first_user_data, cur);
                                    break;
                                }
                            }
                        }
                    }
                    else if (bp && (bp->kind == PROV_DESC_TABLE || bp->kind == PROV_RES_HEAP_BASE || bp->kind == PROV_SMP_HEAP_BASE)
                            && (nwords == 4 || nwords == 8 || nwords == 16))
                    {
                        struct sgpr_prov base_copy = *bp;
                        bool is_smp = (base_copy.kind == PROV_SMP_HEAP_BASE);
                        UINT32 stride_shift, sgpr_stride, n_descs, static_desc_off0 = 0, dk;
                        if (base_copy.kind == PROV_DESC_TABLE)
                            is_smp = is_desc_table_sampler(c, base_copy.root_slot);
                        stride_shift = is_smp ? 4u : 5u;
                        sgpr_stride  = is_smp ? 4u : 8u;
                        n_descs      = (nwords <= sgpr_stride) ? 1u : (nwords / sgpr_stride);
                        if (base_copy.kind == PROV_DESC_TABLE)
                            static_desc_off0 = base_copy.static_offset_descs + ((UINT32)in->offset >> stride_shift);
                        if (in->dst < MAX_SGPRS)
                            memset(cur + in->dst, 0, min(nwords, MAX_SGPRS - (UINT32)in->dst) * sizeof(cur[0]));
                        for (dk = 0; dk < n_descs; ++dk)
                        {
                            UINT32 dst_s = in->dst + dk * sgpr_stride;
                            enum prov_kind dst_kind = is_smp ? PROV_HEAP_SAMPLER : PROV_HEAP_SRV;
                            if (dst_s >= MAX_SGPRS) break;
                            if (base_copy.kind == PROV_DESC_TABLE)
                                dst_kind = resolve_table_desc_kind(c, base_copy.root_slot, static_desc_off0 + dk, nwords == 4);
                            memset(&cur[dst_s], 0, sizeof(cur[0]));
                            cur[dst_s].kind = dst_kind;
                            cur[dst_s].root_slot = base_copy.root_slot;
                            cur[dst_s].dyn_idx_var = 1u;
                            cur[dst_s].stride_bytes = (dst_kind == PROV_HEAP_CBV || dst_kind == PROV_ROOT_CBV) ? 16u : 0u;
                        }
                    }
                }
                else if (in->enc == GFX10_ENC_VOP1)
                {
                    UINT32 dv = (in->dst >= GFX10_OP_VGPR0) ? (UINT32)(in->dst - GFX10_OP_VGPR0) : MAX_VGPRS;
                    if (in->op == 0x01u) /* v_mov_b32 */
                    {
                        bool is_pc = (!in->sdwa_valid && !in->abs_mask && !in->neg_mask && !in->omod && !in->clamp)
                                && op_is_code_pc(cur, vcur, in->src0);
                        v_code_pc_set(vcur, dv, is_pc);
                    }
                    else if (in->op == 0x02u) /* v_readfirstlane_b32 (writes SGPR dv) */
                    {
                        if (dv < MAX_SGPRS && op_is_code_pc(cur, vcur, in->src0))
                        {
                            memset(&cur[dv], 0, sizeof(cur[0]));
                            cur[dv].kind = PROV_CODE_PC;
                            cur[dv].has_addr_offset = true;
                        }
                    }
                    else
                        v_code_pc_set(vcur, dv, false);
                }
                else if (in->enc == GFX10_ENC_VOP2)
                {
                    UINT32 dv = (in->dst >= GFX10_OP_VGPR0) ? (UINT32)(in->dst - GFX10_OP_VGPR0) : MAX_VGPRS;
                    if (in->op == 0x01u) /* v_cndmask_b32 */
                        v_code_pc_set(vcur, dv, !in->sdwa_valid && !in->abs_mask && !in->neg_mask
                                && op_is_code_pc(cur, vcur, in->src0) && op_is_code_pc(cur, vcur, in->src1));
                    else if (in->op == 0x25u) /* v_add_nc_u32 */
                        v_code_pc_set(vcur, dv, !in->sdwa_valid
                                && (op_is_code_pc(cur, vcur, in->src0) || op_is_code_pc(cur, vcur, in->src1)));
                    else
                        v_code_pc_set(vcur, dv, false);
                }
                else if (in->enc == GFX10_ENC_VOP3)
                {
                    UINT32 dv = (in->dst >= GFX10_OP_VGPR0) ? (UINT32)(in->dst - GFX10_OP_VGPR0) : MAX_VGPRS;
                    if (in->op == 0x101u) /* v_cndmask_b32 */
                        v_code_pc_set(vcur, dv, !in->abs_mask && !in->neg_mask
                                && op_is_code_pc(cur, vcur, in->src0) && op_is_code_pc(cur, vcur, in->src1));
                    else if (in->op == 0x125u || in->op == 0x30fu) /* v_add_nc_u32 / v_add_co_u32 */
                        v_code_pc_set(vcur, dv, op_is_code_pc(cur, vcur, in->src0) || op_is_code_pc(cur, vcur, in->src1));
                    else if (in->op == 0x181u) /* v_mov_b32 */
                        v_code_pc_set(vcur, dv, (!in->abs_mask && !in->neg_mask && !in->omod && !in->clamp)
                                && op_is_code_pc(cur, vcur, in->src0));
                    else if (in->op == 0x182u) /* v_readfirstlane_b32 */
                    {
                        if (dv < MAX_SGPRS && op_is_code_pc(cur, vcur, in->src0))
                        {
                            memset(&cur[dv], 0, sizeof(cur[0]));
                            cur[dv].kind = PROV_CODE_PC;
                            cur[dv].has_addr_offset = true;
                        }
                    }
                    else if (dv < MAX_VGPRS)
                    {
                        v_code_pc_set(vcur, dv, false);
                        if (in->op == 0x2ffu || in->op == 0x300u || in->op == 0x301u
                                || (in->op >= 0x164u && in->op <= 0x167u))
                            v_code_pc_set(vcur, dv + 1u, false);
                    }
                }
                else if (in->enc == GFX10_ENC_VOP3P || in->enc == GFX10_ENC_VINTRP)
                {
                    if (in->dst >= GFX10_OP_VGPR0)
                        v_code_pc_set(vcur, (UINT32)(in->dst - GFX10_OP_VGPR0), false);
                }
                else if (in->enc == GFX10_ENC_DS || in->enc == GFX10_ENC_MUBUF || in->enc == GFX10_ENC_MTBUF
                        || in->enc == GFX10_ENC_MIMG || in->enc == GFX10_ENC_FLAT)
                {
                    if (in->dst >= GFX10_OP_VGPR0)
                    {
                        UINT32 dv = (UINT32)(in->dst - GFX10_OP_VGPR0), k;
                        for (k = 0; k < 4u; ++k) v_code_pc_set(vcur, dv + k, false);
                    }
                }
            }

            if (!terminated && b + 1 < nb)
                succ[nsucc++] = b + 1;

            for (si = 0; si < nsucc; ++si)
            {
                UINT32 sb = succ[si];
                struct sgpr_prov *dst_arr = cfg->bb_in_prov + (SIZE_T)sb * MAX_SGPRS;
                UINT64 *dst_v = cfg->bb_in_vcode ? (cfg->bb_in_vcode + (SIZE_T)sb * 4u) : NULL;
                if (!cfg->bb_reached[sb])
                {
                    memcpy(dst_arr, cur, sizeof(cur));
                    if (dst_v) memcpy(dst_v, vcur, sizeof(vcur));
                    cfg->bb_reached[sb] = true;
                    changed = true;
                }
                else
                {
                    UINT32 s;
                    if (dst_v)
                    {
                        UINT32 j;
                        for (j = 0; j < 4u; ++j)
                        {
                            UINT64 nv = dst_v[j] | vcur[j];
                            if (nv != dst_v[j]) { dst_v[j] = nv; changed = true; }
                        }
                    }
                    for (s = 0; s < MAX_SGPRS; ++s)
                    {
                        if (dst_arr[s].kind == PROV_NONE && cur[s].kind != PROV_NONE)
                        {
                            dst_arr[s] = cur[s];
                            changed = true;
                        }
                        else if (dst_arr[s].kind == cur[s].kind && cur[s].kind != PROV_NONE)
                        {
                            if (cur[s].dyn_idx_var && !dst_arr[s].dyn_idx_var)
                            {
                                dst_arr[s].dyn_idx_var = 1u;
                                changed = true;
                            }
                            if (cur[s].has_addr_offset && !dst_arr[s].has_addr_offset)
                            {
                                dst_arr[s].has_addr_offset = true;
                                changed = true;
                            }
                        }
                        else if (dst_arr[s].kind != cur[s].kind && cur[s].kind != PROV_NONE
                                && entry_prov[s].kind != PROV_NONE && cur[s].kind == entry_prov[s].kind
                                && dst_arr[s].kind != entry_prov[s].kind)
                        {
                            dst_arr[s] = cur[s];
                            changed = true;
                        }
                    }
                }
            }
        }
    }
}

static UINT32 emit_cfg_block(struct spv_ctx *c, const struct spv_cfg_ctx *cfg, UINT32 b, bool direct_branch)
{
    UINT32 i, i0 = cfg->bb_first_inst[b], i1 = cfg->bb_end_inst[b];
    UINT32 branch_condition = 0;
    bool terminated = false;

    c->cur_bb_idx = b;
    bb_cache_reset(c);
    if (b == 0 && c->cur_block_guaranteed && !c->exec_init_partial)
    {
        c->bb_exec_b[0] = c->c_true;
        c->bb_exec_b[1] = c->c_true;
    }

    if (cfg->bb_in_prov && cfg->bb_reached && cfg->bb_reached[b])
    {
        UINT32 s;
        memcpy(c->prov, cfg->bb_in_prov + (SIZE_T)b * MAX_SGPRS, MAX_SGPRS * sizeof(struct sgpr_prov));
        if (cfg->bb_in_vcode)
            memcpy(c->v_code_pc, cfg->bb_in_vcode + (SIZE_T)b * 4u, sizeof(c->v_code_pc));
        for (s = 0; s < MAX_SGPRS; ++s)
            if (c->prov[s].dyn_idx_var)
                c->prov[s].dyn_idx_var = get_desc_idx_var(c, s);
    }

    c->cur_block_skip_barrier = false;
    if (c->prog->stage == XS_STAGE_MS)
    {
        for (i = i0; i < i1; ++i)
        {
            if (cfg->insts[i].enc == GFX10_ENC_SOPP && cfg->insts[i].op == 0x10u && (cfg->insts[i].simm16 & 0xfu) == 9u)
            {
                c->cur_block_skip_barrier = true;
                break;
            }
        }
    }

    for (i = i0; i < i1; ++i)
    {
        const struct xs_gfx10_inst *in = &cfg->insts[i];

        if (in->enc == GFX10_ENC_SOPP && (in->op == 0x01u || in->op == 0x1fu || in->op == 0x1bu || in->op == 0x1eu))
        {
            emit_store(c, c->pc_var, const_u32(c, 0xffffffffu));
            terminated = true;
            break;
        }
        else if (in->enc == GFX10_ENC_SOPP && in->op == 0x02u) /* s_branch */
        {
            INT32 tgt_pc = branch_target(in);
            int tb = (tgt_pc >= 0) ? find_block_by_pc(cfg->bb_pcs, cfg->num_bbs, (UINT32)tgt_pc) : -1;
            emit_store(c, c->pc_var, const_u32(c, tb >= 0 ? (UINT32)tb : 0xffffffffu));
            terminated = true;
            break;
        }
        else if (in->enc == GFX10_ENC_SOPP && in->op >= 0x04u && in->op <= 0x09u) /* s_cbranch_* */
        {
            INT32 tgt_pc = branch_target(in);
            int tb = (tgt_pc >= 0) ? find_block_by_pc(cfg->bb_pcs, cfg->num_bbs, (UINT32)tgt_pc) : -1;
            UINT32 fall_b = (b + 1 < cfg->num_bbs) ? (b + 1) : 0xffffffffu;
            UINT32 take_b = (tb >= 0) ? (UINT32)tb : 0xffffffffu;
            UINT32 cond = c->c_false;

            if (in->op == 0x04u) cond = emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_load(c, c->t_bool, c->scc_var));
            else if (in->op == 0x05u) cond = emit_load(c, c->t_bool, c->scc_var);
            else if (c->cs_mask_mode)
            {
                bool is_exec = (in->op == 0x08u || in->op == 0x09u);
                bool is_z    = (in->op == 0x06u || in->op == 0x08u);
                UINT32 v = emit_load(c, c->t_u32, is_exec ? c->exec_lo_var : c->vcc_lo_var);
                if (c->w64_folded)
                    v = emit_binop(c, SpvOpBitwiseOr, c->t_u32, v,
                            emit_load(c, c->t_u32, is_exec ? c->exec_hi_var : c->vcc_hi_var));
                cond = emit_binop(c, is_z ? SpvOpIEqual : SpvOpINotEqual, c->t_bool, v, const_u32(c, 0));
                if (in->op == 0x07u && c->irradiance_branch_count)
                {
                    UINT32 j;
                    for (j = 0; j < c->irradiance_branch_count; ++j)
                    {
                        UINT32 scope, vote;
                        if (c->irradiance_branch_pcs[j] != in->pc_dword) continue;
                        scope = const_u32(c, SpvScopeSubgroup);
                        vote = alloc_id(c);
                        c->used_subgroup_ops = true;
                        spv_op(&c->sec_body, SpvOpGroupNonUniformAny, 5);
                        spv_put(&c->sec_body, c->t_bool);
                        spv_put(&c->sec_body, vote);
                        spv_put(&c->sec_body, scope);
                        spv_put(&c->sec_body, cond);
                        cond = vote;
                        break;
                    }
                }
            }
            else if (in->op == 0x06u) /* vccz */
            {
                UINT32 scope = const_u32(c, SpvScopeSubgroup);
                UINT32 pred  = emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_load(c, c->t_bool, c->vcc_var));
                c->used_subgroup_ops = true;
                cond = alloc_id(c);
                spv_op(&c->sec_body, SpvOpGroupNonUniformAll, 5);
                spv_put(&c->sec_body, c->t_bool); spv_put(&c->sec_body, cond);
                spv_put(&c->sec_body, scope); spv_put(&c->sec_body, pred);
            }
            else if (in->op == 0x07u) /* vccnz */
            {
                UINT32 scope = const_u32(c, SpvScopeSubgroup);
                UINT32 pred  = emit_load(c, c->t_bool, c->vcc_var);
                c->used_subgroup_ops = true;
                cond = alloc_id(c);
                spv_op(&c->sec_body, SpvOpGroupNonUniformAny, 5);
                spv_put(&c->sec_body, c->t_bool); spv_put(&c->sec_body, cond);
                spv_put(&c->sec_body, scope); spv_put(&c->sec_body, pred);
            }
            else if (in->op == 0x08u) /* execz */
            {
                UINT32 scope = const_u32(c, SpvScopeSubgroup);
                UINT32 pred  = emit_unop(c, SpvOpLogicalNot, c->t_bool, emit_load(c, c->t_bool, c->exec_var));
                c->used_subgroup_ops = true;
                cond = alloc_id(c);
                spv_op(&c->sec_body, SpvOpGroupNonUniformAll, 5);
                spv_put(&c->sec_body, c->t_bool); spv_put(&c->sec_body, cond);
                spv_put(&c->sec_body, scope); spv_put(&c->sec_body, pred);
            }
            else if (in->op == 0x09u) /* execnz */
            {
                UINT32 scope = const_u32(c, SpvScopeSubgroup);
                UINT32 pred  = emit_load(c, c->t_bool, c->exec_var);
                c->used_subgroup_ops = true;
                cond = alloc_id(c);
                spv_op(&c->sec_body, SpvOpGroupNonUniformAny, 5);
                spv_put(&c->sec_body, c->t_bool); spv_put(&c->sec_body, cond);
                spv_put(&c->sec_body, scope); spv_put(&c->sec_body, pred);
            }

            /* wave64 mesh: execz/vccz (all) and execnz/vccnz (any) are decided for the whole console wave */
            if (c->w64_vote_var && in->op >= 0x06u && in->op <= 0x09u)
                cond = emit_w64_pair_vote(c, cond, in->op == 0x06u || in->op == 0x08u);
            if (direct_branch)
                branch_condition = cond;
            else
                emit_store(c, c->pc_var, emit_triop(c, SpvOpSelect, c->t_u32, cond,
                        const_u32(c, take_b), const_u32(c, fall_b)));
            terminated = true;
            break;
        }
        else
        {
            c->cur_inst_flags = c->ana ? c->ana->inst_flags[i] : 0x0fu;
            i += emit_inst(c, in, i1 - i) - 1;
            c->cur_inst_flags = 0x0fu;
        }
    }

    if (!terminated)
        emit_store(c, c->pc_var, const_u32(c, (b + 1 < cfg->num_bbs) ? (b + 1) : 0xffffffffu));

    bb_cache_flush(c);
    return branch_condition;
}

static void emit_wg_control_barrier(struct spv_ctx *c)
{
    spv_op(&c->sec_body, SpvOpControlBarrier, 4);
    spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
    spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
    spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsWorkgroupMemoryMask | SpvMemorySemanticsAcquireReleaseMask));
}

static UINT32 get_wg_loop_flag_var(struct spv_ctx *c)
{
    if (!c->wg_loop_flag_var)
    {
        if (!c->t_ptr_wg_u32)
        {
            c->t_ptr_wg_u32 = alloc_id(c);
            spv_op(&c->sec_types, SpvOpTypePointer, 4);
            spv_put(&c->sec_types, c->t_ptr_wg_u32);
            spv_put(&c->sec_types, SpvStorageClassWorkgroup);
            spv_put(&c->sec_types, c->t_u32);
        }
        c->wg_loop_flag_var = add_global_var(c, c->t_ptr_wg_u32, SpvStorageClassWorkgroup);
    }
    return c->wg_loop_flag_var;
}

static bool stage_uses_multiwarp_wg_barrier(const struct spv_ctx *c)
{
    if (c->prog->stage == XS_STAGE_CS)
        return (c->cs_host_threads == 0u || c->cs_host_threads > 32u);
    if (c->prog->stage == XS_STAGE_MS)
        return (c->lds_var != 0 && (c->ms_group_lanes == 0u || c->ms_group_lanes > 32u));
    return false;
}

static bool cfg_block_has_wg_barrier(const struct spv_ctx *c, const struct spv_cfg_ctx *cfg, UINT32 b)
{
    UINT32 idx;
    if (!stage_uses_multiwarp_wg_barrier(c)) return false;
    for (idx = cfg->bb_first_inst[b]; idx < cfg->bb_end_inst[b]; ++idx)
    {
        if (cfg->insts[idx].enc == GFX10_ENC_SOPP && cfg->insts[idx].op == 0x0au)
            return true;
    }
    return false;
}

static bool cfg_span_has_wg_barrier(const struct spv_ctx *c, const struct spv_cfg_ctx *cfg, UINT32 lo, UINT32 hi_incl)
{
    UINT32 b;
    if (!stage_uses_multiwarp_wg_barrier(c)) return false;
    for (b = lo; b <= hi_incl; ++b)
        if (cfg_block_has_wg_barrier(c, cfg, b))
            return true;
    return false;
}

static UINT32 emit_cfg_pc_guard(struct spv_ctx *c, UINT32 b)
{
    UINT32 pc = emit_load(c, c->t_u32, c->pc_var);
    UINT32 eq = emit_binop(c, SpvOpIEqual, c->t_bool, pc, const_u32(c, b));
    UINT32 lbl_then = alloc_id(c), lbl_end = alloc_id(c);

    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, lbl_end); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, eq); spv_put(&c->sec_body, lbl_then); spv_put(&c->sec_body, lbl_end);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_then);
    return lbl_end;
}

static void emit_cfg_end_guard(struct spv_ctx *c, UINT32 lbl_end)
{
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_end);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_end);
}

static void emit_cfg_guarded_block(struct spv_ctx *c, const struct spv_cfg_ctx *cfg, UINT32 b, bool guaranteed)
{
    c->cur_block_guaranteed = guaranteed;
    c->cur_block_deferred_barrier = false;
    if (guaranteed)
    {
        emit_cfg_block(c, cfg, b, false);
    }
    else
    {
        bool pre_bar = cfg_block_has_wg_barrier(c, cfg, b);
        UINT32 lbl_end;
        if (pre_bar)
            emit_wg_control_barrier(c);
        lbl_end = emit_cfg_pc_guard(c, b);
        emit_cfg_block(c, cfg, b, false);
        emit_cfg_end_guard(c, lbl_end);
        if (c->cur_block_deferred_barrier)
        {
            emit_wg_control_barrier(c);
            c->cur_block_deferred_barrier = false;
        }
    }
}

/* ---- Loop pass caps ----
 * A translated loop has to be bounded: data the host does not hold yet can turn a loop count into four billion, and
 * a loop that runs away in every lane loses the device. The bound is per loop and per entry (a counter that starts
 * again whenever the loop is entered from outside), sized by stage: long enough for what programs of that stage
 * really do, short enough that a pass full of runaway lanes still ends. A loop whose trip count the program itself
 * fixes runs that count even above the stage cap: an integration loop cut short is a wrong table, not a slow frame. */
#define XS_LOOP_CAP_PS        128u
#define XS_LOOP_CAP_VS_MS     256u
#define XS_LOOP_CAP_CS        4096u
#define XS_LOOP_TRIP_CEILING  65536u /* largest constant trip count that is honoured */

/* Successor blocks of b as the pc machine follows them (emit_cfg_block): the first branch or program end in the
 * block ends it, a branch to something that is no block ends the program. Returns the index of the instruction
 * that ends the block (the block's end index when it runs into the next block). */
static UINT32 cfg_block_succs(const struct spv_cfg_ctx *cfg, UINT32 b, UINT32 succ[2], UINT32 *nsucc)
{
    UINT32 i, i1 = cfg->bb_end_inst[b];

    *nsucc = 0;
    for (i = cfg->bb_first_inst[b]; i < i1; ++i)
    {
        const struct xs_gfx10_inst *in = &cfg->insts[i];

        if (in->enc != GFX10_ENC_SOPP) continue;
        if (in->op == 0x01u || in->op == 0x1fu || in->op == 0x1bu || in->op == 0x1eu)
            return i;
        if (in->op == 0x02u || (in->op >= 0x04u && in->op <= 0x09u))
        {
            INT32 tgt = branch_target(in);
            UINT32 lo = 0, hi = cfg->num_bbs;

            while (tgt >= 0 && lo < hi) /* bb_pcs is sorted (add_block_pc) */
            {
                UINT32 mid = lo + (hi - lo) / 2u;
                if (cfg->bb_pcs[mid] == (UINT32)tgt) { succ[(*nsucc)++] = mid; break; }
                if (cfg->bb_pcs[mid] < (UINT32)tgt) lo = mid + 1u; else hi = mid;
            }
            if (in->op != 0x02u && b + 1 < cfg->num_bbs) succ[(*nsucc)++] = b + 1;
            return i;
        }
    }
    if (b + 1 < cfg->num_bbs) succ[(*nsucc)++] = b + 1;
    return i1;
}

static struct spv_cfg_forward_block *cfg_find_forward_regions(const struct spv_ctx *c,
        const struct spv_cfg_ctx *cfg, bool direct_branches)
{
    UINT32 b, exit = cfg->num_bbs;
    struct spv_cfg_forward_block *blocks = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, exit * sizeof(*blocks));

    if (!blocks) return NULL;
    for (b = 0; b < exit; ++b)
        blocks[b].first_pred = exit;

    /* Intersect the forward successors' postdominator chains. A back edge
     * exits the current forward pass and starts another pass through the loop. */
    for (b = exit; b-- > 0;)
    {
        UINT32 successors[2], count, end = cfg_block_succs(cfg, b, successors, &count);
        UINT32 first = count && successors[0] > b ? successors[0] : exit;
        UINT32 second = first;
        UINT32 i;

        for (i = 0; i < count; ++i)
        {
            /* Processing blocks in reverse order leaves the earliest incoming edge here. */
            blocks[successors[i]].first_pred = b;
            if (blocks[successors[i]].last_pred < b)
                blocks[successors[i]].last_pred = b;
        }
        if (count == 2)
            second = successors[1] > b ? successors[1] : exit;
        else if (count == 1 && end < cfg->bb_end_inst[b])
        {
            const struct xs_gfx10_inst *in = &cfg->insts[end];
            if (in->enc == GFX10_ENC_SOPP && in->op >= 0x04u && in->op <= 0x09u)
                second = exit;
        }
        while (first != second)
        {
            if (first < second)
                first = blocks[first].postdom;
            else
                second = blocks[second].postdom;
        }
        blocks[b].postdom = first;
        if (count == 2 && successors[1] == b + 1 && successors[0] > b + 1)
        {
            if (successors[0] == first)
            {
                blocks[b].region_end = first;
                if (direct_branches) blocks[b].taken_start = first;
            }
            else if (direct_branches && successors[0] < first && first < exit)
            {
                blocks[b].region_end = first;
                blocks[b].taken_start = successors[0];
            }
        }
    }

    /* The join postdominates both successors. Each arm must have a single
     * entry from the branch, no edge from another arm or a later block,
     * and no multi-warp workgroup barrier (which needs lockstep PC guards). */
    for (b = 0; b < exit; ++b)
    {
        UINT32 i, end = blocks[b].region_end;
        UINT32 taken = blocks[b].taken_start;

        if (!end) continue;
        if (cfg_block_has_wg_barrier(c, cfg, b))
        {
            blocks[b].region_end = 0;
            blocks[b].taken_start = 0;
            continue;
        }
        for (i = b + 1; i < end; ++i)
        {
            UINT32 first = taken && i > taken ? taken : b;
            UINT32 limit = taken && i < taken ? taken : end;

            if (blocks[i].first_pred < first || blocks[i].last_pred >= limit
                    || (i == taken && blocks[i].last_pred != b)
                    || cfg_block_has_wg_barrier(c, cfg, i))
                break;
        }
        if (i != end)
        {
            blocks[b].region_end = 0;
            blocks[b].taken_start = 0;
        }
    }

    return blocks;
}

static void emit_cfg_forward_blocks(struct spv_ctx *c, const struct spv_cfg_ctx *cfg,
        UINT32 lo, UINT32 hi, UINT32 depth, bool entry_guaranteed)
{
    UINT32 b = lo, next_join = entry_guaranteed ? lo : hi;

    while (b < hi)
    {
        bool guaranteed = b == next_join;
        UINT32 end = cfg->forward ? cfg->forward[b].region_end : 0;
        UINT32 taken = cfg->forward ? cfg->forward[b].taken_start : 0;

        if (taken && end <= hi && depth < 16)
        {
            UINT32 outer = guaranteed ? 0 : emit_cfg_pc_guard(c, b);
            UINT32 fall_label = alloc_id(c), join = alloc_id(c);
            UINT32 taken_label = taken == end ? join : alloc_id(c), cond;

            c->cur_block_guaranteed = guaranteed;
            c->cur_block_deferred_barrier = false;
            cond = emit_cfg_block(c, cfg, b, true);
            if (taken == end)
                emit_store(c, c->pc_var, const_u32(c, end));
            spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
            spv_put(&c->sec_body, join); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
            spv_op(&c->sec_body, SpvOpBranchConditional, 4);
            spv_put(&c->sec_body, cond); spv_put(&c->sec_body, taken_label); spv_put(&c->sec_body, fall_label);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, fall_label);
            emit_cfg_forward_blocks(c, cfg, b + 1, taken, depth + 1, true);
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, join);
            if (taken < end)
            {
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, taken_label);
                emit_cfg_forward_blocks(c, cfg, taken, end, depth + 1, true);
                spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, join);
            }
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, join);
            if (outer) emit_cfg_end_guard(c, outer);
            if (guaranteed) next_join = end;
            b = end;
            continue;
        }

        emit_cfg_guarded_block(c, cfg, b, guaranteed);
        if (guaranteed)
            next_join = cfg->forward ? cfg->forward[b].postdom : hi;

        ++b;
        if (!taken && end > b && end <= hi && depth < 16)
        {
            UINT32 guard_end = emit_cfg_pc_guard(c, b);
            emit_cfg_forward_blocks(c, cfg, b, end, depth + 1, true);
            emit_cfg_end_guard(c, guard_end);
            b = end;
        }
    }
}

enum sgpr_wr_kind { SGPR_WR_NONE, SGPR_WR_SET, SGPR_WR_ADD, SGPR_WR_OTHER };

/* What an instruction does to SGPR reg, as far as the loop counter analysis cares: nothing, reg = *imm,
 * reg = SGPR *src + *imm (32-bit), or anything else. Whatever is not known to leave the register alone is
 * "anything else". */
static enum sgpr_wr_kind classify_sgpr_write(const struct xs_gfx10_inst *in, UINT32 reg, UINT32 *src, UINT32 *imm)
{
    UINT32 d = in->dst, v = 0;

    switch (in->enc)
    {
    case GFX10_ENC_SOP2:
        if (d == reg)
        {
            bool add = (in->op == 0x00u || in->op == 0x02u), sub = (in->op == 0x01u || in->op == 0x03u);
            if ((add || sub) && in->src0 < MAX_SGPRS && eval_imm_u32(in->src1, in->literal, &v))
            {
                *src = in->src0;
                *imm = add ? v : 0u - v;
                return SGPR_WR_ADD;
            }
            if (add && in->src1 < MAX_SGPRS && eval_imm_u32(in->src0, in->literal, &v))
            {
                *src = in->src1;
                *imm = v;
                return SGPR_WR_ADD;
            }
            return SGPR_WR_OTHER;
        }
        if (d + 1u != reg) return SGPR_WR_NONE;
        /* the 32-bit forms write one register: add/sub/min/max/cselect, the _b32 logic and shifts, mul, bfe_u32/i32,
         * absdiff, lshlN_add, pack, mul_hi; every other opcode is taken to write the pair */
        if (in->op <= 0x0au || (in->op >= 0x0eu && in->op <= 0x24u && !(in->op & 1u)) || in->op == 0x26u
                || in->op == 0x27u || in->op == 0x28u || in->op == 0x2cu || (in->op >= 0x2eu && in->op <= 0x36u))
            return SGPR_WR_NONE;
        return SGPR_WR_OTHER;

    case GFX10_ENC_SOP1:
        if (in->op == 0x30u || in->op == 0x31u || in->op == 0x49u) /* s_movreld_*, s_movrelsd_2: register picked by M0 */
            return SGPR_WR_OTHER;
        if (d == reg)
        {
            if (in->op == 0x03u && eval_imm_u32(in->src0, in->literal, &v)) /* s_mov_b32 reg, constant */
            {
                *imm = v;
                return SGPR_WR_SET;
            }
            if (in->op == 0x03u && in->src0 < MAX_SGPRS) /* s_mov_b32 reg, SGPR */
            {
                *src = in->src0;
                *imm = 0;
                return SGPR_WR_ADD;
            }
            return SGPR_WR_OTHER;
        }
        if (d + 1u != reg) return SGPR_WR_NONE;
        /* 32-bit results: mov/cmov/not/wqm/brev _b32, the bit counts and scans, sext, bitset _b32, quadmask_b32,
         * movrels_b32, abs, the _b32 saveexec/wrexec forms; every other opcode is taken to write the pair */
        if (in->op == 0x03u || in->op == 0x05u || in->op == 0x07u || in->op == 0x09u || in->op == 0x0bu
                || (in->op >= 0x0du && in->op <= 0x1bu) || in->op == 0x1du || in->op == 0x2cu || in->op == 0x2eu
                || in->op == 0x34u || (in->op >= 0x3cu && in->op <= 0x47u))
            return SGPR_WR_NONE;
        return SGPR_WR_OTHER;

    case GFX10_ENC_SOPK:
        if (in->op == 0x01u || (in->op >= 0x03u && in->op <= 0x0eu) || in->op == 0x13u || in->op == 0x15u
                || (in->op >= 0x17u && in->op <= 0x1au))
            return SGPR_WR_NONE; /* s_version, s_cmpk_*, s_setreg_*, s_waitcnt_* */
        if (d == reg && (in->op == 0x00u || in->op == 0x0fu)) /* s_movk_i32 / s_addk_i32 */
        {
            *src = reg;
            *imm = (UINT32)(INT32)in->simm16;
            return in->op == 0x00u ? SGPR_WR_SET : SGPR_WR_ADD;
        }
        if (d == reg) return SGPR_WR_OTHER;
        /* s_movk/s_cmovk/s_addk/s_mulk_i32 and s_getreg_b32 write one register; s_call_b64 and unknown opcodes
         * maybe two */
        if (in->op == 0x00u || in->op == 0x02u || in->op == 0x0fu || in->op == 0x10u || in->op == 0x12u)
            return SGPR_WR_NONE;
        return (d + 1u == reg) ? SGPR_WR_OTHER : SGPR_WR_NONE;

    case GFX10_ENC_SMEM: /* s_load_dword..x16, s_buffer_load_dword..x16; anything else is not relied on */
    {
        UINT32 n = 16u;
        if (in->op <= 0x04u) n = 1u << in->op;
        else if (in->op >= 0x08u && in->op <= 0x0cu) n = 1u << (in->op - 0x08u);
        return (reg >= d && reg < d + n) ? SGPR_WR_OTHER : SGPR_WR_NONE;
    }

    case GFX10_ENC_VOPC: /* a mask result (one or two registers) */
        return (d == reg || d + 1u == reg) ? SGPR_WR_OTHER : SGPR_WR_NONE;

    case GFX10_ENC_VOP3:
        if (in->op < 0x100u || in->op == 0x360u) /* compare to a mask register, v_readlane_b32 */
            return (d == reg || d + 1u == reg) ? SGPR_WR_OTHER : SGPR_WR_NONE;
        if (in->op == 0x128u || in->op == 0x129u || in->op == 0x12au || in->op == 0x30fu || in->op == 0x310u
                || in->op == 0x319u || in->op == 0x16du || in->op == 0x16eu || in->op == 0x176u || in->op == 0x177u)
            return (in->sdst == reg || in->sdst + 1u == reg) ? SGPR_WR_OTHER : SGPR_WR_NONE; /* carry / mask out */
        return SGPR_WR_NONE;

    case GFX10_ENC_VOP1:
        if (in->op == 0x02u) /* v_readfirstlane_b32: the destination field names an SGPR */
            return (d - GFX10_OP_VGPR0 == reg) ? SGPR_WR_OTHER : SGPR_WR_NONE;
        return SGPR_WR_NONE;

    case GFX10_ENC_UNKNOWN:
        return SGPR_WR_OTHER;

    default: /* SOPC, SOPP and everything that only writes vector registers, memory or outputs */
        return SGPR_WR_NONE;
    }
}

struct loop_counter
{
    UINT32 reg;        /* SGPR the latch compares */
    UINT32 cmp;        /* eq lg gt ge lt le signed (0..5), then unsigned (6..11): the SOPC numbering */
    UINT32 imm;        /* what it is compared with */
    bool   reg_is_lhs; /* reg <cmp> imm, else imm <cmp> reg */
    bool   back_scc;   /* the SCC value on which the latch branches back */
    UINT32 cmp_idx;    /* instruction index of the compare */
};

enum { LOOP_VAL_NONE = 0, LOOP_VAL_CONST, LOOP_VAL_VARYING };
struct loop_bb_val
{
    UINT32 val;
    union
    {
        UINT32 kind;  /* forward analysis: constant, varying or unreached */
        UINT32 reg;   /* backward analysis: register required at block entry, or MAX_SGPRS */
    };
};

static bool loop_cmp(UINT32 cmp, UINT32 a, UINT32 b)
{
    switch (cmp)
    {
    case 0: case 6: return a == b;
    case 1: case 7: return a != b;
    case 2:  return (INT32)a >  (INT32)b;
    case 3:  return (INT32)a >= (INT32)b;
    case 4:  return (INT32)a <  (INT32)b;
    case 5:  return (INT32)a <= (INT32)b;
    case 8:  return a >  b;
    case 9:  return a >= b;
    case 10: return a <  b;
    default: return a <= b;
    }
}

/* The latch of span [L, R] in its plain shape: block R ends in s_cbranch_scc0/1 back to L, and the SCC it tests was
 * set by a 32-bit compare of one SGPR with an immediate, with nothing after it in the block that may write SCC. */
static bool cfg_loop_find_latch(const struct spv_cfg_ctx *cfg, UINT32 L, UINT32 R, struct loop_counter *lc)
{
    UINT32 succ[2], nsucc, t, i;
    const struct xs_gfx10_inst *br;

    t = cfg_block_succs(cfg, R, succ, &nsucc);
    if (t >= cfg->bb_end_inst[R]) return false;
    br = &cfg->insts[t];
    if (br->enc != GFX10_ENC_SOPP || (br->op != 0x04u && br->op != 0x05u) || !nsucc || succ[0] != L)
        return false;
    lc->back_scc = (br->op == 0x05u);

    for (i = t; i-- > cfg->bb_first_inst[R];)
    {
        const struct xs_gfx10_inst *in = &cfg->insts[i];

        switch (in->enc)
        {
        case GFX10_ENC_SOPC:
            if (in->op > 0x0bu) return false; /* bit tests, 64-bit compares */
            lc->cmp = in->op;
            lc->cmp_idx = i;
            if (in->src0 < MAX_SGPRS && eval_imm_u32(in->src1, in->literal, &lc->imm))
            {
                lc->reg = in->src0;
                lc->reg_is_lhs = true;
                return true;
            }
            if (in->src1 < MAX_SGPRS && eval_imm_u32(in->src0, in->literal, &lc->imm))
            {
                lc->reg = in->src1;
                lc->reg_is_lhs = false;
                return true;
            }
            return false;
        case GFX10_ENC_SOPK:
            if (in->op >= 0x03u && in->op <= 0x0eu) /* s_cmpk_*: the _i32 forms sign-extend the immediate */
            {
                if (in->dst >= MAX_SGPRS) return false;
                lc->cmp = in->op - 0x03u;
                lc->cmp_idx = i;
                lc->imm = (in->op <= 0x08u) ? (UINT32)(INT32)in->simm16 : (UINT32)(UINT16)in->simm16;
                lc->reg = in->dst;
                lc->reg_is_lhs = true;
                return true;
            }
            if (in->op != 0x00u) return false; /* s_movk_i32 leaves SCC alone; the rest is not relied on */
            break;
        case GFX10_ENC_SOP1:
            if (in->op != 0x03u && in->op != 0x04u) return false; /* likewise only the plain moves */
            break;
        case GFX10_ENC_SOP2:
        case GFX10_ENC_UNKNOWN:
            return false;
        default: /* SOPP that is no branch, SMEM loads, and everything on vector registers: no SCC */
            break;
        }
    }
    return false;
}

/* Sum of the constant additions to the counter from the top of block L to each block of the span. It has to be the
 * same on every path (st[] holds it per block), or the count per pass is not fixed. False when the register is
 * written in any other way inside the span, when there is a second branch back to L, or when some block can be
 * reached with two different sums (an addition under a condition, or inside an inner loop). On success *pre is the
 * sum at the latch compare and *step the sum over one whole pass. */
static bool cfg_loop_counter_steps(const struct spv_cfg_ctx *cfg, UINT32 L, UINT32 R, const struct loop_counter *lc,
        struct loop_bb_val *st, UINT32 *pre, UINT32 *step)
{
    UINT32 b, i, k, succ[2], nsucc, t;
    bool have_pre = false, have_step = false;

    for (b = L; b <= R; ++b) st[b].kind = LOOP_VAL_NONE;
    st[L].kind = LOOP_VAL_CONST;
    st[L].val = 0;
    for (b = L; b <= R; ++b)
    {
        bool reached = (st[b].kind == LOOP_VAL_CONST);
        UINT32 sum = st[b].val, imm = 0;

        t = cfg_block_succs(cfg, b, succ, &nsucc);
        for (i = cfg->bb_first_inst[b]; i < t; ++i)
        {
            UINT32 src = MAX_SGPRS;
            if (b == R && i == lc->cmp_idx)
            {
                *pre = sum;
                have_pre = reached;
            }
            switch (classify_sgpr_write(&cfg->insts[i], lc->reg, &src, &imm))
            {
            case SGPR_WR_NONE: break;
            case SGPR_WR_ADD:
                if (src != lc->reg) return false;
                sum += imm;
                break;
            default:           return false;
            }
        }
        /* A block no path from L gets to (every edge into a reached block is checked below, so "not reached" is
         * final once its turn comes) only had its writes looked at. */
        if (!reached) continue;
        for (k = 0; k < nsucc; ++k)
        {
            UINT32 s = succ[k];

            if (s < L || s > R) continue; /* leaves the loop */
            if (s == L)
            {
                if (b != R || have_step) return false;
                *step = sum;
                have_step = true;
            }
            else if (st[s].kind == LOOP_VAL_NONE)
            {
                if (s <= b) return false; /* an inner loop entered below its top */
                st[s].kind = LOOP_VAL_CONST;
                st[s].val = sum;
            }
            else if (st[s].val != sum)
                return false;
        }
    }
    return have_pre && have_step;
}

/* Unrolled loops can carry the counter through several temporaries. Work backwards
 * from the latch, substituting reg = src + imm. At a branch both paths to the
 * latch must need the same register plus the same offset. A path that exits
 * early cannot increase the trip count. Only handle forward edges inside the body. */
static bool cfg_loop_counter_chain(const struct spv_cfg_ctx *cfg, UINT32 L, UINT32 R,
        const struct loop_counter *lc, struct loop_bb_val *st, UINT32 *pre, UINT32 *step)
{
    UINT32 b, i, k, succ[2], nsucc, t, reg, sum, src, imm;

    for (b = R + 1; b-- > L;)
    {
        t = cfg_block_succs(cfg, b, succ, &nsucc);
        reg = MAX_SGPRS;
        sum = 0;
        if (b == R)
        {
            reg = lc->reg;
            /* The same counter value must reach both the compare and the back edge. */
            for (i = lc->cmp_idx + 1; i < t; ++i)
                if (classify_sgpr_write(&cfg->insts[i], reg, &src, &imm) != SGPR_WR_NONE) return false;
            t = lc->cmp_idx;
        }
        else
        {
            for (k = 0; k < nsucc; ++k)
            {
                UINT32 s = succ[k];
                if (s < L || s > R) continue;
                if (s <= b) return false;
                if (st[s].reg == MAX_SGPRS) continue;
                if (reg != MAX_SGPRS && (reg != st[s].reg || sum != st[s].val)) return false;
                reg = st[s].reg;
                sum = st[s].val;
            }
        }
        if (reg != MAX_SGPRS)
        {
            for (i = t; i-- > cfg->bb_first_inst[b];)
            {
                switch (classify_sgpr_write(&cfg->insts[i], reg, &src, &imm))
                {
                case SGPR_WR_NONE: break;
                case SGPR_WR_ADD:  reg = src; sum += imm; break;
                default:           return false;
                }
            }
        }
        st[b].reg = reg;
        st[b].val = sum;
    }
    if (st[L].reg != lc->reg) return false;
    *pre = *step = st[L].val;
    return true;
}

/* The value the counter holds whenever span [L, R] is entered from outside: a forward constant propagation over
 * the whole program in which only "reg = constant" makes a constant and every other write makes the value unknown.
 * Whatever leaves the span is unknown too (the loop has changed the register an unknown number of times by then),
 * and the loop's own branch back is not an entry. False when that value is not one constant, or when the span can
 * be entered anywhere but at its top. */
static bool cfg_loop_counter_entry(const struct spv_cfg_ctx *cfg, UINT32 L, UINT32 R, const struct loop_counter *lc,
        struct loop_bb_val *st, UINT32 *entry)
{
    UINT32 b, i, k, round, succ[2], nsucc, t;
    bool changed = true;

    for (b = 0; b < cfg->num_bbs; ++b) st[b].kind = LOOP_VAL_NONE;
    st[0].kind = LOOP_VAL_VARYING; /* registers at program start are inputs */
    for (round = 0; changed; ++round)
    {
        if (round >= 64u) return false;
        changed = false;
        for (b = 0; b < cfg->num_bbs; ++b)
        {
            bool in_span = (b >= L && b <= R);
            struct loop_bb_val out = st[b];
            UINT32 imm = 0;

            if (in_span) out.kind = LOOP_VAL_VARYING;
            else if (out.kind == LOOP_VAL_NONE) continue; /* not reached (yet) */
            t = cfg_block_succs(cfg, b, succ, &nsucc);
            for (i = cfg->bb_first_inst[b]; !in_span && i < t; ++i)
            {
                UINT32 src = MAX_SGPRS;
                switch (classify_sgpr_write(&cfg->insts[i], lc->reg, &src, &imm))
                {
                case SGPR_WR_NONE: break;
                case SGPR_WR_SET:  out.kind = LOOP_VAL_CONST; out.val = imm; break;
                default:           out.kind = LOOP_VAL_VARYING; break;
                }
            }
            for (k = 0; k < nsucc; ++k)
            {
                bool to_span = (succ[k] >= L && succ[k] <= R);
                struct loop_bb_val *dst = &st[succ[k]];

                if (in_span && to_span) continue;
                if (to_span && succ[k] != L) return false;
                if (dst->kind == LOOP_VAL_NONE)
                {
                    *dst = out;
                    changed = true;
                }
                else if (dst->kind == LOOP_VAL_CONST && (out.kind != LOOP_VAL_CONST || out.val != dst->val))
                {
                    dst->kind = LOOP_VAL_VARYING;
                    changed = true;
                }
            }
        }
    }
    if (st[L].kind != LOOP_VAL_CONST) return false;
    *entry = st[L].val;
    return true;
}

/* Number of passes the program itself fixes for span [L, R], or 0 when it does not, when that cannot be shown in
 * the plain shape, or when the count is above XS_LOOP_TRIP_CEILING. The plain shape: the loop is entered at its top
 * only, with a scalar counter that holds one constant there; every pass adds the same constant to it; and the one
 * branch back, at the end of the span, tests a compare of the counter with an immediate. Other exits only make the
 * loop shorter. One pass of the host loop is one arrival at that compare (inner loops are host loops of their own),
 * so the count is found by running the counter. */
static UINT32 cfg_loop_const_trips(const struct spv_cfg_ctx *cfg, UINT32 L, UINT32 R)
{
    struct loop_counter lc;
    struct loop_bb_val *st;
    UINT32 pre = 0, step = 0, v = 0, n, trips = 0;

    if (!cfg_loop_find_latch(cfg, L, R, &lc)) return 0;
    if (!(st = HeapAlloc(GetProcessHeap(), 0, cfg->num_bbs * sizeof(*st)))) return 0;
    if ((cfg_loop_counter_steps(cfg, L, R, &lc, st, &pre, &step)
            || cfg_loop_counter_chain(cfg, L, R, &lc, st, &pre, &step)) && step
            && cfg_loop_counter_entry(cfg, L, R, &lc, st, &v))
    {
        /* pass n compares entry + pre + (n - 1) * step, 32-bit wrap-around included */
        v += pre;
        for (n = 1; n <= XS_LOOP_TRIP_CEILING; ++n, v += step)
        {
            bool scc = lc.reg_is_lhs ? loop_cmp(lc.cmp, v, lc.imm) : loop_cmp(lc.cmp, lc.imm, v);
            if (scc != lc.back_scc)
            {
                trips = n;
                break;
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, st);
    return trips;
}

/* Pass cap of the loop over span [L, R] at nesting depth 'depth': the stage cap, or the loop's own constant trip
 * count when that is larger. A loop that only has the stage cap is recorded as an approximation. */
static UINT32 loop_pass_cap(struct spv_ctx *c, const struct spv_cfg_ctx *cfg, UINT32 L, UINT32 R,
        UINT32 depth, bool *proven_const_trips)
{
    static UINT32 s_override;
    static int s_init;
    UINT32 cap, trips = 0;

    if (proven_const_trips) *proven_const_trips = false;
    if (!s_init)
    {
        /* XS_LOOP_LIMIT=<n> (diagnostic): this cap for every loop of every stage, whatever its trip count */
        const char *e = getenv("XS_LOOP_LIMIT");
        s_override = (e && atoi(e) > 0) ? (UINT32)atoi(e) : 0u;
        s_init = 1;
    }
    if (c->prog->stage == XS_STAGE_PS) cap = XS_LOOP_CAP_PS;
    else if (c->prog->stage == XS_STAGE_CS) cap = XS_LOOP_CAP_CS;
    else cap = XS_LOOP_CAP_VS_MS;

    /* At the last nesting depth that still gets host loops, inner back branches are passes of this loop
     * (emit_cfg_region), so its passes are not the program's count. */
    if (!s_override && depth + 1u < ARRAY_SIZE(c->loop_iter_var))
        trips = cfg_loop_const_trips(cfg, L, R);
    if (s_override) cap = s_override;
    else if (trips > cap) cap = trips;
    if (trips && !s_override && proven_const_trips)
        *proven_const_trips = true;
    if (!trips)
    {
        c->cur_pc = cfg->bb_pcs[L];
        note_gap(c, XS_GAP_APPROX, XS_GAP_ENC_TRANSLATOR, XS_GAP_OP_LOOP_CAP);
    }
    return cap;
}

static bool cfg_loop_pass_starts_at_header(const struct spv_cfg_ctx *cfg, UINT32 lo, UINT32 hi)
{
    UINT32 b;

    /* Each interior block is reached from an earlier block in the same
     * span. An external entry or an interior back edge needs the PC scan. */
    for (b = lo + 1; b <= hi; ++b)
        if (cfg->forward[b].first_pred < lo || cfg->forward[b].last_pred >= b)
            return false;
    return true;
}

static bool cfg_loop_has_direct_latch(const struct spv_cfg_ctx *cfg, UINT32 lo, UINT32 hi)
{
    UINT32 b = lo, successors[2], count;

    /* With no side entry or interior back edge, reaching the latch
     * on every forward path makes its condition the only repeat test. */
    while (b < hi) b = cfg->forward[b].postdom;
    if (b != hi) return false;
    cfg_block_succs(cfg, hi, successors, &count);
    return count == 2 && successors[0] == lo && successors[1] == hi + 1;
}

static UINT32 cfg_direct_latch_counter(const struct spv_ctx *c, const struct spv_cfg_ctx *cfg, UINT32 lo, UINT32 hi, UINT32 *step)
{
    UINT32 successors[2], count, i;
    UINT32 latch_end = cfg_block_succs(cfg, hi, successors, &count);

    for (i = latch_end; i-- > cfg->bb_first_inst[hi];)
    {
        const struct xs_gfx10_inst *in = &cfg->insts[i];
        UINT32 reg = in->dst, src, delta, j;

        if (in->enc != GFX10_ENC_SOP2 || reg >= MAX_SGPRS
                || classify_sgpr_write(in, reg, &src, &delta) != SGPR_WR_ADD
                || src != reg) continue;
        if (c->opt_dl_step)
        {
            if (delta == 0u || (delta > 65536u && delta < 0xffff0000u)) continue;
        }
        else if (delta != 1u && delta != UINT32_MAX) continue;

        /* There must be exactly one write to this SGPR per pass. The
         * latch executes on every pass of this proven forward span. */
        for (j = cfg->bb_first_inst[lo]; j < latch_end; ++j)
        {
            const struct xs_gfx10_inst *other = &cfg->insts[j];
            UINT32 unused;

            if (j != i && (classify_sgpr_write(other, reg, &src, &unused) != SGPR_WR_NONE
                    || (other->enc == GFX10_ENC_VOP3 && (other->sdst == reg || other->sdst + 1u == reg
                            || (other->op == 0x182u && other->dst == reg + GFX10_OP_VGPR0))))) break;
        }
        if (j == latch_end)
        {
            *step = delta;
            return reg;
        }
    }
    return MAX_SGPRS;
}

static void emit_cfg_direct_latch(struct spv_ctx *c, const struct spv_cfg_ctx *cfg,
        UINT32 lo, UINT32 hi, UINT32 counter, UINT32 limit_delta, bool uncapped_const_trips)
{
    UINT32 entry_guard = emit_cfg_pc_guard(c, lo);
    UINT32 header = alloc_id(c), body = alloc_id(c), cont = alloc_id(c), merge = alloc_id(c);
    UINT32 deadline = 0, repeat, within_cap, again;

    if (!uncapped_const_trips)
        deadline = emit_binop(c, SpvOpIAdd, c->t_u32, rd_s_u32(c, counter), const_u32(c, limit_delta));
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, header);
    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, header);
    spv_op(&c->sec_body, SpvOpLoopMerge, 4);
    spv_put(&c->sec_body, merge); spv_put(&c->sec_body, cont); spv_put(&c->sec_body, SpvLoopControlMaskNone);
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, body);

    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, body);
    c->cur_loop_depth++;
    emit_cfg_forward_blocks(c, cfg, lo, hi, 0, true);
    c->cur_block_guaranteed = true;
    c->cur_block_deferred_barrier = false;
    repeat = emit_cfg_block(c, cfg, hi, true);
    c->cur_loop_depth--;
    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, cont);

    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, cont);
    if (uncapped_const_trips)
    {
        again = repeat;
    }
    else
    {
        /* A bounded constant step first reaches the wrapped deadline at the original cap. */
        within_cap = emit_binop(c, SpvOpINotEqual, c->t_bool, rd_s_u32(c, counter), deadline);
        again = emit_binop(c, SpvOpLogicalAnd, c->t_bool, repeat, within_cap);
    }
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, again); spv_put(&c->sec_body, header); spv_put(&c->sec_body, merge);

    spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, merge);
    if (uncapped_const_trips)
    {
        emit_store(c, c->pc_var, const_u32(c, hi + 1));
    }
    else
    {
        /* If the guest still wanted to repeat, the pass cap ended the loop. */
        emit_store(c, c->pc_var, emit_triop(c, SpvOpSelect, c->t_u32, repeat,
                const_u32(c, 0xffffffffu), const_u32(c, hi + 1)));
        if (c->cs_mask_mode)
        {
            emit_store(c, c->exec_lo_var, emit_triop(c, SpvOpSelect, c->t_u32, repeat,
                    const_u32(c, 0), emit_load(c, c->t_u32, c->exec_lo_var)));
            emit_store(c, c->exec_hi_var, emit_triop(c, SpvOpSelect, c->t_u32, repeat,
                    const_u32(c, 0), emit_load(c, c->t_u32, c->exec_hi_var)));
        }
        else
        {
            emit_store(c, c->exec_var, emit_binop(c, SpvOpLogicalAnd, c->t_bool,
                    emit_unop(c, SpvOpLogicalNot, c->t_bool, repeat), emit_load(c, c->t_bool, c->exec_var)));
            if (c->prog->stage == XS_STAGE_PS)
            {
                UINT32 lbl_k = alloc_id(c), lbl_ok = alloc_id(c);
                spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
                spv_put(&c->sec_body, lbl_ok); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
                spv_op(&c->sec_body, SpvOpBranchConditional, 4);
                spv_put(&c->sec_body, repeat); spv_put(&c->sec_body, lbl_k); spv_put(&c->sec_body, lbl_ok);
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_k);
                spv_op(&c->sec_body, SpvOpKill, 1);
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_ok);
            }
        }
    }
    emit_cfg_end_guard(c, entry_guard);
}

/* Zero-OpSwitch recursive structured loop-tree CFG emitter:
 * Partitions [lo, hi) into forward-only guarded blocks and maximal nested loop intervals [L, R].
 * Eliminates the O(V * B^2) irreducible switch-loop clique in NVIDIA's SPIR-V compiler! */
static void emit_cfg_region(struct spv_ctx *c, const struct spv_cfg_ctx *cfg,
        UINT32 lo, UINT32 hi, bool is_loop_body, UINT32 depth)
{
    struct spv_loop_span stack_spans[256];
    struct spv_loop_span *spans = stack_spans;
    UINT32 spans_cap = ARRAY_SIZE(stack_spans);
    UINT32 nspans = 0, i, j, cur;
    UINT32 min_d = is_loop_body ? (lo + 1u) : lo;

    if (depth < ARRAY_SIZE(c->loop_iter_var) && min_d < hi)
    {
        if (cfg->num_bes > spans_cap)
        {
            struct spv_loop_span *dyn = HeapAlloc(GetProcessHeap(), 0, cfg->num_bes * sizeof(*dyn));
            if (dyn) { spans = dyn; spans_cap = cfg->num_bes; }
        }
        /* Gather all back-edges (s -> d) with min_d <= d <= s < hi */
        for (i = 0; i < cfg->num_bes && nspans < spans_cap; ++i)
        {
            UINT32 d = cfg->be_dst[i], s = cfg->be_src[i];
            if (d >= min_d && s < hi && d <= s)
            {
                spans[nspans].lo = d;
                spans[nspans].hi = s;
                nspans++;
            }
        }
        /* Insertion sort by lo ascending */
        for (i = 1; i < nspans; ++i)
        {
            struct spv_loop_span key = spans[i];
            j = i;
            while (j > 0 && spans[j - 1].lo > key.lo)
            {
                spans[j] = spans[j - 1];
                j--;
            }
            spans[j] = key;
        }
        /* Merge overlapping intervals into maximal loop spans */
        if (nspans > 1)
        {
            UINT32 out = 0;
            for (i = 1; i < nspans; ++i)
            {
                if (spans[i].lo <= spans[out].hi)
                {
                    if (spans[i].hi > spans[out].hi) spans[out].hi = spans[i].hi;
                }
                else
                {
                    spans[++out] = spans[i];
                }
            }
            nspans = out + 1u;
        }
    }

    cur = lo;
    for (i = 0; i < nspans; ++i)
    {
        UINT32 L = spans[i].lo, R = spans[i].hi;
        emit_cfg_forward_blocks(c, cfg, cur, L, 0, cur == 0 && !is_loop_body);
        {
            UINT32 loop_hdr = alloc_id(c), loop_body = alloc_id(c);
            UINT32 loop_cont = alloc_id(c), loop_merge = alloc_id(c);
            UINT32 cur_pc, cur_iter = 0, in_loop, iter_var = 0;
            bool proven_const_trips = false;
            UINT32 pass_cap = loop_pass_cap(c, cfg, L, R, depth, &proven_const_trips);
            bool wg_bar_loop = cfg_span_has_wg_barrier(c, cfg, L, R);
            bool uncapped = c->opt_uncapped_loops && proven_const_trips && !wg_bar_loop && !c->diag_on;
            /* Block zero's initial EXEC assumption is only safe at shader entry. */
            bool header_entry = L && L != R && !wg_bar_loop && cfg->forward
                    && (c->opt_cfg_forward || c->prog->stage == XS_STAGE_CS)
                    && cfg_loop_pass_starts_at_header(cfg, L, R);

            c->num_loops++;
            if (L && (L == R || header_entry) && cfg->forward
                    && ((c->prog->stage == XS_STAGE_CS && (!c->w64_folded || c->opt_dl_w64))
                            || (c->prog->stage != XS_STAGE_CS && c->opt_dl_noncs))
                    && !c->diag_on && !wg_bar_loop && cfg_loop_has_direct_latch(cfg, L, R))
            {
                if (uncapped && c->opt_dl_uncapped)
                {
                    emit_cfg_direct_latch(c, cfg, L, R, 0, 0, true);
                    cur = R + 1u;
                    continue;
                }
                else
                {
                    UINT32 step, counter = cfg_direct_latch_counter(c, cfg, L, R, &step);
                    UINT64 abs_step = (step <= 65536u) ? (UINT64)step : (UINT64)(0u - step);
                    if (counter < MAX_SGPRS && (UINT64)pass_cap * abs_step < (1ull << 32))
                    {
                        emit_cfg_direct_latch(c, cfg, L, R, counter, pass_cap * step, false);
                        cur = R + 1u;
                        continue;
                    }
                }
            }
            /* One pass counter per nesting depth is one per loop: loops of the same depth run one after the other,
             * and each starts its count again here, where it is entered from outside (its passes come back to
             * loop_hdr below). An inner loop therefore gets its full cap on every pass of the outer one. */
            if (!uncapped)
            {
                if (!c->loop_iter_var[depth])
                    c->loop_iter_var[depth] = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
                iter_var = c->loop_iter_var[depth];
                emit_store(c, iter_var, const_u32(c, 0));
            }

            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, loop_hdr);
            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, loop_hdr);
            cur_pc = emit_load(c, c->t_u32, c->pc_var);
            if (!uncapped) cur_iter = emit_load(c, c->t_u32, iter_var);
            if (L == R || header_entry)
                in_loop = emit_binop(c, SpvOpIEqual, c->t_bool, cur_pc, const_u32(c, L));
            else
                in_loop = emit_binop(c, SpvOpLogicalAnd, c->t_bool,
                        emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, cur_pc, const_u32(c, L)),
                        emit_binop(c, SpvOpULessThanEqual, c->t_bool, cur_pc, const_u32(c, R)));
            if (!uncapped)
                in_loop = emit_binop(c, SpvOpLogicalAnd, c->t_bool, in_loop,
                        emit_binop(c, SpvOpULessThan, c->t_bool, cur_iter, const_u32(c, pass_cap)));
            if (wg_bar_loop)
            {
                /* Keep all warps in the workgroup entering/exiting a barrier-containing loop in lockstep
                 * so no warp exits early and deadlocks remaining warps at BAR.SYNC! */
                UINT32 flag_var = get_wg_loop_flag_var(c);
                UINT32 vote = emit_triop(c, SpvOpSelect, c->t_u32, in_loop, const_u32(c, 1), const_u32(c, 0));
                UINT32 dummy_or = alloc_id(c), any_val = alloc_id(c);
                emit_wg_control_barrier(c);
                spv_op(&c->sec_body, SpvOpAtomicStore, 5);
                spv_put(&c->sec_body, flag_var);
                spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
                spv_put(&c->sec_body, const_u32(c, 0));
                spv_put(&c->sec_body, const_u32(c, 0));
                emit_wg_control_barrier(c);
                spv_op(&c->sec_body, SpvOpAtomicOr, 7);
                spv_put(&c->sec_body, c->t_u32);
                spv_put(&c->sec_body, dummy_or);
                spv_put(&c->sec_body, flag_var);
                spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
                spv_put(&c->sec_body, const_u32(c, 0));
                spv_put(&c->sec_body, vote);
                emit_wg_control_barrier(c);
                spv_op(&c->sec_body, SpvOpAtomicLoad, 6);
                spv_put(&c->sec_body, c->t_u32);
                spv_put(&c->sec_body, any_val);
                spv_put(&c->sec_body, flag_var);
                spv_put(&c->sec_body, const_u32(c, SpvScopeWorkgroup));
                spv_put(&c->sec_body, const_u32(c, 0));
                in_loop = emit_binop(c, SpvOpINotEqual, c->t_bool, any_val, const_u32(c, 0));
            }
            spv_op(&c->sec_body, SpvOpLoopMerge, 4);
            spv_put(&c->sec_body, loop_merge); spv_put(&c->sec_body, loop_cont); spv_put(&c->sec_body, SpvLoopControlMaskNone);
            spv_op(&c->sec_body, SpvOpBranchConditional, 4);
            spv_put(&c->sec_body, in_loop); spv_put(&c->sec_body, loop_body); spv_put(&c->sec_body, loop_merge);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, loop_body);
            c->cur_loop_depth++;
            if (L == R)
            {
                if (wg_bar_loop)
                {
                    emit_cfg_guarded_block(c, cfg, L, false);
                }
                else
                {
                    c->cur_block_guaranteed = true;
                    c->cur_block_deferred_barrier = false;
                    emit_cfg_block(c, cfg, L, false);
                }
            }
            else if (header_entry)
                emit_cfg_forward_blocks(c, cfg, L, R + 1u, 0, true);
            else
                emit_cfg_region(c, cfg, L, R + 1u, true, depth + 1u);
            c->cur_loop_depth--;
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, loop_cont);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, loop_cont);
            if (!uncapped)
                emit_store(c, iter_var, emit_binop(c, SpvOpIAdd, c->t_u32, cur_iter, const_u32(c, 1)));
            spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, loop_hdr);

            spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, loop_merge);
            if (!uncapped)
            {
                /* Out of the loop with the pc still inside the span: the cap ended it, the program did not. What
                 * the lane holds is half a result, so it leaves the program dead: pc at the end (no later block
                 * runs for it, and an enclosing loop does not come back here until its own cap), EXEC clear, and a
                 * pixel is discarded. Not an early return: lanes of a compute or mesh group may still wait for
                 * this one at a barrier, which it now reaches with every block skipped. */
                UINT32 pc2 = emit_load(c, c->t_u32, c->pc_var);
                UINT32 capped = (L == R || header_entry) ? emit_binop(c, SpvOpIEqual, c->t_bool, pc2, const_u32(c, L))
                        : emit_binop(c, SpvOpLogicalAnd, c->t_bool,
                                emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, pc2, const_u32(c, L)),
                                emit_binop(c, SpvOpULessThanEqual, c->t_bool, pc2, const_u32(c, R)));
                UINT32 lbl_t = alloc_id(c), lbl_m = alloc_id(c);
                spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
                spv_put(&c->sec_body, lbl_m); spv_put(&c->sec_body, SpvSelectionControlMaskNone);
                spv_op(&c->sec_body, SpvOpBranchConditional, 4);
                spv_put(&c->sec_body, capped); spv_put(&c->sec_body, lbl_t); spv_put(&c->sec_body, lbl_m);
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_t);
                if (c->diag_on && getenv("XS_DIAG_LOOPS"))
                {
                    /* diag: (0x100F0000 | tag low word, tag, last << 16 | first block of the span) */
                    UINT32 saved = c->diag_tag;
                    c->diag_tag = 0x100F0000u | (saved & 0xffffu);
                    emit_diag_record(c, const_u32(c, saved), const_u32(c, (R << 16) | (L & 0xffffu)));
                    c->diag_tag = saved;
                }
                emit_store(c, c->pc_var, const_u32(c, 0xffffffffu));
                if (c->cs_mask_mode)
                {
                    emit_store(c, c->exec_lo_var, const_u32(c, 0));
                    emit_store(c, c->exec_hi_var, const_u32(c, 0));
                }
                else
                    emit_store(c, c->exec_var, c->c_false);
                if (c->prog->stage == XS_STAGE_PS)
                    spv_op(&c->sec_body, SpvOpKill, 1);
                else
                {
                    spv_op(&c->sec_body, SpvOpBranch, 2); spv_put(&c->sec_body, lbl_m);
                }
                spv_op(&c->sec_body, SpvOpLabel, 2); spv_put(&c->sec_body, lbl_m);
            }
        }
        cur = R + 1u;
    }

    emit_cfg_forward_blocks(c, cfg, cur, hi, 0, cur == 0 && !is_loop_body);
    if (spans != stack_spans)
        HeapFree(GetProcessHeap(), 0, spans);
}

/* VIctory v2.1's widened VCC branches, in guest bytes. One physical subgroup
 * runs both halves in Wine, so vote over the combined VCC without adding
 * cross-subgroup meetings or moving any LDS instructions or barriers. */
static bool select_irradiance_branches(struct spv_ctx *c, const struct xs_gfx10_inst *insts, UINT32 count)
{
    static const UINT32 shade[] = {0x9f4, 0xc188, 0xf948, 0x10d10, 0x10d68, 0x133ec, 0x14764, 0x147ac};
    static const UINT32 secondary[] = {0xa734, 0xdedc, 0xf178, 0xf1d0, 0x11844, 0x12b0c, 0x12b54};
    const UINT32 *offsets = c->prog->irradiance_variant == 1 ? shade : secondary;
    const UINT32 expected = c->prog->irradiance_variant == 1 ? ARRAY_SIZE(shade) : ARRAY_SIZE(secondary);
    UINT32 i, j, seen = 0;

    if (!c->w64_folded || c->cs_host_threads != 32 || !c->is_multi_block) return false;
    for (j = 0; j < expected; ++j)
        c->irradiance_branch_pcs[j] = offsets[j] / sizeof(UINT32);

    for (i = 0; i < count; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];
        INT32 target;
        if (in->enc != GFX10_ENC_SOPP || (in->op != 0x02u && (in->op < 0x04u || in->op > 0x09u)))
            continue;
        target = branch_target(in);
        for (j = 0; j < expected; ++j)
        {
            UINT32 pc = c->irradiance_branch_pcs[j];

            /* The verified branch sites lie outside every enclosing loop in
             * these containers. Reject a site covered by any back edge. */
            if (target >= 0 && (UINT32)target <= pc && pc <= in->pc_dword)
                return false;
            if (pc != in->pc_dword) continue;
            if (in->op != 0x07u || target <= (INT32)pc || (UINT32)target >= c->code_end_dw)
                return false;
            ++seen;
        }
    }
    if (seen != expected) return false;
    c->irradiance_branch_count = expected;
    return true;
}

static void select_packed_ps_inputs(struct spv_ctx *c, const struct xs_gfx10_inst *insts, UINT32 count)
{
    const struct xs_fssm_program *p = c->prog;
    UINT32 center_i = GFX10_OP_VGPR0 + (p->spi_ps_input_addr & 1u ? 2 : 0);
    bool used[XS_MAX_SIG_ELEMS] = {0}, unsupported[XS_MAX_SIG_ELEMS] = {0};
    UINT32 i;

    /* SPI puts the perspective center pair after the optional perspective sample pair. */
    if (!(p->spi_ps_input_addr & 2u))
        return;

    for (i = 0; i < count; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];
        UINT32 attr = in->src0 & 0x3fu;

        if (in->enc == GFX10_ENC_VINTRP && in->vintrp_attr < XS_MAX_SIG_ELEMS)
            unsupported[in->vintrp_attr] = true;
        if (in->enc != GFX10_ENC_VOP3 || attr >= XS_MAX_SIG_ELEMS)
            continue;
        if (in->op == 0x35au) /* v_interp_p2_f16 */
        {
            used[attr] = true;
            unsupported[attr] |= in->src1 != center_i + 1;
        }
        if ((in->op == 0x342u && in->src1 != center_i) || in->op == 0x343u)
            unsupported[attr] = true; /* Different I coordinate or a VGPR-supplied P0. */
    }

    for (i = 0; i < p->ps_input_count; ++i)
    {
        const struct xs_fssm_ps_input *input = &p->ps_inputs[i];
        UINT32 attr = input->attr;
        if (attr < XS_MAX_SIG_ELEMS && (input->flags & XS_FSSM_PS_INPUT_PACKED_F16)
                && !(input->flags & XS_FSSM_PS_INPUT_FLAT))
            c->ps_in_packed[attr] = used[attr] && !unsupported[attr];
    }
}

static bool xs_spirv_compile_fssm_internal(const struct xs_fssm_program *prog, const struct xs_root_sig *rs,
        UINT32 a8_rt_mask, const struct xs_primitive_probe *probe, const struct xs_mesh_batch_shader *batch,
        UINT32 compute_batch_dwords, struct xs_spirv_result *out)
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
    if (probe && ((prog->stage != XS_STAGE_MS && prog->stage != XS_STAGE_PS)
            || probe->base_sgpr >= MAX_SGPRS || probe->draw_sgpr >= MAX_SGPRS))
        return false;
    if (batch && (!rs || prog->is_pc_dxbc || prog->is_raw_spirv || (prog->stage != XS_STAGE_MS && prog->stage != XS_STAGE_PS)
            || (batch->index_location >= XS_MAX_SIG_ELEMS
                && (prog->stage != XS_STAGE_MS || batch->index_location != UINT_MAX))
            || (batch->addresses ? batch->address_offset % sizeof(UINT32) : batch->descriptor_set != rs->vk_set_count + 3)
            || !batch->record_dwords || batch->record_dwords > ARRAY_SIZE(c->draw_record_words)))
        return false;

    c = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c));
    if (c) c->a8_rt_mask = a8_rt_mask;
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
            rewrite_far_branch(insts, num_insts, prog->code_dwords);
            num_insts++;
            if (in->enc == GFX10_ENC_MIMG && in->op >= 0x0fu && in->op <= 0x1au && in->op != 0x13u)
                c->has_image_atomics = true;
            if (in->enc == GFX10_ENC_SOPP && (in->op == 0x02u || (in->op >= 0x04u && in->op <= 0x09u)))
            {
                INT32 tgt = branch_target(in);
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
            INT32 tgt = branch_target(in);
            if (tgt >= 0) add_block_pc(bb_pcs, &num_bbs, (UINT32)tgt, prog->code_dwords);
            add_block_pc(bb_pcs, &num_bbs, in->pc_dword + in->size_dwords, prog->code_dwords);
        }
        else if (in->enc == GFX10_ENC_SOPP && (in->op == 0x01u || in->op == 0x1fu))
        {
            if (i + 1 < num_insts)
                add_block_pc(bb_pcs, &num_bbs, insts[i + 1].pc_dword, prog->code_dwords);
        }
    }
    /* In multi-block compute shaders, split basic blocks right after s_barrier so
     * deferred Workgroup barriers execute right after the block's merge label. */
    if (num_bbs > 1 && prog->stage == XS_STAGE_CS)
    {
        for (i = 0; i < num_insts; ++i)
        {
            if (insts[i].enc == GFX10_ENC_SOPP && insts[i].op == 0x0au && i + 1 < num_insts)
                add_block_pc(bb_pcs, &num_bbs, insts[i + 1].pc_dword, prog->code_dwords);
        }
    }

    /* Initialize SPIR-V builder */
    c->prog = prog;
    c->primitive_probe = probe;
    c->mesh_batch = batch;
    c->compute_batch_dwords = compute_batch_dwords;
    c->diag_tag = xs_cur_shader_tag;
    c->diag_on = xs_shader_diag_enabled(c->diag_tag);
    c->null_page_probe = prog->stage == XS_STAGE_PS && !c->diag_on && xs_null_page_probe_enabled();
    if ((batch || compute_batch_dwords) && c->diag_on) goto done;
    c->rs = rs;
    c->code_end_dw = pc;
    c->next_id = 1;
    c->glsl_ext_id = alloc_id(c);
    c->main_fn_id = alloc_id(c);
    c->opt_all_stage_fp16     = xs_spv_feature_on("XS_SPV_ALL_STAGE_FP16");
    c->opt_all_stage_wide_srv = xs_spv_feature_on("XS_SPV_ALL_STAGE_WIDE_SRV");
    /* Keep CFG_FORWARD, DL_NONCS, and HOIST_DESC opt-in: enabling direct forward
     * branches/direct-latch loops on PS/MS/barrier/w64_folded shaders triggered
     * Xid 13 Class 0000c997 SM Warp MMU faults in 3D frames. */
    c->opt_cfg_forward        = xs_spv_feature_opt_in("XS_SPV_CFG_FORWARD");
    c->opt_direct_latch       = xs_spv_feature_on("XS_SPV_DIRECT_LATCH");
    c->opt_dl_w64             = c->opt_direct_latch && xs_spv_feature_on("XS_SPV_DL_W64");
    c->opt_dl_noncs           = c->opt_direct_latch && xs_spv_feature_opt_in("XS_SPV_DL_NONCS");
    c->opt_dl_step            = c->opt_direct_latch && xs_spv_feature_on("XS_SPV_DL_STEP");
    c->opt_dl_uncapped        = c->opt_direct_latch && xs_spv_feature_on("XS_SPV_DL_UNCAPPED");
    c->opt_uncapped_loops     = xs_spv_feature_on("XS_SPV_UNCAPPED_LOOPS");
    c->opt_w64_smart          = xs_spv_feature_on("XS_SPV_W64_SMART");
    c->opt_hoist_desc         = xs_spv_feature_opt_in("XS_SPV_HOIST_DESC") && (num_insts <= 16384u);
    c->opt_emit_simplify      = xs_spv_feature_on("XS_SPV_EMIT_SIMPLIFY");
    if (num_insts > 16384u)
        c->opt_cfg_forward = false;
    c->is_multi_block = (num_bbs > 1);
    c->cs_mask_mode = (prog->stage == XS_STAGE_CS);
    c->packed_float16 = (c->cs_mask_mode || c->opt_all_stage_fp16) && (a8_rt_mask & XS_SHADER_PACKED_FLOAT16);
    c->packed_float16_fma = c->packed_float16 && (a8_rt_mask & XS_SHADER_PACKED_FLOAT16_FMA);
    c->w64_folded = false;
    c->vgpr_limit = prog->num_vgprs && prog->num_vgprs < MAX_VGPRS ? prog->num_vgprs : MAX_VGPRS;
    c->packed_b5_uav = (a8_rt_mask & XS_SHADER_PACKED_B5_UAV) != 0;
    c->image_atomic64 = (a8_rt_mask & XS_SHADER_IMAGE_ATOMIC64) != 0;
    if (prog->stage == XS_STAGE_PS && (a8_rt_mask & XS_SHADER_FRAGMENT_BARYCENTRIC))
        select_packed_ps_inputs(c, insts, num_insts);

    /* A mesh program's wave size is the stage record's wave32 flag, not whether it happens to contain
     * v_mbcnt_hi: the flag agrees with the code of every captured shader (wave32 is never set together with
     * 64-bit mask code), and a wave64 program that does not count the upper half still numbers its threads
     * wave index * 64 + lane. */
    c->ms_wave64 = (prog->stage == XS_STAGE_MS && !prog->wave32);

    /* Check whether a Wave64 CS uses cross-lane or 64-bit wave semantics that require folding. */
    for (i = 0; i < num_insts; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];

        if (c->cs_mask_mode && in->enc == GFX10_ENC_VOP3 && in->op == 0x344u)
            c->track_exec_constants = true;
        if (c->cs_mask_mode && prog->lds_bytes && in->enc == GFX10_ENC_DS && (in->op == 0x4du
                || ((in->op == 0x0eu || in->op == 0x37u) && !(in->offset0 & 1) && in->offset0 + 1u == in->offset1)))
            c->track_lds_alignment = true;
        if (in->dst == GFX10_OP_EXEC_LO || in->dst == GFX10_OP_EXEC_HI
                || in->sdst == GFX10_OP_EXEC_LO || in->sdst == GFX10_OP_EXEC_HI
                || (in->enc == GFX10_ENC_SOP1 && in->op >= 0x1cu && in->op <= 0x47u)
                || (in->enc == GFX10_ENC_VOPC && (in->op & 0x10u) != 0)
                || (in->enc == GFX10_ENC_VOP3 && in->op < 0x100u && (in->op & 0x10u) != 0))
            c->ever_modifies_exec = true;
        if (prog->stage == XS_STAGE_CS && !prog->wave32)
        {
            if ((!c->opt_w64_smart && c->is_multi_block)
                    || prog->lds_bytes > 0 /* 8x8 Wave64 relies on lockstep wave-sync LDS without s_barrier */
                    || (prog->cs_rsrc2 & (1u << 10)) /* TG_SIZE_EN: wave-id / num_waves assumes 64 lanes/wave */
                    || (in->enc == GFX10_ENC_SOPP && (in->op == 0x0au || (c->opt_w64_smart && in->op >= 0x06u && in->op <= 0x09u))) /* s_barrier / vcc/exec branches */
                    || in->dpp_mode != 0
                    || (in->enc == GFX10_ENC_VOPC && (in->op & 0x10u)) /* v_cmpx */
                    || (in->enc == GFX10_ENC_VOP1 && in->op == 0x02u) /* v_readfirstlane_b32 */
                    || (in->enc == GFX10_ENC_VOP3 && (in->op == 0x182u || in->op == 0x360u || in->op == 0x361u
                            || in->op == 0x365u || in->op == 0x366u || in->op == 0x377u || in->op == 0x378u
                            || (in->op < 0x100u && (in->op & 0x10u))))
                    || in->enc == GFX10_ENC_DS /* LDS / ds_bpermute / ds_swizzle */
                    || (in->enc == GFX10_ENC_SOP1 && (in->op == 0x04u || in->op == 0x06u || in->op == 0x08u
                            || in->op == 0x0au || in->op == 0x0cu || in->op == 0x0eu || in->op == 0x10u
                            || in->op == 0x12u || in->op == 0x14u || in->op == 0x16u
                            || in->op == 0x1cu || in->op == 0x1eu
                            || (in->op >= 0x24u && in->op <= 0x2bu)
                            || (in->op >= 0x37u && in->op <= 0x3au)))
                    || (in->enc == GFX10_ENC_SOP2 && (in->op == 0x0bu || (in->op >= 0x0fu && in->op <= 0x1du && (in->op & 1u))
                            || in->op == 0x1fu || in->op == 0x21u || in->op == 0x23u || in->op == 0x25u))
                    || (in->enc == GFX10_ENC_SOPC && (in->op == 0x0eu || in->op == 0x0fu || in->op == 0x12u || in->op == 0x13u)))
                c->w64_folded = true;
        }
    }

    if (prog->water_light_variant && (a8_rt_mask & XS_SHADER_WATER_WAVE_EXACT))
    {
        if (verify_water_light_trees(c, insts, num_insts))
            c->water_light_variant = prog->water_light_variant;
        else
            WARN("Using the existing water-light translation for shader %08x (unverified instruction pattern or MODE write).\n",
                    c->diag_tag);
    }

    /* Find descriptor fields read as scalar values, such as V# NUM_RECORDS and T# dimensions. */
    for (i = 0; i < num_insts; ++i)
    {
        const struct xs_gfx10_inst *in = &insts[i];
        UINT32 nd, dk, last_word;
        bool is_buffer = in->op == 0x02u;

        if (in->enc != GFX10_ENC_SMEM || in->op < 0x02u || in->op > 0x04u)
            continue;
        if (is_buffer ? c->v_records_count == ARRAY_SIZE(c->v_records) : c->t_synth_count == ARRAY_SIZE(c->t_synth))
            continue;
        last_word = is_buffer ? 3u : 7u;
        nd = (in->op == 0x04u) ? 2u : 1u;
        for (dk = 0; dk < nd; ++dk)
        {
            UINT32 dst = in->dst + dk * 8u;
            UINT8 alive_mask = is_buffer ? 0x04u : 0xfeu, read_mask = 0u;
            int mimg_dim = -1;
            bool mimg_uav = false;
            UINT32 j;
            if (dst + last_word >= MAX_SGPRS) continue;
            for (j = i + 1u; j < num_insts; ++j)
            {
                const struct xs_gfx10_inst *inj = &insts[j];
                if (inj->enc == GFX10_ENC_MIMG && inj->sbase == dst)
                {
                    if (mimg_dim < 0) mimg_dim = (int)(inj->dim & 7u);
                    if ((inj->op >= 0x08u && inj->op <= 0x0bu) || (inj->op >= 0x0fu && inj->op <= 0x1au))
                        mimg_uav = true;
                }
                if (inj->enc == GFX10_ENC_SOP1 || inj->enc == GFX10_ENC_SOP2 || inj->enc == GFX10_ENC_SOPC
                        || inj->enc == GFX10_ENC_SOPK || inj->enc == GFX10_ENC_VOP1
                        || inj->enc == GFX10_ENC_VOP2 || inj->enc == GFX10_ENC_VOP3P
                        || (inj->enc == GFX10_ENC_VOP3 && inj->op != 0x361u))
                {
                    UINT16 rops[4];
                    UINT32 nr = 0, rk;
                    if (inj->enc == GFX10_ENC_SOPK)
                    {
                        if (inj->op >= 0x02u && inj->op <= 0x10u) rops[nr++] = inj->dst;
                    }
                    else
                    {
                        rops[nr++] = inj->src0;
                        if (inj->enc != GFX10_ENC_SOP1 && inj->enc != GFX10_ENC_VOP1)
                            rops[nr++] = inj->src1;
                        if (inj->enc == GFX10_ENC_VOP3 || inj->enc == GFX10_ENC_VOP3P)
                            rops[nr++] = inj->src2;
                    }
                    for (rk = 0; rk < nr; ++rk)
                    {
                        if (rops[rk] > dst && rops[rk] <= dst + last_word)
                        {
                            UINT8 bit = (UINT8)(1u << (rops[rk] - dst));
                            if (alive_mask & bit) read_mask |= bit;
                        }
                    }
                }
                if (inj->enc == GFX10_ENC_SMEM)
                {
                    UINT32 nw = (inj->op <= 0x04u) ? (1u << inj->op)
                              : (inj->op >= 0x08u && inj->op <= 0x0cu) ? (1u << (inj->op - 0x08u)) : 0u;
                    UINT32 k;
                    if (nw > 0 && inj->dst <= dst && dst < inj->dst + nw) break;
                    for (k = 0; k < nw; ++k)
                        if (inj->dst + k > dst && inj->dst + k <= dst + 7u)
                            alive_mask &= (UINT8)~(1u << (inj->dst + k - dst));
                }
                else if (inj->enc == GFX10_ENC_SOP1)
                {
                    if (inj->dst == dst) break;
                    if (inj->dst > dst && inj->dst <= dst + 7u)
                        alive_mask &= (UINT8)~(1u << (inj->dst - dst));
                }
                else if (inj->enc == GFX10_ENC_SOP2)
                {
                    if (inj->dst == dst) break;
                    if (inj->dst > dst && inj->dst <= dst + 7u)
                        alive_mask &= (UINT8)~(1u << (inj->dst - dst));
                }
                else if (inj->enc == GFX10_ENC_SOPK
                        && (inj->op == 0x00u || inj->op == 0x02u || inj->op == 0x0fu || inj->op == 0x10u || inj->op == 0x12u))
                {
                    if (inj->dst == dst) break;
                    if (inj->dst > dst && inj->dst <= dst + 7u)
                        alive_mask &= (UINT8)~(1u << (inj->dst - dst));
                }
                else if (inj->enc == GFX10_ENC_VOPC || (inj->enc == GFX10_ENC_VOP3 && inj->op < 0x100u))
                {
                    if (inj->dst > dst && inj->dst <= dst + 7u)
                        alive_mask &= (UINT8)~(1u << (inj->dst - dst));
                    if (!prog->wave32 && inj->dst + 1u > dst && inj->dst + 1u <= dst + 7u)
                        alive_mask &= (UINT8)~(1u << (inj->dst + 1u - dst));
                }
                else if (inj->enc == GFX10_ENC_VOP1 && inj->op == 0x02u)
                {
                    UINT32 rd = (inj->dst >= GFX10_OP_VGPR0) ? (inj->dst - GFX10_OP_VGPR0) : inj->dst;
                    if (rd > dst && rd <= dst + 7u)
                        alive_mask &= (UINT8)~(1u << (rd - dst));
                }
                if (is_buffer && !alive_mask) break;
            }
            if (is_buffer)
            {
                if ((read_mask & 0x04u) && mimg_dim < 0)
                    c->v_records[c->v_records_count++] = in->pc_dword;
            }
            else if ((read_mask & 0x1eu) && c->t_synth_count < ARRAY_SIZE(c->t_synth))
            {
                UINT32 ti = c->t_synth_count++;
                c->t_synth[ti].pc_dword = in->pc_dword;
                c->t_synth[ti].dk = (UINT8)dk;
                c->t_synth[ti].dim = (mimg_dim >= 0) ? (UINT8)mimg_dim : ((read_mask & 0x10u) ? 2u : 1u);
                c->t_synth[ti].is_uav = mimg_uav;
            }
        }
    }

    if (prog->stage == XS_STAGE_CS)
    {
        UINT32 tx = prog->cs_threads[0] ? prog->cs_threads[0] : 64u;
        UINT32 ty = prog->cs_threads[1] ? prog->cs_threads[1] : 1u;
        UINT32 tz = prog->cs_threads[2] ? prog->cs_threads[2] : 1u;
        c->cs_host_threads = c->w64_folded ? (((tx * ty * tz + 63u) / 64u) * 32u) : (tx * ty * tz);
    }
    if (prog->irradiance_variant && (a8_rt_mask & XS_SHADER_IRRADIANCE_EXACT)
            && !select_irradiance_branches(c, insts, num_insts))
        WARN("Using the existing irradiance translation for shader %08x (unverified forward branch layout).\n",
                c->diag_tag);

    c->sec_body.is_main_body = 1;
    init_core_types(c);
    if (batch) init_draw_record(c);
    if (compute_batch_dwords) init_compute_dispatch_record(c);
    seed_stage_and_abi(c);
    if (probe && !c->var_primitive_probe) goto done;

    if (!c->is_multi_block)
    {
        struct xs_analysis ana;
        UINT32 bb_pc0 = 0, bb_first0 = 0, bb_end0 = num_insts;
        bool use_ana = xs_spv_feature_on("XS_SPV_ANA") && !c->diag_on;
        bool allow_u = !batch && !compute_batch_dwords;
        memset(&ana, 0, sizeof(ana));
        if (use_ana && xs_analyze_program(prog, insts, num_insts, &bb_pc0, &bb_first0, &bb_end0, 1u,
                c->cs_mask_mode, c->exec_init_partial, c->ever_modifies_exec, allow_u, &ana))
        {
            c->ana = &ana;
            c->uav_noncoherent = xs_spv_feature_opt_in("XS_UAV_NONCOHERENT") && !ana.uav_needs_coherent;
        }
        c->cur_bb_idx = 0;
        /* Fast straight-line path (single basic block -> zero loop/switch overhead!) */
        bb_cache_reset(c);
        if (!c->exec_init_partial)
        {
            c->bb_exec_b[0] = c->c_true;
            c->bb_exec_b[1] = c->c_true;
        }
        for (i = 0; i < num_insts; )
        {
            c->cur_inst_flags = c->ana ? c->ana->inst_flags[i] : 0x0fu;
            i += emit_inst(c, &insts[i], num_insts - i);
        }
        c->cur_inst_flags = 0x0fu;
        flush_fp_masks(c);
        c->bb_cache_active = false;
        c->ana = NULL;
        xs_analysis_free(&ana);
        emit_ps_quad_mask(c);
        spv_op(&c->sec_body, SpvOpReturn, 1);
    }
    else
    {
        /* Structured zero-OpSwitch nested loop-tree CFG (fast NVIDIA mem2reg/PTX compile!) */
        UINT32 *bb_first = HeapAlloc(GetProcessHeap(), 0, num_bbs * sizeof(*bb_first));
        UINT32 *bb_end   = HeapAlloc(GetProcessHeap(), 0, num_bbs * sizeof(*bb_end));
        UINT32 *be_src   = HeapAlloc(GetProcessHeap(), 0, num_bbs * sizeof(*be_src));
        UINT32 *be_dst   = HeapAlloc(GetProcessHeap(), 0, num_bbs * sizeof(*be_dst));
        UINT32 num_bes = 0, b, idx = 0;
        struct spv_cfg_ctx cfg;

        if (!bb_first || !bb_end || !be_src || !be_dst)
        {
            HeapFree(GetProcessHeap(), 0, bb_first);
            HeapFree(GetProcessHeap(), 0, bb_end);
            HeapFree(GetProcessHeap(), 0, be_src);
            HeapFree(GetProcessHeap(), 0, be_dst);
            HeapFree(GetProcessHeap(), 0, c->table_slots);
    HeapFree(GetProcessHeap(), 0, c->table_slot_code);
    HeapFree(GetProcessHeap(), 0, bb_lbls);
            HeapFree(GetProcessHeap(), 0, bb_pcs);
            HeapFree(GetProcessHeap(), 0, insts);
            spv_buf_free(&c->sec_caps); spv_buf_free(&c->sec_entry);
            spv_buf_free(&c->sec_decor); spv_buf_free(&c->sec_types); spv_buf_free(&c->sec_locals);
            spv_buf_free(&c->sec_body);
            HeapFree(GetProcessHeap(), 0, c);
            return false;
        }

        for (b = 0; b < num_bbs; ++b)
        {
            UINT32 start_pc = bb_pcs[b];
            UINT32 end_pc = (b + 1 < num_bbs) ? bb_pcs[b + 1] : prog->code_dwords;
            while (idx < num_insts && insts[idx].pc_dword < start_pc) idx++;
            bb_first[b] = idx;
            while (idx < num_insts && insts[idx].pc_dword < end_pc)
            {
                const struct xs_gfx10_inst *in = &insts[idx];
                if (in->enc == GFX10_ENC_SOPP && (in->op == 0x02u || (in->op >= 0x04u && in->op <= 0x09u)))
                {
                    INT32 tgt_pc = branch_target(in);
                    int tb = (tgt_pc >= 0) ? find_block_by_pc(bb_pcs, num_bbs, (UINT32)tgt_pc) : -1;
                    if (tb >= 0 && (UINT32)tb <= b && num_bes < num_bbs)
                    {
                        be_src[num_bes] = b;
                        be_dst[num_bes] = (UINT32)tb;
                        num_bes++;
                    }
                }
                idx++;
            }
            bb_end[b] = idx;
        }

        {
            /* XS_DUMP_BBS=<hex tag>: print the basic-block table (index -> GXDK byte offset) */
            const char *e = getenv("XS_DUMP_BBS");
            if (e && (UINT32)strtoul(e, NULL, 16) == xs_cur_shader_tag)
            {
                UINT32 b;
                for (b = 0; b < num_bbs; ++b)
                    ERR("BB %u start=%u end_inst=%u last_off=%u\n", b, bb_pcs[b] * 4u, bb_end[b],
                            bb_end[b] ? insts[bb_end[b] - 1].pc_dword * 4u : 0u);
            }
        }
        c->pc_var = alloc_fn_var(c, c->t_ptr_fn_u32, const_u32(c, 0));
        cfg.insts = insts;
        cfg.num_insts = num_insts;
        cfg.bb_pcs = bb_pcs;
        cfg.num_bbs = num_bbs;
        cfg.bb_first_inst = bb_first;
        cfg.bb_end_inst = bb_end;
        cfg.be_src = be_src;
        cfg.be_dst = be_dst;
        cfg.num_bes = num_bes;
        cfg.bb_in_prov = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)num_bbs * MAX_SGPRS * sizeof(struct sgpr_prov));
        cfg.bb_in_vcode = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)num_bbs * 4u * sizeof(UINT64));
        cfg.bb_reached = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)num_bbs * sizeof(bool));
        if (c->opt_cfg_forward)
        {
            cfg.forward = !c->diag_on ? cfg_find_forward_regions(c, &cfg, true) : NULL;
        }
        else
        {
            bool compute_forward = (prog->stage == XS_STAGE_CS);
            for (b = 0; compute_forward && b < num_insts; ++b)
                if (insts[b].enc == GFX10_ENC_SOPP && insts[b].op == 0x0au) compute_forward = false;
            cfg.forward = (compute_forward || prog->stage == XS_STAGE_PS || (!num_bes && prog->stage == XS_STAGE_MS && !c->lds_var))
                    ? cfg_find_forward_regions(c, &cfg, compute_forward && !c->w64_folded && !c->diag_on) : NULL;
        }
        if (cfg.bb_in_prov && cfg.bb_reached)
            compute_cfg_provenance(c, &cfg);

        {
            struct xs_analysis ana;
            bool use_ana = xs_spv_feature_on("XS_SPV_ANA") && !c->diag_on;
            bool allow_u = !batch && !compute_batch_dwords;
            memset(&ana, 0, sizeof(ana));
            if (use_ana && xs_analyze_program(prog, insts, num_insts, bb_pcs, bb_first, bb_end, num_bbs,
                    c->cs_mask_mode, c->exec_init_partial, c->ever_modifies_exec, allow_u, &ana))
            {
                c->ana = &ana;
                c->uav_noncoherent = xs_spv_feature_opt_in("XS_UAV_NONCOHERENT") && !ana.uav_needs_coherent;
            }
            c->cur_inst_flags = 0x0fu;
            emit_cfg_region(c, &cfg, 0, num_bbs, false, 0);
            c->cur_inst_flags = 0x0fu;
            c->ana = NULL;
            xs_analysis_free(&ana);
        }
        /* A pixel lane that reaches the end without having executed the 'done' export its program has produced no
         * pixel: discard it, instead of returning with colour outputs that were never written (and with depth).
         * On the console such a lane has EXEC clear by then; here it is one that left the pc machine early. Programs
         * in which no 'done' export was emitted have no flag and return as before. */
        if (c->ps_done_var)
            emit_ps_kill_unless(c, emit_load(c, c->t_bool, c->ps_done_var));
        emit_ps_quad_mask(c);
        spv_op(&c->sec_body, SpvOpReturn, 1);

        HeapFree(GetProcessHeap(), 0, cfg.bb_in_prov);
        HeapFree(GetProcessHeap(), 0, cfg.bb_in_vcode);
        HeapFree(GetProcessHeap(), 0, cfg.bb_reached);
        HeapFree(GetProcessHeap(), 0, cfg.forward);
        HeapFree(GetProcessHeap(), 0, bb_first);
        HeapFree(GetProcessHeap(), 0, bb_end);
        HeapFree(GetProcessHeap(), 0, be_src);
        HeapFree(GetProcessHeap(), 0, be_dst);
    }

    if (!hoist_shared_table_slots(c) || c->draw_record_invalid) goto done;
    if (c->draw_index_var)
    {
        /* Verify linkage against the emitted locations, including remapped
         * pixel inputs and packed mesh outputs. */
        for (i = 0; i < c->sec_decor.count; i += c->sec_decor.data[i] >> 16)
            if (c->sec_decor.data[i] == ((4u << 16) | SpvOpDecorate)
                    && c->sec_decor.data[i + 2] == SpvDecorationLocation
                    && c->sec_decor.data[i + 3] == batch->index_location)
                goto done;
        add_decor1(c, c->draw_index_var, SpvDecorationLocation, batch->index_location);
    }

    /* Emit ALL Capabilities first, THEN ALL Extensions (strict SPIR-V section order!) */
    add_cap(c, SpvCapabilityShader);
    if (c->used_image_buffer)
    {
        add_cap(c, SpvCapabilitySampledBuffer);
        add_cap(c, SpvCapabilityImageBuffer);
    }
    if (c->used_sampled_1d)
        add_cap(c, SpvCapabilitySampled1D);
    if (c->used_image_1d)
        add_cap(c, SpvCapabilityImage1D);
    if (c->used_image_query)
        add_cap(c, SpvCapabilityImageQuery);
    if (c->used_storage_ms)
        add_cap(c, SpvCapabilityStorageImageMultisample);
    if (c->used_storage_img_read_nofmt)
        add_cap(c, SpvCapabilityStorageImageReadWithoutFormat);
    if (c->used_storage_img_write_nofmt)
        add_cap(c, SpvCapabilityStorageImageWriteWithoutFormat);
    if (c->used_float64)
        add_cap(c, SpvCapabilityFloat64);
    if (c->t_v2f16)
    {
        add_cap(c, SpvCapabilityFloat16);
        add_cap(c, SpvCapabilityDenormPreserve);
        add_cap(c, SpvCapabilityRoundingModeRTE);
    }
    if (c->used_fma_khr)
        add_cap(c, SpvCapabilityFMAKHR);
    if (c->var_clip_distance)
        add_cap(c, SpvCapabilityClipDistance);
    if (c->var_cull_distance)
        add_cap(c, SpvCapabilityCullDistance);
    add_cap(c, SpvCapabilitySignedZeroInfNanPreserve);
    if (c->used_subgroup_ops)
    {
        add_cap(c, SpvCapabilityGroupNonUniform);
        add_cap(c, SpvCapabilityGroupNonUniformVote);
        add_cap(c, SpvCapabilityGroupNonUniformBallot);
        add_cap(c, SpvCapabilityGroupNonUniformShuffle);
    }
    if (c->used_quad_ops)
        add_cap(c, SpvCapabilityGroupNonUniformQuad);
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
    if (prog->stage == XS_STAGE_MS || batch)
        add_cap(c, SpvCapabilityMeshShadingEXT);
    if (batch && prog->stage == XS_STAGE_MS)
        add_cap(c, SpvCapabilityDrawParameters);
    if (c->var_barycentric)
        add_cap(c, SpvCapabilityFragmentBarycentricKHR);
    if (prog->stage == XS_STAGE_PS && c->var_primitive_probe)
        add_cap(c, SpvCapabilityGeometry);
    if (c->t_physical_words)
        add_cap(c, SpvCapabilityPhysicalStorageBufferAddresses);

    if (c->t_u64)
    {
        add_cap(c, SpvCapabilityInt64);
        add_cap(c, SpvCapabilityInt64Atomics);
    }
    if (c->t_img_2d_uav_u64)
    {
        add_cap(c, SpvCapabilityInt64);
        add_cap(c, SpvCapabilityInt64Atomics);
        add_cap(c, SpvCapabilityInt64ImageEXT);
        add_ext(c, "SPV_EXT_shader_image_int64");
    }
    add_ext(c, "SPV_KHR_float_controls");
    if (c->used_fma_khr)
        add_ext(c, "SPV_KHR_fma");
    if (c->var_barycentric)
        add_ext(c, "SPV_KHR_fragment_shader_barycentric");
    if (c->used_descriptor_indexing)
        add_ext(c, "SPV_EXT_descriptor_indexing");
    if (prog->stage == XS_STAGE_MS || batch)
        add_ext(c, "SPV_EXT_mesh_shader");
    if (c->t_physical_words)
        add_ext(c, "SPV_KHR_physical_storage_buffer");
    if (prog->stage == XS_STAGE_MS)
    {
        /* SPIR-V 1.4 requires all statically referenced global variables in OpEntryPoint */
        add_iface(c, c->var_pc);
        add_iface(c, c->lds_var);
        add_iface(c, c->w64_vote_var);
        add_iface(c, c->wg_loop_flag_var);
        add_iface(c, c->code_data_var);
        add_iface(c, c->var_heap_cbv);
        add_iface(c, c->var_heap_buf_srv);
        add_iface(c, c->var_heap_buf_srv_f32);
        add_iface(c, c->var_heap_buf_srv_i32);
        add_iface(c, c->var_heap_buf_uav);
        add_iface(c, c->var_heap_buf_uav_f32);
        add_iface(c, c->var_heap_buf_uav_u32);
        add_iface(c, c->var_heap_buf_uav_i32);
        add_iface(c, c->var_heap_tex2d_srv);
        add_iface(c, c->var_heap_tex2d_uav);
        add_iface(c, c->var_heap_tex2d_uav_u64);
        for (i = 0; i < 8; ++i)
        {
            if (c->var_heap_tex_dim_srv[i]) add_iface(c, c->var_heap_tex_dim_srv[i]);
            if (c->var_heap_tex_dim_srv_u32[i]) add_iface(c, c->var_heap_tex_dim_srv_u32[i]);
            if (c->var_heap_tex_dim_srv_i32[i]) add_iface(c, c->var_heap_tex_dim_srv_i32[i]);
            if (c->var_heap_tex_dim_uav[i]) add_iface(c, c->var_heap_tex_dim_uav[i]);
            if (c->var_heap_tex_dim_uav_u32[i]) add_iface(c, c->var_heap_tex_dim_uav_u32[i]);
            if (c->var_heap_tex_dim_uav_u32_unk[i]) add_iface(c, c->var_heap_tex_dim_uav_u32_unk[i]);
            if (c->var_heap_tex_dim_uav_i32_unk[i]) add_iface(c, c->var_heap_tex_dim_uav_i32_unk[i]);
        }
        add_iface(c, c->var_heap_sampler);
        for (i = 0; i < 16; ++i)
            if (c->root_vars[i].used) add_iface(c, c->root_vars[i].var_id);
        for (i = 0; i < 64; ++i)
            if (c->var_static_samplers[i]) add_iface(c, c->var_static_samplers[i]);
    }
    else if (batch)
    {
        /* PerPrimitiveEXT also moves this fragment shader to SPIR-V 1.4.
         * Include its globals as well as the ordinary input and output IDs. */
        for (i = 0; i < c->sec_types.count; i += c->sec_types.data[i] >> 16)
            if ((c->sec_types.data[i] & 0xffffu) == SpvOpVariable)
                add_iface(c, c->sec_types.data[i + 2]);
    }

    /* Emit ExtInstImport, MemoryModel, EntryPoint, ExecutionModes */
    spv_op_str(&c->sec_entry, SpvOpExtInstImport, 1, &c->glsl_ext_id, "GLSL.std.450");
    spv_op(&c->sec_entry, SpvOpMemoryModel, 3);
    spv_put(&c->sec_entry, c->t_physical_words ? SpvAddressingModelPhysicalStorageBuffer64 : SpvAddressingModelLogical);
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

        spv_op(&c->sec_entry, SpvOpExecutionMode, 4);
        spv_put(&c->sec_entry, c->main_fn_id);
        spv_put(&c->sec_entry, SpvExecutionModeSignedZeroInfNanPreserve);
        spv_put(&c->sec_entry, 32u);
        if (c->used_float64)
        {
            spv_op(&c->sec_entry, SpvOpExecutionMode, 4);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeSignedZeroInfNanPreserve);
            spv_put(&c->sec_entry, 64u);
        }
        if (c->t_v2f16)
        {
            static const SpvExecutionMode modes[] =
            {
                SpvExecutionModeSignedZeroInfNanPreserve, SpvExecutionModeDenormPreserve, SpvExecutionModeRoundingModeRTE
            };

            for (i = 0; i < ARRAY_SIZE(modes); ++i)
            {
                spv_op(&c->sec_entry, SpvOpExecutionMode, 4);
                spv_put(&c->sec_entry, c->main_fn_id);
                spv_put(&c->sec_entry, modes[i]);
                spv_put(&c->sec_entry, 16u);
            }
        }

        if (prog->stage == XS_STAGE_PS)
        {
            spv_op(&c->sec_entry, SpvOpExecutionMode, 3);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeOriginUpperLeft);
            if (c->var_frag_depth)
            {
                spv_op(&c->sec_entry, SpvOpExecutionMode, 3);
                spv_put(&c->sec_entry, c->main_fn_id);
                spv_put(&c->sec_entry, SpvExecutionModeDepthReplacing);
            }
            /* DB_SHADER_CONTROL requests early depth and stencil in bit 12.
             * Depth, stencil reference and coverage exports require late tests. */
            else if (!(a8_rt_mask & XS_SHADER_QUAD_MASK_FLAGS)
                    && (prog->db_shader_control & (1u << 12)) && !(prog->db_shader_control & 0x107u))
            {
                spv_op(&c->sec_entry, SpvOpExecutionMode, 3);
                spv_put(&c->sec_entry, c->main_fn_id);
                spv_put(&c->sec_entry, SpvExecutionModeEarlyFragmentTests);
            }
        }
        else if (prog->stage == XS_STAGE_CS)
        {
            UINT32 tx = prog->cs_threads[0] ? prog->cs_threads[0] : 64u;
            UINT32 ty = prog->cs_threads[1] ? prog->cs_threads[1] : 1u;
            UINT32 tz = prog->cs_threads[2] ? prog->cs_threads[2] : 1u;
            spv_op(&c->sec_entry, SpvOpExecutionMode, 6);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeLocalSize);
            c->local_size = tx * ty * tz;
            if (c->w64_folded)
            {
                UINT32 host_threads = ((tx * ty * tz + 63u) / 64u) * 32u;
                c->local_size = host_threads;
                spv_put(&c->sec_entry, host_threads);
                spv_put(&c->sec_entry, 1u);
                spv_put(&c->sec_entry, 1u);
            }
            else
            {
                spv_put(&c->sec_entry, tx);
                spv_put(&c->sec_entry, ty);
                spv_put(&c->sec_entry, tz);
            }
        }
        else if (prog->stage == XS_STAGE_MS)
        {
            spv_op(&c->sec_entry, SpvOpExecutionMode, 6);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeLocalSize);
            spv_put(&c->sec_entry, c->ms_group_lanes ? c->ms_group_lanes : 32u);
            spv_put(&c->sec_entry, 1u);
            spv_put(&c->sec_entry, 1u);
            c->local_size = c->ms_group_lanes ? c->ms_group_lanes : 32u;
            spv_op(&c->sec_entry, SpvOpExecutionMode, 4);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeOutputVertices);
            spv_put(&c->sec_entry, c->ms_max_verts ? c->ms_max_verts : 64u);
            spv_op(&c->sec_entry, SpvOpExecutionMode, 4);
            spv_put(&c->sec_entry, c->main_fn_id);
            spv_put(&c->sec_entry, SpvExecutionModeOutputPrimitivesEXT);
            spv_put(&c->sec_entry, c->ms_max_prims ? c->ms_max_prims : 64u);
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
    spv_ver = (prog->stage == XS_STAGE_MS || batch) ? 0x00010400u : 0x00010300u;
    total_words = 5u + c->sec_caps.count + c->sec_entry.count + c->sec_decor.count
            + c->sec_types.count + c->sec_funcs.count + fn_hdr.count + c->sec_locals.count
            + c->sec_draw_record.count + c->sec_table_bases.count + c->sec_body.count + 1u;

    words = HeapAlloc(GetProcessHeap(), 0, total_words * sizeof(UINT32));
    if (words)
    {
        words[pos++] = 0x07230203u;
        words[pos++] = spv_ver;
        words[pos++] = c->host_only_table_bases ? 0x58534331u : WINE_D3D12_SCARLETT_SPIRV_GENERATOR;
        words[pos++] = c->next_id;
        words[pos++] = 0u;

        if (c->sec_caps.count)   { memcpy(words + pos, c->sec_caps.data,   c->sec_caps.count * 4);   pos += c->sec_caps.count; }
        if (c->sec_entry.count)  { memcpy(words + pos, c->sec_entry.data,  c->sec_entry.count * 4);  pos += c->sec_entry.count; }
        if (c->sec_decor.count)  { memcpy(words + pos, c->sec_decor.data,  c->sec_decor.count * 4);  pos += c->sec_decor.count; }
        if (c->sec_types.count)  { memcpy(words + pos, c->sec_types.data,  c->sec_types.count * 4);  pos += c->sec_types.count; }
        if (c->sec_funcs.count)  { memcpy(words + pos, c->sec_funcs.data,  c->sec_funcs.count * 4);  pos += c->sec_funcs.count; }
        if (fn_hdr.count)        { memcpy(words + pos, fn_hdr.data,        fn_hdr.count * 4);        pos += fn_hdr.count; }
        if (c->sec_locals.count) { memcpy(words + pos, c->sec_locals.data, c->sec_locals.count * 4); pos += c->sec_locals.count; }
        if (c->sec_draw_record.count)
        {
            memcpy(words + pos, c->sec_draw_record.data, c->sec_draw_record.count * 4);
            pos += c->sec_draw_record.count;
        }
        if (c->sec_table_bases.count)
        {
            memcpy(words + pos, c->sec_table_bases.data, c->sec_table_bases.count * 4);
            pos += c->sec_table_bases.count;
        }
        if (c->sec_body.count)   { memcpy(words + pos, c->sec_body.data,   c->sec_body.count * 4);   pos += c->sec_body.count; }
        words[pos++] = (1u << 16) | SpvOpFunctionEnd;

        if (!xs_spirv_optimize(&words, &pos))
            WARN("xs_spirv_optimize failed on stage=%u (%u words); using unoptimized module\n", prog->stage, pos);

        out->words = words;
        out->word_count = pos;
        memcpy(out->gaps, c->gaps, c->gap_count * sizeof(c->gaps[0]));
        out->gap_count = c->gap_count;
        out->unhandled_total = 0;
        for (i = 0; i < c->gap_count; ++i)
            if (c->gaps[i].kind == XS_GAP_UNHANDLED) out->unhandled_total += c->gaps[i].count;
        out->num_insts = num_insts;
        out->num_loops = c->num_loops;
        out->local_size = c->local_size;
        memcpy(out->table_acc, c->table_acc, sizeof(out->table_acc));
        out->table_acc_count = c->table_acc_count;
        out->mesh_out_bytes = (prog->stage == XS_STAGE_MS)
                ? (c->mesh_vert_locs + 1u) * 16u * c->ms_max_verts + c->mesh_prim_locs * 16u * c->ms_max_prims : 0u;
        if (out->unhandled_total)
            WARN("Shader stage=%u (%u insts) has %u UNHANDLED instruction(s) in %u gap kind(s)\n",
                    prog->stage, num_insts, out->unhandled_total, c->gap_count);
        TRACE("Compiled Scarlett FSSM stage=%u (%u ISA insts, %u BBs) -> SPIR-V (%u bytes)\n",
                prog->stage, num_insts, num_bbs, pos * 4u);
    }

done:
    spv_buf_free(&fn_hdr);
    spv_buf_free(&c->sec_caps);
    spv_buf_free(&c->sec_entry);
    spv_buf_free(&c->sec_decor);
    spv_buf_free(&c->sec_types);
    spv_buf_free(&c->sec_funcs);
    spv_buf_free(&c->sec_locals);
    spv_buf_free(&c->sec_draw_record);
    spv_buf_free(&c->sec_table_bases);
    spv_buf_free(&c->sec_body);
    HeapFree(GetProcessHeap(), 0, c->table_slots);
    HeapFree(GetProcessHeap(), 0, c->table_slot_code);
    HeapFree(GetProcessHeap(), 0, bb_lbls);
    HeapFree(GetProcessHeap(), 0, bb_pcs);
    HeapFree(GetProcessHeap(), 0, insts);
    HeapFree(GetProcessHeap(), 0, c);
    return out->words != NULL;
}

bool xs_spirv_compile_mesh_batch(const struct xs_fssm_program *prog, const struct xs_root_sig *rs,
        UINT32 a8_rt_mask, const struct xs_mesh_batch_shader *batch, struct xs_spirv_result *out)
{
    return batch && xs_spirv_compile_fssm_internal(prog, rs, a8_rt_mask, NULL, batch, 0, out);
}

bool xs_spirv_compile_compute_batch(const struct xs_fssm_program *prog, const struct xs_root_sig *rs,
        UINT32 a8_rt_mask, struct xs_spirv_result *out)
{
    if (!prog || prog->stage != XS_STAGE_CS || prog->is_pc_dxbc || prog->is_raw_spirv || !rs
            || rs->has_root_descs || !rs->compute_batch_dwords || rs->compute_batch_dwords > 63)
        return false;
    return xs_spirv_compile_fssm_internal(prog, rs, a8_rt_mask, NULL, NULL, rs->compute_batch_dwords, out);
}

bool xs_spirv_compile_fssm_probe(const struct xs_fssm_program *prog, const struct xs_root_sig *rs,
        UINT32 a8_rt_mask, const struct xs_primitive_probe *probe, struct xs_spirv_result *out)
{
    return xs_spirv_compile_fssm_internal(prog, rs, a8_rt_mask, probe, NULL, 0, out);
}

bool xs_spirv_compile_fssm(const struct xs_fssm_program *prog, const struct xs_root_sig *rs,
        UINT32 a8_rt_mask, struct xs_spirv_result *out)
{
    return xs_spirv_compile_fssm_probe(prog, rs, a8_rt_mask, NULL, out);
}

/* ============================================================================
 * Pure-C SPIR-V 1.3 Geometry Shader Synthesizer for Xbox RECTLIST (topo 17 / type 19)
 * ============================================================================
 * Takes 3 VS clip-space vertices (as a triangle), detects whichever vertex is the
 * right-angle corner sharing X with one neighbor and Y with the other (supporting
 * both (TL,BL,BR) and (TL,BL,TR) orderings used by Scarlett titles), extrapolates
 * v3 = a + b - corner for Position and all non-flat outputs (keeping v0 verbatim
 * for flat outputs), and emits 2 triangles always starting with provoking vertex v0.
 */

struct gs_builder
{
    struct spv_buf sec_caps, sec_entry, sec_decor, sec_types, sec_body;
    UINT32 next_id;
    UINT32 glsl_ext_id;
    UINT32 t_void, t_bool, t_u32, t_f32, t_v4f32, t_v4bool;
    UINT32 t_arr3_v4f32, t_ptr_in_arr3_v4f32, t_ptr_in_v4f32, t_ptr_out_v4f32;
    UINT32 t_fn_void, main_fn_id;
    UINT32 c_u0, c_u1, c_u2, c_u3, c_f0, c_feps;
    UINT32 ifaces[XS_MAX_SIG_ELEMS * 2 + 4];
    UINT32 iface_count;
};

static UINT32 gs_id(struct gs_builder *g) { return g->next_id++; }

static void gs_iface(struct gs_builder *g, UINT32 var_id)
{
    if (g->iface_count < ARRAY_SIZE(g->ifaces))
        g->ifaces[g->iface_count++] = var_id;
}

static UINT32 gs_op2(struct gs_builder *g, UINT32 op, UINT32 ty, UINT32 a, UINT32 b)
{
    UINT32 id = gs_id(g);
    spv_op(&g->sec_body, op, 5);
    spv_put(&g->sec_body, ty);
    spv_put(&g->sec_body, id);
    spv_put(&g->sec_body, a);
    spv_put(&g->sec_body, b);
    return id;
}

static UINT32 gs_op1(struct gs_builder *g, UINT32 op, UINT32 ty, UINT32 a)
{
    UINT32 id = gs_id(g);
    spv_op(&g->sec_body, op, 4);
    spv_put(&g->sec_body, ty);
    spv_put(&g->sec_body, id);
    spv_put(&g->sec_body, a);
    return id;
}

static UINT32 gs_fabs(struct gs_builder *g, UINT32 a)
{
    UINT32 id = gs_id(g);
    spv_op(&g->sec_body, SpvOpExtInst, 6);
    spv_put(&g->sec_body, g->t_f32);
    spv_put(&g->sec_body, id);
    spv_put(&g->sec_body, g->glsl_ext_id);
    spv_put(&g->sec_body, GLSLstd450FAbs);
    spv_put(&g->sec_body, a);
    return id;
}

static UINT32 gs_approx_eq(struct gs_builder *g, UINT32 a, UINT32 b, UINT32 eps)
{
    UINT32 diff = gs_op2(g, SpvOpFSub, g->t_f32, a, b);
    UINT32 adiff = gs_fabs(g, diff);
    return gs_op2(g, SpvOpFOrdLessThanEqual, g->t_bool, adiff, eps);
}

static UINT32 gs_extract(struct gs_builder *g, UINT32 vec, UINT32 comp)
{
    UINT32 id = gs_id(g);
    spv_op(&g->sec_body, SpvOpCompositeExtract, 5);
    spv_put(&g->sec_body, g->t_f32);
    spv_put(&g->sec_body, id);
    spv_put(&g->sec_body, vec);
    spv_put(&g->sec_body, comp);
    return id;
}

static UINT32 gs_splat_b4(struct gs_builder *g, UINT32 b)
{
    UINT32 id = gs_id(g);
    spv_op(&g->sec_body, SpvOpCompositeConstruct, 7);
    spv_put(&g->sec_body, g->t_v4bool);
    spv_put(&g->sec_body, id);
    spv_put(&g->sec_body, b);
    spv_put(&g->sec_body, b);
    spv_put(&g->sec_body, b);
    spv_put(&g->sec_body, b);
    return id;
}

static UINT32 gs_select_v4(struct gs_builder *g, UINT32 cond_v4, UINT32 tval, UINT32 fval)
{
    UINT32 id = gs_id(g);
    spv_op(&g->sec_body, SpvOpSelect, 6);
    spv_put(&g->sec_body, g->t_v4f32);
    spv_put(&g->sec_body, id);
    spv_put(&g->sec_body, cond_v4);
    spv_put(&g->sec_body, tval);
    spv_put(&g->sec_body, fval);
    return id;
}

static UINT32 gs_load_vtx(struct gs_builder *g, UINT32 arr_var, UINT32 idx_const)
{
    UINT32 ptr = gs_id(g);
    UINT32 val = gs_id(g);
    spv_op(&g->sec_body, SpvOpAccessChain, 5);
    spv_put(&g->sec_body, g->t_ptr_in_v4f32);
    spv_put(&g->sec_body, ptr);
    spv_put(&g->sec_body, arr_var);
    spv_put(&g->sec_body, idx_const);
    spv_op(&g->sec_body, SpvOpLoad, 4);
    spv_put(&g->sec_body, g->t_v4f32);
    spv_put(&g->sec_body, val);
    spv_put(&g->sec_body, ptr);
    return val;
}

static void gs_store_out(struct gs_builder *g, UINT32 out_var, UINT32 val)
{
    spv_op(&g->sec_body, SpvOpStore, 3);
    spv_put(&g->sec_body, out_var);
    spv_put(&g->sec_body, val);
}

static void gs_extrapolate_attr(struct gs_builder *g, const UINT32 in_v[3], bool is_flat,
        UINT32 c0_v4, UINT32 c1_v4, UINT32 c2_v4, UINT32 out_emit[6])
{
    UINT32 v0 = in_v[0], v1 = in_v[1], v2 = in_v[2];
    UINT32 v3 = v0, tmp6;

    if (!is_flat)
    {
        UINT32 f0 = gs_op2(g, SpvOpFSub, g->t_v4f32, gs_op2(g, SpvOpFAdd, g->t_v4f32, v1, v2), v0);
        UINT32 f1 = gs_op2(g, SpvOpFSub, g->t_v4f32, gs_op2(g, SpvOpFAdd, g->t_v4f32, v2, v0), v1);
        UINT32 f2 = gs_op2(g, SpvOpFSub, g->t_v4f32, gs_op2(g, SpvOpFAdd, g->t_v4f32, v0, v1), v2);
        v3 = gs_select_v4(g, c0_v4, f0, v0);
        v3 = gs_select_v4(g, c1_v4, f1, v3);
        v3 = gs_select_v4(g, c2_v4, f2, v3);
    }

    /* Corner=v0: (v0,v1,v3),(v0,v3,v2) | Corner=v1: (v0,v1,v2),(v0,v2,v3) | Corner=v2: (v0,v1,v2),(v0,v3,v1) */
    out_emit[0] = v0;
    out_emit[1] = v1;
    out_emit[2] = gs_select_v4(g, c0_v4, v3, v2);
    out_emit[3] = v0;
    out_emit[4] = gs_select_v4(g, c1_v4, v2, v3);
    tmp6        = gs_select_v4(g, c0_v4, v2, v1);
    out_emit[5] = gs_select_v4(g, c1_v4, v3, tmp6);
}

bool xs_spirv_build_rectlist_gs(const struct xs_fssm_program *vs_prog,
        const struct xs_fssm_program *ps_prog, struct xs_spirv_result *out)
{
    struct gs_builder *g;
    UINT32 locs[XS_MAX_SIG_ELEMS];
    bool is_flat[XS_MAX_SIG_ELEMS];
    UINT32 num_locs = 0;
    UINT32 var_in_pos, var_out_pos;
    UINT32 var_in_loc[XS_MAX_SIG_ELEMS], var_out_loc[XS_MAX_SIG_ELEMS];
    UINT32 pos_in[3], pos_emit[6];
    UINT32 attr_emit[XS_MAX_SIG_ELEMS][6];
    UINT32 x[3], y[3], w[3], corner[3];
    UINT32 eps, plain, c0_v4, c1_v4, c2_v4;
    UINT32 idx_consts[3];
    UINT32 i, j, k, v, lbl;
    UINT32 total_words, pos = 0, *words;
    float eps_f = 1e-5f;
    UINT32 eps_bits;

    if (!vs_prog || !out) return false;
    out->words = NULL;
    out->word_count = 0;

    /* Collect unique VS output locations (matching shader_spirv.c VS declarations) */
    for (i = 0; i < vs_prog->vs_output_count && num_locs < XS_MAX_SIG_ELEMS; ++i)
    {
        UINT32 loc = vs_prog->vs_outputs[i].row;
        bool dup = false;
        if (vs_prog->vs_outputs[i].param >= XS_MAX_SIG_ELEMS) continue;
        for (j = 0; j < num_locs; ++j)
            if (locs[j] == loc) { dup = true; break; }
        if (!dup)
        {
            locs[num_locs] = loc;
            is_flat[num_locs] = false;
            if (ps_prog)
            {
                for (j = 0; j < ps_prog->ps_input_count; ++j)
                    if (ps_prog->ps_inputs[j].sig_row == loc && (ps_prog->ps_inputs[j].flags & 1u))
                        is_flat[num_locs] = true;
            }
            num_locs++;
        }
    }

    /* Respect Vulkan Geometry Shader maxOutputComponents (1024 scalars / 6 verts => <= 41 vec4s) */
    if ((1u + num_locs) * 4u * 6u > 1024u)
        return false;

    g = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*g));
    if (!g) return false;
    g->next_id = 1;
    g->glsl_ext_id = gs_id(g);
    g->main_fn_id = gs_id(g);

    /* Capabilities */
    spv_op(&g->sec_caps, SpvOpCapability, 2); spv_put(&g->sec_caps, SpvCapabilityShader);
    spv_op(&g->sec_caps, SpvOpCapability, 2); spv_put(&g->sec_caps, SpvCapabilityGeometry);

    /* Types */
    g->t_void = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypeVoid, 2); spv_put(&g->sec_types, g->t_void);

    g->t_fn_void = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypeFunction, 3);
    spv_put(&g->sec_types, g->t_fn_void); spv_put(&g->sec_types, g->t_void);

    g->t_bool = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypeBool, 2); spv_put(&g->sec_types, g->t_bool);

    g->t_v4bool = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypeVector, 4);
    spv_put(&g->sec_types, g->t_v4bool); spv_put(&g->sec_types, g->t_bool); spv_put(&g->sec_types, 4);

    g->t_u32 = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypeInt, 4);
    spv_put(&g->sec_types, g->t_u32); spv_put(&g->sec_types, 32); spv_put(&g->sec_types, 0);

    g->t_f32 = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypeFloat, 3);
    spv_put(&g->sec_types, g->t_f32); spv_put(&g->sec_types, 32);

    g->t_v4f32 = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypeVector, 4);
    spv_put(&g->sec_types, g->t_v4f32); spv_put(&g->sec_types, g->t_f32); spv_put(&g->sec_types, 4);

    /* Constants */
    g->c_u0 = gs_id(g); spv_op(&g->sec_types, SpvOpConstant, 4); spv_put(&g->sec_types, g->t_u32); spv_put(&g->sec_types, g->c_u0); spv_put(&g->sec_types, 0u);
    g->c_u1 = gs_id(g); spv_op(&g->sec_types, SpvOpConstant, 4); spv_put(&g->sec_types, g->t_u32); spv_put(&g->sec_types, g->c_u1); spv_put(&g->sec_types, 1u);
    g->c_u2 = gs_id(g); spv_op(&g->sec_types, SpvOpConstant, 4); spv_put(&g->sec_types, g->t_u32); spv_put(&g->sec_types, g->c_u2); spv_put(&g->sec_types, 2u);
    g->c_u3 = gs_id(g); spv_op(&g->sec_types, SpvOpConstant, 4); spv_put(&g->sec_types, g->t_u32); spv_put(&g->sec_types, g->c_u3); spv_put(&g->sec_types, 3u);
    g->c_f0 = gs_id(g); spv_op(&g->sec_types, SpvOpConstant, 4); spv_put(&g->sec_types, g->t_f32); spv_put(&g->sec_types, g->c_f0); spv_put(&g->sec_types, 0u);
    memcpy(&eps_bits, &eps_f, sizeof(eps_bits));
    g->c_feps = gs_id(g); spv_op(&g->sec_types, SpvOpConstant, 4); spv_put(&g->sec_types, g->t_f32); spv_put(&g->sec_types, g->c_feps); spv_put(&g->sec_types, eps_bits);

    idx_consts[0] = g->c_u0;
    idx_consts[1] = g->c_u1;
    idx_consts[2] = g->c_u2;

    g->t_arr3_v4f32 = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypeArray, 4);
    spv_put(&g->sec_types, g->t_arr3_v4f32); spv_put(&g->sec_types, g->t_v4f32); spv_put(&g->sec_types, g->c_u3);

    g->t_ptr_in_arr3_v4f32 = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypePointer, 4);
    spv_put(&g->sec_types, g->t_ptr_in_arr3_v4f32); spv_put(&g->sec_types, SpvStorageClassInput); spv_put(&g->sec_types, g->t_arr3_v4f32);

    g->t_ptr_in_v4f32 = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypePointer, 4);
    spv_put(&g->sec_types, g->t_ptr_in_v4f32); spv_put(&g->sec_types, SpvStorageClassInput); spv_put(&g->sec_types, g->t_v4f32);

    g->t_ptr_out_v4f32 = gs_id(g);
    spv_op(&g->sec_types, SpvOpTypePointer, 4);
    spv_put(&g->sec_types, g->t_ptr_out_v4f32); spv_put(&g->sec_types, SpvStorageClassOutput); spv_put(&g->sec_types, g->t_v4f32);

    /* BuiltIn Position input[3] & output */
    var_in_pos = gs_id(g);
    spv_op(&g->sec_types, SpvOpVariable, 4);
    spv_put(&g->sec_types, g->t_ptr_in_arr3_v4f32); spv_put(&g->sec_types, var_in_pos); spv_put(&g->sec_types, SpvStorageClassInput);
    spv_op(&g->sec_decor, SpvOpDecorate, 4);
    spv_put(&g->sec_decor, var_in_pos); spv_put(&g->sec_decor, SpvDecorationBuiltIn); spv_put(&g->sec_decor, SpvBuiltInPosition);
    gs_iface(g, var_in_pos);

    var_out_pos = gs_id(g);
    spv_op(&g->sec_types, SpvOpVariable, 4);
    spv_put(&g->sec_types, g->t_ptr_out_v4f32); spv_put(&g->sec_types, var_out_pos); spv_put(&g->sec_types, SpvStorageClassOutput);
    spv_op(&g->sec_decor, SpvOpDecorate, 4);
    spv_put(&g->sec_decor, var_out_pos); spv_put(&g->sec_decor, SpvDecorationBuiltIn); spv_put(&g->sec_decor, SpvBuiltInPosition);
    gs_iface(g, var_out_pos);

    /* User varyings input[3] & output */
    for (k = 0; k < num_locs; ++k)
    {
        var_in_loc[k] = gs_id(g);
        spv_op(&g->sec_types, SpvOpVariable, 4);
        spv_put(&g->sec_types, g->t_ptr_in_arr3_v4f32); spv_put(&g->sec_types, var_in_loc[k]); spv_put(&g->sec_types, SpvStorageClassInput);
        spv_op(&g->sec_decor, SpvOpDecorate, 4);
        spv_put(&g->sec_decor, var_in_loc[k]); spv_put(&g->sec_decor, SpvDecorationLocation); spv_put(&g->sec_decor, locs[k]);
        gs_iface(g, var_in_loc[k]);

        var_out_loc[k] = gs_id(g);
        spv_op(&g->sec_types, SpvOpVariable, 4);
        spv_put(&g->sec_types, g->t_ptr_out_v4f32); spv_put(&g->sec_types, var_out_loc[k]); spv_put(&g->sec_types, SpvStorageClassOutput);
        spv_op(&g->sec_decor, SpvOpDecorate, 4);
        spv_put(&g->sec_decor, var_out_loc[k]); spv_put(&g->sec_decor, SpvDecorationLocation); spv_put(&g->sec_decor, locs[k]);
        if (is_flat[k])
        {
            spv_op(&g->sec_decor, SpvOpDecorate, 3);
            spv_put(&g->sec_decor, var_out_loc[k]); spv_put(&g->sec_decor, SpvDecorationFlat);
        }
        gs_iface(g, var_out_loc[k]);
    }

    /* Function start */
    lbl = gs_id(g);
    spv_op(&g->sec_body, SpvOpFunction, 5);
    spv_put(&g->sec_body, g->t_void); spv_put(&g->sec_body, g->main_fn_id);
    spv_put(&g->sec_body, SpvFunctionControlMaskNone); spv_put(&g->sec_body, g->t_fn_void);
    spv_op(&g->sec_body, SpvOpLabel, 2); spv_put(&g->sec_body, lbl);

    /* Load 3 clip-space positions */
    for (v = 0; v < 3; ++v)
    {
        pos_in[v] = gs_load_vtx(g, var_in_pos, idx_consts[v]);
        x[v] = gs_extract(g, pos_in[v], 0);
        y[v] = gs_extract(g, pos_in[v], 1);
        w[v] = gs_extract(g, pos_in[v], 3);
    }

    /* Validate same positive w and 3 distinct (x,y) points (with tiny 1e-5*w FMA tolerance) */
    eps = gs_op2(g, SpvOpFMul, g->t_f32, w[0], g->c_feps);
    plain = gs_op2(g, SpvOpFOrdGreaterThan, g->t_bool, w[0], g->c_f0);
    plain = gs_op2(g, SpvOpLogicalAnd, g->t_bool, plain, gs_approx_eq(g, w[1], w[0], eps));
    plain = gs_op2(g, SpvOpLogicalAnd, g->t_bool, plain, gs_approx_eq(g, w[2], w[0], eps));
    {
        static const UINT32 pairs[3][2] = { {0, 1}, {0, 2}, {1, 2} };
        for (i = 0; i < 3; ++i)
        {
            UINT32 a = pairs[i][0], b = pairs[i][1];
            UINT32 same_xy = gs_op2(g, SpvOpLogicalAnd, g->t_bool,
                    gs_approx_eq(g, x[a], x[b], eps), gs_approx_eq(g, y[a], y[b], eps));
            plain = gs_op2(g, SpvOpLogicalAnd, g->t_bool, plain, gs_op1(g, SpvOpLogicalNot, g->t_bool, same_xy));
        }
    }

    /* Identify right-angle corner vertex i sharing X with one neighbor and Y with the other */
    for (i = 0; i < 3; ++i)
    {
        UINT32 a = (i + 1u) % 3u, b = (i + 2u) % 3u;
        UINT32 xa_yb = gs_op2(g, SpvOpLogicalAnd, g->t_bool, gs_approx_eq(g, x[i], x[a], eps), gs_approx_eq(g, y[i], y[b], eps));
        UINT32 xb_ya = gs_op2(g, SpvOpLogicalAnd, g->t_bool, gs_approx_eq(g, x[i], x[b], eps), gs_approx_eq(g, y[i], y[a], eps));
        UINT32 shares = gs_op2(g, SpvOpLogicalOr, g->t_bool, xa_yb, xb_ya);
        UINT32 here = gs_op2(g, SpvOpLogicalAnd, g->t_bool, plain, shares);
        for (j = 0; j < i; ++j)
            here = gs_op2(g, SpvOpLogicalAnd, g->t_bool, here, gs_op1(g, SpvOpLogicalNot, g->t_bool, corner[j]));
        corner[i] = here;
    }

    c0_v4 = gs_splat_b4(g, corner[0]);
    c1_v4 = gs_splat_b4(g, corner[1]);
    c2_v4 = gs_splat_b4(g, corner[2]);

    /* Compute 6 emitted vertices for Position and every varying */
    gs_extrapolate_attr(g, pos_in, false, c0_v4, c1_v4, c2_v4, pos_emit);
    for (k = 0; k < num_locs; ++k)
    {
        UINT32 in_v[3];
        for (v = 0; v < 3; ++v)
            in_v[v] = gs_load_vtx(g, var_in_loc[k], idx_consts[v]);
        gs_extrapolate_attr(g, in_v, is_flat[k], c0_v4, c1_v4, c2_v4, attr_emit[k]);
    }

    /* Emit 2 triangles (vertices 0,1,2 -> EndPrimitive -> vertices 3,4,5 -> EndPrimitive) */
    for (v = 0; v < 6; ++v)
    {
        gs_store_out(g, var_out_pos, pos_emit[v]);
        for (k = 0; k < num_locs; ++k)
            gs_store_out(g, var_out_loc[k], attr_emit[k][v]);
        spv_op(&g->sec_body, SpvOpEmitVertex, 1);
        if (v == 2 || v == 5)
            spv_op(&g->sec_body, SpvOpEndPrimitive, 1);
    }

    spv_op(&g->sec_body, SpvOpReturn, 1);
    spv_op(&g->sec_body, SpvOpFunctionEnd, 1);

    /* Entry section: ExtInstImport, MemoryModel, EntryPoint, ExecutionModes */
    spv_op_str(&g->sec_entry, SpvOpExtInstImport, 1, &g->glsl_ext_id, "GLSL.std.450");
    spv_op(&g->sec_entry, SpvOpMemoryModel, 3);
    spv_put(&g->sec_entry, SpvAddressingModelLogical);
    spv_put(&g->sec_entry, SpvMemoryModelGLSL450);

    spv_op(&g->sec_entry, SpvOpEntryPoint, 5u + g->iface_count);
    spv_put(&g->sec_entry, SpvExecutionModelGeometry);
    spv_put(&g->sec_entry, g->main_fn_id);
    spv_put(&g->sec_entry, 0x6e69616du); /* "main" */
    spv_put(&g->sec_entry, 0x00000000u);
    for (i = 0; i < g->iface_count; ++i)
        spv_put(&g->sec_entry, g->ifaces[i]);

    spv_op(&g->sec_entry, SpvOpExecutionMode, 3);
    spv_put(&g->sec_entry, g->main_fn_id); spv_put(&g->sec_entry, SpvExecutionModeTriangles);
    spv_op(&g->sec_entry, SpvOpExecutionMode, 4);
    spv_put(&g->sec_entry, g->main_fn_id); spv_put(&g->sec_entry, SpvExecutionModeInvocations); spv_put(&g->sec_entry, 1u);
    spv_op(&g->sec_entry, SpvOpExecutionMode, 3);
    spv_put(&g->sec_entry, g->main_fn_id); spv_put(&g->sec_entry, SpvExecutionModeOutputTriangleStrip);
    spv_op(&g->sec_entry, SpvOpExecutionMode, 4);
    spv_put(&g->sec_entry, g->main_fn_id); spv_put(&g->sec_entry, SpvExecutionModeOutputVertices); spv_put(&g->sec_entry, 6u);

    total_words = 5u + g->sec_caps.count + g->sec_entry.count + g->sec_decor.count + g->sec_types.count + g->sec_body.count;
    words = HeapAlloc(GetProcessHeap(), 0, total_words * sizeof(UINT32));
    if (words)
    {
        words[pos++] = 0x07230203u;
        words[pos++] = 0x00010300u; /* SPIR-V 1.3 */
        words[pos++] = 0x58534331u; /* "XSC1" */
        words[pos++] = g->next_id;
        words[pos++] = 0u;
        if (g->sec_caps.count)  { memcpy(words + pos, g->sec_caps.data,  g->sec_caps.count * 4);  pos += g->sec_caps.count; }
        if (g->sec_entry.count) { memcpy(words + pos, g->sec_entry.data, g->sec_entry.count * 4); pos += g->sec_entry.count; }
        if (g->sec_decor.count) { memcpy(words + pos, g->sec_decor.data, g->sec_decor.count * 4); pos += g->sec_decor.count; }
        if (g->sec_types.count) { memcpy(words + pos, g->sec_types.data, g->sec_types.count * 4); pos += g->sec_types.count; }
        if (g->sec_body.count)  { memcpy(words + pos, g->sec_body.data,  g->sec_body.count * 4);  pos += g->sec_body.count; }
        out->words = words;
        out->word_count = pos;
        TRACE("Synthesized RECTLIST SPIR-V Geometry Shader (%u varyings, %u bytes)\n", num_locs, pos * 4u);
    }

    spv_buf_free(&g->sec_caps);
    spv_buf_free(&g->sec_entry);
    spv_buf_free(&g->sec_decor);
    spv_buf_free(&g->sec_types);
    spv_buf_free(&g->sec_body);
    HeapFree(GetProcessHeap(), 0, g);
    return out->words != NULL;
}

/* ============================================================================
 * Pure-C SPIR-V Compute Shader: GPU Indirect Argument Clamper
 *
 * Root signature (matching libs/vkd3d PushConstant + DescriptorSet 0):
 *   PushConstant[0..7]:
 *     [0] kind          (0=DRAW, 1=DRAW_INDEXED, 2=DISPATCH, 3=DISPATCH_MESH)
 *     [1] stride_dwords (ByteStride / 4)
 *     [2] max_records   (MaxCommandCount)
 *     [3] src_dw_off    ((arg_offset - arg_base_offset) / 4)
 *     [4] dst_dw_off    ((dst_offset - dst_base_offset) / 4)
 *     [5] has_count     (1 if count_buffer != NULL, else 0)
 *     [6] cnt_dw_off    ((cnt_offset - cnt_base_offset) / 4)
 *     [7] flags         (0)
 *   Set 0, Binding 0: UniformTexelBuffer R32ui (src_args)
 *   Set 0, Binding 1: StorageTexelBuffer R32ui (dst_args, Coherent)
 *   Set 0, Binding 2: UniformTexelBuffer R32ui (count_buf)
 * ============================================================================ */

struct ic_builder
{
    struct spv_buf sec_caps;
    struct spv_buf sec_entry;
    struct spv_buf sec_decor;
    struct spv_buf sec_types;
    struct spv_buf sec_body;
    UINT32         next_id;
    UINT32         glsl_ext;
    UINT32         t_void, t_fn, t_bool, t_u32, t_i32, t_v3u32, t_v4u32;
    UINT32         t_ptr_pc_u32, t_ptr_fn_u32;
    UINT32         c_u0;
};

static UINT32 ic_id(struct ic_builder *b) { return b->next_id++; }

static UINT32 ic_const_u32(struct ic_builder *b, UINT32 val)
{
    UINT32 id = ic_id(b);
    spv_op(&b->sec_types, SpvOpConstant, 4);
    spv_put(&b->sec_types, b->t_u32);
    spv_put(&b->sec_types, id);
    spv_put(&b->sec_types, val);
    return id;
}

static UINT32 ic_op2(struct ic_builder *b, SpvOp op, UINT32 res_t, UINT32 x, UINT32 y)
{
    UINT32 id = ic_id(b);
    spv_op(&b->sec_body, op, 5);
    spv_put(&b->sec_body, res_t);
    spv_put(&b->sec_body, id);
    spv_put(&b->sec_body, x);
    spv_put(&b->sec_body, y);
    return id;
}

static UINT32 ic_select(struct ic_builder *b, UINT32 cond, UINT32 tv, UINT32 fv)
{
    UINT32 id = ic_id(b);
    spv_op(&b->sec_body, SpvOpSelect, 6);
    spv_put(&b->sec_body, b->t_u32);
    spv_put(&b->sec_body, id);
    spv_put(&b->sec_body, cond);
    spv_put(&b->sec_body, tv);
    spv_put(&b->sec_body, fv);
    return id;
}

static UINT32 ic_glsl2(struct ic_builder *b, UINT32 inst, UINT32 x, UINT32 y)
{
    UINT32 id = ic_id(b);
    spv_op(&b->sec_body, SpvOpExtInst, 7);
    spv_put(&b->sec_body, b->t_u32);
    spv_put(&b->sec_body, id);
    spv_put(&b->sec_body, b->glsl_ext);
    spv_put(&b->sec_body, inst);
    spv_put(&b->sec_body, x);
    spv_put(&b->sec_body, y);
    return id;
}

static UINT32 ic_load_var(struct ic_builder *b, UINT32 res_t, UINT32 ptr)
{
    UINT32 id = ic_id(b);
    spv_op(&b->sec_body, SpvOpLoad, 4);
    spv_put(&b->sec_body, res_t);
    spv_put(&b->sec_body, id);
    spv_put(&b->sec_body, ptr);
    return id;
}

static void ic_store_var(struct ic_builder *b, UINT32 ptr, UINT32 val)
{
    spv_op(&b->sec_body, SpvOpStore, 3);
    spv_put(&b->sec_body, ptr);
    spv_put(&b->sec_body, val);
}

static UINT32 ic_load_pc(struct ic_builder *b, UINT32 var_pc, UINT32 idx_const)
{
    UINT32 ptr = ic_id(b);
    spv_op(&b->sec_body, SpvOpAccessChain, 6);
    spv_put(&b->sec_body, b->t_ptr_pc_u32);
    spv_put(&b->sec_body, ptr);
    spv_put(&b->sec_body, var_pc);
    spv_put(&b->sec_body, b->c_u0);
    spv_put(&b->sec_body, idx_const);
    return ic_load_var(b, b->t_u32, ptr);
}

static UINT32 ic_fetch_vec4(struct ic_builder *b, UINT32 img, UINT32 coord_u32)
{
    UINT32 coord_i32 = ic_id(b);
    UINT32 v4 = ic_id(b);
    spv_op(&b->sec_body, SpvOpBitcast, 4);
    spv_put(&b->sec_body, b->t_i32);
    spv_put(&b->sec_body, coord_i32);
    spv_put(&b->sec_body, coord_u32);
    spv_op(&b->sec_body, SpvOpImageFetch, 5);
    spv_put(&b->sec_body, b->t_v4u32);
    spv_put(&b->sec_body, v4);
    spv_put(&b->sec_body, img);
    spv_put(&b->sec_body, coord_i32);
    return v4;
}

static UINT32 ic_fetch_u32(struct ic_builder *b, UINT32 img, UINT32 coord_u32)
{
    UINT32 v4 = ic_fetch_vec4(b, img, coord_u32);
    UINT32 result = ic_id(b);

    spv_op(&b->sec_body, SpvOpCompositeExtract, 5);
    spv_put(&b->sec_body, b->t_u32);
    spv_put(&b->sec_body, result);
    spv_put(&b->sec_body, v4);
    spv_put(&b->sec_body, 0u);
    return result;
}

static void ic_write_vec4(struct ic_builder *b, UINT32 img, UINT32 coord_u32, UINT32 v4)
{
    UINT32 coord_i32 = ic_id(b);
    spv_op(&b->sec_body, SpvOpBitcast, 4);
    spv_put(&b->sec_body, b->t_i32);
    spv_put(&b->sec_body, coord_i32);
    spv_put(&b->sec_body, coord_u32);
    spv_op(&b->sec_body, SpvOpImageWrite, 4);
    spv_put(&b->sec_body, img);
    spv_put(&b->sec_body, coord_i32);
    spv_put(&b->sec_body, v4);
}

static void ic_write_u32(struct ic_builder *b, UINT32 img, UINT32 coord_u32, UINT32 val_u32)
{
    UINT32 v4 = ic_id(b);

    spv_op(&b->sec_body, SpvOpCompositeConstruct, 7);
    spv_put(&b->sec_body, b->t_v4u32);
    spv_put(&b->sec_body, v4);
    spv_put(&b->sec_body, val_u32);
    spv_put(&b->sec_body, b->c_u0);
    spv_put(&b->sec_body, b->c_u0);
    spv_put(&b->sec_body, b->c_u0);
    ic_write_vec4(b, img, coord_u32, v4);
}

static void ic_label(struct ic_builder *b, UINT32 lbl)
{
    spv_op(&b->sec_body, SpvOpLabel, 2);
    spv_put(&b->sec_body, lbl);
}

static void ic_branch(struct ic_builder *b, UINT32 target)
{
    spv_op(&b->sec_body, SpvOpBranch, 2);
    spv_put(&b->sec_body, target);
}

static void ic_sel_branch(struct ic_builder *b, UINT32 cond, UINT32 t_lbl, UINT32 f_lbl, UINT32 merge_lbl)
{
    spv_op(&b->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&b->sec_body, merge_lbl);
    spv_put(&b->sec_body, SpvSelectionControlMaskNone);
    spv_op(&b->sec_body, SpvOpBranchConditional, 4);
    spv_put(&b->sec_body, cond);
    spv_put(&b->sec_body, t_lbl);
    spv_put(&b->sec_body, f_lbl);
}

static UINT32 ic_extract(struct ic_builder *b, UINT32 type, UINT32 vector, UINT32 element)
{
    UINT32 id = ic_id(b);
    spv_op(&b->sec_body, SpvOpCompositeExtract, 5);
    spv_put(&b->sec_body, type); spv_put(&b->sec_body, id);
    spv_put(&b->sec_body, vector); spv_put(&b->sec_body, element);
    return id;
}

/* Gather the tiled source's DWORDs into the host row layout. The first 512
 * source DWORDs hold two XG offset tables. Offsets in those tables are in
 * DWORDs, and correspond exactly to the CPU address computer's X and Y terms. */
static void ic_emit_detile(struct ic_builder *b, UINT32 var_gid, UINT32 var_pc,
        UINT32 var_src, UINT32 var_dst, UINT32 t_img_srv, UINT32 t_img_uav)
{
    UINT32 entry = ic_id(b), active = ic_id(b), exit = ic_id(b);
    UINT32 coord, word, y, x, bx, by, in_x, in_y, word_in_element;
    UINT32 row_words, height, pitch, elem_shift, tile_x_shift, tile_y_shift, tile_shift, pitch_tiles;
    UINT32 inside_x, inside_y, src, dst, tile_index, tile_base, x_offset, y_offset, tiled, linear;

    ic_label(b, entry);
    coord = ic_load_var(b, b->t_v3u32, var_gid);
    word = ic_extract(b, b->t_u32, coord, 0);
    y = ic_extract(b, b->t_u32, coord, 1);
    row_words = ic_load_pc(b, var_pc, ic_const_u32(b, 0));
    height = ic_load_pc(b, var_pc, ic_const_u32(b, 1));
    pitch = ic_load_pc(b, var_pc, ic_const_u32(b, 2));
    elem_shift = ic_load_pc(b, var_pc, ic_const_u32(b, 3));
    tile_x_shift = ic_load_pc(b, var_pc, ic_const_u32(b, 4));
    tile_y_shift = ic_load_pc(b, var_pc, ic_const_u32(b, 5));
    tile_shift = ic_load_pc(b, var_pc, ic_const_u32(b, 6));
    pitch_tiles = ic_load_pc(b, var_pc, ic_const_u32(b, 7));
    inside_x = ic_op2(b, SpvOpULessThan, b->t_bool, word, row_words);
    inside_y = ic_op2(b, SpvOpULessThan, b->t_bool, y, height);
    ic_sel_branch(b, ic_op2(b, SpvOpLogicalAnd, b->t_bool, inside_x, inside_y), active, exit, exit);

    ic_label(b, active);
    src = ic_load_var(b, t_img_srv, var_src);
    dst = ic_load_var(b, t_img_uav, var_dst);
    x = ic_op2(b, SpvOpShiftRightLogical, b->t_u32, word, elem_shift);
    word_in_element = ic_op2(b, SpvOpISub, b->t_u32, word,
            ic_op2(b, SpvOpShiftLeftLogical, b->t_u32, x, elem_shift));
    bx = ic_op2(b, SpvOpShiftRightLogical, b->t_u32, x, tile_x_shift);
    by = ic_op2(b, SpvOpShiftRightLogical, b->t_u32, y, tile_y_shift);
    in_x = ic_op2(b, SpvOpISub, b->t_u32, x, ic_op2(b, SpvOpShiftLeftLogical, b->t_u32, bx, tile_x_shift));
    in_y = ic_op2(b, SpvOpISub, b->t_u32, y, ic_op2(b, SpvOpShiftLeftLogical, b->t_u32, by, tile_y_shift));
    tile_index = ic_op2(b, SpvOpIAdd, b->t_u32, bx, ic_op2(b, SpvOpIMul, b->t_u32, by, pitch_tiles));
    tile_base = ic_op2(b, SpvOpShiftLeftLogical, b->t_u32, tile_index, tile_shift);
    x_offset = ic_fetch_u32(b, src, in_x);
    y_offset = ic_fetch_u32(b, src, ic_op2(b, SpvOpIAdd, b->t_u32, in_y, ic_const_u32(b, 256)));
    tiled = ic_op2(b, SpvOpBitwiseOr, b->t_u32, x_offset, y_offset);
    tiled = ic_op2(b, SpvOpIAdd, b->t_u32, tiled, word_in_element);
    tiled = ic_op2(b, SpvOpIAdd, b->t_u32, tiled, tile_base);
    tiled = ic_op2(b, SpvOpIAdd, b->t_u32, tiled, ic_const_u32(b, 512));
    linear = ic_op2(b, SpvOpIAdd, b->t_u32, word, ic_op2(b, SpvOpIMul, b->t_u32, y, pitch));
    ic_write_u32(b, dst, linear, ic_fetch_u32(b, src, tiled));
    ic_branch(b, exit);
    ic_label(b, exit);
}

static void ic_emit_sparse_scatter(struct ic_builder *b, UINT32 var_gid, UINT32 var_pc,
        UINT32 var_src, UINT32 var_dst, UINT32 t_img_srv, UINT32 t_img_uav)
{
    UINT32 entry = ic_id(b), active = ic_id(b), exit = ic_id(b);
    UINT32 index, count, record, src, dst, packed, word, mask, value, old, updated;

    ic_label(b, entry);
    index = ic_extract(b, b->t_u32, ic_load_var(b, b->t_v3u32, var_gid), 0);
    count = ic_load_pc(b, var_pc, b->c_u0);
    ic_sel_branch(b, ic_op2(b, SpvOpULessThan, b->t_bool, index, count), active, exit, exit);

    ic_label(b, active);
    src = ic_load_var(b, t_img_srv, var_src);
    dst = ic_load_var(b, t_img_uav, var_dst);
    record = ic_op2(b, SpvOpShiftLeftLogical, b->t_u32, index, ic_const_u32(b, 1));
    packed = ic_fetch_u32(b, src, record);
    value = ic_fetch_u32(b, src, ic_op2(b, SpvOpIAdd, b->t_u32, record, ic_const_u32(b, 1)));
    word = ic_op2(b, SpvOpBitwiseAnd, b->t_u32, packed, ic_const_u32(b, (1u << XS_SPARSE_PATCH_WORD_BITS) - 1));
    mask = ic_op2(b, SpvOpShiftRightLogical, b->t_u32, packed, ic_const_u32(b, XS_SPARSE_PATCH_WORD_BITS));
    /* Multiplication copies the four flags at seven-bit intervals. Keep
     * the flag aligning with each byte and expand it to a byte mask. */
    mask = ic_op2(b, SpvOpIMul, b->t_u32, mask, ic_const_u32(b, 0x00204081u));
    mask = ic_op2(b, SpvOpBitwiseAnd, b->t_u32, mask, ic_const_u32(b, 0x01010101u));
    mask = ic_op2(b, SpvOpIMul, b->t_u32, mask, ic_const_u32(b, 0xffu));
    /* Each invocation owns one destination word. Preserve bytes the CPU
     * did not change, including bytes last written through a GPU alias. */
    old = ic_id(b);
    spv_op(&b->sec_body, SpvOpImageRead, 5);
    spv_put(&b->sec_body, b->t_v4u32);
    spv_put(&b->sec_body, old);
    spv_put(&b->sec_body, dst);
    spv_put(&b->sec_body, word);
    old = ic_extract(b, b->t_u32, old, 0);
    updated = ic_op2(b, SpvOpBitwiseXor, b->t_u32, old, ic_op2(b, SpvOpBitwiseAnd, b->t_u32,
            ic_op2(b, SpvOpBitwiseXor, b->t_u32, old, value), mask));
    ic_write_u32(b, dst, word, updated);
    ic_branch(b, exit);
    ic_label(b, exit);
}

static void ic_emit_watch_scatter(struct ic_builder *b, UINT32 var_gid, UINT32 var_pc,
        UINT32 var_src, UINT32 var_dst, UINT32 var_table, UINT32 t_img_srv, UINT32 t_img_uav, bool vector, bool pairs)
{
    UINT32 entry = ic_id(b), active = ic_id(b), exit = ic_id(b);
    UINT32 index, block, lane, record, src, dst, table, from, to;

    ic_label(b, entry);
    index = ic_extract(b, b->t_u32, ic_load_var(b, b->t_v3u32, var_gid), 0);
    block = ic_op2(b, SpvOpShiftRightLogical, b->t_u32, index, ic_const_u32(b, vector ? 2 : 4));
    ic_sel_branch(b, ic_op2(b, SpvOpULessThan, b->t_bool, block, ic_load_pc(b, var_pc, b->c_u0)),
            active, exit, exit);

    ic_label(b, active);
    src = ic_load_var(b, t_img_srv, var_src);
    dst = ic_load_var(b, t_img_uav, var_dst);
    table = ic_load_var(b, t_img_srv, var_table);
    if (pairs)
    {
        record = ic_fetch_vec4(b, table, block);
        from = ic_extract(b, b->t_u32, record, 0);
        to = ic_extract(b, b->t_u32, record, 1);
    }
    else
    {
        record = ic_op2(b, SpvOpShiftLeftLogical, b->t_u32, block, ic_const_u32(b, 1));
        from = ic_fetch_u32(b, table, record);
        to = ic_fetch_u32(b, table, ic_op2(b, SpvOpIAdd, b->t_u32, record, ic_const_u32(b, 1)));
    }
    lane = ic_op2(b, SpvOpBitwiseAnd, b->t_u32, index, ic_const_u32(b, vector ? 3 : 15));
    from = ic_op2(b, SpvOpIAdd, b->t_u32, from, lane);
    to = ic_op2(b, SpvOpIAdd, b->t_u32, to, lane);
    if (vector)
        ic_write_vec4(b, dst, to, ic_fetch_vec4(b, src, from));
    else
        ic_write_u32(b, dst, to, ic_fetch_u32(b, src, from));
    ic_branch(b, exit);
    ic_label(b, exit);
}

enum ic_compute_shader
{
    IC_INDIRECT_CLAMP,
    IC_INDIRECT_JOB,
    IC_INDIRECT_TWO_SOURCE_JOB,
    IC_DETILE,
    IC_SPARSE_SCATTER,
    IC_WATCH_SCATTER,
    IC_WATCH_VECTOR_SCATTER,
    IC_WATCH_VECTOR_PAIR_SCATTER,
};

static UINT32 ic_fetch_indirect_word(struct ic_builder *b, UINT32 primary, UINT32 secondary, UINT32 use_secondary, UINT32 offset)
{
    UINT32 first, second, merge, first_value, second_value, value;

    if (!secondary) return ic_fetch_u32(b, primary, offset);

    first = ic_id(b);
    second = ic_id(b);
    merge = ic_id(b);
    ic_sel_branch(b, use_secondary, second, first, merge);
    ic_label(b, first);
    first_value = ic_fetch_u32(b, primary, offset);
    ic_branch(b, merge);
    ic_label(b, second);
    second_value = ic_fetch_u32(b, secondary, offset);
    ic_branch(b, merge);
    ic_label(b, merge);
    value = ic_id(b);
    spv_op(&b->sec_body, SpvOpPhi, 7);
    spv_put(&b->sec_body, b->t_u32); spv_put(&b->sec_body, value);
    spv_put(&b->sec_body, first_value); spv_put(&b->sec_body, first);
    spv_put(&b->sec_body, second_value); spv_put(&b->sec_body, second);
    return value;
}

static bool ic_build_cs(struct xs_spirv_result *out, enum ic_compute_shader shader)
{
    bool watch_vector = shader == IC_WATCH_VECTOR_SCATTER || shader == IC_WATCH_VECTOR_PAIR_SCATTER;
    struct ic_builder *b;
    UINT32 main_fn;
    UINT32 c_u1, c_u2, c_u3, c_u4, c_u5, c_u6, c_u8;
    UINT32 c_65535, c_1m, c_8m, c_64m, mesh_lim;
    UINT32 t_arr8_u32, t_pc_struct, t_ptr_pc_struct, t_ptr_in_v3u32;
    UINT32 t_img_srv, t_img_uav, t_ptr_uc_srv, t_ptr_uc_uav;
    UINT32 var_gid, var_pc, var_src, var_dst, var_cnt, var_secondary = 0;
    UINT32 v_eff_cnt, v_w0, v_w1, v_w2, v_tail_i;
    UINT32 lbl_entry, lbl_load_cnt, lbl_after_cnt, lbl_active;
    UINT32 lbl_draw, lbl_not_draw, lbl_disp, lbl_mesh, lbl_disp_write;
    UINT32 lbl_tail_prep, lbl_loop_hdr, lbl_loop_cond, lbl_loop_body, lbl_loop_cont, lbl_loop_end, lbl_exit;
    UINT32 gid_v3, gid, kind, stride_dw, max_rec, src_off, dst_off, has_cnt, cnt_off;
    UINT32 src_at, dst_at, src_img, dst_img, ti, secondary = 0, use_secondary = 0;
    UINT32 total_words, pos = 0, *words;

    if (!out) return false;
    out->words = NULL;
    out->word_count = 0;

    b = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*b));
    if (!b) return false;
    b->next_id = 1;
    b->glsl_ext = ic_id(b);
    main_fn = ic_id(b);

    /* Capabilities */
    spv_op(&b->sec_caps, SpvOpCapability, 2); spv_put(&b->sec_caps, SpvCapabilityShader);
    spv_op(&b->sec_caps, SpvOpCapability, 2); spv_put(&b->sec_caps, SpvCapabilitySampledBuffer);
    spv_op(&b->sec_caps, SpvOpCapability, 2); spv_put(&b->sec_caps, SpvCapabilityImageBuffer);

    /* Scalar & vector types */
    b->t_void = ic_id(b); spv_op(&b->sec_types, SpvOpTypeVoid, 2); spv_put(&b->sec_types, b->t_void);
    b->t_fn   = ic_id(b); spv_op(&b->sec_types, SpvOpTypeFunction, 3); spv_put(&b->sec_types, b->t_fn); spv_put(&b->sec_types, b->t_void);
    b->t_bool = ic_id(b); spv_op(&b->sec_types, SpvOpTypeBool, 2); spv_put(&b->sec_types, b->t_bool);
    b->t_u32  = ic_id(b); spv_op(&b->sec_types, SpvOpTypeInt, 4); spv_put(&b->sec_types, b->t_u32); spv_put(&b->sec_types, 32); spv_put(&b->sec_types, 0);
    b->t_i32  = ic_id(b); spv_op(&b->sec_types, SpvOpTypeInt, 4); spv_put(&b->sec_types, b->t_i32); spv_put(&b->sec_types, 32); spv_put(&b->sec_types, 1);
    b->t_v3u32 = ic_id(b); spv_op(&b->sec_types, SpvOpTypeVector, 4); spv_put(&b->sec_types, b->t_v3u32); spv_put(&b->sec_types, b->t_u32); spv_put(&b->sec_types, 3);
    b->t_v4u32 = ic_id(b); spv_op(&b->sec_types, SpvOpTypeVector, 4); spv_put(&b->sec_types, b->t_v4u32); spv_put(&b->sec_types, b->t_u32); spv_put(&b->sec_types, 4);

    /* Constants */
    b->c_u0  = ic_const_u32(b, 0u);
    c_u1     = ic_const_u32(b, 1u);
    c_u2     = ic_const_u32(b, 2u);
    c_u3     = ic_const_u32(b, 3u);
    c_u4     = ic_const_u32(b, 4u);
    c_u5     = ic_const_u32(b, 5u);
    c_u6     = ic_const_u32(b, 6u);
    c_u8     = ic_const_u32(b, 8u);
    c_65535  = ic_const_u32(b, 65535u);
    c_1m     = ic_const_u32(b, 1u << 20);
    c_8m     = ic_const_u32(b, 1u << 23);
    c_64m    = ic_const_u32(b, 1u << 26);

    /* PushConstant block { uint pc[]; } with a fixed size for each kernel. */
    t_arr8_u32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeArray, 4);
    spv_put(&b->sec_types, t_arr8_u32); spv_put(&b->sec_types, b->t_u32);
    spv_put(&b->sec_types, shader == IC_SPARSE_SCATTER || shader == IC_WATCH_SCATTER || watch_vector ? c_u1 : c_u8);
    spv_op(&b->sec_decor, SpvOpDecorate, 4);
    spv_put(&b->sec_decor, t_arr8_u32); spv_put(&b->sec_decor, SpvDecorationArrayStride); spv_put(&b->sec_decor, 4u);

    t_pc_struct = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeStruct, 3);
    spv_put(&b->sec_types, t_pc_struct); spv_put(&b->sec_types, t_arr8_u32);
    spv_op(&b->sec_decor, SpvOpDecorate, 3);
    spv_put(&b->sec_decor, t_pc_struct); spv_put(&b->sec_decor, SpvDecorationBlock);
    spv_op(&b->sec_decor, SpvOpMemberDecorate, 5);
    spv_put(&b->sec_decor, t_pc_struct); spv_put(&b->sec_decor, 0u); spv_put(&b->sec_decor, SpvDecorationOffset); spv_put(&b->sec_decor, 0u);

    t_ptr_pc_struct = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_pc_struct); spv_put(&b->sec_types, SpvStorageClassPushConstant); spv_put(&b->sec_types, t_pc_struct);

    b->t_ptr_pc_u32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, b->t_ptr_pc_u32); spv_put(&b->sec_types, SpvStorageClassPushConstant); spv_put(&b->sec_types, b->t_u32);

    t_ptr_in_v3u32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_in_v3u32); spv_put(&b->sec_types, SpvStorageClassInput); spv_put(&b->sec_types, b->t_v3u32);

    b->t_ptr_fn_u32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, b->t_ptr_fn_u32); spv_put(&b->sec_types, SpvStorageClassFunction); spv_put(&b->sec_types, b->t_u32);

    /* Texel buffer image types */
    t_img_srv = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeImage, 9);
    spv_put(&b->sec_types, t_img_srv); spv_put(&b->sec_types, b->t_u32); spv_put(&b->sec_types, SpvDimBuffer);
    spv_put(&b->sec_types, 0u); spv_put(&b->sec_types, 0u); spv_put(&b->sec_types, 0u);
    spv_put(&b->sec_types, 1u); spv_put(&b->sec_types, SpvImageFormatUnknown);

    t_img_uav = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeImage, 9);
    spv_put(&b->sec_types, t_img_uav); spv_put(&b->sec_types, b->t_u32); spv_put(&b->sec_types, SpvDimBuffer);
    spv_put(&b->sec_types, 0u); spv_put(&b->sec_types, 0u); spv_put(&b->sec_types, 0u);
    spv_put(&b->sec_types, 2u);
    spv_put(&b->sec_types, watch_vector ? SpvImageFormatRgba32ui : SpvImageFormatR32ui);

    t_ptr_uc_srv = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_uc_srv); spv_put(&b->sec_types, SpvStorageClassUniformConstant); spv_put(&b->sec_types, t_img_srv);

    t_ptr_uc_uav = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_uc_uav); spv_put(&b->sec_types, SpvStorageClassUniformConstant); spv_put(&b->sec_types, t_img_uav);

    /* Global variables */
    var_gid = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_in_v3u32); spv_put(&b->sec_types, var_gid); spv_put(&b->sec_types, SpvStorageClassInput);
    spv_op(&b->sec_decor, SpvOpDecorate, 4);
    spv_put(&b->sec_decor, var_gid); spv_put(&b->sec_decor, SpvDecorationBuiltIn); spv_put(&b->sec_decor, SpvBuiltInGlobalInvocationId);

    var_pc = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_pc_struct); spv_put(&b->sec_types, var_pc); spv_put(&b->sec_types, SpvStorageClassPushConstant);

    var_src = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_uc_srv); spv_put(&b->sec_types, var_src); spv_put(&b->sec_types, SpvStorageClassUniformConstant);
    spv_op(&b->sec_decor, SpvOpDecorate, 4); spv_put(&b->sec_decor, var_src); spv_put(&b->sec_decor, SpvDecorationDescriptorSet); spv_put(&b->sec_decor, 0u);
    spv_op(&b->sec_decor, SpvOpDecorate, 4); spv_put(&b->sec_decor, var_src); spv_put(&b->sec_decor, SpvDecorationBinding); spv_put(&b->sec_decor, 0u);

    var_dst = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_uc_uav); spv_put(&b->sec_types, var_dst); spv_put(&b->sec_types, SpvStorageClassUniformConstant);
    spv_op(&b->sec_decor, SpvOpDecorate, 4); spv_put(&b->sec_decor, var_dst); spv_put(&b->sec_decor, SpvDecorationDescriptorSet); spv_put(&b->sec_decor, 0u);
    spv_op(&b->sec_decor, SpvOpDecorate, 4); spv_put(&b->sec_decor, var_dst); spv_put(&b->sec_decor, SpvDecorationBinding); spv_put(&b->sec_decor, 1u);
    spv_op(&b->sec_decor, SpvOpDecorate, 3); spv_put(&b->sec_decor, var_dst); spv_put(&b->sec_decor, SpvDecorationCoherent);

    var_cnt = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_uc_srv); spv_put(&b->sec_types, var_cnt); spv_put(&b->sec_types, SpvStorageClassUniformConstant);
    spv_op(&b->sec_decor, SpvOpDecorate, 4); spv_put(&b->sec_decor, var_cnt); spv_put(&b->sec_decor, SpvDecorationDescriptorSet); spv_put(&b->sec_decor, 0u);
    spv_op(&b->sec_decor, SpvOpDecorate, 4); spv_put(&b->sec_decor, var_cnt); spv_put(&b->sec_decor, SpvDecorationBinding); spv_put(&b->sec_decor, 2u);
    if (shader == IC_INDIRECT_TWO_SOURCE_JOB)
    {
        var_secondary = ic_id(b);
        spv_op(&b->sec_types, SpvOpVariable, 4);
        spv_put(&b->sec_types, t_ptr_uc_srv); spv_put(&b->sec_types, var_secondary);
        spv_put(&b->sec_types, SpvStorageClassUniformConstant);
        spv_op(&b->sec_decor, SpvOpDecorate, 4);
        spv_put(&b->sec_decor, var_secondary); spv_put(&b->sec_decor, SpvDecorationDescriptorSet); spv_put(&b->sec_decor, 0u);
        spv_op(&b->sec_decor, SpvOpDecorate, 4);
        spv_put(&b->sec_decor, var_secondary); spv_put(&b->sec_decor, SpvDecorationBinding); spv_put(&b->sec_decor, 3u);
    }

    /* Labels */
    lbl_entry      = ic_id(b);
    lbl_load_cnt   = ic_id(b);
    lbl_after_cnt  = ic_id(b);
    lbl_active     = ic_id(b);
    lbl_draw       = ic_id(b);
    lbl_not_draw   = ic_id(b);
    lbl_disp       = ic_id(b);
    lbl_mesh       = ic_id(b);
    lbl_disp_write = ic_id(b);
    lbl_tail_prep  = ic_id(b);
    lbl_loop_hdr   = ic_id(b);
    lbl_loop_cond  = ic_id(b);
    lbl_loop_body  = ic_id(b);
    lbl_loop_cont  = ic_id(b);
    lbl_loop_end   = ic_id(b);
    lbl_exit       = ic_id(b);

    /* Function begin */
    spv_op(&b->sec_body, SpvOpFunction, 5);
    spv_put(&b->sec_body, b->t_void); spv_put(&b->sec_body, main_fn);
    spv_put(&b->sec_body, SpvFunctionControlMaskNone); spv_put(&b->sec_body, b->t_fn);
    if (shader == IC_DETILE)
    {
        ic_emit_detile(b, var_gid, var_pc, var_src, var_dst, t_img_srv, t_img_uav);
        goto function_end;
    }
    if (shader == IC_SPARSE_SCATTER)
    {
        ic_emit_sparse_scatter(b, var_gid, var_pc, var_src, var_dst, t_img_srv, t_img_uav);
        goto function_end;
    }
    if (shader == IC_WATCH_SCATTER || watch_vector)
    {
        ic_emit_watch_scatter(b, var_gid, var_pc, var_src, var_dst, var_cnt, t_img_srv, t_img_uav,
                watch_vector, shader == IC_WATCH_VECTOR_PAIR_SCATTER);
        goto function_end;
    }
    ic_label(b, lbl_entry);

    /* Function-scope local variables */
    v_eff_cnt = ic_id(b); spv_op(&b->sec_body, SpvOpVariable, 4); spv_put(&b->sec_body, b->t_ptr_fn_u32); spv_put(&b->sec_body, v_eff_cnt); spv_put(&b->sec_body, SpvStorageClassFunction);
    v_w0      = ic_id(b); spv_op(&b->sec_body, SpvOpVariable, 4); spv_put(&b->sec_body, b->t_ptr_fn_u32); spv_put(&b->sec_body, v_w0);      spv_put(&b->sec_body, SpvStorageClassFunction);
    v_w1      = ic_id(b); spv_op(&b->sec_body, SpvOpVariable, 4); spv_put(&b->sec_body, b->t_ptr_fn_u32); spv_put(&b->sec_body, v_w1);      spv_put(&b->sec_body, SpvStorageClassFunction);
    v_w2      = ic_id(b); spv_op(&b->sec_body, SpvOpVariable, 4); spv_put(&b->sec_body, b->t_ptr_fn_u32); spv_put(&b->sec_body, v_w2);      spv_put(&b->sec_body, SpvStorageClassFunction);
    v_tail_i  = ic_id(b); spv_op(&b->sec_body, SpvOpVariable, 4); spv_put(&b->sec_body, b->t_ptr_fn_u32); spv_put(&b->sec_body, v_tail_i);  spv_put(&b->sec_body, SpvStorageClassFunction);

    /* Load GlobalInvocationId.x and push constants */
    gid_v3 = ic_load_var(b, b->t_v3u32, var_gid);
    gid = ic_id(b);
    spv_op(&b->sec_body, SpvOpCompositeExtract, 5);
    spv_put(&b->sec_body, b->t_u32); spv_put(&b->sec_body, gid); spv_put(&b->sec_body, gid_v3); spv_put(&b->sec_body, 0u);

    kind      = ic_load_pc(b, var_pc, b->c_u0);
    stride_dw = ic_load_pc(b, var_pc, c_u1);
    max_rec   = ic_load_pc(b, var_pc, c_u2);
    src_off   = ic_load_pc(b, var_pc, c_u3);
    dst_off   = ic_load_pc(b, var_pc, c_u4);
    has_cnt   = ic_load_pc(b, var_pc, c_u5);
    cnt_off   = ic_load_pc(b, var_pc, c_u6);
    mesh_lim  = ic_load_pc(b, var_pc, ic_const_u32(b, 7u));

    ic_store_var(b, v_eff_cnt, max_rec);
    if (shader == IC_INDIRECT_JOB || shader == IC_INDIRECT_TWO_SOURCE_JOB)
        ic_branch(b, lbl_load_cnt);
    else
        ic_sel_branch(b, ic_op2(b, SpvOpINotEqual, b->t_bool, has_cnt, b->c_u0), lbl_load_cnt, lbl_after_cnt, lbl_after_cnt);

    /* Optional count buffer bound */
    ic_label(b, lbl_load_cnt);
    {
        UINT32 cnt_img = ic_load_var(b, t_img_srv, var_cnt);
        UINT32 cnt_val = ic_fetch_u32(b, cnt_img, cnt_off);
        ic_store_var(b, v_eff_cnt, ic_glsl2(b, GLSLstd450UMin, max_rec, cnt_val));
    }
    ic_branch(b, lbl_after_cnt);

    /* Active record check */
    ic_label(b, lbl_after_cnt);
    {
        UINT32 eff = ic_load_var(b, b->t_u32, v_eff_cnt);
        ic_sel_branch(b, ic_op2(b, SpvOpULessThan, b->t_bool, gid, eff), lbl_active, lbl_exit, lbl_exit);
    }

    /* Active record clamping */
    ic_label(b, lbl_active);
    {
        UINT32 rec_off = ic_op2(b, SpvOpIMul, b->t_u32, gid, stride_dw);
        if (shader == IC_INDIRECT_JOB || shader == IC_INDIRECT_TWO_SOURCE_JOB)
        {
            UINT32 job_img = ic_load_var(b, t_img_srv, var_cnt);
            UINT32 index = ic_op2(b, SpvOpIAdd, b->t_u32, cnt_off, ic_op2(b, SpvOpIAdd, b->t_u32, gid, c_u1));
            src_at = ic_fetch_u32(b, job_img, index);
            if (var_secondary)
            {
                UINT32 source_bit = ic_op2(b, SpvOpBitwiseAnd, b->t_u32, src_at,
                        ic_const_u32(b, XS_INDIRECT_JOB_SECOND_SOURCE));

                src_at = ic_op2(b, SpvOpBitwiseAnd, b->t_u32, src_at, ic_const_u32(b, XS_INDIRECT_JOB_SECOND_SOURCE - 1));
                use_secondary = ic_op2(b, SpvOpINotEqual, b->t_bool, source_bit, b->c_u0);
                secondary = ic_load_var(b, t_img_srv, var_secondary);
            }
        }
        else src_at = ic_op2(b, SpvOpIAdd, b->t_u32, src_off, rec_off);
        dst_at  = ic_op2(b, SpvOpIAdd, b->t_u32, dst_off, rec_off);
        src_img = ic_load_var(b, t_img_srv, var_src);
        dst_img = ic_load_var(b, t_img_uav, var_dst);
        ic_sel_branch(b, ic_op2(b, SpvOpULessThanEqual, b->t_bool, kind, c_u1), lbl_draw, lbl_not_draw, lbl_tail_prep);
    }

    /* DRAW (0) / DRAW_INDEXED (1) */
    ic_label(b, lbl_draw);
    {
        UINT32 vtx      = ic_fetch_indirect_word(b, src_img, secondary, use_secondary, src_at);
        UINT32 inst     = ic_fetch_indirect_word(b, src_img, secondary, use_secondary, ic_op2(b, SpvOpIAdd, b->t_u32, src_at, c_u1));
        UINT32 too_big  = ic_op2(b, SpvOpUGreaterThanEqual, b->t_bool, vtx, c_8m);
        UINT32 vtx_c    = ic_select(b, too_big, b->c_u0, vtx);
        UINT32 denom    = ic_glsl2(b, GLSLstd450UMax, vtx_c, c_u1);
        UINT32 max_inst = ic_op2(b, SpvOpUDiv, b->t_u32, c_64m, denom);
        UINT32 inst_m   = ic_glsl2(b, GLSLstd450UMin, inst, max_inst);
        UINT32 inst_c   = ic_select(b, too_big, b->c_u0, inst_m);
        ic_write_u32(b, dst_img, dst_at, vtx_c);
        ic_write_u32(b, dst_img, ic_op2(b, SpvOpIAdd, b->t_u32, dst_at, c_u1), inst_c);
        ic_store_var(b, v_tail_i, c_u2);
    }
    ic_branch(b, lbl_tail_prep);

    /* DISPATCH (2) vs DISPATCH_MESH (3) */
    ic_label(b, lbl_not_draw);
    ic_sel_branch(b, ic_op2(b, SpvOpIEqual, b->t_bool, kind, c_u2), lbl_disp, lbl_mesh, lbl_disp_write);

    /* DISPATCH (2) */
    ic_label(b, lbl_disp);
    {
        UINT32 rx   = ic_fetch_indirect_word(b, src_img, secondary, use_secondary, src_at);
        UINT32 ry   = ic_fetch_indirect_word(b, src_img, secondary, use_secondary, ic_op2(b, SpvOpIAdd, b->t_u32, src_at, c_u1));
        UINT32 rz   = ic_fetch_indirect_word(b, src_img, secondary, use_secondary, ic_op2(b, SpvOpIAdd, b->t_u32, src_at, c_u2));
        UINT32 gx   = ic_select(b, ic_op2(b, SpvOpULessThanEqual, b->t_bool, rx, c_1m), rx, c_65535);
        UINT32 gy   = ic_glsl2(b, GLSLstd450UMin, ry, c_65535);
        UINT32 gz   = ic_glsl2(b, GLSLstd450UMin, rz, c_65535);
        UINT32 dy   = ic_glsl2(b, GLSLstd450UMax, gy, c_u1);
        UINT32 bad1 = ic_op2(b, SpvOpLogicalAnd, b->t_bool,
                ic_op2(b, SpvOpINotEqual, b->t_bool, gy, b->c_u0),
                ic_op2(b, SpvOpUGreaterThan, b->t_bool, gx, ic_op2(b, SpvOpUDiv, b->t_u32, c_1m, dy)));
        UINT32 xy   = ic_op2(b, SpvOpIMul, b->t_u32, gx, gy);
        UINT32 dz   = ic_glsl2(b, GLSLstd450UMax, gz, c_u1);
        UINT32 bad2 = ic_op2(b, SpvOpLogicalAnd, b->t_bool,
                ic_op2(b, SpvOpINotEqual, b->t_bool, gz, b->c_u0),
                ic_op2(b, SpvOpUGreaterThan, b->t_bool, xy, ic_op2(b, SpvOpUDiv, b->t_u32, c_1m, dz)));
        UINT32 bad  = ic_op2(b, SpvOpLogicalOr, b->t_bool, bad1, bad2);
        ic_store_var(b, v_w0, ic_select(b, bad, b->c_u0, gx));
        ic_store_var(b, v_w1, ic_select(b, bad, b->c_u0, gy));
        ic_store_var(b, v_w2, ic_select(b, bad, b->c_u0, gz));
    }
    ic_branch(b, lbl_disp_write);

    /* DISPATCH_MESH (3): console supplies only X (1D mesh dispatch); unfilled slots may have X > 65535 */
    ic_label(b, lbl_mesh);
    {
        UINT32 rx = ic_fetch_indirect_word(b, src_img, secondary, use_secondary, src_at);
        UINT32 ok = ic_op2(b, SpvOpULessThanEqual, b->t_bool, rx, mesh_lim);
        ic_store_var(b, v_w0, ic_select(b, ok, rx, b->c_u0));
        ic_store_var(b, v_w1, ic_select(b, ok, c_u1, b->c_u0));
        ic_store_var(b, v_w2, ic_select(b, ok, c_u1, b->c_u0));
    }
    ic_branch(b, lbl_disp_write);

    /* Store clamped (x, y, z) for dispatch/mesh */
    ic_label(b, lbl_disp_write);
    ic_write_u32(b, dst_img, dst_at, ic_load_var(b, b->t_u32, v_w0));
    ic_write_u32(b, dst_img, ic_op2(b, SpvOpIAdd, b->t_u32, dst_at, c_u1), ic_load_var(b, b->t_u32, v_w1));
    ic_write_u32(b, dst_img, ic_op2(b, SpvOpIAdd, b->t_u32, dst_at, c_u2), ic_load_var(b, b->t_u32, v_w2));
    ic_store_var(b, v_tail_i, c_u3);
    ic_branch(b, lbl_tail_prep);

    /* Copy the remaining draw fields. ByteStride is the distance to the next
     * record; padding after the last command can lie outside the source. */
    ic_label(b, lbl_tail_prep);
    ic_branch(b, lbl_loop_hdr);

    ic_label(b, lbl_loop_hdr);
    spv_op(&b->sec_body, SpvOpLoopMerge, 4);
    spv_put(&b->sec_body, lbl_loop_end);
    spv_put(&b->sec_body, lbl_loop_cont);
    spv_put(&b->sec_body, SpvLoopControlMaskNone);
    ic_branch(b, lbl_loop_cond);

    ic_label(b, lbl_loop_cond);
    ti = ic_load_var(b, b->t_u32, v_tail_i);
    {
        UINT32 draw_words = ic_op2(b, SpvOpIAdd, b->t_u32, c_u4, kind);
        UINT32 words = ic_select(b, ic_op2(b, SpvOpULessThanEqual, b->t_bool, kind, c_u1), draw_words, c_u3);
        UINT32 more = ic_op2(b, SpvOpULessThan, b->t_bool, ti, words);
        spv_op(&b->sec_body, SpvOpBranchConditional, 4);
        spv_put(&b->sec_body, more);
        spv_put(&b->sec_body, lbl_loop_body);
        spv_put(&b->sec_body, lbl_loop_end);
    }

    ic_label(b, lbl_loop_body);
    {
        UINT32 tv = ic_fetch_indirect_word(b, src_img, secondary, use_secondary, ic_op2(b, SpvOpIAdd, b->t_u32, src_at, ti));
        ic_write_u32(b, dst_img, ic_op2(b, SpvOpIAdd, b->t_u32, dst_at, ti), tv);
    }
    ic_branch(b, lbl_loop_cont);

    ic_label(b, lbl_loop_cont);
    ic_store_var(b, v_tail_i, ic_op2(b, SpvOpIAdd, b->t_u32, ti, c_u1));
    ic_branch(b, lbl_loop_hdr);

    ic_label(b, lbl_loop_end);
    ic_branch(b, lbl_exit);

    ic_label(b, lbl_exit);
function_end:
    spv_op(&b->sec_body, SpvOpReturn, 1);
    spv_op(&b->sec_body, SpvOpFunctionEnd, 1);

    /* Entry section */
    spv_op_str(&b->sec_entry, SpvOpExtInstImport, 1, &b->glsl_ext, "GLSL.std.450");
    spv_op(&b->sec_entry, SpvOpMemoryModel, 3);
    spv_put(&b->sec_entry, SpvAddressingModelLogical);
    spv_put(&b->sec_entry, SpvMemoryModelGLSL450);

    spv_op(&b->sec_entry, SpvOpEntryPoint, 6);
    spv_put(&b->sec_entry, SpvExecutionModelGLCompute);
    spv_put(&b->sec_entry, main_fn);
    spv_put(&b->sec_entry, 0x6e69616du); /* "main" */
    spv_put(&b->sec_entry, 0x00000000u);
    spv_put(&b->sec_entry, var_gid);

    spv_op(&b->sec_entry, SpvOpExecutionMode, 6);
    spv_put(&b->sec_entry, main_fn);
    spv_put(&b->sec_entry, SpvExecutionModeLocalSize);
    spv_put(&b->sec_entry, shader == IC_DETILE ? 16u : 64u);
    spv_put(&b->sec_entry, shader == IC_DETILE ? 4u : 1u);
    spv_put(&b->sec_entry, 1u);

    total_words = 5u + b->sec_caps.count + b->sec_entry.count + b->sec_decor.count + b->sec_types.count + b->sec_body.count;
    words = HeapAlloc(GetProcessHeap(), 0, total_words * sizeof(UINT32));
    if (words)
    {
        words[pos++] = 0x07230203u;
        words[pos++] = 0x00010300u; /* SPIR-V 1.3 */
        words[pos++] = 0x58534331u; /* "XSC1" */
        words[pos++] = b->next_id;
        words[pos++] = 0u;
        if (b->sec_caps.count)  { memcpy(words + pos, b->sec_caps.data,  b->sec_caps.count * 4);  pos += b->sec_caps.count; }
        if (b->sec_entry.count) { memcpy(words + pos, b->sec_entry.data, b->sec_entry.count * 4); pos += b->sec_entry.count; }
        if (b->sec_decor.count) { memcpy(words + pos, b->sec_decor.data, b->sec_decor.count * 4); pos += b->sec_decor.count; }
        if (b->sec_types.count) { memcpy(words + pos, b->sec_types.data, b->sec_types.count * 4); pos += b->sec_types.count; }
        if (b->sec_body.count)  { memcpy(words + pos, b->sec_body.data,  b->sec_body.count * 4);  pos += b->sec_body.count; }
        out->words = words;
        out->word_count = pos;
    }

    spv_buf_free(&b->sec_caps);
    spv_buf_free(&b->sec_entry);
    spv_buf_free(&b->sec_decor);
    spv_buf_free(&b->sec_types);
    spv_buf_free(&b->sec_body);
    HeapFree(GetProcessHeap(), 0, b);
    return out->words != NULL;
}

bool xs_spirv_build_indirect_clamp_cs(struct xs_spirv_result *out)
{
    return ic_build_cs(out, IC_INDIRECT_CLAMP);
}

static void initializer_label(struct spv_ctx *c, UINT32 label)
{
    spv_op(&c->sec_body, SpvOpLabel, 2);
    spv_put(&c->sec_body, label);
}

static void initializer_branch(struct spv_ctx *c, UINT32 label)
{
    spv_op(&c->sec_body, SpvOpBranch, 2);
    spv_put(&c->sec_body, label);
}

static void initializer_cond(struct spv_ctx *c, UINT32 cond, UINT32 yes, UINT32 no)
{
    spv_op(&c->sec_body, SpvOpBranchConditional, 4);
    spv_put(&c->sec_body, cond);
    spv_put(&c->sec_body, yes);
    spv_put(&c->sec_body, no);
}

static void initializer_if(struct spv_ctx *c, UINT32 cond, UINT32 yes, UINT32 no)
{
    spv_op(&c->sec_body, SpvOpSelectionMerge, 3);
    spv_put(&c->sec_body, no);
    spv_put(&c->sec_body, SpvSelectionControlMaskNone);
    initializer_cond(c, cond, yes, no);
}

static void initializer_loop(struct spv_ctx *c, UINT32 cond, UINT32 body, UINT32 next, UINT32 end)
{
    spv_op(&c->sec_body, SpvOpLoopMerge, 4);
    spv_put(&c->sec_body, end);
    spv_put(&c->sec_body, next);
    spv_put(&c->sec_body, SpvLoopControlMaskNone);
    initializer_cond(c, cond, body, end);
}

static UINT32 initializer_fetch(struct spv_ctx *c, UINT32 image, UINT32 word)
{
    return emit_extract(c, c->t_u32, emit_binop(c, SpvOpImageFetch,
            c->t_v4u32, image, emit_bitcast(c, c->t_i32, word)), 0);
}

static void initializer_write(struct spv_ctx *c, UINT32 image, UINT32 word, UINT32 data)
{
    UINT32 value = alloc_id(c), zero = const_u32(c, 0), coord = emit_bitcast(c, c->t_i32, word);

    spv_op(&c->sec_body, SpvOpCompositeConstruct, 7);
    spv_put(&c->sec_body, c->t_v4u32); spv_put(&c->sec_body, value);
    spv_put(&c->sec_body, data); spv_put(&c->sec_body, zero);
    spv_put(&c->sec_body, zero); spv_put(&c->sec_body, zero);
    spv_op(&c->sec_body, SpvOpImageWrite, 4);
    spv_put(&c->sec_body, image); spv_put(&c->sec_body, coord); spv_put(&c->sec_body, value);
}

/* The helper has one raw SRV and UAV in set zero and uses the ordinary
 * paged heap. Its root constants carry source and scratch dword offsets,
 * the guest record stride and the guest UAV slot. */
bool xs_spirv_build_indirect_initializer_cs(struct xs_spirv_result *out)
{
    static const struct xs_root_sig layout = {.total_pc_const_bytes = 16};
    struct spv_buf header = {0};
    UINT32 zero, one, limit, wrap, main, local, lane, scope, ptr, image, size, src, dst, slot, array;
    UINT32 byte_stride, stride, supported, records, quotient, remainder, phase, record;
    UINT32 x, y, z, xy, bad, denom, nonempty, stride_ok, count, step, rem_step, period, first, last;
    UINT32 init, initialized, phase_head, phase_body, phase_next, record_head, record_body, record_next, record_end, done;
    UINT32 q, r, current, word, coord, carry, data, i, *words;
    const struct spv_buf *sections[6];
    struct spv_ctx *c;
    SIZE_T total, pos;

    memset(out, 0, sizeof(*out));
    if (!(c = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c)))) return false;
    c->next_id = 1;
    c->glsl_ext_id = alloc_id(c);
    c->rs = &layout;
    c->mutable_heap_set = 3;
    c->sec_body.is_main_body = 1;
    init_core_types(c);
    zero = const_u32(c, 0);
    one = const_u32(c, 1);
    limit = const_u32(c, 1u << 20);
    wrap = const_u32(c, 1u << 30);
    main = alloc_id(c);
    local = add_global_var(c, c->t_ptr_in_u32, SpvStorageClassInput);
    add_decor1(c, local, SpvDecorationBuiltIn, SpvBuiltInLocalInvocationIndex);
    ptr = alloc_id(c);
    spv_op(&c->sec_types, SpvOpTypePointer, 4);
    spv_put(&c->sec_types, ptr); spv_put(&c->sec_types, SpvStorageClassWorkgroup); spv_put(&c->sec_types, c->t_u32);
    records = add_global_var(c, ptr, SpvStorageClassWorkgroup);
    quotient = alloc_fn_var(c, c->t_ptr_fn_u32, zero);
    remainder = alloc_fn_var(c, c->t_ptr_fn_u32, zero);
    phase = alloc_fn_var(c, c->t_ptr_fn_u32, zero);
    record = alloc_fn_var(c, c->t_ptr_fn_u32, zero);

    src = load_pc_u32(c, 0);
    dst = load_pc_u32(c, 1);
    byte_stride = load_pc_u32(c, 2);
    slot = translate_heap_idx_impl(c, load_pc_u32(c, 3));
    ensure_img_buf_uav_type(c);
    array = ensure_heap_array(c, &c->var_heap_buf_uav, c->t_img_buf_uav, c->mutable_heap_set);
    ptr = emit_binop(c, SpvOpAccessChain, c->t_ptr_uc_img_buf_uav, array, slot);
    image = emit_load(c, c->t_img_buf_uav, ptr);
    size = emit_unop(c, SpvOpImageQuerySize, c->t_u32, image);
    lane = emit_load(c, c->t_u32, local);

    stride_ok = emit_binop(c, SpvOpIEqual, c->t_bool,
            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, byte_stride, const_u32(c, 15)), zero);
    supported = emit_binop(c, SpvOpLogicalAnd, c->t_bool, stride_ok,
            emit_binop(c, SpvOpULessThanEqual, c->t_bool,
                    emit_binop(c, SpvOpISub, c->t_u32, byte_stride, const_u32(c, 16)), const_u32(c, 1024 - 16)));
    supported = emit_binop(c, SpvOpLogicalAnd, c->t_bool, supported,
            emit_binop(c, SpvOpULessThanEqual, c->t_bool, size, const_u32(c, 8192)));

    init = alloc_id(c); initialized = alloc_id(c); done = alloc_id(c);
    initializer_if(c, emit_binop(c, SpvOpIEqual, c->t_bool, lane, zero), init, initialized);
    initializer_label(c, init);
    /* Match the ordinary indirect clamp, including zero axes and the X cap. */
    ptr = emit_load(c, c->t_img_buf_srv, get_root_var(c, 0, 0));
    x = initializer_fetch(c, ptr, src);
    y = initializer_fetch(c, ptr, emit_binop(c, SpvOpIAdd, c->t_u32, src, one));
    z = initializer_fetch(c, ptr, emit_binop(c, SpvOpIAdd, c->t_u32, src, const_u32(c, 2)));
    x = emit_triop(c, SpvOpSelect, c->t_u32,
            emit_binop(c, SpvOpULessThanEqual, c->t_bool, x, limit), x, const_u32(c, 65535));
    y = emit_glsl2(c, GLSLstd450UMin, c->t_u32, y, const_u32(c, 65535));
    z = emit_glsl2(c, GLSLstd450UMin, c->t_u32, z, const_u32(c, 65535));
    denom = emit_glsl2(c, GLSLstd450UMax, c->t_u32, y, one);
    bad = emit_binop(c, SpvOpUGreaterThan, c->t_bool, x, emit_binop(c, SpvOpUDiv, c->t_u32, limit, denom));
    xy = emit_binop(c, SpvOpIMul, c->t_u32, x, y);
    denom = emit_glsl2(c, GLSLstd450UMax, c->t_u32, z, one);
    bad = emit_binop(c, SpvOpLogicalOr, c->t_bool, bad,
            emit_binop(c, SpvOpUGreaterThan, c->t_bool, xy, emit_binop(c, SpvOpUDiv, c->t_u32, limit, denom)));
    nonempty = emit_binop(c, SpvOpLogicalAnd, c->t_bool,
            emit_binop(c, SpvOpINotEqual, c->t_bool, y, zero), emit_binop(c, SpvOpINotEqual, c->t_bool, z, zero));
    nonempty = emit_binop(c, SpvOpLogicalAnd, c->t_bool, nonempty, emit_unop(c, SpvOpLogicalNot, c->t_bool, bad));
    count = emit_triop(c, SpvOpSelect, c->t_u32, nonempty,
            emit_binop(c, SpvOpShiftLeftLogical, c->t_u32, x, const_u32(c, 6)), zero);
    emit_store(c, records, count);
    bad = emit_binop(c, SpvOpLogicalOr, c->t_bool, bad, supported);
    ptr = emit_load(c, c->t_img_buf_uav, get_root_var(c, 1, 1));
    initializer_write(c, ptr, dst, emit_triop(c, SpvOpSelect, c->t_u32, bad, zero, x));
    initializer_write(c, ptr, emit_binop(c, SpvOpIAdd, c->t_u32, dst, one),
            emit_triop(c, SpvOpSelect, c->t_u32, bad, zero, y));
    initializer_write(c, ptr, emit_binop(c, SpvOpIAdd, c->t_u32, dst, const_u32(c, 2)),
            emit_triop(c, SpvOpSelect, c->t_u32, bad, zero, z));
    initializer_branch(c, initialized);
    initializer_label(c, initialized);
    /* Freeze the source triple before any stores through a possibly aliased view. */
    scope = const_u32(c, SpvScopeWorkgroup);
    spv_op(&c->sec_body, SpvOpControlBarrier, 4);
    spv_put(&c->sec_body, scope); spv_put(&c->sec_body, scope);
    spv_put(&c->sec_body, const_u32(c, SpvMemorySemanticsAcquireReleaseMask | SpvMemorySemanticsWorkgroupMemoryMask));
    count = emit_load(c, c->t_u32, records);
    stride = emit_glsl2(c, GLSLstd450UMax, c->t_u32, one,
            emit_binop(c, SpvOpShiftRightLogical, c->t_u32, byte_stride, const_u32(c, 2)));
    step = emit_binop(c, SpvOpUDiv, c->t_u32, wrap, stride);
    rem_step = emit_binop(c, SpvOpUMod, c->t_u32, wrap, stride);
    period = emit_binop(c, SpvOpUDiv, c->t_u32, stride,
            emit_binop(c, SpvOpBitwiseAnd, c->t_u32, stride, emit_binop(c, SpvOpISub, c->t_u32, zero, stride)));

    phase_head = alloc_id(c); phase_body = alloc_id(c); phase_next = alloc_id(c);
    record_head = alloc_id(c); record_body = alloc_id(c); record_next = alloc_id(c); record_end = alloc_id(c);
    initializer_branch(c, phase_head);
    initializer_label(c, phase_head);
    /* Enumerate only records that land inside the view after each 32-bit
     * byte-address wrap. Aligned records cannot straddle the boundary.
     * Stop when the residues begin to repeat so lanes never overlap. */
    q = emit_load(c, c->t_u32, quotient);
    r = emit_load(c, c->t_u32, remainder);
    first = emit_binop(c, SpvOpIAdd, c->t_u32, q, emit_triop(c, SpvOpSelect, c->t_u32,
            emit_binop(c, SpvOpINotEqual, c->t_bool, r, zero), one, zero));
    current = emit_load(c, c->t_u32, phase);
    nonempty = emit_binop(c, SpvOpLogicalAnd, c->t_bool,
            emit_binop(c, SpvOpULessThan, c->t_bool, current, period),
            emit_binop(c, SpvOpULessThan, c->t_bool, first, count));
    initializer_loop(c, emit_binop(c, SpvOpLogicalAnd, c->t_bool, supported, nonempty), phase_body, phase_next, done);
    initializer_label(c, phase_body);
    last = emit_binop(c, SpvOpIAdd, c->t_u32, r, size);
    last = emit_binop(c, SpvOpIAdd, c->t_u32, last, emit_binop(c, SpvOpISub, c->t_u32, stride, one));
    last = emit_binop(c, SpvOpIAdd, c->t_u32, q, emit_binop(c, SpvOpUDiv, c->t_u32, last, stride));
    last = emit_glsl2(c, GLSLstd450UMin, c->t_u32, last, count);
    emit_store(c, record, emit_binop(c, SpvOpIAdd, c->t_u32, first, lane));
    initializer_branch(c, record_head);
    initializer_label(c, record_head);
    data = emit_load(c, c->t_u32, record);
    initializer_loop(c, emit_binop(c, SpvOpULessThan, c->t_bool, data, last), record_body, record_next, record_end);
    initializer_label(c, record_body);
    word = emit_binop(c, SpvOpBitwiseAnd, c->t_u32, emit_binop(c, SpvOpIMul, c->t_u32, data, stride),
            const_u32(c, (1u << 30) - 1));
    for (i = 0; i < 4; ++i)
    {
        UINT32 put = alloc_id(c), next = alloc_id(c);

        coord = emit_binop(c, SpvOpIAdd, c->t_u32, word, const_u32(c, i));
        initializer_if(c, emit_binop(c, SpvOpULessThan, c->t_bool, coord, size), put, next);
        initializer_label(c, put);
        initializer_write(c, image, coord, i == 1 || i == 2 ? one : zero);
        initializer_branch(c, next);
        initializer_label(c, next);
    }
    initializer_branch(c, record_next);
    initializer_label(c, record_next);
    emit_store(c, record, emit_binop(c, SpvOpIAdd, c->t_u32, data, const_u32(c, 64)));
    initializer_branch(c, record_head);
    initializer_label(c, record_end);
    initializer_branch(c, phase_next);
    initializer_label(c, phase_next);
    r = emit_binop(c, SpvOpIAdd, c->t_u32, r, rem_step);
    carry = emit_binop(c, SpvOpUGreaterThanEqual, c->t_bool, r, stride);
    emit_store(c, remainder, emit_triop(c, SpvOpSelect, c->t_u32, carry,
            emit_binop(c, SpvOpISub, c->t_u32, r, stride), r));
    q = emit_binop(c, SpvOpIAdd, c->t_u32, q, step);
    emit_store(c, quotient, emit_binop(c, SpvOpIAdd, c->t_u32, q, emit_triop(c, SpvOpSelect, c->t_u32, carry, one, zero)));
    emit_store(c, phase, emit_binop(c, SpvOpIAdd, c->t_u32, current, one));
    initializer_branch(c, phase_head);
    initializer_label(c, done);
    spv_op(&c->sec_body, SpvOpReturn, 1);
    spv_op(&c->sec_body, SpvOpFunctionEnd, 1);

    add_cap(c, SpvCapabilityShader);
    add_cap(c, SpvCapabilitySampledBuffer);
    add_cap(c, SpvCapabilityImageBuffer);
    add_cap(c, SpvCapabilityImageQuery);
    add_cap(c, SpvCapabilityRuntimeDescriptorArray);
    add_cap(c, SpvCapabilityUniformTexelBufferArrayDynamicIndexing);
    add_cap(c, SpvCapabilityStorageTexelBufferArrayDynamicIndexing);
    add_ext(c, "SPV_EXT_descriptor_indexing");
    spv_op_str(&c->sec_entry, SpvOpExtInstImport, 1, &c->glsl_ext_id, "GLSL.std.450");
    spv_op(&c->sec_entry, SpvOpMemoryModel, 3);
    spv_put(&c->sec_entry, SpvAddressingModelLogical); spv_put(&c->sec_entry, SpvMemoryModelGLSL450);
    spv_op(&c->sec_entry, SpvOpEntryPoint, 6);
    spv_put(&c->sec_entry, SpvExecutionModelGLCompute); spv_put(&c->sec_entry, main);
    spv_put(&c->sec_entry, 0x6e69616du); spv_put(&c->sec_entry, 0); spv_put(&c->sec_entry, local);
    spv_op(&c->sec_entry, SpvOpExecutionMode, 6);
    spv_put(&c->sec_entry, main); spv_put(&c->sec_entry, SpvExecutionModeLocalSize);
    spv_put(&c->sec_entry, 64); spv_put(&c->sec_entry, 1); spv_put(&c->sec_entry, 1);
    spv_op(&header, SpvOpFunction, 5);
    spv_put(&header, c->t_void); spv_put(&header, main); spv_put(&header, 0); spv_put(&header, c->t_fn_void);
    spv_op(&header, SpvOpLabel, 2); spv_put(&header, alloc_id(c));

    sections[0] = &c->sec_caps; sections[1] = &c->sec_entry; sections[2] = &c->sec_decor;
    sections[3] = &c->sec_types; sections[4] = &c->sec_locals; sections[5] = &c->sec_body;
    total = 5 + header.count;
    for (i = 0; i < ARRAY_SIZE(sections); ++i) total += sections[i]->count;
    if ((words = HeapAlloc(GetProcessHeap(), 0, total * sizeof(*words))))
    {
        words[0] = 0x07230203u; words[1] = 0x00010300u; words[2] = 0x58534331u;
        words[3] = c->next_id; words[4] = 0;
        pos = 5;
        for (i = 0; i < ARRAY_SIZE(sections); ++i)
        {
            if (i == 4)
            {
                memcpy(words + pos, header.data, header.count * sizeof(*words));
                pos += header.count;
            }
            memcpy(words + pos, sections[i]->data, sections[i]->count * sizeof(*words));
            pos += sections[i]->count;
        }
        out->words = words;
        out->word_count = pos;
    }
    spv_buf_free(&header);
    spv_buf_free(&c->sec_caps); spv_buf_free(&c->sec_entry); spv_buf_free(&c->sec_decor);
    spv_buf_free(&c->sec_types); spv_buf_free(&c->sec_locals); spv_buf_free(&c->sec_body);
    HeapFree(GetProcessHeap(), 0, c);
    return out->words != NULL;
}

bool xs_spirv_build_indirect_job_cs(struct xs_spirv_result *out, bool two_sources)
{
    return ic_build_cs(out, two_sources ? IC_INDIRECT_TWO_SOURCE_JOB : IC_INDIRECT_JOB);
}

bool xs_spirv_build_detile_cs(struct xs_spirv_result *out)
{
    return ic_build_cs(out, IC_DETILE);
}

bool xs_spirv_build_sparse_scatter_cs(struct xs_spirv_result *out)
{
    return ic_build_cs(out, IC_SPARSE_SCATTER);
}

bool xs_spirv_build_watch_scatter_cs(struct xs_spirv_result *out, bool vector, bool pairs)
{
    return ic_build_cs(out, !vector ? IC_WATCH_SCATTER : pairs ? IC_WATCH_VECTOR_PAIR_SCATTER : IC_WATCH_VECTOR_SCATTER);
}

/* ============================================================================
 * Minimal SPIR-V VS + PS for copying a depth-plane UAV color twin into a
 * combined depth-stencil texture's depth plane (e.g. R16_UNORM -> D24_UNORM_S8).
 * ============================================================================ */

bool xs_spirv_build_depth_plane_vs(struct xs_spirv_result *out)
{
    struct ic_builder *b;
    UINT32 t_void, t_fn, t_i32, t_f32, t_v4f32, t_ptr_in_i32, t_ptr_out_v4f32;
    UINT32 c_u1, c_f0, c_f1, c_f4;
    UINT32 var_vid, var_pos, main_fn, lbl_entry;
    UINT32 vid_i, vid_u, bx, by, by1, fx, fy, sx, sy, px, py, pos_v;
    UINT32 total_words, *words, pos = 0;

    if (!out) return false;
    memset(out, 0, sizeof(*out));

    b = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*b));
    if (!b) return false;
    b->next_id = 1;

    spv_op(&b->sec_caps, SpvOpCapability, 2);
    spv_put(&b->sec_caps, SpvCapabilityShader);

    t_void = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeVoid, 2); spv_put(&b->sec_types, t_void);

    t_fn = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeFunction, 3); spv_put(&b->sec_types, t_fn); spv_put(&b->sec_types, t_void);

    t_i32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeInt, 4); spv_put(&b->sec_types, t_i32); spv_put(&b->sec_types, 32u); spv_put(&b->sec_types, 1u);

    b->t_u32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeInt, 4); spv_put(&b->sec_types, b->t_u32); spv_put(&b->sec_types, 32u); spv_put(&b->sec_types, 0u);

    t_f32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeFloat, 3); spv_put(&b->sec_types, t_f32); spv_put(&b->sec_types, 32u);

    t_v4f32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeVector, 4); spv_put(&b->sec_types, t_v4f32); spv_put(&b->sec_types, t_f32); spv_put(&b->sec_types, 4u);

    t_ptr_in_i32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_in_i32); spv_put(&b->sec_types, SpvStorageClassInput); spv_put(&b->sec_types, t_i32);

    t_ptr_out_v4f32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_out_v4f32); spv_put(&b->sec_types, SpvStorageClassOutput); spv_put(&b->sec_types, t_v4f32);

    c_u1 = ic_const_u32(b, 1u);
    c_f0 = ic_id(b); spv_op(&b->sec_types, SpvOpConstant, 4); spv_put(&b->sec_types, t_f32); spv_put(&b->sec_types, c_f0); spv_put(&b->sec_types, 0x00000000u);
    c_f1 = ic_id(b); spv_op(&b->sec_types, SpvOpConstant, 4); spv_put(&b->sec_types, t_f32); spv_put(&b->sec_types, c_f1); spv_put(&b->sec_types, 0x3f800000u);
    c_f4 = ic_id(b); spv_op(&b->sec_types, SpvOpConstant, 4); spv_put(&b->sec_types, t_f32); spv_put(&b->sec_types, c_f4); spv_put(&b->sec_types, 0x40800000u);

    var_vid = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_in_i32); spv_put(&b->sec_types, var_vid); spv_put(&b->sec_types, SpvStorageClassInput);
    spv_op(&b->sec_decor, SpvOpDecorate, 4);
    spv_put(&b->sec_decor, var_vid); spv_put(&b->sec_decor, SpvDecorationBuiltIn); spv_put(&b->sec_decor, SpvBuiltInVertexIndex);

    var_pos = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_out_v4f32); spv_put(&b->sec_types, var_pos); spv_put(&b->sec_types, SpvStorageClassOutput);
    spv_op(&b->sec_decor, SpvOpDecorate, 4);
    spv_put(&b->sec_decor, var_pos); spv_put(&b->sec_decor, SpvDecorationBuiltIn); spv_put(&b->sec_decor, SpvBuiltInPosition);

    main_fn = ic_id(b);
    lbl_entry = ic_id(b);

    spv_op(&b->sec_body, SpvOpFunction, 5);
    spv_put(&b->sec_body, t_void); spv_put(&b->sec_body, main_fn); spv_put(&b->sec_body, SpvFunctionControlMaskNone); spv_put(&b->sec_body, t_fn);
    ic_label(b, lbl_entry);

    vid_i = ic_load_var(b, t_i32, var_vid);
    vid_u = ic_id(b); spv_op(&b->sec_body, SpvOpBitcast, 4); spv_put(&b->sec_body, b->t_u32); spv_put(&b->sec_body, vid_u); spv_put(&b->sec_body, vid_i);
    bx  = ic_op2(b, SpvOpBitwiseAnd, b->t_u32, vid_u, c_u1);
    by  = ic_op2(b, SpvOpShiftRightLogical, b->t_u32, vid_u, c_u1);
    by1 = ic_op2(b, SpvOpBitwiseAnd, b->t_u32, by, c_u1);
    fx = ic_id(b); spv_op(&b->sec_body, SpvOpConvertUToF, 4); spv_put(&b->sec_body, t_f32); spv_put(&b->sec_body, fx); spv_put(&b->sec_body, bx);
    fy = ic_id(b); spv_op(&b->sec_body, SpvOpConvertUToF, 4); spv_put(&b->sec_body, t_f32); spv_put(&b->sec_body, fy); spv_put(&b->sec_body, by1);
    sx = ic_op2(b, SpvOpFMul, t_f32, fx, c_f4);
    sy = ic_op2(b, SpvOpFMul, t_f32, fy, c_f4);
    px = ic_op2(b, SpvOpFSub, t_f32, sx, c_f1);
    py = ic_op2(b, SpvOpFSub, t_f32, sy, c_f1);

    pos_v = ic_id(b);
    spv_op(&b->sec_body, SpvOpCompositeConstruct, 7);
    spv_put(&b->sec_body, t_v4f32); spv_put(&b->sec_body, pos_v);
    spv_put(&b->sec_body, px); spv_put(&b->sec_body, py); spv_put(&b->sec_body, c_f0); spv_put(&b->sec_body, c_f1);
    ic_store_var(b, var_pos, pos_v);

    spv_op(&b->sec_body, SpvOpReturn, 1);
    spv_op(&b->sec_body, SpvOpFunctionEnd, 1);

    spv_op(&b->sec_entry, SpvOpMemoryModel, 3);
    spv_put(&b->sec_entry, SpvAddressingModelLogical);
    spv_put(&b->sec_entry, SpvMemoryModelGLSL450);

    spv_op(&b->sec_entry, SpvOpEntryPoint, 7);
    spv_put(&b->sec_entry, SpvExecutionModelVertex);
    spv_put(&b->sec_entry, main_fn);
    spv_put(&b->sec_entry, 0x6e69616du); /* "main" */
    spv_put(&b->sec_entry, 0x00000000u);
    spv_put(&b->sec_entry, var_vid);
    spv_put(&b->sec_entry, var_pos);

    total_words = 5u + b->sec_caps.count + b->sec_entry.count + b->sec_decor.count + b->sec_types.count + b->sec_body.count;
    words = HeapAlloc(GetProcessHeap(), 0, total_words * sizeof(UINT32));
    if (words)
    {
        words[pos++] = 0x07230203u;
        words[pos++] = 0x00010300u;
        words[pos++] = 0x58534331u;
        words[pos++] = b->next_id;
        words[pos++] = 0u;
        if (b->sec_caps.count)  { memcpy(words + pos, b->sec_caps.data,  b->sec_caps.count * 4);  pos += b->sec_caps.count; }
        if (b->sec_entry.count) { memcpy(words + pos, b->sec_entry.data, b->sec_entry.count * 4); pos += b->sec_entry.count; }
        if (b->sec_decor.count) { memcpy(words + pos, b->sec_decor.data, b->sec_decor.count * 4); pos += b->sec_decor.count; }
        if (b->sec_types.count) { memcpy(words + pos, b->sec_types.data, b->sec_types.count * 4); pos += b->sec_types.count; }
        if (b->sec_body.count)  { memcpy(words + pos, b->sec_body.data,  b->sec_body.count * 4);  pos += b->sec_body.count; }
        out->words = words;
        out->word_count = pos;
    }

    spv_buf_free(&b->sec_caps);
    spv_buf_free(&b->sec_entry);
    spv_buf_free(&b->sec_decor);
    spv_buf_free(&b->sec_types);
    spv_buf_free(&b->sec_body);
    HeapFree(GetProcessHeap(), 0, b);
    return out->words != NULL;
}

bool xs_spirv_build_depth_plane_ps(bool is_u16, struct xs_spirv_result *out)
{
    struct ic_builder *b;
    UINT32 t_void, t_fn, t_i32, t_f32, t_v3i32, t_v4f32, t_v4u32 = 0;
    UINT32 t_img, t_img_arr, t_ptr_uc_arr, t_ptr_uc_img;
    UINT32 t_pc_struct, t_ptr_pc_struct, t_ptr_pc_u32;
    UINT32 t_ptr_in_v4f32, t_ptr_out_f32;
    UINT32 c_u0, c_i0, c_scale = 0;
    UINT32 var_fc, var_depth, var_pc, var_heap, main_fn, lbl_entry;
    UINT32 p_slot, slot, p_img, img, fc, fcx, fcy, ix, iy, coord, texel, depth_val;
    UINT32 total_words, *words, pos = 0;

    if (!out) return false;
    memset(out, 0, sizeof(*out));

    b = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*b));
    if (!b) return false;
    b->next_id = 1;

    spv_op(&b->sec_caps, SpvOpCapability, 2);
    spv_put(&b->sec_caps, SpvCapabilityShader);
    spv_op(&b->sec_caps, SpvOpCapability, 2);
    spv_put(&b->sec_caps, SpvCapabilityRuntimeDescriptorArray);
    spv_op_str(&b->sec_caps, SpvOpExtension, 0, NULL, "SPV_EXT_descriptor_indexing");

    t_void = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeVoid, 2); spv_put(&b->sec_types, t_void);

    t_fn = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeFunction, 3); spv_put(&b->sec_types, t_fn); spv_put(&b->sec_types, t_void);

    t_i32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeInt, 4); spv_put(&b->sec_types, t_i32); spv_put(&b->sec_types, 32u); spv_put(&b->sec_types, 1u);

    b->t_u32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeInt, 4); spv_put(&b->sec_types, b->t_u32); spv_put(&b->sec_types, 32u); spv_put(&b->sec_types, 0u);

    t_f32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeFloat, 3); spv_put(&b->sec_types, t_f32); spv_put(&b->sec_types, 32u);

    t_v3i32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeVector, 4); spv_put(&b->sec_types, t_v3i32); spv_put(&b->sec_types, t_i32); spv_put(&b->sec_types, 3u);

    t_v4f32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeVector, 4); spv_put(&b->sec_types, t_v4f32); spv_put(&b->sec_types, t_f32); spv_put(&b->sec_types, 4u);

    if (is_u16)
    {
        t_v4u32 = ic_id(b);
        spv_op(&b->sec_types, SpvOpTypeVector, 4); spv_put(&b->sec_types, t_v4u32); spv_put(&b->sec_types, b->t_u32); spv_put(&b->sec_types, 4u);
    }

    t_img = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeImage, 9);
    spv_put(&b->sec_types, t_img);
    spv_put(&b->sec_types, is_u16 ? b->t_u32 : t_f32);
    spv_put(&b->sec_types, SpvDim2D);
    spv_put(&b->sec_types, 0u); /* Depth = 0 */
    spv_put(&b->sec_types, 1u); /* Arrayed = 1 (Texture2DArray) */
    spv_put(&b->sec_types, 0u); /* MS = 0 */
    spv_put(&b->sec_types, 1u); /* Sampled = 1 (SRV) */
    spv_put(&b->sec_types, SpvImageFormatUnknown);

    t_img_arr = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeRuntimeArray, 3);
    spv_put(&b->sec_types, t_img_arr); spv_put(&b->sec_types, t_img);

    t_ptr_uc_arr = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_uc_arr); spv_put(&b->sec_types, SpvStorageClassUniformConstant); spv_put(&b->sec_types, t_img_arr);

    t_ptr_uc_img = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_uc_img); spv_put(&b->sec_types, SpvStorageClassUniformConstant); spv_put(&b->sec_types, t_img);

    t_pc_struct = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypeStruct, 3);
    spv_put(&b->sec_types, t_pc_struct); spv_put(&b->sec_types, b->t_u32);
    spv_op(&b->sec_decor, SpvOpDecorate, 3);
    spv_put(&b->sec_decor, t_pc_struct); spv_put(&b->sec_decor, SpvDecorationBlock);
    spv_op(&b->sec_decor, SpvOpMemberDecorate, 5);
    spv_put(&b->sec_decor, t_pc_struct); spv_put(&b->sec_decor, 0u); spv_put(&b->sec_decor, SpvDecorationOffset); spv_put(&b->sec_decor, 0u);

    t_ptr_pc_struct = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_pc_struct); spv_put(&b->sec_types, SpvStorageClassPushConstant); spv_put(&b->sec_types, t_pc_struct);

    t_ptr_pc_u32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_pc_u32); spv_put(&b->sec_types, SpvStorageClassPushConstant); spv_put(&b->sec_types, b->t_u32);

    t_ptr_in_v4f32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_in_v4f32); spv_put(&b->sec_types, SpvStorageClassInput); spv_put(&b->sec_types, t_v4f32);

    t_ptr_out_f32 = ic_id(b);
    spv_op(&b->sec_types, SpvOpTypePointer, 4);
    spv_put(&b->sec_types, t_ptr_out_f32); spv_put(&b->sec_types, SpvStorageClassOutput); spv_put(&b->sec_types, t_f32);

    c_u0 = ic_const_u32(b, 0u);
    c_i0 = ic_id(b); spv_op(&b->sec_types, SpvOpConstant, 4); spv_put(&b->sec_types, t_i32); spv_put(&b->sec_types, c_i0); spv_put(&b->sec_types, 0u);
    if (is_u16)
    {
        /* Exact IEEE754 float 1.0f / 65535.0f (0x37800080) for D16_UNORM -> D24_UNORM exact step match */
        c_scale = ic_id(b);
        spv_op(&b->sec_types, SpvOpConstant, 4);
        spv_put(&b->sec_types, t_f32); spv_put(&b->sec_types, c_scale); spv_put(&b->sec_types, 0x37800080u);
    }

    var_fc = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_in_v4f32); spv_put(&b->sec_types, var_fc); spv_put(&b->sec_types, SpvStorageClassInput);
    spv_op(&b->sec_decor, SpvOpDecorate, 4);
    spv_put(&b->sec_decor, var_fc); spv_put(&b->sec_decor, SpvDecorationBuiltIn); spv_put(&b->sec_decor, SpvBuiltInFragCoord);

    var_depth = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_out_f32); spv_put(&b->sec_types, var_depth); spv_put(&b->sec_types, SpvStorageClassOutput);
    spv_op(&b->sec_decor, SpvOpDecorate, 4);
    spv_put(&b->sec_decor, var_depth); spv_put(&b->sec_decor, SpvDecorationBuiltIn); spv_put(&b->sec_decor, SpvBuiltInFragDepth);

    var_pc = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_pc_struct); spv_put(&b->sec_types, var_pc); spv_put(&b->sec_types, SpvStorageClassPushConstant);

    var_heap = ic_id(b);
    spv_op(&b->sec_types, SpvOpVariable, 4);
    spv_put(&b->sec_types, t_ptr_uc_arr); spv_put(&b->sec_types, var_heap); spv_put(&b->sec_types, SpvStorageClassUniformConstant);
    /* vkd3d mutable CBV/SRV/UAV descriptor heap is at set = vk_set_count(0) + 2, binding = 0 */
    spv_op(&b->sec_decor, SpvOpDecorate, 4);
    spv_put(&b->sec_decor, var_heap); spv_put(&b->sec_decor, SpvDecorationDescriptorSet); spv_put(&b->sec_decor, 2u);
    spv_op(&b->sec_decor, SpvOpDecorate, 4);
    spv_put(&b->sec_decor, var_heap); spv_put(&b->sec_decor, SpvDecorationBinding); spv_put(&b->sec_decor, 0u);

    main_fn = ic_id(b);
    lbl_entry = ic_id(b);

    spv_op(&b->sec_body, SpvOpFunction, 5);
    spv_put(&b->sec_body, t_void); spv_put(&b->sec_body, main_fn); spv_put(&b->sec_body, SpvFunctionControlMaskNone); spv_put(&b->sec_body, t_fn);
    ic_label(b, lbl_entry);

    p_slot = ic_id(b);
    spv_op(&b->sec_body, SpvOpAccessChain, 5);
    spv_put(&b->sec_body, t_ptr_pc_u32); spv_put(&b->sec_body, p_slot); spv_put(&b->sec_body, var_pc); spv_put(&b->sec_body, c_u0);
    slot = ic_load_var(b, b->t_u32, p_slot);

    p_img = ic_id(b);
    spv_op(&b->sec_body, SpvOpAccessChain, 5);
    spv_put(&b->sec_body, t_ptr_uc_img); spv_put(&b->sec_body, p_img); spv_put(&b->sec_body, var_heap); spv_put(&b->sec_body, slot);
    img = ic_load_var(b, t_img, p_img);

    fc = ic_load_var(b, t_v4f32, var_fc);
    fcx = ic_id(b); spv_op(&b->sec_body, SpvOpCompositeExtract, 5); spv_put(&b->sec_body, t_f32); spv_put(&b->sec_body, fcx); spv_put(&b->sec_body, fc); spv_put(&b->sec_body, 0u);
    fcy = ic_id(b); spv_op(&b->sec_body, SpvOpCompositeExtract, 5); spv_put(&b->sec_body, t_f32); spv_put(&b->sec_body, fcy); spv_put(&b->sec_body, fc); spv_put(&b->sec_body, 1u);
    ix = ic_id(b); spv_op(&b->sec_body, SpvOpConvertFToS, 4); spv_put(&b->sec_body, t_i32); spv_put(&b->sec_body, ix); spv_put(&b->sec_body, fcx);
    iy = ic_id(b); spv_op(&b->sec_body, SpvOpConvertFToS, 4); spv_put(&b->sec_body, t_i32); spv_put(&b->sec_body, iy); spv_put(&b->sec_body, fcy);

    coord = ic_id(b);
    spv_op(&b->sec_body, SpvOpCompositeConstruct, 6);
    spv_put(&b->sec_body, t_v3i32); spv_put(&b->sec_body, coord);
    spv_put(&b->sec_body, ix); spv_put(&b->sec_body, iy); spv_put(&b->sec_body, c_i0);

    texel = ic_id(b);
    spv_op(&b->sec_body, SpvOpImageFetch, 7);
    spv_put(&b->sec_body, is_u16 ? t_v4u32 : t_v4f32);
    spv_put(&b->sec_body, texel);
    spv_put(&b->sec_body, img);
    spv_put(&b->sec_body, coord);
    spv_put(&b->sec_body, SpvImageOperandsLodMask);
    spv_put(&b->sec_body, c_i0);

    if (is_u16)
    {
        UINT32 u0 = ic_id(b), uf = ic_id(b);
        spv_op(&b->sec_body, SpvOpCompositeExtract, 5); spv_put(&b->sec_body, b->t_u32); spv_put(&b->sec_body, u0); spv_put(&b->sec_body, texel); spv_put(&b->sec_body, 0u);
        spv_op(&b->sec_body, SpvOpConvertUToF, 4); spv_put(&b->sec_body, t_f32); spv_put(&b->sec_body, uf); spv_put(&b->sec_body, u0);
        depth_val = ic_op2(b, SpvOpFMul, t_f32, uf, c_scale);
    }
    else
    {
        depth_val = ic_id(b);
        spv_op(&b->sec_body, SpvOpCompositeExtract, 5); spv_put(&b->sec_body, t_f32); spv_put(&b->sec_body, depth_val); spv_put(&b->sec_body, texel); spv_put(&b->sec_body, 0u);
    }

    ic_store_var(b, var_depth, depth_val);
    spv_op(&b->sec_body, SpvOpReturn, 1);
    spv_op(&b->sec_body, SpvOpFunctionEnd, 1);

    spv_op(&b->sec_entry, SpvOpMemoryModel, 3);
    spv_put(&b->sec_entry, SpvAddressingModelLogical);
    spv_put(&b->sec_entry, SpvMemoryModelGLSL450);

    spv_op(&b->sec_entry, SpvOpEntryPoint, 7);
    spv_put(&b->sec_entry, SpvExecutionModelFragment);
    spv_put(&b->sec_entry, main_fn);
    spv_put(&b->sec_entry, 0x6e69616du); /* "main" */
    spv_put(&b->sec_entry, 0x00000000u);
    spv_put(&b->sec_entry, var_fc);
    spv_put(&b->sec_entry, var_depth);

    spv_op(&b->sec_entry, SpvOpExecutionMode, 3);
    spv_put(&b->sec_entry, main_fn); spv_put(&b->sec_entry, SpvExecutionModeOriginUpperLeft);
    spv_op(&b->sec_entry, SpvOpExecutionMode, 3);
    spv_put(&b->sec_entry, main_fn); spv_put(&b->sec_entry, SpvExecutionModeDepthReplacing);

    total_words = 5u + b->sec_caps.count + b->sec_entry.count + b->sec_decor.count + b->sec_types.count + b->sec_body.count;
    words = HeapAlloc(GetProcessHeap(), 0, total_words * sizeof(UINT32));
    if (words)
    {
        words[pos++] = 0x07230203u;
        words[pos++] = 0x00010300u;
        words[pos++] = 0x58534331u;
        words[pos++] = b->next_id;
        words[pos++] = 0u;
        if (b->sec_caps.count)  { memcpy(words + pos, b->sec_caps.data,  b->sec_caps.count * 4);  pos += b->sec_caps.count; }
        if (b->sec_entry.count) { memcpy(words + pos, b->sec_entry.data, b->sec_entry.count * 4); pos += b->sec_entry.count; }
        if (b->sec_decor.count) { memcpy(words + pos, b->sec_decor.data, b->sec_decor.count * 4); pos += b->sec_decor.count; }
        if (b->sec_types.count) { memcpy(words + pos, b->sec_types.data, b->sec_types.count * 4); pos += b->sec_types.count; }
        if (b->sec_body.count)  { memcpy(words + pos, b->sec_body.data,  b->sec_body.count * 4);  pos += b->sec_body.count; }
        out->words = words;
        out->word_count = pos;
    }

    spv_buf_free(&b->sec_caps);
    spv_buf_free(&b->sec_entry);
    spv_buf_free(&b->sec_decor);
    spv_buf_free(&b->sec_types);
    spv_buf_free(&b->sec_body);
    HeapFree(GetProcessHeap(), 0, b);
    return out->words != NULL;
}

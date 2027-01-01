/*
 * Xbox Series X|S Scarlett Pure-C In-Tree SPIR-V SSA Optimizer
 *
 * Operates on assembled SPIR-V 1.3/1.4 modules produced by shader_spirv.c:
 *   1. CFG construction, Cooper-Harvey-Kennedy dominator tree & Euler tour
 *   2. Pruned SSA promotion (mem2reg) of non-address-taken Function variables
 *   3. Exact integer/bitwise/bool/bitcast/select/composite simplification
 *   4. Scoped dominator-tree GVN/CSE + branch-fact propagation (FACTS)
 *   5. Structured-safe natural-loop LICM for pure ALU & immutable metadata/CBV loads
 *   6. Structured-safe constant branch folding, block merging, mark-sweep DCE
 *      (including dead globals/functions/decorations) and dense ID compaction
 *
 * Preserves 100% bit-exact RDNA2 semantics: never folds/reassociates FP ops,
 * never strips SignedZeroInfNanPreserve / DenormPreserve / NoContraction on
 * live ops, never treats OpSpecConstant as constant, and never speculates
 * subgroup, derivative, barrier, or writable-memory operations.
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
#include <string.h>
#include <stdlib.h>

/* ============================================================================
 * SPIR-V Opcode Constants & Operand Introspection
 * ============================================================================ */

enum
{
    OP_Extension               = 10,
    OP_ExtInstImport           = 11,
    OP_ExtInst                 = 12,
    OP_MemoryModel             = 14,
    OP_EntryPoint              = 15,
    OP_ExecutionMode           = 16,
    OP_Capability              = 17,
    OP_TypeVoid                = 19,
    OP_TypeBool                = 20,
    OP_TypeInt                 = 21,
    OP_TypeFloat               = 22,
    OP_TypeVector              = 23,
    OP_TypeMatrix              = 24,
    OP_TypeImage               = 25,
    OP_TypeSampler             = 26,
    OP_TypeSampledImage        = 27,
    OP_TypeArray               = 28,
    OP_TypeRuntimeArray        = 29,
    OP_TypeStruct              = 30,
    OP_TypePointer             = 32,
    OP_TypeFunction            = 33,
    OP_ConstantTrue            = 41,
    OP_ConstantFalse           = 42,
    OP_Constant                = 43,
    OP_ConstantComposite       = 44,
    OP_ConstantNull            = 46,
    OP_Undef                   = 1,
    OP_SpecConstantTrue        = 48,
    OP_SpecConstantFalse       = 49,
    OP_SpecConstant            = 50,
    OP_SpecConstantComposite   = 51,
    OP_Function                = 54,
    OP_FunctionParameter       = 55,
    OP_FunctionEnd             = 56,
    OP_FunctionCall            = 57,
    OP_Variable                = 59,
    OP_ImageTexelPointer       = 60,
    OP_Load                    = 61,
    OP_Store                   = 62,
    OP_AccessChain             = 65,
    OP_ArrayLength             = 68,
    OP_Decorate                = 71,
    OP_MemberDecorate          = 72,
    OP_VectorExtractDynamic    = 77,
    OP_VectorInsertDynamic     = 78,
    OP_VectorShuffle           = 79,
    OP_CompositeConstruct      = 80,
    OP_CompositeExtract        = 81,
    OP_CompositeInsert         = 82,
    OP_CopyObject              = 83,
    OP_SampledImage            = 86,
    OP_ImageSampleImplicitLod  = 87,
    OP_ImageSampleExplicitLod  = 88,
    OP_ImageSampleDrefImplicit = 89,
    OP_ImageSampleDrefExplicit = 90,
    OP_ImageSampleProjImplicit = 91,
    OP_ImageSampleProjExplicit = 92,
    OP_ImageFetch              = 95,
    OP_ImageGather             = 96,
    OP_ImageDrefGather         = 97,
    OP_ImageRead               = 98,
    OP_ImageWrite              = 99,
    OP_Image                   = 100,
    OP_ImageQuerySizeLod       = 103,
    OP_ImageQuerySize          = 104,
    OP_ImageQueryLod           = 105,
    OP_ImageQueryLevels        = 106,
    OP_ImageQuerySamples       = 107,
    OP_ConvertFToU             = 109,
    OP_ConvertFToS             = 110,
    OP_ConvertSToF             = 111,
    OP_ConvertUToF             = 112,
    OP_UConvert                = 113,
    OP_SConvert                = 114,
    OP_FConvert                = 115,
    OP_QuantizeToF16           = 116,
    OP_Bitcast                 = 124,
    OP_SNegate                 = 126,
    OP_FNegate                 = 127,
    OP_IAdd                    = 128,
    OP_FAdd                    = 129,
    OP_ISub                    = 130,
    OP_FSub                    = 131,
    OP_IMul                    = 132,
    OP_FMul                    = 133,
    OP_UDiv                    = 134,
    OP_SDiv                    = 135,
    OP_FDiv                    = 136,
    OP_UMod                    = 137,
    OP_SRem                    = 138,
    OP_SMod                    = 139,
    OP_FRem                    = 140,
    OP_FMod                    = 141,
    OP_IAddCarry               = 149,
    OP_ISubBorrow              = 150,
    OP_UMulExtended            = 151,
    OP_SMulExtended            = 152,
    OP_Any                     = 154,
    OP_All                     = 155,
    OP_IsNan                   = 156,
    OP_IsInf                   = 157,
    OP_Ordered                 = 162,
    OP_Unordered               = 163,
    OP_LogicalEqual            = 164,
    OP_LogicalNotEqual         = 165,
    OP_LogicalOr               = 166,
    OP_LogicalAnd              = 167,
    OP_LogicalNot              = 168,
    OP_Select                  = 169,
    OP_IEqual                  = 170,
    OP_INotEqual               = 171,
    OP_UGreaterThan            = 172,
    OP_SGreaterThan            = 173,
    OP_UGreaterThanEqual       = 174,
    OP_SGreaterThanEqual       = 175,
    OP_ULessThan               = 176,
    OP_SLessThan               = 177,
    OP_ULessThanEqual          = 178,
    OP_SLessThanEqual          = 179,
    OP_FOrdEqual               = 180,
    OP_FUnordEqual             = 181,
    OP_FOrdNotEqual            = 182,
    OP_FUnordNotEqual          = 183,
    OP_FOrdLessThan            = 184,
    OP_FUnordLessThan          = 185,
    OP_FOrdGreaterThan         = 186,
    OP_FUnordGreaterThan       = 187,
    OP_FOrdLessThanEqual       = 188,
    OP_FUnordLessThanEqual     = 189,
    OP_FOrdGreaterThanEqual    = 190,
    OP_FUnordGreaterThanEqual  = 191,
    OP_ShiftRightLogical       = 194,
    OP_ShiftRightArithmetic    = 195,
    OP_ShiftLeftLogical        = 196,
    OP_BitwiseOr               = 197,
    OP_BitwiseXor              = 198,
    OP_BitwiseAnd              = 199,
    OP_Not                     = 200,
    OP_BitFieldInsert          = 201,
    OP_BitFieldSExtract        = 202,
    OP_BitFieldUExtract        = 203,
    OP_BitReverse              = 204,
    OP_BitCount                = 205,
    OP_DPdx                    = 207,
    OP_DPdy                    = 208,
    OP_Fwidth                  = 209,
    OP_DPdxFine                = 210,
    OP_DPdyFine                = 211,
    OP_FwidthFine              = 212,
    OP_DPdxCoarse              = 213,
    OP_DPdyCoarse              = 214,
    OP_FwidthCoarse            = 215,
    OP_ControlBarrier          = 224,
    OP_MemoryBarrier           = 225,
    OP_AtomicLoad              = 227,
    OP_AtomicStore             = 228,
    OP_AtomicExchange          = 229,
    OP_AtomicCompareExchange   = 230,
    OP_AtomicIAdd              = 234,
    OP_AtomicISub              = 235,
    OP_AtomicSMin              = 236,
    OP_AtomicUMin              = 237,
    OP_AtomicSMax              = 238,
    OP_AtomicUMax              = 239,
    OP_AtomicAnd               = 240,
    OP_AtomicOr                = 241,
    OP_AtomicXor               = 242,
    OP_Phi                     = 245,
    OP_LoopMerge               = 246,
    OP_SelectionMerge          = 247,
    OP_Label                   = 248,
    OP_Branch                  = 249,
    OP_BranchConditional       = 250,
    OP_Switch                  = 251,
    OP_Kill                    = 252,
    OP_Return                  = 253,
    OP_ReturnValue             = 254,
    OP_Unreachable             = 255,
    OP_ExecutionModeId         = 331,
    OP_GroupNonUniformAll      = 334,
    OP_GroupNonUniformAny      = 335,
    OP_GroupNonUniformBroadcast = 337,
    OP_GroupNonUniformBroadcastFirst = 338,
    OP_GroupNonUniformBallot   = 339,
    OP_GroupNonUniformInverseBallot = 340,
    OP_GroupNonUniformBallotBitExtract = 341,
    OP_GroupNonUniformBallotBitCount = 342,
    OP_GroupNonUniformBallotFindLSB = 343,
    OP_GroupNonUniformBallotFindMSB = 344,
    OP_GroupNonUniformShuffle  = 345,
    OP_GroupNonUniformShuffleXor = 346,
    OP_GroupNonUniformShuffleUp = 347,
    OP_GroupNonUniformShuffleDown = 348,
    OP_GroupNonUniformQuadBroadcast = 365,
    OP_GroupNonUniformQuadSwap = 366,
    OP_SubgroupAllKHR          = 4428,
    OP_SubgroupAnyKHR          = 4429,
    OP_TypeRayQueryKHR         = 4472,
    OP_RayQueryInitializeKHR   = 4473,
    OP_RayQueryTerminateKHR    = 4474,
    OP_RayQueryGenerateIntersectionKHR = 4475,
    OP_RayQueryConfirmIntersectionKHR = 4476,
    OP_RayQueryProceedKHR      = 4477,
    OP_EmitMeshTasksEXT        = 5294,
    OP_SetMeshOutputsEXT       = 5295,
    OP_TypeAccelerationStructureKHR = 5341,
    OP_DemoteToHelperInvocation = 5380,

    /* GLSL.std.450 opcodes we fold (verified against GLSL.std.450.h) */
    GLSL_SAbs      = 5,
    GLSL_UMin      = 38,
    GLSL_SMin      = 39,
    GLSL_UMax      = 41,
    GLSL_SMax      = 42,
    GLSL_UClamp    = 44,
    GLSL_SClamp    = 45,
    GLSL_FindILsb  = 73,
    GLSL_FindSMsb  = 74,
    GLSL_FindUMsb  = 75,

    /* Storage classes */
    SC_UniformConstant = 0,
    SC_Input           = 1,
    SC_Uniform         = 2,
    SC_Output          = 3,
    SC_Workgroup       = 4,
    SC_Private         = 6,
    SC_Function        = 7,
    SC_PushConstant    = 9,
    SC_Image           = 11,
    SC_StorageBuffer   = 12,
    SC_PhysicalStorageBuffer = 5349,

    /* Decorations */
    DEC_SpecId         = 1,
    DEC_BuiltIn        = 11,
    DEC_Coherent       = 23,
    DEC_NonWritable    = 24,
    DEC_NoContraction  = 42,
    DEC_NonUniform     = 5300,
};

/* Subgroup-wide vote ops in both their Vulkan 1.1 and SPV_KHR_subgroup_vote forms. */
static bool is_group_vote_op(UINT16 op)
{
    return op == OP_GroupNonUniformAll || op == OP_GroupNonUniformAny
            || op == OP_SubgroupAllKHR || op == OP_SubgroupAnyKHR;
}

/* Changes a ray query object. The query is a variable that no pass looks into: what reads from it (GetIntersection*) is
 * not in any list of what may be merged or moved, so it stays in its place between these, or goes if it isn't used. */
static bool is_ray_query_step(UINT16 op)
{
    return op >= OP_RayQueryInitializeKHR && op <= OP_RayQueryProceedKHR;
}

/* Per-ID metadata flags */
#define IDF_CONST_U32      0x0001u
#define IDF_CONST_I32      0x0002u
#define IDF_CONST_F32      0x0004u
#define IDF_CONST_BOOL     0x0008u
#define IDF_UNDEF          0x0010u
#define IDF_NONUNIFORM     0x0020u
#define IDF_NOCONTRACT     0x0040u
#define IDF_OTHER_DECOR    0x0080u
#define IDF_PURE_META_IMG  0x0100u /* OpLoad of XS_DESC_STRIDE_SLOT / XS_DESC_RAW_METADATA_SLOT */
#define IDF_READONLY_VAR   0x0200u /* Uniform CBV / UniformConstant Sampled==1 / PushConstant / Input */
#define IDF_PURE_FN        0x0400u /* Helper function with no side effects & only pure/immutable loads */
#define IDF_SPEC_CONST     0x0800u
#define IDF_NONWRITABLE_SSBO 0x1000u /* NonWritable StorageBuffer (read-only SRV SSBO) */
#define IDF_UNIFORM_BUILTIN  0x2000u /* WorkgroupId / NumWorkgroups / DrawIndex / BaseVertex / BaseInstance */
#define IDF_WAVE_UNIFORM     0x4000u /* Provably identical across all active invocations in a subgroup */

/* ============================================================================
 * Instruction Layout Helpers (100% Exact ID vs Literal Classification)
 * ============================================================================ */

static void inst_res_layout(UINT16 op, bool *has_type, bool *has_res)
{
    switch (op)
    {
    case OP_Extension:
    case OP_MemoryModel:
    case OP_EntryPoint:
    case OP_ExecutionMode:
    case OP_ExecutionModeId:
    case OP_Capability:
    case OP_FunctionEnd:
    case OP_Store:
    case OP_Decorate:
    case OP_MemberDecorate:
    case OP_ImageWrite:
    case OP_ControlBarrier:
    case OP_MemoryBarrier:
    case OP_AtomicStore:
    case OP_LoopMerge:
    case OP_SelectionMerge:
    case OP_Branch:
    case OP_BranchConditional:
    case OP_Switch:
    case OP_Kill:
    case OP_Return:
    case OP_ReturnValue:
    case OP_Unreachable:
    case OP_EmitMeshTasksEXT:
    case OP_SetMeshOutputsEXT:
    case OP_RayQueryInitializeKHR:
    case OP_RayQueryTerminateKHR:
    case OP_RayQueryGenerateIntersectionKHR:
    case OP_RayQueryConfirmIntersectionKHR:
        *has_type = false;
        *has_res = false;
        return;

    case OP_ExtInstImport:
    case OP_TypeVoid:
    case OP_TypeBool:
    case OP_TypeInt:
    case OP_TypeFloat:
    case OP_TypeVector:
    case OP_TypeMatrix:
    case OP_TypeImage:
    case OP_TypeSampler:
    case OP_TypeSampledImage:
    case OP_TypeArray:
    case OP_TypeRuntimeArray:
    case OP_TypeStruct:
    case OP_TypePointer:
    case OP_TypeFunction:
    case OP_TypeRayQueryKHR:
    case OP_TypeAccelerationStructureKHR:
    case OP_Label:
        *has_type = false;
        *has_res = true;
        return;

    default:
        *has_type = true;
        *has_res = true;
        return;
    }
}

static UINT32 inst_res_id(const UINT32 *w)
{
    UINT16 op = (UINT16)(w[0] & 0xffffu);
    bool ht, hr;
    inst_res_layout(op, &ht, &hr);
    if (!hr) return 0;
    return ht ? w[2] : w[1];
}

static UINT32 inst_res_type(const UINT32 *w)
{
    UINT16 op = (UINT16)(w[0] & 0xffffu);
    bool ht, hr;
    inst_res_layout(op, &ht, &hr);
    return ht ? w[1] : 0;
}

/* Return whether word index k (1 <= k < wc) is an SSA ID operand (NOT result ID, NOT literal).
 * Note: for result-bearing instructions, result type (w[1]) IS also visited when include_res_type=true. */
static bool is_id_operand(const UINT32 *w, UINT32 wc, UINT32 k, bool include_res_type)
{
    UINT16 op = (UINT16)(w[0] & 0xffffu);
    bool ht, hr;

    if (k == 0 || k >= wc) return false;
    inst_res_layout(op, &ht, &hr);
    if (hr)
    {
        if (ht)
        {
            if (k == 1) return include_res_type;
            if (k == 2) return false; /* result ID */
        }
        else
        {
            if (k == 1) return false; /* result ID */
        }
    }

    switch (op)
    {
    case OP_Capability:
    case OP_Extension:
    case OP_ExtInstImport:
    case OP_MemoryModel:
    case OP_TypeVoid:
    case OP_TypeBool:
    case OP_TypeInt:
    case OP_TypeFloat:
    case OP_TypeSampler:
    case OP_ConstantTrue:
    case OP_ConstantFalse:
    case OP_Constant:
    case OP_Undef:
    case OP_SpecConstantTrue:
    case OP_SpecConstantFalse:
    case OP_SpecConstant:
    case OP_FunctionParameter:
    case OP_FunctionEnd:
    case OP_Label:
    case OP_Kill:
    case OP_Return:
    case OP_Unreachable:
        return false;

    case OP_EntryPoint:
    {
        /* w[1]=ExecModel(lit), w[2]=EntryID, w[3..name_end]=string, rest=interface IDs */
        UINT32 pos;
        if (k == 1) return false;
        if (k == 2) return true;
        pos = 3;
        while (pos < wc)
        {
            UINT32 word = w[pos++];
            if (((word & 0xffu) == 0) || (((word >> 8) & 0xffu) == 0)
                    || (((word >> 16) & 0xffu) == 0) || (((word >> 24) & 0xffu) == 0))
                break;
        }
        return k >= pos;
    }

    case OP_ExecutionMode:
        return k == 1;
    case OP_ExecutionModeId:
        return k == 1 || k >= 3;
    case OP_Decorate:
    case OP_MemberDecorate:
        return k == 1;

    case OP_TypeVector:
    case OP_TypeMatrix:
    case OP_TypeImage:
    case OP_TypeSampledImage:
    case OP_TypeRuntimeArray:
        return k == 2;
    case OP_TypeArray:
        return k == 2 || k == 3;
    case OP_TypeStruct:
    case OP_TypeFunction:
        return k >= 2;
    case OP_TypePointer:
        return k == 3;

    case OP_Function:
        return k == 4; /* w[3] is FunctionControl literal */
    case OP_Variable:
        return k == 4; /* w[3] is StorageClass literal; optional w[4] is initializer ID */
    case OP_ExtInst:
        return k == 3 || k >= 5; /* w[4] is ext opcode literal */
    case OP_Load:
        return k == 3; /* w[4..] are MemoryAccess literals */
    case OP_Store:
        return k == 1 || k == 2; /* w[3..] are MemoryAccess literals */
    case OP_VectorExtractDynamic:
    case OP_VectorShuffle:
        return k == 3 || k == 4; /* w[5..] are component literals */
    case OP_CompositeExtract:
        return k == 3; /* w[4..] are index literals */
    case OP_CompositeInsert:
        return k == 3 || k == 4; /* w[5..] are index literals */

    case OP_ImageSampleImplicitLod:
    case OP_ImageSampleExplicitLod:
    case OP_ImageSampleProjImplicit:
    case OP_ImageSampleProjExplicit:
    case OP_ImageFetch:
    case OP_ImageRead:
        return k == 3 || k == 4 || k >= 6; /* w[5] is ImageOperands bitmask literal */
    case OP_ImageSampleDrefImplicit:
    case OP_ImageSampleDrefExplicit:
    case OP_ImageGather:
    case OP_ImageDrefGather:
        return k == 3 || k == 4 || k == 5 || k >= 7; /* w[6] is ImageOperands bitmask literal */
    case OP_ImageWrite:
        return k == 1 || k == 2 || k == 3 || k >= 5; /* w[4] is ImageOperands bitmask literal */

    case OP_LoopMerge:
        return k == 1 || k == 2; /* w[3..] are LoopControl literals */
    case OP_SelectionMerge:
        return k == 1; /* w[2] is SelectionControl literal */
    case OP_Branch:
        return k == 1;
    case OP_BranchConditional:
        return k <= 3; /* w[4..] are optional branch weight literals */
    case OP_Switch:
        return k == 1 || k == 2 || (k >= 4 && ((k & 1u) == 0)); /* (lit, label) pairs from w[3] */
    case OP_ReturnValue:
        return k == 1;

    case OP_GroupNonUniformBallotBitCount:
        return k == 3 || k == 5; /* w[4] is GroupOperation literal */

    default:
        /* All ALU, bitwise, compare, select, bitcast, access chain, phi, atomic,
         * subgroup, composite construct, copy object, mesh output instructions:
         * every word after result_id (or w[1..] if no result) is an SSA ID! */
        return true;
    }
}

/* ============================================================================
 * Arena & Module IR Data Structures
 * ============================================================================ */

struct word_pool
{
    UINT32 *data;
    UINT32  count;
    UINT32  cap;
};

static bool wp_reserve(struct word_pool *p, UINT32 extra)
{
    UINT32 need = p->count + extra;
    UINT32 ncap, *nd;
    if (need <= p->cap) return true;
    ncap = p->cap ? p->cap : 4096u;
    while (ncap < need) ncap *= 2u;
    nd = p->data ? HeapReAlloc(GetProcessHeap(), 0, p->data, ncap * sizeof(UINT32))
                 : HeapAlloc(GetProcessHeap(), 0, ncap * sizeof(UINT32));
    if (!nd) return false;
    p->data = nd;
    p->cap = ncap;
    return true;
}

static UINT32 wp_alloc(struct word_pool *p, const UINT32 *src, UINT32 wc)
{
    UINT32 off = p->count;
    if (!wp_reserve(p, wc)) return UINT32_MAX;
    if (src) memcpy(p->data + off, src, wc * sizeof(UINT32));
    p->count += wc;
    return off;
}

struct opt_inst
{
    UINT16 op;
    UINT16 wc;
    UINT32 w_off;
    INT32  prev;
    INT32  next;
    UINT32 bb;
    UINT8  dead;
};

struct opt_bb
{
    UINT32 label_id;
    INT32  first;
    INT32  last;
    UINT32 pred_off, pred_cnt;
    UINT32 succ_off, succ_cnt;
    UINT32 merge_bb;   /* UINT32_MAX if none */
    UINT32 cont_bb;    /* UINT32_MAX if none */
    UINT32 idom;       /* UINT32_MAX if unreachable */
    UINT32 rpo_idx;    /* UINT32_MAX if unreachable */
    UINT32 dom_in;
    UINT32 dom_out;
    UINT8  is_merge_target;
    UINT8  is_cont_target;
    UINT8  is_loop_hdr;
};

struct opt_fn
{
    UINT32 fn_id;
    UINT32 fn_ctrl;
    UINT32 fn_ret_type;
    UINT32 fn_type;
    UINT32 param_off, param_cnt; /* indices into mod->ginsts or own word pool */
    UINT32 *param_words;
    UINT32  param_wc;

    struct opt_inst *insts;
    UINT32           inst_cnt, inst_cap;
    struct opt_bb   *bbs;
    UINT32           bb_cnt, bb_cap;
    UINT32          *rpo;
    UINT32           rpo_cnt;

    /* Flat edge pools rebuilt on CFG build */
    UINT32 *preds;
    UINT32 *succs;
    UINT32  edge_cap;

    /* Dominator tree children */
    UINT32 *dom_child_head;
    UINT32 *dom_child_next;

    bool is_entry;
    bool is_pure;
    bool only_reads; /* has no effect but the result, which may depend on what is in memory */
    bool has_barrier;
    bool has_mem_write;
    bool is_mul_legacy;
    bool dead;
    UINT8 licm_policy; /* 0 unset, 1 preheader loads, 2 loop-header loads, 3 skip load hoist */
};

struct opt_ginst
{
    UINT16 op;
    UINT16 wc;
    UINT32 w_off;
    UINT8  sec; /* 0=caps/entry/modes, 1=decor, 2=types/consts/vars */
    UINT8  dead;
};

struct spv_mod
{
    UINT32 magic, version, generator, bound, schema;
    UINT32 next_id;
    UINT32 id_cap;

    struct word_pool wp;
    struct opt_ginst *ginsts;
    UINT32            ginst_cnt, ginst_cap;

    struct opt_fn *fns;
    UINT32         fn_cnt, fn_cap;

    UINT32 entry_fn_id;
    UINT32 entry_exec_model;
    UINT32 glsl_ext_id;
    UINT32 var_subgroup_local_id;

    /* Core types discovered from module */
    UINT32 t_bool, t_u32, t_i32, t_f32;
    UINT32 c_true, c_false;

    /* Per-ID metadata arrays (indexed by SSA ID < id_cap) */
    UINT16 *id_flags;
    UINT32 *id_type;
    UINT32 *id_const_val;
    INT32  *id_gdef;      /* index into ginsts, or -1 */
    INT32  *id_fdef_fn;   /* function index, or -1 */
    INT32  *id_fdef_inst; /* index into fn->insts, or -1 */

    /* Open-addressed constant lookup table: (type_id, val) -> const_id */
    struct
    {
        UINT32 tid, val, id;
    } *const_ht;
    UINT32 const_ht_mask;

    /* Per-type OpUndef cache */
    struct
    {
        UINT32 tid, id;
    } undef_cache[16];
    UINT32 undef_cnt;

    /* A module's optimization policy is constant across all rounds and
     * functions. In particular, never query the CRT environment per load
     * or per candidate instruction in nested loop walks. */
    bool dom_loads, ballot_self;
    bool licm, licm_no_loads, licm_force_hdr, licm_auto;
    bool demand, own_bits, full_masks, late_demand;
    bool memory_states;
    bool store_runs, loop_loads, join_ballots;
    bool pass_loads; /* for a mesh shader that doesn't write to memory */
    bool waterfalls, strip_again; /* what is known about helper parameters doesn't hold any more */
};

static bool mod_ensure_id_cap(struct spv_mod *m, UINT32 need)
{
    UINT32 ncap;
    UINT16 *nf;
    UINT32 *nt, *nv;
    INT32 *ng, *nff, *nfi;
    if (need <= m->id_cap) return true;
    ncap = m->id_cap ? m->id_cap : 1024u;
    while (ncap < need) ncap *= 2u;

    nf  = m->id_flags     ? HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_flags,     ncap * sizeof(*nf))
                          : HeapAlloc(GetProcessHeap(),   HEAP_ZERO_MEMORY, ncap * sizeof(*nf));
    nt  = m->id_type      ? HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_type,      ncap * sizeof(*nt))
                          : HeapAlloc(GetProcessHeap(),   HEAP_ZERO_MEMORY, ncap * sizeof(*nt));
    nv  = m->id_const_val ? HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_const_val, ncap * sizeof(*nv))
                          : HeapAlloc(GetProcessHeap(),   HEAP_ZERO_MEMORY, ncap * sizeof(*nv));
    ng  = m->id_gdef      ? HeapReAlloc(GetProcessHeap(), 0, m->id_gdef,      ncap * sizeof(*ng))
                          : HeapAlloc(GetProcessHeap(),   0, ncap * sizeof(*ng));
    nff = m->id_fdef_fn   ? HeapReAlloc(GetProcessHeap(), 0, m->id_fdef_fn,   ncap * sizeof(*nff))
                          : HeapAlloc(GetProcessHeap(),   0, ncap * sizeof(*nff));
    nfi = m->id_fdef_inst ? HeapReAlloc(GetProcessHeap(), 0, m->id_fdef_inst, ncap * sizeof(*nfi))
                          : HeapAlloc(GetProcessHeap(),   0, ncap * sizeof(*nfi));
    if (!nf || !nt || !nv || !ng || !nff || !nfi)
    {
        if (nf)  m->id_flags = nf;
        if (nt)  m->id_type = nt;
        if (nv)  m->id_const_val = nv;
        if (ng)  m->id_gdef = ng;
        if (nff) m->id_fdef_fn = nff;
        if (nfi) m->id_fdef_inst = nfi;
        return false;
    }
    memset(ng + m->id_cap, 0xff, (ncap - m->id_cap) * sizeof(INT32));
    memset(nff + m->id_cap, 0xff, (ncap - m->id_cap) * sizeof(INT32));
    memset(nfi + m->id_cap, 0xff, (ncap - m->id_cap) * sizeof(INT32));
    m->id_flags = nf;
    m->id_type = nt;
    m->id_const_val = nv;
    m->id_gdef = ng;
    m->id_fdef_fn = nff;
    m->id_fdef_inst = nfi;
    m->id_cap = ncap;
    return true;
}

static UINT32 mod_alloc_id(struct spv_mod *m)
{
    UINT32 id = m->next_id++;
    if (!mod_ensure_id_cap(m, id + 1u)) return 0;
    return id;
}

static INT32 mod_add_ginst(struct spv_mod *m, UINT8 sec, const UINT32 *w, UINT32 wc)
{
    UINT32 off;
    INT32 idx;
    if (m->ginst_cnt >= m->ginst_cap)
    {
        UINT32 ncap = m->ginst_cap ? m->ginst_cap * 2u : 1024u;
        struct opt_ginst *ng = m->ginsts
                ? HeapReAlloc(GetProcessHeap(), 0, m->ginsts, ncap * sizeof(*ng))
                : HeapAlloc(GetProcessHeap(), 0, ncap * sizeof(*ng));
        if (!ng) return -1;
        m->ginsts = ng;
        m->ginst_cap = ncap;
    }
    off = wp_alloc(&m->wp, w, wc);
    if (off == UINT32_MAX) return -1;
    idx = (INT32)m->ginst_cnt++;
    m->ginsts[idx].op = (UINT16)(w[0] & 0xffffu);
    m->ginsts[idx].wc = (UINT16)wc;
    m->ginsts[idx].w_off = off;
    m->ginsts[idx].sec = sec;
    m->ginsts[idx].dead = 0;
    return idx;
}

static bool const_ht_init(struct spv_mod *m, UINT32 hint)
{
    UINT32 sz = 1024u;
    while (sz < hint * 4u) sz *= 2u;
    m->const_ht = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sz * sizeof(*m->const_ht));
    if (!m->const_ht) return false;
    m->const_ht_mask = sz - 1u;
    return true;
}

static void const_ht_insert(struct spv_mod *m, UINT32 tid, UINT32 val, UINT32 id)
{
    UINT32 h = ((tid * 2654435761u) ^ (val * 2246822519u)) & m->const_ht_mask;
    UINT32 probes = 0;
    while (m->const_ht[h].id && probes <= m->const_ht_mask)
    {
        if (m->const_ht[h].tid == tid && m->const_ht[h].val == val) return;
        h = (h + 1u) & m->const_ht_mask;
        probes++;
    }
    if (probes <= m->const_ht_mask)
    {
        m->const_ht[h].tid = tid;
        m->const_ht[h].val = val;
        m->const_ht[h].id = id;
    }
}

static UINT32 mod_get_const32(struct spv_mod *m, UINT32 tid, UINT32 val)
{
    UINT32 h, probes = 0, id, w[4];
    INT32 gi;
    if (!tid) return 0;
    if (m->const_ht)
    {
        h = ((tid * 2654435761u) ^ (val * 2246822519u)) & m->const_ht_mask;
        while (m->const_ht[h].id && probes <= m->const_ht_mask)
        {
            if (m->const_ht[h].tid == tid && m->const_ht[h].val == val)
            {
                id = m->const_ht[h].id;
                if (id < m->id_cap && m->id_gdef[id] >= 0)
                    m->ginsts[m->id_gdef[id]].dead = 0;
                return id;
            }
            h = (h + 1u) & m->const_ht_mask;
            probes++;
        }
    }
    id = mod_alloc_id(m);
    if (!id) return 0;
    w[0] = (4u << 16) | OP_Constant;
    w[1] = tid;
    w[2] = id;
    w[3] = val;
    gi = mod_add_ginst(m, 2, w, 4);
    if (gi < 0) return 0;
    m->id_gdef[id] = gi;
    m->id_type[id] = tid;
    m->id_const_val[id] = val;
    if (tid == m->t_u32) m->id_flags[id] |= IDF_CONST_U32;
    else if (tid == m->t_i32) m->id_flags[id] |= IDF_CONST_I32;
    else if (tid == m->t_f32) m->id_flags[id] |= IDF_CONST_F32;
    if (m->const_ht) const_ht_insert(m, tid, val, id);
    return id;
}

static UINT32 mod_get_const_bool(struct spv_mod *m, bool v)
{
    UINT32 *slot = v ? &m->c_true : &m->c_false;
    UINT32 id, w[3];
    INT32 gi;
    if (*slot)
    {
        if (*slot < m->id_cap && m->id_gdef[*slot] >= 0)
            m->ginsts[m->id_gdef[*slot]].dead = 0;
        return *slot;
    }
    if (!m->t_bool) return 0;
    id = mod_alloc_id(m);
    if (!id) return 0;
    w[0] = (3u << 16) | (v ? OP_ConstantTrue : OP_ConstantFalse);
    w[1] = m->t_bool;
    w[2] = id;
    gi = mod_add_ginst(m, 2, w, 3);
    if (gi < 0) return 0;
    m->id_gdef[id] = gi;
    m->id_type[id] = m->t_bool;
    m->id_const_val[id] = v ? 1u : 0u;
    m->id_flags[id] |= IDF_CONST_BOOL;
    *slot = id;
    return id;
}

static UINT32 mod_get_undef(struct spv_mod *m, UINT32 tid)
{
    UINT32 i, id, w[3];
    INT32 gi;
    for (i = 0; i < m->undef_cnt; ++i)
        if (m->undef_cache[i].tid == tid)
        {
            id = m->undef_cache[i].id;
            if (id < m->id_cap && m->id_gdef[id] >= 0)
                m->ginsts[m->id_gdef[id]].dead = 0;
            return id;
        }
    id = mod_alloc_id(m);
    if (!id) return 0;
    w[0] = (3u << 16) | OP_Undef;
    w[1] = tid;
    w[2] = id;
    gi = mod_add_ginst(m, 2, w, 3);
    if (gi < 0) return 0;
    m->id_gdef[id] = gi;
    m->id_type[id] = tid;
    m->id_flags[id] |= IDF_UNDEF;
    if (m->undef_cnt < ARRAY_SIZE(m->undef_cache))
    {
        m->undef_cache[m->undef_cnt].tid = tid;
        m->undef_cache[m->undef_cnt].id = id;
        m->undef_cnt++;
    }
    return id;
}

static void mod_add_decor(struct spv_mod *m, UINT32 target, UINT32 decor)
{
    UINT32 w[3];
    if (decor == DEC_NonUniform && (m->id_flags[target] & IDF_NONUNIFORM)) return;
    w[0] = (3u << 16) | OP_Decorate;
    w[1] = target;
    w[2] = decor;
    if (mod_add_ginst(m, 1, w, 3) >= 0)
    {
        if (decor == DEC_NonUniform) m->id_flags[target] |= IDF_NONUNIFORM;
        else if (decor == DEC_NoContraction) m->id_flags[target] |= IDF_NOCONTRACT;
        else m->id_flags[target] |= IDF_OTHER_DECOR;
    }
}

static INT32 fn_new_inst(struct spv_mod *m, struct opt_fn *fn, const UINT32 *w, UINT32 wc, UINT32 bb)
{
    UINT32 off;
    INT32 idx;
    if (fn->inst_cnt >= fn->inst_cap)
    {
        UINT32 ncap = fn->inst_cap ? fn->inst_cap * 2u : 512u;
        struct opt_inst *ni = fn->insts
                ? HeapReAlloc(GetProcessHeap(), 0, fn->insts, ncap * sizeof(*ni))
                : HeapAlloc(GetProcessHeap(), 0, ncap * sizeof(*ni));
        if (!ni) return -1;
        fn->insts = ni;
        fn->inst_cap = ncap;
    }
    off = wp_alloc(&m->wp, w, wc);
    if (off == UINT32_MAX) return -1;
    idx = (INT32)fn->inst_cnt++;
    fn->insts[idx].op = (UINT16)(w[0] & 0xffffu);
    fn->insts[idx].wc = (UINT16)wc;
    fn->insts[idx].w_off = off;
    fn->insts[idx].prev = -1;
    fn->insts[idx].next = -1;
    fn->insts[idx].bb = bb;
    fn->insts[idx].dead = 0;
    return idx;
}

static void bb_append_inst(struct opt_fn *fn, UINT32 b, INT32 ii)
{
    struct opt_bb *bb = &fn->bbs[b];
    fn->insts[ii].bb = b;
    fn->insts[ii].prev = bb->last;
    fn->insts[ii].next = -1;
    if (bb->last >= 0) fn->insts[bb->last].next = ii;
    else bb->first = ii;
    bb->last = ii;
}

static void bb_prepend_inst(struct opt_fn *fn, UINT32 b, INT32 ii)
{
    struct opt_bb *bb = &fn->bbs[b];
    fn->insts[ii].bb = b;
    fn->insts[ii].prev = -1;
    fn->insts[ii].next = bb->first;
    if (bb->first >= 0) fn->insts[bb->first].prev = ii;
    else bb->last = ii;
    bb->first = ii;
}

static void bb_insert_before(struct opt_fn *fn, UINT32 b, INT32 before, INT32 ii)
{
    struct opt_bb *bb = &fn->bbs[b];
    if (before < 0)
    {
        bb_append_inst(fn, b, ii);
        return;
    }
    fn->insts[ii].bb = b;
    fn->insts[ii].next = before;
    fn->insts[ii].prev = fn->insts[before].prev;
    if (fn->insts[before].prev >= 0) fn->insts[fn->insts[before].prev].next = ii;
    else bb->first = ii;
    fn->insts[before].prev = ii;
}

static void bb_unlink_inst(struct opt_fn *fn, INT32 ii)
{
    struct opt_inst *in = &fn->insts[ii];
    struct opt_bb *bb = &fn->bbs[in->bb];
    if (in->prev >= 0) fn->insts[in->prev].next = in->next;
    else bb->first = in->next;
    if (in->next >= 0) fn->insts[in->next].prev = in->prev;
    else bb->last = in->prev;
    in->prev = -1;
    in->next = -1;
}

static bool is_terminator_op(UINT16 op)
{
    return op == OP_Branch || op == OP_BranchConditional || op == OP_Switch
            || op == OP_Kill || op == OP_Return || op == OP_ReturnValue || op == OP_Unreachable;
}

/* Return insertion point right before a block's merge/terminator instruction */
static INT32 bb_term_insert_point(const struct opt_fn *fn, UINT32 b)
{
    INT32 ii = fn->bbs[b].last;
    if (ii >= 0 && is_terminator_op(fn->insts[ii].op))
    {
        INT32 p = fn->insts[ii].prev;
        if (p >= 0 && (fn->insts[p].op == OP_SelectionMerge || fn->insts[p].op == OP_LoopMerge))
            return p;
        return ii;
    }
    return -1;
}

/* ============================================================================
 * Module Parser
 * ============================================================================ */

static void mod_free(struct spv_mod *m)
{
    UINT32 i;
    if (!m) return;
    for (i = 0; i < m->fn_cnt; ++i)
    {
        HeapFree(GetProcessHeap(), 0, m->fns[i].param_words);
        HeapFree(GetProcessHeap(), 0, m->fns[i].insts);
        HeapFree(GetProcessHeap(), 0, m->fns[i].bbs);
        HeapFree(GetProcessHeap(), 0, m->fns[i].rpo);
        HeapFree(GetProcessHeap(), 0, m->fns[i].preds);
        HeapFree(GetProcessHeap(), 0, m->fns[i].succs);
        HeapFree(GetProcessHeap(), 0, m->fns[i].dom_child_head);
        HeapFree(GetProcessHeap(), 0, m->fns[i].dom_child_next);
    }
    HeapFree(GetProcessHeap(), 0, m->fns);
    HeapFree(GetProcessHeap(), 0, m->ginsts);
    HeapFree(GetProcessHeap(), 0, m->wp.data);
    HeapFree(GetProcessHeap(), 0, m->id_flags);
    HeapFree(GetProcessHeap(), 0, m->id_type);
    HeapFree(GetProcessHeap(), 0, m->id_const_val);
    HeapFree(GetProcessHeap(), 0, m->id_gdef);
    HeapFree(GetProcessHeap(), 0, m->id_fdef_fn);
    HeapFree(GetProcessHeap(), 0, m->id_fdef_inst);
    HeapFree(GetProcessHeap(), 0, m->const_ht);
    memset(m, 0, sizeof(*m));
}

/* Whether an instruction can change what a later read of a buffer or an image finds. For a call that is what mod_parse
 * found in the function. */
static bool inst_changes_memory(const struct spv_mod *m, const struct opt_fn *fn, const struct opt_inst *in)
{
    const UINT32 *w = m->wp.data + in->w_off;
    INT32 fi = (INT32)(fn - m->fns), ii;
    UINT32 ptr, sc, k;

    if (in->op == OP_ImageWrite) return true;
    if (in->op == OP_FunctionCall)
    {
        for (k = 0; k < m->fn_cnt; ++k)
            if (m->fns[k].fn_id == w[3]) return m->fns[k].has_mem_write;
        return true;
    }
    if (in->op != OP_Store && (in->op < OP_AtomicStore || in->op > OP_AtomicXor)) return false;

    ptr = in->op == OP_Store || in->op == OP_AtomicStore ? w[1] : w[3];
    while (ptr < m->id_cap && m->id_fdef_fn[ptr] == fi && (ii = m->id_fdef_inst[ptr]) >= 0)
    {
        if (fn->insts[ii].op != OP_AccessChain) return fn->insts[ii].op != OP_Variable;
        ptr = m->wp.data[fn->insts[ii].w_off + 3];
    }
    if (ptr >= m->id_cap || m->id_gdef[ptr] < 0 || m->ginsts[m->id_gdef[ptr]].op != OP_Variable) return true;
    sc = m->wp.data[m->ginsts[m->id_gdef[ptr]].w_off + 3];
    return sc != SC_Workgroup && sc != SC_Private && sc != SC_Output;
}

static bool mod_parse(struct spv_mod *m, const UINT32 *words, UINT32 wc_total)
{
    UINT32 pos = 5, const_cnt = 0;
    struct opt_fn *cur_fn = NULL;
    UINT32 cur_bb = UINT32_MAX;
    bool more = true;

    memset(m, 0, sizeof(*m));
    if (wc_total < 5 || words[0] != 0x07230203u) return false;
    m->magic = words[0];
    m->version = words[1];
    m->generator = words[2];
    m->bound = words[3];
    m->schema = words[4];
    m->next_id = m->bound;

    if (!wp_reserve(&m->wp, wc_total + 1024u)) return false;
    if (!mod_ensure_id_cap(m, m->bound + 256u)) return false;

    while (pos < wc_total)
    {
        UINT32 head = words[pos];
        UINT16 op = (UINT16)(head & 0xffffu);
        UINT32 wc = head >> 16;
        const UINT32 *w = words + pos;
        if (!wc || wc > wc_total - pos) return false;
        pos += wc;

        /* These use separate emitters and bypass the SSA passes. Their
         * side effects and result layouts (e.g. the one-word OpEmitVertex)
         * are not part of this IR. Reject them before decoding operands
         * if a caller supplies a finished module directly. */
        if ((op == OP_EntryPoint && (wc < 4 || w[1] == SpvExecutionModelGeometry))
                || (op == OP_Capability && (wc < 2 || (w[1] == SpvCapabilityRayQueryKHR
                && !xs_spv_feature_opt_in("XS_SPV_RAY_QUERY")))))
            return false;

        if (op == OP_Function)
        {
            if (m->fn_cnt >= m->fn_cap)
            {
                UINT32 ncap = m->fn_cap ? m->fn_cap * 2u : 16u;
                struct opt_fn *nf = m->fns
                        ? HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->fns, ncap * sizeof(*nf))
                        : HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ncap * sizeof(*nf));
                if (!nf) return false;
                m->fns = nf;
                m->fn_cap = ncap;
            }
            cur_fn = &m->fns[m->fn_cnt++];
            memset(cur_fn, 0, sizeof(*cur_fn));
            cur_fn->fn_ret_type = w[1];
            cur_fn->fn_id = w[2];
            cur_fn->fn_ctrl = w[3];
            cur_fn->fn_type = w[4];
            cur_fn->is_entry = (cur_fn->fn_id == m->entry_fn_id);
            cur_bb = UINT32_MAX;
            if (cur_fn->fn_id < m->id_cap)
            {
                m->id_type[cur_fn->fn_id] = cur_fn->fn_ret_type;
                m->id_fdef_fn[cur_fn->fn_id] = (INT32)(m->fn_cnt - 1u);
            }
            continue;
        }
        if (op == OP_FunctionEnd)
        {
            cur_fn = NULL;
            cur_bb = UINT32_MAX;
            continue;
        }

        if (cur_fn)
        {
            if (op == OP_FunctionParameter)
            {
                UINT32 *np = cur_fn->param_words
                        ? HeapReAlloc(GetProcessHeap(), 0, cur_fn->param_words, (cur_fn->param_wc + wc) * sizeof(UINT32))
                        : HeapAlloc(GetProcessHeap(), 0, (cur_fn->param_wc + wc) * sizeof(UINT32));
                if (!np) return false;
                memcpy(np + cur_fn->param_wc, w, wc * sizeof(UINT32));
                cur_fn->param_words = np;
                cur_fn->param_wc += wc;
                cur_fn->param_cnt++;
                if (w[2] < m->id_cap)
                {
                    m->id_type[w[2]] = w[1];
                    m->id_fdef_fn[w[2]] = (INT32)(m->fn_cnt - 1u);
                }
                continue;
            }
            if (op == OP_Label)
            {
                struct opt_bb *bb;
                if (cur_fn->bb_cnt >= cur_fn->bb_cap)
                {
                    UINT32 ncap = cur_fn->bb_cap ? cur_fn->bb_cap * 2u : 64u;
                    struct opt_bb *nb = cur_fn->bbs
                            ? HeapReAlloc(GetProcessHeap(), 0, cur_fn->bbs, ncap * sizeof(*nb))
                            : HeapAlloc(GetProcessHeap(), 0, ncap * sizeof(*nb));
                    if (!nb) return false;
                    cur_fn->bbs = nb;
                    cur_fn->bb_cap = ncap;
                }
                cur_bb = cur_fn->bb_cnt++;
                bb = &cur_fn->bbs[cur_bb];
                memset(bb, 0, sizeof(*bb));
                bb->label_id = w[1];
                bb->first = -1;
                bb->last = -1;
                bb->merge_bb = UINT32_MAX;
                bb->cont_bb = UINT32_MAX;
                bb->idom = UINT32_MAX;
                bb->rpo_idx = UINT32_MAX;
                if (w[1] < m->id_cap)
                    m->id_fdef_fn[w[1]] = (INT32)(m->fn_cnt - 1u);
                continue;
            }
            if (cur_bb != UINT32_MAX)
            {
                INT32 ii = fn_new_inst(m, cur_fn, w, wc, cur_bb);
                UINT32 rid, rtid;
                if (ii < 0) return false;
                bb_append_inst(cur_fn, cur_bb, ii);
                rid = inst_res_id(w);
                rtid = inst_res_type(w);
                if (rid && rid < m->id_cap)
                {
                    m->id_type[rid] = rtid;
                    m->id_fdef_fn[rid] = (INT32)(m->fn_cnt - 1u);
                    m->id_fdef_inst[rid] = ii;
                }
                continue;
            }
            return false;
        }
        else
        {
            UINT8 sec;
            INT32 gi;
            UINT32 rid, rtid;
            if (op == OP_Decorate || op == OP_MemberDecorate) sec = 1;
            else if (op == OP_Capability || op == OP_Extension || op == OP_ExtInstImport
                    || op == OP_MemoryModel || op == OP_EntryPoint
                    || op == OP_ExecutionMode || op == OP_ExecutionModeId)
                sec = 0;
            else
                sec = 2;

            gi = mod_add_ginst(m, sec, w, wc);
            if (gi < 0) return false;

            if (op == OP_EntryPoint && wc >= 3) { m->entry_exec_model = w[1]; m->entry_fn_id = w[2]; }
            else if (op == OP_ExtInstImport && wc >= 3)
            {
                if (!strcmp((const char *)(w + 2), "GLSL.std.450"))
                    m->glsl_ext_id = w[1];
            }
            else if (op == OP_Decorate && wc >= 3 && w[1] < m->id_cap)
            {
                if (w[2] == DEC_NonUniform) m->id_flags[w[1]] |= IDF_NONUNIFORM;
                else if (w[2] == DEC_NoContraction) m->id_flags[w[1]] |= IDF_NOCONTRACT;
                else if (w[2] == DEC_NonWritable)
                {
                    m->id_flags[w[1]] |= IDF_NONWRITABLE_SSBO | IDF_OTHER_DECOR;
                }
                else
                {
                    m->id_flags[w[1]] |= IDF_OTHER_DECOR;
                    if (w[2] == DEC_BuiltIn && wc >= 4)
                    {
                        if (w[3] == 41u /* SubgroupLocalInvocationId */)
                            m->var_subgroup_local_id = w[1];
                        else if (w[3] == 24u /* NumWorkgroups */ || w[3] == 26u /* WorkgroupId */
                                || w[3] == 4424u /* BaseVertex */ || w[3] == 4425u /* BaseInstance */
                                || w[3] == 4426u /* DrawIndex */)
                            m->id_flags[w[1]] |= IDF_UNIFORM_BUILTIN;
                    }
                }
            }
            else if (op == OP_MemberDecorate && wc >= 4 && w[1] < m->id_cap)
            {
                if (w[3] == DEC_NonWritable) m->id_flags[w[1]] |= IDF_NONWRITABLE_SSBO;
            }
            else if (op == OP_TypeBool && wc >= 2) m->t_bool = w[1];
            else if (op == OP_TypeInt && wc >= 4 && w[2] == 32)
            {
                if (w[3] == 0 && !m->t_u32) m->t_u32 = w[1];
                else if (w[3] == 1 && !m->t_i32) m->t_i32 = w[1];
            }
            else if (op == OP_TypeFloat && wc >= 3 && w[2] == 32 && !m->t_f32) m->t_f32 = w[1];
            else if (op == OP_ConstantTrue && wc >= 3)
            {
                m->c_true = w[2];
                m->id_flags[w[2]] |= IDF_CONST_BOOL;
                m->id_const_val[w[2]] = 1u;
            }
            else if (op == OP_ConstantFalse && wc >= 3)
            {
                m->c_false = w[2];
                m->id_flags[w[2]] |= IDF_CONST_BOOL;
                m->id_const_val[w[2]] = 0u;
            }
            else if (op == OP_Constant && wc == 4)
            {
                const_cnt++;
                m->id_const_val[w[2]] = w[3];
                if (w[1] == m->t_u32) m->id_flags[w[2]] |= IDF_CONST_U32;
                else if (w[1] == m->t_i32) m->id_flags[w[2]] |= IDF_CONST_I32;
                else if (w[1] == m->t_f32) m->id_flags[w[2]] |= IDF_CONST_F32;
            }
            else if (op == OP_SpecConstant || op == OP_SpecConstantTrue
                    || op == OP_SpecConstantFalse || op == OP_SpecConstantComposite)
            {
                if (wc >= 3 && w[2] < m->id_cap) m->id_flags[w[2]] |= IDF_SPEC_CONST;
            }
            else if (op == OP_Undef && wc >= 3 && w[2] < m->id_cap)
            {
                m->id_flags[w[2]] |= IDF_UNDEF;
                if (m->undef_cnt < ARRAY_SIZE(m->undef_cache))
                {
                    m->undef_cache[m->undef_cnt].tid = w[1];
                    m->undef_cache[m->undef_cnt].id = w[2];
                    m->undef_cnt++;
                }
            }

            rid = inst_res_id(w);
            rtid = inst_res_type(w);
            if (rid && rid < m->id_cap)
            {
                m->id_gdef[rid] = gi;
                m->id_type[rid] = rtid;
            }
        }
    }

    /* Populate constant hash table & mark read-only global variables */
    if (!const_ht_init(m, const_cnt + 256u)) return false;
    for (pos = 0; pos < m->ginst_cnt; ++pos)
    {
        const struct opt_ginst *gi = &m->ginsts[pos];
        const UINT32 *w = m->wp.data + gi->w_off;
        if (gi->op == OP_Constant && gi->wc == 4)
            const_ht_insert(m, w[1], w[3], w[2]);
        else if (gi->op == OP_Variable && gi->wc >= 4)
        {
            UINT32 sc = w[3], vid = w[2];
            if (sc == SC_PushConstant || sc == SC_Input || sc == SC_Uniform || sc == SC_UniformConstant)
                m->id_flags[vid] |= IDF_READONLY_VAR;
            else if (sc == SC_StorageBuffer && vid < m->id_cap)
            {
                bool nw = (m->id_flags[vid] & IDF_NONWRITABLE_SSBO) != 0;
                UINT32 pt = w[1];
                if (!nw && pt < m->id_cap && m->id_gdef[pt] >= 0)
                {
                    const UINT32 *pw = m->wp.data + m->ginsts[m->id_gdef[pt]].w_off;
                    UINT32 elem = (m->ginsts[m->id_gdef[pt]].op == OP_TypePointer && m->ginsts[m->id_gdef[pt]].wc >= 4) ? pw[3] : 0;
                    if (elem < m->id_cap && (m->id_flags[elem] & IDF_NONWRITABLE_SSBO)) nw = true;
                    else if (elem < m->id_cap && m->id_gdef[elem] >= 0)
                    {
                        const UINT32 *ew = m->wp.data + m->ginsts[m->id_gdef[elem]].w_off;
                        UINT32 inner = (m->ginsts[m->id_gdef[elem]].op == OP_TypeRuntimeArray && m->ginsts[m->id_gdef[elem]].wc >= 3) ? ew[2] : 0;
                        if (inner < m->id_cap && (m->id_flags[inner] & IDF_NONWRITABLE_SSBO)) nw = true;
                    }
                }
                if (nw) m->id_flags[vid] |= IDF_NONWRITABLE_SSBO;
            }
        }
    }

    /* Tag immutable metadata image handles (XS_DESC_STRIDE_SLOT / XS_DESC_RAW_METADATA_SLOT) */
    for (pos = 0; pos < m->fn_cnt; ++pos)
    {
        struct opt_fn *fn = &m->fns[pos];
        UINT32 bi;
        for (bi = 0; bi < fn->bb_cnt; ++bi)
        {
            INT32 ii;
            for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
            {
                const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                if (fn->insts[ii].op == OP_Load && fn->insts[ii].wc >= 4)
                {
                    UINT32 ptr = w[3];
                    INT32 pfn = (ptr < m->id_cap) ? m->id_fdef_fn[ptr] : -1;
                    INT32 pii = (ptr < m->id_cap) ? m->id_fdef_inst[ptr] : -1;
                    if (pfn == (INT32)pos && pii >= 0 && fn->insts[pii].op == OP_AccessChain && fn->insts[pii].wc == 5)
                    {
                        const UINT32 *pw = m->wp.data + fn->insts[pii].w_off;
                        UINT32 idx_id = pw[4];
                        if (idx_id < m->id_cap && (m->id_flags[idx_id] & IDF_CONST_U32))
                        {
                            UINT32 slot = m->id_const_val[idx_id];
                            if (slot == XS_DESC_STRIDE_SLOT || slot == XS_DESC_RAW_METADATA_SLOT)
                                m->id_flags[w[2]] |= IDF_PURE_META_IMG;
                        }
                    }
                }
                else if (fn->insts[ii].op == OP_AccessChain && fn->insts[ii].wc == 7)
                {
                    UINT32 base = w[3], slot_id = w[4];
                    if (base < m->id_cap && (m->id_flags[base] & IDF_NONWRITABLE_SSBO)
                            && slot_id < m->id_cap && (m->id_flags[slot_id] & IDF_CONST_U32)
                            && m->id_const_val[slot_id] == XS_DESC_STRIDE_SLOT
                            && w[2] < m->id_cap)
                        m->id_flags[w[2]] |= IDF_PURE_META_IMG;
                }
            }
        }
    }

    /* Tag pure read-only helper functions (e.g. fn_translate_heap_idx, fn_raw_window_binding)
     * and track per-function barriers for dominated SRV load reuse (DOM_LOADS). */
    for (pos = 0; pos < m->fn_cnt; ++pos)
    {
        struct opt_fn *fn = &m->fns[pos];
        bool pure = !fn->is_entry;
        UINT32 bi;
        fn->only_reads = pure;
        for (bi = 0; bi < fn->bb_cnt; ++bi)
        {
            INT32 ii;
            for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
            {
                UINT16 op = fn->insts[ii].op;
                const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                if (op == OP_ControlBarrier || op == OP_MemoryBarrier)
                    fn->has_barrier = true;
                if (op != OP_FunctionCall && inst_changes_memory(m, fn, &fn->insts[ii]))
                    fn->has_mem_write = true;
                if (!pure && !fn->only_reads) continue;
                if (op == OP_Store || op == OP_ImageWrite || op == OP_ControlBarrier
                        || op == OP_MemoryBarrier || op == OP_Kill || op == OP_FunctionCall
                        || op == OP_ImageRead || op == OP_SetMeshOutputsEXT || op == OP_EmitMeshTasksEXT
                        || is_ray_query_step(op)
                        || (op >= OP_AtomicLoad && op <= OP_AtomicXor)
                        || (op >= OP_GroupNonUniformAll && op <= OP_GroupNonUniformQuadSwap)
                        || is_group_vote_op(op)
                        || (op >= OP_DPdx && op <= OP_DPdyCoarse)
                        || op == OP_ImageSampleImplicitLod || op == OP_ImageSampleDrefImplicit
                        || op == OP_ImageSampleProjImplicit)
                    pure = fn->only_reads = false;
                else if (op == OP_ImageFetch)
                {
                    if (!(w[3] < m->id_cap && (m->id_flags[w[3]] & IDF_PURE_META_IMG)))
                        pure = false;
                }
                else if (op == OP_Load)
                {
                    UINT32 ptr = w[3];
                    INT32 pfn = (ptr < m->id_cap) ? m->id_fdef_fn[ptr] : -1;
                    INT32 pii = (ptr < m->id_cap) ? m->id_fdef_inst[ptr] : -1;
                    UINT32 base = ptr;
                    if (pfn == (INT32)pos && pii >= 0 && fn->insts[pii].op == OP_AccessChain)
                        base = m->wp.data[fn->insts[pii].w_off + 3];
                    if (!(ptr < m->id_cap && (m->id_flags[ptr] & IDF_PURE_META_IMG))
                            && !(base < m->id_cap && (m->id_flags[base] & IDF_READONLY_VAR)))
                    {
                        pure = false;
                        if (base >= m->id_cap || !(m->id_flags[base] & IDF_NONWRITABLE_SSBO)) fn->only_reads = false;
                    }
                }
            }
        }
        fn->is_pure = pure;
        if (pure && fn->fn_id < m->id_cap)
            m->id_flags[fn->fn_id] |= IDF_PURE_FN;
        if (pure && fn->bb_cnt == 1 && fn->param_cnt == 2 && fn->param_wc == 6
                && fn->fn_ret_type == m->t_f32 && fn->param_words[1] == m->t_f32 && fn->param_words[4] == m->t_f32)
        {
            UINT32 p0 = fn->param_words[2], p1 = fn->param_words[5];
            INT32 term = fn->bbs[0].last;
            if (term >= 0 && fn->insts[term].op == OP_ReturnValue && fn->insts[term].wc == 2)
            {
                UINT32 rv = m->wp.data[fn->insts[term].w_off + 1];
                INT32 si = (rv < m->id_cap && m->id_fdef_fn[rv] == (INT32)pos) ? m->id_fdef_inst[rv] : -1;
                if (si >= 0 && fn->insts[si].op == OP_Select && fn->insts[si].wc == 6)
                {
                    const UINT32 *sw = m->wp.data + fn->insts[si].w_off;
                    UINT32 mv = sw[5];
                    INT32 mi = (mv < m->id_cap && m->id_fdef_fn[mv] == (INT32)pos) ? m->id_fdef_inst[mv] : -1;
                    if (sw[1] == m->t_f32 && sw[4] < m->id_cap && (m->id_flags[sw[4]] & IDF_CONST_F32)
                            && !(m->id_const_val[sw[4]] & 0x7fffffffu)
                            && mi >= 0 && fn->insts[mi].op == OP_FMul)
                    {
                        const UINT32 *mw = m->wp.data + fn->insts[mi].w_off;
                        if ((mw[3] == p0 && mw[4] == p1) || (mw[3] == p1 && mw[4] == p0))
                            fn->is_mul_legacy = true;
                    }
                }
            }
        }
    }

    /* What a function calls may write to memory for it. */
    while (more)
    {
        more = false;
        for (pos = 0; pos < m->fn_cnt; ++pos)
        {
            struct opt_fn *fn = &m->fns[pos];
            UINT32 bi;
            INT32 ii;

            for (bi = 0; bi < fn->bb_cnt && !fn->has_mem_write; ++bi)
                for (ii = fn->bbs[bi].first; ii >= 0 && !fn->has_mem_write; ii = fn->insts[ii].next)
                    if (fn->insts[ii].op == OP_FunctionCall && inst_changes_memory(m, fn, &fn->insts[ii]))
                        fn->has_mem_write = more = true;
        }
    }

    return true;
}

/* ============================================================================
 * Pass 1: CFG, RPO, Cooper-Harvey-Kennedy Dominators & Euler Tour
 * ============================================================================ */

static UINT32 find_bb_by_label(const UINT32 *lbl_to_bb, UINT32 id_cap, UINT32 lbl)
{
    return (lbl < id_cap) ? lbl_to_bb[lbl] : UINT32_MAX;
}

static UINT32 intersect_dom(const struct opt_fn *fn, UINT32 b1, UINT32 b2)
{
    while (b1 != b2)
    {
        while (fn->bbs[b1].rpo_idx > fn->bbs[b2].rpo_idx) b1 = fn->bbs[b1].idom;
        while (fn->bbs[b2].rpo_idx > fn->bbs[b1].rpo_idx) b2 = fn->bbs[b2].idom;
    }
    return b1;
}

static bool fn_build_cfg_dom(struct spv_mod *m, struct opt_fn *fn)
{
    UINT32 n = fn->bb_cnt, b, i, total_edges = 0;
    UINT32 *lbl_to_bb = NULL, *tmp_succ = NULL, *tmp_pred_cnt = NULL;
    UINT32 *dfs_blk = NULL, *dfs_idx = NULL, dfs_sp = 0, post_cnt = 0;
    UINT8  *visited = NULL;
    bool changed;

    if (n == 0) return true;

    lbl_to_bb    = HeapAlloc(GetProcessHeap(), 0, m->id_cap * sizeof(UINT32));
    tmp_pred_cnt = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(UINT32));
    visited      = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(UINT8));
    dfs_blk      = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    dfs_idx      = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    if (!lbl_to_bb || !tmp_pred_cnt || !visited || !dfs_blk || !dfs_idx)
        goto fail;

    memset(lbl_to_bb, 0xff, m->id_cap * sizeof(UINT32));
    for (b = 0; b < n; ++b)
    {
        fn->bbs[b].pred_off = fn->bbs[b].pred_cnt = 0;
        fn->bbs[b].succ_off = fn->bbs[b].succ_cnt = 0;
        fn->bbs[b].merge_bb = UINT32_MAX;
        fn->bbs[b].cont_bb = UINT32_MAX;
        fn->bbs[b].idom = UINT32_MAX;
        fn->bbs[b].rpo_idx = UINT32_MAX;
        fn->bbs[b].dom_in = fn->bbs[b].dom_out = 0;
        fn->bbs[b].is_merge_target = 0;
        fn->bbs[b].is_cont_target = 0;
        fn->bbs[b].is_loop_hdr = 0;
        if (fn->bbs[b].label_id < m->id_cap)
            lbl_to_bb[fn->bbs[b].label_id] = b;
    }

    /* Pass 1a: count unique successors per block & record merge/continue targets */
    for (b = 0; b < n; ++b)
    {
        INT32 last = fn->bbs[b].last;
        INT32 prev = (last >= 0) ? fn->insts[last].prev : -1;
        if (prev >= 0)
        {
            const UINT32 *pw = m->wp.data + fn->insts[prev].w_off;
            if (fn->insts[prev].op == OP_SelectionMerge)
            {
                UINT32 mb = find_bb_by_label(lbl_to_bb, m->id_cap, pw[1]);
                fn->bbs[b].merge_bb = mb;
                if (mb < n) fn->bbs[mb].is_merge_target = 1;
            }
            else if (fn->insts[prev].op == OP_LoopMerge)
            {
                UINT32 mb = find_bb_by_label(lbl_to_bb, m->id_cap, pw[1]);
                UINT32 cb = find_bb_by_label(lbl_to_bb, m->id_cap, pw[2]);
                fn->bbs[b].merge_bb = mb;
                fn->bbs[b].cont_bb = cb;
                fn->bbs[b].is_loop_hdr = 1;
                if (mb < n) fn->bbs[mb].is_merge_target = 1;
                if (cb < n) fn->bbs[cb].is_cont_target = 1;
            }
        }
        if (last >= 0)
        {
            UINT16 op = fn->insts[last].op;
            UINT32 wc = fn->insts[last].wc;
            if (op == OP_Branch) total_edges += 1u;
            else if (op == OP_BranchConditional) total_edges += 2u;
            else if (op == OP_Switch && wc >= 3) total_edges += 1u + (wc - 3u) / 2u;
        }
    }

    if (total_edges + 4u > fn->edge_cap)
    {
        UINT32 ncap = total_edges + 64u;
        UINT32 *np = fn->preds ? HeapReAlloc(GetProcessHeap(), 0, fn->preds, ncap * sizeof(UINT32))
                               : HeapAlloc(GetProcessHeap(), 0, ncap * sizeof(UINT32));
        UINT32 *ns = fn->succs ? HeapReAlloc(GetProcessHeap(), 0, fn->succs, ncap * sizeof(UINT32))
                               : HeapAlloc(GetProcessHeap(), 0, ncap * sizeof(UINT32));
        if (!np || !ns)
        {
            if (np) fn->preds = np;
            if (ns) fn->succs = ns;
            goto fail;
        }
        fn->preds = np;
        fn->succs = ns;
        fn->edge_cap = ncap;
    }

    /* Populate deduplicated successor lists */
    {
        UINT32 soff = 0;
        for (b = 0; b < n; ++b)
        {
            INT32 last = fn->bbs[b].last;
            UINT32 sc = 0;
            fn->bbs[b].succ_off = soff;
            if (last >= 0)
            {
                UINT16 op = fn->insts[last].op;
                const UINT32 *w = m->wp.data + fn->insts[last].w_off;
                UINT32 wc = fn->insts[last].wc;
                if (op == OP_Branch)
                {
                    UINT32 t = find_bb_by_label(lbl_to_bb, m->id_cap, w[1]);
                    if (t < n) fn->succs[soff + sc++] = t;
                }
                else if (op == OP_BranchConditional)
                {
                    UINT32 t1 = find_bb_by_label(lbl_to_bb, m->id_cap, w[2]);
                    UINT32 t2 = find_bb_by_label(lbl_to_bb, m->id_cap, w[3]);
                    if (t1 < n) fn->succs[soff + sc++] = t1;
                    if (t2 < n && t2 != t1) fn->succs[soff + sc++] = t2;
                }
                else if (op == OP_Switch && wc >= 3)
                {
                    UINT32 k;
                    UINT32 d = find_bb_by_label(lbl_to_bb, m->id_cap, w[2]);
                    if (d < n) fn->succs[soff + sc++] = d;
                    for (k = 4; k < wc; k += 2)
                    {
                        UINT32 t = find_bb_by_label(lbl_to_bb, m->id_cap, w[k]);
                        UINT32 j;
                        bool dup = false;
                        if (t >= n) continue;
                        for (j = 0; j < sc; ++j) if (fn->succs[soff + j] == t) { dup = true; break; }
                        if (!dup) fn->succs[soff + sc++] = t;
                    }
                }
            }
            fn->bbs[b].succ_cnt = sc;
            soff += sc;
        }
    }

    /* Iterative DFS from bb 0 to compute RPO (reachable blocks only) */
    if (!fn->rpo || fn->rpo_cnt < n)
    {
        UINT32 *nr = fn->rpo ? HeapReAlloc(GetProcessHeap(), 0, fn->rpo, n * sizeof(UINT32))
                             : HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
        if (!nr) goto fail;
        fn->rpo = nr;
    }

    visited[0] = 1;
    dfs_blk[0] = 0;
    dfs_idx[0] = 0;
    dfs_sp = 1;
    while (dfs_sp > 0)
    {
        UINT32 cur = dfs_blk[dfs_sp - 1u];
        UINT32 si = dfs_idx[dfs_sp - 1u];
        if (si < fn->bbs[cur].succ_cnt)
        {
            UINT32 nxt = fn->succs[fn->bbs[cur].succ_off + si];
            dfs_idx[dfs_sp - 1u] = si + 1u;
            if (!visited[nxt])
            {
                visited[nxt] = 1;
                dfs_blk[dfs_sp] = nxt;
                dfs_idx[dfs_sp] = 0;
                dfs_sp++;
            }
        }
        else
        {
            dfs_sp--;
            fn->rpo[post_cnt++] = cur;
        }
    }
    fn->rpo_cnt = post_cnt;
    for (i = 0; i < post_cnt / 2u; ++i)
    {
        UINT32 t = fn->rpo[i];
        fn->rpo[i] = fn->rpo[post_cnt - 1u - i];
        fn->rpo[post_cnt - 1u - i] = t;
    }
    for (i = 0; i < post_cnt; ++i)
        fn->bbs[fn->rpo[i]].rpo_idx = i;

    /* Build predecessor lists (only from reachable predecessors!) */
    for (i = 0; i < post_cnt; ++i)
    {
        UINT32 u = fn->rpo[i], k;
        for (k = 0; k < fn->bbs[u].succ_cnt; ++k)
            tmp_pred_cnt[fn->succs[fn->bbs[u].succ_off + k]]++;
    }
    {
        UINT32 poff = 0;
        for (b = 0; b < n; ++b)
        {
            fn->bbs[b].pred_off = poff;
            fn->bbs[b].pred_cnt = 0;
            poff += tmp_pred_cnt[b];
        }
        for (i = 0; i < post_cnt; ++i)
        {
            UINT32 u = fn->rpo[i], k;
            for (k = 0; k < fn->bbs[u].succ_cnt; ++k)
            {
                UINT32 v = fn->succs[fn->bbs[u].succ_off + k];
                fn->preds[fn->bbs[v].pred_off + fn->bbs[v].pred_cnt++] = u;
            }
        }
    }

    /* Cooper-Harvey-Kennedy iterative dominators */
    fn->bbs[0].idom = 0;
    changed = true;
    while (changed)
    {
        changed = false;
        for (i = 1; i < post_cnt; ++i)
        {
            UINT32 u = fn->rpo[i];
            UINT32 new_idom = UINT32_MAX, k;
            for (k = 0; k < fn->bbs[u].pred_cnt; ++k)
            {
                UINT32 p = fn->preds[fn->bbs[u].pred_off + k];
                if (fn->bbs[p].idom != UINT32_MAX)
                {
                    if (new_idom == UINT32_MAX) new_idom = p;
                    else new_idom = intersect_dom(fn, p, new_idom);
                }
            }
            if (new_idom != UINT32_MAX && fn->bbs[u].idom != new_idom)
            {
                fn->bbs[u].idom = new_idom;
                changed = true;
            }
        }
    }

    /* Build dominator tree children + Euler tour for O(1) dominance queries */
    {
        UINT32 *ch_h = fn->dom_child_head ? HeapReAlloc(GetProcessHeap(), 0, fn->dom_child_head, n * sizeof(UINT32))
                                          : HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
        UINT32 *ch_n = fn->dom_child_next ? HeapReAlloc(GetProcessHeap(), 0, fn->dom_child_next, n * sizeof(UINT32))
                                          : HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
        UINT32 timer = 1;
        if (!ch_h || !ch_n)
        {
            if (ch_h) fn->dom_child_head = ch_h;
            if (ch_n) fn->dom_child_next = ch_n;
            goto fail;
        }
        fn->dom_child_head = ch_h;
        fn->dom_child_next = ch_n;
        memset(ch_h, 0xff, n * sizeof(UINT32));
        memset(ch_n, 0xff, n * sizeof(UINT32));
        for (i = 1; i < post_cnt; ++i)
        {
            UINT32 u = fn->rpo[i], d = fn->bbs[u].idom;
            if (d < n && d != u)
            {
                ch_n[u] = ch_h[d];
                ch_h[d] = u;
            }
        }
        dfs_blk[0] = 0;
        dfs_idx[0] = ch_h[0];
        fn->bbs[0].dom_in = timer++;
        dfs_sp = 1;
        while (dfs_sp > 0)
        {
            UINT32 cur = dfs_blk[dfs_sp - 1u];
            UINT32 child = dfs_idx[dfs_sp - 1u];
            if (child != UINT32_MAX)
            {
                dfs_idx[dfs_sp - 1u] = ch_n[child];
                fn->bbs[child].dom_in = timer++;
                dfs_blk[dfs_sp] = child;
                dfs_idx[dfs_sp] = ch_h[child];
                dfs_sp++;
            }
            else
            {
                fn->bbs[cur].dom_out = timer++;
                dfs_sp--;
            }
        }
    }

    HeapFree(GetProcessHeap(), 0, lbl_to_bb);
    HeapFree(GetProcessHeap(), 0, tmp_pred_cnt);
    HeapFree(GetProcessHeap(), 0, visited);
    HeapFree(GetProcessHeap(), 0, dfs_blk);
    HeapFree(GetProcessHeap(), 0, dfs_idx);
    HeapFree(GetProcessHeap(), 0, tmp_succ);
    return true;

fail:
    HeapFree(GetProcessHeap(), 0, lbl_to_bb);
    HeapFree(GetProcessHeap(), 0, tmp_pred_cnt);
    HeapFree(GetProcessHeap(), 0, visited);
    HeapFree(GetProcessHeap(), 0, dfs_blk);
    HeapFree(GetProcessHeap(), 0, dfs_idx);
    HeapFree(GetProcessHeap(), 0, tmp_succ);
    return false;
}

static inline bool bb_dominates(const struct opt_fn *fn, UINT32 a, UINT32 b)
{
    return fn->bbs[a].dom_in != 0 && fn->bbs[b].dom_in != 0
            && fn->bbs[a].dom_in <= fn->bbs[b].dom_in
            && fn->bbs[b].dom_out <= fn->bbs[a].dom_out;
}

/* ============================================================================
 * Pass 2: Pruned SSA Promotion (mem2reg) of Function Scalar Variables
 * ============================================================================ */

struct m2r_var
{
    UINT32 var_id;
    UINT32 val_type;
    UINT32 init_id;
    INT32  var_inst;
    UINT32 load_cnt;
    UINT32 store_cnt;
    UINT32 single_bb; /* UINT32_MAX if multi-block, UINT32_MAX-1 if unset */
    bool   promotable;
};

struct m2r_phi_rec
{
    INT32  inst_idx;
    UINT32 var_idx;
    UINT32 bb;
    UINT32 next_in_bb;
};

static bool is_promotable_pointee_type(const struct spv_mod *m, UINT32 ptr_tid, UINT32 *val_tid_out)
{
    INT32 pgi, vgi;
    const UINT32 *pw;
    UINT32 vtid;
    if (ptr_tid >= m->id_cap) return false;
    pgi = m->id_gdef[ptr_tid];
    if (pgi < 0) return false;
    pw = m->wp.data + m->ginsts[pgi].w_off;
    if (m->ginsts[pgi].op != OP_TypePointer || pw[2] != SC_Function) return false;
    vtid = pw[3];
    if (vtid >= m->id_cap) return false;
    vgi = m->id_gdef[vtid];
    if (vgi < 0) return false;
    /* Scalar or vector value types only */
    if (m->ginsts[vgi].op == OP_TypeBool || m->ginsts[vgi].op == OP_TypeInt
            || m->ginsts[vgi].op == OP_TypeFloat || m->ginsts[vgi].op == OP_TypeVector)
    {
        *val_tid_out = vtid;
        return true;
    }
    return false;
}

static void propagate_decor_on_replace(struct spv_mod *m, UINT32 old_id, UINT32 new_id)
{
    if (old_id >= m->id_cap || new_id >= m->id_cap) return;
    if (m->id_flags[old_id] & IDF_NONUNIFORM)
    {
        /* Constants are always uniform; spirv-val forbids NonUniform on OpConstant */
        if (!(m->id_flags[new_id] & (IDF_CONST_U32 | IDF_CONST_I32 | IDF_CONST_F32 | IDF_CONST_BOOL | IDF_SPEC_CONST)))
            mod_add_decor(m, new_id, DEC_NonUniform);
    }
}

static UINT32 resolve_rep(UINT32 *rep, UINT32 id_cap, UINT32 id)
{
    UINT32 cur = id, next;
    while (cur < id_cap && rep[cur] && rep[cur] != cur)
        cur = rep[cur];
    /* Path compression */
    while (id < id_cap && rep[id] && rep[id] != cur)
    {
        next = rep[id];
        rep[id] = cur;
        id = next;
    }
    return cur;
}

static bool fn_mem2reg(struct spv_mod *m, struct opt_fn *fn)
{
    UINT32 n = fn->bb_cnt, b, i, var_cnt = 0, promo_cnt = 0;
    INT32 *id_to_var = NULL;
    struct m2r_var *vars = NULL;
    UINT32 var_cap = 0;

    /* Dominance frontier compact adjacency list */
    UINT32 *df_head = NULL, *df_to = NULL, *df_next = NULL;
    UINT32 df_cnt = 0, df_cap = 0;

    /* Generation-stamped per-BB work arrays */
    UINT32 *st_def = NULL, *st_use = NULL, *st_live = NULL, *st_phi = NULL, *st_work = NULL;
    UINT32 *def_list = NULL, *use_list = NULL, *q_buf = NULL;
    UINT32 gen = 0;

    /* Phi placement records */
    struct m2r_phi_rec *phis = NULL;
    UINT32 phi_cnt = 0, phi_cap = 0;
    UINT32 *bb_phi_head = NULL;

    /* Rename pass state */
    UINT32 *cur_val = NULL;
    UINT32 *rep = NULL;
    UINT32 rep_cap = 0;
    struct { UINT32 var_idx, prev_val; } *undo = NULL;
    UINT32 undo_cnt = 0, undo_cap = 0;
    UINT32 *stk_bb = NULL, *stk_child = NULL, *stk_undo_mark = NULL, sp = 0;

    if (n == 0) return true;

    /* 1. Collect Function-scope OpVariable candidates from entry block bb 0 */
    {
        INT32 ii;
        for (ii = fn->bbs[0].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
            UINT32 vtid = 0;
            if (fn->insts[ii].op != OP_Variable) break;
            if (fn->insts[ii].wc >= 4 && w[3] == SC_Function && is_promotable_pointee_type(m, w[1], &vtid))
            {
                struct m2r_var *v;
                if (var_cnt >= var_cap)
                {
                    UINT32 nc = var_cap ? var_cap * 2u : 64u;
                    struct m2r_var *nv = vars ? HeapReAlloc(GetProcessHeap(), 0, vars, nc * sizeof(*nv))
                                              : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*nv));
                    if (!nv) goto fail;
                    vars = nv;
                    var_cap = nc;
                }
                v = &vars[var_cnt++];
                v->var_id = w[2];
                v->val_type = vtid;
                v->init_id = (fn->insts[ii].wc >= 5) ? w[4] : 0;
                v->var_inst = ii;
                v->load_cnt = 0;
                v->store_cnt = 0;
                v->single_bb = UINT32_MAX - 1u;
                v->promotable = true;
            }
        }
    }
    if (var_cnt == 0) return true;

    id_to_var = HeapAlloc(GetProcessHeap(), 0, m->id_cap * sizeof(INT32));
    if (!id_to_var) goto fail;
    memset(id_to_var, 0xff, m->id_cap * sizeof(INT32));
    for (i = 0; i < var_cnt; ++i)
        if (vars[i].var_id < m->id_cap) id_to_var[vars[i].var_id] = (INT32)i;

    /* 2. Scan all reachable instructions to verify every use is plain Load/Store */
    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        UINT32 bi = fn->rpo[i];
        INT32 ii;
        for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
            UINT16 op = fn->insts[ii].op;
            UINT32 wc = fn->insts[ii].wc;
            if (op == OP_Load && wc == 4 && w[3] < m->id_cap && id_to_var[w[3]] >= 0)
            {
                struct m2r_var *v = &vars[id_to_var[w[3]]];
                /* Don't promote if Load result carries exotic decorations other than NonUniform */
                if (w[2] < m->id_cap && (m->id_flags[w[2]] & (IDF_NOCONTRACT | IDF_OTHER_DECOR)))
                    v->promotable = false;
                v->load_cnt++;
                if (v->single_bb == UINT32_MAX - 1u) v->single_bb = bi;
                else if (v->single_bb != bi) v->single_bb = UINT32_MAX;
            }
            else if (op == OP_Store && wc == 3 && w[1] < m->id_cap && id_to_var[w[1]] >= 0)
            {
                struct m2r_var *v = &vars[id_to_var[w[1]]];
                v->store_cnt++;
                if (v->single_bb == UINT32_MAX - 1u) v->single_bb = bi;
                else if (v->single_bb != bi) v->single_bb = UINT32_MAX;
                /* Check if stored value itself is somehow a Function var pointer (impossible, but sound) */
                if (w[2] < m->id_cap && id_to_var[w[2]] >= 0)
                    vars[id_to_var[w[2]]].promotable = false;
            }
            else
            {
                UINT32 k;
                for (k = 1; k < wc; ++k)
                {
                    if (is_id_operand(w, wc, k, false) && w[k] < m->id_cap && id_to_var[w[k]] >= 0)
                        vars[id_to_var[w[k]]].promotable = false;
                }
            }
        }
    }

    for (i = 0; i < var_cnt; ++i)
    {
        if (vars[i].promotable)
        {
            if (!vars[i].init_id && vars[i].load_cnt > 0)
            {
                vars[i].init_id = mod_get_undef(m, vars[i].val_type);
                if (!vars[i].init_id) goto fail;
            }
            promo_cnt++;
        }
        else if (vars[i].var_id < m->id_cap)
        {
            id_to_var[vars[i].var_id] = -1;
        }
    }
    if (promo_cnt == 0) goto cleanup_ok;

    /* 3. Compute Dominance Frontiers (Cooper-Harvey-Kennedy O(E + sum|DF|)) */
    df_head = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    if (!df_head) goto fail;
    memset(df_head, 0xff, n * sizeof(UINT32));
    df_cap = n * 2u + 64u;
    df_to = HeapAlloc(GetProcessHeap(), 0, df_cap * sizeof(UINT32));
    df_next = HeapAlloc(GetProcessHeap(), 0, df_cap * sizeof(UINT32));
    if (!df_to || !df_next) goto fail;

    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        UINT32 bi = fn->rpo[i], k;
        if (fn->bbs[bi].pred_cnt < 2u) continue;
        for (k = 0; k < fn->bbs[bi].pred_cnt; ++k)
        {
            UINT32 runner = fn->preds[fn->bbs[bi].pred_off + k];
            while (runner != fn->bbs[bi].idom && runner < n)
            {
                UINT32 e;
                bool exists = false;
                for (e = df_head[runner]; e != UINT32_MAX; e = df_next[e])
                    if (df_to[e] == bi) { exists = true; break; }
                if (!exists)
                {
                    if (df_cnt >= df_cap)
                    {
                        UINT32 nc = df_cap * 2u;
                        UINT32 *nt = HeapReAlloc(GetProcessHeap(), 0, df_to, nc * sizeof(UINT32));
                        UINT32 *nn = HeapReAlloc(GetProcessHeap(), 0, df_next, nc * sizeof(UINT32));
                        if (!nt || !nn) { if (nt) df_to = nt; if (nn) df_next = nn; goto fail; }
                        df_to = nt; df_next = nn; df_cap = nc;
                    }
                    df_to[df_cnt] = bi;
                    df_next[df_cnt] = df_head[runner];
                    df_head[runner] = df_cnt++;
                }
                runner = fn->bbs[runner].idom;
            }
        }
    }

    /* 4. Per-variable upward-exposed liveness + pruned OpPhi placement */
    st_def   = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(UINT32));
    st_use   = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(UINT32));
    st_live  = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(UINT32));
    st_phi   = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(UINT32));
    st_work  = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(UINT32));
    def_list = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    use_list = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    q_buf    = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    bb_phi_head = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    if (!st_def || !st_use || !st_live || !st_phi || !st_work || !def_list || !use_list || !q_buf || !bb_phi_head)
        goto fail;
    memset(bb_phi_head, 0xff, n * sizeof(UINT32));

    /* Collect per-variable def/use blocks in one single pass over reachable blocks */
    {
        UINT32 *var_def_head = HeapAlloc(GetProcessHeap(), 0, var_cnt * sizeof(UINT32));
        UINT32 *var_use_head = HeapAlloc(GetProcessHeap(), 0, var_cnt * sizeof(UINT32));
        UINT32 *list_bb = NULL, *list_next = NULL, list_cnt = 0, list_cap = 4096u;
        UINT32 *seen_def_bb = HeapAlloc(GetProcessHeap(), 0, var_cnt * sizeof(UINT32));
        UINT32 *seen_use_bb = HeapAlloc(GetProcessHeap(), 0, var_cnt * sizeof(UINT32));
        list_bb = HeapAlloc(GetProcessHeap(), 0, list_cap * sizeof(UINT32));
        list_next = HeapAlloc(GetProcessHeap(), 0, list_cap * sizeof(UINT32));
        if (!var_def_head || !var_use_head || !list_bb || !list_next || !seen_def_bb || !seen_use_bb)
        {
            HeapFree(GetProcessHeap(), 0, var_def_head); HeapFree(GetProcessHeap(), 0, var_use_head);
            HeapFree(GetProcessHeap(), 0, list_bb); HeapFree(GetProcessHeap(), 0, list_next);
            HeapFree(GetProcessHeap(), 0, seen_def_bb); HeapFree(GetProcessHeap(), 0, seen_use_bb);
            goto fail;
        }
        memset(var_def_head, 0xff, var_cnt * sizeof(UINT32));
        memset(var_use_head, 0xff, var_cnt * sizeof(UINT32));
        memset(seen_def_bb, 0xff, var_cnt * sizeof(UINT32));
        memset(seen_use_bb, 0xff, var_cnt * sizeof(UINT32));

        for (i = 0; i < fn->rpo_cnt; ++i)
        {
            UINT32 bi = fn->rpo[i];
            INT32 ii;
            for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
            {
                const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                UINT16 op = fn->insts[ii].op;
                if (op == OP_Load && w[3] < m->id_cap && id_to_var[w[3]] >= 0)
                {
                    UINT32 vi = (UINT32)id_to_var[w[3]];
                    if (seen_def_bb[vi] != bi && seen_use_bb[vi] != bi)
                    {
                        seen_use_bb[vi] = bi;
                        if (list_cnt >= list_cap)
                        {
                            UINT32 nc = list_cap * 2u;
                            UINT32 *nb = HeapReAlloc(GetProcessHeap(), 0, list_bb, nc * sizeof(UINT32));
                            UINT32 *nn = HeapReAlloc(GetProcessHeap(), 0, list_next, nc * sizeof(UINT32));
                            if (!nb || !nn)
                            {
                                if (nb) list_bb = nb;
                                if (nn) list_next = nn;
                                HeapFree(GetProcessHeap(), 0, var_def_head); HeapFree(GetProcessHeap(), 0, var_use_head);
                                HeapFree(GetProcessHeap(), 0, list_bb); HeapFree(GetProcessHeap(), 0, list_next);
                                HeapFree(GetProcessHeap(), 0, seen_def_bb); HeapFree(GetProcessHeap(), 0, seen_use_bb);
                                goto fail;
                            }
                            list_bb = nb; list_next = nn; list_cap = nc;
                        }
                        list_bb[list_cnt] = bi;
                        list_next[list_cnt] = var_use_head[vi];
                        var_use_head[vi] = list_cnt++;
                    }
                }
                else if (op == OP_Store && w[1] < m->id_cap && id_to_var[w[1]] >= 0)
                {
                    UINT32 vi = (UINT32)id_to_var[w[1]];
                    if (seen_def_bb[vi] != bi)
                    {
                        seen_def_bb[vi] = bi;
                        if (list_cnt >= list_cap)
                        {
                            UINT32 nc = list_cap * 2u;
                            UINT32 *nb = HeapReAlloc(GetProcessHeap(), 0, list_bb, nc * sizeof(UINT32));
                            UINT32 *nn = HeapReAlloc(GetProcessHeap(), 0, list_next, nc * sizeof(UINT32));
                            if (!nb || !nn)
                            {
                                if (nb) list_bb = nb;
                                if (nn) list_next = nn;
                                HeapFree(GetProcessHeap(), 0, var_def_head); HeapFree(GetProcessHeap(), 0, var_use_head);
                                HeapFree(GetProcessHeap(), 0, list_bb); HeapFree(GetProcessHeap(), 0, list_next);
                                HeapFree(GetProcessHeap(), 0, seen_def_bb); HeapFree(GetProcessHeap(), 0, seen_use_bb);
                                goto fail;
                            }
                            list_bb = nb; list_next = nn; list_cap = nc;
                        }
                        list_bb[list_cnt] = bi;
                        list_next[list_cnt] = var_def_head[vi];
                        var_def_head[vi] = list_cnt++;
                    }
                }
            }
        }

        /* Place pruned OpPhi nodes for each multi-block promotable variable */
        for (i = 0; i < var_cnt; ++i)
        {
            UINT32 e, qh, qt;
            if (!vars[i].promotable || vars[i].load_cnt == 0 || vars[i].store_cnt == 0) continue;
            /* Do not skip single_bb variables: a single BB inside a loop with an
             * upward-exposed load requires an OpPhi at the enclosing loop header. */

            gen++;
            /* Mark def blocks */
            for (e = var_def_head[i]; e != UINT32_MAX; e = list_next[e])
                st_def[list_bb[e]] = gen;

            /* Exact backward liveness from upward-exposed use blocks */
            qh = qt = 0;
            for (e = var_use_head[i]; e != UINT32_MAX; e = list_next[e])
            {
                UINT32 u = list_bb[e];
                if (st_live[u] != gen)
                {
                    st_live[u] = gen;
                    q_buf[qt++] = u;
                }
            }
            while (qh < qt)
            {
                UINT32 u = q_buf[qh++], k;
                for (k = 0; k < fn->bbs[u].pred_cnt; ++k)
                {
                    UINT32 p = fn->preds[fn->bbs[u].pred_off + k];
                    if (st_def[p] != gen && st_live[p] != gen)
                    {
                        st_live[p] = gen;
                        q_buf[qt++] = p;
                    }
                }
            }

            /* Iterated dominance frontier filtered by live_in */
            qh = qt = 0;
            for (e = var_def_head[i]; e != UINT32_MAX; e = list_next[e])
            {
                UINT32 d = list_bb[e];
                if (st_work[d] != gen)
                {
                    st_work[d] = gen;
                    q_buf[qt++] = d;
                }
            }
            while (qh < qt)
            {
                UINT32 x = q_buf[qh++];
                for (e = df_head[x]; e != UINT32_MAX; e = df_next[e])
                {
                    UINT32 y = df_to[e];
                    if (y == 0 || fn->bbs[y].pred_cnt == 0) continue;
                    if (st_live[y] == gen && st_phi[y] != gen)
                    {
                        UINT32 phi_id = mod_alloc_id(m);
                        UINT32 pwc = 3u + 2u * fn->bbs[y].pred_cnt;
                        UINT32 *pw_tmp;
                        INT32 pi;
                        if (!phi_id)
                        {
                            HeapFree(GetProcessHeap(), 0, var_def_head); HeapFree(GetProcessHeap(), 0, var_use_head);
                            HeapFree(GetProcessHeap(), 0, list_bb); HeapFree(GetProcessHeap(), 0, list_next);
                            HeapFree(GetProcessHeap(), 0, seen_def_bb); HeapFree(GetProcessHeap(), 0, seen_use_bb);
                            goto fail;
                        }
                        pw_tmp = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, pwc * sizeof(UINT32));
                        if (!pw_tmp)
                        {
                            HeapFree(GetProcessHeap(), 0, var_def_head); HeapFree(GetProcessHeap(), 0, var_use_head);
                            HeapFree(GetProcessHeap(), 0, list_bb); HeapFree(GetProcessHeap(), 0, list_next);
                            HeapFree(GetProcessHeap(), 0, seen_def_bb); HeapFree(GetProcessHeap(), 0, seen_use_bb);
                            goto fail;
                        }
                        pw_tmp[0] = (pwc << 16) | OP_Phi;
                        pw_tmp[1] = vars[i].val_type;
                        pw_tmp[2] = phi_id;
                        pi = fn_new_inst(m, fn, pw_tmp, pwc, y);
                        HeapFree(GetProcessHeap(), 0, pw_tmp);
                        if (pi < 0)
                        {
                            HeapFree(GetProcessHeap(), 0, var_def_head); HeapFree(GetProcessHeap(), 0, var_use_head);
                            HeapFree(GetProcessHeap(), 0, list_bb); HeapFree(GetProcessHeap(), 0, list_next);
                            HeapFree(GetProcessHeap(), 0, seen_def_bb); HeapFree(GetProcessHeap(), 0, seen_use_bb);
                            goto fail;
                        }
                        bb_prepend_inst(fn, y, pi);
                        m->id_type[phi_id] = vars[i].val_type;
                        m->id_fdef_fn[phi_id] = (INT32)(fn - m->fns);
                        m->id_fdef_inst[phi_id] = pi;

                        if (phi_cnt >= phi_cap)
                        {
                            UINT32 nc = phi_cap ? phi_cap * 2u : 256u;
                            struct m2r_phi_rec *np = phis ? HeapReAlloc(GetProcessHeap(), 0, phis, nc * sizeof(*np))
                                                          : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*np));
                            if (!np)
                            {
                                HeapFree(GetProcessHeap(), 0, var_def_head); HeapFree(GetProcessHeap(), 0, var_use_head);
                                HeapFree(GetProcessHeap(), 0, list_bb); HeapFree(GetProcessHeap(), 0, list_next);
                                HeapFree(GetProcessHeap(), 0, seen_def_bb); HeapFree(GetProcessHeap(), 0, seen_use_bb);
                                goto fail;
                            }
                            phis = np; phi_cap = nc;
                        }
                        phis[phi_cnt].inst_idx = pi;
                        phis[phi_cnt].var_idx = i;
                        phis[phi_cnt].bb = y;
                        phis[phi_cnt].next_in_bb = bb_phi_head[y];
                        bb_phi_head[y] = phi_cnt++;

                        st_phi[y] = gen;
                        if (st_work[y] != gen)
                        {
                            st_work[y] = gen;
                            q_buf[qt++] = y;
                        }
                    }
                }
            }
        }

        HeapFree(GetProcessHeap(), 0, var_def_head);
        HeapFree(GetProcessHeap(), 0, var_use_head);
        HeapFree(GetProcessHeap(), 0, list_bb);
        HeapFree(GetProcessHeap(), 0, list_next);
        HeapFree(GetProcessHeap(), 0, seen_def_bb);
        HeapFree(GetProcessHeap(), 0, seen_use_bb);
    }

    /* 5. Iterative Dominator-Tree DFS Rename Pass */
    rep_cap = m->id_cap;
    rep = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, rep_cap * sizeof(UINT32));
    cur_val = HeapAlloc(GetProcessHeap(), 0, var_cnt * sizeof(UINT32));
    stk_bb = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    stk_child = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    stk_undo_mark = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    undo_cap = 1024u;
    undo = HeapAlloc(GetProcessHeap(), 0, undo_cap * sizeof(*undo));
    if (!rep || !cur_val || !stk_bb || !stk_child || !stk_undo_mark || !undo) goto fail;

    for (i = 0; i < var_cnt; ++i)
        cur_val[i] = vars[i].init_id;

    /* Helper macro to push a cur_val change onto undo log */
#define M2R_SET_VAL(VI, NV) do { \
        if (undo_cnt >= undo_cap) { \
            UINT32 _nc = undo_cap * 2u; \
            void *_nu = HeapReAlloc(GetProcessHeap(), 0, undo, _nc * sizeof(*undo)); \
            if (!_nu) goto fail; \
            undo = _nu; undo_cap = _nc; \
        } \
        undo[undo_cnt].var_idx = (VI); \
        undo[undo_cnt].prev_val = cur_val[(VI)]; \
        undo_cnt++; \
        cur_val[(VI)] = (NV); \
    } while (0)

    stk_bb[0] = 0;
    stk_child[0] = UINT32_MAX - 1u; /* sentinel: block not yet entered */
    stk_undo_mark[0] = 0;
    sp = 1;

    while (sp > 0)
    {
        UINT32 bi = stk_bb[sp - 1u];
        if (stk_child[sp - 1u] == UINT32_MAX - 1u)
        {
            UINT32 pe, k;
            INT32 ii, nxt;
            stk_undo_mark[sp - 1u] = undo_cnt;

            /* Apply inserted phis at head of block */
            for (pe = bb_phi_head[bi]; pe != UINT32_MAX; pe = phis[pe].next_in_bb)
            {
                UINT32 pid = m->wp.data[fn->insts[phis[pe].inst_idx].w_off + 2];
                M2R_SET_VAL(phis[pe].var_idx, pid);
            }

            /* Walk instructions of bi: rewrite loads/stores & remap operands */
            for (ii = fn->bbs[bi].first; ii >= 0; ii = nxt)
            {
                UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                UINT16 op = fn->insts[ii].op;
                UINT32 wc = fn->insts[ii].wc;
                nxt = fn->insts[ii].next;

                if (op == OP_Load && wc == 4 && w[3] < m->id_cap && id_to_var[w[3]] >= 0)
                {
                    UINT32 vi = (UINT32)id_to_var[w[3]];
                    UINT32 old_id = w[2];
                    UINT32 new_id = resolve_rep(rep, rep_cap, cur_val[vi]);
                    if (old_id < rep_cap) rep[old_id] = new_id;
                    propagate_decor_on_replace(m, old_id, new_id);
                    fn->insts[ii].dead = 1;
                    bb_unlink_inst(fn, ii);
                    continue;
                }
                if (op == OP_Store && wc == 3 && w[1] < m->id_cap && id_to_var[w[1]] >= 0)
                {
                    UINT32 vi = (UINT32)id_to_var[w[1]];
                    UINT32 val_id = resolve_rep(rep, rep_cap, w[2]);
                    M2R_SET_VAL(vi, val_id);
                    fn->insts[ii].dead = 1;
                    bb_unlink_inst(fn, ii);
                    continue;
                }
                if (op == OP_Phi) continue; /* operands remapped after DFS finishes */

                for (k = 1; k < wc; ++k)
                {
                    if (is_id_operand(w, wc, k, false) && w[k] < rep_cap && rep[w[k]])
                        w[k] = resolve_rep(rep, rep_cap, w[k]);
                }
            }

            /* Populate incoming (val, label) pairs in successor blocks' inserted phis */
            for (k = 0; k < fn->bbs[bi].succ_cnt; ++k)
            {
                UINT32 succ = fn->succs[fn->bbs[bi].succ_off + k];
                /* Find predecessor slot index of bi in succ->preds */
                UINT32 pslot = UINT32_MAX, pk;
                for (pk = 0; pk < fn->bbs[succ].pred_cnt; ++pk)
                {
                    if (fn->preds[fn->bbs[succ].pred_off + pk] == bi) { pslot = pk; break; }
                }
                if (pslot == UINT32_MAX) continue;
                for (pe = bb_phi_head[succ]; pe != UINT32_MAX; pe = phis[pe].next_in_bb)
                {
                    UINT32 *pw = m->wp.data + fn->insts[phis[pe].inst_idx].w_off;
                    pw[3u + 2u * pslot] = resolve_rep(rep, rep_cap, cur_val[phis[pe].var_idx]);
                    pw[4u + 2u * pslot] = fn->bbs[bi].label_id;
                }
            }

            stk_child[sp - 1u] = fn->dom_child_head[bi];
        }
        else
        {
            UINT32 ch = stk_child[sp - 1u];
            if (ch != UINT32_MAX)
            {
                stk_child[sp - 1u] = fn->dom_child_next[ch];
                stk_bb[sp] = ch;
                stk_child[sp] = UINT32_MAX - 1u;
                sp++;
            }
            else
            {
                UINT32 mark = stk_undo_mark[sp - 1u];
                while (undo_cnt > mark)
                {
                    undo_cnt--;
                    cur_val[undo[undo_cnt].var_idx] = undo[undo_cnt].prev_val;
                }
                sp--;
            }
        }
    }
#undef M2R_SET_VAL

    /* Delete promoted OpVariable declarations from bb 0 */
    for (i = 0; i < var_cnt; ++i)
    {
        if (vars[i].promotable)
        {
            fn->insts[vars[i].var_inst].dead = 1;
            bb_unlink_inst(fn, vars[i].var_inst);
        }
    }

    /* Remap any pre-existing OpPhi operands (or cross-backedge uses) */
    for (b = 0; b < fn->rpo_cnt; ++b)
    {
        UINT32 bi = fn->rpo[b];
        INT32 ii;
        for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
        {
            UINT32 *w = m->wp.data + fn->insts[ii].w_off;
            UINT32 wc = fn->insts[ii].wc, k;
            if (fn->insts[ii].op != OP_Phi) break;
            for (k = 3; k < wc; k += 2)
                if (w[k] < rep_cap && rep[w[k]])
                    w[k] = resolve_rep(rep, rep_cap, w[k]);
        }
    }

cleanup_ok:
    HeapFree(GetProcessHeap(), 0, id_to_var);
    HeapFree(GetProcessHeap(), 0, vars);
    HeapFree(GetProcessHeap(), 0, df_head);
    HeapFree(GetProcessHeap(), 0, df_to);
    HeapFree(GetProcessHeap(), 0, df_next);
    HeapFree(GetProcessHeap(), 0, st_def);
    HeapFree(GetProcessHeap(), 0, st_use);
    HeapFree(GetProcessHeap(), 0, st_live);
    HeapFree(GetProcessHeap(), 0, st_phi);
    HeapFree(GetProcessHeap(), 0, st_work);
    HeapFree(GetProcessHeap(), 0, def_list);
    HeapFree(GetProcessHeap(), 0, use_list);
    HeapFree(GetProcessHeap(), 0, q_buf);
    HeapFree(GetProcessHeap(), 0, phis);
    HeapFree(GetProcessHeap(), 0, bb_phi_head);
    HeapFree(GetProcessHeap(), 0, cur_val);
    HeapFree(GetProcessHeap(), 0, rep);
    HeapFree(GetProcessHeap(), 0, undo);
    HeapFree(GetProcessHeap(), 0, stk_bb);
    HeapFree(GetProcessHeap(), 0, stk_child);
    HeapFree(GetProcessHeap(), 0, stk_undo_mark);
    return true;

fail:
    HeapFree(GetProcessHeap(), 0, id_to_var);
    HeapFree(GetProcessHeap(), 0, vars);
    HeapFree(GetProcessHeap(), 0, df_head);
    HeapFree(GetProcessHeap(), 0, df_to);
    HeapFree(GetProcessHeap(), 0, df_next);
    HeapFree(GetProcessHeap(), 0, st_def);
    HeapFree(GetProcessHeap(), 0, st_use);
    HeapFree(GetProcessHeap(), 0, st_live);
    HeapFree(GetProcessHeap(), 0, st_phi);
    HeapFree(GetProcessHeap(), 0, st_work);
    HeapFree(GetProcessHeap(), 0, def_list);
    HeapFree(GetProcessHeap(), 0, use_list);
    HeapFree(GetProcessHeap(), 0, q_buf);
    HeapFree(GetProcessHeap(), 0, phis);
    HeapFree(GetProcessHeap(), 0, bb_phi_head);
    HeapFree(GetProcessHeap(), 0, cur_val);
    HeapFree(GetProcessHeap(), 0, rep);
    HeapFree(GetProcessHeap(), 0, undo);
    HeapFree(GetProcessHeap(), 0, stk_bb);
    HeapFree(GetProcessHeap(), 0, stk_child);
    HeapFree(GetProcessHeap(), 0, stk_undo_mark);
    return false;
}

/* ============================================================================
 * Pass 2b: Block-Local Store-to-Load Forwarding & Dead-Store Elimination
 *
 * Used for massive CFGs (>4096 reachable BBs, e.g. 20k-32k-BB megakernels)
 * where full multi-block mem2reg would insert 36k-90k OpPhis. Strictly
 * intra-block: inserts zero OpPhis and extends zero SSA live ranges across
 * basic blocks, while forwarding every intra-block load of VGPR/SGPR/EXEC/VCC
 * Function variables, deleting overwritten/redundant stores, and removing
 * globally store-only dead Function variables.
 * ============================================================================ */

static bool fn_local_mem2reg(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 n = fn->bb_cnt, b, i, var_cnt = 0, promo_cnt = 0;
    INT32 *id_to_var = NULL;
    struct m2r_var *vars = NULL;
    UINT32 var_cap = 0;
    UINT32 *cur_val = NULL;
    INT32 *last_store = NULL;
    UINT32 *rep = NULL, rep_cap = m->id_cap;

    if (n == 0 || fn->rpo_cnt == 0) return true;

    /* 1. Collect Function-scope scalar/vector OpVariable candidates in bb 0 */
    {
        INT32 ii;
        for (ii = fn->bbs[0].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
            UINT32 vtid = 0;
            if (fn->insts[ii].op != OP_Variable) break;
            if (fn->insts[ii].wc >= 4 && w[3] == SC_Function && is_promotable_pointee_type(m, w[1], &vtid))
            {
                struct m2r_var *v;
                if (var_cnt >= var_cap)
                {
                    UINT32 nc = var_cap ? var_cap * 2u : 64u;
                    struct m2r_var *nv = vars ? HeapReAlloc(GetProcessHeap(), 0, vars, nc * sizeof(*nv))
                                              : HeapAlloc(GetProcessHeap(), 0, nc * sizeof(*nv));
                    if (!nv) goto fail;
                    vars = nv;
                    var_cap = nc;
                }
                v = &vars[var_cnt++];
                v->var_id = w[2];
                v->val_type = vtid;
                v->init_id = (fn->insts[ii].wc >= 5) ? w[4] : 0;
                v->var_inst = ii;
                v->load_cnt = 0;
                v->store_cnt = 0;
                v->single_bb = UINT32_MAX - 1u;
                v->promotable = true;
            }
        }
    }
    if (var_cnt == 0) return true;

    id_to_var = HeapAlloc(GetProcessHeap(), 0, m->id_cap * sizeof(INT32));
    if (!id_to_var) goto fail;
    memset(id_to_var, 0xff, m->id_cap * sizeof(INT32));
    for (i = 0; i < var_cnt; ++i)
        if (vars[i].var_id < m->id_cap) id_to_var[vars[i].var_id] = (INT32)i;

    /* 2. Verify every use of each candidate variable is plain Load/Store */
    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        UINT32 bi = fn->rpo[i];
        INT32 ii;
        for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
            UINT16 op = fn->insts[ii].op;
            UINT32 wc = fn->insts[ii].wc;
            if (op == OP_Load && wc == 4 && w[3] < m->id_cap && id_to_var[w[3]] >= 0)
            {
                struct m2r_var *v = &vars[id_to_var[w[3]]];
                if (w[2] < m->id_cap && (m->id_flags[w[2]] & (IDF_NOCONTRACT | IDF_OTHER_DECOR)))
                    v->promotable = false;
                v->load_cnt++;
            }
            else if (op == OP_Store && wc == 3 && w[1] < m->id_cap && id_to_var[w[1]] >= 0)
            {
                vars[id_to_var[w[1]]].store_cnt++;
                if (w[2] < m->id_cap && id_to_var[w[2]] >= 0)
                    vars[id_to_var[w[2]]].promotable = false;
            }
            else
            {
                UINT32 k;
                for (k = 1; k < wc; ++k)
                {
                    if (is_id_operand(w, wc, k, false) && w[k] < m->id_cap && id_to_var[w[k]] >= 0)
                        vars[id_to_var[w[k]]].promotable = false;
                }
            }
        }
    }

    for (i = 0; i < var_cnt; ++i)
    {
        if (vars[i].promotable) promo_cnt++;
        else if (vars[i].var_id < m->id_cap) id_to_var[vars[i].var_id] = -1;
    }
    if (promo_cnt == 0) goto cleanup_ok;

    cur_val    = HeapAlloc(GetProcessHeap(), 0, var_cnt * sizeof(UINT32));
    last_store = HeapAlloc(GetProcessHeap(), 0, var_cnt * sizeof(INT32));
    rep        = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, rep_cap * sizeof(UINT32));
    if (!cur_val || !last_store || !rep) goto fail;

    /* 3. Strictly intra-block forwarding & dead-store elimination */
    for (b = 0; b < fn->rpo_cnt; ++b)
    {
        UINT32 bi = fn->rpo[b];
        INT32 ii, nxt;
        memset(cur_val, 0, var_cnt * sizeof(UINT32));
        memset(last_store, 0xff, var_cnt * sizeof(INT32));
        /* At entry block bb 0, variables start at their initializer */
        if (bi == 0)
        {
            for (i = 0; i < var_cnt; ++i)
                if (vars[i].promotable && vars[i].init_id)
                    cur_val[i] = vars[i].init_id;
        }
        for (ii = fn->bbs[bi].first; ii >= 0; ii = nxt)
        {
            UINT32 *w = m->wp.data + fn->insts[ii].w_off;
            UINT16 op = fn->insts[ii].op;
            UINT32 wc = fn->insts[ii].wc, k;
            nxt = fn->insts[ii].next;

            if (op == OP_Phi) continue;

            for (k = 1; k < wc; ++k)
            {
                if (is_id_operand(w, wc, k, false) && w[k] < rep_cap && rep[w[k]])
                {
                    UINT32 nv = resolve_rep(rep, rep_cap, w[k]);
                    if (nv != w[k]) { w[k] = nv; *changed_out = true; }
                }
            }

            if (op == OP_Load && wc == 4 && w[3] < m->id_cap && id_to_var[w[3]] >= 0)
            {
                UINT32 vi = (UINT32)id_to_var[w[3]];
                UINT32 lid = w[2];
                if (vars[vi].store_cnt == 0 && vars[vi].init_id)
                {
                    if (lid < rep_cap) rep[lid] = vars[vi].init_id;
                    propagate_decor_on_replace(m, lid, vars[vi].init_id);
                    fn->insts[ii].dead = 1;
                    bb_unlink_inst(fn, ii);
                    *changed_out = true;
                }
                else if (cur_val[vi])
                {
                    UINT32 nv = resolve_rep(rep, rep_cap, cur_val[vi]);
                    if (lid < rep_cap) rep[lid] = nv;
                    propagate_decor_on_replace(m, lid, nv);
                    fn->insts[ii].dead = 1;
                    bb_unlink_inst(fn, ii);
                    *changed_out = true;
                }
                else
                {
                    cur_val[vi] = lid;
                }
            }
            else if (op == OP_Store && wc == 3 && w[1] < m->id_cap && id_to_var[w[1]] >= 0)
            {
                UINT32 vi = (UINT32)id_to_var[w[1]];
                UINT32 val = (w[2] < rep_cap && rep[w[2]]) ? resolve_rep(rep, rep_cap, w[2]) : w[2];
                if (vars[vi].load_cnt == 0)
                {
                    fn->insts[ii].dead = 1;
                    bb_unlink_inst(fn, ii);
                    *changed_out = true;
                    continue;
                }
                if (cur_val[vi] == val)
                {
                    /* Storing back the exact value already in this variable in this BB */
                    fn->insts[ii].dead = 1;
                    bb_unlink_inst(fn, ii);
                    *changed_out = true;
                    continue;
                }
                if (last_store[vi] >= 0)
                {
                    fn->insts[last_store[vi]].dead = 1;
                    bb_unlink_inst(fn, last_store[vi]);
                    *changed_out = true;
                }
                cur_val[vi] = val;
                last_store[vi] = ii;
            }
        }
    }

    /* 4. Delete globally dead (load_cnt == 0 or store_cnt == 0 with init) variables */
    for (i = 0; i < var_cnt; ++i)
    {
        if (vars[i].promotable && (vars[i].load_cnt == 0 || (vars[i].store_cnt == 0 && vars[i].init_id)))
        {
            fn->insts[vars[i].var_inst].dead = 1;
            bb_unlink_inst(fn, vars[i].var_inst);
            *changed_out = true;
        }
    }

    /* 5. Remap any OpPhi operands referencing forwarded loads */
    for (b = 0; b < fn->rpo_cnt; ++b)
    {
        UINT32 bi = fn->rpo[b];
        INT32 ii;
        for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
        {
            UINT32 *w = m->wp.data + fn->insts[ii].w_off;
            UINT32 wc = fn->insts[ii].wc, k;
            if (fn->insts[ii].op != OP_Phi) break;
            for (k = 3; k < wc; k += 2)
                if (w[k] < rep_cap && rep[w[k]])
                {
                    UINT32 nv = resolve_rep(rep, rep_cap, w[k]);
                    if (nv != w[k]) { w[k] = nv; *changed_out = true; }
                }
        }
    }

cleanup_ok:
    HeapFree(GetProcessHeap(), 0, id_to_var);
    HeapFree(GetProcessHeap(), 0, vars);
    HeapFree(GetProcessHeap(), 0, cur_val);
    HeapFree(GetProcessHeap(), 0, last_store);
    HeapFree(GetProcessHeap(), 0, rep);
    return true;

fail:
    HeapFree(GetProcessHeap(), 0, id_to_var);
    HeapFree(GetProcessHeap(), 0, vars);
    HeapFree(GetProcessHeap(), 0, cur_val);
    HeapFree(GetProcessHeap(), 0, last_store);
    HeapFree(GetProcessHeap(), 0, rep);
    return false;
}

/* ============================================================================
 * Pass 3 & 4: Exact Simplification + Scoped Dom-Tree GVN/CSE + Branch Facts
 * ============================================================================ */

static inline bool is_const32(const struct spv_mod *m, UINT32 id, UINT32 *val_out)
{
    if (id < m->id_cap && (m->id_flags[id] & (IDF_CONST_U32 | IDF_CONST_I32 | IDF_CONST_F32)))
    {
        if (val_out) *val_out = m->id_const_val[id];
        return true;
    }
    return false;
}

static inline bool is_const_bool(const struct spv_mod *m, UINT32 id, bool *val_out)
{
    if (id < m->id_cap && (m->id_flags[id] & IDF_CONST_BOOL))
    {
        if (val_out) *val_out = (m->id_const_val[id] != 0);
        return true;
    }
    return false;
}

static inline const UINT32 *get_fn_def(const struct spv_mod *m, const struct opt_fn *fn, UINT32 id, UINT16 *op_out, UINT32 *wc_out)
{
    INT32 fi = (INT32)(fn - m->fns);
    INT32 ii;
    if (id >= m->id_cap || m->id_fdef_fn[id] != fi) return NULL;
    ii = m->id_fdef_inst[id];
    if (ii < 0 || fn->insts[ii].dead) return NULL;
    if (op_out) *op_out = fn->insts[ii].op;
    if (wc_out) *wc_out = fn->insts[ii].wc;
    return m->wp.data + fn->insts[ii].w_off;
}

static bool is_commutative_int_op(UINT16 op)
{
    switch (op)
    {
    case OP_IAdd:
    case OP_IMul:
    case OP_BitwiseAnd:
    case OP_BitwiseOr:
    case OP_BitwiseXor:
    case OP_IEqual:
    case OP_INotEqual:
    case OP_LogicalAnd:
    case OP_LogicalOr:
    case OP_LogicalEqual:
    case OP_LogicalNotEqual:
        return true;
    default:
        return false;
    }
}

static bool is_gvn_pure_inst(const struct spv_mod *m, const struct opt_fn *fn, const struct opt_inst *in)
{
    const UINT32 *w = m->wp.data + in->w_off;
    UINT16 op = in->op;

    if (op == OP_ExtInst)
    {
        /* Only GLSL.std.450 pure math/int ops */
        if (w[3] != m->glsl_ext_id) return false;
        return true; /* All GLSL.std.450 ops emitted by shader_spirv.c are pure */
    }
    if (op == OP_Load)
    {
        UINT32 ptr = w[3];
        UINT32 base = ptr;
        UINT16 pop = 0;
        const UINT32 *pw = get_fn_def(m, fn, ptr, &pop, NULL);
        if (pw && pop == OP_AccessChain) base = pw[3];
        /* Immutable PushConstant, Input, Uniform (CBV), UniformConstant, or XS_DESC_STRIDE_SLOT SSBO */
        return (ptr < m->id_cap && (m->id_flags[ptr] & IDF_PURE_META_IMG) != 0)
                || (base < m->id_cap && ((m->id_flags[base] & IDF_READONLY_VAR) != 0
                || ((m->id_flags[base] & IDF_NONWRITABLE_SSBO) != 0 && (m->memory_states || !fn->has_mem_write))));
    }
    if (op == OP_ImageFetch)
    {
        /* Immutable metadata/stride/page-table fetches (XS_DESC_STRIDE_SLOT / XS_DESC_RAW_METADATA_SLOT) */
        if (w[3] < m->id_cap && (m->id_flags[w[3]] & IDF_PURE_META_IMG) != 0)
            return true;
        /* DOM_LOADS: read-only SRV OpImageFetch (Sampled=1) dominated by an identical fetch returns the same value,
         * unless memory changed in between, see reads_memory. (LICM stays meta-only.) */
        return m->dom_loads && (m->memory_states || !fn->has_barrier);
    }
    if (op == OP_FunctionCall)
    {
        return w[3] < m->id_cap && (m->id_flags[w[3]] & IDF_PURE_FN) != 0;
    }

    switch (op)
    {
    case OP_AccessChain:
    case OP_VectorExtractDynamic:
    case OP_VectorShuffle:
    case OP_CompositeConstruct:
    case OP_CompositeExtract:
    case OP_CompositeInsert:
    case OP_CopyObject:
    case OP_Image:
    case OP_ImageQuerySizeLod:
    case OP_ImageQuerySize:
    case OP_ImageQueryLevels:
    case OP_ImageQuerySamples:
    case OP_ConvertFToU:
    case OP_ConvertFToS:
    case OP_ConvertSToF:
    case OP_ConvertUToF:
    case OP_UConvert:
    case OP_SConvert:
    case OP_FConvert:
    case OP_Bitcast:
    case OP_SNegate:
    case OP_FNegate:
    case OP_IAdd:
    case OP_FAdd:
    case OP_ISub:
    case OP_FSub:
    case OP_IMul:
    case OP_FMul:
    case OP_UDiv:
    case OP_SDiv:
    case OP_FDiv:
    case OP_UMod:
    case OP_FRem:
    case OP_FMod:
    case OP_IAddCarry:
    case OP_ISubBorrow:
    case OP_UMulExtended:
    case OP_SMulExtended:
    case OP_IsNan:
    case OP_IsInf:
    case OP_LogicalEqual:
    case OP_LogicalNotEqual:
    case OP_LogicalOr:
    case OP_LogicalAnd:
    case OP_LogicalNot:
    case OP_Select:
    case OP_IEqual:
    case OP_INotEqual:
    case OP_UGreaterThan:
    case OP_SGreaterThan:
    case OP_UGreaterThanEqual:
    case OP_SGreaterThanEqual:
    case OP_ULessThan:
    case OP_SLessThan:
    case OP_ULessThanEqual:
    case OP_SLessThanEqual:
    case OP_FOrdEqual:
    case OP_FUnordEqual:
    case OP_FOrdNotEqual:
    case OP_FUnordNotEqual:
    case OP_FOrdLessThan:
    case OP_FUnordLessThan:
    case OP_FOrdGreaterThan:
    case OP_FUnordGreaterThan:
    case OP_FOrdLessThanEqual:
    case OP_FUnordLessThanEqual:
    case OP_FOrdGreaterThanEqual:
    case OP_FUnordGreaterThanEqual:
    case OP_ShiftRightLogical:
    case OP_ShiftRightArithmetic:
    case OP_ShiftLeftLogical:
    case OP_BitwiseOr:
    case OP_BitwiseXor:
    case OP_BitwiseAnd:
    case OP_Not:
    case OP_BitFieldInsert:
    case OP_BitFieldSExtract:
    case OP_BitFieldUExtract:
    case OP_BitReverse:
    case OP_BitCount:
        return true;
    default:
        return false;
    }
}

static UINT32 get_self_ballot_predicate(const struct spv_mod *m, const struct opt_fn *fn, UINT32 id)
{
    UINT16 op;
    UINT32 wc, scope;
    const UINT32 *w = get_fn_def(m, fn, id, &op, &wc);

    if (!w || op != OP_CompositeExtract || wc != 5 || w[4] != 0u) return 0;
    w = get_fn_def(m, fn, w[3], &op, &wc);
    if (!w || op != OP_GroupNonUniformBallot || wc != 5 || !is_const32(m, w[3], &scope) || scope != 3u)
        return 0;
    return w[4];
}

static bool id_is_uniform(const struct spv_mod *m, UINT32 id);

static UINT32 get_nonempty_mask(const struct spv_mod *m, const struct opt_fn *fn, const struct opt_inst *in)
{
    const struct opt_bb *bb = &fn->bbs[in->bb], *pred;
    const UINT32 *branch, *test, *mask_words;
    UINT32 value, mask, ballot;
    UINT16 op;

    if (bb->pred_cnt != 1) return 0;
    pred = &fn->bbs[fn->preds[bb->pred_off]];
    if (pred->last < 0 || fn->insts[pred->last].op != OP_BranchConditional) return 0;
    branch = m->wp.data + fn->insts[pred->last].w_off;
    test = get_fn_def(m, fn, branch[1], &op, NULL);
    if (!test || (op != OP_IEqual && op != OP_INotEqual) || branch[2] == branch[3]
            || bb->label_id != branch[op == OP_IEqual ? 3 : 2])
        return 0;
    if (is_const32(m, test[4], &value) && !value) mask = test[3];
    else if (is_const32(m, test[3], &value) && !value) mask = test[4];
    else return 0;
    if (!get_self_ballot_predicate(m, fn, mask)) return 0;
    mask_words = get_fn_def(m, fn, mask, &op, NULL);
    ballot = mask_words[3];

    /* A nonempty ballot branch is subgroup-uniform. Requiring the ballot
     * in the predecessor also rules out divergent control between the
     * ballot and the shuffle's block. */
    if (m->id_fdef_inst[ballot] >= 0 && fn->insts[m->id_fdef_inst[ballot]].bb == (UINT32)(pred - fn->bbs))
        return mask;
    return 0;
}

/* Select(c, X(Select(c, x, y)), z) where X is Bitcast/CopyObject: under c the
 * inner select chooses x (or y for the false arm), so X(chosen) can replace the
 * arm whenever that value already exists in the outer result type. A round-trip
 * Bitcast through a same-width type cancels back to its source. */
static UINT32 resolve_select_cast_arm(const struct spv_mod *m, const struct opt_fn *fn,
        UINT32 arm, UINT32 cond, bool take_true, UINT32 dst_type)
{
    UINT16 op = 0, iop = 0, cop = 0;
    const UINT32 *aw, *iw, *cw;
    UINT32 inner, chosen, v;
    UINT32 depth;

    aw = get_fn_def(m, fn, arm, &op, NULL);
    if (!aw || aw[1] != dst_type) return 0;
    if (op != OP_Bitcast && op != OP_CopyObject) return 0;
    inner = aw[3];
    iw = get_fn_def(m, fn, inner, &iop, NULL);
    if (!iw || iop != OP_Select || iw[3] != cond) return 0;
    chosen = take_true ? iw[4] : iw[5];
    for (depth = 0; depth < 4u; ++depth)
    {
        if (chosen >= m->id_cap) return 0;
        if (m->id_type[chosen] == dst_type) return chosen;
        cw = get_fn_def(m, fn, chosen, &cop, NULL);
        if (!cw || (cop != OP_Bitcast && cop != OP_CopyObject)) return 0;
        v = cw[3];
        if (v == chosen) return 0;
        chosen = v;
    }
    return 0;
}

/* Try to simplify a single instruction in-place or return a replacement SSA ID (0 = no replacement).
 * May also mutate instruction words in place (e.g. Select(Not(c), a, b) -> Select(c, b, a)). */
static UINT32 try_simplify_inst(struct spv_mod *m, struct opt_fn *fn, struct opt_inst *in, bool *mutated_out)
{
    UINT32 *w = m->wp.data + in->w_off;
    UINT16 op = in->op;
    UINT32 wc = in->wc;

    if (op == OP_GroupNonUniformBroadcastFirst && m->pass_loads && id_is_uniform(m, w[4])) return w[4];

    if (op == OP_GroupNonUniformShuffle && wc == 6 && m->entry_exec_model == 5u /* GLCompute */)
    {
        UINT32 mask, scope, zero;

        if (is_const32(m, w[3], &scope) && scope == 3u && (mask = get_nonempty_mask(m, fn, in)))
        {
            UINT16 lane_op, src_op;
            const UINT32 *lane = get_fn_def(m, fn, w[5], &lane_op, NULL);
            const UINT32 *src = get_fn_def(m, fn, w[4], &src_op, NULL);
            bool bitcast = src && src_op == OP_Bitcast;

            if (lane && lane_op == OP_Select && is_const32(m, lane[5], &zero) && !zero)
            {
                UINT16 cond_op;
                const UINT32 *cond = get_fn_def(m, fn, lane[3], &cond_op, NULL);
                bool taken;

                if (is_const_bool(m, lane[3], &taken) && taken)
                    lane = get_fn_def(m, fn, lane[4], &lane_op, NULL);
                else if (cond && cond_op == OP_INotEqual && cond[3] == mask
                        && is_const32(m, cond[4], &zero) && !zero)
                    lane = get_fn_def(m, fn, lane[4], &lane_op, NULL);
            }
            if (bitcast) src = get_fn_def(m, fn, src[3], &src_op, NULL);
            if (lane && lane_op == OP_ExtInst && (lane[0] >> 16) == 6 && lane[3] == m->glsl_ext_id
                    && lane[4] == GLSL_FindILsb && lane[5] == mask && src && src_op == OP_Select
                    && src[3] == get_self_ballot_predicate(m, fn, mask) && id_is_uniform(m, src[4]))
            {
                /* The first set bit names a participating lane that took
                 * the true arm, whose value is identical in all lanes. */
                if (!bitcast) return src[4];
                w[0] = (4u << 16) | OP_Bitcast;
                w[3] = src[4];
                in->op = OP_Bitcast;
                in->wc = 4;
                *mutated_out = true;
                return 0;
            }
        }
    }

    /* Subgroup Shuffle(val, FindILsb(Ballot(Subgroup, true).x)) -> BroadcastFirst(val).
     * Require ballot in the same BB so the active invocation mask is identical. */
    if (op == OP_GroupNonUniformShuffle && wc == 6)
    {
        UINT32 scope, zero;
        if (is_const32(m, w[3], &scope) && scope == 3u)
        {
            UINT16 lane_op;
            const UINT32 *lane = get_fn_def(m, fn, w[5], &lane_op, NULL);
            if (lane && lane_op == OP_Select && is_const32(m, lane[5], &zero) && !zero)
            {
                UINT16 cond_op;
                const UINT32 *cond = get_fn_def(m, fn, lane[3], &cond_op, NULL);
                bool taken;
                if (is_const_bool(m, lane[3], &taken) && taken)
                    lane = get_fn_def(m, fn, lane[4], &lane_op, NULL);
                else if (cond && cond_op == OP_INotEqual && is_const32(m, cond[4], &zero) && !zero)
                {
                    UINT16 inner_op;
                    const UINT32 *inner = get_fn_def(m, fn, lane[4], &inner_op, NULL);
                    if (inner && inner_op == OP_ExtInst && (inner[0] >> 16) == 6
                            && inner[3] == m->glsl_ext_id && inner[4] == GLSL_FindILsb
                            && inner[5] == cond[3])
                    {
                        lane = inner;
                        lane_op = inner_op;
                    }
                }
            }
            if (lane && lane_op == OP_ExtInst && (lane[0] >> 16) == 6 && lane[3] == m->glsl_ext_id
                    && lane[4] == GLSL_FindILsb)
            {
                UINT32 pred_id = get_self_ballot_predicate(m, fn, lane[5]);
                bool pred_true = false;
                if (pred_id && is_const_bool(m, pred_id, &pred_true) && pred_true)
                {
                    UINT16 ex_op;
                    const UINT32 *ex = get_fn_def(m, fn, lane[5], &ex_op, NULL);
                    UINT32 ballot_id = ex ? ex[3] : 0;
                    if (ballot_id && ballot_id < m->bound && m->id_fdef_inst[ballot_id] >= 0
                            && fn->insts[m->id_fdef_inst[ballot_id]].bb == in->bb)
                    {
                        w[0] = (5u << 16) | OP_GroupNonUniformBroadcastFirst;
                        in->op = OP_GroupNonUniformBroadcastFirst;
                        in->wc = 5;
                        *mutated_out = true;
                        return 0;
                    }
                }
            }
        }
    }

    /* Same-block duplicate OpPhi deduplication */
    if (op == OP_Phi && wc >= 5)
    {
        INT32 prev_i;
        for (prev_i = in->prev; prev_i >= 0; prev_i = fn->insts[prev_i].prev)
        {
            const struct opt_inst *pin = &fn->insts[prev_i];
            if (pin->op != OP_Phi) break;
            if (pin->wc == wc)
            {
                const UINT32 *pw = m->wp.data + pin->w_off;
                if (pw[1] == w[1] && memcmp(pw + 3, w + 3, (wc - 3u) * sizeof(UINT32)) == 0)
                    return pw[2];
            }
        }
    }

    /* 1. Trivial OpPhi */
    if (op == OP_Phi && wc >= 5)
    {
        UINT32 rid = w[2], cand = 0, k;
        for (k = 3; k < wc; k += 2)
        {
            UINT32 v = w[k];
            if (v == rid) continue;
            if (!cand) cand = v;
            else if (cand != v) return 0;
        }
        return cand;
    }

    /* 2. OpCopyObject */
    if (op == OP_CopyObject && wc == 4)
    {
        /* Only elide if CopyObject has no special decorations that src lacks */
        if (w[2] < m->id_cap && (m->id_flags[w[2]] & (IDF_NOCONTRACT | IDF_OTHER_DECOR)))
            return 0;
        return w[3];
    }

    /* 3. OpBitcast */
    if (op == OP_Bitcast && wc == 4)
    {
        UINT32 dst_t = w[1], src = w[3], bits = 0;
        UINT16 sop = 0;
        const UINT32 *sw;
        if (src < m->id_cap && m->id_type[src] == dst_t) return src;
        if ((dst_t == m->t_u32 || dst_t == m->t_i32 || dst_t == m->t_f32) && is_const32(m, src, &bits))
            return mod_get_const32(m, dst_t, bits);
        sw = get_fn_def(m, fn, src, &sop, NULL);
        if (sw && sop == OP_Bitcast)
        {
            UINT32 inner = sw[3];
            if (inner < m->id_cap && m->id_type[inner] == dst_t) return inner;
            /* Collapse Bitcast(T, Bitcast(U, x)) -> Bitcast(T, x) */
            w[3] = inner;
            *mutated_out = true;
            return 0;
        }
        /* Bitcast(T, Select(c, Bitcast(U, a), Bitcast(U, b))) where type(a)==type(b)==T -> Select(c, a, b) */
        if (sw && sop == OP_Select && (dst_t == m->t_u32 || dst_t == m->t_i32 || dst_t == m->t_f32))
        {
            UINT32 rid_save = w[2], cond = sw[3], va = sw[4], vb = sw[5], na = 0, nb = 0, ba = 0, bb_v = 0;
            bool ca_const = false, cb_const = false;
            UINT16 aop = 0, bop = 0;
            const UINT32 *aw = get_fn_def(m, fn, va, &aop, NULL);
            const UINT32 *bw = get_fn_def(m, fn, vb, &bop, NULL);
            if (aw && aop == OP_Bitcast && aw[3] < m->id_cap && m->id_type[aw[3]] == dst_t) na = aw[3];
            else ca_const = is_const32(m, va, &ba);
            if (bw && bop == OP_Bitcast && bw[3] < m->id_cap && m->id_type[bw[3]] == dst_t) nb = bw[3];
            else cb_const = is_const32(m, vb, &bb_v);
            if ((na || ca_const) && (nb || cb_const))
            {
                if (!na) na = mod_get_const32(m, dst_t, ba);
                if (!nb) nb = mod_get_const32(m, dst_t, bb_v);
            }
            if (na && nb)
            {
                /* Rewrite in place into OpSelect (alloc fresh words in pool) */
                UINT32 nw[6];
                UINT32 noff;
                nw[0] = (6u << 16) | OP_Select;
                nw[1] = dst_t;
                nw[2] = rid_save;
                nw[3] = cond;
                nw[4] = na;
                nw[5] = nb;
                noff = wp_alloc(&m->wp, nw, 6);
                if (noff != UINT32_MAX)
                {
                    in->op = OP_Select;
                    in->wc = 6;
                    in->w_off = noff;
                    *mutated_out = true;
                    return 0;
                }
            }
        }
        return 0;
    }

    /* 4. Scalar extracts of known vector components */
    if (op == OP_CompositeExtract && wc == 5)
    {
        UINT16 cop = 0;
        UINT32 cwc = 0;
        const UINT32 *cw = get_fn_def(m, fn, w[3], &cop, &cwc);
        bool pred;

        if (cw && cop == OP_CompositeConstruct && 3u + w[4] < cwc)
            return cw[3u + w[4]];
        if (cw && cop == OP_GroupNonUniformBallot && cwc == 5 && w[4] < 4u
                && is_const_bool(m, cw[4], &pred) && !pred)
            return mod_get_const32(m, w[1], 0);
        return 0;
    }

    /* 5. Boolean operations */
    if (op == OP_LogicalNot && wc == 4)
    {
        bool bv = false;
        UINT16 sop = 0;
        const UINT32 *sw;
        if (is_const_bool(m, w[3], &bv)) return mod_get_const_bool(m, !bv);
        sw = get_fn_def(m, fn, w[3], &sop, NULL);
        if (sw && sop == OP_LogicalNot) return sw[3];
        /* Invert exact integer comparison in place (NEVER FP comparisons!) */
        if (sw && (sop == OP_IEqual || sop == OP_INotEqual || sop == OP_ULessThan || sop == OP_UGreaterThanEqual
                || sop == OP_UGreaterThan || sop == OP_ULessThanEqual || sop == OP_SLessThan
                || sop == OP_SGreaterThanEqual || sop == OP_SGreaterThan || sop == OP_SLessThanEqual))
        {
            UINT16 inv = 0;
            UINT32 nw[5], noff;
            switch (sop)
            {
            case OP_IEqual:            inv = OP_INotEqual; break;
            case OP_INotEqual:         inv = OP_IEqual; break;
            case OP_ULessThan:         inv = OP_UGreaterThanEqual; break;
            case OP_UGreaterThanEqual: inv = OP_ULessThan; break;
            case OP_UGreaterThan:      inv = OP_ULessThanEqual; break;
            case OP_ULessThanEqual:    inv = OP_UGreaterThan; break;
            case OP_SLessThan:         inv = OP_SGreaterThanEqual; break;
            case OP_SGreaterThanEqual: inv = OP_SLessThan; break;
            case OP_SGreaterThan:      inv = OP_SLessThanEqual; break;
            case OP_SLessThanEqual:    inv = OP_SGreaterThan; break;
            default: break;
            }
            if (inv)
            {
                nw[0] = (5u << 16) | inv;
                nw[1] = w[1];
                nw[2] = w[2];
                nw[3] = sw[3];
                nw[4] = sw[4];
                noff = wp_alloc(&m->wp, nw, 5);
                if (noff != UINT32_MAX)
                {
                    in->op = inv;
                    in->wc = 5;
                    in->w_off = noff;
                    *mutated_out = true;
                    return 0;
                }
            }
        }
        return 0;
    }

    if ((op == OP_LogicalAnd || op == OP_LogicalOr || op == OP_LogicalEqual || op == OP_LogicalNotEqual) && wc == 5)
    {
        UINT32 a = w[3], b = w[4];
        bool ca, cb, va = false, vb = false;
        UINT16 aop = 0, bop = 0;
        const UINT32 *aw, *bw;
        ca = is_const_bool(m, a, &va);
        cb = is_const_bool(m, b, &vb);
        if (ca && cb)
        {
            bool r = (op == OP_LogicalAnd) ? (va && vb)
                   : (op == OP_LogicalOr)  ? (va || vb)
                   : (op == OP_LogicalEqual) ? (va == vb) : (va != vb);
            return mod_get_const_bool(m, r);
        }
        if (op == OP_LogicalAnd)
        {
            if (ca) return va ? b : mod_get_const_bool(m, false);
            if (cb) return vb ? a : mod_get_const_bool(m, false);
            if (a == b) return a;
            aw = get_fn_def(m, fn, a, &aop, NULL);
            if (aw && aop == OP_LogicalNot && aw[3] == b) return mod_get_const_bool(m, false);
            if (aw && aop == OP_LogicalAnd && (aw[3] == b || aw[4] == b)) return a;
            bw = get_fn_def(m, fn, b, &bop, NULL);
            if (bw && bop == OP_LogicalNot && bw[3] == a) return mod_get_const_bool(m, false);
            if (bw && bop == OP_LogicalAnd && (bw[3] == a || bw[4] == a)) return b;
        }
        else if (op == OP_LogicalOr)
        {
            if (ca) return va ? mod_get_const_bool(m, true) : b;
            if (cb) return vb ? mod_get_const_bool(m, true) : a;
            if (a == b) return a;
            aw = get_fn_def(m, fn, a, &aop, NULL);
            if (aw && aop == OP_LogicalNot && aw[3] == b) return mod_get_const_bool(m, true);
            if (aw && aop == OP_LogicalOr && (aw[3] == b || aw[4] == b)) return a;
            bw = get_fn_def(m, fn, b, &bop, NULL);
            if (bw && bop == OP_LogicalNot && bw[3] == a) return mod_get_const_bool(m, true);
            if (bw && bop == OP_LogicalOr && (bw[3] == a || bw[4] == a)) return b;
        }
        else if (op == OP_LogicalEqual)
        {
            if (a == b) return mod_get_const_bool(m, true);
            if (ca && va) return b;
            if (cb && vb) return a;
        }
        else if (op == OP_LogicalNotEqual)
        {
            if (a == b) return mod_get_const_bool(m, false);
            if (ca && !va) return b;
            if (cb && !vb) return a;
        }
        return 0;
    }

    /* 6. OpSelect exact simplifications */
    if (op == OP_Select && wc == 6)
    {
        UINT32 cond = w[3], a = w[4], b = w[5];
        bool cv = false, av = false, bv = false;
        UINT16 cop = 0, aop = 0, bop = 0;
        const UINT32 *cw, *aw, *bw;

        if (is_const_bool(m, cond, &cv)) return cv ? a : b;
        if (a == b) return a;
        if (w[1] == m->t_bool)
        {
            bool ca = is_const_bool(m, a, &av), cb = is_const_bool(m, b, &bv);
            if (ca && cb)
            {
                if (av && !bv) return cond;
                if (!av && bv)
                {
                    /* Select(c, false, true) -> LogicalNot(c) */
                    UINT32 nw[4], noff;
                    nw[0] = (4u << 16) | OP_LogicalNot;
                    nw[1] = m->t_bool;
                    nw[2] = w[2];
                    nw[3] = cond;
                    noff = wp_alloc(&m->wp, nw, 4);
                    if (noff != UINT32_MAX) { in->op = OP_LogicalNot; in->wc = 4; in->w_off = noff; *mutated_out = true; return 0; }
                }
            }
            if (ca && av) /* Select(c, true, b) -> LogicalOr(c, b) */
            {
                UINT32 nw[5], noff;
                nw[0] = (5u << 16) | OP_LogicalOr; nw[1] = m->t_bool; nw[2] = w[2]; nw[3] = cond; nw[4] = b;
                noff = wp_alloc(&m->wp, nw, 5);
                if (noff != UINT32_MAX) { in->op = OP_LogicalOr; in->wc = 5; in->w_off = noff; *mutated_out = true; return 0; }
            }
            if (cb && !bv) /* Select(c, a, false) -> LogicalAnd(c, a) */
            {
                UINT32 nw[5], noff;
                nw[0] = (5u << 16) | OP_LogicalAnd; nw[1] = m->t_bool; nw[2] = w[2]; nw[3] = cond; nw[4] = a;
                noff = wp_alloc(&m->wp, nw, 5);
                if (noff != UINT32_MAX) { in->op = OP_LogicalAnd; in->wc = 5; in->w_off = noff; *mutated_out = true; return 0; }
            }
        }
        /* Select(Not(c), a, b) -> Select(c, b, a) */
        cw = get_fn_def(m, fn, cond, &cop, NULL);
        if (cw && cop == OP_LogicalNot)
        {
            w[3] = cw[3];
            w[4] = b;
            w[5] = a;
            *mutated_out = true;
            return 0;
        }
        /* Nested Select(c, Select(c, x, y), z) -> Select(c, x, z) */
        aw = get_fn_def(m, fn, a, &aop, NULL);
        if (aw && aop == OP_Select)
        {
            if (aw[3] == cond) { w[4] = aw[4]; *mutated_out = true; return 0; }
            if (cw && cop == OP_LogicalAnd && (cw[3] == aw[3] || cw[4] == aw[3]))
            {
                w[4] = aw[4];
                *mutated_out = true;
                return 0;
            }
        }
        /* Nested Select(c, x, Select(c, y, z)) -> Select(c, x, z) */
        bw = get_fn_def(m, fn, b, &bop, NULL);
        if (bw && bop == OP_Select && bw[3] == cond)
        {
            w[5] = bw[5];
            *mutated_out = true;
            return 0;
        }
        /* Look through Bitcast(Select(c,x,y)) on an arm when the selected
         * value already exists in the outer result type. */
        if (aw && (aop == OP_Bitcast || aop == OP_CopyObject))
        {
            UINT32 rep = resolve_select_cast_arm(m, fn, a, cond, true, w[1]);
            if (rep && rep != a)
            {
                if (rep == b) return rep;
                w[4] = rep;
                *mutated_out = true;
                return 0;
            }
        }
        if (bw && (bop == OP_Bitcast || bop == OP_CopyObject))
        {
            UINT32 rep = resolve_select_cast_arm(m, fn, b, cond, false, w[1]);
            if (rep && rep != b)
            {
                if (rep == a) return rep;
                w[5] = rep;
                *mutated_out = true;
                return 0;
            }
        }
        return 0;
    }

    /* 7. Integer comparisons */
    if ((op == OP_IEqual || op == OP_INotEqual || op == OP_ULessThan || op == OP_ULessThanEqual
            || op == OP_UGreaterThan || op == OP_UGreaterThanEqual || op == OP_SLessThan
            || op == OP_SLessThanEqual || op == OP_SGreaterThan || op == OP_SGreaterThanEqual) && wc == 5)
    {
        UINT32 a = w[3], b = w[4], va = 0, vb = 0;
        bool ca = is_const32(m, a, &va), cb = is_const32(m, b, &vb);
        if (a == b)
        {
            bool eq_true = (op == OP_IEqual || op == OP_ULessThanEqual || op == OP_UGreaterThanEqual
                    || op == OP_SLessThanEqual || op == OP_SGreaterThanEqual);
            return mod_get_const_bool(m, eq_true);
        }
        if (ca && cb)
        {
            bool r = false;
            switch (op)
            {
            case OP_IEqual:            r = (va == vb); break;
            case OP_INotEqual:         r = (va != vb); break;
            case OP_ULessThan:         r = (va < vb); break;
            case OP_ULessThanEqual:    r = (va <= vb); break;
            case OP_UGreaterThan:      r = (va > vb); break;
            case OP_UGreaterThanEqual: r = (va >= vb); break;
            case OP_SLessThan:         r = ((INT32)va < (INT32)vb); break;
            case OP_SLessThanEqual:    r = ((INT32)va <= (INT32)vb); break;
            case OP_SGreaterThan:      r = ((INT32)va > (INT32)vb); break;
            case OP_SGreaterThanEqual: r = ((INT32)va >= (INT32)vb); break;
            default: break;
            }
            return mod_get_const_bool(m, r);
        }
        if (op == OP_ULessThan && cb && vb == 0u) return mod_get_const_bool(m, false);
        if (op == OP_UGreaterThanEqual && cb && vb == 0u) return mod_get_const_bool(m, true);
        if (op == OP_UGreaterThan && cb && vb == UINT32_MAX) return mod_get_const_bool(m, false);
        if (op == OP_ULessThanEqual && cb && vb == UINT32_MAX) return mod_get_const_bool(m, true);

        /* Exact self-lane ballot extraction:
         * ((Ballot(Subgroup, pred).x >> lane_id) & 1) != 0  ==>  pred
         * (Ballot(Subgroup, pred).x & (1 << lane_id)) != 0  ==>  pred
         * Also handles OpNot(Ballot.x) and OpIEqual(..., 0) ==> OpLogicalNot(pred). */
        if ((op == OP_IEqual || op == OP_INotEqual) && (ca ^ cb)
                && (ca ? va : vb) == 0u && m->var_subgroup_local_id
                && m->ballot_self)
        {
            UINT32 lhs = ca ? b : a;
            UINT16 lop = 0, mop = 0;
            UINT32 lwc = 0;
            const UINT32 *lw = get_fn_def(m, fn, lhs, &lop, &lwc);
            UINT32 mask_id = 0, lane_id = 0;
            if (lw && lop == OP_BitwiseAnd && lwc == 5)
            {
                UINT32 cval = 0, other = 0;
                if (is_const32(m, lw[4], &cval) && cval == 1u) other = lw[3];
                else if (is_const32(m, lw[3], &cval) && cval == 1u) other = lw[4];
                if (other)
                {
                    UINT16 shop = 0;
                    UINT32 shwc = 0;
                    const UINT32 *shw = get_fn_def(m, fn, other, &shop, &shwc);
                    if (shw && shop == OP_ShiftRightLogical && shwc == 5)
                    {
                        mask_id = shw[3];
                        lane_id = shw[4];
                    }
                }
                else
                {
                    int side;
                    for (side = 0; side < 2; ++side)
                    {
                        UINT32 cand = side ? lw[3] : lw[4];
                        UINT16 shop = 0;
                        UINT32 shwc = 0, one = 0;
                        const UINT32 *shw = get_fn_def(m, fn, cand, &shop, &shwc);
                        if (shw && shop == OP_ShiftLeftLogical && shwc == 5
                                && is_const32(m, shw[3], &one) && one == 1u)
                        {
                            mask_id = side ? lw[4] : lw[3];
                            lane_id = shw[4];
                            break;
                        }
                    }
                }
            }
            if (mask_id && lane_id)
            {
                UINT16 ldop = 0;
                const UINT32 *ldw = get_fn_def(m, fn, lane_id, &ldop, NULL);
                if (ldw && ldop == OP_Load && ldw[3] == m->var_subgroup_local_id)
                {
                    bool inv = (op == OP_IEqual);
                    const UINT32 *mw = get_fn_def(m, fn, mask_id, &mop, NULL);
                    UINT32 pred;
                    if (mw && mop == OP_Not)
                    {
                        inv = !inv;
                        mask_id = mw[3];
                        mw = get_fn_def(m, fn, mask_id, &mop, NULL);
                    }
                    if ((pred = get_self_ballot_predicate(m, fn, mask_id)))
                    {
                        UINT32 nw[4] = {(4u << 16) | OP_LogicalNot, m->t_bool, w[2], pred}, noff;

                        if (!inv) return pred;
                        if ((noff = wp_alloc(&m->wp, nw, ARRAY_SIZE(nw))) != UINT32_MAX)
                        {
                            in->op = OP_LogicalNot;
                            in->wc = ARRAY_SIZE(nw);
                            in->w_off = noff;
                            *mutated_out = true;
                            return 0;
                        }
                    }
                    /* Each ballot's SSA definition dominates this use, so
                     * the lane contributed to both ballots. Other lanes'
                     * bits cannot affect the bit being queried here. */
                    if (mw && (mw[0] >> 16) == 5 && m->entry_exec_model == 5u /* GLCompute */
                            && ((!inv && (mop == OP_BitwiseAnd || mop == OP_BitwiseOr)) || mop == OP_BitwiseXor))
                    {
                        UINT32 p0 = get_self_ballot_predicate(m, fn, mw[3]);
                        UINT32 p1 = get_self_ballot_predicate(m, fn, mw[4]);

                        if (p0 && p1)
                        {
                            UINT16 bool_op = mop == OP_BitwiseAnd ? OP_LogicalAnd : mop == OP_BitwiseOr ?
                                    OP_LogicalOr : inv ? OP_LogicalEqual : OP_LogicalNotEqual;
                            w[0] = (5u << 16) | bool_op;
                            w[3] = p0;
                            w[4] = p1;
                            in->op = bool_op;
                            *mutated_out = true;
                            return 0;
                        }
                    }
                }
            }
        }

        /* IEqual/INotEqual(Select(c, K1, K2), K) -> exact bool! (collapses pc_var checks!) */
        if ((op == OP_IEqual || op == OP_INotEqual) && (ca ^ cb))
        {
            UINT32 sel = ca ? b : a, kval = ca ? va : vb;
            UINT16 sop = 0;
            const UINT32 *sw = get_fn_def(m, fn, sel, &sop, NULL);
            if (sw && sop == OP_Select)
            {
                UINT32 k1 = 0, k2 = 0;
                if (is_const32(m, sw[4], &k1) && is_const32(m, sw[5], &k2))
                {
                    bool m1 = (op == OP_IEqual) ? (k1 == kval) : (k1 != kval);
                    bool m2 = (op == OP_IEqual) ? (k2 == kval) : (k2 != kval);
                    if (m1 && m2) return mod_get_const_bool(m, true);
                    if (!m1 && !m2) return mod_get_const_bool(m, false);
                    if (m1 && !m2) return sw[3];
                    /* !m1 && m2 -> LogicalNot(sw[3]) */
                    {
                        UINT32 nw[4], noff;
                        nw[0] = (4u << 16) | OP_LogicalNot; nw[1] = m->t_bool; nw[2] = w[2]; nw[3] = sw[3];
                        noff = wp_alloc(&m->wp, nw, 4);
                        if (noff != UINT32_MAX) { in->op = OP_LogicalNot; in->wc = 4; in->w_off = noff; *mutated_out = true; return 0; }
                    }
                }
            }
        }
        return 0;
    }

    /* 8. Integer unary / binary / shift / bitfield ops (32-bit exact) */
    if ((w[1] == m->t_u32 || w[1] == m->t_i32))
    {
        UINT32 tid = w[1];
        if ((op == OP_Not || op == OP_SNegate || op == OP_BitReverse || op == OP_BitCount) && wc == 4)
        {
            UINT32 va = 0;
            UINT16 aop = 0;
            const UINT32 *aw;
            if (is_const32(m, w[3], &va))
            {
                if (op == OP_Not) return mod_get_const32(m, tid, ~va);
                if (op == OP_SNegate) return mod_get_const32(m, tid, (UINT32)(-(INT32)va));
                if (op == OP_BitCount)
                {
                    UINT32 c = 0, x = va;
                    while (x) { x &= x - 1u; c++; }
                    return mod_get_const32(m, tid, c);
                }
                if (op == OP_BitReverse)
                {
                    UINT32 r = 0, k;
                    for (k = 0; k < 32u; ++k) if ((va >> k) & 1u) r |= (1u << (31u - k));
                    return mod_get_const32(m, tid, r);
                }
            }
            aw = get_fn_def(m, fn, w[3], &aop, NULL);
            if (aw && aop == op && (op == OP_Not || op == OP_SNegate || op == OP_BitReverse))
                return aw[3];
            return 0;
        }

        if (wc == 5 && (op == OP_IAdd || op == OP_ISub || op == OP_IMul || op == OP_UDiv || op == OP_UMod
                || op == OP_BitwiseAnd || op == OP_BitwiseOr || op == OP_BitwiseXor
                || op == OP_ShiftLeftLogical || op == OP_ShiftRightLogical || op == OP_ShiftRightArithmetic))
        {
            UINT32 a = w[3], b = w[4], va = 0, vb = 0;
            bool ca = is_const32(m, a, &va), cb = is_const32(m, b, &vb);
            if (ca && cb)
            {
                switch (op)
                {
                case OP_IAdd:        return mod_get_const32(m, tid, va + vb);
                case OP_ISub:        return mod_get_const32(m, tid, va - vb);
                case OP_IMul:        return mod_get_const32(m, tid, va * vb);
                case OP_UDiv:        if (vb) return mod_get_const32(m, tid, va / vb); break;
                case OP_UMod:        if (vb) return mod_get_const32(m, tid, va % vb); break;
                case OP_BitwiseAnd:  return mod_get_const32(m, tid, va & vb);
                case OP_BitwiseOr:   return mod_get_const32(m, tid, va | vb);
                case OP_BitwiseXor:  return mod_get_const32(m, tid, va ^ vb);
                case OP_ShiftLeftLogical:     if (vb < 32u) return mod_get_const32(m, tid, va << vb); break;
                case OP_ShiftRightLogical:    if (vb < 32u) return mod_get_const32(m, tid, va >> vb); break;
                case OP_ShiftRightArithmetic: if (vb < 32u) return mod_get_const32(m, tid, (UINT32)((INT32)va >> vb)); break;
                default: break;
                }
                return 0;
            }
            /* One of two constants with a third one is one of two constants. */
            if (m->full_masks && ca != cb && (op == OP_BitwiseAnd || op == OP_BitwiseOr || op == OP_BitwiseXor))
            {
                UINT32 k = ca ? va : vb, t = 0, f = 0, nw[6], off;
                UINT16 sop = 0;
                const UINT32 *sw = get_fn_def(m, fn, ca ? b : a, &sop, NULL);

                if (sw && sop == OP_Select && is_const32(m, sw[4], &t) && is_const32(m, sw[5], &f))
                {
                    nw[0] = (6u << 16) | OP_Select;
                    nw[1] = tid;
                    nw[2] = m->wp.data[in->w_off + 2u];
                    nw[3] = sw[3];
                    nw[4] = mod_get_const32(m, tid, op == OP_BitwiseAnd ? t & k : op == OP_BitwiseOr ? t | k : t ^ k);
                    nw[5] = mod_get_const32(m, tid, op == OP_BitwiseAnd ? f & k : op == OP_BitwiseOr ? f | k : f ^ k);
                    if (nw[4] && nw[4] == nw[5]) return nw[4];
                    if (nw[4] && nw[5] && (off = wp_alloc(&m->wp, nw, ARRAY_SIZE(nw))) != UINT32_MAX)
                    {
                        in->op = OP_Select;
                        in->wc = ARRAY_SIZE(nw);
                        in->w_off = off;
                        *mutated_out = true;
                        return 0;
                    }
                }
            }
            switch (op)
            {
            case OP_IAdd:
                if (cb && vb == 0u) return a;
                if (ca && va == 0u) return b;
                /* (x + C1) + C2 -> x + (C1 + C2) */
                if (cb)
                {
                    UINT16 aop = 0;
                    const UINT32 *aw = get_fn_def(m, fn, a, &aop, NULL);
                    UINT32 c1 = 0;
                    if (aw && aop == OP_IAdd && is_const32(m, aw[4], &c1))
                    {
                        UINT32 x = aw[3], nc = mod_get_const32(m, tid, c1 + vb);
                        if (nc) { w = m->wp.data + in->w_off; w[3] = x; w[4] = nc; *mutated_out = true; }
                        return 0;
                    }
                }
                break;
            case OP_ISub:
                if (cb && vb == 0u) return a;
                if (a == b) return mod_get_const32(m, tid, 0u);
                break;
            case OP_IMul:
                if ((cb && vb == 0u) || (ca && va == 0u)) return mod_get_const32(m, tid, 0u);
                if (cb && vb == 1u) return a;
                if (ca && va == 1u) return b;
                break;
            case OP_UDiv:
                if (cb && vb == 1u) return a;
                break;
            case OP_BitwiseAnd:
                if ((cb && vb == 0u) || (ca && va == 0u)) return mod_get_const32(m, tid, 0u);
                if (cb && vb == UINT32_MAX) return a;
                if (ca && va == UINT32_MAX) return b;
                if (a == b) return a;
                if (cb)
                {
                    UINT16 aop = 0;
                    const UINT32 *aw = get_fn_def(m, fn, a, &aop, NULL);
                    UINT32 c1 = 0;
                    if (aw && aop == OP_BitwiseAnd && is_const32(m, aw[4], &c1))
                    {
                        UINT32 x = aw[3], nc = mod_get_const32(m, tid, c1 & vb);
                        if (nc) { w = m->wp.data + in->w_off; w[3] = x; w[4] = nc; *mutated_out = true; }
                        return 0;
                    }
                }
                break;
            case OP_BitwiseOr:
                if (cb && vb == 0u) return a;
                if (ca && va == 0u) return b;
                if ((cb && vb == UINT32_MAX) || (ca && va == UINT32_MAX)) return mod_get_const32(m, tid, UINT32_MAX);
                if (a == b) return a;
                if (cb)
                {
                    UINT16 aop = 0;
                    const UINT32 *aw = get_fn_def(m, fn, a, &aop, NULL);
                    UINT32 c1 = 0;
                    if (aw && aop == OP_BitwiseOr && is_const32(m, aw[4], &c1))
                    {
                        UINT32 x = aw[3], nc = mod_get_const32(m, tid, c1 | vb);
                        if (nc) { w = m->wp.data + in->w_off; w[3] = x; w[4] = nc; *mutated_out = true; }
                        return 0;
                    }
                }
                break;
            case OP_BitwiseXor:
                if (cb && vb == 0u) return a;
                if (ca && va == 0u) return b;
                if (a == b) return mod_get_const32(m, tid, 0u);
                break;
            case OP_ShiftLeftLogical:
            case OP_ShiftRightLogical:
            case OP_ShiftRightArithmetic:
                if (cb && vb == 0u) return a;
                if (ca && va == 0u) return mod_get_const32(m, tid, 0u);
                break;
            default:
                break;
            }
            return 0;
        }

        if ((op == OP_BitFieldUExtract || op == OP_BitFieldSExtract) && wc == 6)
        {
            UINT32 base = 0, off = 0, cnt = 0;
            if (is_const32(m, w[4], &off) && is_const32(m, w[5], &cnt))
            {
                if (cnt == 0u) return mod_get_const32(m, tid, 0u);
                if (off == 0u && cnt == 32u) return w[3];
                if (is_const32(m, w[3], &base) && off + cnt <= 32u)
                {
                    UINT32 mask = (cnt == 32u) ? UINT32_MAX : ((1u << cnt) - 1u);
                    UINT32 v = (base >> off) & mask;
                    if (op == OP_BitFieldSExtract && cnt < 32u && (v & (1u << (cnt - 1u))))
                        v |= ~mask;
                    return mod_get_const32(m, tid, v);
                }
            }
            return 0;
        }

        if (op == OP_ExtInst && wc >= 7 && w[3] == m->glsl_ext_id)
        {
            UINT32 gop = w[4], va = 0, vb = 0;
            if ((gop == GLSL_UMin || gop == GLSL_UMax || gop == GLSL_SMin || gop == GLSL_SMax) && wc == 7)
            {
                if (w[5] == w[6]) return w[5];
                if (is_const32(m, w[5], &va) && is_const32(m, w[6], &vb))
                {
                    UINT32 r = (gop == GLSL_UMin) ? (va < vb ? va : vb)
                             : (gop == GLSL_UMax) ? (va > vb ? va : vb)
                             : (gop == GLSL_SMin) ? ((INT32)va < (INT32)vb ? va : vb)
                             : ((INT32)va > (INT32)vb ? va : vb);
                    return mod_get_const32(m, tid, r);
                }
            }
        }
    }

    if (is_group_vote_op(op) && (wc == 4u || wc == 5u))
    {
        UINT32 pred = (op == OP_GroupNonUniformAll || op == OP_GroupNonUniformAny) ? w[4] : w[3];
        UINT16 pop = 0;
        const UINT32 *pw;
        bool bv;
        if (is_const_bool(m, pred, &bv)) return mod_get_const_bool(m, bv);
        if (id_is_uniform(m, pred)) return pred;
        pw = get_fn_def(m, fn, pred, &pop, NULL);
        if (pw && is_group_vote_op(pop))
        {
            /* A vote's result is identical in every active invocation; voting it again in the
             * same block cannot change it. */
            UINT32 inner = pw[2];
            if (inner < m->bound && m->id_fdef_inst[inner] >= 0
                    && fn->insts[m->id_fdef_inst[inner]].bb == in->bb)
                return inner;
        }
    }

    /* A broadcast/shuffle of a subgroup-uniform value is that value. */
    if ((op == OP_GroupNonUniformBroadcastFirst && wc == 5)
            || (op == OP_GroupNonUniformBroadcast && wc == 6)
            || (op == OP_GroupNonUniformQuadBroadcast && wc == 6))
    {
        if (w[4] < m->id_cap && id_is_uniform(m, w[4])) return w[4];
    }

    /* Same-BB subgroup operation CSE. Active-invocation masks are constant
     * within a block, so identical group operations produce the same result. */
    if ((op >= OP_GroupNonUniformAll && op <= OP_GroupNonUniformQuadSwap) || is_group_vote_op(op))
    {
        INT32 prev_i;
        for (prev_i = in->prev; prev_i >= 0; prev_i = fn->insts[prev_i].prev)
        {
            const struct opt_inst *pin = &fn->insts[prev_i];
            const UINT32 *pw;
            UINT32 k;
            bool same = true;
            if (pin->dead || pin->op != op || pin->wc != wc) continue;
            pw = m->wp.data + pin->w_off;
            if (pw[1] != w[1]) continue;
            for (k = 3; k < wc; ++k)
            {
                if (pw[k] != w[k]) { same = false; break; }
            }
            if (same) return pw[2];
        }
    }

    return 0;
}

/* Scoped GVN/CSE hash table + Branch-Fact propagation over dominator tree */
struct gvn_entry
{
    UINT32 hash;
    INT32  inst_idx; /* -1 = empty */
    UINT32 res_id;
    UINT32 memory;   /* the state it was read in, see find_memory_states, 0 if it can't change */
};

struct gvn_undo
{
    UINT32 slot;
    struct gvn_entry prev;
};

struct fact_undo
{
    UINT32 id;
    UINT32 prev_fact;
};

static UINT32 hash_inst(const struct spv_mod *m, const struct opt_inst *in)
{
    const UINT32 *w = m->wp.data + in->w_off;
    UINT32 h = ((UINT32)in->op * 2654435761u) ^ (w[1] * 2246822519u);
    UINT32 rid = w[2];
    UINT32 decor = (rid < m->id_cap) ? (m->id_flags[rid] & (IDF_NONUNIFORM | IDF_NOCONTRACT | IDF_OTHER_DECOR)) : 0u;
    UINT32 k;
    h ^= decor * 3266489917u;
    if (is_commutative_int_op(in->op) && in->wc == 5)
    {
        UINT32 a = w[3], b = w[4];
        if (a > b) { UINT32 t = a; a = b; b = t; }
        h = (h * 16777619u) ^ a;
        h = (h * 16777619u) ^ b;
    }
    else
    {
        for (k = 3; k < in->wc; ++k)
            h = (h * 16777619u) ^ w[k];
    }
    return h ? h : 1u;
}

static bool inst_gvn_equal(const struct spv_mod *m, const struct opt_inst *a, const struct opt_inst *b)
{
    const UINT32 *wa = m->wp.data + a->w_off;
    const UINT32 *wb = m->wp.data + b->w_off;
    UINT32 da, db, k;
    if (a->op != b->op || a->wc != b->wc || wa[1] != wb[1]) return false;
    da = (wa[2] < m->id_cap) ? (m->id_flags[wa[2]] & (IDF_NONUNIFORM | IDF_NOCONTRACT | IDF_OTHER_DECOR)) : 0u;
    db = (wb[2] < m->id_cap) ? (m->id_flags[wb[2]] & (IDF_NONUNIFORM | IDF_NOCONTRACT | IDF_OTHER_DECOR)) : 0u;
    if (da != db) return false;
    if (is_commutative_int_op(a->op) && a->wc == 5)
    {
        return (wa[3] == wb[3] && wa[4] == wb[4]) || (wa[3] == wb[4] && wa[4] == wb[3]);
    }
    for (k = 3; k < a->wc; ++k)
        if (wa[k] != wb[k]) return false;
    return true;
}

static bool select_type_ok(const struct spv_mod *m, UINT32 tid)
{
    INT32 gi;
    UINT16 op;
    if (tid >= m->id_cap) return false;
    gi = m->id_gdef[tid];
    if (gi < 0) return false;
    op = m->ginsts[gi].op;
    if (op == OP_TypeBool || op == OP_TypeInt || op == OP_TypeFloat) return true;
    if (op == OP_TypeVector)
    {
        UINT32 comp = m->wp.data[m->ginsts[gi].w_off + 2];
        INT32 cgi;
        if (comp >= m->id_cap) return false;
        cgi = m->id_gdef[comp];
        if (cgi < 0) return false;
        op = m->ginsts[cgi].op;
        return op == OP_TypeBool || op == OP_TypeInt || op == OP_TypeFloat;
    }
    return false;
}

static bool value_avail_at_header(const struct spv_mod *m, const struct opt_fn *fn, UINT32 val, UINT32 hb)
{
    INT32 fi, ii;
    if (val >= m->id_cap) return false;
    fi = m->id_fdef_fn[val];
    if (fi < 0) return true; /* module-scope constant/undef/global */
    if (fi != (INT32)(fn - m->fns)) return false;
    ii = m->id_fdef_inst[val];
    if (ii < 0) return true; /* function parameter */
    if (fn->insts[ii].dead) return false;
    if (fn->insts[ii].bb == hb) return true;
    return bb_dominates(fn, fn->insts[ii].bb, hb);
}

static bool fn_if_convert_phis(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 n = fn->bb_cnt, b;
    bool changed = false;

    if (n < 3u || m->id_cap == 0) return true;

    for (b = 0; b < n; ++b)
    {
        UINT32 preds[2], hb;
        UINT32 mlbl = fn->bbs[b].label_id;
        INT32 ii;

        if (fn->bbs[b].pred_cnt != 2u) continue;
        if (fn->bbs[b].rpo_idx == UINT32_MAX) continue;
        preds[0] = fn->preds[fn->bbs[b].pred_off];
        preds[1] = fn->preds[fn->bbs[b].pred_off + 1u];
        if (preds[0] == preds[1]) continue;

        for (hb = 0; hb < n; ++hb)
        {
            struct opt_bb *hbb = &fn->bbs[hb];
            INT32 last;
            const UINT32 *hw;
            UINT32 cond, tl, fl, other, tlbl, flbl;
            bool converted = false;

            if (hb == b || hbb->merge_bb != b) continue;
            last = hbb->last;
            if (last < 0) continue;
            if (fn->insts[last].op != OP_BranchConditional || fn->insts[last].wc < 4u) continue;
            hw = m->wp.data + fn->insts[last].w_off;
            cond = hw[1];
            tl = hw[2];
            fl = hw[3];
            if (tl == fl) continue;
            if (cond >= m->id_cap || (m->t_bool && m->id_type[cond] != m->t_bool)) continue;

            /* One arm branches straight to the merge; the other executes a
             * structured region whose single exit block is the merge's other
             * predecessor.  Both incoming values must be available before the
             * branch, so selecting at the merge is independent of the arm CFG. */
            if ((tl == mlbl) == (fl == mlbl)) continue;
            if (preds[0] == hb) other = preds[1];
            else if (preds[1] == hb) other = preds[0];
            else continue;
            if (other >= n || other == hb || other == b) continue;
            if (fn->bbs[other].last < 0) continue;
            if (fn->insts[fn->bbs[other].last].op != OP_Branch) continue;
            if (m->wp.data[fn->insts[fn->bbs[other].last].w_off + 1] != mlbl) continue;
            if (tl == mlbl)
            {
                tlbl = hbb->label_id;
                flbl = fn->bbs[other].label_id;
            }
            else
            {
                tlbl = fn->bbs[other].label_id;
                flbl = hbb->label_id;
            }

            {
                UINT32 *cand = NULL, cand_cnt = 0, cand_cap = 0, ci;
                INT32 before = -1;

                for (ii = fn->bbs[b].first; ii >= 0; ii = fn->insts[ii].next)
                {
                    struct opt_inst *in = &fn->insts[ii];
                    const UINT32 *w;
                    UINT32 wc, k, tid, vt = 0, vf = 0;
                    bool ft = false, ff = false;

                    if (in->op != OP_Phi)
                    {
                        before = ii;
                        break;
                    }
                    if (in->dead) continue;
                    w = m->wp.data + in->w_off;
                    wc = in->wc;
                    if (wc < 5u) continue;
                    tid = w[1];
                    if (!select_type_ok(m, tid)) continue;
                    for (k = 3; k + 1u < wc; k += 2u)
                    {
                        if (w[k + 1u] == tlbl) { vt = w[k]; ft = true; }
                        if (w[k + 1u] == flbl) { vf = w[k]; ff = true; }
                    }
                    if (!ft || !ff) continue;
                    if (!value_avail_at_header(m, fn, vt, hb)
                            || !value_avail_at_header(m, fn, vf, hb))
                        continue;
                    if (cand_cnt >= cand_cap)
                    {
                        UINT32 ncap = cand_cap ? cand_cap * 2u : 16u;
                        UINT32 *nc = cand ? HeapReAlloc(GetProcessHeap(), 0, cand, ncap * sizeof(UINT32))
                                          : HeapAlloc(GetProcessHeap(), 0, ncap * sizeof(UINT32));
                        if (!nc)
                        {
                            HeapFree(GetProcessHeap(), 0, cand);
                            return false;
                        }
                        cand = nc;
                        cand_cap = ncap;
                    }
                    cand[cand_cnt++] = (UINT32)ii;
                }

                for (ci = 0; ci < cand_cnt; ++ci)
                {
                    struct opt_inst *in = &fn->insts[cand[ci]];
                    const UINT32 *w = m->wp.data + in->w_off;
                    UINT32 nw[6], noff;

                    nw[0] = (6u << 16) | OP_Select;
                    nw[1] = w[1];
                    nw[2] = w[2];
                    nw[3] = cond;
                    nw[4] = 0;
                    nw[5] = 0;
                    {
                        UINT32 k;
                        for (k = 3; k + 1u < in->wc; k += 2u)
                        {
                            if (w[k + 1u] == tlbl) nw[4] = w[k];
                            if (w[k + 1u] == flbl) nw[5] = w[k];
                        }
                    }
                    noff = wp_alloc(&m->wp, nw, 6);
                    if (noff == UINT32_MAX)
                    {
                        HeapFree(GetProcessHeap(), 0, cand);
                        return false;
                    }
                    bb_unlink_inst(fn, cand[ci]);
                    in->op = OP_Select;
                    in->wc = 6;
                    in->w_off = noff;
                    bb_insert_before(fn, b, before, (INT32)cand[ci]);
                    changed = true;
                    converted = true;
                }
                HeapFree(GetProcessHeap(), 0, cand);
            }
            if (converted) break;
        }
    }
    if (changed && changed_out) *changed_out = true;
    return true;
}

struct speculate_arm_cand
{
    UINT32 hb, arm, arm2, merge;
    bool   arm_true;
};

/* Where a function reads memory that need not be there. That's resources in an array of descriptors, which is how the
 * guest's descriptor heaps are bound: a guest may well test a flag before it touches a heap slot that holds nothing, or
 * something long gone, and reading through such a descriptor can fault. It's also variables with an index that may be
 * out of range. What was already read on the way to a branch, and only that, may be read ahead of it. */
struct resource_use
{
    UINT32 base, index, bb, next;
};

struct resource_uses
{
    struct resource_use *uses;
    UINT32 cnt, heads[1024];
};

enum resource_access
{
    RESOURCE_NONE,    /* no access, or to something that is there in any case */
    RESOURCE_SLOT,
    RESOURCE_UNKNOWN,
};

static UINT32 get_pointee_type(const struct spv_mod *m, UINT32 type)
{
    if (type >= m->id_cap || m->id_gdef[type] < 0 || m->ginsts[m->id_gdef[type]].op != OP_TypePointer) return 0;
    type = m->wp.data[m->ginsts[m->id_gdef[type]].w_off + 3];
    return type < m->id_cap && m->id_gdef[type] >= 0 ? type : 0;
}

/* Whether an access chain with the words W goes to an element that VAR_TYPE, a pointer, has for sure. */
static bool is_chain_in_bounds(const struct spv_mod *m, const struct opt_fn *fn, UINT32 var_type, const UINT32 *w, UINT32 wc)
{
    UINT32 type, length, limit, i;
    const UINT32 *def;
    UINT16 op;

    for (i = 4; i < wc; ++i) if (!is_const32(m, w[i], &limit)) break;
    if (i == wc) return true;
    if (wc != 5u || !(type = get_pointee_type(m, var_type)) || m->ginsts[m->id_gdef[type]].op != OP_TypeArray
            || !is_const32(m, m->wp.data[m->ginsts[m->id_gdef[type]].w_off + 3], &length))
        return false;
    if (!(def = get_fn_def(m, fn, w[4], &op, &wc))) return false;
    if (op == OP_ExtInst && wc == 7u && def[3] == m->glsl_ext_id && def[4] == GLSL_UMin)
        return (is_const32(m, def[5], &limit) && limit < length) || (is_const32(m, def[6], &limit) && limit < length);
    if (op == OP_BitwiseAnd)
        return (is_const32(m, def[3], &limit) && limit < length) || (is_const32(m, def[4], &limit) && limit < length);
    return false;
}

static enum resource_access get_resource_access(const struct spv_mod *m, const struct opt_fn *fn,
        const struct opt_inst *in, UINT32 *base, UINT32 *index)
{
    const UINT32 *w = m->wp.data + in->w_off, *def, *chain = NULL;
    UINT32 id, wc = 0, type, storage;
    const struct opt_ginst *var;
    bool data = in->op == OP_Load;
    UINT16 op;

    switch (in->op)
    {
    case OP_Load: case OP_ArrayLength:
        id = w[3];
        break;
    case OP_ImageFetch: case OP_ImageRead: case OP_ImageGather: case OP_ImageDrefGather:
    case OP_ImageSampleExplicitLod: case OP_ImageSampleDrefExplicit:
    case OP_ImageSampleImplicitLod: case OP_ImageSampleDrefImplicit:
    case OP_ImageSampleProjImplicit: case OP_ImageSampleProjExplicit:
    case OP_ImageQuerySizeLod: case OP_ImageQueryLevels: case OP_ImageQuerySamples: case OP_ImageQueryLod:
        id = w[3];
        while ((def = get_fn_def(m, fn, id, &op, NULL)) && (op == OP_SampledImage || op == OP_Image || op == OP_CopyObject))
            id = def[3];
        if (!def || op != OP_Load) return RESOURCE_UNKNOWN;
        if (m->id_flags[id] & IDF_PURE_META_IMG) return RESOURCE_NONE;
        id = def[3];
        break;
    default:
        return RESOURCE_NONE;
    }
    if (id < m->id_cap && (m->id_flags[id] & IDF_PURE_META_IMG)) return RESOURCE_NONE;

    *base = id;
    *index = 0;
    if ((def = get_fn_def(m, fn, id, &op, &wc)))
    {
        if (op == OP_Variable) return RESOURCE_NONE;
        if (op != OP_AccessChain || wc < 5u) return RESOURCE_UNKNOWN;
        chain = def;
        *base = chain[3];
        *index = chain[4];
        if ((def = get_fn_def(m, fn, *base, &op, NULL)))
        {
            if (op != OP_Variable) return RESOURCE_UNKNOWN;
            if (is_chain_in_bounds(m, fn, def[1], chain, wc)) return RESOURCE_NONE;
            *base = id;
            *index = 0;
            return RESOURCE_SLOT;
        }
    }
    if (*base >= m->id_cap || m->id_gdef[*base] < 0) return RESOURCE_UNKNOWN;
    var = &m->ginsts[m->id_gdef[*base]];
    if (var->op != OP_Variable) return RESOURCE_UNKNOWN;
    type = m->wp.data[var->w_off + 1];
    storage = m->wp.data[var->w_off + 3];
    if (data && storage == SC_UniformConstant) return RESOURCE_NONE; /* takes the handle, reads nothing through it */
    if (storage != SC_Uniform && storage != SC_StorageBuffer && storage != SC_UniformConstant)
    {
        /* The host checks the bounds of push constants no more than those of variables. */
        if (!chain || is_chain_in_bounds(m, fn, type, chain, wc)) return RESOURCE_NONE;
        *base = id;
        *index = 0;
        return RESOURCE_SLOT;
    }
    if (!(type = get_pointee_type(m, type))) return RESOURCE_UNKNOWN;
    op = m->ginsts[m->id_gdef[type]].op;
    return op == OP_TypeRuntimeArray || op == OP_TypeArray ? RESOURCE_SLOT : RESOURCE_NONE;
}

static UINT32 resource_hash(UINT32 base, UINT32 index)
{
    UINT32 hash = (base * 0x9e3779b1u) ^ (index * 0x85ebca6bu);

    return (hash ^ (hash >> 16)) & 1023u;
}

static bool collect_resource_uses(const struct spv_mod *m, const struct opt_fn *fn, struct resource_uses *uses)
{
    UINT32 b, base, index, head;
    INT32 ii;

    if (!uses->uses && !(uses->uses = HeapAlloc(GetProcessHeap(), 0, (fn->inst_cnt + 1u) * sizeof(*uses->uses)))) return false;
    memset(uses->heads, 0xff, sizeof(uses->heads));
    uses->cnt = 0;
    for (b = 0; b < fn->bb_cnt; ++b)
    {
        for (ii = fn->bbs[b].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const struct opt_inst *in = &fn->insts[ii];

            if (in->dead || (in->op >= OP_ImageQuerySizeLod && in->op <= OP_ImageQuerySamples) || in->op == OP_ArrayLength
                    || get_resource_access(m, fn, in, &base, &index) != RESOURCE_SLOT)
                continue;
            head = resource_hash(base, index);
            uses->uses[uses->cnt].base = base;
            uses->uses[uses->cnt].index = index;
            uses->uses[uses->cnt].bb = b;
            uses->uses[uses->cnt].next = uses->heads[head];
            uses->heads[head] = uses->cnt++;
        }
    }
    return true;
}

static bool resource_read_before(const struct opt_fn *fn, const struct resource_uses *uses, UINT32 base, UINT32 index, UINT32 b)
{
    UINT32 i;

    for (i = uses->heads[resource_hash(base, index)]; i != UINT32_MAX; i = uses->uses[i].next)
        if (uses->uses[i].base == base && uses->uses[i].index == index && bb_dominates(fn, uses->uses[i].bb, b)) return true;
    return false;
}

/* Whether IN, as far as it reads memory, can do so at the end of block B, which dominates it. */
static bool is_readable_at(const struct spv_mod *m, const struct opt_fn *fn, const struct resource_uses *uses,
        const struct opt_inst *in, UINT32 b)
{
    UINT32 base, index;

    switch (get_resource_access(m, fn, in, &base, &index))
    {
    case RESOURCE_NONE: return true;
    case RESOURCE_SLOT: return resource_read_before(fn, uses, base, index, b);
    default: return false;
    }
}

/* Whether calling the function FN_ID has no effect but the result and can't fault. */
static bool is_speculatable_call(const struct spv_mod *m, UINT32 fn_id)
{
    const struct opt_fn *fn = NULL;
    UINT32 i, b, base, index;
    INT32 ii;

    if (fn_id >= m->id_cap || !(m->id_flags[fn_id] & IDF_PURE_FN)) return false;
    for (i = 0; i < m->fn_cnt; ++i) if (!m->fns[i].dead && m->fns[i].fn_id == fn_id) fn = &m->fns[i];
    if (!fn) return false;
    for (b = 0; b < fn->bb_cnt; ++b)
    {
        if (fn->bbs[b].is_loop_hdr) return false;
        for (ii = fn->bbs[b].first; ii >= 0; ii = fn->insts[ii].next)
            if (!fn->insts[ii].dead && get_resource_access(m, fn, &fn->insts[ii], &base, &index) != RESOURCE_NONE) return false;
    }
    return true;
}

/* What of the arm of a selection can run at the end of the header HB instead, with the merge phis choosing the value.
 * That takes operations that have no effect but their result and can't fault. What depends on the other lanes, group
 * operations and derivatives, also needs all lanes to take the same way (UNIFORM). */
static bool is_speculatable_arm_op(const struct spv_mod *m, const struct opt_fn *fn, const struct resource_uses *uses,
        const struct opt_inst *in, UINT32 hb, bool uniform)
{
    const UINT32 *w = m->wp.data + in->w_off;
    UINT32 divisor;

    if (!is_readable_at(m, fn, uses, in, hb)) return false;

    switch (in->op)
    {
    case OP_FunctionCall:
        return is_speculatable_call(m, w[3]);
    case OP_UDiv: case OP_UMod:
        return is_const32(m, w[4], &divisor) && divisor;
    case OP_ImageSampleImplicitLod: case OP_ImageSampleDrefImplicit:
    case OP_ImageSampleProjImplicit: case OP_ImageQueryLod:
    /* All, Any, BroadcastFirst, Ballot, BallotBitExtract, Shuffle and the KHR ballot, all and any */
    case 334: case 335: case 338: case 339: case 341: case 345: case 4421: case 4428: case 4429:
        return uniform;
    case OP_Select: case OP_Bitcast: case OP_CopyObject:
    case OP_Load: case OP_AccessChain: case OP_ArrayLength:
    case OP_Image: case OP_ImageFetch: case OP_SampledImage:
    case OP_ImageSampleExplicitLod: case OP_ImageSampleDrefExplicit: case OP_ImageSampleProjExplicit:
    case OP_ImageGather: case OP_ImageDrefGather: case OP_ImageRead:
    case OP_ImageQuerySizeLod: case OP_ImageQueryLevels: case OP_ImageQuerySamples:
    case OP_CompositeExtract: case OP_CompositeConstruct: case OP_CompositeInsert:
    case OP_VectorShuffle: case OP_VectorExtractDynamic: case OP_VectorInsertDynamic:
    case OP_IAdd: case OP_ISub: case OP_IMul:
    case OP_IAddCarry: case OP_ISubBorrow: case OP_UMulExtended: case OP_SMulExtended:
    case OP_FAdd: case OP_FSub: case OP_FMul: case OP_FDiv: case OP_FRem: case OP_FMod:
    case OP_SNegate: case OP_FNegate:
    case OP_ShiftRightLogical: case OP_ShiftRightArithmetic: case OP_ShiftLeftLogical:
    case OP_BitwiseAnd: case OP_BitwiseOr: case OP_BitwiseXor: case OP_Not:
    case OP_BitFieldInsert: case OP_BitFieldSExtract: case OP_BitFieldUExtract:
    case OP_BitReverse: case OP_BitCount:
    case OP_IEqual: case OP_INotEqual:
    case OP_UGreaterThan: case OP_UGreaterThanEqual: case OP_ULessThan: case OP_ULessThanEqual:
    case OP_SGreaterThan: case OP_SGreaterThanEqual: case OP_SLessThan: case OP_SLessThanEqual:
    case OP_FOrdEqual: case OP_FUnordEqual: case OP_FOrdNotEqual: case OP_FUnordNotEqual:
    case OP_FOrdLessThan: case OP_FUnordLessThan: case OP_FOrdGreaterThan: case OP_FUnordGreaterThan:
    case OP_FOrdLessThanEqual: case OP_FUnordLessThanEqual:
    case OP_FOrdGreaterThanEqual: case OP_FUnordGreaterThanEqual:
    case OP_FConvert: case OP_SConvert: case OP_UConvert:
    case OP_ConvertFToU: case OP_ConvertFToS: case OP_ConvertSToF: case OP_ConvertUToF:
    case OP_QuantizeToF16:
    case OP_LogicalEqual: case OP_LogicalNotEqual: case OP_LogicalOr: case OP_LogicalAnd: case OP_LogicalNot:
    case OP_Any: case OP_All: case OP_IsNan: case OP_IsInf: case OP_Ordered: case OP_Unordered:
        return true;
    case OP_ExtInst:
        /* All of GLSL.std.450 is, but Modf and Frexp, which store a result, and interpolation, which is up to the quad. */
        return w[3] == m->glsl_ext_id && w[4] != 35u && w[4] != 51u && !(w[4] >= 76u && w[4] <= 78u);
    default:
        return false;
    }
}

/* A straight-line selection arm whose instructions are all pure can execute
 * unconditionally: move the arm before the branch and replace the merge phis
 * with selects.  This removes the branch and phi moves without duplicating
 * any instruction. */
static bool fn_speculate_arms(struct spv_mod *m, struct opt_fn *fn, bool *changed_out, struct resource_uses *uses)
{
    UINT32 n = fn->bb_cnt, iter, b, count = 0;
    const UINT32 arm_slope = 8u, arm_base = 32u, min_arm = 1200u, min_cand = 3u;
    struct speculate_arm_cand *cands = NULL;
    UINT8 *used = NULL;
    bool changed = false;

    if (n < 3u) return true;
    cands = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(*cands));
    used = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(*used));
    if (!cands || !used)
    {
        HeapFree(GetProcessHeap(), 0, cands);
        HeapFree(GetProcessHeap(), 0, used);
        return false;
    }

    for (iter = 0; iter <= n; ++iter)
    {
        count = 0;
        memset(used, 0, n * sizeof(*used));
        if (!collect_resource_uses(m, fn, uses))
        {
            HeapFree(GetProcessHeap(), 0, cands);
            HeapFree(GetProcessHeap(), 0, used);
            return false;
        }
        for (b = 0; b < n; ++b)
        {
            struct opt_bb *hbb = &fn->bbs[b];
            struct opt_bb *abb, *mbb;
            struct opt_inst *last, *sel, *arm_last;
            const UINT32 *hw, *aw;
            UINT32 merge, arm, tl, fl, mlbl, cond, sc, arm_n = 0, arm_phi_n = 0;
            INT32 ii;
            bool arm_true;

            last = (hbb->last >= 0) ? &fn->insts[hbb->last] : NULL;
            if (!last || last->op != OP_BranchConditional || last->wc < 4u) continue;
            sel = (last->prev >= 0) ? &fn->insts[last->prev] : NULL;
            if (!sel || sel->op != OP_SelectionMerge) continue;
            merge = hbb->merge_bb;
            if (merge >= n || hbb->succ_cnt != 2u) continue;
            sc = hbb->succ_off;
            if (fn->succs[sc] == merge) arm = fn->succs[sc + 1u];
            else if (fn->succs[sc + 1u] == merge) arm = fn->succs[sc];
            else continue;
            if (arm >= n || arm == b) continue;
            if (used[b] || used[arm] || used[merge]) continue;
            abb = &fn->bbs[arm];
            mbb = &fn->bbs[merge];
            if (abb->is_merge_target || abb->is_cont_target || abb->is_loop_hdr) continue;
            if (abb->pred_cnt != 1u || fn->preds[abb->pred_off] != b) continue;
            if (mbb->pred_cnt != 2u) continue;
            if (!((fn->preds[mbb->pred_off] == b && fn->preds[mbb->pred_off + 1u] == arm)
                    || (fn->preds[mbb->pred_off] == arm && fn->preds[mbb->pred_off + 1u] == b)))
                continue;
            if (abb->succ_cnt != 1u || fn->succs[abb->succ_off] != merge) continue;
            if (abb->first < 0 || abb->last < 0) continue;
            arm_last = &fn->insts[abb->last];
            mlbl = mbb->label_id;
            if (arm_last->op != OP_Branch) continue;
            aw = m->wp.data + arm_last->w_off;
            if (arm_last->wc < 2u || aw[1] != mlbl) continue;
            hw = m->wp.data + last->w_off;
            cond = hw[1];
            tl = hw[2]; fl = hw[3];
            if (cond >= m->id_cap || (m->t_bool && m->id_type[cond] != m->t_bool)) continue;
            if ((tl == mlbl) == (fl == mlbl)) continue;
            arm_true = (tl == mlbl) ? false : true;
            if ((arm_true ? tl : fl) != abb->label_id) continue;
            /* All arm instructions except its branch must be pure. */
            for (ii = abb->first; ii >= 0 && (UINT32)ii != abb->last; ii = fn->insts[ii].next)
            {
                if (fn->insts[ii].dead) continue;
                if (!is_speculatable_arm_op(m, fn, uses, &fn->insts[ii], b, id_is_uniform(m, cond))) break;
                arm_n++;
            }
            if (ii < 0 || (UINT32)ii != abb->last) continue;
            /* Every phi at the merge must select between the header and arm values. */
            for (ii = mbb->first; ii >= 0 && fn->insts[ii].op == OP_Phi; ii = fn->insts[ii].next)
            {
                struct opt_inst *phi = &fn->insts[ii];
                const UINT32 *w = m->wp.data + phi->w_off;
                UINT32 k;
                bool have_h = false, have_a = false;
                if (!select_type_ok(m, w[1])) break;
                for (k = 3; k + 1u < phi->wc; k += 2u)
                {
                    if (w[k + 1u] == hbb->label_id) have_h = true;
                    else if (w[k + 1u] == abb->label_id) have_a = true;
                    else { have_h = have_a = false; break; }
                }
                if (!have_h || !have_a || phi->wc != 7u) break;
                arm_phi_n++;
            }
            if (ii >= 0 && fn->insts[ii].op == OP_Phi) continue;
            /* Very large arms with few merge values become long live ranges
             * when executed unconditionally; keep those in branch form. */
            if (arm_n >= min_arm && arm_n > arm_slope * arm_phi_n + arm_base) continue;
            used[b] = used[arm] = used[merge] = 1;
            cands[count].hb = b;
            cands[count].arm = arm;
            cands[count].arm2 = UINT32_MAX;
            cands[count].merge = merge;
            cands[count].arm_true = arm_true;
            ++count;
        }
        /* Two-arm diamonds whose true and false arms are both single pure
         * blocks: execute both arms ahead of the branch and select their merge
         * phi values. This replaces the branch plus copies on both incoming
         * edges with one select per merge value. */
        for (b = 0; b < n; ++b)
        {
            struct opt_bb *hbb = &fn->bbs[b];
            struct opt_bb *tbb, *fbb, *mbb;
            struct opt_inst *last, *sel;
            const UINT32 *hw, *aw;
            UINT32 merge, tl, fl, mlbl, cond, sc, t, f;
            UINT32 phi_n = 0, arm_n = 0;
            INT32 ii;
            bool ok = true;

            last = (hbb->last >= 0) ? &fn->insts[hbb->last] : NULL;
            if (!last || last->op != OP_BranchConditional || last->wc < 4u) continue;
            sel = (last->prev >= 0) ? &fn->insts[last->prev] : NULL;
            if (!sel || sel->op != OP_SelectionMerge) continue;
            merge = hbb->merge_bb;
            if (merge >= n || hbb->succ_cnt != 2u) continue;
            sc = hbb->succ_off;
            t = fn->succs[sc]; f = fn->succs[sc + 1u];
            if (t >= n || f >= n || t == f || t == b || f == b || t == merge || f == merge) continue;
            if (used[b] || used[t] || used[f] || used[merge]) continue;
            tbb = &fn->bbs[t]; fbb = &fn->bbs[f]; mbb = &fn->bbs[merge];
            if ((tbb->is_merge_target || tbb->is_cont_target || tbb->is_loop_hdr)
                    || (fbb->is_merge_target || fbb->is_cont_target || fbb->is_loop_hdr)) continue;
            if (tbb->pred_cnt != 1u || fn->preds[tbb->pred_off] != b) continue;
            if (fbb->pred_cnt != 1u || fn->preds[fbb->pred_off] != b) continue;
            if (mbb->pred_cnt != 2u) continue;
            if (!((fn->preds[mbb->pred_off] == t && fn->preds[mbb->pred_off + 1u] == f)
                    || (fn->preds[mbb->pred_off] == f && fn->preds[mbb->pred_off + 1u] == t)))
                continue;
            if (tbb->succ_cnt != 1u || fn->succs[tbb->succ_off] != merge) continue;
            if (fbb->succ_cnt != 1u || fn->succs[fbb->succ_off] != merge) continue;
            if (tbb->first < 0 || tbb->last < 0 || fbb->first < 0 || fbb->last < 0) continue;
            mlbl = mbb->label_id;
            if (fn->insts[tbb->last].op != OP_Branch || fn->insts[fbb->last].op != OP_Branch) continue;
            aw = m->wp.data + fn->insts[tbb->last].w_off;
            if (fn->insts[tbb->last].wc < 2u || aw[1] != mlbl) continue;
            aw = m->wp.data + fn->insts[fbb->last].w_off;
            if (fn->insts[fbb->last].wc < 2u || aw[1] != mlbl) continue;
            hw = m->wp.data + last->w_off;
            cond = hw[1]; tl = hw[2]; fl = hw[3];
            if (cond >= m->id_cap || (m->t_bool && m->id_type[cond] != m->t_bool)) continue;
            if (!((tl == tbb->label_id && fl == fbb->label_id)
                    || (tl == fbb->label_id && fl == tbb->label_id))) continue;
            for (ii = tbb->first; ii >= 0 && (UINT32)ii != tbb->last; ii = fn->insts[ii].next)
                if (!fn->insts[ii].dead)
                {
                    if (!is_speculatable_arm_op(m, fn, uses, &fn->insts[ii], b, id_is_uniform(m, cond))) { ok = false; break; }
                    arm_n++;
                }
            if (!ok) continue;
            for (ii = fbb->first; ii >= 0 && (UINT32)ii != fbb->last; ii = fn->insts[ii].next)
                if (!fn->insts[ii].dead)
                {
                    if (!is_speculatable_arm_op(m, fn, uses, &fn->insts[ii], b, id_is_uniform(m, cond))) { ok = false; break; }
                    arm_n++;
                }
            if (!ok) continue;
            /* Every merge phi selects between the two arm values. */
            for (ii = mbb->first; ii >= 0 && fn->insts[ii].op == OP_Phi; ii = fn->insts[ii].next)
            {
                struct opt_inst *phi = &fn->insts[ii];
                const UINT32 *w = m->wp.data + phi->w_off;
                UINT32 k;
                bool have_t = false, have_f = false;
                if (!select_type_ok(m, w[1])) break;
                for (k = 3; k + 1u < phi->wc; k += 2u)
                {
                    if (w[k + 1u] == tbb->label_id) have_t = true;
                    else if (w[k + 1u] == fbb->label_id) have_f = true;
                    else { have_t = have_f = false; break; }
                }
                if (!have_t || !have_f || phi->wc != 7u) break;
                phi_n++;
            }
            if (ii >= 0 && fn->insts[ii].op == OP_Phi) continue;
            /* Avoid making large pure arms unconditional for only a few
             * merge values: it lengthens live ranges and costs more moves. */
            if (arm_n > arm_slope * phi_n + arm_base) continue;
            used[b] = used[t] = used[f] = used[merge] = 1;
            cands[count].hb = b;
            cands[count].arm = t;
            cands[count].arm2 = f;
            cands[count].merge = merge;
            cands[count].arm_true = (tl == tbb->label_id);
            ++count;
        }
        /* Tiny clusters do not expose enough select/phi reuse and only perturb
         * register allocation; leave them in branch form. */
        if (iter == 0 && count < min_cand) break;
        if (!count) break;

        for (b = 0; b < count; ++b)
        {
            UINT32 hb = cands[b].hb, arm = cands[b].arm, arm2 = cands[b].arm2, merge = cands[b].merge;
            bool arm_true = cands[b].arm_true;
            INT32 hlast = fn->bbs[hb].last, arm_term = fn->bbs[arm].last;
            INT32 arm2_term = (arm2 != UINT32_MAX) ? fn->bbs[arm2].last : -1;
            UINT32 mlbl = fn->bbs[merge].label_id;
            UINT32 hcond;
            INT32 ii, next, sm;
            const UINT32 *hw;

            if (hlast < 0) continue;
            hw = m->wp.data + fn->insts[hlast].w_off;
            hcond = hw[1];
            /* Replace merge phis with selects in place. */
            ii = fn->bbs[merge].first;
            while (ii >= 0 && fn->insts[ii].op == OP_Phi)
            {
                struct opt_inst *phi = &fn->insts[ii];
                const UINT32 *w = m->wp.data + phi->w_off;
                UINT32 nw[6], noff, k, hval = 0, aval = 0, bval = 0;
                next = phi->next;
                for (k = 3; k + 1u < phi->wc; k += 2u)
                {
                    if (w[k + 1u] == fn->bbs[hb].label_id) hval = w[k];
                    else if (w[k + 1u] == fn->bbs[arm].label_id) aval = w[k];
                    else if (arm2 != UINT32_MAX && w[k + 1u] == fn->bbs[arm2].label_id) bval = w[k];
                }
                nw[0] = (6u << 16) | OP_Select;
                nw[1] = w[1];
                nw[2] = w[2];
                nw[3] = hcond;
                if (arm2 != UINT32_MAX)
                {
                    nw[4] = arm_true ? aval : bval;
                    nw[5] = arm_true ? bval : aval;
                }
                else
                {
                    nw[4] = arm_true ? aval : hval;
                    nw[5] = arm_true ? hval : aval;
                }
                noff = wp_alloc(&m->wp, nw, 6u);
                if (noff == UINT32_MAX)
                {
                    HeapFree(GetProcessHeap(), 0, cands);
                    HeapFree(GetProcessHeap(), 0, used);
                    return false;
                }
                phi->op = OP_Select;
                phi->wc = 6;
                phi->w_off = noff;
                ii = next;
            }
            /* Drop the selection merge before moving the arms, while it is
             * still immediately before the header terminator. */
            sm = fn->insts[hlast].prev;
            if (sm >= 0 && fn->insts[sm].op == OP_SelectionMerge)
            {
                fn->insts[sm].dead = 1;
                bb_unlink_inst(fn, sm);
            }
            /* Move pure arm instructions to the header before its terminator. */
            {
                UINT32 which, arms[2], k;
                INT32 arm_terms[2];
                arms[0] = arm; arm_terms[0] = arm_term;
                arms[1] = arm2; arm_terms[1] = arm2_term;
                which = (arm2 != UINT32_MAX) ? 2u : 1u;
                for (k = 0; k < which; ++k)
                {
                    ii = fn->bbs[arms[k]].first;
                    while (ii >= 0)
                    {
                        next = fn->insts[ii].next;
                        bb_unlink_inst(fn, ii);
                        if (ii != arm_terms[k])
                        {
                            fn->insts[ii].bb = hb;
                            bb_insert_before(fn, hb, (INT32)hlast, ii);
                        }
                        ii = next;
                    }
                }
            }
            /* Make the header fall through. */
            {
                UINT32 bw[2];
                UINT32 boff;
                bw[0] = (2u << 16) | OP_Branch;
                bw[1] = mlbl;
                boff = wp_alloc(&m->wp, bw, 2u);
                if (boff == UINT32_MAX)
                {
                    HeapFree(GetProcessHeap(), 0, cands);
                    HeapFree(GetProcessHeap(), 0, used);
                    return false;
                }
                fn->insts[hlast].op = OP_Branch;
                fn->insts[hlast].wc = 2;
                fn->insts[hlast].w_off = boff;
            }
            changed = true;
        }
        if (!fn_build_cfg_dom(m, fn))
        {
            HeapFree(GetProcessHeap(), 0, cands);
            HeapFree(GetProcessHeap(), 0, used);
            return false;
        }
    }
    HeapFree(GetProcessHeap(), 0, cands);
    HeapFree(GetProcessHeap(), 0, used);
    if (changed && changed_out) *changed_out = true;
    return true;
}

/* Return the module's boolean type, inserting OpTypeBool if absent. */
static bool mod_ensure_bool_type(struct spv_mod *m)
{
    UINT32 w[2];
    INT32 gi;
    if (m->t_bool) return true;
    w[1] = mod_alloc_id(m);
    if (!w[1]) return false;
    w[0] = (2u << 16) | OP_TypeBool;
    gi = mod_add_ginst(m, 2, w, 2u);
    if (gi < 0) return false;
    m->t_bool = w[1];
    m->id_type[w[1]] = w[1];
    return true;
}

/* Return (creating if needed) an OpTypeVector of bool with the given width. */
static UINT32 mod_get_bool_vec_type(struct spv_mod *m, UINT32 width)
{
    UINT32 gi, id, w[4];
    INT32 ngi;
    if (!mod_ensure_bool_type(m)) return 0;
    for (gi = 0; gi < m->ginst_cnt; ++gi)
    {
        const struct opt_ginst *g = &m->ginsts[gi];
        const UINT32 *gw;
        if (g->dead || g->sec != 2 || g->op != OP_TypeVector) continue;
        gw = m->wp.data + g->w_off;
        if (gw[2] == m->t_bool && gw[3] == width) return gw[1];
    }
    id = mod_alloc_id(m);
    if (!id) return 0;
    w[0] = (4u << 16) | OP_TypeVector;
    w[1] = id;
    w[2] = m->t_bool;
    w[3] = width;
    ngi = mod_add_ginst(m, 2, w, 4u);
    if (ngi < 0) return 0;
    return id;
}

/* Speculate small pure selection switches: execute every switch arm ahead of
 * the selection and replace merge phis with an equality-select chain. */
static bool fn_speculate_switches(struct spv_mod *m, struct opt_fn *fn, bool *changed_out, struct resource_uses *uses)
{
    UINT32 n = fn->bb_cnt, iter, b, fidx = (UINT32)(fn - m->fns);
    const UINT32 arm_slope = 8u, arm_base = 32u;
    bool changed = false;

    if (n < 3u) return true;
    if (!mod_ensure_bool_type(m)) return false;

    for (iter = 0; iter <= n; ++iter)
    {
        bool did = false;
        if (!collect_resource_uses(m, fn, uses)) return false;
        for (b = 0; b < n && !did; ++b)
        {
            struct opt_bb *hbb = &fn->bbs[b], *mbb;
            struct opt_inst *last, *sel;
            const UINT32 *sw;
            UINT32 merge, mlbl, ncase, ntarget, t, k, arm_n = 0, phi_n = 0;
            UINT32 selector, sel_type;
            UINT32 target_lbl[10], target_lit[9], arm_bb[10], arm_first[10], arm_last[10];
            UINT32 phi_id[128], phi_type[128], phi_val[128][10];
            INT32 phi_inst[128];
            INT32 ii, anchor;
            struct opt_bb *tbb;

            last = (hbb->last >= 0) ? &fn->insts[hbb->last] : NULL;
            if (!last || last->op != OP_Switch || last->wc < 5u) continue;
            sel = (last->prev >= 0) ? &fn->insts[last->prev] : NULL;
            if (!sel || sel->op != OP_SelectionMerge) continue;
            merge = hbb->merge_bb;
            if (merge >= n) continue;
            mbb = &fn->bbs[merge];
            sw = m->wp.data + last->w_off;
            selector = sw[1];
            ncase = (last->wc - 3u) / 2u;
            ntarget = ncase + 1u;
            if (ncase == 0 || ntarget > 10u) continue;
            if (selector >= m->id_cap || (m->id_type[selector] != m->t_u32
                    && m->id_type[selector] != m->t_i32)) continue;
            sel_type = m->id_type[selector];
            target_lbl[0] = sw[2];
            for (k = 0; k < ncase; ++k)
            {
                target_lit[k] = sw[3u + 2u * k];
                target_lbl[k + 1u] = sw[4u + 2u * k];
            }
            /* Require distinct non-header, non-merge arm blocks. */
            for (k = 0; k < ntarget; ++k)
            {
                UINT32 j, ab = UINT32_MAX;
                if (target_lbl[k] == hbb->label_id || target_lbl[k] == mbb->label_id) break;
                for (j = 0; j < k; ++j) if (target_lbl[j] == target_lbl[k]) break;
                if (j < k) break;
                for (j = 0; j < n; ++j)
                    if (fn->bbs[j].label_id == target_lbl[k]) { ab = j; break; }
                if (ab >= n || ab == b || ab == merge) break;
                tbb = &fn->bbs[ab];
                if (tbb->pred_cnt != 1u || fn->preds[tbb->pred_off] != b) break;
                if (tbb->succ_cnt != 1u || fn->succs[tbb->succ_off] != merge) break;
                if (tbb->first < 0 || tbb->last < 0) break;
                if (tbb->is_merge_target || tbb->is_cont_target || tbb->is_loop_hdr) break;
                if (fn->insts[tbb->last].op != OP_Branch) break;
                arm_bb[k] = ab;
            }
            if (k < ntarget) continue;
            if (mbb->pred_cnt != ntarget) continue;
            for (k = 0; k < ntarget; ++k)
            {
                UINT32 j;
                bool found = false;
                for (j = 0; j < ntarget; ++j) if (fn->preds[mbb->pred_off + j] == arm_bb[k]) found = true;
                if (!found) break;
            }
            if (k < ntarget) continue;
            for (k = 0; k < ntarget; ++k)
            {
                const UINT32 *aw = m->wp.data + fn->insts[fn->bbs[arm_bb[k]].last].w_off;
                if (fn->insts[fn->bbs[arm_bb[k]].last].wc < 2u || aw[1] != mbb->label_id) break;
                arm_first[k] = (UINT32)fn->bbs[arm_bb[k]].first;
                arm_last[k] = (UINT32)fn->bbs[arm_bb[k]].last;
                for (ii = fn->bbs[arm_bb[k]].first; ii >= 0 && (UINT32)ii != fn->bbs[arm_bb[k]].last;
                        ii = fn->insts[ii].next)
                {
                    if (fn->insts[ii].dead) continue;
                    if (!is_speculatable_arm_op(m, fn, uses, &fn->insts[ii], b, id_is_uniform(m, selector))) break;
                    arm_n++;
                }
                if (ii < 0 || (UINT32)ii != fn->bbs[arm_bb[k]].last) break;
            }
            if (k < ntarget) continue;
            /* All merge phis must select exactly among the switch arms. */
            for (ii = mbb->first; ii >= 0 && fn->insts[ii].op == OP_Phi; ii = fn->insts[ii].next)
            {
                struct opt_inst *phi = &fn->insts[ii];
                const UINT32 *pw = m->wp.data + phi->w_off;
                bool seen[10] = {false};
                if (phi_n >= 128u || !select_type_ok(m, pw[1])) break;
                if (phi->wc != 3u + 2u * ntarget) break;
                for (k = 0, t = 0; k < ntarget && t < phi->wc - 3u; ++k)
                {
                    UINT32 m_idx = ntarget;
                    UINT32 lab = pw[4u + 2u * t];
                    for (m_idx = 0; m_idx < ntarget; ++m_idx)
                        if (target_lbl[m_idx] == lab) break;
                    if (m_idx >= ntarget || seen[m_idx]) break;
                    seen[m_idx] = true;
                    phi_val[phi_n][m_idx] = pw[3u + 2u * t];
                    ++t;
                }
                if (k < ntarget || t != ntarget) break;
                phi_id[phi_n] = pw[2];
                phi_type[phi_n] = pw[1];
                phi_inst[phi_n] = ii;
                ++phi_n;
            }
            if (ii >= 0 && fn->insts[ii].op == OP_Phi) continue;
            if (!phi_n) continue;
            if (arm_n > arm_slope * phi_n + arm_base) continue;
            anchor = ii;

            /* Replace the switch selection with an unconditional arm
             * execution followed by an equality-select chain at the merge. */
            {
                UINT32 cond_id[9], bw[2], boff;
                INT32 sm, hi, ni;
                mlbl = mbb->label_id;
                sm = fn->insts[hbb->last].prev;
                if (sm < 0 || fn->insts[sm].op != OP_SelectionMerge) continue;
                fn->insts[sm].dead = 1;
                bb_unlink_inst(fn, sm);
                hi = hbb->last;
                for (k = 0; k < ntarget; ++k)
                {
                    ii = (INT32)arm_first[k];
                    while (ii >= 0)
                    {
                        INT32 next = fn->insts[ii].next;
                        bb_unlink_inst(fn, ii);
                        if ((UINT32)ii != arm_last[k])
                        {
                            fn->insts[ii].bb = b;
                            bb_insert_before(fn, b, hi, ii);
                        }
                        else
                            fn->insts[ii].dead = 1;
                        ii = next;
                    }
                }
                bw[0] = (2u << 16) | OP_Branch;
                bw[1] = mlbl;
                boff = wp_alloc(&m->wp, bw, 2u);
                if (boff == UINT32_MAX) return false;
                fn->insts[hi].op = OP_Branch;
                fn->insts[hi].wc = 2;
                fn->insts[hi].w_off = boff;
                for (k = 0; k < phi_n; ++k)
                {
                    fn->insts[phi_inst[k]].dead = 1;
                    bb_unlink_inst(fn, phi_inst[k]);
                }
                /* Equality tests are shared by every merge value. */
                for (k = 0; k < ncase; ++k)
                {
                    UINT32 cw[5], cid, cconst;
                    cconst = mod_get_const32(m, sel_type, target_lit[k]);
                    cid = mod_alloc_id(m);
                    if (!cconst || !cid) return false;
                    cw[0] = (5u << 16) | OP_IEqual;
                    cw[1] = m->t_bool;
                    cw[2] = cid;
                    cw[3] = selector;
                    cw[4] = cconst;
                    ni = fn_new_inst(m, fn, cw, 5u, merge);
                    if (ni < 0) return false;
                    bb_insert_before(fn, merge, anchor, ni);
                    cond_id[k] = cid;
                    m->id_type[cid] = m->t_bool;
                    m->id_fdef_fn[cid] = (INT32)fidx;
                    m->id_fdef_inst[cid] = ni;
                }
                for (k = 0; k < phi_n; ++k)
                {
                    UINT32 cur = phi_val[k][0], ev[9], ec[9], ne = 0, j;
                    UINT32 vec_type = 0, vec_width = 0;
                    INT32 tgi = (phi_type[k] < m->id_cap) ? m->id_gdef[phi_type[k]] : -1;
                    if (tgi >= 0 && m->ginsts[tgi].op == OP_TypeVector)
                    {
                        const UINT32 *tw = m->wp.data + m->ginsts[tgi].w_off;
                        vec_width = tw[3];
                        if (vec_width > 16u) continue;
                        vec_type = mod_get_bool_vec_type(m, vec_width);
                        if (!vec_type) return false;
                    }
                    for (t = 0; t < ncase; ++t)
                    {
                        /* A case without a test of its own gets the default. */
                        UINT32 v = phi_val[k][t + 1u];
                        if (v != cur)
                        {
                            ev[ne] = v;
                            ec[ne] = t;
                            ++ne;
                        }
                    }
                    if (!ne)
                    {
                        UINT32 cw[4];
                        cw[0] = (4u << 16) | OP_CopyObject;
                        cw[1] = phi_type[k];
                        cw[2] = phi_id[k];
                        cw[3] = phi_val[k][0];
                        ni = fn_new_inst(m, fn, cw, 4u, merge);
                        if (ni < 0) return false;
                        bb_insert_before(fn, merge, anchor, ni);
                        m->id_type[phi_id[k]] = phi_type[k];
                        m->id_fdef_fn[phi_id[k]] = (INT32)fidx;
                        m->id_fdef_inst[phi_id[k]] = ni;
                        continue;
                    }
                    cur = phi_val[k][0];
                    for (j = 0; j < ne; ++j)
                    {
                        UINT32 sw2[6], dst, cond_use = cond_id[ec[j]], u;
                        if (j + 1u == ne) dst = phi_id[k];
                        else
                        {
                            dst = mod_alloc_id(m);
                            if (!dst) return false;
                        }
                        if (vec_type)
                        {
                            UINT32 vw[20], vid = mod_alloc_id(m);
                            if (!vid) return false;
                            vw[0] = ((3u + vec_width) << 16) | OP_CompositeConstruct;
                            vw[1] = vec_type;
                            vw[2] = vid;
                            for (u = 0; u < vec_width; ++u) vw[3u + u] = cond_use;
                            ni = fn_new_inst(m, fn, vw, 3u + vec_width, merge);
                            if (ni < 0) return false;
                            bb_insert_before(fn, merge, anchor, ni);
                            m->id_type[vid] = vec_type;
                            m->id_fdef_fn[vid] = (INT32)fidx;
                            m->id_fdef_inst[vid] = ni;
                            cond_use = vid;
                        }
                        sw2[0] = (6u << 16) | OP_Select;
                        sw2[1] = phi_type[k];
                        sw2[2] = dst;
                        sw2[3] = cond_use;
                        sw2[4] = ev[j];
                        sw2[5] = cur;
                        ni = fn_new_inst(m, fn, sw2, 6u, merge);
                        if (ni < 0) return false;
                        bb_insert_before(fn, merge, anchor, ni);
                        m->id_type[dst] = phi_type[k];
                        m->id_fdef_fn[dst] = (INT32)fidx;
                        m->id_fdef_inst[dst] = ni;
                        cur = dst;
                    }
                }
                changed = true;
                did = true;
            }
        }
        if (!did) break;
        if (!fn_build_cfg_dom(m, fn)) return false;
    }
    if (changed && changed_out) *changed_out = true;
    return true;
}

static bool fn_speculate_branches(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    struct resource_uses uses = {0};
    bool ret;

    ret = fn_speculate_switches(m, fn, changed_out, &uses) && fn_speculate_arms(m, fn, changed_out, &uses);
    HeapFree(GetProcessHeap(), 0, uses.uses);
    return ret;
}

/* Insert a boolean instruction before `before` in `bb`. New function-local
 * definitions are registered exactly like the other passes that synthesize
 * IDs, so later GVN sees and CSEs them. */
static UINT32 fn_insert_bool_unop(struct spv_mod *m, struct opt_fn *fn, UINT32 bb, INT32 before,
        UINT16 op, UINT32 src)
{
    UINT32 w[4], id;
    INT32 fi = (INT32)(fn - m->fns), ni;

    id = mod_alloc_id(m);
    if (!id) return 0;
    w[0] = (4u << 16) | op;
    w[1] = m->t_bool;
    w[2] = id;
    w[3] = src;
    ni = fn_new_inst(m, fn, w, 4u, bb);
    if (ni < 0) return 0;
    bb_insert_before(fn, bb, before, ni);
    m->id_type[id] = m->t_bool;
    m->id_fdef_fn[id] = fi;
    m->id_fdef_inst[id] = ni;
    return id;
}

static UINT32 fn_insert_bool_binop(struct spv_mod *m, struct opt_fn *fn, UINT32 bb, INT32 before,
        UINT16 op, UINT32 a, UINT32 b)
{
    UINT32 w[5], id;
    INT32 fi = (INT32)(fn - m->fns), ni;

    id = mod_alloc_id(m);
    if (!id) return 0;
    w[0] = (5u << 16) | op;
    w[1] = m->t_bool;
    w[2] = id;
    w[3] = a;
    w[4] = b;
    ni = fn_new_inst(m, fn, w, 5u, bb);
    if (ni < 0) return 0;
    bb_insert_before(fn, bb, before, ni);
    m->id_type[id] = m->t_bool;
    m->id_fdef_fn[id] = fi;
    m->id_fdef_inst[id] = ni;
    return id;
}

static UINT32 fn_cond_not(struct spv_mod *m, struct opt_fn *fn, UINT32 bb, INT32 before, UINT32 x)
{
    UINT16 op = 0;
    const UINT32 *w;
    bool cv = false;

    if (is_const_bool(m, x, &cv)) return mod_get_const_bool(m, !cv);
    w = get_fn_def(m, fn, x, &op, NULL);
    if (w && op == OP_LogicalNot) return w[3];
    return fn_insert_bool_unop(m, fn, bb, before, OP_LogicalNot, x);
}

static UINT32 fn_cond_and(struct spv_mod *m, struct opt_fn *fn, UINT32 bb, INT32 before, UINT32 a, UINT32 b)
{
    UINT16 aop = 0, bop = 0;
    const UINT32 *aw, *bw;
    bool av = false, bv = false;

    if (a == b) return a;
    if (is_const_bool(m, a, &av)) return av ? b : mod_get_const_bool(m, false);
    if (is_const_bool(m, b, &bv)) return bv ? a : mod_get_const_bool(m, false);
    aw = get_fn_def(m, fn, a, &aop, NULL);
    bw = get_fn_def(m, fn, b, &bop, NULL);
    if (aw && aop == OP_LogicalNot && aw[3] == b) return mod_get_const_bool(m, false);
    if (bw && bop == OP_LogicalNot && bw[3] == a) return mod_get_const_bool(m, false);
    return fn_insert_bool_binop(m, fn, bb, before, OP_LogicalAnd, a, b);
}

static UINT32 fn_cond_or(struct spv_mod *m, struct opt_fn *fn, UINT32 bb, INT32 before, UINT32 a, UINT32 b)
{
    UINT16 aop = 0, bop = 0;
    const UINT32 *aw, *bw;
    bool av = false, bv = false;

    if (a == b) return a;
    if (is_const_bool(m, a, &av)) return av ? mod_get_const_bool(m, true) : b;
    if (is_const_bool(m, b, &bv)) return bv ? mod_get_const_bool(m, true) : a;
    aw = get_fn_def(m, fn, a, &aop, NULL);
    bw = get_fn_def(m, fn, b, &bop, NULL);
    if (aw && aop == OP_LogicalNot && aw[3] == b) return mod_get_const_bool(m, true);
    if (bw && bop == OP_LogicalNot && bw[3] == a) return mod_get_const_bool(m, true);
    return fn_insert_bool_binop(m, fn, bb, before, OP_LogicalOr, a, b);
}

static UINT32 fn_bitcast_base(const struct spv_mod *m, const struct opt_fn *fn, UINT32 id)
{
    UINT32 depth;
    UINT16 op = 0;
    const UINT32 *w;

    for (depth = 0; depth < 4u; ++depth)
    {
        w = get_fn_def(m, fn, id, &op, NULL);
        if (!w || (op != OP_Bitcast && op != OP_CopyObject)) break;
        if (w[3] == id) break;
        id = w[3];
    }
    return id;
}

static bool fn_arm_matches(const struct spv_mod *m, const struct opt_fn *fn, UINT32 a, UINT32 b)
{
    if (a == b) return true;
    return fn_bitcast_base(m, fn, a) == fn_bitcast_base(m, fn, b);
}

static UINT32 fn_bitcast_to(struct spv_mod *m, struct opt_fn *fn, UINT32 bb, INT32 before,
        UINT32 id, UINT32 dst_type)
{
    UINT32 w[4], nid;
    INT32 fi = (INT32)(fn - m->fns), ni;
    UINT32 depth, cur = id;
    UINT16 op = 0;
    const UINT32 *def;

    if (id < m->id_cap && m->id_type[id] == dst_type) return id;
    for (depth = 0; depth < 4u; ++depth)
    {
        def = get_fn_def(m, fn, cur, &op, NULL);
        if (!def || (op != OP_Bitcast && op != OP_CopyObject)) break;
        cur = def[3];
        if (cur < m->id_cap && m->id_type[cur] == dst_type) return cur;
    }
    nid = mod_alloc_id(m);
    if (!nid) return 0;
    w[0] = (4u << 16) | OP_Bitcast;
    w[1] = dst_type;
    w[2] = nid;
    w[3] = id;
    ni = fn_new_inst(m, fn, w, 4u, bb);
    if (ni < 0) return 0;
    bb_insert_before(fn, bb, before, ni);
    m->id_type[nid] = dst_type;
    m->id_fdef_fn[nid] = fi;
    m->id_fdef_inst[nid] = ni;
    return nid;
}

struct nested_sel_match
{
    UINT32 c2, c1, x, y, other;
    UINT32 mode; /* bit0: inner in false arm, bit1: inner true arm matches outer arm */
};

struct nsel_count
{
    UINT32 bb, c2, c1, mode, count;
};

static bool fn_nested_select_match(const struct spv_mod *m, const struct opt_fn *fn, INT32 ii,
        const UINT32 *uses, struct nested_sel_match *out)
{
    const struct opt_inst *in = &fn->insts[ii];
    const UINT32 *w, *iw;
    UINT16 iop = 0;
    UINT32 iwc = 0, c2, ta, fa, inner, other, c1, x, y, k;
    bool try_true;

    if (in->op != OP_Select || in->wc != 6u) return false;
    w = m->wp.data + in->w_off;
    c2 = w[3];
    ta = w[4];
    fa = w[5];
    for (k = 0; k < 2u; ++k)
    {
        try_true = (k == 0);
        inner = try_true ? ta : fa;
        other = try_true ? fa : ta;
        if (inner >= m->id_cap || uses[inner] != 1u) continue;
        iw = get_fn_def(m, fn, inner, &iop, &iwc);
        if (!iw) continue;
        if ((iop == OP_Bitcast || iop == OP_CopyObject) && iwc == 4u && iw[1] == w[1])
        {
            UINT32 src = iw[3];
            if (src >= m->id_cap || uses[src] != 1u) continue;
            iw = get_fn_def(m, fn, src, &iop, &iwc);
            if (!iw || iop != OP_Select || iwc != 6u) continue;
        }
        else if (iop != OP_Select || iwc != 6u || iw[1] != w[1])
            continue;
        c1 = iw[3];
        x = iw[4];
        y = iw[5];
        out->c2 = c2;
        out->c1 = c1;
        out->x = x;
        out->y = y;
        out->other = other;
        if (try_true)
        {
            if (fn_arm_matches(m, fn, y, other)) { out->mode = 0; return true; }
            if (fn_arm_matches(m, fn, x, other)) { out->mode = 1; return true; }
        }
        else
        {
            if (fn_arm_matches(m, fn, y, other)) { out->mode = 2; return true; }
            if (fn_arm_matches(m, fn, x, other)) { out->mode = 3; return true; }
        }
    }
    return false;
}

static UINT32 nsel_count_slot(struct nsel_count *tab, UINT32 mask, UINT32 bb,
        UINT32 c2, UINT32 c1, UINT32 mode)
{
    UINT32 h = (c2 * 0x9e3779b1u) ^ (c1 * 0x85ebca6bu) ^ (bb * 0xc2b2ae35u) ^ mode;
    UINT32 slot = h & mask;

    while (tab[slot].count && (tab[slot].bb != bb || tab[slot].c2 != c2
            || tab[slot].c1 != c1 || tab[slot].mode != mode))
        slot = (slot + 1u) & mask;
    return slot;
}

/* Collapse nested selects that share an outer arm:
 *   Select(c2, Select(c1, x, y), y) -> Select(c2 && c1, x, y)
 *   Select(c2, Select(c1, x, y), x) -> Select(c2 && !c1, y, x)
 * and the mirror cases for an inner select in the false arm. All forms are
 * exact for every boolean combination. Groups whose combined condition is
 * reused within the same block are always rewritten. A lone AND/OR pair (mode
 * 0 or 3) is also rewritten because the combined predicate avoids the NOT
 * needed by modes 1 and 2 and remains fusible with comparison chains. Lone
 * modes 1 and 2 are profitable outside mesh shaders, where the extra NOT can
 * increase register pressure in the large mesh bodies. */
static bool fn_combine_nested_selects(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 *uses;
    struct nsel_count *tab;
    UINT32 tab_size = 64u, tab_mask, b;
    bool changed = false;

    if (!m->t_bool || !fn->inst_cnt) return true;
    uses = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_cap * sizeof(*uses));
    if (!uses) return false;
    while (tab_size < fn->inst_cnt * 2u + 16u && tab_size < (1u << 20)) tab_size *= 2u;
    tab = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, tab_size * sizeof(*tab));
    if (!tab)
    {
        HeapFree(GetProcessHeap(), 0, uses);
        return false;
    }
    tab_mask = tab_size - 1u;
    {
        UINT32 k;
        for (k = 0; k < fn->inst_cnt; ++k)
        {
            struct opt_inst *in = &fn->insts[k];
            const UINT32 *w;
            UINT32 p;
            if (in->dead) continue;
            w = m->wp.data + in->w_off;
            for (p = 1; p < in->wc; ++p)
                if (is_id_operand(w, in->wc, p, false) && w[p] < m->id_cap)
                    uses[w[p]]++;
        }
    }
    for (b = 0; b < fn->bb_cnt; ++b)
    {
        INT32 ii;
        for (ii = fn->bbs[b].first; ii >= 0; ii = fn->insts[ii].next)
        {
            struct nested_sel_match ms;
            UINT32 slot;
            if (!fn_nested_select_match(m, fn, ii, uses, &ms)) continue;
            slot = nsel_count_slot(tab, tab_mask, b, ms.c2, ms.c1, ms.mode);
            if (!tab[slot].count)
            {
                tab[slot].bb = b;
                tab[slot].c2 = ms.c2;
                tab[slot].c1 = ms.c1;
                tab[slot].mode = ms.mode;
            }
            tab[slot].count++;
        }
    }
    for (b = 0; b < fn->bb_cnt; ++b)
    {
        INT32 ii;
        for (ii = fn->bbs[b].last; ii >= 0; )
        {
            struct nested_sel_match ms;
            INT32 prev = fn->insts[ii].prev;

            if (fn_nested_select_match(m, fn, ii, uses, &ms))
            {
                UINT32 slot = nsel_count_slot(tab, tab_mask, b, ms.c2, ms.c1, ms.mode);
                if (tab[slot].count >= 2u || ms.mode == 0u || ms.mode == 3u
                        || m->entry_exec_model != 5365u /* MeshEXT */)
                {
                    UINT32 cond = 0, nt = 0, nf = 0, n1 = 0, type, ow[6];
                    struct opt_inst *in = &fn->insts[ii];
                    memcpy(ow, m->wp.data + in->w_off, 6u * sizeof(UINT32));
                    type = ow[1];
                    if (ms.mode == 0u)
                    {
                        nt = fn_bitcast_to(m, fn, b, ii, ms.x, type);
                        cond = nt ? fn_cond_and(m, fn, b, ii, ms.c2, ms.c1) : 0;
                        nf = ms.other;
                    }
                    else if (ms.mode == 1u)
                    {
                        nt = fn_bitcast_to(m, fn, b, ii, ms.y, type);
                        n1 = fn_cond_not(m, fn, b, ii, ms.c1);
                        if (nt && n1) cond = fn_cond_and(m, fn, b, ii, ms.c2, n1);
                        nf = ms.other;
                    }
                    else if (ms.mode == 2u)
                    {
                        nt = fn_bitcast_to(m, fn, b, ii, ms.x, type);
                        n1 = fn_cond_not(m, fn, b, ii, ms.c2);
                        if (nt && n1) cond = fn_cond_and(m, fn, b, ii, n1, ms.c1);
                        nf = ms.other;
                    }
                    else
                    {
                        nf = fn_bitcast_to(m, fn, b, ii, ms.y, type);
                        if (nf) cond = fn_cond_or(m, fn, b, ii, ms.c2, ms.c1);
                        nt = ms.other;
                    }
                    if (cond)
                    {
                        UINT32 *dst = m->wp.data + fn->insts[ii].w_off;
                        dst[3] = cond;
                        dst[4] = nt;
                        dst[5] = nf;
                        changed = true;
                    }
                }
            }
            ii = prev;
        }
    }
    HeapFree(GetProcessHeap(), 0, tab);
    HeapFree(GetProcessHeap(), 0, uses);
    if (changed && changed_out) *changed_out = true;
    return true;
}

/* Fold a select over two selects with the same inner condition and a shared arm:
 *   Select(c2, Select(c1, x1, y), Select(c1, x2, y)) -> Select(c1, Select(c2, x1, x2), y)
 *   Select(c2, Select(c1, x, y1), Select(c1, x, y2)) -> Select(c1, x, Select(c2, y1, y2))
 * At least one inner select must be private to this outer select so a rewrite
 * never adds a live select. */
static bool fn_combine_shared_cond_selects(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 *uses;
    UINT32 b, k;
    bool changed = false;

    if (!m->t_bool || !fn->inst_cnt) return true;
    uses = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_cap * sizeof(*uses));
    if (!uses) return false;
    for (k = 0; k < fn->inst_cnt; ++k)
    {
        struct opt_inst *in = &fn->insts[k];
        const UINT32 *w;
        UINT32 p;
        if (in->dead) continue;
        w = m->wp.data + in->w_off;
        for (p = 1; p < in->wc; ++p)
            if (is_id_operand(w, in->wc, p, false) && w[p] < m->id_cap)
                uses[w[p]]++;
    }
    for (b = 0; b < fn->bb_cnt; ++b)
    {
        INT32 ii;
        for (ii = fn->bbs[b].last; ii >= 0; )
        {
            struct opt_inst *in = &fn->insts[ii];
            INT32 prev = in->prev;
            const UINT32 *owp, *aw, *bw;
            UINT32 ow[6], wa[6], wb[6], awc = 0, bwc = 0;
            UINT16 aop = 0, bop = 0;
            UINT32 c1, x1, y1, x2, y2, new_id, nw[6], *dst, side;
            INT32 ni;
            bool sc_changed = false;

            if (in->op != OP_Select || in->wc != 6u) goto next;
            owp = m->wp.data + in->w_off;
            memcpy(ow, owp, 6u * sizeof(UINT32));
            if (ow[4] >= m->id_cap || ow[5] >= m->id_cap || ow[4] == ow[5]) goto next;
            /* Select(c, inner, other) or Select(c, other, inner), where
             * inner is selected by the same c (possibly behind a Bitcast or
             * CopyObject wrapper), always takes inner's c-side arm. */
            for (side = 0; side < 2u; ++side)
            {
                UINT32 arm = ow[4u + side], arm2 = arm, chosen;
                const UINT32 *dw;
                UINT32 dwc = 0;
                UINT16 dop = 0;

                if (uses[arm] != 1u) continue;
                dw = get_fn_def(m, fn, arm, &dop, &dwc);
                if (!dw) continue;
                if ((dop == OP_Bitcast || dop == OP_CopyObject) && dwc == 4u && dw[1] == ow[1])
                {
                    UINT32 src = dw[3];
                    const UINT32 *sw;
                    UINT32 swc = 0;
                    UINT16 sop = 0;
                    if (src >= m->id_cap || uses[src] != 1u) continue;
                    sw = get_fn_def(m, fn, src, &sop, &swc);
                    if (!sw || sop != OP_Select || swc != 6u || sw[3] != ow[3]) continue;
                    chosen = side == 0u ? sw[4] : sw[5];
                    if (chosen >= m->id_cap || !m->id_type[chosen]) continue;
                    arm2 = fn_bitcast_to(m, fn, b, ii, chosen, ow[1]);
                    if (!arm2) continue;
                }
                else if (dop == OP_Select && dwc == 6u)
                {
                    if (dw[1] != ow[1] || dw[3] != ow[3]) continue;
                    arm2 = side == 0u ? dw[4] : dw[5];
                }
                else continue;
                if (arm2 != arm)
                {
                    dst = m->wp.data + fn->insts[ii].w_off;
                    dst[4u + side] = arm2;
                    ow[4u + side] = arm2;
                    sc_changed = true;
                }
            }
            if (sc_changed)
            {
                changed = true;
                goto next;
            }
            aw = get_fn_def(m, fn, ow[4], &aop, &awc);
            bw = get_fn_def(m, fn, ow[5], &bop, &bwc);
            if (!aw || !bw || aop != OP_Select || bop != OP_Select
                    || awc != 6u || bwc != 6u)
                goto next;
            if (uses[ow[4]] != 1u && uses[ow[5]] != 1u) goto next;
            memcpy(wa, aw, 6u * sizeof(UINT32));
            memcpy(wb, bw, 6u * sizeof(UINT32));
            if (wa[1] != ow[1] || wb[1] != ow[1] || wa[3] != wb[3])
                goto next;
            c1 = wa[3];
            x1 = wa[4]; y1 = wa[5];
            x2 = wb[4]; y2 = wb[5];
            if (y1 == y2 && x1 != x2)
            {
                new_id = mod_alloc_id(m);
                if (!new_id) goto next;
                nw[0] = (6u << 16) | OP_Select;
                nw[1] = ow[1];
                nw[2] = new_id;
                nw[3] = ow[3];
                nw[4] = x1;
                nw[5] = x2;
                ni = fn_new_inst(m, fn, nw, 6u, b);
                if (ni < 0) goto next;
                bb_insert_before(fn, b, ii, ni);
                m->id_type[new_id] = ow[1];
                m->id_fdef_fn[new_id] = (INT32)(fn - m->fns);
                m->id_fdef_inst[new_id] = ni;
                dst = m->wp.data + fn->insts[ii].w_off;
                dst[3] = c1;
                dst[4] = new_id;
                dst[5] = y1;
                changed = true;
            }
            else if (x1 == x2 && y1 != y2)
            {
                new_id = mod_alloc_id(m);
                if (!new_id) goto next;
                nw[0] = (6u << 16) | OP_Select;
                nw[1] = ow[1];
                nw[2] = new_id;
                nw[3] = ow[3];
                nw[4] = y1;
                nw[5] = y2;
                ni = fn_new_inst(m, fn, nw, 6u, b);
                if (ni < 0) goto next;
                bb_insert_before(fn, b, ii, ni);
                m->id_type[new_id] = ow[1];
                m->id_fdef_fn[new_id] = (INT32)(fn - m->fns);
                m->id_fdef_inst[new_id] = ni;
                dst = m->wp.data + fn->insts[ii].w_off;
                dst[3] = c1;
                dst[4] = x1;
                dst[5] = new_id;
                changed = true;
            }
next:
            ii = prev;
        }
    }
    HeapFree(GetProcessHeap(), 0, uses);
    if (changed && changed_out) *changed_out = true;
    return true;
}

/* Simplify a private nested select arm whose condition shares a
 * LogicalAnd/LogicalOr operand with the outer condition. Under the outer arm
 * the inner value is either an existing arm (removing the inner select) or the
 * inner select with one condition operand removed (deleting a private
 * LogicalAnd/LogicalOr without materializing a duplicate predicate). */
static bool fn_simplify_guarded_nested_selects(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 *uses;
    UINT32 b, k;
    bool changed = false;

    if (!m->t_bool || !fn->inst_cnt) return true;
    uses = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_cap * sizeof(*uses));
    if (!uses) return false;
    for (k = 0; k < fn->inst_cnt; ++k)
    {
        struct opt_inst *in = &fn->insts[k];
        const UINT32 *w;
        UINT32 p;
        if (in->dead) continue;
        w = m->wp.data + in->w_off;
        for (p = 1; p < in->wc; ++p)
            if (is_id_operand(w, in->wc, p, false) && w[p] < m->id_cap)
                uses[w[p]]++;
    }
    for (b = 0; b < fn->bb_cnt; ++b)
    {
        INT32 ii;
        for (ii = fn->bbs[b].last; ii >= 0; )
        {
            struct opt_inst *in = &fn->insts[ii];
            INT32 prev = in->prev;
            UINT32 ow[6], iw[6], c2, side;

            if (in->op != OP_Select || in->wc != 6u) goto next;
            memcpy(ow, m->wp.data + in->w_off, 6u * sizeof(UINT32));
            c2 = ow[3];
            if (c2 >= m->id_cap) goto next;
            for (side = 0; side < 2u; ++side)
            {
                UINT32 arm = ow[4u + side], c1, q = 0, rel = 0;
                UINT32 x, y, chosen = 0, newcond = 0;
                const UINT32 *dw, *cw;
                UINT32 dwc = 0, cwc = 0;
                UINT16 dop = 0, cop = 0;
                INT32 di;

                if (arm >= m->id_cap || uses[arm] != 1u) continue;
                dw = get_fn_def(m, fn, arm, &dop, &dwc);
                if (!dw || dop != OP_Select || dwc != 6u || dw[1] != ow[1]) continue;
                memcpy(iw, dw, 6u * sizeof(UINT32));
                c1 = iw[3];
                if (c1 == c2 || c1 >= m->id_cap) continue;
                cw = get_fn_def(m, fn, c1, &cop, &cwc);
                if (cw && cwc == 5u && (cop == OP_LogicalAnd || cop == OP_LogicalOr)
                        && (cw[3] == c2 || cw[4] == c2))
                {
                    q = cw[3] == c2 ? cw[4] : cw[3];
                    rel = cop == OP_LogicalAnd ? 1u : 2u;
                }
                else
                {
                    cw = get_fn_def(m, fn, c2, &cop, &cwc);
                    if (cw && cwc == 5u && (cop == OP_LogicalAnd || cop == OP_LogicalOr)
                            && (cw[3] == c1 || cw[4] == c1))
                    {
                        q = cw[3] == c1 ? cw[4] : cw[3];
                        rel = cop == OP_LogicalAnd ? 3u : 4u;
                    }
                }
                if (!rel || !q || q >= m->id_cap) continue;
                x = iw[4];
                y = iw[5];
                if (side == 0u)
                {
                    if (rel == 1u) newcond = q;
                    else if (rel == 2u || rel == 3u) chosen = x;
                }
                else
                {
                    if (rel == 1u || rel == 4u) chosen = y;
                    else if (rel == 2u) newcond = q;
                }
                if (newcond)
                {
                    if (uses[c1] != 1u) continue;
                    if (m->id_fdef_fn[arm] != (INT32)(fn - m->fns)) continue;
                    di = m->id_fdef_inst[arm];
                    if (di < 0 || fn->insts[di].dead) continue;
                    m->wp.data[fn->insts[di].w_off + 3] = newcond;
                    uses[c1]--;
                    uses[newcond]++;
                    changed = true;
                }
                else if (chosen)
                {
                    UINT32 *dst;
                    if (chosen == arm) continue;
                    dst = m->wp.data + fn->insts[ii].w_off;
                    dst[4u + side] = chosen;
                    ow[4u + side] = chosen;
                    if (uses[arm]) uses[arm]--;
                    if (chosen < m->id_cap) uses[chosen]++;
                    changed = true;
                }
            }
next:
            ii = prev;
        }
    }
    HeapFree(GetProcessHeap(), 0, uses);
    if (changed && changed_out) *changed_out = true;
    return true;
}

static UINT32 select_type_components(const struct spv_mod *m, UINT32 tid)
{
    INT32 gi;
    UINT16 op;

    if (tid >= m->id_cap) return 0;
    gi = m->id_gdef[tid];
    if (gi < 0) return 0;
    op = m->ginsts[gi].op;
    if (op == OP_TypeBool || op == OP_TypeInt || op == OP_TypeFloat) return 1;
    if (op == OP_TypeVector)
    {
        UINT32 comp = m->wp.data[m->ginsts[gi].w_off + 2];
        INT32 cgi;
        if (comp >= m->id_cap) return 0;
        cgi = m->id_gdef[comp];
        if (cgi < 0) return 0;
        op = m->ginsts[cgi].op;
        if (op != OP_TypeBool && op != OP_TypeInt && op != OP_TypeFloat) return 0;
        return m->wp.data[m->ginsts[gi].w_off + 3];
    }
    return 0;
}

static bool fn_factor_select_op(UINT16 op, UINT32 wc)
{
    switch (op)
    {
    case OP_Bitcast: case OP_ConvertFToU: case OP_ConvertFToS: case OP_ConvertSToF:
    case OP_ConvertUToF: case OP_UConvert: case OP_SConvert: case OP_FConvert:
    case OP_QuantizeToF16: case OP_SNegate: case OP_FNegate: case OP_LogicalNot:
    case OP_Not: case OP_BitReverse: case OP_BitCount:
        return wc == 4u;
    case OP_IAdd: case OP_FAdd: case OP_ISub: case OP_FSub: case OP_IMul: case OP_FMul:
    case OP_UDiv: case OP_SDiv: case OP_FDiv: case OP_UMod: case OP_SRem: case OP_SMod:
    case OP_FRem: case OP_FMod: case OP_ShiftRightLogical: case OP_ShiftRightArithmetic:
    case OP_ShiftLeftLogical: case OP_BitwiseOr: case OP_BitwiseXor: case OP_BitwiseAnd:
    case OP_IEqual: case OP_INotEqual: case OP_UGreaterThan: case OP_SGreaterThan:
    case OP_UGreaterThanEqual: case OP_SGreaterThanEqual: case OP_ULessThan:
    case OP_SLessThan: case OP_ULessThanEqual: case OP_SLessThanEqual:
    case OP_FOrdEqual: case OP_FUnordEqual: case OP_FOrdNotEqual: case OP_FUnordNotEqual:
    case OP_FOrdLessThan: case OP_FUnordLessThan: case OP_FOrdGreaterThan:
    case OP_FUnordGreaterThan: case OP_FOrdLessThanEqual: case OP_FUnordLessThanEqual:
    case OP_FOrdGreaterThanEqual: case OP_FUnordGreaterThanEqual:
    case OP_LogicalEqual: case OP_LogicalNotEqual: case OP_LogicalOr: case OP_LogicalAnd:
    case OP_VectorExtractDynamic:
        return wc == 5u;
    case OP_CompositeExtract:
        return wc == 5u;
    case OP_BitFieldInsert: case OP_BitFieldSExtract: case OP_BitFieldUExtract:
        return wc == 6u;
    case OP_CompositeConstruct:
        return wc >= 4u;
    case OP_ExtInst:
        return wc >= 5u;
    default:
        return false;
    }
}

/* Select(c, F(x, k), F(y, k)) -> F(Select(c, x, y), k) when both arms are
 * the same pure elementwise op and only one operand position differs. The
 * arm definitions must be private to this select, so the transform removes
 * one instruction from the function. */
static bool fn_factor_select_ops(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 *uses;
    UINT32 b, k;
    bool changed = false;

    if (!m->t_bool || !fn->inst_cnt) return true;
    uses = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_cap * sizeof(*uses));
    if (!uses) return false;
    for (k = 0; k < fn->inst_cnt; ++k)
    {
        struct opt_inst *in = &fn->insts[k];
        const UINT32 *w;
        UINT32 p;
        if (in->dead) continue;
        w = m->wp.data + in->w_off;
        for (p = 1; p < in->wc; ++p)
            if (is_id_operand(w, in->wc, p, false) && w[p] < m->id_cap)
                uses[w[p]]++;
    }
    for (b = 0; b < fn->bb_cnt; ++b)
    {
        INT32 ii;
        for (ii = fn->bbs[b].first; ii >= 0; )
        {
            struct opt_inst *in = &fn->insts[ii];
            INT32 next = in->next;
            UINT32 ow[6], wa[16], wb[16], wc, a, bb_id, diff, nw[16], selw[6], noff;
            UINT16 aop = 0, bop = 0;
            UINT32 awc = 0, bwc = 0, sel_id, sel_type, type;
            const UINT32 *aw, *bw;
            INT32 ni;

            if (in->op != OP_Select || in->wc != 6u) { ii = next; continue; }
            memcpy(ow, m->wp.data + in->w_off, 6u * sizeof(UINT32));
            a = ow[4];
            bb_id = ow[5];
            if (a == bb_id || a >= m->id_cap || bb_id >= m->id_cap
                    || uses[a] != 1u || uses[bb_id] != 1u)
            {
                ii = next;
                continue;
            }
            aw = get_fn_def(m, fn, a, &aop, &awc);
            bw = get_fn_def(m, fn, bb_id, &bop, &bwc);
            if (!aw || !bw || aop != bop || awc != bwc || awc > 16u || awc < 4u
                    || !fn_factor_select_op(aop, awc))
            {
                ii = next;
                continue;
            }
            memcpy(wa, aw, awc * sizeof(UINT32));
            memcpy(wb, bw, awc * sizeof(UINT32));
            if (wa[1] != wb[1] || wa[1] != ow[1]) { ii = next; continue; }
            if (aop == OP_ExtInst && (wa[3] != wb[3] || wa[4] != wb[4]))
            {
                ii = next;
                continue;
            }
            diff = UINT32_MAX;
            for (wc = 3; wc < awc; ++wc)
            {
                if (aop == OP_ExtInst && wc < 5u) continue;
                if (wa[wc] == wb[wc]) continue;
                if (diff != UINT32_MAX) break;
                diff = wc;
            }
            if (diff == UINT32_MAX || wc != awc) { ii = next; continue; }
            if (aop == OP_CompositeExtract && diff != 3u) { ii = next; continue; }
            if (wa[diff] >= m->id_cap || wb[diff] >= m->id_cap) { ii = next; continue; }
            sel_type = m->id_type[wa[diff]];
            if (!select_type_ok(m, sel_type) || sel_type != m->id_type[wb[diff]]
                    || select_type_components(m, sel_type) == 0u
                    || select_type_components(m, sel_type)
                        != select_type_components(m, m->id_type[ow[3]]))
            {
                ii = next;
                continue;
            }
            sel_id = mod_alloc_id(m);
            if (!sel_id) { ii = next; continue; }
            selw[0] = (6u << 16) | OP_Select;
            selw[1] = sel_type;
            selw[2] = sel_id;
            selw[3] = ow[3];
            selw[4] = wa[diff];
            selw[5] = wb[diff];
            ni = fn_new_inst(m, fn, selw, 6u, b);
            if (ni < 0) { ii = next; continue; }
            bb_insert_before(fn, b, ii, ni);
            m->id_type[sel_id] = sel_type;
            m->id_fdef_fn[sel_id] = (INT32)(fn - m->fns);
            m->id_fdef_inst[sel_id] = ni;

            nw[0] = (awc << 16) | aop;
            nw[1] = wa[1];
            nw[2] = ow[2];
            for (k = 3; k < awc; ++k) nw[k] = (k == diff) ? sel_id : wa[k];
            noff = wp_alloc(&m->wp, nw, awc);
            if (noff == UINT32_MAX) { ii = next; continue; }
            type = ow[2];
            in = &fn->insts[ii];
            in->op = aop;
            in->wc = (UINT16)awc;
            in->w_off = noff;
            m->id_type[type] = wa[1];
            changed = true;
            ii = next;
        }
    }
    HeapFree(GetProcessHeap(), 0, uses);
    if (changed && changed_out) *changed_out = true;
    return true;
}

/* Whether what a load that is_gvn_pure_inst lets through finds can change while the program runs. */
static bool reads_memory(const struct spv_mod *m, const struct opt_fn *fn, const struct opt_inst *in)
{
    const UINT32 *w = m->wp.data + in->w_off, *chain;
    UINT32 base = w[3];
    UINT16 op;

    if ((in->op != OP_Load && in->op != OP_ImageFetch)
            || (base < m->id_cap && (m->id_flags[base] & IDF_PURE_META_IMG))) return false;
    if (in->op == OP_ImageFetch) return true;
    if ((chain = get_fn_def(m, fn, base, &op, NULL)) && op == OP_AccessChain) base = chain[3];
    return base >= m->id_cap || !(m->id_flags[base] & IDF_READONLY_VAR);
}

static bool ends_memory_state(const struct spv_mod *m, const struct opt_fn *fn, const struct opt_inst *in)
{
    return in->op == OP_ControlBarrier || in->op == OP_MemoryBarrier || inst_changes_memory(m, fn, in);
}

/* Number the states of memory that a program goes through: one that a block with several ways in starts with if those
 * bring different ones, and one behind every instruction that ends a state. If an instruction and one that dominates it
 * see the same number, no write lies between them on any way. Stores the number for the start of each block. */
static bool find_memory_states(const struct spv_mod *m, const struct opt_fn *fn, UINT32 *enter)
{
    UINT32 n = fn->bb_cnt, i, k, *leave;
    bool changed = true;
    INT32 ii;

    if (!(leave = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * sizeof(*leave)))) return false;
    memset(enter, 0, n * sizeof(*enter));
    for (i = 0; i < fn->rpo_cnt; ++i)
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
            if (ends_memory_state(m, fn, &fn->insts[ii])) leave[fn->rpo[i]] = n + 1u + ii;

    enter[fn->rpo[0]] = 1u + fn->rpo[0];
    while (changed)
    {
        changed = false;
        for (i = 1; i < fn->rpo_cnt; ++i)
        {
            UINT32 b = fn->rpo[i], state = 0;

            if (enter[b] == 1u + b) continue;
            for (k = 0; k < fn->bbs[b].pred_cnt; ++k)
            {
                UINT32 p = fn->preds[fn->bbs[b].pred_off + k], from = leave[p] ? leave[p] : enter[p];

                if (!from || from == state) continue; /* a way back that has not been followed yet */
                state = state ? 1u + b : from;
                if (state == 1u + b) break;
            }
            if (enter[b] == state) continue;
            enter[b] = state;
            changed = true;
        }
    }
    HeapFree(GetProcessHeap(), 0, leave);
    return true;
}

static bool fn_gvn_facts_simplify(struct spv_mod *m, struct opt_fn *fn, bool local_only, bool *changed_out)
{
    UINT32 n = fn->bb_cnt, ht_size = 2048u, ht_mask;
    struct gvn_entry *ht = NULL;
    struct gvn_undo *gundo = NULL;
    UINT32 gundo_cnt = 0, gundo_cap = 1024u;
    UINT32 *fact_val = NULL;
    struct fact_undo *fundo = NULL;
    UINT32 fundo_cnt = 0, fundo_cap = 256u;
    UINT32 *rep = NULL, rep_cap = m->id_cap;
    UINT32 *stk_bb = NULL, *stk_child = NULL, *stk_gmark = NULL, *stk_fmark = NULL, sp = 0;
    UINT32 *states = NULL;

    if (n == 0 || fn->rpo_cnt == 0) return true;

    if (local_only)
        ht_size = 4096u;
    else
        while (ht_size < fn->inst_cnt * 2u && ht_size < (1u << 20)) ht_size *= 2u;
    ht_mask = ht_size - 1u;

    ht        = HeapAlloc(GetProcessHeap(), 0, ht_size * sizeof(*ht));
    gundo     = HeapAlloc(GetProcessHeap(), 0, gundo_cap * sizeof(*gundo));
    fact_val  = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, rep_cap * sizeof(UINT32));
    fundo     = HeapAlloc(GetProcessHeap(), 0, fundo_cap * sizeof(*fundo));
    rep       = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, rep_cap * sizeof(UINT32));
    stk_bb    = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    stk_child = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    stk_gmark = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    stk_fmark = HeapAlloc(GetProcessHeap(), 0, n * sizeof(UINT32));
    if (!ht || !gundo || !fact_val || !fundo || !rep || !stk_bb || !stk_child || !stk_gmark || !stk_fmark)
        goto fail;
    /* Without a write it is all the same state. */
    if (m->memory_states && fn->has_mem_write && (!(states = HeapAlloc(GetProcessHeap(), 0, n * sizeof(*states)))
            || !find_memory_states(m, fn, states))) goto fail;

    {
        UINT32 i;
        for (i = 0; i < ht_size; ++i) { ht[i].hash = 0; ht[i].inst_idx = -1; ht[i].res_id = 0; }
    }

#define SET_FACT(ID, VAL) do { \
        UINT32 _fid = (ID), _fval = (VAL); \
        if (_fid < rep_cap && _fval && fact_val[_fid] != _fval) { \
            if (fundo_cnt >= fundo_cap) { \
                UINT32 _nc = fundo_cap * 2u; \
                struct fact_undo *_nf = HeapReAlloc(GetProcessHeap(), 0, fundo, _nc * sizeof(*fundo)); \
                if (!_nf) goto fail; \
                fundo = _nf; fundo_cap = _nc; \
            } \
            fundo[fundo_cnt].id = _fid; \
            fundo[fundo_cnt].prev_fact = fact_val[_fid]; \
            fundo_cnt++; \
            fact_val[_fid] = _fval; \
        } \
    } while (0)

    stk_bb[0] = 0;
    stk_child[0] = UINT32_MAX - 1u;
    sp = 1;

    while (sp > 0)
    {
        UINT32 bi = stk_bb[sp - 1u];
        if (stk_child[sp - 1u] == UINT32_MAX - 1u)
        {
            UINT32 state = states ? states[bi] : 0;
            INT32 ii, nxt;
            stk_gmark[sp - 1u] = gundo_cnt;
            stk_fmark[sp - 1u] = fundo_cnt;

            /* Record branch facts if bi has a single predecessor ending in BranchConditional */
            if (fn->bbs[bi].pred_cnt == 1u)
            {
                UINT32 p = fn->preds[fn->bbs[bi].pred_off];
                INT32 plast = fn->bbs[p].last;
                if (plast >= 0 && fn->insts[plast].op == OP_BranchConditional)
                {
                    const UINT32 *pw = m->wp.data + fn->insts[plast].w_off;
                    UINT32 cond = resolve_rep(rep, rep_cap, pw[1]);
                    UINT32 tlbl = pw[2], flbl = pw[3];
                    if (tlbl != flbl && (fn->bbs[bi].label_id == tlbl || fn->bbs[bi].label_id == flbl))
                    {
                        bool is_true = (fn->bbs[bi].label_id == tlbl);
                        UINT32 cbool = mod_get_const_bool(m, is_true);
                        UINT16 cop = 0;
                        const UINT32 *cw;
                        SET_FACT(cond, cbool);
                        cw = get_fn_def(m, fn, cond, &cop, NULL);
                        if (cw)
                        {
                            if (cop == OP_LogicalNot)
                            {
                                UINT32 inner = cw[3];
                                SET_FACT(inner, mod_get_const_bool(m, !is_true));
                            }
                            else if (is_true && cop == OP_LogicalAnd)
                            {
                                SET_FACT(cw[3], cbool);
                                SET_FACT(cw[4], cbool);
                            }
                            else if (!is_true && cop == OP_LogicalOr)
                            {
                                SET_FACT(cw[3], cbool);
                                SET_FACT(cw[4], cbool);
                            }
                            else if ((is_true && cop == OP_IEqual) || (!is_true && cop == OP_INotEqual))
                            {
                                UINT32 dummy = 0;
                                if (is_const32(m, cw[4], &dummy)) SET_FACT(cw[3], cw[4]);
                                else if (is_const32(m, cw[3], &dummy)) SET_FACT(cw[4], cw[3]);
                            }
                        }
                    }
                }
            }

            /* Visit instructions in bi */
            for (ii = fn->bbs[bi].first; ii >= 0; ii = nxt)
            {
                struct opt_inst *in = &fn->insts[ii];
                UINT32 *w = m->wp.data + in->w_off;
                UINT32 wc = in->wc, k;
                UINT32 rid, simpl;
                bool mutated = false;
                nxt = in->next;

                /* 1. Remap operands via global rep[] and scoped fact_val[].
                 * Never substitute branch facts into cross-lane, quad-derivative, or
                 * implicit-LOD ops whose neighbor/helper lanes may not satisfy the branch. */
                if (in->op != OP_Phi)
                {
                    bool allow_facts = !((in->op >= OP_GroupNonUniformAll && in->op <= OP_GroupNonUniformQuadSwap)
                            || is_group_vote_op(in->op)
                            || (in->op >= OP_DPdx && in->op <= OP_FwidthCoarse)
                            || in->op == OP_ImageSampleImplicitLod || in->op == OP_ImageSampleDrefImplicit
                            || in->op == OP_ImageSampleProjImplicit);
                    for (k = 1; k < wc; ++k)
                    {
                        if (is_id_operand(w, wc, k, false) && w[k] < rep_cap)
                        {
                            UINT32 v = resolve_rep(rep, rep_cap, w[k]);
                            while (allow_facts && v < rep_cap)
                            {
                                const UINT32 *select;
                                UINT16 select_op;
                                UINT32 cond;
                                bool taken;

                                if (fact_val[v])
                                {
                                    v = fact_val[v];
                                    break;
                                }
                                select = get_fn_def(m, fn, v, &select_op, NULL);
                                if (!select || select_op != OP_Select) break;
                                cond = resolve_rep(rep, rep_cap, select[3]);
                                if (cond < rep_cap && fact_val[cond]) cond = fact_val[cond];
                                if (!is_const_bool(m, cond, &taken)) break;
                                v = resolve_rep(rep, rep_cap, select[taken ? 4 : 5]);
                            }
                            if (v != w[k]) { w[k] = v; *changed_out = true; }
                        }
                    }
                }
                else
                {
                    for (k = 3; k < wc; k += 2)
                    {
                        if (w[k] < rep_cap && rep[w[k]])
                        {
                            UINT32 v = resolve_rep(rep, rep_cap, w[k]);
                            if (v != w[k]) { w[k] = v; *changed_out = true; }
                        }
                    }
                }

                /* 2. Exact algebraic/const/bitcast/select/phi simplification */
                rid = inst_res_id(w);
                simpl = try_simplify_inst(m, fn, in, &mutated);
                if (mutated)
                {
                    *changed_out = true;
                    /* Re-try once if mutation exposed another simplification */
                    w = m->wp.data + in->w_off;
                    simpl = try_simplify_inst(m, fn, in, &mutated);
                }
                if (simpl && rid && rid != simpl)
                {
                    if (rid < rep_cap) rep[rid] = simpl;
                    propagate_decor_on_replace(m, rid, simpl);
                    in->dead = 1;
                    bb_unlink_inst(fn, ii);
                    *changed_out = true;
                    continue;
                }

                /* 3. Scoped GVN/CSE for pure instructions */
                if (state && ends_memory_state(m, fn, in)) state = n + 1u + ii;
                if (rid && is_gvn_pure_inst(m, fn, in))
                {
                    UINT32 memory = state && reads_memory(m, fn, in) ? state : 0;
                    UINT32 h = hash_inst(m, in) ^ (memory * 2654435761u);
                    UINT32 slot = h & ht_mask, probes = 0;
                    bool found = false;
                    while (ht[slot].inst_idx >= 0 && probes < 16u)
                    {
                        if (ht[slot].hash == h && ht[slot].memory == memory
                                && inst_gvn_equal(m, in, &fn->insts[ht[slot].inst_idx]))
                        {
                            UINT32 existing = ht[slot].res_id;
                            if (rid < rep_cap) rep[rid] = existing;
                            in->dead = 1;
                            bb_unlink_inst(fn, ii);
                            *changed_out = true;
                            found = true;
                            break;
                        }
                        slot = (slot + 1u) & ht_mask;
                        probes++;
                    }
                    if (!found && probes < 16u)
                    {
                        if (gundo_cnt >= gundo_cap)
                        {
                            UINT32 nc = gundo_cap * 2u;
                            struct gvn_undo *ng = HeapReAlloc(GetProcessHeap(), 0, gundo, nc * sizeof(*gundo));
                            if (!ng) goto fail;
                            gundo = ng; gundo_cap = nc;
                        }
                        gundo[gundo_cnt].slot = slot;
                        gundo[gundo_cnt].prev = ht[slot];
                        gundo_cnt++;
                        ht[slot].hash = h;
                        ht[slot].inst_idx = ii;
                        ht[slot].res_id = rid;
                        ht[slot].memory = memory;
                    }
                }
            }

            if (local_only)
            {
                UINT32 gm = stk_gmark[sp - 1u], fm = stk_fmark[sp - 1u];
                while (gundo_cnt > gm)
                {
                    gundo_cnt--;
                    ht[gundo[gundo_cnt].slot] = gundo[gundo_cnt].prev;
                }
                while (fundo_cnt > fm)
                {
                    fundo_cnt--;
                    fact_val[fundo[fundo_cnt].id] = fundo[fundo_cnt].prev_fact;
                }
            }

            stk_child[sp - 1u] = fn->dom_child_head[bi];
        }
        else
        {
            UINT32 ch = stk_child[sp - 1u];
            if (ch != UINT32_MAX)
            {
                stk_child[sp - 1u] = fn->dom_child_next[ch];
                stk_bb[sp] = ch;
                stk_child[sp] = UINT32_MAX - 1u;
                sp++;
            }
            else
            {
                UINT32 gm = stk_gmark[sp - 1u], fm = stk_fmark[sp - 1u];
                while (gundo_cnt > gm)
                {
                    gundo_cnt--;
                    ht[gundo[gundo_cnt].slot] = gundo[gundo_cnt].prev;
                }
                while (fundo_cnt > fm)
                {
                    fundo_cnt--;
                    fact_val[fundo[fundo_cnt].id] = fundo[fundo_cnt].prev_fact;
                }
                sp--;
            }
        }
    }
#undef SET_FACT

    /* Final fixup for backedge OpPhi operands referencing IDs replaced later in RPO */
    {
        UINT32 i;
        for (i = 0; i < fn->rpo_cnt; ++i)
        {
            UINT32 bi = fn->rpo[i];
            INT32 ii;
            for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
            {
                UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                UINT32 wc = fn->insts[ii].wc, k;
                if (fn->insts[ii].op != OP_Phi) break;
                for (k = 3; k < wc; k += 2)
                {
                    if (w[k] < rep_cap && rep[w[k]])
                    {
                        UINT32 v = resolve_rep(rep, rep_cap, w[k]);
                        if (v != w[k]) { w[k] = v; *changed_out = true; }
                    }
                }
            }
        }
    }

    HeapFree(GetProcessHeap(), 0, ht);
    HeapFree(GetProcessHeap(), 0, gundo);
    HeapFree(GetProcessHeap(), 0, fact_val);
    HeapFree(GetProcessHeap(), 0, fundo);
    HeapFree(GetProcessHeap(), 0, rep);
    HeapFree(GetProcessHeap(), 0, stk_bb);
    HeapFree(GetProcessHeap(), 0, stk_child);
    HeapFree(GetProcessHeap(), 0, stk_gmark);
    HeapFree(GetProcessHeap(), 0, stk_fmark);
    HeapFree(GetProcessHeap(), 0, states);
    return true;

fail:
    HeapFree(GetProcessHeap(), 0, ht);
    HeapFree(GetProcessHeap(), 0, gundo);
    HeapFree(GetProcessHeap(), 0, fact_val);
    HeapFree(GetProcessHeap(), 0, fundo);
    HeapFree(GetProcessHeap(), 0, rep);
    HeapFree(GetProcessHeap(), 0, stk_bb);
    HeapFree(GetProcessHeap(), 0, stk_child);
    HeapFree(GetProcessHeap(), 0, stk_gmark);
    HeapFree(GetProcessHeap(), 0, stk_fmark);
    HeapFree(GetProcessHeap(), 0, states);
    return false;
}

/* ============================================================================
 * Pass 5: Natural-Loop LICM (Loop-Invariant Code Motion)
 * ============================================================================ */

/* The last block that is run whenever the loop at HDR is entered. A loop can end on its first pass, so that takes a block
 * that dominates all ways out; dominating the way back isn't enough. */
static UINT32 loop_exit_dominator(const struct opt_fn *fn, UINT32 hdr, UINT32 merge)
{
    UINT32 i, k, b, s, ret = UINT32_MAX;

    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        bool leaves;

        b = fn->rpo[i];
        if (!bb_dominates(fn, hdr, b) || (merge < fn->bb_cnt && bb_dominates(fn, merge, b))) continue;
        leaves = !fn->bbs[b].succ_cnt;
        for (k = 0; k < fn->bbs[b].succ_cnt && !leaves; ++k)
        {
            s = fn->succs[fn->bbs[b].succ_off + k];
            leaves = !bb_dominates(fn, hdr, s) || (merge < fn->bb_cnt && bb_dominates(fn, merge, s));
        }
        if (leaves) ret = ret == UINT32_MAX ? b : intersect_dom(fn, ret, b);
    }
    return ret == UINT32_MAX ? hdr : ret;
}

/* Whether every pass of the loop at HDR finds the same in memory. */
static bool loop_keeps_memory(const struct spv_mod *m, const struct opt_fn *fn, UINT32 hdr, UINT32 merge)
{
    UINT32 i, b;
    INT32 ii;

    if (!fn->has_mem_write) return true;
    if (!m->memory_states) return false;
    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        b = fn->rpo[i];
        if (!bb_dominates(fn, hdr, b) || (merge < fn->bb_cnt && bb_dominates(fn, merge, b))) continue;
        for (ii = fn->bbs[b].first; ii >= 0; ii = fn->insts[ii].next)
            if (ends_memory_state(m, fn, &fn->insts[ii])) return false;
    }
    return true;
}

/* ALWAYS says that the instruction is run whenever the loop is entered, PRE is the block it would go to, STEADY is what
 * loop_keeps_memory says. */
static bool is_licm_safe_inst(const struct spv_mod *m, const struct opt_fn *fn, const struct resource_uses *uses,
        const struct opt_inst *in, UINT32 pre, bool unconditional_in_loop, bool always, bool steady)
{
    const UINT32 *w = m->wp.data + in->w_off;
    UINT16 op = in->op;

    if (m->licm_no_loads
            && (op == OP_Load || op == OP_ImageFetch || op == OP_FunctionCall))
        return false;

    /* Never hoist divisions (potential div-by-zero if conditional) or side-effecting ops */
    if (op == OP_UDiv || op == OP_SDiv || op == OP_UMod) return false;
    if (op == OP_Load)
    {
        UINT32 ptr = w[3], base = ptr;
        UINT16 pop = 0;
        const UINT32 *pw = get_fn_def(m, fn, ptr, &pop, NULL);
        if (pw && pop == OP_AccessChain) base = pw[3];
        if (!(ptr < m->id_cap && (m->id_flags[ptr] & IDF_PURE_META_IMG))
                && !(base < m->id_cap && ((m->id_flags[base] & IDF_READONLY_VAR) != 0
                || ((m->id_flags[base] & IDF_NONWRITABLE_SSBO) != 0 && steady)))) return false;
        /* Never hoist NonUniform loads speculatively out of loop bodies. */
        if ((w[2] < m->id_cap && (m->id_flags[w[2]] & IDF_NONUNIFORM))
                || (ptr < m->id_cap && (m->id_flags[ptr] & IDF_NONUNIFORM)))
            return false;
        /* Only hoist memory loads from blocks executed unconditionally per loop entry
         * (or PushConstant/Input/PURE_META_IMG loads which are always fault-free). */
        if (!unconditional_in_loop && !m->pass_loads && !(ptr < m->id_cap && (m->id_flags[ptr] & IDF_PURE_META_IMG)))
        {
            INT32 gi = m->id_gdef[base];
            if (gi < 0) return false;
            if (m->wp.data[m->ginsts[gi].w_off + 3] != SC_PushConstant
                    && m->wp.data[m->ginsts[gi].w_off + 3] != SC_Input)
                return false;
        }
        return always || is_readable_at(m, fn, uses, in, pre);
    }
    if (op == OP_ImageFetch)
    {
        if (w[3] >= m->id_cap || (!(m->id_flags[w[3]] & IDF_PURE_META_IMG) && !m->pass_loads)) return false;
        if ((w[2] < m->id_cap && (m->id_flags[w[2]] & IDF_NONUNIFORM))
                || (w[3] < m->id_cap && (m->id_flags[w[3]] & IDF_NONUNIFORM)))
            return false;
        if (m->pass_loads) return always || is_readable_at(m, fn, uses, in, pre);
        return unconditional_in_loop;
    }
    if (op == OP_FunctionCall)
    {
        /* Pure metadata helpers (e.g. fn_translate_heap_idx) clamp indices on the always-resident
         * stride buffer and cannot fault, so they can safely hoist once operands are loop-invariant. */
        return w[3] < m->id_cap && (m->id_flags[w[3]] & IDF_PURE_FN) != 0
                && !(w[2] < m->id_cap && (m->id_flags[w[2]] & IDF_NONUNIFORM))
                && (always || is_speculatable_call(m, w[3]));
    }
    if (op == OP_Phi || op == OP_Variable || op == OP_CopyObject) return false;
    /* Never hoist NonUniform-decorated ops out of conditional blocks */
    if (!unconditional_in_loop && w[2] < m->id_cap && (m->id_flags[w[2]] & IDF_NONUNIFORM))
        return false;
    return is_gvn_pure_inst(m, fn, in) && (always || is_readable_at(m, fn, uses, in, pre));
}

static bool licm_load_is_uniform(struct spv_mod *m, struct opt_fn *fn, UINT32 ptr)
{
    UINT32 depth;

    for (depth = 0; depth < 8u; ++depth)
    {
        UINT16 pop = 0;
        const UINT32 *pw = get_fn_def(m, fn, ptr, &pop, NULL);
        if (!pw) break;
        if (pop != OP_AccessChain && pop != OP_CopyObject && pop != OP_Bitcast) break;
        ptr = pw[3];
    }
    if (ptr < m->id_cap && m->id_gdef[ptr] >= 0)
    {
        const struct opt_ginst *gi = &m->ginsts[m->id_gdef[ptr]];
        return gi->op == OP_Variable && gi->wc >= 4u && m->wp.data[gi->w_off + 3] == SC_Uniform;
    }
    return false;
}

/* Count distinct loop-invariant OpLoads that LICM can hoist, and whether
 * any reads a Uniform (UBO) descriptor. Used to choose a pressure-aware
 * placement strategy without mutating the CFG. */
struct licm_scan_ctx
{
    struct spv_mod *m;
    struct opt_fn *fn;
    INT32 fi;
    UINT32 hdr, merge, cont, pre, last;
    bool steady;
    const struct resource_uses *uses;
    UINT32 *loc_bb;
    UINT8 *state; /* 0 unset, 1 visiting, 2 invariant, 3 not invariant */
};

static bool licm_scan_hoist(struct licm_scan_ctx *s, UINT32 k)
{
    struct opt_inst *in = &s->fn->insts[k];
    const UINT32 *w;
    UINT32 bi = s->loc_bb[k], z;
    bool uncond;

    if (bi == s->pre) return true;
    if (bi >= s->fn->bb_cnt) { s->state[k] = 3; return false; }
    if (s->state[k] == 2) return true;
    if (s->state[k]) return false;
    if (bi == s->merge || !bb_dominates(s->fn, s->hdr, bi)
            || (s->merge < s->fn->bb_cnt && bb_dominates(s->fn, s->merge, bi)))
    {
        /* Defined outside the loop body: invariant exactly when it already
         * dominates the preheader, matching the real LICM operand check. */
        if (!bb_dominates(s->fn, bi, s->pre))
        {
            s->state[k] = 3;
            return false;
        }
        s->state[k] = 2;
        return true;
    }
    w = s->m->wp.data + in->w_off;
    if (!inst_res_id(w) || in->wc < 2u) { s->state[k] = 3; return false; }
    uncond = (bi == s->hdr) || (s->cont < s->fn->bb_cnt && bb_dominates(s->fn, bi, s->cont));
    if (!is_licm_safe_inst(s->m, s->fn, s->uses, in, s->pre, uncond, bb_dominates(s->fn, bi, s->last), s->steady))
    {
        s->state[k] = 3;
        return false;
    }
    s->state[k] = 1;
    for (z = 1; z < in->wc; ++z)
    {
        UINT32 op_id;
        if (!is_id_operand(w, in->wc, z, false)) continue;
        op_id = w[z];
        if (op_id < s->m->id_cap && s->m->id_fdef_fn[op_id] == s->fi
                && s->m->id_fdef_inst[op_id] >= 0)
        {
            if (!licm_scan_hoist(s, (UINT32)s->m->id_fdef_inst[op_id]))
            {
                s->state[k] = 3;
                return false;
            }
        }
    }
    s->state[k] = 2;
    s->loc_bb[k] = s->pre;
    return true;
}

static void fn_licm_scan_loads(struct spv_mod *m, struct opt_fn *fn, const struct resource_uses *uses,
        UINT32 *hoist_count, bool *has_uniform)
{
    UINT32 i, k, total_loads = 0;
    INT32 fi = (INT32)(fn - m->fns);
    UINT32 *loc_bb, *cand;
    UINT8 *is_pre, *state;

    *hoist_count = 0;
    *has_uniform = false;
    if (!fn->inst_cnt || !fn->bb_cnt) return;
    for (k = 0; k < fn->inst_cnt; ++k)
        if (!fn->insts[k].dead && fn->insts[k].op == OP_Load) total_loads++;
    if (total_loads < 8u)
    {
        *hoist_count = total_loads;
        return;
    }
    loc_bb = HeapAlloc(GetProcessHeap(), 0, fn->inst_cnt * sizeof(*loc_bb));
    cand = HeapAlloc(GetProcessHeap(), 0, fn->inst_cnt * sizeof(*cand));
    state = HeapAlloc(GetProcessHeap(), 0, fn->inst_cnt * sizeof(*state));
    is_pre = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, fn->bb_cnt * sizeof(*is_pre));
    if (!loc_bb || !cand || !state || !is_pre)
    {
        HeapFree(GetProcessHeap(), 0, loc_bb);
        HeapFree(GetProcessHeap(), 0, cand);
        HeapFree(GetProcessHeap(), 0, state);
        HeapFree(GetProcessHeap(), 0, is_pre);
        return;
    }
    for (i = 0; i < fn->inst_cnt; ++i)
        loc_bb[i] = fn->insts[i].bb;

    for (i = fn->rpo_cnt; i-- > 0; )
    {
        UINT32 hdr = fn->rpo[i];
        UINT32 merge, cont, pre = UINT32_MAX, out_preds = 0, cand_cnt = 0;

        if (!fn->bbs[hdr].is_loop_hdr) continue;
        merge = fn->bbs[hdr].merge_bb;
        cont = fn->bbs[hdr].cont_bb;
        for (k = 0; k < fn->bbs[hdr].pred_cnt; ++k)
        {
            UINT32 p = fn->preds[fn->bbs[hdr].pred_off + k];
            if (!bb_dominates(fn, hdr, p))
            {
                pre = p;
                out_preds++;
            }
        }
        if (out_preds != 1u || pre >= fn->bb_cnt) continue;
        if (fn->bbs[pre].last < 0 || fn->insts[fn->bbs[pre].last].op != OP_Branch) continue;
        {
            INT32 pprev = fn->insts[fn->bbs[pre].last].prev;
            if (pprev >= 0 && (fn->insts[pprev].op == OP_SelectionMerge
                    || fn->insts[pprev].op == OP_LoopMerge))
                continue;
        }
        is_pre[pre] = 1;

        /* A preexisting Uniform load disqualifies the header strategy no
         * matter how many loads are hoisted, so skip the simulation. */
        {
            INT32 ii;
            for (ii = fn->bbs[pre].first; ii >= 0; ii = fn->insts[ii].next)
            {
                struct opt_inst *in = &fn->insts[ii];
                if (!in->dead && in->op == OP_Load && in->wc >= 4u
                        && licm_load_is_uniform(m, fn, m->wp.data[in->w_off + 3]))
                {
                    *has_uniform = true;
                    *hoist_count = total_loads;
                    goto done;
                }
            }
        }

        for (k = 0; k < fn->inst_cnt; ++k)
        {
            UINT32 bi = loc_bb[k];
            if (fn->insts[k].dead || bi >= fn->bb_cnt) continue;
            if (bi == merge || !bb_dominates(fn, hdr, bi)) continue;
            if (merge < fn->bb_cnt && bb_dominates(fn, merge, bi)) continue;
            cand[cand_cnt++] = k;
        }
        if (!cand_cnt) continue;

        {
            struct licm_scan_ctx ctx;
            UINT32 ci;
            memset(state, 0, fn->inst_cnt * sizeof(*state));
            ctx.m = m;
            ctx.fn = fn;
            ctx.fi = fi;
            ctx.hdr = hdr;
            ctx.merge = merge;
            ctx.cont = cont;
            ctx.pre = pre;
            ctx.last = loop_exit_dominator(fn, hdr, merge);
            ctx.steady = loop_keeps_memory(m, fn, hdr, merge);
            ctx.uses = uses;
            ctx.loc_bb = loc_bb;
            ctx.state = state;
            for (ci = 0; ci < cand_cnt; ++ci)
                licm_scan_hoist(&ctx, cand[ci]);
        }
    }

    /* Count every live load that ends in a loop preheader, including loads
     * already present there, and note whether any reads a UBO descriptor. */
    for (k = 0; k < fn->inst_cnt; ++k)
    {
        struct opt_inst *in = &fn->insts[k];
        UINT32 bi = loc_bb[k];
        if (in->dead || in->op != OP_Load || bi >= fn->bb_cnt || !is_pre[bi]) continue;
        (*hoist_count)++;
        if (in->wc >= 4u && licm_load_is_uniform(m, fn, m->wp.data[in->w_off + 3]))
            *has_uniform = true;
    }

done:
    HeapFree(GetProcessHeap(), 0, loc_bb);
    HeapFree(GetProcessHeap(), 0, cand);
    HeapFree(GetProcessHeap(), 0, state);
    HeapFree(GetProcessHeap(), 0, is_pre);
}

static bool fn_licm(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 i, loop_cnt = 0;
    INT32 fi = (INT32)(fn - m->fns);
    bool auto_hdr = false, auto_skip_loads = false;
    struct resource_uses uses = {0};

    if (!m->licm) return true;

    for (i = 0; i < fn->bb_cnt; ++i)
        if (fn->bbs[i].is_loop_hdr) loop_cnt++;
    if (!loop_cnt) return true;
    if (!collect_resource_uses(m, fn, &uses)) return false;
    if (m->licm_auto)
    {
        if (!fn->licm_policy)
        {
            if (m->pass_loads)
            {
                /* A mesh shader makes up to four passes for the threads of its group, and waits for its loads in each. */
                fn->licm_policy = 1;
            }
            else if (loop_cnt > 20u)
            {
                /* Many nested/sequential loops: hoisted metadata would stay live
                 * across the whole function; keep loads local to each loop.
                 * Load-dense functions still benefit from hoisting, so only
                 * apply the pressure limit when the load count is modest. */
                UINT32 loads = 0;
                for (i = 0; i < fn->inst_cnt; ++i)
                    if (!fn->insts[i].dead && fn->insts[i].op == OP_Load) loads++;
                fn->licm_policy = loads <= 1024u && !m->loop_loads ? 3 : 1;
            }
            else if (!loop_cnt)
            {
                fn->licm_policy = 1;
            }
            else
            {
                UINT32 hoisted = 0;
                bool has_uniform = false;
                fn_licm_scan_loads(m, fn, &uses, &hoisted, &has_uniform);
                fn->licm_policy = (hoisted >= 8u && !has_uniform) ? 2 : 1;
            }
        }
        auto_skip_loads = (fn->licm_policy == 3);
        auto_hdr = (fn->licm_policy == 2);
    }

    /* Iterate RPO in reverse (innermost loops first so values can cascade outwards!) */
    for (i = fn->rpo_cnt; i-- > 0; )
    {
        UINT32 hdr = fn->rpo[i];
        UINT32 merge, cont, pre = UINT32_MAX, k, out_preds = 0, j, last;
        bool moved = true, steady;

        if (!fn->bbs[hdr].is_loop_hdr) continue;
        merge = fn->bbs[hdr].merge_bb;
        cont = fn->bbs[hdr].cont_bb;

        /* Find unique outside-loop preheader predecessor ending in unconditional OpBranch hdr */
        for (k = 0; k < fn->bbs[hdr].pred_cnt; ++k)
        {
            UINT32 p = fn->preds[fn->bbs[hdr].pred_off + k];
            if (!bb_dominates(fn, hdr, p))
            {
                pre = p;
                out_preds++;
            }
        }
        if (out_preds != 1u || pre >= fn->bb_cnt) continue;
        if (fn->bbs[pre].last < 0 || fn->insts[fn->bbs[pre].last].op != OP_Branch) continue;
        /* Never hoist into a preheader whose branch is itself a merge header */
        {
            INT32 pprev = fn->insts[fn->bbs[pre].last].prev;
            if (pprev >= 0 && (fn->insts[pprev].op == OP_SelectionMerge || fn->insts[pprev].op == OP_LoopMerge))
                continue;
        }

        last = loop_exit_dominator(fn, hdr, merge);
        steady = loop_keeps_memory(m, fn, hdr, merge);
        /* Hoist invariant instructions from blocks in natural loop(hdr) */
        while (moved)
        {
            moved = false;
            for (j = i; j < fn->rpo_cnt; ++j)
            {
                UINT32 bi = fn->rpo[j];
                bool uncond, always;
                INT32 ii, nxt;
                if (bi == merge || !bb_dominates(fn, hdr, bi)) continue;
                if (merge < fn->bb_cnt && bb_dominates(fn, merge, bi)) continue;

                uncond = (bi == hdr) || (cont < fn->bb_cnt && bb_dominates(fn, bi, cont));
                always = bb_dominates(fn, bi, last);
                for (ii = fn->bbs[bi].first; ii >= 0; ii = nxt)
                {
                    struct opt_inst *in = &fn->insts[ii];
                    const UINT32 *w = m->wp.data + in->w_off;
                    UINT32 wc = in->wc, rid;
                    bool inv = true;
                    bool load_inst, mem_inst;
                    UINT32 target;
                    nxt = in->next;

                    load_inst = in->op == OP_Load;
                    mem_inst = load_inst || in->op == OP_ImageFetch || in->op == OP_FunctionCall;
                    if (auto_skip_loads && mem_inst) continue;
                    rid = inst_res_id(w);
                    if (!rid || !is_licm_safe_inst(m, fn, &uses, in, pre, uncond, always, steady)) continue;
                    if ((m->licm_force_hdr || auto_hdr) && load_inst)
                        target = hdr;
                    else
                        target = pre;
                    if (target == bi) continue;

                    for (k = 1; k < wc; ++k)
                    {
                        UINT32 op_id;
                        if (!is_id_operand(w, wc, k, false)) continue;
                        op_id = w[k];
                        if (op_id < m->id_cap && m->id_fdef_fn[op_id] == fi && m->id_fdef_inst[op_id] >= 0)
                        {
                            UINT32 def_bb = fn->insts[m->id_fdef_inst[op_id]].bb;
                            if (!bb_dominates(fn, def_bb, target)) { inv = false; break; }
                        }
                    }
                    if (inv)
                    {
                        INT32 ins_pt = bb_term_insert_point(fn, target);
                        bb_unlink_inst(fn, ii);
                        bb_insert_before(fn, target, ins_pt, ii);
                        moved = true;
                        *changed_out = true;
                    }
                }
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, uses.uses);
    return true;
}

/* ============================================================================
 * Pass 5b: Backward Guarded-Demand OpSelect Unwrapping (100% Bit-Exact)
 *
 * When a trap-free pure value x = OpSelect(c, a, b) is ONLY observed by pure
 * consumers that are themselves guarded by the exact same boolean c (e.g.
 * chains of EXEC-guarded VGPR updates within a divergent block), x is
 * observationally identical to a across all 2^32 bit patterns (including NaN,
 * -0.0, +/-Inf). Unwrapping eliminates millions of intermediate OpSelects.
 * ============================================================================ */

static bool is_trap_free_pure_op(const struct spv_mod *m, const struct opt_inst *in)
{
    UINT16 op = in->op;
    if (op == OP_ExtInst)
        return m->wp.data[in->w_off + 3] == m->glsl_ext_id;
    if (op == OP_FunctionCall)
    {
        UINT32 fid = m->wp.data[in->w_off + 3], fi;
        if (fid < m->id_cap && (m->id_flags[fid] & IDF_PURE_FN))
        {
            for (fi = 0; fi < m->fn_cnt; ++fi)
                if (m->fns[fi].fn_id == fid && m->fns[fi].is_mul_legacy)
                    return true;
        }
        return false;
    }
    switch (op)
    {
    case OP_VectorExtractDynamic:
    case OP_VectorShuffle:
    case OP_CompositeConstruct:
    case OP_CompositeExtract:
    case OP_CompositeInsert:
    case OP_CopyObject:
    case OP_ConvertFToU:
    case OP_ConvertFToS:
    case OP_ConvertSToF:
    case OP_ConvertUToF:
    case OP_UConvert:
    case OP_SConvert:
    case OP_FConvert:
    case OP_Bitcast:
    case OP_SNegate:
    case OP_FNegate:
    case OP_IAdd:
    case OP_FAdd:
    case OP_ISub:
    case OP_FSub:
    case OP_IMul:
    case OP_FMul:
    case OP_FDiv:
    case OP_FRem:
    case OP_FMod:
    case OP_IAddCarry:
    case OP_ISubBorrow:
    case OP_UMulExtended:
    case OP_SMulExtended:
    case OP_IsNan:
    case OP_IsInf:
    case OP_LogicalEqual:
    case OP_LogicalNotEqual:
    case OP_LogicalOr:
    case OP_LogicalAnd:
    case OP_LogicalNot:
    case OP_IEqual:
    case OP_INotEqual:
    case OP_UGreaterThan:
    case OP_SGreaterThan:
    case OP_UGreaterThanEqual:
    case OP_SGreaterThanEqual:
    case OP_ULessThan:
    case OP_SLessThan:
    case OP_ULessThanEqual:
    case OP_SLessThanEqual:
    case OP_FOrdEqual:
    case OP_FUnordEqual:
    case OP_FOrdNotEqual:
    case OP_FUnordNotEqual:
    case OP_FOrdLessThan:
    case OP_FUnordLessThan:
    case OP_FOrdGreaterThan:
    case OP_FUnordGreaterThan:
    case OP_FOrdLessThanEqual:
    case OP_FUnordLessThanEqual:
    case OP_FOrdGreaterThanEqual:
    case OP_FUnordGreaterThanEqual:
    case OP_ShiftRightLogical:
    case OP_ShiftRightArithmetic:
    case OP_ShiftLeftLogical:
    case OP_BitwiseOr:
    case OP_BitwiseXor:
    case OP_BitwiseAnd:
    case OP_Not:
    case OP_BitFieldInsert:
    case OP_BitFieldSExtract:
    case OP_BitFieldUExtract:
    case OP_BitReverse:
    case OP_BitCount:
        return true;
    default:
        return false;
    }
}

static bool is_side_effect_inst(const struct spv_mod *m, const struct opt_inst *in);

#define XS_GUARD_MAX 8u
#define XS_GUARD_UNSEEN 0xffu

static void guard_set_merge(UINT8 *cnt, UINT32 *lits, UINT32 cap, UINT32 id,
        const UINT32 *src, UINT32 sn)
{
    UINT32 k, j, n;

    if (!id || id >= cap) return;
    if (sn > XS_GUARD_MAX) sn = XS_GUARD_MAX;
    if (cnt[id] == XS_GUARD_UNSEEN)
    {
        cnt[id] = (UINT8)sn;
        for (k = 0; k < sn; ++k)
            lits[(size_t)id * XS_GUARD_MAX + k] = src[k];
        return;
    }
    if (!cnt[id] || !sn)
    {
        cnt[id] = 0;
        return;
    }
    n = 0;
    for (k = 0; k < cnt[id]; ++k)
    {
        UINT32 lit = lits[(size_t)id * XS_GUARD_MAX + k];
        for (j = 0; j < sn; ++j)
        {
            if (src[j] == lit)
            {
                lits[(size_t)id * XS_GUARD_MAX + n++] = lit;
                break;
            }
        }
    }
    cnt[id] = (UINT8)n;
}

static UINT32 guard_set_add_lit(UINT32 *dst, UINT32 dn, UINT32 lit)
{
    UINT32 j;

    for (j = 0; j < dn; ++j)
        if (dst[j] == lit) return dn;
    if (dn < XS_GUARD_MAX) dst[dn++] = lit;
    return dn;
}

static bool guard_set_has(const UINT8 *cnt, const UINT32 *lits, UINT32 cap,
        UINT32 id, UINT32 lit)
{
    UINT32 k;

    if (!id || id >= cap || cnt[id] == XS_GUARD_UNSEEN) return false;
    for (k = 0; k < cnt[id]; ++k)
        if (lits[(size_t)id * XS_GUARD_MAX + k] == lit) return true;
    return false;
}

/* Evaluate a pure boolean expression under assumed guard literals:
 * -1 unknown, 0 false, 1 true, 2 contradiction (unreachable). */
static int guard_eval_bool(const struct spv_mod *m, const struct opt_fn *fn,
        const UINT32 *bdef, UINT32 cap, UINT32 id, const UINT32 *lits,
        UINT32 n, UINT32 depth)
{
    const struct opt_inst *in;
    const UINT32 *w;
    INT32 found = -1;
    UINT32 k, bi;

    if (!id || id >= cap || depth > 8u) return -1;
    if (id == m->c_true) return 1;
    if (id == m->c_false) return 0;
    for (k = 0; k < n; ++k)
    {
        if ((lits[k] & 0x7fffffffu) == id)
        {
            INT32 v = (lits[k] & 0x80000000u) ? 1 : 0;
            if (found >= 0 && found != v) return 2;
            found = v;
        }
    }
    if (found >= 0) return found;
    bi = bdef[id];
    if (bi == UINT32_MAX || (UINT32)bi >= fn->inst_cnt) return -1;
    in = &fn->insts[bi];
    if (in->dead) return -1;
    w = m->wp.data + in->w_off;
    if (in->op == OP_LogicalNot && in->wc >= 4u)
    {
        int a = guard_eval_bool(m, fn, bdef, cap, w[3], lits, n, depth + 1u);
        if (a == 0) return 1;
        if (a == 1) return 0;
        return a;
    }
    if ((in->op == OP_LogicalAnd || in->op == OP_LogicalOr) && in->wc >= 5u)
    {
        int a = guard_eval_bool(m, fn, bdef, cap, w[3], lits, n, depth + 1u);
        int b = guard_eval_bool(m, fn, bdef, cap, w[4], lits, n, depth + 1u);
        if (in->op == OP_LogicalAnd)
        {
            if (a == 0 || b == 0) return 0;
            if (a == 1 && b == 1) return 1;
            return -1;
        }
        if (a == 1 || b == 1) return 1;
        if (a == 0 && b == 0) return 0;
        return -1;
    }
    return -1;
}

static bool fn_unwrap_guarded_selects(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 cap = m->id_cap, i;
    UINT8 *gcnt = NULL;
    UINT32 *glits = NULL, *rep = NULL, *lbl_bb = NULL, *bdef = NULL;
    bool unwrapped = false;

    if (fn->rpo_cnt == 0) return true;
    gcnt = HeapAlloc(GetProcessHeap(), 0, cap * sizeof(UINT8));
    glits = HeapAlloc(GetProcessHeap(), 0, (size_t)cap * XS_GUARD_MAX * sizeof(UINT32));
    lbl_bb = HeapAlloc(GetProcessHeap(), 0, cap * sizeof(UINT32));
    bdef = HeapAlloc(GetProcessHeap(), 0, cap * sizeof(UINT32));
    if (!gcnt || !glits || !lbl_bb || !bdef)
    {
        HeapFree(GetProcessHeap(), 0, gcnt);
        HeapFree(GetProcessHeap(), 0, glits);
        HeapFree(GetProcessHeap(), 0, lbl_bb);
        HeapFree(GetProcessHeap(), 0, bdef);
        return false;
    }
    memset(gcnt, XS_GUARD_UNSEEN, cap * sizeof(UINT8));
    memset(lbl_bb, 0xff, cap * sizeof(UINT32));
    memset(bdef, 0xff, cap * sizeof(UINT32));
    for (i = 0; i < fn->bb_cnt; ++i)
        if (fn->bbs[i].label_id < cap) lbl_bb[fn->bbs[i].label_id] = i;
    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        UINT32 bi = fn->rpo[i];
        INT32 ii;
        for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const struct opt_inst *in = &fn->insts[ii];
            const UINT32 *w = m->wp.data + in->w_off;
            UINT32 rid = inst_res_id(w);
            if (!in->dead && rid && rid < cap
                    && (in->op == OP_LogicalNot || in->op == OP_LogicalAnd || in->op == OP_LogicalOr))
                bdef[rid] = (UINT32)ii;
        }
    }

    /* Pre-mark backedge OpPhi operands unguarded so loop-carried literals stay sound. */
    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        UINT32 bi = fn->rpo[i];
        INT32 ii;
        for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const UINT32 *w;
            UINT32 wc, k;
            if (fn->insts[ii].op != OP_Phi) break;
            w = m->wp.data + fn->insts[ii].w_off;
            wc = fn->insts[ii].wc;
            for (k = 3; k < wc; k += 2)
            {
                UINT32 pb = find_bb_by_label(lbl_bb, cap, w[k + 1u]);
                if (pb == UINT32_MAX || fn->bbs[pb].rpo_idx >= fn->bbs[bi].rpo_idx)
                    guard_set_merge(gcnt, glits, cap, w[k], NULL, 0);
            }
        }
    }

    /* Backward demand propagation in reverse RPO order.  Each ID carries the
     * intersection of all boolean literal guards under which its consumers
     * observe it; a value observed under several guards keeps only the literals
     * common to every observation. */
    for (i = fn->rpo_cnt; i-- > 0; )
    {
        UINT32 bi = fn->rpo[i];
        INT32 ii;
        for (ii = fn->bbs[bi].last; ii >= 0; ii = fn->insts[ii].prev)
        {
            const struct opt_inst *in = &fn->insts[ii];
            const UINT32 *w = m->wp.data + in->w_off;
            UINT32 wc = in->wc, rid = inst_res_id(w), k;
            UINT32 g_self = (rid && rid < cap) ? gcnt[rid] : 0;

            if (in->op == OP_Phi)
            {
                if (rid && g_self != XS_GUARD_UNSEEN)
                {
                    UINT32 gn = (g_self > 0 && g_self != XS_GUARD_UNSEEN)
                            ? (g_self > XS_GUARD_MAX ? XS_GUARD_MAX : g_self) : 0;
                    const UINT32 *src = gn ? &glits[(size_t)rid * XS_GUARD_MAX] : NULL;
                    for (k = 3; k + 1u < wc; k += 2u)
                    {
                        UINT32 pb = find_bb_by_label(lbl_bb, cap, w[k + 1u]);
                        if (pb != UINT32_MAX && fn->bbs[pb].rpo_idx < fn->bbs[bi].rpo_idx)
                            guard_set_merge(gcnt, glits, cap, w[k], src, gn);
                    }
                }
                continue;
            }
            if (rid && g_self == XS_GUARD_UNSEEN && !is_side_effect_inst(m, in))
                continue; /* dead instruction imposes no demand */

            if (in->op == OP_Select && wc == 6 && w[3] < cap && m->id_type[w[3]] == m->t_bool)
            {
                UINT32 tmp[XS_GUARD_MAX];
                UINT32 cond = w[3], a = w[4], b = w[5];
                UINT32 gn = 0, n;

                if (rid && rid < cap && g_self != XS_GUARD_UNSEEN)
                {
                    gn = g_self > XS_GUARD_MAX ? XS_GUARD_MAX : g_self;
                    for (k = 0; k < gn; ++k)
                        tmp[k] = glits[(size_t)rid * XS_GUARD_MAX + k];
                }
                /* cond is observed whenever the select result is observed;
                 * true arm only under (cond, true), false arm under (cond, false). */
                guard_set_merge(gcnt, glits, cap, cond, tmp, gn);
                n = guard_set_add_lit(tmp, gn, cond | 0x80000000u);
                guard_set_merge(gcnt, glits, cap, a, tmp, n);
                n = guard_set_add_lit(tmp, gn, cond);
                guard_set_merge(gcnt, glits, cap, b, tmp, n);
            }
            else if (rid && g_self > 0 && g_self != XS_GUARD_UNSEEN && is_trap_free_pure_op(m, in))
            {
                UINT32 gn = g_self > XS_GUARD_MAX ? XS_GUARD_MAX : g_self;
                const UINT32 *src = &glits[(size_t)rid * XS_GUARD_MAX];
                for (k = 1; k < wc; ++k)
                    if (is_id_operand(w, wc, k, false))
                        guard_set_merge(gcnt, glits, cap, w[k], src, gn);
            }
            else
            {
                for (k = 1; k < wc; ++k)
                    if (is_id_operand(w, wc, k, false))
                        guard_set_merge(gcnt, glits, cap, w[k], NULL, 0);
            }
        }
    }

    /* Apply replacements for all OpSelect(c, a, b) observed only under one arm */
    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        UINT32 bi = fn->rpo[i];
        INT32 ii, nxt;
        for (ii = fn->bbs[bi].first; ii >= 0; ii = nxt)
        {
            struct opt_inst *in = &fn->insts[ii];
            const UINT32 *w = m->wp.data + in->w_off;
            UINT32 rep_id = 0;
            nxt = in->next;
            if (in->op == OP_Select && in->wc == 6 && w[3] < cap && m->id_type[w[3]] == m->t_bool)
            {
                UINT32 rid = w[2], cond = w[3], a = w[4], b = w[5];
                if (rid && rid < cap && gcnt[rid] != XS_GUARD_UNSEEN && gcnt[rid] > 0)
                {
                    UINT32 gl[XS_GUARD_MAX], gn = gcnt[rid], k;
                    int ev;
                    if (gn > XS_GUARD_MAX) gn = XS_GUARD_MAX;
                    for (k = 0; k < gn; ++k)
                        gl[k] = glits[(size_t)rid * XS_GUARD_MAX + k];
                    ev = guard_eval_bool(m, fn, bdef, cap, cond, gl, gn, 0);
                    if (ev == 1 || ev == 2) rep_id = a;
                    else if (ev == 0) rep_id = b;
                    else if (guard_set_has(gcnt, glits, cap, rid, cond | 0x80000000u)) rep_id = a;
                    else if (guard_set_has(gcnt, glits, cap, rid, cond)) rep_id = b;
                    if (rep_id && rep_id != rid)
                    {
                        if (!rep)
                        {
                            rep = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof(UINT32));
                            if (!rep)
                            {
                                HeapFree(GetProcessHeap(), 0, gcnt);
                                HeapFree(GetProcessHeap(), 0, glits);
                                HeapFree(GetProcessHeap(), 0, lbl_bb);
                                HeapFree(GetProcessHeap(), 0, bdef);
                                return false;
                            }
                        }
                        rep[rid] = rep_id;
                        propagate_decor_on_replace(m, rid, rep_id);
                        in->dead = 1;
                        bb_unlink_inst(fn, ii);
                        unwrapped = true;
                    }
                }
            }
        }
    }

    if (unwrapped)
    {
        *changed_out = true;
        for (i = 0; i < fn->rpo_cnt; ++i)
        {
            UINT32 bi = fn->rpo[i];
            INT32 ii;
            for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
            {
                UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                UINT32 wc = fn->insts[ii].wc, k;
                for (k = 1; k < wc; ++k)
                {
                    if (is_id_operand(w, wc, k, false) && w[k] < cap && rep[w[k]])
                        w[k] = resolve_rep(rep, cap, w[k]);
                }
            }
        }
    }

    HeapFree(GetProcessHeap(), 0, rep);
    HeapFree(GetProcessHeap(), 0, glits);
    HeapFree(GetProcessHeap(), 0, gcnt);
    HeapFree(GetProcessHeap(), 0, lbl_bb);
    HeapFree(GetProcessHeap(), 0, bdef);
    return true;
}

/* ============================================================================
 * Pass 5a: Own Bits of Lane Masks
 *
 * A guest lane mask is a word made of ballots, and a lane that depends on it tests its own bit in there. That bit follows
 * from the predicates that went into the ballots, by the same and/or/xor/not, and needs no word: a ballot whose result
 * dominates the test was run by this lane, so the lane's bit is the lane's predicate. The same goes for a phi or a select
 * of masks, also around a loop.
 *
 * Every mask word gets one boolean next to it, so that nothing is computed twice. Tests for an empty mask are left alone: as
 * votes on that boolean they take the driver far more code than the words do.
 *
 * Other words have either all bits or none, which is how a lane keeps a mask that nobody else looks at. Mesh and pixel
 * shaders are full of them. With the same boolean a test of such a word for zero is no test of a word any more, and
 * (word & x) != 0 is the boolean and x != 0. Then fn_demand() can see what it takes to get somewhere.
 * ============================================================================ */

struct own_bits
{
    struct spv_mod *m;
    struct opt_fn *fn;
    UINT32 cap;
    UINT32 *index; /* by id: position in words[] + 1 */
    struct own_bit_word
    {
        UINT32 id, bit; /* the word, the boolean */
        bool   known, wanted;
        bool   full; /* all bits or none */
    } *words;
    UINT32 count, size;
};

/* Is this a test of one bit of a word, the one of the lane itself? Returns the word. */
static UINT32 own_bit_test(const struct spv_mod *m, const struct opt_fn *fn, const struct opt_inst *in)
{
    const UINT32 *w = m->wp.data + in->w_off, *a, *s, *l;
    UINT32 zero, one, awc, swc, side;
    UINT16 aop, sop, lop;

    if ((in->op != OP_INotEqual && in->op != OP_IEqual) || in->wc != 5u) return 0;
    side = is_const32(m, w[3], &zero) ? 4u : 3u;
    if (!is_const32(m, w[7u - side], &zero) || zero) return 0;
    if (!(a = get_fn_def(m, fn, w[side], &aop, &awc)) || aop != OP_BitwiseAnd || awc != 5u) return 0;
    for (side = 3; side <= 4u; ++side)
    {
        UINT32 word, lane;

        if (!(s = get_fn_def(m, fn, a[side], &sop, &swc)) || swc != 5u) continue;
        if (sop == OP_ShiftLeftLogical && is_const32(m, s[3], &one) && one == 1u)
        {
            word = a[7u - side]; /* word & (1 << lane) */
            lane = s[4];
        }
        else if (sop == OP_ShiftRightLogical && is_const32(m, a[7u - side], &one) && one == 1u)
        {
            word = s[3]; /* (word >> lane) & 1 */
            lane = s[4];
        }
        else continue;
        if ((l = get_fn_def(m, fn, lane, &lop, NULL)) && lop == OP_Load && l[3] == m->var_subgroup_local_id) return word;
    }
    return 0;
}

static struct own_bit_word *own_bits_word(const struct own_bits *o, UINT32 id)
{
    return id && id < o->cap && o->index[id] ? &o->words[o->index[id] - 1u] : NULL;
}

/* Is this a test of a word for zero? Returns the word. */
static UINT32 zero_test(const struct spv_mod *m, const struct opt_inst *in)
{
    const UINT32 *w = m->wp.data + in->w_off;
    UINT32 val;

    if (!m->full_masks || (in->op != OP_INotEqual && in->op != OP_IEqual) || in->wc != 5u) return 0;
    if (is_const32(m, w[4], &val)) return val ? 0 : w[3];
    return is_const32(m, w[3], &val) && !val ? w[4] : 0;
}

/* ID has either all bits or none, and isn't constant. */
static struct own_bit_word *own_bits_full(const struct own_bits *o, UINT32 id)
{
    struct own_bit_word *x = own_bits_word(o, id);
    UINT32 val;

    return x && x->full && !is_const32(o->m, id, &val) ? x : NULL;
}

/* A word that has all bits or none, and another one: the other one of ID, or 0 */
static UINT32 own_bits_split(const struct own_bits *o, UINT32 id, struct own_bit_word **full)
{
    const UINT32 *w;
    UINT32 wc, side;
    UINT16 op;

    if (!(w = get_fn_def(o->m, o->fn, id, &op, &wc)) || op != OP_BitwiseAnd || wc != 5u) return 0;
    for (side = 3; side <= 4u; ++side) if ((*full = own_bits_full(o, w[side]))) return w[7u - side];
    return 0;
}

/* The boolean of a word that needs no instruction, or 0. */
static UINT32 own_bit_leaf(struct spv_mod *m, const struct opt_fn *fn, UINT32 id)
{
    UINT32 val;

    if (is_const32(m, id, &val)) return !val ? m->c_false : val == UINT32_MAX ? m->c_true : 0;
    return get_self_ballot_predicate(m, fn, id);
}

/* The operands of a word that are words again: from *first in steps of *step. */
static bool own_bit_operands(UINT16 op, UINT32 wc, UINT32 *first, UINT32 *end, UINT32 *step)
{
    *first = 3u;
    *end = wc;
    *step = 1u;
    switch (op)
    {
    case OP_BitwiseAnd: case OP_BitwiseOr: case OP_BitwiseXor: return wc == 5u;
    case OP_Not: return wc == 4u;
    case OP_Select: *first = 4u; return wc == 6u;
    case OP_Phi: *step = 2u; return true;
    default: return false;
    }
}

static bool own_bits_collect(struct own_bits *o, UINT32 id)
{
    if (id >= o->cap || o->index[id]) return true;
    if (o->count == o->size)
    {
        UINT32 size = o->size ? o->size * 2u : 256u;
        struct own_bit_word *grown = o->words
                ? HeapReAlloc(GetProcessHeap(), 0, o->words, size * sizeof(*grown))
                : HeapAlloc(GetProcessHeap(), 0, size * sizeof(*grown));

        if (!grown) return false;
        o->words = grown;
        o->size = size;
    }
    memset(&o->words[o->count], 0, sizeof(*o->words));
    o->words[o->count].id = id;
    o->index[id] = ++o->count;
    return true;
}

static bool fn_own_bits(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    struct own_bits o = {m, fn, m->id_cap};
    UINT32 i, k, first = 0, end = 0, step = 1, wc = 0, word;
    struct own_bit_word *x;
    bool ret = false, again;
    const UINT32 *w;
    UINT16 op = 0;
    INT32 ii;

    if (((!m->ballot_self || !m->var_subgroup_local_id) && !m->full_masks) || !fn->rpo_cnt) return true;
    if (!(o.index = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, o.cap * sizeof(*o.index)))) return false;

    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            fn->insts[ii].bb = fn->rpo[i];
            if ((word = own_bit_test(m, fn, &fn->insts[ii])) && !own_bits_collect(&o, word)) goto done;
            if ((word = zero_test(m, &fn->insts[ii])) && !own_bits_collect(&o, word)) goto done;
        }
    }
    if (!o.count || !mod_get_const_bool(m, true) || !mod_get_const_bool(m, false))
    {
        ret = true;
        goto done;
    }
    for (i = 0; i < o.count; ++i)
    {
        if ((o.words[i].bit = own_bit_leaf(m, fn, o.words[i].id)))
        {
            o.words[i].known = true;
            o.words[i].full = is_const32(m, o.words[i].id, &word);
            continue;
        }
        if (!(w = get_fn_def(m, fn, o.words[i].id, &op, &wc)) || !own_bit_operands(op, wc, &first, &end, &step)
                || (op == OP_Select && m->id_type[w[3]] != m->t_bool))
            continue;
        o.words[i].known = o.words[i].full = true;
        for (k = first; k < end; k += step) if (!own_bits_collect(&o, w[k])) goto done;
    }

    /* Whatever has an operand without a boolean has none either, and the same goes for all bits or none. */
    do
    {
        for (again = false, i = o.count; i-- > 0; )
        {
            if (!o.words[i].known || o.words[i].bit) continue;
            w = get_fn_def(m, fn, o.words[i].id, &op, &wc);
            own_bit_operands(op, wc, &first, &end, &step);
            for (k = first; k < end; k += step)
            {
                x = own_bits_word(&o, w[k]);
                if (o.words[i].full && !(x && x->known && x->full))
                {
                    o.words[i].full = false;
                    again = true;
                }
                if (x && x->known) continue;
                o.words[i].known = false;
                again = true;
                break;
            }
        }
    } while (again);

    for (i = 0; i < fn->rpo_cnt; ++i)
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            if ((x = own_bits_word(&o, own_bit_test(m, fn, &fn->insts[ii]))) && x->known) x->wanted = true;
            else if ((word = zero_test(m, &fn->insts[ii]))
                    && ((x = own_bits_full(&o, word)) || own_bits_split(&o, word, &x))) x->wanted = true;
        }
    do
    {
        for (again = false, i = 0; i < o.count; ++i)
        {
            if (!o.words[i].wanted || o.words[i].bit) continue;
            if (!(o.words[i].bit = mod_alloc_id(m))) goto done;
            w = get_fn_def(m, fn, o.words[i].id, &op, &wc);
            own_bit_operands(op, wc, &first, &end, &step);
            for (k = first; k < end; k += step) own_bits_word(&o, w[k])->wanted = true;
            again = true;
        }
    } while (again);

    for (i = 0; i < o.count; ++i)
    {
        UINT32 *nw, buf[6], def, id;
        INT32 ni;

        if (!o.words[i].wanted || own_bit_leaf(m, fn, o.words[i].id)) continue;
        def = m->id_fdef_inst[o.words[i].id];
        w = get_fn_def(m, fn, o.words[i].id, &op, &wc);
        own_bit_operands(op, wc, &first, &end, &step);
        nw = wc <= ARRAY_SIZE(buf) ? buf : HeapAlloc(GetProcessHeap(), 0, wc * sizeof(*nw));
        if (!nw) goto done;
        memcpy(nw, w, wc * sizeof(*nw));
        if (op == OP_BitwiseAnd) op = OP_LogicalAnd;
        else if (op == OP_BitwiseOr) op = OP_LogicalOr;
        else if (op == OP_BitwiseXor) op = OP_LogicalNotEqual;
        else if (op == OP_Not) op = OP_LogicalNot;
        nw[0] = (wc << 16) | op;
        nw[1] = m->t_bool;
        nw[2] = o.words[i].bit;
        for (k = first; k < end; k += step) nw[k] = own_bits_word(&o, nw[k])->bit;
        ni = fn_new_inst(m, fn, nw, wc, fn->insts[def].bb);
        id = o.words[i].bit;
        if (nw != buf) HeapFree(GetProcessHeap(), 0, nw);
        if (ni < 0) goto done;
        bb_insert_before(fn, fn->insts[def].bb, op == OP_Phi ? (INT32)def : fn->insts[def].next, ni);
        m->id_type[id] = m->t_bool;
        m->id_fdef_fn[id] = (INT32)(fn - m->fns);
        m->id_fdef_inst[id] = ni;
        *changed_out = true;
    }

    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            struct opt_inst *in = &fn->insts[ii];
            bool none = in->op == OP_IEqual;
            UINT32 nw[4], off, bit = 0, other;

            if ((x = own_bits_word(&o, own_bit_test(m, fn, in))) && x->wanted) bit = x->bit;
            else if (!(word = zero_test(m, in))) continue;
            else if ((x = own_bits_full(&o, word))) bit = x->bit;
            else if ((other = own_bits_split(&o, word, &x)))
            {
                UINT32 zero = m->wp.data[in->w_off + (m->wp.data[in->w_off + 3u] == word ? 4u : 3u)];

                if (!(other = fn_insert_bool_binop(m, fn, in->bb, ii, OP_INotEqual, other, zero))
                        || !(bit = fn_insert_bool_binop(m, fn, fn->insts[ii].bb, ii, OP_LogicalAnd, x->bit, other)))
                    goto done;
                in = &fn->insts[ii]; /* they may have moved */
            }
            if (!bit) continue;
            nw[0] = (4u << 16) | (none ? OP_LogicalNot : OP_CopyObject);
            nw[1] = m->t_bool;
            nw[2] = m->wp.data[in->w_off + 2u];
            nw[3] = bit;
            if ((off = wp_alloc(&m->wp, nw, ARRAY_SIZE(nw))) == UINT32_MAX) goto done;
            in->op = nw[0] & 0xffffu;
            in->wc = ARRAY_SIZE(nw);
            in->w_off = off;
            *changed_out = true;
        }
    }
    ret = true;

done:
    HeapFree(GetProcessHeap(), 0, o.words);
    HeapFree(GetProcessHeap(), 0, o.index);
    return ret;
}

/* ============================================================================
 * Joined ballots
 *
 * The guest combines lane masks as words. Here each of its comparisons is a flag of the lane that a ballot turns into
 * such a word. Of two ballots that are only there for the and, or or xor of their words, one of the same operation on
 * the flags does as well: both have a bit for each lane that runs, and zeros for the others. The lanes that run have to
 * be the same for both, that is, both are in the same block with nothing in between that may end some.
 * ============================================================================ */

static bool wf_rewrite(struct spv_mod *m, struct opt_fn *fn, INT32 ii, const UINT32 *w, UINT32 wc);
static UINT32 wf_insert(struct spv_mod *m, struct opt_fn *fn, INT32 before, UINT32 *w, UINT32 wc);

/* The ballot that word ID is made of if nothing else needs the two, or -1. */
static INT32 joined_ballot(const struct spv_mod *m, const struct opt_fn *fn, const UINT32 *uses, const UINT32 *epochs,
        UINT32 cap, UINT32 epoch, UINT32 id)
{
    const UINT32 *w;
    UINT32 wc;
    UINT16 op;

    if (id >= cap || uses[id] != 1u || !get_self_ballot_predicate(m, fn, id)) return -1;
    w = get_fn_def(m, fn, id, &op, &wc);
    if (w[3] >= cap || uses[w[3]] != 1u || epochs[w[3]] != epoch) return -1;
    return m->id_fdef_inst[w[3]];
}

static bool fn_join_ballots(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 cap = m->id_cap, epoch = 0, i, k, *uses, *epochs;
    bool ret = false;
    INT32 ii;

    if (!m->t_bool) return true;
    uses = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof(*uses));
    epochs = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof(*epochs));
    if (!uses || !epochs) goto done;
    for (i = 0; i < fn->rpo_cnt; ++i)
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
            for (k = 1; k < fn->insts[ii].wc; ++k)
                if (is_id_operand(w, fn->insts[ii].wc, k, false) && w[k] < cap) ++uses[w[k]];
        }

    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        ++epoch;
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            UINT16 op = fn->insts[ii].op;
            UINT32 w[5], n[5];
            INT32 ballot[2], word[2];

            memcpy(w, m->wp.data + fn->insts[ii].w_off, min(fn->insts[ii].wc, 5u) * sizeof(*w));
            if (op == OP_FunctionCall || op == OP_DemoteToHelperInvocation) ++epoch;
            if (op == OP_GroupNonUniformBallot && w[2] < cap) epochs[w[2]] = epoch;
            if ((op != OP_BitwiseAnd && op != OP_BitwiseOr && op != OP_BitwiseXor) || w[1] != m->t_u32 || w[3] == w[4]) continue;
            for (k = 0; k < 2u; ++k)
            {
                if ((ballot[k] = joined_ballot(m, fn, uses, epochs, cap, epoch, w[3 + k])) < 0) break;
                n[3 + k] = m->wp.data[fn->insts[ballot[k]].w_off + 4u];
                word[k] = m->id_fdef_inst[w[3 + k]];
            }
            if (k < 2u) continue;

            n[0] = (5u << 16) | (op == OP_BitwiseAnd ? OP_LogicalAnd : op == OP_BitwiseOr ? OP_LogicalOr : OP_LogicalNotEqual);
            n[1] = m->t_bool;
            if (!(k = wf_insert(m, fn, ii, n, 5u))) goto done;
            /* One of the ballots moves here, its word becomes the result. */
            m->wp.data[fn->insts[ballot[1]].w_off + 4u] = k;
            bb_unlink_inst(fn, ballot[1]);
            bb_insert_before(fn, fn->insts[ii].bb, ii, ballot[1]);
            w[0] = (5u << 16) | OP_CompositeExtract;
            w[3] = m->wp.data[fn->insts[ballot[1]].w_off + 2u];
            w[4] = 0;
            if (!wf_rewrite(m, fn, ii, w, 5u)) goto done;
            for (k = 0; k < 2u; ++k)
            {
                fn->insts[word[k]].dead = 1;
                bb_unlink_inst(fn, word[k]);
            }
            fn->insts[ballot[0]].dead = 1;
            bb_unlink_inst(fn, ballot[0]);
            *changed_out = true;
        }
    }
    ret = true;

done:
    HeapFree(GetProcessHeap(), 0, uses);
    HeapFree(GetProcessHeap(), 0, epochs);
    return ret;
}

/* ============================================================================
 * Waterfalls
 *
 * The guest takes descriptors from scalar registers. Where the lanes of a wave want different ones, its compiler makes
 * a loop: take what the first lane left wants, read with that for all lanes that want the same, go on without those.
 *
 * The host takes a descriptor from each lane. So a lane can read with its own at once, which is what it gets from the
 * one pass that serves it, as the value of that pass equals its own. What remains of the loop is its first pass, with
 * the lane's own value in the place of the one of the first lane. Both halves of a folded wave have own values, so what
 * is read is copied for each.
 *
 * This is for loops that do nothing but read. All that leaves them has to be the masks of the lanes left, which are
 * empty then, or a value that a lane keeps from the pass that served it. A lane that takes no part may hold anything,
 * and reads with the value of the first one that does, as in the first pass of the loop.
 *
 * Masks may only have lanes that run. With others the loop would never end, or by its limit: no pass can serve them.
 * ============================================================================ */

#define WF_MAX_BLOCKS  32u
#define WF_MAX_LEADERS 16u

static bool is_read_or_pure_op(UINT32 op);
static bool var_is_desc_array_storage(const struct spv_mod *m, UINT32 var_id);

/* One of the halves of a wave, or all of it */
struct wf_half
{
    UINT32 mask, mask_first, mask_next; /* the lanes that are left: phi, before the loop, for the next pass */
    UINT32 left;                        /* this lane is: a phi, or a test of its bit in MASK */
    UINT32 left_first, left_next;       /* of the phi, otherwise 0 */
    UINT32 served;                      /* in this pass: left, and has what the first lane has */
    UINT32 compared;                    /* bits of leaders[] */
};

struct wf_leader
{
    UINT32 id;
    UINT32 own[2]; /* what a lane of each half has there */
    int first;     /* the half that it is taken from while that has lanes left */
};

struct wf_loop
{
    UINT32 path[WF_MAX_BLOCKS], path_cnt; /* its blocks, each after those that lead to it */
    UINT32 exit, back;
    UINT32 merge, back_label;
    UINT32 limit_next;   /* of the flag that a limit was reached, or 0 */
    bool straight;       /* no branch but the one out of it */
    struct wf_half half[2];
    UINT32 half_cnt;
    struct wf_leader leaders[WF_MAX_LEADERS];
    UINT32 leader_cnt;
};

struct wf_proved
{
    UINT32 words[256], count;
};

struct waterfalls
{
    struct spv_mod *m;
    struct opt_fn *fn;
    UINT32 cap;
    UINT32 *use_at, *uses; /* by id: where its users start in uses[] */
    UINT32 *loop_of;       /* by block: number of the loop */
    UINT32 *copy[2];       /* by id: what it is for a lane's own value */
    UINT32 *checked[2];    /* by id: number of the loop where its copy is known to be possible */
    UINT8 *callee;         /* by function: 1 only reads, 2 does more */
    UINT32 number;
    UINT32 *budget;        /* steps left to compare a mask with the lanes' flags */
    UINT32 *flag_of, *no_flag; /* by id: what is known to be the lane's bit of that word, and what isn't */
    struct wf_proved *proved;  /* of flag_of: found in this comparison, the last ones on what is still assumed */
};

static bool wf_rewrite(struct spv_mod *m, struct opt_fn *fn, INT32 ii, const UINT32 *w, UINT32 wc)
{
    UINT32 off = wp_alloc(&m->wp, w, wc);

    if (off == UINT32_MAX) return false;
    fn->insts[ii].op = (UINT16)(w[0] & 0xffffu);
    fn->insts[ii].wc = (UINT16)wc;
    fn->insts[ii].w_off = off;
    return true;
}

static UINT32 wf_insert(struct spv_mod *m, struct opt_fn *fn, INT32 before, UINT32 *w, UINT32 wc)
{
    UINT32 id = mod_alloc_id(m);
    INT32 ni;

    if (!id) return 0;
    w[2] = id;
    if ((ni = fn_new_inst(m, fn, w, wc, fn->insts[before].bb)) < 0) return 0;
    bb_insert_before(fn, fn->insts[before].bb, before, ni);
    m->id_type[id] = w[1];
    m->id_fdef_fn[id] = (INT32)(fn - m->fns);
    m->id_fdef_inst[id] = ni;
    return id;
}

static bool wf_needs_neighbours(UINT32 op)
{
    return op == OP_ImageSampleImplicitLod || op == OP_ImageSampleDrefImplicit || op == OP_ImageSampleProjImplicit
            || op == OP_ImageSampleProjImplicit + 2u || op == OP_ImageQueryLod || (op >= OP_DPdx && op <= OP_FwidthCoarse);
}

static struct opt_fn *wf_function(struct spv_mod *m, UINT32 id)
{
    UINT32 i;

    for (i = 0; i < m->fn_cnt; ++i) if (m->fns[i].fn_id == id && !m->fns[i].dead) return &m->fns[i];
    return NULL;
}

static bool wf_only_reads(struct waterfalls *s, UINT32 id, UINT32 depth);

static bool wf_reads(struct waterfalls *s, const struct opt_inst *in, UINT32 depth)
{
    const UINT32 *w = s->m->wp.data + in->w_off;

    if (in->op == OP_FunctionCall) return wf_only_reads(s, w[3], depth + 1u);
    /* Modf and Frexp have a second result, in memory. */
    if (in->op == OP_ExtInst && (w[3] != s->m->glsl_ext_id || w[4] == 35u || w[4] == 51u)) return false;
    return is_read_or_pure_op(in->op) && !wf_needs_neighbours(in->op);
}

static bool wf_only_reads(struct waterfalls *s, UINT32 id, UINT32 depth)
{
    struct opt_fn *fn = wf_function(s->m, id);
    UINT32 i;
    INT32 ii;

    if (!fn || depth > 4u) return false;
    if (s->callee[fn - s->m->fns]) return s->callee[fn - s->m->fns] == 1u;
    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            UINT16 op = fn->insts[ii].op;
            if (op == OP_SelectionMerge || (is_terminator_op(op) && op != OP_Kill)) continue;
            if (wf_reads(s, &fn->insts[ii], depth)) continue;
            s->callee[fn - s->m->fns] = 2;
            return false;
        }
    }
    s->callee[fn - s->m->fns] = 1;
    return true;
}

static bool wf_inside(const struct waterfalls *s, UINT32 id)
{
    INT32 ii = id < s->cap && s->m->id_fdef_fn[id] == (INT32)(s->fn - s->m->fns) ? s->m->id_fdef_inst[id] : -1;

    return ii >= 0 && s->loop_of[s->fn->insts[ii].bb] == s->number;
}

/* The operands of an instruction of the loop with this opcode, NULL if ID is something else */
static const UINT32 *wf_def(const struct waterfalls *s, UINT32 id, UINT32 op)
{
    UINT16 have;
    const UINT32 *w = wf_inside(s, id) ? get_fn_def(s->m, s->fn, id, &have, NULL) : NULL;

    return w && have == op ? w : NULL;
}

static bool wf_is_zero(const struct waterfalls *s, UINT32 id)
{
    UINT32 val;

    return is_const32(s->m, id, &val) && !val;
}

/* The flag of each lane that a word has the ballot of, or 0 */
static UINT32 wf_ballot(const struct waterfalls *s, UINT32 id)
{
    UINT32 wc, scope;
    UINT16 op;
    const UINT32 *w = get_fn_def(s->m, s->fn, id, &op, &wc);

    if (!w || op != OP_CompositeExtract || wc != 5u || w[4]) return 0;
    w = get_fn_def(s->m, s->fn, w[3], &op, &wc);
    return w && op == OP_GroupNonUniformBallot && is_const32(s->m, w[3], &scope) && scope == 3u ? w[4] : 0;
}

/* M != 0: the half, or -1 */
static int wf_mask_left(const struct waterfalls *s, const struct wf_loop *l, UINT32 id, bool next)
{
    const UINT32 *w = wf_def(s, id, OP_INotEqual);
    UINT32 h, x;

    if (!w || (!wf_is_zero(s, w[3]) && !wf_is_zero(s, w[4]))) return -1;
    x = wf_is_zero(s, w[3]) ? w[4] : w[3];
    for (h = 0; h < l->half_cnt; ++h) if (x == (next ? l->half[h].mask_next : l->half[h].mask)) return h;
    return -1;
}

/* The first lane that is left in a half, which may be any lane if there is none */
static int wf_first_lane(const struct waterfalls *s, const struct wf_loop *l, UINT32 id)
{
    const UINT32 *w;
    UINT32 h;
    int left = -1;

    if ((w = wf_def(s, id, OP_Select)) && wf_is_zero(s, w[5]) && (left = wf_mask_left(s, l, w[3], false)) >= 0) id = w[4];
    if (!(w = wf_def(s, id, OP_ExtInst)) || w[3] != s->m->glsl_ext_id || w[4] != GLSL_FindILsb) return -1;
    for (h = 0; h < l->half_cnt; ++h) if (w[5] == l->half[h].mask && (left < 0 || (UINT32)left == h)) return h;
    return -1;
}

/* A shuffle from the first lane of a half */
static int wf_first_value(const struct waterfalls *s, const struct wf_loop *l, UINT32 id, UINT32 *own)
{
    const UINT32 *w = wf_def(s, id, OP_GroupNonUniformShuffle);
    UINT32 scope;

    if (!w || !is_const32(s->m, w[3], &scope) || scope != 3u || wf_inside(s, w[4])) return -1;
    *own = w[4];
    return wf_first_lane(s, l, w[5]);
}

/* What the first lane that is left has: the number of the leader, or -1 */
static int wf_leader(const struct waterfalls *s, struct wf_loop *l, UINT32 id)
{
    struct wf_leader n = {id};
    const UINT32 *w;
    UINT32 i;
    int h;

    for (i = 0; i < l->leader_cnt; ++i) if (l->leaders[i].id == id) return i;
    if (l->leader_cnt == WF_MAX_LEADERS) return -1;
    if (l->half_cnt == 1u)
    {
        if (wf_first_value(s, l, id, &n.own[0])) return -1;
    }
    else
    {
        if (!(w = wf_def(s, id, OP_Select)) || (h = wf_mask_left(s, l, w[3], false)) < 0) return -1;
        if (wf_first_value(s, l, w[4], &n.own[h]) != h || wf_first_value(s, l, w[5], &n.own[!h]) != !h) return -1;
        /* All from the same lane, or a pass may serve none. */
        if (l->leader_cnt && l->leaders[0].first != h) return -1;
        n.first = h;
    }
    l->leaders[l->leader_cnt] = n;
    return l->leader_cnt++;
}

/* Is it true for exactly those lanes of a half that have what the leader has? */
static bool wf_same(const struct waterfalls *s, struct wf_loop *l, UINT32 h, UINT32 id, UINT32 depth)
{
    const UINT32 *w;
    UINT32 k;
    int n;

    if (id == l->half[h].left) return true;
    if (depth > 8u) return false;
    if ((w = wf_def(s, id, OP_LogicalAnd))) return wf_same(s, l, h, w[3], depth + 1u) && wf_same(s, l, h, w[4], depth + 1u);
    if (!(w = wf_def(s, id, OP_IEqual))) return false;
    for (k = 3; k < 5u; ++k)
    {
        if ((n = wf_leader(s, l, w[k])) < 0 || l->leaders[n].own[h] != w[7u - k]) continue;
        l->half[h].compared |= 1u << n;
        return true;
    }
    return false;
}

/* A count of the passes that doesn't end the loop before each lane had one */
static bool wf_enough_passes(const struct waterfalls *s, const struct wf_loop *l, UINT32 id)
{
    const UINT32 *w = wf_def(s, id, OP_ULessThan), *next, *phi;
    UINT32 val, count, k;

    if (!w || !is_const32(s->m, w[4], &val) || val < 32u * l->half_cnt) return false;
    count = w[3];
    if ((next = wf_def(s, count, OP_IAdd)))
    {
        k = is_const32(s->m, next[3], &val) ? 4u : 3u;
        if (!is_const32(s->m, next[7u - k], &val) || val != 1u) return false;
        count = next[k];
    }
    if (!(phi = wf_def(s, count, OP_Phi)) || s->fn->insts[s->m->id_fdef_inst[count]].bb != l->path[0]) return false;
    k = l->back_label == phi[4] ? 5u : 3u; /* from before the loop */
    if (!wf_is_zero(s, phi[k]) || !(next = wf_def(s, phi[8u - k], OP_IAdd))) return false;
    return (next[3] == count && is_const32(s->m, next[4], &val) && val == 1u)
            || (next[4] == count && is_const32(s->m, next[3], &val) && val == 1u);
}

/* The halves of which ID has the value VAL while they have lanes left */
static UINT32 wf_covers(const struct waterfalls *s, const struct wf_loop *l, UINT32 id, bool val, UINT32 depth)
{
    const UINT32 *w;
    UINT32 h;
    int left;

    if (depth > 8u) return 0;
    if ((w = wf_def(s, id, OP_LogicalNot))) return wf_covers(s, l, w[3], !val, depth + 1u);
    if ((w = wf_def(s, id, val ? OP_LogicalOr : OP_LogicalAnd)))
        return wf_covers(s, l, w[3], val, depth + 1u) | wf_covers(s, l, w[4], val, depth + 1u);
    if ((w = wf_def(s, id, val ? OP_INotEqual : OP_IEqual)) && (wf_is_zero(s, w[3]) || wf_is_zero(s, w[4])))
    {
        const UINT32 *either;

        id = wf_is_zero(s, w[3]) ? w[4] : w[3];
        if ((either = wf_def(s, id, OP_BitwiseOr)) && l->half_cnt == 2u
                && ((either[3] == l->half[0].mask_next && either[4] == l->half[1].mask_next)
                || (either[4] == l->half[0].mask_next && either[3] == l->half[1].mask_next))) return 3u;
        for (h = 0; h < l->half_cnt; ++h) if (id == l->half[h].mask_next) return 1u << h;
        return 0;
    }
    if (val && (left = wf_mask_left(s, l, id, true)) >= 0) return 1u << left;
    return 0;
}

/* A flag that a limit of passes was reached, here or before. Then the loop may end with lanes left, which are served
 * nevertheless in the one pass that remains. The flag stays as it was. */
static bool wf_limit_flag(const struct waterfalls *s, struct wf_loop *l, UINT32 id)
{
    const UINT32 *w = wf_def(s, id, OP_Phi), *n, *no;
    UINT32 next, k;

    if (!w || w[1] != s->m->t_bool || s->fn->insts[s->m->id_fdef_inst[id]].bb != l->path[0]) return false;
    next = w[4] == l->back_label ? w[3] : w[5];
    if ((n = wf_def(s, next, OP_LogicalNot)) && (n = wf_def(s, n[3], OP_LogicalAnd)))
    {
        for (k = 3; k < 5u; ++k)
            if ((no = wf_def(s, n[k], OP_LogicalNot)) && no[3] == id && wf_enough_passes(s, l, n[7u - k])) break;
        if (k == 5u) return false;
    }
    else if ((n = wf_def(s, next, OP_LogicalOr)))
    {
        k = n[3] == id ? 4u : 3u;
        if (n[7u - k] != id || !(no = wf_def(s, n[k], OP_LogicalNot)) || !wf_enough_passes(s, l, no[3])) return false;
    }
    else return false;
    l->limit_next = next;
    return true;
}

/* Does it go on while lanes are left? */
static bool wf_goes_on(const struct waterfalls *s, struct wf_loop *l, UINT32 id, bool val, UINT32 depth, bool *covered)
{
    const UINT32 *w;

    if (depth > 8u) return false;
    if (wf_covers(s, l, id, val, 0) == (1u << l->half_cnt) - 1u) return (*covered = true);
    if ((w = wf_def(s, id, OP_LogicalNot))) return wf_goes_on(s, l, w[3], !val, depth + 1u, covered);
    if ((w = wf_def(s, id, val ? OP_LogicalAnd : OP_LogicalOr)))
        return wf_goes_on(s, l, w[3], val, depth + 1u, covered) && wf_goes_on(s, l, w[4], val, depth + 1u, covered);
    return val ? wf_enough_passes(s, l, id) : wf_limit_flag(s, l, id);
}

/* Can a lane have this from its own value? */
static bool wf_can_copy(struct waterfalls *s, struct wf_loop *l, UINT32 h, UINT32 id, UINT32 depth)
{
    const struct opt_inst *in;
    const UINT32 *w;
    UINT32 k;
    int n;

    if (!wf_inside(s, id) || s->checked[h][id] == s->number) return true;
    if (depth > 64u) return false;
    in = &s->fn->insts[s->m->id_fdef_inst[id]];
    if (in->op == OP_Select || in->op == OP_GroupNonUniformShuffle)
    {
        if ((n = wf_leader(s, l, id)) >= 0) return l->half[h].compared >> n & 1u;
    }
    if ((in->op == OP_Phi && in->bb == l->path[0]) || in->wc > 64u || !wf_reads(s, in, 0)
            || (s->m->id_flags[id] & IDF_OTHER_DECOR)) return false;
    w = s->m->wp.data + in->w_off;
    for (k = 1; k < in->wc; ++k)
        if (is_id_operand(w, in->wc, k, false) && !wf_can_copy(s, l, h, w[k], depth + 1u)) return false;
    s->checked[h][id] = s->number;
    return true;
}

static bool wf_opaque(const struct spv_mod *m, UINT32 type)
{
    INT32 gi = type < m->id_cap ? m->id_gdef[type] : -1;

    return gi >= 0 && (m->ginsts[gi].op == OP_TypeImage || m->ginsts[gi].op == OP_TypeSampler
            || m->ginsts[gi].op == OP_TypeSampledImage);
}

/* Marks a result that is a descriptor of each lane's own. INDEX: is the one of the descriptor such? */
static void wf_mark(struct spv_mod *m, const UINT32 *w, UINT32 wc, bool index)
{
    UINT32 op = w[0] & 0xffffu;
    bool mark = false;

    if (op == OP_AccessChain) mark = index && wc >= 5u && var_is_desc_array_storage(m, w[3]);
    else if (op == OP_Load) mark = wf_opaque(m, w[1]) && (m->id_flags[w[3]] & IDF_NONUNIFORM);
    else if (op == OP_SampledImage) mark = ((m->id_flags[w[3]] | m->id_flags[w[4]]) & IDF_NONUNIFORM) != 0;
    else if (op == OP_Image || op == OP_CopyObject) mark = wf_opaque(m, w[1]) && (m->id_flags[w[3]] & IDF_NONUNIFORM);
    if (mark) mod_add_decor(m, w[2], DEC_NonUniform);
}

static bool wf_mark_callee(struct spv_mod *m, UINT32 id, UINT32 params, UINT32 depth);

/* Marks what depends on the values in OWN, which each lane has its own of, in blocks without a loop, each after those
 * that lead to it. */
static bool wf_mark_blocks(struct spv_mod *m, struct opt_fn *fn, const UINT32 *blocks, UINT32 count, UINT8 *own, UINT32 depth)
{
    UINT32 i, k, wc, inner;
    bool own_ways = false; /* the lanes went different ways, which phis tell apart */
    INT32 ii;

    for (i = 0; i < count; ++i)
    {
        for (ii = fn->bbs[blocks[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
            UINT32 res = inst_res_id(w);

            wc = fn->insts[ii].wc;
            for (k = 1, inner = 0; k < wc; ++k)
            {
                if (!is_id_operand(w, wc, k, false) || !own[w[k]]) continue;
                if (res) own[res] = 1;
                else if (is_terminator_op(fn->insts[ii].op)) own_ways = true;
                if (fn->insts[ii].op == OP_FunctionCall && k >= 4u && k < 36u) inner |= 1u << (k - 4u);
            }
            if (inner && !wf_mark_callee(m, w[3], inner, depth + 1u)) return false;
            if (!res) continue;
            if (own_ways && fn->insts[ii].op == OP_Phi) own[res] = 1;
            if (own[res]) m->id_flags[res] &= ~IDF_WAVE_UNIFORM;
            w = m->wp.data + fn->insts[ii].w_off;
            wf_mark(m, w, wc, wc >= 5u && is_id_operand(w, wc, 4u, false) && own[w[4]]);
        }
    }
    return true;
}

/* A function gets a value of each lane's own in the parameters of PARAMS. */
static bool wf_mark_callee(struct spv_mod *m, UINT32 id, UINT32 params, UINT32 depth)
{
    struct opt_fn *fn = wf_function(m, id);
    UINT32 i, pos;
    UINT8 *own;
    bool ret;

    if (!fn || depth > 4u) return true;
    if (!(own = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_cap))) return false;
    for (i = 0, pos = 0; i < fn->param_cnt && pos + 2u < fn->param_wc; ++i, pos += fn->param_words[pos] >> 16)
        if (i < 32u && (params >> i & 1u))
        {
            own[fn->param_words[pos + 2u]] = 1;
            m->id_flags[fn->param_words[pos + 2u]] &= ~IDF_WAVE_UNIFORM;
        }
    ret = wf_mark_blocks(m, fn, fn->rpo, fn->rpo_cnt, own, depth);
    HeapFree(GetProcessHeap(), 0, own);
    return ret;
}

/* Is this lane left when the loop starts? 0 without memory */
static UINT32 wf_left_first(struct waterfalls *s, const struct wf_half *half, UINT32 id, INT32 before)
{
    UINT32 w[8], wc, k, x;

    if (half->left_first) return half->left_first;
    if (id == half->mask) return half->mask_first;
    if (!wf_inside(s, id)) return id;
    wc = s->fn->insts[s->m->id_fdef_inst[id]].wc; /* the few steps of the test of a bit */
    memcpy(w, s->m->wp.data + s->fn->insts[s->m->id_fdef_inst[id]].w_off, wc * sizeof(*w));
    for (k = 3; k < wc; ++k)
    {
        if (!(x = wf_left_first(s, half, w[k], before))) return 0;
        w[k] = x;
    }
    return wf_insert(s->m, s->fn, before, w, wc);
}

/* ID as it is with a lane's own value, 0 without memory */
static UINT32 wf_copy(struct waterfalls *s, struct wf_loop *l, UINT32 h, UINT32 id, INT32 before)
{
    struct spv_mod *m = s->m;
    const struct opt_inst *in;
    UINT32 w[64], wc, k, x, changed = 0, i;

    if (!wf_inside(s, id)) return id;
    if (s->copy[h][id]) return s->copy[h][id];
    for (i = 0; i < l->leader_cnt; ++i)
    {
        if (l->leaders[i].id != id) continue;
        w[0] = (6u << 16) | OP_Select;
        w[1] = m->id_type[id];
        if (!(w[3] = wf_left_first(s, &l->half[h], l->half[h].left, before))) return 0;
        w[4] = l->leaders[i].own[h];
        w[5] = id;
        return s->copy[h][id] = wf_insert(m, s->fn, before, w, 6u);
    }
    in = &s->fn->insts[m->id_fdef_inst[id]];
    wc = in->wc;
    memcpy(w, m->wp.data + in->w_off, wc * sizeof(*w));
    for (k = 1; k < wc; ++k)
    {
        if (!is_id_operand(w, wc, k, false)) continue;
        if (!(x = wf_copy(s, l, h, w[k], before))) return 0;
        if (x != w[k] && k < 36u) changed |= 1u << (k >= 4u ? k - 4u : 31u);
        w[k] = x;
    }
    if (!changed) return s->copy[h][id] = id;
    i = m->id_flags[id];
    if (!(x = wf_insert(m, s->fn, before, w, wc))) return 0;
    if (i & IDF_NOCONTRACT) mod_add_decor(m, x, DEC_NoContraction);
    if (i & IDF_NONUNIFORM) mod_add_decor(m, x, DEC_NonUniform);
    w[2] = x;
    wf_mark(m, w, wc, changed & 1u);
    if ((w[0] & 0xffffu) == OP_FunctionCall && !wf_mark_callee(m, w[3], changed, 0)) return 0;
    return s->copy[h][id] = x;
}

/* The blocks of the loop at block HEAD, if there is one way out that every pass comes by, and no loop in it */
static bool wf_path(struct waterfalls *s, struct wf_loop *l, UINT32 head, UINT32 *goes_on, bool *val)
{
    struct opt_fn *fn = s->fn;
    UINT32 b, i, k, j, back = UINT32_MAX;
    const UINT32 *w;

    if (fn->bbs[head].merge_bb >= fn->bb_cnt || fn->bbs[head].pred_cnt != 2u) return false;
    for (k = 0; k < 2u; ++k)
    {
        b = fn->preds[fn->bbs[head].pred_off + k];
        if (fn->bbs[b].rpo_idx != UINT32_MAX && bb_dominates(fn, head, b)) back = b;
    }
    if (back == UINT32_MAX || back == head) return false;
    l->path[0] = head;
    l->path[1] = back;
    l->path_cnt = 2;
    for (i = 1; i < l->path_cnt; ++i)
    {
        if (fn->bbs[l->path[i]].is_loop_hdr) return false;
        for (k = 0; k < fn->bbs[l->path[i]].pred_cnt; ++k)
        {
            b = fn->preds[fn->bbs[l->path[i]].pred_off + k];
            for (j = 0; j < l->path_cnt && l->path[j] != b; ++j) {}
            if (j < l->path_cnt) continue;
            if (l->path_cnt == WF_MAX_BLOCKS || fn->bbs[b].rpo_idx == UINT32_MAX) return false;
            l->path[l->path_cnt++] = b;
        }
    }
    for (i = 1; i < l->path_cnt; ++i)
        for (j = i; j > 1u && fn->bbs[l->path[j]].rpo_idx < fn->bbs[l->path[j - 1u]].rpo_idx; --j)
        {
            b = l->path[j];
            l->path[j] = l->path[j - 1u];
            l->path[j - 1u] = b;
        }

    l->merge = fn->bbs[fn->bbs[head].merge_bb].label_id;
    l->back = back;
    l->back_label = fn->bbs[back].label_id;
    l->exit = UINT32_MAX;
    l->straight = true;
    for (i = 0; i < l->path_cnt; ++i)
    {
        const struct opt_bb *bb = &fn->bbs[l->path[i]];

        if (bb->last < 0) return false;
        w = s->m->wp.data + fn->insts[bb->last].w_off;
        for (k = 0; k < bb->succ_cnt; ++k)
        {
            b = fn->succs[bb->succ_off + k];
            for (j = 0; j < l->path_cnt && l->path[j] != b; ++j) {}
            if (j < l->path_cnt) continue;
            if (fn->bbs[b].label_id != l->merge || l->exit != UINT32_MAX || fn->insts[bb->last].op != OP_BranchConditional
                    || bb->succ_cnt != 2u) return false;
            l->exit = l->path[i];
            *goes_on = w[1];
            *val = w[3] == l->merge;
        }
        if (bb->succ_cnt > 1u && l->exit != l->path[i]) l->straight = false;
    }
    return l->exit != UINT32_MAX && bb_dominates(fn, l->exit, back);
}

struct wf_pair
{
    UINT32 word, lane;
    const struct wf_pair *outer;
};

static bool wf_own_bit(const struct waterfalls *s, UINT32 word, UINT32 lane, const struct wf_pair *outer, UINT32 depth);

/* A lane's bit of a word, or a flag of the lane: how it is made of others */
struct wf_bit
{
    enum { WF_ATOM, WF_FALSE, WF_TRUE, WF_SAME, WF_NOT, WF_AND, WF_OR, WF_XOR, WF_SELECT } how;
    UINT32 parts[3], count;
    bool word[3]; /* is the part a word? */
};

#define WF_ATOMS 12u /* what is not made of others, in one comparison */
#define WF_PARTS 64u

struct wf_table
{
    UINT32 bits[(1u << WF_ATOMS) / 32u]; /* the result for each state of the atoms */
};

struct wf_compare
{
    const struct waterfalls *s;
    const struct wf_pair *outer;
    UINT32 depth;
    UINT32 atoms[WF_ATOMS], atom_cnt;
    bool   atom_word[WF_ATOMS];
    UINT32 seen[2][WF_PARTS], seen_cnt[2]; /* id << 1 | word: all parts of the one and the other */
    bool   stop;                           /* at what is a part of both */
    UINT32 filled[2 * WF_PARTS], filled_cnt; /* the same for the tables that are there */
    struct wf_table tables[2 * WF_PARTS];
};

static struct wf_bit wf_look_at(const struct waterfalls *s, UINT32 id, bool word)
{
    struct wf_bit bit = {WF_ATOM};
    const UINT32 *w;
    UINT32 val, x;
    UINT16 op;
    bool yes;

    if (word ? is_const32(s->m, id, &val) : is_const_bool(s->m, id, &yes))
    {
        if (!word) bit.how = yes ? WF_TRUE : WF_FALSE;
        else if (!val) bit.how = WF_FALSE;
        else if (val == UINT32_MAX) bit.how = WF_TRUE;
        return bit;
    }
    if (word && id < s->cap && s->flag_of[id])
    {
        bit.how = WF_SAME;
        bit.count = 1;
        bit.parts[0] = s->flag_of[id];
        return bit;
    }
    if (!(w = get_fn_def(s->m, s->fn, id, &op, NULL))) return bit;
    bit.count = 1;
    bit.parts[0] = w[3];
    bit.word[0] = word;
    if (op == OP_CopyObject) bit.how = WF_SAME;
    else if (op == (word ? OP_Not : OP_LogicalNot)) bit.how = WF_NOT;
    else if (op == OP_Select)
    {
        bit.how = WF_SELECT;
        bit.count = 3;
        bit.word[0] = false;
        bit.parts[1] = w[4];
        bit.parts[2] = w[5];
        bit.word[1] = bit.word[2] = word;
    }
    else if (word && (x = wf_ballot(s, id)))
    {
        bit.how = WF_SAME;
        bit.parts[0] = x;
        bit.word[0] = false;
    }
    else if (!word && (x = own_bit_test(s->m, s->fn, &s->fn->insts[s->m->id_fdef_inst[id]]))
            && s->fn->insts[s->m->id_fdef_inst[id]].op == OP_INotEqual)
    {
        bit.how = WF_SAME;
        bit.parts[0] = x;
        bit.word[0] = true;
    }
    else
    {
        if (op == (word ? OP_BitwiseAnd : OP_LogicalAnd)) bit.how = WF_AND;
        else if (op == (word ? OP_BitwiseOr : OP_LogicalOr)) bit.how = WF_OR;
        else if (op == (word ? OP_BitwiseXor : OP_LogicalNotEqual)) bit.how = WF_XOR;
        else return bit;
        bit.count = 2;
        bit.parts[1] = w[4];
        bit.word[1] = word;
    }
    return bit;
}

/* All parts, as far as there is room */
static void wf_find_parts(struct wf_compare *c, UINT32 side, UINT32 id, bool word)
{
    UINT32 next, k, j;

    c->seen[side][0] = id << 1 | word;
    c->seen_cnt[side] = 1;
    for (next = 0; next < c->seen_cnt[side]; ++next)
    {
        struct wf_bit bit = wf_look_at(c->s, c->seen[side][next] >> 1, c->seen[side][next] & 1u);

        for (k = 0; bit.how != WF_ATOM && k < bit.count; ++k)
        {
            UINT32 part = bit.parts[k] << 1 | bit.word[k];
            for (j = 0; j < c->seen_cnt[side] && c->seen[side][j] != part; ++j) {}
            if (j == c->seen_cnt[side] && j < WF_PARTS) c->seen[side][c->seen_cnt[side]++] = part;
        }
    }
}

static bool wf_is_phi(const struct waterfalls *s, UINT32 id)
{
    UINT16 op;

    return get_fn_def(s->m, s->fn, id, &op, NULL) && op == OP_Phi;
}

/* What ID is in each state of the atoms. NULL if there are too many. */
static const struct wf_table *wf_fill(struct wf_compare *c, UINT32 id, bool word, UINT32 depth)
{
    struct wf_bit bit = {WF_ATOM};
    const struct wf_table *x[3];
    struct wf_table *t;
    UINT32 k, j, part = id << 1 | word;
    bool both = false;

    for (k = 0; k < c->filled_cnt; ++k) if (c->filled[k] == part) return &c->tables[k];
    if (depth > 32u || !*c->s->budget) return NULL;
    --*c->s->budget;
    if (c->stop)
    {
        for (k = 0; k < c->seen_cnt[0] && c->seen[0][k] != part; ++k) {}
        for (j = 0; j < c->seen_cnt[1] && c->seen[1][j] != part; ++j) {}
        both = k < c->seen_cnt[0] && j < c->seen_cnt[1];
    }
    if (!both) bit = wf_look_at(c->s, id, word);
    for (k = 0; bit.how != WF_ATOM && k < bit.count; ++k)
        if (!(x[k] = wf_fill(c, bit.parts[k], bit.word[k], depth + 1u))) return NULL;
    if (c->filled_cnt == ARRAY_SIZE(c->tables)) return NULL;
    t = &c->tables[c->filled_cnt];
    if (bit.how == WF_ATOM)
    {
        for (k = 0; k < c->atom_cnt; ++k)
        {
            if (c->atom_word[k] == word)
            {
                if (c->atoms[k] == id) break;
            }
            else if (wf_is_phi(c->s, id) && wf_is_phi(c->s, c->atoms[k])
                    && wf_own_bit(c->s, word ? id : c->atoms[k], word ? c->atoms[k] : id, c->outer, c->depth + 1u)) break;
        }
        if (k == WF_ATOMS) return NULL;
        if (k == c->atom_cnt)
        {
            c->atoms[c->atom_cnt] = id;
            c->atom_word[c->atom_cnt++] = word;
        }
        memset(t, 0, sizeof(*t));
        for (j = 0; j < 1u << WF_ATOMS; ++j) if (j >> k & 1u) t->bits[j / 32u] |= 1u << (j % 32u);
    }
    else for (j = 0; j < ARRAY_SIZE(t->bits); ++j)
    {
        switch (bit.how)
        {
        case WF_TRUE:   t->bits[j] = UINT32_MAX; break;
        case WF_SAME:   t->bits[j] = x[0]->bits[j]; break;
        case WF_NOT:    t->bits[j] = ~x[0]->bits[j]; break;
        case WF_AND:    t->bits[j] = x[0]->bits[j] & x[1]->bits[j]; break;
        case WF_OR:     t->bits[j] = x[0]->bits[j] | x[1]->bits[j]; break;
        case WF_XOR:    t->bits[j] = x[0]->bits[j] ^ x[1]->bits[j]; break;
        case WF_SELECT: t->bits[j] = (x[0]->bits[j] & x[1]->bits[j]) | (~x[0]->bits[j] & x[2]->bits[j]); break;
        default:        t->bits[j] = 0; break;
        }
    }
    c->filled[c->filled_cnt++] = part;
    return t;
}

/* Is LANE, in each lane that takes part, the bit of WORD for that lane? */
static bool wf_own_bit(const struct waterfalls *s, UINT32 word, UINT32 lane, const struct wf_pair *outer, UINT32 depth)
{
    struct wf_pair here = {word, lane, outer};
    struct wf_compare *c;
    const struct wf_pair *p;
    const struct wf_table *x, *y;
    const UINT32 *a, *b;
    UINT32 awc, bwc, k, j, mark;
    UINT16 aop, bop;
    bool ret = false;

    for (p = outer; p; p = p->outer) if (p->word == word && p->lane == lane) return true; /* around a loop */
    if (word < s->cap && s->flag_of[word] == lane) return true;
    if (depth > 24u || !*s->budget || (word < s->cap && s->no_flag[word] == lane)) return false;
    --*s->budget;
    if (!outer) s->proved->count = 0; /* nothing is assumed: what was found stays */
    mark = s->proved->count;
    a = get_fn_def(s->m, s->fn, word, &aop, &awc);
    b = get_fn_def(s->m, s->fn, lane, &bop, &bwc);
    if (a && b && aop == OP_Phi && bop == OP_Phi)
    {
        ret = awc == bwc && s->fn->insts[s->m->id_fdef_inst[lane]].bb == s->fn->insts[s->m->id_fdef_inst[word]].bb;
        for (k = 3; ret && k < awc; k += 2u)
        {
            for (j = 3; j < bwc && b[j + 1u] != a[k + 1u]; j += 2u) {}
            ret = j < bwc && wf_own_bit(s, a[k], b[j], &here, depth + 1u);
        }
    }
    else if ((c = HeapAlloc(GetProcessHeap(), 0, sizeof(*c))))
    {
        /* What is a part of both may be too much to look into, or the reason why they are the same. */
        c->s = s;
        c->outer = outer;
        c->depth = depth;
        wf_find_parts(c, 0, word, true);
        wf_find_parts(c, 1, lane, false);
        for (k = 0; k < 2u && !ret; ++k)
        {
            c->stop = !k;
            c->atom_cnt = c->filled_cnt = 0;
            ret = (x = wf_fill(c, word, true, 0)) && (y = wf_fill(c, lane, false, 0)) && !memcmp(x, y, sizeof(*x));
        }
        HeapFree(GetProcessHeap(), 0, c);
    }
    if (!ret)
    {
        /* What was found since assumed that this is true. */
        while (s->proved->count > mark) s->flag_of[s->proved->words[--s->proved->count]] = 0;
        if (word < s->cap) s->no_flag[word] = lane; /* perhaps for lack of steps, but then it would be so again */
    }
    else if (word < s->cap && !s->flag_of[word] && s->proved->count < ARRAY_SIZE(s->proved->words)
            && (!b || own_bit_test(s->m, s->fn, &s->fn->insts[s->m->id_fdef_inst[lane]]) != word))
    {
        s->flag_of[word] = lane;
        s->proved->words[s->proved->count++] = word;
    }
    return ret;
}

/* The lane is left: with a flag of its own that goes on like the mask, or a test of the mask */
static bool wf_match_left(const struct waterfalls *s, const struct wf_loop *l, struct wf_half *half, UINT32 id)
{
    const UINT32 *phi, *n;
    UINT32 k, other = 0;

    if (!wf_inside(s, id)) return false;
    half->left = id;
    half->left_first = half->left_next = 0;
    if (own_bit_test(s->m, s->fn, &s->fn->insts[s->m->id_fdef_inst[id]]) == half->mask) return true;
    if (!(phi = wf_def(s, id, OP_Phi)) || s->fn->insts[s->m->id_fdef_inst[id]].bb != l->path[0]) return false;
    k = phi[4] == l->back_label ? 3u : 5u;
    if ((n = wf_def(s, phi[k], OP_LogicalAnd)) && (n[3] == id || n[4] == id))
        other = (n = wf_def(s, n[3] == id ? n[4] : n[3], OP_LogicalNot)) ? n[3] : 0;
    else if ((n = wf_def(s, phi[k], OP_LogicalNotEqual)) && (n[3] == id || n[4] == id))
        other = n[3] == id ? n[4] : n[3];
    half->left_next = phi[k];
    half->left_first = phi[8u - k];
    return other == half->served && wf_own_bit(s, half->mask_first, half->left_first, NULL, 0);
}

/* Is one of the flags that ID is the and of that the lane is left? */
static bool wf_find_left(const struct waterfalls *s, const struct wf_loop *l, struct wf_half *half, UINT32 id, UINT32 depth)
{
    const UINT32 *w;

    if (depth > 8u) return false;
    if ((w = wf_def(s, id, OP_LogicalAnd)))
        return wf_find_left(s, l, half, w[3], depth + 1u) || wf_find_left(s, l, half, w[4], depth + 1u);
    return wf_match_left(s, l, half, id);
}

static bool wf_match(struct waterfalls *s, struct wf_loop *l, UINT32 goes_on, bool val)
{
    struct spv_mod *m = s->m;
    struct opt_fn *fn = s->fn;
    UINT32 i, h, k;
    bool covered = false;
    const UINT32 *w, *n;
    INT32 ii;

    for (i = 0; i < l->path_cnt; ++i)
    {
        for (ii = fn->bbs[l->path[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            UINT16 op = fn->insts[ii].op;
            if (op == OP_Phi && !i && fn->insts[ii].wc != 7u) return false;
            if (op == OP_GroupNonUniformBallot || op == OP_GroupNonUniformShuffle)
            {
                /* All lanes have to come by. */
                if (!bb_dominates(fn, l->path[i], l->back)) return false;
            }
            else if (op != OP_LoopMerge && op != OP_SelectionMerge && !is_terminator_op(op)
                    && !wf_reads(s, &fn->insts[ii], 0)) return false;
        }
    }
    for (ii = fn->bbs[l->path[0]].first; ii >= 0 && fn->insts[ii].op == OP_Phi; ii = fn->insts[ii].next)
    {
        struct wf_half half = {0};
        UINT32 other = 0;

        w = m->wp.data + fn->insts[ii].w_off;
        if (w[1] != m->t_u32) continue;
        k = w[4] == l->back_label ? 3u : 5u;
        half.mask = w[2];
        half.mask_next = w[k];
        half.mask_first = w[8u - k];
        if ((n = wf_def(s, w[k], OP_BitwiseAnd)) && (n[3] == w[2] || n[4] == w[2]))
            other = (n = wf_def(s, n[3] == w[2] ? n[4] : n[3], OP_Not)) ? n[3] : 0;
        else if ((n = wf_def(s, w[k], OP_BitwiseXor)) && (n[3] == w[2] || n[4] == w[2]))
            other = n[3] == w[2] ? n[4] : n[3];
        /* It makes no difference whether only lanes that are left are taken off. */
        while ((n = wf_def(s, other, OP_BitwiseAnd)) && (n[3] == w[2] || n[4] == w[2])) other = n[3] == w[2] ? n[4] : n[3];
        if (!other || !(half.served = wf_ballot(s, other)) || !wf_def(s, half.served, OP_LogicalAnd)
                || !wf_find_left(s, l, &half, half.served, 0)) continue;
        if (l->half_cnt == 2u) return false;
        l->half[l->half_cnt++] = half;
    }
    if (!l->half_cnt || (l->half_cnt == 2u && !l->straight)) return false;
    for (h = 0; h < l->half_cnt; ++h) if (!wf_same(s, l, h, l->half[h].served, 0) || !l->half[h].compared) return false;
    if (!wf_goes_on(s, l, goes_on, val, 0, &covered) || !covered) return false;
    /* Which way it goes within a pass has to be a matter of what the lane itself has, too. */
    for (i = 0; i < l->path_cnt; ++i)
    {
        ii = fn->bbs[l->path[i]].last;
        if (l->path[i] == l->exit || fn->bbs[l->path[i]].succ_cnt < 2u) continue;
        if (!wf_can_copy(s, l, 0, m->wp.data[fn->insts[ii].w_off + 1u], 0)) return false;
    }
    return true;
}

/* The same bits in the type they had before, within the loop */
static UINT32 wf_bits(const struct waterfalls *s, UINT32 id)
{
    const UINT32 *w;

    while ((w = wf_def(s, id, OP_Bitcast)) || (w = wf_def(s, id, OP_CopyObject))) id = w[3];
    return id;
}

/* The half that a value is kept for, if that is what the phi of the loop is for, and the select that does it.
 * -1 otherwise */
static int wf_kept(const struct waterfalls *s, const struct wf_loop *l, UINT32 id, INT32 *select)
{
    const UINT32 *w, *phi;
    UINT32 h, old;

    id = wf_bits(s, id);
    if (!(w = wf_def(s, id, OP_Select))) return -1;
    old = wf_bits(s, w[5]);
    if (!(phi = wf_def(s, old, OP_Phi)) || s->fn->insts[s->m->id_fdef_inst[old]].bb != l->path[0]
            || wf_bits(s, phi[4] == l->back_label ? phi[3] : phi[5]) != id) return -1;
    *select = s->m->id_fdef_inst[id];
    for (h = 0; h < l->half_cnt; ++h) if (w[3] == l->half[h].served) return h;
    return -1;
}

static bool wf_used_after(const struct waterfalls *s, UINT32 id)
{
    UINT32 k;

    for (k = s->use_at[id]; k < s->use_at[id + 1u]; ++k)
        if (s->loop_of[s->fn->insts[s->uses[k]].bb] != s->number) return true;
    return false;
}

static bool wf_can_leave(struct waterfalls *s, struct wf_loop *l)
{
    UINT32 i, h, id;
    INT32 ii, select;
    int kept;

    for (i = 0; i < l->path_cnt; ++i)
    {
        for (ii = s->fn->bbs[l->path[i]].first; ii >= 0; ii = s->fn->insts[ii].next)
        {
            if (!(id = inst_res_id(s->m->wp.data + s->fn->insts[ii].w_off)) || id >= s->cap || !wf_used_after(s, id)) continue;
            for (h = 0; h < l->half_cnt; ++h) if (id == l->half[h].left_next || id == l->half[h].mask_next) break;
            if (h < l->half_cnt || id == l->limit_next) continue;
            if ((kept = wf_kept(s, l, id, &select)) < 0) return false;
            if (!wf_can_copy(s, l, kept, s->m->wp.data[s->fn->insts[select].w_off + 4u], 0)) return false;
        }
    }
    return true;
}

/* With a single value for each lane nothing needs to be copied: put it in the place of what the first lane has. */
static bool wf_replace_leaders(struct waterfalls *s, struct wf_loop *l)
{
    struct spv_mod *m = s->m;
    struct opt_fn *fn = s->fn;
    UINT32 n, i, k, x[WF_MAX_LEADERS], w[6];
    UINT8 *own;
    INT32 ii;
    bool ret;

    for (n = 0; n < l->leader_cnt; ++n)
    {
        INT32 def = m->id_fdef_inst[l->leaders[n].id], next = fn->insts[def].next;

        x[n] = 0;
        if (!(l->half[0].compared >> n & 1u)) continue;
        w[0] = (6u << 16) | OP_Select;
        w[1] = m->id_type[l->leaders[n].id];
        if (!(w[3] = wf_left_first(s, &l->half[0], l->half[0].left, next))) return false;
        w[4] = l->leaders[n].own[0];
        w[5] = l->leaders[n].id;
        if (!(x[n] = wf_insert(m, fn, next, w, 6u))) return false;
    }
    if (!(own = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_cap))) return false;
    for (n = 0; n < l->leader_cnt; ++n) if (x[n]) own[x[n]] = 1;
    for (i = 0; i < l->path_cnt; ++i)
    {
        for (ii = fn->bbs[l->path[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            UINT32 *inst = m->wp.data + fn->insts[ii].w_off;

            for (n = 0; n < l->leader_cnt; ++n)
            {
                if (!x[n] || inst_res_id(inst) == x[n]) continue;
                for (k = 1; k < fn->insts[ii].wc; ++k)
                    if (inst[k] == l->leaders[n].id && is_id_operand(inst, fn->insts[ii].wc, k, false)) inst[k] = x[n];
            }
        }
    }
    ret = wf_mark_blocks(m, fn, l->path, l->path_cnt, own, 0);
    HeapFree(GetProcessHeap(), 0, own);
    return ret;
}

static bool wf_rewrite_loop(struct waterfalls *s, struct wf_loop *l)
{
    struct spv_mod *m = s->m;
    struct opt_fn *fn = s->fn;
    UINT32 i, h, x, yes = mod_get_const_bool(m, true), no = mod_get_const_bool(m, false), w[4];
    UINT32 zero = mod_get_const32(m, m->t_u32, 0);
    INT32 ii, prev, select;
    int kept;

    if (!yes || !no || !zero) return false;
    if (l->half_cnt == 1u)
    {
        if (!wf_replace_leaders(s, l)) return false;
    }
    else for (i = 0; i < l->path_cnt; ++i)
    {
        for (ii = fn->bbs[l->path[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            UINT32 id = inst_res_id(m->wp.data + fn->insts[ii].w_off);

            if (!id || id >= s->cap || !wf_used_after(s, id) || (kept = wf_kept(s, l, id, &select)) < 0) continue;
            if (!(x = wf_copy(s, l, kept, m->wp.data[fn->insts[select].w_off + 4u], select))) return false;
            m->wp.data[fn->insts[select].w_off + 4u] = x;
        }
    }
    for (h = 0; h < l->half_cnt; ++h)
    {
        /* All that are left are served, and then none is left. */
        UINT32 *served = m->wp.data + fn->insts[m->id_fdef_inst[l->half[h].served]].w_off;
        served[3] = l->half[h].left;
        served[4] = yes;
        w[0] = (4u << 16) | OP_CopyObject;
        w[1] = m->t_u32;
        w[2] = l->half[h].mask_next;
        w[3] = zero;
        if (!wf_rewrite(m, fn, m->id_fdef_inst[w[2]], w, 4u)) return false;
        if (!l->half[h].left_next) continue;
        w[1] = m->t_bool;
        w[2] = l->half[h].left_next;
        w[3] = no;
        if (!wf_rewrite(m, fn, m->id_fdef_inst[w[2]], w, 4u)) return false;
    }
    for (ii = fn->bbs[l->path[0]].first; ii >= 0 && fn->insts[ii].op == OP_Phi; ii = fn->insts[ii].next)
    {
        const UINT32 *phi = m->wp.data + fn->insts[ii].w_off;

        w[0] = (4u << 16) | OP_CopyObject;
        w[1] = phi[1];
        w[2] = phi[2];
        w[3] = phi[4] == l->back_label ? phi[5] : phi[3];
        if (!wf_rewrite(m, fn, ii, w, 4u)) return false;
    }
    for (i = 0; i < 2u; ++i)
    {
        /* The merge instructions of the head and of the way out */
        ii = fn->bbs[i ? l->exit : l->path[0]].last;
        prev = fn->insts[ii].prev;
        if (prev < 0 || (fn->insts[prev].op != OP_LoopMerge && fn->insts[prev].op != OP_SelectionMerge)) continue;
        fn->insts[prev].dead = 1;
        bb_unlink_inst(fn, prev);
    }
    w[0] = (2u << 16) | OP_Branch;
    w[1] = l->merge;
    return wf_rewrite(m, fn, fn->bbs[l->exit].last, w, 2u);
}

/* Removes what only the loops needed. A call that reads counts as an effect elsewhere. */
static bool wf_clean(struct waterfalls *s)
{
    struct spv_mod *m = s->m;
    struct opt_fn *fn = s->fn;
    UINT32 *used = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_cap * sizeof(*used));
    UINT32 i, k, id;
    INT32 ii, prev;

    if (!used) return false;
    for (i = 0; i < fn->rpo_cnt; ++i)
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
            for (k = 1; k < fn->insts[ii].wc; ++k) if (is_id_operand(w, fn->insts[ii].wc, k, false)) ++used[w[k]];
        }
    for (i = fn->rpo_cnt; i--;)
    {
        if (!s->loop_of[fn->rpo[i]]) continue;
        for (ii = fn->bbs[fn->rpo[i]].last; ii >= 0; ii = prev)
        {
            const UINT32 *w = m->wp.data + fn->insts[ii].w_off;

            prev = fn->insts[ii].prev;
            if (!(id = inst_res_id(w)) || used[id]) continue;
            if (fn->insts[ii].op != OP_GroupNonUniformBallot && fn->insts[ii].op != OP_GroupNonUniformShuffle
                    && !wf_reads(s, &fn->insts[ii], 0)) continue;
            for (k = 1; k < fn->insts[ii].wc; ++k) if (is_id_operand(w, fn->insts[ii].wc, k, false)) --used[w[k]];
            fn->insts[ii].dead = 1;
            bb_unlink_inst(fn, ii);
        }
    }
    HeapFree(GetProcessHeap(), 0, used);
    return true;
}

/* Is every kind of descriptor allowed to differ between lanes? */
static bool wf_supported(const struct spv_mod *m)
{
    static const UINT32 caps[] = {5301, 5306, 5307, 5308, 5309, 5311, 5312}; /* ShaderNonUniform, *ArrayNonUniformIndexing */
    UINT32 i, k, have = 0;

    for (i = 0; i < m->ginst_cnt; ++i)
    {
        if (m->ginsts[i].dead || m->ginsts[i].op != OP_Capability) continue;
        for (k = 0; k < ARRAY_SIZE(caps); ++k) if (m->wp.data[m->ginsts[i].w_off + 1u] == caps[k]) have |= 1u << k;
    }
    return have == (1u << ARRAY_SIZE(caps)) - 1u;
}

static bool fn_waterfalls(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    struct wf_proved proved;
    struct waterfalls s = {m, fn};
    UINT32 i, k, b, wc, goes_on = 0, total = 0, loops = 0, done = 0, budget;
    const UINT32 *w;
    bool ret = false, val = false;
    INT32 ii;

    for (i = 0; i < fn->rpo_cnt; ++i) loops += fn->bbs[fn->rpo[i]].is_loop_hdr;
    if (!loops || !wf_supported(m)) return true;

    s.budget = &budget;
    s.proved = &proved;
    s.cap = m->id_cap;
    s.use_at = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (s.cap + 2u) * sizeof(*s.use_at));
    s.loop_of = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, fn->bb_cnt * sizeof(*s.loop_of));
    s.callee = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->fn_cnt);
    for (k = 0; k < 2u; ++k)
    {
        s.copy[k] = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, s.cap * sizeof(*s.copy[k]));
        s.checked[k] = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, s.cap * sizeof(*s.checked[k]));
    }
    s.flag_of = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, s.cap * sizeof(*s.flag_of));
    s.no_flag = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, s.cap * sizeof(*s.no_flag));
    if (!s.use_at || !s.loop_of || !s.callee || !s.copy[0] || !s.copy[1] || !s.checked[0] || !s.checked[1]
            || !s.flag_of || !s.no_flag) goto done;

    /* Count the users of each id in the place after its own, then put them where they start. */
    for (i = 0; i < fn->rpo_cnt; ++i)
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            w = m->wp.data + fn->insts[ii].w_off;
            wc = fn->insts[ii].wc;
            for (k = 1; k < wc; ++k) if (is_id_operand(w, wc, k, false) && w[k] < s.cap) { ++s.use_at[w[k] + 2u]; ++total; }
        }
    for (i = 2; i < s.cap + 2u; ++i) s.use_at[i] += s.use_at[i - 1u];
    if (!(s.uses = HeapAlloc(GetProcessHeap(), 0, (total + 1u) * sizeof(*s.uses)))) goto done;
    for (i = 0; i < fn->rpo_cnt; ++i)
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            w = m->wp.data + fn->insts[ii].w_off;
            wc = fn->insts[ii].wc;
            for (k = 1; k < wc; ++k) if (is_id_operand(w, wc, k, false) && w[k] < s.cap) s.uses[s.use_at[w[k] + 1u]++] = ii;
        }

    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        struct wf_loop l = {{0}};

        b = fn->rpo[i];
        if (!fn->bbs[b].is_loop_hdr || !wf_path(&s, &l, b, &goes_on, &val)) continue;
        ++s.number;
        budget = 4096;
        for (k = 0; k < l.path_cnt; ++k) s.loop_of[l.path[k]] = s.number;
        if (wf_match(&s, &l, goes_on, val) && wf_can_leave(&s, &l))
        {
            if (!wf_rewrite_loop(&s, &l)) goto done;
            ++done;
        }
        else for (k = 0; k < l.path_cnt; ++k) s.loop_of[l.path[k]] = 0;
    }
    if (done)
    {
        if (!fn_build_cfg_dom(m, fn) || !wf_clean(&s)) goto done;
        *changed_out = m->strip_again = true;
    }
    ret = true;

done:
    for (k = 0; k < 2u; ++k)
    {
        HeapFree(GetProcessHeap(), 0, s.copy[k]);
        HeapFree(GetProcessHeap(), 0, s.checked[k]);
    }
    HeapFree(GetProcessHeap(), 0, s.flag_of);
    HeapFree(GetProcessHeap(), 0, s.no_flag);
    HeapFree(GetProcessHeap(), 0, s.callee);
    HeapFree(GetProcessHeap(), 0, s.loop_of);
    HeapFree(GetProcessHeap(), 0, s.uses);
    HeapFree(GetProcessHeap(), 0, s.use_at);
    return ret;
}

/* ============================================================================
 * Pass 5b: Demand Contexts
 *
 * Guest code computes for every lane and keeps the result where EXEC is set, which arrives here as
 * select(exec, new, old) after nearly every operation. Most of these need no select: whatever reads the value does so
 * under the same EXEC bit, in a branch only taken with it, or through another select on it.
 *
 * For every value this finds the context in which anything looks at it: which conditions of the function are then known
 * to be true or false. The conditions ("atoms") are the operands of selects and branches and the booleans they are made
 * of. A context is closed under and/or/not and the group votes, and contexts are interned, so that the common
 * operations on them are a table lookup.
 *
 * An atom in a context means the value it had when it was last computed before the point of observation. That is the
 * instance a value was computed from if the atom dominates the value and the value dominates the observer. Going from a
 * phi to an operand crosses an edge: atoms that don't strictly dominate the phi's block belong to an earlier pass of a
 * loop there and are dropped, phis of the block become their operand.
 *
 * Values start as never observed and only ever lose knowledge, up to the fixpoint. What derivatives and operations
 * across lanes read counts as always observed. Coordinates and offsets of reads count as observed where the result is.
 * ============================================================================ */

#define XS_DEMAND_NEVER    UINT32_MAX
#define XS_DEMAND_NO_ATOM  UINT32_MAX
#define XS_DEMAND_TRUE     (UINT32_MAX - 1u)
#define XS_DEMAND_FALSE    (UINT32_MAX - 2u)
#define XS_DEMAND_ATOMS    4096u
#define XS_DEMAND_POOL     (12u << 20) /* words */
#define XS_DEMAND_SWEEPS   64u

enum demand_atom_kind
{
    DEMAND_LEAF,
    DEMAND_NOT,
    DEMAND_AND,
    DEMAND_OR,
    DEMAND_ANY,  /* some lane of the group has it, so it holds if this one does */
    DEMAND_ALL,
    DEMAND_NONE, /* no lane of the group has it */
    DEMAND_PHI,
};

enum demand_op
{
    DEMAND_OP_ADD,     /* a context and a literal */
    DEMAND_OP_MEET,    /* what two contexts agree on */
    DEMAND_OP_BOTH,    /* all that two contexts know */
    DEMAND_OP_PROJECT, /* a context at a phi, as seen from the end of a predecessor */
};

struct demand_atom
{
    UINT32 id, bb;
    enum demand_atom_kind kind;
    UINT32 a, b;
    UINT32 user_first; /* link of the first use as an operand, 0 if none */
    UINT32 tests;      /* selects and branches it decides */
};

struct demand
{
    struct spv_mod *m;
    struct opt_fn *fn;
    UINT32 cap;
    UINT32 *atom_of, *lbl_bb, *need, *rep, *facts;
    struct demand_atom *atoms;
    UINT32 atom_cnt, words;
    UINT32 *links, link_cnt; /* pairs: atom, next */
    UINT32 *tmp, *stack, sp;
    UINT32 *pool, ctx_cnt, ctx_cap;
    UINT32 *table, table_mask;
    struct demand_memo
    {
        UINT64 key;
        UINT32 result, used;
    } *memo;
    UINT32 memo_cnt, memo_mask;
    bool failed;
};

static UINT32 demand_atom(const struct demand *d, UINT32 id)
{
    if (id == d->m->c_true) return XS_DEMAND_TRUE;
    if (id == d->m->c_false) return XS_DEMAND_FALSE;
    return id < d->cap ? d->atom_of[id] : XS_DEMAND_NO_ATOM;
}

/* What a set of bits knows about an atom: 1, 0 or -1. */
static int demand_known(const struct demand *d, const UINT32 *bits, UINT32 atom)
{
    if (atom == XS_DEMAND_TRUE) return 1;
    if (atom == XS_DEMAND_FALSE) return 0;
    if (atom == XS_DEMAND_NO_ATOM) return -1;
    if (bits[atom / 32u] & (1u << (atom & 31u))) return 1;
    if (bits[d->words + atom / 32u] & (1u << (atom & 31u))) return 0;
    return -1;
}

static int demand_value(const struct demand *d, UINT32 ctx, UINT32 id)
{
    if (ctx == XS_DEMAND_NEVER) return -1;
    return demand_known(d, d->pool + (size_t)ctx * 2u * d->words, demand_atom(d, id));
}

/* Add a literal to the set under construction. False if it contradicts what is there. */
static bool demand_assume(struct demand *d, UINT32 atom, bool value)
{
    int known = demand_known(d, d->tmp, atom);

    if (atom == XS_DEMAND_NO_ATOM) return true;
    if (known >= 0) return known == (int)value;
    d->tmp[(value ? 0u : d->words) + atom / 32u] |= 1u << (atom & 31u);
    d->stack[d->sp++] = atom * 2u + value;
    return true;
}

/* Two operands and their conjunction (or, with the values flipped, disjunction), one of which was just learnt. */
static bool demand_close_pair(struct demand *d, UINT32 atom, UINT32 a, UINT32 b, bool neutral)
{
    int known = demand_known(d, d->tmp, atom), va, vb;

    if (known == (int)neutral)
        return demand_assume(d, a, neutral) && demand_assume(d, b, neutral);
    va = demand_known(d, d->tmp, a);
    vb = demand_known(d, d->tmp, b);
    if (va == (int)!neutral || vb == (int)!neutral) return demand_assume(d, atom, !neutral);
    if (va == (int)neutral && vb == (int)neutral) return demand_assume(d, atom, neutral);
    if (known == (int)!neutral)
    {
        if (va == (int)neutral) return demand_assume(d, b, !neutral);
        if (vb == (int)neutral) return demand_assume(d, a, !neutral);
    }
    return true;
}

static bool demand_close_atom(struct demand *d, UINT32 atom)
{
    const struct demand_atom *x = &d->atoms[atom];
    int known = demand_known(d, d->tmp, atom), va;

    switch (x->kind)
    {
        case DEMAND_AND:
            return demand_close_pair(d, atom, x->a, x->b, true);
        case DEMAND_OR:
            return demand_close_pair(d, atom, x->a, x->b, false);
        case DEMAND_NOT:
            if (known >= 0) return demand_assume(d, x->a, !known);
            va = demand_known(d, d->tmp, x->a);
            return va < 0 || demand_assume(d, atom, !va);
        case DEMAND_ANY:
            if (known == 0) return demand_assume(d, x->a, false);
            return demand_known(d, d->tmp, x->a) != 1 || demand_assume(d, atom, true);
        case DEMAND_ALL:
            if (known == 1) return demand_assume(d, x->a, true);
            return demand_known(d, d->tmp, x->a) != 0 || demand_assume(d, atom, false);
        case DEMAND_NONE:
            if (known == 1) return demand_assume(d, x->a, false);
            return demand_known(d, d->tmp, x->a) != 1 || demand_assume(d, atom, false);
        default:
            return true;
    }
}

/* Draw all conclusions and return the number of the resulting context. */
static UINT32 demand_intern(struct demand *d)
{
    UINT32 n = 2u * d->words, hash = 2166136261u, k, slot;

    while (d->sp)
    {
        UINT32 atom = d->stack[--d->sp] / 2u, link;

        if (!demand_close_atom(d, atom)) goto contradiction;
        for (link = d->atoms[atom].user_first; link; link = d->links[link * 2u + 1u])
            if (!demand_close_atom(d, d->links[link * 2u])) goto contradiction;
    }

    for (k = 0; k < n; ++k) hash = (hash ^ d->tmp[k]) * 16777619u;
    hash ^= hash >> 15;
    for (slot = hash & d->table_mask; d->table[slot]; slot = (slot + 1u) & d->table_mask)
        if (!memcmp(d->pool + (size_t)(d->table[slot] - 1u) * n, d->tmp, n * sizeof(UINT32)))
            return d->table[slot] - 1u;
    if (d->ctx_cnt == d->ctx_cap)
    {
        d->failed = true;
        return 0;
    }
    memcpy(d->pool + (size_t)d->ctx_cnt * n, d->tmp, n * sizeof(UINT32));
    d->table[slot] = ++d->ctx_cnt;
    return d->ctx_cnt - 1u;

contradiction:
    d->sp = 0;
    return XS_DEMAND_NEVER;
}

static struct demand_memo *demand_lookup(struct demand *d, enum demand_op op, UINT32 a, UINT32 b)
{
    UINT64 key = ((UINT64)op << 62) | ((UINT64)a << 31) | b, hash;
    UINT32 slot;

    if (d->memo_cnt * 2u > d->memo_mask)
    {
        UINT32 mask = d->memo_mask * 2u + 1u, k;
        struct demand_memo *grown = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (mask + (size_t)1u) * sizeof(*grown));

        if (!grown)
        {
            d->failed = true;
            memset(d->memo, 0, (d->memo_mask + (size_t)1u) * sizeof(*d->memo));
        }
        else
        {
            for (k = 0; k <= d->memo_mask; ++k)
            {
                if (!d->memo[k].used) continue;
                hash = d->memo[k].key * 0x9e3779b97f4a7c15ull;
                for (slot = (UINT32)(hash >> 32) & mask; grown[slot].used; slot = (slot + 1u) & mask) {}
                grown[slot] = d->memo[k];
            }
            HeapFree(GetProcessHeap(), 0, d->memo);
            d->memo = grown;
            d->memo_mask = mask;
        }
    }
    hash = key * 0x9e3779b97f4a7c15ull;
    for (slot = (UINT32)(hash >> 32) & d->memo_mask; d->memo[slot].used; slot = (slot + 1u) & d->memo_mask)
        if (d->memo[slot].key == key) return &d->memo[slot];
    d->memo[slot].key = key;
    return &d->memo[slot];
}

static UINT32 demand_remember(struct demand *d, struct demand_memo *memo, UINT32 result)
{
    memo->used = 1u;
    memo->result = result;
    ++d->memo_cnt;
    return result;
}

static const UINT32 *demand_bits(const struct demand *d, UINT32 ctx)
{
    return d->pool + (size_t)ctx * 2u * d->words;
}

static UINT32 demand_add(struct demand *d, UINT32 ctx, UINT32 id, bool value)
{
    UINT32 atom = demand_atom(d, id);
    struct demand_memo *memo;
    int known;

    if (ctx == XS_DEMAND_NEVER || atom == XS_DEMAND_NO_ATOM) return ctx;
    known = demand_known(d, demand_bits(d, ctx), atom);
    if (known >= 0) return known == (int)value ? ctx : XS_DEMAND_NEVER;
    memo = demand_lookup(d, DEMAND_OP_ADD, ctx, atom * 2u + value);
    if (memo->used) return memo->result;
    memcpy(d->tmp, demand_bits(d, ctx), 2u * d->words * sizeof(UINT32));
    demand_assume(d, atom, value);
    return demand_remember(d, memo, demand_intern(d));
}

static UINT32 demand_meet(struct demand *d, UINT32 a, UINT32 b)
{
    struct demand_memo *memo;
    UINT32 k;

    if (a == b || b == XS_DEMAND_NEVER) return a;
    if (a == XS_DEMAND_NEVER) return b;
    if (!a || !b) return 0;
    if (a > b) { k = a; a = b; b = k; }
    memo = demand_lookup(d, DEMAND_OP_MEET, a, b);
    if (memo->used) return memo->result;
    for (k = 0; k < 2u * d->words; ++k) d->tmp[k] = demand_bits(d, a)[k] & demand_bits(d, b)[k];
    return demand_remember(d, memo, demand_intern(d));
}

/* Put every literal of the set under construction up for closing. False if it contradicts itself. */
static bool demand_reopen(struct demand *d)
{
    UINT32 w, bits;

    for (w = 0; w < d->words; ++w)
    {
        if (d->tmp[w] & d->tmp[d->words + w])
        {
            d->sp = 0;
            return false;
        }
        for (bits = d->tmp[w] | d->tmp[d->words + w]; bits; bits &= bits - 1u)
        {
            UINT32 atom = w * 32u;
            UINT32 low = bits & (0u - bits);

            while (low >>= 1) ++atom;
            d->stack[d->sp++] = atom * 2u;
        }
    }
    return true;
}

static UINT32 demand_both(struct demand *d, UINT32 a, UINT32 b)
{
    struct demand_memo *memo;
    UINT32 k;

    if (a == b || !b) return a;
    if (a == XS_DEMAND_NEVER || b == XS_DEMAND_NEVER) return XS_DEMAND_NEVER;
    if (!a) return b;
    if (a > b) { k = a; a = b; b = k; }
    memo = demand_lookup(d, DEMAND_OP_BOTH, a, b);
    if (memo->used) return memo->result;
    for (k = 0; k < 2u * d->words; ++k) d->tmp[k] = demand_bits(d, a)[k] | demand_bits(d, b)[k];
    return demand_remember(d, memo, demand_reopen(d) ? demand_intern(d) : XS_DEMAND_NEVER);
}

/* The context of the operands a phi of block B takes over predecessor edge K, given that of the phi. */
static UINT32 demand_project(struct demand *d, UINT32 ctx, UINT32 b, UINT32 k)
{
    struct opt_fn *fn = d->fn;
    UINT32 edge = fn->bbs[b].pred_off + k, label = fn->bbs[fn->preds[edge]].label_id, w, i, j;
    struct demand_memo *memo;
    bool possible = true;

    if (!ctx || ctx == XS_DEMAND_NEVER) return ctx;
    memo = demand_lookup(d, DEMAND_OP_PROJECT, ctx, edge);
    if (memo->used) return memo->result;
    memset(d->tmp, 0, 2u * d->words * sizeof(UINT32));
    for (w = 0; w < 2u * d->words; ++w)
    {
        UINT32 bits = demand_bits(d, ctx)[w];

        for (i = 0; bits; ++i, bits >>= 1)
            if ((bits & 1u) && d->atoms[(w % d->words) * 32u + i].bb != b
                    && bb_dominates(fn, d->atoms[(w % d->words) * 32u + i].bb, b))
                d->tmp[w] |= 1u << i;
    }
    possible = demand_reopen(d);
    for (w = 0; w < 2u * d->words && possible; ++w)
    {
        UINT32 bits = demand_bits(d, ctx)[w];

        for (i = 0; bits && possible; ++i, bits >>= 1)
        {
            const struct demand_atom *atom = &d->atoms[(w % d->words) * 32u + i];
            const UINT32 *phi;
            UINT32 wc;

            if (!(bits & 1u) || atom->bb != b || atom->kind != DEMAND_PHI) continue;
            if (!(phi = get_fn_def(d->m, fn, atom->id, NULL, &wc))) continue;
            for (j = 3; j + 1u < wc; j += 2u)
                if (phi[j + 1u] == label) possible = possible && demand_assume(d, demand_atom(d, phi[j]), w < d->words);
        }
    }
    if (!possible) d->sp = 0;
    return demand_remember(d, memo, possible ? demand_intern(d) : XS_DEMAND_NEVER);
}

/* What is known at the end of P given that control goes on to B. */
static UINT32 demand_edge(struct demand *d, UINT32 p, UINT32 b)
{
    const struct opt_fn *fn = d->fn;
    INT32 last = fn->bbs[p].last;
    const UINT32 *w;

    if (last < 0 || fn->insts[last].op != OP_BranchConditional) return d->facts[p];
    w = d->m->wp.data + fn->insts[last].w_off;
    if (w[2] == w[3]) return d->facts[p];
    return demand_add(d, d->facts[p], w[1], fn->bbs[b].label_id == w[2]);
}

static bool demand_note(struct demand *d, UINT32 id, UINT32 ctx)
{
    UINT32 met;

    if (ctx == XS_DEMAND_NEVER || id >= d->cap || d->m->id_fdef_inst[id] < 0) return false;
    met = demand_meet(d, d->need[id], ctx);
    if (met == d->need[id]) return false;
    d->need[id] = met;
    return true;
}

static UINT32 demand_new_atom(struct demand *d, UINT32 id)
{
    const struct spv_mod *m = d->m;
    struct demand_atom *x;
    UINT32 zero, inner;
    const UINT32 *w;
    UINT16 op;

    if (id >= d->cap || m->id_type[id] != m->t_bool || !(w = get_fn_def(m, d->fn, id, &op, NULL)))
        return demand_atom(d, id);
    if (d->atom_of[id] != XS_DEMAND_NO_ATOM || d->atom_cnt == XS_DEMAND_ATOMS) return d->atom_of[id];
    x = &d->atoms[d->atom_cnt];
    memset(x, 0, sizeof(*x));
    x->id = id;
    x->bb = d->fn->insts[m->id_fdef_inst[id]].bb;
    x->a = x->b = XS_DEMAND_NO_ATOM;
    switch (op)
    {
        case OP_LogicalNot: x->kind = DEMAND_NOT; break;
        case OP_LogicalAnd: x->kind = DEMAND_AND; break;
        case OP_LogicalOr: x->kind = DEMAND_OR; break;
        case OP_GroupNonUniformAny: case OP_SubgroupAnyKHR: x->kind = DEMAND_ANY; break;
        case OP_GroupNonUniformAll: case OP_SubgroupAllKHR: x->kind = DEMAND_ALL; break;
        case OP_Phi: x->kind = DEMAND_PHI; break;
        case OP_IEqual:
        case OP_INotEqual:
            if (is_const32(m, w[4], &zero) && !zero && (inner = get_self_ballot_predicate(m, d->fn, w[3])))
            {
                x->kind = op == OP_IEqual ? DEMAND_NONE : DEMAND_ANY;
                x->a = inner; /* an id until demand_link() */
            }
            break;
        default: break;
    }
    return d->atom_of[id] = d->atom_cnt++;
}

/* Find the atoms and connect them. */
static bool demand_collect(struct demand *d)
{
    struct spv_mod *m = d->m;
    struct opt_fn *fn = d->fn;
    UINT32 i, k, wc;
    const UINT32 *w;
    INT32 ii;

    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            UINT32 id, atom;

            w = m->wp.data + fn->insts[ii].w_off;
            fn->insts[ii].bb = fn->rpo[i];
            if (fn->insts[ii].op == OP_Select && fn->insts[ii].wc == 6u) id = w[3];
            else if (fn->insts[ii].op == OP_BranchConditional) id = w[1];
            else continue;
            atom = demand_new_atom(d, id);
            if (atom < XS_DEMAND_FALSE) ++d->atoms[atom].tests;
        }
    }
    for (i = 0; i < d->atom_cnt; ++i)
    {
        enum demand_atom_kind kind = d->atoms[i].kind;
        UINT32 a, b;

        if (kind == DEMAND_LEAF || !(w = get_fn_def(m, fn, d->atoms[i].id, NULL, &wc))) continue;
        if (kind == DEMAND_PHI)
        {
            for (k = 3; k + 1u < wc; k += 2u) demand_new_atom(d, w[k]);
            continue;
        }
        if (kind == DEMAND_NOT) a = w[3];
        else if (kind == DEMAND_AND || kind == DEMAND_OR) a = w[3];
        else if (d->atoms[i].a != XS_DEMAND_NO_ATOM) a = d->atoms[i].a;
        else a = fn->insts[m->id_fdef_inst[d->atoms[i].id]].op >= OP_SubgroupAllKHR ? w[3] : w[4];
        b = kind == DEMAND_AND || kind == DEMAND_OR ? w[4] : 0;
        a = demand_new_atom(d, a);
        b = b ? demand_new_atom(d, b) : XS_DEMAND_NO_ATOM;
        d->atoms[i].a = a;
        d->atoms[i].b = b;
    }
    if (!d->atom_cnt) return true;

    d->words = (d->atom_cnt + 31u) / 32u;
    d->links = HeapAlloc(GetProcessHeap(), 0, (d->atom_cnt * 2u + 1u) * 2u * sizeof(UINT32));
    d->tmp = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 2u * d->words * sizeof(UINT32));
    d->stack = HeapAlloc(GetProcessHeap(), 0, (d->atom_cnt * 2u + 1u) * sizeof(UINT32));
    if (!d->links || !d->tmp || !d->stack) return false;
    d->link_cnt = 1u;
    for (i = 0; i < d->atom_cnt; ++i)
    {
        UINT32 operand[2];

        operand[0] = d->atoms[i].a;
        operand[1] = d->atoms[i].b;
        for (k = 0; k < 2u; ++k)
        {
            if (operand[k] >= XS_DEMAND_FALSE) continue;
            d->links[d->link_cnt * 2u] = i;
            d->links[d->link_cnt * 2u + 1u] = d->atoms[operand[k]].user_first;
            d->atoms[operand[k]].user_first = d->link_cnt++;
        }
    }

    d->table_mask = 0xffffu;
    d->ctx_cap = min(d->table_mask / 2u, XS_DEMAND_POOL / (2u * d->words));
    d->pool = HeapAlloc(GetProcessHeap(), 0, (size_t)d->ctx_cap * 2u * d->words * sizeof(UINT32));
    d->table = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (d->table_mask + (size_t)1u) * sizeof(UINT32));
    d->memo_mask = 0xffffu;
    d->memo = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (d->memo_mask + (size_t)1u) * sizeof(*d->memo));
    if (!d->pool || !d->table || !d->memo) return false;
    return demand_intern(d) == 0; /* nothing known */
}

/* Follow the selects from ID whose condition CTX knows. */
static bool demand_reaches(const struct demand *d, UINT32 ctx, UINT32 id, UINT32 target)
{
    const UINT32 *w;
    UINT32 depth, wc;
    UINT16 op;
    int known;

    for (depth = 0; depth < 16u; ++depth)
    {
        if (id == target) return true;
        if (!(w = get_fn_def(d->m, d->fn, id, &op, &wc)) || op != OP_Select || wc != 6u) return false;
        if ((known = demand_value(d, ctx, w[3])) < 0) return false;
        id = known ? w[4] : w[5];
    }
    return false;
}

/* Which operand of an and/or is evaluated first. The other only counts where the first leaves the result open. The more
 * a condition decides otherwise the more there is to gain from the values behind it being needed under it only. */
static bool demand_second_first(const struct demand *d, UINT32 a, UINT32 b)
{
    UINT32 x = demand_atom(d, a), y = demand_atom(d, b);
    UINT32 tx = x < XS_DEMAND_FALSE ? d->atoms[x].tests : 0, ty = y < XS_DEMAND_FALSE ? d->atoms[y].tests : 0;

    return ty > tx;
}

/* Is the value the same as one of its operands in this context? Returns that operand, or 0. */
static UINT32 demand_same_as(struct demand *d, const struct opt_inst *in, const UINT32 *w, UINT32 ctx)
{
    int known;

    if (in->op == OP_Select && in->wc == 6u)
    {
        if (d->rep[w[2]]) return d->rep[w[2]];
        if ((known = demand_value(d, ctx, w[3])) >= 0) return known ? w[4] : w[5];
    }
    else if (in->op == OP_LogicalAnd || in->op == OP_LogicalOr)
    {
        int neutral = in->op == OP_LogicalAnd;

        if (d->rep[w[2]]) return d->rep[w[2]];
        if (demand_value(d, ctx, w[3]) == neutral) return w[4];
        if (demand_value(d, ctx, w[4]) == neutral) return w[3];
    }
    return 0;
}

/* Reads of an image at any coordinate at all have no effect but their result. The ones here also don't look at the
 * coordinates of other lanes. The image itself still has to be a valid one. */
static bool demand_reads_image(UINT16 op)
{
    return op == OP_ImageSampleExplicitLod || op == OP_ImageSampleDrefExplicit || op == OP_ImageSampleProjExplicit
            || op == OP_ImageFetch || op == OP_ImageGather || op == OP_ImageDrefGather;
}

/* The same goes for reads of buffers, whose bounds the host checks. This returns the access chain of such a read. Its
 * indices up to *STRICT choose the descriptor, which has to be a valid one. */
static const UINT32 *demand_reads_buffer(const struct spv_mod *m, const struct opt_fn *fn, const struct opt_inst *in,
        UINT32 *strict)
{
    const UINT32 *w = m->wp.data + in->w_off, *chain;
    UINT32 base, index, wc;
    UINT16 op;

    if (in->op != OP_Load || in->wc < 4u) return NULL;
    if (!(chain = get_fn_def(m, fn, w[3], &op, &wc)) || op != OP_AccessChain || wc < 5u) return NULL;
    if (chain[3] >= m->id_cap || m->id_gdef[chain[3]] < 0) return NULL;
    w = m->wp.data + m->ginsts[m->id_gdef[chain[3]]].w_off;
    if (m->ginsts[m->id_gdef[chain[3]]].op != OP_Variable || w[3] != SC_StorageBuffer) return NULL;
    switch (get_resource_access(m, fn, in, &base, &index))
    {
        case RESOURCE_NONE: *strict = 3; return chain;
        case RESOURCE_SLOT: *strict = 4; return chain;
        default: return NULL;
    }
}

static bool demand_sweep_block(struct demand *d, UINT32 b)
{
    struct spv_mod *m = d->m;
    struct opt_fn *fn = d->fn;
    UINT32 facts = d->facts[b], k, j;
    bool changed = false;
    INT32 ii;

    for (ii = fn->bbs[b].last; ii >= 0; ii = fn->insts[ii].prev)
    {
        const struct opt_inst *in = &fn->insts[ii];
        const UINT32 *w = m->wp.data + in->w_off, *chain;
        UINT32 rid = inst_res_id(w), wc = in->wc, ctx = facts, same, strict;

        if (in->op == OP_LoopMerge || in->op == OP_SelectionMerge || in->op == OP_Branch) continue;
        if (rid && rid < d->cap && (in->op == OP_Phi || in->op == OP_Select || m->id_type[rid] == m->t_bool
                || is_trap_free_pure_op(m, in)))
        {
            if (d->need[rid] == XS_DEMAND_NEVER) continue;
            ctx = demand_both(d, d->need[rid], facts);
            /* A condition whose value the context knows is a constant, which needs nothing. */
            if (demand_value(d, ctx, rid) >= 0) continue;
        }

        if (in->op == OP_Phi)
        {
            for (k = 3; k + 1u < wc; k += 2u)
            {
                UINT32 p = find_bb_by_label(d->lbl_bb, d->cap, w[k + 1u]);

                for (j = 0; j < fn->bbs[b].pred_cnt; ++j)
                    if (fn->preds[fn->bbs[b].pred_off + j] == p) break;
                if (j == fn->bbs[b].pred_cnt) continue;
                changed |= demand_note(d, w[k], demand_both(d, demand_project(d, ctx, b, j), demand_edge(d, p, b)));
            }
        }
        else if ((same = demand_same_as(d, in, w, ctx)))
        {
            changed |= demand_note(d, same, ctx);
        }
        else if (in->op == OP_Select && wc == 6u && m->id_type[w[3]] == m->t_bool)
        {
            changed |= demand_note(d, w[3], ctx);
            changed |= demand_note(d, w[4], demand_add(d, ctx, w[3], true));
            changed |= demand_note(d, w[5], demand_add(d, ctx, w[3], false));
        }
        else if (in->op == OP_LogicalAnd || in->op == OP_LogicalOr)
        {
            UINT32 first = demand_second_first(d, w[3], w[4]) ? 4u : 3u;

            changed |= demand_note(d, w[first], ctx);
            changed |= demand_note(d, w[7u - first], demand_add(d, ctx, w[first], in->op == OP_LogicalAnd));
        }
        else if (demand_reads_image(in->op) && rid && rid < d->cap)
        {
            changed |= demand_note(d, w[3], facts);
            if (d->need[rid] == XS_DEMAND_NEVER) continue;
            ctx = demand_both(d, d->need[rid], facts);
            for (k = 4; k < wc; ++k)
                if (is_id_operand(w, wc, k, false)) changed |= demand_note(d, w[k], ctx);
        }
        else if (rid && rid < d->cap && (chain = demand_reads_buffer(m, fn, in, &strict)))
        {
            if (strict == 4u) changed |= demand_note(d, chain[4], facts);
            if (d->need[rid] == XS_DEMAND_NEVER) continue;
            changed |= demand_note(d, w[3], demand_both(d, d->need[rid], facts));
        }
        else if (in->op == OP_AccessChain && rid && rid < d->cap)
        {
            /* Only computes an address. What goes through it has its own demands. */
            if (d->need[rid] == XS_DEMAND_NEVER) continue;
            ctx = demand_both(d, d->need[rid], facts);
            for (k = 3; k < wc; ++k)
                if (is_id_operand(w, wc, k, false)) changed |= demand_note(d, w[k], ctx);
        }
        else
        {
            if (!is_trap_free_pure_op(m, in))
            {
                ctx = facts;
                if ((in->op >= OP_GroupNonUniformAll && in->op <= OP_GroupNonUniformQuadSwap) || is_group_vote_op(in->op)
                        || (in->op >= OP_DPdx && in->op <= OP_FwidthCoarse) || in->op == OP_FunctionCall
                        || in->op == OP_ImageSampleImplicitLod || in->op == OP_ImageSampleDrefImplicit
                        || in->op == OP_ImageSampleProjImplicit || in->op == OP_ImageQueryLod)
                    ctx = 0;
            }
            for (k = 1; k < wc; ++k)
                if (is_id_operand(w, wc, k, false)) changed |= demand_note(d, w[k], ctx);
        }
    }
    return changed;
}

static bool demand_apply(struct demand *d, bool *changed_out)
{
    struct spv_mod *m = d->m;
    struct opt_fn *fn = d->fn;
    UINT32 c_true = m->c_true, c_false = m->c_false, i, k;
    bool changed = false;
    INT32 ii, next;

    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = next)
        {
            struct opt_inst *in = &fn->insts[ii];
            const UINT32 *w = m->wp.data + in->w_off;
            UINT32 rid = inst_res_id(w), ctx, to = 0;
            int known;

            next = in->next;
            if (!rid || rid >= d->cap) continue;
            if (d->need[rid] == XS_DEMAND_NEVER)
            {
                d->rep[rid] = 0;
                continue;
            }
            ctx = demand_both(d, d->need[rid], d->facts[fn->rpo[i]]);
            if ((known = demand_value(d, ctx, rid)) >= 0) to = known ? c_true : c_false;
            else to = demand_same_as(d, in, w, ctx);
            d->rep[rid] = to;
            if (!to) continue;
            propagate_decor_on_replace(m, rid, to);
            in->dead = 1;
            bb_unlink_inst(fn, ii);
            changed = true;
        }
    }
    if (!changed) return true;
    *changed_out = true;
    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            UINT32 *w = m->wp.data + fn->insts[ii].w_off;

            for (k = 1; k < fn->insts[ii].wc; ++k)
                if (is_id_operand(w, fn->insts[ii].wc, k, false) && w[k] < d->cap && d->rep[w[k]])
                    w[k] = resolve_rep(d->rep, d->cap, w[k]);
        }
    }
    return true;
}

/* Returns false if the function is more than this can handle; nothing has changed then. */
static bool fn_demand(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    struct demand d = {0};
    bool done = false, changed = true;
    UINT32 i, sweep;
    INT32 ii;

    if (!mod_get_const_bool(m, true) || !mod_get_const_bool(m, false)) return false;
    d.m = m;
    d.fn = fn;
    d.cap = m->id_cap;
    d.atom_of = HeapAlloc(GetProcessHeap(), 0, d.cap * sizeof(UINT32));
    d.lbl_bb = HeapAlloc(GetProcessHeap(), 0, d.cap * sizeof(UINT32));
    d.need = HeapAlloc(GetProcessHeap(), 0, d.cap * sizeof(UINT32));
    d.rep = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, d.cap * sizeof(UINT32));
    d.facts = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, fn->bb_cnt * sizeof(UINT32));
    d.atoms = HeapAlloc(GetProcessHeap(), 0, XS_DEMAND_ATOMS * sizeof(*d.atoms));
    if (!d.atom_of || !d.lbl_bb || !d.need || !d.rep || !d.facts || !d.atoms) goto cleanup;
    memset(d.atom_of, 0xff, d.cap * sizeof(UINT32));
    memset(d.lbl_bb, 0xff, d.cap * sizeof(UINT32));
    memset(d.need, 0xff, d.cap * sizeof(UINT32));
    for (i = 0; i < fn->bb_cnt; ++i)
        if (fn->bbs[i].label_id < d.cap) d.lbl_bb[fn->bbs[i].label_id] = i;

    if (!demand_collect(&d)) goto cleanup;
    if (!d.atom_cnt)
    {
        done = true;
        goto cleanup;
    }

    for (i = 1; i < fn->rpo_cnt; ++i)
    {
        UINT32 b = fn->rpo[i];

        d.facts[b] = d.facts[fn->bbs[b].idom];
        if (fn->bbs[b].pred_cnt == 1u) d.facts[b] = demand_edge(&d, fn->preds[fn->bbs[b].pred_off], b);
        if (d.facts[b] == XS_DEMAND_NEVER) d.facts[b] = 0; /* never runs */
    }

    /* select(c, x, y) is x if x comes down to y whenever c is false. And what follows from a condition adds nothing to it:
     * a && any(a) is a, which is what skipping code that no lane wants leaves behind. */
    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        for (ii = fn->bbs[fn->rpo[i]].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const UINT32 *w = m->wp.data + fn->insts[ii].w_off;

            if (m->late_demand && (fn->insts[ii].op == OP_LogicalAnd || fn->insts[ii].op == OP_LogicalOr))
            {
                int neutral = fn->insts[ii].op == OP_LogicalAnd;
                UINT32 k;

                if (demand_atom(&d, w[3]) >= XS_DEMAND_FALSE || demand_atom(&d, w[4]) >= XS_DEMAND_FALSE) continue;
                for (k = 3; k <= 4u && !d.rep[w[2]]; ++k)
                    if (demand_value(&d, demand_add(&d, 0, w[k], neutral), w[7u - k]) == neutral) d.rep[w[2]] = w[k];
                continue;
            }
            if (fn->insts[ii].op != OP_Select || fn->insts[ii].wc != 6u || demand_atom(&d, w[3]) >= XS_DEMAND_FALSE)
                continue;
            if (demand_reaches(&d, demand_add(&d, 0, w[3], false), w[4], w[5])) d.rep[w[2]] = w[4];
            else if (demand_reaches(&d, demand_add(&d, 0, w[3], true), w[5], w[4])) d.rep[w[2]] = w[5];
        }
    }

    for (sweep = 0; changed && !d.failed && sweep < XS_DEMAND_SWEEPS; ++sweep)
        for (changed = false, i = fn->rpo_cnt; i-- > 0; )
            changed |= demand_sweep_block(&d, fn->rpo[i]);
    if (!changed && !d.failed) done = demand_apply(&d, changed_out);

cleanup:
    HeapFree(GetProcessHeap(), 0, d.memo);
    HeapFree(GetProcessHeap(), 0, d.table);
    HeapFree(GetProcessHeap(), 0, d.pool);
    HeapFree(GetProcessHeap(), 0, d.stack);
    HeapFree(GetProcessHeap(), 0, d.tmp);
    HeapFree(GetProcessHeap(), 0, d.links);
    HeapFree(GetProcessHeap(), 0, d.atoms);
    HeapFree(GetProcessHeap(), 0, d.facts);
    HeapFree(GetProcessHeap(), 0, d.rep);
    HeapFree(GetProcessHeap(), 0, d.need);
    HeapFree(GetProcessHeap(), 0, d.lbl_bb);
    HeapFree(GetProcessHeap(), 0, d.atom_of);
    return done;
}

/* ============================================================================
 * Pass 5c: Intra-Block Consecutive Identical OpControlBarrier Deduplication
 * ============================================================================ */

/* ============================================================================
 * Pass 5c: Exact SSA Non-Finite Taint Analysis for fn_mul_legacy
 * Rewrites fn_mul_legacy(a, b) -> OpFMul(a, b) whenever SSA dataflow proves
 * neither operand can be Inf or NaN (tainting all rcp/rsq/div/log/exp/sqrt/pow,
 * texture samples/non-buffer fetches, UAV reads, and PS inputs).
 * ============================================================================ */
/* Bounded backward non-finite check (up to `depth` hops through Select/Phi/Bitcast/FNegate/FAbs/CopyObject).
 * Protects all direct 0 * Inf/NaN idioms (v_rcp, v_rsq, v_exp, v_log, sqrt, pow, fdiv, HDR image samples,
 * non-finite constants) without leaking taint across reused VGPRs over whole megakernels. */
static bool id_may_be_non_finite(const struct spv_mod *m, const struct opt_fn *fn, UINT32 id, UINT32 depth, bool keep_tex)
{
    UINT16 op = 0;
    const UINT32 *w;
    UINT32 wc = 0, k;

    if (!id || id >= m->id_cap) return false;
    if (m->id_flags[id] & IDF_CONST_F32)
        return (m->id_const_val[id] & 0x7f800000u) == 0x7f800000u;
    w = get_fn_def(m, fn, id, &op, &wc);
    if (!w) return false;

    switch (op)
    {
    case OP_FDiv:
    case OP_FRem:
    case OP_FMod:
        return true;
    case OP_ImageSampleImplicitLod:
    case OP_ImageSampleExplicitLod:
    case OP_ImageSampleDrefImplicit:
    case OP_ImageSampleDrefExplicit:
    case OP_ImageSampleProjImplicit:
    case OP_ImageSampleProjExplicit:
    case OP_ImageGather:
    case OP_ImageDrefGather:
        return keep_tex;
    case OP_ExtInst:
        if (wc >= 5 && w[3] == m->glsl_ext_id)
        {
            UINT32 gi = w[4];
            if (gi >= 26u && gi <= 32u) /* Pow, Exp, Log, Exp2, Log2, Sqrt, InverseSqrt */
                return true;
            if (gi == 4u /* FAbs */ && depth > 0 && wc >= 6)
                return id_may_be_non_finite(m, fn, w[5], depth - 1u, keep_tex);
        }
        return false;
    case OP_FNegate:
    case OP_Bitcast:
    case OP_CopyObject:
    case OP_FConvert:
        return (depth > 0 && wc >= 4) ? id_may_be_non_finite(m, fn, w[3], depth - 1u, keep_tex) : false;
    case OP_Select:
        return (depth > 0 && wc >= 6)
                ? (id_may_be_non_finite(m, fn, w[4], depth - 1u, keep_tex)
                   || id_may_be_non_finite(m, fn, w[5], depth - 1u, keep_tex))
                : false;
    case OP_Phi:
        if (depth == 0) return false;
        for (k = 3; k + 1 < wc; k += 2)
            if (id_may_be_non_finite(m, fn, w[k], depth - 1u, keep_tex)) return true;
        return false;
    case OP_CompositeExtract:
        return (depth > 0 && wc >= 4) ? id_may_be_non_finite(m, fn, w[3], depth - 1u, keep_tex) : false;
    default:
        return false;
    }
}

static void mark_strict_cone(const struct spv_mod *m, const struct opt_fn *fn, UINT32 seed_id,
        UINT32 *strict_bits, UINT32 depth)
{
    UINT16 op = 0;
    const UINT32 *w;
    UINT32 wc = 0, k;

    if (!seed_id || seed_id >= m->id_cap) return;
    if (strict_bits[seed_id >> 5] & (1u << (seed_id & 31u))) return;
    strict_bits[seed_id >> 5] |= 1u << (seed_id & 31u);
    if (!depth) return;
    w = get_fn_def(m, fn, seed_id, &op, &wc);
    if (!w) return;
    if (op == OP_Phi)
    {
        for (k = 3; k + 1 < wc; k += 2)
            mark_strict_cone(m, fn, w[k], strict_bits, depth - 1u);
    }
    else if (op == OP_FunctionCall)
    {
        for (k = 4; k < wc; ++k)
            mark_strict_cone(m, fn, w[k], strict_bits, depth - 1u);
    }
    else if (op == OP_ExtInst)
    {
        for (k = 5; k < wc; ++k)
            mark_strict_cone(m, fn, w[k], strict_bits, depth - 1u);
    }
    else
    {
        for (k = 3; k < wc; ++k)
            mark_strict_cone(m, fn, w[k], strict_bits, depth - 1u);
    }
}

static void fn_opt_mul_legacy(struct spv_mod *m, struct opt_fn *fn, UINT32 opt_flags, bool *changed_out)
{
    bool has_legacy_fn = false, keep_tex;
    UINT32 i, r, nwords;
    UINT32 *strict_bits = NULL;

    if ((opt_flags & XS_SPV_OPT_FLAG_PRESERVE_FP) || !xs_spv_feature_on("XS_SPV_OPT_MUL_LEGACY")) return;
    keep_tex = xs_spv_feature_opt_in("XS_SPV_MUL_LEGACY_KEEP_TEX");
    for (i = 0; i < m->fn_cnt; ++i)
        if (m->fns[i].is_mul_legacy) { has_legacy_fn = true; break; }
    if (!has_legacy_fn) return;

    /* Protect only the exact backward SSA cone of explicit NaN/Inf/class checks
     * instead of bailing out on the entire shader (recovers ~1,700 rewrites on
     * CS_PedStandardSkinning_8 while keeping class checks 100% exact). */
    nwords = (m->id_cap + 31u) >> 5;
    strict_bits = (UINT32 *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)nwords * sizeof(UINT32));
    if (!strict_bits) return;
    for (r = 0; r < fn->rpo_cnt; ++r)
    {
        UINT32 bi = fn->rpo[r];
        INT32 ii;
        for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const struct opt_inst *in = &fn->insts[ii];
            const UINT32 *w = m->wp.data + in->w_off;
            if ((in->op == OP_IsNan || in->op == OP_IsInf) && in->wc >= 4)
            {
                mark_strict_cone(m, fn, w[3], strict_bits, 8u);
            }
            else if ((opt_flags & XS_SPV_OPT_FLAG_HAS_CLASS_CHECK)
                    && (in->op == OP_UGreaterThan || in->op == OP_UGreaterThanEqual || in->op == OP_IEqual)
                    && in->wc >= 5)
            {
                UINT32 rhs = w[4], lhs = w[3];
                if ((rhs < m->id_cap && (m->id_flags[rhs] & IDF_CONST_U32) && m->id_const_val[rhs] == 0x7f800000u)
                        || (lhs < m->id_cap && (m->id_flags[lhs] & IDF_CONST_U32) && m->id_const_val[lhs] == 0x7f800000u))
                {
                    mark_strict_cone(m, fn, lhs, strict_bits, 8u);
                    mark_strict_cone(m, fn, rhs, strict_bits, 8u);
                }
            }
        }
    }

    /* Rewrite fn_mul_legacy(a, b) -> OpFMul(a, b) when neither operand has a direct
     * non-finite producer within 3 SSA hops and the result does not feed a class/NaN check. */
    for (r = 0; r < fn->rpo_cnt; ++r)
    {
        UINT32 bi = fn->rpo[r];
        INT32 ii;
        for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
        {
            struct opt_inst *in = &fn->insts[ii];
            const UINT32 *w = m->wp.data + in->w_off;
            UINT32 fid, a, b, fi, res_id;
            bool is_ml = false;
            if (in->op != OP_FunctionCall || in->wc != 6 || w[1] != m->t_f32) continue;
            res_id = w[2];
            if (res_id < m->id_cap && (strict_bits[res_id >> 5] & (1u << (res_id & 31u)))) continue;
            fid = w[3];
            for (fi = 0; fi < m->fn_cnt; ++fi)
                if (m->fns[fi].fn_id == fid && m->fns[fi].is_mul_legacy) { is_ml = true; break; }
            if (!is_ml) continue;
            a = w[4]; b = w[5];
            {
                bool a_fin_nz = (a < m->id_cap && (m->id_flags[a] & IDF_CONST_F32)
                        && (m->id_const_val[a] & 0x7fffffffu) != 0u
                        && (m->id_const_val[a] & 0x7f800000u) != 0x7f800000u);
                bool b_fin_nz = (b < m->id_cap && (m->id_flags[b] & IDF_CONST_F32)
                        && (m->id_const_val[b] & 0x7fffffffu) != 0u
                        && (m->id_const_val[b] & 0x7f800000u) != 0x7f800000u);
                if (a == b || a_fin_nz || b_fin_nz
                        || (!id_may_be_non_finite(m, fn, a, 3u, keep_tex)
                            && !id_may_be_non_finite(m, fn, b, 3u, keep_tex)))
                {
                    UINT32 nw[5], noff;
                    nw[0] = (5u << 16) | OP_FMul;
                    nw[1] = m->t_f32;
                    nw[2] = res_id;
                    nw[3] = a;
                    nw[4] = b;
                    noff = wp_alloc(&m->wp, nw, 5);
                    if (noff != UINT32_MAX)
                    {
                        in->op = OP_FMul;
                        in->wc = 5;
                        in->w_off = noff;
                        *changed_out = true;
                    }
                }
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, strict_bits);
}

static void fn_dedup_barriers(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 i;
    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        UINT32 bi = fn->rpo[i];
        INT32 ii, nxt;
        bool have_bar = false;
        UINT32 bar_w[4] = {0};
        for (ii = fn->bbs[bi].first; ii >= 0; ii = nxt)
        {
            struct opt_inst *in = &fn->insts[ii];
            const UINT32 *w = m->wp.data + in->w_off;
            nxt = in->next;
            if (in->op == OP_ControlBarrier && in->wc == 4)
            {
                if (have_bar && bar_w[1] == w[1] && bar_w[2] == w[2] && bar_w[3] == w[3])
                {
                    in->dead = 1;
                    bb_unlink_inst(fn, ii);
                    *changed_out = true;
                }
                else
                {
                    have_bar = true;
                    bar_w[1] = w[1]; bar_w[2] = w[2]; bar_w[3] = w[3];
                }
            }
            else if (in->op == OP_Store || in->op == OP_Load || in->op == OP_ImageWrite
                    || in->op == OP_ImageRead || in->op == OP_ImageFetch
                    || in->op == OP_MemoryBarrier || in->op == OP_FunctionCall
                    || (in->op >= OP_AtomicLoad && in->op <= OP_AtomicXor)
                    || (in->op >= OP_GroupNonUniformAll && in->op <= OP_GroupNonUniformQuadSwap)
                    || is_group_vote_op(in->op))
            {
                have_bar = false;
            }
        }
    }
}

/* ============================================================================
 * Pass 6a: Structured-Safe Constant Branch Folding & Block Cleanup
 * ============================================================================ */

static bool fn_simplify_cfg(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 i;
    bool cfg_changed = false;

    for (i = 0; i < fn->rpo_cnt; ++i)
    {
        UINT32 bi = fn->rpo[i];
        INT32 last = fn->bbs[bi].last;
        INT32 prev;
        UINT32 *w;
        if (last < 0 || fn->insts[last].op != OP_BranchConditional) continue;
        w = m->wp.data + fn->insts[last].w_off;
        prev = fn->insts[last].prev;

        /* Case A: OpBranchConditional %c %T %T -> OpBranch %T */
        if (w[2] == w[3])
        {
            if (prev >= 0 && fn->insts[prev].op == OP_SelectionMerge)
            {
                fn->insts[prev].dead = 1;
                bb_unlink_inst(fn, prev);
            }
            w[0] = (2u << 16) | OP_Branch;
            w[1] = w[2];
            fn->insts[last].op = OP_Branch;
            fn->insts[last].wc = 2;
            cfg_changed = true;
            *changed_out = true;
            continue;
        }

        /* Case B: Constant condition on simple selection diamond */
        {
            bool cv = false;
            if (is_const_bool(m, w[1], &cv))
            {
                UINT32 taken_lbl = cv ? w[2] : w[3];
                UINT32 skip_lbl  = cv ? w[3] : w[2];
                bool can_fold = false;

                if (prev < 0 || (fn->insts[prev].op != OP_SelectionMerge && fn->insts[prev].op != OP_LoopMerge))
                {
                    can_fold = true;
                }
                else if (fn->insts[prev].op == OP_SelectionMerge)
                {
                    UINT32 mlbl = m->wp.data[fn->insts[prev].w_off + 1];
                    if (taken_lbl == mlbl)
                    {
                        /* Always skips straight to merge block */
                        can_fold = true;
                    }
                    else if (skip_lbl == mlbl)
                    {
                        /* Taken arm is a single block jumping straight to merge block (no nested breaks) */
                        UINT32 tb = UINT32_MAX, sk;
                        for (sk = 0; sk < fn->bbs[bi].succ_cnt; ++sk)
                        {
                            UINT32 s = fn->succs[fn->bbs[bi].succ_off + sk];
                            if (fn->bbs[s].label_id == taken_lbl) { tb = s; break; }
                        }
                        if (tb < fn->bb_cnt && fn->bbs[tb].last >= 0
                                && fn->insts[fn->bbs[tb].last].op == OP_Branch
                                && m->wp.data[fn->insts[fn->bbs[tb].last].w_off + 1] == mlbl)
                        {
                            INT32 tprev = fn->insts[fn->bbs[tb].last].prev;
                            if (tprev < 0 || (fn->insts[tprev].op != OP_SelectionMerge && fn->insts[tprev].op != OP_LoopMerge))
                                can_fold = true;
                        }
                    }
                }

                if (can_fold)
                {
                    if (prev >= 0 && fn->insts[prev].op == OP_SelectionMerge)
                    {
                        fn->insts[prev].dead = 1;
                        bb_unlink_inst(fn, prev);
                    }
                    w[0] = (2u << 16) | OP_Branch;
                    w[1] = taken_lbl;
                    fn->insts[last].op = OP_Branch;
                    fn->insts[last].wc = 2;
                    cfg_changed = true;
                    *changed_out = true;
                }
            }
        }
    }

    if (cfg_changed)
    {
        if (!fn_build_cfg_dom(m, fn)) return false;

        /* Strip unreachable predecessors from surviving OpPhi instructions */
        for (i = 0; i < fn->rpo_cnt; ++i)
        {
            UINT32 bi = fn->rpo[i];
            INT32 ii;
            for (ii = fn->bbs[bi].first; ii >= 0; ii = fn->insts[ii].next)
            {
                UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                UINT32 wc = fn->insts[ii].wc, k, nwc = 3u;
                if (fn->insts[ii].op != OP_Phi) break;
                for (k = 3; k < wc; k += 2)
                {
                    UINT32 plbl = w[k + 1], pk;
                    bool alive = false;
                    for (pk = 0; pk < fn->bbs[bi].pred_cnt; ++pk)
                        if (fn->bbs[fn->preds[fn->bbs[bi].pred_off + pk]].label_id == plbl)
                            { alive = true; break; }
                    if (alive)
                    {
                        w[nwc] = w[k];
                        w[nwc + 1] = plbl;
                        nwc += 2u;
                    }
                }
                if (nwc != wc)
                {
                    w[0] = (nwc << 16) | OP_Phi;
                    fn->insts[ii].wc = (UINT16)nwc;
                }
            }
        }
    }

    /* Trivial fallthrough block merge: A -> B where A ends in plain OpBranch B,
     * B has sole pred A, B is not a merge/continue target, and B has no OpPhi. */
    {
        bool merged = false;
        for (i = 0; i < fn->rpo_cnt; ++i)
        {
            UINT32 a = fn->rpo[i], b;
            INT32 alast = fn->bbs[a].last, aprev;
            if (alast < 0 || fn->insts[alast].op != OP_Branch) continue;
            aprev = fn->insts[alast].prev;
            if (aprev >= 0 && (fn->insts[aprev].op == OP_SelectionMerge || fn->insts[aprev].op == OP_LoopMerge))
                continue;
            if (fn->bbs[a].succ_cnt != 1u) continue;
            b = fn->succs[fn->bbs[a].succ_off];
            if (b == 0 || b == a || fn->bbs[b].pred_cnt != 1u) continue;
            if (fn->bbs[b].is_merge_target || fn->bbs[b].is_cont_target || fn->bbs[b].is_loop_hdr) continue;
            if (fn->bbs[b].first >= 0 && fn->insts[fn->bbs[b].first].op == OP_Phi) continue;
            /* Do not create self-loop phi labels when b branches back to a. */
            {
                UINT32 k;
                bool self_edge = false;
                for (k = 0; k < fn->bbs[b].succ_cnt; ++k)
                    if (fn->succs[fn->bbs[b].succ_off + k] == a) { self_edge = true; break; }
                if (self_edge) continue;
            }
            /* Merge b into a, rewriting OpPhi incoming labels that name b. */
            {
                UINT32 old_lbl = fn->bbs[b].label_id, new_lbl = fn->bbs[a].label_id, k;
                for (k = 0; k < fn->bbs[b].succ_cnt; ++k)
                {
                    UINT32 s = fn->succs[fn->bbs[b].succ_off + k];
                    INT32 ii = fn->bbs[s].first;
                    for (; ii >= 0 && fn->insts[ii].op == OP_Phi; ii = fn->insts[ii].next)
                    {
                        UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                        UINT32 wc = fn->insts[ii].wc, j;
                        for (j = 4; j < wc; j += 2)
                            if (w[j] == old_lbl) w[j] = new_lbl;
                    }
                }
            }
            fn->insts[alast].dead = 1;
            bb_unlink_inst(fn, alast);
            while (fn->bbs[b].first >= 0)
            {
                INT32 bi_inst = fn->bbs[b].first;
                bb_unlink_inst(fn, bi_inst);
                bb_append_inst(fn, a, bi_inst);
            }
            merged = true;
            *changed_out = true;
        }
        if (merged)
        {
            if (!fn_build_cfg_dom(m, fn)) return false;
        }
    }

    return true;
}

/* A selection that does nothing but skip an arm: block B goes to the arm if *COND holds and to the merge block at once if
 * not. The arm is entered at *ARM and has one way out, from *LAST to *MERGE. */
static bool skips_an_arm(const struct spv_mod *m, const struct opt_fn *fn, UINT32 b, UINT32 *cond, UINT32 *arm,
        UINT32 *last, UINT32 *merge)
{
    INT32 br = fn->bbs[b].last, sel, prev;
    const UINT32 *w;
    UINT32 k, s;

    if (br < 0 || fn->insts[br].op != OP_BranchConditional || (sel = fn->insts[br].prev) < 0
            || fn->insts[sel].op != OP_SelectionMerge) return false;
    w = m->wp.data + fn->insts[br].w_off;
    if (w[2] == w[3] || w[3] != m->wp.data[fn->insts[sel].w_off + 1]) return false;
    *cond = w[1];
    *arm = *last = *merge = UINT32_MAX;
    for (k = 0; k < fn->bbs[b].succ_cnt; ++k)
    {
        s = fn->succs[fn->bbs[b].succ_off + k];
        if (fn->bbs[s].label_id == w[3]) *merge = s;
        else if (fn->bbs[s].label_id == w[2]) *arm = s;
    }
    if (*merge == UINT32_MAX || *arm == UINT32_MAX || fn->bbs[*arm].pred_cnt != 1u || fn->bbs[*merge].pred_cnt != 2u
            || fn->bbs[*arm].is_merge_target || fn->bbs[*arm].is_cont_target || fn->bbs[*arm].is_loop_hdr) return false;
    for (k = 0; k < 2u; ++k)
    {
        s = fn->preds[fn->bbs[*merge].pred_off + k];
        if (s != b) *last = s;
    }
    if (*last == UINT32_MAX || !bb_dominates(fn, *arm, *last) || (br = fn->bbs[*last].last) < 0
            || fn->insts[br].op != OP_Branch) return false;
    prev = fn->insts[br].prev;
    return prev < 0 || (fn->insts[prev].op != OP_SelectionMerge && fn->insts[prev].op != OP_LoopMerge);
}

/* Whether everything in block B up to its branch can be done before the selection that merges there. */
static bool goes_before_selection(const struct spv_mod *m, const struct opt_fn *fn, UINT32 b)
{
    INT32 ii, end = bb_term_insert_point(fn, b);

    for (ii = fn->bbs[b].first; ii >= 0 && ii != end; ii = fn->insts[ii].next)
    {
        const struct opt_inst *in = &fn->insts[ii];

        if (!is_gvn_pure_inst(m, fn, in) || reads_memory(m, fn, in) || is_group_vote_op(in->op)
                || (in->op >= OP_GroupNonUniformAll && in->op <= OP_GroupNonUniformQuadSwap)
                || (in->op >= OP_DPdx && in->op <= OP_DPdyCoarse)) return false;
    }
    return ii == end && end >= 0;
}

static void set_phi_way(struct spv_mod *m, struct opt_fn *fn, UINT32 b, UINT32 from, UINT32 to)
{
    INT32 ii;
    UINT32 k;

    for (ii = fn->bbs[b].first; ii >= 0 && fn->insts[ii].op == OP_Phi; ii = fn->insts[ii].next)
    {
        UINT32 *w = m->wp.data + fn->insts[ii].w_off;

        for (k = 4; k < fn->insts[ii].wc; k += 2)
            if (w[k] == from) w[k] = to;
    }
}

/* Two selections in a row that skip their arms on the same condition become one: `if (c) A; x; if (c) B;` is
 * `x; if (c) { A; B; }` if x neither reads what A may have written nor has an effect of its own. Everything in memory
 * keeps its order. */
static bool fn_merge_guards(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT8 *busy;
    UINT32 i;
    bool again = true;

    while (again)
    {
        again = false;
        if (!(busy = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, fn->bb_cnt))) return false;
        for (i = 0; i < fn->rpo_cnt; ++i)
        {
            UINT32 b = fn->rpo[i], c0, c1, arm0, arm1, last0, last1, mid, merge;
            INT32 ii, br, to;

            if (busy[b] || !skips_an_arm(m, fn, b, &c0, &arm0, &last0, &mid)) continue;
            if (busy[mid] || fn->bbs[mid].is_cont_target || fn->bbs[mid].is_loop_hdr
                    || !skips_an_arm(m, fn, mid, &c1, &arm1, &last1, &merge) || c0 != c1) continue;
            if (busy[arm0] || busy[last0] || busy[arm1] || busy[last1] || busy[merge]
                    || !goes_before_selection(m, fn, mid)) continue;
            busy[b] = busy[mid] = busy[arm0] = busy[last0] = busy[arm1] = busy[last1] = busy[merge] = 1;

            to = bb_term_insert_point(fn, b);
            while ((ii = fn->bbs[mid].first) != bb_term_insert_point(fn, mid))
            {
                bb_unlink_inst(fn, ii);
                bb_insert_before(fn, b, to, ii);
            }
            br = fn->bbs[b].last;
            m->wp.data[fn->insts[br].w_off + 3] = fn->bbs[merge].label_id;
            m->wp.data[fn->insts[fn->insts[br].prev].w_off + 1] = fn->bbs[merge].label_id;
            m->wp.data[fn->insts[fn->bbs[last0].last].w_off + 1] = fn->bbs[arm1].label_id;
            set_phi_way(m, fn, merge, fn->bbs[mid].label_id, fn->bbs[b].label_id);
            set_phi_way(m, fn, arm1, fn->bbs[mid].label_id, fn->bbs[last0].label_id);
            again = true;
        }
        HeapFree(GetProcessHeap(), 0, busy);
        if (again)
        {
            *changed_out = true;
            if (!fn_build_cfg_dom(m, fn)) return false;
        }
    }
    return true;
}

/* The block in front of the loop at HDR, if there is one that does nothing else than to go there. */
static UINT32 loop_front(const struct opt_fn *fn, UINT32 hdr)
{
    UINT32 k, p, pre = UINT32_MAX;
    INT32 br;

    for (k = 0; k < fn->bbs[hdr].pred_cnt; ++k)
    {
        p = fn->preds[fn->bbs[hdr].pred_off + k];
        if (bb_dominates(fn, hdr, p)) continue;
        if (pre != UINT32_MAX) return UINT32_MAX;
        pre = p;
    }
    if (pre == UINT32_MAX || (br = fn->bbs[pre].last) < 0 || fn->insts[br].op != OP_Branch) return UINT32_MAX;
    br = fn->insts[br].prev;
    if (br >= 0 && (fn->insts[br].op == OP_SelectionMerge || fn->insts[br].op == OP_LoopMerge)) return UINT32_MAX;
    return pre;
}

/* Whether ID is there at the end of block B, or comes from block ARM. */
static bool is_known_at(const struct spv_mod *m, const struct opt_fn *fn, UINT32 id, UINT32 b, UINT32 arm)
{
    UINT32 bb;

    if (id >= m->id_cap) return false;
    if (m->id_fdef_fn[id] != (INT32)(fn - m->fns) || m->id_fdef_inst[id] < 0) return true;
    bb = fn->insts[m->id_fdef_inst[id]].bb;
    return bb == arm || bb_dominates(fn, bb, b);
}

/* Whether the selection that block B ends with is the same in all passes of the loop behind PRE: the condition, and what
 * its arms, a block each at most, do. B is always run if the loop is. */
static bool is_same_selection(const struct spv_mod *m, const struct opt_fn *fn, UINT32 b, UINT32 pre, bool steady, UINT32 *merge)
{
    INT32 br = fn->bbs[b].last, sel, ii;
    UINT32 k, s, v, ways = 0;
    const UINT32 *w;

    if (br < 0 || fn->insts[br].op != OP_BranchConditional || (sel = fn->insts[br].prev) < 0
            || fn->insts[sel].op != OP_SelectionMerge) return false;
    w = m->wp.data + fn->insts[br].w_off;
    *merge = fn->bbs[b].merge_bb;
    if (*merge >= fn->bb_cnt || w[2] == w[3] || !is_known_at(m, fn, w[1], pre, UINT32_MAX)
            || fn->bbs[*merge].is_cont_target || fn->bbs[*merge].is_loop_hdr) return false;
    for (k = 0; k < fn->bbs[b].succ_cnt; ++k)
    {
        s = fn->succs[fn->bbs[b].succ_off + k];
        ++ways;
        if (s == *merge) continue;
        if (fn->bbs[s].pred_cnt != 1u || fn->bbs[s].succ_cnt != 1u || fn->succs[fn->bbs[s].succ_off] != *merge
                || fn->bbs[s].is_merge_target || fn->bbs[s].is_cont_target || fn->bbs[s].is_loop_hdr
                || fn->insts[fn->bbs[s].last].op != OP_Branch) return false;
        for (ii = fn->bbs[s].first; ii != fn->bbs[s].last; ii = fn->insts[ii].next)
        {
            if (!is_licm_safe_inst(m, fn, NULL, &fn->insts[ii], pre, true, true, steady)) return false;
            w = m->wp.data + fn->insts[ii].w_off;
            for (v = 1; v < fn->insts[ii].wc; ++v)
                if (is_id_operand(w, fn->insts[ii].wc, v, false) && !is_known_at(m, fn, w[v], pre, s)) return false;
        }
    }
    if (fn->bbs[*merge].pred_cnt != ways) return false;
    for (ii = fn->bbs[*merge].first; ii >= 0 && fn->insts[ii].op == OP_Phi; ii = fn->insts[ii].next)
    {
        w = m->wp.data + fn->insts[ii].w_off;
        for (v = 3; v + 1u < fn->insts[ii].wc; v += 2)
        {
            /* From the way it comes in, or from in front of the loop. */
            for (k = 0, s = UINT32_MAX; k < fn->bbs[*merge].pred_cnt; ++k)
                if (fn->bbs[fn->preds[fn->bbs[*merge].pred_off + k]].label_id == w[v + 1u]) s = fn->preds[fn->bbs[*merge].pred_off + k];
            if (s == UINT32_MAX || !is_known_at(m, fn, w[v], pre, s == b ? UINT32_MAX : s)) return false;
        }
    }
    return true;
}

/* A selection that goes the same way in every pass of a loop, to arms that give the same in every pass, goes in front of
 * the loop. What is merged there can be what loads in the loop depend on, which then can go as well. The block B of the
 * selection goes on with what stood behind it, and the merge block, left with its phis, is the new front of the loop. */
static bool fn_hoist_selections(struct spv_mod *m, struct opt_fn *fn, bool *changed_out)
{
    UINT32 i, j, k, b, hdr, pre, last, loop_merge, merge = UINT32_MAX;
    bool steady;
    INT32 ii, nxt;

    for (i = fn->rpo_cnt; i-- > 0; )
    {
        hdr = fn->rpo[i];
        if (!fn->bbs[hdr].is_loop_hdr || (pre = loop_front(fn, hdr)) == UINT32_MAX) continue;
        loop_merge = fn->bbs[hdr].merge_bb;
        last = loop_exit_dominator(fn, hdr, loop_merge);
        steady = loop_keeps_memory(m, fn, hdr, loop_merge);
        for (j = i; j < fn->rpo_cnt; ++j)
        {
            b = fn->rpo[j];
            if (!bb_dominates(fn, hdr, b) || (loop_merge < fn->bb_cnt && bb_dominates(fn, loop_merge, b))
                    || !bb_dominates(fn, b, last) || !is_same_selection(m, fn, b, pre, steady, &merge)) continue;

            /* The way into the loop waits at the merge block, the selection goes to the front. */
            ii = fn->bbs[pre].last;
            bb_unlink_inst(fn, ii);
            for (k = 0; k < 2u; ++k)
            {
                nxt = k ? fn->bbs[b].last : fn->insts[fn->bbs[b].last].prev;
                bb_unlink_inst(fn, nxt);
                bb_append_inst(fn, pre, nxt);
            }
            for (nxt = fn->bbs[merge].first; nxt >= 0 && fn->insts[nxt].op == OP_Phi; nxt = fn->insts[nxt].next) ;
            while (nxt >= 0)
            {
                INT32 next = fn->insts[nxt].next;
                bb_unlink_inst(fn, nxt);
                bb_append_inst(fn, b, nxt);
                nxt = next;
            }
            bb_append_inst(fn, merge, ii);
            for (k = 0; k < fn->bbs[merge].succ_cnt; ++k)
                set_phi_way(m, fn, fn->succs[fn->bbs[merge].succ_off + k], fn->bbs[merge].label_id, fn->bbs[b].label_id);
            set_phi_way(m, fn, hdr, fn->bbs[pre].label_id, fn->bbs[merge].label_id);
            set_phi_way(m, fn, merge, fn->bbs[b].label_id, fn->bbs[pre].label_id);
            *changed_out = true;
            return fn_build_cfg_dom(m, fn);
        }
    }
    return true;
}

/* ============================================================================
 * Pass 6b: Mark-Sweep DCE (Instructions, Functions, Globals, Decorations)
 * ============================================================================ */

static bool is_side_effect_inst(const struct spv_mod *m, const struct opt_inst *in)
{
    UINT16 op = in->op;
    if (is_terminator_op(op) || op == OP_SelectionMerge || op == OP_LoopMerge
            || op == OP_Store || op == OP_ImageWrite || op == OP_ControlBarrier
            || op == OP_MemoryBarrier || op == OP_AtomicStore
            || op == OP_EmitMeshTasksEXT || op == OP_SetMeshOutputsEXT || is_ray_query_step(op)
            || (op >= OP_AtomicExchange && op <= OP_AtomicXor))
        return true;
    if (op == OP_FunctionCall)
    {
        UINT32 fid = m->wp.data[in->w_off + 3];
        if (!(fid < m->id_cap && (m->id_flags[fid] & IDF_PURE_FN)))
            return true;
    }
    return false;
}

static bool mod_dce(struct spv_mod *m)
{
    UINT8 *live_id = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_cap);
    UINT32 *wl = HeapAlloc(GetProcessHeap(), 0, m->id_cap * sizeof(UINT32));
    UINT32 wh = 0, wt = 0, fi, bi, gi;
    if (!live_id || !wl)
    {
        HeapFree(GetProcessHeap(), 0, live_id);
        HeapFree(GetProcessHeap(), 0, wl);
        return false;
    }

#define MARK_ID(ID) do { \
        UINT32 _id = (ID); \
        if (_id > 0 && _id < m->id_cap && !live_id[_id]) { \
            live_id[_id] = 1; \
            wl[wt++] = _id; \
        } \
    } while (0)

    /* Seed roots: EntryPoint, ExecutionMode, Capability/Extension/MemoryModel, ExtInstImport */
    for (gi = 0; gi < m->ginst_cnt; ++gi)
    {
        const struct opt_ginst *g = &m->ginsts[gi];
        const UINT32 *w;
        UINT32 k;
        if (g->dead || g->sec != 0) continue;
        w = m->wp.data + g->w_off;
        if (g->op == OP_ExtInstImport) MARK_ID(w[1]);
        for (k = 1; k < g->wc; ++k)
            if (is_id_operand(w, g->wc, k, true)) MARK_ID(w[k]);
    }

    /* Mark entry function and its side-effecting instructions */
    for (fi = 0; fi < m->fn_cnt; ++fi)
    {
        struct opt_fn *fn = &m->fns[fi];
        if (!fn->is_entry) continue;
        MARK_ID(fn->fn_id);
        MARK_ID(fn->fn_ret_type);
        MARK_ID(fn->fn_type);
        for (bi = 0; bi < fn->rpo_cnt; ++bi)
        {
            UINT32 b = fn->rpo[bi];
            INT32 ii;
            MARK_ID(fn->bbs[b].label_id);
            for (ii = fn->bbs[b].first; ii >= 0; ii = fn->insts[ii].next)
            {
                if (is_side_effect_inst(m, &fn->insts[ii]))
                {
                    const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                    UINT32 rid = inst_res_id(w), k;
                    if (rid) MARK_ID(rid);
                    for (k = 1; k < fn->insts[ii].wc; ++k)
                        if (is_id_operand(w, fn->insts[ii].wc, k, true)) MARK_ID(w[k]);
                }
            }
        }
    }

    /* Worklist transitive closure */
    while (wh < wt)
    {
        UINT32 id = wl[wh++];
        INT32 gidx = m->id_gdef[id];
        INT32 fidx = m->id_fdef_fn[id];
        INT32 iidx = m->id_fdef_inst[id];

        if (gidx >= 0 && !m->ginsts[gidx].dead)
        {
            const UINT32 *w = m->wp.data + m->ginsts[gidx].w_off;
            UINT32 wc = m->ginsts[gidx].wc, k;
            for (k = 1; k < wc; ++k)
                if (is_id_operand(w, wc, k, true)) MARK_ID(w[k]);
        }
        else if (fidx >= 0)
        {
            struct opt_fn *fn = &m->fns[fidx];
            if (iidx >= 0 && !fn->insts[iidx].dead)
            {
                const UINT32 *w = m->wp.data + fn->insts[iidx].w_off;
                UINT32 wc = fn->insts[iidx].wc, k;
                for (k = 1; k < wc; ++k)
                    if (is_id_operand(w, wc, k, true)) MARK_ID(w[k]);
            }
            else if (id == fn->fn_id)
            {
                /* Helper function became live: mark its type, params, and side-effect/return roots */
                UINT32 p = 0;
                MARK_ID(fn->fn_ret_type);
                MARK_ID(fn->fn_type);
                while (p < fn->param_wc)
                {
                    UINT32 pwc = fn->param_words[p] >> 16;
                    MARK_ID(fn->param_words[p + 1]);
                    MARK_ID(fn->param_words[p + 2]);
                    p += pwc;
                }
                for (bi = 0; bi < fn->rpo_cnt; ++bi)
                {
                    UINT32 b = fn->rpo[bi];
                    INT32 ii;
                    MARK_ID(fn->bbs[b].label_id);
                    for (ii = fn->bbs[b].first; ii >= 0; ii = fn->insts[ii].next)
                    {
                        if (is_side_effect_inst(m, &fn->insts[ii]))
                        {
                            const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                            UINT32 rid = inst_res_id(w), k;
                            if (rid) MARK_ID(rid);
                            for (k = 1; k < fn->insts[ii].wc; ++k)
                                if (is_id_operand(w, fn->insts[ii].wc, k, true)) MARK_ID(w[k]);
                        }
                    }
                }
            }
            else if (m->id_type[id])
            {
                MARK_ID(m->id_type[id]);
            }
        }
    }
#undef MARK_ID

    /* Sweep dead functions & instructions */
    for (fi = 0; fi < m->fn_cnt; ++fi)
    {
        struct opt_fn *fn = &m->fns[fi];
        if (!live_id[fn->fn_id])
        {
            fn->dead = true;
            continue;
        }
        for (bi = 0; bi < fn->rpo_cnt; ++bi)
        {
            UINT32 b = fn->rpo[bi];
            INT32 ii, nxt;
            for (ii = fn->bbs[b].first; ii >= 0; ii = nxt)
            {
                const UINT32 *w = m->wp.data + fn->insts[ii].w_off;
                UINT32 rid = inst_res_id(w);
                nxt = fn->insts[ii].next;
                if (rid && !live_id[rid] && !is_side_effect_inst(m, &fn->insts[ii]))
                {
                    fn->insts[ii].dead = 1;
                    bb_unlink_inst(fn, ii);
                }
            }
        }
    }

    /* Sweep dead global declarations & orphaned decorations */
    for (gi = 0; gi < m->ginst_cnt; ++gi)
    {
        struct opt_ginst *g = &m->ginsts[gi];
        const UINT32 *w;
        if (g->dead || g->sec == 0) continue;
        w = m->wp.data + g->w_off;
        if (g->sec == 1)
        {
            if (w[1] >= m->id_cap || !live_id[w[1]])
                g->dead = 1;
        }
        else
        {
            UINT32 rid = inst_res_id(w);
            if (rid && (rid >= m->id_cap || !live_id[rid]))
                g->dead = 1;
        }
    }

    HeapFree(GetProcessHeap(), 0, live_id);
    HeapFree(GetProcessHeap(), 0, wl);
    return true;
}

/* ============================================================================
 * Pass 6c: Dense ID Compaction & SPIR-V Binary Emission
 * ============================================================================ */

static bool mod_emit_compact(struct spv_mod *m, UINT32 **words_out, UINT32 *wc_out)
{
    UINT32 *id_map = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_cap * sizeof(UINT32));
    UINT32 next_id = 1, gi, fi, bi, total = 5u, pos = 0;
    UINT32 *out = NULL;
    UINT8 sec;

    if (!id_map) return false;

#define ASSIGN_ID(OLD) do { \
        UINT32 _o = (OLD); \
        if (_o > 0 && _o < m->id_cap && !id_map[_o]) id_map[_o] = next_id++; \
    } while (0)

    /* Assign compact IDs in logical SPIR-V definition order */
    for (gi = 0; gi < m->ginst_cnt; ++gi)
    {
        const struct opt_ginst *g = &m->ginsts[gi];
        UINT32 rid;
        if (g->dead) continue;
        total += g->wc;
        rid = inst_res_id(m->wp.data + g->w_off);
        if (rid) ASSIGN_ID(rid);
    }

    for (fi = 0; fi < m->fn_cnt; ++fi)
    {
        struct opt_fn *fn = &m->fns[fi];
        UINT32 p = 0;
        if (fn->dead) continue;
        ASSIGN_ID(fn->fn_id);
        total += 5u + fn->param_wc + 1u; /* OpFunction + params + OpFunctionEnd */
        while (p < fn->param_wc)
        {
            UINT32 pwc = fn->param_words[p] >> 16;
            ASSIGN_ID(fn->param_words[p + 2]);
            p += pwc;
        }
        /* Emit reachable blocks in RPO order + any unreachable structural merge targets */
        for (bi = 0; bi < fn->rpo_cnt; ++bi)
        {
            UINT32 b = fn->rpo[bi];
            INT32 ii;
            ASSIGN_ID(fn->bbs[b].label_id);
            total += 2u; /* OpLabel */
            for (ii = fn->bbs[b].first; ii >= 0; ii = fn->insts[ii].next)
            {
                UINT32 rid = inst_res_id(m->wp.data + fn->insts[ii].w_off);
                if (rid) ASSIGN_ID(rid);
                total += fn->insts[ii].wc;
            }
        }
        /* Keep any unreachable merge/continue target referenced by a live merge inst */
        for (bi = 0; bi < fn->bb_cnt; ++bi)
        {
            if (fn->bbs[bi].rpo_idx == UINT32_MAX && (fn->bbs[bi].is_merge_target || fn->bbs[bi].is_cont_target))
            {
                /* Check if any reachable block actually references this label as merge/cont */
                UINT32 r;
                bool referenced = false;
                for (r = 0; r < fn->rpo_cnt; ++r)
                {
                    UINT32 rb = fn->rpo[r];
                    if (fn->bbs[rb].merge_bb == bi || fn->bbs[rb].cont_bb == bi) { referenced = true; break; }
                }
                if (referenced)
                {
                    ASSIGN_ID(fn->bbs[bi].label_id);
                    total += 3u; /* OpLabel (2) + OpUnreachable (1) */
                }
            }
        }
    }
#undef ASSIGN_ID

    out = HeapAlloc(GetProcessHeap(), 0, total * sizeof(UINT32));
    if (!out)
    {
        HeapFree(GetProcessHeap(), 0, id_map);
        return false;
    }

    out[pos++] = m->magic;
    out[pos++] = m->version;
    out[pos++] = m->generator;
    out[pos++] = next_id;
    out[pos++] = m->schema;

    /* Helper macro to emit one instruction with remapped IDs */
#define EMIT_INST_MAPPED(SRC, WC) do { \
        const UINT32 *_sw = (SRC); \
        UINT32 _wc = (WC), _k; \
        bool _ht, _hr; \
        inst_res_layout((UINT16)(_sw[0] & 0xffffu), &_ht, &_hr); \
        out[pos] = _sw[0]; \
        for (_k = 1; _k < _wc; ++_k) { \
            UINT32 _v = _sw[_k]; \
            bool _is_res = (_hr && ((_ht && _k == 2) || (!_ht && _k == 1))); \
            if (_is_res || is_id_operand(_sw, _wc, _k, true)) \
                _v = (_v < m->id_cap && id_map[_v]) ? id_map[_v] : _v; \
            out[pos + _k] = _v; \
        } \
        pos += _wc; \
    } while (0)

    /* Emit global sections in exact SPIR-V order: 0 (caps/entry/modes), 1 (decor), 2 (types/consts/vars) */
    for (sec = 0; sec < 3; ++sec)
    {
        for (gi = 0; gi < m->ginst_cnt; ++gi)
        {
            const struct opt_ginst *g = &m->ginsts[gi];
            if (g->dead || g->sec != sec) continue;
            EMIT_INST_MAPPED(m->wp.data + g->w_off, g->wc);
        }
    }

    /* Emit non-entry helper functions first, then entry function (matching SPIR-V convention) */
    {
        int pass;
        for (pass = 0; pass < 2; ++pass)
        {
            for (fi = 0; fi < m->fn_cnt; ++fi)
            {
                struct opt_fn *fn = &m->fns[fi];
                UINT32 p = 0, fnw[5];
                if (fn->dead) continue;
                if ((pass == 0) == fn->is_entry) continue;

                fnw[0] = (5u << 16) | OP_Function;
                fnw[1] = fn->fn_ret_type;
                fnw[2] = fn->fn_id;
                fnw[3] = fn->fn_ctrl;
                fnw[4] = fn->fn_type;
                EMIT_INST_MAPPED(fnw, 5u);

                while (p < fn->param_wc)
                {
                    UINT32 pwc = fn->param_words[p] >> 16;
                    EMIT_INST_MAPPED(fn->param_words + p, pwc);
                    p += pwc;
                }

                for (bi = 0; bi < fn->rpo_cnt; ++bi)
                {
                    UINT32 b = fn->rpo[bi];
                    UINT32 lw[2];
                    INT32 ii;
                    lw[0] = (2u << 16) | OP_Label;
                    lw[1] = fn->bbs[b].label_id;
                    EMIT_INST_MAPPED(lw, 2u);
                    for (ii = fn->bbs[b].first; ii >= 0; ii = fn->insts[ii].next)
                        EMIT_INST_MAPPED(m->wp.data + fn->insts[ii].w_off, fn->insts[ii].wc);
                }

                for (bi = 0; bi < fn->bb_cnt; ++bi)
                {
                    if (fn->bbs[bi].rpo_idx == UINT32_MAX && (fn->bbs[bi].is_merge_target || fn->bbs[bi].is_cont_target))
                    {
                        UINT32 r;
                        bool referenced = false;
                        for (r = 0; r < fn->rpo_cnt; ++r)
                        {
                            UINT32 rb = fn->rpo[r];
                            if (fn->bbs[rb].merge_bb == bi || fn->bbs[rb].cont_bb == bi) { referenced = true; break; }
                        }
                        if (referenced)
                        {
                            UINT32 lw[2];
                            lw[0] = (2u << 16) | OP_Label;
                            lw[1] = fn->bbs[bi].label_id;
                            EMIT_INST_MAPPED(lw, 2u);
                            out[pos++] = (1u << 16) | OP_Unreachable;
                        }
                    }
                }

                out[pos++] = (1u << 16) | OP_FunctionEnd;
            }
        }
    }
#undef EMIT_INST_MAPPED

    HeapFree(GetProcessHeap(), 0, id_map);
    *words_out = out;
    *wc_out = pos;
    return true;
}

/* ============================================================================
 * Shared Reads
 * ============================================================================
 *
 * The two halves of a guest wave of 64 lanes are in one host subgroup, so what
 * it reads through a descriptor is read twice, with one descriptor and two
 * coordinates. Which kind of view the descriptor holds is found out in the
 * helper function that reads, by each call, and can only come out the same.
 *
 * Make one function of such calls: its branches are taken once, and each arm
 * has the reads of all. The helper has to do nothing but read, and its branches
 * must not depend on an argument that differs. The later calls move up to the
 * first one, so their arguments have to be there and nothing between them may
 * write or order memory. Works on the words of a finished module. */

#define SHARED_READS_MAX_CALLS  8u
#define SHARED_READS_MAX_PARAMS 32u

struct read_fn
{
    UINT32 id, start, end;
    UINT32 param_cnt;
    UINT32 calls;                 /* that are left */
    bool   reads;                 /* and does nothing else */
    bool   gone;
};

/* One function for COPIES calls of another one */
struct read_group
{
    UINT32 fn;
    UINT32 differ;                /* a bit for each parameter there is one of for each call */
    UINT32 copies;
    UINT32 id, result_type;
};

struct read_call
{
    UINT32 pos, group;
    UINT32 next;                  /* call with the same result, 0 for none */
    bool   first;
};

struct shared_reads
{
    const UINT32 *w;
    UINT32 wc, body, next_id;     /* body: where the functions start */
    struct read_fn *fns;
    UINT32 fn_cnt;
    struct read_group *groups;
    UINT32 group_cnt, group_cap;
    struct read_call *calls;      /* from 1 on */
    UINT32 call_cnt;
    UINT32 *call_at;              /* of an instruction: which one of the calls it is */
    UINT32 *def;                  /* where an id is defined */
    UINT32 *copy_id;              /* in the function being copied: the first of its ids in the copy */
    UINT8  *differs;              /* and whether there is one for each call */
    struct word_pool types, decorations, code;
    bool failed;
};

static void sr_put(struct shared_reads *s, struct word_pool *p, const UINT32 *w, UINT32 wc)
{
    if (wp_alloc(p, w, wc) == UINT32_MAX) s->failed = true;
}

/* Instructions that calculate or read, and can as well do it somewhat earlier or for several calls */
static bool is_read_or_pure_op(UINT32 op)
{
    return op == OP_Undef || op == OP_ExtInst || op == OP_Load || op == OP_AccessChain || op == OP_ArrayLength
            || (op >= OP_VectorExtractDynamic && op <= OP_CopyObject)
            || (op >= OP_SampledImage && op <= OP_ImageRead)
            || (op >= OP_Image && op <= OP_ImageQuerySamples)
            || (op >= OP_ConvertFToU && op <= OP_BitCount) || (op >= OP_DPdx && op <= OP_FwidthCoarse)
            || op == OP_Phi;
}

static struct read_fn *sr_function(const struct shared_reads *s, UINT32 id)
{
    UINT32 i;

    for (i = 0; i < s->fn_cnt; ++i) if (s->fns[i].id == id) return &s->fns[i];
    return NULL;
}

/* Finds what there is one of for each call when the arguments in DIFFER are not the same. False if a branch is. */
static bool sr_spread(struct shared_reads *s, const struct read_fn *f, UINT32 differ)
{
    UINT32 pos, wc, k, id, n = 0;

    for (pos = f->start; pos < f->end; pos += wc)
    {
        const UINT32 *w = s->w + pos;
        UINT16 op = w[0] & 0xffffu;
        bool d = false;

        wc = w[0] >> 16;
        if (op == OP_Function || op == OP_Label) continue;
        if (op == OP_FunctionParameter) d = (differ >> n++) & 1u;
        else for (k = 1; k < wc && !d; ++k) d = is_id_operand(w, wc, k, false) && s->differs[w[k]];
        if ((id = inst_res_id(w))) s->differs[id] = d;
        else if (d && op != OP_ReturnValue) return false;
    }
    return true;
}

/* A type of the new functions, which there must not be twice */
static UINT32 sr_type(struct shared_reads *s, UINT32 *type, UINT32 wc)
{
    UINT32 pos;

    type[0] |= wc << 16;
    for (pos = 0; pos < s->types.count; pos += s->types.data[pos] >> 16)
        if (s->types.data[pos] == type[0] && !memcmp(s->types.data + pos + 2, type + 2, (wc - 2) * sizeof(*type)))
            return s->types.data[pos + 1];
    type[1] = s->next_id++;
    sr_put(s, &s->types, type, wc);
    return type[1];
}

static void sr_copy_function(struct shared_reads *s, struct read_group *g)
{
    UINT32 type[3 + SHARED_READS_MAX_PARAMS * SHARED_READS_MAX_CALLS], out[3 + SHARED_READS_MAX_CALLS];
    const struct read_fn *f = &s->fns[g->fn];
    const UINT32 *head = s->w + f->start, *fn_type = s->w + s->def[head[4]];
    UINT32 pos, wc, i, k, c, n = 3, id, new_type;

    sr_spread(s, f, g->differ);
    type[0] = OP_TypeStruct;
    for (c = 0; c < g->copies; ++c) type[2 + c] = head[1];
    g->result_type = sr_type(s, type, 2 + g->copies);
    type[0] = OP_TypeFunction;
    type[2] = g->result_type;
    for (i = 0; i < f->param_cnt; ++i)
        for (c = 0; c < ((g->differ >> i) & 1u ? g->copies : 1u); ++c) type[n++] = fn_type[3 + i];
    new_type = sr_type(s, type, n);
    g->id = s->next_id++;

    for (pos = f->start; pos < f->end; pos += s->w[pos] >> 16)
    {
        if (pos == f->start || !(id = inst_res_id(s->w + pos))) continue;
        s->copy_id[id] = s->next_id;
        s->next_id += s->differs[id] ? g->copies : 1u;
    }
    for (pos = f->start; pos < f->end; pos += wc)
    {
        const UINT32 *w = s->w + pos;
        UINT16 op = w[0] & 0xffffu;
        UINT32 res = inst_res_id(w), at;

        wc = w[0] >> 16;
        if (op == OP_Function)
        {
            out[0] = w[0];
            out[1] = g->result_type;
            out[2] = g->id;
            out[3] = 0; /* no wish about inlining */
            out[4] = new_type;
            sr_put(s, &s->code, out, 5);
            continue;
        }
        if (op == OP_ReturnValue)
        {
            out[0] = ((3u + g->copies) << 16) | OP_CompositeConstruct;
            out[1] = g->result_type;
            out[2] = s->next_id++;
            for (c = 0; c < g->copies; ++c)
                out[3 + c] = s->copy_id[w[1]] ? s->copy_id[w[1]] + (s->differs[w[1]] ? c : 0u) : w[1];
            sr_put(s, &s->code, out, 3 + g->copies);
            out[0] = w[0];
            out[1] = s->next_id - 1u;
            sr_put(s, &s->code, out, 2);
            continue;
        }
        for (c = 0; c < (res && s->differs[res] ? g->copies : 1u); ++c)
        {
            at = s->code.count;
            sr_put(s, &s->code, w, wc);
            if (s->failed) return;
            for (k = 1; k < wc; ++k)
            {
                bool is_res = res && k == (inst_res_type(w) ? 2u : 1u);
                if ((is_res || is_id_operand(w, wc, k, false)) && s->copy_id[w[k]])
                    s->code.data[at + k] = s->copy_id[w[k]] + (s->differs[w[k]] ? c : 0u);
            }
        }
    }
    for (pos = 5; pos < s->body; pos += wc)
    {
        const UINT32 *w = s->w + pos;

        wc = w[0] >> 16;
        if ((w[0] & 0xffffu) != OP_Decorate || s->def[w[1]] <= f->start || s->def[w[1]] >= f->end) continue;
        for (c = 0; c < (s->differs[w[1]] ? g->copies : 1u); ++c)
        {
            UINT32 at = s->decorations.count;
            sr_put(s, &s->decorations, w, wc);
            if (s->failed) return;
            s->decorations.data[at + 1] = s->copy_id[w[1]] + c;
        }
    }
    /* The ids of other functions are not in there. */
    for (pos = f->start; pos < f->end; pos += s->w[pos] >> 16)
        if ((id = inst_res_id(s->w + pos))) s->copy_id[id] = 0;
}

static UINT32 sr_group(struct shared_reads *s, UINT32 fn, UINT32 differ, UINT32 copies)
{
    struct read_group *g;
    UINT32 i;

    for (i = 0; i < s->group_cnt; ++i)
        if (s->groups[i].fn == fn && s->groups[i].differ == differ && s->groups[i].copies == copies) return i;
    if (s->group_cnt == s->group_cap)
    {
        UINT32 cap = s->group_cap ? s->group_cap * 2u : 16u;
        g = s->groups ? HeapReAlloc(GetProcessHeap(), 0, s->groups, cap * sizeof(*g))
                      : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*g));
        if (!g) { s->failed = true; return 0; }
        s->groups = g;
        s->group_cap = cap;
    }
    g = &s->groups[s->group_cnt];
    memset(g, 0, sizeof(*g));
    g->fn = fn;
    g->differ = differ;
    g->copies = copies;
    sr_copy_function(s, g);
    return s->group_cnt++;
}

/* Finds the calls that can be one with the call at POS, in its block, and takes them. */
static void sr_collect(struct shared_reads *s, UINT32 pos, UINT32 max_calls)
{
    const UINT32 *w = s->w + pos;
    struct read_fn *f = sr_function(s, w[3]);
    UINT32 found[SHARED_READS_MAX_CALLS], n = 1, differ = 0, at, i, k, group;

    if (!f || !f->reads || !f->param_cnt || f->param_cnt > SHARED_READS_MAX_PARAMS || f->param_cnt + 4u != w[0] >> 16) return;
    found[0] = pos;
    for (at = pos + (w[0] >> 16); at < s->wc && n < max_calls; at += s->w[at] >> 16)
    {
        const UINT32 *o = s->w + at;
        UINT32 op = o[0] & 0xffffu, more = differ;

        if (op != OP_FunctionCall)
        {
            /* Votes and shuffles don't touch memory. */
            if (is_read_or_pure_op(op) || is_group_vote_op(op)
                    || (op >= OP_GroupNonUniformAll && op <= OP_GroupNonUniformQuadSwap)) continue;
            break; /* the end of the block, or something that writes or orders */
        }
        if (o[3] != w[3])
        {
            const struct read_fn *other = sr_function(s, o[3]);
            if (other && other->reads) continue;
            break;
        }
        if (s->call_at[at]) continue;
        for (k = 0; k < f->param_cnt; ++k)
        {
            if (s->def[o[4 + k]] >= pos) break;
            if (o[4 + k] != w[4 + k]) more |= 1u << k;
        }
        if (k < f->param_cnt || !more || !sr_spread(s, f, more)) continue;
        differ = more;
        found[n++] = at;
    }
    if (n < 2) return;
    group = sr_group(s, f - s->fns, differ, n);
    if (s->failed) return;
    f->calls -= n;
    for (i = 0; i < n; ++i)
    {
        struct read_call *c = &s->calls[++s->call_cnt];
        c->pos = found[i];
        c->group = group;
        c->first = !i;
        c->next = i + 1u < n ? s->call_cnt + 1u : 0u;
        s->call_at[found[i]] = s->call_cnt;
    }
}

/* The one call for C and those after it, and its results under the names they had */
static void sr_emit_call(struct shared_reads *s, struct word_pool *out, UINT32 c)
{
    const struct read_group *g = &s->groups[s->calls[c].group];
    const UINT32 *w = s->w + s->calls[c].pos;
    UINT32 head[4], extract[5], at = out->count, k, i, n = 0;

    head[0] = OP_FunctionCall;
    head[1] = g->result_type;
    head[2] = s->next_id++;
    head[3] = g->id;
    sr_put(s, out, head, 4);
    for (k = 0; k < s->fns[g->fn].param_cnt; ++k)
        for (i = c; i; i = (g->differ >> k) & 1u ? s->calls[i].next : 0u) sr_put(s, out, s->w + s->calls[i].pos + 4 + k, 1);
    if (s->failed) return;
    out->data[at] |= (out->count - at) << 16;
    extract[0] = (5u << 16) | OP_CompositeExtract;
    extract[1] = w[1];
    extract[3] = head[2];
    for (i = c; i; i = s->calls[i].next)
    {
        extract[2] = s->w[s->calls[i].pos + 2];
        extract[4] = n++;
        sr_put(s, out, extract, 5);
    }
}

/* Leaves the module as it is if there is nothing to share, or no memory. */
static void mod_share_reads(UINT32 **words_inout, UINT32 *wc_inout, UINT32 max_calls)
{
    struct shared_reads s = {0};
    struct word_pool out = {0};
    UINT32 pos, wc, id, fn_cap = 0, calls = 0, decor_end = 0, bound, i;
    struct read_fn *f = NULL;

    s.w = *words_inout;
    s.wc = *wc_inout;
    if (max_calls > SHARED_READS_MAX_CALLS) max_calls = SHARED_READS_MAX_CALLS;
    if (s.wc < 5u || max_calls < 2u) return;
    bound = s.next_id = s.w[3];
    for (pos = 5; pos < s.wc; pos += wc)
    {
        UINT32 op = s.w[pos] & 0xffffu;
        wc = s.w[pos] >> 16;
        if (!wc || wc > s.wc - pos) return;
        if (op == OP_Function) { if (!fn_cap++) s.body = pos; }
        else if (op == OP_FunctionCall) calls++;
        else if (op == OP_Decorate || op == OP_MemberDecorate) decor_end = pos + wc;
    }
    if (calls < 2u) return;

    s.fns = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, fn_cap * sizeof(*s.fns));
    s.calls = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (calls + 1u) * sizeof(*s.calls));
    s.call_at = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, s.wc * sizeof(*s.call_at));
    s.def = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bound * sizeof(*s.def));
    s.copy_id = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bound * sizeof(*s.copy_id));
    s.differs = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bound);
    if (!s.fns || !s.calls || !s.call_at || !s.def || !s.copy_id || !s.differs) goto done;

    for (pos = 5; pos < s.wc; pos += s.w[pos] >> 16)
    {
        const UINT32 *w = s.w + pos;
        UINT32 op = w[0] & 0xffffu;

        if ((id = inst_res_id(w)))
        {
            if (id >= bound) goto done;
            s.def[id] = pos;
        }
        if (pos < s.body) continue;
        if (op == OP_Function)
        {
            f = &s.fns[s.fn_cnt++];
            f->id = w[2];
            f->start = pos;
            f->reads = true;
        }
        else if (op == OP_FunctionParameter) f->param_cnt++;
        else if (op == OP_FunctionEnd) f->end = pos + 1u;
        /* No loops: then what an instruction uses is always before it. */
        else if (op != OP_Label && op != OP_SelectionMerge && op != OP_Unreachable && op != OP_ReturnValue
                && op != OP_Branch && op != OP_BranchConditional && op != OP_Switch && !is_read_or_pure_op(op))
            f->reads = false;
    }
    for (pos = s.body; pos < s.wc; pos += s.w[pos] >> 16)
        if ((s.w[pos] & 0xffffu) == OP_FunctionCall && (f = sr_function(&s, s.w[pos + 3]))) f->calls++;

    for (pos = s.body; pos < s.wc && !s.failed; pos += s.w[pos] >> 16)
        if ((s.w[pos] & 0xffffu) == OP_FunctionCall && !s.call_at[pos]) sr_collect(&s, pos, max_calls);
    if (s.failed || !s.call_cnt) goto done;

    /* A helper that nothing calls any more goes, with what decorates its ids. */
    for (i = 0; i < s.fn_cnt; ++i) s.fns[i].gone = s.fns[i].reads && !s.fns[i].calls && s.fns[i].param_cnt;
    sr_put(&s, &out, s.w, 5);
    for (pos = 5; pos < s.wc && !s.failed; pos += wc)
    {
        const UINT32 *w = s.w + pos;
        UINT32 op = w[0] & 0xffffu;

        wc = w[0] >> 16;
        if (pos == s.body)
        {
            if (s.types.count) sr_put(&s, &out, s.types.data, s.types.count);
            if (s.code.count) sr_put(&s, &out, s.code.data, s.code.count);
        }
        if (op == OP_Function && (f = sr_function(&s, w[2])) && f->gone)
        {
            wc = f->end - pos;
            continue;
        }
        if (s.call_at[pos])
        {
            if (s.calls[s.call_at[pos]].first) sr_emit_call(&s, &out, s.call_at[pos]);
            continue;
        }
        if (op == OP_Decorate)
        {
            for (i = 0; i < s.fn_cnt; ++i)
                if (s.fns[i].gone && s.def[w[1]] > s.fns[i].start && s.def[w[1]] < s.fns[i].end) break;
            if (i == s.fn_cnt) sr_put(&s, &out, w, wc);
        }
        else sr_put(&s, &out, w, wc);
        if (pos + wc == decor_end && s.decorations.count) sr_put(&s, &out, s.decorations.data, s.decorations.count);
    }
    if (s.failed) goto done;
    out.data[3] = s.next_id;
    HeapFree(GetProcessHeap(), 0, *words_inout);
    *words_inout = out.data;
    *wc_inout = out.count;
    out.data = NULL;

done:
    HeapFree(GetProcessHeap(), 0, out.data);
    HeapFree(GetProcessHeap(), 0, s.types.data);
    HeapFree(GetProcessHeap(), 0, s.decorations.data);
    HeapFree(GetProcessHeap(), 0, s.code.data);
    HeapFree(GetProcessHeap(), 0, s.groups);
    HeapFree(GetProcessHeap(), 0, s.fns);
    HeapFree(GetProcessHeap(), 0, s.calls);
    HeapFree(GetProcessHeap(), 0, s.call_at);
    HeapFree(GetProcessHeap(), 0, s.def);
    HeapFree(GetProcessHeap(), 0, s.copy_id);
    HeapFree(GetProcessHeap(), 0, s.differs);
}

/* ============================================================================
 * Public Entry Point
 * ============================================================================ */

/* Helper: returns true if an instruction produces a wave-uniform value whenever all its
 * operand IDs (from first_op..wc-1) are wave-uniform. */
static bool is_wave_uniform_pure_op(UINT16 op)
{
    switch (op)
    {
    case OP_VectorExtractDynamic:
    case OP_VectorShuffle:
    case OP_CompositeConstruct:
    case OP_CompositeExtract:
    case OP_CompositeInsert:
    case OP_CopyObject:
    case OP_ConvertFToU: case OP_ConvertFToS: case OP_ConvertSToF: case OP_ConvertUToF:
    case OP_UConvert: case OP_SConvert: case OP_FConvert: case OP_Bitcast:
    case OP_SNegate: case OP_FNegate:
    case OP_IAdd: case OP_FAdd: case OP_ISub: case OP_FSub:
    case OP_IMul: case OP_FMul: case OP_UDiv: case OP_SDiv: case OP_FDiv:
    case OP_UMod: case OP_FRem: case OP_FMod:
    case OP_IAddCarry: case OP_ISubBorrow: case OP_UMulExtended: case OP_SMulExtended:
    case OP_IsNan: case OP_IsInf:
    case OP_LogicalEqual: case OP_LogicalNotEqual: case OP_LogicalOr: case OP_LogicalAnd: case OP_LogicalNot:
    case OP_Select:
    case OP_IEqual: case OP_INotEqual:
    case OP_UGreaterThan: case OP_SGreaterThan: case OP_UGreaterThanEqual: case OP_SGreaterThanEqual:
    case OP_ULessThan: case OP_SLessThan: case OP_ULessThanEqual: case OP_SLessThanEqual:
    case OP_FOrdEqual: case OP_FUnordEqual: case OP_FOrdNotEqual: case OP_FUnordNotEqual:
    case OP_FOrdLessThan: case OP_FUnordLessThan: case OP_FOrdGreaterThan: case OP_FUnordGreaterThan:
    case OP_FOrdLessThanEqual: case OP_FUnordLessThanEqual: case OP_FOrdGreaterThanEqual: case OP_FUnordGreaterThanEqual:
    case OP_ShiftRightLogical: case OP_ShiftRightArithmetic: case OP_ShiftLeftLogical:
    case OP_BitwiseOr: case OP_BitwiseXor: case OP_BitwiseAnd: case OP_Not:
    case OP_BitFieldInsert: case OP_BitFieldSExtract: case OP_BitFieldUExtract:
    case OP_BitReverse: case OP_BitCount:
        return true;
    default:
        return false;
    }
}

static bool id_is_uniform(const struct spv_mod *m, UINT32 id)
{
    return id < m->id_cap && (m->id_flags[id] & (IDF_CONST_U32 | IDF_CONST_I32 | IDF_CONST_F32
            | IDF_CONST_BOOL | IDF_SPEC_CONST | IDF_UNDEF | IDF_WAVE_UNIFORM)) != 0;
}

static bool var_is_desc_array_storage(const struct spv_mod *m, UINT32 var_id)
{
    INT32 gi;
    UINT32 sc;
    if (var_id >= m->id_cap || (gi = m->id_gdef[var_id]) < 0) return false;
    if (m->ginsts[gi].op != OP_Variable || m->ginsts[gi].wc < 4u) return false;
    sc = m->wp.data[m->ginsts[gi].w_off + 3];
    return sc == SC_StorageBuffer || sc == SC_Uniform || sc == SC_UniformConstant;
}

/* Strip redundant NonUniform decorations revealed by mem2reg/const-fold AND SSA wave-uniformity:
 * 1. Propagate IDF_WAVE_UNIFORM from constants, PushConstants, uniform BuiltIns, subgroup
 *    broadcasts/votes, pure ops, pure helper calls (e.g. translate_heap_idx), and immutable loads.
 * 2. Any ID itself marked IDF_WAVE_UNIFORM needs no NonUniform decoration.
 * 3. Any descriptor-array OpAccessChain whose descriptor index (w[4]) is IDF_WAVE_UNIFORM needs
 *    no NonUniform decoration even when buffer element offsets (w[6]) vary per lane.
 * 4. OpLoad / OpSampledImage inheriting from non-NonUniform operands clear NonUniform.
 * Clearing IDF_NONUNIFORM removes NVIDIA Ada waterfall loops and unblocks fn_licm hoisting. */
static void mod_strip_const_nonuniform(struct spv_mod *m, bool *changed_out)
{
    UINT32 fi, bi, gi, pass;
    bool cleared_any = false, u_changed;

    /* Clear transient IDF_WAVE_UNIFORM before recomputing from current SSA graph */
    for (gi = 0; gi < m->id_cap; ++gi)
        m->id_flags[gi] &= ~IDF_WAVE_UNIFORM;

    /* Phase A: Seed global wave-uniform constants and immutable global variables */
    for (gi = 0; gi < m->ginst_cnt; ++gi)
    {
        const struct opt_ginst *g = &m->ginsts[gi];
        const UINT32 *w;
        UINT32 rid;
        if (g->dead) continue;
        w = m->wp.data + g->w_off;
        if (g->op == OP_Constant || g->op == OP_ConstantTrue || g->op == OP_ConstantFalse
                || g->op == OP_ConstantComposite || g->op == OP_ConstantNull
                || g->op == OP_SpecConstant || g->op == OP_SpecConstantTrue
                || g->op == OP_SpecConstantFalse || g->op == OP_SpecConstantComposite
                || g->op == OP_Undef)
        {
            rid = (g->wc >= 3u) ? w[2] : 0u;
            if (rid && rid < m->id_cap) m->id_flags[rid] |= IDF_WAVE_UNIFORM;
        }
        else if (g->op == OP_Variable && g->wc >= 4u)
        {
            UINT32 vid = w[2], sc = w[3];
            if (vid < m->id_cap)
            {
                if (sc == SC_PushConstant || sc == SC_Uniform || sc == SC_UniformConstant
                        || (sc == SC_StorageBuffer && (m->id_flags[vid] & IDF_NONWRITABLE_SSBO))
                        || (sc == SC_Input && (m->id_flags[vid] & IDF_UNIFORM_BUILTIN)))
                    m->id_flags[vid] |= IDF_WAVE_UNIFORM;
            }
        }
    }

    /* Phase B: Fixed-point SSA wave-uniformity propagation across all functions */
    for (pass = 0; pass < 6u; ++pass)
    {
        u_changed = false;

        /* Propagate uniform arguments into non-entry helper parameters if EVERY live call site passes uniform */
        for (fi = 0; fi < m->fn_cnt; ++fi)
        {
            struct opt_fn *callee = &m->fns[fi];
            UINT32 p_idx, p_word_off, n_calls = 0;
            UINT32 all_u_mask = 0;
            if (callee->dead || callee->is_entry || !callee->param_cnt || callee->param_cnt > 16u) continue;
            all_u_mask = (1u << callee->param_cnt) - 1u;
            for (gi = 0; gi < m->fn_cnt && all_u_mask; ++gi)
            {
                struct opt_fn *caller = &m->fns[gi];
                if (caller->dead) continue;
                for (bi = 0; bi < caller->rpo_cnt && all_u_mask; ++bi)
                {
                    INT32 ii;
                    for (ii = caller->bbs[caller->rpo[bi]].first; ii >= 0 && all_u_mask; ii = caller->insts[ii].next)
                    {
                        const struct opt_inst *in = &caller->insts[ii];
                        const UINT32 *w = m->wp.data + in->w_off;
                        if (in->op != OP_FunctionCall || in->wc < 4u || w[3] != callee->fn_id) continue;
                        n_calls++;
                        for (p_idx = 0; p_idx < callee->param_cnt; ++p_idx)
                        {
                            if (4u + p_idx >= in->wc || !id_is_uniform(m, w[4u + p_idx]))
                                all_u_mask &= ~(1u << p_idx);
                        }
                    }
                }
            }
            if (!n_calls || !all_u_mask) continue;
            for (p_idx = 0, p_word_off = 0; p_idx < callee->param_cnt && p_word_off + 2u < callee->param_wc; ++p_idx)
            {
                UINT32 pwc = callee->param_words[p_word_off] >> 16;
                UINT32 pid = callee->param_words[p_word_off + 2u];
                if ((all_u_mask & (1u << p_idx)) && pid < m->id_cap && !(m->id_flags[pid] & IDF_WAVE_UNIFORM))
                {
                    m->id_flags[pid] |= IDF_WAVE_UNIFORM;
                    u_changed = true;
                }
                if (!pwc) break;
                p_word_off += pwc;
            }
        }

        /* Propagate within each function body using optimistic (greatest fixed-point)
         * divergence analysis so uniform loop-carried indices and reconvergent
         * OpSelectionMerge blocks (e.g. after per-lane if(exec) guards) stay uniform. */
        for (fi = 0; fi < m->fn_cnt; ++fi)
        {
            struct opt_fn *fn = &m->fns[fi];
            UINT8 *is_div = NULL, *bb_div = NULL, *phi_div = NULL;
            UINT32 *merge_hdr = NULL;
            bool d_changed;
            UINT32 d_iter;
            if (fn->dead || !fn->rpo_cnt) continue;
            is_div = HeapAlloc(GetProcessHeap(), 0, m->id_cap);
            bb_div = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, fn->bb_cnt);
            phi_div = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, fn->bb_cnt);
            merge_hdr = HeapAlloc(GetProcessHeap(), 0, fn->bb_cnt * sizeof(UINT32));
            if (!is_div || !bb_div || !phi_div || !merge_hdr)
            {
                HeapFree(GetProcessHeap(), 0, is_div);
                HeapFree(GetProcessHeap(), 0, bb_div);
                HeapFree(GetProcessHeap(), 0, phi_div);
                HeapFree(GetProcessHeap(), 0, merge_hdr);
                continue;
            }
            /* Default all IDs to divergent, then optimistically clear globals/uniforms
             * and uniform-capable instructions defined inside this function. */
            memset(is_div, 1, m->id_cap);
            for (gi = 0; gi < m->id_cap; ++gi)
                if (id_is_uniform(m, gi)) is_div[gi] = 0u;
            for (bi = 0; bi < fn->bb_cnt; ++bi)
                merge_hdr[bi] = UINT32_MAX;
            for (bi = 0; bi < fn->rpo_cnt; ++bi)
            {
                UINT32 cur_bb = fn->rpo[bi];
                UINT32 mb = fn->bbs[cur_bb].merge_bb;
                INT32 ii;
                if (mb < fn->bb_cnt && bb_dominates(fn, cur_bb, mb))
                {
                    if (merge_hdr[mb] == UINT32_MAX) merge_hdr[mb] = cur_bb;
                    else merge_hdr[mb] = UINT32_MAX - 1u; /* non-unique */
                }
                for (ii = fn->bbs[cur_bb].first; ii >= 0; ii = fn->insts[ii].next)
                {
                    const struct opt_inst *in = &fn->insts[ii];
                    const UINT32 *w = m->wp.data + in->w_off;
                    UINT16 op = in->op;
                    UINT32 rid;
                    bool capable = false;

                    if (in->wc < 3u) continue;
                    rid = inst_res_id(w);
                    if (!rid || rid >= m->id_cap) continue;
                    if (op == OP_SubgroupAllKHR || op == OP_SubgroupAnyKHR)
                    {
                        capable = true; /* Voted value is wave-uniform across the subgroup. */
                    }
                    else if (op == OP_GroupNonUniformBroadcastFirst || op == OP_GroupNonUniformBroadcast
                            || op == OP_GroupNonUniformAll || op == OP_GroupNonUniformAny
                            || op == OP_GroupNonUniformBallot
                            || (op == OP_GroupNonUniformShuffle && in->wc >= 6u))
                    {
                        if (in->wc >= 4u && w[3] < m->id_cap && (m->id_flags[w[3]] & IDF_CONST_U32))
                        {
                            UINT32 sc = m->id_const_val[w[3]];
                            if (sc == 2u /* Workgroup */ || sc == 3u /* Subgroup */) capable = true;
                        }
                    }
                    else if (op == OP_GroupNonUniformBallotBitExtract || op == OP_GroupNonUniformBallotBitCount
                            || op == OP_GroupNonUniformBallotFindLSB || op == OP_GroupNonUniformBallotFindMSB)
                    {
                        capable = true;
                    }
                    else if (is_wave_uniform_pure_op(op))
                        capable = true;
                    else if (op == OP_ExtInst && in->wc >= 6u && w[3] == m->glsl_ext_id)
                        capable = true;
                    else if (op == OP_AccessChain && in->wc >= 5u)
                        capable = true;
                    else if (op == OP_Load && in->wc >= 4u)
                    {
                        UINT32 ptr = w[3], base = ptr;
                        INT32 pfn = (ptr < m->id_cap) ? m->id_fdef_fn[ptr] : -1;
                        INT32 pii = (ptr < m->id_cap) ? m->id_fdef_inst[ptr] : -1;
                        if (pfn == (INT32)fi && pii >= 0 && fn->insts[pii].op == OP_AccessChain)
                            base = m->wp.data[fn->insts[pii].w_off + 3];
                        if (ptr < m->id_cap && (m->id_flags[ptr] & IDF_PURE_META_IMG))
                            capable = true;
                        else if (base < m->id_cap && m->id_gdef[base] >= 0)
                        {
                            const struct opt_ginst *bg = &m->ginsts[m->id_gdef[base]];
                            if (bg->op == OP_Variable && bg->wc >= 4u)
                            {
                                UINT32 bsc = m->wp.data[bg->w_off + 3];
                                if (bsc == SC_PushConstant || bsc == SC_Uniform || bsc == SC_UniformConstant
                                        || (bsc == SC_Input && (m->id_flags[base] & IDF_UNIFORM_BUILTIN))
                                        || (bsc == SC_StorageBuffer && (m->id_flags[base] & IDF_NONWRITABLE_SSBO) && !fn->has_mem_write))
                                    capable = true;
                            }
                        }
                    }
                    else if (op == OP_ImageFetch && in->wc >= 5u)
                    {
                        capable = true;
                    }
                    else if (op == OP_FunctionCall && in->wc >= 4u)
                    {
                        if (w[3] < m->id_cap && (m->id_flags[w[3]] & IDF_PURE_FN)) capable = true;
                    }
                    else if (op == OP_Phi && in->wc >= 5u)
                        capable = true;

                    if (capable) is_div[rid] = 0u;
                }
            }

            /* Monotone 0 -> 1 divergence propagation */
            for (d_iter = 0; d_iter < 64u; ++d_iter)
            {
                d_changed = false;
                for (bi = 0; bi < fn->rpo_cnt; ++bi)
                {
                    UINT32 cur_bb = fn->rpo[bi];
                    INT32 term = fn->bbs[cur_bb].last;
                    bool term_div = false;
                    UINT32 sk;
                    INT32 ii;

                    if (term >= 0)
                    {
                        UINT16 top = fn->insts[term].op;
                        const UINT32 *tw = m->wp.data + fn->insts[term].w_off;
                        if ((top == OP_BranchConditional || top == OP_Switch) && fn->insts[term].wc >= 2u)
                        {
                            if (tw[1] >= m->id_cap || is_div[tw[1]]) term_div = true;
                        }
                    }
                    if (bb_div[cur_bb] || term_div)
                    {
                        for (sk = 0; sk < fn->bbs[cur_bb].succ_cnt; ++sk)
                        {
                            UINT32 s = fn->succs[fn->bbs[cur_bb].succ_off + sk];
                            UINT32 mh;
                            if (s >= fn->bb_cnt) continue;
                            if (!phi_div[s]) { phi_div[s] = 1u; d_changed = true; }
                            mh = merge_hdr[s];
                            /* If a divergent branch exits a loop directly to its merge block,
                             * taint the loop header too so remaining iterations aren't assumed uniform. */
                            if (mh < fn->bb_cnt && fn->bbs[mh].is_loop_hdr)
                            {
                                if (!bb_div[mh]) { bb_div[mh] = 1u; d_changed = true; }
                                if (!phi_div[mh]) { phi_div[mh] = 1u; d_changed = true; }
                            }
                            /* Reconverge only at a unique dominating non-loop OpSelectionMerge
                             * header that is itself wave-uniform and actually merges >= 2 paths. */
                            if (!(mh < fn->bb_cnt && !fn->bbs[mh].is_loop_hdr
                                    && !bb_div[mh] && fn->bbs[s].pred_cnt >= 2u))
                            {
                                if (!bb_div[s]) { bb_div[s] = 1u; d_changed = true; }
                            }
                        }
                    }

                    for (ii = fn->bbs[cur_bb].first; ii >= 0; ii = fn->insts[ii].next)
                    {
                        const struct opt_inst *in = &fn->insts[ii];
                        const UINT32 *w = m->wp.data + in->w_off;
                        UINT16 op = in->op;
                        UINT32 rid, k;
                        bool now_div = false;

                        if (in->wc < 3u) continue;
                        rid = inst_res_id(w);
                        if (!rid || rid >= m->id_cap || is_div[rid]) continue;

                        if (op == OP_GroupNonUniformBroadcastFirst || op == OP_GroupNonUniformBroadcast
                                || is_group_vote_op(op)
                                || op == OP_GroupNonUniformBallot)
                        {
                            if (bb_div[cur_bb]) now_div = true;
                        }
                        else if (op == OP_GroupNonUniformShuffle)
                        {
                            /* Uniform iff executed uniformly and all lanes read the same uniform lane index w[5] */
                            if (bb_div[cur_bb] || in->wc < 6u || w[5] >= m->id_cap || is_div[w[5]])
                                now_div = true;
                        }
                        else if (op == OP_GroupNonUniformBallotBitExtract || op == OP_GroupNonUniformBallotFindLSB
                                || op == OP_GroupNonUniformBallotFindMSB)
                        {
                            for (k = 4u; k < in->wc; ++k)
                                if (w[k] >= m->id_cap || is_div[w[k]]) { now_div = true; break; }
                        }
                        else if (op == OP_GroupNonUniformBallotBitCount)
                        {
                            /* w[3]=scope, w[4]=GroupOperation literal, w[5]=ballot value */
                            if (in->wc < 6u || w[5] >= m->id_cap || is_div[w[5]]) now_div = true;
                        }
                        else if (is_wave_uniform_pure_op(op))
                        {
                            UINT32 end_op = in->wc;
                            if (op == OP_CompositeExtract || op == OP_VectorShuffle)
                                end_op = (op == OP_VectorShuffle) ? 5u : 4u;
                            else if (op == OP_CompositeInsert)
                                end_op = 5u;
                            if (end_op > in->wc) now_div = true;
                            for (k = 3u; k < end_op && !now_div; ++k)
                                if (w[k] >= m->id_cap || is_div[w[k]]) now_div = true;
                        }
                        else if (op == OP_ExtInst)
                        {
                            for (k = 5u; k < in->wc; ++k)
                                if (w[k] >= m->id_cap || is_div[w[k]]) { now_div = true; break; }
                        }
                        else if (op == OP_AccessChain)
                        {
                            for (k = 3u; k < in->wc; ++k)
                                if (w[k] >= m->id_cap || is_div[w[k]]) { now_div = true; break; }
                        }
                        else if (op == OP_Load)
                        {
                            if (w[3] >= m->id_cap || is_div[w[3]]) now_div = true;
                        }
                        else if (op == OP_ImageFetch)
                        {
                            /* Uniform iff executed uniformly with uniform image handle w[3],
                             * uniform coordinate w[4], and uniform optional image operands w[6..]. */
                            if (bb_div[cur_bb] || w[3] >= m->id_cap || is_div[w[3]]
                                    || w[4] >= m->id_cap || is_div[w[4]])
                                now_div = true;
                            for (k = 6u; k < in->wc && !now_div; ++k)
                                if (w[k] >= m->id_cap || is_div[w[k]]) now_div = true;
                        }
                        else if (op == OP_FunctionCall)
                        {
                            for (k = 4u; k < in->wc; ++k)
                                if (w[k] >= m->id_cap || is_div[w[k]]) { now_div = true; break; }
                        }
                        else if (op == OP_Phi)
                        {
                            UINT32 first_v = w[3];
                            if (phi_div[cur_bb])
                            {
                                if (first_v >= m->id_cap || is_div[first_v]) now_div = true;
                                else
                                {
                                    for (k = 5u; k + 1u < in->wc; k += 2u)
                                        if (w[k] != first_v) { now_div = true; break; }
                                }
                            }
                            else
                            {
                                for (k = 3u; k + 1u < in->wc; k += 2u)
                                    if (w[k] >= m->id_cap || is_div[w[k]]) { now_div = true; break; }
                            }
                        }

                        if (now_div)
                        {
                            is_div[rid] = 1u;
                            d_changed = true;
                        }
                    }
                }
                if (!d_changed) break;
            }
            /* Only commit results if divergence fixed point actually converged! */
            if (!d_changed)
            {
                for (bi = 0; bi < fn->rpo_cnt; ++bi)
                {
                    INT32 ii;
                    for (ii = fn->bbs[fn->rpo[bi]].first; ii >= 0; ii = fn->insts[ii].next)
                    {
                        const struct opt_inst *in = &fn->insts[ii];
                        UINT32 rid;
                        if (in->wc < 3u) continue;
                        rid = inst_res_id(m->wp.data + in->w_off);
                        if (rid && rid < m->id_cap && !is_div[rid] && !(m->id_flags[rid] & IDF_WAVE_UNIFORM))
                        {
                            m->id_flags[rid] |= IDF_WAVE_UNIFORM;
                            u_changed = true;
                        }
                    }
                }
            }
            HeapFree(GetProcessHeap(), 0, is_div);
            HeapFree(GetProcessHeap(), 0, bb_div);
            HeapFree(GetProcessHeap(), 0, phi_div);
            HeapFree(GetProcessHeap(), 0, merge_hdr);
        }
        if (!u_changed) break;
    }

    /* Phase C: Strip NonUniform on wave-uniform IDs, uniform descriptor-array AccessChains,
     * and downstream OpLoad / OpSampledImage */
    for (gi = 0; gi < m->id_cap; ++gi)
    {
        if ((m->id_flags[gi] & (IDF_NONUNIFORM | IDF_WAVE_UNIFORM)) == (IDF_NONUNIFORM | IDF_WAVE_UNIFORM))
        {
            m->id_flags[gi] &= ~IDF_NONUNIFORM;
            cleared_any = true;
        }
    }

    for (fi = 0; fi < m->fn_cnt; ++fi)
    {
        struct opt_fn *fn = &m->fns[fi];
        if (fn->dead) continue;
        for (bi = 0; bi < fn->rpo_cnt; ++bi)
        {
            INT32 ii;
            for (ii = fn->bbs[fn->rpo[bi]].first; ii >= 0; ii = fn->insts[ii].next)
            {
                struct opt_inst *in = &fn->insts[ii];
                UINT32 *w = m->wp.data + in->w_off;
                UINT16 op = in->op;
                UINT32 rid;
                if (op != OP_AccessChain && op != OP_Load && op != OP_SampledImage) continue;
                rid = w[2];
                if (rid >= m->id_cap || !(m->id_flags[rid] & IDF_NONUNIFORM)) continue;
                if (op == OP_AccessChain)
                {
                    /* For descriptor arrays (StorageBuffer/Uniform/UniformConstant), only w[4]
                     * indexes the descriptor array; inner struct/element offsets may vary per lane. */
                    if (in->wc >= 5u && var_is_desc_array_storage(m, w[3]) && id_is_uniform(m, w[4]))
                    {
                        m->id_flags[rid] &= ~IDF_NONUNIFORM;
                        cleared_any = true;
                    }
                    else
                    {
                        UINT32 k;
                        bool all_u = (in->wc >= 5u);
                        for (k = 4u; k < in->wc; ++k)
                        {
                            if (!id_is_uniform(m, w[k])) { all_u = false; break; }
                        }
                        if (all_u)
                        {
                            m->id_flags[rid] &= ~IDF_NONUNIFORM;
                            cleared_any = true;
                        }
                    }
                }
                else if (op == OP_Load && in->wc >= 4u && w[3] < m->id_cap)
                {
                    UINT32 ptr_id = w[3];
                    INT32 pfn = m->id_fdef_fn[ptr_id], pii = m->id_fdef_inst[ptr_id];
                    if (pfn == (INT32)fi && pii >= 0 && fn->insts[pii].op == OP_AccessChain
                            && !(m->id_flags[ptr_id] & IDF_NONUNIFORM))
                    {
                        m->id_flags[rid] &= ~IDF_NONUNIFORM;
                        cleared_any = true;
                    }
                }
                else if (op == OP_SampledImage && in->wc >= 5u && w[3] < m->id_cap && w[4] < m->id_cap)
                {
                    if (!(m->id_flags[w[3]] & IDF_NONUNIFORM) && !(m->id_flags[w[4]] & IDF_NONUNIFORM))
                    {
                        m->id_flags[rid] &= ~IDF_NONUNIFORM;
                        cleared_any = true;
                    }
                }
            }
        }
    }
    /* Also deduplicate any repeated OpDecorate %id NonUniform (illegal per spirv-val) */
    {
        UINT8 *seen_nu = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, m->id_cap);
        for (gi = 0; gi < m->ginst_cnt; ++gi)
        {
            struct opt_ginst *g = &m->ginsts[gi];
            const UINT32 *w;
            if (g->dead || g->sec != 1 || g->op != OP_Decorate || g->wc < 3u) continue;
            w = m->wp.data + g->w_off;
            if (w[2] == DEC_NonUniform && w[1] < m->id_cap)
            {
                if (!(m->id_flags[w[1]] & IDF_NONUNIFORM) || (seen_nu && seen_nu[w[1]]))
                {
                    g->dead = true;
                    cleared_any = true;
                }
                else if (seen_nu)
                    seen_nu[w[1]] = 1u;
            }
        }
        if (seen_nu) HeapFree(GetProcessHeap(), 0, seen_nu);
    }
    if (cleared_any && changed_out) *changed_out = true;
}

/* The input can be ordinary guest ALU data. Moving the shift before a
 * wrapping add or subtract changes the high bits of the quotient, e.g.
 * (0u - 4u) >> 2 is 0x3fffffff, but (0u >> 2) - 1u is 0xffffffff. */
static bool shift_offset_in_range(const struct spv_mod *m, const struct opt_fn *fn,
        UINT32 base, UINT16 op, UINT32 offset)
{
    const UINT32 *w;
    UINT32 wc, c;
    UINT16 def;

    if (!(w = get_fn_def(m, fn, base, &def, &wc)) || wc != 5u) return false;
    if (!is_const32(m, w[4], &c)
            && (!is_commutative_int_op(def) || !is_const32(m, w[3], &c))) return false;
    if (op == OP_ISub) return def == OP_BitwiseOr && c >= offset;

    switch (def)
    {
        case OP_BitwiseAnd:
            return c <= UINT32_MAX - offset;
        case OP_ShiftRightLogical:
            return c < 32u && (UINT32_MAX >> c) <= UINT32_MAX - offset;
        case OP_ShiftLeftLogical:
            return c < 32u && offset < (1u << c);
        case OP_IMul:
            /* Even a wrapped product is a multiple of the low set bit. */
            return !c || offset < (c & (0u - c));
        default:
            return false;
    }
}

/* Share the base shift when the offset is aligned and the original
 * operation stays within the 32-bit unsigned range. */
static bool fn_rewrite_shift_add(struct spv_mod *m, struct opt_fn *fn)
{
    UINT32 fi = (UINT32)(fn - m->fns);
    UINT32 b;

    for (b = 0; b < fn->bb_cnt; ++b)
    {
        INT32 ii;
        for (ii = fn->bbs[b].first; ii >= 0; ii = fn->insts[ii].next)
        {
            const UINT32 *w, *xw;
            UINT32 tid, res, x, sh, xa, xb, va, vb, k, c, q, cq, s_id, sw[5], aw[5], noff;
            UINT16 xop = 0;
            UINT32 xwc = 0;
            bool ca, cb;
            INT32 ni;

            if (fn->insts[ii].dead || fn->insts[ii].op != OP_ShiftRightLogical || fn->insts[ii].wc != 5u)
                continue;
            w = m->wp.data + fn->insts[ii].w_off;
            tid = w[1]; res = w[2]; x = w[3]; sh = w[4];
            if (tid != m->t_u32 && tid != m->t_i32) continue;
            if (!is_const32(m, sh, &k) || k == 0u || k >= 32u) continue;
            xw = get_fn_def(m, fn, x, &xop, &xwc);
            if (!xw || (xop != OP_IAdd && xop != OP_ISub) || xwc != 5u) continue;
            xa = xw[3]; xb = xw[4];
            ca = is_const32(m, xa, &va);
            cb = is_const32(m, xb, &vb);
            if (xop == OP_ISub)
            {
                if (ca || !cb) continue;
                c = vb;
            }
            else
            {
                if (ca == cb) continue;
                c = ca ? va : vb;
            }
            if (c & ((1u << k) - 1u)) continue;
            q = c >> k;
            if (!q || !shift_offset_in_range(m, fn, ca ? xb : xa, xop, c)) continue;
            cq = mod_get_const32(m, tid, q);
            s_id = mod_alloc_id(m);
            if (!cq || !s_id) return false;
            sw[0] = (5u << 16) | OP_ShiftRightLogical;
            sw[1] = tid; sw[2] = s_id; sw[3] = ca ? xb : xa; sw[4] = sh;
            ni = fn_new_inst(m, fn, sw, 5u, b);
            if (ni < 0) return false;
            bb_insert_before(fn, b, (INT32)ii, ni);
            aw[0] = (5u << 16) | xop;
            aw[1] = tid; aw[2] = res; aw[3] = s_id; aw[4] = cq;
            noff = wp_alloc(&m->wp, aw, 5u);
            if (noff == UINT32_MAX) return false;
            fn->insts[ii].op = xop;
            fn->insts[ii].wc = 5u;
            fn->insts[ii].w_off = noff;
            if (s_id < m->id_cap)
            {
                m->id_type[s_id] = tid;
                m->id_fdef_fn[s_id] = (INT32)fi;
                m->id_fdef_inst[s_id] = ni;
            }
        }
    }
    return true;
}

bool xs_spirv_optimize(UINT32 **words_inout, UINT32 *word_count_inout, UINT32 opt_flags)
{
    struct spv_mod m;
    const char *hdr_env;
    UINT32 fi, round;
    UINT32 *new_words = NULL, new_wc = 0;

    if (!xs_spv_feature_on("XS_SPV_OPT")) return true;
    if (!words_inout || !*words_inout || !word_count_inout || *word_count_inout < 5)
        return true;

    if (!mod_parse(&m, *words_inout, *word_count_inout))
    {
        mod_free(&m);
        return false;
    }

    m.dom_loads = xs_spv_feature_on("XS_SPV_OPT_DOM_LOADS");
    m.ballot_self = xs_spv_feature_on("XS_SPV_OPT_BALLOT_SELF");
    m.licm = xs_spv_feature_on("XS_SPV_OPT_LICM");
    m.licm_no_loads = xs_spv_feature_opt_in("XS_SPV_LICM_NO_LOADS");
    hdr_env = getenv("XS_SPV_LICM_LOADS_HDR");
    m.licm_force_hdr = hdr_env && hdr_env[0] && strcmp(hdr_env, "0") != 0;
    m.licm_auto = !hdr_env && xs_spv_feature_on("XS_SPV_LICM_AUTO");
    m.demand = xs_spv_feature_on("XS_SPV_DEMAND");
    m.own_bits = xs_spv_feature_on("XS_SPV_OWN_BITS");
    m.full_masks = m.own_bits && xs_spv_feature_opt_in("XS_SPV_FULL_MASKS");
    m.late_demand = m.demand && xs_spv_feature_opt_in("XS_SPV_LATE_DEMAND");
    m.memory_states = xs_spv_feature_on("XS_SPV_MEMORY_STATES");
    m.waterfalls = xs_spv_feature_opt_in("XS_SPV_WATERFALLS");
    m.store_runs = xs_spv_feature_opt_in("XS_SPV_STORE_RUNS");
    m.loop_loads = xs_spv_feature_opt_in("XS_SPV_LOOP_LOADS");
    m.join_ballots = xs_spv_feature_opt_in("XS_SPV_JOIN_BALLOTS");
    m.pass_loads = m.entry_exec_model == 5365u /* MeshEXT */ && xs_spv_feature_opt_in("XS_SPV_PASS_LOADS");
    for (fi = 0; fi < m.fn_cnt; ++fi) m.pass_loads = m.pass_loads && !m.fns[fi].has_mem_write;
    /* Only what exports no attributes, like shadows. There the time follows the number of instructions. With attributes
     * the same change took from 0.82 to 1.15 of the time, for no reason that is known. 2 is for those as well. */
    for (fi = 0; fi < m.ginst_cnt && m.pass_loads && strtoul(getenv("XS_SPV_PASS_LOADS"), NULL, 10) < 2u; ++fi)
        if (!m.ginsts[fi].dead && m.ginsts[fi].op == OP_Decorate && m.ginsts[fi].wc == 4u
                && m.wp.data[m.ginsts[fi].w_off + 2u] == 30u /* Location */) m.pass_loads = false;
    /* With memory the same from start to end, a function that only reads gives the same for the same arguments. */
    for (fi = 0; fi < m.fn_cnt && m.pass_loads; ++fi)
        if (m.fns[fi].only_reads && m.fns[fi].fn_id < m.id_cap) m.id_flags[m.fns[fi].fn_id] |= IDF_PURE_FN;

    /* Step 1: Build CFG + Dominators and run pruned mem2reg on every function.
     * On massive CFGs (>4096 reachable BBs, e.g. 20k-32k-BB megakernels), skip
     * multi-block SSA promotion, cross-BB GVN/CSE, and LICM so we neither emit
     * 36k-90k OpPhis nor stretch thousands of SSA live ranges across 20k blocks
     * (which blows up NVIDIA's register allocator compile time >2x). */
    {
        UINT32 max_bb = 4096u;
        const char *env_bb = getenv("XS_SPV_OPT_MEM2REG_MAX_BB");
        if (env_bb && env_bb[0]) max_bb = (UINT32)strtoul(env_bb, NULL, 10);

        for (fi = 0; fi < m.fn_cnt; ++fi)
        {
            if (!fn_build_cfg_dom(&m, &m.fns[fi])) { mod_free(&m); return false; }
            /* Simplify CondBr(c, T, T) before mem2reg so OpPhi never sees duplicate preds */
            {
                bool dummy = false;
                if (!fn_simplify_cfg(&m, &m.fns[fi], &dummy)) { mod_free(&m); return false; }
            }
            if (m.fns[fi].rpo_cnt <= max_bb)
            {
                if (!fn_mem2reg(&m, &m.fns[fi])) { mod_free(&m); return false; }
            }
            else
            {
                bool dummy = false;
                if (!fn_local_mem2reg(&m, &m.fns[fi], &dummy)) { mod_free(&m); return false; }
            }
        }
        if (!mod_dce(&m)) { mod_free(&m); return false; }

        /* Step 2: Iterate exact simplification + GVN/CSE + branch facts + LICM + CFG cleanup */
        for (round = 0; round < 4u; ++round)
        {
            bool any_changed = false;
            if (round < 2u || m.strip_again) mod_strip_const_nonuniform(&m, &any_changed);
            m.strip_again = false;
            for (fi = 0; fi < m.fn_cnt; ++fi)
            {
                struct opt_fn *fn = &m.fns[fi];
                bool giant_fn = (fn->rpo_cnt > max_bb);
                if (fn->dead) continue;
                if (giant_fn && round > 0u)
                {
                    if (!fn_local_mem2reg(&m, fn, &any_changed)) { mod_free(&m); return false; }
                }
                if (m.join_ballots && !fn_join_ballots(&m, fn, &any_changed)) { mod_free(&m); return false; }
                if (!giant_fn && m.own_bits && !fn_own_bits(&m, fn, &any_changed)) { mod_free(&m); return false; }
                if (!fn_simplify_guarded_nested_selects(&m, fn, &any_changed)) { mod_free(&m); return false; }
                if (!fn_combine_nested_selects(&m, fn, &any_changed)) { mod_free(&m); return false; }
                if (!fn_combine_shared_cond_selects(&m, fn, &any_changed)) { mod_free(&m); return false; }
                if (!fn_factor_select_ops(&m, fn, &any_changed)) { mod_free(&m); return false; }
                if (!fn_gvn_facts_simplify(&m, fn, giant_fn, &any_changed)) { mod_free(&m); return false; }
                if ((giant_fn || !m.demand || !fn_demand(&m, fn, &any_changed))
                        && !fn_unwrap_guarded_selects(&m, fn, &any_changed)) { mod_free(&m); return false; }
                if (round < 2u) fn_opt_mul_legacy(&m, fn, opt_flags, &any_changed);
                if (round < 2u && !giant_fn)
                {
                    bool again = true;
                    while (again)
                    {
                        if (!fn_licm(&m, fn, &any_changed)) { mod_free(&m); return false; }
                        again = false;
                        if (m.pass_loads && !fn_hoist_selections(&m, fn, &again)) { mod_free(&m); return false; }
                        any_changed = any_changed || again;
                    }
                }
                fn_dedup_barriers(&m, fn, &any_changed);
                if (m.store_runs && !giant_fn && !fn_merge_guards(&m, fn, &any_changed)) { mod_free(&m); return false; }
                if (!fn_simplify_cfg(&m, fn, &any_changed)) { mod_free(&m); return false; }
                /* Needs the loops simplified, and leaves something to simplify. */
                if (m.waterfalls && !giant_fn && round < 3u && !fn_waterfalls(&m, fn, &any_changed))
                { mod_free(&m); return false; }
            }
            if (round == 0u) mod_strip_const_nonuniform(&m, &any_changed);
            if (!mod_dce(&m)) { mod_free(&m); return false; }
            if (!any_changed) break;
        }
    }

    /* Step 2b: Convert if-arm merge phis to selects once after simplification. */
    if (xs_spv_feature_on("XS_SPV_IF_CONVERT"))
    {
        bool any_changed = false;
        for (fi = 0; fi < m.fn_cnt; ++fi)
        {
            if (m.fns[fi].dead) continue;
            if (!fn_if_convert_phis(&m, &m.fns[fi], &any_changed))
            {
                mod_free(&m);
                return false;
            }
        }
        if (any_changed && !mod_dce(&m))
        {
            mod_free(&m);
            return false;
        }
    }

    /* Step 2c: Speculate pure single-block selection arms and turn their
     * merge phis into selects, removing the branch and phi moves. */
    if (xs_spv_feature_on("XS_SPV_SPECULATE_PURE_ARMS"))
    {
        UINT32 outer_round;
        for (outer_round = 0; outer_round < 3u; ++outer_round)
        {
            bool round_changed = false;
            UINT32 cleanup_round;
            for (fi = 0; fi < m.fn_cnt; ++fi)
            {
                if (m.fns[fi].dead) continue;
                if (!fn_speculate_branches(&m, &m.fns[fi], &round_changed))
                {
                    mod_free(&m);
                    return false;
                }
            }
            if (!round_changed) break;
            for (cleanup_round = 0; cleanup_round < 4u; ++cleanup_round)
            {
                bool cleanup_changed = false;
                for (fi = 0; fi < m.fn_cnt; ++fi)
                {
                    struct opt_fn *fn = &m.fns[fi];
                    if (fn->dead) continue;
                    /* The selects are new, and so is what they make redundant. */
                    if (m.late_demand && fn->rpo_cnt <= 4096u)
                    {
                        if (m.own_bits && !fn_own_bits(&m, fn, &cleanup_changed)) { mod_free(&m); return false; }
                        fn_demand(&m, fn, &cleanup_changed);
                    }
                    if (!fn_simplify_guarded_nested_selects(&m, fn, &cleanup_changed))
                    { mod_free(&m); return false; }
                    if (!fn_combine_nested_selects(&m, fn, &cleanup_changed))
                    { mod_free(&m); return false; }
                    if (!fn_combine_shared_cond_selects(&m, fn, &cleanup_changed))
                    { mod_free(&m); return false; }
                    if (!fn_factor_select_ops(&m, fn, &cleanup_changed))
                    { mod_free(&m); return false; }
                    if (!fn_gvn_facts_simplify(&m, fn, false, &cleanup_changed))
                    { mod_free(&m); return false; }
                    if (!fn_simplify_cfg(&m, fn, &cleanup_changed))
                    { mod_free(&m); return false; }
                }
                if (!mod_dce(&m)) { mod_free(&m); return false; }
                if (!cleanup_changed) break;
            }
        }
    }

    /* Step 2d: Share base shifts across aligned byte-offset additions. */
    for (fi = 0; fi < m.fn_cnt; ++fi)
    {
        if (m.fns[fi].dead) continue;
        if (!fn_rewrite_shift_add(&m, &m.fns[fi])) { mod_free(&m); return false; }
    }

    /* Step 3: Dense ID compaction & emission */
    if (!mod_emit_compact(&m, &new_words, &new_wc))
    {
        mod_free(&m);
        return false;
    }

    mod_free(&m);
    HeapFree(GetProcessHeap(), 0, *words_inout);
    *words_inout = new_words;
    *word_count_inout = new_wc;

    /* Step 4: One helper call for reads through the same descriptor. A number above 1 is how many at most. */
    if (xs_spv_feature_opt_in("XS_SPV_SHARED_READS"))
    {
        UINT32 max_calls = strtoul(getenv("XS_SPV_SHARED_READS"), NULL, 10);
        mod_share_reads(words_inout, word_count_inout, max_calls < 2u ? 2u : max_calls);
    }
    return true;
}

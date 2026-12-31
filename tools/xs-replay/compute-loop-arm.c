/* Check branches around and following gfx1030 compute and mesh loops.
 * The first wave skips the updates under EXEC. Optional compute output
 * files support GPU execution. */
#include <stdio.h>
#include <string.h>
#include "shader_private.h"
#include "spirv.h"

#ifndef SpvOpSetMeshOutputsEXT
#define SpvOpSetMeshOutputsEXT 5295u
#endif

/* Assembled with llvm-mc -triple=amdgcn -mcpu=gfx1030. */
static const UINT32 setup[] =
{
    0xbe8203c1, 0xbe8303ff, 0x11014fac, /* root UAV */
    0x34300085,                         /* v24 = local id * 32 */
    0x7e200285, 0x7e220287, 0x7e240288, 0x7e260289, /* v16..19 = 5,7,8,9 */
    0xd4c3001a, 0x020200a0, 0xbe9c3c1a, /* s28 = EXEC, EXEC &= (id >= 32) */
    0xbe870380,                         /* s7 = 0 */
};
static const UINT32 arm[] =
{
    0xbf880006, 0x7e220292,             /* execz -> join, otherwise v17 = 18 */
    0x80078107, 0x4a202083,             /* loop: ++s7, v16 += 3 */
    0xbf0a8407, 0xbf85fffc,             /* repeat while s7 < 4 */
    0x7e260296, 0xbefe031c,             /* v19 = 22, join: restore EXEC */
};
static const UINT32 tail[] =
{
    0x4a242481, 0xe0781000, 0x80001018, 0xbf810000, /* ++v18, store v16..19, end */
};

/* A loop with a conditional in its suffix. An optional break enters
 * the suffix at the second comparison instead of the first block. */
static const UINT32 suffix[] =
{
    0x7e220292, 0xbf0a8207, 0xbf850001, /* v17 = 18, skip increment if s7 < 2 */
    0x4a242483,                         /* v18 += 3 */
    0xbf0a8007, 0xbf850001, 0x4a262681, /* skip increment if s7 < 0, ++v19 */
    0xbefe031c,                         /* restore EXEC */
};

/* A legacy compute latch can have its own entry test. The structured
 * emitter can wrap an alternate entry in a switch with only a default
 * target. Only a conditional branch to the join can skip the whole arm. */
static bool check_module(const struct xs_spirv_result *result, bool grouped, bool sync, bool single_suffix, bool mesh)
{
    const UINT32 *w = result->words;
    UINT32 i, n, joins[16], depth = 0, loops = 0, barriers = 0, writes = 0;
    UINT32 equalities = 0, allocations = 0;
    bool structured = !mesh && !sync && xs_spv_feature_on("XS_SPV_STRUCTURED");
    bool outer_guard = false;

    for (i = 5; i < result->word_count; i += n)
    {
        n = w[i] >> 16;
        if (!n || n > result->word_count - i) return false;
        switch (w[i] & 0xffff)
        {
        case SpvOpSelectionMerge:
            if (n < 3 || depth == ARRAY_SIZE(joins)) return false;
            if (!depth) outer_guard = false;
            joins[depth++] = w[i + 1];
            break;
        case SpvOpBranchConditional:
            if (n < 4) return false;
            if (depth == 1 && (w[i + 2] == joins[0] || w[i + 3] == joins[0]))
                outer_guard = true;
            break;
        case SpvOpLabel:
            if (n < 2) return false;
            if (depth && w[i + 1] == joins[depth - 1]) --depth;
            break;
        case SpvOpLoopMerge:
            if (structured)
            {
                if (depth > 1 || (depth && outer_guard) != grouped) return false;
            }
            else if ((depth > (mesh ? 0u : 1u)) != grouped) return false;
            ++loops;
            break;
        case SpvOpIEqual:
            ++equalities;
            break;
        case SpvOpControlBarrier:
            if (depth) return false;
            ++barriers;
            break;
        case SpvOpSetMeshOutputsEXT:
            if (depth || n != 3) return false;
            ++allocations;
            break;
        case SpvOpImageWrite:
            ++writes;
            break;
        }
    }
    if (mesh) return loops == 1 && barriers && allocations == 1;
    /* Both the suffix and the scheduled pre-test loop use only less-than
     * comparisons. Allow a PC test on entry, even with the loop cap. */
    return loops == 1 && !!barriers == sync && writes == 4
            && (!(single_suffix || structured) || equalities <= 1);
}

static bool check_mesh_arms(void)
{
    static const UINT32 prefix[] =
    {
        0x7e200285, 0x7d8600a0, 0xbe9c3c6a, 0xbe870380, /* v16 = 5, save EXEC, keep id >= 32, s7 = 0 */
    };
    static const UINT32 alloc[] =
    {
        0x7d840080, 0xbe8e3c6a, 0xbf880002, /* only lane zero requests allocation */
        0xbefc0380, 0xbf900009,             /* m0 = 0, s_sendmsg(GS_ALLOC_REQ) */
        0xbefe030e, 0xbf8a0000,             /* restore EXEC, s_barrier */
    };
    UINT32 words[ARRAY_SIZE(prefix) + ARRAY_SIZE(arm) + ARRAY_SIZE(alloc) + 3];
    struct xs_fssm_program prog = {.stage = XS_STAGE_MS, .wave32 = true, .num_vgprs = 32, .num_sgprs = 32,
            .ms_group_lanes = 128, .ms_hlsl_threads = 128, .ms_max_verts = 128, .ms_max_prims = 64,
            .ms_out_topology = 2, .vs_output_count = 1, .code = words};
    struct xs_root_sig rs = {0};
    UINT32 t;

    for (t = 0; t < 4; ++t)
    {
        struct xs_spirv_result result;
        UINT32 *p = words;
        bool ok;

        if (t == 3)
        {
            memcpy(p, alloc, sizeof(alloc));
            p += ARRAY_SIZE(alloc);
        }
        if (t == 2) *p++ = 0xbf8a0000; /* barrier before the loop */
        memcpy(p, prefix, sizeof(prefix));
        p += ARRAY_SIZE(prefix);
        if (t == 1)
        {
            *p++ = 0xbf068007; /* s_cmp_eq_u32 s7, 0 */
            *p++ = 0xbf850002; /* second edge to the loop header */
        }
        memcpy(p, arm, sizeof(arm));
        p += ARRAY_SIZE(arm);
        if (t != 3)
        {
            memcpy(p, alloc, sizeof(alloc));
            p += ARRAY_SIZE(alloc);
        }
        *p++ = 0xbf810000; /* s_endpgm */
        prog.code_dwords = p - words;
        if (!xs_spirv_compile_fssm(&prog, &rs, 0, &result)) return false;
        ok = !result.unhandled_total && check_module(&result, !t, true, false, true);
        HeapFree(GetProcessHeap(), 0, result.words);
        if (!ok)
        {
            fprintf(stderr, "Unexpected mesh loop structure in case %u\n", t);
            return false;
        }
    }
    return true;
}

int __cdecl main(int argc, char **argv)
{
    struct xs_fssm_root_layout root = {.root_type = XS_ROOT_DESCRIPTOR, .num_sgprs = 2};
    struct xs_fssm_used_res uav = {.res_type = XS_RES_UAV, .root_type = XS_ROOT_DESCRIPTOR,
            .stride = 4, .desc_dwords = 2};
    struct xs_root_sig rs = {.vk_set_count = 1};
    UINT32 words[ARRAY_SIZE(setup) + ARRAY_SIZE(arm) + ARRAY_SIZE(suffix) + ARRAY_SIZE(tail)];
    struct xs_fssm_program prog = {.stage = XS_STAGE_CS, .wave32 = true, .num_vgprs = 32, .num_sgprs = 40,
            .root_layout = &root, .root_layout_count = 1, .used_res = &uav, .used_res_count = 1,
            .cs_rsrc2 = 4, .cs_threads = {64, 1, 1}, .code = words};
    static const char *names[] = {"skip", "alternate", "barrier", "suffix", "break", "pretest", "pretest-sync"};
    bool natural = xs_spv_feature_opt_in("XS_SPV_CS_NATURAL_LOOPS") && xs_spv_feature_on("XS_SPV_OPT");
    UINT32 t;

    if (argc > 2) return 2;
    for (t = 0; t < ARRAY_SIZE(names); ++t)
    {
        struct xs_spirv_result result;
        UINT32 *p = words;

        memcpy(p, setup, sizeof(setup));
        p += ARRAY_SIZE(setup);
        if (t == 1)
        {
            *p++ = 0xbf068007; /* s_cmp_eq_u32 s7, 0 */
            *p++ = 0xbf850002; /* second edge straight to the loop header */
        }
        if (t == 5 || t == 6)
        {
            /* The test dominates the body but follows it in instruction order.
             * The backwards branch enters the body on the first iteration. */
            *p++ = 0xbf820002; /* branch to the comparison */
            *p++ = 0x80078107; /* ++s7 */
            *p++ = 0x4a202083; /* v16 += 3 */
            *p++ = 0xbf0a8407; /* s7 < 4 */
            *p++ = 0xbf85fffc; /* true -> body */
            *p++ = 0xbefe031c; /* restore EXEC */
        }
        else if (t >= 3)
        {
            *p++ = 0x80078107; /* ++s7 */
            *p++ = 0x4a202083; /* v16 += 3 */
            if (t == 4)
            {
                *p++ = 0xbf068207; /* s_cmp_eq_u32 s7, 2 */
                *p++ = 0xbf850006; /* break into the middle of the suffix */
            }
            *p++ = 0xbf0a8407;
            *p++ = t == 4 ? 0xbf85fffa : 0xbf85fffc; /* repeat while s7 < 4 */
            memcpy(p, suffix, sizeof(suffix));
            p += ARRAY_SIZE(suffix);
        }
        else
        {
            memcpy(p, arm, sizeof(arm));
            p += ARRAY_SIZE(arm);
        }
        if (t == 2 || t == 6) *p++ = 0xbf8a0000; /* s_barrier at the join */
        memcpy(p, tail, sizeof(tail));
        prog.code_dwords = p - words + ARRAY_SIZE(tail);
        if (!xs_spirv_compile_fssm(&prog, &rs, 0, &result) || result.unhandled_total
                || !check_module(&result, !t, t == 2 || t == 6, t == 3 || (t == 5 && natural), false))
        {
            fprintf(stderr, "Unexpected compute loop structure in %s\n", names[t]);
            return 1;
        }
        if (argc == 2)
        {
            char path[1024];
            FILE *f;

            snprintf(path, sizeof(path), "%s\\%s.spv", argv[1], names[t]);
            if (!(f = fopen(path, "wb"))) return 3;
            if (fwrite(result.words, 4, result.word_count, f) != result.word_count) return 4;
            fclose(f);
        }
        HeapFree(GetProcessHeap(), 0, result.words);
    }
    if (!check_mesh_arms()) return 1;
    puts("Compute and mesh loop arms, suffix, alternate entries and barriers matched.");
    return 0;
}

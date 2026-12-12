/* Synthetic gfx1030 descriptor waterfall. The two arms use identical
 * samplers, then read the first active lane and sample the matching group. */
#include <stdio.h>
#include <string.h>
#include "shader_private.h"
#include "spirv.h"

static const UINT32 code[] =
{
    0x7d820087, 0xbe88246a, 0xbf880007, 0xf4080300, 0xfa000030, 0xbf8cc07f,
    0x7e08020c, 0x7e0a020d, 0x7e0c020e, 0x7e0e020f, 0x8afe7e08, 0xbf880007,
    0xf4080300, 0xfa000030, 0xbf8cc07f, 0x7e08020c, 0x7e0a020d, 0x7e0c020e,
    0x7e0e020f, 0xbefe0408, 0xbf800000,
    0x7e200504, 0x7e220505, 0x7e240506, 0x7e260507, 0x7dc40810, 0xd4e2000a,
    0x00020c12, 0x878a0a6a, 0xbe8a240a, 0xf40c0601, 0xfa000000, 0xbf8cc07f,
    0xf09c0108, 0x00860800, 0x89fe0a7e, 0xbf89fff0, 0xbefe0408, 0xbf8c3f70,
    0xf4080801, 0xfa000020, 0xbf8cc07f, 0xe0702000, 0x80080800, 0xbf810000,
};

/* Follow the actual sampled-image operand through its load and access chain.
 * A declared sampler or an unrelated constant 3 is not sufficient. */
static bool check_module(const struct xs_spirv_result *result, bool folded)
{
    const UINT32 *w = result->words;
    UINT32 i, n, loops = 0, samples = 0, bound = w[3];
    UINT32 *slot = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bound * sizeof(*slot));
    bool ok = false;

    if (!slot) return false;
    for (i = 5; i < result->word_count; i += n)
    {
        const UINT32 *p = w + i;

        n = *p >> 16;
        if (!n || n > result->word_count - i) goto done;
        switch (*p & 0xffff)
        {
        case SpvOpConstant:
            if (n == 4 && p[2] < bound) slot[p[2]] = p[3] + 1;
            break;
        case SpvOpAccessChain:
            if (n == 5 && p[2] < bound && p[4] < bound) slot[p[2]] = slot[p[4]];
            break;
        case SpvOpLoad:
            if (n >= 4 && p[2] < bound && p[3] < bound) slot[p[2]] = slot[p[3]];
            break;
        case SpvOpSampledImage:
            if (n != 5 || p[4] >= bound || (slot[p[4]] == 4) != folded) goto done;
            ++samples;
            break;
        case SpvOpLoopMerge:
            ++loops;
            break;
        }
    }
    ok = samples && loops == (folded ? 0 : 1);
done:
    HeapFree(GetProcessHeap(), 0, slot);
    return ok;
}

int __cdecl main(int argc, char **argv)
{
    struct xs_fssm_root_layout roots[] = {
        {.root_type = XS_ROOT_SAMPLER_HEAP, .num_sgprs = 2},
        {.root_type = XS_ROOT_RESOURCE_HEAP, .num_sgprs = 2, .first_user_data = 2},
    };
    struct xs_root_sig rs = {.vk_set_count = 3};
    UINT32 words[ARRAY_SIZE(code)];
    struct xs_fssm_program prog = {.stage = XS_STAGE_CS, .wave32 = false, .num_vgprs = 10, .num_sgprs = 36,
            .root_layout = roots, .root_layout_count = 2, .cs_threads = {64,1,1},
            .code = words, .code_dwords = ARRAY_SIZE(words)};
    struct xs_spirv_result result;
    static const struct
    {
        const char *name;
        UINT32 index, replacement;
        bool fold;
    } tests[] =
    {
        {"same", 20, 0xbf800000, true},
        {"different", 4, 0xfa000040},
        {"missing", 17, 0xbf800000},
        {"vgpr", 20, 0x7e0a0280},
        {"heap", 3, 0xf4080301},
        {"sgpr", 14, 0xbe8e0380},
        {"predicate", 25, 0x7dc40812},
        {"restore", 19, 0xbefe040a},
        {"offset", 13, 0xfa000034},
        {"retry", 35, 0x89fe087e},
        {"unrelated", 20, 0x7e060280, true},
        {"upper-word", 9, 0x7e0e020e},
        {"mask", 10, 0x8afe7e0a},
        {"bypass", 2, 0xbf840007},
    };
    unsigned int t;
    char path[1024];
    FILE *f;
    if (argc > 2) return 2;
    for (t = 0; t < ARRAY_SIZE(tests); ++t)
    {
        memcpy(words, code, sizeof(words));
        words[tests[t].index] = tests[t].replacement;
        if (!xs_spirv_compile_fssm(&prog, &rs, 0, &result) || result.unhandled_total
                || !check_module(&result, tests[t].fold))
        {
            fprintf(stderr, "Unexpected sampler or retry loop in %s\n", tests[t].name);
            return 1;
        }
        if (argc == 2)
        {
            snprintf(path, sizeof(path), "%s\\%s.spv", argv[1], tests[t].name);
            if (!(f = fopen(path, "wb"))) return 3;
            if (fwrite(result.words, 4, result.word_count, f) != result.word_count) return 4;
            fclose(f);
        }
        HeapFree(GetProcessHeap(), 0, result.words);
    }
    puts("Sampler selection and waterfall retries matched all cases.");
    return 0;
}

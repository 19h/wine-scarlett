/* Synthetic gfx1030 views. Output the header word through a root UAV.
 * Table slot two, byte address (base >> 8 << 8) | 20, load offset 4.
 * A separate intersection consumes the compact base. */
#include <stdio.h>
#include <string.h>
#include "shader_private.h"
#include "spirv.h"

/* Trace the value written by the fixture. The two heap page-translation
 * merges are unrelated to the data returned by the guest load. */
static bool check_module(const struct xs_spirv_result *result, bool match, bool inactive)
{
    const UINT32 *w = result->words;
    UINT32 i, n, zero = 0, disabled = 0, yes = 0, no = 0, cond = 0, guarded = 0, vector = 0;
    bool records = false;

    for (i = 5; i < result->word_count; i += n)
    {
        const UINT32 *p = w + i;

        n = *p >> 16;
        if (!n || n > result->word_count - i) return false;
        switch (*p & 0xffff)
        {
        case SpvOpConstant:
            if (n == 4 && p[3] == XS_DESC_RECORDS_BASE) records = true;
            if (n == 4 && !p[3]) zero = p[2];
            break;
        case SpvOpConstantFalse:
            if (n == 3) disabled = p[2];
            break;
        case SpvOpBranchConditional:
            if (n < 4) return false;
            cond = p[1];
            yes = p[2];
            no = p[3];
            break;
        case SpvOpPhi:
            if (n == 7 && p[4] == yes && p[5] == zero && p[6] == no && (cond == disabled) == inactive)
                guarded = p[2];
            break;
        case SpvOpCompositeConstruct:
            if (n == 7 && p[3] == guarded) vector = p[2];
            break;
        case SpvOpImageWrite:
            return n >= 4 && (p[3] == vector) == match && records == (match && !inactive);
        }
    }
    return false;
}

int __cdecl main(int argc, char **argv)
{
    struct xs_fssm_root_layout roots[] = {
        {.root_type = XS_ROOT_DESCRIPTOR, .num_sgprs = 2},
        {.root_type = XS_ROOT_TABLE, .first_user_data = 4, .root_slot = 1, .num_sgprs = 1},
    };
    struct xs_fssm_used_res resources[] = {
        {.res_type = XS_RES_UAV, .root_type = XS_ROOT_DESCRIPTOR, .stride = 4, .desc_dwords = 2},
        {.res_type = XS_RES_SRV, .root_type = XS_ROOT_TABLE, .first_user_data = 4, .root_slot = 1,
                .table_offset_dwords = 16, .stride = 4, .desc_dwords = 4},
    };
    struct xs_root_param params[] = {{.type = D3D12_ROOT_PARAMETER_TYPE_UAV},
            {.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}};
    struct xs_root_sig rs = {.vk_set_count = 1, .num_desc_tables = 1, .num_params = 2, .params = params,
            .has_root_descs = true, .total_user_data_dwords = 5};
    UINT32 words[80];
    struct xs_fssm_program prog = {.stage = XS_STAGE_CS, .wave32 = true, .num_vgprs = 40, .num_sgprs = 40,
            .root_layout = roots, .root_layout_count = 2, .used_res = resources, .used_res_count = 2,
            .cs_rsrc2 = 10, .cs_threads = {32, 1, 1}, .code = words};
    static const char *names[] = {"direct", "lane", "inactive", "diamond", "conflict", "high", "other", "clobber"};
    UINT32 t, variant;

    if (argc != 2) return 2;
    for (variant = 0; variant < 2; ++variant)
    for (t = 0; t < ARRAY_SIZE(names); ++t)
    {
        struct xs_spirv_result result;
        UINT32 *p = words;
        bool lane = t == 1 || t == 2 || t == 7;
        char path[1024];
        FILE *f;

        *p++ = 0xbe8203c1; *p++ = 0xbe8303ff; *p++ = 0x11014fac; /* root UAV */
        *p++ = 0xf4080302; *p++ = 0xfa000040; /* s[12:15] = table + 64 */
        *p++ = 0xbf8cc07f;
        if (t == 3 || t == 4)
        {
            *p++ = 0xbf06800c; *p++ = 0xbf840001;
            *p++ = t == 4 ? 0xbe8d0380 : 0xbf800000;
        }
        *p++ = 0x9094880c; /* s[20:21] = s[12:13] >> 8 */
        if (lane)
        {
            *p++ = 0xbefe03c2; /* lane zero inactive */
            *p++ = 0x7e100214;
            if (t == 7) *p++ = 0x7e100280;
            *p++ = 0xd7600006; *p++ = t == 2 ? 0x00010108 : 0x00010308;
            *p++ = 0xbefe03c1;
        }
        *p++ = lane ? 0xbe840306 : 0xbe840314;
        *p++ = t == 5 ? 0xbe850381 : 0xbe850380;
        *p++ = 0x8f848804; *p++ = 0x88049404;
        *p++ = 0xf4000802; *p++ = 0xfa000004;
        *p++ = 0xbf8cc07f;
        *p++ = t == 6 ? 0xbe980380 : lane ? 0xbe980306 : 0xbe980314;
        *p++ = 0xbe990380;
        *p++ = 0xf1989f01; *p++ = 0x00062001;
        *p++ = 0x34300085; *p++ = 0x7e200220;
        *p++ = 0xe0701000; *p++ = 0x80001018; *p++ = 0xbf810000;
        prog.code_dwords = p - words;
        if (!xs_spirv_compile_fssm(&prog, &rs, variant ? XS_SHADER_SSBO_BUF_SRV : 0, &result)
                || (t < 4 && result.unhandled_total) || !check_module(&result, t < 4, t == 2))
        {
            fprintf(stderr, "Unexpected structure load in %s, SSBO %u.\n", names[t], variant);
            return 3;
        }
        snprintf(path, sizeof(path), "%s\\%s%u.spv", argv[1], names[t], variant);
        if (!(f = fopen(path, "wb"))) return 5;
        if (fwrite(result.words, 4, result.word_count, f) != result.word_count) return 6;
        fclose(f);
        HeapFree(GetProcessHeap(), 0, result.words);
    }
    puts("Structure address, lane and control-flow tests passed.");
    return 0;
}

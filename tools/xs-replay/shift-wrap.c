/* Check the 32-bit arithmetic feeding a logical shift in translated GFX10.3
 * compute shaders. The four results are data, independent of the UAV address. */
#include <stdio.h>
#include "shader_private.h"
#include "spirv.h"

/* Assembled with llvm-mc -triple=amdgcn -mcpu=gfx1030. */
static UINT32 code[] =
{
    0xbe8203c1, 0xbe8303ff, 0x11014fac, /* root UAV */
    0x7e046f00, 0x3606008f, 0x38080084, /* ~lane, lane & 15, lane | 4 */
    0x4a180484, 0x4e1a0084,             /* ~lane + 4, lane - 4 (can wrap) */
    0x4a1c0684, 0x4e1e0884,             /* (lane & 15) + 4, (lane | 4) - 4 */
    0x2c201882, 0x2c221a82, 0x2c241c82, 0x2c261e82, /* logical shift by 2 */
    0x34300085, 0xe0781000, 0x80001018, /* store all four at lane * 32 */
    0xbf8c3f70, 0xbf810000,
};

static bool check_shifts(const struct xs_spirv_result *result)
{
    const UINT32 *w = result->words;
    UINT32 i, n, j, m, found = 0;

    for (i = 5; i < result->word_count; i += n)
    {
        n = w[i] >> 16;
        if (!n || n > result->word_count - i) return false;
        if ((w[i] & 0xffff) != SpvOpShiftRightLogical || n != 5) continue;
        for (j = 5; j < i; j += m)
        {
            m = w[j] >> 16;
            if (m != 5 || w[j + 2] != w[i + 3]) continue;
            switch (w[j] & 0xffff)
            {
                case SpvOpIAdd: found |= 1; break;
                case SpvOpISub: found |= 2; break;
                case SpvOpBitwiseAnd: found |= 4; break;
                case SpvOpBitwiseOr: found |= 8; break;
            }
        }
    }
    return found == 15;
}

int __cdecl main(int argc, char **argv)
{
    struct xs_fssm_root_layout root = {.root_type = XS_ROOT_DESCRIPTOR, .num_sgprs = 2};
    struct xs_fssm_used_res uav = {.res_type = XS_RES_UAV, .root_type = XS_ROOT_DESCRIPTOR,
            .stride = 4, .desc_dwords = 2};
    struct xs_root_sig rs = {.vk_set_count = 1};
    struct xs_fssm_program prog = {.stage = XS_STAGE_CS, .num_vgprs = 32, .num_sgprs = 40,
            .root_layout = &root, .root_layout_count = 1, .used_res = &uav, .used_res_count = 1,
            .cs_rsrc2 = 4, .cs_threads = {32, 1, 1}, .code = code, .code_dwords = ARRAY_SIZE(code)};
    UINT32 wave;

    if (argc > 2) return 2;
    for (wave = 32; wave <= 64; wave *= 2)
    {
        struct xs_spirv_result result = {0};

        prog.wave32 = wave == 32;
        prog.cs_threads[0] = wave;
        if (!xs_spirv_compile_fssm(&prog, &rs, 0, &result) || result.unhandled_total || !check_shifts(&result))
        {
            fprintf(stderr, "Unexpected shift ordering for Wave%u\n", wave);
            return 1;
        }
        if (argc == 2)
        {
            char path[1024];
            FILE *file;
            int len;

            len = snprintf(path, sizeof(path), "%s\\shift%u.spv", argv[1], wave);
            if (len < 0 || (size_t)len >= sizeof(path) || !(file = fopen(path, "wb"))) return 3;
            if (fwrite(result.words, sizeof(UINT32), result.word_count, file) != result.word_count) return 4;
            if (fclose(file)) return 4;
        }
        HeapFree(GetProcessHeap(), 0, result.words);
    }
    puts("Wrapped and bounded add/subtract shifts matched for Wave32 and Wave64.");
    return 0;
}

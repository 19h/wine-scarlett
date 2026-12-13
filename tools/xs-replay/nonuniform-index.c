/* A dynamic buffer descriptor is reused by two raw loads. Check the
 * emitted module before SSA promotion and descriptor uniformity analysis. */
#include <stdio.h>
#include "shader_private.h"
#include "spirv.h"

/* gfx1030: v_readfirstlane_b32, s_lshl_b32, s_load_dwordx4, s_waitcnt,
 * two buffer_load_dword instructions four bytes apart, s_waitcnt, s_endpgm. */
static UINT32 code[] =
{
    0x7e180500, 0x8f0c850c, 0xf4080100, 0x18000000, 0xbf8cc07f,
    0xe0301000, 0x80010100, 0xe0301004, 0x80010200, 0xbf8c3f70, 0xbf810000,
};

static bool check_module(const struct xs_spirv_result *result)
{
    const UINT32 *w = result->words;
    UINT32 i, n, bound = w[3];
    BYTE *state = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bound);
    bool shared = false;

    if (!state) return false;
    for (i = 5; i < result->word_count; i += n)
    {
        const UINT32 *p = w + i;

        n = *p >> 16;
        if (!n || n > result->word_count - i) goto failed;
        if ((*p & 0xffff) == SpvOpDecorate && n == 3 && p[2] == SpvDecorationNonUniform)
        {
            if (!p[1] || p[1] >= bound || state[p[1]]) goto failed;
            state[p[1]] = 1;
        }
        else if ((*p & 0xffff) == SpvOpAccessChain && n == 7 && p[4] < bound && state[p[4]])
        {
            if (p[2] >= bound || !state[p[2]]) goto failed;
            if (state[p[4]] == 2) shared = true;
            state[p[4]] = 2;
        }
    }
    HeapFree(GetProcessHeap(), 0, state);
    return shared;
failed:
    HeapFree(GetProcessHeap(), 0, state);
    return false;
}

int __cdecl main(int argc, char **argv)
{
    struct xs_fssm_root_layout root = {.root_type = XS_ROOT_RESOURCE_HEAP, .num_sgprs = 2};
    struct xs_root_sig rs = {.vk_set_count = 3};
    struct xs_fssm_program prog = {.stage = XS_STAGE_CS, .wave32 = true, .num_vgprs = 4, .num_sgprs = 16,
            .root_layout = &root, .root_layout_count = 1, .cs_threads = {32, 1, 1},
            .code = code, .code_dwords = ARRAY_SIZE(code)};
    struct xs_spirv_result result;
    FILE *f;
    int status;
    bool ok;

    if (argc > 2) return 2;
    if (!xs_spirv_compile_fssm(&prog, &rs, XS_SHADER_SSBO_BUF_SRV, &result)) return 3;
    ok = !result.unhandled_total && check_module(&result);
    if (!ok) fprintf(stderr, "Expected a shared descriptor index decorated NonUniform exactly once.\n");
    status = !ok;
    if (argc == 2)
    {
        if (!(f = fopen(argv[1], "wb"))) status = 4;
        else
        {
            if (fwrite(result.words, 4, result.word_count, f) != result.word_count) status = 5;
            if (fclose(f)) status = 5;
        }
    }
    HeapFree(GetProcessHeap(), 0, result.words);
    return status;
}

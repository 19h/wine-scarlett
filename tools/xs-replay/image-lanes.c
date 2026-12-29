/* Check preservation of a dynamic T# across vector copies and scalarization.
 * This standalone tool uses only synthetic GFX10.3 programs. */
#include <stdio.h>
#include "shader_private.h"

/* Assembled using llvm-mc -triple=amdgcn -mcpu=gfx1030. Both incoming
 * paths load an image, at different offsets. Save its words under a
 * partial EXEC, overwrite the source with a third image and consume
 * only the saved image. The test changes individual producers below. */
static const UINT32 code[] =
{
    0xf4080400, 0xfa000000, 0x7e0802c1, 0x7e0c0280, 0x7e0e0280, /* output descriptor, default value, pixel (0,0) */
    0x7e020204, 0x34020286, 0x4a020101, 0x34020282,             /* output byte offset */
    0xbf068004, 0xbf840003, 0xf40c0201, 0xfa000000, 0xbf820002, /* first group loads offset 0 */
    0xf40c0201, 0xfa000020, 0xbf8cc07f,                         /* other groups load offset 32 */
    0xbea603ff, 0xf0f0f0f0, 0xbea703ff, 0x55555555, 0xbea82426, /* distinct masks, save EXEC in s[40:41] */
    0x7e3e020f, 0x7e3c020e, 0x7e3a020d, 0x7e38020c,             /* v_mov_b32 v31..24, s15..8 */
    0x7e36020b, 0x7e34020a, 0x7e320209, 0x7e300208,
    0xf40c0201, 0xfa000040, 0xbf8cc07f,                         /* reload s[8:15] from offset 64 */
    0x7e300518, 0x7e320519, 0x7e34051a, 0x7e36051b, 0x7dc43018, /* readfirstlane s24..27, compare */
    0x7e38051c, 0x7e3a051d, 0x7e3c051e, 0x7e3e051f,             /* readfirstlane s28..31 */
    0xbeaa247e, 0xf0001108, 0x00060406, 0xbf8c3f70,             /* save EXEC, image_load v4, wait */
    0x89fe2a7e, 0xbf89fff1, 0xbefe042a, 0xbefe0428,             /* xor, loop on EXEC, restore masks */
    0xe0701000, 0x80040401, 0xbf8c3f70, 0xbf810000,             /* store output, wait, end */
};

static bool test_case(UINT32 wave, UINT32 test)
{
    struct xs_fssm_root_layout roots[] = {
        {.root_type = XS_ROOT_TABLE, .num_sgprs = 2},
        {.root_type = XS_ROOT_TABLE, .num_sgprs = 2, .first_user_data = 2, .root_slot = 1},
    };
    struct xs_fssm_used_res resources[] = {
        {.res_type = XS_RES_UAV, .root_type = XS_ROOT_TABLE, .stride = 4, .desc_dwords = 4},
        {.res_type = XS_RES_SRV, .root_type = XS_ROOT_TABLE, .first_user_data = 2, .root_slot = 1, .desc_dwords = 8},
    };
    struct xs_root_param params[] = {{.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
            {.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .table_idx = 1}};
    struct xs_root_sig rs = {.vk_set_count = 3, .num_desc_tables = 2, .num_params = 2, .params = params,
            .total_user_data_dwords = 4};
    UINT32 words[ARRAY_SIZE(code)], j;
    struct xs_fssm_program prog = {.stage = XS_STAGE_CS, .wave32 = wave == 32, .num_vgprs = 48, .num_sgprs = 48,
            .root_layout = roots, .root_layout_count = 2, .used_res = resources, .used_res_count = 2,
            .cs_rsrc2 = (4u << 1) | (1u << 7), .cs_threads = {wave, 1, 1},
            .code = words, .code_dwords = ARRAY_SIZE(code)};
    struct xs_spirv_result result = {0};
    bool unknown = false;

    memcpy(words, code, sizeof(code));
    if (wave == 32)
    {
        words[6] = 0x34020285;
        words[21] = 0xbea83c26;
        words[42] = 0xbeaa3c7e;
        words[46] = 0x897e2a7e;
        words[48] = 0xbefe032a;
        words[49] = 0xbefe0328;
    }
    switch (test)
    {
        case 0: break;
        case 1: words[23] = 0xbf800000; break; /* missing component */
        case 2: words[38] = 0x7e38051d; break; /* unrelated read */
        case 3: words[14] = words[15] = 0xbf800000; break; /* missing predecessor load */
        case 4: words[14] = 0xf40c0217; break; /* unknown base on one edge */
        case 5: words[32] = 0x7e3c0280; break; /* vector clobber */
        case 6: words[37] = 0xbe9a0380; break; /* scalar clobber */
        case 7: words[32] = wave == 32 ? 0xbefe03c1 : 0xbefe04c1; break; /* widen EXEC */
        case 8: words[45] = 0x7e380281; break; /* vector clobber on backedge */
        case 9: words[45] = wave == 32 ? 0xbeaa0380 : 0xbeab0380; break; /* corrupt saved mask */
        case 10: words[30] = 0xd761001e; words[31] = 0x02010280; break; /* writelane */
        case 11: /* A single partial use, with no loop to force folding. */
            words[10] = words[13] = words[42] = words[46] = words[47] = words[48] = 0xbf800000;
            break;
    }
    if (!xs_spirv_compile_fssm(&prog, &rs, 0, &result)) return false;
    for (j = 0; j < result.gap_count; ++j)
        if (result.gaps[j].enc == XS_GAP_ENC_TRANSLATOR && result.gaps[j].op == XS_GAP_OP_UNKNOWN_IMAGE)
            unknown = true;
    HeapFree(GetProcessHeap(), 0, result.words);
    if (!test || test == 11) return !result.unhandled_total && result.local_size == 32;
    return unknown;
}

int __cdecl main(void)
{
    UINT32 wave, test, failures = 0;

    for (wave = 32; wave <= 64; wave *= 2)
        for (test = 0; test <= 11; ++test)
            if (!test_case(wave, test))
            {
                fprintf(stderr, "Unexpected Wave%u image result in case %u\n", wave, test);
                ++failures;
            }
    printf("%u failures in 24 image descriptor and mask cases\n", failures);
    return failures != 0;
}

/* Synthetic regression for the GFX10 instruction decoder and live-out sets.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include <stdio.h>
#include "shader_private.h"

static int check_live(UINT32 op, UINT32 reg, UINT32 selector, bool live)
{
    /* v_mov_b32 vN, 1.0; branch to the next block; candidate; exp mrt0 vN; end */
    const UINT32 code[] =
    {
        0x7e0002f2u | (reg << 17), 0xbf820000u,
        0x7e000000u | (reg << 17) | (op << 9) | selector,
        0xf8000001u, reg, 0xbf810000u,
    };
    const UINT32 pcs[] = {0, 2}, first[] = {0, 2}, end[] = {2, 5};
    struct xs_fssm_program prog = {.stage = XS_STAGE_PS};
    struct xs_gfx10_inst ins[5];
    struct xs_analysis analysis = {0};
    UINT32 i, pc = 0;
    bool actual;

    for (i = 0; i < ARRAY_SIZE(ins); ++i)
    {
        UINT32 len = xs_gfx10_decode(code, ARRAY_SIZE(code), pc, &ins[i]);
        if (len != (i == 3 ? 2 : 1)) return 1;
        pc += len;
    }
    if (ins[3].enc != GFX10_ENC_EXP || ins[3].exp_vsrc[0] != reg) return 1;
    if (!xs_analyze_program(&prog, ins, ARRAY_SIZE(ins), pcs, first, end, 2,
            false, false, false, false, &analysis)) return 1;
    actual = !!(analysis.bb_live_out[0].v[reg / 64] & (1ull << (reg % 64)));
    xs_analysis_free(&analysis);
    return actual != live;
}

static int check_extended(UINT32 op, UINT32 len)
{
    const UINT32 code[] = {0xd58000adu | (op << 16), 0x000000ff, 0xbf810000};
    struct xs_gfx10_inst inst;

    if (xs_gfx10_decode(code, ARRAY_SIZE(code), 0, &inst) != len) return 1;
    if (!op) return inst.enc != GFX10_ENC_XBOX_NOP || inst.raw[2] != code[2];
    return inst.enc != GFX10_ENC_VOP3 || inst.src0 != GFX10_OP_NULL || inst.dst != GFX10_OP_NULL;
}

int main(void)
{
    const UINT32 ops[] = {0, 0x1b, 0x41};
    const UINT32 selectors[] = {0, 0xff, 0xf9, 0xfa, 0x100};
    const UINT32 regs[] = {0, 1, 63, 64, 255};
    UINT32 i, j, k, errors = 0, tests = 0;

    for (i = 0; i < ARRAY_SIZE(ops); ++i)
    {
        errors += check_extended(ops[i], ops[i] ? 2 : 3);
        ++tests;
    }
    for (i = 0; i < ARRAY_SIZE(regs); ++i)
    {
        /* A real full overwrite kills the incoming value. */
        errors += check_live(1, regs[i], 128, false);
        ++tests;
        for (j = 0; j < ARRAY_SIZE(ops); ++j)
            for (k = 0; k < ARRAY_SIZE(selectors); ++k)
            {
                errors += check_live(ops[j], regs[i], selectors[k], true);
                ++tests;
            }
    }
    printf("%u of %u vector register liveness checks failed.\n", errors, tests);
    return errors ? 1 : 0;
}

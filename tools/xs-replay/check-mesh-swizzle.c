/* Synthetic mesh wave dependency tests. SPDX-License-Identifier: LGPL-2.1-or-later */
#include <stdio.h>
#include "shader_private.h"

static int check(bool wave32, UINT32 op, UINT32 offset, UINT32 dst, bool independent)
{
    const UINT32 ds[] = {0xd8000000u | (op << 18) | offset, (dst << 24) | 7u};
    const UINT32 v = GFX10_OP_VGPR0;
    struct xs_gfx10_inst ins[8] = {0};
    UINT32 i, n = 0, split;

    /* Form a linear thread number in v3. Only thread zero can allocate. */
    ins[n++] = (struct xs_gfx10_inst){.enc = GFX10_ENC_SOP2, .op = 0x27, .dst = 8,
            .src0 = 3, .src1 = GFX10_OP_LITERAL, .literal = 0x40018};
    ins[n++] = (struct xs_gfx10_inst){.enc = GFX10_ENC_VOP3, .op = 0x365, .dst = v + 1,
            .src0 = 193, .src1 = 128};
    if (!wave32)
        ins[n++] = (struct xs_gfx10_inst){.enc = GFX10_ENC_VOP3, .op = 0x366, .dst = v + 1,
                .src0 = 193, .src1 = v + 1};
    ins[n++] = (struct xs_gfx10_inst){.enc = GFX10_ENC_VOP3, .op = 0x346, .dst = v + 3,
            .src0 = 8, .src1 = wave32 ? 133 : 134, .src2 = v + 1};
    split = n;
    if (xs_gfx10_decode(ds, ARRAY_SIZE(ds), 0, &ins[n]) != 2 || ins[n].enc != GFX10_ENC_DS
            || ins[n].op != op || ins[n].dst != v + dst) return 1;
    ++n;
    ins[n++] = (struct xs_gfx10_inst){.enc = GFX10_ENC_VOPC, .op = 0xd2, .src0 = 128, .src1 = v + 3};
    ins[n++] = (struct xs_gfx10_inst){.enc = GFX10_ENC_SOPP, .op = 0x10, .simm16 = 9};
    for (i = 0; i < n; ++i) ins[i].pc_dword = 2 * i;
    return xs_mesh_waves_independent(ins, n, 2 * split, n - 1, n - 1, wave32) != independent;
}

int main(void)
{
    unsigned int wave, errors = 0;

    for (wave = 0; wave < 2; ++wave)
    {
        errors += check(wave, 0x35, 0x801b, 5, true);  /* quad permutation */
        errors += check(wave, 0x35, 0x401f, 5, true);  /* bit-mask permutation */
        errors += check(wave, 0x35, 0x8000, 3, false); /* clobbers thread number */
        errors += check(wave, 0x36, 0, 5, false);      /* LDS read */
        errors += check(wave, 0x0d, 0, 0, false);      /* LDS write */
        errors += check(wave, 0x00, 0, 0, false);      /* LDS atomic */
    }
    printf("%u of 12 mesh dependency checks failed.\n", errors);
    return !!errors;
}

/* Produce the translated shaders for mesh-root-record.c --translated. */
#include <stdio.h>
#include <string.h>
#include "shader_private.h"
#include "spirv.h"

/* Exercise the eligibility check on the generated root SRV. Mutated
 * modules are negative tests only and must never reach the host. */
static bool check_ssbo_access(UINT32 *words, UINT32 count)
{
    SIZE_T bytes = count * sizeof(*words);
    UINT32 i, id = 0, *copy;
    bool ok;

    if (!xs_indirect_stage_read_only(words, bytes, XS_INDIRECT_SSBO)
            || xs_indirect_stage_read_only(words, bytes, XS_INDIRECT_TEXEL))
        return false;
    for (i = 5; i < count; i += words[i] >> 16)
    {
        if ((words[i] & 0xffff) != SpvOpDecorate || words[i + 2] != SpvDecorationNonWritable) continue;
        id = words[i + 1];
        words[i + 2] = SpvDecorationCoherent;
        ok = !xs_indirect_stage_read_only(words, bytes, XS_INDIRECT_SSBO)
                && xs_indirect_stage_read_only(words, bytes, XS_INDIRECT_DOMAIN);
        words[i + 2] = SpvDecorationNonWritable;
        if (!ok) return false;
        break;
    }
    if (!id || !(copy = HeapAlloc(GetProcessHeap(), 0, bytes + 3 * sizeof(*words)))) return false;
    memcpy(copy, words, bytes);
    copy[count] = (3 << 16) | SpvOpStore;
    copy[count + 1] = id;
    copy[count + 2] = id;
    bytes += 3 * sizeof(*words);
    ok = !xs_indirect_stage_read_only(copy, bytes, XS_INDIRECT_SSBO)
            && !xs_indirect_stage_read_only(copy, bytes, XS_INDIRECT_DOMAIN);
    copy[count] = (3 << 16) | SpvOpCopyMemory;
    ok = ok && !xs_indirect_stage_read_only(copy, bytes, XS_INDIRECT_ADDRESS)
            && !xs_indirect_stage_read_only(copy, bytes, XS_INDIRECT_DOMAIN);
    copy[count] = (3 << 16) | SpvOpAtomicStore;
    ok = ok && !xs_indirect_stage_read_only(copy, bytes, XS_INDIRECT_ADDRESS)
            && !xs_indirect_stage_read_only(copy, bytes, XS_INDIRECT_DOMAIN);
    copy[count] = (3 << 16) | SpvOpImageWrite;
    ok = ok && !xs_indirect_stage_read_only(copy, bytes, XS_INDIRECT_ADDRESS)
            && !xs_indirect_stage_read_only(copy, bytes, XS_INDIRECT_DOMAIN);
    HeapFree(GetProcessHeap(), 0, copy);
    return ok;
}

/* gfx1030 wave32. Lanes 0..3 export a quad whose X offset comes from
 * root constant s10. Lanes 0 and 1 export the two triangles. */
static UINT32 mesh_code[] =
{
    0x36020081, 0x4a02020a, 0x7e020d01, 0x060202f3, 0x2c040081, 0x7e040d02,
    0x100404f4, 0x060404f3, 0x7e060280, 0x7e0802f2, 0xf80000cf, 0x04030201,
    0x7e0a02ff, 0x00200400, 0x7e0c02ff, 0x00200c01, 0x7d840080, 0x020a0b06,
    0xf8000941, 0x00000005, 0xbf810000,
};

/* s_load_dwordx4 s[4:7], s[0:1], s3, then export those bits to MRT0.
 * s0:1 name the root SRV and s3 supplies its draw-specific byte offset. */
static UINT32 pixel_code[] =
{
    0xf4080100, 0x06000000, 0xbf8cc07f, 0x7e000204, 0x7e020205, 0x7e040206,
    0x7e060207, 0xf800080f, 0x03020100, 0xbf810000,
};

int __cdecl main(int argc, char **argv)
{
    struct xs_root_param params[] = {
        {.type = D3D12_ROOT_PARAMETER_TYPE_SRV, .num_dwords = 2},
        {.type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .num_dwords = 2, .user_data_offset = 2},
    };
    struct xs_fssm_root_layout roots[] = {
        {.root_type = XS_ROOT_DESCRIPTOR, .num_sgprs = 2},
        {.root_type = XS_ROOT_CONSTANTS, .num_sgprs = 2, .first_user_data = 2, .root_slot = 1},
    };
    const struct xs_root_sig rs = {.params = params, .num_params = 2, .total_pc_const_bytes = 8, .vk_set_count = 2};
    bool ssbo = argc == 4 && !strcmp(argv[3], "--ordinary-ssbo");
    bool ordinary = ssbo || (argc == 4 && !strcmp(argv[3], "--ordinary"));
    bool shared_guest = argc == 4 && !strcmp(argv[3], "--shared-guest-records");
    bool shared_table = argc == 4 && !strcmp(argv[3], "--shared-table-records");
    bool address_guest = argc == 4 && !strcmp(argv[3], "--address-guest-records");
    bool address_table = argc == 4 && !strcmp(argv[3], "--address-table-records");
    bool addresses = address_guest || address_table;
    bool guest = shared_guest || address_guest || (argc == 4 && !strcmp(argv[3], "--guest-records"));
    bool table = shared_table || address_table || (argc == 4 && !strcmp(argv[3], "--table-records"));
    /* The guest fixture's two host constants occupy one 16-byte row. */
    const struct xs_mesh_batch_shader batch = {5, 15, (table ? 5 : guest ? 4 : 2)
            + (addresses ? WINE_D3D12_MESH_BATCH_ADDRESS_DWORDS : shared_guest || shared_table),
            shared_guest || shared_table, addresses, table ? 20 : 16};
    const struct xs_mesh_batch_shader collision = {5, 0, 2, false}, short_record = {5, 15, 1, false};
    struct xs_fssm_program prog = {.stage = XS_STAGE_MS, .wave32 = true, .num_vgprs = 8, .num_sgprs = 16,
            .root_layout = roots, .root_layout_count = 2, .ms_group_lanes = 32, .ms_hlsl_threads = 4,
            .ms_max_verts = 4, .ms_max_prims = 2};
    struct xs_spirv_result result;
    FILE *file;

    if (argc != 3 && !ordinary && !guest && !table)
    {
        fprintf(stderr, "usage: mesh-record-translate mesh.spv pixel.spv "
                "[--ordinary|--ordinary-ssbo|--guest-records|--table-records|--shared-guest-records|--shared-table-records"
                "|--address-guest-records|--address-table-records]\n");
        return 2;
    }
    for (unsigned int i = 0; i < 2; ++i)
    {
        prog.stage = i ? XS_STAGE_PS : XS_STAGE_MS;
        prog.code = i ? pixel_code : mesh_code;
        prog.code_dwords = i ? ARRAY_SIZE(pixel_code) : ARRAY_SIZE(mesh_code);
        if (!(ordinary ? xs_spirv_compile_fssm(&prog, &rs, ssbo ? XS_SHADER_SSBO_ROOT_SRV : 0, &result)
                : xs_spirv_compile_mesh_batch(&prog, &rs, 0, &batch, &result)) || result.unhandled_total)
            return 1;
        if (ssbo && i && !check_ssbo_access(result.words, result.word_count)) return 1;
        if (addresses && (!xs_indirect_stage_read_only(result.words, result.word_count * sizeof(UINT32), XS_INDIRECT_ADDRESS)
                || xs_indirect_stage_read_only(result.words, result.word_count * sizeof(UINT32), XS_INDIRECT_SSBO)))
            return 1;
        if (!(file = fopen(argv[i + 1], "wb"))) return 1;
        if (fwrite(result.words, sizeof(UINT32), result.word_count, file) != result.word_count)
            return 1;
        fclose(file);
        HeapFree(GetProcessHeap(), 0, result.words);
    }
    if (ordinary) return 0;
    if (xs_spirv_compile_mesh_batch(&prog, &rs, 0, &collision, &result)
            || xs_spirv_compile_mesh_batch(&prog, &rs, 0, &short_record, &result))
        return 1;
    puts("Translated both stages and rejected a colliding location and a short record.");
    return 0;
}

/*
 * Xbox Series X|S Scarlett Shader Container Parser
 * Supports DXBC -> ISG1/OSG1/PSG1 -> DXIL/XDAT -> XBCH (zlib inflate) -> FSSM v6 & ACCC/FSPX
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
#include "sha256.h"
#include <zlib.h>

WINE_DEFAULT_DEBUG_CHANNEL(d3d12_xs);

#define FSSM_ABSENT 0xdeadbeefdeadbeefull
#define MAX_INFLATED_FSSM (16u * 1024u * 1024u)

static UINT16 rd_u16(const BYTE *p, SIZE_T off)
{
    UINT16 v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static UINT32 rd_u32(const BYTE *p, SIZE_T off)
{
    UINT32 v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static INT32 rd_i32(const BYTE *p, SIZE_T off)
{
    INT32 v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static UINT64 rd_u64(const BYTE *p, SIZE_T off)
{
    UINT64 v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static enum xs_hw_stage stage_from_dxil_kind(UINT32 kind)
{
    switch (kind)
    {
    case 0:  return XS_STAGE_PS;
    case 1:  return XS_STAGE_VS;
    case 2:  return XS_STAGE_GS;
    case 3:  return XS_STAGE_HS;
    case 4:  return XS_STAGE_DS;
    case 5:  return XS_STAGE_CS;
    case 13: return XS_STAGE_MS;
    case 14: return XS_STAGE_AS;
    default: return XS_STAGE_UNKNOWN;
    }
}

static void parse_sig_chunk(const BYTE *pay, SIZE_T size, bool is_v1,
        struct xs_sig_elem *elems, UINT32 *count_out)
{
    UINT32 count, tbl_off, row_sz, i, out_n = 0;
    *count_out = 0;
    if (size < 8) return;

    count = rd_u32(pay, 0);
    tbl_off = rd_u32(pay, 4);
    row_sz = is_v1 ? 32u : 24u;
    if (count > XS_MAX_SIG_ELEMS) count = XS_MAX_SIG_ELEMS;

    for (i = 0; i < count; ++i)
    {
        SIZE_T row = (SIZE_T)tbl_off + (SIZE_T)i * row_sz;
        UINT32 stream = 0, name_off, sem_idx, sv, ctype, reg;
        UINT8 mask, rw;
        struct xs_sig_elem *e;

        if (row + row_sz > size) break;
        if (is_v1)
        {
            stream   = rd_u32(pay, row + 0);
            name_off = rd_u32(pay, row + 4);
            sem_idx  = rd_u32(pay, row + 8);
            sv       = rd_u32(pay, row + 12);
            ctype    = rd_u32(pay, row + 16);
            reg      = rd_u32(pay, row + 20);
            mask     = pay[row + 24];
            rw       = pay[row + 25];
        }
        else
        {
            name_off = rd_u32(pay, row + 0);
            sem_idx  = rd_u32(pay, row + 4);
            sv       = rd_u32(pay, row + 8);
            ctype    = rd_u32(pay, row + 12);
            reg      = rd_u32(pay, row + 16);
            mask     = pay[row + 20];
            rw       = pay[row + 21];
        }

        e = &elems[out_n++];
        memset(e, 0, sizeof(*e));
        e->stream = stream;
        e->semantic_index = sem_idx;
        e->system_value = sv;
        e->comp_type = ctype;
        e->reg = reg;
        e->mask = mask;
        e->rw_mask = rw;

        if (name_off < size)
        {
            SIZE_T max_len = size - name_off;
            SIZE_T k;
            if (max_len > sizeof(e->semantic_name) - 1) max_len = sizeof(e->semantic_name) - 1;
            for (k = 0; k < max_len && pay[name_off + k]; ++k)
                e->semantic_name[k] = (char)pay[name_off + k];
            e->semantic_name[k] = 0;
        }
    }
    *count_out = out_n;
}

/* PSV0 = dword size + pipeline state validation runtime info. From its version 2 (48 bytes) on it carries the
 * HLSL numthreads at +36/+40/+44, with the shader kind at +24. The FSSM stage record has the same thread
 * count for a mesh program, but only this one is defined by a public format. */
static void parse_psv0_mesh_threads(const BYTE *pay, SIZE_T size, struct xs_fssm_program *out)
{
    UINT32 info_size, x, y, z;
    UINT64 n;

    if (size < 4) return;
    info_size = rd_u32(pay, 0);
    if (info_size < 48 || info_size > size - 4) return;
    if (pay[4 + 24] != 13) return; /* not a mesh shader */
    x = rd_u32(pay, 4 + 36);
    y = rd_u32(pay, 4 + 40);
    z = rd_u32(pay, 4 + 44);
    if (x > 0xffffu || y > 0xffffu || z > 0xffffu) return;
    n = (UINT64)x * y * z;
    if (n && n <= 0xffffu) out->ms_hlsl_threads = (UINT16)n;
}

/* The console tessellation compiler emits mesh entry points in the MST_DS_
 * family. Use the actual PSV entry string, never a path or an incidental
 * occurrence in the program. Older runtime info has no entry name. */
bool xs_dxbc_is_domain_mesh(const void *blob, SIZE_T size)
{
    static const char prefix[] = "MST_DS_";
    const BYTE *data = blob;
    UINT32 total, parts, i;

    if (!data || size < 32 || memcmp(data, "DXBC", 4)) return false;
    total = rd_u32(data, 24);
    parts = rd_u32(data, 28);
    if (total < 32 || total > size || parts > (total - 32) / 4 || parts > 64) return false;
    for (i = 0; i < parts; ++i)
    {
        UINT32 off = rd_u32(data, 32 + 4 * i), bytes, info, entry, resources, stride, strings;
        const BYTE *p;
        SIZE_T pos;

        if (off < 32 + 4 * parts || off > total - 8 || memcmp(data + off, "PSV0", 4)) continue;
        bytes = rd_u32(data, off + 4);
        if (bytes < 4 || bytes > total - off - 8) return false;
        p = data + off + 8;
        info = rd_u32(p, 0);
        if (info < 52 || info > bytes - 4 || p[4 + 24] != 13) return false;
        entry = rd_u32(p, 4 + 48);
        pos = 4 + info;
        if (bytes - pos < 4) return false;
        resources = rd_u32(p, pos);
        pos += 4;
        if (resources)
        {
            if (bytes - pos < 4) return false;
            stride = rd_u32(p, pos);
            pos += 4;
            if (!stride || resources > (bytes - pos) / stride) return false;
            pos += resources * stride;
        }
        if (bytes - pos < 4) return false;
        strings = rd_u32(p, pos);
        pos += 4;
        if (strings > bytes - pos || entry >= strings || strings - entry <= sizeof(prefix)) return false;
        p += pos + entry;
        return !memcmp(p, prefix, sizeof(prefix) - 1) && p[sizeof(prefix) - 1]
                && memchr(p, 0, strings - entry) != NULL;
    }
    return false;
}

static voidpf xs_zalloc(voidpf opaque, uInt items, uInt size)
{
    return HeapAlloc(GetProcessHeap(), 0, (SIZE_T)items * size);
}

static void xs_zfree(voidpf opaque, voidpf addr)
{
    if (addr) HeapFree(GetProcessHeap(), 0, addr);
}

static bool inflate_xbch(const BYTE *src, SIZE_T src_size, BYTE **out_buf, SIZE_T *out_size)
{
    UINT64 packed_sz, unpacked_sz;
    BYTE *dst;
    z_stream zs;
    int zr;

    if (src_size < 0x18 || memcmp(src, "XBCH", 4) != 0)
        return false;

    packed_sz = rd_u64(src, 0x08);
    unpacked_sz = rd_u64(src, 0x10);
    if (!unpacked_sz || unpacked_sz > MAX_INFLATED_FSSM)
        return false;
    if (0x18 + packed_sz > src_size)
        return false;

    dst = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)unpacked_sz);
    if (!dst) return false;

    memset(&zs, 0, sizeof(zs));
    zs.zalloc = xs_zalloc;
    zs.zfree  = xs_zfree;
    zs.next_in = (Bytef *)(src + 0x18);
    zs.avail_in = (uInt)packed_sz;
    zs.next_out = dst;
    zs.avail_out = (uInt)unpacked_sz;

    zr = inflateInit(&zs);
    if (zr != Z_OK)
    {
        HeapFree(GetProcessHeap(), 0, dst);
        return false;
    }

    zr = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    if (zr != Z_STREAM_END && zr != Z_OK)
    {
        WARN("XBCH zlib inflate failed zr=%d (packed=%I64u unpacked=%I64u)\n", zr, packed_sz, unpacked_sz);
        HeapFree(GetProcessHeap(), 0, dst);
        return false;
    }

    *out_buf = dst;
    *out_size = (SIZE_T)unpacked_sz;
    return true;
}

static bool parse_fssm_blob(const BYTE *fssm, SIZE_T fssm_size, enum xs_hw_stage expected_stage,
        struct xs_fssm_program *out)
{
    static const struct { enum xs_hw_stage stage; SIZE_T slot_off; } slot_map[] =
    {
        { XS_STAGE_VS, 0x28 },
        { XS_STAGE_PS, 0x30 },
        { XS_STAGE_MS, 0x48 },
        { XS_STAGE_CS, 0x60 },
        { XS_STAGE_GS, 0x20 },
        { XS_STAGE_HS, 0x10 },
        { XS_STAGE_DS, 0x08 }, /* LS/DS */
    };
    const BYTE *pay;
    SIZE_T pay_size;
    UINT64 rec_off = FSSM_ABSENT;
    enum xs_hw_stage found_stage = XS_STAGE_UNKNOWN;
    UINT64 code_off, code_size, rl_off, ur_off;
    UINT32 flags, rl_cnt, ur_cnt, regs, i;
    SIZE_T E;

    if (fssm_size < 0x80 || memcmp(fssm, "FSSM", 4) != 0)
        return false;

    pay = fssm + 0x10;
    pay_size = fssm_size - 0x10;

    /* Pick the slot matching expected_stage first; otherwise first present slot */
    for (i = 0; i < ARRAY_SIZE(slot_map); ++i)
    {
        UINT64 ro;
        if (slot_map[i].slot_off + 8 > pay_size) continue;
        ro = rd_u64(pay, slot_map[i].slot_off);
        if (ro == FSSM_ABSENT || ro + 0x54 > pay_size) continue;

        if (expected_stage != XS_STAGE_UNKNOWN && slot_map[i].stage == expected_stage)
        {
            rec_off = ro;
            found_stage = slot_map[i].stage;
            break;
        }
        if (rec_off == FSSM_ABSENT)
        {
            rec_off = ro;
            found_stage = slot_map[i].stage;
        }
    }

    if (rec_off == FSSM_ABSENT || found_stage == XS_STAGE_UNKNOWN)
        return false;

    code_off  = rd_u64(pay, (SIZE_T)rec_off + 0x00);
    code_size = rd_u64(pay, (SIZE_T)rec_off + 0x08);
    flags     = rd_u32(pay, (SIZE_T)rec_off + 0x14);
    rl_off    = rd_u64(pay, (SIZE_T)rec_off + 0x28);
    ur_off    = rd_u64(pay, (SIZE_T)rec_off + 0x30);
    rl_cnt    = rd_u32(pay, (SIZE_T)rec_off + 0x38);
    ur_cnt    = rd_u32(pay, (SIZE_T)rec_off + 0x3c);
    out->lds_bytes = rd_u32(pay, (SIZE_T)rec_off + 0x4c);
    regs      = rd_u32(pay, (SIZE_T)rec_off + 0x50);

    if (code_off + code_size > pay_size || code_size < 4 || (code_size & 3))
        return false;

    out->stage = found_stage;
    out->wave32 = !!(flags & (1u << 5));
    out->scratch_per_wave_kib = ((UINT64)rd_u32(pay, (SIZE_T)rec_off + 0x48) * (out->wave32 ? 32 : 64) + 1023) / 1024;
    out->scratch_size_known = true;
    out->num_vgprs = (regs & 0x3ffu);
    out->num_sgprs = ((regs >> 20) & 0xffu);
    if (out->num_vgprs < 16) out->num_vgprs = 16;
    if (out->num_sgprs < 16) out->num_sgprs = 16;

    out->code_dwords = (UINT32)(code_size / 4);
    out->code = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)code_size);
    if (!out->code) return false;
    memcpy(out->code, pay + code_off, (SIZE_T)code_size);

    /* Root layout table (20 B entries) */
    if (rl_off != FSSM_ABSENT && rl_cnt)
    {
        if (rl_cnt > XS_MAX_ROOT_LAYOUT) rl_cnt = XS_MAX_ROOT_LAYOUT;
        out->root_layout = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, rl_cnt * sizeof(*out->root_layout));
        if (out->root_layout)
        {
            for (i = 0; i < rl_cnt && rl_off + (SIZE_T)(i + 1) * 20 <= pay_size; ++i)
            {
                SIZE_T at = (SIZE_T)rl_off + (SIZE_T)i * 20;
                out->root_layout[i].root_type           = rd_u32(pay, at + 0);
                out->root_layout[i].table_offset_dwords = rd_u32(pay, at + 4);
                out->root_layout[i].num_sgprs           = rd_u32(pay, at + 8);
                out->root_layout[i].base_reg            = rd_u32(pay, at + 12);
                out->root_layout[i].first_user_data     = pay[at + 16];
                out->root_layout[i].root_slot           = pay[at + 17];
                out->root_layout_count++;
            }
        }
    }

    /* Used resource table (20 B entries) */
    if (ur_off != FSSM_ABSENT && ur_cnt)
    {
        if (ur_cnt > XS_MAX_USED_RES) ur_cnt = XS_MAX_USED_RES;
        out->used_res = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ur_cnt * sizeof(*out->used_res));
        if (out->used_res)
        {
            for (i = 0; i < ur_cnt && ur_off + (SIZE_T)(i + 1) * 20 <= pay_size; ++i)
            {
                SIZE_T at = (SIZE_T)ur_off + (SIZE_T)i * 20;
                out->used_res[i].res_type            = pay[at + 0];
                out->used_res[i].root_type           = pay[at + 1];
                out->used_res[i].table_offset_dwords = rd_u32(pay, at + 4);
                out->used_res[i].lower_bound         = rd_u32(pay, at + 8);
                out->used_res[i].stride              = rd_u32(pay, at + 12);
                out->used_res[i].desc_dwords         = pay[at + 16];
                out->used_res[i].first_user_data     = pay[at + 17];
                out->used_res[i].root_slot           = pay[at + 18];
                out->used_res_count++;
            }
        }
    }

    E = (SIZE_T)rec_off + 0x54;

    if (found_stage == XS_STAGE_PS)
    {
        if (E + 0x14c <= pay_size)
        {
            UINT32 cnt = rd_u32(pay, E + 0x124);
            UINT32 patch_dwords = rd_u32(pay, E + 0x148);
            if (cnt > XS_MAX_SIG_ELEMS) cnt = XS_MAX_SIG_ELEMS;
            out->ps_input_count = cnt;
            for (i = 0; i < cnt; ++i)
            {
                SIZE_T at = E + 0x24 + i * 8;
                out->ps_inputs[i].usage       = pay[at + 0];
                out->ps_inputs[i].sig_row     = pay[at + 1];
                out->ps_inputs[i].mask        = pay[at + 2];
                out->ps_inputs[i].attr        = pay[at + 3];
                out->ps_inputs[i].default_val = pay[at + 4];
                out->ps_inputs[i].second_row  = pay[at + 5];
                out->ps_inputs[i].param_slot  = pay[at + 6];
                out->ps_inputs[i].flags       = pay[at + 7];
            }
            out->spi_ps_input_addr = rd_u32(pay, E + 0x134);
            out->db_shader_control = rd_u32(pay, E + 0x138);

            /* Patch all active MRT export sites with slot 9 (32_ABGR full 32-bit export) */
            if (patch_dwords > 0 && patch_dwords <= 10)
            {
                for (i = 0; i < 8; ++i)
                {
                    SIZE_T patch_base = E + 0x14c + (SIZE_T)i * (4 + 10 * 10 * 4);
                    INT32 code_dw_off;
                    if (patch_base + 4 + 10 * 10 * 4 > pay_size) break;
                    code_dw_off = rd_i32(pay, patch_base);
                    if (code_dw_off >= 0 && (UINT32)code_dw_off + patch_dwords <= out->code_dwords)
                    {
                        SIZE_T slot9 = patch_base + 4 + 9 * 10 * 4;
                        memcpy(&out->code[code_dw_off], pay + slot9, patch_dwords * 4);
                    }
                }
            }
        }
    }
    else if (found_stage == XS_STAGE_VS)
    {
        if (E + 0x18c <= pay_size)
        {
            UINT32 ic = rd_u32(pay, E + 0xc4);
            UINT32 oc = rd_u32(pay, E + 0x188);
            if (ic > XS_MAX_SIG_ELEMS) ic = XS_MAX_SIG_ELEMS;
            if (oc > XS_MAX_SIG_ELEMS) oc = XS_MAX_SIG_ELEMS;
            out->vs_input_count = ic;
            out->vs_output_count = oc;
            for (i = 0; i < ic; ++i)
            {
                SIZE_T at = E + 0x24 + i * 5;
                out->vs_inputs[i].usage        = pay[at + 0];
                out->vs_inputs[i].row          = pay[at + 1];
                out->vs_inputs[i].mask         = pay[at + 2];
                out->vs_inputs[i].vgpr0        = pay[at + 3];
                out->vs_inputs[i].highest_chan = pay[at + 4];
            }
            for (i = 0; i < oc; ++i)
            {
                SIZE_T at = E + 0xc8 + i * 6;
                out->vs_outputs[i].usage = pay[at + 0];
                out->vs_outputs[i].row   = pay[at + 1];
                out->vs_outputs[i].param = pay[at + 2];
                out->vs_outputs[i].row2  = pay[at + 3];
                out->vs_outputs[i].slot  = pay[at + 4];
                out->vs_outputs[i].flags = pay[at + 5];
            }
        }
        if (E + 0x1a4 <= pay_size)
            out->pa_cl_vs_out_cntl = rd_u32(pay, E + 0x1a0);
    }
    else if (found_stage == XS_STAGE_CS)
    {
        if (E + 0x34 <= pay_size)
        {
            out->cs_rsrc2      = rd_u32(pay, E + 0x24);
            out->cs_threads[0] = rd_u32(pay, E + 0x28);
            out->cs_threads[1] = rd_u32(pay, E + 0x2c);
            out->cs_threads[2] = rd_u32(pay, E + 0x30);
        }
        if (!out->lds_bytes)
            out->lds_bytes = ((out->cs_rsrc2 >> 15) & 0x1ffu) * 512u;
        if (!out->cs_threads[0]) out->cs_threads[0] = 64;
        if (!out->cs_threads[1]) out->cs_threads[1] = 1;
        if (!out->cs_threads[2]) out->cs_threads[2] = 1;
    }
    else if (found_stage == XS_STAGE_MS)
    {
        if (E + 0x450 <= pay_size)
        {
            UINT32 oc = rd_u32(pay, E + 0x188);
            /* The NGG register block places PA_CL_VS_OUT_CNTL immediately
             * after SPI_VS_OUT_CONFIG and SPI_SHADER_POS_FORMAT. */
            out->pa_cl_vs_out_cntl = rd_u32(pay, E + 0x194);
            if (oc > XS_MAX_SIG_ELEMS) oc = XS_MAX_SIG_ELEMS;
            out->vs_output_count = oc;
            for (i = 0; i < oc; ++i)
            {
                SIZE_T at = E + 0xc8 + i * 6;
                out->vs_outputs[i].usage = pay[at + 0];
                out->vs_outputs[i].row   = pay[at + 1];
                out->vs_outputs[i].param = pay[at + 2];
                out->vs_outputs[i].row2  = pay[at + 3];
                out->vs_outputs[i].slot  = pay[at + 4];
                out->vs_outputs[i].flags = pay[at + 5];
            }
            out->ms_group_lanes  = rd_u16(pay, E + 0x448);
            out->ms_max_verts    = rd_u16(pay, E + 0x44a);
            out->ms_max_prims    = rd_u16(pay, E + 0x44c);
            out->ms_user_sgprs   = pay[E + 0x44e];
            out->ms_out_topology = pay[E + 0x44f];
        }
        if (!out->ms_group_lanes) out->ms_group_lanes = 64;
        if (!out->ms_max_verts) out->ms_max_verts = 64;
        if (!out->ms_max_prims) out->ms_max_prims = 64;
    }

    return true;
}

static bool parse_fspx_blob(const BYTE *part, SIZE_T part_size, struct xs_fssm_program *out)
{
    UINT32 count, i;
    const BYTE *pkt = NULL, *code = NULL, *meta = NULL;
    SIZE_T pkt_sz = 0, code_sz = 0, meta_sz = 0;

    if (part_size < 0x10 || memcmp(part, "FSPX", 4) != 0 || rd_u32(part, 4) != 1)
        return false;
    count = rd_u32(part, 8);
    if (count > 64) return false;

    for (i = 0; i < count && 0x10 + (SIZE_T)(i + 1) * 16 <= part_size; ++i)
    {
        UINT32 kind = rd_u32(part, 0x10 + i * 16 + 0);
        UINT32 off  = rd_u32(part, 0x10 + i * 16 + 4);
        UINT32 sz   = rd_u32(part, 0x10 + i * 16 + 8);
        if ((SIZE_T)off + sz > part_size) continue;
        if (kind == 0) { pkt = part + off; pkt_sz = sz; }
        else if (kind == 6) { code = part + off; code_sz = sz; }
        else if (kind == 7) { meta = part + off; meta_sz = sz; }
    }
    if (!pkt || pkt_sz < 0x1c || !code || code_sz < 4 || (code_sz & 3))
        return false;

    out->stage = XS_STAGE_CS;
    out->cs_threads[0] = rd_u16(pkt, 0x0c);
    out->cs_threads[1] = rd_u16(pkt, 0x0e);
    out->cs_threads[2] = rd_u16(pkt, 0x10);
    if (!out->cs_threads[0]) out->cs_threads[0] = 64;
    if (!out->cs_threads[1]) out->cs_threads[1] = 1;
    if (!out->cs_threads[2]) out->cs_threads[2] = 1;
    out->wave32 = !!(rd_u16(pkt, 0x12) & (1u << 4));
    out->cs_rsrc2 = rd_u32(pkt, 0x18);
    out->scratch_size_known = !(out->cs_rsrc2 & 1u);
    out->lds_bytes = ((out->cs_rsrc2 >> 15) & 0x1ffu) * 512u;
    /* The FSPX packet does not supply a VGPR count. */
    out->num_vgprs = 0;
    out->num_sgprs = 64;

    out->code_dwords = (UINT32)(code_sz / 4);
    out->code = HeapAlloc(GetProcessHeap(), 0, code_sz);
    if (!out->code) return false;
    memcpy(out->code, code, code_sz);

    if (meta && meta_sz >= 0x18)
    {
        UINT32 max_entries = (UINT32)((meta_sz - 0x18) / 32u);
        SIZE_T pos = 0x18;
        if (max_entries > XS_MAX_USED_RES) max_entries = XS_MAX_USED_RES;
        if (max_entries > 0)
        {
            out->used_res = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, max_entries * sizeof(*out->used_res));
            out->root_layout = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, max_entries * sizeof(*out->root_layout));
        }
        while (pos + 32 <= meta_sz && out->used_res && out->root_layout)
        {
            UINT32 tag = rd_u32(meta, pos);
            if (tag == 0x43) break;
            if (tag == 0x41 && out->used_res_count < max_entries)
            {
                struct xs_fssm_used_res *u = &out->used_res[out->used_res_count++];
                UINT32 sgprs = 0;
                u->res_type            = meta[pos + 4];
                u->root_type           = meta[pos + 5];
                u->table_offset_dwords = rd_u32(meta, pos + 8);
                u->lower_bound         = rd_u32(meta, pos + 12);
                u->view_dim            = rd_u32(meta, pos + 16);
                u->desc_dwords         = meta[pos + 20];
                u->first_user_data     = meta[pos + 21];
                u->root_slot           = meta[pos + 22];

                if (u->root_type == XS_ROOT_TABLE) sgprs = 1;
                else if (u->root_type == XS_ROOT_DESCRIPTOR) sgprs = 2;
                else if (u->root_type == XS_ROOT_CONSTANTS) sgprs = u->desc_dwords;
                else if (u->root_type == XS_ROOT_RESOURCE_HEAP || u->root_type == XS_ROOT_SAMPLER_HEAP) sgprs = 1;

                if (sgprs > 0 && out->root_layout_count < max_entries)
                {
                    UINT32 k;
                    bool dup = false;
                    for (k = 0; k < out->root_layout_count; ++k)
                        if (out->root_layout[k].root_slot == u->root_slot) { dup = true; break; }
                    if (!dup)
                    {
                        struct xs_fssm_root_layout *rl = &out->root_layout[out->root_layout_count++];
                        rl->root_type = u->root_type;
                        rl->table_offset_dwords = 0;
                        rl->num_sgprs = sgprs;
                        rl->base_reg = u->lower_bound;
                        rl->first_user_data = u->first_user_data;
                        rl->root_slot = u->root_slot;
                    }
                }
            }
            pos += 32;
        }
    }
    return true;
}

struct xs_known_shader
{
    SIZE_T size;
    BYTE hash[16];
    BYTE sha256[32];
};

static UINT32 match_known_shader(const char *enabled, const struct xs_known_shader *shaders,
        UINT32 count, const void *blob, SIZE_T size)
{
    const BYTE *data = blob;
    BYTE digest[32];
    UINT32 i;

    if (!enabled || strcmp(enabled, "1") || !data || size < 20 || memcmp(data, "DXBC", 4)) return 0;
    for (i = 0; i < count; ++i)
    {
        if (size != shaders[i].size || memcmp(data + 4, shaders[i].hash, sizeof(shaders[i].hash))) continue;
        xs_sha256(blob, size, digest);
        if (!memcmp(digest, shaders[i].sha256, sizeof(digest))) return i + 1;
    }
    return 0;
}

/* Match the complete guest containers before selecting reduction trees. */
UINT32 xs_water_light_variant(const void *blob, SIZE_T size)
{
    static const struct xs_known_shader shaders[] =
    {
        {12216, {0x24,0x12,0x6c,0x14,0xdc,0x76,0x19,0xb0,0x82,0xef,0x57,0x12,0x96,0x03,0x88,0x90},
         {0x4e,0xfd,0x01,0x5d,0xf7,0x6c,0xcc,0xb2,0x12,0x21,0x97,0x13,0x3b,0x7d,0xc5,0x04,
          0x1e,0x9e,0x19,0xbf,0x40,0x31,0xaa,0x38,0x88,0x1b,0xc4,0x83,0x7e,0xa0,0xbf,0x8b}},
        {18016, {0x70,0x99,0xa5,0x7f,0xde,0xd1,0x42,0x61,0x3b,0x44,0xf4,0x10,0x46,0x3d,0x6b,0xe6},
         {0x0a,0x92,0x71,0x42,0x8c,0x6a,0x5a,0x62,0x2e,0xcc,0xf3,0x35,0x22,0x3f,0x1b,0x5c,
          0x20,0x7e,0xce,0x81,0xfa,0x23,0x1a,0x4f,0x3f,0xaf,0xf0,0x3a,0xdf,0xb6,0x4c,0x03}},
    };
    return match_known_shader(XS_GETENV("XS_WATER_WAVE_EXACT"), shaders, ARRAY_SIZE(shaders), blob, size);
}

UINT32 xs_irradiance_variant(const void *blob, SIZE_T size)
{
    /* CS_Shade and CS_ShadeSecondary. */
    static const struct xs_known_shader shaders[] =
    {
        {58880, {0xf2,0xdd,0x09,0xfc,0x9e,0xe8,0x19,0xe1,0x77,0xe8,0x43,0xfd,0x98,0x16,0xcd,0x0e},
         {0x8d,0x74,0x6d,0x01,0x9f,0x5c,0xe5,0xd4,0xad,0x4d,0xf5,0xb3,0x59,0x88,0xf7,0xd9,
          0x92,0x67,0x59,0x51,0x68,0xba,0xc3,0x36,0x12,0x3b,0x96,0x45,0xc4,0x5f,0xa9,0xda}},
        {53736, {0x89,0xa7,0xc0,0xc9,0x80,0x1f,0x34,0x10,0x3a,0xde,0x39,0xdf,0xec,0x00,0x47,0x36},
         {0xc5,0xaf,0xcb,0x5c,0xe9,0x69,0x8f,0x7e,0xce,0xc0,0x9a,0x02,0x5d,0x8f,0x55,0x07,
          0x5f,0x2c,0xc6,0x57,0xfd,0xbd,0x6b,0x56,0x4d,0xcf,0x34,0xf1,0x9a,0xec,0x1b,0x44}},
    };
    return match_known_shader(XS_GETENV("XS_IRRADIANCE_EXACT"), shaders, ARRAY_SIZE(shaders), blob, size);
}

bool xs_dxbc_parse_fssm(const void *blob, SIZE_T size, enum xs_hw_stage expected_stage,
        struct xs_fssm_program *out)
{
    const BYTE *data = (const BYTE *)blob;
    UINT32 total_size, part_count, i;
    const BYTE *dxil_part = NULL, *accc_part = NULL;
    SIZE_T dxil_size = 0, accc_size = 0;
    bool has_shdr_shex = false;

    if (!blob || size < 4 || !out) return false;
    memset(out, 0, sizeof(*out));

    /* Raw SPIR-V passthrough? */
    if (size >= 20 && rd_u32(data, 0) == 0x07230203u)
    {
        out->is_raw_spirv = true;
        out->stage = expected_stage;
        return true;
    }

    /* Standalone raw FSSM or XBCH container? */
    if (size >= 0x80 && memcmp(data, "FSSM", 4) == 0)
        return parse_fssm_blob(data, size, expected_stage, out);
    if (size >= 0x20 && memcmp(data, "XBCH", 4) == 0)
    {
        BYTE *fssm = NULL;
        SIZE_T fssm_sz = 0;
        if (inflate_xbch(data, size, &fssm, &fssm_sz))
        {
            bool ok = parse_fssm_blob(fssm, fssm_sz, expected_stage, out);
            HeapFree(GetProcessHeap(), 0, fssm);
            return ok;
        }
        return false;
    }

    if (size < 0x20 || memcmp(data, "DXBC", 4) != 0)
        return false;

    memcpy(out->hash, data + 4, 16);
    if (expected_stage == XS_STAGE_CS)
    {
        out->water_light_variant = xs_water_light_variant(blob, size);
        out->irradiance_variant = xs_irradiance_variant(blob, size);
    }
    total_size = rd_u32(data, 0x18);
    part_count = rd_u32(data, 0x1c);
    if (total_size > size || total_size < 0x20 || part_count > 64)
        return false;
    if (0x20 + (SIZE_T)part_count * 4 > total_size)
        return false;

    for (i = 0; i < part_count; ++i)
    {
        UINT32 off = rd_u32(data, 0x20 + i * 4);
        UINT32 psize;
        const BYTE *tag, *pay;
        if (off + 8 > total_size) continue;
        tag = data + off;
        psize = rd_u32(data, off + 4);
        if ((SIZE_T)off + 8 + psize > total_size) continue;
        pay = data + off + 8;

        if (memcmp(tag, "ISG1", 4) == 0) parse_sig_chunk(pay, psize, true, out->inputs, &out->input_count);
        else if (memcmp(tag, "ISGN", 4) == 0 && !out->input_count) parse_sig_chunk(pay, psize, false, out->inputs, &out->input_count);
        else if (memcmp(tag, "OSG1", 4) == 0) parse_sig_chunk(pay, psize, true, out->outputs, &out->output_count);
        else if (memcmp(tag, "OSGN", 4) == 0 && !out->output_count) parse_sig_chunk(pay, psize, false, out->outputs, &out->output_count);
        else if (memcmp(tag, "PSG1", 4) == 0) parse_sig_chunk(pay, psize, true, out->prim_outputs, &out->prim_output_count);
        else if (memcmp(tag, "PSV0", 4) == 0) parse_psv0_mesh_threads(pay, psize, out);
        else if (memcmp(tag, "HASH", 4) == 0 && psize >= 20) memcpy(out->hash, pay + 4, 16);
        else if (memcmp(tag, "DXIL", 4) == 0) { dxil_part = pay; dxil_size = psize; }
        else if (memcmp(tag, "ACCC", 4) == 0) { accc_part = pay; accc_size = psize; }
        else if (memcmp(tag, "SHDR", 4) == 0 || memcmp(tag, "SHEX", 4) == 0) has_shdr_shex = true;
    }

    if (accc_part && accc_size >= 16 && memcmp(accc_part, "FSPX", 4) == 0)
        return parse_fspx_blob(accc_part, accc_size, out);

    if (dxil_part && dxil_size >= 0x24)
    {
        enum xs_hw_stage hdr_stage = stage_from_dxil_kind(rd_u32(dxil_part, 0) >> 16);
        if (expected_stage == XS_STAGE_UNKNOWN) expected_stage = hdr_stage;

        if (memcmp(dxil_part + 0x18, "XDAT", 4) == 0)
        {
            UINT32 ecnt = rd_u32(dxil_part, 0x1c);
            UINT32 eoff = rd_u32(dxil_part, 0x20);
            if (ecnt > 64) ecnt = 64;

            for (i = 0; i < ecnt && (SIZE_T)eoff + (SIZE_T)(i + 1) * 12 <= dxil_size; ++i)
            {
                UINT32 kind = rd_u32(dxil_part, eoff + i * 12 + 0);
                UINT32 poff = rd_u32(dxil_part, eoff + i * 12 + 4);
                UINT32 psz  = rd_u32(dxil_part, eoff + i * 12 + 8);
                if ((SIZE_T)poff + psz > dxil_size) continue;

                if (kind == 13) /* XBCH compressed FSSM */
                {
                    BYTE *fssm = NULL;
                    SIZE_T fssm_sz = 0;
                    if (inflate_xbch(dxil_part + poff, psz, &fssm, &fssm_sz))
                    {
                        bool ok = parse_fssm_blob(fssm, fssm_sz, expected_stage, out);
                        HeapFree(GetProcessHeap(), 0, fssm);
                        if (ok) return true;
                    }
                }
                else if (kind == 12) /* raw uncompressed FSSM */
                {
                    if (parse_fssm_blob(dxil_part + poff, psz, expected_stage, out))
                        return true;
                }
            }
            return false;
        }
        else
        {
            /* Standard PC DXIL without XDAT -> let vkd3d compile it directly */
            out->is_pc_dxbc = true;
            out->stage = expected_stage;
            return true;
        }
    }

    if (has_shdr_shex)
    {
        out->is_pc_dxbc = true;
        out->stage = expected_stage;
        return true;
    }

    return false;
}

/* Use a common vector width at both ends of a mesh pipeline. Packed half
 * pairs occupy hardware parameter slots, not the logical signature rows. */
UINT32 xs_mesh_output_width(const struct xs_fssm_program *p, UINT32 index)
{
    const struct xs_fssm_vs_output *out = &p->vs_outputs[index];
    UINT32 i, mask = 0;

    /* Usage 7 duplicates the clip planes in a parameter. Only omit this
     * copy after checking that no PS input consumes its location. */
    if (out->usage == 7 && (p->pa_cl_vs_out_cntl & 0xffu) && (p->pa_cl_vs_out_cntl & (3u << 22)))
        return 0;
    if (out->flags || out->usage != 6 || (out->param & 0x80u)) return 4;
    for (i = 0; i < p->output_count; ++i)
        if (p->outputs[i].reg == out->row && !p->outputs[i].system_value)
            mask |= p->outputs[i].mask;
    return mask == 3 ? 2 : mask == 7 ? 3 : 4;
}

UINT32 xs_mesh_input_width(const struct xs_fssm_ps_input *in)
{
    if (in->flags & XS_FSSM_PS_INPUT_PACKED_F16) return 4;
    return in->mask == 3 ? 2 : in->mask == 7 ? 3 : 4;
}

/* Avoid inflating both programs on ordinary pipeline cache hits. With
 * <=128 vertices a vec4 per row and position fit in 32 KiB through 15
 * rows. Allow room for distances and the per-primitive batch index. */
static bool wide_mesh_signature(const BYTE *data, SIZE_T size)
{
    UINT32 total, parts, i;

    if (!data || size < 32 || memcmp(data, "DXBC", 4)) return false;
    total = rd_u32(data, 24);
    parts = rd_u32(data, 28);
    if (total < 32 || total > size || parts > (total - 32) / 4 || parts > 64) return false;
    for (i = 0; i < parts; ++i)
    {
        UINT32 off = rd_u32(data, 32 + 4 * i);
        if (off <= total - 12 && !memcmp(data + off, "OSG1", 4))
            return rd_u32(data, off + 4) >= 4 && rd_u32(data, off + 8) >= 14;
    }
    return false;
}

bool xs_dxbc_compact_mesh_io(const void *mesh, SIZE_T mesh_size, const void *pixel, SIZE_T pixel_size)
{
    struct xs_fssm_program ms = {0}, ps = {0};
    UINT32 widths[XS_MAX_SIG_ELEMS] = {0}, i, words, compact;
    bool ok = false;

    if (!pixel_size || !wide_mesh_signature(mesh, mesh_size)) return false;
    if (!xs_dxbc_parse_fssm(mesh, mesh_size, XS_STAGE_MS, &ms) || !ms.vs_output_count) goto done;
    words = 4 + __builtin_popcount(ms.pa_cl_vs_out_cntl & 0xffffu);
    if ((words + 4 * ms.vs_output_count + 1) * 4 * min(128u, (ms.ms_max_verts + 31u) & ~31u)
            <= 32768u) goto done;
    if (!xs_dxbc_parse_fssm(pixel, pixel_size, XS_STAGE_PS, &ps) || ps.is_pc_dxbc || ps.is_raw_spirv) goto done;
    compact = words;
    for (i = 0; i < ms.vs_output_count; ++i)
    {
        UINT32 loc = ms.vs_outputs[i].row;
        if (loc >= ARRAY_SIZE(widths) || widths[loc] || (ms.vs_outputs[i].param & 0x80u)) goto done;
        widths[loc] = xs_mesh_output_width(&ms, i);
        compact += widths[loc];
    }
    for (i = 0; i < ps.ps_input_count; ++i)
    {
        UINT32 loc = ps.ps_inputs[i].sig_row;
        if (loc >= ARRAY_SIZE(widths) || widths[loc] != xs_mesh_input_width(&ps.ps_inputs[i])) goto done;
    }
    ok = compact < words + 4 * ms.vs_output_count;
done:
    xs_fssm_free(&ps);
    xs_fssm_free(&ms);
    return ok;
}

bool xs_dxbc_parse_input_sig(const void *blob, SIZE_T size,
        struct xs_sig_elem *elems, UINT32 *count_out)
{
    const BYTE *data = (const BYTE *)blob;
    UINT32 total_size, part_count, i;

    if (!elems || !count_out) return false;
    *count_out = 0;
    if (!data || size < 0x20 || memcmp(data, "DXBC", 4) != 0)
        return false;

    total_size = rd_u32(data, 0x18);
    part_count = rd_u32(data, 0x1c);
    if (total_size > size || total_size < 0x20 || part_count > 64)
        return false;
    if (0x20 + (SIZE_T)part_count * 4 > total_size)
        return false;

    for (i = 0; i < part_count; ++i)
    {
        UINT32 off = rd_u32(data, 0x20 + i * 4);
        UINT32 psize;
        const BYTE *tag, *pay;
        if (off + 8 > total_size) continue;
        tag = data + off;
        psize = rd_u32(data, off + 4);
        if ((SIZE_T)off + 8 + psize > total_size) continue;
        pay = data + off + 8;

        if (memcmp(tag, "ISG1", 4) == 0)
        {
            parse_sig_chunk(pay, psize, true, elems, count_out);
            return *count_out > 0;
        }
        else if (memcmp(tag, "ISGN", 4) == 0 && !*count_out)
        {
            parse_sig_chunk(pay, psize, false, elems, count_out);
        }
    }
    return *count_out > 0;
}

void xs_fssm_free(struct xs_fssm_program *prog)
{
    if (!prog) return;
    if (prog->code) HeapFree(GetProcessHeap(), 0, prog->code);
    if (prog->root_layout) HeapFree(GetProcessHeap(), 0, prog->root_layout);
    if (prog->used_res) HeapFree(GetProcessHeap(), 0, prog->used_res);
    prog->code = NULL;
    prog->code_dwords = 0;
    prog->root_layout = NULL;
    prog->root_layout_count = 0;
    prog->used_res = NULL;
    prog->used_res_count = 0;
}

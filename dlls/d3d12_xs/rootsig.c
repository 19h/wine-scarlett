/*
 * Scarlett root signature parsing (device independent, shared with offline tools)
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

#include "d3d12_xs_private.h"

/* Strip Xbox-only flag bits from the RTS0 chunk of a serialized root signature, in place */
void xs_root_sig_sanitize(BYTE *buf, SIZE_T size, D3D12_ROOT_SIGNATURE_FLAGS *orig_flags_out)
{
    UINT32 num_chunks, i;
    if (size < 32 || memcmp(buf, "DXBC", 4) != 0)
        return;
    num_chunks = *(const UINT32 *)(buf + 28);
    if (32 + (SIZE_T)num_chunks * 4 > size)
        return;
    for (i = 0; i < num_chunks; ++i)
    {
        UINT32 off = *(const UINT32 *)(buf + 32 + i * 4);
        if (off + 8 > size) continue;
        if (memcmp(buf + off, "RTS0", 4) == 0)
        {
            UINT32 csize = *(const UINT32 *)(buf + off + 4);
            BYTE *rts = buf + off + 8;
            if (off + 8 + 24 <= size && csize >= 24)
            {
                /* RTS0 layout: +0 version, +4 num_params, +8 params_off, +12 num_samplers, +16 samplers_off, +20 flags */
                UINT32 *pflags = (UINT32 *)(rts + 20);
                if (orig_flags_out) *orig_flags_out = (D3D12_ROOT_SIGNATURE_FLAGS)*pflags;
                *pflags &= ~XS_ROOT_SIG_XBOX_FLAG_MASK;
            }
            break;
        }
    }
}


/* Record the Scarlett root parameter layout (user-data packing, push-constant and descriptor-set
 * assignment) from a sanitized serialized root signature. */
void xs_root_sig_parse(struct xs_root_sig *rs, const BYTE *sanitized, SIZE_T size)
{
    ID3D12VersionedRootSignatureDeserializer *deser = NULL;

    if (SUCCEEDED(xs_host_D3D12CreateVersionedRootSignatureDeserializer(sanitized, size,
            &IID_ID3D12VersionedRootSignatureDeserializer, (void **)&deser)) && deser)
    {
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *vd = NULL;
        if (SUCCEEDED(ID3D12VersionedRootSignatureDeserializer_GetRootSignatureDescAtVersion(
                deser, D3D_ROOT_SIGNATURE_VERSION_1_0, &vd)) && vd)
        {
            const D3D12_ROOT_SIGNATURE_DESC *d10 = &vd->Desc_1_0;
            UINT32 i, ud_off = 0, pc_off = 0, rd_bind = 0, tbl_idx = 0, next_set = 0;
            rs->num_params = d10->NumParameters;
            rs->num_static_samplers = d10->NumStaticSamplers;
            for (i = 0; i < d10->NumStaticSamplers && i < ARRAY_SIZE(rs->static_samplers) && d10->pStaticSamplers; ++i)
            {
                const D3D12_STATIC_SAMPLER_DESC *ss = &d10->pStaticSamplers[i];
                rs->static_samplers[i].filter = (UINT32)ss->Filter;
                rs->static_samplers[i].addr_u = (UINT32)ss->AddressU;
                rs->static_samplers[i].addr_v = (UINT32)ss->AddressV;
                rs->static_samplers[i].addr_w = (UINT32)ss->AddressW;
                rs->static_samplers[i].cmp_func = (UINT32)ss->ComparisonFunc;
                rs->static_samplers[i].border_color = (UINT32)ss->BorderColor;
            }
            rs->is_direct_indexed = !!(d10->Flags & (D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
                    | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED));
            /* Root signatures with static samplers can be used without a bound sampler heap. */
            rs->has_inline_sampler_slots = !d10->NumStaticSamplers
                    && (!rs->dev || xs_host_has_inline_sampler_slots(rs->dev->host_dev));
            if (rs->num_params)
            {
                rs->params = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, rs->num_params * sizeof(*rs->params));
                for (i = 0; i < rs->num_params && rs->params; ++i)
                {
                    const D3D12_ROOT_PARAMETER *p = &d10->pParameters[i];
                    rs->params[i].type = p->ParameterType;
                    rs->params[i].visibility = p->ShaderVisibility;
                    rs->params[i].user_data_offset = ud_off;
                    rs->params[i].host_param_index = i;
                    if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
                    {
                        rs->params[i].shader_reg = p->Constants.ShaderRegister;
                        rs->params[i].reg_space = p->Constants.RegisterSpace;
                        rs->params[i].num_dwords = p->Constants.Num32BitValues;
                        rs->params[i].pc_offset = pc_off;
                        pc_off += ((p->Constants.Num32BitValues + 3u) & ~3u) * 4u;
                    }
                    else if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
                    {
                        UINT32 r, run_off = 0, total_ranges = p->DescriptorTable.NumDescriptorRanges, max_end = 0;
                        rs->params[i].num_dwords = 1;
                        rs->params[i].table_idx = tbl_idx++;
                        rs->params[i].num_ranges = total_ranges > XS_MAX_TABLE_RANGES ? XS_MAX_TABLE_RANGES : total_ranges;
                        for (r = 0; r < total_ranges && p->DescriptorTable.pDescriptorRanges; ++r)
                        {
                            const D3D12_DESCRIPTOR_RANGE *dr = &p->DescriptorTable.pDescriptorRanges[r];
                            UINT32 end;
                            if (dr->OffsetInDescriptorsFromTableStart != D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
                                run_off = dr->OffsetInDescriptorsFromTableStart;
                            if (r < XS_MAX_TABLE_RANGES)
                            {
                                rs->params[i].ranges[r].range_type = dr->RangeType;
                                rs->params[i].ranges[r].offset_in_descs = run_off;
                                rs->params[i].ranges[r].num_descs = dr->NumDescriptors;
                            }
                            if (dr->NumDescriptors != UINT_MAX)
                            {
                                end = run_off + dr->NumDescriptors;
                                run_off += dr->NumDescriptors;
                            }
                            else
                            {
                                end = run_off + 64u;
                            }
                            if (end > max_end) max_end = end;
                        }
                        rs->params[i].table_sync_end = max_end;
                    }
                    else
                    {
                        rs->params[i].shader_reg = p->Descriptor.ShaderRegister;
                        rs->params[i].reg_space = p->Descriptor.RegisterSpace;
                        rs->params[i].num_dwords = 2;
                        rs->params[i].vk_binding = rd_bind++;
                        rs->has_root_descs = true;
                        if (p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV
                                || p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV)
                            rs->has_root_srv = true;
                    }
                    ud_off += rs->params[i].num_dwords;
                }
                rs->total_user_data_dwords = ud_off;
            }
            rs->total_pc_const_bytes = pc_off;
            rs->num_desc_tables = tbl_idx;
            rs->desc_table_pc_offset = (pc_off + 15u) & ~15u;
            if (rs->has_root_descs) rs->root_desc_set = next_set++;
            if (rs->num_static_samplers) rs->static_samp_set = next_set++;
            rs->vk_set_count = next_set;
            {
                UINT64 h = 14695981039346656037ull;
                SIZE_T bi;
                for (bi = 0; bi < size; ++bi) { h ^= sanitized[bi]; h *= 1099511628211ull; }
                rs->blob_hash = h;
            }
        }
        ID3D12VersionedRootSignatureDeserializer_Release(deser);
    }
}

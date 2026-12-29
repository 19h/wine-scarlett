/*
 * Wine-private Direct3D 12 feature queries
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

#ifndef __WINE_D3D12_PRIVATE_H
#define __WINE_D3D12_PRIVATE_H

/* BOOL result for the Vulkan feature used by externally translated SPIR-V. */
#define WINE_D3D12_FEATURE_FRAGMENT_SHADER_BARYCENTRIC ((D3D12_FEATURE)0x58530001)
#define WINE_D3D12_FEATURE_PACKED_B5_UAV ((D3D12_FEATURE)0x58530002)
#define WINE_D3D12_FEATURE_SCARLETT_INLINE_SAMPLERS ((D3D12_FEATURE)0x58530003)
#define WINE_D3D12_FEATURE_IMAGE_ATOMIC_INT64 ((D3D12_FEATURE)0x58530004)
#define WINE_D3D12_FEATURE_UNIFORM_BUFFER_LIMITS ((D3D12_FEATURE)0x58530005)
#define WINE_D3D12_FEATURE_SCARLETT_DESCRIPTOR_TABLES ((D3D12_FEATURE)0x58530006)
#define WINE_D3D12_FEATURE_SCARLETT_WIDE_BUFFER_SRV ((D3D12_FEATURE)0x58530007)
#define WINE_D3D12_FEATURE_SCARLETT_PACKED_FLOAT16 ((D3D12_FEATURE)0x58530008)
#define WINE_D3D12_FEATURE_SCARLETT_PUSH_ROOT_CBV ((D3D12_FEATURE)0x58530009)
#define WINE_D3D12_FEATURE_SCARLETT_PACKED_FLOAT16_FMA ((D3D12_FEATURE)0x5853000a)
#define WINE_D3D12_FEATURE_SHADER_SUBGROUP_VOTE ((D3D12_FEATURE)0x5853000b)
#define WINE_D3D12_FEATURE_SHADER_SUBGROUP_BALLOT ((D3D12_FEATURE)0x5853000c)

/* Query this on the private Scarlett device before creating pipelines. It
 * enables the SPIR-V table-base specialization and returns the bind entry
 * point that supplies both the host handle and the guest index. */
typedef void (CDECL *wine_d3d12_set_scarlett_descriptor_table)(ID3D12GraphicsCommandList *list,
        BOOL compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle, UINT guest_index);
typedef BOOL (CDECL *wine_d3d12_create_wide_buffer_srv)(ID3D12Device *device, ID3D12Resource *resource,
        UINT64 offset, UINT64 size, D3D12_CPU_DESCRIPTOR_HANDLE destination);

struct wine_d3d12_wide_buffer_srv_support
{
    wine_d3d12_create_wide_buffer_srv create_view;
    BOOL robust_reads;
};

#define WINE_D3D12_SCARLETT_SPIRV_GENERATOR 0x58534332u /* XSC2 */
#define WINE_D3D12_SCARLETT_HOST_ONLY_SPIRV_GENERATOR 0x58534331u /* XSC1 */
#define WINE_D3D12_SCARLETT_HOST_TABLE_BASE_SPEC_ID 0x5853u
#define WINE_D3D12_MESH_BATCH_VIEW_BITS 6u
#define WINE_D3D12_MESH_BATCH_VIEW_COUNT (1u << WINE_D3D12_MESH_BATCH_VIEW_BITS)
#define WINE_D3D12_MESH_BATCH_ADDRESS_DWORDS 3u /* Address low/high, then the visible word count. */

struct wine_d3d12_uniform_buffer_limits
{
    UINT offset_alignment;
    UINT max_range;
};

/* A native R64_UINT storage alias of an R32G32 texture. */
#define WINE_DXGI_FORMAT_R64_UINT_UAV ((DXGI_FORMAT)0x58530001)

#define WINE_D3D12_SCARLETT_INLINE_SAMPLER_BASE 2048u
#define WINE_D3D12_SCARLETT_INLINE_SAMPLER_COUNT 19u
#define WINE_D3D12_SCARLETT_SAMPLER_HEAP_SIZE \
    (WINE_D3D12_SCARLETT_INLINE_SAMPLER_BASE + WINE_D3D12_SCARLETT_INLINE_SAMPLER_COUNT)

#endif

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

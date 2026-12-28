/*
 * Screen-space diffuse lighting for hosts without guest ray traversal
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

#ifndef __WINE_XS_SCREEN_LIGHT_H
#define __WINE_XS_SCREEN_LIGHT_H

struct xs_screen_pass
{
    ID3D12RootSignature *root;
    ID3D12PipelineState *pipeline;
};

struct xs_screen_light
{
    struct xs_screen_pass gather, visibility, resolve, key, shoulder;
    ID3D12Resource *field;
};

HRESULT xs_screen_light_init(struct xs_screen_light *light, ID3D12Device *device,
        PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize);
void xs_screen_light_cleanup(struct xs_screen_light *light);
HRESULT xs_screen_light_views(ID3D12Device *device, ID3D12Resource *source,
        ID3D12Resource *target, ID3D12DescriptorHeap **out);
void xs_screen_light_record(const struct xs_screen_light *light, ID3D12GraphicsCommandList *list,
        ID3D12DescriptorHeap *views, ID3D12Resource *source, ID3D12Resource *target, UINT frame);

#endif

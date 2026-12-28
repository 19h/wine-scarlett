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

#define COBJMACROS
#define CINTERFACE
#include <stdarg.h>
#include <string.h>
#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "objbase.h"
#include "d3d12.h"
#include "d3dcompiler.h"
#include "screen_light.h"

/* One 16 x 9 field of incident light. Project a stratified grid of visible
 * surface radiance onto broad overlapping kernels. The compression limits
 * the influence of a single specular highlight. The remaining energy is
 * attenuated for a diffuse bounce, including when fed back by later frames.
 * Black samples count towards the normalization. */
static const char gather_cs[] =
    "Texture2D<float4> radiance : register(t0);\n"
    "RWByteAddressBuffer field : register(u0);\n"
    "cbuffer parameters : register(b0) { uint width, height, frame, taps; };\n"
    "[numthreads(8, 3, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    float2 center = (float2(id.xy) + 0.5) / float2(16.0, 9.0);\n"
    "    float3 sum = 0.0;\n"
    "    float weight = 0.0;\n"
    "    for (uint i = 0; i < taps; ++i)\n"
    "    {\n"
    "        float2 uv = (float2(i % 48, i / 48) + 0.5) / float2(48.0, 27.0);\n"
    "        uint2 xy = (uint2)(uv * float2(width, height));\n"
    "        float3 c = radiance.Load(int3(xy, 0)).rgb;\n"
    "        float2 d = (uv - center) * float2(5.0, 3.0);\n"
    "        float w = 1.0 / (1.0 + dot(d, d));\n"
    "        if (all(c >= 0.0) && all(c <= 65504.0))\n"
    "        {\n"
    "            sum += c * (w / (1.0 + dot(c, float3(0.2126, 0.7152, 0.0722)) / 16.0));\n"
    "            weight += w;\n"
    "        }\n"
    "    }\n"
    "    uint cell = id.y * 16 + id.x;\n"
    "    field.Store4(16 * cell, asuint(float4(sum * (0.2 / max(weight, 1.0)), 0.0)));\n"
    "    if (cell == 0) field.Store4(16 * 144, uint4(width, height, frame, 1));\n"
    "}\n";

/* Collect the current frame's evidence before changing any light values.
 * The squared mean divided by the second moment estimates the fraction of
 * the image carrying diffuse light, independently of absolute exposure.
 * A broad distribution or a view into the distance is evidence against an
 * enclosed space. Bias this proxy towards leaving outdoor lighting alone. */
static const char visibility_cs[] =
    "Texture2D<float> depth : register(t0);\n"
    "RWTexture2D<uint> light : register(u0);\n"
    "RWByteAddressBuffer field : register(u1);\n"
    "cbuffer parameters : register(b0) { uint width, height, frame, taps; };\n"
    "groupshared float4 sums[32];\n"
    "[numthreads(8,4,1)]\n"
    "void main(uint lane : SV_GroupIndex)\n"
    "{\n"
    "    float4 s = 0.0;\n"
    "    for (uint i = lane; i < taps; i += 32)\n"
    "    {\n"
    "        float2 uv = (float2(i % 32, i / 32) + 0.5) / float2(32.0, 18.0);\n"
    "        uint2 xy = (uint2)(uv * float2(width, height));\n"
    "        float z = abs(depth.Load(int3(xy, 0)));\n"
    "        uint bits = light[xy];\n"
    "        uint3 m = uint3(bits, bits >> 9, bits >> 18) & 511;\n"
    "        float y = dot((float3)m, float3(0.2126, 0.7152, 0.0722)) * exp2((float)(bits >> 27) - 24.0);\n"
    "        s += float4(z > 0.0 ? smoothstep(6.0, 12.0, z) : 1.0, y, y * y,\n"
    "                    z > 0.0 ? smoothstep(9.0, 18.0, z) : 1.0);\n"
    "    }\n"
    "    sums[lane] = s;\n"
    "    GroupMemoryBarrierWithGroupSync();\n"
    "    if (lane == 0)\n"
    "    {\n"
    "        for (uint i = 1; i < 32; ++i) s += sums[i];\n"
    "        s /= taps;\n"
    "        float participation = s.y * s.y / max(s.z, 1e-12);\n"
    "        float guard = saturate(1.0 - 16.0 * s.x - 4.0 * participation);\n"
    "        float room = (1.0 - smoothstep(0.08, 0.38, s.w)) * (1.0 - smoothstep(0.15, 0.55, participation));\n"
    "        field.Store4(16 * 145, uint4(asuint(guard), frame, width, height));\n"
    "        field.Store(16 * 146, asuint(room));\n"
    "    }\n"
    "}\n";

/* The probe resolve publishes signed linear depth and RGB9E5 through a
 * uint view. Skip background and stale history. The squared deficit fades
 * to zero at the crossover. At the opposite extreme, only attenuate
 * concentrated, excess light in enclosed views. Blend in linear light
 * with zero slope at both ends so small changes in the count of far
 * samples cannot switch a highlight from full to almost dark.
 * Never sample neighboring pixels from the image being updated. */
static const char resolve_cs[] =
    "Texture2D<float> depth : register(t0);\n"
    "RWTexture2D<uint> light : register(u0);\n"
    "ByteAddressBuffer field : register(t1);\n"
    "cbuffer parameters : register(b0) { uint width, height, frame, taps; };\n"
    "float3 cell(uint2 xy)\n"
    "{\n"
    "    return asfloat(field.Load3(16 * (xy.y * 16 + xy.x)));\n"
    "}\n"
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (id.x >= width || id.y >= height) return;\n"
    "    uint4 stamp = field.Load4(16 * 144);\n"
    "    if (stamp.w != 1 || frame - stamp.z > 2 || stamp.x * 2 != width || stamp.y * 2 != height) return;\n"
    "    float z = abs(depth.Load(int3(id.xy, 0)));\n"
    "    if (!(z > 0.0 && z < 10000.0)) return;\n"
    "    float2 uv = (float2(id.xy) + 0.5) / float2(width, height);\n"
    "    float2 pos = clamp(uv * float2(16.0, 9.0) - 0.5, 0.0, float2(15.0, 8.0));\n"
    "    uint2 a = (uint2)pos;\n"
    "    uint2 b = min(a + 1, uint2(15, 8));\n"
    "    float2 t = frac(pos);\n"
    "    float3 low = lerp(cell(a), cell(uint2(b.x, a.y)), t.x);\n"
    "    float3 high = lerp(cell(uint2(a.x, b.y)), cell(b), t.x);\n"
    "    float3 estimate = lerp(low, high, t.y);\n"
    "    float peak = max(estimate.x, max(estimate.y, estimate.z));\n"
    "    uint bits = light[id.xy];\n"
    "    uint3 mantissa = uint3(bits, bits >> 9, bits >> 18) & 511;\n"
    "    float3 c = (float3)mantissa * exp2((float)(bits >> 27) - 24.0);\n"
    "    float current = max(c.x, max(c.y, c.z));\n"
    "    if (!(peak > 0.0 && peak < 65504.0)) return;\n"
    "    if (current < peak)\n"
    "    {\n"
    "        float deficit = 1.0 - current / peak;\n"
    "        c += estimate * (deficit * deficit);\n"
    "    }\n"
    "    else\n"
    "    {\n"
    "        float enclosed = asfloat(field.Load(16 * 145));\n"
    "        float limit = 20.0 * peak;\n"
    "        if (!(enclosed > 0.0 && current > limit)) return;\n"
    "        c *= lerp(1.0, limit / current, smoothstep(0.0, 1.0, enclosed));\n"
    "    }\n"
    "    peak = max(c.x, max(c.y, c.z));\n"
    "    if (peak < exp2(-25.0)) return;\n"
    "    uint e = (uint)clamp(floor(log2(peak)) + 16.0, 0.0, 31.0);\n"
    "    float scale = exp2(24.0 - (float)e);\n"
    "    if (peak * scale >= 511.5 && e < 31) { ++e; scale *= 0.5; }\n"
    "    uint3 m = (uint3)min(511.0, floor(c * scale + 0.5));\n"
    "    light[id.xy] = m.x | (m.y << 9) | (m.z << 18) | (e << 27);\n"
    "}\n";

/* The scene colour branch of the temporal resolve feeds bloom and
 * metering. Measure local scene keys in log space before touching it.
 * The separate history and all alpha values must survive unchanged. */
static const char key_cs[] =
    "Texture2D<float4> scene : register(t0);\n"
    "RWByteAddressBuffer field : register(u0);\n"
    "cbuffer parameters : register(b0) { uint width, height, frame, taps; };\n"
    "[numthreads(8, 4, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    float l = 0.0;\n"
    "    for (uint i = 0; i < taps; ++i)\n"
    "    {\n"
    "        float2 uv = (id.xy + (float2(i % 8, i / 8) + 0.5) / 8.0) / float2(64, 36);\n"
    "        float3 rgb = scene.Load(int3(uint2(uv * float2(width, height)), 0)).rgb;\n"
    "        l += log2(clamp(dot(rgb, float3(0.2126, 0.7152, 0.0722)), 1e-5, 65504.0));\n"
    "    }\n"
    "    field.Store(16 * 147 + 4 * (id.y * 64 + id.x), asuint(l / taps));\n"
    "}\n";

/* Bright specks against dark surfaces have little support in the local
 * geometric mean. Use a softer shoulder for broad, bright openings.
 * Blend the exposure scales in stops to avoid leaking very bright values
 * through fractional coverage at the edge of an enclosed view. */
static const char shoulder_cs[] =
    "RWTexture2D<float4> scene : register(u0);\n"
    "ByteAddressBuffer field : register(t1);\n"
    "cbuffer parameters : register(b0) { uint width, height, frame, taps; };\n"
    "float key(uint2 p) { return asfloat(field.Load(16 * 147 + 4 * (p.y * 64 + p.x))); }\n"
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (id.x >= width || id.y >= height) return;\n"
    "    uint4 stamp = field.Load4(16 * 144);\n"
    "    if (stamp.w != 1 || frame - stamp.z > 2 || stamp.x * 2 != width || stamp.y * 2 != height) return;\n"
    "    uint4 info = field.Load4(16 * 145);\n"
    "    if (info.z != width || info.w != height || frame - info.y > 1) return;\n"
    "    float closed = asfloat(field.Load(16 * 146));\n"
    "    if (!(closed > 0.0)) return;\n"
    "    float4 c = scene[id.xy];\n"
    "    float y = dot(c.rgb, float3(0.2126, 0.7152, 0.0722));\n"
    "    if (!(y > 0.0 && y <= 65504.0)) return;\n"
    "    float2 pos = clamp((id.xy + 0.5) * float2(64, 36) / float2(width, height) - 0.5, 0.0, float2(63, 35));\n"
    "    uint2 a = uint2(pos), b = min(a + 1, uint2(63, 35));\n"
    "    float2 t = frac(pos);\n"
    "    float base = exp2(lerp(lerp(key(a), key(uint2(b.x,a.y)), t.x),\n"
    "                          lerp(key(uint2(a.x,b.y)), key(b), t.x), t.y));\n"
    "    float knee = clamp(3.0 * base, 0.006, 0.09);\n"
    "    float raised = y * (1.0 + 1.5 / (1.0 + y / 0.004));\n"
    "    float excess = max(raised - knee, 0.0);\n"
    "    float outY = min(raised, knee) + knee * log2(1.0 + excess / knee) * 0.69314718;\n"
    "    scene[id.xy] = float4(c.rgb * exp2(closed * log2(outY / y)), c.a);\n"
    "}\n";

static HRESULT create_pass(struct xs_screen_pass *pass, ID3D12Device *device, const char *source,
        PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize, pD3DCompile compile)
{
    BOOL gather = source == gather_cs || source == key_cs, resolve = source == resolve_cs || source == shoulder_cs;
    const D3D12_DESCRIPTOR_RANGE ranges[] =
    {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1},
    };
    const D3D12_ROOT_PARAMETER params[] =
    {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants.Num32BitValues = 4},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {gather ? 1 : 2, ranges}},
        {.ParameterType = resolve ? D3D12_ROOT_PARAMETER_TYPE_SRV : D3D12_ROOT_PARAMETER_TYPE_UAV,
                .Descriptor.ShaderRegister = gather ? 0 : 1},
    };
    const D3D12_ROOT_SIGNATURE_DESC signature = {3, params};
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {0};
    ID3DBlob *blob = NULL;
    HRESULT hr;

    if (FAILED(hr = serialize(&signature, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, NULL))) return hr;
    hr = ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&pass->root);
    ID3D10Blob_Release(blob);
    if (FAILED(hr)) return hr;

    if (FAILED(hr = compile(source, strlen(source), NULL, NULL, NULL, "main", "cs_5_0", 0, 0, &blob, NULL)))
        return hr;
    desc.pRootSignature = pass->root;
    desc.CS = (D3D12_SHADER_BYTECODE){ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob)};
    hr = ID3D12Device_CreateComputePipelineState(device, &desc, &IID_ID3D12PipelineState, (void **)&pass->pipeline);
    ID3D10Blob_Release(blob);
    return hr;
}

void xs_screen_light_cleanup(struct xs_screen_light *light)
{
    if (light->field) ID3D12Resource_Release(light->field);
    if (light->key.pipeline) ID3D12PipelineState_Release(light->key.pipeline);
    if (light->key.root) ID3D12RootSignature_Release(light->key.root);
    if (light->shoulder.pipeline) ID3D12PipelineState_Release(light->shoulder.pipeline);
    if (light->shoulder.root) ID3D12RootSignature_Release(light->shoulder.root);
    if (light->resolve.pipeline) ID3D12PipelineState_Release(light->resolve.pipeline);
    if (light->resolve.root) ID3D12RootSignature_Release(light->resolve.root);
    if (light->visibility.pipeline) ID3D12PipelineState_Release(light->visibility.pipeline);
    if (light->visibility.root) ID3D12RootSignature_Release(light->visibility.root);
    if (light->gather.pipeline) ID3D12PipelineState_Release(light->gather.pipeline);
    if (light->gather.root) ID3D12RootSignature_Release(light->gather.root);
    memset(light, 0, sizeof(*light));
}

HRESULT xs_screen_light_init(struct xs_screen_light *light, ID3D12Device *device,
        PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize)
{
    const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
            .Width = 147 * 16 + 64 * 36 * 4, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1,
            .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    HMODULE module;
    pD3DCompile compile;
    HRESULT hr = E_NOINTERFACE;

    if (!(module = LoadLibraryW(D3DCOMPILER_DLL_W))) return HRESULT_FROM_WIN32(GetLastError());
    if ((compile = (pD3DCompile)GetProcAddress(module, "D3DCompile"))
            && SUCCEEDED(hr = create_pass(&light->gather, device, gather_cs, serialize, compile))
            && SUCCEEDED(hr = create_pass(&light->visibility, device, visibility_cs, serialize, compile))
            && SUCCEEDED(hr = create_pass(&light->resolve, device, resolve_cs, serialize, compile)))
        hr = ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, NULL, &IID_ID3D12Resource, (void **)&light->field);
    if (SUCCEEDED(hr))
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support = {.Format = DXGI_FORMAT_R16G16B16A16_FLOAT};
        const UINT flags = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;

        if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))
                && (support.Support2 & flags) == flags
                && SUCCEEDED(create_pass(&light->key, device, key_cs, serialize, compile)))
            create_pass(&light->shoulder, device, shoulder_cs, serialize, compile);
    }
    FreeLibrary(module);
    if (FAILED(hr)) xs_screen_light_cleanup(light);
    return hr;
}

HRESULT xs_screen_light_views(ID3D12Device *device, ID3D12Resource *source,
        ID3D12Resource *target, ID3D12DescriptorHeap **out)
{
    D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            target ? 2 : 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {.Format = target ? DXGI_FORMAT_R16_FLOAT : DXGI_FORMAT_R11G11B10_FLOAT,
            .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .Texture2D.MipLevels = 1};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {.Format = DXGI_FORMAT_R32_UINT, .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D};
    D3D12_RESOURCE_DESC src = ID3D12Resource_GetDesc(source);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
    HRESULT hr;

    if (source == target) srv.Format = uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || src.DepthOrArraySize != 1
            || src.MipLevels != 1 || src.SampleDesc.Count != 1 || (src.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
            || !(src.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            || (src.Format != srv.Format && !(target && src.Format == DXGI_FORMAT_R16_TYPELESS)))
        return E_INVALIDARG;
    if (target)
    {
        D3D12_RESOURCE_DESC dst = ID3D12Resource_GetDesc(target);
        if (dst.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dst.DepthOrArraySize != 1
                || dst.MipLevels != 1 || dst.SampleDesc.Count != 1 || src.Width != dst.Width || src.Height != dst.Height
                || (dst.Format != uav.Format && !(source != target && dst.Format == DXGI_FORMAT_R32_TYPELESS))
                || !(dst.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
            return E_INVALIDARG;
    }
    if (FAILED(hr = ID3D12Device_CreateDescriptorHeap(device, &desc, &IID_ID3D12DescriptorHeap, (void **)out)))
        return hr;
    cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(*out);
    ID3D12Device_CreateShaderResourceView(device, source, &srv, cpu);
    if (target)
    {
        cpu.ptr += ID3D12Device_GetDescriptorHandleIncrementSize(device, desc.Type);
        ID3D12Device_CreateUnorderedAccessView(device, target, NULL, &uav, cpu);
    }
    return S_OK;
}

/* Both inputs are guest UAV outputs. Return the original states to the
 * caller. Only the serialized direct queue may update or consume the field. */
void xs_screen_light_record(const struct xs_screen_light *light, ID3D12GraphicsCommandList *list,
        ID3D12DescriptorHeap *views, ID3D12Resource *source, ID3D12Resource *target, UINT frame)
{
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    BOOL hdr = source == target;
    const struct xs_screen_pass *pass = hdr ? &light->key : target ? &light->visibility : &light->gather;
    const struct xs_screen_pass *finish = hdr ? &light->shoulder : &light->resolve;
    D3D12_GPU_VIRTUAL_ADDRESS field = ID3D12Resource_GetGPUVirtualAddress(light->field);
    D3D12_RESOURCE_DESC src = ID3D12Resource_GetDesc(source);
    UINT constants[4] = {(UINT)src.Width, src.Height, frame, target ? 32 * 18 : 48 * 27};
    D3D12_RESOURCE_BARRIER barriers[] =
    {
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {source, 0, write, read}},
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {light->field, 0, read, write}},
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV.pResource = target},
    };

    if (hdr) constants[3] = 64;
    ID3D12GraphicsCommandList_ResourceBarrier(list, target && !hdr ? 3 : 2, barriers);
    ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &views);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, pass->root);
    ID3D12GraphicsCommandList_SetPipelineState(list, pass->pipeline);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, 4, constants, 0);
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 1,
            ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(views));
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 2, field);
    ID3D12GraphicsCommandList_Dispatch(list, hdr ? 8 : target ? 1 : 2, hdr ? 9 : target ? 1 : 3, 1);
    barriers[1].Transition.StateBefore = write;
    barriers[1].Transition.StateAfter = read;
    if (target)
    {
        if (hdr)
        {
            barriers[0].Transition.StateBefore = read;
            barriers[0].Transition.StateAfter = write;
        }
        ID3D12GraphicsCommandList_ResourceBarrier(list, 2, barriers + (hdr ? 0 : 1));
        ID3D12GraphicsCommandList_SetComputeRootSignature(list, finish->root);
        ID3D12GraphicsCommandList_SetPipelineState(list, finish->pipeline);
        ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, 4, constants, 0);
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 1,
                ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(views));
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(list, 2, field);
        ID3D12GraphicsCommandList_Dispatch(list, (constants[0] + 7) / 8, (constants[1] + 7) / 8, 1);
        if (hdr)
        {
            ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barriers[2]);
            return;
        }
        barriers[1] = barriers[2];
    }
    barriers[0].Transition.StateBefore = read;
    barriers[0].Transition.StateAfter = write;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 2, barriers);
}

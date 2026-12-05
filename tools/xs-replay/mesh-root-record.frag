#version 460
#extension GL_EXT_mesh_shader : require
#extension GL_EXT_nonuniform_qualifier : require

layout(location = 0) perprimitiveEXT in flat uint record_index;
layout(location = 0) out vec4 colour;
layout(set = 31, binding = 0) uniform usamplerBuffer root_views[64];

void main()
{
    colour = unpackUnorm4x8(texelFetch(root_views[nonuniformEXT(record_index)], 1).x);
}

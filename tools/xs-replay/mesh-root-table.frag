#version 460
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 4, binding = 0) uniform Constants { uint rgba; } colours[];
layout(set = 4, binding = 0) uniform usamplerBuffer metadata[];
layout(location = 0) out vec4 colour;

#ifdef COUNTED
#extension GL_EXT_mesh_shader : require
layout(location = 15) perprimitiveEXT in flat uint record_index;
#ifdef ADDRESS_RECORDS
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer Records { uint words[]; };
layout(push_constant) uniform Root { layout(offset = 20) uint records_lo; uint records_hi; } root;
#else
layout(set = 5, binding = 1) uniform usamplerBuffer records;
#endif
#else
layout(push_constant) uniform Root { layout(offset = 16) uint table; } root;
layout(constant_id = 22611) const bool host_table_base = true;
#endif

uint physical_slot(uint table)
{
    if (table < 491520u) return table;
    uint page = texelFetch(metadata[999935], int(999935u + (table >> 8u))).x;
    return (page << 8u) | (table & 255u);
}

void main()
{
#ifdef COUNTED
#ifdef ADDRESS_RECORDS
    uint table = Records(uvec2(root.records_lo, root.records_hi)).words[record_index * 8 + 4];
#else
#ifdef SHARED_ROOT_VIEW
    const uint record_words = 6;
#else
    const uint record_words = 5;
#endif
    uint table = texelFetch(records, int(record_index * record_words + 4)).x;
#endif
#else
    uint table = root.table;
    if (host_table_base)
    {
        colour = unpackUnorm4x8(colours[nonuniformEXT(table)].rgba);
        return;
    }
#endif
    colour = unpackUnorm4x8(colours[nonuniformEXT(physical_slot(table))].rgba);
}

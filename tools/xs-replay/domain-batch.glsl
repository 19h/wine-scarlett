#version 460
#ifdef DOMAIN_MESH
#extension GL_EXT_mesh_shader : require
layout(local_size_x = 32) in;
layout(triangles, max_vertices = 3, max_primitives = 1) out;
void main()
{
    SetMeshOutputsEXT(3, 1);
    if (gl_LocalInvocationIndex == 0)
    {
        gl_MeshVerticesEXT[0].gl_Position = vec4(-1, -1, 0, 1);
        gl_MeshVerticesEXT[1].gl_Position = vec4(3, -1, 0, 1);
        gl_MeshVerticesEXT[2].gl_Position = vec4(-1, 3, 0, 1);
        gl_PrimitiveTriangleIndicesEXT[0] = uvec3(0, 1, 2);
    }
}
#else
layout(location = 0) out vec4 colour;
void main()
{
    colour = vec4(0, 1, 0, 1);
}
#endif

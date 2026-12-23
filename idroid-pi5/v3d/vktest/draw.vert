#version 460
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_buffer_reference : require
layout(buffer_reference, std430, buffer_reference_align = 16) buffer Out { uvec4 v[]; };
layout(push_constant) uniform P { uint64_t out_addr; uint slot; } p;
void main() {
  if (gl_VertexIndex == gl_BaseVertex) Out(p.out_addr).v[p.slot + gl_DrawID] = uvec4(gl_BaseVertex, gl_BaseInstance, gl_DrawID, gl_VertexIndex);
  gl_PointSize = 1.0; gl_Position = vec4(0.5, 0.5, 0.5, 1.0);
}

#version 450
layout(location = 0) flat out uvec3 value;
layout(push_constant) uniform Params { uint epoch; } pc;
void main()
{
   vec2 corners[6] = vec2[](vec2(0, 0), vec2(1, 0), vec2(0, 1),
                          vec2(0, 1), vec2(1, 0), vec2(1, 1));
   uint cell = uint(gl_VertexIndex) / 6u;
   vec2 pixel = (vec2(cell, uint(gl_InstanceIndex)) +
                 corners[uint(gl_VertexIndex) % 6u]) * 8.0;
   gl_Position = vec4(pixel / 64.0 - 1.0, 0.0, 1.0);
   value = uvec3(cell + 1u, uint(gl_InstanceIndex) + 1u, pc.epoch);
}

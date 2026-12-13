// AI-generated focused imageless attachment probe.
#version 450
layout(push_constant) uniform Params { vec4 color; float depth; } pc;
void main() {
   const vec2 p[3] = vec2[](vec2(-1,-1), vec2(3,-1), vec2(-1,3));
   gl_Position = vec4(p[gl_VertexIndex], pc.depth, 1);
}

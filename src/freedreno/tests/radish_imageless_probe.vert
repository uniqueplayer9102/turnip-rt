// AI-generated imageless GPU probe shader.
#version 450
layout(set = 0, binding = 0) uniform Params { vec4 color; } params;
layout(push_constant) uniform Push { uint heavy; } pc;
void main()
{
   const vec2 corners[6] = vec2[](vec2(0,0), vec2(1,0), vec2(0,1),
                                vec2(0,1), vec2(1,0), vec2(1,1));
   vec2 size = pc.heavy != 0u ? vec2(2.0 / 128.0, 2.0 / 96.0) : vec2(1);
   // Read the descriptor in the binning VS too, not just in the consumer FS.
   gl_Position = vec4(corners[gl_VertexIndex % 6] * size * params.color.a * 2.0 - 1.0, 0, 1);
}

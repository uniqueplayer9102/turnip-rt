#version 450
layout(location = 0) flat out uint instance;
#ifdef PROBE_PUSH_RANGES
layout(push_constant) uniform Params { layout(offset = 252) int first_instance; } pc;
#define FIRST_INSTANCE pc.first_instance
#else
#define FIRST_INSTANCE 7
#endif
void main()
{
   vec2 corners[6] = vec2[](vec2(0,0), vec2(1,0), vec2(0,1),
                          vec2(0,1), vec2(1,0), vec2(1,1));
   uint cell = uint(gl_VertexIndex) / 6u;
   vec2 origin = vec2(cell % 8u, cell / 8u);
   origin.x += float(gl_InstanceIndex - FIRST_INSTANCE) * 8.0;
   gl_Position = vec4((origin + corners[gl_VertexIndex % 6]) / 8.0 - 1.0, 0, 1);
   instance = uint(gl_InstanceIndex);
}

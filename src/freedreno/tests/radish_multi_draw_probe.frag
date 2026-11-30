#version 450
layout(set = 0, binding = 0) uniform Colors { vec4 value; } colors;
layout(location = 0) flat in uint instance;
layout(location = 0) out vec4 color;
#ifdef PROBE_PUSH_RANGES
layout(push_constant) uniform Params { layout(offset = 20) uint second_instance; } pc;
#define SECOND_INSTANCE pc.second_instance
#else
#define SECOND_INSTANCE 8u
#endif
void main()
{
   color = instance == SECOND_INSTANCE ? colors.value.bgra : colors.value;
}

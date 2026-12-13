// AI-generated focused imageless attachment probe.
#version 450
layout(push_constant) uniform Params { vec4 color; float depth; } pc;
layout(location = 0) out vec4 color;
void main() { color = pc.color; }

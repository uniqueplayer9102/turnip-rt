#version 450
layout(location = 0) flat in uvec3 value;
layout(location = 0) out vec4 color;
void main()
{
   color = vec4(vec3(value) / 255.0, 1.0);
}

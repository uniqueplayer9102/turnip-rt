#version 450
layout(push_constant) uniform Params { uint reverse; uint cell; } pc;
void main()
{
   vec2 positions[3] = vec2[](vec2(16.5, 16.5), vec2(48.5, 16.5), vec2(16.5, 48.5));
   uint vertex = uint(gl_VertexIndex);
   if (pc.reverse != 0u && vertex != 0u)
      vertex = 3u - vertex;
   vec2 pixel = positions[vertex] + vec2(float(pc.cell) * 64.0, 0.0);
   gl_Position = vec4(pixel / vec2(96.0, 32.0) - 1.0, 0.5, 1.0);
   gl_PointSize = 1.0;
}

#version 450
layout(location = 0) out vec2 uv;
void main() { vec2 c = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1); uv = vec2(c.x, 1. - c.y); gl_Position = vec4(c * 2. - 1., 0., 1.); }

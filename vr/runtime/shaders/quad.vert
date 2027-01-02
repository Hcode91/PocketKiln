#version 450
// A picture laid over the screen, or standing in the world as a panel. Vulkan's screen and pictures both start at the top.
layout(push_constant) uniform P { mat4 at; vec4 part; vec4 more; };
layout(location = 0) out vec2 uv;
void main() {
    vec2 c = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    uv = part.xy + vec2(c.x, 1. - c.y) * part.zw;
    gl_Position = at * vec4(c - .5, 0., 1.); gl_Position.y = -gl_Position.y;
}

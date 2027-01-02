#version 450
layout(push_constant) uniform P { mat4 at; vec4 part; vec4 more; };   // more: layer, 1 when the picture reads as linear light
layout(set = 0, binding = 0) uniform sampler2DArray t;
layout(location = 0) in vec2 uv; layout(location = 0) out vec4 c;
void main() {
    c = texture(t, vec3(uv, more.x));
    if (more.y > .5) c.rgb = mix(c.rgb * 12.92, 1.055 * pow(max(c.rgb, vec3(0.)), vec3(1. / 2.4)) - .055, step(.0031308, c.rgb));
}

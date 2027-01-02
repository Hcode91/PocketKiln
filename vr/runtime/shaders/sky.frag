#version 450
// The same night and day skies as SKY in runtime.cpp.
layout(push_constant) uniform P { vec4 x, y, z, day; };
layout(location = 0) in vec2 uv; layout(location = 0) out vec4 c;
float h(vec3 p) { p = fract(p * vec3(.1031, .1030, .0973)); p += dot(p, p.yxz + 33.33); return fract((p.x + p.y) * p.z); }
void main() {
    vec3 d = normalize(x.xyz * (uv.x * 2. - 1.) + y.xyz * (uv.y * 2. - 1.) + z.xyz);
    if (day.x > .5) {
        vec3 up = mix(vec3(.87, .96, .97), mix(vec3(.60, .69, .84), vec3(.37, .44, .59), smoothstep(.15, .9, d.y)), smoothstep(.0, .28, d.y));
        c = vec4(mix(mix(vec3(.43, .42, .43), vec3(.39, .37, .35), 1. - smoothstep(-.5, 0., d.y)), up, smoothstep(-.035, .01, d.y)), 1.);
        return;
    }
    vec3 g = d * 90., i = floor(g); float s = h(i), r = length(fract(g) - .5);
    vec3 sky = mix(vec3(.050, .062, .098), vec3(.018, .022, .042), smoothstep(-.7, .6, d.y));
    c = vec4(sky + step(.985, s) * (1. - smoothstep(0., .30, r)) * (.25 + .5 * fract(s * 977.)), 1.);
}

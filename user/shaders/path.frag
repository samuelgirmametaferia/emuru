#include "scene.glsl"
uniform sampler2D surface;
// One path per pixel: light arriving at the first surface, after up to two
// diffuse bounces, with the softbox sampled directly at every vertex. The
// surface's own colour is left out, so filtering cannot blur it.
uint seed;
float random() {
    seed = seed * 747796405u + 2891336453u;
    uint w = ((seed >> ((seed >> 28u) + 4u)) ^ seed) * 277803737u;
    return float((w >> 22u) ^ w) * (1.0 / 4294967296.0);
}

vec3 softbox(vec3 p, vec3 n) {
    vec3 toward = normalize(vec3(0.3, 0.0, 0.2) - LIGHT.xyz);
    vec3 side = normalize(cross(toward, vec3(0, 0, 1))), up = cross(side, toward);
    vec3 at = LIGHT.xyz + LIGHT.w * (side * (random() * 2.0 - 1.0) + up * (random() * 2.0 - 1.0));
    vec3 d = at - p;
    float far2 = dot(d, d), far = sqrt(far2);
    d /= far;
    float facing = dot(n, d) * dot(-d, toward);
    if (dot(n, d) <= 0.0 || facing <= 0.0 || trace(p, d, far).id != 0) return vec3(0.0);
    return vec3(1.0, 0.965, 0.90) * (34.0 * facing * 4.0 * LIGHT.w * LIGHT.w / (far2 * PI));
}

vec3 scatter(vec3 n) {
    float a = 6.2831853 * random(), z = 1.0 - 2.0 * random();
    return normalize(n * 1.0001 + vec3(sqrt(1.0 - z * z) * vec2(cos(a), sin(a)), z));
}

void main() {
    ivec2 at = ivec2(uv * TRACED);
    vec4 s = texelFetch(surface, at, 0);
    if (s.w == 0.0) { o = vec4(0.0); return; }
    seed = uint(at.x) * 1973u + uint(at.y) * 9277u + uint(FRAME) * 26699u + 1u;
    seed = (seed ^ (seed >> 15u)) * 2654435761u;
    vec3 n = unpack(s.xy), p = EYE + ray(uv) * s.z + n * 5e-4;
    vec3 light = vec3(0.0), through = vec3(1.0);
    for (int bounce = 0; ; ++bounce) {
        light += through * softbox(p, n);
        if (bounce == 2) break;
        vec3 d = scatter(n);
        Hit h = trace(p, d, FAR);
        if (h.id == 0) { light += through * sky(d) * 0.42; break; }
        through *= albedo(h.id);
        n = normalize(h.n);
        p += d * h.t + n * 5e-4;
    }
    o = vec4(min(light, vec3(12.0)), 1.0);
}

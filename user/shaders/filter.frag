#include "scene.glsl"
uniform sampler2D light;
uniform sampler2D surface;
// A trous: a wide blur out of a few taps, stopped by edges. It fades out as
// the average itself converges; after a few hundred still frames the picture
// is the plain path-traced one.
void main() {
    ivec2 at = ivec2(uv * TRACED);
    vec4 c = texelFetch(light, at, 0), s = texelFetch(surface, at, 0);
    o = c;
    float strength = clamp(1.0 - c.a / 240.0, 0.0, 1.0);
    if (s.w == 0.0 || strength == 0.0) return;
    vec3 n = unpack(s.xy), p = EYE + ray(uv) * s.z;
    float tone = dot(c.rgb, vec3(0.3, 0.6, 0.1)), slack = (0.05 + 1.6 / sqrt(c.a)) * strength;
    vec3 sum = c.rgb;
    float total = 1.0;
    int stride = int(STRIDE);
    for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x) {
        if (x == 0 && y == 0) continue;
        ivec2 q = at + ivec2(x, y) * stride;
        if (q.x < 0 || q.y < 0 || q.x >= int(TRACED.x) || q.y >= int(TRACED.y)) continue;
        vec4 b = texelFetch(surface, q, 0);
        if (b.w != s.w) continue;
        vec3 l = texelFetch(light, q, 0).rgb;
        vec3 away = EYE + ray((vec2(q) + 0.5) / TRACED) * b.z - p;
        float w = (x == 0 || y == 0) ? 0.5 : 0.25;
        w *= pow(max(dot(n, unpack(b.xy)), 0.0), 48.0) * exp(-abs(dot(away, n)) * 160.0);
        w *= exp(-abs(dot(l, vec3(0.3, 0.6, 0.1)) - tone) / (slack * (tone + 0.15)));
        sum += l * w;
        total += w;
    }
    o = vec4(sum / total, c.a);
}

#include "scene.glsl"
uniform sampler2D path;
uniform sampler2D surface;
uniform sampler2D history;        // light, frames averaged
uniform sampler2D surface_before;
// Averages each surface point with itself in earlier frames, found by undoing
// the motion of the object it is on and of the camera.
void main() {
    ivec2 at = ivec2(uv * TRACED);
    vec4 s = texelFetch(surface, at, 0);
    vec3 now = texelFetch(path, at, 0).rgb;
    int id = int(s.w);
    o = vec4(now, 1.0);
    if (id == 0) return;
    vec3 n = unpack(s.xy), was = previous(EYE + ray(uv) * s.z, id);
    float depth;
    vec2 t = before(was, depth) * TRACED - 0.5, f = fract(t);
    ivec2 base = ivec2(floor(t));
    float expected = length(was - u[4].xyz), total = 0.0;
    vec4 sum = vec4(0.0);
    for (int i = 0; i < 4; ++i) {
        ivec2 c = ivec2(i & 1, i >> 1), q = base + c;
        if (q.x < 0 || q.y < 0 || q.x >= int(TRACED.x) || q.y >= int(TRACED.y)) continue;
        vec4 b = texelFetch(surface_before, q, 0);
        if (b.w != s.w || abs(b.z - expected) > 0.03 * expected) continue;
        float w = (c.x == 1 ? f.x : 1.0 - f.x) * (c.y == 1 ? f.y : 1.0 - f.y);
        sum += texelFetch(history, q, 0) * w;
        total += w;
    }
    if (total < 0.01) return;
    sum /= total;
    if (MOVING > 0.5) {
        // Shadows move across surfaces that do not: keep the past within
        // what the neighbourhood shows now.
        vec3 mean = vec3(0.0), square = vec3(0.0);
        for (int y = -2; y <= 2; ++y) for (int x = -2; x <= 2; ++x) {
            ivec2 q = clamp(at + ivec2(x, y), ivec2(0), ivec2(TRACED) - 1);
            vec3 c = texelFetch(path, q, 0).rgb;
            mean += c; square += c * c;
        }
        mean /= 25.0;
        vec3 spread = sqrt(max(square / 25.0 - mean * mean, 0.0)) * 0.7 + 0.02;
        sum.rgb = clamp(sum.rgb, mean - spread, mean + spread);
    }
    float frames = min(sum.a + 1.0, HISTORY);
    o = vec4(mix(sum.rgb, now, 1.0 / frames), frames);
}

#include "scene.glsl"
uniform sampler2D light;
uniform sampler2D surface;
// The finished picture, at full size. Geometry is traced again per pixel, so
// edges and the drawing on the table are sharp; only light is upsampled.
vec3 light_at(vec2 at, vec3 n, int id) {
    vec2 t = at * TRACED - 0.5, f = fract(t);
    ivec2 base = ivec2(floor(t));
    vec3 sum = vec3(0.0);
    float total = 0.0;
    for (int y = -1; y <= 2; ++y) for (int x = -1; x <= 2; ++x) {
        ivec2 q = clamp(base + ivec2(x, y), ivec2(0), ivec2(TRACED) - 1);
        vec4 b = texelFetch(surface, q, 0);
        if (int(b.w) != id) continue;
        vec2 d = (vec2(x, y) - f) * 0.62;
        float w = exp(-dot(d, d) * 2.2) * (pow(max(dot(n, unpack(b.xy)), 0.0), 16.0) + 1e-4);
        sum += texelFetch(light, q, 0).rgb * w;
        total += w;
    }
    return total > 0.0 ? sum / total : vec3(0.55);
}

float line(float away, float width, float foot) { return clamp((width + foot - abs(away)) / (2.0 * foot), 0.0, 1.0) * min(1.0, width / foot); }

vec3 table(vec3 p, float t, vec3 rd) {
    float foot = t * TAN / (SHOWN.y * max(-rd.z, 0.08)) * 1.1;
    vec3 c = PAPER;
    vec2 fine = abs(fract(p.xy / 0.05 + 0.5) - 0.5) * 0.05, major = abs(fract(p.xy / 0.25 + 0.5) - 0.5) * 0.25;
    float near = 1.0 - smoothstep(0.9, 1.7, length(p.xy - vec2(0.2, 0.0)));
    c = mix(c, vec3(0.42, 0.46, 0.47), near * 0.35 * max(line(fine.x, 0.0004, foot), line(fine.y, 0.0004, foot)));
    c = mix(c, vec3(0.26, 0.30, 0.31), near * 0.55 * max(line(major.x, 0.0007, foot), line(major.y, 0.0007, foot)));
    if (ENVELOPE.z > 0.0) {
        float r = length(p.xy), yaw = atan(p.y, p.x), reach = ENVELOPE.w;
        bool inside = yaw > ENVELOPE.x && yaw < ENVELOPE.y;
        vec3 ink = ENVELOPE.z > 1.5 ? vec3(0.70, 0.035, 0.02) : vec3(0.012, 0.014, 0.016);
        // Outside the grant the reachable table is hatched.
        if (!inside && r < reach && r > 0.13) {
            float hatch = abs(fract((p.x + p.y) / 0.034) - 0.5) * 0.034 * 0.7071;
            c = mix(c, vec3(0.16, 0.18, 0.18), 0.55 * line(hatch, 0.0009, foot));
        }
        if (r < reach) {
            vec2 a = vec2(cos(ENVELOPE.x), sin(ENVELOPE.x)), b = vec2(cos(ENVELOPE.y), sin(ENVELOPE.y));
            if (dot(p.xy, a) > 0.13) c = mix(c, ink, line(a.x * p.y - a.y * p.x, 0.0024, foot));
            if (dot(p.xy, b) > 0.13) c = mix(c, ink, line(b.x * p.y - b.y * p.x, 0.0024, foot));
        }
        c = mix(c, inside ? ink : vec3(0.10), (inside ? 1.0 : 0.6) * line(r - reach, inside ? 0.0024 : 0.0010, foot));
    }
    return c;
}

vec3 colour(vec3 ro, vec3 rd, Hit h) {
    if (h.id == 1) return table(ro + rd * h.t, h.t, rd);
    return albedo(h.id);
}

vec3 shade(vec2 at) {
    vec3 ro = EYE, rd = ray(at), n = vec3(0.0), sum = vec3(0.0);
    float through = 1.0;
    // Second time round: the reflection in lacquer, one ray, lit by what the
    // screen already knows.
    for (int bounce = 0; bounce < 2; ++bounce) {
        Hit h = trace(ro, rd, FAR);
        vec3 c = sky(rd), p = ro + rd * h.t;
        float mirror = 0.0;
        if (h.id == 0) {
            if (bounce == 1) c += vec3(1.0, 0.965, 0.90) * 7.0 * smoothstep(0.955, 0.975, dot(rd, normalize(LIGHT.xyz - ro)));
        } else {
            n = normalize(h.n);
            vec3 away = p - EYE;
            float depth = max(dot(away, FORWARD), 0.01);
            vec2 s = vec2(dot(away, RIGHT) / ASPECT, dot(away, UP)) / (TAN * depth);
            c = (h.id == 1 ? table(p, h.t, rd) : albedo(h.id)) * light_at(vec2(s.x * 0.5 + 0.5, 0.5 - s.y * 0.5), n, h.id);
            // The table runs out into the backdrop.
            if (h.id == 1) c = mix(c, sky(rd), smoothstep(0.95, 2.3, length(p.xy - vec2(0.15, 0.0))));
            int m = material(h.id);
            if (m == 1 || m == 2)
                mirror = (0.04 + 0.96 * pow(1.0 - max(-dot(rd, n), 0.0), 5.0)) * (m == 1 ? 0.7 : 0.9);
        }
        if (bounce == 1) mirror = 0.0;
        sum += through * (1.0 - mirror) * c;
        if (mirror == 0.0) break;
        through *= mirror;
        ro = p + n * 5e-4;
        rd = reflect(rd, n);
    }
    return sum;
}

void main() {
    // Several rays only where something ends.
    ivec2 at = ivec2(uv * TRACED);
    vec4 s = texelFetch(surface, at, 0);
    vec3 n = unpack(s.xy);
    bool edge = false;
    for (int i = 0; i < 4; ++i) {
        ivec2 q = clamp(at + ivec2(i < 2 ? i * 2 - 1 : 0, i < 2 ? 0 : i * 2 - 5), ivec2(0), ivec2(TRACED) - 1);
        vec4 b = texelFetch(surface, q, 0);
        edge = edge || b.w != s.w || dot(unpack(b.xy), n) < 0.8;
    }
    vec3 c = vec3(0.0);
    int rays = edge ? 4 : 1;
    for (int i = 0; i < rays; ++i) {
        // A rotated grid; the middle when there is only one.
        vec2 jitter = vec2(float(i) - 1.5, float((i * 2 + 1) % 5) - 1.5) * 0.25;
        c += min(shade(uv + (edge ? jitter : vec2(0.0)) / SHOWN), 3.0);
    }
    c /= float(rays);
    c *= 1.05;
    c = c * (1.0 + c / 6.0) / (1.0 + c * 0.55);
    c = pow(clamp(c, 0.0, 1.0), vec3(1.0 / 2.2));
    float grain = fract(52.9829189 * fract(dot(uv * SHOWN, vec2(0.06711056, 0.00583715))));
    o = vec4(c + (grain - 0.5) / 255.0, 1.0);
}

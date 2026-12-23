// The workcell as a set of analytic shapes, shared by every pass.
// The constants are filled by user/robot/scene.h; keep the two in step.
uniform vec4 u[76];
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 o;

#define EYE       u[0].xyz
#define TAN       u[0].w
#define RIGHT     u[1].xyz
#define ASPECT    u[1].w
#define UP        u[2].xyz
#define FRAME     u[2].w
#define FORWARD   u[3].xyz
#define TIME      u[3].w
#define ENVELOPE  u[8]           // yaw min, yaw max, 0 none / 1 shown / 2 touched, reach
#define TRACED    u[9].xy        // size of the traced images
#define SHOWN     u[9].zw        // size of the finished one
#define HISTORY   u[10].x        // most frames to average
#define MOVING    u[10].y
#define STRIDE    u[10].z
#define INK       u[10].w
#define LIGHT     u[11]          // centre of the softbox, half its side
#define ROUND0    12             // 5 cylinders then 3 capsules: a+r, b+material
#define ROUND1    28             //   the same, last frame
#define BOX0      44             // 6 boxes: centre+material, quaternion, half sides
#define BOX1      62             //   centre, quaternion, last frame
#define BOUNDS    u[74]          // sphere around all of the arm

const int CYLINDERS = 5, ROUNDS = 8, BOXES = 6, BLOCKS = 3;
const float FAR = 1e4, PI = 3.14159265;

struct Hit { float t; vec3 n; int id; };   // id: 0 sky, 1 table, 2.. rounds, 10.. boxes

vec3 turn(vec4 q, vec3 v) { return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v); }
vec3 unturn(vec4 q, vec3 v) { return turn(vec4(-q.xyz, q.w), v); }

vec3 ray(vec2 at) {
    vec2 p = vec2(at.x * 2.0 - 1.0, 1.0 - at.y * 2.0);
    return normalize(FORWARD + RIGHT * (p.x * TAN * ASPECT) + UP * (p.y * TAN));
}

// Where a point was on the screen last frame.
vec2 before(vec3 p, out float depth) {
    vec3 d = p - u[4].xyz;
    depth = dot(d, u[7].xyz);
    vec2 s = vec2(dot(d, u[5].xyz) / ASPECT, dot(d, u[6].xyz)) / (TAN * depth);
    return vec2(s.x * 0.5 + 0.5, 0.5 - s.y * 0.5);
}

vec2 pack(vec3 n) {
    vec2 p = n.xy / (abs(n.x) + abs(n.y) + abs(n.z));
    return n.z >= 0.0 ? p : (1.0 - abs(p.yx)) * vec2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
}
vec3 unpack(vec2 p) {
    vec3 n = vec3(p, 1.0 - abs(p.x) - abs(p.y));
    float t = max(-n.z, 0.0);
    n.xy -= vec2(n.x >= 0.0 ? t : -t, n.y >= 0.0 ? t : -t);
    return normalize(n);
}

void cylinder(vec3 ro, vec3 rd, vec3 a, vec3 b, float r, int id, inout Hit h) {
    vec3 ba = b - a, oc = ro - a;
    float baba = dot(ba, ba), bard = dot(ba, rd), baoc = dot(ba, oc);
    float k2 = baba - bard * bard, k1 = baba * dot(oc, rd) - baoc * bard;
    float k0 = baba * dot(oc, oc) - baoc * baoc - r * r * baba;
    float d = k1 * k1 - k2 * k0;
    if (d < 0.0) return;
    d = sqrt(d);
    float t = (-k1 - d) / k2, y = baoc + t * bard;
    if (y > 0.0 && y < baba) {
        if (t > 0.0 && t < h.t) h = Hit(t, (oc + t * rd - ba * y / baba) / r, id);
        return;
    }
    t = ((y < 0.0 ? 0.0 : baba) - baoc) / bard;
    if (abs(k1 + k2 * t) < d && t > 0.0 && t < h.t) h = Hit(t, ba * sign(y) / sqrt(baba), id);
}

void capsule(vec3 ro, vec3 rd, vec3 a, vec3 b, float r, int id, inout Hit h) {
    vec3 ba = b - a, oa = ro - a;
    float baba = dot(ba, ba), bard = dot(ba, rd), baoa = dot(ba, oa), rdoa = dot(rd, oa), oaoa = dot(oa, oa);
    float A = baba - bard * bard, B = baba * rdoa - baoa * bard, C = baba * oaoa - baoa * baoa - r * r * baba;
    float d = B * B - A * C;
    if (d < 0.0) return;
    float t = (-B - sqrt(d)) / A, y = baoa + t * bard;
    if (y <= 0.0 || y >= baba) {
        vec3 oc = y <= 0.0 ? oa : ro - b;
        B = dot(rd, oc);
        d = B * B - dot(oc, oc) + r * r;
        if (d < 0.0) return;
        t = -B - sqrt(d);
        y = y <= 0.0 ? 0.0 : baba;
    }
    if (t > 0.0 && t < h.t) h = Hit(t, (oa + t * rd - ba * y / baba) / r, id);
}

void box(vec3 ro, vec3 rd, vec3 c, vec4 q, vec3 s, int id, inout Hit h) {
    vec3 p = unturn(q, ro - c), d = unturn(q, rd);
    vec3 m = 1.0 / d, k = abs(m) * s, n = -m * p;
    vec3 t1 = n - k, t2 = n + k;
    float near = max(max(t1.x, t1.y), t1.z), far = min(min(t2.x, t2.y), t2.z);
    if (near > far || near <= 0.0 || near >= h.t) return;
    h = Hit(near, turn(q, -sign(d) * step(t1.yzx, t1.xyz) * step(t1.zxy, t1.xyz)), id);
}

bool near_arm(vec3 ro, vec3 rd) {
    vec3 c = ro - BOUNDS.xyz;
    float b = dot(c, rd), q = dot(c, c) - BOUNDS.w * BOUNDS.w;
    return q < 0.0 || (b < 0.0 && b * b > q);
}

Hit trace(vec3 ro, vec3 rd, float limit) {
    Hit h = Hit(limit, vec3(0.0), 0);
    if (rd.z < 0.0 && ro.z > 0.0) {
        float t = -ro.z / rd.z;
        if (t < h.t) h = Hit(t, vec3(0.0, 0.0, 1.0), 1);
    }
    for (int i = 0; i < BLOCKS; ++i)
        box(ro, rd, u[BOX0 + i * 3].xyz, u[BOX0 + i * 3 + 1], u[BOX0 + i * 3 + 2].xyz, 10 + i, h);
    if (near_arm(ro, rd)) {
        for (int i = 0; i < CYLINDERS; ++i)
            cylinder(ro, rd, u[ROUND0 + i * 2].xyz, u[ROUND0 + i * 2 + 1].xyz, u[ROUND0 + i * 2].w, 2 + i, h);
        for (int i = CYLINDERS; i < ROUNDS; ++i)
            capsule(ro, rd, u[ROUND0 + i * 2].xyz, u[ROUND0 + i * 2 + 1].xyz, u[ROUND0 + i * 2].w, 2 + i, h);
        for (int i = BLOCKS; i < BOXES; ++i)
            box(ro, rd, u[BOX0 + i * 3].xyz, u[BOX0 + i * 3 + 1], u[BOX0 + i * 3 + 2].xyz, 10 + i, h);
    }
    return h;
}

int material(int id) {
    if (id < 2) return 0;
    return int(id < 10 ? u[ROUND0 + (id - 2) * 2 + 1].w : u[BOX0 + (id - 10) * 3].w);
}

const vec3 PAPER = vec3(0.70, 0.71, 0.69);
vec3 albedo(int id) {
    if (id == 1) return PAPER;
    int m = material(id);
    if (m == 1) return vec3(0.80, 0.79, 0.76);     // painted link
    if (m == 2) return vec3(0.045, 0.047, 0.05);   // joint
    if (m == 3) return vec3(0.72, 0.40, 0.07);     // blocks
    if (m == 4) return vec3(0.06, 0.20, 0.46);
    return vec3(0.22, 0.42, 0.24);
}

vec3 sky(vec3 rd) { return mix(vec3(0.90, 0.91, 0.89), vec3(0.62, 0.68, 0.74), smoothstep(0.1, 1.0, rd.z)); }

// How a point moved since the last frame, by the thing it is part of.
vec3 previous(vec3 p, int id) {
    if (id < 2) return p;
    if (id < 10) {
        int i = (id - 2) * 2;
        vec3 a = u[ROUND0 + i].xyz, b = u[ROUND0 + i + 1].xyz, c = u[ROUND1 + i].xyz, d = u[ROUND1 + i + 1].xyz;
        vec3 v = normalize(b - a), w = normalize(d - c), x = cross(v, w), q = p - a;
        // The smallest rotation taking one axis to the other.
        return c + q * dot(v, w) + cross(x, q) + x * dot(x, q) / (1.0 + dot(v, w));
    }
    int i = id - 10;
    return u[BOX1 + i * 2].xyz + turn(u[BOX1 + i * 2 + 1], unturn(u[BOX0 + i * 3 + 1], p - u[BOX0 + i * 3].xyz));
}

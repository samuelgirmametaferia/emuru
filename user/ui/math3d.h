/* Small column-vector 3D math for Rayleigh mesh shaders. Matrices are stored
 * row-major (m[row][col]) so each row can be sent as one shader constant. */
#ifndef EMURU_MATH3D_H
#define EMURU_MATH3D_H
#include <math.h>
#include <string.h>

typedef struct { float m[4][4]; } mat4;
typedef struct { float x, y, z; } vec3;

static inline vec3 v3(float x, float y, float z) { vec3 v = { x, y, z }; return v; }
static inline vec3 v3_sub(vec3 a, vec3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline vec3 v3_add(vec3 a, vec3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline vec3 v3_scale(vec3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline float v3_dot(vec3 a, vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline vec3 v3_cross(vec3 a, vec3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static inline vec3 v3_norm(vec3 a) { float l = sqrtf(v3_dot(a, a)); return l > 0 ? v3_scale(a, 1.0f / l) : a; }

static inline mat4 m4_identity(void) {
    mat4 r; memset(&r, 0, sizeof(r));
    r.m[0][0] = r.m[1][1] = r.m[2][2] = r.m[3][3] = 1;
    return r;
}
static inline mat4 m4_mul(mat4 a, mat4 b) {
    mat4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j] + a.m[i][3] * b.m[3][j];
    return r;
}
static inline mat4 m4_translate(float x, float y, float z) {
    mat4 r = m4_identity(); r.m[0][3] = x; r.m[1][3] = y; r.m[2][3] = z; return r;
}
static inline mat4 m4_scale(float x, float y, float z) {
    mat4 r = m4_identity(); r.m[0][0] = x; r.m[1][1] = y; r.m[2][2] = z; return r;
}
static inline mat4 m4_rotate_y(float a) {
    mat4 r = m4_identity(); float c = cosf(a), s = sinf(a);
    r.m[0][0] = c; r.m[0][2] = s; r.m[2][0] = -s; r.m[2][2] = c; return r;
}
static inline mat4 m4_rotate_x(float a) {
    mat4 r = m4_identity(); float c = cosf(a), s = sinf(a);
    r.m[1][1] = c; r.m[1][2] = -s; r.m[2][1] = s; r.m[2][2] = c; return r;
}
static inline mat4 m4_rotate_z(float a) {
    mat4 r = m4_identity(); float c = cosf(a), s = sinf(a);
    r.m[0][0] = c; r.m[0][1] = -s; r.m[1][0] = s; r.m[1][1] = c; return r;
}
/* Rayleigh render targets store row 0 at the top, so clip-space y is flipped
 * here once and every 3D app gets an upright image. */
static inline mat4 m4_perspective(float fov_y, float aspect, float near, float far) {
    mat4 r; memset(&r, 0, sizeof(r));
    float f = 1.0f / tanf(fov_y * 0.5f);
    r.m[0][0] = f / aspect;
    r.m[1][1] = -f;
    r.m[2][2] = (far + near) / (near - far);
    r.m[2][3] = 2 * far * near / (near - far);
    r.m[3][2] = -1;
    return r;
}
static inline mat4 m4_look_at(vec3 eye, vec3 target, vec3 up) {
    vec3 f = v3_norm(v3_sub(target, eye));
    vec3 s = v3_norm(v3_cross(f, up));
    vec3 u = v3_cross(s, f);
    mat4 r = m4_identity();
    r.m[0][0] = s.x; r.m[0][1] = s.y; r.m[0][2] = s.z; r.m[0][3] = -v3_dot(s, eye);
    r.m[1][0] = u.x; r.m[1][1] = u.y; r.m[1][2] = u.z; r.m[1][3] = -v3_dot(u, eye);
    r.m[2][0] = -f.x; r.m[2][1] = -f.y; r.m[2][2] = -f.z; r.m[2][3] = v3_dot(f, eye);
    return r;
}

/* Mesh files baked by tools/bake_models.py. */
typedef struct { float px, py, pz, nx, ny, nz; unsigned char r, g, b, a; } mesh_vertex;
typedef struct { unsigned material, first, count; } mesh_group;
#endif

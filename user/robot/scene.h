/* The arm as shapes for the path tracer: fills the constants that
 * user/shaders/scene.glsl reads. */
#ifndef EMURU_SCENE_H
#define EMURU_SCENE_H
#include "arm.h"
#include <string.h>

#define SCENE_CONSTANTS 76
typedef struct { float u[SCENE_CONSTANTS][4]; int primed; } scene;
typedef struct { double yaw, pitch, distance, target[3]; } scene_camera;

enum { SCENE_EYE, SCENE_RIGHT, SCENE_UP, SCENE_FORWARD, SCENE_EYE_BEFORE, SCENE_ENVELOPE = 8, SCENE_SIZES, SCENE_MODE,
       SCENE_LIGHT, SCENE_ROUND = 12, SCENE_ROUND_BEFORE = 28, SCENE_BOX = 44, SCENE_BOX_BEFORE = 62, SCENE_BOUNDS = 74 };
enum { PAINT = 1, JOINT, BLOCK_A };

static inline void scene_put(float *out, double x, double y, double z, double w) {
    out[0] = (float)x; out[1] = (float)y; out[2] = (float)z; out[3] = (float)w;
}

static inline void scene_round(scene *s, int i, arm_point a, arm_point b, double r, int material) {
    scene_put(s->u[SCENE_ROUND + i * 2], a.x, a.y, a.z, r);
    scene_put(s->u[SCENE_ROUND + i * 2 + 1], b.x, b.y, b.z, material);
}

/* q = a * b for quaternions (x, y, z, w). */
static inline void scene_mul(const double *a, const double *b, double *q) {
    q[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    q[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    q[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    q[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

static inline void scene_box(scene *s, int i, double x, double y, double z, const double *q, double hx, double hy, double hz, int material) {
    scene_put(s->u[SCENE_BOX + i * 3], x, y, z, material);
    scene_put(s->u[SCENE_BOX + i * 3 + 1], q[0], q[1], q[2], q[3]);
    scene_put(s->u[SCENE_BOX + i * 3 + 2], hx, hy, hz, 0);
}

static inline arm_point scene_along(arm_point a, arm_point b, double t) {
    return (arm_point){ a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t };
}

/* Poses everything; 1 if anything moved since the last call. */
static inline int scene_pose(scene *s, const arm_state *arm) {
    float before[SCENE_BOUNDS - SCENE_ROUND][4];
    memcpy(before, s->u[SCENE_ROUND], sizeof(before));
    for (int i = 0; i < 16; ++i) memcpy(s->u[SCENE_ROUND_BEFORE + i], s->u[SCENE_ROUND + i], 16);
    for (int i = 0; i < 6; ++i) {
        memcpy(s->u[SCENE_BOX_BEFORE + i * 2], s->u[SCENE_BOX + i * 3], 16);
        memcpy(s->u[SCENE_BOX_BEFORE + i * 2 + 1], s->u[SCENE_BOX + i * 3 + 1], 16);
    }
    const double *q = arm->position;
    arm_point p[5];
    arm_chain(q, p);
    double c = cos(q[ARM_YAW]), n = sin(q[ARM_YAW]);
    arm_point side = { -n, c, 0 };     /* every joint but yaw turns about this */
#define OFF(at, d) (arm_point){ (at).x + side.x * (d), (at).y + side.y * (d), (at).z }
    arm_point foot = { 0, 0, 0 }, collar = { 0, 0, 0.055 }, turret = { 0, 0, ARM_SHOULDER_Z - 0.03 };
    scene_round(s, 0, foot, collar, 0.105, JOINT);
    scene_round(s, 1, collar, turret, 0.066, PAINT);
    scene_round(s, 2, OFF(p[1], -0.078), OFF(p[1], 0.078), 0.060, JOINT);
    scene_round(s, 3, OFF(p[2], -0.064), OFF(p[2], 0.064), 0.049, JOINT);
    scene_round(s, 4, OFF(p[3], -0.047), OFF(p[3], 0.047), 0.036, JOINT);
    scene_round(s, 5, scene_along(p[1], p[2], 0.06), scene_along(p[1], p[2], 0.94), 0.046, PAINT);
    scene_round(s, 6, scene_along(p[2], p[3], 0.05), scene_along(p[2], p[3], 0.95), 0.036, PAINT);
    scene_round(s, 7, p[3], scene_along(p[3], p[4], 0.42), 0.025, PAINT);
    for (int i = 0; i < ARM_BLOCKS; ++i) {
        double turn[4] = { 0, 0, sin(arm->block[i][3] / 2), cos(arm->block[i][3] / 2) };
        scene_box(s, i, arm->block[i][0], arm->block[i][1], arm->block[i][2], turn,
                  ARM_BLOCK / 2, ARM_BLOCK / 2, ARM_BLOCK / 2, BLOCK_A + i);
    }
    /* The hand: yaw, then pitch about `side`, then roll about its own axis. */
    double pitch = q[ARM_SHOULDER] + q[ARM_ELBOW] + q[ARM_WRIST];
    double yaw[4] = { 0, 0, sin(q[ARM_YAW] / 2), cos(q[ARM_YAW] / 2) }, tilt[4] = { 0, sin(pitch / 2), 0, cos(pitch / 2) };
    double roll[4] = { 0, 0, sin(q[ARM_ROLL] / 2), cos(q[ARM_ROLL] / 2) }, t[4], h[4];
    scene_mul(yaw, tilt, t);
    scene_mul(t, roll, h);
    arm_point palm = scene_along(p[3], p[4], 0.50), tips = scene_along(p[3], p[4], 0.84);
    scene_box(s, 3, palm.x, palm.y, palm.z, h, 0.026, 0.060, 0.014, JOINT);
    double open = 0.0415 + 0.013 * q[ARM_GRIP];
    /* The hand's y axis in the world. */
    double ax = 2 * (h[0] * h[1] - h[3] * h[2]), ay = 1 - 2 * (h[0] * h[0] + h[2] * h[2]), az = 2 * (h[1] * h[2] + h[3] * h[0]);
    for (int i = 0; i < 2; ++i) {
        double d = i ? open : -open;
        scene_box(s, 4 + i, tips.x + ax * d, tips.y + ay * d, tips.z + az * d, h, 0.013, 0.0045, 0.045, JOINT);
    }
#undef OFF
    double far = 0.3;
    arm_point middle = { p[2].x * 0.5, p[2].y * 0.5, 0.36 };
    for (int i = 0; i < 5; ++i) {
        double dx = p[i].x - middle.x, dy = p[i].y - middle.y, dz = p[i].z - middle.z, d = sqrt(dx * dx + dy * dy + dz * dz);
        if (d > far) far = d;
    }
    scene_put(s->u[SCENE_BOUNDS], middle.x, middle.y, middle.z, far + 0.125);
    scene_put(s->u[SCENE_LIGHT], 0.95, -1.15, 1.75, 0.34);
    if (!s->primed) return 1;
    /* A resting arm still jitters by less than anyone can see. */
    int moved = 0;
    for (int i = 0; i < SCENE_BOUNDS - SCENE_ROUND; ++i) {
        if (i >= SCENE_ROUND_BEFORE - SCENE_ROUND && i < SCENE_BOX - SCENE_ROUND) continue;
        if (i >= SCENE_BOX_BEFORE - SCENE_ROUND) break;
        for (int k = 0; k < 4; ++k) moved |= fabsf(before[i][k] - s->u[SCENE_ROUND + i][k]) > 2e-5f;
    }
    return moved;
}

/* Aims the camera; 1 if it moved. Call after scene_pose. */
static inline int scene_look(scene *s, const scene_camera *c, double field, double aspect) {
    float before[4][4];
    memcpy(before, s->u[SCENE_EYE], sizeof(before));
    double f[3] = { -cos(c->pitch) * cos(c->yaw), -cos(c->pitch) * sin(c->yaw), -sin(c->pitch) };
    double r[3] = { -sin(c->yaw), cos(c->yaw), 0 };
    double v[3] = { r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0] };
    scene_put(s->u[SCENE_EYE], c->target[0] - f[0] * c->distance, c->target[1] - f[1] * c->distance,
              c->target[2] - f[2] * c->distance, tan(field / 2));
    scene_put(s->u[SCENE_RIGHT], r[0], r[1], r[2], aspect);
    scene_put(s->u[SCENE_UP], v[0], v[1], v[2], s->u[SCENE_UP][3] + 1);
    scene_put(s->u[SCENE_FORWARD], f[0], f[1], f[2], 0);
    if (s->u[SCENE_UP][3] > 1e6f) s->u[SCENE_UP][3] = 1;
    if (!s->primed) memcpy(before, s->u[SCENE_EYE], sizeof(before));
    memcpy(s->u[SCENE_EYE_BEFORE], before, sizeof(before));
    int moved = !s->primed;
    for (int i = 0; i < 4; ++i) for (int k = 0; k < 3; ++k) moved |= before[i][k] != s->u[SCENE_EYE + i][k];
    if (!s->primed) {
        memcpy(s->u[SCENE_ROUND_BEFORE], s->u[SCENE_ROUND], 16 * 16);
        for (int i = 0; i < 6; ++i) {
            memcpy(s->u[SCENE_BOX_BEFORE + i * 2], s->u[SCENE_BOX + i * 3], 16);
            memcpy(s->u[SCENE_BOX_BEFORE + i * 2 + 1], s->u[SCENE_BOX + i * 3 + 1], 16);
        }
    }
    s->primed = 1;
    return moved;
}
#endif

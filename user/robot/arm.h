/* The simulated workcell: a six-axis arm on a table with three blocks.
 *
 * armd owns the physics and is the only program that moves anything; the
 * agent server and the path tracer share these definitions with it. Metres
 * and radians, z up, the shoulder above the origin. */
#ifndef EMURU_ARM_H
#define EMURU_ARM_H
#include <math.h>
#include <stdint.h>

#define ARM_AXES 6
#define ARM_BLOCKS 3
#define ARM_COMMAND "/arm/cmd"
#define ARM_STATE "/arm/state"
#define ARM_PI 3.14159265358979323846

enum { ARM_YAW, ARM_SHOULDER, ARM_ELBOW, ARM_WRIST, ARM_ROLL, ARM_GRIP };
static const char *const arm_axis_names[ARM_AXES] = { "yaw", "shoulder", "elbow", "wrist", "roll", "grip" };

#define ARM_SHOULDER_Z 0.34
#define ARM_UPPER 0.42
#define ARM_FORE 0.38
#define ARM_HAND 0.17
#define ARM_BLOCK 0.075

/* What the hardware itself can do. */
static const double arm_min[ARM_AXES] = { -2.9, -0.6, 0.0, -0.4, -3.1, 0.0 };
static const double arm_max[ARM_AXES] = { 2.9, 1.6, 2.6, 2.8, 3.1, 1.0 };
static const double arm_rate[ARM_AXES] = { 2.6, 2.2, 2.6, 3.0, 4.0, 4.0 };

typedef struct {
    uint64_t step;                      /* 1 kHz control periods so far */
    double position[ARM_AXES], velocity[ARM_AXES], target[ARM_AXES];
    double tip[3];
    double block[ARM_BLOCKS][4];        /* x, y, z of the centre, yaw */
    int32_t gripped;                    /* block in the hand, or -1 */
    uint32_t held;                      /* the kernel ordered a hold */
    uint64_t publisher;                 /* who sent the last command */
    uint64_t commands, clamped, holds;
    uint32_t late_mean_us, late_max_us; /* wake-up error, last second */
} arm_state;

typedef struct { double x, y, z; } arm_point;

/* The joints of the chain, base to tip. */
static inline void arm_chain(const double *q, arm_point out[5]) {
    double a1 = q[ARM_SHOULDER], a2 = a1 + q[ARM_ELBOW], a3 = a2 + q[ARM_WRIST];
    double r[5] = { 0, 0, 0, 0, 0 }, z[5] = { 0, ARM_SHOULDER_Z, 0, 0, 0 };
    r[2] = ARM_UPPER * sin(a1);        z[2] = z[1] + ARM_UPPER * cos(a1);
    r[3] = r[2] + ARM_FORE * sin(a2);  z[3] = z[2] + ARM_FORE * cos(a2);
    r[4] = r[3] + ARM_HAND * sin(a3);  z[4] = z[3] + ARM_HAND * cos(a3);
    for (int i = 0; i < 5; ++i) out[i] = (arm_point){ r[i] * cos(q[ARM_YAW]), r[i] * sin(q[ARM_YAW]), z[i] };
}

/* Joint angles that put the tip at (x, y, z) with the hand pointing down.
 * 0 if the arm cannot reach it. Leaves the grip alone. */
static inline int arm_solve(double x, double y, double z, double *q) {
    double r = sqrt(x * x + y * y), up = z + ARM_HAND - ARM_SHOULDER_Z;
    double d2 = r * r + up * up;
    double c = (d2 - ARM_UPPER * ARM_UPPER - ARM_FORE * ARM_FORE) / (2 * ARM_UPPER * ARM_FORE);
    if (r < 0.12 || c < -0.999 || c > 0.999) return 0;
    double bend = acos(c);
    double a1 = atan2(r, up) - atan2(ARM_FORE * sin(bend), ARM_UPPER + ARM_FORE * c);
    q[ARM_YAW] = atan2(y, x);
    q[ARM_SHOULDER] = a1;
    q[ARM_ELBOW] = bend;
    q[ARM_WRIST] = ARM_PI - a1 - bend;
    q[ARM_ROLL] = 0;
    for (int i = 0; i < ARM_GRIP; ++i) if (q[i] < arm_min[i] || q[i] > arm_max[i]) return 0;
    return 1;
}
#endif

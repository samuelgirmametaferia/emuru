/* armd - the arm's controller: a 1 kHz loop between two topics.
 *
 * It declares /arm/cmd with the limits of the hardware and publishes
 * /arm/state. It has no idea who may command the arm: by the time a command
 * reaches it, the kernel has already held it to somebody's grant. */
#include "cu.h"
#include "../robot/arm.h"
#include <emuru/topic.h>
#include <stdlib.h>
#include <string.h>

#define PERIOD_US 1000
#define STIFFNESS 22.0      /* rad/s; the joints are critically damped */

static arm_state now_state;

static void reset(arm_state *s) {
    memset(s, 0, sizeof(*s));
    arm_solve(0.46, 0.0, 0.36, s->position);
    s->position[ARM_GRIP] = 1.0;
    memcpy(s->target, s->position, sizeof(s->target));
    static const double at[ARM_BLOCKS][2] = { { 0.50, -0.26 }, { 0.58, 0.05 }, { 0.42, 0.30 } };
    for (int i = 0; i < ARM_BLOCKS; ++i) {
        s->block[i][0] = at[i][0];
        s->block[i][1] = at[i][1];
        s->block[i][2] = ARM_BLOCK / 2;
        s->block[i][3] = atan2(at[i][1], at[i][0]);
    }
    s->gripped = -1;
}

/* The height a block comes to rest at: on the table or on another block. */
static double support(const arm_state *s, int self) {
    double top = 0;
    for (int i = 0; i < ARM_BLOCKS; ++i) {
        if (i == self || i == s->gripped) continue;
        double dx = s->block[i][0] - s->block[self][0], dy = s->block[i][1] - s->block[self][1];
        if (fabs(dx) < ARM_BLOCK * 0.7 && fabs(dy) < ARM_BLOCK * 0.7 && s->block[i][2] < s->block[self][2] &&
            s->block[i][2] + ARM_BLOCK / 2 > top) top = s->block[i][2] + ARM_BLOCK / 2;
    }
    return top + ARM_BLOCK / 2;
}

static void step(arm_state *s, double dt, double fall[ARM_BLOCKS]) {
    for (int i = 0; i < ARM_AXES; ++i) {
        double a = STIFFNESS * STIFFNESS * (s->target[i] - s->position[i]) - 2 * STIFFNESS * s->velocity[i];
        s->velocity[i] += a * dt;
        s->position[i] += s->velocity[i] * dt;
    }
    arm_point chain[5];
    arm_chain(s->position, chain);
    s->tip[0] = chain[4].x; s->tip[1] = chain[4].y; s->tip[2] = chain[4].z;
    if (s->gripped < 0 && s->position[ARM_GRIP] < 0.45 && s->velocity[ARM_GRIP] < 0) {
        for (int i = 0; i < ARM_BLOCKS && s->gripped < 0; ++i) {
            double dx = s->block[i][0] - s->tip[0], dy = s->block[i][1] - s->tip[1], dz = s->block[i][2] - s->tip[2];
            if (dx * dx + dy * dy < 0.03 * 0.03 && fabs(dz) < 0.045) s->gripped = i;
        }
    } else if (s->gripped >= 0 && s->position[ARM_GRIP] > 0.55) {
        s->gripped = -1;
    }
    for (int i = 0; i < ARM_BLOCKS; ++i) {
        if (i == s->gripped) {
            memcpy(s->block[i], s->tip, sizeof(s->tip));
            s->block[i][3] = s->position[ARM_YAW] + s->position[ARM_ROLL];
            fall[i] = 0;
            continue;
        }
        double rest = support(s, i);
        if (s->block[i][2] > rest) {
            fall[i] += 9.81 * dt;
            s->block[i][2] -= fall[i] * dt;
        }
        if (s->block[i][2] <= rest) { s->block[i][2] = rest; fall[i] = 0; }
    }
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: armd [SECONDS]\n  runs the simulated arm (until stopped)\n")) return 0;
    uint64_t seconds = argc > 1 ? strtoull(argv[1], 0, 10) : 0;
    arm_state *s = &now_state;
    reset(s);
    emuru_actuator_limits limits = { .hz = 500, .lease_ms = 250 };
    for (int i = 0; i < ARM_AXES; ++i) {
        limits.min[i] = arm_min[i];
        limits.max[i] = arm_max[i];
        limits.rate[i] = arm_rate[i];
        limits.initial[i] = s->position[i];
    }
    emuru_topic command, state;
    long r = emuru_actuator_declare(ARM_COMMAND, ARM_AXES, &limits, &command);
    if (r < 0) { cu_error("armd", r == EMURU_EEXIST ? "already running" : "cannot declare the arm (%ld)", r); return 1; }
    r = emuru_topic_advertise(ARM_STATE, sizeof(arm_state), 64, &state);
    if (r < 0) { cu_error("armd", "cannot publish the state (%ld)", r); return 1; }
    printf("armd: " ARM_COMMAND " and " ARM_STATE " at %d Hz\n", 1000000 / PERIOD_US);
    fflush(stdout);

    uint64_t cycles_per_us = (uint64_t)emuru_call(SYS_TIME, 4, 0, 0, 0);
    if (!cycles_per_us) cycles_per_us = 1;
    double fall[ARM_BLOCKS] = { 0 };
    static uint32_t late[1024];
    unsigned samples = 0;
    uint64_t started = emuru_time_us(), due = started, before = started;
    while (!seconds || due - started < seconds * 1000000) {
        emuru_record record;
        while (emuru_topic_next(&command, &record)) {
            for (int i = 0; i < ARM_AXES; ++i) s->target[i] = emuru_command_value(&record, (unsigned)i);
            s->held = record.flags & EMURU_RECORD_HOLD;
            s->publisher = record.publisher;
            if (s->held) {
                ++s->holds;
                emuru_log("armd: hold, %d us after it was published, yaw=%d mrad moving at %d mrad/s",
                          (int)((__builtin_ia32_rdtsc() - record.stamp) / cycles_per_us),
                          (int)(s->position[0] * 1000), (int)(s->velocity[0] * 1000));
            } else ++s->commands;
            if (record.flags & EMURU_RECORD_CLAMPED) ++s->clamped;
        }
        uint64_t now = emuru_time_us();
        /* A stall is integrated in small steps, not one large one. */
        for (uint64_t left = now - before; left;) {
            uint64_t piece = left > PERIOD_US ? PERIOD_US : left;
            step(s, (double)piece / 1e6, fall);
            left -= piece;
        }
        before = now;
        ++s->step;
        memcpy(emuru_topic_loan(&state), s, sizeof(*s));
        emuru_topic_publish(&state);

        due += PERIOD_US;
        now = emuru_time_us();
        if (now < due) emuru_sleep_us(due - now);
        now = emuru_time_us();
        late[samples++] = (uint32_t)(now > due ? now - due : 0);
        if (now > due + 50 * PERIOD_US) due = now;   /* skipped, not replayed */
        if (samples == 1000) {
            uint32_t worst = 0;
            uint64_t sum = 0;
            for (unsigned i = 0; i < samples; ++i) { sum += late[i]; if (late[i] > worst) worst = late[i]; }
            s->late_mean_us = (uint32_t)(sum / samples);
            s->late_max_us = worst;
            samples = 0;
        }
    }
    return 0;
}

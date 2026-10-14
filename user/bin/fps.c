/* fps - compositor frame-rate telemetry from the GPU capability.
 * `fps --once` prints one line and exits (used by the boot smoke test). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <emuru/object.h>
#include <emuru/bootstrap.h>

typedef struct {
    uint16_t version, flags;
    uint32_t width, height, refresh_millihz, reserved;
    uint64_t completed_frames, last_present_tsc, interval_cycles, cycles_per_us;
} frame_telemetry;

#define GPU_TELEMETRY_OPERATION 6
#define GPU_RIGHT_ADAPTER_QUERY 1u
#define GPU_TELEMETRY_ACCELERATED_3D 1u

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    const emuru_environment *env = emuru_env();
    if (!env->gpu) { fputs("fps: needs the gpu capability\n", stderr); return 64; }
    frame_telemetry t;
    memset(&t, 0, sizeof(t));
    long r = emuru_syscall(SYS_SURFACE, env->gpu, GPU_TELEMETRY_OPERATION, GPU_RIGHT_ADAPTER_QUERY,
                           &t, sizeof(t), env->principal);
    if (r < 0 || t.version != 1 || (t.flags & ~GPU_TELEMETRY_ACCELERATED_3D) || t.reserved) return 70;
    uint64_t tenths = 0;
    if (t.interval_cycles && t.cycles_per_us) tenths = t.cycles_per_us * 10000000ull / t.interval_cycles;
    if (tenths > t.refresh_millihz / 100) tenths = t.refresh_millihz / 100;
    printf("fps: %llu.%llu compositor  |  frames %llu  |  target %u Hz  |  %ux%u\n",
           (unsigned long long)(tenths / 10), (unsigned long long)(tenths % 10),
           (unsigned long long)t.completed_frames, t.refresh_millihz / 1000, t.width, t.height);
    return 0;
}

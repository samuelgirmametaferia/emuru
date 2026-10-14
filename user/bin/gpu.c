/* gpu - Rayleigh, Emuru's explicit GPU API: device and live statistics.
 *
 *   gpu            device, backend and counters
 *   gpu --json     the same, for agents
 *   gpu rate       one second of live rates (submits, draws, vertices, frames) */
#include "cu.h"
#include <string.h>
#include <rayleigh.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: gpu [--json | rate]\n")) return 0;
    rl_device_info d;
    if (rl_query(&d) || d.backend == RL_BACKEND_NONE) { cu_error("gpu", "no Rayleigh device"); return 1; }
    rl_stats s;
    rl_statistics(&s);
    const char *backend = d.backend == RL_BACKEND_GPU ? "host GPU (VirGL)" : "software rasteriser";
    if (argc > 1 && !strcmp(argv[1], "rate")) {
        rl_stats a = s, b;
        emuru_sleep_us(1000000);
        rl_statistics(&b);
        printf("per second: %llu submits, %llu commands, %llu draws, %llu vertices, %llu presents, %llu KiB streamed\n",
               (unsigned long long)(b.submits - a.submits), (unsigned long long)(b.commands - a.commands),
               (unsigned long long)(b.draws - a.draws), (unsigned long long)(b.vertices - a.vertices),
               (unsigned long long)(b.presents - a.presents), (unsigned long long)((b.bytes_streamed - a.bytes_streamed) >> 10));
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--json")) {
        printf("{\"backend\": \"%s\", \"display\": [%u, %u], \"max_image\": %u, \"cpus\": %u, \"frames\": %llu, "
               "\"submits\": %llu, \"draws\": %llu, \"vertices\": %llu, \"images\": %u, \"buffers\": %u, \"pipelines\": %u}\n",
               d.backend == RL_BACKEND_GPU ? "virgl" : "software", d.display_width, d.display_height, d.max_image_dimension,
               d.cpu_count, (unsigned long long)d.frames, (unsigned long long)s.submits, (unsigned long long)s.draws,
               (unsigned long long)s.vertices, s.images, s.buffers, s.pipelines);
        return 0;
    }
    printf("Rayleigh %u on %s\n", d.version, backend);
    printf("  display     %u x %u, images up to %u px\n", d.display_width, d.display_height, d.max_image_dimension);
    printf("  frames      %llu presented\n", (unsigned long long)d.frames);
    printf("  this app    %llu submits, %llu draws, %llu vertices\n", (unsigned long long)s.submits,
           (unsigned long long)s.draws, (unsigned long long)s.vertices);
    printf("  objects     %u images, %u buffers, %u pipelines\n", s.images, s.buffers, s.pipelines);
    printf("try: gpu rate\n");
    return 0;
}

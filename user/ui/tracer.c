#include "tracer.h"
#include "../shaders/shaders.h"
#include <string.h>

enum { SURFACE, PATH, REUSE, FILTER, SHOW };

int tracer_init(tracer *t) {
    memset(t, 0, sizeof(*t));
    rl_commands_init(&t->commands);
    rl_shader screen;
    if (rl_shader_create(RL_STAGE_VERTEX, shader_screen, &screen)) return -1;
    const char *const text[5] = { shader_surface, shader_path, shader_reuse, shader_filter, shader_show };
    for (int i = 0; i < 5; ++i) {
        rl_pipeline_desc d;
        memset(&d, 0, sizeof(d));
        d.vertex_shader = screen;
        if (rl_shader_create(RL_STAGE_FRAGMENT, text[i], &d.fragment_shader)) return -1;
        d.stride = 8;
        d.attribute_count = 1;
        d.attributes[0] = (rl_vertex_attribute){ RL_FLOAT2, 0 };
        if (rl_pipeline_create(&d, &t->pipelines[i])) return -1;
    }
    return 0;
}

static int target(rl_image *image, uint32_t w, uint32_t h, uint32_t format) {
    rl_image_info info;
    if (*image) rl_destroy(*image);
    *image = 0;
    if (rl_image_create(w, h, format, RL_USAGE_RENDER | RL_USAGE_SAMPLED, &info)) return -1;
    *image = info.handle;
    return 0;
}

int tracer_resize(tracer *t, uint32_t width, uint32_t height, double fraction) {
    if (width < 16) width = 16;
    if (height < 16) height = 16;
    uint32_t w = (uint32_t)(width * fraction), h = (uint32_t)(height * fraction);
    if (width != t->width || height != t->height) {
        if (t->out.handle) rl_destroy(t->out.handle);
        t->out.handle = 0;
        if (rl_image_create(width, height, RL_FORMAT_BGRA8, RL_USAGE_RENDER | RL_USAGE_SAMPLED, &t->out)) return -1;
    }
    if (w != t->traced_width || h != t->traced_height) {
        for (int i = 0; i < 2; ++i)
            if (target(&t->surface[i], w, h, RL_FORMAT_RGBA32F) || target(&t->history[i], w, h, RL_FORMAT_RGBA16F) ||
                target(&t->soft[i], w, h, RL_FORMAT_RGBA16F)) return -1;
        if (target(&t->path, w, h, RL_FORMAT_RGBA16F)) return -1;
        t->frame = 0;
    }
    t->width = width; t->height = height;
    t->traced_width = w; t->traced_height = h;
    t->fraction = fraction;
    t->still = 0;
    return 0;
}

static void pass(tracer *t, int program, rl_image out, uint32_t w, uint32_t h, int count, const rl_image *in) {
    static const float triangle[6] = { -1, -1, 3, -1, -1, 3 };
    rl_commands *c = &t->commands;
    rl_cmd_begin_pass(c, out, 0, 0, 0, 0, 0, 0, 1);
    rl_cmd_viewport(c, 0, 0, (float)w, (float)h, 0, 1);
    rl_cmd_scissor(c, 0, 0, 0, 0);
    rl_cmd_pipeline(c, t->pipelines[program]);
    rl_cmd_constants(c, RL_STAGE_FRAGMENT, t->world.u[0], SCENE_CONSTANTS);
    for (int i = 0; i < count; ++i) rl_cmd_texture(c, (uint32_t)i, in[i], RL_SAMPLER_NEAREST);
    rl_cmd_draw_inline(c, triangle, 3, 8);
    rl_cmd_end_pass(c);
}

int tracer_frame(tracer *t, int moved) {
    uint32_t w = t->traced_width, h = t->traced_height;
    int now = (int)(t->frame & 1), before = !now;
    if (moved) t->still = 0; else ++t->still;
    /* While things move only recent light counts; at rest it accumulates. */
    scene_put(t->world.u[SCENE_SIZES], w, h, t->width, t->height);
    scene_put(t->world.u[SCENE_MODE], t->frame < 2 ? 1 : t->still < 8 ? 14 : 2000, t->still < 8, 1, 0);
    rl_commands_reset(&t->commands);
    pass(t, SURFACE, t->surface[now], w, h, 0, 0);
    pass(t, PATH, t->path, w, h, 1, &t->surface[now]);
    pass(t, REUSE, t->history[now], w, h, 4,
         (rl_image[]){ t->path, t->surface[now], t->history[before], t->surface[before] });
    rl_image light = t->history[now];
    for (int i = 0; i < 4; ++i) {
        t->world.u[SCENE_MODE][2] = (float)(1 << i);
        pass(t, FILTER, t->soft[i & 1], w, h, 2, (rl_image[]){ light, t->surface[now] });
        light = t->soft[i & 1];
    }
    pass(t, SHOW, t->out.handle, t->width, t->height, 2, (rl_image[]){ light, t->surface[now] });
    ++t->frame;
    return rl_submit(&t->commands);
}

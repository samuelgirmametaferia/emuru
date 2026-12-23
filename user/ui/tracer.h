/* The path tracer: five passes of user/shaders over a scene (scene.h). */
#ifndef EMURU_TRACER_H
#define EMURU_TRACER_H
#include <rayleigh.h>
#include "../robot/scene.h"

typedef struct {
    scene world;
    rl_image_info out;              /* finished picture, RL_FORMAT_BGRA8 */
    uint32_t width, height;         /* of the picture */
    uint32_t traced_width, traced_height;
    double fraction;                /* traced size over picture size */
    unsigned still;                 /* frames since anything moved */
    unsigned frame;
    rl_image surface[2], history[2], soft[2], path;
    rl_pipeline pipelines[5];
    rl_commands commands;
} tracer;

/* 0, or -1 when this machine's GPU cannot run it. */
int tracer_init(tracer *t);
int tracer_resize(tracer *t, uint32_t width, uint32_t height, double fraction);
/* Renders one frame into t->out. `moved`: what scene_pose/scene_look said. */
int tracer_frame(tracer *t, int moved);
#endif

/* desk_live — live wallpapers, drawn by the GPU every frame.
 *
 *   live:galaxy  ~75,000 orbiting stars, positioned in a vertex shader
 *   live:aurora  a night sky computed per pixel in a fragment shader: a
 *                gradient, three drifting curtains of light (sharp lower
 *                edge, rays fading upward, green turning violet with height)
 *                and twinkling stars from an integer-free hash
 *
 * Both take one number per frame from the CPU, the time; everything else
 * happens on the GPU. The aurora is one quad: two triangles covering the
 * rectangle, so its cost is a fixed ~70 instructions per pixel. See desk.h. */
#include "desk.h"
#include <string.h>

static const char *AURORA_VS =
    "VERT\n"
    "DCL IN[0]\n"
    "DCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\n"
    "IMM[0] FLT32 {    0.0000,     1.0000,     0.0000,     0.0000}\n"
    "  0: MOV OUT[0].xy, IN[0].xyyy\n"
    "  1: MOV OUT[0].z, IMM[0].xxxx\n"
    "  2: MOV OUT[0].w, IMM[0].yyyy\n"
    "  3: MOV OUT[1], IN[0].zwzw\n"
    "  4: END\n";

/* One curtain: L = IMM[11 + k] = {phase, height offset, intensity, 0}.
 * TEMP[0] accumulates colour; TEMP[1..4] are scratch. */
#define CURTAIN(L)                                                              \
    "MAD TEMP[1].x, IN[0].xxxx, IMM[5].xxxx, " L ".xxxx\n"                      \
    "MAD TEMP[1].x, CONST[0].xxxx, IMM[5].yyyy, TEMP[1].xxxx\n"                 \
    "SIN TEMP[1].y, TEMP[1].xxxx\n"                                             \
    "MUL TEMP[1].z, IN[0].xxxx, IMM[5].zzzz\n"                                  \
    "MAD TEMP[1].z, -CONST[0].xxxx, IMM[5].wwww, TEMP[1].zzzz\n"                \
    "ADD TEMP[1].z, TEMP[1].zzzz, " L ".xxxx\n"                                 \
    "SIN TEMP[1].z, TEMP[1].zzzz\n"                                             \
    "MAD TEMP[2].x, TEMP[1].yyyy, IMM[6].yyyy, IMM[6].xxxx\n"                   \
    "MAD TEMP[2].x, TEMP[1].zzzz, IMM[6].zzzz, TEMP[2].xxxx\n"                  \
    "ADD TEMP[2].x, TEMP[2].xxxx, " L ".yyyy\n"                                 \
    "ADD TEMP[2].y, IN[0].yyyy, -TEMP[2].xxxx\n"                                \
    "MUL TEMP[2].z, TEMP[2].yyyy, IMM[6].wwww\n"                                \
    "MUL TEMP[2].z, TEMP[2].zzzz, TEMP[2].zzzz\n"                               \
    "MUL TEMP[2].z, TEMP[2].zzzz, -IMM[0].wwww\n"                               \
    "EX2 TEMP[2].z, TEMP[2].zzzz\n"                                             \
    "MUL TEMP[2].w, TEMP[2].yyyy, -IMM[7].xxxx\n"                               \
    "MUL TEMP[2].w, TEMP[2].wwww, IMM[0].wwww\n"                                \
    "EX2 TEMP[2].w, TEMP[2].wwww\n"                                             \
    "CMP TEMP[3].x, TEMP[2].yyyy, TEMP[2].zzzz, TEMP[2].wwww\n"                 \
    "MUL TEMP[3].y, IN[0].xxxx, IMM[7].yyyy\n"                                  \
    "MAD TEMP[3].y, TEMP[1].zzzz, IMM[7].zzzz, TEMP[3].yyyy\n"                  \
    "MAD TEMP[3].y, CONST[0].xxxx, IMM[7].wwww, TEMP[3].yyyy\n"                 \
    "SIN TEMP[3].y, TEMP[3].yyyy\n"                                             \
    "MAD TEMP[3].y, TEMP[3].yyyy, IMM[8].yyyy, IMM[8].xxxx\n"                   \
    "MUL TEMP[3].z, IN[0].xxxx, IMM[8].zzzz\n"                                  \
    "MAD TEMP[3].z, -CONST[0].xxxx, IMM[8].wwww, TEMP[3].zzzz\n"                \
    "SIN TEMP[3].z, TEMP[3].zzzz\n"                                             \
    "MAD TEMP[3].z, TEMP[3].zzzz, IMM[14].yyyy, IMM[14].xxxx\n"                 \
    "MUL TEMP[3].x, TEMP[3].xxxx, TEMP[3].yyyy\n"                               \
    "MUL TEMP[3].x, TEMP[3].xxxx, TEMP[3].zzzz\n"                               \
    "MUL TEMP[3].x, TEMP[3].xxxx, " L ".zzzz\n"                                 \
    "MUL_SAT TEMP[3].w, TEMP[2].yyyy, IMM[9].wwww\n"                            \
    "LRP TEMP[4].xyz, TEMP[3].wwww, IMM[4].xyzz, IMM[3].xyzz\n"                 \
    "MAD TEMP[0].xyz, TEMP[4].xyzz, TEMP[3].xxxx, TEMP[0].xyzz\n"

static const char *AURORA_FS =
    "FRAG\n"
    "DCL IN[0], GENERIC[0], PERSPECTIVE\n"
    "DCL OUT[0], COLOR\n"
    "DCL CONST[0]\n"
    "DCL TEMP[0..7]\n"
    "IMM[0] FLT32 {    0.0000,     1.0000,     0.5000,     1.4427}\n"
    "IMM[1] FLT32 {    0.0100,     0.0150,     0.0550,     0.0000}\n"   /* sky top */
    "IMM[2] FLT32 {    0.0300,     0.0750,     0.1100,     0.0000}\n"   /* sky horizon */
    "IMM[3] FLT32 {    0.1000,     0.9500,     0.5500,     0.0000}\n"   /* curtain base: green */
    "IMM[4] FLT32 {    0.5500,     0.2500,     0.9500,     0.0000}\n"   /* curtain top: violet */
    "IMM[5] FLT32 {    3.1000,     0.0900,     7.3000,     0.1500}\n"   /* wave freqs and speeds */
    "IMM[6] FLT32 {    0.5600,     0.0700,     0.0350,    26.0000}\n"   /* height, amplitudes, edge */
    "IMM[7] FLT32 {    4.5000,    90.0000,     4.0000,     0.3000}\n"   /* fade, ray freq/warp/speed */
    "IMM[8] FLT32 {    0.5500,     0.4500,    23.0000,     0.2000}\n"
    "IMM[9] FLT32 {    0.1031,    33.3300,     0.9978,     5.0000}\n"   /* hash, star threshold */
    "IMM[10] FLT32 {   0.9000,     0.9500,     1.0000,     2.0000}\n"   /* star colour, twinkle */
    "IMM[11] FLT32 {   0.0000,     0.0000,     0.9000,     0.0000}\n"   /* curtain layers */
    "IMM[12] FLT32 {   2.1000,     0.0800,     0.5500,     0.0000}\n"
    "IMM[13] FLT32 {   4.4000,    -0.0600,     0.4000,     0.0000}\n"
    "IMM[14] FLT32 {   0.7200,     0.2800,     0.0000,     0.0000}\n"
    "LRP TEMP[0].xyz, IN[0].yyyy, IMM[1].xyzz, IMM[2].xyzz\n"
    /* stars: hash of the 2-pixel cell (Hoskins hash12, no sin) */
    "MUL TEMP[5].xy, IN[0].xyyy, CONST[0].zwww\n"
    "FLR TEMP[5].xy, TEMP[5].xyyy\n"
    "MUL TEMP[6].xyz, TEMP[5].xyxx, IMM[9].xxxx\n"
    "FRC TEMP[6].xyz, TEMP[6].xyzz\n"
    "ADD TEMP[7].xyz, TEMP[6].yzxx, IMM[9].yyyy\n"
    "DP3 TEMP[7].x, TEMP[6].xyzz, TEMP[7].xyzz\n"
    "ADD TEMP[6].xyz, TEMP[6].xyzz, TEMP[7].xxxx\n"
    "ADD TEMP[7].y, TEMP[6].xxxx, TEMP[6].yyyy\n"
    "MUL TEMP[7].y, TEMP[7].yyyy, TEMP[6].zzzz\n"
    "FRC TEMP[7].y, TEMP[7].yyyy\n"
    "SGE TEMP[7].z, TEMP[7].yyyy, IMM[9].zzzz\n"
    "MUL TEMP[7].w, TEMP[7].yyyy, IMM[7].yyyy\n"
    "MAD TEMP[7].w, CONST[0].xxxx, IMM[10].wwww, TEMP[7].wwww\n"
    "SIN TEMP[7].w, TEMP[7].wwww\n"
    "MAD TEMP[7].w, TEMP[7].wwww, IMM[0].zzzz, IMM[0].zzzz\n"
    "MUL TEMP[7].z, TEMP[7].zzzz, TEMP[7].wwww\n"
    "MUL TEMP[7].z, TEMP[7].zzzz, IN[0].yyyy\n"
    "MAD TEMP[0].xyz, IMM[10].xyzz, TEMP[7].zzzz, TEMP[0].xyzz\n"
    CURTAIN("IMM[11]")
    CURTAIN("IMM[12]")
    CURTAIN("IMM[13]")
    "MOV OUT[0].xyz, TEMP[0].xyzz\n"
    "MOV OUT[0].w, IMM[0].yyyy\n"
    "END\n";

static struct { int ready, failed; rl_buffer quad; rl_pipeline pipeline; } aurora;

static int aurora_create(void) {
    if (aurora.ready) return 1;
    if (aurora.failed) return 0;
    aurora.failed = 1;
    /* clip x, y, then u, v. Rayleigh's render targets put clip y = -1 at
     * the top of the rectangle, so v = 1 (the sky) goes there. */
    static const float quad[6][4] = {
        { -1, -1, 0, 1 }, { 1, -1, 1, 1 }, { 1, 1, 1, 0 },
        { -1, -1, 0, 1 }, { 1, 1, 1, 0 }, { -1, 1, 0, 0 },
    };
    void *map;
    if (rl_buffer_create(sizeof(quad), RL_BUFFER_VERTEX, &aurora.quad, &map)) return 0;
    memcpy(map, quad, sizeof(quad));
    rl_upload(aurora.quad, 0, 0, sizeof(quad), 0);
    rl_shader vs, fs;
    if (rl_shader_create(RL_STAGE_VERTEX, AURORA_VS, &vs) || rl_shader_create(RL_STAGE_FRAGMENT, AURORA_FS, &fs))
        return 0;
    rl_pipeline_desc d;
    memset(&d, 0, sizeof(d));
    d.vertex_shader = vs;
    d.fragment_shader = fs;
    d.stride = 16;
    d.attribute_count = 1;
    d.attributes[0] = (rl_vertex_attribute){ RL_FLOAT4, 0 };
    d.topology = RL_TRIANGLES;
    d.blend = RL_BLEND_NONE;
    d.depth = RL_DEPTH_NONE;
    d.cull = RL_CULL_NONE;
    if (rl_pipeline_create(&d, &aurora.pipeline)) return 0;
    aurora.failed = 0;
    aurora.ready = 1;
    return 1;
}

static void aurora_draw(ui_gfx *g, float x, float y, float w, float h, float target_w, float target_h, float time_s) {
    ui_gfx_flush(g);
    g->batch_kind = 0;
    float consts[4] = { time_s, 0, w * 0.5f, h * 0.5f };
    rl_cmd_viewport(&g->commands, x, y, w, h, 0, 1);
    rl_cmd_pipeline(&g->commands, aurora.pipeline);
    rl_cmd_vertex_buffer(&g->commands, aurora.quad, 0);
    rl_cmd_constants(&g->commands, RL_STAGE_FRAGMENT, consts, 1);
    rl_cmd_draw(&g->commands, 0, 6);
    rl_cmd_viewport(&g->commands, 0, 0, target_w, target_h, 0, 1);
}

int desk_live_is(const char *wallpaper) {
    return !strcmp(wallpaper, DESK_LIVE_GALAXY) || !strcmp(wallpaper, DESK_LIVE_AURORA);
}

int desk_live_draw(const char *wallpaper, ui_gfx *g, float x, float y, float w, float h, float target_w,
                   float target_h, uint64_t now_us) {
    float t = (float)((double)now_us / 1e6);
    if (!strcmp(wallpaper, DESK_LIVE_GALAXY)) {
        desk_galaxy *gx = desk_galaxy_create();
        if (!gx) return 0;
        ui_gradient(g, x, y, w, h, 0xff05060c, 0xff020205);
        desk_galaxy_draw(gx, g, x, y, w, h, target_w, target_h, t * 0.6f, t * 0.015f, 1.05f, 1.15f);
        return 1;
    }
    if (!strcmp(wallpaper, DESK_LIVE_AURORA)) {
        if (!aurora_create()) return 0;
        aurora_draw(g, x, y, w, h, target_w, target_h, t);
        return 1;
    }
    return 0;
}

/* Harvard — the crest in real-time 3D on the GPU.
 *
 * The crest is baked geometry (tools/bake_models.py): an extruded, bevelled
 * shield, gilt-edged open books and extruded serif letters. Each frame:
 *   1. a 3D pass renders the crest, its mirror reflection and a glossy floor
 *      into a 2x-resolution target with a depth buffer (4x supersampling);
 *   2. a 2D pass composes a vignetted backdrop, drifting gold motes, the
 *      downsampled 3D image (linear filter = box resolve) and typography.
 * Drag to orbit, scroll to zoom, Space to pause, R to reset.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <emuru/object.h>
#include "../ui/ui.h"
#include "../ui/math3d.h"

static int ssaa = 2; /* adaptive: drops to 1 when frames run slow */

/* The host draw path loses indices past ~8192 per buffer, so the index list is
 * split over several buffers of at most MESH_CHUNK indices (a multiple of 3). */
#define MESH_CHUNK 8190
#define MESH_CHUNKS 4
typedef struct {
    unsigned vertex_count, index_count, group_count;
    mesh_group groups[8];
    rl_buffer vertices, indices[MESH_CHUNKS];
} gpu_mesh;

static gpu_mesh crest;
static rl_buffer floor_vertices;
static rl_pipeline lit, lit_blend, composite;
static rl_image_info scene, depth;
static uint32_t scene_w, scene_h;
static float yaw = 0.0f, pitch = 0.10f, distance = 6.2f;
static float user_yaw;
static float spin_velocity = 0.0f;
static int paused, dragging, drag_x, drag_y;
static float time_s, anim_s, view_pitch;
static vec3 light_key = { -0.45f, 0.75f, 0.85f }, light_fill = { 0.9f, 0.1f, 0.4f };
#define SHADOW_RINGS 7
#define SHADOW_SEGS 28
#define FLOOR_VERTS (6 + SHADOW_RINGS * SHADOW_SEGS * 3)
static int gpu_ok = 1;
static char status[96];

static ui_font *f_title, *f_sub, *f_small, *f_hint;

typedef struct { float x, y, speed, size, phase; } mote;
static mote motes[48];

static int load_mesh(const char *path, gpu_mesh *mesh) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char magic[4];
    unsigned header[3];
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "EMSH", 4) || fread(header, 4, 3, f) != 3) { fclose(f); return -1; }
    mesh->vertex_count = header[0];
    mesh->index_count = header[1];
    mesh->group_count = header[2] < 8 ? header[2] : 8;
    fread(mesh->groups, sizeof(mesh_group), mesh->group_count, f);
    if (mesh->index_count > MESH_CHUNK * MESH_CHUNKS) { fclose(f); return -1; }
    void *vmap;
    uint32_t vbytes = mesh->vertex_count * (uint32_t)sizeof(mesh_vertex);
    uint32_t ibytes = mesh->index_count * 4;
    if (rl_buffer_create(vbytes, RL_BUFFER_VERTEX, &mesh->vertices, &vmap)) { fclose(f); return -1; }
    uint32_t *indices = malloc(ibytes);
    if (!indices) { fclose(f); return -1; }
    /* Read in chunks: a single large fread may be capped by the file layer. */
    uint32_t got = 0;
    while (got < vbytes) {
        size_t n = fread((char *)vmap + got, 1, vbytes - got > 32768 ? 32768 : vbytes - got, f);
        if (!n) break;
        got += (uint32_t)n;
    }
    uint32_t igot = 0;
    while (igot < ibytes) {
        size_t n = fread((char *)indices + igot, 1, ibytes - igot > 32768 ? 32768 : ibytes - igot, f);
        if (!n) break;
        igot += (uint32_t)n;
    }
    fclose(f);
    if (got < vbytes || igot < ibytes) { free(indices); return -1; }
    for (uint32_t o = 0; o < vbytes; o += 16384) rl_upload(mesh->vertices, o, 0, vbytes - o > 16384 ? 16384 : vbytes - o, 0);
    for (unsigned c = 0, first = 0; first < mesh->index_count; ++c, first += MESH_CHUNK) {
        unsigned n = mesh->index_count - first < MESH_CHUNK ? mesh->index_count - first : MESH_CHUNK;
        void *imap;
        if (rl_buffer_create(n * 4, RL_BUFFER_INDEX, &mesh->indices[c], &imap)) { free(indices); return -1; }
        memcpy(imap, indices + first, n * 4);
        rl_upload(mesh->indices[c], 0, 0, n * 4, 0);
    }
    free(indices);
    return 0;
}

static int create_pipelines(void) {
    rl_pipeline_desc d;
    memset(&d, 0, sizeof(d));
    d.vertex_shader = RL_SHADER_VS_MESH;
    d.fragment_shader = RL_SHADER_FS_LIT;
    d.stride = sizeof(mesh_vertex);
    d.attribute_count = 3;
    d.attributes[0] = (rl_vertex_attribute){ RL_FLOAT3, 0 };
    d.attributes[1] = (rl_vertex_attribute){ RL_FLOAT3, 12 };
    d.attributes[2] = (rl_vertex_attribute){ RL_UNORM8X4, 24 };
    d.topology = RL_TRIANGLES;
    d.depth = RL_DEPTH_TEST_WRITE;
    d.cull = RL_CULL_NONE;
    if (rl_pipeline_create(&d, &lit)) return -1;
    d.blend = RL_BLEND_ALPHA;
    d.depth = RL_DEPTH_TEST;
    if (rl_pipeline_create(&d, &lit_blend)) return -1;
    memset(&d, 0, sizeof(d));
    d.vertex_shader = RL_SHADER_VS_2D;
    d.fragment_shader = RL_SHADER_FS_TEXTURE;
    d.stride = 36;
    d.attribute_count = 4;
    d.attributes[0] = (rl_vertex_attribute){ RL_FLOAT2, 0 };
    d.attributes[1] = (rl_vertex_attribute){ RL_FLOAT2, 8 };
    d.attributes[2] = (rl_vertex_attribute){ RL_UNORM8X4, 16 };
    d.attributes[3] = (rl_vertex_attribute){ RL_FLOAT4, 20 };
    d.blend = RL_BLEND_PREMULTIPLIED;
    return rl_pipeline_create(&d, &composite);
}

static void create_floor(void) {
    /* A large quad at the crest's foot, then concentric translucent black
     * ellipses stacked a hair above it: a soft contact shadow that can be
     * scaled with the crest's bob. */
    static mesh_vertex verts[FLOOR_VERTS];
    float y = -1.42f, s = 6.0f;
    float corners[4][2] = { { -s, -s }, { s, -s }, { s, s }, { -s, s } };
    int order[6] = { 0, 1, 2, 0, 2, 3 };
    int n = 0;
    for (int i = 0; i < 6; ++i) {
        mesh_vertex *v = &verts[n++];
        v->px = corners[order[i]][0];
        v->py = y;
        v->pz = corners[order[i]][1];
        v->nx = 0; v->ny = 1; v->nz = 0;
        v->r = 10; v->g = 8; v->b = 12; v->a = 205;
    }
    for (int ring = 0; ring < SHADOW_RINGS; ++ring) {
        float k = 1.0f - 0.82f * ring / (SHADOW_RINGS - 1);
        float rx = 1.45f * k, rz = 0.62f * k;
        for (int i = 0; i < SHADOW_SEGS; ++i) {
            float a0 = 6.2831853f * i / SHADOW_SEGS, a1 = 6.2831853f * (i + 1) / SHADOW_SEGS;
            float pts[3][2] = { { 0, 0 }, { cosf(a0) * rx, sinf(a0) * rz }, { cosf(a1) * rx, sinf(a1) * rz } };
            for (int j = 0; j < 3; ++j) {
                mesh_vertex *v = &verts[n++];
                v->px = pts[j][0];
                v->py = y + 0.004f * (ring + 1);
                v->pz = pts[j][1];
                v->nx = 0; v->ny = 1; v->nz = 0;
                v->r = 0; v->g = 0; v->b = 0; v->a = 30;
            }
        }
    }
    void *map;
    if (!rl_buffer_create(sizeof(verts), RL_BUFFER_VERTEX, &floor_vertices, &map)) {
        memcpy(map, verts, sizeof(verts));
        rl_upload(floor_vertices, 0, 0, sizeof(verts), 0);
    }
}

static void ensure_targets(uint32_t w, uint32_t h) {
    uint32_t sw = w * ssaa, sh = h * ssaa;
    if (sw > 4096) sw = 4096;
    if (sh > 4096) sh = 4096;
    if (scene.handle && scene_w == sw && scene_h == sh) return;
    if (scene.handle) { rl_destroy(scene.handle); rl_destroy(depth.handle); }
    rl_image_create(sw, sh, RL_FORMAT_BGRA8, RL_USAGE_RENDER | RL_USAGE_SAMPLED, &scene);
    rl_image_create(sw, sh, RL_FORMAT_DEPTH, RL_USAGE_RENDER, &depth);
    scene_w = sw;
    scene_h = sh;
}

typedef struct { float spec, shininess, rim, rim_power; } material;
static const material materials[5] = {
    { 0.70f, 36.0f, 0.50f, 2.8f },  /* crimson enamel, clear-coated */
    { 0.06f, 6.0f, 0.25f, 3.0f },   /* ivory paper */
    { 1.10f, 56.0f, 0.75f, 2.0f },  /* gilt */
    { 0.25f, 18.0f, 0.10f, 3.0f },  /* ink */
    { 0.40f, 24.0f, 0.50f, 2.4f },  /* rim */
};

static void push_mesh_constants(rl_commands *cb, mat4 view_proj, mat4 model, vec3 eye, const material *m, float light_scale) {
    mat4 mvp = m4_mul(view_proj, model);
    float vs[7 * 4];
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) vs[r * 4 + c] = mvp.m[r][c];
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 4; ++c) vs[16 + r * 4 + c] = model.m[r][c];
    rl_cmd_constants(cb, RL_STAGE_VERTEX, vs, 7);
    vec3 key = light_key;
    vec3 fill = light_fill;
    float fs[8 * 4] = {
        key.x, key.y, key.z, 0,
        1.05f * light_scale, 1.0f * light_scale, 0.95f * light_scale, 0,
        fill.x, fill.y, fill.z, 0,
        0.30f * light_scale, 0.36f * light_scale, 0.50f * light_scale, 0,
        eye.x, eye.y, eye.z, 0,
        0.24f * light_scale, 0.19f * light_scale, 0.20f * light_scale, 0,
        m->spec, m->shininess, m->rim, m->rim_power,
        1.0f * light_scale, 0.80f * light_scale, 0.62f * light_scale, 0,
    };
    rl_cmd_constants(cb, RL_STAGE_FRAGMENT, fs, 8);
}

static void draw_crest(rl_commands *cb, mat4 view_proj, mat4 model, vec3 eye, float light_scale) {
    rl_cmd_vertex_buffer(cb, crest.vertices, 0);
    for (unsigned g = 0; g < crest.group_count; ++g) {
        const mesh_group *group = &crest.groups[g];
        unsigned material_index = group->material < 5 ? group->material : 0;
        push_mesh_constants(cb, view_proj, model, eye, &materials[material_index], light_scale);
        for (unsigned pos = group->first, end = group->first + group->count; pos < end;) {
            unsigned chunk = pos / MESH_CHUNK, local = pos % MESH_CHUNK;
            unsigned n = MESH_CHUNK - local;
            if (n > end - pos) n = end - pos;
            rl_cmd_index_buffer(cb, crest.indices[chunk], 0, 4);
            rl_cmd_draw_indexed(cb, local, n, 0);
            pos += n;
        }
    }
}

static void render_scene(ui_app *app) {
    ensure_targets(app->width, app->height);
    rl_commands *cb = &app->gfx.commands;
    float w = (float)app->width, h = (float)(app->height ? app->height : 1);
    float aspect = w / h;
    /* Reserve the typography bands and fit the crest between them. */
    int compact = h < 560 || w < 640;
    float top_res = compact ? 44.0f : h * 0.045f + 110.0f;
    float bot_res = compact ? 34.0f : 48.0f;
    float band = h - top_res - bot_res;
    if (band < h * 0.5f) band = h * 0.5f;
    const float tan_half = 0.3203f; /* tan(0.62 / 2) */
    float frac = band / h;
    float fit_h = 4.6f / frac;         /* crest height + bob + perspective margin */
    float fit_w = 4.1f / aspect;         /* horizontal fit, incl. yaw sway */
    float fit = fit_h > fit_w ? fit_h : fit_w;
    float dist = fit * (distance / 6.2f);
    float band_center = top_res + band * 0.5f;
    float shift = (band_center - h * 0.5f) / h * 2.0f * dist * tan_half;
    vec3 target = v3(0, -0.05f + shift, 0);
    vec3 eye = v3(sinf(yaw) * cosf(view_pitch) * dist, sinf(view_pitch) * dist + 0.25f + shift,
                  cosf(yaw) * cosf(view_pitch) * dist);
    mat4 view = m4_look_at(eye, target, v3(0, 1, 0));
    float znear = dist - 3.2f;
    if (znear < 0.8f) znear = 0.8f;
    mat4 proj = m4_perspective(0.62f, aspect, znear, dist + 9.0f); /* tight range: depth precision keeps plate lettering clean */
    mat4 view_proj = m4_mul(proj, view);
    /* World lights, swung round with the view so the back plate is lit as
     * well as the front (z component follows cos(yaw)), plus a slow drift. */
    {
        float c = cosf(yaw);
        float drift = sinf(anim_s * 0.5f) * 0.25f;
        light_key = v3_norm(v3(-0.45f + drift, 0.75f, 0.85f * c));
        light_fill = v3_norm(v3(0.9f, 0.1f, 0.4f * c));
    }
    float bob = sinf(anim_s * 1.1f) * 0.045f;
    float sway = sinf(anim_s * 0.6f) * 0.05f;
    mat4 model = m4_mul(m4_translate(0, bob, 0), m4_mul(m4_rotate_y(sway), m4_rotate_z(sinf(anim_s * 0.8f) * 0.012f)));

    rl_cmd_begin_pass(cb, scene.handle, depth.handle, RL_CLEAR_COLOR | RL_CLEAR_DEPTH, 0, 0, 0, 0, 1.0f);
    rl_cmd_pipeline(cb, lit);
    /* Reflection: mirror about the floor plane, dimmed. */
    float floor_y = -1.42f;
    mat4 mirror = m4_mul(m4_translate(0, 2 * floor_y, 0), m4_scale(1, -1, 1));
    draw_crest(cb, view_proj, m4_mul(mirror, model), eye, 0.5f);
    /* Glossy floor over the reflection, then the soft contact shadow. */
    rl_cmd_pipeline(cb, lit_blend);
    static const material floor_material = { 0.9f, 60.0f, 0.0f, 1.0f };
    push_mesh_constants(cb, view_proj, m4_identity(), eye, &floor_material, 0.6f);
    rl_cmd_vertex_buffer(cb, floor_vertices, 0);
    rl_cmd_draw(cb, 0, 6);
    static const material shadow_material = { 0.0f, 1.0f, 0.0f, 1.0f };
    float shrink = 1.0f - bob * 1.5f;
    push_mesh_constants(cb, view_proj, m4_scale(shrink, 1.0f, shrink), eye, &shadow_material, 0.0f);
    rl_cmd_draw(cb, 6, SHADOW_RINGS * SHADOW_SEGS * 3);
    /* The crest itself. */
    rl_cmd_pipeline(cb, lit);
    draw_crest(cb, view_proj, model, eye, 1.0f);
    rl_cmd_end_pass(cb);
}

static void draw(ui_app *app, ui_gfx *g) {
    float w = (float)app->width, h = (float)app->height;
    /* Backdrop: deep crimson-black with a warm halo behind the crest. */
    ui_gradient(g, 0, 0, w, h, 0xff14080c, 0xff070508);
    ui_shadow(g, w * 0.5f - h * 0.36f, h * 0.10f, h * 0.72f, h * 0.70f, h * 0.36f, h * 0.30f, 0x50a51c30);
    ui_shadow(g, w * 0.5f - h * 0.20f, h * 0.22f, h * 0.40f, h * 0.40f, h * 0.20f, h * 0.18f, 0x30ffcf8a);
    /* Drifting gold motes. */
    for (int i = 0; i < 48; ++i) {
        mote *m = &motes[i];
        float y = fmodf(m->y - time_s * m->speed, 1.2f);
        if (y < -0.1f) y += 1.2f;
        float x = m->x + sinf(time_s * 0.5f + m->phase) * 0.01f;
        float twinkle = 0.5f + 0.5f * sinf(time_s * 2.0f + m->phase * 3.0f);
        uint32_t alpha = (uint32_t)(40 + 120 * twinkle);
        ui_circle(g, x * w, y * h, m->size, UI_ALPHA(0xffd27f, alpha));
    }
    if (!gpu_ok) {
        ui_text_box(g, f_sub, (ui_rect){ 0, 0, w, h }, 1, 0xffffffff, status);
        return;
    }
    /* The 3D crest: render, then resolve 2x2 -> 1 with linear filtering. */
    ui_gfx_flush(g);
    rl_cmd_end_pass(&g->commands);
    render_scene(app);
    rl_cmd_begin_pass(&g->commands, g->target, 0, 0, 0, 0, 0, 0, 1);
    rl_cmd_scissor(&g->commands, 0, 0, app->width, app->height);
    float verts[6 * 9];
    float u1 = (float)(app->width * ssaa) / scene_w, v1 = (float)(app->height * ssaa) / scene_h;
    float quad[6][4] = { { 0, 0, 0, 0 }, { w, 0, u1, 0 }, { w, h, u1, v1 }, { 0, 0, 0, 0 }, { w, h, u1, v1 }, { 0, h, 0, v1 } };
    for (int i = 0; i < 6; ++i) {
        float *v = verts + i * 9;
        union { uint32_t u; float f; } white = { 0xffffffffu };
        v[0] = quad[i][0]; v[1] = quad[i][1]; v[2] = quad[i][2]; v[3] = quad[i][3]; v[4] = white.f;
        v[5] = v[6] = v[7] = v[8] = 0;
    }
    rl_cmd_pipeline(&g->commands, composite);
    rl_cmd_texture(&g->commands, 0, scene.handle, RL_SAMPLER_LINEAR);
    rl_cmd_draw_inline(&g->commands, verts, 6, 36);
    g->batch_kind = 0;
    /* Typography. Compact windows (tiles) drop the secondary lines so the
     * crest is never overlapped. */
    int compact = h < 560 || w < 640;
    const char *title = "V E R I T A S";
    ui_font *tf = compact ? f_sub : f_title;
    float tw = ui_text_width(tf, title);
    float top = compact ? 12.0f : h * 0.045f;
    ui_text(g, tf, (w - tw) * 0.5f, top, 0xfff3e7d3, title);
    if (!compact) {
        const char *sub = "HARVARD UNIVERSITY  \xc2\xb7  CAMBRIDGE, MASSACHUSETTS  \xc2\xb7  1636";
        float sw = ui_text_width(f_sub, sub);
        ui_text(g, f_sub, (w - sw) * 0.5f, top + 64, 0xffc9a64b, sub);
        ui_fill(g, w * 0.5f - 60, top + 96, 120, 1, 0x80c9a64b);
    }
    const char *hints[3] = {
        paused ? "Paused  \xc2\xb7  Space to resume"
               : "Drag to orbit  \xc2\xb7  Scroll to zoom  \xc2\xb7  Space to pause  \xc2\xb7  R to reset",
        paused ? "Paused  \xc2\xb7  Space" : "Drag  \xc2\xb7  Scroll  \xc2\xb7  Space  \xc2\xb7  R",
        "Drag to orbit",
    };
    const char *hint = hints[2];
    float hw = 0;
    for (int i = 0; i < 3; ++i) {
        hw = ui_text_width(f_hint, hints[i]);
        hint = hints[i];
        if (hw + 32 < w) break;
    }
    float stw = ui_text_width(f_small, status);
    if (!compact) {
        if (hw + 32 < w) ui_text(g, f_hint, (w - hw) * 0.5f, h - 34, 0x99ffffff, hint);
        /* Status only when it clears the centred hint with room to spare. */
        if (16 + stw + 24 < (w - hw) * 0.5f) ui_text(g, f_small, 16, h - 33, 0x66ffffff, status);
    } else {
        /* Tiles: the hint alone if it fits, otherwise the status. */
        if (hw + 24 < w) ui_text(g, f_hint, (w - hw) * 0.5f, h - 24, 0x80ffffff, hint);
        else if (stw + 24 < w) ui_text(g, f_small, 12, h - 24, 0x66ffffff, status);
    }
}

static void event(ui_app *app, const emuru_event *e) {
    if (e->kind == EMURU_EVENT_BUTTON && e->code == EMURU_BUTTON_LEFT) {
        dragging = e->value;
        drag_x = e->x;
        drag_y = e->y;
    } else if (e->kind == EMURU_EVENT_MOTION && dragging) {
        float dx = (float)(e->x - drag_x), dy = (float)(e->y - drag_y);
        user_yaw -= dx * 0.008f;
        yaw -= dx * 0.008f;
        pitch += dy * 0.006f;
        if (pitch > 0.9f) pitch = 0.9f;
        if (pitch < -0.35f) pitch = -0.35f;
        spin_velocity = -dx * 0.008f * 60.0f;
        drag_x = e->x;
        drag_y = e->y;
    } else if (e->kind == EMURU_EVENT_WHEEL) {
        distance -= e->value * 0.35f;
        if (distance < 3.6f) distance = 3.6f;
        if (distance > 11.0f) distance = 11.0f;
    } else if (e->kind == EMURU_EVENT_KEY && e->value == 1) {
        if (e->code == EMURU_KEY_SPACE) paused = !paused;
        if (e->code == 19 /* R */) { user_yaw = 0; pitch = 0.10f; distance = 6.2f; spin_velocity = 0; paused = 0; }
        if (e->code == EMURU_KEY_LEFT) user_yaw += 0.25f;
        if (e->code == EMURU_KEY_RIGHT) user_yaw -= 0.25f;
    }
    (void)app;
}

static void tick(ui_app *app, ui_gfx *g) {
    float raw = app->frame_us ? app->frame_us / 1000000.0f : 1.0f / 60.0f;
    if (raw > 0.1f) raw = 0.1f;
    /* Low-pass the frame time so pacing jitter never shows as stutter. */
    static float dt_smooth = 1.0f / 60.0f;
    dt_smooth += (raw - dt_smooth) * 0.2f;
    float dt = dt_smooth;
    time_s += dt;
    if (!paused) anim_s += dt;
    static float sway_time, target_yaw;
    if (!paused && !dragging) {
        /* A slow, graceful sway around the front-facing pose; a flick adds
         * momentum that decays back into the sway. */
        sway_time += dt;
        spin_velocity *= expf(-dt * 1.8f);
        user_yaw += spin_velocity * dt;
        user_yaw *= expf(-dt * 0.35f);
        target_yaw = user_yaw + sinf(sway_time * 0.45f) * 0.55f;
        /* Critically damped follow: R, pause and drag release never jump. */
        yaw += (target_yaw - yaw) * (1.0f - expf(-dt * 9.0f));
    }
    view_pitch = pitch + sinf(anim_s * 0.37f) * 0.02f;
    static uint64_t window_start;
    static int frames;
    uint64_t now = emuru_time_us();
    if (!window_start) window_start = now;
    frames++;
    if (now - window_start > 1000000) {
        rl_device_info info;
        rl_query(&info);
        snprintf(status, sizeof(status), "%d fps  \xc2\xb7  %u triangles  \xc2\xb7  %s  \xc2\xb7  %s",
                 frames, crest.index_count / 3 * 2 + 2,
                 info.backend == RL_BACKEND_GPU ? "Rayleigh on host GPU" : "Rayleigh software",
                 ssaa == 2 ? "4x SSAA" : "1x");
        emuru_log("harvard: %s", status);
        /* Adapt supersampling to what the GPU can sustain (only while
         * focused: unfocused windows are paced down on purpose). */
        static int good_seconds, upgrades_failed;
        if (!app->focused) { good_seconds = 0; }
        else if (frames < 30 && ssaa > 1) { ssaa = 1; if (good_seconds == 0) upgrades_failed++; good_seconds = 0; }
        else if (ssaa == 1 && frames >= 56) {
            /* Try supersampling again after a few steady seconds, unless it
             * has already failed twice. */
            if (++good_seconds >= 4 && upgrades_failed < 2) { ssaa = 2; good_seconds = 0; }
        } else if (ssaa == 2 && frames >= 50) good_seconds = 1;
        else good_seconds = 0;
        frames = 0;
        window_start = now;
    }
    draw(app, g);
}

int main(void) {
    ui_theme_remap(2);
    ui_app app;
    if (ui_app_init(&app, "Harvard", 1120, 780, 560, 420, EMURU_WINDOW_RESIZABLE)) return 1;
    f_title = ui_font_get("ui-light", 42);
    f_sub = ui_font_get("ui-semibold", 14);
    f_small = ui_font_get("ui-regular", 12);
    f_hint = ui_font_get("ui-regular", 13);
    srand(1636);
    for (int i = 0; i < 48; ++i) {
        motes[i].x = (rand() % 1000) / 1000.0f;
        motes[i].y = (rand() % 1200) / 1000.0f;
        motes[i].speed = 0.015f + (rand() % 100) / 4000.0f;
        motes[i].size = 0.8f + (rand() % 100) / 55.0f;
        motes[i].phase = (rand() % 628) / 100.0f;
    }
    snprintf(status, sizeof(status), "loading crest\xe2\x80\xa6");
    emuru_log("harvard: window %u content image %u (%ux%u)", app.window, app.content.handle, app.width, app.height);
    if (load_mesh("/system/models/harvard.mesh", &crest) || create_pipelines()) {
        gpu_ok = 0;
        snprintf(status, sizeof(status), "The Harvard crest needs Rayleigh 3D (mesh or pipeline unavailable).");
        emuru_log("harvard: %s", status);
    }
    create_floor();
    app.draw = tick;
    app.event = event;
    app.animating = 1;
    ui_app_run(&app);
    return 0;
}

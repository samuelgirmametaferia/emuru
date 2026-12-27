/* 3D Studio — procedural and baked meshes lit on the GPU with Rayleigh.
 * Shapes are generated at start-up into GPU vertex/index buffers; the viewport
 * is an off-screen render target composed under the UI. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <emuru/object.h>
#include "kit.h"
#include "../ui/math3d.h"

#define BUILTIN 5
#define SHAPES 6                 /* five procedural shapes + an optional .mesh model */
#define SIDE_W 224
#define STRIP_H 40
typedef struct { const char *name; unsigned vertex_count, index_count; rl_buffer vb, ib; float scale; } shape;
static shape shapes[SHAPES];
static int current, wire_spin = 1, shape_count = BUILTIN;
static char model_name[64];
static ui_app app;
static rl_pipeline lit, composite;
static rl_image_info scene, depth;
static uint32_t scene_w, scene_h;
static float yaw = 0.6f, pitch = 0.35f, distance = 5.5f, auto_yaw;
static int dragging;
static const uint8_t shape_colors[SHAPES][3] = {
    { 40, 140, 235 }, { 235, 70, 80 }, { 60, 190, 110 }, { 245, 180, 40 }, { 160, 100, 220 },
};
static float shininess = 48, specular = 0.9f;

typedef struct { mesh_vertex *v; uint32_t *idx; unsigned nv, ni; } builder;

static void emit(builder *b, vec3 p, vec3 n) {
    mesh_vertex *m = &b->v[b->nv++];
    m->px = p.x; m->py = p.y; m->pz = p.z; m->nx = n.x; m->ny = n.y; m->nz = n.z;
    m->r = m->g = m->b = 255; m->a = 255;
}
static void quad_idx(builder *b, unsigned a, unsigned bb, unsigned c, unsigned d) {
    b->idx[b->ni++] = a; b->idx[b->ni++] = bb; b->idx[b->ni++] = c;
    b->idx[b->ni++] = a; b->idx[b->ni++] = c; b->idx[b->ni++] = d;
}

static void build_grid(builder *b, int nu, int nv, vec3 (*pos)(float, float), int wrap_u, int wrap_v) {
    unsigned base = b->nv;
    for (int j = 0; j <= nv; ++j)
        for (int i = 0; i <= nu; ++i) {
            float u = (float)i / nu, v = (float)j / nv;
            vec3 p = pos(u, v);
            float e = 0.001f;
            vec3 pu = v3_sub(pos(u + e, v), pos(u - e, v)), pv = v3_sub(pos(u, v + e), pos(u, v - e));
            /* dv x du faces outward (up for the saddle) for every surface here. */
            vec3 n = v3_norm(v3_cross(pv, pu));
            emit(b, p, n);
        }
    (void)wrap_u; (void)wrap_v;
    for (int j = 0; j < nv; ++j)
        for (int i = 0; i < nu; ++i) {
            unsigned a = base + j * (nu + 1) + i;
            quad_idx(b, a, a + 1, a + 1 + (nu + 1), a + (nu + 1));
        }
}

static vec3 sphere_pos(float u, float v) {
    float th = u * 6.2831853f, ph = (v - 0.5f) * 3.14159265f;
    return v3(cosf(ph) * cosf(th) * 1.5f, sinf(ph) * 1.5f, cosf(ph) * sinf(th) * 1.5f);
}
static vec3 torus_pos(float u, float v) {
    float th = u * 6.2831853f, ph = v * 6.2831853f;
    float R = 1.25f, r = 0.55f;
    return v3((R + r * cosf(ph)) * cosf(th), r * sinf(ph), (R + r * cosf(ph)) * sinf(th));
}
static vec3 knot_center(float t) {
    float p = 2, q = 3;
    float r = 0.9f + 0.45f * cosf(q * t);
    (void)p;
    return v3(r * cosf(p * t) * 1.15f, 0.55f * sinf(q * t) * 1.3f, r * sinf(p * t) * 1.15f);
}
static vec3 knot_pos(float u, float v) {
    float t = u * 6.2831853f, ph = v * 6.2831853f;
    vec3 c = knot_center(t);
    vec3 tan_ = v3_norm(v3_sub(knot_center(t + 0.01f), knot_center(t - 0.01f)));
    vec3 up = fabsf(tan_.y) > 0.9f ? v3(1, 0, 0) : v3(0, 1, 0);
    vec3 side = v3_norm(v3_cross(tan_, up));
    vec3 other = v3_cross(tan_, side);
    float r = 0.26f;
    return v3_add(c, v3_add(v3_scale(side, r * cosf(ph)), v3_scale(other, r * sinf(ph))));
}
static vec3 cube_face(float u, float v, int face) {
    float a = (u - 0.5f) * 2, b = (v - 0.5f) * 2, s = 1.1f;
    switch (face) {
    case 0: return v3(s, -a * s, b * s);
    case 1: return v3(-s, -a * s, -b * s);
    case 2: return v3(a * s, s, b * s);
    case 3: return v3(a * s, -s, -b * s);
    case 4: return v3(-a * s, b * s, s);
    default: return v3(a * s, b * s, -s);
    }
}
static vec3 cube0(float u, float v) { return cube_face(u, v, 0); }
static vec3 cube1(float u, float v) { return cube_face(u, v, 1); }
static vec3 cube2(float u, float v) { return cube_face(u, v, 2); }
static vec3 cube3(float u, float v) { return cube_face(u, v, 3); }
static vec3 cube4(float u, float v) { return cube_face(u, v, 4); }
static vec3 cube5(float u, float v) { return cube_face(u, v, 5); }
static vec3 saddle(float u, float v) {
    float x = (u - 0.5f) * 3.2f, z = (v - 0.5f) * 3.2f;
    return v3(x, 0.45f * (x * x - z * z) * 0.5f, z);
}

static int upload_shape(shape *s, mesh_vertex *v, unsigned nv, uint32_t *idx, unsigned ni) {
    void *vm, *im;
    if (rl_buffer_create(nv * sizeof(mesh_vertex), RL_BUFFER_VERTEX, &s->vb, &vm)) return -1;
    if (rl_buffer_create(ni * 4, RL_BUFFER_INDEX, &s->ib, &im)) return -1;
    memcpy(vm, v, nv * sizeof(mesh_vertex));
    memcpy(im, idx, ni * 4);
    rl_upload(s->vb, 0, 0, nv * sizeof(mesh_vertex), 0);
    rl_upload(s->ib, 0, 0, ni * 4, 0);
    s->vertex_count = nv; s->index_count = ni;
    return 0;
}

static void make_shapes(void) {
    static mesh_vertex v[40000];
    static uint32_t idx[240000];
    struct { const char *name; } names[SHAPES] = { { "Torus knot" }, { "Sphere" }, { "Torus" }, { "Cube" }, { "Saddle" } };
    for (int k = 0; k < SHAPES; ++k) {
        builder b = { v, idx, 0, 0 };
        switch (k) {
        case 0: build_grid(&b, 220, 18, knot_pos, 1, 1); break;
        case 1: build_grid(&b, 64, 40, sphere_pos, 1, 0); break;
        case 2: build_grid(&b, 72, 36, torus_pos, 1, 1); break;
        case 3: {
            vec3 (*faces[6])(float, float) = { cube0, cube1, cube2, cube3, cube4, cube5 };
            for (int f = 0; f < 6; ++f) build_grid(&b, 8, 8, faces[f], 0, 0);
            break;
        }
        default: build_grid(&b, 60, 60, saddle, 0, 0); break;
        }
        for (unsigned i = 0; i < b.nv; ++i) {
            v[i].r = shape_colors[k][0]; v[i].g = shape_colors[k][1]; v[i].b = shape_colors[k][2];
        }
        shapes[k].name = names[k].name;
        upload_shape(&shapes[k], v, b.nv, idx, b.ni);
    }
}

static int pipelines(void) {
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

static void render_scene(uint32_t vw, uint32_t vh, rl_commands *cb) {
    if (!scene.handle || scene_w != vw || scene_h != vh) {
        if (scene.handle) { rl_destroy(scene.handle); rl_destroy(depth.handle); }
        rl_image_create(vw, vh, RL_FORMAT_BGRA8, RL_USAGE_RENDER | RL_USAGE_SAMPLED, &scene);
        rl_image_create(vw, vh, RL_FORMAT_DEPTH, RL_USAGE_RENDER, &depth);
        scene_w = vw; scene_h = vh;
    }
    vec3 eye = v3(sinf(yaw) * cosf(pitch) * distance, sinf(pitch) * distance, cosf(yaw) * cosf(pitch) * distance);
    mat4 view = m4_look_at(eye, v3(0, 0, 0), v3(0, 1, 0));
    mat4 proj = m4_perspective(0.7f, (float)vw / (float)vh, 0.1f, 50.0f);
    mat4 model = m4_rotate_y(auto_yaw);
    mat4 mvp = m4_mul(m4_mul(proj, view), model);
    float vs[28];
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) vs[r * 4 + c] = mvp.m[r][c];
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 4; ++c) vs[16 + r * 4 + c] = model.m[r][c];
    vec3 key = v3_norm(v3(-0.4f, 0.8f, 0.7f)), fill = v3_norm(v3(0.9f, 0.1f, 0.3f));
    float fs[32] = {
        key.x, key.y, key.z, 0, 1.0f, 0.97f, 0.92f, 0,
        fill.x, fill.y, fill.z, 0, 0.30f, 0.38f, 0.55f, 0,
        eye.x, eye.y, eye.z, 0, 0.18f, 0.18f, 0.2f, 0,
        specular, shininess, 0.5f, 2.5f, 0.6f, 0.75f, 1.0f, 0,
    };
    rl_cmd_begin_pass(cb, scene.handle, depth.handle, RL_CLEAR_COLOR | RL_CLEAR_DEPTH, 0.09f, 0.10f, 0.13f, 1, 1.0f);
    rl_cmd_pipeline(cb, lit);
    rl_cmd_constants(cb, RL_STAGE_VERTEX, vs, 7);
    rl_cmd_constants(cb, RL_STAGE_FRAGMENT, fs, 8);
    rl_cmd_vertex_buffer(cb, shapes[current].vb, 0);
    rl_cmd_index_buffer(cb, shapes[current].ib, 0, 4);
    rl_cmd_draw_indexed(cb, 0, shapes[current].index_count, 0);
    rl_cmd_end_pass(cb);
}

/* Loads an EMSH mesh (as baked by tools/bake_models.py) as the sixth shape,
 * centred and scaled to fit the same orbit distance as the built-ins. */
static int load_model(const char *path) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &f) < 0) return -1;
    uint32_t head[4];
    if (emuru_file_read(f, 0, head, 16) != 16 || memcmp(head, "EMSH", 4)) { emuru_object_close(f.token); return -1; }
    unsigned nv = head[1], ni = head[2], ng = head[3];
    if (!nv || !ni || nv > 400000 || ni > 1600000) { emuru_object_close(f.token); return -1; }
    mesh_vertex *v = malloc((size_t)nv * sizeof(mesh_vertex));
    uint32_t *idx = malloc((size_t)ni * 4);
    uint64_t off = 16 + (uint64_t)ng * 12;
    int ok = v && idx &&
             emuru_file_read(f, off, v, (size_t)nv * sizeof(mesh_vertex)) == (long)((size_t)nv * sizeof(mesh_vertex)) &&
             emuru_file_read(f, off + (uint64_t)nv * sizeof(mesh_vertex), idx, (size_t)ni * 4) == (long)((size_t)ni * 4);
    emuru_object_close(f.token);
    if (ok) {
        float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
        for (unsigned i = 0; i < nv; ++i) {
            float *p = &v[i].px;
            for (int k = 0; k < 3; ++k) { if (p[k] < lo[k]) lo[k] = p[k]; if (p[k] > hi[k]) hi[k] = p[k]; }
        }
        float ext = fmaxf(hi[0] - lo[0], fmaxf(hi[1] - lo[1], hi[2] - lo[2]));
        float k = ext > 0 ? 3.0f / ext : 1.0f;
        for (unsigned i = 0; i < nv; ++i) {
            v[i].px = (v[i].px - (lo[0] + hi[0]) * 0.5f) * k;
            v[i].py = (v[i].py - (lo[1] + hi[1]) * 0.5f) * k;
            v[i].pz = (v[i].pz - (lo[2] + hi[2]) * 0.5f) * k;
        }
        ok = upload_shape(&shapes[BUILTIN], v, nv, idx, ni) == 0;
    }
    free(v);
    free(idx);
    if (!ok) return -1;
    const char *slash = strrchr(path, '/');
    snprintf(model_name, sizeof(model_name), "%s", slash ? slash + 1 : path);
    shapes[BUILTIN].name = model_name;
    shape_count = SHAPES;
    current = BUILTIN;
    return 0;
}

static void reset_view(void) { yaw = 0.6f; pitch = 0.35f; distance = 5.5f; auto_yaw = 0; }

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || !e->value) return;
    switch (e->code) {
    case EMURU_KEY_LEFT: yaw += 0.1f; break;
    case EMURU_KEY_RIGHT: yaw -= 0.1f; break;
    case EMURU_KEY_UP: pitch = fminf(1.4f, pitch + 0.08f); break;
    case EMURU_KEY_DOWN: pitch = fmaxf(-1.4f, pitch - 0.08f); break;
    case EMURU_KEY_SPACE: wire_spin = !wire_spin; break;
    default:
        if (e->text == '+' || e->text == '=') distance = fmaxf(2.5f, distance - 0.5f);
        else if (e->text == '-') distance = fminf(12, distance + 0.5f);
        else if (e->text == 'r' || e->text == 'R') reset_view();
        else if (e->text >= '1' && e->text < (uint32_t)('1' + shape_count)) current = (int)(e->text - '1');
    }
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    int narrow = w < 560;
    float vx = narrow ? 0 : SIDE_W, vy = narrow ? STRIP_H : 0;
    float vwf = w - vx, vhf = h - vy;
    if (vwf < 32) vwf = 32;
    if (vhf < 32) vhf = 32;
    uint32_t vw = (uint32_t)vwf, vh = (uint32_t)vhf;
    float dt = a->frame_us ? a->frame_us / 1e6f : 1.0f / 60;
    if (dt > 0.1f) dt = 0.1f;
    int spinning = wire_spin && !dragging && a->focused && !a->hidden;
    if (spinning) auto_yaw += dt * 0.6f;

    /* Orbit / zoom straight from the pointer state. */
    ui_rect overlay = { vx + vwf - 8 - 72, vy + 8, 72, 32 };
    ui_rect viewport = { vx, vy, vwf, vhf };
    static int last_x, last_y;
    if (a->mouse_pressed && ui_inside(a, viewport) && !ui_inside(a, overlay)) {
        dragging = 1;
        if (a->double_click) reset_view();
    }
    if (!a->mouse_down) dragging = 0;
    if (dragging) {
        yaw -= (a->mouse_x - last_x) * 0.008f;
        pitch += (a->mouse_y - last_y) * 0.008f;
        pitch = kit_clampf(pitch, -1.4f, 1.4f);
    }
    last_x = a->mouse_x; last_y = a->mouse_y;
    if (a->wheel && ui_inside(a, viewport)) distance = kit_clampf(distance - a->wheel * 0.4f, 2.5f, 12);

    ui_fill(g, 0, 0, w, h, 0xff14161a);
    ui_gfx_flush(g);
    rl_cmd_end_pass(&g->commands);
    render_scene(vw, vh, &g->commands);
    rl_cmd_begin_pass(&g->commands, g->target, 0, 0, 0, 0, 0, 0, 1);
    float verts[6 * 9];
    float u1 = (float)vw / scene_w, v1 = (float)vh / scene_h;
    float x0 = vx, y0 = vy, x1 = vx + vw, y1 = vy + vh;
    float q[6][4] = { { x0, y0, 0, 0 }, { x1, y0, u1, 0 }, { x1, y1, u1, v1 }, { x0, y0, 0, 0 }, { x1, y1, u1, v1 }, { x0, y1, 0, v1 } };
    for (int i = 0; i < 6; ++i) {
        float *v = verts + i * 9;
        union { uint32_t u; float f; } white = { 0xffffffffu };
        v[0] = q[i][0]; v[1] = q[i][1]; v[2] = q[i][2]; v[3] = q[i][3]; v[4] = white.f; v[5] = v[6] = v[7] = v[8] = 0;
    }
    rl_cmd_pipeline(&g->commands, composite);
    rl_cmd_texture(&g->commands, 0, scene.handle, RL_SAMPLER_LINEAR);
    rl_cmd_draw_inline(&g->commands, verts, 6, 36);
    g->batch_kind = 0;

    /* ---- chrome (the viewport stays dark in every rice) ---- */
    const uint32_t panel = 0xff1b1e24, line = 0xff2c313a, ink = 0xffeeeeee, dim = 0xff9aa0aa;
    static char info[96];
    if (!narrow) {
        ui_fill(g, 0, 0, SIDE_W, h, panel);
        ui_fill(g, SIDE_W - 1, 0, 1, h, line);
        ui_text(g, K.bold, KIT_PAD, 16, ink, "Shapes");
        float y = 48;
        for (int i = 0; i < shape_count; ++i) {
            ui_rect r = { 0, y + i * 32.0f, SIDE_W - 1, 32 };
            int over = ui_inside(a, r);
            if (current == i) { ui_fill(g, r.x, r.y, r.w, r.h, 0xff2a3442); ui_fill(g, 0, r.y, 2, r.h, K.accent); }
            else if (over) ui_fill(g, r.x, r.y, r.w, r.h, 0xff242830);
            ui_circle(g, 22, r.y + 16, 5, i < BUILTIN ? UI_RGB(shape_colors[i][0], shape_colors[i][1], shape_colors[i][2]) : K.accent);
            kit_label(g, K.body, (ui_rect){ 40, r.y, SIDE_W - 52, 32 }, 0, ink, shapes[i].name);
            if (over && a->mouse_pressed) current = i;
        }
        y += shape_count * 32.0f + 24;
        ui_text(g, K.bold, KIT_PAD, y, ink, "Light");
        y += 32;
        char t[32];
        float frac = (shininess - 4) / 124.0f;
        ui_text_box(g, K.small, (ui_rect){ KIT_PAD, y, 100, 20 }, 0, dim, "Shininess");
        snprintf(t, sizeof(t), "%.0f", shininess);
        ui_text_box(g, K.small, (ui_rect){ SIDE_W - KIT_PAD - 56, y, 56, 20 }, 2, ink, t);
        if (kit_slider(a, g, 55, (ui_rect){ KIT_PAD, y + 24, SIDE_W - 2 * KIT_PAD, 24 }, &frac)) shininess = 4 + 124 * frac;
        y += 56;
        ui_text_box(g, K.small, (ui_rect){ KIT_PAD, y, 100, 20 }, 0, dim, "Specular");
        snprintf(t, sizeof(t), "%.0f%%", specular * 100);
        ui_text_box(g, K.small, (ui_rect){ SIDE_W - KIT_PAD - 56, y, 56, 20 }, 2, ink, t);
        kit_slider(a, g, 56, (ui_rect){ KIT_PAD, y + 24, SIDE_W - 2 * KIT_PAD, 24 }, &specular);
        y += 64;
        ui_text_box(g, K.body, (ui_rect){ KIT_PAD, y, 120, 24 }, 0, ink, "Auto-rotate");
        kit_toggle(a, g, 57, SIDE_W - KIT_PAD - 40, y + 2, &wire_spin);
        y += 40;
        if (kit_button(a, g, 58, (ui_rect){ KIT_PAD, y, SIDE_W - 2 * KIT_PAD, KIT_ROW }, "Reset view", KIT_BUTTON)) reset_view();
        if (h > y + 140) {
            snprintf(info, sizeof(info), "%u vertices", shapes[current].vertex_count);
            ui_text(g, K.small, KIT_PAD, h - 56, dim, info);
            snprintf(info, sizeof(info), "%u triangles", shapes[current].index_count / 3);
            ui_text(g, K.small, KIT_PAD, h - 36, dim, info);
        }
    } else {
        ui_fill(g, 0, 0, w, STRIP_H, panel);
        ui_fill(g, 0, STRIP_H - 1, w, 1, line);
        float cw_ = w / shape_count;
        for (int i = 0; i < shape_count; ++i) {
            ui_rect r = { i * cw_, 0, cw_, STRIP_H - 1 };
            int over = ui_inside(a, r);
            if (current == i) { ui_fill(g, r.x, r.y, r.w, r.h, 0xff2a3442); ui_fill(g, r.x, r.y + r.h - 2, r.w, 2, K.accent); }
            else if (over) ui_fill(g, r.x, r.y, r.w, r.h, 0xff242830);
            kit_label(g, K.small, (ui_rect){ r.x + 4, r.y, r.w - 8, r.h }, 1, ink, shapes[i].name);
            if (over && a->mouse_pressed) current = i;
        }
    }
    /* Overlay: pause/resume rotation and reset the camera. */
    ui_round(g, overlay.x, overlay.y, overlay.w, overlay.h, K.radius, 0x80000000);
    {
        ui_rect b0 = { overlay.x, overlay.y, 36, 32 }, b1 = { overlay.x + 36, overlay.y, 36, 32 };
        int o0 = ui_inside(a, b0), o1 = ui_inside(a, b1);
        if (o0) ui_round(g, b0.x, b0.y, b0.w, b0.h, K.radius, 0x30ffffff);
        if (o1) ui_round(g, b1.x, b1.y, b1.w, b1.h, K.radius, 0x30ffffff);
        ui_icon(g, K.icons, wire_spin ? ICON_PAUSE : ICON_PLAY, b0, ink);
        ui_icon(g, K.icons, ICON_REFRESH, b1, ink);
        if (a->mouse_pressed && o0) wire_spin = !wire_spin;
        if (a->mouse_pressed && o1) reset_view();
    }
    kit_label(g, K.small, (ui_rect){ vx + 12, h - 28, vwf - 24, 20 }, 0, 0x99ffffff, "Drag to orbit \xc2\xb7 scroll to zoom \xc2\xb7 double-click to reset");
    /* Animate only while something is actually moving. */
    a->animating = spinning || dragging;
    a->redraw_interval_us = 0;
}

int main(int argc, char **argv) {
    if (ui_app_init(&app, "3D Studio", 1040, 680, 320, 320, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    if (pipelines()) return 2;
    make_shapes();
    if (argc > 1 && argv[1][0] == '/') load_model(argv[1]);      /* opened from Files */
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}

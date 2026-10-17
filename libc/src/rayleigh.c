#include <rayleigh.h>
#include <emuru/syscall.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>

enum { OP_QUERY, OP_IMAGE, OP_BUFFER, OP_DESTROY, OP_UPLOAD, OP_SHADER, OP_PIPELINE,
       OP_SUBMIT, OP_DISPLAY_ACQUIRE, OP_DISPLAY_PRESENT, OP_STATS, OP_DOWNLOAD };
enum { CMD_BEGIN_PASS = 1, CMD_END_PASS, CMD_VIEWPORT, CMD_SCISSOR, CMD_PIPELINE, CMD_VERTEX_BUFFER,
       CMD_INDEX_BUFFER, CMD_TEXTURE, CMD_CONSTANTS, CMD_DRAW, CMD_DRAW_INDEXED, CMD_DRAW_INLINE, CMD_COPY };

static long call(uint64_t op, const void *request, uint64_t length) {
    return emuru_call(SYS_RAYLEIGH, op, 0, request, length);
}

int rl_query(rl_device_info *info) { return call(OP_QUERY, info, sizeof(*info)) < 0 ? -1 : 0; }
int rl_statistics(rl_stats *stats) { return call(OP_STATS, stats, sizeof(*stats)) < 0 ? -1 : 0; }

int rl_image_create(uint32_t width, uint32_t height, uint32_t format, uint32_t usage, rl_image_info *out) {
    struct { uint32_t width, height, format, usage, handle, stride; uint64_t address, bytes; } r =
        { width, height, format, usage, 0, 0, 0, 0 };
    if (call(OP_IMAGE, &r, sizeof(r)) < 0) return -1;
    out->handle = r.handle;
    out->width = width;
    out->height = height;
    out->stride = r.stride;
    out->pixels = (void *)r.address;
    return 0;
}

int rl_buffer_create(uint32_t size, uint32_t usage, rl_buffer *out, void **mapping) {
    struct { uint32_t size, usage, handle, reserved; uint64_t address; } r = { size, usage, 0, 0, 0 };
    if (call(OP_BUFFER, &r, sizeof(r)) < 0) return -1;
    *out = r.handle;
    if (mapping) *mapping = (void *)r.address;
    return 0;
}

int rl_shader_create(uint32_t stage, const char *text, rl_shader *out) {
    struct { uint32_t stage, length; uint64_t text; uint32_t handle, reserved; } r =
        { stage, (uint32_t)strlen(text), (uint64_t)text, 0, 0 };
    if (call(OP_SHADER, &r, sizeof(r)) < 0) return -1;
    *out = r.handle;
    return 0;
}

int rl_pipeline_create(const rl_pipeline_desc *desc, rl_pipeline *out) {
    struct {
        uint32_t vs, fs, stride, count;
        rl_vertex_attribute attributes[8];
        uint32_t topology, blend, depth, cull, handle, reserved;
    } r;
    memset(&r, 0, sizeof(r));
    r.vs = desc->vertex_shader; r.fs = desc->fragment_shader;
    r.stride = desc->stride; r.count = desc->attribute_count;
    memcpy(r.attributes, desc->attributes, sizeof(r.attributes));
    r.topology = desc->topology; r.blend = desc->blend; r.depth = desc->depth; r.cull = desc->cull;
    if (call(OP_PIPELINE, &r, sizeof(r)) < 0) return -1;
    *out = r.handle;
    return 0;
}

int rl_destroy(uint32_t handle) { return emuru_call(SYS_RAYLEIGH, OP_DESTROY, 0, (void *)(uint64_t)handle, 0) < 0 ? -1 : 0; }

int rl_upload(uint32_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    struct { uint32_t handle, x, y, width, height, reserved; } r = { handle, x, y, width, height, 0 };
    return call(OP_UPLOAD, &r, sizeof(r)) < 0 ? -1 : 0;
}

int rl_download(uint32_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    struct { uint32_t handle, x, y, width, height, reserved; } r = { handle, x, y, width, height, 0 };
    return call(OP_DOWNLOAD, &r, sizeof(r)) < 0 ? -1 : 0;
}

int rl_display_acquire(rl_image *image, uint32_t *width, uint32_t *height) {
    struct { uint32_t image, width, height, reserved; } r = { 0, 0, 0, 0 };
    if (call(OP_DISPLAY_ACQUIRE, &r, sizeof(r)) < 0) return -1;
    *image = r.image; *width = r.width; *height = r.height;
    return 0;
}

int rl_display_present(void) { return call(OP_DISPLAY_PRESENT, 0, 0) < 0 ? -1 : 0; }

/* ---- command buffers ---------------------------------------------------- */
void rl_commands_init(rl_commands *cb) { memset(cb, 0, sizeof(*cb)); }
void rl_commands_reset(rl_commands *cb) { cb->count = 0; cb->failed = 0; }
void rl_commands_free(rl_commands *cb) { free(cb->words); memset(cb, 0, sizeof(*cb)); }

static uint32_t *reserve(rl_commands *cb, size_t words) {
    if (cb->count + words > cb->capacity) {
        size_t capacity = cb->capacity ? cb->capacity : 4096;
        while (capacity < cb->count + words) capacity *= 2;
        uint32_t *grown = realloc(cb->words, capacity * sizeof(uint32_t));
        if (!grown) {
            if (!cb->failed) emuru_log("rayleigh: command buffer of %zu words could not grow", capacity);
            cb->failed = 1;
            return 0;
        }
        cb->words = grown;
        cb->capacity = capacity;
    }
    uint32_t *p = cb->words + cb->count;
    cb->count += words;
    return p;
}

static uint32_t *command(rl_commands *cb, uint32_t opcode, size_t words) {
    uint32_t *p = reserve(cb, words);
    if (p) p[0] = opcode | ((uint32_t)words << 16);
    return p;
}

static uint32_t f2u(float f) { union { float f; uint32_t u; } v = { f }; return v.u; }

int rl_submit(rl_commands *cb) {
    if (cb->failed) { cb->count = 0; return -1; }
    if (!cb->count) return 0;
    struct { uint64_t commands; uint32_t bytes, flags; } r = { (uint64_t)cb->words, (uint32_t)(cb->count * 4), 0 };
    long result = call(OP_SUBMIT, &r, sizeof(r));
    cb->count = 0;
    if (result < 0) {
        static int reported;
        if (reported++ < 5) emuru_log("rayleigh: submit rejected (%ld)", result);
        return -1;
    }
    return 0;
}

void rl_cmd_begin_pass(rl_commands *cb, rl_image color, rl_image depth, uint32_t flags,
                       float r, float g, float b, float a, float clear_depth) {
    uint32_t *p = command(cb, CMD_BEGIN_PASS, 9);
    if (!p) return;
    p[1] = color; p[2] = depth; p[3] = flags;
    p[4] = f2u(r); p[5] = f2u(g); p[6] = f2u(b); p[7] = f2u(a); p[8] = f2u(clear_depth);
}
void rl_cmd_end_pass(rl_commands *cb) { command(cb, CMD_END_PASS, 1); }
void rl_cmd_viewport(rl_commands *cb, float x, float y, float w, float h, float near, float far) {
    uint32_t *p = command(cb, CMD_VIEWPORT, 7);
    if (!p) return;
    p[1] = f2u(x); p[2] = f2u(y); p[3] = f2u(w); p[4] = f2u(h); p[5] = f2u(near); p[6] = f2u(far);
}
void rl_cmd_scissor(rl_commands *cb, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t *p = command(cb, CMD_SCISSOR, 5);
    if (p) { p[1] = x; p[2] = y; p[3] = w; p[4] = h; }
}
void rl_cmd_pipeline(rl_commands *cb, rl_pipeline pipeline) {
    uint32_t *p = command(cb, CMD_PIPELINE, 2);
    if (p) p[1] = pipeline;
}
void rl_cmd_vertex_buffer(rl_commands *cb, rl_buffer buffer, uint32_t offset) {
    uint32_t *p = command(cb, CMD_VERTEX_BUFFER, 3);
    if (p) { p[1] = buffer; p[2] = offset; }
}
void rl_cmd_index_buffer(rl_commands *cb, rl_buffer buffer, uint32_t offset, uint32_t index_size) {
    uint32_t *p = command(cb, CMD_INDEX_BUFFER, 4);
    if (p) { p[1] = buffer; p[2] = offset; p[3] = index_size; }
}
void rl_cmd_texture(rl_commands *cb, uint32_t slot, rl_image image, uint32_t sampler) {
    uint32_t *p = command(cb, CMD_TEXTURE, 4);
    if (p) { p[1] = slot; p[2] = image; p[3] = sampler; }
}
void rl_cmd_constants(rl_commands *cb, uint32_t stage, const float *vec4s, uint32_t count) {
    uint32_t *p = command(cb, CMD_CONSTANTS, 3 + count * 4);
    if (!p) return;
    p[1] = stage; p[2] = count;
    memcpy(p + 3, vec4s, count * 16);
}
void rl_cmd_draw(rl_commands *cb, uint32_t first, uint32_t count) {
    uint32_t *p = command(cb, CMD_DRAW, 3);
    if (p) { p[1] = first; p[2] = count; }
}
void rl_cmd_draw_indexed(rl_commands *cb, uint32_t first_index, uint32_t count, int32_t base_vertex) {
    uint32_t *p = command(cb, CMD_DRAW_INDEXED, 4);
    if (p) { p[1] = first_index; p[2] = count; p[3] = (uint32_t)base_vertex; }
}
void rl_cmd_draw_inline(rl_commands *cb, const void *vertices, uint32_t count, uint32_t stride) {
    /* The kernel caps one inline draw at (0xffff - 11) dwords, the most one
     * VirGL inline write can carry; split larger batches on whole-triangle
     * boundaries. */
    uint32_t per = ((0xffffu - 11u) * 4u) / stride;
    per -= per % 3;
    const unsigned char *bytes = vertices;
    while (count) {
        uint32_t n = count < per ? count : per;
        size_t data_words = ((size_t)n * stride + 3) / 4;
        uint32_t *p = command(cb, CMD_DRAW_INLINE, 2 + data_words);
        if (!p) return;
        p[1] = n;
        memcpy(p + 2, bytes, (size_t)n * stride);
        bytes += (size_t)n * stride;
        count -= n;
    }
}
void rl_cmd_copy(rl_commands *cb, rl_image source, rl_image destination,
                 uint32_t sx, uint32_t sy, uint32_t w, uint32_t h, uint32_t dx, uint32_t dy) {
    uint32_t *p = command(cb, CMD_COPY, 9);
    if (!p) return;
    p[1] = source; p[2] = destination; p[3] = sx; p[4] = sy; p[5] = w; p[6] = h; p[7] = dx; p[8] = dy;
}

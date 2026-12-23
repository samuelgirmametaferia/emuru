/* Rayleigh — Emuru's explicit GPU API.
 *
 * The model follows Vulkan/Direct3D 12: create objects up front (images,
 * buffers, shaders, immutable pipelines), record commands into a command
 * buffer you own, then submit. Nothing is implicit and nothing allocates in
 * the draw path. The kernel validates each command buffer and executes it on
 * the host GPU through VirGL, or on the CPU when no 3D device exists.
 */
#ifndef RAYLEIGH_H
#define RAYLEIGH_H
#include <stddef.h>
#include <stdint.h>

typedef uint32_t rl_image;
typedef uint32_t rl_buffer;
typedef uint32_t rl_shader;
typedef uint32_t rl_pipeline;

enum rl_backend { RL_BACKEND_NONE = 0, RL_BACKEND_GPU = 1, RL_BACKEND_SOFTWARE = 2 };
enum rl_format { RL_FORMAT_BGRA8 = 1, RL_FORMAT_R8 = 2, RL_FORMAT_DEPTH = 3, RL_FORMAT_RGBA8 = 4,
                 /* GPU only: no RL_USAGE_CPU, no software backend. */
                 RL_FORMAT_RGBA16F = 5, RL_FORMAT_RGBA32F = 6 };
enum rl_usage { RL_USAGE_SAMPLED = 1, RL_USAGE_RENDER = 2, RL_USAGE_CPU = 4 };
enum rl_buffer_usage { RL_BUFFER_VERTEX = 1, RL_BUFFER_INDEX = 2 };
enum rl_attribute { RL_FLOAT1 = 1, RL_FLOAT2 = 2, RL_FLOAT3 = 3, RL_FLOAT4 = 4, RL_UNORM8X4 = 5 };
enum rl_topology { RL_TRIANGLES = 0, RL_TRIANGLE_STRIP = 1, RL_LINES = 2 };
enum rl_blend { RL_BLEND_NONE = 0, RL_BLEND_ALPHA = 1, RL_BLEND_ADDITIVE = 2, RL_BLEND_PREMULTIPLIED = 3 };
enum rl_depth { RL_DEPTH_NONE = 0, RL_DEPTH_TEST_WRITE = 1, RL_DEPTH_TEST = 2 };
enum rl_cull { RL_CULL_NONE = 0, RL_CULL_BACK = 1, RL_CULL_FRONT = 2 };
enum rl_stage { RL_STAGE_VERTEX = 0, RL_STAGE_FRAGMENT = 1 };
enum rl_pass_flags { RL_CLEAR_COLOR = 1, RL_CLEAR_DEPTH = 2 };
enum rl_sampler { RL_SAMPLER_NEAREST = 0, RL_SAMPLER_LINEAR = 1, RL_SAMPLER_REPEAT = 2 };

/* Built-in shader programs, available on every backend. */
#define RL_SHADER_VS_2D      0xffff0001u /* pos.xy uv.xy color params.xyzw (pixels) */
#define RL_SHADER_FS_COLOR   0xffff0002u
#define RL_SHADER_FS_TEXTURE 0xffff0003u /* texture * color */
#define RL_SHADER_FS_MASK    0xffff0004u /* coverage mask (glyphs) */
#define RL_SHADER_FS_SDF     0xffff0005u /* rounded rect / soft shadow */
#define RL_SHADER_VS_MESH    0xffff0006u /* pos.xyz normal.xyz color; CONST[0..3] mvp, [4..6] model */
#define RL_SHADER_FS_LIT     0xffff0007u /* key + fill + rim lighting */
#define RL_SHADER_FS_SDF_TEXT 0xffff0008u /* SDF text: params.x sharpness, params.y bias */

typedef struct {
    uint32_t version, backend, display_width, display_height;
    uint32_t max_image_dimension, cpu_count;
    uint64_t frames;
} rl_device_info;

typedef struct {
    uint64_t submits, commands, draws, vertices, presents, bytes_streamed;
    uint32_t images, buffers, pipelines, reserved;
} rl_stats;

typedef struct {
    rl_image handle;
    uint32_t width, height, stride;
    void *pixels; /* CPU mapping when created with RL_USAGE_CPU */
} rl_image_info;

typedef struct { uint32_t format, offset; } rl_vertex_attribute;

typedef struct {
    rl_shader vertex_shader, fragment_shader;
    uint32_t stride, attribute_count;
    rl_vertex_attribute attributes[8];
    uint32_t topology, blend, depth, cull;
} rl_pipeline_desc;

/* ---- device ------------------------------------------------------------- */
int rl_query(rl_device_info *info);
int rl_statistics(rl_stats *stats);

/* ---- objects ------------------------------------------------------------ */
int rl_image_create(uint32_t width, uint32_t height, uint32_t format, uint32_t usage, rl_image_info *out);
int rl_buffer_create(uint32_t size, uint32_t usage, rl_buffer *out, void **mapping);
int rl_shader_create(uint32_t stage, const char *tgsi_text, rl_shader *out);
int rl_pipeline_create(const rl_pipeline_desc *desc, rl_pipeline *out);
int rl_destroy(uint32_t handle);
/* Makes CPU writes to an image region (or buffer range: x=offset, width=bytes) visible to the GPU. */
int rl_upload(uint32_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
/* The reverse of rl_upload for an image you own created with RL_USAGE_CPU:
 * its CPU mapping receives what the GPU holds (render offscreen, then read). */
int rl_download(uint32_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height);

/* ---- display (compositor only) ------------------------------------------ */
int rl_display_acquire(rl_image *image, uint32_t *width, uint32_t *height);
int rl_display_present(void);

/* ---- command buffers ---------------------------------------------------- */
typedef struct {
    uint32_t *words;
    size_t count, capacity;
    int failed;
} rl_commands;

void rl_commands_init(rl_commands *cb);
void rl_commands_reset(rl_commands *cb);
void rl_commands_free(rl_commands *cb);
int rl_submit(rl_commands *cb);

void rl_cmd_begin_pass(rl_commands *cb, rl_image color, rl_image depth, uint32_t flags,
                       float r, float g, float b, float a, float clear_depth);
void rl_cmd_end_pass(rl_commands *cb);
void rl_cmd_viewport(rl_commands *cb, float x, float y, float w, float h, float near, float far);
void rl_cmd_scissor(rl_commands *cb, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void rl_cmd_pipeline(rl_commands *cb, rl_pipeline pipeline);
void rl_cmd_vertex_buffer(rl_commands *cb, rl_buffer buffer, uint32_t offset);
void rl_cmd_index_buffer(rl_commands *cb, rl_buffer buffer, uint32_t offset, uint32_t index_size);
void rl_cmd_texture(rl_commands *cb, uint32_t slot, rl_image image, uint32_t sampler);
void rl_cmd_constants(rl_commands *cb, uint32_t stage, const float *vec4s, uint32_t count);
void rl_cmd_draw(rl_commands *cb, uint32_t first, uint32_t count);
void rl_cmd_draw_indexed(rl_commands *cb, uint32_t first_index, uint32_t count, int32_t base_vertex);
/* Streams `count` vertices of `stride` bytes inline (no buffer object needed). */
void rl_cmd_draw_inline(rl_commands *cb, const void *vertices, uint32_t count, uint32_t stride);
void rl_cmd_copy(rl_commands *cb, rl_image source, rl_image destination,
                 uint32_t sx, uint32_t sy, uint32_t w, uint32_t h, uint32_t dx, uint32_t dy);

#endif

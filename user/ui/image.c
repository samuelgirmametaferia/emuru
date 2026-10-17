/* ui_image_read — the one reader for system pictures (see ui.h).
 *
 * Two formats, told apart by their first four bytes:
 *   EIMG  "EIMG" u32 width, u32 height, BGRA8 rows, optional trailer
 *         (cursors keep their hotspots there)
 *   QOI   the Quite OK Image format (qoiformat.org): lossless, decodes in
 *         one pass, about 4-5x smaller on the baked wallpapers
 * Either becomes a sampled, CPU-visible BGRA8 image, uploaded once. */
#include "ui.h"
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>

static unsigned char *read_whole(emuru_file f, size_t *length) {
    size_t cap = 1 << 20, n = 0;
    unsigned char *buf = malloc(cap);
    while (buf) {
        long r = emuru_file_read(f, n, buf + n, cap - n > 65536 ? 65536 : cap - n);
        if (r <= 0) break;
        n += (size_t)r;
        if (n == cap) {
            unsigned char *grown = realloc(buf, cap * 2);
            if (!grown) { free(buf); return 0; }
            buf = grown;
            cap *= 2;
        }
    }
    *length = n;
    return buf;
}

static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int decode_qoi(const unsigned char *data, size_t length, rl_image_info *out, uint32_t max_side) {
    if (length < 22) return -1;
    uint32_t w = be32(data + 4), h = be32(data + 8);
    if (!w || !h || w > max_side || h > max_side) return -1;
    if (rl_image_create(w, h, RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, out)) return -1;
    unsigned char index[64][4];
    memset(index, 0, sizeof(index));
    unsigned char px[4] = { 0, 0, 0, 255 };
    size_t p = 14, end = length - 8;
    int run = 0;
    for (uint32_t y = 0; y < h; ++y) {
        unsigned char *row = (unsigned char *)out->pixels + (size_t)y * out->stride;
        for (uint32_t x = 0; x < w; ++x) {
            if (run) {
                run--;
            } else if (p < end) {
                unsigned char b = data[p++];
                if (b == 0xfe) { px[0] = data[p]; px[1] = data[p + 1]; px[2] = data[p + 2]; p += 3; }
                else if (b == 0xff) { memcpy(px, data + p, 4); p += 4; }
                else if ((b & 0xc0) == 0x00) memcpy(px, index[b], 4);
                else if ((b & 0xc0) == 0x40) {
                    px[0] += ((b >> 4) & 3) - 2; px[1] += ((b >> 2) & 3) - 2; px[2] += (b & 3) - 2;
                } else if ((b & 0xc0) == 0x80) {
                    unsigned char b2 = data[p++];
                    int dg = (b & 0x3f) - 32;
                    px[0] += dg - 8 + ((b2 >> 4) & 0x0f); px[1] += dg; px[2] += dg - 8 + (b2 & 0x0f);
                } else run = b & 0x3f;
                memcpy(index[(px[0] * 3 + px[1] * 5 + px[2] * 7 + px[3] * 11) % 64], px, 4);
            }
            row[x * 4 + 0] = px[2];
            row[x * 4 + 1] = px[1];
            row[x * 4 + 2] = px[0];
            row[x * 4 + 3] = px[3];
        }
    }
    return 0;
}

int ui_image_read(const char *path, rl_image_info *out, void *trailer, size_t trailer_len, uint32_t max_side) {
    emuru_file f;
    memset(out, 0, sizeof(*out));
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &f) < 0) return -1;
    unsigned char head[12];
    if (emuru_file_read(f, 0, head, 12) != 12) { emuru_object_close(f.token); return -1; }
    int ok = -1;
    if (!memcmp(head, "qoif", 4)) {
        size_t length = 0;
        unsigned char *data = read_whole(f, &length);
        if (data) ok = decode_qoi(data, length, out, max_side);
        free(data);
    } else if (!memcmp(head, "EIMG", 4)) {
        uint32_t w, h;
        memcpy(&w, head + 4, 4);
        memcpy(&h, head + 8, 4);
        if (w && h && w <= max_side && h <= max_side &&
            !rl_image_create(w, h, RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, out)) {
            ok = 0;
            for (uint32_t y = 0; y < h && !ok; y += 16) {
                uint32_t rows = h - y < 16 ? h - y : 16;
                for (uint32_t r = 0; r < rows; ++r)
                    if (emuru_file_read(f, 12 + (uint64_t)(y + r) * w * 4,
                                        (unsigned char *)out->pixels + (size_t)(y + r) * out->stride, (size_t)w * 4) !=
                        (long)w * 4) { ok = -1; break; }
            }
            if (!ok && trailer && trailer_len)
                emuru_file_read(f, 12 + (uint64_t)w * h * 4, trailer, trailer_len);
        }
    }
    emuru_object_close(f.token);
    if (ok) {
        if (out->handle) rl_destroy(out->handle);
        memset(out, 0, sizeof(*out));
        return -1;
    }
    rl_upload(out->handle, 0, 0, 0, 0);
    return 0;
}

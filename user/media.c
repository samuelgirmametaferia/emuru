#include <stdint.h>
#include <stddef.h>

#define SYSCALL_EXIT 0
#define SYSCALL_CONSOLE_WRITE 1
#define SYSCALL_INPUT_READ 3
#define SYSCALL_PIPE_IO 6
#define SYSCALL_FILE_IO 7
#define SYSCALL_CAPABILITY_CLOSE 8
#define SYSCALL_SURFACE_CONTROL 9
#define APP_BOOT_MAGIC 0x5041505052554d45ull

#define INPUT_READ_OP 1
#define INPUT_EVENT_OP 2
#define INPUT_READ_RIGHT 1
#define FS_OPEN_OP 1
#define FS_READ_OP 2
#define ROOT_OPEN_RIGHT 1
#define FILE_READ_RIGHT 1
#define OPEN_READ 1
#define SURFACE_CREATE_OP 1
#define SURFACE_ACQUIRE_OP 2
#define SURFACE_PRESENT_OP 3
#define SURFACE_RELEASE_OP 4
#define SURFACE_CREATE_RIGHTS ((1u << 1) | (1u << 2) | (1u << 3))
#define SURFACE_ACQUIRE_RIGHT 1
#define SURFACE_PRESENT_RIGHT 2
#define SURFACE_VISIBLE 1
#define SURFACE_OPAQUE 2

typedef struct __attribute__((packed)) {
    uint64_t magic, console_capability, stdin_capability, stdout_capability, principal;
    uint32_t argument_length, reserved;
    char argument[128];
    uint64_t gpu_capability, filesystem_capability, input_capability;
    uint64_t cycles_per_us;
    uint32_t display_width, display_height;
} AppBootstrap;

typedef struct __attribute__((packed)) {
    uint16_t version, flags, path_length, reserved;
    char path[128];
    uint64_t file_capability;
} FileOpenRequest;

typedef struct __attribute__((packed)) {
    uint16_t version, flags;
    uint32_t reserved;
    uint64_t offset, buffer, length;
} FileIoRequest;

typedef struct {
    uint16_t version, flags;
    uint32_t width, height;
    uint8_t image_count, format, reserved[6];
    uint64_t surface_capability, image_addresses[3];
    uint32_t stride, image_bytes;
    int32_t x, y, z;
    uint32_t reserved2;
} SurfaceCreateRequest;

typedef struct {
    uint16_t version;
    uint8_t image_index, reserved;
    uint32_t stride;
    uint64_t address, bytes, acquire_id, completed_sequence, focus_epoch;
    uint32_t visible_tiles, occluded_tiles, state_flags, reserved2;
} SurfaceAcquireResponse;

typedef struct {
    uint16_t version;
    uint8_t image_index, reserved;
    uint32_t x, y, width, height;
    uint64_t acquire_id, sequence;
} SurfacePresentRequest;

static const AppBootstrap *boot;
static uint64_t sequence;
static uint8_t row_buffer[8192];
/* The package builder emits at most 640x360 EMV compatibility streams. A
 * complete source frame removes 29 filesystem syscalls from every 320x180
 * frame and lets input be checked between frames instead of between reads. */
#define VIDEO_MAX_WIDTH 640
#define VIDEO_MAX_HEIGHT 360
static uint16_t video_frame[VIDEO_MAX_WIDTH * VIDEO_MAX_HEIGHT];
static int self_test;

static int64_t call(uint64_t number, uint64_t cap, uint64_t op, uint64_t rights,
                    void *buffer, uint64_t length) {
    register uint64_t r10 __asm__("r10") = (uint64_t)buffer;
    register uint64_t r8 __asm__("r8") = length;
    register uint64_t r9 __asm__("r9") = boot ? boot->principal : 0;
    register uint64_t rax __asm__("rax") = number;
    __asm__ volatile("syscall" : "+a"(rax) : "D"(cap), "S"(op), "d"(rights),
                     "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return (int64_t)rax;
}

static __attribute__((noreturn)) void finish(uint64_t code) {
    /* Exit has no authority principal; the generic capability-call helper
     * deliberately supplies one. Using it here made every media process fall
     * through into UD2 after the kernel rejected the malformed exit ABI. */
    register uint64_t r10 __asm__("r10") = 0;
    register uint64_t r8 __asm__("r8") = 0;
    register uint64_t r9 __asm__("r9") = 0;
    register uint64_t rax __asm__("rax") = SYSCALL_EXIT;
    __asm__ volatile("syscall" : "+a"(rax) : "D"(code), "S"(0), "d"(0),
                     "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    for (;;) __asm__ volatile("ud2");
}

static size_t length(const char *text) { size_t n = 0; while (text[n]) ++n; return n; }
static void copy(void *out, const void *in, size_t n) {
    uint8_t *d = out; const uint8_t *s = in; while (n--) *d++ = *s++;
}
static void clear(void *out, uint8_t value, size_t n) {
    uint8_t *d = out; while (n--) *d++ = value;
}
static uint16_t le16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t tsc(void) { uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return (uint64_t)hi << 32 | lo; }

static void message(const char *text) {
    if (boot->stdout_capability)
        call(SYSCALL_PIPE_IO, boot->stdout_capability, 2, 2, (void *)text, length(text));
    else
        call(SYSCALL_CONSOLE_WRITE, boot->console_capability, 1, 1, (void *)text, length(text));
}

static uint64_t open_file(const char *path) {
    size_t n = length(path);
    if (!n || n > 128) return 0;
    FileOpenRequest request; clear(&request, 0, sizeof(request));
    request.version = 1; request.flags = OPEN_READ; request.path_length = (uint16_t)n;
    copy(request.path, path, n);
    if (call(SYSCALL_FILE_IO, boot->filesystem_capability, FS_OPEN_OP,
             ROOT_OPEN_RIGHT, &request, sizeof(request)) < 0) return 0;
    return request.file_capability;
}

static int64_t read_file(uint64_t file, uint64_t offset, void *output, size_t bytes) {
    FileIoRequest request = {1, 0, 0, offset, (uint64_t)output, bytes};
    return call(SYSCALL_FILE_IO, file, FS_READ_OP, FILE_READ_RIGHT, &request, sizeof(request));
}

static int read_exact(uint64_t file, uint64_t offset, void *output, size_t bytes) {
    uint8_t *destination = output;
    while (bytes) {
        size_t part = bytes > 4096 ? 4096 : bytes;
        int64_t got = read_file(file, offset, destination, part);
        if (got <= 0) return 0;
        offset += (uint64_t)got; destination += got; bytes -= (size_t)got;
    }
    return 1;
}

static int create_surface(uint32_t width, uint32_t height, SurfaceCreateRequest *surface) {
    clear(surface, 0, sizeof(*surface));
    surface->version = 1; surface->flags = SURFACE_VISIBLE | SURFACE_OPAQUE;
    surface->width = width; surface->height = height; surface->image_count = 3; surface->format = 1;
    surface->x = ((int32_t)boot->display_width - (int32_t)width) / 2;
    surface->y = ((int32_t)boot->display_height - (int32_t)height) / 2;
    surface->z = 40;
    return call(SYSCALL_SURFACE_CONTROL, boot->gpu_capability, SURFACE_CREATE_OP,
                SURFACE_CREATE_RIGHTS, surface, sizeof(*surface)) >= 0;
}

static int should_close(int wait);

static int acquire(const SurfaceCreateRequest *surface, SurfaceAcquireResponse *image) {
    /* Never make a graphics resource wait unkillable. Surface pressure is
     * expected, but input must still be serviced while the compositor drains. */
    for (size_t attempt = 0; attempt < 200000; ++attempt) {
        clear(image, 0, sizeof(*image));
        if (call(SYSCALL_SURFACE_CONTROL, surface->surface_capability, SURFACE_ACQUIRE_OP,
                 SURFACE_ACQUIRE_RIGHT, image, sizeof(*image)) >= 0) return 1;
        if ((attempt & 255) == 0 && should_close(0)) return 0;
        __asm__ volatile("pause");
    }
    return 0;
}

static int present(const SurfaceCreateRequest *surface, const SurfaceAcquireResponse *image) {
    SurfacePresentRequest request = {1, image->image_index, 0, 0, 0,
                                     surface->width, surface->height,
                                     image->acquire_id, ++sequence};
    return call(SYSCALL_SURFACE_CONTROL, surface->surface_capability, SURFACE_PRESENT_OP,
                SURFACE_PRESENT_RIGHT, &request, sizeof(request)) >= 0;
}

static void close_surface(const SurfaceCreateRequest *surface) {
    if (surface->surface_capability)
        call(SYSCALL_CAPABILITY_CLOSE, surface->surface_capability, 1, 0, 0, 0);
}

static int should_close(int wait) {
    uint8_t input[32];
    int64_t got = call(SYSCALL_INPUT_READ, boot->input_capability,
                       wait ? INPUT_READ_OP : INPUT_EVENT_OP, INPUT_READ_RIGHT,
                       input, sizeof(input));
    if (got <= 0) return 0;
    for (int64_t i = 0; i < got; ++i)
        if (input[i] == 0x1b || input[i] == 'q' || input[i] == 'Q' || input[i] == '\n') return 1;
    return 0;
}

static void wait_for_close(void) { while (!should_close(1)) {} }

static int ppm_header(uint64_t file, uint32_t *width, uint32_t *height, uint64_t *pixels) {
    uint8_t header[1024]; int64_t count = read_file(file, 0, header, sizeof(header));
    if (count < 8 || header[0] != 'P' || header[1] != '6') return 0;
    size_t i = 2; uint32_t values[3] = {0};
    for (size_t field = 0; field < 3; ++field) {
        for (;;) {
            while (i < (size_t)count && (header[i] == ' ' || header[i] == '\n' || header[i] == '\r' || header[i] == '\t')) ++i;
            if (i < (size_t)count && header[i] == '#') { while (i < (size_t)count && header[i] != '\n') ++i; continue; }
            break;
        }
        if (i >= (size_t)count || header[i] < '0' || header[i] > '9') return 0;
        while (i < (size_t)count && header[i] >= '0' && header[i] <= '9') {
            uint32_t digit = (uint32_t)(header[i++] - '0');
            if (values[field] > (UINT32_MAX - digit) / 10) return 0;
            values[field] = values[field] * 10 + digit;
        }
    }
    if (!values[0] || !values[1] || values[2] != 255 || i >= (size_t)count) return 0;
    while (i < (size_t)count && (header[i] == ' ' || header[i] == '\n' || header[i] == '\r' || header[i] == '\t')) ++i;
    *width = values[0]; *height = values[1]; *pixels = i; return 1;
}

static int show_ppm(uint64_t file) {
    uint32_t width, height; uint64_t offset;
    if (!ppm_header(file, &width, &height, &offset) || width > boot->display_width ||
        height > boot->display_height || (uint64_t)width * 3 > sizeof(row_buffer)) return 0;
    SurfaceCreateRequest surface; SurfaceAcquireResponse image;
    if (!create_surface(width, height, &surface) || !acquire(&surface, &image)) return 0;
    uint32_t *pixels = (uint32_t *)(uintptr_t)image.address;
    for (uint32_t y = 0; y < height; ++y) {
        size_t row = (size_t)width * 3;
        if (!read_exact(file, offset + (uint64_t)y * row, row_buffer, row)) return 0;
        for (uint32_t x = 0; x < width; ++x)
            pixels[(size_t)y * width + x] = 0xff000000u | (uint32_t)row_buffer[x * 3] << 16 |
                (uint32_t)row_buffer[x * 3 + 1] << 8 | row_buffer[x * 3 + 2];
    }
    if (!present(&surface, &image)) { close_surface(&surface); return 0; }
    if (!self_test) wait_for_close();
    close_surface(&surface); return 1;
}

static int show_bmp(uint64_t file) {
    uint8_t header[54]; if (!read_exact(file, 0, header, sizeof(header))) return 0;
    uint32_t pixel_offset = le32(header + 10), dib = le32(header + 14);
    int32_t signed_width = (int32_t)le32(header + 18), signed_height = (int32_t)le32(header + 22);
    uint16_t planes = le16(header + 26), bits = le16(header + 28);
    if (header[0] != 'B' || header[1] != 'M' || dib < 40 || planes != 1 ||
        (bits != 24 && bits != 32) || signed_width <= 0 || !signed_height || le32(header + 30) != 0) return 0;
    uint32_t width = (uint32_t)signed_width;
    uint32_t height = signed_height < 0 ? (uint32_t)-signed_height : (uint32_t)signed_height;
    if (width > boot->display_width || height > boot->display_height ||
        width > (UINT32_MAX - 31) / bits) return 0;
    uint32_t source_stride = ((width * bits + 31) / 32) * 4;
    if (source_stride > sizeof(row_buffer)) return 0;
    SurfaceCreateRequest surface; SurfaceAcquireResponse image;
    if (!create_surface(width, height, &surface) || !acquire(&surface, &image)) return 0;
    uint32_t *pixels = (uint32_t *)(uintptr_t)image.address;
    for (uint32_t y = 0; y < height; ++y) {
        uint32_t source_y = signed_height > 0 ? height - 1 - y : y;
        if (!read_exact(file, pixel_offset + (uint64_t)source_y * source_stride,
                        row_buffer, source_stride)) return 0;
        uint32_t bytes_per_pixel = bits / 8;
        for (uint32_t x = 0; x < width; ++x) {
            uint8_t *p = row_buffer + x * bytes_per_pixel;
            pixels[(size_t)y * width + x] = 0xff000000u | (uint32_t)p[2] << 16 |
                                            (uint32_t)p[1] << 8 | p[0];
        }
    }
    if (!present(&surface, &image)) { close_surface(&surface); return 0; }
    if (!self_test) wait_for_close();
    close_surface(&surface); return 1;
}

static int play_emv(uint64_t file) {
    uint8_t header[32]; if (!read_exact(file, 0, header, sizeof(header))) return 0;
    if (header[0] != 'E' || header[1] != 'M' || header[2] != 'U' || header[3] != 'R' ||
        header[4] != 'V' || header[5] != 'I' || header[6] != 'D' || header[7] != '1') return 0;
    uint32_t width = le16(header + 8), height = le16(header + 10), fps = le16(header + 12);
    uint32_t frames = le32(header + 16), frame_bytes = le32(header + 20);
    if (!width || !height || !fps || fps > 60 || !frames ||
        width > boot->display_width || height > boot->display_height ||
        width > VIDEO_MAX_WIDTH || height > VIDEO_MAX_HEIGHT ||
        (uint64_t)width * height * 2 != frame_bytes) return 0;
    SurfaceCreateRequest surface; if (!create_surface(width, height, &surface)) return 0;
    uint64_t frame_cycles = boot->cycles_per_us * 1000000ull / fps;
    uint64_t deadline = tsc(); int paused = 0;
    int ok = 1;
    for (uint32_t frame = 0; frame < frames;) {
        if (should_close(0)) break;
        SurfaceAcquireResponse image; if (!acquire(&surface, &image)) { ok = 0; break; }
        uint32_t *pixels = (uint32_t *)(uintptr_t)image.address;
        uint64_t frame_offset = 32 + (uint64_t)frame * frame_bytes;
        if (read_file(file, frame_offset, video_frame, frame_bytes) != (int64_t)frame_bytes) {
            ok = 0; break;
        }
        for (size_t i = 0; i < (size_t)width * height; ++i) {
            uint16_t value = video_frame[i];
            uint32_t red = ((value >> 11) & 31) * 255 / 31;
            uint32_t green = ((value >> 5) & 63) * 255 / 63;
            uint32_t blue = (value & 31) * 255 / 31;
            pixels[i] = 0xff000000u | red << 16 | green << 8 | blue;
        }
        if (!present(&surface, &image)) { ok = 0; break; }
        if (self_test) break;
        ++frame; deadline += frame_cycles;
        while (paused || tsc() < deadline) {
            uint8_t input[16];
            int64_t got = call(SYSCALL_INPUT_READ, boot->input_capability,
                               paused ? INPUT_READ_OP : INPUT_EVENT_OP,
                               INPUT_READ_RIGHT, input, sizeof(input));
            if (got > 0) for (int64_t i = 0; i < got; ++i) {
                if (input[i] == 'q' || input[i] == 'Q' || input[i] == 0x1b) {
                    close_surface(&surface); return 1;
                }
                if (input[i] == ' ') {
                    paused = !paused;
                    if (!paused) deadline = tsc() + frame_cycles;
                }
            }
            if (!paused && tsc() >= deadline) break;
        }
    }
    if (ok && !self_test) wait_for_close();
    close_surface(&surface); return ok;
}

static int dispatch_media(uint64_t file) {
    uint8_t magic[8];
    if (!read_exact(file, 0, magic, sizeof(magic))) return 0;
    if (magic[0] == 'P' && magic[1] == '6') return show_ppm(file);
    if (magic[0] == 'B' && magic[1] == 'M') return show_bmp(file);
    if (magic[0] == 'E' && magic[1] == 'M' && magic[4] == 'V') return play_emv(file);
    return 0;
}

__attribute__((section(".text._start"), noreturn))
void _start(const AppBootstrap *bootstrap) {
    boot = bootstrap;
    if (!boot || boot->magic != APP_BOOT_MAGIC || !boot->gpu_capability ||
        !boot->filesystem_capability || !boot->input_capability ||
        !boot->argument_length || boot->argument_length >= sizeof(boot->argument)) finish(64);
    char path[129]; copy(path, boot->argument, boot->argument_length); path[boot->argument_length] = 0;
    if (length(path) > 7 && path[0] == '-' && path[1] == '-' && path[2] == 't' &&
        path[3] == 'e' && path[4] == 's' && path[5] == 't' && path[6] == '=') {
        self_test = 1;
        size_t n = length(path + 7);
        copy(path, path + 7, n + 1);
    }
    if (path[0] != '/' || path[1] != 'd' || path[2] != 'a' || path[3] != 't' || path[4] != 'a' || path[5] != '/') finish(77);
    uint64_t file = open_file(path);
    if (!file) { message("media: cannot open file\n"); finish(2); }
    int ok = dispatch_media(file);
    call(SYSCALL_CAPABILITY_CLOSE, file, 1, 0, 0, 0);
    if (!ok) {
        size_t n = length(path);
        const char *sidecars[2] = {".ppm", ".emv"};
        for (size_t kind = 0; kind < 2 && !ok; ++kind) {
            size_t extra = length(sidecars[kind]);
            if (n + extra >= sizeof(path)) continue;
            copy(path + n, sidecars[kind], extra + 1);
            file = open_file(path);
            if (file) {
                ok = dispatch_media(file);
                call(SYSCALL_CAPABILITY_CLOSE, file, 1, 0, 0, 0);
            }
            path[n] = 0;
        }
    }
    if (!ok) message("media: unsupported or corrupt media (P6 PPM, BMP, EMV)\n");
    finish(ok ? 0 : 65);
}

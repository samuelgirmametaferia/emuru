/* emuru - what this system is, in the terminal.
 *
 *   emuru
 *
 * Draws the wordmark in block letters (violet into aurora green, with a band
 * of light sweeping across it as it appears), says who builds Emuru and since
 * when, and sketches how the system is put together, layer by layer. Piped or
 * redirected, it prints the same text without colour or animation.
 */
#include "cu.h"
#include <math.h>
#include <string.h>

/* 5x5 block letters; each pixel is drawn two cells wide. */
static const char *const LETTERS[5][5] = {
    { "#####", "#    ", "#### ", "#    ", "#####" },   /* E */
    { "#   #", "## ##", "# # #", "#   #", "#   #" },   /* M */
    { "#   #", "#   #", "#   #", "#   #", " ### " },   /* U */
    { "#### ", "#   #", "#### ", "#  # ", "#   #" },   /* R */
    { "#   #", "#   #", "#   #", "#   #", " ### " },   /* U */
};
#define LOGO_W (5 * 10 + 4 * 2)

static void gradient(float x, int *r, int *g, int *b) {
    /* Emuru violet -> lavender -> aurora green across the word. */
    static const float stops[3][3] = { { 125, 90, 255 }, { 185, 150, 255 }, { 94, 224, 180 } };
    float t = x * 2;
    int k = t < 1 ? 0 : 1;
    float f = t < 1 ? t : t - 1;
    *r = (int)(stops[k][0] + (stops[k + 1][0] - stops[k][0]) * f);
    *g = (int)(stops[k][1] + (stops[k + 1][1] - stops[k][1]) * f);
    *b = (int)(stops[k][2] + (stops[k + 1][2] - stops[k][2]) * f);
}

/* One frame of the logo; `light` is the sweep's column (-1 for none). */
static void logo(int colour, float light) {
    for (int row = 0; row < 5; ++row) {
        fputs("  ", stdout);
        int col = 0;
        for (int l = 0; l < 5; ++l) {
            for (int p = 0; p < 5; ++p, col += 2) {
                int on = LETTERS[l][row][p] == '#';
                if (!colour) { fputs(on ? "##" : "  ", stdout); continue; }
                if (!on) { fputs("  ", stdout); continue; }
                int r, g, b;
                gradient((float)col / LOGO_W, &r, &g, &b);
                if (light >= 0) {
                    float d = (col - light) / 5.0f;
                    float k = expf(-d * d);
                    r += (int)((255 - r) * k); g += (int)((255 - g) * k); b += (int)((255 - b) * k);
                }
                printf("\x1b[38;2;%d;%d;%dm\xe2\x96\x88\xe2\x96\x88", r, g, b);
            }
            if (l < 4) { fputs("  ", stdout); col += 2; }
        }
        fputs(colour ? "\x1b[0m\n" : "\n", stdout);
    }
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: emuru\n")) return 0;
    int colour = cu_tty();
    const char *v = colour ? "\x1b[38;2;157;123;255m" : "";
    const char *ink = colour ? "\x1b[38;2;233;237;242m" : "";
    const char *dim = colour ? "\x1b[38;2;111;122;136m" : "";
    const char *bold = colour ? "\x1b[1m" : "";
    const char *off = colour ? "\x1b[0m" : "";
    putchar('\n');
    if (colour) {
        /* The light sweeps across, then the word settles. */
        for (int frame = 0; frame <= 18; ++frame) {
            logo(1, -8 + frame * (LOGO_W + 16) / 18.0f);
            fflush(stdout);
            emuru_sleep_us(28000);
            if (frame < 18) fputs("\x1b[5A", stdout);
        }
        fputs("\x1b[5A", stdout);
        logo(1, -1);
    } else {
        logo(0, -1);
    }
    printf("\n  %s%sthe future.%s\n\n", dim, bold, off);
    /* The frame is 56 cells wide; rows are padded to its inner width. */
    static const char *const about[2][3] = {
        { "Emuru is an operating system whose construction", "", "" },
        { "began in 2023 by ", "Samuel Girma", "." },
    };
    printf("  %s\xe2\x95\xad\xe2\x94\x80 about ", v);
    for (int i = 0; i < 46; ++i) fputs("\xe2\x94\x80", stdout);
    printf("\xe2\x95\xae%s\n", off);
    for (int r = 0; r < 2; ++r) {
        int used = (int)(strlen(about[r][0]) + strlen(about[r][1]) + strlen(about[r][2]));
        printf("  %s\xe2\x94\x82%s %s%s%s%s%s%s%s%s%*s %s\xe2\x94\x82%s\n", v, off, ink, about[r][0], bold, about[r][1], off,
               ink, about[r][2], off, 52 - used, "", v, off);
    }
    printf("  %s\xe2\x95\xb0", v);
    for (int i = 0; i < 54; ++i) fputs("\xe2\x94\x80", stdout);
    printf("\xe2\x95\xaf%s\n\n", off);
    /* How it is put together, top to bottom. */
    static const char *const layers[][2] = {
        { "apps & desktops", "C on libemuru, drawn by Rayleigh on the GPU" },
        { "capabilities", "every right is an object you hold; none is ambient" },
        { "ark", "the broker: grants, leases, audit, sessions" },
        { "kernel", "Rust: objects, scheduler, ObjectFS, TCP/IP" },
        { "drivers", "sandboxed WebAssembly, outside the kernel" },
    };
    int count = (int)(sizeof(layers) / sizeof(layers[0]));
    for (int i = 0; i < count; ++i) {
        printf("  %s%s%-16s%s %s%s%s\n", v, bold, layers[i][0], off, ink, layers[i][1], off);
        if (i + 1 < count) printf("  %s       \xe2\x94\x82%s\n", dim, off);
    }
    emuru_system_info s;
    if (emuru_system_query(&s) == 0) {
        uint64_t up = s.uptime_us / 1000000;
        printf("\n  %s%u cpus  \xc2\xb7  %llu MiB  \xc2\xb7  %u processes  \xc2\xb7  up %llum%02llus%s\n", dim, s.cpus,
               (unsigned long long)(s.memory_total >> 20), s.processes, (unsigned long long)(up / 60),
               (unsigned long long)(up % 60), off);
    }
    putchar('\n');
    return 0;
}

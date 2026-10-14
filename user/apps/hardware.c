/* Hardware — what Emuru is actually running on: CPU identity and clocks,
 * physical memory, the GPU path, and every PCI function on the bus. */
#include <stdio.h>
#include <string.h>
#include <emuru/object.h>
#include "../ui/ui.h"

#define BG      0xff0d0f12u
#define PANEL   0xff14181cu
#define LINE    0xff2a2f36u
#define TEXT    0xffe9e4d9u
#define DIM     0xff8a929bu
#define FAINT   0xff4a525au
#define AMBER   0xffd8a658u
#define TEAL    0xff5fb8a7u

static ui_app app;
static ui_font *f_mono, *f_bold, *f_small, *f_big, *f_mid;
static emuru_cpu_info cpu;
static emuru_system_info sys;
static emuru_pci_info pci[64];
static int pci_count;
static uint64_t last_poll;

static const struct { uint16_t id; const char *name; } vendors[] = {
    { 0x8086, "Intel" }, { 0x1af4, "Red Hat virtio" }, { 0x1b36, "Red Hat QEMU" }, { 0x1234, "QEMU" },
    { 0x10de, "NVIDIA" }, { 0x1002, "AMD ATI" }, { 0x1022, "AMD" }, { 0x15ad, "VMware" },
    { 0x1ae0, "Google" }, { 0x144d, "Samsung" }, { 0x10ec, "Realtek" }, { 0x1b21, "ASMedia" },
};

static const char *vendor_name(uint16_t id) {
    for (size_t i = 0; i < sizeof(vendors) / sizeof(vendors[0]); ++i) if (vendors[i].id == id) return vendors[i].name;
    return "unknown";
}

static const char *class_name(const emuru_pci_info *p) {
    switch ((p->class_code << 8) | p->subclass) {
    case 0x0000: return "legacy";
    case 0x0100: return "scsi";
    case 0x0106: return "sata";
    case 0x0108: return "nvme";
    case 0x0200: return "ethernet";
    case 0x0300: return "vga display";
    case 0x0302: return "3d display";
    case 0x0380: return "display";
    case 0x0401: return "audio";
    case 0x0403: return "hd audio";
    case 0x0500: return "ram";
    case 0x0600: return "host bridge";
    case 0x0601: return "isa bridge";
    case 0x0604: return "pci bridge";
    case 0x0680: return "bridge";
    case 0x0c03: return "usb";
    case 0x0c05: return "smbus";
    case 0x0880: return "system";
    case 0x0900: return "keyboard";
    }
    switch (p->class_code) {
    case 0x01: return "storage";
    case 0x02: return "network";
    case 0x03: return "display";
    case 0x04: return "multimedia";
    case 0x06: return "bridge";
    case 0x08: return "system";
    case 0x0c: return "serial bus";
    }
    return "other";
}

static const char *virtio_name(uint16_t device) {
    switch (device) {
    case 0x1050: return "virtio-gpu";
    case 0x1052: return "virtio-input";
    case 0x1041: return "virtio-net";
    case 0x1042: return "virtio-blk";
    case 0x1044: return "virtio-rng";
    case 0x1053: return "virtio-vsock";
    }
    return 0;
}

static void poll(void) {
    uint64_t now = emuru_time_us();
    if (last_poll && now - last_poll < 1000000) return;
    last_poll = now;
    emuru_system_query(&sys);
    if (!cpu.brand[0]) emuru_system_cpu(&cpu);
    if (!pci_count) {
        long n = emuru_system_pci(pci, 64);
        pci_count = n > 0 ? (int)n : 0;
    }
}

static float chip(ui_gfx *g, float x, float y, const char *label, int on) {
    float w = ui_text_width(f_small, label) + 16;
    ui_fill(g, x, y, w, 22, on ? 0xff2a2418 : 0xff14181c);
    ui_border(g, x, y, w, 22, 1, on ? AMBER : LINE);
    ui_text_box(g, f_small, (ui_rect){ x, y, w, 22 }, 1, on ? AMBER : FAINT, label);
    return w + 6;
}

static void section(ui_gfx *g, float x, float y, float w, const char *title) {
    ui_text(g, f_bold, x, y, AMBER, title);
    ui_fill(g, x, y + 24, w, 1, LINE);
}

/* Draws text clipped to [x, x + w). */
static void clipped(ui_gfx *g, ui_font *f, float x, float y, float w, uint32_t color, const char *s) {
    if (w <= 4) return;
    ui_clip_push(g, x, y - 4, w, 44);
    ui_text(g, f, x, y, color, s);
    ui_clip_pop(g);
}

static void duration(char *out, size_t n, uint64_t us) {
    uint64_t s = us / 1000000, d = s / 86400, h = (s / 3600) % 24, m = (s / 60) % 60;
    if (d) snprintf(out, n, "%llud %lluh %llum", (unsigned long long)d, (unsigned long long)h, (unsigned long long)m);
    else if (h) snprintf(out, n, "%lluh %02llum %02llus", (unsigned long long)h, (unsigned long long)m, (unsigned long long)(s % 60));
    else snprintf(out, n, "%llum %02llus", (unsigned long long)m, (unsigned long long)(s % 60));
}

static void stat_tile(ui_gfx *g, float x, float y, float w, const char *label, const char *value, uint32_t color) {
    ui_fill(g, x, y, w, 54, PANEL);
    ui_border(g, x, y, w, 54, 1, LINE);
    ui_text(g, f_small, x + 12, y + 8, FAINT, label);
    clipped(g, f_mono, x + 12, y + 28, w - 20, color, value);
}

static void draw(ui_app *a, ui_gfx *g) {
    poll();
    float W = (float)a->width, H = (float)a->height;
    ui_fill(g, 0, 0, W, H, BG);
    float mx = W < 700 ? 20.0f : 28.0f;
    float x = mx, y = 20, avail = W - 2 * mx;
    float cw = ui_text_width(f_mono, "0");
    char line[200];

    /* Title: the largest face that fits. */
    const char *brand = cpu.brand[0] ? cpu.brand : "CPU";
    ui_font *tf = f_big;
    if (ui_text_width(tf, brand) > avail) tf = f_mid;
    if (ui_text_width(tf, brand) > avail) tf = f_bold;
    clipped(g, tf, x, y, avail, TEXT, brand);
    y += tf == f_big ? 38 : 30;

    /* Identity: wrap "key value" fragments across lines. */
    char parts[4][48];
    snprintf(parts[0], sizeof(parts[0]), "%s", cpu.vendor[0] ? cpu.vendor : "unknown vendor");
    snprintf(parts[1], sizeof(parts[1]), "family %u  model %u  stepping %u", cpu.family, cpu.model, cpu.stepping);
    snprintf(parts[2], sizeof(parts[2]), "%u MHz TSC", cpu.tsc_mhz);
    snprintf(parts[3], sizeof(parts[3]), "%u workers", cpu.cores);
    float px = x;
    for (int i = 0; i < 4; ++i) {
        float pw = ui_text_width(f_mono, parts[i]);
        if (px > x && px + pw > x + avail) { px = x; y += 22; }
        ui_text(g, f_mono, px, y, DIM, parts[i]);
        px += pw;
        if (i < 3) { ui_text(g, f_mono, px + 8, y, FAINT, "\xc2\xb7"); px += 26; }
    }
    y += 32;

    /* Feature chips wrap at the right edge. */
    static const struct { const char *name; uint32_t bit; } feats[] = {
        { "SSE4.2", EMURU_CPU_SSE42 }, { "AVX", EMURU_CPU_AVX }, { "AVX2", EMURU_CPU_AVX2 },
        { "AES-NI", EMURU_CPU_AES }, { "POPCNT", EMURU_CPU_POPCNT }, { "x2APIC", EMURU_CPU_X2APIC },
        { "RDRAND", EMURU_CPU_RDRAND },
    };
    float cx = x;
    for (size_t i = 0; i < sizeof(feats) / sizeof(feats[0]); ++i) {
        float cwid = ui_text_width(f_small, feats[i].name) + 22;
        if (cx > x && cx + cwid > x + avail) { cx = x; y += 28; }
        cx += chip(g, cx, y, feats[i].name, cpu.features & feats[i].bit);
    }
    y += 40;

    /* Live system tiles: as many columns as fit. */
    {
        int cols = (int)((avail + 10) / 150);
        if (cols > 4) cols = 4;
        if (cols < 2) cols = 2;
        float tw = (avail - (cols - 1) * 10) / cols;
        char v0[40], v1[40], v2[40], v3[40];
        duration(v0, sizeof(v0), sys.uptime_us);
        snprintf(v1, sizeof(v1), "%u running", sys.processes);
        snprintf(v2, sizeof(v2), "%u online", sys.cpus ? sys.cpus : 1);
        snprintf(v3, sizeof(v3), "%llu rendered", (unsigned long long)sys.gpu_frames);
        const char *labels[4] = { "UPTIME", "PROCESSES", "CPUS", "GPU FRAMES" };
        const char *values[4] = { v0, v1, v2, v3 };
        uint32_t colors[4] = { TEXT, TEXT, TEAL, AMBER };
        for (int i = 0; i < 4; ++i) {
            float tx = x + (i % cols) * (tw + 10), ty = y + (i / cols) * 62;
            stat_tile(g, tx, ty, tw, labels[i], values[i], colors[i]);
        }
        y += ((4 + cols - 1) / cols) * 62 + 14;
    }

    /* Memory + GPU: side by side when wide, stacked otherwise. */
    int wide = W >= 860;
    float half = wide ? (avail - 28) / 2 : avail;
    float gx = wide ? x + half + 28 : x;
    float top = y;
    section(g, x, y, half, "MEMORY");
    y += 38;
    uint64_t total = sys.memory_total >> 20, used = (sys.memory_total - sys.memory_free) >> 20;
    float frac = total ? (float)used / (float)total : 0;
    ui_fill(g, x, y, half, 14, PANEL);
    ui_fill(g, x, y, half * frac, 14, AMBER);
    ui_border(g, x, y, half, 14, 1, LINE);
    snprintf(line, sizeof(line), "%llu MiB used of %llu MiB  \xc2\xb7  %llu MiB free",
             (unsigned long long)used, (unsigned long long)total, (unsigned long long)(sys.memory_free >> 20));
    clipped(g, f_mono, x, y + 24, half, DIM, line);
    float mem_end = y + 52;

    float gy = wide ? top : mem_end + 14;
    section(g, gx, gy, half, "GRAPHICS");
    gy += 38;
    rl_device_info di;
    const char *backend = "none";
    if (!rl_query(&di)) backend = di.backend == RL_BACKEND_GPU ? "Rayleigh \xc2\xb7 host GPU via VirGL" : "Rayleigh \xc2\xb7 software";
    clipped(g, f_mono, gx, gy - 2, half, TEXT, backend);
    rl_stats st;
    if (!rl_statistics(&st)) {
        snprintf(line, sizeof(line), "%llu frames \xc2\xb7 %llu submits", (unsigned long long)st.presents,
                 (unsigned long long)st.submits);
        clipped(g, f_mono, gx, gy + 24, half, DIM, line);
    }
    y = (wide ? mem_end : gy + 52) + 16;

    /* PCI table: columns sized from the glyph width, spare room spread over the gaps. */
    snprintf(line, sizeof(line), "PCI BUS  \xc2\xb7  %d functions", pci_count);
    section(g, x, y, avail, line);
    y += 36;
    float need = 59 * cw;                /* address, id, vendor, class, device */
    int show_device = avail >= need;
    if (!show_device) need = 48 * cw;
    float extra = avail - need;
    if (extra < 0) extra = 0;
    float gap = extra / 4;
    if (gap > 3 * cw) gap = 3 * cw;
    float c_addr = x, c_id = c_addr + 9 * cw + gap, c_vendor = c_id + 10 * cw + gap;
    float c_class = c_vendor + 16 * cw + gap, c_dev = c_class + 13 * cw + gap;
    ui_text(g, f_small, c_addr, y, FAINT, "ADDRESS");
    ui_text(g, f_small, c_id, y, FAINT, "ID");
    ui_text(g, f_small, c_vendor, y, FAINT, "VENDOR");
    ui_text(g, f_small, c_class, y, FAINT, "CLASS");
    if (show_device) ui_text(g, f_small, c_dev, y, FAINT, "DEVICE");
    y += 22;
    float right = x + avail;
    int shown = 0;
    for (int i = 0; i < pci_count; ++i) {
        if (y > H - 24) break;
        const emuru_pci_info *p = &pci[i];
        if (i % 2 == 0) ui_fill(g, x - 8, y - 3, avail + 16, 24, 0xff101317);
        snprintf(line, sizeof(line), "%02x:%02x.%u", p->bus, p->device, p->function);
        ui_text(g, f_mono, c_addr, y, TEAL, line);
        snprintf(line, sizeof(line), "%04x:%04x", p->vendor_id, p->device_id);
        ui_text(g, f_mono, c_id, y, TEXT, line);
        clipped(g, f_mono, c_vendor, y, c_class - c_vendor - 6, DIM, vendor_name(p->vendor_id));
        clipped(g, f_mono, c_class, y, (show_device ? c_dev : right) - c_class - 6, DIM, class_name(p));
        const char *v = p->vendor_id == 0x1af4 ? virtio_name(p->device_id) : 0;
        if (v && show_device) clipped(g, f_mono, c_dev, y, right - c_dev, AMBER, v);
        y += 24;
        shown++;
    }
    if (shown < pci_count) {
        snprintf(line, sizeof(line), "+ %d more", pci_count - shown);
        ui_text_box(g, f_small, (ui_rect){ x, H - 22, avail, 18 }, 2, FAINT, line);
    }
    a->redraw_interval_us = 1000000;
}

int main(void) {
    if (ui_app_init(&app, "Hardware", 960, 640, 560, 400, EMURU_WINDOW_RESIZABLE)) return 1;
    ui_theme_remap(2);
    f_mono = ui_font_get("mono", 14);
    f_bold = ui_font_get("mono-bold", 14);
    f_small = ui_font_get("mono", 12);
    f_big = ui_font_get("mono-bold", 24);
    f_mid = ui_font_get("mono-bold", 18);
    app.draw = draw;
    ui_app_run(&app);
    return 0;
}

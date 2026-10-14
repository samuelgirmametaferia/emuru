/* file - identify object contents by signature. */
#include "cu.h"
#include <string.h>

static const char *identify(const unsigned char *b, size_t n) {
    if (n == 0) return "empty";
    if (n >= 4 && !memcmp(b, "\x7f" "ELF", 4)) return n > 18 && b[4] == 2 && b[18] == 0x3e ? "ELF 64-bit x86-64 executable (Emuru ring-3 program)" : "ELF binary";
    if (n >= 8 && !memcmp(b, "\x89PNG\r\n\x1a\n", 8)) return "PNG image";
    if (n >= 3 && b[0] == 0xff && b[1] == 0xd8 && b[2] == 0xff) return "JPEG image";
    if (n >= 2 && b[0] == 'P' && (b[1] == '6' || b[1] == '3')) return "Netpbm PPM image";
    if (n >= 2 && b[0] == 'B' && b[1] == 'M') return "BMP image";
    if (n >= 12 && !memcmp(b + 4, "ftyp", 4)) return "ISO media (MP4/MOV)";
    if (n >= 4 && !memcmp(b, "EMV", 3)) return "Emuru EMV video";
    if (n >= 4 && !memcmp(b, "\0asm", 4)) return "WebAssembly module (driver kit)";
    if (n >= 2 && b[0] == '#' && b[1] == '!') return "script text";
    int text = 1, utf8 = 0;
    for (size_t i = 0; i < n; ++i) {
        if (b[i] >= 0x80) utf8 = 1;
        else if (b[i] < 9 || (b[i] > 13 && b[i] < 32)) { text = 0; break; }
    }
    if (text) return utf8 ? "UTF-8 text" : "ASCII text";
    return "data";
}

int main(int argc, char **argv) {
    int status = 0;
    if (argc < 2) { cu_error("file", "missing operand"); return 2; }
    for (int i = 1; i < argc; ++i) {
        char abs[CU_PATH];
        int kind = cu_resolve(argv[i], abs, sizeof(abs)) ? 0 : cu_stat(abs, 0);
        if (!kind) { printf("%s: cannot open\n", argv[i]); status = 1; continue; }
        if (kind == 1) { printf("%s: directory\n", argv[i]); continue; }
        FILE *f = fopen(abs, "r");
        unsigned char head[512];
        size_t n = f ? fread(head, 1, sizeof(head), f) : 0;
        if (f) fclose(f);
        printf("%s: %s\n", argv[i], identify(head, n));
    }
    return status;
}

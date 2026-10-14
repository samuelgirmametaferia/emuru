/* hexdump - canonical hex+ASCII dump of files or stdin (also installed as xxd). */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: hexdump [-n BYTES] [file]\n")) return 0;
    long limit = -1;
    int i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "-n")) { limit = atol(argv[i + 1]); i += 2; }
    FILE *f = cu_open_input(i < argc ? argv[i] : 0, "hexdump");
    if (!f) return 1;
    unsigned char row[16];
    unsigned long offset = 0;
    size_t n;
    int color = cu_tty();
    while ((n = fread(row, 1, 16, f)) > 0) {
        if (limit >= 0 && (long)offset >= limit) break;
        if (limit >= 0 && (long)(offset + n) > limit) n = (size_t)(limit - (long)offset);
        printf("%s%08lx%s  ", color ? CU_DIM : "", offset, color ? CU_RESET : "");
        for (int k = 0; k < 16; ++k) {
            if ((size_t)k < n) printf("%02x ", row[k]); else printf("   ");
            if (k == 7) putchar(' ');
        }
        printf(" |");
        for (size_t k = 0; k < n; ++k) putchar(row[k] >= 32 && row[k] < 127 ? row[k] : '.');
        printf("|\n");
        offset += n;
    }
    if (f != stdin) fclose(f);
    return 0;
}

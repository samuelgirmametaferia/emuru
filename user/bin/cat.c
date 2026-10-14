/* cat - concatenate files to standard output. */
#include "cu.h"
#include <string.h>

static const char usage[] = "usage: cat [-nbsE] [file...]\n"
    "  -n  number all lines   -b  number non-blank lines\n"
    "  -s  squeeze blank runs -E  show $ at line ends\n";

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    int number = 0, nonblank = 0, squeeze = 0, ends = 0, c, status = 0;
    while ((c = cu_getopt(argc, argv, "nbsE")) != -1) {
        if (c == 'n') number = 1; else if (c == 'b') nonblank = number = 1;
        else if (c == 's') squeeze = 1; else if (c == 'E') ends = 1;
        else { fputs(usage, stderr); return 2; }
    }
    if (cu_optind == argc) argv[argc++] = (char *)"-";
    long line_no = 0;
    int blank_run = 0;
    for (int i = cu_optind; i < argc; ++i) {
        FILE *f = cu_open_input(argv[i], "cat");
        if (!f) { status = 1; continue; }
        if (!number && !squeeze && !ends) {
            char buffer[4096];
            size_t n;
            while ((n = fread(buffer, 1, sizeof(buffer), f)) > 0) fwrite(buffer, 1, n, stdout);
        } else {
            char *line = 0; size_t cap = 0; long len;
            while ((len = cu_read_line(&line, &cap, f)) > 0) {
                int has_newline = line[len - 1] == '\n';
                if (has_newline) line[--len] = 0;
                int blank = len == 0;
                if (squeeze && blank && blank_run) continue;
                blank_run = blank;
                if (number && !(nonblank && blank)) printf("%6ld\t", ++line_no);
                fputs(line, stdout);
                if (ends) putchar('$');
                if (has_newline) putchar('\n');
            }
        }
        if (f != stdin) fclose(f);
    }
    return status;
}

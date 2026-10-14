/* realpath - print the resolved absolute path. */
#include "cu.h"

int main(int argc, char **argv) {
    int status = 0;
    if (argc < 2) argv[argc++] = (char *)".";
    for (int i = 1; i < argc; ++i) {
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs))) { cu_error("realpath", "%s: path too long", argv[i]); status = 1; continue; }
        puts(abs);
    }
    return status;
}

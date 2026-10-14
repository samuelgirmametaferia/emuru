/* time - run a command and report how long it took. */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2) { cu_error("time", "missing command"); return 2; }
    if (cu_help(argc, argv, "usage: time command [args...]\n")) return 0;
    char args[1200] = "";
    for (int k = 2; k < argc; ++k) cu_quote_append(args, sizeof(args), argv[k]);
    uint64_t t0 = emuru_time_us();
    int status = cu_run(argv[1], args);
    uint64_t dt = emuru_time_us() - t0;
    fprintf(stderr, "\nreal %llu.%03llus\n", (unsigned long long)(dt / 1000000), (unsigned long long)(dt / 1000 % 1000));
    return status;
}

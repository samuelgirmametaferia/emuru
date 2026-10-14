/* sleep - pause for a number of seconds (fractions allowed). */
#include "cu.h"
#include <stdlib.h>
int main(int argc, char **argv) {
    if (argc < 2 || cu_help(argc, argv, "usage: sleep SECONDS\n")) { if (argc < 2) cu_error("sleep", "missing operand"); return argc < 2; }
    double s = atof(argv[1]);
    if (s < 0) s = 0;
    emuru_sleep_us((uint64_t)(s * 1000000.0));
    return 0;
}

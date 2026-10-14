/* seq - print a sequence of numbers. */
#include "cu.h"
#include <stdlib.h>

int main(int argc, char **argv) {
    double first = 1, step = 1, last;
    if (argc == 2) last = atof(argv[1]);
    else if (argc == 3) { first = atof(argv[1]); last = atof(argv[2]); }
    else if (argc == 4) { first = atof(argv[1]); step = atof(argv[2]); last = atof(argv[3]); }
    else { fputs("usage: seq [first [step]] last\n", stderr); return 2; }
    if (step == 0) { cu_error("seq", "zero increment"); return 1; }
    int whole = first == (long long)first && step == (long long)step;
    for (double v = first; step > 0 ? v <= last + 1e-9 : v >= last - 1e-9; v += step) {
        if (whole) printf("%lld\n", (long long)v); else printf("%g\n", v);
    }
    return 0;
}

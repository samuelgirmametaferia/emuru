/* hostname */
#include "cu.h"
int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: hostname\n")) return 0;
    puts("emuru");
    return 0;
}

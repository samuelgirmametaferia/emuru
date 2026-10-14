/* whoami - the principal this process runs as. */
#include "cu.h"
#include <stdlib.h>
int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: whoami\n")) return 0;
    const char *u = getenv("USER");
    puts(u && *u ? u : "system");
    return 0;
}

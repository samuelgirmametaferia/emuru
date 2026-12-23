/* allocbench - check and time the allocators a program can run on.
 *
 * To try your own, see /home/system/Documents/allocator.c. */
#include "cu.h"
#include <emuru/alloc.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: allocbench\n  times the built-in allocators; <emuru/alloc.h> shows how to add one\n")) return 0;
    return emuru_allocator_main(0);
}

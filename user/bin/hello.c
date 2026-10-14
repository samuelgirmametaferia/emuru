/* hello - the smallest libc program; proves the runtime and the console. */
#include <stdio.h>

int main(int argc, char **argv) {
    printf("Hello from Emuru ring 3");
    for (int i = 1; i < argc; ++i) printf(" %s", argv[i]);
    printf("\n");
    return 0;
}

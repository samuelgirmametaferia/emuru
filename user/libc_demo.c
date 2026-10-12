#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    char *message = malloc(96);
    if (!message) return 70;
    strcpy(message, "libemuru: capability-aware C runtime online");
    printf("%s | argc=%d", message, argc);
    if (argc) printf(" | first=%s", argv[0]);
    puts("");
    return strcmp(message, "libemuru: capability-aware C runtime online") == 0 ? 0 : 71;
}

/* yes - repeat a string (bounded by the pipe closing). */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    char text[256] = "y";
    if (argc > 1) { text[0] = 0; for (int i = 1; i < argc; ++i) { if (i > 1) strcat(text, " "); strncat(text, argv[i], sizeof(text) - strlen(text) - 1); } }
    for (;;) { if (puts(text) < 0 || fflush(stdout)) return 0; }
}

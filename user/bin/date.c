/* date - the wall clock. */
#include "cu.h"
#include <string.h>
#include <time.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: date [-u] [+FORMAT] [--json]\n  Formats: %Y %m %d %H %M %S %A %a %B %b %j %s\n")) return 0;
    const char *format = "%a %b %d %H:%M:%S UTC %Y";
    int json = 0;
    for (int i = 1; i < argc; ++i) {
        if (argv[i][0] == '+') format = argv[i] + 1;
        else if (!strcmp(argv[i], "--json")) json = 1;
    }
    time_t now = (time_t)emuru_wall_seconds();
    struct tm *tm = gmtime(&now);
    char text[128];
    if (json) { strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", tm); printf("{\"utc\": \"%s\", \"epoch\": %lld}\n", text, (long long)now); return 0; }
    strftime(text, sizeof(text), format, tm);
    puts(text);
    return 0;
}

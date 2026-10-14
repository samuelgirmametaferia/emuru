/* env - print the environment, or run a command with a modified one. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: env [NAME=VALUE]... [command [args...]]\n")) return 0;
    int i = 1;
    for (; i < argc && strchr(argv[i], '=') && argv[i][0] != '='; ++i) {
        char *eq = strchr(argv[i], '=');
        *eq = 0;
        emuru_setenv(argv[i], eq + 1);
    }
    if (i >= argc) {
        char **e = emuru_environ();
        for (int k = 0; e && e[k]; ++k) puts(e[k]);
        return 0;
    }
    char args[1200] = "";
    for (int k = i + 1; k < argc; ++k) cu_quote_append(args, sizeof(args), argv[k]);
    return cu_run(argv[i], args);   /* the child inherits the modified environment */
}

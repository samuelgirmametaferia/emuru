/* capabilities - what this process may touch, one line per capability.
 * Run it from a shell to see exactly the authority the shell delegated. */
#include "cu.h"
#include <string.h>
#include <emuru/bootstrap.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: capabilities\n")) return 0;
    (void)argv;
    const emuru_environment *e = emuru_env();
    struct { const char *name, *meaning; uint64_t token; } rows[] = {
        { "console",  "write diagnostics to the system log", e->console },
        { "stdin",    "read the pipe the shell attached", e->stdin_pipe },
        { "stdout",   "write the pipe the shell attached", e->stdout_pipe },
        { "files",    "ObjectFS namespace (system objects are read-only)", e->filesystem },
        { "launcher", "spawn children, delegating a subset of the above", e->launcher },
        { "gpu",      "Rayleigh GPU API (windows and rendering)", e->gpu },
        { "input",    "keyboard and pointer events", e->input },
        { "ark",      "ask the authority broker (inspect, terminate within containment)", e->ark },
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i)
        printf("%-9s %s  %s\n", rows[i].name, rows[i].token ? "held   " : "-      ", rows[i].meaning);
    return 0;
}

/* id - identity and authority of this process. Emuru has no uid/gid: what a
 * process may do is exactly the capabilities it holds. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>
#include <emuru/bootstrap.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: id [--json]\n")) return 0;
    const emuru_environment *e = emuru_env();
    int json = argc > 1 && !strcmp(argv[1], "--json");
    const char *user = getenv("USER");
    if (!user) user = "system";
    if (json) {
        printf("{\"user\": \"%s\", \"principal\": %llu, \"pid\": %llu, \"capabilities\": [", user,
               (unsigned long long)e->principal, (unsigned long long)e->pid);
        const char *names[] = { "console", "stdin", "stdout", "files", "launcher", "gpu", "input", "ark" };
        uint64_t held[] = { e->console, e->stdin_pipe, e->stdout_pipe, e->filesystem, e->launcher, e->gpu, e->input, e->ark };
        int first = 1;
        for (int i = 0; i < 8; ++i) if (held[i]) { printf("%s\"%s\"", first ? "" : ", ", names[i]); first = 0; }
        printf("]}\n");
        return 0;
    }
    printf("user=%s principal=%llu pid=%llu\n", user, (unsigned long long)e->principal, (unsigned long long)e->pid);
    printf("authority: %s%s%s%s%s%s%s\n", e->filesystem ? "files " : "", e->launcher ? "launcher " : "",
           e->gpu ? "gpu " : "", e->input ? "input " : "", e->ark ? "ark " : "", e->stdin_pipe ? "stdin " : "",
           e->stdout_pipe ? "stdout" : "console");
    return 0;
}

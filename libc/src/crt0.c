#include <emuru/bootstrap.h>
#include <stdlib.h>
#include <string.h>

static const emuru_bootstrap *bootstrap;
static emuru_environment environment;
static char argument_copy[EMURU_EXT_BYTES + 2];
static const char *inherited_environment;
int emuru_setenv(const char *name, const char *value);
static char *argv_storage[129];

const emuru_bootstrap *emuru_bootstrap_info(void) { return bootstrap; }
const emuru_environment *emuru_env(void) { return &environment; }

extern int main(int argc, char **argv);
void __libc_init(void);
void __libc_fini(void);

/* Shell-style word splitting: 'single' quotes are literal, "double" quotes
 * honour \" and \\, a bare backslash escapes the next byte, and adjacent
 * quoted/unquoted pieces join into one word (so 'it'\''s' is one word). */
static int split_arguments(char *cursor, char **argv, int first) {
    int argc = first;
    while (*cursor && argc < 128) {
        while (*cursor == ' ' || *cursor == '\t') ++cursor;
        if (!*cursor) break;
        char *out = cursor;
        argv[argc++] = out;
        while (*cursor && *cursor != ' ' && *cursor != '\t') {
            if (*cursor == '\'') {
                ++cursor;
                while (*cursor && *cursor != '\'') *out++ = *cursor++;
                if (*cursor) ++cursor;
            } else if (*cursor == '"') {
                ++cursor;
                while (*cursor && *cursor != '"') {
                    if (*cursor == '\\' && (cursor[1] == '"' || cursor[1] == '\\')) ++cursor;
                    *out++ = *cursor++;
                }
                if (*cursor) ++cursor;
            } else {
                if (*cursor == '\\' && cursor[1]) ++cursor;
                *out++ = *cursor++;
            }
        }
        int ended = *cursor != 0;
        *out = 0;
        if (ended) ++cursor;
    }
    argv[argc] = 0;
    return argc;
}

__attribute__((section(".text._start"), noreturn))
void _start(const void *input) {
    const uint64_t magic = input ? *(const uint64_t *)input : 0;
    if (magic == EMURU_APP_BOOT_MAGIC) {
        bootstrap = (const emuru_bootstrap *)input;
        environment.principal = bootstrap->principal;
        environment.console = bootstrap->console_capability;
        environment.stdin_pipe = bootstrap->stdin_capability;
        environment.stdout_pipe = bootstrap->stdout_capability;
        environment.filesystem = bootstrap->filesystem_capability;
        environment.launcher = bootstrap->launcher_capability;
        environment.input = bootstrap->input_capability;
        environment.gpu = bootstrap->gpu_capability;
        environment.ark = bootstrap->ark_capability;
        environment.network = bootstrap->network_capability;
        environment.topics = bootstrap->topic_capability;
        environment.pid = bootstrap->pid;
        environment.display_width = bootstrap->display_width;
        environment.display_height = bootstrap->display_height;
        unsigned length = bootstrap->ext_length;
        if (length > sizeof(bootstrap->ext)) length = sizeof(bootstrap->ext);
        memcpy(argument_copy, bootstrap->ext, length);
        argument_copy[length] = 0;
        argument_copy[length + 1] = 0;
        size_t first = strlen(argument_copy) + 1;
        if (first < length) inherited_environment = argument_copy + first;
    } else if (magic == EMURU_SHELL_BOOT_MAGIC) {
        const emuru_shell_bootstrap *shell = (const emuru_shell_bootstrap *)input;
        environment.system = 1;
        environment.principal = shell->principal;
        environment.console = shell->console_capability;
        environment.filesystem = shell->root_namespace_capability;
        environment.launcher = shell->launcher_capability;
        environment.input = shell->input_capability;
        environment.gpu = shell->gpu_capability;
        environment.ark = shell->ark_capability;
        environment.network = shell->network_capability;
        environment.topics = shell->topic_capability;
        environment.display = shell->display_capability;
        environment.waitset = shell->waitset_capability;
        environment.boot_flags = shell->flags;
        environment.pid = 1;
        environment.display_width = shell->width;
        environment.display_height = shell->height;
    } else {
        emuru_exit(64);
    }
    environment.arguments = argument_copy;
    __libc_init();
    /* The parent's environment (PWD, PATH, exported variables) overrides the
     * defaults; it ends at an empty entry. */
    for (const char *e = inherited_environment; e && *e; e += strlen(e) + 1) {
        const char *eq = strchr(e, '=');
        if (!eq || eq == e || eq - e >= 64) continue;
        char name[64];
        memcpy(name, e, (size_t)(eq - e));
        name[eq - e] = 0;
        emuru_setenv(name, eq + 1);
    }
    argv_storage[0] = (char *)"program";
    int argc = split_arguments(argument_copy, argv_storage, 1);
    exit(main(argc, argv_storage));
}

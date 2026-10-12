#include <emuru/bootstrap.h>
#include <stdlib.h>

static const emuru_bootstrap *bootstrap;

const emuru_bootstrap *emuru_bootstrap_info(void) { return bootstrap; }

extern int main(int argc, char **argv);

__attribute__((section(".text._start"), noreturn))
void _start(const emuru_bootstrap *input) {
    static char argument_copy[129];
    static char *argv[17];
    int argc = 0;
    if (!input || input->magic != EMURU_APP_BOOT_MAGIC) emuru_exit(64);
    bootstrap = input;
    unsigned length = input->argument_length;
    if (length > 128) length = 128;
    for (unsigned i = 0; i < length; ++i) argument_copy[i] = input->argument[i];
    argument_copy[length] = '\0';
    char *cursor = argument_copy;
    while (*cursor && argc < 16) {
        while (*cursor == ' ' || *cursor == '\t') ++cursor;
        if (!*cursor) break;
        argv[argc++] = cursor;
        while (*cursor && *cursor != ' ' && *cursor != '\t') ++cursor;
        if (*cursor) *cursor++ = '\0';
    }
    argv[argc] = 0;
    emuru_exit(main(argc, argv));
}

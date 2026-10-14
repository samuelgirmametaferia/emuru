/* xargs - build command lines from standard input. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

static const char *command;
static char base[600], batch[1400];
static int count, status;

static void flush_batch(void) {
    if (!count) return;
    if (cu_run(command, batch) != 0) status = 123;
    snprintf(batch, sizeof(batch), "%s", base);
    count = 0;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: xargs [-n MAX] command [args...]\n  Runs command once per batch of input words.\n")) return 0;
    int i = 1, per = 0;
    if (i + 1 < argc && !strcmp(argv[i], "-n")) { per = atoi(argv[i + 1]); i += 2; }
    if (i >= argc) { cu_error("xargs", "missing command"); return 2; }
    command = argv[i];
    for (int k = i + 1; k < argc; ++k) cu_quote_append(base, sizeof(base), argv[k]);
    snprintf(batch, sizeof(batch), "%s", base);
    char *line = 0;
    size_t cap = 0;
    while (cu_read_line(&line, &cap, stdin) >= 0) {
        for (char *word = strtok(line, " \t\r\n"); word; word = strtok(0, " \t\r\n")) {
            cu_quote_append(batch, sizeof(batch), word);
            ++count;
            if ((per && count >= per) || strlen(batch) > 1100) flush_batch();
        }
    }
    flush_batch();
    free(line);
    return status;
}

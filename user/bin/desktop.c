/* desktop - choose the session: a desktop (rice) or the text tty.
 *
 *   desktop                 show the session and the installed desktops
 *   desktop RICE            start that desktop (same as desktop switch RICE)
 *   desktop switch RICE     replace the running session with RICE
 *   desktop stop            back to the tty (also Ctrl+Shift+F12 in a desktop)
 *
 * The session belongs to init: this writes the request file it watches
 * (/home/system/.rice) and init replaces the session.
 */
#include "cu.h"
#include <stdlib.h>
#include <string.h>
#include "../ui/ui.h"

#define MAX_RICES 16

static int list_rices(emuru_entry *out, int capacity) {
    long n = emuru_namespace_list(emuru_root_namespace(), "/system/rices", out, capacity);
    int count = 0;
    for (long i = 0; i < n; ++i)
        if (out[i].kind == EMURU_ENTRY_DIRECTORY) out[count++] = out[i];
    return count;
}

static int request(const char *name) {
    /* init names the session in RICE. Without 3D graphics the kernel starts
     * only the text console, and nobody would answer the request. */
    if (!getenv("RICE")) {
        cu_error("desktop", "this machine has no 3D graphics Emuru can drive, so there is only the text console");
        return 1;
    }
    if (ui_rice_request(name) < 0) {
        cu_error("desktop", "cannot write the session request (needs files-write)");
        return 1;
    }
    if (!strcmp(name, "tty")) printf("returning to the tty\n");
    else printf("starting %s\n", name);
    return 0;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: desktop [start [NAME] | stop]\n")) return 0;
    emuru_entry rices[MAX_RICES];
    int count = list_rices(rices, MAX_RICES);
    if (argc < 2) {
        char current[48] = "tty";
        ui_rice_requested(current, sizeof(current));
        printf("session: %s\n", current);
        printf("desktops:");
        for (int i = 0; i < count; ++i) printf(" %s", rices[i].name);
        printf("\n");
        return 0;
    }
    if (!strcmp(argv[1], "stop")) return request("tty");
    const char *name = argv[1];
    if (!strcmp(argv[1], "switch") || !strcmp(argv[1], "start")) {
        static char first[48];
        if (argc < 3) {
            FILE *f = fopen("/system/rice/default", "r");
            if (f) { if (fgets(first, sizeof(first), f)) first[strcspn(first, "\r\n")] = 0; fclose(f); }
        }
        name = argc < 3 ? first : argv[2];
    }
    if (!strcmp(name, "tty")) return request("tty");
    for (int i = 0; i < count; ++i)
        if (!strcmp(rices[i].name, name)) return request(name);
    cu_error("desktop", "no desktop named '%s'", name);
    printf("desktops:");
    for (int i = 0; i < count; ++i) printf(" %s", rices[i].name);
    printf("\n");
    return 1;
}

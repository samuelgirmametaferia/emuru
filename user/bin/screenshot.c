/* screenshot - ask the desktop for a picture of the screen.
 *
 *   screenshot          saves ~/Pictures/screenshot-YYYYMMDD-HHMMSS.ppm
 *   screenshot --open   ... and opens it in Photos
 *
 * A program cannot read the screen: only the desktop owns the display. This
 * command leaves a request the desktop picks up, then waits (up to 5 s) for
 * the picture to appear. Print Screen does the same from the keyboard.
 */
#include "cu.h"
#include <stdlib.h>
#include <string.h>
#include "../ui/desk.h"

static int newest(char *out, size_t size) {
    cu_entry *entries;
    int n = cu_list("/home/system/Pictures", &entries);
    out[0] = 0;
    for (int i = 0; i < n; ++i)
        if (!strncmp(entries[i].name, "screenshot-", 11) && strcmp(entries[i].name, out) > 0)
            snprintf(out, size, "%s", entries[i].name);
    if (n > 0) free(entries);
    return out[0] != 0;
}

int main(int argc, char **argv) {
    static const char usage[] = "usage: screenshot [--open]\n";
    if (cu_help(argc, argv, usage)) return 0;
    int open = argc > 1 && !strcmp(argv[1], "--open");
    char before[128], after[128];
    newest(before, sizeof(before));
    if (cu_write_file(DESK_CAPTURE_REQUEST, "1", 1, 0) < 0) {
        cu_error("screenshot", "cannot leave a request for the desktop (%s)", cu_reason());
        return 1;
    }
    /* Distinct second-resolution names: wait a moment if one was just taken. */
    for (int tries = 0; tries < 50; ++tries) {
        emuru_sleep_us(100000);
        if (newest(after, sizeof(after)) && strcmp(after, before)) {
            char path[200];
            snprintf(path, sizeof(path), "/home/system/Pictures/%s", after);
            printf("%s\n", path);
            if (open) {
                emuru_process p;
                if (desk_open_file(path, &p) >= 0) emuru_object_close(p.output.token);
            }
            return 0;
        }
    }
    cu_error("screenshot", "no desktop answered (is one running, and unlocked?)");
    return 1;
}

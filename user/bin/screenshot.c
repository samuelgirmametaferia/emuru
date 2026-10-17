/* screenshot - ask the desktop for a picture of the screen.
 *
 *   screenshot          saves ~/Pictures/screenshot-YYYYMMDD-HHMMSS.ppm
 *   screenshot --open   ... and opens it in Photos
 *
 * A program cannot read the screen: only the desktop owns the display. This
 * command leaves a request the desktop picks up, then waits (up to 5 s) for
 * the desktop to say where it saved the picture (in the desktop user's
 * Pictures). Print Screen does the same from the keyboard.
 */
#include "cu.h"
#include <stdlib.h>
#include <string.h>
#include "../ui/desk.h"

int main(int argc, char **argv) {
    static const char usage[] = "usage: screenshot [--open]\n";
    if (cu_help(argc, argv, usage)) return 0;
    int open = argc > 1 && !strcmp(argv[1], "--open");
    cu_remove(DESK_CAPTURE_DONE);
    if (cu_write_file(DESK_CAPTURE_REQUEST, "1", 1, 0) < 0) {
        cu_error("screenshot", "cannot leave a request for the desktop (%s)", cu_reason());
        return 1;
    }
    for (int tries = 0; tries < 50; ++tries) {
        emuru_sleep_us(100000);
        size_t length = 0;
        char *path = cu_read_file(DESK_CAPTURE_DONE, &length);
        if (!path || !length) { free(path); continue; }
        printf("%s\n", path);
        if (open) {
            emuru_process p;
            if (desk_open_file(path, &p) >= 0) emuru_object_close(p.output.token);
        }
        free(path);
        return 0;
    }
    cu_error("screenshot", "no desktop answered (is one running, and unlocked?)");
    return 1;
}

/* notify - show a notification on the desktop.
 *
 *   notify TITLE [BODY...]     e.g.  notify "Build done" "0 errors"
 *
 * Every rice shows it as a toast; several in a row are shown one after
 * another. Useful at the end of a long job:  fsck && notify "fsck" "clean"
 */
#include "cu.h"
#include <string.h>
#include "../ui/ui.h"

int main(int argc, char **argv) {
    static const char usage[] = "usage: notify TITLE [BODY...]\n";
    if (cu_help(argc, argv, usage)) return 0;
    if (argc < 2) { fputs(usage, stderr); return 2; }
    char body[256] = "";
    for (int i = 2; i < argc; ++i) {
        if (body[0]) strncat(body, " ", sizeof(body) - strlen(body) - 1);
        strncat(body, argv[i], sizeof(body) - strlen(body) - 1);
    }
    if (ui_notify("shell", argv[1], body) < 0) {
        cu_error("notify", "cannot post (needs the files-write grant)");
        return 1;
    }
    return 0;
}

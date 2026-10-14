/* power - shut down or restart the machine through the ark broker.
 *
 *   power off | power reboot
 *
 * Policy power.*: the owner's own session; anyone else needs the owner to
 * elevate. Agents never can. */
#include "cu.h"
#include <string.h>
#include <emuru/ark.h>
#include <emuru/bootstrap.h>

int main(int argc, char **argv) {
    static const char usage[] = "usage: power off|reboot\n";
    if (cu_help(argc, argv, usage)) return 0;
    if (argc != 2 || (strcmp(argv[1], "off") && strcmp(argv[1], "reboot") && strcmp(argv[1], "restart"))) {
        fputs(usage, stderr);
        return 2;
    }
    if (!emuru_env()->ark) { cu_error("power", "no ark capability: run from a shell"); return 126; }
    char reply[256];
    long r = emuru_ark_simple(ARK_POWER, strcmp(argv[1], "off") ? 2 : 1, 0, 0, reply, sizeof(reply));
    if (r < 0) { cu_error("power", "%s", reply); return 1; }
    return 0;
}

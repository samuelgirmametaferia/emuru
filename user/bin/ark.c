/* ark - talk to the authority broker.
 *
 *   ark inspect process 12     what a process holds
 *   ark terminate 12           end a process you contain
 *   ark help                   list named operations
 *
 * The broker decides; this tool only carries the request and prints the
 * decision. It runs only when the shell granted the ark capability. */
#include "cu.h"
#include <string.h>
#include <emuru/bootstrap.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: ark OPERATION [arguments...]\n  try: ark help\n")) return 0;
    if (!emuru_env()->ark) { cu_error("ark", "no authority broker capability was granted to this process"); return 126; }
    char request[400] = "";
    for (int i = 1; i < argc; ++i) {
        if (i > 1) emuru_strlcat(request, " ", sizeof(request));
        emuru_strlcat(request, argv[i], sizeof(request));
    }
    if (!request[0]) emuru_strlcpy(request, "help", sizeof(request));
    char reply[1024];
    long n = emuru_ark(request, reply, sizeof(reply));
    if (n < 0) { cu_error("ark", "request refused by the kernel (%ld)", n); return 1; }
    puts(reply);
    return strstr(reply, "denied") ? 1 : 0;
}

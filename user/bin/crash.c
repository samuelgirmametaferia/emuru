/* crash - dereference a null pointer. The kernel must contain the fault to
 * this process and keep the system running; used by the fault-isolation test. */
#include <stdio.h>

int main(void) {
    volatile int *p = (volatile int *)0;
    puts("crash: about to fault");
    fflush(stdout);
    return *p;
}

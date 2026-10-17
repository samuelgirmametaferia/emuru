/* Minimal standalone Rayleigh driver probe.
 *
 * This is intentionally compiled without libc or kernel headers. The only
 * ABI surface is the checked Emuru driver-kit import. Real hardware drivers
 * will replace this probe while keeping the same filesystem/package boundary.
 */
extern int emuru_submit(unsigned pointer);

__attribute__((export_name("driver_main")))
int driver_main(void) {
    /* A zero pointer is a deliberate no-op probe: the kit must reject it
     * (EINVAL, -22) before touching hardware. 0 = the boundary held;
     * 1 = the kit accepted a request it should have refused. */
    return emuru_submit(0) == -22 ? 0 : 1;
}

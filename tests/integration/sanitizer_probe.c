/* sanitizer_probe.c — calls a runtime entry point that writes one byte past a
 * runtime allocation. See run_sanitizer_probe.sh: the write is inside
 * libaruntime.a, so an AddressSanitizer report proves the runtime itself is
 * instrumented. */
#include <stdio.h>

void a_san_probe_oob_write(void);

int main(void) {
    a_san_probe_oob_write();
    /* Reached only when the runtime is uninstrumented. */
    printf("PROBE NOT INSTRUMENTED\n");
    return 0;
}

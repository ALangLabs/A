/* sanitizer_probe.c — proof target for the ASan/UBSan CI job.
 *
 * The write below happens inside libaruntime.a, so a sanitizer report proves
 * that the *runtime* is instrumented. Before this file existed,
 * cmake/aruntime.cmake compiled the runtime with a bare `-O3 -w …` command
 * line: the CI `sanitizers` job passed -fsanitize=… only through
 * CMAKE_CXX_FLAGS, so the C++ frontend was instrumented and every runtime bug
 * (the whole allocator/GC surface this project is about) was invisible to it.
 *
 * Compiled only when the configure mirrored -fsanitize=… onto the runtime TU
 * flags (see ASTRA_RT_SAN_FLAGS in cmake/aruntime.cmake); in a Release build
 * this translation unit is empty. The probe is called by
 * tests/integration/run_sanitizer_probe.sh, which asserts a non-zero exit and
 * an "AddressSanitizer" report — a probe that exits 0 means the runtime
 * escaped instrumentation.
 */
#if defined(A_RUNTIME_SAN_PROBE)

#include "a_runtime_internal.h"

void a_san_probe_oob_write(void) {
    char *p = (char *)xmalloc(16);
    p[16] = 1;      /* one past the end: ASan must report this */
    a_gc_free(p);   /* unreachable when the probe works */
}

#else

typedef int a_san_probe_disabled_t;  /* keep the TU non-empty */

#endif

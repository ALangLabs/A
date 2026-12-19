/* C companion for the A `extern fn` test.
 *
 * Build with the same ABI clang gives A's generated code: flat scalars only
 * (i64 / double / _Bool). Nothing here may allocate through A's runtime or
 * hold an A value past the call — that is exactly the restriction the scalar
 * C ABI step imposes, and the reason it is safe with A's GC.
 */
#include <stdint.h>

int64_t cabi_add(int64_t a, int64_t b) { return a + b; }

int64_t cabi_scale_int(int64_t x, int64_t factor) { return x * factor; }

double cabi_scale(double x) { return x * 2.5; }

double cabi_mix(int64_t x, double y) { return (double)x + y; }

_Bool cabi_is_positive(int64_t x) { return x > 0; }

int64_t cabi_calls_left;  /* proves a void extern mutates C state */

void cabi_bump(int64_t by) { cabi_calls_left += by; }

int64_t cabi_read_bumps(void) { return cabi_calls_left; }

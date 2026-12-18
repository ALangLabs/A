/* Shared timing helpers for the C reference benchmarks.
 *
 * The sink macros force the timed result to a register without emitting an
 * instruction, so clang cannot delete or hoist a timed region (fib(30) folds
 * to a constant otherwise). Each rep also starts from a rep-dependent value,
 * matching the A source, so no rep can be CSE'd against another. */
#ifndef A_BENCH_H
#define A_BENCH_H
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static inline double bench_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

#define BENCH_SINK_I(v) __asm__ __volatile__("" : : "r"(v) : "memory")
#define BENCH_SINK_F(v) __asm__ __volatile__("" : : "x"(v) : "memory")

#define BENCH_REPS 3
#define BENCH_BEST_INIT 1e18

#endif

#include "bench.h"

static int64_t fib(int64_t n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

static int64_t sum_to(int64_t n) {
    int64_t s = 0;
    for (int64_t i = 0; i < n; i++) s += i;
    return s;
}

int main(void) {
    /* volatile so clang cannot constant-fold fib(30) to 832040 */
    volatile int64_t fn = 30;
    double t0 = bench_now_ms();
    int64_t v = fib(fn);
    BENCH_SINK_I(v);
    double t1 = bench_now_ms();
    printf("RESULT call_heavy %.3f\n", t1 - t0);
    printf("CHECK call_heavy %lld\n", (long long)v);

    const int64_t NB = 3000000;
    volatile int64_t sn = 4;
    int64_t w = 0;
    double t2 = bench_now_ms();
    for (int64_t i = 0; i < NB; i++) w += sum_to(sn);
    BENCH_SINK_I(w);
    double t3 = bench_now_ms();
    printf("RESULT call_many %.3f\n", t3 - t2);
    printf("CHECK call_many %lld\n", (long long)w);
    return 0;
}

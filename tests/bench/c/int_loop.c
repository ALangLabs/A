#include "bench.h"

int main(void) {
    const int64_t N = 30000000;
    int64_t s = 0;
    double t0 = bench_now_ms();
    for (int64_t i = 0; i < N; i++) s = (s * 31 + i) % 1000000007;
    BENCH_SINK_I(s);
    double t1 = bench_now_ms();
    printf("RESULT int_loop %.3f\n", t1 - t0);
    printf("CHECK int_loop %lld\n", (long long)s);
    return 0;
}

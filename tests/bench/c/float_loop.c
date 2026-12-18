#include "bench.h"

int main(void) {
    const int64_t N = 30000000;
    double x = 1.0;
    double t0 = bench_now_ms();
    for (int64_t i = 0; i < N; i++) x = x * 1.000001 + 0.5;
    BENCH_SINK_F(x);
    double t1 = bench_now_ms();
    printf("RESULT float_loop %.3f\n", t1 - t0);
    printf("CHECK float_loop %.10f\n", x);
    return 0;
}

#include "bench.h"

int main(void) {
    const int64_t N = 4000000;
    double *arr = (double *)malloc((size_t)N * sizeof(double));
    if (!arr) return 1;

    double t0 = bench_now_ms();
    for (int64_t i = 0; i < N; i++) arr[i] = (double)i * 0.5;
    BENCH_SINK_F(arr[N - 1]);
    double t1 = bench_now_ms();

    double s = 0.0;
    double t2 = bench_now_ms();
    for (int64_t i = 0; i < N; i++) s += arr[i];
    BENCH_SINK_F(s);
    double t3 = bench_now_ms();

    printf("RESULT arr_fill %.3f\n", t1 - t0);
    printf("RESULT arr_read %.3f\n", t3 - t2);
    printf("CHECK arr %.10f\n", s);
    free(arr);
    return 0;
}

#include "bench.h"

int main(void) {
    const int64_t N = 4000000;
    int64_t *arr = (int64_t *)malloc((size_t)N * sizeof(int64_t));
    if (!arr) return 1;

    double t0 = bench_now_ms();
    for (int64_t i = 0; i < N; i++) arr[i] = i * 3 - 7;
    BENCH_SINK_I(arr[N - 1]);
    double t1 = bench_now_ms();

    int64_t s = 0;
    double t2 = bench_now_ms();
    for (int64_t i = 0; i < N; i++) s += arr[i];
    BENCH_SINK_I(s);
    double t3 = bench_now_ms();

    printf("RESULT iarr_fill %.3f\n", t1 - t0);
    printf("RESULT iarr_read %.3f\n", t3 - t2);
    printf("CHECK iarr %lld\n", (long long)s);
    free(arr);
    return 0;
}

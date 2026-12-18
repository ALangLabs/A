#include "bench.h"

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

int main(void) {
    const int64_t N = 500000;
    int64_t *xs = (int64_t *)malloc((size_t)N * sizeof(int64_t));
    int64_t xk = 12345;
    for (int64_t i = 0; i < N; i++) {
        xk = (xk * 1103515245 + 12345) % 2147483648LL;
        xs[i] = xk;
    }
    double t0 = bench_now_ms();
    qsort(xs, (size_t)N, sizeof(int64_t), cmp_i64);
    BENCH_SINK_I(xs[N / 2]);
    double t1 = bench_now_ms();
    printf("RESULT sort_ints %.3f\n", t1 - t0);
    printf("CHECK sort_ints %lld %lld %lld\n", (long long)xs[0], (long long)xs[N - 1],
           (long long)xs[N / 2]);
    free(xs);
    return 0;
}

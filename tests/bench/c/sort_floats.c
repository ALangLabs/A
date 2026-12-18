#include "bench.h"

static int cmp_f64(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(void) {
    const int64_t N = 400000;
    double *xs = (double *)malloc((size_t)N * sizeof(double));
    int64_t xk = 12345;
    for (int64_t i = 0; i < N; i++) {
        xk = (xk * 1103515245 + 12345) % 2147483648LL;
        xs[i] = (double)xk * 0.000001;
    }
    double t0 = bench_now_ms();
    qsort(xs, (size_t)N, sizeof(double), cmp_f64);
    BENCH_SINK_F(xs[N / 2]);
    double t1 = bench_now_ms();
    printf("RESULT sort_floats %.3f\n", t1 - t0);
    printf("CHECK sort_floats %.10f %.10f\n", xs[0], xs[N - 1]);
    free(xs);
    return 0;
}

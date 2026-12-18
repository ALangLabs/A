#include "bench.h"

int main(void) {
    const int n = 256;
    const int nn = n * n;
    double *a = (double *)malloc((size_t)nn * sizeof(double));
    double *b = (double *)malloc((size_t)nn * sizeof(double));
    double *c = (double *)malloc((size_t)nn * sizeof(double));
    for (int i = 0; i < nn; i++) {
        a[i] = (double)(i % 17) * 0.25;
        b[i] = (double)(i % 13) * 0.5;
    }
    double t0 = bench_now_ms();
    for (int i = 0; i < n; i++) {
        int ib = i * n;
        for (int j = 0; j < n; j++) {
            double s = 0.0;
            for (int k = 0; k < n; k++) s += a[ib + k] * b[k * n + j];
            c[ib + j] = s;
        }
    }
    BENCH_SINK_F(c[nn / 2]);
    double t1 = bench_now_ms();
    printf("RESULT matmul_flat %.3f\n", t1 - t0);
    printf("CHECK matmul_flat %.10f %.10f %.10f\n", c[0], c[nn - 1], c[nn / 2]);
    free(a); free(b); free(c);
    return 0;
}

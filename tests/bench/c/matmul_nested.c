#include "bench.h"

int main(void) {
    const int n = 128;
    double **a = (double **)malloc((size_t)n * sizeof(double *));
    double **b = (double **)malloc((size_t)n * sizeof(double *));
    double **c = (double **)malloc((size_t)n * sizeof(double *));
    for (int i = 0; i < n; i++) {
        a[i] = (double *)malloc((size_t)n * sizeof(double));
        b[i] = (double *)malloc((size_t)n * sizeof(double));
        c[i] = (double *)malloc((size_t)n * sizeof(double));
        for (int j = 0; j < n; j++) {
            a[i][j] = (double)(i + j) * 0.25;
            b[i][j] = (double)i * 0.5 + (double)j * 0.125;
            c[i][j] = 0.0;
        }
    }
    double t0 = bench_now_ms();
    for (int i = 0; i < n; i++) {
        double *ai = a[i];
        double *ci = c[i];
        for (int j = 0; j < n; j++) {
            double s = 0.0;
            for (int k = 0; k < n; k++) s += ai[k] * b[k][j];
            ci[j] = s;
        }
    }
    BENCH_SINK_F(c[n / 2][n / 2]);
    double t1 = bench_now_ms();
    printf("RESULT matmul_nested %.3f\n", t1 - t0);
    printf("CHECK matmul_nested %.10f %.10f %.10f\n", c[0][0], c[n - 1][n - 1],
           c[n / 2][n / 2]);
    return 0;
}

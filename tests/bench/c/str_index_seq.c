#include "bench.h"

/* 4 sequential passes over a 384 KB buffer. */
int main(void) {
    const int64_t N = 12000;
    const char *chunk = "0123456789abcdef0123456789abcdef";
    size_t n = (size_t)N * 32;
    char *s = (char *)malloc(n + 1);
    for (int64_t i = 0; i < N; i++) memcpy(s + i * 32, chunk, 32);
    s[n] = 0;
    double t0 = bench_now_ms();
    long long hits = 0;
    for (int rep = 0; rep < 4; rep++)
        for (size_t i = 0; i < n; i++)
            if (s[i] == s[0]) hits++;
    double t1 = bench_now_ms();
    printf("RESULT str_index_seq %.3f\n", t1 - t0);
    printf("CHECK str_index_seq %lld %zu\n", hits, n);
    free(s);
    return 0;
}

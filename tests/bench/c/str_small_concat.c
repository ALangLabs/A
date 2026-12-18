#include "bench.h"

/* Build "ab<i%10>" 400k times and read its length. */
int main(void) {
    const int64_t N = 400000;
    double t0 = bench_now_ms();
    long long hits = 0;
    for (int64_t i = 0; i < N; i++) {
        char buf[8];
        int w = snprintf(buf, sizeof buf, "ab%lld", (long long)(i % 10));
        hits += w;
    }
    double t1 = bench_now_ms();
    printf("RESULT str_small_concat %.3f\n", t1 - t0);
    printf("CHECK str_small_concat %lld\n", hits);
    return 0;
}

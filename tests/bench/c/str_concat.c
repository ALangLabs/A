#include "bench.h"

/* Grow one string by appending a 32-byte chunk 12000 times (exact-size realloc). */
int main(void) {
    const int64_t N = 12000;
    const char *chunk = "0123456789abcdef0123456789abcdef";
    size_t len = 0;
    char *s = (char *)malloc(1);
    s[0] = 0;
    double t0 = bench_now_ms();
    for (int64_t i = 0; i < N; i++) {
        s = (char *)realloc(s, len + 33);
        memcpy(s + len, chunk, 32);
        len += 32;
        s[len] = 0;
    }
    BENCH_SINK_I((long long)len);
    double t1 = bench_now_ms();
    printf("RESULT str_concat %.3f\n", t1 - t0);
    printf("CHECK str_concat %zu\n", len);
    free(s);
    return 0;
}

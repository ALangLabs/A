#include "bench.h"

/* Append a 32-byte chunk and read the length back, 12000 times. */
int main(void) {
    const int64_t N = 12000;
    const char *chunk = "0123456789abcdef0123456789abcdef";
    size_t len = 0;
    char *s = (char *)malloc(1);
    s[0] = 0;
    long long hits = 0;
    double t0 = bench_now_ms();
    for (int64_t i = 0; i < N; i++) {
        s = (char *)realloc(s, len + 33);
        memcpy(s + len, chunk, 32);
        len += 32;
        s[len] = 0;
        hits += (long long)(len % 3);
    }
    double t1 = bench_now_ms();
    printf("RESULT rope_interleaved %.3f\n", t1 - t0);
    printf("CHECK rope_interleaved %lld\n", hits);
    free(s);
    return 0;
}

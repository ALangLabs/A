#include <cstdio>
int main() {
    const long long n = 50000000LL, m = 1000000007LL;
    long long s = 0;
    for (long long i = 0; i < n; i++) s = (s * 3 + i) % m;
    printf("%lld\n", s);
}

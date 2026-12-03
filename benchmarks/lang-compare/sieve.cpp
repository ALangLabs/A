#include <cstdio>
#include <vector>
int main() {
    const int n = 5000000;
    std::vector<char> sieve(n + 1, 1);
    sieve[0] = sieve[1] = 0;
    for (long long p = 2; p * p <= n; p++) {
        if (sieve[p]) {
            for (long long q = p * p; q <= n; q += p) sieve[q] = 0;
        }
    }
    long long count = 0;
    for (int i = 0; i <= n; i++) count += sieve[i];
    printf("%lld\n", count);
}

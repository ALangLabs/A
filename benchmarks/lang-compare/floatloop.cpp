#include <cstdio>
int main() {
    const long long n = 20000000LL;
    double acc = 0.5;
    for (long long i = 0; i < n; i++) {
        acc = acc * 1.0000001 + 0.25;
        if (acc > 1e12) acc -= 1e12;
    }
    printf("%.10f\n", acc);
}

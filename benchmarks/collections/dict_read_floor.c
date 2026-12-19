/* Runtime floor for `a`'s map read, measured without the emitter in the way:
   a plain C loop calling the same runtime entry the emitted code calls
   (a_dict_at), with pre-boxed keys, against an int-keyed and a str-keyed map.

   Build (from the repo root, after a build):
     clang -O2 -o /tmp/dict_read_floor benchmarks/collections/dict_read_floor.c \
       -Ibuild/astralib build/astralib/libaruntime.a -lm -lpthread
     /tmp/dict_read_floor

   The numbers it prints are the "runtime floor" column of
   docs/dict-read-floor.md. Measured on the map-read work (CAPY-12/S8): an
   int-keyed 1025-entry map costs ~20-21 ns/get through this entry, while the
   same open-addressing lookup, written inline in C, costs ~6-7 ns — the gap is
   the entry's per-get call boundary plus its two dependent loads, which is
   what docs/dict-read-floor.md proposes to remove. */
#include <stdio.h>
#include <time.h>
#include <string.h>
#include "a_runtime.h"

extern aval a_dict_at(aval d, aval k);

static double now_ms(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

#define N 1024
#define ROUNDS 4000

static aval int_keys[N];
static aval str_keys[N];
static aval str_d, int_d;

static double bench(aval d, aval* keys) {
  double best = 1e18;
  int64_t sink = 0;
  for (int rep = 0; rep < 7; rep++) {
    double t0 = now_ms();
    int64_t s = 0;
    for (int r = 0; r < ROUNDS; r++)
      for (int j = 0; j < N; j++)
        s = s + a_int_val(a_dict_at(d, keys[j]));
    double t1 = now_ms();
    if (t1 - t0 < best) best = t1 - t0;
    sink += s;
  }
  if (sink == 42) printf("x");
  return best * 1e6 / ((double)ROUNDS * N);
}

int main(void) {
  a_runtime_init();
  int_d = a_dict_new();
  str_d = a_dict_new();
  for (int64_t j = 0; j < N + 1; j++) {
    int_keys[j < N ? j : 0] = a_mkint(j);
    (void)a_dict_set(int_d, a_mkint(j), a_mkint(j + 1));
  }
  for (int64_t j = 0; j < N + 1; j++) {
    char buf[32];
    snprintf(buf, sizeof buf, "key-%04lld", (long long)j);
    aval k = a_str_new(buf, (int64_t)strlen(buf));
    if (j < N) str_keys[j] = k;
    (void)a_dict_set(str_d, k, a_mkint(j + 1));
  }
  printf("int keys: %.2f ns/get\n", bench(int_d, int_keys));
  printf("str keys: %.2f ns/get\n", bench(str_d, str_keys));
  printf("int keys: %.2f ns/get\n", bench(int_d, int_keys));
  printf("str keys: %.2f ns/get\n", bench(str_d, str_keys));
  return 0;
}

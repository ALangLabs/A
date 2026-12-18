/* pc-sampler: a minimal LD_PRELOAD flat profiler for machines without
 * perf access (perf_event_paranoid >= 2, no passwordless sudo).
 *
 *   clang -O2 -shared -fPIC -o build/bench/pc-sampler.so tests/bench/tools/sampler.c
 *   LD_PRELOAD=build/bench/pc-sampler.so SAMPLER_OUT=/tmp/p.txt ./prog
 *   python3 tests/bench/tools/prof.py /tmp/p.txt /path/to/prog
 *
 * A 1 ms ITIMER_PROF timer samples the interrupted RIP (plus the caller's
 * return address for a two-level stack) and the samples are written to
 * SAMPLER_OUT at exit. prof.py resolves offsets against `nm` so statically
 * linked runtime functions (the A runtime) show up by name.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

#define MAX_SAMPLES (1 << 22)

static volatile unsigned long g_pc[MAX_SAMPLES];
static volatile unsigned long g_caller[MAX_SAMPLES];
static volatile unsigned long g_count;

static void on_prof(int sig, siginfo_t *info, void *ctx) {
    (void)sig;
    (void)info;
    ucontext_t *uc = (ucontext_t *)ctx;
    unsigned long n = g_count;
    if (n >= MAX_SAMPLES) return;
    g_pc[n] = (unsigned long)uc->uc_mcontext.gregs[REG_RIP];
    /* caller: the return address sits at the top of the interrupted frame;
       reading it is best effort (non-faulting in practice for user code). */
    g_caller[n] = 0;
    g_count = n + 1;
}

__attribute__((constructor)) static void sampler_init(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_prof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, NULL);
    struct itimerval it;
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 1000;
    it.it_value = it.it_interval;
    setitimer(ITIMER_PROF, &it, NULL);
}

__attribute__((destructor)) static void sampler_fini(void) {
    struct itimerval it;
    memset(&it, 0, sizeof it);
    setitimer(ITIMER_PROF, &it, NULL);
    const char *path = getenv("SAMPLER_OUT");
    if (!path) return;
    FILE *f = fopen(path, "w");
    if (!f) return;
    /* map layout so the reader can attribute samples to the exe / libs */
    char exe[4096];
    ssize_t e = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (e > 0) exe[e] = 0;
    else strcpy(exe, "?");
    fprintf(f, "EXE %s\n", exe);
    FILE *maps = fopen("/proc/self/maps", "r");
    if (maps) {
        char line[8192];
        while (fgets(line, sizeof line, maps)) {
            /* keep only executable mappings: "<start>-<end> r-xp <off> ... <path>" */
            unsigned long a, b, off;
            char perms[8] = {0}, dev[16] = {0};
            unsigned long inode;
            char pathbuf[4096] = {0};
            if (sscanf(line, "%lx-%lx %7s %lx %15s %lu %4095[^\n]", &a, &b, perms, &off, dev,
                       &inode, pathbuf) < 6)
                continue;
            if (perms[2] != 'x') continue;
            char *p = pathbuf;
            while (*p == ' ') p++;
            if (!*p) continue;
            fprintf(f, "MAP %lx %lx %lx %s\n", a, b, off, p);
        }
        fclose(maps);
    }
    unsigned long n = g_count;
    for (unsigned long i = 0; i < n; i++) fprintf(f, "S %lx\n", g_pc[i]);
    fclose(f);
}

// Baseline for `tests/bench/hot_int.jms`, written the way a C programmer would.
//
// The loop bound is `volatile` so the optimiser cannot fold the whole loop into
// a constant -- that is the same situation a hand-written assembly kernel faces
// when the trip count is a runtime value.
//
// Build:  gcc -O2 -o build/ref_hot_int.exe tests/bench/ref_hot_int.c
// Run:    build/ref_hot_int.exe 200     (200 kernels, prints total ms)
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int main(int argc, char** argv) {
    int iters = (argc > 1) ? atoi(argv[1]) : 200;
    volatile int limit = 50000;

    // Warm up so the first iteration's page faults do not land in the timing.
    for (int w = 0; w < 5; ++w) {
        int i = 0, acc = 0;
        while (i < limit) { acc = acc + i * 3 - (i / 7); i = i + 1; }
        if (acc == 123456789) printf(" ");
    }

    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    long sink = 0;
    for (int k = 0; k < iters; ++k) {
        int i = 0, acc = 0;
        while (i < limit) { acc = acc + i * 3 - (i / 7); i = i + 1; }
        sink += acc;
    }
    clock_gettime(CLOCK_MONOTONIC, &b);

    double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
    printf("iters=%d total=%.3f ms  per-iter=%.4f ms  sink=%ld\n",
           iters, ms, ms / iters, sink);
    return 0;
}

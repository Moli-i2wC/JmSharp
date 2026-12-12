// Calibration workload for the DIVISION-carrying kernels (arith).
//
// calib.c is a branch-free LCG: pure ALU, no division. That is the wrong proxy
// for `arith`, whose inner loop is dominated by `i / 7` -- a 64-bit IDIV, 20-40
// cycles and NOTICEABLY frequency-sensitive. Normalising an integer-division
// kernel with a multiplier-only calibration leaves a 20-60% spread (measured:
// arith read 19.6%..67.7% across four rounds).
//
// This one carries the same division, so it tracks the same machine state.
//
// Build: gcc -O2 -o build/calib_div.exe tests/bench/calib_div.c
// Run:   build/calib_div.exe 5
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define SPINS 2000000

int main(int argc, char** argv) {
    const int iters = (argc > 1) ? atoi(argv[1]) : 5;
    volatile long long seven = 7;

    long long acc = 0;
    for (int i = 0; i < SPINS; ++i) acc += i / seven;

    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int k = 0; k < iters; ++k) {
        long long local = 0;
        for (long long i = 0; i < SPINS; ++i) local = local + i * 3 - (i / seven);
        acc += local;
    }
    clock_gettime(CLOCK_MONOTONIC, &b);

    const double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
    printf("calib total=%.3f ms per-iter=%.4f ms sink=%lld\n",
           ms, ms / iters, acc);
    return 0;
}

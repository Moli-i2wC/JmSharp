// Calibration workload for tests/bench/compare.py.
//
// A branch-free LCG: pure ALU, no memory traffic, no division. Its runtime is
// therefore a clean proxy for "how fast is this machine right now". compare.py
// measures it alongside the real kernel and normalises by it, so the reported
// ratio survives background load that would otherwise swing the wall clock by
// several times.
//
// Build: gcc -O2 -o build/calib.exe tests/bench/calib.c
// Run:   build/calib.exe 5      (prints total ms and per-iter ms)
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define SPINS 2000000

int main(int argc, char** argv) {
    const int iters = (argc > 1) ? atoi(argv[1]) : 5;

    // Warm up the code path so the first iteration's page faults stay out.
    unsigned long long acc = 1;
    for (int i = 0; i < SPINS; ++i)
        acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;

    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int k = 0; k < iters; ++k)
        for (int i = 0; i < SPINS; ++i)
            acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
    clock_gettime(CLOCK_MONOTONIC, &b);

    const double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
    printf("calib total=%.3f ms per-iter=%.4f ms sink=%llu\n",
           ms, ms / iters, acc);
    return 0;
}

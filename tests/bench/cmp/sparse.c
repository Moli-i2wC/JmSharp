#include "timer.h"
static long a[4096];
int run(void) {
    for (long i = 0; i < 4096; ++i) a[i] = i * 7;
    long long seed = 7; long long j = 0, acc = 0;
    while (j < 300000) {
        seed = (seed * 1103515245 + 12345) % 2147483647;
        acc = acc + a[seed % 4096];
        j = j + 1;
    }
    return (int)(acc % 65536);
}
int main(int argc, char** argv) {
    int iters = argc > 1 ? atoi(argv[1]) : 5;
    run(); run();
    double a2 = now_ms(); long sink = 0;
    for (int k = 0; k < iters; ++k) sink += run();
    printf("%.3f %ld\n", (now_ms() - a2) / iters, sink);
    return 0;
}

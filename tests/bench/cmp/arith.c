#include "timer.h"
int run(void) {
    long i = 0, acc = 0;
    while (i < 2000000) { acc = acc + i * 3 - (i / 7); i = i + 1; }
    return (int)(acc % 65536);
}
int main(int argc, char** argv) {
    int iters = argc > 1 ? atoi(argv[1]) : 5;
    run(); run();
    double a = now_ms(); long sink = 0;
    for (int k = 0; k < iters; ++k) sink += run();
    printf("%.3f %ld\n", (now_ms() - a) / iters, sink);
    return 0;
}

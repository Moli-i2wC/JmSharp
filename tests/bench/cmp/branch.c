#include "timer.h"
int run(void) {
    long long seed = 12345; long long i = 0, acc = 0;
    while (i < 300000) {
        seed = (seed * 1103515245 + 12345) % 2147483647;
        long long r = seed % 8;
        if (r == 0) acc += 1;
        else if (r == 1) acc += 3;
        else if (r == 2) acc += 5;
        else if (r == 3) acc += 7;
        else if (r == 4) acc -= 1;
        else if (r == 5) acc -= 3;
        else if (r == 6) acc -= 9;
        else acc -= 5;
        i = i + 1;
    }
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

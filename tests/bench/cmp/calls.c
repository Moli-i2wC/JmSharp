#include "timer.h"
long fib(long n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
int main(int argc, char** argv) {
    int iters = argc > 1 ? atoi(argv[1]) : 5;
    fib(24); fib(24);
    double a = now_ms(); long sink = 0;
    for (int k = 0; k < iters; ++k) sink += fib(24);
    printf("%.3f %ld\n", (now_ms() - a) / iters, sink);
    return 0;
}

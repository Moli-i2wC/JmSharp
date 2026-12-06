// Hand-written x86-64 baseline for the `hot_int` kernel, plus its own timer.
//
// The JMS side is measured with `jms bench` (image loaded once, N executions).
// This program does the same loop in assembly so the 84.69% target has a real
// number behind it instead of an aspiration.
//
// Kernel (identical to tests/bench/hot_int.jms):
//     i = 0; acc = 0;
//     while (i < 50000) { acc = acc + i * 3 - (i / 7); i = i + 1; }
//
// The division uses `idiv`, which is SLOWER than the magic-multiply a compiler
// would emit. That bias is deliberate: it makes the baseline pessimistic, so
// the JMS ratio it produces is optimistic -- we never flatter ourselves.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

#if defined(__GNUC__) && (defined(__x86_64__) || defined(_M_X64))
#define HAVE_ASM 1
constexpr const char* kBaseline = "asm-idiv";
#else
#define HAVE_ASM 0
constexpr const char* kBaseline = "c-fallback";
#endif

long long hot_loop(long long n) {
#if HAVE_ASM
    long long acc = 0;
    __asm__ volatile(
        "xorq %%r8, %%r8\n\t"            // acc
        "xorq %%r9, %%r9\n\t"            // i
        "movq $7, %%r11\n\t"
        "1:\n\t"
        "cmpq %1, %%r9\n\t"              // i - n
        "jge 2f\n\t"
        "leaq (%%r9,%%r9,2), %%r10\n\t"  // r10 = i*3
        "addq %%r10, %%r8\n\t"           // acc += i*3
        "movq %%r9, %%rax\n\t"
        "xorq %%rdx, %%rdx\n\t"
        "idivq %%r11\n\t"                // rax = i / 7
        "subq %%rax, %%r8\n\t"           // acc -= i/7
        "incq %%r9\n\t"
        "jmp 1b\n\t"
        "2:\n\t"
        "movq %%r8, %0\n\t"
        : "=r"(acc)
        : "r"(n)
        : "rax", "rdx", "r8", "r9", "r10", "r11", "cc");
    return acc;
#else
    long long acc = 0;
    for (long long i = 0; i < n; ++i) acc += i * 3 - (i / 7);
    return acc;
#endif
}

}  // namespace

int main(int argc, char** argv) {
    const long long n = 50000;
    int iters = 7;
    if (argc > 1) iters = std::atoi(argv[1]);
    if (iters < 1) iters = 1;

    long long result = 0;
    for (int i = 0; i < 2; ++i) result = hot_loop(n);   // warm up

    std::vector<double> us;
    us.reserve(static_cast<size_t>(iters));
    for (int i = 0; i < iters; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        result = hot_loop(n);
        const auto t1 = std::chrono::steady_clock::now();
        us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    std::sort(us.begin(), us.end());
    const double p50 = us[us.size() / 2];
    const double p95 = us[std::min(us.size() - 1, (us.size() * 95) / 100)];
    std::printf("{\"baseline\":\"%s\",\"n\":%lld,\"iters\":%d,\"result\":%lld,"
                "\"min_us\":%.3f,\"p50_us\":%.3f,\"p95_us\":%.3f}\n",
                kBaseline, n, iters, result, us.front(), p50, p95);
    return 0;
}

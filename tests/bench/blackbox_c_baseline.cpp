// Direct-C baseline for tests/bench/bench_suites.py --suite=ffi-blackbox.
// Loads the SAME shared library as the JMS black-box path and calls mix_f64
// through a raw function pointer, with no JMS runtime, libffi or thunk.
// Prints one JSON line: cold_us / warm_us / phases_us / result.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

using Clock = std::chrono::steady_clock;

static void fail(const char* what, const char* detail = "") {
    std::printf("{\"suite\":\"ffi-blackbox-c\",\"error\":\"%s\",\"detail\":\"%s\"}\n",
                what, detail ? detail : "");
    std::exit(1);
}

int main(int argc, char** argv) {
    if (argc < 2) fail("missing library path");
    const int iters = argc > 2 ? std::atoi(argv[2]) : 6;
    if (iters < 2) fail("iters must be >= 2");

    using Fn = double (*)(double, double);
#ifdef _WIN32
    HMODULE lib = LoadLibraryA(argv[1]);
    if (!lib) fail("LoadLibrary failed", argv[1]);
    auto fn = reinterpret_cast<Fn>(GetProcAddress(lib, "mix_f64"));
    if (!fn) fail("GetProcAddress(mix_f64) failed");
#else
    void* lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) fail("dlopen failed", dlerror());
    auto fn = reinterpret_cast<Fn>(dlsym(lib, "mix_f64"));
    if (!fn) fail("dlsym(mix_f64) failed", dlerror());
#endif

    // One clock tick is ~10-100ns on Windows; a single call is below that.
    // Batch REPS calls per phase and divide so the baseline is not timer noise.
    constexpr int reps = 1000;
    std::vector<double> us;
    us.reserve(static_cast<size_t>(iters));
    double result = 0.0;
    for (int i = 0; i < iters; ++i) {
        const auto t0 = Clock::now();
        double r = 0.0;
        for (int k = 0; k < reps; ++k) r = fn(3.0, 4.0);
        const auto t1 = Clock::now();
        us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count()
                     / static_cast<double>(reps));
        if (i == 0) result = r;
    }

    std::vector<double> warm(us.begin() + 1, us.end());
    std::sort(warm.begin(), warm.end());
    const double warm_p50 = warm[warm.size() / 2];
    double sum = 0.0;
    for (double v : us) sum += v;

    std::printf("{\"suite\":\"ffi-blackbox-c\",\"cold_us\":%.3f,\"warm_us\":%.3f,"
                "\"amortized_us\":%.3f,\"result\":%.1f,\"phases_us\":[",
                us[0], warm_p50, sum / static_cast<double>(iters), result);
    for (size_t i = 0; i < us.size(); ++i) {
        if (i) std::printf(",");
        std::printf("%.3f", us[i]);
    }
    std::printf("]}\n");
    return 0;
}

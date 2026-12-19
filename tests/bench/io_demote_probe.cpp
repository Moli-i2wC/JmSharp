// I/O demote probe: measures the cold-data path directly against MemoryPool.
// Prints JSON: demote/load latency (P50/P99), nullptr semantics, idempotency.
// This is a standalone probe used by bench_suites.py --suite=io-demote;
// it does NOT change the runtime's default transparent-load behaviour.
#include "jer/runtime.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace jms;
using Clock = std::chrono::steady_clock;

static double us(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::micro>(b - a).count();
}

static double pct(const std::vector<double>& v, double q) {
    auto s = v; std::sort(s.begin(), s.end());
    return s[static_cast<size_t>(q * static_cast<double>(s.size() - 1))];
}

int main(int argc, char** argv) {
    const int rounds = argc > 1 ? std::atoi(argv[1]) : 20;
    const std::string mode = argc > 2 ? argv[2] : "normal";
    MemoryPool pool;
    const int64_t h = pool.alloc_typed(HT_RAW, 0, 4096, true);

    // Failure-injection modes are driven by the Python harness so this
    // process never has to mutate its own environment.
    if (mode == "fail-write") {
        pool.track(h);
        // The harness sets JMS_FLASH_FAIL_WRITE=1: demote must fail and the
        // block must remain a valid RAM block (no lost handle).
        const bool kept = !pool.demote(h) &&
                          pool.get_const(h)->state == MemoryPool::RAM &&
                          pool.get_const(h)->data != nullptr;
        std::printf("{\"suite\":\"io-demote\",\"mode\":\"fail-write\","
                    "\"write_failure_keeps_ram\":%s}\n", kept ? "true" : "false");
        return 0;
    }
    if (mode == "fail-read") {
        pool.track(h);
        if (!pool.demote(h)) {
            std::printf("{\"suite\":\"io-demote\",\"mode\":\"fail-read\","
                        "\"read_failure_reports\":false,"
                        "\"error\":\"demote failed\"}\n");
            return 0;
        }
        bool threw = false;
        try { (void)pool.get(h); } catch (...) { threw = true; }
        const bool still_flash = pool.get_const(h)->state == MemoryPool::FLASH;
        std::printf("{\"suite\":\"io-demote\",\"mode\":\"fail-read\","
                    "\"read_failure_reports\":%s,"
                    "\"handle_stays_flash\":%s}\n",
                    threw ? "true" : "false",
                    still_flash ? "true" : "false");
        return 0;
    }

    // Baseline: a tracked RAM block.
    pool.track(h);
    bool ok_null_after_demote = false;
    bool ok_idempotent = false;
    bool ok_pin = false;
    bool ok_handle_stable = false;
    bool ok_strict_error = false;
    bool ok_strict_load = false;
    std::vector<double> demote_us, load_us;

    for (int i = 0; i < rounds; ++i) {
        auto t0 = Clock::now();
        bool d = pool.demote(h);
        auto t1 = Clock::now();
        if (!d) continue;
        demote_us.push_back(us(t0, t1));

        // After demote: the Block's data pointer is nullptr (the payload is
        // in flash_). Read it through get_const so we do NOT trigger the
        // transparent load, then verify the handle still maps to the block.
        const MemoryPool::Block* cb = pool.get_const(h);
        if (cb && cb->data == nullptr && cb->state == MemoryPool::FLASH)
            ok_null_after_demote = true;
        if (cb && pool.get_const(h) == cb) ok_handle_stable = true;

        // Repeated demote on an already-FLASH block is a no-op (false).
        if (!pool.demote(h)) ok_idempotent = true;

        auto t2 = Clock::now();
        bool l = pool.load(h);
        auto t3 = Clock::now();
        if (l) load_us.push_back(us(t2, t3));
        if (i == 0) {
            // pin must block demotion.
            pool.pin(h);
            ok_pin = !pool.demote(h);
            pool.unpin(h);

            // Strict cold access: touching a demoted block reports an error;
            // the explicit GC.load() still recovers it with the same handle.
            ok_strict_error = false;
            ok_strict_load = false;
            if (pool.demote(h)) {
                pool.set_cold_access(MemoryPool::ColdAccess::kStrict);
                try {
                    (void)pool.get(h);   // must throw, never return nullptr
                } catch (...) {
                    ok_strict_error = true;
                }
                ok_strict_load = pool.load(h) &&
                                 pool.get_const(h)->state == MemoryPool::RAM;
                pool.set_cold_access(MemoryPool::ColdAccess::kTransparent);
            }
        }
    }

    auto p50 = [&](const std::vector<double>& v) {
        return v.empty() ? 0.0 : pct(v, 0.50);
    };
    auto p99 = [&](const std::vector<double>& v) {
        return v.empty() ? 0.0 : pct(v, 0.99);
    };
    std::printf("{\"suite\":\"io-demote\",\"rounds\":%d,"
                "\"demote_us\":{\"p50\":%.3f,\"p99\":%.3f},"
                "\"load_us\":{\"p50\":%.3f,\"p99\":%.3f},"
                "\"data_nullptr_after_demote\":%s,"
                "\"handle_stable\":%s,"
                "\"demote_idempotent\":%s,"
                "\"pin_blocks_demote\":%s,"
                "\"strict_cold_access_reports_error\":%s,"
                "\"strict_load_recovers\":%s,"
                "\"disk_flash\":%s,"
                "\"flash_write_ops\":%llu,\"flash_read_ops\":%llu,"
                "\"flash_write_bytes\":%llu,\"flash_read_bytes\":%llu,"
                "\"note\":\"JMS_FLASH_DISK=1 enables real files; "
                "default keeps the RAM-only FLASH container\"}\n",
                rounds, p50(demote_us), p99(demote_us),
                p50(load_us), p99(load_us),
                ok_null_after_demote ? "true" : "false",
                ok_handle_stable ? "true" : "false",
                ok_idempotent ? "true" : "false",
                ok_pin ? "true" : "false",
                ok_strict_error ? "true" : "false",
                ok_strict_load ? "true" : "false",
                pool.disk_flash() ? "true" : "false",
                (unsigned long long)pool.flash_write_ops(),
                (unsigned long long)pool.flash_read_ops(),
                (unsigned long long)pool.flash_write_bytes(),
                (unsigned long long)pool.flash_read_bytes());
    return 0;
}

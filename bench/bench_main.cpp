// Stage 1: benchmark harness + baseline contenders (no fastlog yet).
//
// For each contender we time individual log calls with steady_clock and
// report latency percentiles. Every contender logs the same payload — a
// format string with an int, a double, and an int — to a file on disk.
//
// Usage:  ./bench [contender-name]     (default: run all)
//
// Methodology notes (these become README material):
//  - The "noop" contender measures the harness itself: two clock reads plus
//    a std::function call. Every other number includes that floor (~20-40ns).
//    Good enough while baselines sit at ~1us; when our own logger gets close
//    to the floor (stage 4+), we switch to TSC-based timing.
//  - Percentiles, not averages: a logger that is fast on average but stalls
//    for 50us at p99.9 is exactly what we are trying not to build.
//  - Arguments are derived from the loop index so the compiler cannot
//    constant-fold the payload.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/spdlog.h>

#include "fastlog_mutex.hpp"
#include "histogram.hpp"

using Clock = std::chrono::steady_clock;

static constexpr int kWarmup = 10'000;
static constexpr int kSamples = 1'000'000;
static const std::string kLogDir = "bench_logs";

struct Contender {
    std::string name;
    std::function<void()> setup;
    std::function<void(int)> log_one;
    std::function<void()> teardown;
};

static uint64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               Clock::now().time_since_epoch())
        .count();
}

static void run(const Contender& c) {
    c.setup();
    for (int i = 0; i < kWarmup; ++i) c.log_one(i);

    Histogram hist(kSamples);
    for (int i = 0; i < kSamples; ++i) {
        uint64_t t0 = now_ns();
        c.log_one(i);
        uint64_t t1 = now_ns();
        hist.add(t1 - t0);
    }
    uint64_t wall0 = now_ns();
    c.teardown();  // flush/close so nothing is left buffered
    uint64_t drain_ms = (now_ns() - wall0) / 1'000'000;

    auto s = hist.summarize();
    printf("%-10s %10.0f %8llu %8llu %8llu %8llu %10llu %8llu\n",
           c.name.c_str(), s.mean_ns,
           (unsigned long long)s.p50, (unsigned long long)s.p90,
           (unsigned long long)s.p99, (unsigned long long)s.p999,
           (unsigned long long)s.max, (unsigned long long)drain_ms);
}

int main(int argc, char** argv) {
    std::filesystem::create_directories(kLogDir);
    std::string only = (argc > 1) ? argv[1] : "";

    // Shared state for contenders that need it.
    static FILE* fp = nullptr;
    static std::shared_ptr<spdlog::logger> spd;
    static std::unique_ptr<fastlog::Logger> mlog;

    std::vector<Contender> contenders = {
        {"noop",
         [] {},
         [](int) {},
         [] {}},

        {"fprintf",
         [] { fp = fopen((kLogDir + "/fprintf.log").c_str(), "w"); },
         [](int i) {
             fprintf(fp, "[%llu] order %d filled at %.2f qty %d\n",
                     (unsigned long long)now_ns(), i, i * 0.01, i % 100);
         },
         [] { fclose(fp); }},

        {"spdlog",
         [] {
             spd = spdlog::basic_logger_st("bench",
                                           kLogDir + "/spdlog.log", true);
         },
         [](int i) {
             spd->info("order {} filled at {:.2f} qty {}", i, i * 0.01,
                       i % 100);
         },
         [] {
             spd->flush();
             spdlog::drop("bench");
         }},

        // Stage 2: your mutex logger. Formatting happens HERE on the hot path
        // (the snprintf), exactly like the other contenders, then the formatted
        // string is handed to the logger to be written by its background thread.
        {"fastlog_mutex",
         [] {
             mlog = std::make_unique<fastlog::Logger>(kLogDir +
                                                      "/fastlog_mutex.log");
         },
         [](int i) {
             char buf[128];
             int n = snprintf(buf, sizeof(buf),
                              "[%llu] order %d filled at %.2f qty %d",
                              (unsigned long long)now_ns(), i, i * 0.01,
                              i % 100);
             mlog->log(std::string(buf, n));
         },
         // reset() destroys the Logger, whose destructor drains the queue and
         // joins the worker — that's the flush. This is the RAII payoff.
         [] { mlog.reset(); }},

        // stage 3: {"fastlog_spsc", ...}
    };

    printf("%d samples per contender, latency in ns\n\n", kSamples);
    printf("%-10s %10s %8s %8s %8s %8s %10s %8s\n", "contender", "mean",
           "p50", "p90", "p99", "p99.9", "max", "drain-ms");

    for (const auto& c : contenders) {
        if (!only.empty() && c.name != only) continue;
        run(c);
    }
    return 0;
}

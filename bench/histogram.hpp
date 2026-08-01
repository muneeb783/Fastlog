#pragma once
// Latency histogram: collects raw nanosecond samples, reports percentiles.
//
// We keep every sample (8 bytes x 1M = 8 MB, fine) instead of bucketing,
// because exact percentiles keep the methodology beyond question. The
// reserve() in the constructor matters: growing the vector mid-benchmark
// would allocate on the measured path and pollute the tail.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <vector>

class Histogram {
public:
    explicit Histogram(size_t expected_samples) {
        samples_.reserve(expected_samples);
    }

    void add(uint64_t ns) { samples_.push_back(ns); }

    struct Summary {
        size_t count;
        double mean_ns;
        uint64_t p50, p90, p99, p999, max;
    };

    Summary summarize() const {
        std::vector<uint64_t> s = samples_;
        std::sort(s.begin(), s.end());
        auto pct = [&](double p) {
            size_t idx = (size_t)(p / 100.0 * s.size());
            return s[std::min(idx, s.size() - 1)];
        };
        double mean =
            std::accumulate(s.begin(), s.end(), 0.0) / (double)s.size();
        return {s.size(), mean, pct(50), pct(90), pct(99), pct(99.9), s.back()};
    }

private:
    std::vector<uint64_t> samples_;
};

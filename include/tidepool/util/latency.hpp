// SPDX-License-Identifier: MIT
// Log-linear latency histogram (HDR-style buckets: 32 linear sub-buckets per power of two),
// constant-time record, no allocation on the hot path.
#pragma once

#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>

namespace tidepool::util {

inline std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

class LatencyHistogram {
public:
    void record(std::uint64_t ns) {
        ++counts_[bucket(ns)];
        ++n_;
        sum_ += ns;
        if (ns > max_) max_ = ns;
    }
    std::uint64_t count() const { return n_; }
    double mean() const { return n_ ? static_cast<double>(sum_) / static_cast<double>(n_) : 0.0; }
    std::uint64_t max() const { return max_; }
    /// Upper bound of the bucket holding quantile q (0..1).
    std::uint64_t quantile(double q) const {
        if (!n_) return 0;
        const auto target = static_cast<std::uint64_t>(q * static_cast<double>(n_ - 1)) + 1;
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < counts_.size(); ++i) {
            seen += counts_[i];
            if (seen >= target) return upper(i);
        }
        return max_;
    }
    void print(const char* label) const {
        std::printf("%-34s n=%-9llu mean=%8.0fns  p50=%7lluns  p99=%8lluns  p99.9=%8lluns  max=%9lluns\n", label,
                    static_cast<unsigned long long>(n_), mean(),
                    static_cast<unsigned long long>(quantile(0.50)),
                    static_cast<unsigned long long>(quantile(0.99)),
                    static_cast<unsigned long long>(quantile(0.999)),
                    static_cast<unsigned long long>(max_));
    }

private:
    static constexpr unsigned kSub = 5;  // 32 sub-buckets
    static std::size_t bucket(std::uint64_t v) {
        if (v < (1u << kSub)) return static_cast<std::size_t>(v);
        const unsigned msb = 63u - static_cast<unsigned>(std::countl_zero(v));
        const unsigned shift = msb - kSub;
        const std::size_t idx = ((msb - kSub + 1) << kSub) + ((v >> shift) & ((1u << kSub) - 1));
        return idx < kBuckets ? idx : kBuckets - 1;
    }
    static std::uint64_t upper(std::size_t i) {
        if (i < (1u << kSub)) return i;
        const std::size_t group = (i >> kSub) - 1;
        const std::uint64_t sub = i & ((1u << kSub) - 1);
        return ((std::uint64_t{1} << kSub) + sub + 1) << group;
    }
    static constexpr std::size_t kBuckets = 64 << kSub;
    std::array<std::uint64_t, kBuckets> counts_{};
    std::uint64_t n_ = 0, sum_ = 0, max_ = 0;
};

}  // namespace tidepool::util

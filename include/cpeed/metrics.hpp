#pragma once
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include "types.hpp"

namespace cpeed {

inline Nanos now_ns() {
    return static_cast<Nanos>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count());
}

// Log-linear histogram: 16 sub-buckets per power of two (about 6% resolution).
class LatencyHistogram {
public:
    void record(std::uint64_t ns) {
        ++buckets_[bucket(ns)];
        ++count_;
        if (ns > max_) max_ = ns;
    }
    std::uint64_t percentile(double p) const {
        const auto target = static_cast<std::uint64_t>(p / 100.0 * static_cast<double>(count_));
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < buckets_.size(); ++i) {
            seen += buckets_[i];
            if (seen > target) return lower_bound(i);
        }
        return max_;
    }
    std::uint64_t count() const { return count_; }
    std::uint64_t max() const { return max_; }

private:
    static std::size_t bucket(std::uint64_t v) {
        if (v < 16) return v;
        const int shift = std::bit_width(v) - 5;
        return static_cast<std::size_t>(shift + 1) * 16 + ((v >> shift) & 15);
    }
    static std::uint64_t lower_bound(std::size_t i) {
        if (i < 16) return i;
        return (16 + i % 16) << (i / 16 - 1);
    }
    std::array<std::uint64_t, 61 * 16> buckets_{};
    std::uint64_t count_{0}, max_{0};
};

// Order-sensitive fingerprint of the outbound order stream, to verify replay.
struct OrderHash {
    std::uint64_t value = 1469598103934665603ull;
    void add(const OrderRequest& r) {
        for (std::uint64_t v : {static_cast<std::uint64_t>(r.cl_id), static_cast<std::uint64_t>(r.price),
                                static_cast<std::uint64_t>(r.qty), static_cast<std::uint64_t>(r.type),
                                static_cast<std::uint64_t>(r.instrument)})
            value = (value ^ v) * 1099511628211ull;
    }
};

}  // namespace cpeed

// histogram.h: counts latencies in buckets, precise enough for percentiles and cheap to update.
//
// The idea is that of HdrHistogram: the buckets get wider as the values grow, so the error is
// relative. Values below 128 ns are counted exactly. Above that, each power of two is divided into
// 64 equal buckets, so a reported value is at most 1/64 (1.6%) above the real one.
//
// Every thread fills its own histogram. They are merged at the end, so recording needs no atomics.
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace belady {

class Histogram {
public:
    Histogram() : counts_(kBuckets) {}

    void record(std::uint64_t value) {
        ++counts_[bucket_of(value)];
        max_ = std::max(max_, value);
    }

    void merge(const Histogram& other) {
        for (std::size_t i = 0; i < kBuckets; ++i) counts_[i] += other.counts_[i];
        max_ = std::max(max_, other.max_);
    }

    std::uint64_t count() const {
        std::uint64_t total = 0;
        for (const std::uint64_t n : counts_) total += n;
        return total;
    }

    std::uint64_t max() const { return max_; }

    // The smallest value that at least `fraction` of all recorded values don't exceed. 0 if empty.
    std::uint64_t percentile(double fraction) const {
        const auto wanted =
            static_cast<std::uint64_t>(std::ceil(fraction * static_cast<double>(count())));
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < kBuckets; ++i) {
            seen += counts_[i];
            if (seen >= wanted && seen > 0) return std::min(upper_bound_of(i), max_);
        }
        return max_;
    }

    static constexpr std::size_t bucket_of(std::uint64_t value) {
        // Keep the 7 highest bits of the value: a 1, followed by 6 bits that select one of 64
        // buckets. `shift` is how many lower bits are dropped.
        const int shift = std::max(0, static_cast<int>(std::bit_width(value)) - 7);
        return static_cast<std::size_t>(shift) * 64 + (value >> shift);
    }

    // The largest value that lands in the bucket.
    static constexpr std::uint64_t upper_bound_of(std::size_t bucket) {
        if (bucket < 128) return bucket;
        const std::size_t shift = bucket / 64 - 1;
        const std::uint64_t kept_bits = 64 + bucket % 64;
        return ((kept_bits + 1) << shift) - 1;
    }

    static constexpr std::size_t kBuckets = 57 * 64 + 128;  // enough for every 64-bit value

private:
    std::vector<std::uint64_t> counts_;
    std::uint64_t max_ = 0;
};

}  // namespace belady

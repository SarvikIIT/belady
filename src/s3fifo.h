// s3fifo.h: a single-threaded cache with the S3-FIFO eviction policy.
//
// Follows Algorithm 1 of Yang et al., "FIFO queues are all you need for cache eviction" (SOSP
// 2023). tools/ref_s3fifo.py is the same algorithm in Python next to the original pseudocode, and
// tests/exact_sequence.py checks that both give the same hit or miss for every request.
//
//               miss                        freq > 1
//   new key  ---------->  S (small, 10%)  ------------>  M (main, 90%)  --> evicted if freq = 0,
//                              |                            ^               else back to the head
//                              | freq <= 1                  |               with freq - 1
//                              v                            |
//                         G (ghost: keys only)  ------------+
//                                                 miss on a key in G
//
// Most keys are requested once and never again. S throws those out quickly, so they don't push
// useful entries out of M. G gives a second chance to keys that S threw out too early.
//
// A hit only raises a small counter and moves nothing. That is what later makes reads without a
// lock possible (v2_cache.h). Here, the sharded cache puts a lock around the whole object.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "belady/cache.h"
#include "ring.h"

namespace belady {

class S3Fifo {
public:
    // `capacity` is a number of entries, at least 1. Every value is `value_size` bytes long.
    S3Fifo(std::size_t capacity, std::size_t value_size);

    // The same contract as belady::Cache. `put` on a cached key replaces the value and changes
    // neither its queue position nor its frequency.
    bool get(std::uint64_t key, std::span<std::byte> out);
    bool put(std::uint64_t key, std::span<const std::byte> value);
    std::size_t size() const { return entries_.size(); }
    Stats stats() const { return stats_; }

    // For tests: what the policy knows about a key.
    std::optional<int> freq(std::uint64_t key) const;  // empty if the key isn't cached
    bool in_small(std::uint64_t key) const { return small_.contains(key); }
    bool in_main(std::uint64_t key) const { return main_.contains(key); }
    bool in_ghost(std::uint64_t key) const { return ghost_keys_.contains(key); }

private:
    struct Entry {
        std::uint8_t freq = 0;  // hits since insertion, capped at 3
        std::vector<std::byte> value;
    };

    void evict();
    void evict_from_small();
    void evict_from_main();
    void remember_in_ghost(std::uint64_t key);

    std::size_t capacity_;
    std::size_t value_size_;
    // Every key in small_ or main_ is in entries_, and the other way round.
    std::unordered_map<std::uint64_t, Entry> entries_;
    Ring small_;
    Ring main_;
    Ring ghost_;
    std::unordered_set<std::uint64_t> ghost_keys_;  // the keys in ghost_, for fast lookup
    Stats stats_;
};

}  // namespace belady

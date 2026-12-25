// lru.h: a single-threaded cache that evicts the least recently used entry.
//
// The textbook design, and the baseline for S3-FIFO: a hash map plus a doubly linked list in order
// of use. Every hit moves an entry to the front of the list. So even a read changes shared
// pointers, and that is why an LRU cache needs its lock for hits as well.
//
// tools/ref_lru.py is the Python reference, and tests/exact_sequence.py compares the two.
#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <span>
#include <unordered_map>
#include <vector>

#include "belady/cache.h"

namespace belady {

class Lru {
public:
    // `capacity` is a number of entries, at least 1. Every value is `value_size` bytes long.
    Lru(std::size_t capacity, std::size_t value_size);

    // The same contract as belady::Cache. `put` on a cached key replaces the value and counts as
    // a use, so the entry moves to the front.
    bool get(std::uint64_t key, std::span<std::byte> out);
    bool put(std::uint64_t key, std::span<const std::byte> value);
    std::size_t size() const { return by_key_.size(); }
    Stats stats() const { return stats_; }

private:
    struct Entry {
        std::uint64_t key;
        std::vector<std::byte> value;
    };

    std::size_t capacity_;
    std::size_t value_size_;
    std::list<Entry> recency_;  // most recently used first
    std::unordered_map<std::uint64_t, std::list<Entry>::iterator> by_key_;
    Stats stats_;
};

}  // namespace belady

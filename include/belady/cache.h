// cache.h: the interface that every cache in this project implements.
//
// The benchmark harness and the tests drive every variant through this one class, so they are
// compared under the same conditions. The virtual call costs a few nanoseconds, the same for all.
//
// Keys are 64-bit integers, and every key is valid, including 0. Values have a fixed size that is
// chosen when the cache is constructed. Capacity is a number of entries, not bytes.
// Upgrade path: charge each entry by its size, as RocksDB does, to allow values of mixed sizes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace belady {

// Counts of what writers did. Hits and misses are missing on purpose: callers count those
// themselves, because a counter shared by all readers would be one cache line that every core
// fights over.
struct Stats {
    std::uint64_t inserts = 0;    // new keys only, not overwrites
    std::uint64_t evictions = 0;  // entries that left the cache
};

class Cache {
public:
    virtual ~Cache() = default;

    // Copies the value into `out`, which must be value_size bytes long. Returns false on a miss;
    // the contents of `out` are then unspecified.
    // Upgrade path: return a reference-counted handle instead, so large values aren't copied.
    virtual bool get(std::uint64_t key, std::span<std::byte> out) = 0;

    // Inserts or overwrites. Returns false if the cache chose to skip the insert.
    virtual bool put(std::uint64_t key, std::span<const std::byte> value) = 0;

    // The number of cached entries. Approximate while other threads are writing.
    virtual std::size_t size() const = 0;

    virtual Stats stats() const = 0;
};

}  // namespace belady

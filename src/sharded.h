// sharded.h: version 1 of the concurrent cache, one lock per shard.
//
// The usual way to make a cache thread-safe: split it into independent shards by hash, and put a
// lock around each one. RocksDB's LRUCache works like this. Two threads only wait for each other
// if they need the same shard at the same time.
//
// Every get takes the lock, even a hit, because the policies inside are single-threaded. So a
// thread that is descheduled while it holds a lock stops all readers of that shard as well. Version
// 2 (v2_cache.h) removes the lock from the read path.
#pragma once

#include <deque>
#include <mutex>

#include "belady/cache.h"
#include "hash.h"

namespace belady {

// Policy is S3Fifo or Lru. Lock is one of the locks in locks.h.
template <typename Policy, typename Lock>
class Sharded : public Cache {
public:
    Sharded(std::size_t capacity, std::size_t value_size, std::size_t shards)
        : sharding_(capacity, shards) {
        for (std::size_t i = 0; i < shards; ++i) {
            shards_.emplace_back(sharding_.capacity_of(i), value_size);
        }
    }

    bool get(std::uint64_t key, std::span<std::byte> out) override {
        Shard& shard = shard_of(key);
        const std::lock_guard guard(shard.lock);
        return shard.policy.get(key, out);
    }

    bool put(std::uint64_t key, std::span<const std::byte> value) override {
        Shard& shard = shard_of(key);
        const std::lock_guard guard(shard.lock);
        return shard.policy.put(key, value);
    }

    // Locks one shard after the other, so the sum is not a snapshot of a single moment.
    std::size_t size() const override {
        std::size_t total = 0;
        for (const Shard& shard : shards_) {
            const std::lock_guard guard(shard.lock);
            total += shard.policy.size();
        }
        return total;
    }

    Stats stats() const override {
        Stats total;
        for (const Shard& shard : shards_) {
            const std::lock_guard guard(shard.lock);
            total.inserts += shard.policy.stats().inserts;
            total.evictions += shard.policy.stats().evictions;
        }
        return total;
    }

private:
    // Each shard starts on its own cache line. Otherwise, taking the lock of one shard would slow
    // down threads that use its neighbour, although they share no data ("false sharing").
    struct alignas(64) Shard {
        Shard(std::size_t capacity, std::size_t value_size) : policy(capacity, value_size) {}
        mutable Lock lock;
        Policy policy;
    };

    Shard& shard_of(std::uint64_t key) { return shards_[sharding_.shard_of(mix(key))]; }

    Sharding sharding_;
    std::deque<Shard> shards_;  // a deque, because locks can't be moved and a vector would need to
};

}  // namespace belady

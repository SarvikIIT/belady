// v2_cache.cpp: the S3-FIFO policy on top of the slot table. See v2_cache.h for the overview.
//
// Follows Algorithm 1 of the S3-FIFO paper line by line, like s3fifo.cpp, which has the comments on
// the policy itself. With 1 shard and 1 thread both must give the same hit or miss for every
// request (tests/exact_sequence.py).
#include "v2_cache.h"

#include <cassert>
#include <stdexcept>

namespace belady {

V2Cache::V2Cache(std::size_t capacity, std::size_t value_size, std::size_t shards,
                 bool drop_when_busy)
    : sharding_(capacity, shards), drop_when_busy_(drop_when_busy) {
    if (value_size == 0 || value_size % 8 != 0) {
        throw std::invalid_argument("V2Cache: the value size must be a multiple of 8");
    }
    for (std::size_t i = 0; i < shards; ++i) {
        shards_.emplace_back(sharding_.capacity_of(i), value_size);
    }
}

bool V2Cache::get(std::uint64_t key, std::span<std::byte> out) {
    return shards_[sharding_.shard_of(mix(key))].get(key, out);
}

bool V2Cache::put(std::uint64_t key, std::span<const std::byte> value) {
    Shard& shard = shards_[sharding_.shard_of(mix(key))];
    std::unique_lock guard(shard.lock_, std::defer_lock);
    if (drop_when_busy_) {
        if (!guard.try_lock()) return false;
    } else {
        guard.lock();
    }
    shard.put(key, value);
    return true;
}

std::size_t V2Cache::size() const {
    std::size_t total = 0;
    // relaxed: each number is right on its own, and the sum is only approximate anyway.
    for (const Shard& shard : shards_) total += shard.resident_.load(std::memory_order_relaxed);
    return total;
}

Stats V2Cache::stats() const {
    Stats total;
    for (const Shard& shard : shards_) {
        const std::lock_guard guard(shard.lock_);
        total.inserts += shard.stats_.inserts;
        total.evictions += shard.stats_.evictions;
    }
    return total;
}

// ---- One shard. From here on, the caller holds the lock. ----

V2Cache::Shard::Shard(std::size_t capacity, std::size_t value_size)
    : capacity_(capacity),
      table_(capacity, value_size),
      small_(capacity),
      main_(capacity),
      ghost_(9 * capacity / 10) {}

void V2Cache::Shard::put(std::uint64_t key, std::span<const std::byte> value) {
    // Happens when another thread inserted the key after our miss, or after a false miss.
    if (const auto slot = table_.find(key)) {
        table_.overwrite(*slot, value);  // keeps freq and the queue position
        return;
    }
    // relaxed, here and in the next functions: only the holder of the lock writes resident_.
    while (resident_.load(std::memory_order_relaxed) >= capacity_) evict();
    if (ghost_keys_.contains(key)) {
        main_.push(key);
    } else {
        small_.push(key);
    }
    table_.insert(key, value);
    ++stats_.inserts;
    resident_.store(resident_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

void V2Cache::Shard::evict() {
    if (10 * small_.size() >= capacity_) {
        evict_from_small();
    } else {
        evict_from_main();
    }
}

void V2Cache::Shard::evict_from_small() {
    while (!small_.empty()) {
        const std::uint64_t key = small_.pop();
        const std::size_t slot = table_.find(key).value();  // every key in S or M has a slot
        if (table_.freq(slot) <= 1) {
            remove(slot);
            remember_in_ghost(key);
            return;
        }
        main_.push(key);
        if (10 * main_.size() >= 9 * capacity_) evict_from_main();
    }
}

void V2Cache::Shard::evict_from_main() {
    // Here the limit matters: readers can raise freq while we go round. Without a limit, they could
    // keep us here, holding the lock, for as long as they keep hitting these keys.
    std::size_t reinsertions_left = 3 * main_.size();
    while (!main_.empty()) {
        const std::uint64_t key = main_.pop();
        const std::size_t slot = table_.find(key).value();
        const std::uint64_t freq = table_.freq(slot);
        if (freq == 0 || reinsertions_left == 0) {
            remove(slot);
            return;
        }
        // A hit that comes between the load above and this store is lost. That is harmless.
        table_.set_freq(slot, freq - 1);
        --reinsertions_left;
        main_.push(key);
    }
}

void V2Cache::Shard::remove(std::size_t slot) {
    table_.erase(slot);
    ++stats_.evictions;
    resident_.store(resident_.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
}

void V2Cache::Shard::remember_in_ghost(std::uint64_t key) {
    if (ghost_.full()) {
        if (ghost_.empty()) return;  // a shard with 1 entry has room for 0 ghosts
        ghost_keys_.erase(ghost_.pop());
    }
    ghost_.push(key);
    ghost_keys_.insert(key);
}

}  // namespace belady

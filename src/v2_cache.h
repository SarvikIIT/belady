// v2_cache.h: version 2 of the concurrent cache. Reads take no lock.
//
// Like version 1 (sharded.h), it is split into shards, and each shard runs S3-FIFO. What changes is
// that a hit doesn't need the lock. In S3-FIFO a hit moves nothing and only raises a small counter,
// so a reader can find its entry in the slot table (slot_table.h), copy it, and leave. A thread
// that loses the CPU while it holds a lock no longer stops the readers.
//
//   get:  hash -> shard -> slot table -> copy the value, check the sequence number   (no lock)
//   put:  hash -> shard -> lock -> evict (queues S, M, G) -> write one slot -> unlock
//
// Inserts don't have to wait either. If the lock is taken, put gives up and the key stays uncached
// (`drop_when_busy`). A cache is allowed to forget, and the next miss on the key tries again.
//
// The price: values are copied, so this design is for small ones, and half of the table is empty.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>
#include <unordered_set>

#include "belady/cache.h"
#include "hash.h"
#include "ring.h"
#include "slot_table.h"

namespace belady {

class V2Cache : public Cache {
public:
    // With `drop_when_busy`, put returns false instead of waiting for the shard's lock.
    V2Cache(std::size_t capacity, std::size_t value_size, std::size_t shards, bool drop_when_busy);

    bool get(std::uint64_t key, std::span<std::byte> out) override;
    bool put(std::uint64_t key, std::span<const std::byte> value) override;
    std::size_t size() const override;
    Stats stats() const override;

private:
    // The policy is the same as in s3fifo.cpp and has the same function names. The difference is
    // where the entries are: here, freq lives in the slot table, because readers update it.
    class Shard {
    public:
        Shard(std::size_t capacity, std::size_t value_size);

        // Needs no lock.
        bool get(std::uint64_t key, std::span<std::byte> out) { return table_.read(key, out); }
        // Needs the lock.
        void put(std::uint64_t key, std::span<const std::byte> value);

    private:
        friend class V2Cache;

        void evict();
        void evict_from_small();
        void evict_from_main();
        void remove(std::size_t slot);
        void remember_in_ghost(std::uint64_t key);

        // Read by every get, and never changed after construction.
        std::size_t capacity_;
        SlotTable table_;

        // Changed by every put, so it starts on another cache line. Otherwise each put would make
        // all readers of this shard fetch the line with the table's address again.
        alignas(64) mutable std::mutex lock_;
        // The queues hold keys, not slot numbers, because erasing an entry moves others.
        Ring small_;
        Ring main_;
        Ring ghost_;
        std::unordered_set<std::uint64_t> ghost_keys_;
        Stats stats_;
        std::atomic<std::size_t> resident_{0};  // atomic, so that size() needs no lock
    };

    Sharding sharding_;
    bool drop_when_busy_;
    std::deque<Shard> shards_;
};

}  // namespace belady

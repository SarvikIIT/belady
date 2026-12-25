// handle_cache.h: version 3 of the concurrent cache. It hands out references instead of copies.
//
// The other versions store small values and copy them. A database cache stores pointers to blocks
// of several KB. So here a lookup returns a handle: as long as the caller holds it, the object
// stays alive, even if it is evicted, erased or replaced in the meantime.
//
//   lookup:   hash -> shard -> probe the table -> raise the entry's count      (no lock)
//   release:  lower the count                                                  (no lock)
//   insert:   hash -> shard -> lock -> evict (S3-FIFO) -> fill one slot -> unlock
//
// What else differs from version 2 (v2_cache.h):
// - Entries never move, because a handle is a pointer to a slot. So a table can't close the gap
//   that a removed entry leaves, and marks the way past it instead (HandleSlot::passed_by).
// - The capacity is in bytes, or whatever unit the caller charges. S gets 10% of it, M 90%.
// - Entries in use can't be evicted.
// - Entries can be erased. The queues only find that out when they get there (see QueueEntry).
//
// It knows nothing about RocksDB. rocksdb/belady_cache.cpp turns it into a rocksdb::Cache.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "handle_slot.h"
#include "hash.h"
#include "ring.h"

namespace belady {

struct HandleCacheOptions {
    // Called for every object that leaves the cache, never while a lock is held.
    using Destroy = void (*)(void* object, const void* tag, void* context);

    std::size_t capacity = 0;          // the sum of the charges it may hold
    std::size_t estimated_charge = 1;  // of an average entry. Decides the size of the table
    std::size_t shards = 1;            // a power of two
    bool strict_capacity = false;      // true: refuse an insert that doesn't fit
    bool charge_metadata = false;      // true: the table and the queues count as used capacity
    Destroy destroy = nullptr;
    void* destroy_context = nullptr;
};

struct HandleCacheStats {
    std::uint64_t inserts = 0;  // new keys only, not replacements
    std::uint64_t evictions = 0;
    std::uint64_t table_full_evictions = 0;  // needed because of the table, not the capacity
    std::uint64_t standalone_inserts = 0;
    std::uint64_t dropped_inserts = 0;      // no room, and the caller wanted no handle
    std::uint64_t stale_queue_entries = 0;  // erased or replaced entries met in a queue
    std::uint64_t pinned_skips = 0;  // entries that eviction had to leave because of a reader
    std::uint64_t queue_compactions = 0;
};

class HandleCache {
public:
    using Handle = HandleSlot;

    enum class Inserted {
        kCached,
        kReplaced,    // cached, and an older entry with the same key is gone
        kStandalone,  // not cached. The object lives until its handle is released
        kDropped,     // not cached, and the object has already been destroyed
        kRefused,     // strict_capacity: no room. The object still belongs to the caller
    };

    explicit HandleCache(const HandleCacheOptions& options);
    ~HandleCache();
    HandleCache(const HandleCache&) = delete;
    HandleCache& operator=(const HandleCache&) = delete;

    // ---- Without a lock ----

    // Returns null on a miss. Otherwise the caller must release() the handle. May miss an entry
    // that is just being inserted.
    Handle* lookup(const Key128& key);
    // One more reference to an entry that the caller already holds.
    void ref(Handle* handle);
    // With `erase_if_last`, the entry is also erased if nobody else holds it. Returns true if the
    // object was destroyed. Takes the lock only if there is something to free.
    bool release(Handle* handle, bool erase_if_last = false);

    // ---- With the shard's lock ----

    // Replaces an older entry with the same key. If `handle` isn't null, it receives a reference to
    // the new entry. Only with a handle can the cache go over its capacity: the object exists in
    // any case then, so it may as well be found by others.
    Inserted insert(const Key128& key, void* object, const void* tag, std::size_t charge,
                    Handle** handle = nullptr);
    // An entry that lookup() doesn't find, but whose charge counts. Returns null if strict_capacity
    // is on and it doesn't fit.
    Handle* insert_standalone(const Key128& key, void* object, const void* tag, std::size_t charge);
    bool erase(const Key128& key);
    // Erases everything that isn't in use.
    void erase_unreferenced();
    // Changes the limit, and evicts until it is met. The table keeps its size.
    void set_capacity(std::size_t capacity);
    void set_strict_capacity(bool strict);

    using Visitor =
        std::function<void(const Key128& key, void* object, const void* tag, std::size_t charge)>;
    // Must not call this cache from the visitor: it runs under the lock.
    void for_each(const Visitor& visit) const;

    std::size_t capacity() const;
    bool strict_capacity() const;
    std::size_t usage() const;         // charges, plus the metadata if that is charged
    std::size_t pinned_usage() const;  // the part of it that is in use right now
    std::size_t entries() const;
    std::size_t slot_count() const { return slots_per_shard_ * shard_count_; }
    HandleCacheStats stats() const;

    // For tests: the sum of all HandleSlot::passed_by. Must be 0 in an empty cache, or searches
    // would get longer and longer without anyone noticing.
    std::size_t total_passed_by() const;

private:
    struct Doomed {
        void* object;
        const void* tag;
    };
    // Objects are collected here under the lock, and destroyed after it is released. Destroying
    // takes time, and may call this cache again.
    using DoomedList = std::vector<Doomed>;

    // S and M hold (slot, generation) packed into one number. When an entry is erased or replaced,
    // its place in the middle of a queue can't be found quickly. So it stays there, but the slot's
    // generation no longer matches, and eviction skips it.
    struct QueueEntry {
        std::uint64_t slot;
        std::uint64_t generation;
    };
    // 40 bits of generation come round after 10^12 inserts into one shard. A stale entry that
    // survives that long and then matches would only be evicted at the wrong time.
    static constexpr int kSlotBits = 24;
    static constexpr std::uint64_t kGenerationMask = (std::uint64_t{1} << (64 - kSlotBits)) - 1;
    static std::uint64_t pack(QueueEntry e) { return e.generation << kSlotBits | e.slot; }
    static QueueEntry unpack(std::uint64_t packed) {
        return {packed & ((std::uint64_t{1} << kSlotBits) - 1), packed >> kSlotBits};
    }

    struct NewEntry {
        Key128 key;
        void* object;
        const void* tag;
        std::size_t charge;
        std::uint64_t freq = 0;
        bool in_main = false;
    };

    // Everything here needs the shard's lock. Readers never touch a Shard, only the slots.
    class Shard {
    public:
        Shard(HandleSlot* slots, std::size_t slot_count, std::size_t capacity,
              std::size_t metadata_bytes, bool strict);

        Inserted insert(NewEntry entry, std::uint64_t hash, Handle** handle, DoomedList& doomed);
        void set_capacity(std::size_t capacity);
        bool fits(std::size_t charge) const;
        // Evicts until an entry of this charge fits, or nothing more can be evicted.
        void make_room(std::size_t charge, DoomedList& doomed);

        // S3-FIFO, with the names of s3fifo.cpp. They return true if something was evicted.
        bool evict(DoomedList& doomed);
        bool evict_from_small(DoomedList& doomed);
        bool evict_from_main(DoomedList& doomed);
        HandleSlot* live_slot(std::uint64_t packed);
        void push(Ring& queue, std::uint64_t packed);
        void remember_in_ghost(std::uint64_t hash, std::size_t charge);

        HandleSlot* find(const Key128& key, std::uint64_t hash);
        HandleSlot* place(const NewEntry& entry, std::uint64_t hash, std::uint64_t references);
        bool retire(HandleSlot& slot, DoomedList& doomed);
        void leave_queue(HandleSlot& slot);
        bool free_erased(HandleSlot& slot, DoomedList& doomed);
        void free_claimed(HandleSlot& slot, DoomedList& doomed);
        void release_and_erase(HandleSlot& slot, DoomedList& doomed);
        HandleSlot* make_standalone(const NewEntry& entry);
        std::size_t pinned_usage() const;
        std::size_t next(std::size_t position) const { return (position + 1) & (slot_count_ - 1); }

        mutable std::mutex lock_;

        // Never change after construction.
        HandleSlot* slots_;
        std::size_t slot_count_;   // a power of two
        std::size_t max_entries_;  // half of it
        std::size_t metadata_bytes_;

        std::size_t capacity_ = 0;  // for the charges, so without the metadata
        bool strict_;
        std::size_t occupied_ = 0;  // slots that aren't Empty
        std::size_t usage_ = 0;     // everything that is alive, also Erased and standalone entries
        std::size_t standalone_usage_ = 0;
        std::uint64_t next_generation_ = 1;
        Ring small_;
        Ring main_;
        std::size_t small_usage_ = 0;  // charges of the live entries in S
        std::size_t main_usage_ = 0;
        Ring ghost_;                                                    // hashes of keys
        std::unordered_map<std::uint64_t, std::size_t> ghost_charges_;  // the same, with charges
        std::size_t ghost_usage_ = 0;
        HandleCacheStats stats_;
    };

    Shard& shard_of(const Handle& handle);
    void destroy(const DoomedList& doomed) const;
    // Even shares. The first shards get the remainder.
    std::size_t share_of(std::size_t capacity, std::size_t shard) const;

    HandleCacheOptions options_;
    std::size_t shard_count_;
    Sharding sharding_;
    std::size_t slots_per_shard_;
    // One array for all shards. So the shard of a handle follows from its address, and release()
    // doesn't have to read the key.
    std::unique_ptr<HandleSlot[]> slots_;
    std::deque<Shard> shards_;
    std::atomic<std::size_t> capacity_;
};

// For table positions and shards. Not a bijection from 128 to 64 bits, of course, but keys are
// compared in full. Only the ghost queue relies on it: two keys with the same hash would share
// their history there, which is harmless.
inline std::uint64_t hash_of(const Key128& key) {
    return mix(key.low ^ mix(key.high));
}

}  // namespace belady

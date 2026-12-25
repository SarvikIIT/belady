// slot_table.h: a hash table of fixed size that can be read without a lock while it is changed.
//
// One shard of the concurrent cache (v2_cache.h) stores its entries here. All memory is allocated
// when the table is created and never freed or moved. So a reader can never touch freed memory, and
// the usual tools against that (reference counts, hazard pointers, epochs) aren't needed.
//
// Collisions are resolved by linear probing: a key is stored in its home slot or in the first free
// slot after it. At most half of the slots are used, so searches are short.
//
// The rule that every operation keeps: between a key's home slot and the slot where it is stored,
// there is no empty slot. So a search can stop at the first empty slot.
#pragma once

#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "hash.h"
#include "locks.h"
#include "seqlock.h"

namespace belady {

class SlotTable {
public:
    // Holds up to `max_entries` values of `value_size` bytes.
    SlotTable(std::size_t max_entries, std::size_t value_size)
        : slots_(std::bit_ceil(2 * max_entries)),
          value_words_(value_size / 8),
          lines_per_slot_(Slot::lines_needed(value_words_)),
          lines_(slots_ * lines_per_slot_) {}

    // ---- For readers. No lock needed, and never blocks. ----

    // Copies the value of `key` into `out` and counts the hit. May miss a key that is in the table:
    // while an entry is being moved, a search can pass its new place too early and its old place
    // too late. A cache may do that. What it never does is return a wrong or half-written value.
    bool read(std::uint64_t key, std::span<std::byte> out) {
        std::size_t position = home_of(key);
        for (std::size_t probes = 0; probes < slots_; ++probes, position = next(position)) {
            switch (read_slot(slot(position), key, out)) {
                case SlotRead::kHit:
                    return true;
                case SlotRead::kMiss:
                    return false;
                case SlotRead::kOtherKey:
                    break;
            }
        }
        return false;
    }

    // ---- For writers. The caller must hold the shard's lock. ----
    //
    // The lock makes these the only writer, so their own loads can all be relaxed: nobody else
    // changes seq, occupied, key or the value. Only freq is also written by readers.

    std::optional<std::size_t> find(std::uint64_t key) const {
        std::size_t position = home_of(key);
        while (occupied(position)) {
            if (key_at(position) == key) return position;
            position = next(position);
        }
        return std::nullopt;
    }

    // The key must not be in the table yet, and the table must hold fewer than max_entries.
    void insert(std::uint64_t key, std::span<const std::byte> value) {
        std::size_t position = home_of(key);
        while (occupied(position)) position = next(position);
        const Slot target = slot(position);
        const SlotWrite write(target);
        // relaxed, all of them: SlotWrite puts them in order for the readers.
        target.occupied().store(1, std::memory_order_relaxed);
        target.key().store(key, std::memory_order_relaxed);
        target.freq().store(0, std::memory_order_relaxed);
        store_value(target, value);
    }

    void overwrite(std::size_t position, std::span<const std::byte> value) {
        const SlotWrite write(slot(position));
        store_value(slot(position), value);
    }

    // Removes an entry and closes the gap ("backward-shift deletion"). If the slot were just marked
    // empty, searches for keys stored further on would stop there. So each later entry that may
    // move into the gap does, which leaves a new gap at its old place, until an empty slot is
    // reached.
    void erase(std::size_t gap) {
        for (std::size_t i = next(gap); occupied(i); i = next(i)) {
            // The entry at i may move to the gap only if that isn't before its home slot.
            const std::size_t distance_from_home = distance(home_of(key_at(i)), i);
            if (distance_from_home >= distance(gap, i)) {
                // The entry is in its new slot before its old one is changed, so it always exists.
                copy_entry(slot(i), slot(gap));
                gap = i;
            }
        }
        const Slot empty = slot(gap);
        const SlotWrite write(empty);
        // relaxed: SlotWrite puts them in order for the readers.
        empty.occupied().store(0, std::memory_order_relaxed);
        empty.freq().store(0, std::memory_order_relaxed);
    }

    // relaxed, here and in set_freq: freq is only a hint for the eviction policy. If a reader's
    // update gets lost, or lands on a key that has just taken over the slot, the policy decides
    // slightly differently, and nothing else happens.
    std::uint64_t freq(std::size_t position) const {
        return slot(position).freq().load(std::memory_order_relaxed);
    }
    void set_freq(std::size_t position, std::uint64_t freq) {
        slot(position).freq().store(freq, std::memory_order_relaxed);
    }

    // ---- For tests ----
    std::size_t slot_count() const { return slots_; }
    std::size_t home_of(std::uint64_t key) const { return mix(key) & (slots_ - 1); }

private:
    enum class SlotRead { kHit, kMiss, kOtherKey };

    SlotRead read_slot(Slot slot, std::uint64_t key, std::span<std::byte> out) {
        // If the slot keeps changing, or its writer was descheduled in the middle, give up and
        // report a miss. This limit is what makes "readers never block" true.
        for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
            if (const std::optional<Header> header = try_read_header(slot)) {
                if (!header->occupied) return SlotRead::kMiss;
                if (header->key != key) return SlotRead::kOtherKey;
                if (try_read_value(slot, *header, out)) {
                    count_hit(slot);
                    return SlotRead::kHit;
                }
            }
            cpu_relax();
        }
        return SlotRead::kMiss;
    }

    static void count_hit(Slot slot) {
        // relaxed: see freq(). A load and a store, not an atomic increment: losing an update is
        // fine, and an increment would be much more expensive.
        const std::uint64_t freq = slot.freq().load(std::memory_order_relaxed);
        // Not writing at 3 matters. A popular key is read by all cores at once, and a store would
        // take the cache line away from the others each time. Without a store they can share it.
        if (freq < 3) slot.freq().store(freq + 1, std::memory_order_relaxed);
    }

    void store_value(Slot target, std::span<const std::byte> value) {
        for (std::size_t i = 0; i < value_words_; ++i) {
            std::uint64_t word;
            std::memcpy(&word, value.data() + 8 * i, 8);
            // relaxed: the caller's SlotWrite puts it in order.
            target.value(i).store(word, std::memory_order_relaxed);
        }
    }

    void copy_entry(Slot from, Slot to) {
        const SlotWrite write(to);
        // relaxed: the loads are the writer's own data (freq: see freq()), and SlotWrite puts the
        // stores in order for the readers.
        const auto copy_word = [](std::atomic<std::uint64_t>& a, std::atomic<std::uint64_t>& b) {
            b.store(a.load(std::memory_order_relaxed), std::memory_order_relaxed);
        };
        copy_word(from.occupied(), to.occupied());
        copy_word(from.key(), to.key());
        copy_word(from.freq(), to.freq());  // a moved entry keeps its hits
        for (std::size_t i = 0; i < value_words_; ++i) copy_word(from.value(i), to.value(i));
    }

    Slot slot(std::size_t position) const { return Slot(&lines_[position * lines_per_slot_]); }

    // relaxed, both: only called by the writer, which reads its own data.
    bool occupied(std::size_t position) const {
        return slot(position).occupied().load(std::memory_order_relaxed) == 1;
    }
    std::uint64_t key_at(std::size_t position) const {
        return slot(position).key().load(std::memory_order_relaxed);
    }

    std::size_t next(std::size_t position) const { return (position + 1) & (slots_ - 1); }
    // How many steps forward it is from a to b, going round the end of the table.
    std::size_t distance(std::size_t a, std::size_t b) const { return (b - a) & (slots_ - 1); }

    static constexpr int kMaxAttempts = 64;

    // These four never change after construction, so readers can use them without any ordering.
    std::size_t slots_;  // a power of two
    std::size_t value_words_;
    std::size_t lines_per_slot_;
    mutable std::vector<CacheLine> lines_;  // mutable: a Slot gives access for reading and writing
};

}  // namespace belady

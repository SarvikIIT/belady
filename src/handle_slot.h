// handle_slot.h: one entry of the handle cache, and who may touch it when.
//
// Version 2 copies values out of the cache, which is too expensive for large blocks. Here a reader
// gets a pointer to the object inside the cache instead. So the object must not be destroyed while
// anyone still uses it, and each slot counts its readers.
//
// Everything that decides about a slot's life is in one atomic word, so that it changes together:
//
//   bits 63..4   references: how many readers hold the entry
//   bits  3..2   freq: S3-FIFO's counter, 0 to 3
//   bits  1..0   state
//
//             insert               evict, erase (only with 0 references)
//   Empty ------------> Visible ------------------------------------------> Busy ---> Empty
//                          |                                                 ^
//                          | erase, while readers still hold it              | last reader leaves
//                          v                                                 |
//                       Erased ----------------------------------------------+
//
// The rule for readers: look at the key, raise the count, then LOOK AGAIN. Before the count is
// raised, nothing stops the slot from being reused for another key, so the first look proves
// nothing. After it, the entry can't change any more, so the second look is reliable.
//
// This is the protocol of RocksDB's HyperClockCache (cache/clock_cache.h), a little simplified: it
// keeps two counters in the word, and gets its version of freq out of them. We keep one counter and
// freq. All transitions except raising and lowering the count happen under the shard's lock.
//
// tests/litmus/refcount*.litmus check the orders with a model checker.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace belady {

struct Key128 {
    std::uint64_t high = 0;
    std::uint64_t low = 0;
    bool operator==(const Key128&) const = default;
};

enum class SlotState : std::uint64_t { kEmpty = 0, kBusy = 1, kVisible = 2, kErased = 3 };

// The parts of the atomic word.
namespace slot_word {
inline constexpr std::uint64_t kStateMask = 3;
inline constexpr std::uint64_t kOneFreq = 1 << 2;
inline constexpr std::uint64_t kOneRef = 1 << 4;

constexpr SlotState state(std::uint64_t word) {
    return SlotState(word & kStateMask);
}
constexpr std::uint64_t freq(std::uint64_t word) {
    return (word >> 2) & 3;
}
constexpr std::uint64_t refs(std::uint64_t word) {
    return word >> 4;
}
constexpr std::uint64_t make(SlotState state, std::uint64_t freq, std::uint64_t refs) {
    return std::uint64_t(state) | freq * kOneFreq | refs * kOneRef;
}
constexpr std::uint64_t with_state(std::uint64_t word, SlotState state) {
    return (word & ~kStateMask) | std::uint64_t(state);
}
}  // namespace slot_word

// One cache line, so that readers of different entries don't slow each other down.
struct alignas(64) HandleSlot {
    std::atomic<std::uint64_t> word{0};  // 0 is: Empty, no references

    // Atomic only because readers look at the key once before they hold a reference.
    std::atomic<std::uint64_t> key_high{0};
    std::atomic<std::uint64_t> key_low{0};

    // Written while the slot is Busy or Empty, constant while it is Visible or Erased. So whoever
    // holds a reference may read these three without any further care.
    void* object = nullptr;
    const void* tag = nullptr;  // belongs to the caller. RocksDB's adapter keeps its helper here
    std::size_t charge = 0;

    // Only for the holder of the shard's lock.
    std::uint64_t generation = 0;  // which insert this is. 0: not in a queue
    // How many entries were stored behind this slot because it was taken when they came. A search
    // may stop at a slot where this is 0. See HandleCache::lookup.
    std::atomic<std::uint32_t> passed_by{0};
    bool in_main = false;

    // True for an entry that lives on the heap and not in the table. Never changes.
    bool standalone = false;

    Key128 key() const {
        // relaxed: a caller that relies on the answer holds a reference or the lock, and the way it
        // got that already orders these loads after the stores.
        return {key_high.load(std::memory_order_relaxed), key_low.load(std::memory_order_relaxed)};
    }
};
static_assert(sizeof(HandleSlot) == 64);

// ---- Readers. No lock. ----

enum class RefResult {
    kHit,         // the caller now holds a reference to the entry it wanted
    kMiss,        // no reference
    kWrongEntry,  // the caller holds a reference to something else and must drop it
};

inline RefResult try_ref(HandleSlot& slot, const Key128& key) {
    using namespace slot_word;
    // First look. It only saves work: without it, passing by a slot would write to its cache line.
    // relaxed: whatever it says is checked again below.
    if (state(slot.word.load(std::memory_order_relaxed)) != SlotState::kVisible ||
        slot.key() != key) {
        return RefResult::kMiss;
    }
    // acquire: pairs with the release store in publish(). If we got a reference to an entry, we
    // also see its key and object, and not what was in the slot before.
    const std::uint64_t before = slot.word.fetch_add(kOneRef, std::memory_order_acquire);
    if (state(before) == SlotState::kEmpty || state(before) == SlotState::kBusy) {
        // The entry went away since the first look. Our +1 counts for nothing, and must not be
        // taken back: the next publish() overwrites the whole word, perhaps before we get there.
        // See tests/litmus/refcount_stray*.litmus.
        return RefResult::kMiss;
    }
    // Second look, now with a reference: this entry can't go away any more.
    if (state(before) == SlotState::kErased || slot.key() != key) return RefResult::kWrongEntry;
    if (freq(before) < 3) {
        std::uint64_t expected = before + kOneRef;
        // relaxed: freq is only a hint for the eviction policy. One attempt is enough: if another
        // thread changed the word in between, this hit isn't counted, and nothing else happens.
        slot.word.compare_exchange_strong(expected, expected + kOneFreq, std::memory_order_relaxed);
    }
    return RefResult::kHit;
}

// Gives a reference back. Returns true if it was the last one to an entry that has been erased: the
// caller must then see to it that the entry is freed.
inline bool drop_ref(HandleSlot& slot) {
    // release: pairs with the acquire in try_claim(). Everything we did with the object happens
    // before the thread that destroys it starts to do so.
    const std::uint64_t before = slot.word.fetch_sub(slot_word::kOneRef, std::memory_order_release);
    return slot_word::refs(before) == 1 && slot_word::state(before) == SlotState::kErased;
}

// ---- Writers. The caller holds the shard's lock. ----

// Takes the slot away from the readers (state -> Busy), if it is in state `from` and nobody holds a
// reference. From then on, the caller is the only one who touches the entry.
inline bool try_claim(HandleSlot& slot, SlotState from) {
    using namespace slot_word;
    // relaxed: only a first guess. The exchange checks it.
    std::uint64_t word = slot.word.load(std::memory_order_relaxed);
    while (state(word) == from && refs(word) == 0) {
        // acquire: pairs with the release in drop_ref() of every reader that has left. The later
        // increments and decrements of others don't break that pairing, because they are atomic
        // read-modify-write operations ("release sequence").
        // relaxed on failure: we only try again.
        if (slot.word.compare_exchange_weak(word, with_state(word, SlotState::kBusy),
                                            std::memory_order_acquire, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

// Visible -> Erased, so that no new reader finds it. The last reader to leave frees it.
inline void hide(HandleSlot& slot) {
    // fetch_or, because Visible is 2 and Erased is 3: it can't disturb the counts.
    // relaxed: it publishes no data, and the entry itself doesn't change.
    static_assert((std::uint64_t(SlotState::kVisible) | 1) == std::uint64_t(SlotState::kErased));
    slot.word.fetch_or(1, std::memory_order_relaxed);
}

// The slot must be Empty and its fields already filled in.
inline void publish(HandleSlot& slot, std::uint64_t freq, std::uint64_t refs) {
    // release: pairs with the acquire in try_ref(). Who sees Visible also sees the fields. It
    // overwrites the word, including any stray +1 from readers that came too late.
    slot.word.store(slot_word::make(SlotState::kVisible, freq, refs), std::memory_order_release);
}

}  // namespace belady

// seqlock.h: one slot of the cache table, and how to read it while somebody may be writing it.
//
// A seqlock ("sequence lock") lets readers run without ever writing to the lock. Each slot has a
// sequence number. The writer makes it odd before changing the slot and even again afterwards. A
// reader copies the data and then checks that the number is still the same even number as before.
// If it isn't, the copy may be a mix of old and new, and the reader throws it away.
//
//   writer (holds the shard's lock)          reader (holds nothing)
//   -------------------------------          ----------------------
//   seq = s + 1        relaxed               s1 = seq            acquire
//   ---- release fence ----                  copy the data       relaxed
//   write the data     relaxed               ---- acquire fence ----
//   seq = s + 2        release               s2 = seq            relaxed
//                                            valid if s1 == s2 and s1 is even
//
// It follows Hans Boehm, "Can Seqlocks Get Along With Programming Language Memory Models?" (MSPC
// 2012). Two things are easy to get wrong:
//
// - The data must be atomic, although a reader discards a bad copy. A plain read during a write is
// a
//   data race, and that is undefined behaviour even if the result is never used.
// - The writer needs the fence. "seq = s + 1" with release order is not enough: release keeps
// earlier
//   writes from moving below it, but the data is written later and could move above it.
//
// Tests can't show that the fences are right (x86 hides the mistake, and ThreadSanitizer sees only
// atomics), so tests/litmus/ checks them with a model checker. docs/atomics.md explains each order.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace belady {

struct alignas(64) CacheLine {
    std::atomic<std::uint64_t> words[8];
};

// A slot is a run of cache lines in one big array, because the value size is only known at runtime.
// This class gives the words their names. It is as small as a pointer, and is passed by value.
//
//   word  0      1          2     3      4 ...
//         seq    occupied   key   freq   the value
//
// Everything is a 64-bit atomic. Using part of a word as a smaller atomic would be undefined.
class Slot {
public:
    static constexpr std::size_t kHeaderWords = 4;

    static std::size_t lines_needed(std::size_t value_words) {
        return (kHeaderWords + value_words + 7) / 8;
    }

    explicit Slot(CacheLine* first_line) : lines_(first_line) {}

    std::atomic<std::uint64_t>& seq() const { return word(0); }
    std::atomic<std::uint64_t>& occupied() const { return word(1); }  // 0 or 1, so any key is valid
    std::atomic<std::uint64_t>& key() const { return word(2); }
    std::atomic<std::uint64_t>& freq() const { return word(3); }  // S3-FIFO's counter, 0 to 3
    std::atomic<std::uint64_t>& value(std::size_t i) const { return word(kHeaderWords + i); }

private:
    std::atomic<std::uint64_t>& word(std::size_t i) const { return lines_[i / 8].words[i % 8]; }

    CacheLine* lines_;
};

// ---- Reader. No lock needed. ----

struct Header {
    std::uint64_t seq;
    bool occupied;
    std::uint64_t key;
};

// The end of every read: true if nobody has started to write the slot since `seq` was read.
inline bool still_valid(Slot slot, std::uint64_t seq) {
    // The acquire fence pairs with the writer's release fence. If any relaxed load before this
    // fence saw data of a write, then the load after it also sees that write's odd number or a
    // later one, so the comparison fails.
    std::atomic_thread_fence(std::memory_order_acquire);
    // relaxed: the fence above already keeps this load after the loads of the data.
    return slot.seq().load(std::memory_order_relaxed) == seq;
}

// Reads whether the slot is used and by which key, without touching the value. Returns nothing if a
// write got in the way.
inline std::optional<Header> try_read_header(Slot slot) {
    // acquire: pairs with the release store at the end of a write. If we see its even number, we
    // also see everything it wrote, and not older data.
    const std::uint64_t seq = slot.seq().load(std::memory_order_acquire);
    if (seq % 2 == 1) return std::nullopt;
    // relaxed: the order comes from the acquire load above and from the fence in still_valid.
    const Header header{seq, slot.occupied().load(std::memory_order_relaxed) == 1,
                        slot.key().load(std::memory_order_relaxed)};
    if (!still_valid(slot, seq)) return std::nullopt;
    return header;
}

// Copies the value that belongs to a header read before. Returns false if the slot has changed
// since then; `out` then holds garbage. The key needs no second check: it can't change unless seq
// does.
inline bool try_read_value(Slot slot, const Header& header, std::span<std::byte> out) {
    for (std::size_t i = 0; i < out.size() / 8; ++i) {
        // relaxed: as in try_read_header.
        const std::uint64_t word = slot.value(i).load(std::memory_order_relaxed);
        std::memcpy(out.data() + 8 * i, &word, 8);
    }
    return still_valid(slot, header.seq);
}

// ---- Writer. Only one at a time: the caller holds the shard's lock. ----

// Everything between the constructor and the destructor is one write to the slot.
class SlotWrite {
public:
    explicit SlotWrite(Slot slot)
        // relaxed: only the holder of the lock changes seq, and the lock orders the writers.
        : seq_(slot.seq()), before_(seq_.load(std::memory_order_relaxed)) {
        // relaxed: the fence below orders this store before the data.
        seq_.store(before_ + 1, std::memory_order_relaxed);
        // release: a reader that sees any of the data written after this fence, and then executes
        // its acquire fence, must also see the odd number stored before it.
        std::atomic_thread_fence(std::memory_order_release);
    }

    ~SlotWrite() {
        // release: a reader that sees this even number also sees all the data written before it.
        seq_.store(before_ + 2, std::memory_order_release);
    }

    SlotWrite(const SlotWrite&) = delete;
    SlotWrite& operator=(const SlotWrite&) = delete;

private:
    std::atomic<std::uint64_t>& seq_;
    std::uint64_t before_;
};

}  // namespace belady

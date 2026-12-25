// ring.h: a FIFO queue of keys with a fixed capacity, stored in one preallocated array.
//
// S3-FIFO is made of three of these: the small, the main and the ghost queue. The paper (section
// 4.2) prefers rings to linked lists: no pointers per entry, no allocation, and the entries lie
// next to each other in memory. It uses "head" for the newest end and "tail" for the oldest.
//
// Not thread-safe: in the concurrent caches a ring is only touched under its shard's lock.
#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace belady {

class Ring {
public:
    explicit Ring(std::size_t capacity) : slots_(capacity) {}

    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    bool full() const { return size_ == slots_.size(); }

    // Adds a key at the head (the newest end).
    void push(std::uint64_t key) {
        assert(!full());
        slots_[wrap(tail_ + size_)] = key;
        ++size_;
    }

    // Removes and returns the key at the tail (the oldest end).
    std::uint64_t pop() {
        assert(!empty());
        const std::uint64_t key = slots_[tail_];
        tail_ = wrap(tail_ + 1);
        --size_;
        return key;
    }

    // Linear search. Only for tests.
    bool contains(std::uint64_t key) const {
        for (std::size_t i = 0; i < size_; ++i) {
            if (slots_[wrap(tail_ + i)] == key) return true;
        }
        return false;
    }

private:
    // Positions are always below twice the capacity, so one subtraction is enough. This avoids a
    // division, and capacities don't have to be powers of two.
    std::size_t wrap(std::size_t position) const {
        return position < slots_.size() ? position : position - slots_.size();
    }

    std::vector<std::uint64_t> slots_;
    std::size_t tail_ = 0;  // where the oldest key is
    std::size_t size_ = 0;
};

}  // namespace belady

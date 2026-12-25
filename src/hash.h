// hash.h: turns a key into a shard number and a table position, and splits the capacity.
//
// Keys are often small consecutive numbers. The mixer spreads them over all 64 bits, so that every
// bit of the result depends on every bit of the key. The shard number comes from the highest bits
// and the position in the shard's table (slot_table.h) from the lowest, so the two are independent.
// If both used the same bits, all keys of a shard would crowd into one part of its table.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace belady {

// The finalizer of splitmix64 (Steele, Lea and Flood, OOPSLA 2014, with Stafford's constants).
// It is a bijection: different keys always give different hashes.
constexpr std::uint64_t mix(std::uint64_t key) {
    key = (key ^ (key >> 30)) * 0xbf58476d1ce4e5b9;
    key = (key ^ (key >> 27)) * 0x94d049bb133111eb;
    return key ^ (key >> 31);
}

// How the keys and the capacity are divided over a power-of-two number of shards.
class Sharding {
public:
    Sharding(std::size_t capacity, std::size_t shards) : capacity_(capacity), shards_(shards) {
        if (!std::has_single_bit(shards)) {
            throw std::invalid_argument("the number of shards must be a power of two");
        }
        if (capacity < shards) throw std::invalid_argument("every shard needs at least 1 entry");
    }

    std::size_t count() const { return shards_; }

    std::size_t shard_of(std::uint64_t hash) const {
        // Shifting a 64-bit number by 64 is undefined, so 1 shard is a special case.
        return shards_ == 1 ? 0 : hash >> (64 - std::countr_zero(shards_));
    }

    // Even shares. If the division leaves a remainder, the first shards get one entry more.
    std::size_t capacity_of(std::size_t shard) const {
        return capacity_ / shards_ + (shard < capacity_ % shards_ ? 1 : 0);
    }

private:
    std::size_t capacity_;
    std::size_t shards_;
};

}  // namespace belady

// lru.cpp: hash map plus linked list. See lru.h for the overview.
#include "lru.h"

#include <algorithm>
#include <cassert>
#include <stdexcept>

namespace belady {

Lru::Lru(std::size_t capacity, std::size_t value_size)
    : capacity_(capacity), value_size_(value_size) {
    if (capacity == 0) throw std::invalid_argument("Lru: capacity must be at least 1");
    by_key_.reserve(capacity);
}

bool Lru::get(std::uint64_t key, std::span<std::byte> out) {
    assert(out.size() == value_size_);
    const auto found = by_key_.find(key);
    if (found == by_key_.end()) return false;
    // splice relinks the node at the front. Nothing is copied, and iterators stay valid.
    recency_.splice(recency_.begin(), recency_, found->second);
    std::ranges::copy(found->second->value, out.begin());
    return true;
}

bool Lru::put(std::uint64_t key, std::span<const std::byte> value) {
    assert(value.size() == value_size_);
    if (const auto found = by_key_.find(key); found != by_key_.end()) {
        recency_.splice(recency_.begin(), recency_, found->second);
        std::ranges::copy(value, found->second->value.begin());
        return true;
    }
    if (by_key_.size() == capacity_) {
        by_key_.erase(recency_.back().key);
        recency_.pop_back();
        ++stats_.evictions;
    }
    recency_.push_front(Entry{key, {value.begin(), value.end()}});
    by_key_.emplace(key, recency_.begin());
    ++stats_.inserts;
    return true;
}

}  // namespace belady

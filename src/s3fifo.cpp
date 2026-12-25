// s3fifo.cpp: Algorithm 1 of the S3-FIFO paper. See s3fifo.h for the overview.
//
// Function names follow the pseudocode: evict = EVICT, evict_from_small = EVICTS,
// evict_from_main = EVICTM. The places where the pseudocode leaves a choice open (what "full"
// means, the size of G, the paper's prose saying something else) are listed in docs/decisions.md.
#include "s3fifo.h"

#include <algorithm>
#include <cassert>
#include <stdexcept>

namespace belady {

namespace {
constexpr std::uint8_t kMaxFreq = 3;  // two bits per entry in the paper
}  // namespace

// The rings for S and M can each hold the whole cache. S really does while the cache fills up for
// the first time, because nothing is evicted before it is full. In tiny caches M can too.
// G holds as many keys as M's share of the cache: 90%, rounded down.
S3Fifo::S3Fifo(std::size_t capacity, std::size_t value_size)
    : capacity_(capacity),
      value_size_(value_size),
      small_(capacity),
      main_(capacity),
      ghost_(9 * capacity / 10) {
    if (capacity == 0) throw std::invalid_argument("S3Fifo: capacity must be at least 1");
    entries_.reserve(capacity);
}

bool S3Fifo::get(std::uint64_t key, std::span<std::byte> out) {
    assert(out.size() == value_size_);
    const auto found = entries_.find(key);
    if (found == entries_.end()) return false;
    Entry& entry = found->second;
    entry.freq = std::min<std::uint8_t>(entry.freq + 1, kMaxFreq);
    std::ranges::copy(entry.value, out.begin());
    return true;
}

bool S3Fifo::put(std::uint64_t key, std::span<const std::byte> value) {
    assert(value.size() == value_size_);
    if (const auto found = entries_.find(key); found != entries_.end()) {
        std::ranges::copy(value, found->second.value.begin());
        return true;
    }
    while (entries_.size() >= capacity_) evict();
    // Looked up after evicting, as in the pseudocode: the eviction may just have pushed this key
    // out of G.
    if (ghost_keys_.contains(key)) {
        main_.push(key);
    } else {
        small_.push(key);
    }
    // Upgrade path: this allocates on every insert. Reusing the evicted entry's memory would
    // avoid that.
    entries_.emplace(key, Entry{0, {value.begin(), value.end()}});
    ++stats_.inserts;
    return true;
}

void S3Fifo::evict() {
    // "S.size >= 0.1 * cache size" without floating point, so there is nothing to round.
    if (10 * small_.size() >= capacity_) {
        evict_from_small();
    } else {
        evict_from_main();
    }
}

// Takes keys from the tail of S until one is evicted. Keys that were hit more than once move to M.
// May also end without evicting anything, when every key moved to M. Then put() calls evict()
// again, and since S is empty it evicts from M.
void S3Fifo::evict_from_small() {
    while (!small_.empty()) {
        const std::uint64_t key = small_.pop();
        const auto found = entries_.find(key);
        if (found->second.freq <= 1) {
            entries_.erase(found);
            ++stats_.evictions;
            remember_in_ghost(key);
            return;
        }
        main_.push(key);  // keeps its freq, as in the pseudocode
        // "M is full" means that it has reached its 90% share.
        if (10 * main_.size() >= 9 * capacity_) evict_from_main();
    }
}

// Evicts the first key from the tail of M whose freq is 0. The others go back to the head with
// freq - 1, so a key that was hit often survives a few rounds.
void S3Fifo::evict_from_main() {
    // With one thread this limit is never reached: each freq is at most 3, so after 3 reinsertions
    // per key all of them are 0. In the concurrent cache, readers can raise freq during the scan,
    // and without a limit the writer could go round for a long time while holding the lock.
    std::size_t reinsertions_left = 3 * main_.size();
    while (!main_.empty()) {
        const std::uint64_t key = main_.pop();
        const auto found = entries_.find(key);
        if (found->second.freq == 0 || reinsertions_left == 0) {
            entries_.erase(found);
            ++stats_.evictions;
            return;
        }
        --found->second.freq;
        --reinsertions_left;
        main_.push(key);
    }
}

// The key can't be in G already: a key only enters S if it is not in G, and only keys from S are
// added to G.
void S3Fifo::remember_in_ghost(std::uint64_t key) {
    if (ghost_.full()) {
        if (ghost_.empty()) return;  // a cache with 1 entry has room for 0 ghosts
        ghost_keys_.erase(ghost_.pop());
    }
    ghost_.push(key);
    ghost_keys_.insert(key);
}

std::optional<int> S3Fifo::freq(std::uint64_t key) const {
    const auto found = entries_.find(key);
    if (found == entries_.end()) return std::nullopt;
    return found->second.freq;
}

}  // namespace belady

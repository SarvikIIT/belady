// policy_test.cpp: the rules of S3-FIFO and LRU, one test per rule.
//
// tests/exact_sequence.py compares whole traces with the Python references. These tests are the
// readable version: when a rule breaks, its name says which one.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "belady_min.h"
#include "lru.h"
#include "s3fifo.h"

namespace belady {
namespace {

template <typename Policy>
void put(Policy& cache, std::uint64_t key, std::uint64_t value) {
    ASSERT_TRUE(cache.put(key, std::as_bytes(std::span(&value, 1))));
}

template <typename Policy>
std::optional<std::uint64_t> get(Policy& cache, std::uint64_t key) {
    std::uint64_t value = 0;
    if (!cache.get(key, std::as_writable_bytes(std::span(&value, 1)))) return std::nullopt;
    return value;
}

void hit(S3Fifo& cache, std::uint64_t key, int times) {
    for (int i = 0; i < times; ++i) ASSERT_TRUE(get(cache, key).has_value());
}

// ---- S3-FIFO ----

TEST(S3Fifo, HitRaisesFreqUpToThree) {
    S3Fifo cache(10, 8);
    put(cache, 1, 0);
    EXPECT_EQ(cache.freq(1), 0);
    for (const int expected : {1, 2, 3, 3, 3}) {
        hit(cache, 1, 1);
        EXPECT_EQ(cache.freq(1), expected);
    }
}

TEST(S3Fifo, SmallTailWithFreqAtMostOneGoesToGhost) {
    S3Fifo cache(3, 8);
    for (std::uint64_t key : {1, 2, 3}) put(cache, key, key);
    hit(cache, 1, 1);  // one hit is not enough to be promoted
    put(cache, 4, 4);
    EXPECT_EQ(cache.freq(1), std::nullopt);
    EXPECT_TRUE(cache.in_ghost(1));
    EXPECT_FALSE(cache.in_main(1));
}

TEST(S3Fifo, SmallTailWithFreqTwoMovesToMainAndKeepsItsFreq) {
    S3Fifo cache(3, 8);
    for (std::uint64_t key : {1, 2, 3}) put(cache, key, key);
    hit(cache, 1, 2);
    put(cache, 4, 4);  // 1 moves to M, then 2 is evicted
    EXPECT_TRUE(cache.in_main(1));
    EXPECT_EQ(cache.freq(1), 2);
    EXPECT_TRUE(cache.in_ghost(2));
    EXPECT_EQ(cache.size(), 3u);
}

TEST(S3Fifo, MissOnAGhostKeyGoesToMain) {
    S3Fifo cache(3, 8);
    for (std::uint64_t key : {1, 2, 3, 4}) put(cache, key, key);
    ASSERT_TRUE(cache.in_ghost(1));
    put(cache, 1, 1);
    EXPECT_TRUE(cache.in_main(1));
    EXPECT_EQ(cache.freq(1), 0);
    EXPECT_TRUE(cache.in_ghost(1));  // Algorithm 1 doesn't remove it; it leaves in FIFO order
}

TEST(S3Fifo, GhostForgetsItsOldestKeyWhenFull) {
    S3Fifo cache(3, 8);  // room for 9 * 3 / 10 = 2 ghosts
    for (std::uint64_t key = 1; key <= 6; ++key) put(cache, key, key);
    EXPECT_FALSE(cache.in_ghost(1));
    EXPECT_TRUE(cache.in_ghost(2));
    EXPECT_TRUE(cache.in_ghost(3));
}

TEST(S3Fifo, MainReinsertsWithFreqMinusOneAndEvictsAtZero) {
    S3Fifo cache(2, 8);
    put(cache, 1, 1);
    put(cache, 2, 2);
    hit(cache, 1, 3);
    hit(cache, 2, 2);
    // Both move to M. That fills it, and the scan from the tail goes 1:2, 2:1, 1:1, 2:0, 1:0,
    // and then finds 2 with freq 0.
    put(cache, 3, 3);
    EXPECT_EQ(cache.freq(2), std::nullopt);
    EXPECT_FALSE(cache.in_ghost(2));  // only keys from S are remembered
    EXPECT_EQ(cache.freq(1), 0);
    EXPECT_TRUE(cache.in_main(1));
}

// A surprise in Algorithm 1: when a promotion fills M, evictM evicts one key, and then the loop in
// evictS still goes on until it has evicted one from S. So one insert can evict two keys, and the
// cache is briefly one entry below its capacity. It takes a capacity of at least 10: M must reach
// 90% while S still holds a key.
TEST(S3Fifo, OneInsertCanEvictTwoKeys) {
    S3Fifo cache(10, 8);
    for (std::uint64_t key = 1; key <= 10; ++key) put(cache, key, key);
    for (std::uint64_t key = 1; key <= 9; ++key) hit(cache, key, 2);
    put(cache, 11, 11);  // 1 to 9 move to M, which evicts 1; then 10 goes from S to G
    EXPECT_EQ(cache.freq(1), std::nullopt);
    EXPECT_FALSE(cache.in_ghost(1));
    EXPECT_TRUE(cache.in_ghost(10));
    EXPECT_EQ(cache.stats().evictions, 2u);
    EXPECT_EQ(cache.size(), 9u);
}

TEST(S3Fifo, OverwriteKeepsFreqAndQueue) {
    S3Fifo cache(3, 8);
    put(cache, 1, 100);
    hit(cache, 1, 2);
    put(cache, 1, 200);
    EXPECT_EQ(cache.freq(1), 2);
    EXPECT_EQ(get(cache, 1), 200u);
    EXPECT_EQ(cache.size(), 1u);
    EXPECT_EQ(cache.stats().inserts, 1u);
}

// ---- LRU ----

TEST(Lru, EvictsTheLeastRecentlyUsed) {
    Lru cache(3, 8);
    for (std::uint64_t key : {1, 2, 3}) put(cache, key, key);
    EXPECT_EQ(get(cache, 1), 1u);  // now 2 is the oldest
    put(cache, 4, 4);
    EXPECT_EQ(get(cache, 2), std::nullopt);
    EXPECT_EQ(get(cache, 1), 1u);
}

TEST(Lru, OverwriteCountsAsUse) {
    Lru cache(2, 8);
    put(cache, 1, 1);
    put(cache, 2, 2);
    put(cache, 1, 100);
    put(cache, 3, 3);
    EXPECT_EQ(get(cache, 1), 100u);
    EXPECT_EQ(get(cache, 2), std::nullopt);
}

// ---- Both ----

template <typename Policy>
class BothPolicies : public testing::Test {};
using Policies = testing::Types<S3Fifo, Lru>;
TYPED_TEST_SUITE(BothPolicies, Policies);

// Random reads and writes on small key ranges. A hit must return the last value written, and the
// size must never exceed the capacity.
TYPED_TEST(BothPolicies, NeverExceedsCapacityAndNeverReturnsAWrongValue) {
    std::mt19937_64 random(1);
    for (const std::size_t capacity : {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 100}) {
        TypeParam cache(capacity, 8);
        std::unordered_map<std::uint64_t, std::uint64_t> last_written;
        for (std::uint64_t step = 0; step < 20'000; ++step) {
            // Squaring makes small keys more likely, so that some keys collect several hits.
            const std::uint64_t r = random() % (2 * capacity + 2);
            const std::uint64_t key = r * r / (2 * capacity + 2);
            if (random() % 2 == 0) {
                put(cache, key, step);
                last_written[key] = step;
            } else if (const auto value = get(cache, key)) {
                ASSERT_EQ(*value, last_written.at(key)) << "capacity " << capacity;
            }
            ASSERT_LE(cache.size(), capacity);
            ASSERT_EQ(cache.stats().inserts - cache.stats().evictions, cache.size());
        }
    }
}

TYPED_TEST(BothPolicies, EveryKeyIsValid) {
    TypeParam cache(2, 8);
    const std::uint64_t largest = std::numeric_limits<std::uint64_t>::max();
    EXPECT_EQ(get(cache, 0), std::nullopt);
    put(cache, 0, 7);
    put(cache, largest, 8);
    EXPECT_EQ(get(cache, 0), 7u);
    EXPECT_EQ(get(cache, largest), 8u);
}

TYPED_TEST(BothPolicies, RejectsCapacityZero) {
    EXPECT_THROW(TypeParam(0, 8), std::invalid_argument);
}

// ---- Belady's MIN ----

// The page-replacement example used in most operating systems textbooks: 20 requests and 3 frames
// give 9 faults with the optimal policy.
TEST(BeladyMin, MatchesTheTextbookExample) {
    const std::vector<std::uint64_t> trace = {7, 0, 1, 2, 0, 3, 0, 4, 2, 3,
                                              0, 3, 2, 1, 2, 0, 1, 7, 0, 1};
    const std::vector<bool> hits = belady_min(trace, 3);
    EXPECT_EQ(std::count(hits.begin(), hits.end(), false), 9);
}

}  // namespace
}  // namespace belady

// concurrent_test.cpp: every cache variant under heavy use by many threads.
//
// The caches are tiny, so entries are replaced all the time and slots are reused constantly. Every
// hit is checked: the value must belong to the key that was asked for, and be whole.
#include <gtest/gtest.h>

#include <atomic>
#include <random>
#include <thread>
#include <vector>

#include "checked_value.h"
#include "hash.h"
#include "lock_contention.h"
#include "v2_cache.h"
#include "variants.h"

namespace belady {
namespace {

class EveryVariant : public testing::TestWithParam<std::string> {};
INSTANTIATE_TEST_SUITE_P(Variants, EveryVariant, testing::ValuesIn(variant_names()),
                         [](const auto& variant) {
                             std::string name = variant.param;  // GoogleTest allows no dashes
                             std::erase(name, '-');
                             return name;
                         });

// 8 threads read through one cache. Checks every hit, and that the cache never grows too large.
// `limit_time` stops it after 2 seconds, for locks that collapse on a busy machine.
void stress(Cache& cache, std::size_t capacity, int requests_per_thread, bool limit_time) {
    constexpr int kThreads = 8;
    std::atomic<long> requests{0}, hits{0}, wrong{0}, too_big{0};
    const Deadline deadline;

    std::vector<std::jthread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 random(t);
            std::vector<std::uint64_t> value(8);
            long my_hits = 0, my_wrong = 0, my_too_big = 0;
            int i = 0;
            for (; i < requests_per_thread && !(limit_time && deadline.passed()); ++i) {
                const std::uint64_t key = random() % (5 * capacity / 2);
                if (cache.get(key, std::as_writable_bytes(std::span(value)))) {
                    ++my_hits;
                    my_wrong += !is_value_of(key, value);
                } else {
                    make_value(key, value);
                    cache.put(key, std::as_bytes(std::span(value)));
                }
                if (i % 1000 == 0) my_too_big += cache.size() > capacity;
            }
            // relaxed: only sums. The main thread reads them after joining, which orders
            // everything.
            requests.fetch_add(i, std::memory_order_relaxed);
            hits.fetch_add(my_hits, std::memory_order_relaxed);
            wrong.fetch_add(my_wrong, std::memory_order_relaxed);
            too_big.fetch_add(my_too_big, std::memory_order_relaxed);
        });
    }
    threads.clear();  // joins them

    // relaxed: all other threads have ended.
    EXPECT_EQ(wrong.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(too_big.load(std::memory_order_relaxed), 0);
    EXPECT_GT(hits.load(std::memory_order_relaxed),
              requests.load(std::memory_order_relaxed) / 10);  // it does cache
    EXPECT_LE(cache.size(), capacity);
    EXPECT_EQ(cache.stats().inserts - cache.stats().evictions, cache.size());
}

TEST_P(EveryVariant, NeverReturnsAWrongValueUnderContention) {
    stress(*make_cache(GetParam(), 16, 64, 4), 16, 100'000, true);
}

// The hardest case for the seqlock: one shard with 4 or 16 entries, so that slots change owner all
// the time while they are being read. In total, 10 million requests for each version of put.
class V2Stress : public testing::TestWithParam<std::tuple<std::size_t, bool>> {};
INSTANTIATE_TEST_SUITE_P(ReusedSlots, V2Stress,
                         testing::Combine(testing::Values(4, 16), testing::Bool()));

TEST_P(V2Stress, FiveMillionRequests) {
    const auto [capacity, drop_when_busy] = GetParam();
    V2Cache cache(capacity, 64, 1, drop_when_busy);
    stress(cache, capacity, 5'000'000 / 8, false);
}

TEST_P(EveryVariant, RejectsBadShardCounts) {
    EXPECT_THROW(make_cache(GetParam(), 100, 64, 3), std::invalid_argument);
    EXPECT_THROW(make_cache(GetParam(), 3, 64, 4), std::invalid_argument);
}

TEST(Sharding, SplitsTheCapacityWithoutLosingAny) {
    const Sharding sharding(103, 8);
    std::size_t total = 0;
    for (std::size_t i = 0; i < 8; ++i) total += sharding.capacity_of(i);
    EXPECT_EQ(total, 103u);
}

TEST(Sharding, SpreadsConsecutiveKeysEvenly) {
    const Sharding sharding(1600, 16);
    std::vector<int> keys(16);
    for (std::uint64_t key = 0; key < 160'000; ++key) ++keys[sharding.shard_of(mix(key))];
    for (const int count : keys) EXPECT_NEAR(count, 10'000, 500);
}

}  // namespace
}  // namespace belady

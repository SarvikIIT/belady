// rocksdb_adapter_test.cpp: the adapters must really store things.
//
// A wrong key size or charge makes RocksDB reject or drop entries without an error that the
// benchmark would notice. It would just look like a slow cache with a low hit ratio.
#include "rocksdb_adapter.h"

#include <gtest/gtest.h>

#include <vector>

#include "checked_value.h"

namespace belady {
namespace {

class RocksdbAdapter : public testing::TestWithParam<const char*> {};
INSTANTIATE_TEST_SUITE_P(Caches, RocksdbAdapter, testing::Values("rocksdb-lru", "rocksdb-hcc"),
                         [](const auto& cache) {
                             return std::string(cache.param) == "rocksdb-lru" ? "lru" : "hcc";
                         });

TEST_P(RocksdbAdapter, StoresAndHoldsTheAskedNumberOfEntries) {
    constexpr std::size_t kCapacity = 10'000;
    const auto cache = make_rocksdb_cache(GetParam(), kCapacity, 64, 1);
    if (cache == nullptr) GTEST_SKIP() << "this RocksDB version doesn't have it";
    std::vector<std::uint64_t> value(8);
    const auto bytes = std::as_writable_bytes(std::span(value));
    for (std::uint64_t key = 0; key < 5 * kCapacity; ++key) {
        make_value(key, value);
        ASSERT_TRUE(cache->put(key, bytes));
        ASSERT_TRUE(cache->get(key, bytes)) << "key " << key;
        ASSERT_TRUE(is_value_of(key, value));
    }
    EXPECT_FALSE(cache->get(999'999'999, bytes));
    EXPECT_LE(cache->size(), kCapacity);
    EXPECT_GE(cache->size(), kCapacity * 95 / 100);
}

}  // namespace
}  // namespace belady

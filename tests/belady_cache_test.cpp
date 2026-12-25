// belady_cache_test.cpp: our cache as the block cache of a real RocksDB database.
//
// In the preset "debug", RocksDB comes from Ubuntu's package, which is built with its assertions,
// so RocksDB itself checks that we use its handles and helpers correctly. RocksDB's own tests for
// caches run in rocksdb/run_cache_test.sh.
#include "belady_cache.h"

#include <gtest/gtest.h>
#include <rocksdb/convenience.h>
#include <rocksdb/db.h>
#include <rocksdb/filter_policy.h>
#include <rocksdb/options.h>
#include <rocksdb/statistics.h>
#include <rocksdb/table.h>

#include <atomic>
#include <filesystem>
#include <random>
#include <thread>
#include <vector>

namespace belady {
namespace {

using rocksdb::Slice;

std::string key_of(int i) {
    return "key" + std::to_string(1'000'000 + i);
}
std::string value_of(int i) {
    return key_of(i) + std::string(400, static_cast<char>('a' + i % 26));
}

class BeladyCacheInRocksdb : public testing::Test {
protected:
    static constexpr int kKeys = 20'000;  // about 8 MB

    void open(std::shared_ptr<rocksdb::Cache> cache) {
        const auto* const test = testing::UnitTest::GetInstance()->current_test_info();
        path_ = testing::TempDir() + "belady_" + test->name();
        std::filesystem::remove_all(path_);
        rocksdb::BlockBasedTableOptions table;
        table.block_cache = std::move(cache);
        table.cache_index_and_filter_blocks = true;  // so that long-lived handles exist, too
        table.filter_policy.reset(rocksdb::NewBloomFilterPolicy(10));
        rocksdb::Options options;
        options.create_if_missing = true;
        options.use_direct_reads = true;
        options.statistics = rocksdb::CreateDBStatistics();
        options.table_factory.reset(rocksdb::NewBlockBasedTableFactory(table));
        rocksdb::DB* db = nullptr;
        const rocksdb::Status status = rocksdb::DB::Open(options, path_, &db);
        ASSERT_TRUE(status.ok()) << status.ToString();
        db_.reset(db);
        statistics_ = options.statistics;
        for (int i = 0; i < kKeys; ++i) {
            ASSERT_TRUE(db_->Put({}, key_of(i), value_of(i)).ok());
        }
        ASSERT_TRUE(db_->Flush({}).ok());
    }

    // 8 threads read random keys and check every value.
    void read_from_many_threads(int reads_per_thread) {
        std::atomic<int> wrong{0};
        std::vector<std::jthread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                std::mt19937 random(t);
                for (int i = 0; i < reads_per_thread; ++i) {
                    const int key = static_cast<int>(random() % kKeys);
                    std::string value;
                    const rocksdb::Status status = db_->Get({}, key_of(key), &value);
                    // relaxed: only a sum, read after joining.
                    if (!status.ok() || value != value_of(key)) {
                        wrong.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        threads.clear();
        EXPECT_EQ(wrong.load(std::memory_order_relaxed), 0);
    }

    void TearDown() override {
        db_.reset();
        std::filesystem::remove_all(path_);
    }

    std::string path_;
    std::unique_ptr<rocksdb::DB> db_;
    std::shared_ptr<rocksdb::Statistics> statistics_;
};

TEST_F(BeladyCacheInRocksdb, StressEveryReadIsRight) {
    open(new_belady_cache({.capacity = 1 << 20}));  // an eighth of the data
    read_from_many_threads(5'000);
    EXPECT_GT(statistics_->getTickerCount(rocksdb::BLOCK_CACHE_HIT), 0u);
    EXPECT_GT(statistics_->getTickerCount(rocksdb::BLOCK_CACHE_MISS), 0u);
}

// With no room for anything, every read has to live with a standalone handle, or one over the
// capacity. An error from Insert would make these reads fail.
TEST_F(BeladyCacheInRocksdb, StressReadsWorkWithoutAnyCapacity) {
    open(new_belady_cache({.capacity = 1, .num_shard_bits = 0}));
    read_from_many_threads(500);
}

TEST_F(BeladyCacheInRocksdb, IteratorsPinTheirBlocks) {
    const auto cache = new_belady_cache({.capacity = 256 << 10, .num_shard_bits = 0});
    open(cache);
    rocksdb::ReadOptions options;
    options.pin_data = true;
    const std::unique_ptr<rocksdb::Iterator> iterator(db_->NewIterator(options));
    int i = 0;
    for (iterator->SeekToFirst(); iterator->Valid(); iterator->Next(), ++i) {
        ASSERT_EQ(iterator->key(), Slice(key_of(i)));
        ASSERT_EQ(iterator->value(), Slice(value_of(i)));
    }
    EXPECT_TRUE(iterator->status().ok());
    EXPECT_EQ(i, kKeys);
}

TEST(BeladyCache, CanBeCreatedFromAString) {
    register_belady_cache();
    std::shared_ptr<rocksdb::Cache> cache;
    const rocksdb::Status status = rocksdb::Cache::CreateFromString(
        rocksdb::ConfigOptions(), "belady://capacity=1048576;num_shard_bits=2", &cache);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_STREQ(cache->Name(), "BeladyCache");
    EXPECT_EQ(cache->GetCapacity(), 1048576u);
    rocksdb::ConfigOptions strict;
    strict.ignore_unsupported_options = false;  // the default hides the error
    EXPECT_FALSE(rocksdb::Cache::CreateFromString(strict, "belady://size=1", &cache).ok());
}

TEST(BeladyCache, RefusesKeysOfOtherSizes) {
    const auto cache = new_belady_cache({.capacity = 1 << 20});
    EXPECT_TRUE(
        cache->Insert("short", nullptr, &rocksdb::kNoopCacheItemHelper, 1).IsNotSupported());
    EXPECT_EQ(cache->Lookup("short"), nullptr);
}

}  // namespace
}  // namespace belady

// rocksdb_adapter.cpp: runs RocksDB's LRUCache and HyperClockCache in our harness.
//
// Follows include/rocksdb/cache.h and advanced_cache.h of RocksDB 9.11.2. RocksDB's own benchmark
// (cache/cache_bench_tool.cc) uses the same calls: Lookup, use the value, Release, and Insert after
// a miss. docs/decisions.md lists every setting that differs from RocksDB's default.
#include "rocksdb_adapter.h"

#include <rocksdb/advanced_cache.h>
#include <rocksdb/cache.h>

#include <array>
#include <bit>
#include <cassert>
#include <cstring>

namespace belady {

namespace {

// HyperClockCache only accepts keys of 16 bytes. LRUCache gets the same keys, to be fair.
class Key {
public:
    explicit Key(std::uint64_t key) { std::memcpy(bytes_.data(), &key, sizeof key); }
    rocksdb::Slice slice() const { return {bytes_.data(), bytes_.size()}; }

private:
    std::array<char, 16> bytes_{};  // the 8 bytes of the key, then 8 zeros
};

class RocksdbCache : public Cache {
public:
    RocksdbCache(std::shared_ptr<rocksdb::Cache> cache, std::size_t value_size)
        : cache_(std::move(cache)), value_size_(value_size) {}

    bool get(std::uint64_t key, std::span<std::byte> out) override {
        assert(out.size() == value_size_);
        rocksdb::Cache::Handle* handle = cache_->Lookup(Key(key).slice());
        if (handle == nullptr) return false;
        // The handle keeps the entry alive while we copy, even if another thread evicts it.
        std::memcpy(out.data(), cache_->Value(handle), value_size_);
        cache_->Release(handle);
        return true;
    }

    bool put(std::uint64_t key, std::span<const std::byte> value) override {
        assert(value.size() == value_size_);
        auto* copy = new std::byte[value_size_];
        std::memcpy(copy, value.data(), value_size_);
        const rocksdb::Status status =
            cache_->Insert(Key(key).slice(), copy, &helper(), value_size_);
        if (!status.ok()) delete[] copy;  // RocksDB only takes ownership if it succeeds
        return status.ok();
    }

    std::size_t size() const override { return cache_->GetOccupancyCount(); }

    // RocksDB doesn't count these, and counting them here would add a contended counter to it.
    Stats stats() const override { return {}; }

private:
    // Tells RocksDB how to destroy a value that it evicts.
    static const rocksdb::Cache::CacheItemHelper& helper() {
        static const rocksdb::Cache::CacheItemHelper instance(
            rocksdb::CacheEntryRole::kMisc,
            [](rocksdb::Cache::ObjectPtr value, rocksdb::MemoryAllocator*) {
                delete[] static_cast<std::byte*>(value);
            });
        return instance;
    }

    std::shared_ptr<rocksdb::Cache> cache_;
    std::size_t value_size_;
};

void set_common_options(rocksdb::ShardedCacheOptions& options, std::size_t capacity,
                        std::size_t value_size, std::size_t shards) {
    options.capacity = capacity * value_size;
    options.num_shard_bits = std::countr_zero(shards);
    options.strict_capacity_limit = false;
    // By default the bookkeeping of each entry counts as well. With small values it would take more
    // than half of the capacity, and the caches would no longer hold the same number of entries.
    options.metadata_charge_policy = rocksdb::kDontChargeCacheMetadata;
}

}  // namespace

std::unique_ptr<Cache> make_rocksdb_cache(const std::string& name, std::size_t capacity,
                                          std::size_t value_size, std::size_t shards) {
    if (name == "rocksdb-lru") {
        rocksdb::LRUCacheOptions options;
        set_common_options(options, capacity, value_size, shards);
        options.high_pri_pool_ratio = 0.0;  // one plain LRU list
        return std::make_unique<RocksdbCache>(options.MakeSharedCache(), value_size);
    }
#ifdef BELADY_HAVE_HYPER_CLOCK_CACHE
    if (name == "rocksdb-hcc") {
        rocksdb::HyperClockCacheOptions options(capacity * value_size, value_size);
        set_common_options(options, capacity, value_size, shards);
        return std::make_unique<RocksdbCache>(options.MakeSharedCache(), value_size);
    }
#endif
    return nullptr;
}

}  // namespace belady

// v3_cache.h: the handle cache behind the same interface as the other versions, so that the tests
// and the benchmark can compare them.
//
// This isn't how version 3 is meant to be used: here every value is allocated on the heap, and
// still copied out. rocksdb/belady_cache.cpp uses the handles as intended.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "belady/cache.h"
#include "handle_cache.h"
#include "hash.h"

namespace belady {

class V3Cache : public Cache {
public:
    V3Cache(std::size_t capacity, std::size_t value_size, std::size_t shards)
        : value_size_(value_size), cache_(options(Sharding(capacity, shards), capacity)) {}

    bool get(std::uint64_t key, std::span<std::byte> out) override {
        HandleCache::Handle* const handle = cache_.lookup({0, key});
        if (handle == nullptr) return false;
        std::memcpy(out.data(), handle->object, value_size_);
        cache_.release(handle);
        return true;
    }

    bool put(std::uint64_t key, std::span<const std::byte> value) override {
        auto* const copy = new std::byte[value_size_];
        std::memcpy(copy, value.data(), value_size_);
        return cache_.insert({0, key}, copy, nullptr, 1) != HandleCache::Inserted::kDropped;
    }

    std::size_t size() const override { return cache_.entries(); }
    Stats stats() const override {
        const HandleCacheStats stats = cache_.stats();
        return {stats.inserts, stats.evictions};
    }

private:
    // Takes a Sharding only because its constructor rejects a bad number of shards.
    static HandleCacheOptions options(const Sharding& sharding, std::size_t capacity) {
        HandleCacheOptions options;
        options.capacity = capacity;
        options.shards = sharding.count();
        options.destroy = [](void* object, const void*, void*) {
            delete[] static_cast<std::byte*>(object);
        };
        return options;
    }

    std::size_t value_size_;
    HandleCache cache_;
};

}  // namespace belady

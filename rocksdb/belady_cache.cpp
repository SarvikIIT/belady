// belady_cache.cpp: translates between rocksdb::Cache and our HandleCache.
//
// There is no caching logic here. The one decision is what each result of an insert means to
// RocksDB. The block cache returns the status of Insert to the reader, so any error here would make
// the user's Get() fail. See docs/decisions.md.
#include "belady_cache.h"

#include <rocksdb/env.h>
#include <rocksdb/utilities/object_registry.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>

#include "handle_cache.h"

namespace belady {

namespace {

using rocksdb::Slice;
using rocksdb::Status;

constexpr std::size_t kKeySize = sizeof(Key128);

Key128 to_key(const Slice& slice) {
    Key128 key;
    std::memcpy(&key, slice.data(), kKeySize);
    return key;
}

Slice to_slice(const Key128& key) {
    return {reinterpret_cast<const char*>(&key), kKeySize};
}

class BeladyCache final : public rocksdb::Cache {
public:
    explicit BeladyCache(const BeladyCacheOptions& options)
        : print_stats_(options.print_stats), cache_(translate(options, this)) {}

    ~BeladyCache() override {
        if (print_stats_) std::fprintf(stderr, "belady cache: %s\n", describe_stats().c_str());
    }

    const char* Name() const override { return "BeladyCache"; }

    // Ignores the priority (S3-FIFO finds out by itself which blocks are used again) and the
    // compressed copy, which is only for secondary caches.
    Status Insert(const Slice& key, ObjectPtr object, const CacheItemHelper* helper,
                  std::size_t charge, Handle** handle, Priority, const Slice&,
                  rocksdb::CompressionType) override {
        if (handle != nullptr) *handle = nullptr;
        if (key.size() != kKeySize) return Status::NotSupported("BeladyCache needs 16-byte keys");
        HandleCache::Handle* ours = nullptr;
        const HandleCache::Inserted result =
            cache_.insert(to_key(key), object, helper, charge, handle == nullptr ? nullptr : &ours);
        if (handle != nullptr) *handle = to_rocksdb(ours);
        switch (result) {
            case HandleCache::Inserted::kCached:
            case HandleCache::Inserted::kDropped:  // "as if evicted immediately", like LRUCache
                return Status::OK();
            case HandleCache::Inserted::kReplaced:
            case HandleCache::Inserted::kStandalone:  // as HyperClockCache does
                return Status::OkOverwritten();
            case HandleCache::Inserted::kRefused:
                break;
        }
        return Status::MemoryLimit("Insert failed: everything in the cache is in use");
    }

    Handle* CreateStandalone(const Slice& key, ObjectPtr object, const CacheItemHelper* helper,
                             std::size_t charge, bool allow_uncharged) override {
        const Key128 ours = key.size() == kKeySize ? to_key(key) : Key128{};
        HandleCache::Handle* handle = cache_.insert_standalone(ours, object, helper, charge);
        if (handle == nullptr && allow_uncharged) {
            handle = cache_.insert_standalone(ours, object, helper, 0);
        }
        return to_rocksdb(handle);
    }

    // The helper and the context are only for secondary caches.
    Handle* Lookup(const Slice& key, const CacheItemHelper*, CreateContext*, Priority,
                   rocksdb::Statistics*) override {
        return key.size() == kKeySize ? to_rocksdb(cache_.lookup(to_key(key))) : nullptr;
    }

    bool Ref(Handle* handle) override {
        cache_.ref(to_ours(handle));
        return true;
    }
    using rocksdb::Cache::Release;
    bool Release(Handle* handle, bool erase_if_last_ref) override {
        return handle != nullptr && cache_.release(to_ours(handle), erase_if_last_ref);
    }
    ObjectPtr Value(Handle* handle) override { return to_ours(handle)->object; }
    void Erase(const Slice& key) override {
        if (key.size() == kKeySize) cache_.erase(to_key(key));
    }
    // relaxed: every caller gets another number, and that is all it needs.
    std::uint64_t NewId() override { return next_id_.fetch_add(1, std::memory_order_relaxed); }

    void SetCapacity(std::size_t capacity) override { cache_.set_capacity(capacity); }
    void SetStrictCapacityLimit(bool strict) override { cache_.set_strict_capacity(strict); }
    bool HasStrictCapacityLimit() const override { return cache_.strict_capacity(); }
    std::size_t GetCapacity() const override { return cache_.capacity(); }
    std::size_t GetUsage() const override { return cache_.usage(); }
    std::size_t GetUsage(Handle* handle) const override { return to_ours(handle)->charge; }
    std::size_t GetPinnedUsage() const override { return cache_.pinned_usage(); }
    std::size_t GetCharge(Handle* handle) const override { return to_ours(handle)->charge; }
    std::size_t GetOccupancyCount() const override { return cache_.entries(); }
    std::size_t GetTableAddressCount() const override { return cache_.slot_count(); }
    const CacheItemHelper* GetCacheItemHelper(Handle* handle) const override {
        return static_cast<const CacheItemHelper*>(to_ours(handle)->tag);
    }

    void ApplyToAllEntries(const std::function<void(const Slice&, ObjectPtr, std::size_t,
                                                    const CacheItemHelper*)>& callback,
                           const ApplyToAllEntriesOptions&) override {
        cache_.for_each([&](const Key128& key, void* object, const void* tag, std::size_t charge) {
            callback(to_slice(key), object, charge, static_cast<const CacheItemHelper*>(tag));
        });
    }
    void ApplyToHandle(Cache*, Handle* handle,
                       const std::function<void(const Slice&, ObjectPtr, std::size_t,
                                                const CacheItemHelper*)>& callback) override {
        const HandleCache::Handle& ours = *to_ours(handle);
        const Key128 key = ours.key();
        callback(to_slice(key), ours.object, ours.charge,
                 static_cast<const CacheItemHelper*>(ours.tag));
    }
    void EraseUnRefEntries() override { cache_.erase_unreferenced(); }

    std::string GetPrintableOptions() const override {
        return "    table slots: " + std::to_string(cache_.slot_count()) + "\n";
    }
    void ReportProblems(const std::shared_ptr<rocksdb::Logger>& log) const override {
        ROCKSDB_NAMESPACE::Info(log, "BeladyCache: %s", describe_stats().c_str());
    }

private:
    // Handle is an empty struct that every cache fills with its own type like this.
    static Handle* to_rocksdb(HandleCache::Handle* handle) {
        return reinterpret_cast<Handle*>(handle);
    }
    static HandleCache::Handle* to_ours(Handle* handle) {
        return reinterpret_cast<HandleCache::Handle*>(handle);
    }

    static int default_shard_bits(std::size_t capacity) {
        // Like GetDefaultCacheShardBits() for LRUCache: at least 512 KB per shard, at most 64.
        int bits = 0;
        while (bits < 6 && capacity >> (bits + 1) >= 512 * 1024) ++bits;
        return bits;
    }

    static HandleCacheOptions translate(const BeladyCacheOptions& options, BeladyCache* self) {
        HandleCacheOptions ours;
        ours.capacity = options.capacity;
        ours.estimated_charge = std::max<std::size_t>(options.estimated_entry_charge, 1);
        const int bits = options.num_shard_bits >= 0 ? options.num_shard_bits
                                                     : default_shard_bits(options.capacity);
        ours.shards = std::size_t{1} << bits;
        ours.strict_capacity = options.strict_capacity_limit;
        ours.charge_metadata = options.metadata_charge_policy == rocksdb::kFullChargeCacheMetadata;
        ours.destroy_context = self;
        ours.destroy = [](void* object, const void* tag, void* context) {
            const auto* const helper = static_cast<const CacheItemHelper*>(tag);
            if (helper->del_cb == nullptr) return;
            helper->del_cb(object, static_cast<BeladyCache*>(context)->memory_allocator());
        };
        return ours;
    }

    std::string describe_stats() const {
        const HandleCacheStats s = cache_.stats();
        std::ostringstream text;
        text << "inserts=" << s.inserts << " evictions=" << s.evictions
             << " table_full_evictions=" << s.table_full_evictions
             << " standalone_inserts=" << s.standalone_inserts
             << " dropped_inserts=" << s.dropped_inserts
             << " stale_queue_entries=" << s.stale_queue_entries
             << " pinned_skips=" << s.pinned_skips << " entries=" << cache_.entries()
             << " slots=" << cache_.slot_count() << " usage=" << cache_.usage();
        return text.str();
    }

    std::atomic<std::uint64_t> next_id_{1};
    bool print_stats_;
    HandleCache cache_;  // last: its destructor calls destroy, which uses the memory allocator
};

// "capacity=1000;estimated_entry_charge=4096;num_shard_bits=6;print_stats=1"
BeladyCacheOptions parse(const std::string& text) {
    BeladyCacheOptions options;
    std::istringstream fields(text);
    for (std::string field; std::getline(fields, field, ';');) {
        const std::size_t equals = field.find('=');
        if (equals == std::string::npos) throw std::invalid_argument("no '=' in " + field);
        const std::string name = field.substr(0, equals);
        const unsigned long long value = std::stoull(field.substr(equals + 1));
        if (name == "capacity") {
            options.capacity = value;
        } else if (name == "estimated_entry_charge") {
            options.estimated_entry_charge = value;
        } else if (name == "num_shard_bits") {
            options.num_shard_bits = static_cast<int>(value);
        } else if (name == "print_stats") {
            options.print_stats = value != 0;
        } else {
            throw std::invalid_argument("unknown option " + name);
        }
    }
    return options;
}

}  // namespace

std::shared_ptr<rocksdb::Cache> new_belady_cache(const BeladyCacheOptions& options) {
    return std::make_shared<BeladyCache>(options);
}

void register_belady_cache() {
    static const std::string kPrefix = "belady://";
    rocksdb::ObjectLibrary::Default()->AddFactory<rocksdb::Cache>(
        rocksdb::ObjectLibrary::PatternEntry("belady", false).AddSeparator("://"),
        [](const std::string& uri, std::unique_ptr<rocksdb::Cache>* guard, std::string* error) {
            try {
                *guard = std::make_unique<BeladyCache>(parse(uri.substr(kPrefix.size())));
            } catch (const std::exception& problem) {
                *error = problem.what();
            }
            return guard->get();
        });
}

}  // namespace belady

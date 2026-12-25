// handle_cache_test.cpp: the rules of the handle cache, and a stress test that looks for objects
// that are destroyed too early, twice, or never.
#include "handle_cache.h"

#include <gtest/gtest.h>

#include <atomic>
#include <random>
#include <thread>
#include <vector>

namespace belady {
namespace {

using Inserted = HandleCache::Inserted;

// An object that knows its key, and a counter that knows how many objects exist.
struct Object {
    std::uint64_t key;
    std::uint64_t alive = kAlive;
    static constexpr std::uint64_t kAlive = 0xa11ce;
};

class Fixture {
public:
    explicit Fixture(HandleCacheOptions options) : cache(with_destroy(options, this)) {}

    Object* make(std::uint64_t key) {
        // relaxed, here and in destroy: a counter that is read when all threads are done.
        objects_.fetch_add(1, std::memory_order_relaxed);
        return new Object{key};
    }
    Inserted insert(std::uint64_t key, std::size_t charge = 1,
                    HandleCache::Handle** handle = nullptr) {
        return cache.insert({0, key}, make(key), nullptr, charge, handle);
    }
    bool contains(std::uint64_t key) {
        HandleCache::Handle* const handle = cache.lookup({0, key});
        if (handle == nullptr) return false;
        EXPECT_EQ(static_cast<Object*>(handle->object)->key, key);
        cache.release(handle);
        return true;
    }
    long objects() const { return objects_.load(std::memory_order_relaxed); }

private:
    std::atomic<long> objects_{0};

    static HandleCacheOptions with_destroy(HandleCacheOptions options, Fixture* self) {
        options.destroy_context = self;
        options.destroy = [](void* pointer, const void*, void* context) {
            auto* const object = static_cast<Object*>(pointer);
            // If this fails, the object was destroyed twice. (AddressSanitizer says so as well.)
            EXPECT_EQ(object->alive, Object::kAlive);
            object->alive = 0;
            delete object;
            static_cast<Fixture*>(context)->objects_.fetch_sub(1, std::memory_order_relaxed);
        };
        return options;
    }

public:
    HandleCache cache;  // last, because its destructor still needs the counter
};

HandleCacheOptions options(std::size_t capacity, std::size_t estimated_charge = 1) {
    HandleCacheOptions result;
    result.capacity = capacity;
    result.estimated_charge = estimated_charge;
    return result;
}

TEST(HandleCache, KeepsAnObjectAliveWhileSomebodyHoldsIt) {
    Fixture f(options(10));
    f.insert(1);
    HandleCache::Handle* const handle = f.cache.lookup({0, 1});
    ASSERT_NE(handle, nullptr);
    EXPECT_TRUE(f.cache.erase({0, 1}));
    EXPECT_FALSE(f.contains(1));
    EXPECT_EQ(f.objects(), 1);
    EXPECT_EQ(static_cast<Object*>(handle->object)->key, 1u);
    EXPECT_EQ(f.cache.usage(), 1u);  // the memory is still in use
    EXPECT_TRUE(f.cache.release(handle));
    EXPECT_EQ(f.objects(), 0);
    EXPECT_EQ(f.cache.usage(), 0u);
}

TEST(HandleCache, OnlyTheLastReleaseFrees) {
    Fixture f(options(10));
    f.insert(1);
    HandleCache::Handle* const first = f.cache.lookup({0, 1});
    HandleCache::Handle* const second = f.cache.lookup({0, 1});
    EXPECT_EQ(first, second);
    f.cache.ref(first);
    f.cache.erase({0, 1});
    EXPECT_FALSE(f.cache.release(first));
    EXPECT_FALSE(f.cache.release(first));
    EXPECT_TRUE(f.cache.release(second));
    EXPECT_EQ(f.objects(), 0);
}

TEST(HandleCache, ReplacingAKeyLeavesOldHandlesAlone) {
    Fixture f(options(10));
    f.insert(1);
    HandleCache::Handle* const old = f.cache.lookup({0, 1});
    EXPECT_EQ(f.insert(1), Inserted::kReplaced);
    HandleCache::Handle* const current = f.cache.lookup({0, 1});
    EXPECT_NE(old, current);
    EXPECT_NE(old->object, current->object);
    EXPECT_EQ(f.objects(), 2);
    EXPECT_TRUE(f.cache.release(old));
    EXPECT_FALSE(f.cache.release(current));
    EXPECT_EQ(f.objects(), 1);
    EXPECT_TRUE(f.contains(1));
}

TEST(HandleCache, ErasedKeyCanComeBack) {
    Fixture f(options(10));
    for (int round = 0; round < 3; ++round) {
        EXPECT_EQ(f.insert(1), Inserted::kCached);
        EXPECT_TRUE(f.contains(1));
        EXPECT_TRUE(f.cache.erase({0, 1}));
        EXPECT_FALSE(f.cache.erase({0, 1}));
        EXPECT_FALSE(f.contains(1));
    }
    f.insert(1);
    // Now the queue holds 3 stale entries for this key and then the live one. Eviction must skip
    // the stale ones, and evict the key only once.
    for (std::uint64_t key = 2; key <= 10; ++key) f.insert(key);
    EXPECT_EQ(f.cache.entries(), 10u);
    f.insert(11);
    EXPECT_EQ(f.cache.stats().stale_queue_entries, 3u);
    EXPECT_FALSE(f.contains(1));
    EXPECT_TRUE(f.contains(2));
}

TEST(HandleCache, StaleQueueEntriesCannotOverflowTheQueues) {
    Fixture f(options(16));
    for (std::uint64_t i = 0; i < 10'000; ++i) {
        f.insert(i % 7);
        if (i % 3 != 0) f.cache.erase({0, i % 7});
    }
    EXPECT_GT(f.cache.stats().queue_compactions, 0u);
    EXPECT_LE(f.cache.entries(), 7u);
}

TEST(HandleCache, CountsBytesAndNotEntries) {
    Fixture f(options(1000, 10));
    for (std::uint64_t key = 0; key < 500; ++key) {
        f.insert(key, 1 + key % 50);
        EXPECT_LE(f.cache.usage(), 1000u);
    }
    EXPECT_GT(f.cache.usage(), 900u);
    // One large entry pushes out many small ones.
    f.insert(1000, 700);
    EXPECT_LE(f.cache.usage(), 1000u);
    EXPECT_TRUE(f.contains(1000));
}

TEST(HandleCache, EvictsWhenTheTableIsFullEvenIfThereAreBytesLeft) {
    Fixture f(options(1000, 100));  // expects about 10 entries of 100, but gets entries of 1
    for (std::uint64_t key = 0; key < 100; ++key) EXPECT_EQ(f.insert(key), Inserted::kCached);
    EXPECT_EQ(f.cache.entries(), f.cache.slot_count() / 2);
    EXPECT_EQ(f.cache.stats().table_full_evictions, 100 - f.cache.slot_count() / 2);
}

TEST(HandleCache, InsertNeverFailsWhenEverythingIsInUse) {
    Fixture f(options(8));
    std::vector<HandleCache::Handle*> handles;
    std::size_t standalone = 0;
    for (std::uint64_t key = 0; key < 20; ++key) {
        HandleCache::Handle* handle = nullptr;
        standalone += f.insert(key, 1, &handle) == Inserted::kStandalone;
        ASSERT_NE(handle, nullptr);
        EXPECT_EQ(static_cast<Object*>(handle->object)->key, key);
        handles.push_back(handle);
    }
    // The table has more places than the capacity needs. When they are used up, too, the entries
    // live outside of it.
    EXPECT_EQ(standalone, 20 - f.cache.slot_count() / 2);
    EXPECT_FALSE(f.contains(19));
    EXPECT_EQ(f.cache.usage(), 20u);
    EXPECT_EQ(f.cache.pinned_usage(), 20u);
    // Without a handle, there is no reason to keep the object.
    EXPECT_EQ(f.insert(100), Inserted::kDropped);
    EXPECT_EQ(f.objects(), 20);

    for (HandleCache::Handle* handle : handles) f.cache.release(handle);
    EXPECT_EQ(f.cache.pinned_usage(), 0u);
    f.insert(100);  // the next insert brings the cache back below its capacity
    EXPECT_LE(f.cache.usage(), 8u);
    EXPECT_EQ(f.objects(), static_cast<long>(f.cache.entries()));
}

TEST(HandleCache, StrictCapacityRefuses) {
    HandleCacheOptions strict = options(4);
    strict.strict_capacity = true;
    Fixture f(strict);
    std::vector<HandleCache::Handle*> handles(4);
    for (std::uint64_t key = 0; key < 4; ++key) f.insert(key, 1, &handles[key]);
    HandleCache::Handle* refused = nullptr;
    Object* const object = f.make(9);
    EXPECT_EQ(f.cache.insert({0, 9}, object, nullptr, 1, &refused), Inserted::kRefused);
    EXPECT_EQ(refused, nullptr);
    EXPECT_EQ(f.cache.insert_standalone({0, 9}, object, nullptr, 1), nullptr);
    EXPECT_EQ(object->alive, Object::kAlive);  // it still belongs to us
    f.cache.release(handles[0]);
    EXPECT_EQ(f.cache.insert({0, 9}, object, nullptr, 1, &refused), Inserted::kCached);
    f.cache.release(refused);
    for (std::size_t i = 1; i < 4; ++i) f.cache.release(handles[i]);
}

TEST(HandleCache, ReleaseCanEraseTheEntry) {
    Fixture f(options(4));
    HandleCache::Handle* handle = nullptr;
    f.insert(1, 1, &handle);
    f.cache.ref(handle);
    EXPECT_FALSE(f.cache.release(handle, true));  // somebody else still holds it
    EXPECT_TRUE(f.contains(1));
    EXPECT_TRUE(f.cache.release(handle, true));
    EXPECT_FALSE(f.contains(1));
    EXPECT_EQ(f.objects(), 0);
}

TEST(HandleCache, ShrinkingEvicts) {
    Fixture f(options(100));
    for (std::uint64_t key = 0; key < 100; ++key) f.insert(key);
    f.cache.set_capacity(30);
    EXPECT_EQ(f.cache.usage(), 30u);
    EXPECT_EQ(f.cache.capacity(), 30u);
    f.cache.erase_unreferenced();
    EXPECT_EQ(f.cache.usage(), 0u);
    EXPECT_EQ(f.objects(), 0);
}

TEST(HandleCache, DestroyMayUseTheCache) {
    static HandleCache* cache = nullptr;
    HandleCacheOptions o = options(4);
    o.destroy = [](void* object, const void*, void*) {
        if (object != nullptr) cache->erase({0, *static_cast<std::uint64_t*>(object)});
    };
    HandleCache instance(o);
    cache = &instance;
    std::uint64_t other = 2;
    instance.insert({0, 1}, &other, nullptr, 1);
    instance.insert({0, 2}, nullptr, nullptr, 1);
    instance.erase({0, 1});  // destroys the object, which erases key 2
    EXPECT_EQ(instance.entries(), 0u);
}

TEST(HandleCache, MetadataCountsAsCapacityIfAskedTo) {
    HandleCacheOptions o = options(1 << 20, 4096);
    o.charge_metadata = true;
    Fixture f(o);
    const std::size_t metadata = f.cache.usage();
    EXPECT_GT(metadata, 0u);
    EXPECT_LT(metadata, (std::size_t{1} << 20) / 4);
    EXPECT_EQ(f.cache.pinned_usage(), 0u);
    for (std::uint64_t key = 0; key < 1000; ++key) f.insert(key, 4096);
    EXPECT_LE(f.cache.usage(), std::size_t{1} << 20);
}

// 8 threads look up, insert, erase and hold on to a few entries of a tiny cache. Every object that
// a handle gives us must be alive and belong to the key, for as long as we hold the handle.
struct StressCase {
    std::size_t capacity;
    std::size_t shards;
    std::size_t held;  // handles each thread keeps. 8 threads can pin the whole cache with them
};
class HandleCacheStress : public testing::TestWithParam<StressCase> {};
INSTANTIATE_TEST_SUITE_P(ReusedSlots, HandleCacheStress,
                         testing::Values(StressCase{4, 1, 0}, StressCase{8, 1, 4},
                                         StressCase{64, 4, 8}),
                         [](const auto& variant) {
                             return "Capacity" + std::to_string(variant.param.capacity) + "Held" +
                                    std::to_string(variant.param.held);
                         });

TEST_P(HandleCacheStress, NeverHandsOutADeadObject) {
    const auto [capacity, shards, held] = GetParam();
    HandleCacheOptions o = options(capacity);
    o.shards = shards;
    Fixture f(o);
    std::atomic<long> hits{0}, wrong{0};
    std::vector<std::jthread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 random(t);
            struct Held {
                HandleCache::Handle* handle;
                std::uint64_t key;
            };
            std::vector<Held> mine;
            long my_hits = 0, my_wrong = 0;
            const auto check = [&](const Held& h) {
                const auto* const object = static_cast<Object*>(h.handle->object);
                my_wrong += object->key != h.key || object->alive != Object::kAlive;
            };
            for (int i = 0; i < 100'000; ++i) {
                const std::uint64_t key = random() % (3 * capacity);
                const std::uint64_t action = random() % 16;
                HandleCache::Handle* handle = nullptr;
                if (action == 0) {
                    f.cache.erase({0, key});
                } else if ((handle = f.cache.lookup({0, key})) != nullptr) {
                    ++my_hits;
                } else {
                    f.insert(key, 1, action < 8 ? &handle : nullptr);
                }
                if (handle == nullptr) continue;
                mine.push_back({handle, key});
                check(mine.back());
                if (mine.size() > held) {
                    std::swap(mine[random() % mine.size()], mine.back());
                    check(mine.back());
                    f.cache.release(mine.back().handle, action == 9);
                    mine.pop_back();
                }
            }
            for (const Held& h : mine) {
                check(h);
                f.cache.release(h.handle);
            }
            // relaxed: only sums, read after joining.
            hits.fetch_add(my_hits, std::memory_order_relaxed);
            wrong.fetch_add(my_wrong, std::memory_order_relaxed);
        });
    }
    threads.clear();  // joins them
    // relaxed: all other threads have ended.
    EXPECT_EQ(wrong.load(std::memory_order_relaxed), 0);
    EXPECT_GT(hits.load(std::memory_order_relaxed), 1000);
    EXPECT_EQ(f.cache.pinned_usage(), 0u);  // no reference got lost, and none was counted twice
    EXPECT_EQ(f.objects(), static_cast<long>(f.cache.entries()));  // nothing leaked
    f.cache.erase_unreferenced();
    EXPECT_EQ(f.cache.usage(), 0u);
    EXPECT_EQ(f.objects(), 0);
    EXPECT_EQ(f.cache.total_passed_by(), 0u);
}

}  // namespace
}  // namespace belady

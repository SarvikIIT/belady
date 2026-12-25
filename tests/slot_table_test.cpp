// slot_table_test.cpp: the hash table of version 2. First alone, then with readers and a writer.
//
// Not tested here: whether the seqlock's fences are right. These tests also pass without them. See
// tests/litmus/.
#include "slot_table.h"

#include <gtest/gtest.h>

#include <atomic>
#include <map>
#include <random>
#include <thread>
#include <vector>

#include "checked_value.h"
#include "lock_contention.h"

namespace belady {
namespace {

constexpr std::size_t kValueWords = 8;
using Value = std::vector<std::uint64_t>;

void insert(SlotTable& table, std::uint64_t key) {
    Value value(kValueWords);
    make_value(key, value);
    table.insert(key, std::as_bytes(std::span(value)));
}

bool read(SlotTable& table, std::uint64_t key, Value& value) {
    value.resize(kValueWords);
    return table.read(key, std::as_writable_bytes(std::span(value)));
}

// True if a reader finds the key with the right value and the writer finds it too.
bool holds(SlotTable& table, std::uint64_t key) {
    Value value;
    return read(table, key, value) && is_value_of(key, value) && table.find(key).has_value();
}

// Searches for `count` keys whose home is the given slot, to build collisions on purpose.
std::vector<std::uint64_t> keys_at_home(const SlotTable& table, std::size_t home, int count) {
    std::vector<std::uint64_t> keys;
    for (std::uint64_t key = 0; std::ssize(keys) < count; ++key) {
        if (table.home_of(key) == home) keys.push_back(key);
    }
    return keys;
}

// ---- Backward-shift deletion, with 16 slots ----

TEST(SlotTable, ErasingTheHeadOfAClusterMovesTheOthersForward) {
    SlotTable table(8, 64);
    const auto keys = keys_at_home(table, 3, 4);  // stored in slots 3, 4, 5, 6
    for (const auto key : keys) insert(table, key);
    table.erase(table.find(keys[0]).value());
    EXPECT_FALSE(holds(table, keys[0]));
    for (std::size_t i = 1; i < 4; ++i) {
        EXPECT_TRUE(holds(table, keys[i]));
        EXPECT_EQ(table.find(keys[i]), 2 + i);
    }
}

TEST(SlotTable, ErasingWorksAcrossTheEndOfTheTable) {
    SlotTable table(8, 64);
    const auto keys = keys_at_home(table, 14, 4);  // stored in slots 14, 15, 0, 1
    for (const auto key : keys) insert(table, key);
    ASSERT_EQ(table.find(keys[3]), 1u);
    table.erase(14);
    for (std::size_t i = 1; i < 4; ++i) EXPECT_TRUE(holds(table, keys[i]));
    EXPECT_EQ(table.find(keys[3]), 0u);
}

TEST(SlotTable, EntriesNeverMoveBeforeTheirHome) {
    SlotTable table(8, 64);
    const auto a = keys_at_home(table, 5, 2);  // slots 5 and 6
    const auto b = keys_at_home(table, 7, 1);  // slot 7, which is its home
    const auto c = keys_at_home(table, 6, 1);  // slot 8, because 6 and 7 are taken
    for (const auto key : {a[0], a[1], b[0], c[0]}) insert(table, key);
    ASSERT_EQ(table.find(c[0]), 8u);
    table.erase(5);
    EXPECT_EQ(table.find(a[1]), 5u);  // moved into the gap
    EXPECT_EQ(table.find(b[0]), 7u);  // stayed: 6 is before its home
    EXPECT_EQ(table.find(c[0]), 6u);  // skipped over b and filled the next gap
    for (const auto key : {a[1], b[0], c[0]}) EXPECT_TRUE(holds(table, key));
}

TEST(SlotTable, AMovedEntryKeepsItsFreqAndAnEmptiedSlotLosesIt) {
    SlotTable table(8, 64);
    const auto keys = keys_at_home(table, 3, 2);
    for (const auto key : keys) insert(table, key);
    table.set_freq(3, 1);
    table.set_freq(4, 2);
    table.erase(3);
    EXPECT_EQ(table.freq(3), 2u);
    EXPECT_EQ(table.freq(4), 0u);
}

TEST(SlotTable, OverwriteKeepsFreqAndInsertStartsAtZero) {
    SlotTable table(8, 64);
    insert(table, 1);
    const std::size_t position = table.find(1).value();
    table.set_freq(position, 2);
    const Value other(kValueWords, 77);
    table.overwrite(position, std::as_bytes(std::span(other)));
    EXPECT_EQ(table.freq(position), 2u);
    Value value;
    ASSERT_TRUE(read(table, 1, value));
    EXPECT_EQ(value, other);
    table.set_freq(position, 3);
    table.erase(position);
    insert(table, 1);
    EXPECT_EQ(table.freq(position), 0u);
}

TEST(SlotTable, ReadsCountUpToThree) {
    SlotTable table(8, 64);
    insert(table, 1);
    Value value;
    for (const std::uint64_t expected : {1, 2, 3, 3}) {
        ASSERT_TRUE(read(table, 1, value));
        EXPECT_EQ(table.freq(table.find(1).value()), expected);
    }
}

// Random inserts and erases, compared with std::map after every step.
TEST(SlotTable, BehavesLikeAMap) {
    std::mt19937_64 random(1);
    for (const std::size_t entries : {1, 2, 3, 8, 20}) {
        SlotTable table(entries, 64);
        std::map<std::uint64_t, std::uint64_t> expected_freq;
        for (int step = 0; step < 5'000; ++step) {
            const std::uint64_t key = random() % (3 * entries);
            if (expected_freq.contains(key)) {
                table.erase(table.find(key).value());
                expected_freq.erase(key);
            } else if (expected_freq.size() < entries) {
                insert(table, key);
                expected_freq[key] = random() % 4;
                table.set_freq(table.find(key).value(), expected_freq[key]);
            }
            for (std::uint64_t k = 0; k < 3 * entries; ++k) {
                const auto position = table.find(k);
                ASSERT_EQ(position.has_value(), expected_freq.contains(k));
                if (!position) continue;
                ASSERT_EQ(table.freq(*position), expected_freq[k]);
                ASSERT_TRUE(holds(table, k));
                table.set_freq(*position, expected_freq[k]);  // undo the hit counted by holds()
            }
        }
    }
}

// ---- One writer, many readers ----

// The writer overwrites one entry again and again with 8 equal words. A reader that ever gets two
// different words has seen half of a write.
TEST(SlotTableStress, NoTornReads) {
    SlotTable table(1, 64);
    const Value zeros(kValueWords, 0);
    table.insert(1, std::as_bytes(std::span(zeros)));
    std::atomic<bool> stop{false};
    std::atomic<long> reads{0}, torn{0};
    std::vector<std::jthread> readers;
    for (int t = 0; t < 7; ++t) {
        readers.emplace_back([&] {
            Value value;
            long my_reads = 0, my_torn = 0;
            // relaxed, all of these: a stop signal, and sums that are read after joining.
            while (!stop.load(std::memory_order_relaxed)) {
                if (!read(table, 1, value)) continue;
                ++my_reads;
                for (const std::uint64_t word : value) my_torn += word != value[0];
            }
            reads.fetch_add(my_reads, std::memory_order_relaxed);
            torn.fetch_add(my_torn, std::memory_order_relaxed);
        });
    }
    const Deadline deadline;
    const std::size_t position = table.find(1).value();
    for (std::uint64_t n = 1; !deadline.passed(); ++n) {
        const Value value(kValueWords, n);
        table.overwrite(position, std::as_bytes(std::span(value)));
    }
    stop.store(true, std::memory_order_relaxed);
    readers.clear();
    EXPECT_GT(reads.load(std::memory_order_relaxed), 1000);
    EXPECT_EQ(torn.load(std::memory_order_relaxed), 0);
}

// The writer keeps inserting and erasing colliding keys, so slots change owner and entries move all
// the time. Readers must never get the value of another key.
TEST(SlotTableStress, NoWrongKeyWhileEntriesMove) {
    SlotTable table(4, 64);
    const auto keys = keys_at_home(table, 7, 6);  // all in one cluster, across the end of the table
    std::atomic<bool> stop{false};
    std::atomic<long> hits{0}, wrong{0};
    std::vector<std::jthread> readers;
    for (int t = 0; t < 7; ++t) {
        readers.emplace_back([&, t] {
            Value value;
            long my_hits = 0, my_wrong = 0;
            // relaxed: as in the test above.
            for (std::size_t i = t; !stop.load(std::memory_order_relaxed); ++i) {
                const std::uint64_t key = keys[i % keys.size()];
                if (!read(table, key, value)) continue;
                ++my_hits;
                my_wrong += !is_value_of(key, value);
            }
            hits.fetch_add(my_hits, std::memory_order_relaxed);
            wrong.fetch_add(my_wrong, std::memory_order_relaxed);
        });
    }
    const Deadline deadline;
    std::mt19937_64 random(1);
    std::size_t entries = 0;
    while (!deadline.passed()) {
        const std::uint64_t key = keys[random() % keys.size()];
        if (const auto position = table.find(key)) {
            table.erase(*position);
            --entries;
        } else if (entries < 4) {
            insert(table, key);
            ++entries;
        }
    }
    stop.store(true, std::memory_order_relaxed);
    readers.clear();
    EXPECT_GT(hits.load(std::memory_order_relaxed), 1000);
    EXPECT_EQ(wrong.load(std::memory_order_relaxed), 0);
}

}  // namespace
}  // namespace belady

// lock_contention.h: the test that every lock must pass.
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

namespace belady {

// Stops the threads of a test after 2 seconds, however far they are. Without it, a spin or ticket
// lock can take minutes when other programs keep the cores busy.
class Deadline {
public:
    bool passed() const { return std::chrono::steady_clock::now() >= end_; }

private:
    std::chrono::steady_clock::time_point end_ =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
};

// Threads add to a counter that is not atomic. If two of them are ever inside the lock at the same
// time, updates get lost and the total is too small (and ThreadSanitizer reports a race).
template <typename Lock>
void expect_exact_count_under_contention() {
    constexpr int kThreads = 8;
    constexpr int kAdditions = 50'000;
    Lock lock;
    long counter = 0;
    std::atomic<long> additions{0};
    const Deadline deadline;
    std::vector<std::jthread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            int done = 0;
            for (; done < kAdditions && !deadline.passed(); ++done) {
                const std::lock_guard guard(lock);
                ++counter;
            }
            // relaxed: only a sum. It is read after the threads were joined.
            additions.fetch_add(done, std::memory_order_relaxed);
        });
    }
    threads.clear();  // joins them
    // relaxed: all other threads have ended.
    EXPECT_EQ(counter, additions.load(std::memory_order_relaxed));
}

template <typename Lock>
void expect_try_lock_fails_only_while_locked() {
    Lock lock;
    ASSERT_TRUE(lock.try_lock());
    // From another thread, because std::mutex doesn't allow a second try_lock by its owner.
    std::jthread([&] { EXPECT_FALSE(lock.try_lock()); }).join();
    lock.unlock();
    ASSERT_TRUE(lock.try_lock());
    lock.unlock();
}

}  // namespace belady

// timed_lock.h: wraps a lock and measures how long threads wait for it.
//
// Only used by the "-waits" variants of the harness, which exist to explain the slow requests. The
// normal variants use the bare locks, so this costs them nothing.
//
// Two questions are answered. How much of a slow request was spent waiting for the lock? And were
// there times when a lock was held far longer than its work takes? The work takes well under a
// microsecond, so a lock held for 100 microseconds means that its owner was not running.
#pragma once

#include <chrono>
#include <cstdint>

namespace belady {

struct LockTimes {
    std::uint64_t wait_ns = 0;     // total time this thread has waited for locks
    std::uint64_t long_holds = 0;  // how often it held one for more than 100 microseconds
};
inline thread_local LockTimes my_lock_times;

template <typename Lock>
class TimedLock {
public:
    void lock() {
        const auto asked = std::chrono::steady_clock::now();
        lock_.lock();
        locked_at_ = std::chrono::steady_clock::now();
        my_lock_times.wait_ns += static_cast<std::uint64_t>((locked_at_ - asked).count());
    }

    void unlock() {
        const auto held = std::chrono::steady_clock::now() - locked_at_;
        my_lock_times.long_holds += held > std::chrono::microseconds(100);
        lock_.unlock();
    }

private:
    Lock lock_;
    std::chrono::steady_clock::time_point locked_at_;  // protected by lock_
};

}  // namespace belady

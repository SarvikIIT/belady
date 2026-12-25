// locks.h: the three locks that the sharded cache can be built with.
//
// They follow the order of the "Locks" chapter in "Operating Systems: Three Easy Pieces" (OSTEP,
// chapter 28): a spin lock, a fair spin lock (the ticket lock), and a lock that sleeps.
//
//   StdMutexLock   asks the kernel to put the thread to sleep when the lock is taken
//   SpinLock       keeps checking; whoever sees it free first gets it
//   TicketLock     keeps checking; threads get it in the order in which they arrived
//
// Spinning is fast when the wait is short. It goes wrong when there are more threads than cores:
// if the kernel takes the CPU away from the thread that holds the lock, the others burn their
// whole time slice waiting for a thread that isn't running. With a ticket lock it is worse. It is
// enough that the *next* thread in line isn't running: the lock is free, but nobody else may take
// it.
//
// Every lock has lock(), try_lock() and unlock(), so std::lock_guard works with all of them.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace belady {

// On Linux this is a futex-based lock: one atomic instruction if it is free, a system call if not.
using StdMutexLock = std::mutex;

// Tells the CPU that this is a waiting loop. It saves power, leaves more of the core to the other
// hyperthread, and avoids a pipeline flush when the awaited value finally changes.
inline void cpu_relax() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);  // only stops the compiler
#endif
}

// Test-and-test-and-set with exponential backoff.
class SpinLock {
public:
    void lock() {
        int pauses = 1;
        while (!try_lock()) {
            // Wait with plain loads. They share the cache line, while each exchange would take it
            // away from the other cores. Pausing longer each time makes the threads less likely to
            // all rush in at the moment when the lock is released.
            do {
                for (int i = 0; i < pauses; ++i) cpu_relax();
                pauses = std::min(2 * pauses, kMaxPauses);
                // relaxed: only a hint that trying again is worthwhile. try_lock does the ordering.
            } while (taken_.load(std::memory_order_relaxed));
        }
    }

    bool try_lock() {
        // acquire: pairs with the release in unlock, so we see everything that the previous owner
        // wrote. Release isn't needed here, because taking the lock publishes nothing.
        return !taken_.exchange(true, std::memory_order_acquire);
    }

    void unlock() {
        // release: everything written while holding the lock is visible to the next owner.
        taken_.store(false, std::memory_order_release);
    }

private:
    static constexpr int kMaxPauses = 64;
    std::atomic<bool> taken_{false};
};

// Like the numbered tickets at a counter: take the next number, then wait until it is called.
class TicketLock {
public:
    void lock() {
        // relaxed: this only has to give each thread a different number, and any atomic
        // read-modify-write does. Seeing the previous owner's writes comes from the load below.
        const std::uint32_t ticket = next_ticket_.fetch_add(1, std::memory_order_relaxed);
        // acquire: pairs with the release in unlock by the owner before us.
        while (now_serving_.load(std::memory_order_acquire) != ticket) cpu_relax();
    }

    bool try_lock() {
        // acquire: as in lock(). If the lock is free, this is where we see the last owner's writes.
        std::uint32_t ticket = now_serving_.load(std::memory_order_acquire);
        // Take the ticket only if it is the one being served now. relaxed: as in lock().
        return next_ticket_.compare_exchange_strong(ticket, ticket + 1, std::memory_order_relaxed,
                                                    std::memory_order_relaxed);
    }

    void unlock() {
        // relaxed load: only the owner writes now_serving_, so this reads our own last value.
        // release store: publishes our writes to the thread whose number comes up.
        now_serving_.store(now_serving_.load(std::memory_order_relaxed) + 1,
                           std::memory_order_release);
    }

private:
    // Both wrap around after 2^32, at the same point, so comparing them stays correct.
    std::atomic<std::uint32_t> next_ticket_{0};
    std::atomic<std::uint32_t> now_serving_{0};
};

}  // namespace belady

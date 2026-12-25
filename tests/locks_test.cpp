// locks_test.cpp: mutual exclusion for the three locks in locks.h.
#include "locks.h"

#include "lock_contention.h"

namespace belady {
namespace {

template <typename Lock>
class EveryLock : public testing::Test {};
using Locks = testing::Types<StdMutexLock, SpinLock, TicketLock>;
TYPED_TEST_SUITE(EveryLock, Locks);

TYPED_TEST(EveryLock, CountsExactlyUnderContention) {
    expect_exact_count_under_contention<TypeParam>();
}

TYPED_TEST(EveryLock, TryLockFailsOnlyWhileLocked) {
    expect_try_lock_fails_only_while_locked<TypeParam>();
}

}  // namespace
}  // namespace belady

// ring_test.cpp: the FIFO ring that S, M and G are made of.
#include "ring.h"

#include <gtest/gtest.h>

namespace belady {
namespace {

TEST(Ring, IsFirstInFirstOutAcrossTheWrap) {
    Ring ring(3);
    std::uint64_t next_in = 0, next_out = 0;
    ring.push(next_in++);
    for (int round = 0; round < 10; ++round) {  // goes round the array several times
        ring.push(next_in++);
        ring.push(next_in++);
        EXPECT_TRUE(ring.full());
        EXPECT_EQ(ring.pop(), next_out++);
        EXPECT_EQ(ring.pop(), next_out++);
        EXPECT_EQ(ring.size(), 1u);
        EXPECT_TRUE(ring.contains(next_out));
        EXPECT_FALSE(ring.contains(next_out - 1));  // popped, though still in the array
    }
}

TEST(Ring, CapacityZeroIsBothEmptyAndFull) {
    Ring ring(0);
    EXPECT_TRUE(ring.empty());
    EXPECT_TRUE(ring.full());
    EXPECT_FALSE(ring.contains(0));
}

}  // namespace
}  // namespace belady

// histogram_test.cpp: known samples must give known percentiles.
#include "histogram.h"

#include <gtest/gtest.h>

#include <limits>

namespace belady {
namespace {

TEST(Histogram, SmallValuesAreExact) {
    Histogram histogram;
    for (std::uint64_t value = 1; value <= 100; ++value) histogram.record(value);
    EXPECT_EQ(histogram.percentile(0.5), 50u);
    EXPECT_EQ(histogram.percentile(0.99), 99u);
    EXPECT_EQ(histogram.percentile(1.0), 100u);
    EXPECT_EQ(histogram.max(), 100u);
}

TEST(Histogram, LargeValuesAreAtMostTwoPercentTooHigh) {
    Histogram histogram;
    for (std::uint64_t value = 1; value <= 1'000'000; ++value) histogram.record(value);
    for (const double fraction : {0.5, 0.9, 0.99, 0.999, 0.9999}) {
        const double exact = fraction * 1'000'000;
        const auto reported = static_cast<double>(histogram.percentile(fraction));
        EXPECT_GE(reported, exact);
        EXPECT_LE(reported, exact * 1.02);
    }
}

TEST(Histogram, FindsARareOutlier) {
    Histogram histogram;
    for (int i = 0; i < 9'990; ++i) histogram.record(50);
    for (int i = 0; i < 10; ++i) histogram.record(5'000'000);
    EXPECT_EQ(histogram.percentile(0.999), 50u);
    EXPECT_EQ(histogram.percentile(0.9991), 5'000'000u);
}

TEST(Histogram, EveryValueIsInTheBucketThatBoundsIt) {
    for (int bit = 0; bit < 64; ++bit) {
        for (const std::uint64_t offset : {-1, 0, 1}) {
            const std::uint64_t value = (std::uint64_t{1} << bit) + offset;
            const std::size_t bucket = Histogram::bucket_of(value);
            ASSERT_LT(bucket, Histogram::kBuckets);
            EXPECT_GE(Histogram::upper_bound_of(bucket), value);
            if (bucket > 0) {
                EXPECT_LT(Histogram::upper_bound_of(bucket - 1), value);
            }
        }
    }
    EXPECT_EQ(Histogram::bucket_of(std::numeric_limits<std::uint64_t>::max()),
              Histogram::kBuckets - 1);
}

TEST(Histogram, MergeAddsUp) {
    Histogram a, b;
    a.record(10);
    b.record(20);
    b.record(30);
    a.merge(b);
    EXPECT_EQ(a.count(), 3u);
    EXPECT_EQ(a.percentile(0.5), 20u);
    EXPECT_EQ(a.max(), 30u);
}

}  // namespace
}  // namespace belady

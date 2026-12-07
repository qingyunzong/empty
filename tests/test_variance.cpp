#include "profmerge/variance.hpp"
#include "test_framework.hpp"

#include <cmath>
#include <numeric>
#include <random>

using profmerge::PartialMoments;
using profmerge::SnapshotNormalizer;
using profmerge::WeightMap;

namespace {

// Reference computation in long double using the two-pass formula.
long double referenceVariance(const std::vector<long double>& values) {
    if (values.size() < 2) {
        return 0.0L;
    }
    long double mean =
            std::accumulate(values.begin(), values.end(), 0.0L) /
            static_cast<long double>(values.size());
    long double squared = 0.0L;
    for (long double value : values) {
        squared += (value - mean) * (value - mean);
    }
    return squared / static_cast<long double>(values.size() - 1);
}

long double referenceMean(const std::vector<long double>& values) {
    return std::accumulate(values.begin(), values.end(), 0.0L) /
           static_cast<long double>(values.size());
}

}  // namespace

TEST_CASE(variance_welford_matches_two_pass_reference) {
    std::vector<long double> values = {
            0.125L, 0.25L, 0.375L, 0.5L, 0.625L, 0.75L, 0.875L, 1.0L,
            1.125L, 1.25L, 1.375L, 1.5L};

    PartialMoments moments;
    for (long double value : values) {
        moments.add(value);
    }

    CHECK_NEAR(moments.mean, referenceMean(values), 1e-18L);
    CHECK_NEAR(moments.sampleVariance(), referenceVariance(values), 1e-18L);
    CHECK_EQ(moments.n, values.size());
}

TEST_CASE(variance_chan_parallel_merge_matches_single_pass) {
    std::mt19937_64 rng(0xC0FFEEULL);
    std::normal_distribution<double> distribution(0.42, 0.13);

    std::vector<long double> values;
    for (int i = 0; i < 500; ++i) {
        values.push_back(static_cast<long double>(distribution(rng)));
    }

    PartialMoments whole;
    for (long double value : values) {
        whole.add(value);
    }

    // Split into four uneven shards and merge pairwise via the Chan rule.
    PartialMoments shard[4];
    for (std::size_t i = 0; i < values.size(); ++i) {
        shard[i % 4].add(values[i]);
    }
    PartialMoments left = PartialMoments::combine(shard[0], shard[1]);
    PartialMoments right = PartialMoments::combine(shard[2], shard[3]);
    PartialMoments merged = PartialMoments::combine(left, right);

    CHECK_EQ(merged.n, whole.n);
    CHECK_NEAR(merged.mean, whole.mean, 1e-18L);
    CHECK_NEAR(merged.m2, whole.m2, 1e-15L * std::fabsl(whole.m2));
    CHECK_NEAR(merged.sampleVariance(), referenceVariance(values), 1e-17L);
}

TEST_CASE(variance_chan_remains_stable_with_large_offsets) {
    // Values cluster around 1e9 with tiny deviations: a naive sum-of-squares
    // implementation loses the variance entirely in floating-point noise.
    const long double base = 1.0e9L;
    const std::vector<long double> deltas = {-3.0L, -2.0L, -1.0L, 0.0L,
                                              1.0L,  2.0L,  3.0L};

    PartialMoments shard_a;
    PartialMoments shard_b;
    for (std::size_t i = 0; i < deltas.size(); ++i) {
        long double value = base + deltas[i];
        if (i < 4) {
            shard_a.add(value);
        } else {
            shard_b.add(value);
        }
    }
    PartialMoments merged = PartialMoments::combine(shard_a, shard_b);

    // Reference two-pass on the same large-offset values.
    std::vector<long double> values;
    for (long double delta : deltas) {
        values.push_back(base + delta);
    }
    CHECK_NEAR(merged.sampleVariance(), referenceVariance(values), 1e-12L);
    CHECK(merged.sampleVariance() > 3.0L);

    // The parallel merge must agree with direct Welford on the same data.
    PartialMoments direct;
    for (long double value : values) {
        direct.add(value);
    }
    CHECK_NEAR(merged.m2, direct.m2, 1e-10L);
}

TEST_CASE(variance_snapshot_normalization_and_missing_keys) {
    SnapshotNormalizer normalizer;
    normalizer.addSnapshot({{"a", 80.0}, {"b", 20.0}});
    normalizer.addSnapshot({{"a", 90.0}, {"c", 10.0}});

    CHECK_EQ(normalizer.snapshotCount(), 2u);
    PartialMoments moments_a = normalizer.momentsForKey("a");
    PartialMoments moments_b = normalizer.momentsForKey("b");
    PartialMoments moments_c = normalizer.momentsForKey("c");

    CHECK_NEAR(moments_a.mean, 0.85L, 1e-18L);
    CHECK_NEAR(moments_b.mean, 0.10L, 1e-18L);
    CHECK_NEAR(moments_c.mean, 0.05L, 1e-18L);
    CHECK_NEAR(moments_b.sampleVariance(), 0.02L, 1e-18L);

    // Each snapshot normalizes to a full partition of unity.
    for (std::size_t snapshot = 0; snapshot < normalizer.snapshotCount();
         ++snapshot) {
        long double total = 0.0L;
        for (const std::string& key : normalizer.keys()) {
            total += normalizer.normalizedSeries(key)[snapshot];
        }
        CHECK_NEAR(total, 1.0L, 1e-18L);
    }
}

TEST_CASE(variance_merge_empty_shards_is_identity) {
    PartialMoments empty;
    PartialMoments non_empty;
    non_empty.add(2.0L);
    non_empty.add(4.0L);

    PartialMoments merged_left = PartialMoments::combine(empty, non_empty);
    PartialMoments merged_right = PartialMoments::combine(non_empty, empty);
    CHECK_NEAR(merged_left.mean, non_empty.mean, 1e-20L);
    CHECK_NEAR(merged_right.mean, non_empty.mean, 1e-20L);
    CHECK_NEAR(merged_left.m2, non_empty.m2, 1e-20L);
    CHECK_EQ(merged_left.n, non_empty.n);
    CHECK_EQ(merged_right.n, non_empty.n);
}

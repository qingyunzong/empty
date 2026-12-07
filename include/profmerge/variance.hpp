#ifndef PROFMERGE_VARIANCE_HPP
#define PROFMERGE_VARIANCE_HPP

#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace profmerge {

using WeightMap = std::unordered_map<std::string, double>;

// Welford running moments and the parallel combination rule of
// Chan, Golub & LeVeque. Internal accumulation uses long double so merging
// thousands of shards does not suffer catastrophic cancellation.
struct PartialMoments {
    long double mean = 0.0L;
    long double m2 = 0.0L;  // sum of squared deviations from the mean
    std::size_t n = 0;

    PartialMoments() = default;
    PartialMoments(long double mean_, long double m2_, std::size_t n_)
        : mean(mean_), m2(m2_), n(n_) {}

    void add(long double value);
    void merge(const PartialMoments& other);

    // Unbiased sample variance (Bessel corrected); 0 for n < 2.
    long double sampleVariance() const;
    long double populationVariance() const;

    static PartialMoments combine(const PartialMoments& a,
                                  const PartialMoments& b);
};

// Normalizes per-snapshot weights to sample proportions (weight / total
// weight) and keeps one Welford accumulator per observed key. Keys missing
// from a snapshot are observed as a true zero proportion.
class SnapshotNormalizer {
public:
    void addSnapshot(const WeightMap& weights,
                     double explicit_total = 0.0);

    std::size_t snapshotCount() const noexcept { return snapshots_.size(); }

    std::vector<std::string> keys() const;
    std::vector<long double> normalizedSeries(const std::string& key) const;
    std::unordered_map<std::string, PartialMoments> moments() const;

    // Merge another normalizer's accumulators shard by shard, exercising the
    // Chan parallel rule across independent snapshot groups.
    PartialMoments momentsForKey(const std::string& key) const;

private:
    std::vector<WeightMap> snapshots_;
    std::vector<double> totals_;
};

}  // namespace profmerge

#endif

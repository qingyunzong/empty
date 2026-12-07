#include "profmerge/variance.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace profmerge {

void PartialMoments::add(long double value) {
    ++n;
    long double delta = value - mean;
    mean += delta / static_cast<long double>(n);
    long double delta2 = value - mean;
    m2 += delta * delta2;
}

PartialMoments PartialMoments::combine(const PartialMoments& a,
                                       const PartialMoments& b) {
    if (a.n == 0) {
        return b;
    }
    if (b.n == 0) {
        return a;
    }
    PartialMoments result;
    result.n = a.n + b.n;
    long double delta = b.mean - a.mean;
    long double an = static_cast<long double>(a.n);
    long double bn = static_cast<long double>(b.n);
    result.mean = a.mean + delta * bn / static_cast<long double>(result.n);
    result.m2 = a.m2 + b.m2 +
            delta * delta * an * bn / static_cast<long double>(result.n);
    return result;
}

void PartialMoments::merge(const PartialMoments& other) {
    *this = combine(*this, other);
}

long double PartialMoments::sampleVariance() const {
    if (n < 2) {
        return 0.0L;
    }
    return m2 / static_cast<long double>(n - 1);
}

long double PartialMoments::populationVariance() const {
    if (n == 0) {
        return 0.0L;
    }
    return m2 / static_cast<long double>(n);
}

void SnapshotNormalizer::addSnapshot(const WeightMap& weights,
                                     double explicit_total) {
    double total = explicit_total;
    if (!(total > 0.0)) {
        total = 0.0;
        for (const auto& item : weights) {
            if (item.second < 0.0) {
                throw std::invalid_argument("snapshot weights must be non-negative");
            }
            total += item.second;
        }
    }
    if (!(total > 0.0)) {
        throw std::invalid_argument("snapshot total weight must be positive");
    }
    snapshots_.push_back(weights);
    totals_.push_back(total);
}

std::vector<std::string> SnapshotNormalizer::keys() const {
    std::set<std::string> ordered;
    for (const WeightMap& snapshot : snapshots_) {
        for (const auto& item : snapshot) {
            ordered.insert(item.first);
        }
    }
    return {ordered.begin(), ordered.end()};
}

std::vector<long double> SnapshotNormalizer::normalizedSeries(
        const std::string& key) const {
    std::vector<long double> series;
    series.reserve(snapshots_.size());
    for (std::size_t i = 0; i < snapshots_.size(); ++i) {
        auto found = snapshots_[i].find(key);
        double raw = found == snapshots_[i].end() ? 0.0 : found->second;
        series.push_back(static_cast<long double>(raw) /
                         static_cast<long double>(totals_[i]));
    }
    return series;
}

PartialMoments SnapshotNormalizer::momentsForKey(
        const std::string& key) const {
    PartialMoments moments;
    for (long double value : normalizedSeries(key)) {
        moments.add(value);
    }
    return moments;
}

std::unordered_map<std::string, PartialMoments>
SnapshotNormalizer::moments() const {
    std::unordered_map<std::string, PartialMoments> result;
    for (const std::string& key : keys()) {
        result.emplace(key, momentsForKey(key));
    }
    return result;
}

}  // namespace profmerge

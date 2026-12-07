#include "profmerge/profile_pipeline.hpp"

#include <set>

namespace profmerge {

namespace {

SnapshotNormalizer normalizeGroup(
        const std::vector<SnapshotInput>& snapshots) {
    SnapshotNormalizer normalizer;
    for (const SnapshotInput& snapshot : snapshots) {
        normalizer.addSnapshot(snapshot.weights, snapshot.explicit_total);
    }
    return normalizer;
}

}  // namespace

std::vector<CandidateObservation> buildCandidateObservations(
        const std::vector<SnapshotInput>& baseline,
        const std::vector<SnapshotInput>& experiment) {
    SnapshotNormalizer baseline_stats = normalizeGroup(baseline);
    SnapshotNormalizer experiment_stats = normalizeGroup(experiment);

    std::set<std::string> all_keys;
    for (const std::string& key : baseline_stats.keys()) {
        all_keys.insert(key);
    }
    for (const std::string& key : experiment_stats.keys()) {
        all_keys.insert(key);
    }

    std::vector<CandidateObservation> candidates;
    candidates.reserve(all_keys.size());
    for (const std::string& key : all_keys) {
        PartialMoments baseline_moments = baseline_stats.momentsForKey(key);
        PartialMoments experiment_moments = experiment_stats.momentsForKey(key);

        CandidateObservation candidate;
        candidate.key = key;
        candidate.baseline_mean = baseline_moments.mean;
        candidate.baseline_variance = baseline_moments.sampleVariance();
        candidate.baseline_n = baseline_moments.n;
        candidate.experiment_mean = experiment_moments.mean;
        candidate.experiment_variance = experiment_moments.sampleVariance();
        candidate.experiment_n = experiment_moments.n;
        candidates.push_back(std::move(candidate));
    }
    return candidates;
}

std::vector<RegressionFinding> runRegressionAnalysis(
        const std::vector<SnapshotInput>& baseline,
        const std::vector<SnapshotInput>& experiment,
        const RegressionConfig& config) {
    return analyzeRegressions(
            buildCandidateObservations(baseline, experiment), config);
}

}  // namespace profmerge

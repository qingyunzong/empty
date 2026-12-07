#ifndef PROFMERGE_PROFILE_PIPELINE_HPP
#define PROFMERGE_PROFILE_PIPELINE_HPP

#include "profmerge/statistics.hpp"
#include "profmerge/variance.hpp"

#include <string>
#include <vector>

namespace profmerge {

struct SnapshotInput {
    WeightMap weights;
    double explicit_total = 0.0;
};

// Builds per-key normalized observations from two independent snapshot
// groups (for example, baseline and canary clusters).
std::vector<CandidateObservation> buildCandidateObservations(
        const std::vector<SnapshotInput>& baseline,
        const std::vector<SnapshotInput>& experiment);

// Convenience entry point: normalization, Welford moments, Welch tests,
// effect filtering and BH correction in one call.
std::vector<RegressionFinding> runRegressionAnalysis(
        const std::vector<SnapshotInput>& baseline,
        const std::vector<SnapshotInput>& experiment,
        const RegressionConfig& config);

}  // namespace profmerge

#endif

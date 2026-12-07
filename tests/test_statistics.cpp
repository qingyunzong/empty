#include "profmerge/profile_pipeline.hpp"
#include "profmerge/statistics.hpp"
#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>

using profmerge::Alternative;
using profmerge::CandidateObservation;
using profmerge::RegressionConfig;
using profmerge::RegressionFinding;
using profmerge::SnapshotInput;
using profmerge::WeightMap;
using profmerge::benjaminiHochberg;
using profmerge::regularizedBeta;
using profmerge::runRegressionAnalysis;
using profmerge::studentTPValue;
using profmerge::welchTest;

TEST_CASE(statistics_regularized_beta_known_values) {
    // I_0.5(2, 3) = 11/16 by elementary antiderivative expansion.
    CHECK_NEAR(regularizedBeta(2.0L, 3.0L, 0.5L), 0.6875L, 1e-15L);
    // I_0.1(1, 1) = x.
    CHECK_NEAR(regularizedBeta(1.0L, 1.0L, 0.1L), 0.1L, 1e-18L);
    // Symmetry: I_x(a,b) + I_{1-x}(b,a) = 1.
    long double a = regularizedBeta(3.7L, 5.2L, 0.31L);
    long double b = regularizedBeta(5.2L, 3.7L, 0.69L);
    CHECK_NEAR(a + b, 1.0L, 1e-15L);
    // Boundary behavior.
    CHECK_NEAR(regularizedBeta(2.0L, 2.0L, 0.0L), 0.0L, 1e-20L);
    CHECK_NEAR(regularizedBeta(2.0L, 2.0L, 1.0L), 1.0L, 1e-20L);
}

TEST_CASE(statistics_student_t_p_values) {
    // Two-sided p for t = 0 is exactly one.
    CHECK_NEAR(studentTPValue(0.0L, 5.0L, Alternative::TwoSided), 1.0L, 1e-18L);
    // t = 1, df = 1: CDF = 0.5 + atan(1)/pi = 0.75, two-sided p = 0.5.
    CHECK_NEAR(studentTPValue(1.0L, 1.0L, Alternative::TwoSided), 0.5L, 1e-15L);
    // One-sided tails partition [0,1] and two-sided p = 2 * upper tail.
    long double upper = studentTPValue(1.3L, 7.0L, Alternative::Greater);
    long double lower = studentTPValue(1.3L, 7.0L, Alternative::Less);
    long double two = studentTPValue(1.3L, 7.0L, Alternative::TwoSided);
    CHECK_NEAR(upper + lower, 1.0L, 1e-15L);
    CHECK_NEAR(two, 2.0L * upper, 1e-15L);
    CHECK(upper > 0.0L && upper < 1.0L);
}

TEST_CASE(statistics_welch_manual_calculation) {
    // baseline: 1..5 (mean 3, var 2.5); experiment: 4..8 (mean 6, var 2.5).
    auto result = welchTest(3.0L, 2.5L, 5, 6.0L, 2.5L, 5,
                            Alternative::TwoSided);
    CHECK_NEAR(result.effect, 3.0L, 1e-18L);
    CHECK_NEAR(result.standard_error, std::sqrtl(1.0L), 1e-15L);
    CHECK_NEAR(result.t_statistic, 3.0L, 1e-15L);
    // Equal variances and n give df = 2(n-1) = 8.
    CHECK_NEAR(result.degrees_of_freedom, 8.0L, 1e-12L);
    CHECK(result.p_value > 0.01L && result.p_value < 0.02L);
    CHECK(!result.deterministic);

    auto greater = welchTest(3.0L, 2.5L, 5, 6.0L, 2.5L, 5,
                             Alternative::Greater);
    auto two_sided = welchTest(3.0L, 2.5L, 5, 6.0L, 2.5L, 5,
                               Alternative::TwoSided);
    CHECK_NEAR(greater.p_value, two_sided.p_value / 2.0L, 1e-15L);

    auto negative = welchTest(6.0L, 2.5L, 5, 3.0L, 2.5L, 5,
                              Alternative::Greater);
    CHECK(negative.p_value > 0.98L);
}

TEST_CASE(statistics_zero_variance_deterministic_boundary) {
    auto degraded = welchTest(0.20L, 0.0L, 10, 0.35L, 0.0L, 10,
                              Alternative::Greater);
    CHECK(degraded.deterministic);
    CHECK_NEAR(degraded.p_value, 0.0L, 1e-20L);
    CHECK(std::isinf(degraded.degrees_of_freedom));
    CHECK(std::isinf(degraded.t_statistic));

    auto opposite = welchTest(0.20L, 0.0L, 10, 0.35L, 0.0L, 10,
                              Alternative::Less);
    CHECK(opposite.deterministic);
    CHECK_NEAR(opposite.p_value, 1.0L, 1e-20L);

    auto identical = welchTest(0.30L, 0.0L, 10, 0.30L, 0.0L, 10,
                               Alternative::TwoSided);
    CHECK(identical.deterministic);
    CHECK_NEAR(identical.p_value, 1.0L, 1e-20L);

    // One group still noisy: an ordinary Welch test, not a boundary case.
    auto mixed = welchTest(0.20L, 0.0L, 10, 0.35L, 0.01L, 10,
                           Alternative::Greater);
    CHECK(!mixed.deterministic);
    CHECK(mixed.p_value > 0.0L && mixed.p_value < 1.0L);
}

TEST_CASE(statistics_benjamini_hochberg_step_up) {
    // Worked example with m = 6 and q = 0.1.
    std::vector<long double> p_values = {
            0.005L, 0.01L, 0.02L, 0.03L, 0.20L, 0.90L};
    auto ranked = benjaminiHochberg(p_values, 0.10);

    CHECK_EQ(ranked.size(), 6u);
    // Thresholds k/m * q are 0.0167, 0.0333, 0.05, 0.0667, ...
    // p_(4) = 0.03 <= 0.0667, so the step-up rule rejects the first four.
    CHECK(ranked[0].significant && ranked[1].significant &&
          ranked[2].significant && ranked[3].significant);
    CHECK(!ranked[4].significant && !ranked[5].significant);

    // Monotone adjusted p-values in ascending order.
    for (std::size_t i = 1; i < ranked.size(); ++i) {
        CHECK(ranked[i].adjusted_p_value >=
              ranked[i - 1].adjusted_p_value);
    }
    // First adjusted p-value: m/1 * 0.005 = 0.03; the last one keeps its
    // raw value m/m * 0.9 = 0.9.
    CHECK_NEAR(ranked.front().adjusted_p_value, 0.03L, 1e-18L);
    CHECK_NEAR(ranked.back().adjusted_p_value, 0.9L, 1e-18L);

    // Indices map back to the original ordering.
    CHECK_EQ(ranked[0].index, 0u);
    CHECK_EQ(ranked[5].index, 5u);
}

namespace {

std::vector<SnapshotInput> makeGroup(std::mt19937_64& rng, int snapshots,
                                     const WeightMap& means,
                                     double noise, double total) {
    std::vector<SnapshotInput> group;
    std::normal_distribution<double> jitter(0.0, noise);
    for (int s = 0; s < snapshots; ++s) {
        WeightMap weights;
        double sum = 0.0;
        for (const auto& item : means) {
            double value = std::max(1e-6, item.second + jitter(rng));
            weights[item.first] = value;
            sum += value;
        }
        (void)total;
        (void)sum;
        group.push_back({weights, 0.0});
    }
    return group;
}

}  // namespace

TEST_CASE(statistics_pipeline_drift_vs_pure_noise) {
    std::mt19937_64 rng(0xBADC0DEULL);

    WeightMap baseline_means;
    for (int i = 0; i < 20; ++i) {
        baseline_means["fn_" + std::to_string(i)] = 0.05;
    }
    WeightMap drifted_means = baseline_means;
    drifted_means["fn_7"] = 0.14;   // strong regression
    drifted_means["fn_13"] = 0.09;  // moderate regression

    auto baseline = makeGroup(rng, 30, baseline_means, 0.004, 1.0);
    auto experiment = makeGroup(rng, 30, drifted_means, 0.004, 1.0);

    RegressionConfig config;
    config.min_samples_per_group = 5;
    config.min_absolute_effect = 0.02;
    config.min_relative_effect = 0.20;
    config.fdr_q = 0.05;
    config.alternative = Alternative::Greater;

    auto findings = runRegressionAnalysis(baseline, experiment, config);
    CHECK_EQ(findings.size(), 20u);

    auto find_key = [&](const std::string& key) -> const RegressionFinding& {
        for (const auto& finding : findings) {
            if (finding.key == key) {
                return finding;
            }
        }
        throw std::runtime_error("missing finding: " + key);
    };

    const RegressionFinding& strong = find_key("fn_7");
    const RegressionFinding& moderate = find_key("fn_13");
    CHECK(strong.significant);
    CHECK(moderate.significant);
    CHECK(strong.test.effect > 0.0L);
    CHECK(strong.adjusted_p_value < 0.05L);

    int significant_count = 0;
    for (const RegressionFinding& finding : findings) {
        if (finding.significant) {
            ++significant_count;
        }
    }
    CHECK_EQ(significant_count, 2);

    // Sorted by adjusted p-value ascending.
    for (std::size_t i = 1; i < findings.size(); ++i) {
        CHECK(findings[i - 1].adjusted_p_value <=
              findings[i].adjusted_p_value);
    }

    // Pure-noise control: identical distributions must yield no regressions.
    std::mt19937_64 control_rng(0x5EEDULL);
    auto control_baseline =
            makeGroup(control_rng, 30, baseline_means, 0.004, 1.0);
    auto control_experiment =
            makeGroup(control_rng, 30, baseline_means, 0.004, 1.0);
    auto control_findings =
            runRegressionAnalysis(control_baseline, control_experiment,
                                  config);
    for (const RegressionFinding& finding : control_findings) {
        CHECK(!finding.significant);
    }
}

TEST_CASE(statistics_pipeline_respects_support_and_effect_filters) {
    std::vector<SnapshotInput> baseline = {
            {{{"hot", 0.40}, {"cold", 0.60}}},
            {{{"hot", 0.42}, {"cold", 0.58}}},
            {{{"hot", 0.39}, {"cold", 0.61}}}};
    std::vector<SnapshotInput> experiment = {
            {{{"hot", 0.90}, {"cold", 0.10}}},
            {{{"hot", 0.91}, {"cold", 0.09}}},
            {{{"hot", 0.89}, {"cold", 0.11}}}};

    RegressionConfig strict;
    strict.min_samples_per_group = 5;
    strict.fdr_q = 0.05;
    auto unsupported = runRegressionAnalysis(baseline, experiment, strict);
    for (const RegressionFinding& finding : unsupported) {
        CHECK(!finding.supported);
        CHECK(!finding.significant);
        CHECK_NEAR(finding.adjusted_p_value, 1.0L, 1e-18L);
    }

    RegressionConfig filtered;
    filtered.min_samples_per_group = 2;
    filtered.min_absolute_effect = 0.60;  // hot's jump is ~0.495
    filtered.fdr_q = 0.05;
    auto effect_filtered =
            runRegressionAnalysis(baseline, experiment, filtered);
    for (const RegressionFinding& finding : effect_filtered) {
        CHECK(!finding.significant);
    }

    RegressionConfig permissive;
    permissive.min_samples_per_group = 2;
    permissive.fdr_q = 0.05;
    auto accepted = runRegressionAnalysis(baseline, experiment, permissive);
    auto hot = std::find_if(accepted.begin(), accepted.end(),
                            [](const RegressionFinding& finding) {
                                return finding.key == "hot";
                            });
    CHECK(hot != accepted.end() && hot->significant);
}

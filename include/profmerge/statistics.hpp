#ifndef PROFMERGE_STATISTICS_HPP
#define PROFMERGE_STATISTICS_HPP

#include <cstddef>
#include <string>
#include <vector>

namespace profmerge {

enum class Alternative {
    TwoSided,
    Greater,
    Less
};

// Regularized incomplete beta function I_x(a, b) via the continued
// fraction representation, evaluated in long double precision.
long double regularizedBeta(long double a, long double b, long double x);

// Student t distribution with nu degrees of freedom.
long double studentTCdf(long double t, long double nu);
long double studentTSurvival(long double t, long double nu);
long double studentTPValue(long double t, long double nu,
                            Alternative alternative);

struct WelchResult {
    long double mean_baseline = 0.0L;
    long double mean_experiment = 0.0L;
    long double variance_baseline = 0.0L;
    long double variance_experiment = 0.0L;
    long double effect = 0.0L;           // experiment - baseline
    long double relative_effect = 0.0L;  // effect / |baseline|
    long double standard_error = 0.0L;
    long double t_statistic = 0.0L;
    long double degrees_of_freedom = 0.0L;
    long double p_value = 1.0L;

    // True for the zero-variance boundary: both group variances vanish and
    // the p-value is then a deterministic 0/1 boundary decision.
    bool deterministic = false;
};

WelchResult welchTest(long double baseline_mean, long double baseline_var,
                      std::size_t baseline_n,
                      long double experiment_mean,
                      long double experiment_var,
                      std::size_t experiment_n,
                      Alternative alternative);

struct RankedPValue {
    std::size_t index = 0;
    long double p_value = 1.0L;
    long double adjusted_p_value = 1.0L;
    bool significant = false;
};

// Benjamini-Hochberg step-up FDR control. Entries are returned in ascending
// p-value order; adjusted p-values are the monotone step-up estimates.
std::vector<RankedPValue> benjaminiHochberg(
        const std::vector<long double>& p_values, double fdr_q);

struct CandidateObservation {
    std::string key;
    long double baseline_mean = 0.0L;
    long double baseline_variance = 0.0L;
    std::size_t baseline_n = 0;
    long double experiment_mean = 0.0L;
    long double experiment_variance = 0.0L;
    std::size_t experiment_n = 0;
};

struct RegressionConfig {
    std::size_t min_samples_per_group = 2;
    double min_absolute_effect = 0.0;
    double min_relative_effect = 0.0;
    double fdr_q = 0.05;
    Alternative alternative = Alternative::Greater;
};

struct RegressionFinding {
    std::string key;
    WelchResult test;
    long double adjusted_p_value = 1.0L;
    bool supported = false;
    bool passes_effect_filters = false;
    bool significant = false;
};

// Runs Welch tests, applies support/effect filters and BH correction, and
// returns findings sorted by adjusted p-value then raw p-value then key.
std::vector<RegressionFinding> analyzeRegressions(
        const std::vector<CandidateObservation>& candidates,
        const RegressionConfig& config);

}  // namespace profmerge

#endif

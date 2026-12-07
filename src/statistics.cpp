#include "profmerge/statistics.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace profmerge {

namespace {

constexpr long double kPi = 3.141592653589793238462643383279502884L;

long double logBeta(long double a, long double b) {
    return std::lgammal(a) + std::lgammal(b) - std::lgammal(a + b);
}

// Continued fraction for the incomplete beta, Numerical Recipes style.
long double betaContFraction(long double a, long double b, long double x) {
    constexpr int kMaxIter = 1000;
    const long double epsilon = 100.0L * LDBL_EPSILON;
    const long double tiny = LDBL_MIN;

    long double qab = a + b;
    long double qap = a + 1.0L;
    long double qam = a - 1.0L;

    long double c = 1.0L;
    long double d = 1.0L - qab * x / qap;
    if (std::fabsl(d) < tiny) {
        d = tiny;
    }
    d = 1.0L / d;
    long double h = d;

    for (int m = 1; m <= kMaxIter; ++m) {
        long double m2 = 2.0L * static_cast<long double>(m);

        long double numerator = static_cast<long double>(m) * (b - m) * x /
                ((qam + m2) * (a + m2));
        d = 1.0L + numerator * d;
        if (std::fabsl(d) < tiny) {
            d = tiny;
        }
        c = 1.0L + numerator / c;
        if (std::fabsl(c) < tiny) {
            c = tiny;
        }
        d = 1.0L / d;
        h *= d * c;

        numerator = -(a + m) * (qab + m) * x /
                ((a + m2) * (qap + m2));
        d = 1.0L + numerator * d;
        if (std::fabsl(d) < tiny) {
            d = tiny;
        }
        c = 1.0L + numerator / c;
        if (std::fabsl(c) < tiny) {
            c = tiny;
        }
        d = 1.0L / d;
        long double delta = d * c;
        h *= delta;

        if (std::fabsl(delta - 1.0L) < epsilon) {
            break;
        }
    }
    return h;
}

}  // namespace

long double regularizedBeta(long double a, long double b, long double x) {
    if (!(a > 0.0L && b > 0.0L)) {
        throw std::invalid_argument("regularizedBeta requires positive a, b");
    }
    if (x <= 0.0L) {
        return 0.0L;
    }
    if (x >= 1.0L) {
        return 1.0L;
    }

    long double prefix = std::expl(a * std::logl(x) + b * std::log1pl(-x) -
                                   logBeta(a, b));
    if (x < (a + 1.0L) / (a + b + 2.0L)) {
        return prefix * betaContFraction(a, b, x) / a;
    }
    // Symmetry keeps the continued fraction in its convergence region.
    return 1.0L - prefix * betaContFraction(b, a, 1.0L - x) / b;
}

long double studentTCdf(long double t, long double nu) {
    if (!std::isfinite(nu) || nu <= 0.0L) {
        throw std::invalid_argument("degrees of freedom must be positive");
    }
    long double x = nu / (nu + t * t);
    long double upper = 0.5L * regularizedBeta(nu / 2.0L, 0.5L, x);
    return t >= 0.0L ? 1.0L - upper : upper;
}

long double studentTSurvival(long double t, long double nu) {
    return 1.0L - studentTCdf(t, nu);
}

long double studentTPValue(long double t, long double nu,
                           Alternative alternative) {
    switch (alternative) {
        case Alternative::TwoSided: {
            long double x = nu / (nu + t * t);
            return regularizedBeta(nu / 2.0L, 0.5L, x);
        }
        case Alternative::Greater:
            return studentTSurvival(t, nu);
        case Alternative::Less:
            return studentTCdf(t, nu);
    }
    return 1.0L;
}

WelchResult welchTest(long double baseline_mean, long double baseline_var,
                      std::size_t baseline_n,
                      long double experiment_mean,
                      long double experiment_var,
                      std::size_t experiment_n,
                      Alternative alternative) {
    if (baseline_n == 0 || experiment_n == 0) {
        throw std::invalid_argument("each group needs at least one snapshot");
    }
    if (baseline_var < 0.0L || experiment_var < 0.0L) {
        throw std::invalid_argument("variance must be non-negative");
    }

    WelchResult result;
    result.mean_baseline = baseline_mean;
    result.mean_experiment = experiment_mean;
    result.variance_baseline = baseline_var;
    result.variance_experiment = experiment_var;
    result.effect = experiment_mean - baseline_mean;
    result.relative_effect = baseline_mean != 0.0L
            ? result.effect / std::fabsl(baseline_mean)
            : std::numeric_limits<long double>::infinity();

    long double bn = static_cast<long double>(baseline_n);
    long double en = static_cast<long double>(experiment_n);
    long double term_b = baseline_var / bn;
    long double term_e = experiment_var / en;
    result.standard_error = std::sqrtl(term_b + term_e);

    if (term_b == 0.0L && term_e == 0.0L) {
        // Degenerate zero-variance boundary: deterministic decision instead
        // of an undefined t statistic.
        result.deterministic = true;
        result.t_statistic = result.effect == 0.0L
                ? 0.0L
                : (result.effect > 0.0L
                           ? std::numeric_limits<long double>::infinity()
                           : -std::numeric_limits<long double>::infinity());
        result.degrees_of_freedom =
                std::numeric_limits<long double>::infinity();
        if (result.effect == 0.0L) {
            result.p_value = 1.0L;
        } else {
            bool in_tail = (alternative == Alternative::TwoSided) ||
                    (alternative == Alternative::Greater &&
                     result.effect > 0.0L) ||
                    (alternative == Alternative::Less &&
                     result.effect < 0.0L);
            result.p_value = in_tail ? 0.0L : 1.0L;
        }
        return result;
    }

    result.t_statistic = result.effect / result.standard_error;

    long double numerator = (term_b + term_e) * (term_b + term_e);
    long double denominator = 0.0L;
    if (baseline_n > 1) {
        denominator += term_b * term_b / (bn - 1.0L);
    }
    if (experiment_n > 1) {
        denominator += term_e * term_e / (en - 1.0L);
    }
    result.degrees_of_freedom =
            denominator > 0.0L ? numerator / denominator
                               : std::numeric_limits<long double>::infinity();
    result.p_value = studentTPValue(result.t_statistic,
                                    result.degrees_of_freedom, alternative);
    return result;
}

std::vector<RankedPValue> benjaminiHochberg(
        const std::vector<long double>& p_values, double fdr_q) {
    if (!(fdr_q > 0.0 && fdr_q <= 1.0)) {
        throw std::invalid_argument("fdr_q must lie in (0, 1]");
    }

    std::vector<RankedPValue> ranked;
    ranked.reserve(p_values.size());
    for (std::size_t i = 0; i < p_values.size(); ++i) {
        RankedPValue entry;
        entry.index = i;
        entry.p_value = p_values[i];
        ranked.push_back(entry);
    }

    std::stable_sort(ranked.begin(), ranked.end(),
                     [](const RankedPValue& lhs, const RankedPValue& rhs) {
                         return lhs.p_value < rhs.p_value;
                     });

    const long double m = static_cast<long double>(ranked.size());
    const long double q = static_cast<long double>(fdr_q);

    // Monotone step-up adjusted p-values:
    // adj[i] = min over j >= i of m/j * p_(j), capped at 1.
    long double running = 1.0L;
    for (std::size_t order = ranked.size(); order > 0; --order) {
        std::size_t pos = order - 1;
        long double candidate =
                m / static_cast<long double>(order) * ranked[pos].p_value;
        running = std::min(running, candidate);
        ranked[pos].adjusted_p_value = std::min(1.0L, running);
    }

    std::size_t largest_rejected = 0;
    for (std::size_t order = 1; order <= ranked.size(); ++order) {
        std::size_t pos = order - 1;
        if (ranked[pos].p_value <=
            q * static_cast<long double>(order) / m) {
            largest_rejected = order;
        }
    }
    for (std::size_t pos = 0; pos < ranked.size(); ++pos) {
        ranked[pos].significant = pos < largest_rejected;
    }
    return ranked;
}

std::vector<RegressionFinding> analyzeRegressions(
        const std::vector<CandidateObservation>& candidates,
        const RegressionConfig& config) {
    std::vector<RegressionFinding> findings;
    findings.reserve(candidates.size());

    std::vector<long double> tested_p_values;
    tested_p_values.reserve(candidates.size());

    for (const CandidateObservation& candidate : candidates) {
        RegressionFinding finding;
        finding.key = candidate.key;
        finding.supported =
                candidate.baseline_n >= config.min_samples_per_group &&
                candidate.experiment_n >= config.min_samples_per_group;

        if (!finding.supported) {
            finding.test = WelchResult();
            finding.test.p_value = 1.0L;
            finding.adjusted_p_value = 1.0L;
            findings.push_back(std::move(finding));
            continue;
        }

        finding.test = welchTest(
                candidate.baseline_mean, candidate.baseline_variance,
                candidate.baseline_n, candidate.experiment_mean,
                candidate.experiment_variance, candidate.experiment_n,
                config.alternative);

        long double abs_effect = std::fabsl(finding.test.effect);
        bool absolute_ok =
                abs_effect >= static_cast<long double>(config.min_absolute_effect);
        bool relative_ok =
                std::isfinite(finding.test.relative_effect) &&
                finding.test.relative_effect >=
                        static_cast<long double>(config.min_relative_effect);
        finding.passes_effect_filters = absolute_ok && relative_ok;

        tested_p_values.push_back(finding.test.p_value);
        findings.push_back(std::move(finding));
    }

    std::vector<RankedPValue> ranked =
            benjaminiHochberg(tested_p_values, config.fdr_q);
    std::vector<std::size_t> tested_order(findings.size());
    std::size_t tested = 0;
    for (std::size_t i = 0; i < findings.size(); ++i) {
        if (findings[i].supported) {
            tested_order[tested++] = i;
        }
    }
    for (const RankedPValue& entry : ranked) {
        RegressionFinding& finding = findings[tested_order[entry.index]];
        finding.adjusted_p_value = entry.adjusted_p_value;
        finding.significant = entry.significant &&
                finding.passes_effect_filters;
    }

    std::stable_sort(findings.begin(), findings.end(),
                     [](const RegressionFinding& lhs,
                        const RegressionFinding& rhs) {
                         if (lhs.adjusted_p_value != rhs.adjusted_p_value) {
                             return lhs.adjusted_p_value <
                                    rhs.adjusted_p_value;
                         }
                         if (lhs.test.p_value != rhs.test.p_value) {
                             return lhs.test.p_value < rhs.test.p_value;
                         }
                         return lhs.key < rhs.key;
                     });
    return findings;
}

}  // namespace profmerge

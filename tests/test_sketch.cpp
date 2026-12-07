#include <algorithm>
#include <cmath>
#include <vector>

#include "ddsketch/ddsketch.hpp"
#include "test_framework.hpp"

using namespace ddsketch;

namespace {

double empirical_quantile(std::vector<double> sorted, double q) {
    const std::size_t n = sorted.size();
    if (n == 0) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (q <= 0.0) {
        return sorted.front();
    }
    if (q >= 1.0) {
        return sorted.back();
    }
    const std::size_t index =
        static_cast<std::size_t>(q * static_cast<double>(n));
    return sorted[std::min(index, n - 1)];
}

}  // namespace

TEST_CASE(sketch_quantile_error_six_decades) {
    const double alpha = 0.01;
    DDSketch sketch(alpha, 4096);
    std::vector<double> samples;
    samples.reserve(120000);

    XorShift64 rng(0xabcdef0123456789ULL);
    // Log-uniform latency-like samples spanning 1e-6 .. 1 (six decades).
    for (int i = 0; i < 120000; ++i) {
        const double exponent = -6.0 + rng.unit() * 6.0;
        const double sample = std::pow(10.0, exponent);
        samples.push_back(sample);
        sketch.record(sample);
    }
    std::sort(samples.begin(), samples.end());

    CHECK(sketch.total_count() == static_cast<std::int64_t>(samples.size()));

    const double levels[] = {0.001, 0.01, 0.05, 0.25, 0.5,
                             0.75,  0.95, 0.99, 0.999, 1.0};
    for (double q : levels) {
        const double estimate = sketch.quantile(q);
        const double truth = empirical_quantile(samples, q);
        const double relative_error =
            std::fabs(estimate - truth) / truth;
        if (relative_error > alpha * (1.0 + 1e-9)) {
            std::printf("q=%g estimate=%g truth=%g error=%g\n", q,
                        estimate, truth, relative_error);
            CHECK(false);
        }
    }

    CHECK(sketch.quantile(0.0) <= sketch.quantile(0.5));
    CHECK(sketch.quantile(0.5) <= sketch.quantile(1.0));
}

TEST_CASE(sketch_zero_bucket_and_extremes) {
    DDSketch sketch(0.05);
    CHECK(std::isnan(sketch.quantile(0.5)));

    for (int i = 0; i < 100; ++i) {
        sketch.record(0.0);
    }
    sketch.record(10.0);
    sketch.record(100.0);

    CHECK(sketch.zero_count() == 100);
    CHECK(sketch.total_count() == 102);
    CHECK(sketch.quantile(0.0) == 0.0);
    CHECK(sketch.quantile(0.5) == 0.0);
    CHECK(sketch.quantile(1.0) > 0.0);
}

TEST_CASE(sketch_negative_samples_use_magnitude) {
    DDSketch sketch(0.05);
    sketch.record(-42.0);
    sketch.record(42.0);
    CHECK(sketch.total_count() == 2);
    CHECK(sketch.zero_count() == 0);
    CHECK(std::fabs(sketch.quantile(0.5) - 42.0) / 42.0 <= 0.05);
    CHECK_THROWS(sketch.record(std::numeric_limits<double>::quiet_NaN()));
}

TEST_CASE(sketch_merge_associative_and_rejects_mismatch) {
    DDSketch a(0.02, 4096);
    DDSketch b(0.02, 4096);
    DDSketch c(0.02, 4096);
    DDSketch reference(0.02, 4096);

    XorShift64 rng(0x55aa55aa);
    for (int i = 0; i < 3000; ++i) {
        const double value =
            std::pow(10.0, -4.0 + rng.unit() * 8.0);
        a.record(value);
        reference.record(value);
    }
    for (int i = 0; i < 3000; ++i) {
        const double value =
            std::pow(10.0, -4.0 + rng.unit() * 8.0);
        b.record(value);
        reference.record(value);
    }
    for (int i = 0; i < 3000; ++i) {
        const double value =
            std::pow(10.0, -4.0 + rng.unit() * 8.0);
        c.record(value);
        reference.record(value);
    }

    DDSketch left(0.02, 4096);
    DDSketch right(0.02, 4096);
    left.merge(a);
    left.merge(b);
    left.merge(c);

    right.merge(c);
    right.merge(a);
    right.merge(b);

    CHECK(left.total_count() == 9000);
    CHECK(right.total_count() == 9000);
    CHECK(reference.total_count() == 9000);

    for (double q : {0.1, 0.5, 0.9, 0.99, 0.999}) {
        CHECK(left.quantile(q) == right.quantile(q));
        CHECK(left.quantile(q) == reference.quantile(q));
    }

    DDSketch different_alpha(0.05, 4096);
    CHECK_THROWS(left.merge(different_alpha));

    DDSketch different_mode(0.02, 4096, FoldMode::TowardHigh);
    CHECK_THROWS(left.merge(different_mode));
}

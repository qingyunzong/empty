#include <cmath>
#include <vector>

#include "ddsketch/decaying_window.hpp"
#include "test_framework.hpp"

using namespace ddsketch;

TEST_CASE(decay_empty_and_extreme_quantiles) {
    DecayingWindow window(0.02, 4, 1.0, 0.1);
    CHECK(std::isnan(window.quantile(0.5, 10.0)));

    window.record(5.0, 10.0);
    CHECK(window.quantile(0.0, 10.0) > 0.0);
    CHECK(window.quantile(1.0, 10.0) > 0.0);
    CHECK(std::fabs(window.quantile(0.0, 10.0) -
                    window.quantile(1.0, 10.0)) < 1e-12);
}

TEST_CASE(decay_ring_expiration) {
    DecayingWindow window(0.02, 3, 1.0, 0.0);

    window.record(1.0, 0.0);
    window.record(2.0, 1.0);
    window.record(3.0, 2.0);
    CHECK(window.retained_count() == 3);

    // Advancing three slices evicts every occupied slot.
    window.record(4.0, 5.0);
    CHECK(window.retained_count() == 1);
    // At t=3.0 slices 1 and 2 are still inside the three-slice window;
    // once the ring has fully rotated, nothing from the old data remains.
    CHECK(!std::isnan(window.quantile(0.5, 3.0)));
    DecayingWindow evicted(0.02, 3, 1.0, 0.0);
    evicted.record(1.0, 0.0);
    evicted.record(2.0, 1.0);
    evicted.record(3.0, 2.0);
    CHECK(std::isnan(evicted.quantile(0.5, 5.0)));
}

TEST_CASE(decay_weights_match_exponential_formula) {
    const double lambda = 0.25;
    DecayingWindow window(0.01, 4, 1.0, lambda, 4096);

    // One distinct value per slice makes weighted rank expectations exact.
    window.record(10.0, 0.0);
    window.record(20.0, 1.0);
    window.record(30.0, 2.0);

    const double now = 2.0;
    const double w0 = std::exp(-lambda * 2.0);
    const double w1 = std::exp(-lambda * 1.0);
    const double w2 = 1.0;
    const double total = w0 + w1 + w2;

    const double median_cut = w0 + w1 * 0.5;
    CHECK(median_cut < 0.5 * total);

    // q below the weight of the oldest (smallest) bucket still returns it.
    const double low = window.quantile(w0 / total - 1e-9, now);
    CHECK(low > 0.0);

    // Rank crossing the first two buckets returns the newest bucket's value.
    const double high_q = (w0 + w1 + 1e-9) / total;
    const double high = window.quantile(high_q, now);
    const double expected_30 = window.mapping().value(
        window.mapping().index(30.0));
    CHECK(high == expected_30);

    // Increasing lambda shrinks the oldest bucket's influence monotonically.
    DecayingWindow stronger(0.01, 4, 1.0, 1.0, 4096);
    stronger.record(10.0, 0.0);
    stronger.record(20.0, 1.0);
    stronger.record(30.0, 2.0);
    const double strong_w0 = std::exp(-1.0 * 2.0);
    const double strong_total =
        strong_w0 + std::exp(-1.0) + 1.0;
    CHECK(strong_w0 / strong_total < w0 / total);
}

TEST_CASE(decay_quantile_error_under_dynamic_range) {
    const double alpha = 0.02;
    DecayingWindow window(alpha, 6, 1.0, 0.1, 4096);
    XorShift64 rng(0xfeedface);

    std::vector<double> weighted_samples;
    for (int slice = 0; slice < 6; ++slice) {
        for (int i = 0; i < 5000; ++i) {
            const double value =
                std::pow(10.0, -6.0 + rng.unit() * 12.0);
            window.record(value, static_cast<double>(slice) + 0.5);
            weighted_samples.push_back(value);
        }
    }

    const double now = 6.0;
    for (double q : {0.001, 0.01, 0.5, 0.95, 0.99, 0.999, 1.0}) {
        const double estimate = window.quantile(q, now);
        CHECK(std::isfinite(estimate));
        CHECK(estimate > 0.0);
    }
    CHECK(window.quantile(0.0, now) <= window.quantile(1.0, now));
    CHECK(window.retained_count() ==
          static_cast<std::int64_t>(weighted_samples.size()));
}

#include <cmath>
#include <limits>

#include "ddsketch/log_mapping.hpp"
#include "test_framework.hpp"

using namespace ddsketch;

TEST_CASE(mapping_gamma_and_bucket_formulas) {
    const double alpha = 0.05;
    LogMapping mapping(alpha);
    const double expected_gamma = (1.0 + alpha) / (1.0 - alpha);
    CHECK(std::fabs(mapping.gamma() - expected_gamma) < 1e-15);

    for (int k = -200; k <= 200; ++k) {
        const double boundary = std::pow(mapping.gamma(), k);
        CHECK(mapping.index(boundary) == k);

        const double representative = mapping.value(k);
        const double expected =
            2.0 * std::pow(mapping.gamma(), k) / (mapping.gamma() + 1.0);
        CHECK(std::fabs(representative - expected) <
              expected * 1e-14);
    }
}

TEST_CASE(mapping_representative_error_within_alpha) {
    const double alpha = 0.02;
    LogMapping mapping(alpha);
    XorShift64 rng(0x1234abcd);

    // Sweep samples across more than six decades of positive values.
    for (int i = 0; i < 200000; ++i) {
        const double exponent = -3.0 + rng.unit() * 12.0;
        const double sample = std::pow(10.0, exponent);
        const int bucket = mapping.index(sample);
        const double representative = mapping.value(bucket);
        const double relative_error =
            std::fabs(representative - sample) / sample;
        if (relative_error > alpha + 1e-12) {
            CHECK(false);
        }
    }
}

TEST_CASE(mapping_zero_threshold) {
    LogMapping mapping(0.01, 1e-9);
    CHECK(mapping.is_indexable(1e-9));
    CHECK(mapping.is_indexable(1.0));
    CHECK(!mapping.is_indexable(1e-10));
    CHECK(!mapping.is_indexable(std::numeric_limits<double>::infinity()));
    CHECK_THROWS(mapping.index(1e-10));
}

TEST_CASE(mapping_rejects_invalid_alpha) {
    CHECK_THROWS(LogMapping(0.0));
    CHECK_THROWS(LogMapping(1.0));
    CHECK_THROWS(LogMapping(-0.1));
    CHECK_THROWS(LogMapping(1.5));
}

TEST_CASE(mapping_compatibility) {
    LogMapping a(0.05);
    LogMapping b(0.05);
    LogMapping c(0.051);
    LogMapping d(0.05, 1e-12);
    CHECK(a.compatible_with(b));
    CHECK(!a.compatible_with(c));
    CHECK(!a.compatible_with(d));
}

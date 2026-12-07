#include "hdr_histogram/hdr_histogram.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void report_failure(const char* expression, const char* file, int line,
                    const std::string& detail = "") {
    ++g_failures;
    std::cerr << "FAIL: " << expression << " (" << file << ":" << line
              << ")";
    if (!detail.empty()) {
        std::cerr << " -- " << detail;
    }
    std::cerr << '\n';
}

#define CHECK(expression)                                                  \
    do {                                                                   \
        ++g_checks;                                                        \
        if (!(expression)) {                                               \
            report_failure(#expression, __FILE__, __LINE__);              \
        }                                                                  \
    } while (0)

#define CHECK_EQ(actual, expected)                                        \
    do {                                                                   \
        ++g_checks;                                                        \
        auto actual_value = (actual);                                      \
        auto expected_value = (expected);                                  \
        if (!(actual_value == expected_value)) {                           \
            report_failure(                                                \
                #actual " == " #expected, __FILE__, __LINE__,              \
                "got " +                                                   \
                    std::to_string(                                        \
                        static_cast<long long>(actual_value)) +            \
                    " want " +                                             \
                    std::to_string(                                        \
                        static_cast<long long>(expected_value)));          \
        }                                                                  \
    } while (0)

void test_construction_bit_math() {
    using hdrhist::detail::clz64;
    using hdrhist::detail::next_power_of_two;
    using hdrhist::detail::zigzag_decode;
    using hdrhist::detail::zigzag_encode;

    CHECK_EQ(clz64(0), 64);
    CHECK_EQ(clz64(1), 63);
    CHECK_EQ(clz64(2), 62);
    CHECK_EQ(clz64(1ULL << 63), 0);
    CHECK_EQ(clz64(0x80000000ULL), 32);

    // Smallest power of two >= 2 * 10^d:
    // 32, 256, 2048, 32768, 262144.
    const std::uint64_t expected_sub_buckets[] = {
        32, 256, 2048, 32768, 262144};
    for (int digits = 1; digits <= 5; ++digits) {
        hdrhist::HdrHistogram histogram(1, 3600ULL * 1000 * 1000, digits);
        CHECK_EQ(histogram.sub_bucket_count(),
                 expected_sub_buckets[digits - 1]);
        CHECK_EQ(histogram.unit_magnitude(), 0);
        CHECK_EQ(histogram.sub_bucket_half_count(),
                 histogram.sub_bucket_count() / 2);
        CHECK_EQ(histogram.sub_bucket_half_count_mask(),
                 histogram.sub_bucket_count() / 2 - 1);
    }

    CHECK_EQ(next_power_of_two(1), 1u);
    CHECK_EQ(next_power_of_two(2), 2u);
    CHECK_EQ(next_power_of_two(20), 32u);
    CHECK_EQ(next_power_of_two(2000), 2048u);
    CHECK_EQ(next_power_of_two(200000), 262144u);

    hdrhist::HdrHistogram scaled(1024, 1024ULL * 1024 * 1024, 3);
    CHECK_EQ(scaled.unit_magnitude(), 10);
    CHECK_EQ(scaled.lowest_discernible_value(), 1024u);
    CHECK_EQ(scaled.counts_index_for_value(0), 0);
    CHECK_EQ(scaled.counts_index_for_value(1024), 1);

    bool threw = false;
    try {
        hdrhist::HdrHistogram bad(1, 1000, 6);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
        hdrhist::HdrHistogram bad(3, 1000, 2);  // not a power of two
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);

    for (std::int64_t value = -1000; value <= 1000; ++value) {
        CHECK_EQ(static_cast<std::int64_t>(
                     zigzag_decode(zigzag_encode(value))),
                 value);
    }
}

void test_range_boundary_mapping() {
    hdrhist::HdrHistogram histogram(1, 3600000000ULL, 3);
    CHECK_EQ(histogram.counts_index_for_value(0), 0);
    CHECK_EQ(histogram.counts_index_for_value(1), 1);
    CHECK_EQ(histogram.value_at_index(0), 0u);
    CHECK_EQ(histogram.value_at_index(1), 1u);

    const int max_index =
        histogram.counts_index_for_value(3600000000ULL);
    CHECK(max_index >= 0);
    CHECK(static_cast<std::size_t>(max_index) <
          histogram.counts_length());
    CHECK_EQ(histogram.counts_index_for_value(3600000001ULL), -1);

    std::uint64_t expected_low = 1;
    for (std::size_t i = 1; i < histogram.counts_length(); ++i) {
        const std::uint64_t low =
            histogram.value_at_index(static_cast<int>(i));
        if (low > 3600000000ULL ||
            histogram.counts_index_for_value(low) !=
                static_cast<int>(i)) {
            continue;  // duplicate region or padding: never mapped to
        }
        const std::uint64_t high =
            histogram.highest_equivalent_value_at_index(
                static_cast<int>(i));
        CHECK(low <= high);
        CHECK_EQ(low, expected_low);
        CHECK_EQ(histogram.counts_index_for_value(low),
                 static_cast<int>(i));
        if (high <= 3600000000ULL) {
            CHECK_EQ(histogram.counts_index_for_value(high),
                     static_cast<int>(i));
        }
        expected_low = high + 1;
    }
    // The final bucket is partial; coverage must at least reach htv.
    CHECK(expected_low > 3600000000ULL);

    std::mt19937_64 rng(0xC0FFEE);
    for (int sample = 0; sample < 20000; ++sample) {
        const std::uint64_t value = 1 + rng() % 3600000000ULL;
        const std::uint64_t low =
            histogram.lowest_equivalent_value(value);
        const std::uint64_t high =
            histogram.highest_equivalent_value(value);
        CHECK(low <= value && value <= high);
        const double relative =
            static_cast<double>(high - low) /
            static_cast<double>(value == 0 ? 1 : value);
        // Bucket 0 granularity is 1 unit; allow that absolute floor.
        CHECK(relative <= 0.001 + 1.0 / static_cast<double>(value) + 1e-12);
    }

    CHECK(!histogram.record_value(3600000001ULL));
    CHECK_EQ(histogram.dropped_count(), 1u);
    CHECK_EQ(histogram.total_count(), 0u);
}

void test_coordinated_omission() {
    constexpr std::uint64_t interval = 100;
    constexpr std::uint64_t stall = 100000;

    hdrhist::HdrHistogram naive(1, 1000000, 3);
    hdrhist::HdrHistogram corrected(1, 1000000, 3);

    for (int i = 0; i < 999; ++i) {
        naive.record_value(interval);
        corrected.record_corrected_value(interval, interval);
    }
    naive.record_value(stall);
    const auto back_filled =
        corrected.record_corrected_value(stall, interval);
    CHECK_EQ(back_filled, 1000u);

    CHECK_EQ(naive.total_count(), 1000u);
    CHECK_EQ(corrected.total_count(), 1999u);

    // Naive sampling hides the stall from every percentile below the max.
    CHECK_EQ(naive.p99(), interval);
    CHECK_EQ(naive.p999(), interval);
    CHECK_EQ(naive.max_value(), stall);

    // Corrected recording keeps the stall visible in the deep tail.
    CHECK(corrected.p99() >= 1000);
    CHECK(corrected.p999() > naive.p999());
    CHECK_EQ(corrected.max_value(), stall);
    CHECK(corrected.p9999() >= 90000);
    CHECK(corrected.mean() > naive.mean());

    hdrhist::HdrHistogram single(1, 1000000, 3);
    CHECK_EQ(single.record_corrected_value(250, interval), 3u);
    CHECK_EQ(single.total_count(), 3u);
    CHECK_EQ(single.count_at_index(
                 single.counts_index_for_value(250)),
             1u);
    CHECK_EQ(single.count_at_index(
                 single.counts_index_for_value(150)),
             1u);
    CHECK_EQ(single.count_at_index(
                 single.counts_index_for_value(50)),
             1u);
}

void test_quantiles_and_stats() {
    hdrhist::HdrHistogram histogram(1, 100000, 3);
    for (std::uint64_t value = 1; value <= 1000; ++value) {
        histogram.record_value(value);
    }
    CHECK_EQ(histogram.total_count(), 1000u);
    CHECK_EQ(histogram.min_value(), 1u);
    CHECK(histogram.max_value() >= 1000);
    CHECK(histogram.p50() >= 495 && histogram.p50() <= 505);
    CHECK(histogram.p99() >= 985 && histogram.p99() <= 995);
    CHECK(histogram.p9999() >= 999);

    const double expected_mean = 500.5;
    CHECK(std::fabs(histogram.mean() - expected_mean) < 0.05);

    double variance = 0.0;
    for (std::uint64_t value = 1; value <= 1000; ++value) {
        const double delta =
            static_cast<double>(value) - expected_mean;
        variance += delta * delta;
    }
    variance /= 1000.0;
    CHECK(std::fabs(histogram.stddev() - std::sqrt(variance)) < 0.5);
}

void test_merges_and_difference() {
    hdrhist::HdrHistogram left(1, 100000, 3);
    hdrhist::HdrHistogram right(1, 100000, 3);
    left.record_value(100, 3);
    right.record_value(100, 2);
    right.record_value(2000, 5);

    hdrhist::HdrHistogram merged(1, 100000, 3);
    merged.merge_from(left);
    merged.merge_from(right);
    CHECK_EQ(merged.total_count(), 10u);
    CHECK_EQ(merged.count_at_index(
                 merged.counts_index_for_value(100)),
             5u);
    CHECK_EQ(merged.count_at_index(
                 merged.counts_index_for_value(2000)),
             5u);

    hdrhist::HdrHistogram diff(1, 100000, 3);
    diff.merge_from(merged);
    CHECK_EQ(diff.subtract(right), 0u);
    CHECK_EQ(diff.total_count(), left.total_count());
    CHECK_EQ(diff.count_at_index(
                 diff.counts_index_for_value(100)),
             3u);
    CHECK_EQ(diff.count_at_index(
                 diff.counts_index_for_value(2000)),
             0u);

    // Cross-precision, lossless upper-bound merge conserves sample count.
    hdrhist::HdrHistogram fine(1, 100000, 4);
    hdrhist::HdrHistogram coarse(1, 100000, 2);
    for (std::uint64_t value = 1; value <= 5000; ++value) {
        fine.record_value(value);
        coarse.record_value(value);
    }

    hdrhist::HdrHistogram target(1, 100000, 2);
    const auto out_of_range = target.merge_from(fine);
    CHECK_EQ(out_of_range, 0u);
    CHECK_EQ(target.total_count(), fine.total_count());
    // Lossless upper-bound property: every value v recorded by the fine
    // histogram lands in a coarse bucket whose high edge is >= v.
    for (std::uint64_t value = 1; value <= 5000; ++value) {
        CHECK(target.highest_equivalent_value(value) >= value);
    }
    CHECK_EQ(target.max_value(), fine.max_value());

    hdrhist::HdrHistogram fine_target(1, 100000, 4);
    fine_target.merge_from(coarse);
    CHECK_EQ(fine_target.total_count(), coarse.total_count());

    hdrhist::HdrHistogram small(1, 100000, 3);
    small.record_value(100, 1);
    CHECK_EQ(merged.subtract(small), 0u);
}

void test_saturated_counters() {
    hdrhist::HdrHistogram histogram(1, 1000, 2);
    const auto max =
        std::numeric_limits<hdrhist::Count>::max();
    histogram.record_value(10, max - 1);
    histogram.record_value(10, 2);
    CHECK(histogram.has_overflown());
    CHECK_EQ(histogram.count_at_index(
                 histogram.counts_index_for_value(10)),
             max);
    CHECK_EQ(histogram.total_count(), max);

    // Saturated counters must keep absorbing further increments.
    histogram.record_value(10, 5);
    CHECK_EQ(histogram.count_at_index(
                 histogram.counts_index_for_value(10)),
             max);
}

void test_snapshot_roundtrip_and_rejection() {
    hdrhist::HdrHistogram histogram(1, 1000000, 3);
    for (std::uint64_t value = 1; value <= 5000; value += 7) {
        histogram.record_value(value, (value % 5) + 1);
    }
    histogram.record_value(999999);

    const auto wire = hdrhist::encode_snapshot(histogram);
    auto restored =
        hdrhist::decode_snapshot(wire.data(), wire.size());

    CHECK_EQ(restored.total_count(), histogram.total_count());
    CHECK_EQ(restored.counts_length(), histogram.counts_length());
    CHECK_EQ(restored.significant_digits(),
             histogram.significant_digits());
    CHECK_EQ(restored.highest_trackable_value(),
             histogram.highest_trackable_value());
    for (std::size_t i = 0; i < histogram.counts_length(); ++i) {
        CHECK_EQ(restored.count_at_index(static_cast<int>(i)),
                 histogram.count_at_index(static_cast<int>(i)));
    }
    CHECK_EQ(restored.p9999(), histogram.p9999());
    CHECK(std::fabs(restored.mean() - histogram.mean()) < 1e-9);

    hdrhist::HdrHistogram empty(1, 10000, 2);
    const auto empty_wire = hdrhist::encode_snapshot(empty);
    auto empty_restored =
        hdrhist::decode_snapshot(empty_wire.data(), empty_wire.size());
    CHECK_EQ(empty_restored.total_count(), 0u);
    CHECK_EQ(empty_restored.counts_length(), empty.counts_length());

    auto expect_rejected = [&](const std::vector<std::uint8_t>& packet,
                               const char* label) {
        bool rejected = false;
        try {
            hdrhist::decode_snapshot(packet.data(), packet.size());
        } catch (const hdrhist::SnapshotError&) {
            rejected = true;
        }
        if (!rejected) {
            ++g_checks;
            report_failure(label, __FILE__, __LINE__,
                           "corrupt packet was accepted");
        } else {
            ++g_checks;
        }
    };

    // Truncated at every possible cut point.
    for (std::size_t cut = 0; cut < wire.size(); ++cut) {
        std::vector<std::uint8_t> truncated(
            wire.begin(),
            wire.begin() + static_cast<std::ptrdiff_t>(cut));
        expect_rejected(truncated, "truncated stream");
    }

    // Length field lying about the payload size.
    auto bad_length = wire;
    bad_length[4] = static_cast<std::uint8_t>(bad_length[4] + 1);
    expect_rejected(bad_length, "inconsistent length field");

    // Flipped payload byte must fail CRC before any counter is trusted.
    auto corrupted = wire;
    corrupted[wire.size() - 1] ^= 0x01;
    expect_rejected(corrupted, "CRC corruption");

    // Damaged magic.
    auto bad_magic = wire;
    bad_magic[8] = 'X';
    expect_rejected(bad_magic, "bad magic");

    // Trailing garbage after a structurally valid payload.
    auto trailing = wire;
    trailing.push_back(0x00);
    expect_rejected(trailing, "trailing garbage");
}

}  // namespace

int main() {
    test_construction_bit_math();
    test_range_boundary_mapping();
    test_coordinated_omission();
    test_quantiles_and_stats();
    test_merges_and_difference();
    test_saturated_counters();
    test_snapshot_roundtrip_and_rejection();

    std::cout << "checks: " << g_checks
              << ", failures: " << g_failures << '\n';
    return g_failures == 0 ? 0 : 1;
}

#include "bsi/bit_sliced_index.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace bsi;

namespace {

constexpr std::size_t kLargeRows = 100000;

int g_checks = 0;
int g_failures = 0;

#define BSI_CHECK(condition)                                                            \
    do {                                                                               \
        ++g_checks;                                                                    \
        if (!(condition)) {                                                            \
            ++g_failures;                                                              \
            std::cerr << "CHECK failed: " #condition " at " << __FILE__ << ':'            \
                      << __LINE__ << '\n';                                              \
        }                                                                              \
    } while (false)

std::string toStringInt128(Int128 value) {
    if (value == 0) {
        return "0";
    }
    bool negative = value < 0;
    UInt128 magnitude =
        negative ? static_cast<UInt128>(-value) : static_cast<UInt128>(value);
    std::string digits;
    while (magnitude != 0) {
        digits.push_back(static_cast<char>('0' + magnitude % 10U));
        magnitude /= 10U;
    }
    if (negative) {
        digits.push_back('-');
    }
    std::reverse(digits.begin(), digits.end());
    return digits;
}

std::string toStringUInt128(UInt128 value) {
    if (value == 0) {
        return "0";
    }
    std::string digits;
    while (value != 0) {
        digits.push_back(static_cast<char>('0' + value % 10U));
        value /= 10U;
    }
    std::reverse(digits.begin(), digits.end());
    return digits;
}

const char* operatorName(CompareOp op) {
    switch (op) {
        case CompareOp::Equal:
            return "eq";
        case CompareOp::NotEqual:
            return "ne";
        case CompareOp::Less:
            return "lt";
        case CompareOp::LessEqual:
            return "le";
        case CompareOp::Greater:
            return "gt";
        case CompareOp::GreaterEqual:
            return "ge";
    }
    return "unknown";
}

template <typename T>
bool matchesValue(T value, CompareOp op, T bound) {
    switch (op) {
        case CompareOp::Equal:
            return value == bound;
        case CompareOp::NotEqual:
            return value != bound;
        case CompareOp::Less:
            return value < bound;
        case CompareOp::LessEqual:
            return value <= bound;
        case CompareOp::Greater:
            return value > bound;
        case CompareOp::GreaterEqual:
            return value >= bound;
    }
    return false;
}

template <typename T>
std::vector<std::size_t> bruteCompare(
    const std::vector<std::optional<T>>& values,
    const std::vector<unsigned char>& alive,
    const Bitmap& filter,
    CompareOp op,
    T bound) {
    std::vector<std::size_t> expected;
    for (std::size_t row = 0; row < values.size(); ++row) {
        if (alive[row] == 0 || !values[row].has_value() || !filter.test(row)) {
            continue;
        }
        if (matchesValue(*values[row], op, bound)) {
            expected.push_back(row);
        }
    }
    return expected;
}

template <typename T>
std::vector<std::size_t> bruteBetween(
    const std::vector<std::optional<T>>& values,
    const std::vector<unsigned char>& alive,
    const Bitmap& filter,
    T low,
    T high) {
    std::vector<std::size_t> expected;
    for (std::size_t row = 0; row < values.size(); ++row) {
        if (alive[row] == 0 || !values[row].has_value() || !filter.test(row)) {
            continue;
        }
        const T value = *values[row];
        if (value >= low && value <= high) {
            expected.push_back(row);
        }
    }
    return expected;
}

template <typename T>
std::vector<std::size_t> bruteTopK(
    const std::vector<std::optional<T>>& values,
    const std::vector<unsigned char>& alive,
    const Bitmap& filter,
    std::size_t k,
    bool descending) {
    std::vector<std::size_t> rows;
    for (std::size_t row = 0; row < values.size(); ++row) {
        if (alive[row] != 0 && values[row].has_value() && filter.test(row)) {
            rows.push_back(row);
        }
    }
    std::sort(rows.begin(), rows.end(), [&](std::size_t left, std::size_t right) {
        const T left_value = *values[left];
        const T right_value = *values[right];
        if (left_value != right_value) {
            return descending ? left_value > right_value
                              : left_value < right_value;
        }
        return left < right;
    });
    if (rows.size() > k) {
        rows.resize(k);
    }
    return rows;
}

void expectRowsEqual(const std::vector<std::size_t>& actual,
                     const std::vector<std::size_t>& expected,
                     const std::string& label) {
    ++g_checks;
    if (actual == expected) {
        return;
    }
    ++g_failures;
    std::cerr << "Row-set mismatch: " << label << " actual=" << actual.size()
              << " expected=" << expected.size() << '\n';
    const std::size_t shown = std::min<std::size_t>(
        20, std::min(actual.size(), expected.size()));
    for (std::size_t index = 0; index < shown; ++index) {
        if (actual[index] != expected[index]) {
            std::cerr << "  first ordered difference at index " << index
                      << ": actual row " << actual[index]
                      << ", expected row " << expected[index] << '\n';
            break;
        }
    }
}

Bitmap queryCompare(const BitSlicedIndex& index,
                    const Bitmap& filter,
                    std::int64_t bound,
                    CompareOp op) {
    return index.compareSigned(filter, bound, op);
}

Bitmap queryCompare(const BitSlicedIndex& index,
                    const Bitmap& filter,
                    std::uint64_t bound,
                    CompareOp op) {
    return index.compareUnsigned(filter, bound, op);
}

Bitmap queryBetween(const BitSlicedIndex& index,
                    const Bitmap& filter,
                    std::int64_t low,
                    std::int64_t high) {
    return index.betweenSigned(filter, low, high);
}

Bitmap queryBetween(const BitSlicedIndex& index,
                    const Bitmap& filter,
                    std::uint64_t low,
                    std::uint64_t high) {
    return index.betweenUnsigned(filter, low, high);
}

template <typename T>
void checkComparisonSuite(const BitSlicedIndex& index,
                          const std::vector<std::optional<T>>& values,
                          const std::vector<unsigned char>& alive,
                          const Bitmap& filter,
                          const std::vector<T>& bounds,
                          const std::vector<std::pair<T, T>>& ranges,
                          const std::string& label) {
    const CompareOp operations[] = {
        CompareOp::Equal,
        CompareOp::NotEqual,
        CompareOp::Less,
        CompareOp::LessEqual,
        CompareOp::Greater,
        CompareOp::GreaterEqual,
    };

    for (std::size_t bound_index = 0; bound_index < bounds.size(); ++bound_index) {
        const T bound = bounds[bound_index];
        for (CompareOp op : operations) {
            Bitmap result = queryCompare(index, filter, bound, op);
            std::vector<std::size_t> actual = result.setBits();
            std::vector<std::size_t> expected =
                bruteCompare(values, alive, filter, op, bound);
            expectRowsEqual(actual, expected,
                            label + " " + operatorName(op) +
                                " bound#" + std::to_string(bound_index));
            BSI_CHECK(result.cardinality() == actual.size());
        }
    }

    for (std::size_t range_index = 0; range_index < ranges.size(); ++range_index) {
        const auto [low, high] = ranges[range_index];
        Bitmap result = queryBetween(index, filter, low, high);
        std::vector<std::size_t> actual = result.setBits();
        std::vector<std::size_t> expected =
            bruteBetween(values, alive, filter, low, high);
        expectRowsEqual(actual, expected,
                        label + " between range#" + std::to_string(range_index));
    }
}

template <typename T>
void checkNullPredicates(const BitSlicedIndex& index,
                         const std::vector<std::optional<T>>& values,
                         const std::vector<unsigned char>& alive,
                         const Bitmap& filter,
                         const std::string& label) {
    std::vector<std::size_t> expected_null;
    std::vector<std::size_t> expected_non_null;
    for (std::size_t row = 0; row < values.size(); ++row) {
        if (alive[row] == 0 || !filter.test(row)) {
            continue;
        }
        if (values[row].has_value()) {
            expected_non_null.push_back(row);
        } else {
            expected_null.push_back(row);
        }
    }
    expectRowsEqual(index.nullRows(filter).setBits(), expected_null,
                    label + " null rows");
    expectRowsEqual(index.nonNullRows(filter).setBits(), expected_non_null,
                    label + " non-null rows");
}

template <typename T>
void checkAggregate(const BitSlicedIndex& index,
                    const std::vector<std::optional<T>>& values,
                    const std::vector<unsigned char>& alive,
                    const Bitmap& filter,
                    const std::string& label) {
    std::uint64_t expected_count = 0;
    Int128 expected_value_sum = 0;
    UInt128 expected_code_sum = 0;

    for (std::size_t row = 0; row < values.size(); ++row) {
        if (alive[row] == 0 || !values[row].has_value() || !filter.test(row)) {
            continue;
        }
        const T value = *values[row];
        ++expected_count;
        if constexpr (std::is_same_v<T, std::int64_t>) {
            expected_value_sum += static_cast<Int128>(value);
            expected_code_sum +=
                static_cast<UInt128>(BitSlicedIndex::encodeSigned(value));
        } else {
            expected_value_sum += static_cast<Int128>(static_cast<UInt128>(value));
            expected_code_sum += static_cast<UInt128>(value);
        }
    }

    const AggregateResult actual = index.aggregate(filter);
    BSI_CHECK(actual.count == expected_count);
    if (actual.value_sum != expected_value_sum) {
        ++g_failures;
        std::cerr << "Aggregate value sum mismatch: " << label << " actual="
                  << toStringInt128(actual.value_sum)
                  << " expected=" << toStringInt128(expected_value_sum) << '\n';
    }
    if (actual.encoded_sum != expected_code_sum) {
        ++g_failures;
        std::cerr << "Aggregate encoded sum mismatch: " << label << " actual="
                  << toStringUInt128(actual.encoded_sum)
                  << " expected=" << toStringUInt128(expected_code_sum) << '\n';
    }

    const long double expected_average =
        expected_count == 0
            ? 0.0L
            : static_cast<long double>(expected_value_sum) /
                  static_cast<long double>(expected_count);
    const long double tolerance_scale = std::max<long double>(
        1.0L, std::max(std::fabs(expected_average), std::fabs(actual.average)));
    BSI_CHECK(std::fabs(actual.average - expected_average) <=
              1e-12L * tolerance_scale);
}

template <typename T>
void checkTopK(const BitSlicedIndex& index,
               const std::vector<std::optional<T>>& values,
               const std::vector<unsigned char>& alive,
               const Bitmap& filter,
               std::size_t k,
               bool descending,
               const std::string& label) {
    const std::vector<std::size_t> expected =
        bruteTopK(values, alive, filter, k, descending);
    const std::vector<std::size_t> actual =
        descending ? index.topKRows(filter, k) : index.bottomKRows(filter, k);
    expectRowsEqual(actual, expected,
                    label + (descending ? " topK k=" : " bottomK k=") +
                        std::to_string(k));

    const std::vector<RankedRow> entries =
        descending ? index.topK(filter, k) : index.bottomK(filter, k);
    BSI_CHECK(entries.size() == actual.size());
    for (std::size_t index = 0; index < actual.size(); ++index) {
        BSI_CHECK(entries[index].row == actual[index]);
        if constexpr (std::is_same_v<T, std::int64_t>) {
            BSI_CHECK(entries[index].signed_value.has_value());
            BSI_CHECK(entries[index].signed_value.value() ==
                      *values[actual[index]]);
        } else {
            BSI_CHECK(entries[index].code == *values[actual[index]]);
        }
    }
}

BitSlicedIndex buildSignedBatch(
    const std::vector<std::optional<std::int64_t>>& values,
    std::size_t begin,
    std::size_t end) {
    BitSlicedIndex index(end - begin, Encoding::SignedOffset);
    for (std::size_t local = 0; begin + local < end; ++local) {
        const std::optional<std::int64_t>& value = values[begin + local];
        if (value.has_value()) {
            index.setSigned(local, *value);
        } else {
            index.setNull(local);
        }
    }
    index.recomputeDepth();
    index.compact();
    return index;
}

void testBitmapKernel() {
    std::cout << "Running bitmap kernel tests...\n";

    Bitmap sparse(2048);
    const std::vector<std::size_t> sparse_rows = {0, 63, 64, 1023, 1024, 1025, 2047};
    for (std::size_t row : sparse_rows) {
        sparse.set(row);
    }
    BSI_CHECK(sparse.cardinality() == sparse_rows.size());
    BSI_CHECK(sparse.denseChunkCount() == 0);
    sparse.compact();
    BSI_CHECK(sparse.denseChunkCount() == 0);
    for (std::size_t row : sparse_rows) {
        BSI_CHECK(sparse.test(row));
    }
    BSI_CHECK(!sparse.test(1));
    BSI_CHECK(!sparse.test(2046));
    sparse.clear(64);
    BSI_CHECK(sparse.cardinality() == sparse_rows.size() - 1);
    BSI_CHECK(!sparse.test(64));

    Bitmap dense(10000, true);
    dense.compact();
    BSI_CHECK(dense.cardinality() == 10000);
    BSI_CHECK(dense.denseChunkCount() == 10);
    BSI_CHECK(dense.test(0));
    BSI_CHECK(dense.test(9999));

    const std::size_t rows = 5000;
    Bitmap left(rows);
    Bitmap right(rows);
    std::vector<unsigned char> left_bits(rows, 0);
    std::vector<unsigned char> right_bits(rows, 0);
    std::mt19937_64 rng(0x123456789abcdef0ULL);

    for (std::size_t trial = 0; trial < 3000; ++trial) {
        const std::size_t row = static_cast<std::size_t>(rng() % rows);
        if ((rng() & 1ULL) != 0) {
            left.set(row);
            left_bits[row] = 1;
        } else {
            left.clear(row);
            left_bits[row] = 0;
        }
        if ((rng() & 1ULL) != 0) {
            right.set(row);
            right_bits[row] = 1;
        } else {
            right.clear(row);
            right_bits[row] = 0;
        }
    }

    BSI_CHECK(left.setBits().size() ==
              static_cast<std::size_t>(
                  std::count(left_bits.begin(), left_bits.end(), 1)));
    BSI_CHECK(right.setBits().size() ==
              static_cast<std::size_t>(
                  std::count(right_bits.begin(), right_bits.end(), 1)));

    Bitmap and_result = left & right;
    Bitmap or_result = left | right;
    Bitmap and_not_result = left.andNot(right);
    Bitmap not_result = ~left;

    std::size_t intersection_count = 0;
    for (std::size_t row = 0; row < rows; ++row) {
        BSI_CHECK(and_result.test(row) == (left_bits[row] != 0 && right_bits[row] != 0));
        BSI_CHECK(or_result.test(row) == (left_bits[row] != 0 || right_bits[row] != 0));
        BSI_CHECK(and_not_result.test(row) ==
                  (left_bits[row] != 0 && right_bits[row] == 0));
        BSI_CHECK(not_result.test(row) == (left_bits[row] == 0));
        if (left_bits[row] != 0 && right_bits[row] != 0) {
            ++intersection_count;
        }
    }
    BSI_CHECK(left.intersectionCount(right) == intersection_count);
    BSI_CHECK(and_result.cardinality() == intersection_count);

    Bitmap source(1024);
    for (std::size_t row : {std::size_t{0}, std::size_t{63}, std::size_t{64},
                            std::size_t{1023}}) {
        source.set(row);
    }
    Bitmap shifted;
    shifted.shiftOr(source, 100);
    BSI_CHECK(shifted.size() == 1124);
    for (std::size_t row : {std::size_t{0}, std::size_t{63}, std::size_t{64},
                            std::size_t{1023}}) {
        BSI_CHECK(shifted.test(row + 100));
    }
    BSI_CHECK(!shifted.test(99));
    BSI_CHECK(!shifted.test(101));
    BSI_CHECK(!shifted.test(162));
    BSI_CHECK(!shifted.test(1122));
}

void testTieCutoff() {
    std::cout << "Running tie-cutoff tests...\n";
    const std::size_t rows = 10;
    const std::vector<std::optional<std::int64_t>> values = {
        std::int64_t{100}, std::int64_t{100}, std::int64_t{100},
        std::int64_t{50},  std::int64_t{50},  std::int64_t{50},
        std::int64_t{50},  std::int64_t{0},   std::int64_t{0},
        std::int64_t{-1},
    };
    const std::vector<unsigned char> alive(rows, 1);
    BitSlicedIndex index(rows, Encoding::SignedOffset);
    for (std::size_t row = 0; row < rows; ++row) {
        index.setSigned(row, *values[row]);
    }
    index.recomputeDepth();
    index.compact();

    Bitmap all(rows, true);
    expectRowsEqual(index.topKRows(all, 5),
                    std::vector<std::size_t>{0, 1, 2, 3, 4}, "tie top5");
    expectRowsEqual(index.topKRows(all, 6),
                    std::vector<std::size_t>{0, 1, 2, 3, 4, 5}, "tie top6");
    expectRowsEqual(index.bottomKRows(all, 4),
                    std::vector<std::size_t>{9, 7, 8, 3}, "tie bottom4");

    Bitmap excluding_row_three(rows);
    for (std::size_t row = 0; row < rows; ++row) {
        if (row != 3) {
            excluding_row_three.set(row);
        }
    }
    expectRowsEqual(index.topKRows(excluding_row_three, 5),
                    std::vector<std::size_t>{0, 1, 2, 4, 5},
                    "tie top5 excluding row3");
    checkTopK(index, values, alive, all, 7, true, "tie-small");
    checkTopK(index, values, alive, all, 7, false, "tie-small");
}

void testDynamicDepthAndDeletion() {
    std::cout << "Running dynamic depth and deletion tests...\n";
    BitSlicedIndex dynamic_index(1, Encoding::Unsigned);
    dynamic_index.setUnsigned(0, 0);
    BSI_CHECK(dynamic_index.bitDepth() == 1);
    dynamic_index.setUnsigned(0, 1);
    BSI_CHECK(dynamic_index.bitDepth() == 1);
    dynamic_index.setUnsigned(0, 2);
    BSI_CHECK(dynamic_index.bitDepth() == 2);
    dynamic_index.setUnsigned(0, std::numeric_limits<std::uint64_t>::max());
    BSI_CHECK(dynamic_index.bitDepth() == 64);
    Bitmap one_row(1, true);
    BSI_CHECK(dynamic_index.compareUnsigned(
                  one_row, std::numeric_limits<std::uint64_t>::max(),
                  CompareOp::Equal)
                  .cardinality() == 1);

    BitSlicedIndex delete_index(8, Encoding::Unsigned);
    const std::vector<std::uint64_t> delete_values = {0, 1, 2, 3, 4, 5, 6, 100};
    for (std::size_t row = 0; row < delete_values.size(); ++row) {
        delete_index.setUnsigned(row, delete_values[row]);
    }
    delete_index.recomputeDepth();
    BSI_CHECK(delete_index.bitDepth() == 7);
    delete_index.deleteRow(7);
    delete_index.recomputeDepth();
    BSI_CHECK(delete_index.bitDepth() == 3);
    Bitmap eight_rows(8, true);
    BSI_CHECK(delete_index.compareUnsigned(eight_rows, 100, CompareOp::GreaterEqual)
                  .cardinality() == 0);
    BSI_CHECK(delete_index.compareUnsigned(eight_rows, 6, CompareOp::Equal)
                  .setBits() == std::vector<std::size_t>{6});
    BSI_CHECK(delete_index.existenceBitmap().cardinality() == 7);
    BSI_CHECK(!delete_index.isAlive(7));

    BitSlicedIndex update_index(4, Encoding::Unsigned);
    const std::vector<std::uint64_t> update_values = {1, 2, 3, 4};
    for (std::size_t row = 0; row < update_values.size(); ++row) {
        update_index.setUnsigned(row, update_values[row]);
    }
    update_index.recomputeDepth();
    BSI_CHECK(update_index.bitDepth() == 3);
    update_index.setUnsigned(3, 0);
    update_index.recomputeDepth();
    BSI_CHECK(update_index.bitDepth() == 2);
    Bitmap four_rows(4, true);
    BSI_CHECK(update_index.compareUnsigned(four_rows, 4, CompareOp::Equal)
                  .cardinality() == 0);
    BSI_CHECK(update_index.compareUnsigned(four_rows, 3, CompareOp::Equal)
                  .setBits() == std::vector<std::size_t>{2});
    BSI_CHECK(update_index.unsignedAt(3).value() == 0);
}

void testSparseCompression() {
    std::cout << "Running sparse/dense BSI compression tests...\n";
    constexpr std::size_t rows = 100000;
    const std::uint64_t max_value = std::numeric_limits<std::uint64_t>::max();

    std::vector<std::optional<std::uint64_t>> values(rows);
    std::vector<unsigned char> alive(rows, 1);
    BitSlicedIndex index(rows, Encoding::Unsigned);

    for (std::size_t row = 0; row < rows; ++row) {
        if (row % 101U == 0) {
            values[row] = std::nullopt;
            index.setNull(row);
        } else {
            const std::uint64_t value = static_cast<std::uint64_t>(row % 8U);
            values[row] = value;
            index.setUnsigned(row, value);
        }
    }

    const std::array<std::size_t, 3> high_rows = {1000, 50000, 99999};
    const std::array<std::uint64_t, 3> high_values = {
        max_value,
        std::uint64_t(1) << 63,
        max_value - 1,
    };
    for (std::size_t index_in_batch = 0; index_in_batch < high_rows.size();
         ++index_in_batch) {
        const std::size_t row = high_rows[index_in_batch];
        const std::uint64_t value = high_values[index_in_batch];
        values[row] = value;
        index.setUnsigned(row, value);
    }

    index.recomputeDepth();
    index.compact();
    BSI_CHECK(index.bitDepth() == 64);
    BSI_CHECK(index.slice(63).denseChunkCount() == 0);
    BSI_CHECK(index.slice(63).storedPayloadBytes() ==
              high_rows.size() * sizeof(std::uint16_t));
    BSI_CHECK(index.slice(0).denseChunkCount() >= 90);

    Bitmap all_rows(rows, true);
    expectRowsEqual(index.compareUnsigned(all_rows, max_value, CompareOp::Equal)
                        .setBits(),
                    std::vector<std::size_t>{1000}, "sparse max equality");
    expectRowsEqual(
        index.compareUnsigned(all_rows, std::uint64_t(1) << 63,
                              CompareOp::GreaterEqual)
            .setBits(),
        std::vector<std::size_t>{1000, 50000, 99999}, "sparse high range");

    checkAggregate(index, values, alive, all_rows, "sparse-compression");
    const std::vector<std::uint64_t> bounds = {
        0, 7, 8, std::uint64_t(1) << 63, max_value};
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges = {
        {0, 7},
        {std::uint64_t(1) << 63, max_value},
        {max_value, max_value},
    };
    checkComparisonSuite(index, values, alive, all_rows, bounds, ranges,
                         "sparse-compression");
    checkTopK(index, values, alive, all_rows, 5, true, "sparse-compression");
    checkTopK(index, values, alive, all_rows, 5, false, "sparse-compression");
}

void testSigned100k() {
    std::cout << "Running signed 100k consistency suite...\n";
    const std::int64_t min_value = std::numeric_limits<std::int64_t>::min();
    const std::int64_t max_value = std::numeric_limits<std::int64_t>::max();

    std::vector<std::optional<std::int64_t>> values(kLargeRows);
    std::vector<unsigned char> alive(kLargeRows, 1);
    std::mt19937_64 rng(0x517cc1b727220a95ULL);
    std::uniform_int_distribution<std::int64_t> distribution(min_value, max_value);

    for (std::size_t row = 0; row < kLargeRows; ++row) {
        if (row % 13 == 0) {
            values[row] = std::nullopt;
        } else {
            values[row] = distribution(rng);
        }
    }

    values[0] = min_value;
    values[1] = max_value;
    values[2] = static_cast<std::int64_t>(-1);
    values[3] = static_cast<std::int64_t>(0);
    values[4] = static_cast<std::int64_t>(1);
    for (std::size_t row = 10; row < 110; ++row) {
        values[row] = static_cast<std::int64_t>(42);
    }
    for (std::size_t row = 110; row < 210; ++row) {
        values[row] = static_cast<std::int64_t>(-42);
    }
    for (std::size_t row = 210; row < 260; ++row) {
        values[row] = static_cast<std::int64_t>(0);
    }

    BitSlicedIndex index(kLargeRows, Encoding::SignedOffset);
    for (std::size_t row = 0; row < kLargeRows; ++row) {
        if (values[row].has_value()) {
            index.setSigned(row, *values[row]);
        } else {
            index.setNull(row);
        }
    }
    index.recomputeDepth();
    index.compact();
    std::cout << "  " << index.stats() << '\n';
    BSI_CHECK(index.bitDepth() == 64);
    std::uint64_t non_null_count = 0;
    for (const auto& value : values) {
        if (value.has_value()) {
            ++non_null_count;
        }
    }
    BSI_CHECK(index.existenceBitmap().cardinality() == non_null_count);
    BSI_CHECK(index.aliveBitmap().cardinality() == kLargeRows);
    BSI_CHECK(index.signedAt(0).value() == min_value);
    BSI_CHECK(index.signedAt(1).value() == max_value);

    const Bitmap all_filter(kLargeRows, true);
    const Bitmap parity_filter = [&] {
        Bitmap filter(kLargeRows);
        for (std::size_t row = 0; row < kLargeRows; row += 3) {
            filter.set(row);
        }
        return filter;
    }();
    const Bitmap random_filter = [&] {
        Bitmap filter(kLargeRows);
        std::mt19937_64 filter_rng(0x9e3779b97f4a7c15ULL);
        for (std::size_t row = 0; row < kLargeRows; ++row) {
            if ((filter_rng() & 1ULL) != 0) {
                filter.set(row);
            }
        }
        return filter;
    }();

    const std::vector<std::int64_t> bounds = {
        min_value,
        min_value + static_cast<std::int64_t>(1),
        static_cast<std::int64_t>(-1000000000LL),
        static_cast<std::int64_t>(-1000000LL),
        static_cast<std::int64_t>(-42),
        static_cast<std::int64_t>(-1),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(1),
        static_cast<std::int64_t>(42),
        static_cast<std::int64_t>(1000000LL),
        static_cast<std::int64_t>(1000000000LL),
        max_value - static_cast<std::int64_t>(1),
        max_value,
    };
    const std::vector<std::pair<std::int64_t, std::int64_t>> ranges = {
        {min_value, max_value},
        {min_value, static_cast<std::int64_t>(-1)},
        {static_cast<std::int64_t>(1), max_value},
        {static_cast<std::int64_t>(-42), static_cast<std::int64_t>(42)},
        {static_cast<std::int64_t>(0), static_cast<std::int64_t>(0)},
        {static_cast<std::int64_t>(-1), static_cast<std::int64_t>(-1)},
        {static_cast<std::int64_t>(42), static_cast<std::int64_t>(42)},
        {static_cast<std::int64_t>(-1000000LL), static_cast<std::int64_t>(1000000LL)},
        {static_cast<std::int64_t>(100), static_cast<std::int64_t>(200000)},
        {static_cast<std::int64_t>(-200000), static_cast<std::int64_t>(-100)},
        {static_cast<std::int64_t>(100), static_cast<std::int64_t>(-100)},
    };

    checkComparisonSuite(index, values, alive, all_filter, bounds, ranges,
                         "signed-100k/full");
    checkNullPredicates(index, values, alive, all_filter, "signed-100k/full");
    checkAggregate(index, values, alive, all_filter, "signed-100k/full");
    for (std::size_t k : {std::size_t{0}, std::size_t{1}, std::size_t{2},
                          std::size_t{10}, std::size_t{100}, std::size_t{1000},
                          std::size_t{5000}, kLargeRows}) {
        checkTopK(index, values, alive, all_filter, k, true, "signed-100k/full");
        checkTopK(index, values, alive, all_filter, k, false, "signed-100k/full");
    }

    checkComparisonSuite(index, values, alive, parity_filter, bounds, ranges,
                         "signed-100k/parity");
    checkNullPredicates(index, values, alive, parity_filter, "signed-100k/parity");
    checkAggregate(index, values, alive, parity_filter, "signed-100k/parity");
    for (std::size_t k : {std::size_t{1}, std::size_t{10}, std::size_t{100},
                          std::size_t{1000}}) {
        checkTopK(index, values, alive, parity_filter, k, true,
                  "signed-100k/parity");
        checkTopK(index, values, alive, parity_filter, k, false,
                  "signed-100k/parity");
    }

    checkAggregate(index, values, alive, random_filter, "signed-100k/random");
    for (std::size_t k : {std::size_t{1}, std::size_t{100}, std::size_t{1000}}) {
        checkTopK(index, values, alive, random_filter, k, true,
                  "signed-100k/random");
        checkTopK(index, values, alive, random_filter, k, false,
                  "signed-100k/random");
    }

    std::cout << "Running transposed batch merge tests...\n";
    BitSlicedIndex left = buildSignedBatch(values, 0, 40000);
    BitSlicedIndex right = buildSignedBatch(values, 40000, kLargeRows);
    BitSlicedIndex merged = BitSlicedIndex::mergeTransposed(left, right);
    BSI_CHECK(merged.rowCount() == kLargeRows);
    BSI_CHECK(merged.bitDepth() == index.bitDepth());
    for (std::size_t bit = 0; bit < index.bitDepth(); ++bit) {
        BSI_CHECK(merged.slice(bit).equals(index.slice(bit)));
    }
    BSI_CHECK(merged.existenceBitmap().equals(index.existenceBitmap()));
    BSI_CHECK(merged.aliveBitmap().equals(index.aliveBitmap()));
    merged.compact();
    checkComparisonSuite(merged, values, alive, all_filter, bounds, ranges,
                         "signed-100k/merged");
    checkAggregate(merged, values, alive, all_filter, "signed-100k/merged");
    checkTopK(merged, values, alive, all_filter, 1000, true,
              "signed-100k/merged");
    checkTopK(merged, values, alive, all_filter, 1000, false,
              "signed-100k/merged");
}

void testUnsigned100k() {
    std::cout << "Running unsigned 100k consistency suite...\n";
    const std::uint64_t max_value = std::numeric_limits<std::uint64_t>::max();

    std::vector<std::optional<std::uint64_t>> values(kLargeRows);
    std::vector<unsigned char> alive(kLargeRows, 1);
    std::mt19937_64 rng(0x243f6a8885a308d3ULL);
    std::uniform_int_distribution<std::uint64_t> distribution(0, max_value);

    for (std::size_t row = 0; row < kLargeRows; ++row) {
        if (row % 19 == 0) {
            values[row] = std::nullopt;
        } else {
            values[row] = distribution(rng);
        }
    }

    values[0] = 0;
    values[1] = max_value;
    values[2] = 1;
    values[3] = max_value - 1;
    for (std::size_t row = 10; row < 110; ++row) {
        values[row] = UINT64_C(123456789);
    }
    for (std::size_t row = 110; row < 210; ++row) {
        values[row] = UINT64_C(9876543210);
    }

    BitSlicedIndex index(kLargeRows, Encoding::Unsigned);
    for (std::size_t row = 0; row < kLargeRows; ++row) {
        if (values[row].has_value()) {
            index.setUnsigned(row, *values[row]);
        } else {
            index.setNull(row);
        }
    }
    index.recomputeDepth();
    index.compact();
    std::cout << "  " << index.stats() << '\n';
    BSI_CHECK(index.bitDepth() == 64);
    BSI_CHECK(index.unsignedAt(0).value() == 0);
    BSI_CHECK(index.unsignedAt(1).value() == max_value);

    const Bitmap all_filter(kLargeRows, true);
    const Bitmap parity_filter = [&] {
        Bitmap filter(kLargeRows);
        for (std::size_t row = 0; row < kLargeRows; row += 5) {
            filter.set(row);
        }
        return filter;
    }();

    const std::vector<std::uint64_t> bounds = {
        0,
        1,
        2,
        42,
        UINT64_C(123456789),
        UINT64_C(9876543210),
        UINT64_C(1000000000),
        max_value - 1,
        max_value,
    };
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges = {
        {0, 0},
        {1, 1},
        {UINT64_C(123456789), UINT64_C(123456789)},
        {0, 42},
        {0, max_value},
        {max_value - 1, max_value},
        {1000, 2000000},
        {2000000, 1000},
    };

    checkComparisonSuite(index, values, alive, all_filter, bounds, ranges,
                         "unsigned-100k/full");
    checkNullPredicates(index, values, alive, all_filter, "unsigned-100k/full");
    checkAggregate(index, values, alive, all_filter, "unsigned-100k/full");
    for (std::size_t k : {std::size_t{0}, std::size_t{1}, std::size_t{100},
                          std::size_t{1000}, kLargeRows}) {
        checkTopK(index, values, alive, all_filter, k, true,
                  "unsigned-100k/full");
        checkTopK(index, values, alive, all_filter, k, false,
                  "unsigned-100k/full");
    }

    checkComparisonSuite(index, values, alive, parity_filter, bounds, ranges,
                         "unsigned-100k/parity");
    checkAggregate(index, values, alive, parity_filter, "unsigned-100k/parity");
    for (std::size_t k : {std::size_t{1}, std::size_t{100}, std::size_t{1000}}) {
        checkTopK(index, values, alive, parity_filter, k, true,
                  "unsigned-100k/parity");
        checkTopK(index, values, alive, parity_filter, k, false,
                  "unsigned-100k/parity");
    }
}

void testMutationSuite() {
    std::cout << "Running in-place update/delete suite...\n";
    const std::size_t rows = 24;
    std::vector<std::optional<std::int64_t>> values(rows);
    std::vector<unsigned char> alive(rows, 1);
    for (std::size_t row = 0; row < rows; ++row) {
        values[row] = static_cast<std::int64_t>(row * 7U) -
                      static_cast<std::int64_t>(50);
    }

    BitSlicedIndex index(rows, Encoding::SignedOffset);
    for (std::size_t row = 0; row < rows; ++row) {
        index.setSigned(row, *values[row]);
    }
    index.recomputeDepth();

    index.setSigned(2, std::numeric_limits<std::int64_t>::max());
    values[2] = std::numeric_limits<std::int64_t>::max();

    index.setNull(7);
    values[7] = std::nullopt;

    index.setNull(8);
    values[8] = std::nullopt;
    index.setSigned(8, static_cast<std::int64_t>(-12345));
    values[8] = static_cast<std::int64_t>(-12345);

    index.deleteRow(5);
    alive[5] = 0;
    values[5] = std::nullopt;

    index.setSigned(5, static_cast<std::int64_t>(777));
    alive[5] = 1;
    values[5] = static_cast<std::int64_t>(777);

    index.deleteRow(5);
    alive[5] = 0;

    index.setNull(9);
    values[9] = std::nullopt;
    index.recomputeDepth();
    index.compact();

    const Bitmap filter(rows, true);
    const std::vector<std::int64_t> bounds = {
        std::numeric_limits<std::int64_t>::min(),
        static_cast<std::int64_t>(-100),
        static_cast<std::int64_t>(-50),
        static_cast<std::int64_t>(-49),
        static_cast<std::int64_t>(0),
        static_cast<std::int64_t>(13),
        static_cast<std::int64_t>(777),
        static_cast<std::int64_t>(888),
        static_cast<std::int64_t>(111),
        std::numeric_limits<std::int64_t>::max(),
    };
    const std::vector<std::pair<std::int64_t, std::int64_t>> ranges = {
        {static_cast<std::int64_t>(-100), static_cast<std::int64_t>(1000)},
        {static_cast<std::int64_t>(-12345), static_cast<std::int64_t>(-12345)},
        {static_cast<std::int64_t>(700), static_cast<std::int64_t>(900)},
        {std::numeric_limits<std::int64_t>::min(),
         std::numeric_limits<std::int64_t>::max()},
    };

    checkComparisonSuite(index, values, alive, filter, bounds, ranges,
                         "mutation");
    checkNullPredicates(index, values, alive, filter, "mutation");
    checkAggregate(index, values, alive, filter, "mutation");
    for (std::size_t k : {std::size_t{1}, std::size_t{3}, std::size_t{10}, rows}) {
        checkTopK(index, values, alive, filter, k, true, "mutation");
        checkTopK(index, values, alive, filter, k, false, "mutation");
    }

    const Bitmap null_rows = index.nullRows(filter);
    BSI_CHECK(null_rows.test(7));
    BSI_CHECK(null_rows.test(9));
    BSI_CHECK(!null_rows.test(5));
    BSI_CHECK(index.isNull(7));
    BSI_CHECK(index.isNull(9));
    BSI_CHECK(!index.isNull(5));
    BSI_CHECK(!index.isAlive(5));

    index.setSigned(5, static_cast<std::int64_t>(888));
    BSI_CHECK(index.isAlive(5));
    BSI_CHECK(index.signedAt(5).value() == static_cast<std::int64_t>(888));
    BSI_CHECK(index.compareSigned(filter, static_cast<std::int64_t>(888),
                                   CompareOp::Equal)
                  .test(5));
}

} // namespace

int main() {
    testBitmapKernel();
    testTieCutoff();
    testDynamicDepthAndDeletion();
    testSparseCompression();
    testSigned100k();
    testUnsigned100k();
    testMutationSuite();

    std::cout << "\nTotal checks: " << g_checks
              << ", failures: " << g_failures << '\n';
    if (g_failures == 0) {
        std::cout << "ALL BSI TESTS PASSED\n";
        return 0;
    }
    std::cerr << "BSI TESTS FAILED\n";
    return 1;
}

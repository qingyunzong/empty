#pragma once

// Embedded HdrHistogram core.
//
// Dependency-free C++17 implementation of the HdrHistogram data structure:
// logarithmic value ranges are represented by a linear array of 64-bit
// counters, giving O(1) recording with a bounded value relative error of
// 10^-significant_digits across the whole tracked range.

#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace hdrhist {

using Value = std::uint64_t;
using Count = std::uint64_t;

namespace detail {

// Number of leading zero bits in a 64-bit word. Returns 64 for value == 0.
// Portable constant-time implementation (binary-search bit masks); compilers
// lower it to lzcnt/clz on targets that provide a native instruction.
constexpr inline int clz64(std::uint64_t value) noexcept {
    if (value == 0) {
        return 64;
    }
    int result = 0;
    if ((value & 0xFFFFFFFF00000000ULL) == 0) {
        result += 32;
        value <<= 32;
    }
    if ((value & 0xFFFF000000000000ULL) == 0) {
        result += 16;
        value <<= 16;
    }
    if ((value & 0xFF00000000000000ULL) == 0) {
        result += 8;
        value <<= 8;
    }
    if ((value & 0xF000000000000000ULL) == 0) {
        result += 4;
        value <<= 4;
    }
    if ((value & 0xC000000000000000ULL) == 0) {
        result += 2;
        value <<= 2;
    }
    if ((value & 0x8000000000000000ULL) == 0) {
        result += 1;
    }
    return result;
}

// Smallest power of two that is >= value (value must be <= 2^63).
constexpr inline std::uint64_t next_power_of_two(
    std::uint64_t value) noexcept {
    if (value <= 1) {
        return 1;
    }
    return std::uint64_t{1} << (64 - clz64(value - 1));
}

constexpr inline bool is_power_of_two(std::uint64_t value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
}

// Unsigned LEB128 encode of a 64-bit value.
inline bool encode_leb128(std::vector<std::uint8_t>& out,
                          std::uint64_t value) noexcept {
    for (int byte_index = 0; byte_index < 10; ++byte_index) {
        if ((value & ~std::uint64_t{0x7F}) == 0) {
            out.push_back(static_cast<std::uint8_t>(value));
            return true;
        }
        out.push_back(static_cast<std::uint8_t>((value & 0x7F) | 0x80));
        value >>= 7;
    }
    return false;
}

// ZigZag maps signed integers onto non-negative integers so that small
// magnitudes (including negative values) produce short LEB128 encodings.
constexpr inline std::uint64_t zigzag_encode(
    std::int64_t value) noexcept {
    return (static_cast<std::uint64_t>(value) << 1) ^
           static_cast<std::uint64_t>(value >> 63);
}

constexpr inline std::int64_t zigzag_decode(
    std::uint64_t value) noexcept {
    return static_cast<std::int64_t>(value >> 1) ^
           -static_cast<std::int64_t>(value & 1);
}

// IEEE 802.3 CRC-32, table-driven using only the C++ standard library.
inline std::uint32_t crc32_ieee(const std::uint8_t* data,
                                std::size_t length) noexcept {
    static std::uint32_t table[256];
    static bool initialised = false;
    if (!initialised) {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t crc = i;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1U) ? (0xEDB88320U ^ (crc >> 1))
                                 : (crc >> 1);
            }
            table[i] = crc;
        }
        initialised = true;
    }
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t i = 0; i < length; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFU] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFU;
}

class Leb128Reader {
public:
    Leb128Reader(const std::uint8_t* data, std::size_t length) noexcept
        : data_(data), remaining_(length) {}

    bool read_unsigned(std::uint64_t& value) noexcept {
        std::uint64_t result = 0;
        int shift = 0;
        for (int byte_index = 0; byte_index < 10; ++byte_index) {
            if (remaining_ == 0) {
                failed_ = true;
                return false;
            }
            const std::uint8_t byte = *data_++;
            --remaining_;
            if (byte_index == 9 && (byte & 0xFE) != 0) {
                failed_ = true;  // value overflows 64 bits
                return false;
            }
            result |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
            if ((byte & 0x80) == 0) {
                value = result;
                return true;
            }
            shift += 7;
        }
        failed_ = true;  // unterminated varint
        return false;
    }

    bool read_signed(std::int64_t& value) noexcept {
        std::uint64_t raw;
        if (!read_unsigned(raw)) {
            return false;
        }
        value = zigzag_decode(raw);
        return true;
    }

    bool failed() const noexcept { return failed_; }
    std::size_t remaining() const noexcept { return remaining_; }

private:
    const std::uint8_t* data_;
    std::size_t remaining_;
    bool failed_ = false;
};

}  // namespace detail

struct SnapshotError : std::runtime_error {
    explicit SnapshotError(const std::string& message)
        : std::runtime_error(message) {}
};

class HdrHistogram {
public:
    HdrHistogram() = default;

    // lowest_discernible_value must be a positive power of two.
    // highest_trackable_value must be at least 2 * lowest_discernible_value.
    // significant_digits must be in [1, 5].
    HdrHistogram(Value lowest_discernible_value,
                 Value highest_trackable_value,
                 int significant_digits)
        : lowest_discernible_value_(lowest_discernible_value),
          highest_trackable_value_(highest_trackable_value),
          significant_digits_(significant_digits) {
        if (significant_digits < 1 || significant_digits > 5) {
            throw std::invalid_argument(
                "significant_digits must be between 1 and 5");
        }
        if (lowest_discernible_value == 0 ||
            !detail::is_power_of_two(lowest_discernible_value)) {
            throw std::invalid_argument(
                "lowest_discernible_value must be a positive power of two");
        }
        if (highest_trackable_value < lowest_discernible_value ||
            highest_trackable_value - lowest_discernible_value <
                lowest_discernible_value) {
            throw std::invalid_argument(
                "highest_trackable_value must be at least twice "
                "lowest_discernible_value");
        }

        // Smallest power of two >= 2 * 10^d. The factor two keeps bucket 0
        // fine enough that the 10^-d relative error guarantee holds across
        // the entire range, including the smallest representable values.
        std::uint64_t precision_bound = 2;
        for (int i = 0; i < significant_digits; ++i) {
            precision_bound *= 10;
        }
        sub_bucket_count_ = detail::next_power_of_two(precision_bound);
        sub_bucket_half_count_ = sub_bucket_count_ / 2;
        sub_bucket_half_count_mask_ = sub_bucket_half_count_ - 1;
        sub_bucket_mask_ = sub_bucket_count_ - 1;

        unit_magnitude_ =
            63 - detail::clz64(lowest_discernible_value_);  // log2(ldv)
        leading_zero_count_base_ =
            64 - detail::clz64(sub_bucket_count_ - 1);  // log2(S)

        // Bucket index of the highest trackable value, derived from clz.
        const Value scaled =
            highest_trackable_value_ / lowest_discernible_value_;
        const int bucket_of_max =
            (scaled < sub_bucket_count_)
                ? 0
                : 64 - detail::clz64(scaled) - leading_zero_count_base_;
        max_bucket_index_ = bucket_of_max;

        // One full sub-bucket stride per bucket index: the last bucket
        // still needs entries for its lower-half sub indices.
        const std::size_t per_bucket =
            static_cast<std::size_t>(sub_bucket_count_);
        const std::size_t needed =
            static_cast<std::size_t>(max_bucket_index_ + 1) * per_bucket;
        if (needed / per_bucket !=
            static_cast<std::size_t>(max_bucket_index_ + 1)) {
            throw std::invalid_argument(
                "requested range requires an impossibly large counter array");
        }
        counts_.assign(needed, 0);
    }

    Value lowest_discernible_value() const noexcept {
        return lowest_discernible_value_;
    }
    Value highest_trackable_value() const noexcept {
        return highest_trackable_value_;
    }
    int significant_digits() const noexcept {
        return significant_digits_;
    }
    std::size_t counts_length() const noexcept { return counts_.size(); }
    std::size_t sub_bucket_count() const noexcept {
        return static_cast<std::size_t>(sub_bucket_count_);
    }
    std::size_t sub_bucket_half_count() const noexcept {
        return static_cast<std::size_t>(sub_bucket_half_count_);
    }
    Value sub_bucket_half_count_mask() const noexcept {
        return sub_bucket_half_count_mask_;
    }
    int unit_magnitude() const noexcept { return unit_magnitude_; }
    int max_bucket_index() const noexcept { return max_bucket_index_; }
    Count total_count() const noexcept { return total_count_; }
    Count dropped_count() const noexcept { return dropped_count_; }
    bool has_overflown() const noexcept { return overflown_; }

    // Constant-time mapping of a sample value onto a linear counter index.
    // Returns -1 when value exceeds the highest trackable value.
    int counts_index_for_value(Value value) const noexcept {
        if (value > highest_trackable_value_) {
            return -1;
        }
        const Value scaled = value >> unit_magnitude_;
        int bucket_index;
        if (scaled < sub_bucket_count_) {
            bucket_index = 0;
        } else {
            bucket_index =
                64 - detail::clz64(scaled) - leading_zero_count_base_;
        }
        const Value sub_bucket_index =
            (scaled >> (bucket_index == 0 ? 0 : bucket_index)) &
            sub_bucket_mask_;
        return bucket_index * static_cast<int>(sub_bucket_count_) +
               static_cast<int>(sub_bucket_index);
    }

    // Smallest value that maps to the given index.
    Value value_at_index(int index) const noexcept {
        const int stride = static_cast<int>(sub_bucket_count_);
        const int bucket_index = index / stride;
        const int sub_bucket_index = index % stride;
        return (static_cast<Value>(sub_bucket_index) << unit_magnitude_)
               << bucket_index;
    }

    // Largest value that maps to the same index as value_at_index(index).
    Value highest_equivalent_value_at_index(int index) const noexcept {
        const int stride = static_cast<int>(sub_bucket_count_);
        const int bucket_index = index / stride;
        const int sub_bucket_index = index % stride;
        const Value scale =
            (Value{1} << unit_magnitude_) << bucket_index;
        const Value base = static_cast<Value>(sub_bucket_index) * scale;
        return base + scale - 1;
    }

    Value lowest_equivalent_value(Value value) const noexcept {
        const int index = counts_index_for_value(value);
        if (index < 0) {
            return 0;
        }
        return value_at_index(index);
    }

    Value highest_equivalent_value(Value value) const noexcept {
        const int index = counts_index_for_value(value);
        if (index < 0) {
            return 0;
        }
        return highest_equivalent_value_at_index(index);
    }

    // Record one sample. Values above the range are counted as dropped.
    bool record_value(Value value, Count count = 1) noexcept {
        const int index = counts_index_for_value(value);
        if (index < 0) {
            dropped_count_ = saturating_add(dropped_count_, count);
            return false;
        }
        add_to_count(index, count);
        update_min_max(value);
        return true;
    }

    // Coordinated-omission corrected recording. When an observed latency is
    // longer than the expected request interval, the requests that would have
    // completed during the stall are back-filled with decreasing values so
    // tail percentiles reflect queueing time instead of hiding it.
    Count record_corrected_value(Value value,
                                 Value expected_interval) noexcept {
        if (expected_interval == 0) {
            record_value(value);
            return 1;
        }
        Count recorded = 0;
        Value missing = value;
        while (missing >= expected_interval) {
            record_value(missing);
            ++recorded;
            missing -= expected_interval;
        }
        if (missing > 0) {
            record_value(missing);
            ++recorded;
        }
        return recorded;
    }

    bool same_geometry(const HdrHistogram& other) const noexcept {
        return lowest_discernible_value_ ==
                   other.lowest_discernible_value_ &&
               highest_trackable_value_ ==
                   other.highest_trackable_value_ &&
               sub_bucket_count_ == other.sub_bucket_count_ &&
               counts_.size() == other.counts_.size();
    }

    // Lossless merge when geometries match (index-for-index addition).
    // For mismatched geometry every source counter is added at the highest
    // value representable by its source bucket, yielding a lossless
    // upper-bound histogram whose quantiles are never below the source's.
    // Returns the number of samples that exceeded this histogram's range.
    Count merge_from(const HdrHistogram& source) noexcept {
        if (same_geometry(source)) {
            for (std::size_t i = 0; i < counts_.size(); ++i) {
                if (source.counts_[i] != 0) {
                    add_to_count(static_cast<int>(i), source.counts_[i]);
                }
            }
            dropped_count_ =
                saturating_add(dropped_count_, source.dropped_count_);
            recompute_min_max();
            return 0;
        }

        Count out_of_range = 0;
        for (std::size_t i = 0; i < source.counts_.size(); ++i) {
            const Count count = source.counts_[i];
            if (count == 0) {
                continue;
            }
            const Value upper =
                source.highest_equivalent_value_at_index(
                    static_cast<int>(i));
            if (!record_value(upper, count)) {
                out_of_range += count;
            }
        }
        dropped_count_ =
            saturating_add(dropped_count_, source.dropped_count_);
        return out_of_range;
    }

    // Difference of two histograms. Same geometry subtracts counters
    // directly (clamped at zero with an underflow tally); mismatched
    // geometry subtracts against the source bucket upper bound.
    Count subtract(const HdrHistogram& other) noexcept {
        if (same_geometry(other)) {
            Count underflow = 0;
            for (std::size_t i = 0; i < counts_.size(); ++i) {
                if (counts_[i] >= other.counts_[i]) {
                    counts_[i] -= other.counts_[i];
                } else {
                    underflow += other.counts_[i] - counts_[i];
                    counts_[i] = 0;
                }
            }
            total_count_ = (total_count_ >= other.total_count_)
                               ? total_count_ - other.total_count_
                               : 0;
            recompute_min_max();
            return underflow;
        }

        Count underflow = 0;
        for (std::size_t i = 0; i < other.counts_.size(); ++i) {
            const Count count = other.counts_[i];
            if (count == 0) {
                continue;
            }
            const Value upper =
                other.highest_equivalent_value_at_index(
                    static_cast<int>(i));
            const int index = counts_index_for_value(upper);
            if (index < 0) {
                continue;
            }
            const std::size_t slot = static_cast<std::size_t>(index);
            if (counts_[slot] >= count) {
                counts_[slot] -= count;
            } else {
                underflow += count - counts_[slot];
                counts_[slot] = 0;
            }
        }
        total_count_ = (total_count_ >= other.total_count_)
                           ? total_count_ - other.total_count_
                           : 0;
        recompute_min_max();
        return underflow;
    }

    Count count_at_index(int index) const noexcept {
        if (index < 0 ||
            static_cast<std::size_t>(index) >= counts_.size()) {
            return 0;
        }
        return counts_[static_cast<std::size_t>(index)];
    }

    // Test/helper hook: place a counter directly without touching min/max.
    void set_count_at_index(int index, Count count) noexcept {
        if (index < 0 ||
            static_cast<std::size_t>(index) >= counts_.size()) {
            return;
        }
        counts_[static_cast<std::size_t>(index)] = count;
        recompute_min_max();
        Count observed = 0;
        for (Count entry : counts_) {
            observed = saturating_add(observed, entry);
        }
        total_count_ = observed;
    }

    // Quantile query: percentile is in [0, 100]. Returns the lowest value
    // whose cumulative count reaches the requested rank.
    Value value_at_percentile(double percentile) const noexcept {
        if (total_count_ == 0) {
            return 0;
        }
        if (percentile <= 0.0) {
            return min_value_;
        }
        if (percentile >= 100.0) {
            return max_value_;
        }
        const Count requested_count = static_cast<Count>(
            percentile * static_cast<double>(total_count_) / 100.0 + 0.5);
        Count target = (requested_count == 0) ? 1 : requested_count;
        Count accumulated = 0;
        for (std::size_t i = 0; i < counts_.size(); ++i) {
            accumulated += counts_[i];
            if (accumulated >= target) {
                return value_at_index(static_cast<int>(i));
            }
        }
        return max_value_;
    }

    Value p50() const noexcept { return value_at_percentile(50.0); }
    Value p90() const noexcept { return value_at_percentile(90.0); }
    Value p99() const noexcept { return value_at_percentile(99.0); }
    Value p999() const noexcept { return value_at_percentile(99.9); }
    Value p9999() const noexcept { return value_at_percentile(99.99); }

    Value min_value() const noexcept {
        return total_count_ == 0 ? 0 : min_value_;
    }
    Value max_value() const noexcept {
        return total_count_ == 0 ? 0 : max_value_;
    }

    double mean() const noexcept {
        if (total_count_ == 0) {
            return 0.0;
        }
        long double weighted_sum = 0.0L;
        for (std::size_t i = 0; i < counts_.size(); ++i) {
            if (counts_[i] != 0) {
                const Value low =
                    value_at_index(static_cast<int>(i));
                if (low > highest_trackable_value_) {
                    break;
                }
                weighted_sum += static_cast<long double>(counts_[i]) *
                                static_cast<long double>(low);
            }
        }
        return static_cast<double>(weighted_sum /
                                   static_cast<long double>(total_count_));
    }

    // Population standard deviation over bucket low values.
    double stddev() const noexcept {
        if (total_count_ == 0) {
            return 0.0;
        }
        const long double mean_value = static_cast<long double>(mean());
        long double geometric_deviation = 0.0L;
        for (std::size_t i = 0; i < counts_.size(); ++i) {
            if (counts_[i] == 0) {
                continue;
            }
            const Value low =
                value_at_index(static_cast<int>(i));
            if (low > highest_trackable_value_) {
                break;
            }
            const long double diff =
                static_cast<long double>(
                    low) -
                mean_value;
            geometric_deviation +=
                static_cast<long double>(counts_[i]) * diff * diff;
        }
        geometric_deviation /= static_cast<long double>(total_count_);
        return static_cast<double>(std::sqrt(geometric_deviation));
    }

    void reset() noexcept {
        std::fill(counts_.begin(), counts_.end(), Count{0});
        total_count_ = 0;
        dropped_count_ = 0;
        overflown_ = false;
        min_value_ = std::numeric_limits<Value>::max();
        max_value_ = 0;
    }

    void set_bookkeeping(Count dropped, bool overflown) noexcept {
        dropped_count_ = dropped;
        overflown_ = overflown;
    }

private:
    static Count saturating_add(Count left, Count right) noexcept {
        const Count sum = left + right;
        if (sum < left) {
            return std::numeric_limits<Count>::max();
        }
        return sum;
    }

    void add_to_count(int index, Count count) noexcept {
        Count& counter = counts_[static_cast<std::size_t>(index)];
        const Count before = counter;
        counter = saturating_add(counter, count);
        if (counter == std::numeric_limits<Count>::max() &&
            before != std::numeric_limits<Count>::max()) {
            overflown_ = true;
        }
        total_count_ = saturating_add(total_count_, count);
    }

    void update_min_max(Value value) noexcept {
        if (value < min_value_) {
            min_value_ = value;
        }
        if (value > max_value_) {
            max_value_ = value;
        }
    }

    void recompute_min_max() noexcept {
        min_value_ = 0;
        max_value_ = 0;
        Count observed = 0;
        for (std::size_t i = 0; i < counts_.size(); ++i) {
            if (counts_[i] == 0) {
                continue;
            }
            const Value low = value_at_index(static_cast<int>(i));
            if (low > highest_trackable_value_) {
                break;
            }
            const Value high =
                highest_equivalent_value_at_index(static_cast<int>(i));
            if (observed == 0) {
                min_value_ = low;
            }
            max_value_ = high;
            ++observed;
        }
    }

    Value lowest_discernible_value_ = 1;
    Value highest_trackable_value_ = 2;
    int significant_digits_ = 1;

    Value sub_bucket_count_ = 0;
    Value sub_bucket_half_count_ = 0;
    Value sub_bucket_half_count_mask_ = 0;
    Value sub_bucket_mask_ = 0;
    int unit_magnitude_ = 0;
    int leading_zero_count_base_ = 0;
    int max_bucket_index_ = 0;

    std::vector<Count> counts_;
    Count total_count_ = 0;
    Count dropped_count_ = 0;
    bool overflown_ = false;
    Value min_value_ = std::numeric_limits<Value>::max();
    Value max_value_ = 0;
};

// ---------------------------------------------------------------------------
// Snapshot encoding
//
// Wire layout (all multi-byte integers are unsigned LEB128; the ZigZag
// helpers are provided for signed extensions). Zero counter runs are
// compressed with explicit run-length tokens:
//
//   [u32 LE crc32][u32 LE payload_length][payload]
//   payload:
//     "HDS1" magic, u8 version
//     uleb ldv, uleb htv, uleb significant_digits
//     uleb total_count, uleb dropped_count, byte overflown
//     body tokens, terminated by the end marker below
//   body token:
//     uleb 0                 -> next uleb is a non-zero counter
//     uleb n (n >= 2)        -> zero run of length (n - 1)
//     uleb 1                 -> end of body
// ---------------------------------------------------------------------------

inline constexpr std::uint8_t kSnapshotMagic[4] = {'H', 'D', 'S', '1'};
inline constexpr std::uint8_t kSnapshotVersion = 1;
inline constexpr std::size_t kSnapshotHeaderSize = 8;

inline std::vector<std::uint8_t> encode_snapshot(
    const HdrHistogram& histogram) {
    std::vector<std::uint8_t> payload;
    payload.insert(payload.end(), kSnapshotMagic,
                   kSnapshotMagic + sizeof(kSnapshotMagic));
    payload.push_back(kSnapshotVersion);

    if (!detail::encode_leb128(
            payload, histogram.lowest_discernible_value()) ||
        !detail::encode_leb128(
            payload, histogram.highest_trackable_value()) ||
        !detail::encode_leb128(
            payload,
            static_cast<std::uint64_t>(
                histogram.significant_digits())) ||
        !detail::encode_leb128(payload, histogram.total_count()) ||
        !detail::encode_leb128(payload, histogram.dropped_count())) {
        throw SnapshotError("snapshot field exceeds 64-bit range");
    }
    payload.push_back(histogram.has_overflown() ? 1 : 0);

    std::size_t pending_zeros = 0;
    const std::size_t length = histogram.counts_length();
    for (std::size_t i = 0; i < length; ++i) {
        const Count count = histogram.count_at_index(static_cast<int>(i));
        if (count == 0) {
            ++pending_zeros;
            continue;
        }
        if (pending_zeros > 0) {
            detail::encode_leb128(payload, pending_zeros + 1);
            pending_zeros = 0;
        }
        payload.push_back(0);  // non-zero counter follows
        if (!detail::encode_leb128(payload, count)) {
            throw SnapshotError("counter exceeds 64-bit range");
        }
    }
    if (pending_zeros > 0) {
        detail::encode_leb128(payload, pending_zeros + 1);
    }
    detail::encode_leb128(payload, 1);  // end marker

    const std::uint32_t crc =
        detail::crc32_ieee(payload.data(), payload.size());

    std::vector<std::uint8_t> wire;
    wire.reserve(kSnapshotHeaderSize + payload.size());
    for (int shift = 0; shift < 32; shift += 8) {
        wire.push_back(static_cast<std::uint8_t>((crc >> shift) & 0xFF));
    }
    const auto payload_length =
        static_cast<std::uint32_t>(payload.size());
    for (int shift = 0; shift < 32; shift += 8) {
        wire.push_back(
            static_cast<std::uint8_t>((payload_length >> shift) & 0xFF));
    }
    wire.insert(wire.end(), payload.begin(), payload.end());
    return wire;
}

inline HdrHistogram decode_snapshot(const std::uint8_t* data,
                                    std::size_t length) {
    if (length < kSnapshotHeaderSize) {
        throw SnapshotError("snapshot truncated in header");
    }
    std::uint32_t stored_crc = 0;
    std::uint32_t payload_length = 0;
    for (int i = 0; i < 4; ++i) {
        stored_crc |= static_cast<std::uint32_t>(data[i]) << (8 * i);
        payload_length |=
            static_cast<std::uint32_t>(data[4 + i]) << (8 * i);
    }
    if (payload_length != length - kSnapshotHeaderSize) {
        throw SnapshotError("snapshot length field does not match buffer");
    }

    const std::uint8_t* payload = data + kSnapshotHeaderSize;
    if (detail::crc32_ieee(payload, payload_length) != stored_crc) {
        throw SnapshotError("snapshot CRC mismatch");
    }

    if (payload_length < sizeof(kSnapshotMagic) + 1) {
        throw SnapshotError("snapshot truncated in magic header");
    }
    for (std::size_t i = 0; i < sizeof(kSnapshotMagic); ++i) {
        if (payload[i] != kSnapshotMagic[i]) {
            throw SnapshotError("snapshot magic mismatch");
        }
    }
    if (payload[4] != kSnapshotVersion) {
        throw SnapshotError("unsupported snapshot version");
    }

    detail::Leb128Reader reader(payload + 5,
                                payload_length - 5);
    std::uint64_t ldv;
    std::uint64_t htv;
    std::uint64_t digits;
    std::uint64_t total_count;
    std::uint64_t dropped_count;
    if (!reader.read_unsigned(ldv) || !reader.read_unsigned(htv) ||
        !reader.read_unsigned(digits) ||
        !reader.read_unsigned(total_count) ||
        !reader.read_unsigned(dropped_count)) {
        throw SnapshotError("snapshot truncated in fixed fields");
    }
    if (digits < 1 || digits > 5) {
        throw SnapshotError("snapshot carries invalid significant digits");
    }

    HdrHistogram histogram;
    try {
        histogram = HdrHistogram(
            static_cast<Value>(ldv), static_cast<Value>(htv),
            static_cast<int>(digits));
    } catch (const std::invalid_argument& error) {
        throw SnapshotError(std::string("snapshot parameters invalid: ") +
                            error.what());
    }

    if (reader.remaining() < 1) {
        throw SnapshotError("snapshot truncated before body");
    }

    // After the fixed fields the reader points at the single flag byte.
    const std::size_t flag_offset =
        payload_length - reader.remaining();
    const std::uint8_t flag = payload[flag_offset];
    if (flag != 0 && flag != 1) {
        throw SnapshotError("snapshot carries invalid overflow flag");
    }
    const bool overflown = flag != 0;

    detail::Leb128Reader body_reader(payload + flag_offset + 1,
                                     payload_length - flag_offset - 1);

    std::size_t index = 0;
    Count body_count = 0;
    bool saw_end = false;
    while (body_reader.remaining() > 0) {
        std::uint64_t tag;
        if (!body_reader.read_unsigned(tag)) {
            throw SnapshotError("snapshot truncated in body token");
        }
        if (tag == 1) {
            saw_end = true;
            break;
        }
        if (tag >= 2) {
            const std::uint64_t run = tag - 1;
            if (run > histogram.counts_length() ||
                index + run > histogram.counts_length()) {
                throw SnapshotError("snapshot zero run out of bounds");
            }
            index += static_cast<std::size_t>(run);
            continue;
        }
        std::uint64_t count;
        if (!body_reader.read_unsigned(count) || count == 0) {
            throw SnapshotError("snapshot contains invalid counter token");
        }
        if (index >= histogram.counts_length()) {
            throw SnapshotError("snapshot counter index out of bounds");
        }
        histogram.set_count_at_index(static_cast<int>(index),
                                     static_cast<Count>(count));
        body_count = static_cast<Count>(
            static_cast<__uint128_t>(body_count) + count);
        ++index;
    }

    if (!saw_end || body_reader.remaining() != 0) {
        throw SnapshotError("snapshot body terminator missing or trailing "
                            "garbage");
    }
    if (index != histogram.counts_length()) {
        throw SnapshotError("snapshot body does not cover every counter");
    }
    if (body_count != total_count) {
        throw SnapshotError("snapshot total count is inconsistent");
    }

    histogram.set_bookkeeping(static_cast<Count>(dropped_count), overflown);
    return histogram;
}

}  // namespace hdrhist

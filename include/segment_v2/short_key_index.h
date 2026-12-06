// Segment V2 embedded indexing library — sparse truncated-prefix short key index.
//
// Every block of `block_rows` rows contributes one short key sampled from the
// first row of the block. The composite key is order-preservingly encoded into
// raw bytes and truncated to a fixed byte budget: each VARCHAR field is capped
// at `varchar_field_bytes` and the whole encoded key is capped at
// `max_key_bytes` (Doris uses 36 bytes by default for both).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "segment_v2/predicate.h"
#include "segment_v2/row_ranges.h"
#include "segment_v2/value.h"

namespace segment_v2 {

struct ShortKeyOptions {
    // Sample one short key every block_rows rows.
    uint32_t block_rows = 1024;
    // Total byte budget of an encoded short key.
    uint32_t max_key_bytes = 36;
    // Per-VARCHAR-field truncation budget.
    uint32_t varchar_field_bytes = 36;
};

class ShortKeyIndex {
public:
    // Key columns are ordered by sort precedence. INT64/DOUBLE columns may be
    // followed by at most one trailing STRING column (variable-length fields
    // cannot be unambiguously concatenated without a terminator, mirroring the
    // Doris/StarRocks restriction).
    ShortKeyIndex(std::vector<DataType> key_column_types, ShortKeyOptions options);

    // Build-time API: append the encoded key of the first row of each new block.
    // Key columns must be non-NULL and rows must arrive in ascending key order.
    void append_block_key(const std::vector<Value>& row);

    // Seal the index once all blocks have been appended.
    void finish(uint32_t total_rows);

    uint32_t num_blocks() const noexcept {
        return static_cast<uint32_t>(block_keys_.size());
    }

    uint32_t total_rows() const noexcept { return total_rows_; }

    const ShortKeyOptions& options() const noexcept { return options_; }

    const std::vector<DataType>& key_types() const noexcept {
        return key_column_types_;
    }

    // Locate the over-approximated, never-false-negative closed span of rows
    // that may satisfy the key-column prefix of the given DNF. Non-key
    // predicates are ignored here; NE predicates cannot bound a sorted range.
    RowRanges locate(const DNF& dnf) const;

    // Locate rows whose encoded key may fall in [lower, upper]. Either bound
    // may be empty to denote an unbounded side.
    RowRanges locate_encoded(const std::string& lower,
                             const std::string& upper) const;

    // Encode a full tuple with the same truncation rules used at build time.
    std::string encode_tuple(const std::vector<Value>& key_values) const;

    // Encode a search lower/upper bound. Missing suffix columns are filled
    // with the minimum (0x00) / maximum (0xFF) filler so no real key is
    // excluded; a missing (or unencodable within budget) trailing string ends
    // the bound and relies on prefix-tie comparison.
    std::string encode_lower_bound(
        const std::vector<const Value*>& bound_values) const;
    std::string encode_upper_bound(
        const std::vector<const Value*>& bound_values) const;

    // Order-preserving encoders (big-endian, sign/bias corrected).
    static std::string encode_int64(int64_t v);
    static std::string encode_double(double v);

    // Truncation-aware three-way compare between a stored (possibly truncated)
    // short key and a full search bound. When one side is a strict byte prefix
    // of the other, the truncated side is treated as equal (prefix tie),
    // which is exactly what makes truncated keys unable to cause false
    // negatives on either search side.
    static int truncated_compare(const std::string& stored_key,
                                 const std::string& bound);

private:
    RowRanges locate_conjunction(const Conjunction& conj) const;

    std::vector<DataType> key_column_types_;
    ShortKeyOptions options_;
    std::vector<std::string> block_keys_;
    uint32_t total_rows_ = 0;
    bool finished_ = false;
};

}  // namespace segment_v2

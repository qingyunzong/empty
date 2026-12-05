#include "bsi/bit_sliced_index.hpp"

#include <algorithm>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace bsi {

BitSlicedIndex::BitSlicedIndex(Encoding encoding) noexcept : encoding_(encoding) {}

BitSlicedIndex::BitSlicedIndex(std::size_t row_count, Encoding encoding)
    : encoding_(encoding),
      rows_(row_count),
      ebm_(row_count),
      alive_(row_count, true),
      codes_(row_count, 0),
      non_null_(row_count, 0) {}

const Bitmap& BitSlicedIndex::slice(std::size_t bit) const {
    if (bit >= slices_.size()) {
        throw std::out_of_range("BitSlicedIndex::slice: bit plane does not exist");
    }
    return slices_[bit];
}

void BitSlicedIndex::resizeRows(std::size_t row_count) {
    if (row_count == rows_) {
        return;
    }
    alive_.resize(row_count);
    ebm_.resize(row_count);
    for (Bitmap& plane : slices_) {
        plane.resize(row_count);
    }
    codes_.resize(row_count, 0);
    non_null_.resize(row_count, 0);
    rows_ = row_count;
}

std::size_t BitSlicedIndex::appendRow() {
    const std::size_t row = rows_;
    resizeRows(row + 1);
    alive_.set(row);
    return row;
}

void BitSlicedIndex::ensureCapacity(std::size_t row) {
    if (row >= rows_) {
        resizeRows(row + 1);
    }
}

void BitSlicedIndex::ensureDepth(std::size_t depth) {
    while (slices_.size() < depth) {
        slices_.emplace_back(rows_);
    }
}

void BitSlicedIndex::clearRowBits(std::size_t row) {
    for (Bitmap& plane : slices_) {
        plane.clear(row);
    }
    ebm_.clear(row);
}

void BitSlicedIndex::writeCode(std::size_t row, std::uint64_t code) {
    codes_[row] = code;
    non_null_[row] = 1;

    const std::size_t depth = bitWidth(code);
    ensureDepth(depth);
    for (std::size_t bit = 0; bit < depth; ++bit) {
        if (((code >> bit) & std::uint64_t(1)) != 0) {
            slices_[bit].set(row);
        }
    }
    ebm_.set(row);
    alive_.set(row);
    ++width_counts_[depth];
    syncDepthFromWidthCounts();
}

void BitSlicedIndex::retireExistingCode(std::size_t row) {
    if (row < rows_ && non_null_[row] != 0) {
        const std::size_t width = bitWidth(codes_[row]);
        if (width <= 64U && width_counts_[width] != 0) {
            --width_counts_[width];
        }
    }
}

void BitSlicedIndex::syncDepthFromWidthCounts() {
    std::size_t required_depth = 0;
    for (std::size_t width = 1; width <= 64U; ++width) {
        if (width_counts_[width] != 0) {
            required_depth = width;
        }
    }
    if (slices_.size() > required_depth) {
        slices_.resize(required_depth);
    }
    while (slices_.size() < required_depth) {
        slices_.emplace_back(rows_);
    }
}

void BitSlicedIndex::setUnsigned(std::size_t row, std::uint64_t value) {
    ensureCapacity(row);
    retireExistingCode(row);
    clearRowBits(row);
    writeCode(row, value);
}

void BitSlicedIndex::setSigned(std::size_t row, std::int64_t value) {
    ensureCapacity(row);
    retireExistingCode(row);
    clearRowBits(row);
    writeCode(row, encodeSigned(value));
}

void BitSlicedIndex::setNull(std::size_t row) {
    ensureCapacity(row);
    retireExistingCode(row);
    clearRowBits(row);
    codes_[row] = 0;
    non_null_[row] = 0;
    alive_.set(row);
    syncDepthFromWidthCounts();
}

void BitSlicedIndex::deleteRow(std::size_t row) {
    if (row >= rows_) {
        throw std::out_of_range("BitSlicedIndex::deleteRow: row is outside the index");
    }
    retireExistingCode(row);
    clearRowBits(row);
    alive_.clear(row);
    codes_[row] = 0;
    non_null_[row] = 0;
    syncDepthFromWidthCounts();
}

bool BitSlicedIndex::isAlive(std::size_t row) const {
    return row < rows_ && alive_.test(row);
}

bool BitSlicedIndex::isNull(std::size_t row) const {
    return row < rows_ && alive_.test(row) && !ebm_.test(row);
}

std::optional<std::uint64_t> BitSlicedIndex::codeAt(std::size_t row) const {
    if (row >= rows_ || non_null_[row] == 0) {
        return std::nullopt;
    }
    return codes_[row];
}

std::optional<std::uint64_t> BitSlicedIndex::unsignedAt(std::size_t row) const {
    if (encoding_ != Encoding::Unsigned) {
        return std::nullopt;
    }
    return codeAt(row);
}

std::optional<std::int64_t> BitSlicedIndex::signedAt(std::size_t row) const {
    if (encoding_ != Encoding::SignedOffset) {
        return std::nullopt;
    }
    const std::optional<std::uint64_t> code = codeAt(row);
    if (!code.has_value()) {
        return std::nullopt;
    }
    return decodeSigned(*code);
}

void BitSlicedIndex::compact() {
    for (Bitmap& plane : slices_) {
        plane.compact();
    }
    ebm_.compact();
    alive_.compact();
}

void BitSlicedIndex::recomputeDepth() {
    width_counts_.fill(0);
    for (std::size_t row = 0; row < rows_; ++row) {
        if (alive_.test(row) && non_null_[row] != 0) {
            const std::size_t width = bitWidth(codes_[row]);
            ++width_counts_[width];
        }
    }
    syncDepthFromWidthCounts();
}

std::string BitSlicedIndex::stats() const {
    std::size_t plane_bytes = 0;
    for (const Bitmap& plane : slices_) {
        plane_bytes += plane.storedPayloadBytes();
    }
    std::ostringstream stream;
    stream << "BSI(encoding="
           << (encoding_ == Encoding::Unsigned ? "unsigned" : "signed-offset")
           << ", rows=" << rows_ << ", depth=" << slices_.size()
           << ", alive=" << alive_.cardinality()
           << ", ebm=" << ebm_.cardinality()
           << ", plane_payload_bytes=" << plane_bytes << ')';
    return stream.str();
}

Bitmap BitSlicedIndex::candidateBitmap(const Bitmap& filter) const {
    Bitmap active(rows_);
    active |= filter;
    active &= alive_;
    active &= ebm_;
    return active;
}

BitSlicedIndex::Relation BitSlicedIndex::compareRelation(
    const Bitmap& filter, std::uint64_t bound) const {
    Relation relation;
    relation.greater = Bitmap(rows_);
    relation.less = Bitmap(rows_);
    relation.equal = candidateBitmap(filter);

    // Query bits above the allocated depth are implicit zero planes.  This
    // lets a small dynamically grown index answer wider constants correctly.
    const std::size_t depth = std::max(slices_.size(), bitWidth(bound));

    for (std::size_t step = 0; step < depth; ++step) {
        const std::size_t bit = depth - 1 - step;
        const bool query_one = ((bound >> bit) & std::uint64_t(1)) != 0;

        Bitmap equal_one(rows_);
        Bitmap equal_zero = relation.equal;
        if (bit < slices_.size()) {
            const Bitmap& plane = slices_[bit];
            equal_one = relation.equal & plane;
            equal_zero.andNotAssign(plane);
        }

        if (query_one) {
            relation.less |= equal_zero;
            relation.equal = std::move(equal_one);
        } else {
            relation.greater |= equal_one;
            relation.equal = std::move(equal_zero);
        }
    }

    return relation;
}

Bitmap BitSlicedIndex::compare(const Bitmap& filter,
                              std::uint64_t encoded_bound,
                              CompareOp op) const {
    const Relation relation = compareRelation(filter, encoded_bound);
    switch (op) {
        case CompareOp::Equal:
            return relation.equal;
        case CompareOp::NotEqual:
            return relation.greater | relation.less;
        case CompareOp::Less:
            return relation.less;
        case CompareOp::LessEqual:
            return relation.less | relation.equal;
        case CompareOp::Greater:
            return relation.greater;
        case CompareOp::GreaterEqual:
            return relation.greater | relation.equal;
        default:
            throw std::invalid_argument("BitSlicedIndex::compare: unknown operator");
    }
}

Bitmap BitSlicedIndex::compareUnsigned(const Bitmap& filter,
                                      std::uint64_t bound,
                                      CompareOp op) const {
    if (encoding_ != Encoding::Unsigned) {
        throw std::invalid_argument("compareUnsigned requires Encoding::Unsigned");
    }
    return compare(filter, bound, op);
}

Bitmap BitSlicedIndex::compareSigned(const Bitmap& filter,
                                     std::int64_t bound,
                                     CompareOp op) const {
    if (encoding_ != Encoding::SignedOffset) {
        throw std::invalid_argument("compareSigned requires Encoding::SignedOffset");
    }
    return compare(filter, encodeSigned(bound), op);
}

Bitmap BitSlicedIndex::betweenUnsigned(const Bitmap& filter,
                                       std::uint64_t low,
                                       std::uint64_t high) const {
    if (encoding_ != Encoding::Unsigned) {
        throw std::invalid_argument("betweenUnsigned requires Encoding::Unsigned");
    }
    if (low > high) {
        return Bitmap(rows_);
    }
    const Bitmap at_least_low = compare(filter, low, CompareOp::GreaterEqual);
    const Bitmap at_most_high = compare(filter, high, CompareOp::LessEqual);
    return at_least_low & at_most_high;
}

Bitmap BitSlicedIndex::betweenSigned(const Bitmap& filter,
                                     std::int64_t low,
                                     std::int64_t high) const {
    if (encoding_ != Encoding::SignedOffset) {
        throw std::invalid_argument("betweenSigned requires Encoding::SignedOffset");
    }
    if (low > high) {
        return Bitmap(rows_);
    }
    return compare(filter, encodeSigned(low), CompareOp::GreaterEqual) &
           compare(filter, encodeSigned(high), CompareOp::LessEqual);
}

Bitmap BitSlicedIndex::nullRows(const Bitmap& filter) const {
    const Bitmap null_set = alive_.andNot(ebm_);
    Bitmap result(rows_);
    result |= filter;
    result &= null_set;
    return result;
}

Bitmap BitSlicedIndex::nonNullRows(const Bitmap& filter) const {
    return candidateBitmap(filter);
}

AggregateResult BitSlicedIndex::aggregate(const Bitmap& filter) const {
    const Bitmap active = candidateBitmap(filter);
    AggregateResult result;
    result.count = active.cardinality();

    UInt128 encoded_sum = 0;
    for (std::size_t bit = 0; bit < slices_.size(); ++bit) {
        const std::size_t hits = slices_[bit].intersectionCount(active);
        encoded_sum += (UInt128(1) << bit) * static_cast<UInt128>(hits);
    }
    result.encoded_sum = encoded_sum;

    if (encoding_ == Encoding::SignedOffset) {
        const Int128 bias_total =
            static_cast<Int128>(result.count) * static_cast<Int128>(kSignedBias);
        result.value_sum = static_cast<Int128>(encoded_sum) - bias_total;
    } else {
        result.value_sum = static_cast<Int128>(encoded_sum);
    }

    if (result.count != 0) {
        result.average =
            static_cast<long double>(result.value_sum) /
            static_cast<long double>(static_cast<Int128>(result.count));
    }
    return result;
}

Bitmap BitSlicedIndex::selectExtremeK(const Bitmap& filter,
                                      std::size_t k,
                                      bool descending) const {
    Bitmap selected(rows_);
    if (k == 0 || rows_ == 0) {
        return selected;
    }

    Bitmap candidates = candidateBitmap(filter);
    std::size_t remaining = k;

    // MSB-first greedy pruning.  At each bit, the preferred bit group is
    // entirely selected when it has fewer than the remaining slots; otherwise
    // all non-preferred rows are pruned and the preferred group continues.
    for (std::size_t bit_index = slices_.size(); bit_index > 0; --bit_index) {
        const Bitmap& plane = slices_[bit_index - 1];
        Bitmap ones = candidates & plane;
        const std::size_t ones_count = ones.cardinality();

        Bitmap preferred;
        Bitmap other;
        std::size_t preferred_count = 0;

        if (descending) {
            preferred = std::move(ones);
            preferred_count = ones_count;
            other = candidates.andNot(plane);
        } else {
            preferred = candidates.andNot(plane);
            preferred_count = preferred.cardinality();
            other = std::move(ones);
        }

        if (preferred_count >= remaining) {
            candidates = std::move(preferred);
        } else {
            selected |= preferred;
            remaining -= preferred_count;
            candidates = std::move(other);
        }
    }

    // Rows still in candidates share one complete encoded value.  Deterministic
    // ascending row-id selection defines the tie cutoff.
    if (remaining > 0) {
        const std::vector<std::size_t> tied_rows = candidates.setBits();
        const std::size_t take = std::min(remaining, tied_rows.size());
        for (std::size_t index = 0; index < take; ++index) {
            selected.set(tied_rows[index]);
        }
    }
    return selected;
}

std::vector<RankedRow> BitSlicedIndex::rankedRows(const Bitmap& filter,
                                                   std::size_t k,
                                                   bool descending) const {
    const Bitmap selected = selectExtremeK(filter, k, descending);
    std::vector<std::size_t> rows = selected.setBits();

    std::sort(rows.begin(), rows.end(), [&](std::size_t left, std::size_t right) {
        if (codes_[left] != codes_[right]) {
            return descending ? codes_[left] > codes_[right]
                              : codes_[left] < codes_[right];
        }
        return left < right;
    });

    std::vector<RankedRow> result;
    result.reserve(rows.size());
    for (std::size_t row : rows) {
        RankedRow entry;
        entry.row = row;
        entry.code = codes_[row];
        if (encoding_ == Encoding::SignedOffset) {
            entry.signed_value = decodeSigned(entry.code);
        }
        result.push_back(entry);
    }
    return result;
}

std::vector<std::size_t> BitSlicedIndex::topKRows(const Bitmap& filter,
                                                  std::size_t k) const {
    const std::vector<RankedRow> entries = rankedRows(filter, k, true);
    std::vector<std::size_t> rows;
    rows.reserve(entries.size());
    for (const RankedRow& entry : entries) {
        rows.push_back(entry.row);
    }
    return rows;
}

std::vector<std::size_t> BitSlicedIndex::bottomKRows(const Bitmap& filter,
                                                     std::size_t k) const {
    const std::vector<RankedRow> entries = rankedRows(filter, k, false);
    std::vector<std::size_t> rows;
    rows.reserve(entries.size());
    for (const RankedRow& entry : entries) {
        rows.push_back(entry.row);
    }
    return rows;
}

std::vector<RankedRow> BitSlicedIndex::topK(const Bitmap& filter, std::size_t k) const {
    return rankedRows(filter, k, true);
}

std::vector<RankedRow> BitSlicedIndex::bottomK(const Bitmap& filter, std::size_t k) const {
    return rankedRows(filter, k, false);
}

void BitSlicedIndex::mergeBatchAt(const BitSlicedIndex& other, std::size_t offset) {
    if (encoding_ != other.encoding_) {
        throw std::invalid_argument("BitSlicedIndex::mergeBatchAt: encoding mismatch");
    }

    const std::size_t required_rows = offset + other.rowCount();
    if (required_rows > rows_) {
        resizeRows(required_rows);
    }

    alive_.shiftOr(other.alive_, offset);
    ebm_.shiftOr(other.ebm_, offset);

    for (std::size_t bit = 0; bit < other.slices_.size(); ++bit) {
        while (slices_.size() <= bit) {
            slices_.emplace_back(rows_);
        }
        slices_[bit].shiftOr(other.slices_[bit], offset);
    }

    codes_.resize(rows_, 0);
    non_null_.resize(rows_, 0);
    for (std::size_t row = 0; row < other.rowCount(); ++row) {
        codes_[offset + row] = other.codes_[row];
        non_null_[offset + row] = other.non_null_[row];
    }
    recomputeDepth();
}

BitSlicedIndex BitSlicedIndex::mergeTransposed(const BitSlicedIndex& first,
                                               const BitSlicedIndex& second) {
    if (first.encoding_ != second.encoding_) {
        throw std::invalid_argument("mergeTransposed: encoding mismatch");
    }
    BitSlicedIndex merged(first.encoding_);
    merged.mergeBatchAt(first, 0);
    merged.mergeBatchAt(second, first.rowCount());
    return merged;
}

std::uint64_t BitSlicedIndex::encodeSigned(std::int64_t value) noexcept {
    return static_cast<std::uint64_t>(value) ^ kSignedBias;
}

std::int64_t BitSlicedIndex::decodeSigned(std::uint64_t code) noexcept {
    const std::uint64_t raw = code ^ kSignedBias;
    if ((raw & kSignedBias) == 0) {
        return static_cast<std::int64_t>(raw);
    }
    if (raw == kSignedBias) {
        return std::numeric_limits<std::int64_t>::min();
    }
    const std::uint64_t magnitude = (~raw) + std::uint64_t(1);
    return -static_cast<std::int64_t>(magnitude);
}

std::size_t BitSlicedIndex::bitWidth(std::uint64_t value) noexcept {
    if (value == 0) {
        return 1;
    }
    return 64U - static_cast<std::size_t>(
                      __builtin_clzll(static_cast<unsigned long long>(value)));
}

} // namespace bsi

#ifndef BSI_BIT_SLICED_INDEX_HPP
#define BSI_BIT_SLICED_INDEX_HPP

#include "bsi/bitmap.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace bsi {

using UInt128 = __uint128_t;
using Int128 = __int128_t;

enum class Encoding : std::uint8_t {
    Unsigned = 0,
    // Order-preserving signed encoding: code = two's-complement bits XOR
    // 0x8000...0000.  This is equivalent to adding the 2^63 bias modulo
    // 2^64 and makes INT64_MIN sort before INT64_MAX.
    SignedOffset = 1,
};

enum class CompareOp : std::uint8_t {
    Equal = 0,
    NotEqual = 1,
    Less = 2,
    LessEqual = 3,
    Greater = 4,
    GreaterEqual = 5,
};

struct AggregateResult {
    std::uint64_t count = 0;
    UInt128 encoded_sum = 0;
    Int128 value_sum = 0;
    long double average = 0.0L;
};

struct RankedRow {
    std::size_t row = 0;
    std::uint64_t code = 0;
    std::optional<std::int64_t> signed_value;
};

// Embeddable 64-bit Bit-Sliced Index.
//
// Each non-null integer is represented by `bitDepth` vertical bit planes.
// Plane i contains bit i of the order-preserving encoded value.  `existence`
// is the EBM bitmap and `alive` tracks rows which have not been deleted.
class BitSlicedIndex {
public:
    static constexpr std::uint64_t kSignedBias = UINT64_C(0x8000000000000000);

    explicit BitSlicedIndex(Encoding encoding = Encoding::Unsigned) noexcept;
    BitSlicedIndex(std::size_t row_count, Encoding encoding = Encoding::Unsigned);

    std::size_t rowCount() const noexcept { return rows_; }
    std::size_t bitDepth() const noexcept { return slices_.size(); }
    Encoding encoding() const noexcept { return encoding_; }

    const Bitmap& aliveBitmap() const noexcept { return alive_; }
    const Bitmap& existenceBitmap() const noexcept { return ebm_; }
    const Bitmap& slice(std::size_t bit) const;
    const std::vector<Bitmap>& slices() const noexcept { return slices_; }

    void resizeRows(std::size_t row_count);
    std::size_t appendRow();

    void setUnsigned(std::size_t row, std::uint64_t value);
    void setSigned(std::size_t row, std::int64_t value);
    void setNull(std::size_t row);
    void deleteRow(std::size_t row);

    bool isAlive(std::size_t row) const;
    bool isNull(std::size_t row) const;
    std::optional<std::uint64_t> codeAt(std::size_t row) const;
    std::optional<std::uint64_t> unsignedAt(std::size_t row) const;
    std::optional<std::int64_t> signedAt(std::size_t row) const;

    void compact();
    void recomputeDepth();
    std::string stats() const;

    Bitmap candidateBitmap(const Bitmap& filter) const;

    Bitmap compare(const Bitmap& filter,
                   std::uint64_t encoded_bound,
                   CompareOp op) const;
    Bitmap compareUnsigned(const Bitmap& filter,
                           std::uint64_t bound,
                           CompareOp op) const;
    Bitmap compareSigned(const Bitmap& filter,
                         std::int64_t bound,
                         CompareOp op) const;

    Bitmap betweenUnsigned(const Bitmap& filter,
                           std::uint64_t low,
                           std::uint64_t high) const;
    Bitmap betweenSigned(const Bitmap& filter,
                         std::int64_t low,
                         std::int64_t high) const;

    Bitmap nullRows(const Bitmap& filter) const;
    Bitmap nonNullRows(const Bitmap& filter) const;

    AggregateResult aggregate(const Bitmap& filter) const;

    std::vector<std::size_t> topKRows(const Bitmap& filter, std::size_t k) const;
    std::vector<std::size_t> bottomKRows(const Bitmap& filter, std::size_t k) const;
    std::vector<RankedRow> topK(const Bitmap& filter, std::size_t k) const;
    std::vector<RankedRow> bottomK(const Bitmap& filter, std::size_t k) const;

    // Merge two disjoint row batches whose local row ids start at zero.
    // The second batch is shifted by `first.rowCount()`.  Bit planes are
    // merged with shifted bitmap OR operations, without decoding values.
    static BitSlicedIndex mergeTransposed(const BitSlicedIndex& first,
                                         const BitSlicedIndex& second);
    void mergeBatchAt(const BitSlicedIndex& other, std::size_t offset);

    static std::uint64_t encodeSigned(std::int64_t value) noexcept;
    static std::int64_t decodeSigned(std::uint64_t code) noexcept;
    static std::size_t bitWidth(std::uint64_t value) noexcept;

private:
    struct Relation {
        Bitmap greater;
        Bitmap less;
        Bitmap equal;
    };

    Encoding encoding_;
    std::size_t rows_ = 0;
    std::vector<Bitmap> slices_;
    Bitmap ebm_;
    Bitmap alive_;
    std::vector<std::uint64_t> codes_;
    std::vector<std::uint8_t> non_null_;
    std::array<std::size_t, 65> width_counts_{};

    void ensureCapacity(std::size_t row);
    void ensureDepth(std::size_t depth);
    void clearRowBits(std::size_t row);
    void writeCode(std::size_t row, std::uint64_t code);
    void retireExistingCode(std::size_t row);
    void syncDepthFromWidthCounts();
    Relation compareRelation(const Bitmap& filter, std::uint64_t bound) const;
    Bitmap selectExtremeK(const Bitmap& filter, std::size_t k, bool descending) const;
    std::vector<RankedRow> rankedRows(const Bitmap& filter,
                                      std::size_t k,
                                      bool descending) const;
};

} // namespace bsi

#endif

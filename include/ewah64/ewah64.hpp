#ifndef EWAH64_EWAH64_HPP
#define EWAH64_EWAH64_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ewah64 {

class EwahParseError : public std::runtime_error {
public:
    explicit EwahParseError(const std::string& message)
        : std::runtime_error(message) {}
};

namespace detail {

inline uint64_t popcount64(uint64_t value) noexcept {
    value = value - ((value >> 1U) & UINT64_C(0x5555555555555555));
    value = (value & UINT64_C(0x3333333333333333)) +
            ((value >> 2U) & UINT64_C(0x3333333333333333));
    value = (value + (value >> 4U)) & UINT64_C(0x0F0F0F0F0F0F0F0F);
    return (value * UINT64_C(0x0101010101010101)) >> 56U;
}

inline unsigned ctz64(uint64_t value) noexcept {
    unsigned count = 0;
    if ((value & UINT64_C(0xFFFFFFFF)) == 0) {
        count += 32;
        value >>= 32U;
    }
    if ((value & UINT64_C(0xFFFF)) == 0) {
        count += 16;
        value >>= 16U;
    }
    if ((value & UINT64_C(0xFF)) == 0) {
        count += 8;
        value >>= 8U;
    }
    if ((value & UINT64_C(0xF)) == 0) {
        count += 4;
        value >>= 4U;
    }
    if ((value & UINT64_C(0x3)) == 0) {
        count += 2;
        value >>= 2U;
    }
    if ((value & UINT64_C(0x1)) == 0) {
        count += 1;
    }
    return count;
}

inline uint64_t trailingMask(unsigned bit_count) noexcept {
    if (bit_count == 64) {
        return ~UINT64_C(0);
    }
    return (UINT64_C(1) << bit_count) - UINT64_C(1);
}

inline uint64_t readLe64(const uint8_t* data) noexcept {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(data[i]) << (8U * i);
    }
    return value;
}

inline uint32_t readLe32(const uint8_t* data) noexcept {
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
        value |= static_cast<uint32_t>(data[i]) << (8U * i);
    }
    return value;
}

inline void appendLe64(std::vector<uint8_t>& output, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) {
        output.push_back(static_cast<uint8_t>(value >> (8U * i)));
    }
}

inline void appendLe32(std::vector<uint8_t>& output, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        output.push_back(static_cast<uint8_t>(value >> (8U * i)));
    }
}

} // namespace detail

class Ewah64;

class SetBitIterator {
public:
    using iterator_category = std::input_iterator_tag;
    using value_type = uint64_t;
    using difference_type = std::ptrdiff_t;
    using pointer = const uint64_t*;
    using reference = uint64_t;

    SetBitIterator() = default;

    SetBitIterator(const SetBitIterator& other);
    SetBitIterator& operator=(const SetBitIterator& other);
    SetBitIterator(SetBitIterator&&) noexcept = default;
    SetBitIterator& operator=(SetBitIterator&&) noexcept = default;

    uint64_t operator*() const {
        if (at_end_) {
            throw std::out_of_range("dereferencing end of EWAH set-bit iterator");
        }
        return current_index_;
    }

    SetBitIterator& operator++();
    SetBitIterator operator++(int) {
        SetBitIterator copy(*this);
        ++(*this);
        return copy;
    }

    bool operator==(const SetBitIterator& other) const noexcept {
        if (at_end_ || other.at_end_) {
            return at_end_ == other.at_end_;
        }
        return bitmap_ == other.bitmap_ && current_index_ == other.current_index_;
    }

    bool operator!=(const SetBitIterator& other) const noexcept {
        return !(*this == other);
    }

private:
    friend class Ewah64;

    class Cursor;

    explicit SetBitIterator(const Ewah64* bitmap, bool at_end);

    void findNext();
    bool loadNextWord();
    uint64_t wordMask(uint64_t word, uint64_t word_index) const;

    const Ewah64* bitmap_ = nullptr;
    std::unique_ptr<Cursor> cursor_;
    uint64_t next_word_index_ = 0;
    uint64_t loaded_word_index_ = 0;
    uint64_t current_word_ = 0;
    unsigned next_bit_offset_ = 0;
    uint64_t current_index_ = 0;
    bool have_word_ = false;
    bool at_end_ = true;
};

class Ewah64 {
public:
    static constexpr uint32_t kMaxRunWords = UINT32_MAX;
    static constexpr uint32_t kMaxLiteralWords = UINT32_MAX >> 1U;

    Ewah64() = default;

    Ewah64(const Ewah64&) = default;
    Ewah64(Ewah64&&) noexcept = default;
    Ewah64& operator=(const Ewah64&) = default;
    Ewah64& operator=(Ewah64&&) noexcept = default;

    void appendSetBit(uint64_t bit) {
        if (bit == UINT64_MAX) {
            throw std::invalid_argument(
                "EWAH bit index cannot be represented by a logical bit size");
        }
        if (bit < bit_size_) {
            throw std::invalid_argument(
                "EWAH set bits must be appended in strictly ascending order");
        }
        encoder_.appendSetBit(bit, bit_size_);
        bit_size_ = bit + 1;
        invalidateCache();
    }

    void add(uint64_t bit) {
        appendSetBit(bit);
    }

    void set(uint64_t bit) {
        appendSetBit(bit);
    }

    // Appends a word at the next 64-bit boundary. Any unaligned tail is
    // logically padded with zero bits first.
    void appendWord(uint64_t word) {
        bit_size_ = encoder_.appendWord(word, bit_size_);
        invalidateCache();
    }

    void addWord(uint64_t word) {
        appendWord(word);
    }

    void appendWords(const std::vector<uint64_t>& words) {
        if (words.empty()) {
            return;
        }
        bit_size_ = encoder_.alignToWord(bit_size_);
        for (uint64_t word : words) {
            encoder_.appendPhysicalWord(word);
            bit_size_ += 64;
        }
        invalidateCache();
    }

    uint64_t bitSize() const noexcept {
        return bit_size_;
    }

    uint64_t size() const noexcept {
        return bit_size_;
    }

    bool empty() const noexcept {
        return bit_size_ == 0;
    }

    void clear() {
        bit_size_ = 0;
        encoder_ = Encoder();
        words_.clear();
        cache_valid_ = true;
    }

    std::size_t wordCount() const {
        ensureWords();
        return words_.size();
    }

    std::size_t compressedWordCount() const {
        return wordCount();
    }

    const std::vector<uint64_t>& words() const {
        ensureWords();
        return words_;
    }

    const std::vector<uint64_t>& compressedWords() const {
        return words();
    }

    Ewah64 bitwiseAnd(const Ewah64& other) const {
        return combine(*this, other, Operation::kAnd);
    }

    Ewah64 bitwiseOr(const Ewah64& other) const {
        return combine(*this, other, Operation::kOr);
    }

    Ewah64 bitwiseXor(const Ewah64& other) const {
        return combine(*this, other, Operation::kXor);
    }

    Ewah64 difference(const Ewah64& other) const {
        return combine(*this, other, Operation::kDifference);
    }

    Ewah64 andNot(const Ewah64& other) const {
        return difference(other);
    }

    Ewah64 intersection(const Ewah64& other) const {
        return bitwiseAnd(other);
    }

    Ewah64 unionWith(const Ewah64& other) const {
        return bitwiseOr(other);
    }

    Ewah64 xorWith(const Ewah64& other) const {
        return bitwiseXor(other);
    }

    Ewah64 subtract(const Ewah64& other) const {
        return difference(other);
    }

    Ewah64 complement() const {
        return bitwiseNot();
    }

    Ewah64 bitwiseNot() const {
        ensureWords();

        Ewah64 result;
        result.bit_size_ = bit_size_;
        if (bit_size_ == 0) {
            return result;
        }

        const uint64_t full_words = bit_size_ / 64U;
        const unsigned tail_bits = static_cast<unsigned>(bit_size_ % 64U);
        Cursor cursor(*this);
        uint64_t written = 0;

        while (cursor.ensure() && written < full_words) {
            const uint64_t available =
                std::min<uint64_t>(cursor.remaining(), full_words - written);
            if (cursor.isFill()) {
                result.encoder_.appendRun(!cursor.fillBit(), available);
            } else {
                const uint64_t* data = cursor.literalData();
                for (uint64_t i = 0; i < available; ++i) {
                    result.encoder_.appendPhysicalWord(~data[i]);
                }
            }
            cursor.consume(available);
            written += available;
        }

        if (tail_bits != 0) {
            const uint64_t tail_mask = detail::trailingMask(tail_bits);
            result.encoder_.appendPhysicalWord(
                (~cursor.currentWordOrZero()) & tail_mask);
        }
        return result;
    }

    Ewah64 operator~() const {
        return bitwiseNot();
    }

    uint64_t cardinality() const {
        ensureWords();

        const uint64_t full_words = bit_size_ / 64U;
        const unsigned tail_bits = static_cast<unsigned>(bit_size_ % 64U);
        const uint64_t tail_mask = detail::trailingMask(tail_bits);
        uint64_t count = 0;
        uint64_t physical_index = 0;
        std::size_t position = 0;

        while (position < words_.size()) {
            const uint64_t header = words_[position++];
            const uint64_t run_words = (header >> 1U) & UINT64_C(0xFFFFFFFF);
            const uint64_t literal_words = header >> 33U;

            if (literal_words > words_.size() - position) {
                throw EwahParseError("truncated EWAH literal word block");
            }

            if ((header & UINT64_C(1)) != 0 && run_words != 0) {
                const uint64_t run_end = physical_index + run_words;
                const uint64_t full_end = std::min(run_end, full_words);
                if (physical_index < full_end) {
                    count += (full_end - physical_index) * 64U;
                }
                if (physical_index <= full_words &&
                    run_end > full_words && tail_bits != 0) {
                    count += tail_bits;
                }
            }
            physical_index += run_words;

            for (uint64_t i = 0; i < literal_words; ++i) {
                uint64_t word = words_[position + i];
                if (physical_index == full_words && tail_bits != 0) {
                    word &= tail_mask;
                }
                count += detail::popcount64(word);
                ++physical_index;
            }
            position += static_cast<std::size_t>(literal_words);
        }

        if (physical_index != full_words + (tail_bits == 0 ? 0U : 1U)) {
            throw EwahParseError("EWAH stream length does not match bit size");
        }
        return count;
    }

    uint64_t count() const {
        return cardinality();
    }

    SetBitIterator begin() const {
        return SetBitIterator(this, false);
    }

    SetBitIterator end() const {
        return SetBitIterator(this, true);
    }

    template <typename Callback>
    void forEachSetBit(Callback callback) const {
        for (uint64_t bit : *this) {
            callback(bit);
        }
    }

    std::vector<uint64_t> toSetBits() const {
        std::vector<uint64_t> result;
        result.reserve(static_cast<std::size_t>(
            std::min<uint64_t>(cardinality(), UINT64_C(1) << 24U)));
        for (uint64_t bit : *this) {
            result.push_back(bit);
        }
        return result;
    }

    Ewah64 operator&(const Ewah64& other) const {
        return bitwiseAnd(other);
    }

    Ewah64 operator|(const Ewah64& other) const {
        return bitwiseOr(other);
    }

    Ewah64 operator^(const Ewah64& other) const {
        return bitwiseXor(other);
    }

    Ewah64 operator-(const Ewah64& other) const {
        return difference(other);
    }

    Ewah64& operator&=(const Ewah64& other) {
        return *this = *this & other;
    }

    Ewah64& operator|=(const Ewah64& other) {
        return *this = *this | other;
    }

    Ewah64& operator^=(const Ewah64& other) {
        return *this = *this ^ other;
    }

    Ewah64& operator-=(const Ewah64& other) {
        return *this = *this - other;
    }

    bool operator==(const Ewah64& other) const {
        ensureWords();
        other.ensureWords();
        return bit_size_ == other.bit_size_ && words_ == other.words_;
    }

    bool operator!=(const Ewah64& other) const {
        return !(*this == other);
    }

    // Byte format (little endian):
    //   "EW64" | version=1 (u32) | bit_size (u64) | word_count (u64) |
    //   word_count compressed u64 words.
    std::vector<uint8_t> serialize() const {
        ensureWords();

        if (words_.size() >
            (std::numeric_limits<std::size_t>::max() - 24U) / sizeof(uint64_t)) {
            throw std::length_error("EWAH serialization exceeds address space");
        }

        std::vector<uint8_t> output;
        output.reserve(24U + words_.size() * sizeof(uint64_t));
        output.push_back('E');
        output.push_back('W');
        output.push_back('6');
        output.push_back('4');
        detail::appendLe32(output, 1U);
        detail::appendLe64(output, bit_size_);
        detail::appendLe64(output, static_cast<uint64_t>(words_.size()));
        for (uint64_t word : words_) {
            detail::appendLe64(output, word);
        }
        return output;
    }

    std::vector<uint8_t> toBytes() const {
        return serialize();
    }

    static Ewah64 deserialize(const uint8_t* data, std::size_t length) {
        if (data == nullptr) {
            if (length == 0) {
                throw EwahParseError("EWAH byte stream is empty");
            }
            throw EwahParseError("null EWAH byte pointer");
        }
        if (length < 24U) {
            throw EwahParseError("EWAH byte stream is shorter than its header");
        }
        if (data[0] != 'E' || data[1] != 'W' || data[2] != '6' || data[3] != '4') {
            throw EwahParseError("invalid EWAH magic");
        }
        if (detail::readLe32(data + 4U) != 1U) {
            throw EwahParseError("unsupported EWAH format version");
        }

        const uint64_t bit_size = detail::readLe64(data + 8U);
        const uint64_t word_count = detail::readLe64(data + 16U);
        const std::size_t available_words =
            (length - 24U) / sizeof(uint64_t);
        if (word_count > available_words) {
            throw EwahParseError("truncated EWAH compressed word stream");
        }
        if (word_count != available_words ||
            (length - 24U) % sizeof(uint64_t) != 0) {
            throw EwahParseError("EWAH byte stream has an invalid length");
        }

        std::vector<uint64_t> parsed;
        parsed.reserve(static_cast<std::size_t>(word_count));
        const uint8_t* cursor = data + 24U;
        for (uint64_t i = 0; i < word_count; ++i) {
            parsed.push_back(detail::readLe64(cursor));
            cursor += sizeof(uint64_t);
        }

        return fromWords(std::move(parsed), bit_size);
    }

    static Ewah64 deserialize(const std::vector<uint8_t>& bytes) {
        return deserialize(bytes.data(), bytes.size());
    }

    static Ewah64 fromBytes(const std::vector<uint8_t>& bytes) {
        return deserialize(bytes);
    }

    // Builds an immutable bitmap from a complete EWAH word stream.
    static Ewah64 fromWords(std::vector<uint64_t> words, uint64_t bit_size) {
        const uint64_t expected_words =
            bit_size / 64U + (bit_size % 64U == 0 ? 0U : 1U);
        uint64_t total_words = 0;
        std::size_t position = 0;

        while (position < words.size()) {
            const uint64_t header = words[position++];
            const uint64_t run_words = (header >> 1U) & UINT64_C(0xFFFFFFFF);
            const uint64_t literal_words = header >> 33U;
            if (literal_words > words.size() - position) {
                throw EwahParseError("truncated EWAH RLW literal block");
            }
            if (run_words > UINT64_MAX - total_words ||
                literal_words > UINT64_MAX - total_words - run_words) {
                throw EwahParseError("EWAH word counts overflow");
            }
            total_words += run_words + literal_words;
            position += static_cast<std::size_t>(literal_words);
        }

        if (total_words != expected_words) {
            throw EwahParseError(
                "EWAH word stream length does not match logical bit size");
        }

        Ewah64 result;
        result.bit_size_ = bit_size;
        result.words_ = std::move(words);
        result.encoder_.initializeClosed(result.words_);
        result.cache_valid_ = true;
        return result;
    }

private:
    friend class SetBitIterator;

    enum class Operation {
        kAnd,
        kOr,
        kXor,
        kDifference
    };

    class Encoder {
    public:
        void appendSetBit(uint64_t bit, uint64_t current_bit_size) {
            const unsigned bit_offset = static_cast<unsigned>(bit % 64U);
            const unsigned current_offset =
                static_cast<unsigned>(current_bit_size % 64U);

            if (current_offset != 0 &&
                bit / 64U == current_bit_size / 64U) {
                partial_ |= UINT64_C(1) << bit_offset;
                partial_bits_ = bit_offset + 1U;
                if (partial_bits_ == 64U) {
                    flushPartial();
                }
                return;
            }

            const uint64_t current_word = current_bit_size / 64U;
            if (current_offset != 0) {
                flushPartial();
                const uint64_t gap_words =
                    bit / 64U - (current_word + 1U);
                appendRun(false, gap_words);
            } else {
                appendRun(false, bit / 64U - current_word);
            }

            partial_ = UINT64_C(1) << bit_offset;
            partial_bits_ = bit_offset + 1U;
        }

        uint64_t appendWord(uint64_t word, uint64_t current_bit_size) {
            const unsigned offset = static_cast<unsigned>(current_bit_size % 64U);
            uint64_t next_size = current_bit_size;
            if (partial_bits_ != 0) {
                flushPartial();
                if (offset != 0) {
                    next_size += 64U - offset;
                }
            }
            encodeWord(word);
            return next_size + 64U;
        }

        uint64_t alignToWord(uint64_t current_bit_size) {
            const unsigned offset = static_cast<unsigned>(current_bit_size % 64U);
            if (partial_bits_ == 0) {
                return current_bit_size;
            }
            flushPartial();
            return current_bit_size + (offset == 0 ? 0U : 64U - offset);
        }

        void appendRun(bool fill_bit, uint64_t word_count) {
            uint64_t remaining = word_count;
            while (remaining != 0) {
                if (open_ && literal_count_ != 0) {
                    closeRlw();
                }
                if (!open_) {
                    openRlw(fill_bit);
                } else if (run_bit_ != fill_bit) {
                    closeRlw();
                    openRlw(fill_bit);
                }

                if (run_words_ == kMaxRunWords) {
                    closeRlw();
                    openRlw(fill_bit);
                }

                const uint64_t room =
                    static_cast<uint64_t>(kMaxRunWords) - run_words_;
                const uint64_t take = std::min(remaining, room);
                run_words_ += static_cast<uint32_t>(take);
                physical_words_ += take;
                remaining -= take;

                if (remaining != 0) {
                    closeRlw();
                    openRlw(fill_bit);
                }
            }
        }

        void appendLiteral(uint64_t word) {
            if (!open_) {
                openRlw(false);
            }
            if (literal_count_ == kMaxLiteralWords) {
                closeRlw();
                openRlw(false);
            }
            out_.push_back(word);
            ++literal_count_;
            ++physical_words_;
        }

        void appendPhysicalWord(uint64_t word) {
            encodeWord(word);
        }

        std::vector<uint64_t> snapshot() const {
            Encoder copy(*this);
            copy.flushPartial();
            copy.closeRlw();
            return std::move(copy.out_);
        }

        void initializeClosed(const std::vector<uint64_t>& words) {
            out_ = words;
            physical_words_ = words.size();
            open_ = false;
        }

    private:
        void encodeWord(uint64_t word) {
            if (word == 0) {
                appendRun(false, 1);
            } else if (word == ~UINT64_C(0)) {
                appendRun(true, 1);
            } else {
                appendLiteral(word);
            }
        }

        void flushPartial() {
            if (partial_bits_ != 0) {
                encodeWord(partial_);
                partial_ = 0;
                partial_bits_ = 0;
            }
        }

        void openRlw(bool fill_bit) {
            out_.push_back(0);
            rlw_index_ = out_.size() - 1U;
            run_bit_ = fill_bit;
            run_words_ = 0;
            literal_count_ = 0;
            open_ = true;
        }

        void closeRlw() {
            if (!open_) {
                return;
            }
            if (run_words_ == 0 && literal_count_ == 0) {
                out_.pop_back();
            } else {
                out_[rlw_index_] =
                    (run_bit_ ? UINT64_C(1) : UINT64_C(0)) |
                    (static_cast<uint64_t>(run_words_) << 1U) |
                    (static_cast<uint64_t>(literal_count_) << 33U);
            }
            open_ = false;
        }

        std::vector<uint64_t> out_;
        bool open_ = false;
        bool run_bit_ = false;
        uint32_t run_words_ = 0;
        uint32_t literal_count_ = 0;
        std::size_t rlw_index_ = 0;
        uint64_t partial_ = 0;
        unsigned partial_bits_ = 0;
        uint64_t physical_words_ = 0;
    };

    class Cursor {
    public:
        explicit Cursor(const Ewah64& bitmap)
            : words_(bitmap.words()),
              total_words_(bitmap.words().size()),
              full_words_(bitmap.bitSize() / 64U),
              tail_bits_(static_cast<unsigned>(bitmap.bitSize() % 64U)),
              tail_mask_(detail::trailingMask(
                  static_cast<unsigned>(bitmap.bitSize() % 64U))) {}

        // Returns true while a compressed run or literal block is available.
        bool ensure() {
            if (valid_ && remaining_ != 0) {
                return true;
            }
            valid_ = false;

            while (true) {
                if (pending_run_ != 0) {
                    valid_ = true;
                    fill_ = true;
                    fill_value_ = pending_run_bit_;
                    remaining_ = pending_run_;
                    pending_run_ = 0;
                    return true;
                }
                if (pending_literals_ != 0) {
                    valid_ = true;
                    fill_ = false;
                    remaining_ = pending_literals_;
                    literal_offset_ = 0;
                    pending_literals_ = 0;
                    return true;
                }
                if (position_ >= total_words_) {
                    exhausted_ = true;
                    return false;
                }

                const uint64_t header = words_[position_++];
                pending_run_ = (header >> 1U) & UINT64_C(0xFFFFFFFF);
                pending_run_bit_ = (header & UINT64_C(1)) != 0;
                pending_literals_ = header >> 33U;
                pending_literal_start_ = position_;
                if (pending_literals_ > total_words_ - position_) {
                    throw EwahParseError("truncated EWAH literal block in cursor");
                }
                position_ += static_cast<std::size_t>(pending_literals_);
            }
        }

        bool exhausted() const noexcept {
            return exhausted_;
        }

        bool isFill() const noexcept {
            return fill_;
        }

        bool fillBit() const noexcept {
            return fill_value_ && !exhausted_;
        }

        uint64_t remaining() const noexcept {
            if (exhausted()) {
                return UINT64_MAX;
            }
            uint64_t available = remaining_;
            if (tail_bits_ != 0) {
                if (word_index_ < full_words_) {
                    const uint64_t until_tail = full_words_ - word_index_;
                    available = std::min(available, until_tail);
                } else if (word_index_ == full_words_) {
                    available = std::min<uint64_t>(available, 1U);
                }
            }
            return available;
        }

        const uint64_t* literalData() const {
            if (exhausted() || fill_) {
                throw std::logic_error("EWAH cursor is not on a literal block");
            }
            return words_.data() + pending_literal_start_ + literal_offset_;
        }

        void consume(uint64_t word_count) {
            if (exhausted()) {
                return;
            }
            if (word_count > remaining_) {
                throw std::logic_error("EWAH cursor over-consumed");
            }
            if (fill_) {
                remaining_ -= word_count;
            } else {
                remaining_ -= word_count;
                literal_offset_ += static_cast<std::size_t>(word_count);
            }
            word_index_ += word_count;
            if (remaining_ == 0) {
                valid_ = false;
            }
        }

        uint64_t currentWordOrZero() {
            if (!ensure()) {
                return 0;
            }
            if (fill_) {
                return fillBit() ? tailMasked(~UINT64_C(0)) : UINT64_C(0);
            }
            return tailMasked(literalData()[0]);
        }

        bool atTail() const noexcept {
            return tail_bits_ != 0 && word_index_ == full_words_;
        }

    private:
        uint64_t tailMasked(uint64_t word) const noexcept {
            return atTail() ? (word & tail_mask_) : word;
        }

        const std::vector<uint64_t>& words_;
        std::size_t total_words_;
        uint64_t full_words_;
        unsigned tail_bits_;
        uint64_t tail_mask_;
        std::size_t position_ = 0;
        uint64_t pending_run_ = 0;
        bool pending_run_bit_ = false;
        uint64_t pending_literals_ = 0;
        std::size_t pending_literal_start_ = 0;
        std::size_t literal_offset_ = 0;
        uint64_t remaining_ = 0;
        uint64_t word_index_ = 0;
        bool valid_ = false;
        bool fill_ = false;
        bool fill_value_ = false;
        bool exhausted_ = false;
    };

    static bool applyBit(bool left, bool right, Operation operation) noexcept {
        switch (operation) {
        case Operation::kAnd:
            return left && right;
        case Operation::kOr:
            return left || right;
        case Operation::kXor:
            return left != right;
        case Operation::kDifference:
            return left && !right;
        }
        return false;
    }

    static uint64_t applyWord(uint64_t left, uint64_t right,
                              Operation operation) noexcept {
        switch (operation) {
        case Operation::kAnd:
            return left & right;
        case Operation::kOr:
            return left | right;
        case Operation::kXor:
            return left ^ right;
        case Operation::kDifference:
            return left & ~right;
        }
        return 0;
    }

    static Ewah64 combine(const Ewah64& left, const Ewah64& right,
                          Operation operation) {
        left.ensureWords();
        right.ensureWords();

        const uint64_t result_bits = std::max(left.bit_size_, right.bit_size_);
        const uint64_t full_words = result_bits / 64U;
        const unsigned tail_bits = static_cast<unsigned>(result_bits % 64U);

        Ewah64 result;
        result.bit_size_ = result_bits;
        Cursor left_cursor(left);
        Cursor right_cursor(right);
        uint64_t written = 0;

        while (written < full_words) {
            left_cursor.ensure();
            right_cursor.ensure();

            const uint64_t chunk = std::min<uint64_t>(
                {left_cursor.remaining(), right_cursor.remaining(),
                 full_words - written});
            const bool left_fill =
                left_cursor.exhausted() || left_cursor.isFill();
            const bool right_fill =
                right_cursor.exhausted() || right_cursor.isFill();
            const bool left_bit = left_cursor.exhausted()
                                      ? false
                                      : left_cursor.fillBit();
            const bool right_bit = right_cursor.exhausted()
                                       ? false
                                       : right_cursor.fillBit();

            if (left_cursor.atTail() || right_cursor.atTail()) {
                result.encoder_.appendPhysicalWord(
                    applyWord(left_cursor.currentWordOrZero(),
                              right_cursor.currentWordOrZero(),
                              operation));
            } else if (left_fill && right_fill) {
                result.encoder_.appendRun(
                    applyBit(left_bit, right_bit, operation), chunk);
            } else if (left_fill) {
                const uint64_t* data = right_cursor.literalData();
                applyFillLiteral(result.encoder_, left_bit, data, chunk,
                                 operation, true);
            } else if (right_fill) {
                const uint64_t* data = left_cursor.literalData();
                applyFillLiteral(result.encoder_, right_bit, data, chunk,
                                 operation, false);
            } else {
                const uint64_t* left_data = left_cursor.literalData();
                const uint64_t* right_data = right_cursor.literalData();
                for (uint64_t i = 0; i < chunk; ++i) {
                    result.encoder_.appendPhysicalWord(
                        applyWord(left_data[i], right_data[i], operation));
                }
            }

            left_cursor.consume(chunk);
            right_cursor.consume(chunk);
            written += chunk;
        }

        if (tail_bits != 0) {
            const uint64_t tail_mask = detail::trailingMask(tail_bits);
            const uint64_t left_word = left_cursor.currentWordOrZero();
            const uint64_t right_word = right_cursor.currentWordOrZero();
            result.encoder_.appendPhysicalWord(
                applyWord(left_word, right_word, operation) & tail_mask);
        }
        return result;
    }

    static void applyFillLiteral(Encoder& encoder, bool fill_bit,
                                 const uint64_t* data, uint64_t word_count,
                                 Operation operation, bool left_is_fill) {
        if (left_is_fill) {
            switch (operation) {
            case Operation::kAnd:
                if (!fill_bit) {
                    encoder.appendRun(false, word_count);
                } else {
                    for (uint64_t i = 0; i < word_count; ++i) {
                        encoder.appendPhysicalWord(data[i]);
                    }
                }
                return;
            case Operation::kOr:
                if (fill_bit) {
                    encoder.appendRun(true, word_count);
                } else {
                    for (uint64_t i = 0; i < word_count; ++i) {
                        encoder.appendPhysicalWord(data[i]);
                    }
                }
                return;
            case Operation::kXor:
                for (uint64_t i = 0; i < word_count; ++i) {
                    encoder.appendPhysicalWord(
                        fill_bit ? ~data[i] : data[i]);
                }
                return;
            case Operation::kDifference:
                if (!fill_bit) {
                    encoder.appendRun(false, word_count);
                } else {
                    for (uint64_t i = 0; i < word_count; ++i) {
                        encoder.appendPhysicalWord(~data[i]);
                    }
                }
                return;
            }
        }

        switch (operation) {
        case Operation::kAnd:
            if (!fill_bit) {
                encoder.appendRun(false, word_count);
            } else {
                for (uint64_t i = 0; i < word_count; ++i) {
                    encoder.appendPhysicalWord(data[i]);
                }
            }
            return;
        case Operation::kOr:
            if (fill_bit) {
                encoder.appendRun(true, word_count);
            } else {
                for (uint64_t i = 0; i < word_count; ++i) {
                    encoder.appendPhysicalWord(data[i]);
                }
            }
            return;
        case Operation::kXor:
            for (uint64_t i = 0; i < word_count; ++i) {
                encoder.appendPhysicalWord(
                    fill_bit ? ~data[i] : data[i]);
            }
            return;
        case Operation::kDifference:
            if (fill_bit) {
                encoder.appendRun(false, word_count);
            } else {
                for (uint64_t i = 0; i < word_count; ++i) {
                    encoder.appendPhysicalWord(data[i]);
                }
            }
        }
    }

    void ensureWords() const {
        if (cache_valid_) {
            return;
        }
        std::vector<uint64_t> finalized = encoder_.snapshot();
        const uint64_t expected_words =
            bit_size_ / 64U + (bit_size_ % 64U == 0 ? 0U : 1U);
        uint64_t physical_words = 0;
        std::size_t position = 0;
        while (position < finalized.size()) {
            const uint64_t header = finalized[position++];
            const uint64_t run_words = (header >> 1U) & UINT64_C(0xFFFFFFFF);
            const uint64_t literal_words = header >> 33U;
            if (literal_words > finalized.size() - position) {
                throw std::logic_error(
                    "internal EWAH encoder produced a truncated stream");
            }
            physical_words += run_words + literal_words;
            position += static_cast<std::size_t>(literal_words);
        }
        if (physical_words != expected_words) {
            throw std::logic_error(
                "internal EWAH encoder produced an inconsistent word count");
        }
        words_ = std::move(finalized);
        cache_valid_ = true;
    }

    void invalidateCache() {
        cache_valid_ = false;
    }

    uint64_t bit_size_ = 0;
    Encoder encoder_;
    mutable bool cache_valid_ = false;
    mutable std::vector<uint64_t> words_;
};

// The iterator cursor is kept out of line so that Ewah64 itself remains a
// compact value type that users can copy and embed.
class SetBitIterator::Cursor {
public:
    explicit Cursor(const Ewah64& bitmap) : cursor_(bitmap) {}

    Ewah64::Cursor& value() noexcept {
        return cursor_;
    }

private:
    Ewah64::Cursor cursor_;
};

inline SetBitIterator::SetBitIterator(const Ewah64* bitmap, bool at_end)
    : bitmap_(bitmap), at_end_(true) {
    if (bitmap_ != nullptr && !at_end) {
        cursor_.reset(new Cursor(*bitmap_));
        findNext();
    }
}

inline SetBitIterator::SetBitIterator(const SetBitIterator& other)
    : bitmap_(other.bitmap_),
      next_word_index_(other.next_word_index_),
      loaded_word_index_(other.loaded_word_index_),
      current_word_(other.current_word_),
      next_bit_offset_(other.next_bit_offset_),
      current_index_(other.current_index_),
      have_word_(other.have_word_),
      at_end_(other.at_end_) {
    if (other.cursor_) {
        cursor_.reset(new Cursor(*other.cursor_));
    }
}

inline SetBitIterator& SetBitIterator::operator=(
    const SetBitIterator& other) {
    if (this == &other) {
        return *this;
    }
    bitmap_ = other.bitmap_;
    next_word_index_ = other.next_word_index_;
    loaded_word_index_ = other.loaded_word_index_;
    current_word_ = other.current_word_;
    next_bit_offset_ = other.next_bit_offset_;
    current_index_ = other.current_index_;
    have_word_ = other.have_word_;
    at_end_ = other.at_end_;
    cursor_.reset(other.cursor_ ? new Cursor(*other.cursor_) : nullptr);
    return *this;
}

inline bool SetBitIterator::loadNextWord() {
    if (cursor_ == nullptr) {
        return false;
    }
    Ewah64::Cursor& cursor = cursor_->value();

    while (cursor.ensure()) {
        if (cursor.isFill()) {
            const uint64_t count = cursor.remaining();
            if (!cursor.fillBit()) {
                cursor.consume(count);
                next_word_index_ += count;
                continue;
            }

            loaded_word_index_ = next_word_index_++;
            current_word_ = ~UINT64_C(0);
            cursor.consume(1);
            current_word_ = wordMask(current_word_, loaded_word_index_);
            next_bit_offset_ = 0;
            have_word_ = true;
            return true;
        }

        const uint64_t* data = cursor.literalData();
        loaded_word_index_ = next_word_index_++;
        current_word_ = wordMask(data[0], loaded_word_index_);
        cursor.consume(1);
        next_bit_offset_ = 0;
        have_word_ = true;
        return true;
    }
    return false;
}

inline uint64_t SetBitIterator::wordMask(uint64_t word,
                                         uint64_t word_index) const {
    const uint64_t full_words = bitmap_->bitSize() / 64U;
    const unsigned tail_bits =
        static_cast<unsigned>(bitmap_->bitSize() % 64U);
    if (tail_bits != 0 && word_index == full_words) {
        word &= detail::trailingMask(tail_bits);
    }
    return word;
}

inline void SetBitIterator::findNext() {
    while (true) {
        if (have_word_) {
            const uint64_t candidates =
                next_bit_offset_ == 64U
                    ? 0
                    : current_word_ &
                          (~UINT64_C(0) << next_bit_offset_);
            if (candidates != 0) {
                const unsigned offset = detail::ctz64(candidates);
                current_index_ = loaded_word_index_ * 64U + offset;
                next_bit_offset_ = offset + 1U;
                at_end_ = false;
                return;
            }
            have_word_ = false;
        }

        if (!loadNextWord()) {
            at_end_ = true;
            current_index_ = 0;
            return;
        }
    }
}

inline SetBitIterator& SetBitIterator::operator++() {
    if (at_end_) {
        throw std::out_of_range("incrementing end of EWAH set-bit iterator");
    }
    findNext();
    return *this;
}

using EwahBitmap = Ewah64;
using Ewah = Ewah64;

} // namespace ewah64

#endif // EWAH64_EWAH64_HPP

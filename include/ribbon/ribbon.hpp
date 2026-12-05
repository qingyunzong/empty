#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace ribbon {

inline constexpr uint32_t kRibbonWidth = 64;
inline constexpr uint8_t kMaxFingerprintBits = 32;

inline uint64_t splitmix64(uint64_t value) noexcept {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

inline uint64_t hashBytes(std::string_view data, uint64_t seed) noexcept {
    uint64_t hash = seed ^ 0xcbf29ce484222325ULL;
    for (unsigned char byte : data) {
        hash ^= static_cast<uint64_t>(byte);
        hash *= 0x100000001b3ULL;
    }
    hash ^= static_cast<uint64_t>(data.size()) * 0x9e3779b97f4a7c15ULL;
    return splitmix64(hash);
}

inline uint32_t fingerprintMask(uint8_t fingerprint_bits) noexcept {
    if (fingerprint_bits == 0) {
        return 0U;
    }
    if (fingerprint_bits >= 32) {
        return 0xffffffffU;
    }
    return (uint32_t{1} << fingerprint_bits) - 1U;
}

inline unsigned trailingZeroBits(uint64_t value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<unsigned>(__builtin_ctzll(value));
#else
    unsigned result = 0;
    while ((value & 1ULL) == 0) {
        value >>= 1;
        ++result;
    }
    return result;
#endif
}

struct Equation {
    uint32_t start = 0;
    uint64_t coefficient = 0;
    uint32_t fingerprint = 0;
};

inline Equation makeEquation(std::string_view key,
                            uint8_t fingerprint_bits,
                            uint64_t seed,
                            uint32_t slot_count) {
    if (fingerprint_bits == 0 || fingerprint_bits > kMaxFingerprintBits) {
        throw std::invalid_argument("fingerprint_bits must be in [1, 32]");
    }
    if (slot_count < kRibbonWidth) {
        throw std::invalid_argument("slot_count must be at least the ribbon width");
    }

    const uint64_t base_hash = hashBytes(key, seed);
    const uint64_t start_hash = splitmix64(base_hash ^ 0xa0761d6478bd642fULL);
    const uint64_t coefficient_hash = splitmix64(base_hash ^ 0xe7037ed1a0b428dbULL);
    const uint64_t fingerprint_hash = splitmix64(base_hash ^ 0x8ebc6af09c88c6e3ULL);

    const uint32_t start_count = slot_count - kRibbonWidth + 1U;
    const uint32_t start = static_cast<uint32_t>(
        start_hash % static_cast<uint64_t>(start_count));

    uint64_t coefficient = coefficient_hash;
    if (coefficient == 0) {
        coefficient = 1ULL << 63;
    }

    const uint32_t mask = fingerprintMask(fingerprint_bits);
    const uint32_t fingerprint = static_cast<uint32_t>(
        fingerprint_hash & static_cast<uint64_t>(mask));

    return Equation{start, coefficient, fingerprint};
}

class BitPackedWords {
public:
    BitPackedWords() = default;

    BitPackedWords(uint32_t count, uint8_t bits, const std::vector<uint32_t>& values) {
        reset(count, bits, values);
    }

    void reset(uint32_t count, uint8_t bits, const std::vector<uint32_t>& values) {
        count_ = count;
        bits_ = bits;
        const uint64_t mask = valueMask();
        const size_t total_bits = static_cast<size_t>(count_) * static_cast<size_t>(bits_);
        words_.assign((total_bits + 63U) / 64U + 1U, 0ULL);

        for (uint32_t index = 0; index < count_; ++index) {
            const uint64_t value = static_cast<uint64_t>(values[index]) & mask;
            const size_t bit_position =
                static_cast<size_t>(index) * static_cast<size_t>(bits_);
            const size_t word_index = bit_position >> 6;
            const unsigned offset = static_cast<unsigned>(bit_position & 63U);

            words_[word_index] |= value << offset;
            if (static_cast<unsigned>(offset) + static_cast<unsigned>(bits_) > 64U) {
                words_[word_index + 1U] |= value >> (64U - static_cast<unsigned>(offset));
            }
        }
    }

    uint32_t get(uint32_t index) const noexcept {
        const size_t bit_position =
            static_cast<size_t>(index) * static_cast<size_t>(bits_);
        const size_t word_index = bit_position >> 6;
        const unsigned offset = static_cast<unsigned>(bit_position & 63U);

        uint64_t value = words_[word_index] >> offset;
        if (static_cast<unsigned>(offset) + static_cast<unsigned>(bits_) > 64U) {
            value |= words_[word_index + 1U] << (64U - offset);
        }
        return static_cast<uint32_t>(value & valueMask());
    }

    uint32_t count() const noexcept {
        return count_;
    }

    uint8_t bits() const noexcept {
        return bits_;
    }

    size_t payloadBytes() const noexcept {
        return (static_cast<size_t>(count_) * static_cast<size_t>(bits_) + 7U) / 8U;
    }

    size_t storageBytes() const noexcept {
        return words_.size() * sizeof(uint64_t);
    }

    const std::vector<uint64_t>& words() const noexcept {
        return words_;
    }

    static BitPackedWords fromRawWords(uint32_t count,
                                       uint8_t bits,
                                       std::vector<uint64_t> words) {
        BitPackedWords packed;
        packed.count_ = count;
        packed.bits_ = bits;
        packed.words_ = std::move(words);
        return packed;
    }

private:
    uint64_t valueMask() const noexcept {
        if (bits_ >= 32) {
            return 0xffffffffffffffffULL;
        }
        return (1ULL << bits_) - 1ULL;
    }

    uint32_t count_ = 0;
    uint8_t bits_ = 8;
    std::vector<uint64_t> words_;
};

class RibbonSystem {
public:
    RibbonSystem() = default;

    RibbonSystem(uint32_t slot_count, uint8_t fingerprint_bits)
        : slots_(slot_count),
          fingerprint_bits_(fingerprint_bits),
          coefficient_rows_(slot_count, 0ULL),
          right_hand_sides_(slot_count, 0U) {
        if (slot_count < kRibbonWidth) {
            throw std::invalid_argument("slot_count must be at least the ribbon width");
        }
        if (fingerprint_bits == 0 || fingerprint_bits > kMaxFingerprintBits) {
            throw std::invalid_argument("fingerprint_bits must be in [1, 32]");
        }
    }

    bool insert(const Equation& equation) {
        return insert(equation.start, equation.coefficient, equation.fingerprint);
    }

    bool insert(uint32_t start, uint64_t coefficient, uint32_t fingerprint) {
        if (fingerprint_bits_ == 0 || fingerprint_bits_ > kMaxFingerprintBits) {
            throw std::runtime_error("RibbonSystem was not initialized");
        }
        if (static_cast<uint64_t>(start) + static_cast<uint64_t>(kRibbonWidth) >
            static_cast<uint64_t>(slots_)) {
            return false;
        }

        uint32_t base = start;
        uint64_t row = coefficient;
        uint32_t rhs = fingerprint & fingerprintMask(fingerprint_bits_);
        uint32_t chain_length = 0;

        while (row != 0) {
            const unsigned lowest_bit = trailingZeroBits(row);
            const uint64_t pivot_position =
                static_cast<uint64_t>(base) + static_cast<uint64_t>(lowest_bit);
            if (pivot_position >= static_cast<uint64_t>(slots_)) {
                return false;
            }

            const uint32_t pivot = static_cast<uint32_t>(pivot_position);
            row >>= lowest_bit;
            ++chain_length;

            if (coefficient_rows_[pivot] == 0) {
                coefficient_rows_[pivot] = row;
                right_hand_sides_[pivot] = rhs;
                ++pivot_rows_;
                elimination_steps_ += chain_length;
                max_chain_ = std::max(max_chain_, chain_length);
                return true;
            }

            row ^= coefficient_rows_[pivot];
            rhs ^= right_hand_sides_[pivot];
            base = pivot;
        }

        elimination_steps_ += chain_length;
        max_chain_ = std::max(max_chain_, chain_length);
        return rhs == 0;
    }

    std::vector<uint32_t> backSubstitute() const {
        std::vector<uint32_t> solution(slots_, 0U);
        const uint32_t mask = fingerprintMask(fingerprint_bits_);

        for (int64_t index = static_cast<int64_t>(slots_) - 1; index >= 0; --index) {
            const uint32_t pivot = static_cast<uint32_t>(index);
            if (coefficient_rows_[pivot] == 0) {
                solution[pivot] = 0U;
                continue;
            }

            uint32_t value = right_hand_sides_[pivot] & mask;
            const uint64_t row = coefficient_rows_[pivot];
            for (uint32_t offset = 1; offset < kRibbonWidth; ++offset) {
                if (((row >> offset) & 1ULL) != 0) {
                    const uint64_t column =
                        static_cast<uint64_t>(pivot) + static_cast<uint64_t>(offset);
                    if (column < static_cast<uint64_t>(slots_)) {
                        value ^= solution[static_cast<uint32_t>(column)];
                    }
                }
            }
            solution[pivot] = value & mask;
        }

        return solution;
    }

    BitPackedWords packSolution() const {
        return BitPackedWords(slots_, fingerprint_bits_, backSubstitute());
    }

    uint32_t slotCount() const noexcept {
        return slots_;
    }

    uint8_t fingerprintBits() const noexcept {
        return fingerprint_bits_;
    }

    const std::vector<uint64_t>& coefficientRows() const noexcept {
        return coefficient_rows_;
    }

    const std::vector<uint32_t>& rightHandSides() const noexcept {
        return right_hand_sides_;
    }

    const std::vector<uint64_t>& coef() const noexcept {
        return coefficient_rows_;
    }

    const std::vector<uint32_t>& rhs() const noexcept {
        return right_hand_sides_;
    }

    uint32_t pivotRows() const noexcept {
        return pivot_rows_;
    }

    uint64_t eliminationSteps() const noexcept {
        return elimination_steps_;
    }

    uint32_t maxChainLength() const noexcept {
        return max_chain_;
    }

private:
    uint32_t slots_ = 0;
    uint8_t fingerprint_bits_ = 8;
    std::vector<uint64_t> coefficient_rows_;
    std::vector<uint32_t> right_hand_sides_;
    uint32_t pivot_rows_ = 0;
    uint64_t elimination_steps_ = 0;
    uint32_t max_chain_ = 0;
};

class RibbonLayer {
public:
    RibbonLayer() = default;

    RibbonLayer(uint32_t slots, uint8_t fingerprint_bits, BitPackedWords packed)
        : slots_(slots),
          fingerprint_bits_(fingerprint_bits),
          packed_solution_(std::move(packed)) {}

    static RibbonLayer fromSystem(const RibbonSystem& system) {
        return RibbonLayer(system.slotCount(),
                           system.fingerprintBits(),
                           system.packSolution());
    }

    bool matchesEquation(const Equation& equation) const noexcept {
        return matches(equation.start, equation.coefficient, equation.fingerprint);
    }

    bool matches(uint32_t start, uint64_t coefficient, uint32_t fingerprint) const noexcept {
        if (packed_solution_.count() == 0 || fingerprint_bits_ == 0) {
            return false;
        }
        if (static_cast<uint64_t>(start) + static_cast<uint64_t>(kRibbonWidth) >
            static_cast<uint64_t>(slots_)) {
            return false;
        }

        const uint32_t target = fingerprint & fingerprintMask(fingerprint_bits_);
        uint32_t aggregated = 0U;

        for (uint32_t offset = 0; offset < kRibbonWidth; ++offset) {
            const uint32_t solution_word = packed_solution_.get(start + offset);
            const uint32_t enabled =
                static_cast<uint32_t>((coefficient >> offset) & 1ULL);
            aggregated ^= solution_word & (0U - enabled);
        }

        return aggregated == target;
    }

    uint32_t slotCount() const noexcept {
        return slots_;
    }

    uint8_t fingerprintBits() const noexcept {
        return fingerprint_bits_;
    }

    size_t payloadBytes() const noexcept {
        return packed_solution_.payloadBytes();
    }

    const BitPackedWords& packedSolution() const noexcept {
        return packed_solution_;
    }

private:
    uint32_t slots_ = 0;
    uint8_t fingerprint_bits_ = 8;
    BitPackedWords packed_solution_;
};

}  // namespace ribbon

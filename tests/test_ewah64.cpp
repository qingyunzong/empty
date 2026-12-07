#include "ewah64/ewah64.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << message << '\n';
    }
}

template <typename Callable>
void expectThrow(Callable callable, const std::string& message) {
    try {
        callable();
    } catch (const std::exception&) {
        return;
    }
    ++failures;
    std::cerr << "FAIL: expected exception: " << message << '\n';
}

uint64_t popcount(uint64_t value) {
    return ewah64::detail::popcount64(value);
}

struct NaiveBits {
    std::vector<uint64_t> words;
    uint64_t bit_size = 0;

    void ensureWords() {
        const std::size_t needed = static_cast<std::size_t>(
            bit_size / 64U + (bit_size % 64U == 0 ? 0U : 1U));
        if (words.size() < needed) {
            words.resize(needed, 0);
        }
    }

    void set(uint64_t bit) {
        if (bit >= bit_size) {
            bit_size = bit + 1;
        }
        ensureWords();
        words[static_cast<std::size_t>(bit / 64U)] |=
            UINT64_C(1) << static_cast<unsigned>(bit % 64U);
    }

    void appendWord(uint64_t word) {
        if (bit_size % 64U != 0) {
            bit_size += 64U - bit_size % 64U;
        }
        ensureWords();
        words.push_back(word);
        bit_size += 64U;
    }

    bool get(uint64_t bit) const {
        if (bit >= bit_size) {
            return false;
        }
        return ((words[static_cast<std::size_t>(bit / 64U)] >>
                 static_cast<unsigned>(bit % 64U)) &
                UINT64_C(1)) != 0;
    }

    uint64_t cardinality() const {
        uint64_t total = 0;
        for (uint64_t word : words) {
            total += popcount(word);
        }
        return total;
    }
};

enum class Operation {
    kAnd,
    kOr,
    kXor,
    kDifference
};

NaiveBits apply(const NaiveBits& left, const NaiveBits& right,
                Operation operation) {
    NaiveBits result;
    result.bit_size = std::max(left.bit_size, right.bit_size);
    result.ensureWords();
    for (uint64_t bit = 0; bit < result.bit_size; ++bit) {
        const bool left_bit = left.get(bit);
        const bool right_bit = right.get(bit);
        bool value = false;
        switch (operation) {
        case Operation::kAnd:
            value = left_bit && right_bit;
            break;
        case Operation::kOr:
            value = left_bit || right_bit;
            break;
        case Operation::kXor:
            value = left_bit != right_bit;
            break;
        case Operation::kDifference:
            value = left_bit && !right_bit;
            break;
        }
        if (value) {
            result.set(bit);
        }
    }
    result.bit_size = std::max(left.bit_size, right.bit_size);
    result.ensureWords();
    return result;
}

ewah64::Ewah64 makeEwah(const NaiveBits& model) {
    ewah64::Ewah64 bitmap;
    const uint64_t full_words = model.bit_size / 64U;
    for (uint64_t word = 0; word < full_words; ++word) {
        bitmap.appendWord(model.words[static_cast<std::size_t>(word)]);
    }
    const uint64_t tail_start = full_words * 64U;
    for (uint64_t bit = tail_start; bit < model.bit_size; ++bit) {
        if (model.get(bit)) {
            bitmap.appendSetBit(bit);
        }
    }
    return bitmap;
}

void expectSameBits(const ewah64::Ewah64& bitmap, const NaiveBits& model,
                    const std::string& label) {
    expect(bitmap.bitSize() == model.bit_size, label + ": bit size");
    expect(bitmap.cardinality() == model.cardinality(), label + ": cardinality");

    std::vector<uint64_t> expected;
    std::vector<uint64_t> actual = bitmap.toSetBits();
    for (uint64_t bit = 0; bit < model.bit_size; ++bit) {
        if (model.get(bit)) {
            expected.push_back(bit);
        }
    }
    expect(actual == expected, label + ": set-bit iteration");
}

void testEmptyAndSingleBits() {
    ewah64::Ewah64 empty;
    expect(empty.bitSize() == 0, "empty bit size");
    expect(empty.cardinality() == 0, "empty cardinality");
    expect(empty.words().empty(), "empty compressed stream");
    expect(empty.begin() == empty.end(), "empty iterator");

    ewah64::Ewah64 bitmap;
    bitmap.appendSetBit(0);
    bitmap.appendSetBit(63);
    bitmap.appendSetBit(64);
    bitmap.appendSetBit(130);
    expect(bitmap.bitSize() == 131, "single-bit logical size");
    expect(bitmap.cardinality() == 4, "single-bit cardinality");

    const std::vector<uint64_t> expected{0, 63, 64, 130};
    expect(bitmap.toSetBits() == expected, "single-bit iteration");

    expectThrow([&] { bitmap.appendSetBit(129); },
                "descending set-bit append");
    expectThrow([&] { bitmap.appendSetBit(130); },
                "duplicate set-bit append");
}

void testRunCompressionAndLongOnes() {
    ewah64::Ewah64 bitmap;
    const uint64_t zero_words = 1000;
    const uint64_t one_words = 500;
    const uint64_t literal = UINT64_C(0x0123456789ABCDEF);

    for (uint64_t i = 0; i < zero_words; ++i) {
        bitmap.appendWord(0);
    }
    for (uint64_t i = 0; i < one_words; ++i) {
        bitmap.appendWord(~UINT64_C(0));
    }
    bitmap.appendWord(literal);

    expect(bitmap.bitSize() == (zero_words + one_words + 1U) * 64U,
           "run bitmap size");
    expect(bitmap.words().size() == 3, "runs coalesced into few RLWs");

    const uint64_t first_header =
        (zero_words << 1U) | UINT64_C(0);
    const uint64_t second_header =
        UINT64_C(1) | (one_words << 1U) | (UINT64_C(1) << 33U);
    expect(bitmap.words()[0] == first_header, "zero-run RLW header");
    expect(bitmap.words()[1] == second_header, "one-run RLW header");
    expect(bitmap.words()[2] == literal, "literal following one run");

    expect(bitmap.cardinality() ==
               one_words * 64U + popcount(literal),
           "long one-run cardinality");
    expect(bitmap.toSetBits().size() == bitmap.cardinality(),
           "long one-run iteration count");
}

void testLargeSparseBitmap() {
    ewah64::Ewah64 bitmap;
    const std::vector<uint64_t> positions{
        0, 100000, 100003, 1000001, 4000000, 5000000};
    for (uint64_t bit : positions) {
        bitmap.appendSetBit(bit);
    }

    expect(bitmap.bitSize() == 5000001, "large sparse bit size");
    expect(bitmap.cardinality() == positions.size(), "large sparse cardinality");
    expect(bitmap.toSetBits() == positions, "large sparse iteration");
    expect(bitmap.words().size() < 16, "large sparse stream stays compressed");
    expect(bitmap.bitSize() / 64U > bitmap.words().size() * 64U,
           "large sparse bitmap is not a dense word array");

    ewah64::Ewah64 other;
    other.appendSetBit(2);
    other.appendSetBit(100003);
    other.appendSetBit(5000000);
    other.appendSetBit(6000000);

    ewah64::Ewah64 intersection = bitmap & other;
    const std::vector<uint64_t> expected{100003, 5000000};
    expect(intersection.toSetBits() == expected, "sparse intersection");
    expect(intersection.bitSize() == 6000001, "sparse intersection bit size");
}

void testSetOperationsAgainstNaive() {
    std::mt19937_64 random(0x5EED1234);
    const std::vector<uint64_t> sizes{
        0, 1, 7, 63, 64, 65, 127, 128, 129, 191, 256, 257, 511, 777};

    for (uint64_t left_size : sizes) {
        for (uint64_t right_size : sizes) {
            NaiveBits left;
            NaiveBits right;
            left.bit_size = left_size;
            right.bit_size = right_size;
            left.ensureWords();
            right.ensureWords();

            for (uint64_t bit = 0; bit < left_size; ++bit) {
                if (random() % 3U == 0U) {
                    left.set(bit);
                }
            }
            for (uint64_t bit = 0; bit < right_size; ++bit) {
                if (random() % 3U == 0U) {
                    right.set(bit);
                }
            }
            if (left_size != 0) {
                left.set(left_size - 1U);
            }
            if (right_size != 0) {
                right.set(right_size - 1U);
            }

            ewah64::Ewah64 left_ewah = makeEwah(left);
            ewah64::Ewah64 right_ewah = makeEwah(right);
            expectSameBits(left_ewah, left, "left input");
            expectSameBits(right_ewah, right, "right input");

            const ewah64::Ewah64 results[] = {
                left_ewah & right_ewah,
                left_ewah | right_ewah,
                left_ewah ^ right_ewah,
                left_ewah - right_ewah};
            const Operation operations[] = {
                Operation::kAnd, Operation::kOr,
                Operation::kXor, Operation::kDifference};
            const char* names[] = {"AND", "OR", "XOR", "DIFFERENCE"};

            for (std::size_t i = 0; i < 4; ++i) {
                NaiveBits expected = apply(left, right, operations[i]);
                expectSameBits(results[i], expected,
                               std::string(names[i]) + " random operation");
            }

            NaiveBits complemented;
            complemented.bit_size = left.bit_size;
            complemented.ensureWords();
            for (uint64_t bit = 0; bit < left.bit_size; ++bit) {
                if (!left.get(bit)) {
                    complemented.set(bit);
                }
            }
            const ewah64::Ewah64 actual_complement = ~left_ewah;
            expectSameBits(actual_complement, complemented,
                           "complement random operation");
        }
    }
}

void testTailMaskAndUnequalLengths() {
    ewah64::Ewah64 short_bitmap;
    short_bitmap.appendSetBit(3);
    short_bitmap.appendSetBit(65);

    ewah64::Ewah64 long_bitmap;
    long_bitmap.appendSetBit(2);
    long_bitmap.appendSetBit(129);

    const ewah64::Ewah64 intersection = short_bitmap & long_bitmap;
    expect(intersection.bitSize() == 130, "unequal-length AND bit size");
    expect(intersection.cardinality() == 0, "unequal-length AND content");

    const ewah64::Ewah64 united = short_bitmap | long_bitmap;
    const std::vector<uint64_t> expected_union{2, 3, 65, 129};
    expect(united.bitSize() == 130, "unequal-length OR bit size");
    expect(united.toSetBits() == expected_union,
           "unequal-length OR content");

    const ewah64::Ewah64 complemented = ~short_bitmap;
    expect(complemented.bitSize() == 66, "complement bit size");
    expect(complemented.words().back() <
               (UINT64_C(1) << 2U),
           "complement clears tail bits above bit_size");

    // The serialized form deliberately contains ones above the logical
    // bit size. A shorter bitmap must still behave as zero-extended while it
    // participates in an operation whose result is wider.
    const uint64_t two_literals = UINT64_C(2) << 33U;
    const ewah64::Ewah64 dirty_short =
        ewah64::Ewah64::fromWords(
            std::vector<uint64_t>{two_literals, 0, ~UINT64_C(0)}, 100);
    ewah64::Ewah64 wider;
    wider.appendSetBit(199);
    const ewah64::Ewah64 mixed = dirty_short | wider;
    expect(mixed.bitSize() == 200, "dirty-tail OR bit size");
    expect(mixed.cardinality() == 37,
           "dirty tail is zero-extended before OR");
}

void testSerializationRoundTrip() {
    NaiveBits model;
    std::mt19937_64 random(0xA11CE);
    for (uint64_t bit = 0; bit < 2000; ++bit) {
        if (random() % 5U == 0U) {
            model.set(bit);
        }
    }
    model.set(1999);
    ewah64::Ewah64 bitmap = makeEwah(model);

    const std::vector<uint8_t> bytes = bitmap.serialize();
    const ewah64::Ewah64 decoded = ewah64::Ewah64::deserialize(bytes);
    expect(decoded == bitmap, "serialization round trip");
    expectSameBits(decoded, model, "decoded bitmap");
    expect(ewah64::Ewah64::fromBytes(bytes) == bitmap, "fromBytes alias");
}

void testMalformedStreamRejection() {
    ewah64::Ewah64 bitmap;
    bitmap.appendSetBit(0);
    bitmap.appendWord(UINT64_C(0xF0F0F0F0F0F0F0F0));
    const std::vector<uint8_t> bytes = bitmap.serialize();

    expectThrow([&] {
        std::vector<uint8_t> truncated(
            bytes.begin(), bytes.end() - static_cast<std::ptrdiff_t>(sizeof(uint64_t)));
        ewah64::Ewah64::deserialize(truncated);
    }, "truncated literal word");

    expectThrow([&] {
        std::vector<uint8_t> truncated(bytes.begin(), bytes.begin() + 16);
        ewah64::Ewah64::deserialize(truncated);
    }, "truncated byte header");

    // A RLW that claims one literal word but has no following literal.
    const uint64_t header = UINT64_C(1) << 33U;
    expectThrow([&] {
        ewah64::Ewah64::fromWords(std::vector<uint64_t>{header}, 64);
    }, "truncated RLW literal block");

    // The RLW exists but the logical size requires an additional literal word.
    expectThrow([&] {
        ewah64::Ewah64::fromWords(std::vector<uint64_t>{0}, 128);
    }, "RLW run shorter than declared bit size");

    expectThrow([&] {
        ewah64::Ewah64::deserialize(std::vector<uint8_t>{'B', 'A', 'D'});
    }, "invalid byte stream");
}

void testRlwCountLimitsAndCardinality() {
    const uint64_t max_run = ewah64::Ewah64::kMaxRunWords;
    const uint64_t header = UINT64_C(1) | (max_run << 1U);
    ewah64::Ewah64 bitmap =
        ewah64::Ewah64::fromWords(std::vector<uint64_t>{header}, max_run * 64U);
    expect(bitmap.cardinality() == max_run * 64U,
           "maximum 32-bit run count");
    expect(bitmap.wordCount() == 1, "maximum run needs one RLW");

    const uint64_t zero_header = max_run << 1U;
    ewah64::Ewah64 zeros =
        ewah64::Ewah64::fromWords(std::vector<uint64_t>{zero_header},
                                  max_run * 64U);
    expect(zeros.cardinality() == 0, "maximum zero run cardinality");

    const uint64_t second_run = UINT64_C(1) | (UINT64_C(1) << 1U);
    ewah64::Ewah64 longer =
        ewah64::Ewah64::fromWords(std::vector<uint64_t>{header, second_run},
                                  (max_run + 1U) * 64U);
    const ewah64::Ewah64 merged = bitmap | longer;
    expect(merged.wordCount() == 2,
           "run-limit sealing starts a second RLW");
    expect(merged.cardinality() == (max_run + 1U) * 64U,
           "run-limit sealing preserves logical bits");

    const uint64_t ten_one_words = UINT64_C(1) | (UINT64_C(10) << 1U);
    ewah64::Ewah64 dirty_tail =
        ewah64::Ewah64::fromWords(std::vector<uint64_t>{ten_one_words}, 635);
    expect(dirty_tail.cardinality() == 635,
           "iterator/cardinality masks excess run tail bits");
    expect(dirty_tail.toSetBits().size() == 635,
           "set-bit iterator masks excess run tail bits");
}

void testAppendWordsAndClear() {
    ewah64::Ewah64 bitmap;
    bitmap.appendSetBit(5);
    bitmap.appendWords({0, 0, ~UINT64_C(0)});
    expect(bitmap.bitSize() == 64U + 3U * 64U, "appendWords alignment");
    expect(bitmap.cardinality() == 1U + 64U,
           "appendWords cardinality");

    bitmap.clear();
    expect(bitmap.bitSize() == 0, "clear bit size");
    expect(bitmap.cardinality() == 0, "clear cardinality");
    expect(bitmap.words().empty(), "clear words");
}

} // namespace

int main() {
    testEmptyAndSingleBits();
    testRunCompressionAndLongOnes();
    testLargeSparseBitmap();
    testSetOperationsAgainstNaive();
    testTailMaskAndUnequalLengths();
    testSerializationRoundTrip();
    testMalformedStreamRejection();
    testRlwCountLimitsAndCardinality();
    testAppendWordsAndClear();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return 1;
    }
    std::cout << "EWAH64 tests passed\n";
    return 0;
}

#include "ribbon/bloom_filter.hpp"
#include "ribbon/ribbon_filter.hpp"

#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_check_failures = 0;

void reportCheck(bool condition,
                 const char* expression,
                 const char* file,
                 int line) {
    if (!condition) {
        std::cerr << "CHECK failed: " << expression << " at " << file << ':'
                  << line << '\n';
        ++g_check_failures;
    }
}

#define CHECK(expression)                                                     \
    reportCheck(static_cast<bool>(expression), #expression, __FILE__,        \
                __LINE__)

std::vector<std::string> makeKeys(size_t count, const std::string& prefix) {
    std::vector<std::string> keys;
    keys.reserve(count);
    for (size_t index = 0; index < count; ++index) {
        keys.push_back(prefix + std::to_string(index));
    }
    return keys;
}

uint64_t countRibbonFalsePositives(const ribbon::RibbonFilter& filter,
                                   uint64_t query_count,
                                   uint64_t salt) {
    uint64_t false_positives = 0;
    for (uint64_t index = 0; index < query_count; ++index) {
        const std::string key =
            "ribbon-nonmember-" + std::to_string(salt) + '-' +
            std::to_string(index);
        if (filter.contains(key)) {
            ++false_positives;
        }
    }
    return false_positives;
}

uint64_t countBloomFalsePositives(const ribbon::BloomFilter& filter,
                                  uint64_t query_count,
                                  uint64_t salt) {
    uint64_t false_positives = 0;
    for (uint64_t index = 0; index < query_count; ++index) {
        const std::string key =
            "bloom-nonmember-" + std::to_string(salt) + '-' +
            std::to_string(index);
        if (filter.contains(key)) {
            ++false_positives;
        }
    }
    return false_positives;
}

void testCoreEliminationAndBackSubstitution() {
    std::cout << "\n[core] incremental GF(2) elimination and back-substitution\n";

    ribbon::RibbonSystem system(ribbon::kRibbonWidth, 8);
    CHECK(system.insert(0, 0x1ULL, 0x05U));
    CHECK(system.insert(0, 0x2ULL, 0x03U));
    CHECK(system.insert(0, 0x3ULL, 0x06U));
    CHECK(!system.insert(0, 0x3ULL, 0x07U));

    const std::vector<uint32_t> solution = system.backSubstitute();
    CHECK(solution[0] == 0x05U);
    CHECK(solution[1] == 0x03U);
    CHECK(system.coefficientRows()[0] == 0x1ULL);
    CHECK(system.coefficientRows()[1] == 0x1ULL);

    const ribbon::RibbonLayer layer = ribbon::RibbonLayer::fromSystem(system);
    CHECK(layer.matches(0, 0x1ULL, 0x05U));
    CHECK(layer.matches(0, 0x2ULL, 0x03U));
    CHECK(layer.matches(0, 0x3ULL, 0x06U));
    CHECK(!layer.matches(0, 0x3ULL, 0x07U));

    for (unsigned bits : {7U, 8U, 10U}) {
        constexpr uint32_t count = 1237U;
        std::vector<uint32_t> values(count);
        const uint8_t fingerprint_bits = static_cast<uint8_t>(bits);
        const uint32_t mask = ribbon::fingerprintMask(fingerprint_bits);
        for (uint32_t index = 0; index < count; ++index) {
            values[index] = (static_cast<uint32_t>(index) * 2654435761U) & mask;
        }

        const ribbon::BitPackedWords packed(count, fingerprint_bits, values);
        CHECK(packed.count() == count);
        for (uint32_t index = 0; index < count; ++index) {
            CHECK(packed.get(index) == values[index]);
        }
        std::cout << "[core] packed r=" << bits
                  << " round-trip ok, payload=" << packed.payloadBytes()
                  << " bytes\n";
    }

    const ribbon::Equation equation =
        ribbon::makeEquation("deterministic-key", 10, 0x123456789abcdef0ULL, 1024);
    CHECK(equation.start < 1024U - ribbon::kRibbonWidth + 1U);
    CHECK(equation.coefficient != 0);
    CHECK(equation.fingerprint < (1U << 10));
}

void testBinaryAndEmptyKeys() {
    std::cout << "\n[binary] embedded NUL, high bytes, and empty key\n";
    std::vector<std::string> keys = {
        std::string(""),
        std::string("binary\0key", 10U),
        std::string("sst-\xff\xfe-key", 10U)};

    ribbon::RibbonFilterConfig config;
    config.fingerprint_bits = 8;
    config.seed_attempts = 2;

    ribbon::RibbonFilter filter(config);
    CHECK(filter.build(keys));
    for (const std::string& key : keys) {
        CHECK(filter.contains(key));
    }
    CHECK(!filter.contains(std::string("binary\0keX", 10U)));

    std::vector<std::string_view> views;
    views.reserve(keys.size());
    for (const std::string& key : keys) {
        views.emplace_back(key);
    }
    ribbon::RibbonFilter view_filter(config);
    CHECK(view_filter.build(views));
    for (const std::string& key : keys) {
        CHECK(view_filter.contains(std::string_view(key)));
    }
}

void testSerializationRoundTrip() {
    std::cout << "\n[serialize] binary image round trips for r=8 and r=10\n";
    for (unsigned bits : {8U, 10U}) {
        const size_t key_count = 3000U;
        const std::vector<std::string> keys =
            makeKeys(key_count, "serialize-r" + std::to_string(bits) + '-');

        ribbon::RibbonFilterConfig config;
        config.fingerprint_bits = static_cast<uint8_t>(bits);
        config.seed_attempts = 2;

        ribbon::RibbonFilter filter(config);
        CHECK(filter.build(keys));

        const std::vector<uint8_t> image = filter.serialize();
        CHECK(image.size() >= 16U);
        CHECK(image[0] == static_cast<uint8_t>('R'));
        CHECK(image[1] == static_cast<uint8_t>('B'));
        CHECK(image[2] == static_cast<uint8_t>('N'));
        CHECK(image[3] == static_cast<uint8_t>('1'));

        ribbon::RibbonFilter restored = ribbon::RibbonFilter::deserialize(image);
        CHECK(restored.built());
        for (const std::string& key : keys) {
            CHECK(restored.contains(key));
        }

        const std::vector<uint8_t> rewritten = restored.serialize();
        CHECK(rewritten == image);
        std::cout << "  r=" << bits << " image=" << image.size()
                  << " bytes, round-trip and deterministic rewrite ok\n";
    }
}

void runLargeCase(uint8_t fingerprint_bits,
                  uint64_t query_count,
                  bool compare_with_bloom) {
    const size_t key_count = 100000U;
    const uint64_t query_salt = static_cast<uint64_t>(fingerprint_bits) *
                                0x9e3779b97f4a7c15ULL;

    std::cout << "\n[large] n=" << key_count << " r="
              << static_cast<unsigned>(fingerprint_bits)
              << " queries=" << query_count << '\n';

    const std::vector<std::string> keys =
        makeKeys(key_count, "ribbon-member-r" + std::to_string(fingerprint_bits) + '-');

    ribbon::RibbonFilterConfig config;
    config.fingerprint_bits = fingerprint_bits;
    config.primary_overload_permille = 1030;
    config.seed_attempts = 4;
    config.bump_block_width = 16;
    config.fallback_seed_attempts = 3;

    ribbon::RibbonFilter filter(config);
    const auto build_start = std::chrono::steady_clock::now();
    CHECK(filter.build(keys));
    const auto build_end = std::chrono::steady_clock::now();
    const double build_seconds =
        std::chrono::duration<double>(build_end - build_start).count();

    size_t false_negatives = 0;
    for (const std::string& key : keys) {
        if (!filter.contains(key)) {
            ++false_negatives;
        }
    }
    CHECK(false_negatives == 0);

    const auto query_start = std::chrono::steady_clock::now();
    const uint64_t false_positives =
        countRibbonFalsePositives(filter, query_count, query_salt);
    const auto query_end = std::chrono::steady_clock::now();
    const double query_seconds =
        std::chrono::duration<double>(query_end - query_start).count();
    const double observed_fpr =
        static_cast<double>(false_positives) / static_cast<double>(query_count);
    const double expected_fpr =
        1.0 / static_cast<double>(1ULL << fingerprint_bits);
    const double ribbon_bits_per_key =
        static_cast<double>(filter.compactBytes()) * 8.0 /
        static_cast<double>(key_count);

    std::cout << std::fixed << std::setprecision(6)
              << "  build=" << build_seconds << "s\n"
              << "  slots=" << filter.stats().primary_slots
              << " seed_attempts=" << filter.stats().seed_attempts_used
              << " primary_conflicts=" << filter.stats().primary_conflicts
              << " boundaries=" << filter.stats().bump_boundaries
              << " bump_tiers=" << filter.stats().fallback_tiers
              << " emergency=" << filter.stats().emergency_keys << '\n'
              << "  false_negatives=" << false_negatives
              << " false_positives=" << false_positives
              << " observed_fpr=" << observed_fpr
              << " expected_2^-r=" << expected_fpr
              << " ratio_to_expected=" << observed_fpr / expected_fpr << '\n'
              << "  ribbon_compact=" << filter.compactBytes()
              << " bytes (" << ribbon_bits_per_key << " bits/key)\n"
              << "  query_throughput="
              << static_cast<double>(query_count) / query_seconds
              << " queries/s\n";

    if (fingerprint_bits == 7) {
        CHECK(observed_fpr > 0.0065);
        CHECK(observed_fpr < 0.0092);
    } else if (fingerprint_bits == 8) {
        CHECK(observed_fpr > 0.0032);
        CHECK(observed_fpr < 0.0047);
    } else if (fingerprint_bits == 10) {
        CHECK(observed_fpr > 0.00070);
        CHECK(observed_fpr < 0.00130);
    }

    if (compare_with_bloom) {
        ribbon::BloomFilter bloom(key_count, fingerprint_bits);
        for (const std::string& key : keys) {
            bloom.add(key);
        }

        const uint64_t bloom_false_positives =
            countBloomFalsePositives(bloom, query_count, query_salt + 1ULL);
        const double bloom_fpr =
            static_cast<double>(bloom_false_positives) /
            static_cast<double>(query_count);
        const double bloom_bits_per_key =
            static_cast<double>(bloom.bitCount()) / static_cast<double>(key_count);
        const double space_ratio =
            static_cast<double>(filter.compactBytes() * 8U) /
            static_cast<double>(bloom.bitCount());

        std::cout << "  bloom_bits=" << bloom.bitCount()
                  << " hash_count=" << bloom.hashCount()
                  << " bits/key=" << bloom_bits_per_key
                  << " measured_fpr=" << bloom_fpr << '\n'
                  << "  ribbon/bloom_space_ratio=" << space_ratio << '\n';

        CHECK(filter.compactBytes() * 8U < bloom.bitCount() * 4U / 5U);
        CHECK(bloom_fpr > expected_fpr * 0.6);
        CHECK(bloom_fpr < expected_fpr * 1.7);
    }
}

void testOverloadedConflictConvergence() {
    const size_t key_count = 20000U;
    std::cout << "\n[conflict] overloaded primary with narrow bump routing\n";

    const std::vector<std::string> keys = makeKeys(key_count, "overload-member-");
    ribbon::RibbonFilterConfig config;
    config.fingerprint_bits = 8;
    config.primary_overload_permille = 1000;
    config.seed_attempts = 1;
    config.bump_block_width = 8;
    config.fallback_seed_attempts = 4;

    ribbon::RibbonFilter filter(config);
    CHECK(filter.build(keys));

    size_t false_negatives = 0;
    for (const std::string& key : keys) {
        if (!filter.contains(key)) {
            ++false_negatives;
        }
    }

    std::cout << "  primary_slots=" << filter.stats().primary_slots
              << " conflicts=" << filter.stats().primary_conflicts
              << " boundaries=" << filter.stats().bump_boundaries
              << " fallback_tiers=" << filter.stats().fallback_tiers
              << " emergency=" << filter.stats().emergency_keys
              << " false_negatives=" << false_negatives << '\n';

    CHECK(false_negatives == 0);
    CHECK(filter.stats().primary_conflicts > 0);
    CHECK(filter.stats().bump_boundaries > 0);
    CHECK(filter.stats().fallback_tiers >= 1);
}

void testNearOneSlotHundredThousandBumping() {
    const size_t key_count = 100000U;
    constexpr uint64_t query_count = 500000ULL;
    std::cout << "\n[near-one] 100k keys at 1.000x primary slots with bump layers\n";

    const std::vector<std::string> keys = makeKeys(key_count, "near1-member-");
    ribbon::RibbonFilterConfig config;
    config.fingerprint_bits = 8;
    config.primary_overload_permille = 1000;
    config.seed_attempts = 2;
    config.bump_block_width = 8;
    config.fallback_seed_attempts = 4;

    ribbon::RibbonFilter filter(config);
    CHECK(filter.build(keys));

    size_t false_negatives = 0;
    for (const std::string& key : keys) {
        if (!filter.contains(key)) {
            ++false_negatives;
        }
    }

    const uint64_t false_positives =
        countRibbonFalsePositives(filter, query_count, 0x4e4541523153414cULL);
    const double observed_fpr =
        static_cast<double>(false_positives) / static_cast<double>(query_count);
    ribbon::BloomFilter bloom(key_count, 8);
    for (const std::string& key : keys) {
        bloom.add(key);
    }
    const double space_ratio =
        static_cast<double>(filter.compactBytes() * 8U) /
        static_cast<double>(bloom.bitCount());

    std::cout << "  conflicts=" << filter.stats().primary_conflicts
              << " boundaries=" << filter.stats().bump_boundaries
              << " tiers=" << filter.stats().fallback_tiers
              << " emergency=" << filter.stats().emergency_keys
              << " false_negatives=" << false_negatives
              << " false_positives=" << false_positives
              << " observed_fpr=" << observed_fpr
              << " space_ratio=" << space_ratio << '\n';

    CHECK(false_negatives == 0);
    CHECK(filter.stats().primary_conflicts >= 100U);
    CHECK(filter.stats().bump_boundaries > 0);
    CHECK(filter.stats().fallback_tiers >= 1);
    CHECK(filter.stats().emergency_keys == 0);
    CHECK(observed_fpr > 0.0032);
    CHECK(observed_fpr < 0.0049);
    CHECK(filter.compactBytes() * 8U < bloom.bitCount() * 4U / 5U);
}

}  // namespace

int main() {
    testCoreEliminationAndBackSubstitution();
    testBinaryAndEmptyKeys();
    testSerializationRoundTrip();
    runLargeCase(7, 500000U, false);
    runLargeCase(8, 1000000U, true);
    runLargeCase(10, 1000000U, false);
    testNearOneSlotHundredThousandBumping();
    testOverloadedConflictConvergence();

    if (g_check_failures == 0) {
        std::cout << "\nALL RIBBON TESTS PASSED\n";
        return 0;
    }

    std::cerr << "\n" << g_check_failures << " check(s) failed\n";
    return 1;
}

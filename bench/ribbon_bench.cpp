#include "ribbon/bloom_filter.hpp"
#include "ribbon/ribbon_filter.hpp"

#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

std::vector<std::string> makeMembers(size_t count, uint8_t bits) {
    std::vector<std::string> keys;
    keys.reserve(count);
    const std::string prefix = "bench-member-r" + std::to_string(bits) + '-';
    for (size_t index = 0; index < count; ++index) {
        keys.push_back(prefix + std::to_string(index));
    }
    return keys;
}

double elapsedSeconds(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double>(end - start).count();
}

}  // namespace

int main(int argc, char** argv) {
    size_t key_count = 100000U;
    uint8_t fingerprint_bits = 8U;
    uint64_t query_count = 1000000ULL;

    if (argc > 1) {
        key_count = static_cast<size_t>(std::stoull(argv[1]));
    }
    if (argc > 2) {
        fingerprint_bits = static_cast<uint8_t>(std::stoul(argv[2]));
    }
    if (argc > 3) {
        query_count = std::stoull(argv[3]);
    }

    if (fingerprint_bits < 1 || fingerprint_bits > 32) {
        std::cerr << "fingerprint bits must be in [1, 32]\n";
        return 2;
    }

    const std::vector<std::string> keys = makeMembers(key_count, fingerprint_bits);
    ribbon::RibbonFilterConfig config;
    config.fingerprint_bits = fingerprint_bits;

    ribbon::RibbonFilter filter(config);
    const auto build_start = Clock::now();
    if (!filter.build(keys)) {
        std::cerr << "Ribbon build failed\n";
        return 1;
    }
    const auto build_end = Clock::now();

    size_t false_negatives = 0;
    const auto member_start = Clock::now();
    for (const std::string& key : keys) {
        if (!filter.contains(key)) {
            ++false_negatives;
        }
    }
    const auto member_end = Clock::now();

    uint64_t false_positives = 0;
    const auto query_start = Clock::now();
    for (uint64_t index = 0; index < query_count; ++index) {
        const std::string key =
            "bench-nonmember-" + std::to_string(fingerprint_bits) + '-' +
            std::to_string(index);
        if (filter.contains(key)) {
            ++false_positives;
        }
    }
    const auto query_end = Clock::now();

    ribbon::BloomFilter bloom(key_count, fingerprint_bits);
    for (const std::string& key : keys) {
        bloom.add(key);
    }

    const double build_seconds = elapsedSeconds(build_start, build_end);
    const double member_seconds = elapsedSeconds(member_start, member_end);
    const double query_seconds = elapsedSeconds(query_start, query_end);
    const double observed_fpr =
        static_cast<double>(false_positives) / static_cast<double>(query_count);
    const double expected_fpr =
        1.0 / static_cast<double>(1ULL << fingerprint_bits);
    const double ribbon_bits =
        static_cast<double>(filter.compactBytes()) * 8.0;
    const double bloom_bits = static_cast<double>(bloom.bitCount());

    std::cout << std::fixed << std::setprecision(6)
              << "ribbon_bench\n"
              << "key_count=" << key_count << '\n'
              << "fingerprint_bits=" << static_cast<unsigned>(fingerprint_bits) << '\n'
              << "primary_slots=" << filter.stats().primary_slots << '\n'
              << "primary_conflicts=" << filter.stats().primary_conflicts << '\n'
              << "bump_boundaries=" << filter.stats().bump_boundaries << '\n'
              << "fallback_tiers=" << filter.stats().fallback_tiers << '\n'
              << "emergency_keys=" << filter.stats().emergency_keys << '\n'
              << "build_seconds=" << build_seconds << '\n'
              << "member_checks=" << key_count << '\n'
              << "false_negatives=" << false_negatives << '\n'
              << "member_throughput="
              << static_cast<double>(key_count) / member_seconds << " keys/s\n"
              << "nonmember_queries=" << query_count << '\n'
              << "false_positives=" << false_positives << '\n'
              << "observed_fpr=" << observed_fpr << '\n'
              << "expected_2^-r=" << expected_fpr << '\n'
              << "fpr_ratio=" << observed_fpr / expected_fpr << '\n'
              << "query_throughput=" << static_cast<double>(query_count) / query_seconds
              << " queries/s\n"
              << "ribbon_compact_bytes=" << filter.compactBytes() << '\n'
              << "ribbon_bits_per_key=" << ribbon_bits / static_cast<double>(key_count)
              << '\n'
              << "bloom_bits=" << bloom.bitCount() << '\n'
              << "bloom_hashes=" << bloom.hashCount() << '\n'
              << "bloom_bits_per_key=" << bloom_bits / static_cast<double>(key_count)
              << '\n'
              << "ribbon_to_bloom_space_ratio=" << ribbon_bits / bloom_bits << '\n';

    return false_negatives == 0 ? 0 : 1;
}

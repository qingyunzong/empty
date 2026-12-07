#include "heavyhitters/misra_gries.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <random>
#include <thread>
#include <unordered_map>
#include <vector>

using heavyhitters::MisraGriesSummary;

using Summary = MisraGriesSummary<int>;
using ExactCounts = std::unordered_map<int, std::uint64_t>;

static void check_misra_gries_bounds([[maybe_unused]] const Summary& summary,
                                     const ExactCounts& exact) {
    [[maybe_unused]] bool decrement_bound =
        summary.decrement_total() <=
        summary.total_weight() / (summary.capacity() + 1);
    assert(decrement_bound);

    for (const auto& item : exact) {
        [[maybe_unused]] bool under_estimate =
            summary.estimate(item.first) <= item.second;
        [[maybe_unused]] bool lower_matches =
            summary.lower_bound(item.first) == summary.estimate(item.first);
        [[maybe_unused]] bool lower_holds =
            item.second >= summary.lower_bound(item.first);
        [[maybe_unused]] bool upper_holds =
            item.second <= summary.upper_bound(item.first);
        [[maybe_unused]] bool error_holds =
            item.second - summary.estimate(item.first) <=
            summary.decrement_total();
        assert(under_estimate && lower_matches && lower_holds &&
               upper_holds && error_holds);
    }

    [[maybe_unused]] bool absent_estimate = summary.estimate(-123456789) == 0;
    [[maybe_unused]] bool absent_upper =
        summary.upper_bound(-123456789) <= summary.total_weight() &&
        summary.upper_bound(-123456789) <= summary.decrement_total();
    assert(absent_estimate && absent_upper);
}

static void check_heavy_hitter_recall([[maybe_unused]] const Summary& summary,
                                      const ExactCounts& exact,
                                      std::uint64_t threshold) {
    auto candidates = summary.heavy_hitters(threshold);
    std::unordered_map<int, std::uint64_t> candidate_upper;
    for (const auto& candidate : candidates) {
        candidate_upper.emplace(candidate.key, candidate.upper_bound);
    }

    for (const auto& item : exact) {
        if (item.second >= threshold) {
            [[maybe_unused]] bool recalled =
                candidate_upper.find(item.first) != candidate_upper.end() &&
                candidate_upper.at(item.first) >= item.second;
            assert(recalled);
        }
    }
}

static void test_weighted_summary() {
    constexpr std::size_t k = 5;
    Summary summary(k);
    ExactCounts exact;

    for (int round = 0; round < 400; ++round) {
        for (int key = 0; key < 40; ++key) {
            std::uint64_t weight = static_cast<std::uint64_t>((round + key) % 5 + 1);
            summary.update(key, weight);
            exact[key] += weight;
        }
    }

    check_misra_gries_bounds(summary, exact);
    assert(summary.size() <= k);
}

static Summary merge_parallel(const std::vector<Summary>& partitions,
                              std::size_t left,
                              std::size_t right,
                              int depth) {
    if (right - left == 1) {
        return partitions[left];
    }

    std::size_t middle = left + (right - left) / 2;
    if (depth < 2) {
        Summary left_result(partitions.front().capacity());
        std::thread worker([&]() {
            left_result = merge_parallel(partitions, left, middle, depth + 1);
        });
        Summary right_result = merge_parallel(partitions, middle, right, depth + 1);
        worker.join();
        return Summary::merge(left_result, right_result);
    }

    return Summary::merge(merge_parallel(partitions, left, middle, depth + 1),
                          merge_parallel(partitions, middle, right, depth + 1));
}

static int zipf_key(std::mt19937_64& rng, const std::vector<double>& cumulative) {
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    double choice = unit(rng) * cumulative.back();
    auto found = std::lower_bound(cumulative.begin(), cumulative.end(), choice);
    std::size_t rank = static_cast<std::size_t>(found - cumulative.begin());
    if (rank >= cumulative.size()) {
        rank = cumulative.size() - 1;
    }
    return static_cast<int>(rank + 1);
}

static void test_zipf_eight_partition_tree() {
    constexpr std::size_t k = 64;
    constexpr std::size_t partitions_count = 8;
    constexpr std::uint64_t events = 120000;
    constexpr std::uint64_t threshold = 1500;

    std::vector<Summary> partitions;
    ExactCounts exact;
    for (std::size_t i = 0; i < partitions_count; ++i) {
        partitions.emplace_back(k);
    }

    std::vector<double> cumulative;
    cumulative.reserve(500);
    double total = 0.0;
    for (int rank = 1; rank <= 500; ++rank) {
        total += 1.0 / std::pow(static_cast<double>(rank), 1.03);
        cumulative.push_back(total);
    }

    std::mt19937_64 rng(0x9e3779b97f4a7c15ULL);
    std::uniform_int_distribution<int> noise(0, 99999);
    std::uniform_real_distribution<double> unit(0.0, 1.0);

    for (std::uint64_t i = 0; i < events; ++i) {
        int key = unit(rng) < 0.70
                      ? zipf_key(rng, cumulative)
                      : 1000000 + noise(rng);
        std::size_t partition = static_cast<std::size_t>(i % partitions_count);
        partitions[partition].update(key);
        exact[key] += 1;
    }

    Summary merged = merge_parallel(partitions, 0, partitions_count, 0);
    check_misra_gries_bounds(merged, exact);
    check_heavy_hitter_recall(merged, exact, threshold);
    assert(merged.size() <= k);
}

static void test_adversarial_uniform_noise() {
    constexpr std::size_t k = 32;
    constexpr std::size_t partitions_count = 8;
    constexpr std::uint64_t events = 80000;
    constexpr std::uint64_t threshold = 2400;

    std::vector<Summary> partitions;
    ExactCounts exact;
    for (std::size_t i = 0; i < partitions_count; ++i) {
        partitions.emplace_back(k);
    }

    std::mt19937_64 rng(0xd1b54a32d192ed03ULL);
    std::uniform_int_distribution<int> noise(0, 119999);

    for (std::uint64_t i = 0; i < events; ++i) {
        int key;
        if (i % 10 < 3) {
            key = 5000000 + static_cast<int>(i % 8);
        } else {
            key = noise(rng);
        }

        std::size_t partition = static_cast<std::size_t>(i % partitions_count);
        partitions[partition].update(key);
        exact[key] += 1;
    }

    for (const Summary& partition : partitions) {
        check_misra_gries_bounds(partition, exact);
    }

    Summary merged = merge_parallel(partitions, 0, partitions_count, 0);
    check_misra_gries_bounds(merged, exact);
    check_heavy_hitter_recall(merged, exact, threshold);
    assert(merged.size() <= k);
}

int main() {
    test_weighted_summary();
    test_zipf_eight_partition_tree();
    test_adversarial_uniform_noise();
    std::cout << "all Misra-Gries tests passed\n";
    return 0;
}

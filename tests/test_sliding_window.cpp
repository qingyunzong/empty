#include "heavyhitters/sliding_window.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <random>
#include <unordered_map>
#include <vector>

using heavyhitters::TimeBucketRingWindow;

struct Event {
    std::uint64_t timestamp;
    int key;
};

using ExactWindow = std::unordered_map<int, std::uint64_t>;

static ExactWindow exact_window_counts(const std::vector<Event>& events,
                                       std::uint64_t now,
                                       std::uint64_t window_width) {
    ExactWindow result;
    std::uint64_t start = now > window_width ? now - window_width : 0;
    for (const Event& event : events) {
        if (event.timestamp >= start && event.timestamp < now) {
            result[event.key] += 1;
        }
    }
    return result;
}

static std::uint64_t exact_count(const ExactWindow& counts, int key) {
    auto found = counts.find(key);
    return found == counts.end() ? 0 : found->second;
}

int main() {
    constexpr std::size_t k = 32;
    constexpr std::uint64_t window_width = 100;
    constexpr std::uint64_t bucket_width = 10;
    constexpr std::uint64_t threshold = 120;

    TimeBucketRingWindow<int> window(k, window_width, bucket_width);
    std::vector<Event> events;
    events.reserve(30000);

    std::mt19937_64 rng(0x243f6a8885a308d3ULL);
    std::uniform_int_distribution<int> noise(0, 4999);

    for (std::uint64_t timestamp = 0; timestamp < 300; ++timestamp) {
        for (std::uint64_t j = 0; j < 100; ++j) {
            int key;
            std::uint64_t selector = (timestamp * 100 + j) % 20;
            if (selector < 4) {
                key = 100000 + static_cast<int>(selector);
            } else if (selector < 8) {
                key = 200000 + static_cast<int>(timestamp % 5);
            } else {
                key = noise(rng);
            }

            window.insert(timestamp, key);
            events.push_back({timestamp, key});
        }
    }

    for (std::uint64_t now : {300ULL, 337ULL, 400ULL, 463ULL, 500ULL}) {
        auto snapshot = window.snapshot(now);
        ExactWindow exact = exact_window_counts(events, now, window_width);

        for (const auto& bounds : snapshot.all_frequency_bounds()) {
            [[maybe_unused]] std::uint64_t true_count = exact_count(exact, bounds.key);
            assert(bounds.min_frequency <= true_count);
            assert(true_count <= bounds.max_frequency);
            assert(bounds.estimate <= true_count);
        }

        auto candidates = snapshot.heavy_hitters(threshold);
        std::unordered_map<int, std::uint64_t> candidate_by_key;
        for (const auto& candidate : candidates) {
            candidate_by_key.emplace(candidate.key, candidate.max_frequency);
        }

        for (const auto& item : exact) {
            if (item.second >= threshold) {
                [[maybe_unused]] bool recalled =
                    candidate_by_key.find(item.first) != candidate_by_key.end() &&
                    candidate_by_key.at(item.first) >= item.second;
                assert(recalled);
            }
        }
    }

    std::cout << "all sliding window tests passed\n";
    return 0;
}

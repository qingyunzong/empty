#include <set>

#include "ddsketch/dense_store.hpp"
#include "test_framework.hpp"

using namespace ddsketch;

TEST_CASE(store_basic_counts) {
    DenseStore store(8, FoldMode::TowardLow);
    store.add(3);
    store.add(5);
    store.add(3, 4);
    store.add_zero(2);

    CHECK(store.count_at(3) == 5);
    CHECK(store.count_at(5) == 1);
    CHECK(store.count_at(4) == 0);
    CHECK(store.zero_count() == 2);
    CHECK(store.total_count() == 8);
    CHECK(store.min_index() == 3);
    CHECK(store.max_index() == 5);
}

TEST_CASE(store_fold_toward_low_conserves_counts) {
    const int max_bins = 5;
    DenseStore store(max_bins, FoldMode::TowardLow);
    std::int64_t expected = 0;
    for (int index = 0; index <= 50; ++index) {
        store.add(index, index + 1);
        expected += index + 1;
    }

    CHECK(store.total_count() == expected);
    CHECK(store.max_index() == 50);
    CHECK(store.min_index() == 50 - max_bins + 1);

    std::int64_t walked = 0;
    std::set<int> seen;
    store.for_each([&](int index, std::int64_t count) {
        CHECK(seen.insert(index).second);
        walked += count;
    });
    walked += store.zero_count();
    CHECK(walked == expected);
}

TEST_CASE(store_fold_toward_high_conserves_counts) {
    const int max_bins = 5;
    DenseStore store(max_bins, FoldMode::TowardHigh);
    std::int64_t expected = 0;
    for (int index = 100; index >= 0; --index) {
        store.add(index, 100 - index + 1);
        expected += 100 - index + 1;
    }

    CHECK(store.total_count() == expected);
    CHECK(store.min_index() == 0);
    CHECK(store.max_index() == max_bins - 1);

    std::int64_t walked = 0;
    store.for_each([&](int, std::int64_t count) { walked += count; });
    walked += store.zero_count();
    CHECK(walked == expected);
}

TEST_CASE(store_random_stress_total_conservation) {
    DenseStore low(16, FoldMode::TowardLow);
    DenseStore high(16, FoldMode::TowardHigh);
    XorShift64 rng(0x9e3779b9);

    std::int64_t expected = 0;
    for (int i = 0; i < 100000; ++i) {
        const int index =
            static_cast<int>(rng.next() % 401) - 200;
        low.add(index);
        high.add(index);
        ++expected;
    }

    std::int64_t low_sum = 0;
    std::int64_t high_sum = 0;
    low.for_each([&](int, std::int64_t count) { low_sum += count; });
    high.for_each([&](int, std::int64_t count) { high_sum += count; });
    low_sum += low.zero_count();
    high_sum += high.zero_count();

    CHECK(low.total_count() == expected);
    CHECK(high.total_count() == expected);
    CHECK(low_sum == expected);
    CHECK(high_sum == expected);
    CHECK(low.max_bins() == 16);
    CHECK(high.max_bins() == 16);
}

TEST_CASE(store_merge_conservation) {
    DenseStore a(32, FoldMode::TowardLow);
    DenseStore b(32, FoldMode::TowardLow);
    for (int i = -10; i < 10; ++i) {
        a.add(i, 2);
    }
    for (int i = 5; i < 25; ++i) {
        b.add(i, 3);
    }
    b.add_zero(7);

    const std::int64_t expected = a.total_count() + b.total_count();
    a.merge(b);
    CHECK(a.total_count() == expected);
    CHECK(a.zero_count() == 7);
}

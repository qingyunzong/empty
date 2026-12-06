#include <set>
#include <vector>

#include "segment_v2/row_ranges.h"
#include "test_framework.h"

using segment_v2::RowRanges;

namespace {

RowRanges make_ranges(std::vector<std::pair<uint32_t, uint32_t>> spans) {
    std::vector<RowRanges::Range> raw;
    for (auto& s : spans) {
        raw.push_back(RowRanges::Range(s.first, s.second));
    }
    return RowRanges(std::move(raw));
}

std::set<uint32_t> to_set(const RowRanges& r) {
    std::set<uint32_t> out;
    for (uint32_t row : r.to_rows()) {
        out.insert(row);
    }
    return out;
}

}  // namespace

TEST_CASE(ranges_normalize_and_merge) {
    RowRanges r = make_ranges({{10, 20}, {0, 5}, {5, 10}, {30, 40}, {35, 42}});
    CHECK_EQ(r.ranges().size(), 2u);
    CHECK_EQ(r.ranges()[0].begin, 0u);
    CHECK_EQ(r.ranges()[0].end, 20u);
    CHECK_EQ(r.ranges()[1].begin, 30u);
    CHECK_EQ(r.ranges()[1].end, 42u);
    CHECK_EQ(r.row_count(), 32u);
    CHECK(r.contains(0));
    CHECK(r.contains(19));
    CHECK(!r.contains(20));
    CHECK(r.contains(41));
    CHECK(!r.contains(42));
}

TEST_CASE(ranges_union_and_intersect) {
    RowRanges a = make_ranges({{0, 10}, {20, 30}, {40, 50}});
    RowRanges b = make_ranges({{5, 25}, {45, 60}});

    RowRanges u = a.union_with(b);
    std::set<uint32_t> expect_u;
    for (uint32_t i = 0; i < 60; ++i) {
        if ((i < 30) || (i >= 40)) {
            expect_u.insert(i);
        }
    }
    CHECK(to_set(u) == expect_u);

    RowRanges inter = a.intersect_with(b);
    std::set<uint32_t> expect_i;
    for (uint32_t i = 5; i < 10; ++i) {
        expect_i.insert(i);
    }
    for (uint32_t i = 20; i < 25; ++i) {
        expect_i.insert(i);
    }
    for (uint32_t i = 45; i < 50; ++i) {
        expect_i.insert(i);
    }
    CHECK(to_set(inter) == expect_i);
}

TEST_CASE(ranges_and_or_equivalence) {
    // A AND (B OR C) == (A AND B) OR (A AND C)
    RowRanges a = make_ranges({{0, 100}});
    RowRanges b = make_ranges({{10, 30}, {70, 90}});
    RowRanges c = make_ranges({{25, 75}});
    RowRanges lhs = a.intersect_with(b.union_with(c));
    RowRanges rhs = a.intersect_with(b).union_with(a.intersect_with(c));
    CHECK(to_set(lhs) == to_set(rhs));
}

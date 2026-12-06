#include <vector>

#include "segment_v2/predicate.h"
#include "segment_v2/zone_map.h"
#include "test_framework.h"

using namespace segment_v2;

namespace {

Predicate bin(uint32_t col, PredicateOp op, Value v) {
    return Predicate::make_binary(col, op, std::move(v));
}

ZoneMap all_null_zone() {
    ZoneMap z;
    z.add_value(Value());
    z.add_value(Value());
    return z;
}

ZoneMap mixed_zone(int64_t lo, int64_t hi, bool with_null) {
    ZoneMap z;
    if (with_null) {
        z.add_value(Value());
    }
    z.add_value(Value(lo));
    z.add_value(Value(hi));
    return z;
}

}  // namespace

TEST_CASE(zonemap_all_null_page_fast_prune) {
    ZoneMap z = all_null_zone();
    CHECK(z.is_all_null());
    CHECK(ZoneMapIndex::can_prune(
        z, bin(0, PredicateOp::EQ, Value(int64_t(1)))));
    CHECK(ZoneMapIndex::can_prune(
        z, bin(0, PredicateOp::GE, Value(int64_t(1)))));
    CHECK(ZoneMapIndex::can_prune(
        z, Predicate::make_in(0, {Value(int64_t(1)), Value(int64_t(2))})));
    CHECK(!ZoneMapIndex::can_prune(
        z, Predicate::make_null_test(0, true)));
    CHECK(ZoneMapIndex::can_prune(
        z, Predicate::make_null_test(0, false)));
}

TEST_CASE(zonemap_mixed_null_page) {
    ZoneMap z = mixed_zone(10, 20, true);
    CHECK(!z.is_all_null());
    // Range outside min/max is prunable even with nulls.
    CHECK(ZoneMapIndex::can_prune(
        z, bin(0, PredicateOp::GT, Value(int64_t(20)))));
    CHECK(ZoneMapIndex::can_prune(
        z, bin(0, PredicateOp::LT, Value(int64_t(10)))));
    // NE cannot prune a null-containing page (null -> UNKNOWN, but some
    // non-null rows might still differ).
    CHECK(!ZoneMapIndex::can_prune(
        z, bin(0, PredicateOp::NE, Value(int64_t(15)))));
    CHECK(!ZoneMapIndex::can_prune(
        z, Predicate::make_null_test(0, true)));
    CHECK(!ZoneMapIndex::can_prune(
        z, Predicate::make_null_test(0, false)));
}

TEST_CASE(zonemap_uniform_page_ne_prune) {
    ZoneMap z = mixed_zone(7, 7, false);
    CHECK(ZoneMapIndex::can_prune(
        z, bin(0, PredicateOp::NE, Value(int64_t(7)))));
    CHECK(!ZoneMapIndex::can_prune(
        z, bin(0, PredicateOp::NE, Value(int64_t(8)))));
    CHECK(!ZoneMapIndex::can_prune(
        z, bin(0, PredicateOp::EQ, Value(int64_t(7)))));
}

TEST_CASE(zonemap_dnf_and_or_pruning) {
    std::vector<ZoneMap> pages;
    pages.push_back(all_null_zone());                       // page 0
    pages.push_back(mixed_zone(0, 9, false));               // page 1
    pages.push_back(mixed_zone(10, 19, true));              // page 2
    pages.push_back(mixed_zone(100, 200, false));           // page 3
    ZoneMapIndex index(0, std::move(pages));
    CHECK_EQ(index.num_pages(), 4u);

    // col0 > 50 AND col0 < 99: page 1 ends at 9, page 2 starts at 10,
    // page 3 starts at 100 — every page fails one side of the AND.
    Conjunction conj = {
        bin(0, PredicateOp::GT, Value(int64_t(50))),
        bin(0, PredicateOp::LT, Value(int64_t(99)))};
    DNF dnf_and{conj};
    CHECK(index.page_can_prune(0, dnf_and));
    CHECK(index.page_can_prune(1, dnf_and));
    CHECK(index.page_can_prune(2, dnf_and));
    CHECK(index.page_can_prune(3, dnf_and));

    // OR: (col0 = 5) OR (col0 = 150) — page 1 and page 3 survive.
    DNF dnf_or = {
        Conjunction{bin(0, PredicateOp::EQ, Value(int64_t(5)))},
        Conjunction{bin(0, PredicateOp::EQ, Value(int64_t(150)))}};
    CHECK(index.page_can_prune(0, dnf_or));
    CHECK(!index.page_can_prune(1, dnf_or));
    CHECK(index.page_can_prune(2, dnf_or));
    CHECK(!index.page_can_prune(3, dnf_or));

    // IS NULL only reaches page 0 and page 2.
    DNF dnf_null = dnf_single(Predicate::make_null_test(0, true));
    CHECK(!index.page_can_prune(0, dnf_null));
    CHECK(index.page_can_prune(1, dnf_null));
    CHECK(!index.page_can_prune(2, dnf_null));
    CHECK(index.page_can_prune(3, dnf_null));

    // Segment-level zone spans 0..200 with nulls.
    CHECK(!index.segment_can_prune(dnf_or));
    DNF impossible = dnf_single(
        bin(0, PredicateOp::GT, Value(int64_t(1000))));
    CHECK(index.segment_can_prune(impossible));
}

TEST_CASE(zonemap_string_and_in) {
    ZoneMap z;
    z.add_value(Value(std::string("mango")));
    z.add_value(Value(std::string("pineapple")));

    CHECK(!ZoneMapIndex::can_prune(
        z, Predicate::make_in(
            0, {Value(std::string("apple")),
                Value(std::string("mango"))})));
    CHECK(ZoneMapIndex::can_prune(
        z, Predicate::make_in(
            0, {Value(std::string("apple")),
                Value(std::string("kiwi"))})));
    CHECK(ZoneMapIndex::can_prune(
        z, bin(0, PredicateOp::LT, Value(std::string("mango")))));
    CHECK(!ZoneMapIndex::can_prune(
        z, bin(0, PredicateOp::LE, Value(std::string("mango")))));
}

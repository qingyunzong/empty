#include <random>
#include <vector>

#include "segment_v2/predicate.h"
#include "segment_v2/segment.h"
#include "test_framework.h"

using namespace segment_v2;

namespace {

uint32_t rng32(std::mt19937& rng) {
    return static_cast<uint32_t>(rng());
}

Predicate pb(uint32_t col, PredicateOp op, Value v) {
    return Predicate::make_binary(col, op, std::move(v));
}

std::unique_ptr<Segment> build_mixed_segment(uint32_t page_rows = 4) {
    SegmentOptions opt;
    opt.page_rows = page_rows;
    opt.short_key.block_rows = page_rows;
    opt.short_key.max_key_bytes = 8;
    opt.short_key.varchar_field_bytes = 8;
    SegmentBuilder builder(
        {ColumnSchema{DataType::INT64, true},
         ColumnSchema{DataType::INT64, false},
         ColumnSchema{DataType::STRING, false}},
        opt);

    // 24 rows, 6 pages. Page 0 fully NULL on col1, page 2 fully NULL,
    // others mixed. Key column is dense and non-null.
    for (int64_t i = 0; i < 24; ++i) {
        Value c1;
        if (!(i >= 0 && i < 4) && !(i >= 8 && i < 12)) {
            c1 = Value(i * 10);
        }
        std::string label =
            (i % 2 == 0) ? std::string("even-") + std::to_string(i)
                         : std::string("odd-") + std::to_string(i);
        builder.append_row({Value(i), c1, Value(label)});
    }
    return builder.build();
}

}  // namespace

TEST_CASE(segment_all_null_pages_pruned) {
    auto seg = build_mixed_segment();
    ScanStats stats;
    // col1 = 150: all-NULL pages (0 and 2) and every non-matching page must
    // be eliminated, leaving exactly the single matching row.
    DNF filter = dnf_single(pb(1, PredicateOp::EQ, Value(int64_t(150))));
    RowRanges survivors = seg->scan(filter, stats);
    CHECK_EQ(stats.surviving_rows, 1u);
    CHECK(survivors.contains(15));
    CHECK(!survivors.contains(10));  // row 10 is in an all-NULL page

    // Page 0 and page 2 are all-null and pruned by the zone map.
    CHECK(stats.candidate_pages_after_zone <= 4u);

    // IS NULL keeps exactly the all-null pages.
    DNF is_null = dnf_single(Predicate::make_null_test(1, true));
    RowRanges null_rows = seg->scan(is_null, stats);
    CHECK_EQ(stats.surviving_rows, 8u);
    for (uint32_t row : null_rows.to_rows()) {
        CHECK((row < 4) || (row >= 8 && row < 12));
    }

    // IS NOT NULL excludes the all-null pages.
    DNF not_null = dnf_single(Predicate::make_null_test(1, false));
    RowRanges nn = seg->scan(not_null, stats);
    CHECK_EQ(stats.surviving_rows, 16u);
    for (uint32_t row : nn.to_rows()) {
        CHECK(!((row < 4) || (row >= 8 && row < 12)));
    }
}

TEST_CASE(segment_and_or_pruning_rates) {
    auto seg = build_mixed_segment();
    ScanStats stats;

    // Highly selective AND: key <= 7 AND col1 = 70. Only row 7 matches.
    Conjunction conj = {
        pb(0, PredicateOp::LE, Value(int64_t(7))),
        pb(1, PredicateOp::EQ, Value(int64_t(70)))};
    DNF filter_and{conj};
    RowRanges survivors = seg->scan(filter_and, stats);
    CHECK_EQ(stats.surviving_rows, 1u);
    CHECK(survivors.contains(7));
    // Short key must collapse the scan to the first page worth of rows.
    CHECK(stats.short_key_candidate_rows <= 8u);

    // OR of two selective points; DNF pruning keeps both target pages.
    DNF filter_or = {
        Conjunction{pb(0, PredicateOp::EQ, Value(int64_t(1)))},
        Conjunction{pb(0, PredicateOp::EQ, Value(int64_t(20)))}};
    RowRanges or_rows = seg->scan(filter_or, stats);
    CHECK_EQ(stats.surviving_rows, 2u);
    CHECK(or_rows.contains(1));
    CHECK(or_rows.contains(20));

    // Point lookup prunes 5 of 6 pages via zone maps: only one filter page
    // is decoded, and the short key already narrows rows to one block span.
    DNF point = dnf_single(pb(0, PredicateOp::EQ, Value(int64_t(20))));
    seg->scan(point, stats);
    CHECK_EQ(seg->num_pages(), 6u);
    CHECK_EQ(stats.candidate_pages_after_zone, 1u);
    CHECK_EQ(stats.filter_pages_loaded, 1u);
    CHECK(stats.short_key_candidate_rows <= 8u);

    // A full scan (no filter) keeps every row and performs no filter IO.
    ScanStats full_stats;
    RowRanges all_rows = seg->scan(dnf_all(), full_stats);
    CHECK_EQ(all_rows.row_count(), 24u);
    CHECK_EQ(full_stats.filter_pages_loaded, 0u);
    CHECK_EQ(full_stats.candidate_pages_after_zone, seg->num_pages());
}

TEST_CASE(segment_late_materialization_page_savings) {
    auto seg = build_mixed_segment();
    ScanStats stats;

    DNF filter = dnf_single(pb(0, PredicateOp::EQ, Value(int64_t(20))));
    auto projected = seg->scan_and_materialize(filter, {2}, stats);
    CHECK_EQ(projected.size(), 1u);
    CHECK(std::get<std::string>(projected[0][0]) == std::string("even-20"));

    // Only one projection page should be decoded for the single survivor.
    CHECK_EQ(stats.projection_pages_loaded, 1u);

    // Contrast: projecting the full segment requires every page.
    auto all_proj =
        seg->scan_and_materialize(dnf_all(), {1, 2}, stats);
    CHECK_EQ(all_proj.size(), 24u);
    CHECK_EQ(stats.projection_pages_loaded, 2u * seg->num_pages());
}

TEST_CASE(segment_segment_zone_whole_prune) {
    auto seg = build_mixed_segment();
    ScanStats stats;
    DNF impossible = dnf_single(
        pb(1, PredicateOp::GT, Value(int64_t(100000))));
    RowRanges survivors = seg->scan(impossible, stats);
    CHECK(survivors.empty());
    CHECK(stats.segment_zone_pruned);
    CHECK_EQ(stats.short_key_candidate_rows, 0u);
}

TEST_CASE(segment_ordinal_index_mapping) {
    auto seg = build_mixed_segment(3);
    const OrdinalIndex& oi = seg->ordinal_index();
    CHECK_EQ(oi.num_pages(), 8u);
    CHECK_EQ(oi.page_of_row(0), 0u);
    CHECK_EQ(oi.page_of_row(2), 0u);
    CHECK_EQ(oi.page_of_row(3), 1u);
    CHECK_EQ(oi.page_of_row(23), 7u);

    RowRanges rr = RowRanges::single(2, 8);
    std::vector<uint32_t> pages = oi.pages_for_ranges(rr);
    CHECK(pages == (std::vector<uint32_t>{0, 1, 2}));
}

TEST_CASE(segment_full_scan_zero_false_negative) {
    std::mt19937 rng(424242);
    SegmentOptions opt;
    opt.page_rows = 11;
    opt.short_key.block_rows = 11;
    opt.short_key.max_key_bytes = 10;
    opt.short_key.varchar_field_bytes = 6;
    SegmentBuilder builder(
        {ColumnSchema{DataType::INT64, true},
         ColumnSchema{DataType::DOUBLE, false},
         ColumnSchema{DataType::STRING, false}},
        opt);

    constexpr uint32_t kRows = 200;
    std::vector<std::vector<Value>> truth;
    int64_t key = 0;
    for (uint32_t i = 0; i < kRows; ++i) {
        key += static_cast<int64_t>(rng32(rng) % 4);
        Value dval;
        if (rng32(rng) % 5 != 0) {
            dval = Value(static_cast<double>(rng32(rng) % 1000) / 3.0);
        }
        std::string s;
        uint32_t len = 1 + (rng32(rng) % 12);
        for (uint32_t j = 0; j < len; ++j) {
            s.push_back(static_cast<char>('a' + (rng32(rng) % 5)));
        }
        std::vector<Value> row = {Value(key), dval, Value(s)};
        builder.append_row(row);
        truth.push_back(std::move(row));
    }
    auto seg = builder.build();

    for (uint32_t trial = 0; trial < 200; ++trial) {
        DNF dnf;
        uint32_t groups = 1 + (rng32(rng) % 3);
        for (uint32_t g = 0; g < groups; ++g) {
            Conjunction conj;
            uint32_t preds = 1 + (rng32(rng) % 3);
            for (uint32_t k = 0; k < preds; ++k) {
                uint32_t col = rng32(rng) % 3;
                PredicateOp op = static_cast<PredicateOp>(
                    rng32(rng) %
                    static_cast<uint32_t>(PredicateOp::IS_NOT_NULL));
                if (col == 0) {
                    int64_t v = static_cast<int64_t>(rng32(rng) % 300);
                    if (op == PredicateOp::IN) {
                        conj.push_back(Predicate::make_in(
                            0, {Value(int64_t(rng32(rng) % 300)),
                                Value(int64_t(rng32(rng) % 300))}));
                    } else if (op == PredicateOp::IS_NULL) {
                        conj.push_back(Predicate::make_null_test(0, true));
                    } else if (op == PredicateOp::IS_NOT_NULL) {
                        conj.push_back(Predicate::make_null_test(0, false));
                    } else {
                        conj.push_back(pb(0, op, Value(v)));
                    }
                } else if (col == 1) {
                    if (op == PredicateOp::IS_NULL) {
                        conj.push_back(Predicate::make_null_test(1, true));
                    } else if (op == PredicateOp::IS_NOT_NULL) {
                        conj.push_back(Predicate::make_null_test(1, false));
                    } else {
                        double v = static_cast<double>(rng32(rng) % 1000) / 3.0;
                        if (op == PredicateOp::IN) {
                            conj.push_back(Predicate::make_in(
                                1, {Value(v), Value(v + 1.0)}));
                        } else {
                            conj.push_back(pb(1, op, Value(v)));
                        }
                    }
                } else {
                    std::string s;
                    uint32_t len = 1 + (rng32(rng) % 6);
                    for (uint32_t j = 0; j < len; ++j) {
                        s.push_back(static_cast<char>('a' + (rng32(rng) % 5)));
                    }
                    if (op == PredicateOp::IS_NULL) {
                        conj.push_back(Predicate::make_null_test(2, true));
                    } else if (op == PredicateOp::IS_NOT_NULL) {
                        conj.push_back(Predicate::make_null_test(2, false));
                    } else if (op == PredicateOp::IN) {
                        conj.push_back(Predicate::make_in(
                            2, {Value(s), Value(std::string("zzz"))}));
                    } else {
                        conj.push_back(pb(2, op, Value(s)));
                    }
                }
            }
            dnf.push_back(std::move(conj));
        }

        ScanStats stats;
        RowRanges survivors = seg->scan(dnf, stats);
        for (uint32_t row = 0; row < kRows; ++row) {
            bool exact = eval_dnf(dnf, truth[row]);
            if (exact) {
                CHECK(survivors.contains(row));
            }
        }
        // Every surviving row must equal the brute-force result set exactly.
        uint32_t exact_count = 0;
        for (uint32_t row = 0; row < kRows; ++row) {
            if (eval_dnf(dnf, truth[row])) {
                ++exact_count;
            }
        }
        CHECK_EQ(stats.surviving_rows, exact_count);
    }
}

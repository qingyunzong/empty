#include <algorithm>
#include <random>
#include <string>
#include <vector>

#include "segment_v2/predicate.h"
#include "segment_v2/short_key_index.h"
#include "test_framework.h"

using namespace segment_v2;

namespace {

std::string repeat(char c, uint32_t n) {
    return std::string(n, c);
}

// Brute-force key predicate evaluation on full (untruncated) tuples.
bool tuple_matches(const std::vector<Value>& tuple, const DNF& dnf) {
    if (dnf.empty()) {
        return true;
    }
    for (const Conjunction& conj : dnf) {
        bool ok = true;
        for (const Predicate& p : conj) {
            if (p.column >= tuple.size()) {
                ok = false;
                break;
            }
            if (!eval_predicate(p, tuple[p.column])) {
                ok = false;
                break;
            }
        }
        if (ok) {
            return true;
        }
    }
    return false;
}

void assert_no_false_negative(const ShortKeyIndex& idx,
                              const std::vector<std::vector<Value>>& rows,
                              const DNF& dnf) {
    RowRanges rr = idx.locate(dnf);
    for (uint32_t row = 0; row < rows.size(); ++row) {
        if (tuple_matches(rows[row], dnf)) {
            if (!rr.contains(row)) {
                throw std::runtime_error(
                    "false negative at row " + std::to_string(row));
            }
        }
    }
}

ShortKeyIndex build_index(const std::vector<std::vector<Value>>& rows,
                          std::vector<DataType> types,
                          ShortKeyOptions opt) {
    ShortKeyIndex idx(types, opt);
    for (uint32_t i = 0; i < rows.size(); i += opt.block_rows) {
        idx.append_block_key(rows[i]);
    }
    idx.finish(static_cast<uint32_t>(rows.size()));
    return idx;
}

}  // namespace

TEST_CASE(shortkey_truncated_compare_prefix_tie) {
    // Stored truncated key is a strict prefix of the bound: treated as equal.
    CHECK_EQ(ShortKeyIndex::truncated_compare("abc", "abcdef"), 0);
    CHECK_EQ(ShortKeyIndex::truncated_compare("abcdef", "abc"), 0);
    CHECK(ShortKeyIndex::truncated_compare("abd", "abcdef") > 0);
    CHECK(ShortKeyIndex::truncated_compare("abb", "abcdef") < 0);
    CHECK_EQ(ShortKeyIndex::truncated_compare("abc", "abc"), 0);
}

TEST_CASE(shortkey_varchar_36_upper_bias_boundary) {
    // Block size 4, every short key truncated to its first 5 bytes.
    ShortKeyOptions opt;
    opt.block_rows = 4;
    opt.max_key_bytes = 5;
    opt.varchar_field_bytes = 5;

    std::vector<std::string> data = {
        "apple",       "apples",     "applet",     "application",
        "banana",      "band",       "banner",     "candid",
        "cat",         "category",   "zzz" + repeat('z', 20),
        "zzz" + repeat('z', 21)};
    std::vector<std::vector<Value>> rows;
    for (const std::string& s : data) {
        rows.push_back({Value(s)});
    }
    ShortKeyIndex idx =
        build_index(rows, {DataType::STRING}, opt);
    CHECK_EQ(idx.num_blocks(), 3u);

    // Equality on a long string whose 5-byte prefix equals a block key:
    // both "apple*" and "appli*" blocks must remain candidates.
    DNF eq_applet = dnf_single(Predicate::make_binary(
        0, PredicateOp::EQ, Value(std::string("applet"))));
    RowRanges rr = idx.locate(eq_applet);
    CHECK(rr.contains(2));   // the real match
    CHECK(rr.contains(3));   // block boundary page with same truncated prefix
    assert_no_false_negative(idx, rows, eq_applet);

    // Upper bound at the exact truncation length: the "upper bias" case.
    DNF le_apple = dnf_single(Predicate::make_binary(
        0, PredicateOp::LE, Value(std::string("apple"))));
    assert_no_false_negative(idx, rows, le_apple);
    RowRanges rr2 = idx.locate(le_apple);
    CHECK(rr2.contains(0));

    // Range straddling the truncation boundary on both sides.
    Conjunction range;
    range.push_back(Predicate::make_binary(
        0, PredicateOp::GE, Value(std::string("app"))));
    range.push_back(Predicate::make_binary(
        0, PredicateOp::LT, Value(std::string("band"))));
    DNF dnf_range{range};
    assert_no_false_negative(idx, rows, dnf_range);

    // IN list whose points live in different truncated blocks.
    DNF dnf_in = dnf_single(Predicate::make_in(
        0, {Value(std::string("banner")),
            Value(std::string("category")),
            Value(std::string("applet"))}));
    assert_no_false_negative(idx, rows, dnf_in);
    RowRanges rr3 = idx.locate(dnf_in);
    CHECK(rr3.contains(6));   // banner
    CHECK(rr3.contains(9));   // category
    CHECK(rr3.contains(2));   // applet
}

TEST_CASE(shortkey_long_string_walkback_no_false_negative) {
    ShortKeyOptions opt;
    opt.block_rows = 2;
    opt.max_key_bytes = 4;
    opt.varchar_field_bytes = 4;

    // Two blocks whose truncated keys are strict prefixes of later keys.
    std::vector<std::string> data = {"aaaa", "aaaaaaaa",
                                     "aaaaaaaab", "aaaaaaaac"};
    std::vector<std::vector<Value>> rows;
    for (const std::string& s : data) {
        rows.push_back({Value(s)});
    }
    ShortKeyIndex idx = build_index(rows, {DataType::STRING}, opt);

    DNF dnf = dnf_single(Predicate::make_binary(
        0, PredicateOp::EQ, Value(std::string("aaaaaaaab"))));
    RowRanges rr = idx.locate(dnf);
    // Walk-back must keep block 0 even though its key is a prefix.
    CHECK(rr.contains(0));
    CHECK(rr.contains(2));
    assert_no_false_negative(idx, rows, dnf);
}

TEST_CASE(shortkey_composite_int_string_truncation) {
    ShortKeyOptions opt;
    opt.block_rows = 3;
    opt.max_key_bytes = 12;   // full int64 + 4 string bytes
    opt.varchar_field_bytes = 4;

    std::vector<std::vector<Value>> rows = {
        {int64_t(1), std::string("alpha")},
        {int64_t(1), std::string("alphabet")},
        {int64_t(1), std::string("alpaca")},
        {int64_t(2), std::string("alpha")},
        {int64_t(2), std::string("beta")},
        {int64_t(2), std::string("gamma")},
        {int64_t(3), std::string("delta")},
    };
    ShortKeyIndex idx =
        build_index(rows, {DataType::INT64, DataType::STRING}, opt);
    CHECK_EQ(idx.num_blocks(), 3u);

    Conjunction conj;
    conj.push_back(Predicate::make_binary(
        0, PredicateOp::EQ, Value(int64_t(1))));
    conj.push_back(Predicate::make_binary(
        1, PredicateOp::EQ, Value(std::string("alphabet"))));
    DNF dnf{conj};
    RowRanges rr = idx.locate(dnf);
    assert_no_false_negative(idx, rows, dnf);
    CHECK(rr.contains(1));

    // Prefix constraint only on the leading int column.
    DNF dnf2 = dnf_single(Predicate::make_binary(
        0, PredicateOp::GE, Value(int64_t(2))));
    assert_no_false_negative(idx, rows, dnf2);
    RowRanges rr2 = idx.locate(dnf2);
    // Sparse-index backoff conservatively keeps the preceding block, but the
    // final block must always be a candidate.
    CHECK(rr2.contains(6));
}

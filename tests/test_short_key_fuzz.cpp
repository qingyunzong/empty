#include <random>
#include <string>
#include <vector>

#include "segment_v2/predicate.h"
#include "segment_v2/short_key_index.h"
#include "test_framework.h"

using namespace segment_v2;

namespace {

uint32_t rng32(std::mt19937& rng) {
    return static_cast<uint32_t>(rng());
}

std::string random_string(std::mt19937& rng, uint32_t max_len) {
    static const char alphabet[] = "ab";
    uint32_t len = 1 + (rng32(rng) % max_len);
    std::string s;
    s.reserve(len);
    for (uint32_t i = 0; i < len; ++i) {
        s.push_back(alphabet[rng32(rng) % 2]);
    }
    return s;
}

DNF random_dnf_int_string(std::mt19937& rng, int64_t int_span) {
    uint32_t groups = 1 + (rng32(rng) % 3);
    DNF dnf;
    for (uint32_t g = 0; g < groups; ++g) {
        Conjunction conj;
        uint32_t preds = 1 + (rng32(rng) % 3);
        for (uint32_t k = 0; k < preds; ++k) {
            uint32_t col = rng32(rng) % 2;
            PredicateOp op =
                static_cast<PredicateOp>(rng32(rng) %
                                         static_cast<uint32_t>(
                                             PredicateOp::IS_NOT_NULL));
            if (col == 0) {
                int64_t v =
                    static_cast<int64_t>(rng32(rng) %
                                         static_cast<uint32_t>(int_span * 2)) -
                    int_span;
                if (op == PredicateOp::IN) {
                    std::vector<Value> vals;
                    for (uint32_t i = 0; i < 1 + (rng32(rng) % 3); ++i) {
                        Value point(static_cast<int64_t>(rng32(rng) % 20));
                        vals.push_back(point);
                    }
                    conj.push_back(Predicate::make_in(0, std::move(vals)));
                } else if (op == PredicateOp::IS_NULL ||
                           op == PredicateOp::IS_NOT_NULL) {
                    conj.push_back(Predicate::make_null_test(0, true));
                } else {
                    conj.push_back(Predicate::make_binary(0, op, Value(v)));
                }
            } else {
                if (op == PredicateOp::IS_NULL) {
                    conj.push_back(Predicate::make_null_test(1, true));
                } else if (op == PredicateOp::IS_NOT_NULL) {
                    conj.push_back(Predicate::make_null_test(1, false));
                } else {
                    std::string s = random_string(rng, 8);
                    if (op == PredicateOp::IN) {
                        std::vector<Value> vals;
                        for (uint32_t i = 0; i < 1 + (rng32(rng) % 3); ++i) {
                            Value point(random_string(rng, 8));
                            vals.push_back(point);
                        }
                        conj.push_back(Predicate::make_in(1, std::move(vals)));
                    } else {
                        conj.push_back(
                            Predicate::make_binary(1, op, Value(s)));
                    }
                }
            }
        }
        dnf.push_back(std::move(conj));
    }
    return dnf;
}

}  // namespace

TEST_CASE(shortkey_fuzz_zero_false_negative) {
    std::mt19937 rng(20261207);
    constexpr uint32_t kRows = 500;
    constexpr uint32_t kBlock = 7;
    constexpr uint32_t kMaxKey = 10;
    constexpr uint32_t kFieldBytes = 6;

    std::vector<std::vector<Value>> rows;
    rows.reserve(kRows);
    int64_t key = 0;
    for (uint32_t i = 0; i < kRows; ++i) {
        if (rng32(rng) % 3 != 0) {
            key += static_cast<int64_t>(rng32(rng) % 3);
        }
        rows.push_back({Value(key), Value(random_string(rng, 10))});
    }
    // Rows must be sorted by the composite key; sort a copy of indices.
    std::vector<uint32_t> order(kRows);
    for (uint32_t i = 0; i < kRows; ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        int c = compare_values(rows[a][0], rows[b][0]);
        if (c != 0) {
            return c < 0;
        }
        return compare_values(rows[a][1], rows[b][1]) < 0;
    });
    std::vector<std::vector<Value>> sorted_rows;
    sorted_rows.reserve(kRows);
    for (uint32_t idx : order) {
        sorted_rows.push_back(rows[idx]);
    }

    ShortKeyOptions opt;
    opt.block_rows = kBlock;
    opt.max_key_bytes = kMaxKey;
    opt.varchar_field_bytes = kFieldBytes;
    ShortKeyIndex idx({DataType::INT64, DataType::STRING}, opt);
    for (uint32_t i = 0; i < kRows; i += kBlock) {
        idx.append_block_key(sorted_rows[i]);
    }
    idx.finish(kRows);

    uint64_t total_matches = 0;
    for (uint32_t trial = 0; trial < 400; ++trial) {
        DNF dnf = random_dnf_int_string(rng, 30);
        RowRanges rr = idx.locate(dnf);
        for (uint32_t row = 0; row < kRows; ++row) {
            bool exact = eval_dnf(dnf, sorted_rows[row]);
            if (exact) {
                ++total_matches;
                CHECK(rr.contains(row));
            }
        }
    }
    CHECK(total_matches > 0);
}

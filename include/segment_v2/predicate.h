// Segment V2 embedded indexing library — predicates and disjunctive normal form.
#pragma once

#include <stdexcept>
#include <string>
#include <vector>

#include "segment_v2/value.h"

namespace segment_v2 {

enum class PredicateOp : uint8_t {
    EQ = 0,
    NE,
    LT,
    LE,
    GT,
    GE,
    IN,
    IS_NULL,
    IS_NOT_NULL,
};

inline const char* op_name(PredicateOp op) {
    switch (op) {
    case PredicateOp::EQ:
        return "=";
    case PredicateOp::NE:
        return "!=";
    case PredicateOp::LT:
        return "<";
    case PredicateOp::LE:
        return "<=";
    case PredicateOp::GT:
        return ">";
    case PredicateOp::GE:
        return ">=";
    case PredicateOp::IN:
        return "IN";
    case PredicateOp::IS_NULL:
        return "IS NULL";
    case PredicateOp::IS_NOT_NULL:
        return "IS NOT NULL";
    }
    return "?";
}

struct Predicate {
    uint32_t column = 0;
    PredicateOp op = PredicateOp::EQ;
    std::vector<Value> operands;  // single value for binary ops, list for IN, empty for NULL tests

    Predicate() = default;
    Predicate(uint32_t col, PredicateOp o, std::vector<Value> vals = {})
        : column(col), op(o), operands(std::move(vals)) {}

    static Predicate make_binary(uint32_t col, PredicateOp o, Value v) {
        Predicate p;
        p.column = col;
        p.op = o;
        p.operands.push_back(std::move(v));
        return p;
    }

    static Predicate make_in(uint32_t col, std::vector<Value> vals) {
        if (vals.empty()) {
            throw std::invalid_argument("IN predicate requires at least one operand");
        }
        return Predicate(col, PredicateOp::IN, std::move(vals));
    }

    static Predicate make_null_test(uint32_t col, bool is_null) {
        return Predicate(col, is_null ? PredicateOp::IS_NULL : PredicateOp::IS_NOT_NULL);
    }
};

// A Conjunction is an AND group of predicates.
using Conjunction = std::vector<Predicate>;

// DNF: OR of AND groups, i.e. C0 OR C1 OR ... ; each Ci is AND of predicates.
using DNF = std::vector<Conjunction>;

// SQL-style evaluation against a single row. NULL semantics:
// any NULL involved in a comparison yields UNKNOWN (false here); only the
// explicit IS NULL / IS NOT NULL tests inspect nullability.
inline bool eval_predicate(const Predicate& pred, const Value& v) {
    if (pred.op == PredicateOp::IS_NULL) {
        return value_is_null(v);
    }
    if (pred.op == PredicateOp::IS_NOT_NULL) {
        return !value_is_null(v);
    }
    if (value_is_null(v)) {
        return false;
    }
    switch (pred.op) {
    case PredicateOp::EQ:
        return compare_values(v, pred.operands[0]) == 0;
    case PredicateOp::NE:
        return compare_values(v, pred.operands[0]) != 0;
    case PredicateOp::LT:
        return compare_values(v, pred.operands[0]) < 0;
    case PredicateOp::LE:
        return compare_values(v, pred.operands[0]) <= 0;
    case PredicateOp::GT:
        return compare_values(v, pred.operands[0]) > 0;
    case PredicateOp::GE:
        return compare_values(v, pred.operands[0]) >= 0;
    case PredicateOp::IN:
        for (const Value& cand : pred.operands) {
            if (!value_is_null(cand) && compare_values(v, cand) == 0) {
                return true;
            }
        }
        return false;
    case PredicateOp::IS_NULL:
    case PredicateOp::IS_NOT_NULL:
        break;
    }
    throw std::logic_error(std::string("unhandled predicate op ") + op_name(pred.op));
}

inline bool eval_conjunction(const Conjunction& conj,
                             const std::vector<Value>& row) {
    for (const Predicate& pred : conj) {
        if (pred.column >= row.size()) {
            throw std::out_of_range("predicate column index out of range");
        }
        if (!eval_predicate(pred, row[pred.column])) {
            return false;
        }
    }
    return true;
}

// Empty DNF means no filter (full scan).
inline bool eval_dnf(const DNF& dnf, const std::vector<Value>& row) {
    if (dnf.empty()) {
        return true;
    }
    for (const Conjunction& conj : dnf) {
        if (eval_conjunction(conj, row)) {
            return true;
        }
    }
    return false;
}

// Convenience builders for the common single-predicate and AND cases.
inline DNF dnf_all() {
    return DNF{};
}

inline DNF dnf_single(Predicate p) {
    return DNF{Conjunction{std::move(p)}};
}

inline DNF dnf_and(std::vector<Predicate> preds) {
    return DNF{Conjunction{std::move(preds)}};
}

}  // namespace segment_v2

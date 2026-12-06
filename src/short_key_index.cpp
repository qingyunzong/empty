#include "segment_v2/short_key_index.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace segment_v2 {

namespace {

void append_big_endian(std::string& out, uint64_t value, uint32_t budget) {
    uint8_t bytes[sizeof(uint64_t)];
    for (size_t i = 0; i < sizeof(uint64_t); ++i) {
        size_t shift = (sizeof(uint64_t) - 1 - i) * 8U;
        bytes[i] = static_cast<uint8_t>((value >> shift) & 0xFFU);
    }
    size_t avail = static_cast<size_t>(budget) - out.size();
    size_t take = std::min(avail, sizeof(uint64_t));
    out.append(reinterpret_cast<const char*>(bytes), take);
}

std::string encode_numeric(DataType t, const Value& v) {
    if (t == DataType::INT64) {
        return ShortKeyIndex::encode_int64(std::get<int64_t>(v));
    }
    return ShortKeyIndex::encode_double(std::get<double>(v));
}

void append_numeric(std::string& out, DataType t, const Value& v,
                    uint32_t budget) {
    std::string bytes = encode_numeric(t, v);
    size_t avail = static_cast<size_t>(budget) - out.size();
    size_t take = std::min(avail, bytes.size());
    out.append(bytes.data(), take);
}

}  // namespace

ShortKeyIndex::ShortKeyIndex(std::vector<DataType> key_column_types,
                             ShortKeyOptions options)
    : key_column_types_(std::move(key_column_types)), options_(options) {
    if (key_column_types_.empty()) {
        throw std::invalid_argument("short key index needs at least one key column");
    }
    if (options_.block_rows == 0 || options_.max_key_bytes == 0 ||
        options_.varchar_field_bytes == 0) {
        throw std::invalid_argument("short key options must be non-zero");
    }
    for (size_t i = 0; i < key_column_types_.size(); ++i) {
        DataType t = key_column_types_[i];
        if (t == DataType::STRING && i + 1 != key_column_types_.size()) {
            throw std::invalid_argument(
                "STRING short key column must be the last key column");
        }
        if (t != DataType::INT64 && t != DataType::DOUBLE &&
            t != DataType::STRING) {
            throw std::invalid_argument("unsupported short key column type");
        }
    }
}

std::string ShortKeyIndex::encode_int64(int64_t v) {
    uint64_t u = static_cast<uint64_t>(v) ^ (1ULL << 63);
    std::string out;
    append_big_endian(out, u, 8);
    return out;
}

std::string ShortKeyIndex::encode_double(double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    if ((bits & (1ULL << 63)) != 0) {
        bits = ~bits;
    } else {
        bits ^= (1ULL << 63);
    }
    std::string out;
    append_big_endian(out, bits, 8);
    return out;
}

std::string ShortKeyIndex::encode_tuple(
    const std::vector<Value>& key_values) const {
    if (key_values.size() != key_column_types_.size()) {
        throw std::invalid_argument("key tuple arity mismatch");
    }
    std::string out;
    for (size_t i = 0; i < key_column_types_.size(); ++i) {
        if (out.size() >= options_.max_key_bytes) {
            break;
        }
        const Value& v = key_values[i];
        if (value_is_null(v)) {
            throw std::invalid_argument("key columns must not be NULL");
        }
        if (value_type(v) != key_column_types_[i]) {
            throw std::invalid_argument("key value type mismatch at column " +
                                        std::to_string(i));
        }
        if (key_column_types_[i] == DataType::STRING) {
            std::string field = std::get<std::string>(v);
            if (field.size() > options_.varchar_field_bytes) {
                // Field-level truncation; the key terminates at this field.
                field.resize(options_.varchar_field_bytes);
            }
            size_t avail =
                static_cast<size_t>(options_.max_key_bytes) - out.size();
            out.append(field.data(), std::min(avail, field.size()));
            break;
        }
        append_numeric(out, key_column_types_[i], v, options_.max_key_bytes);
    }
    return out;
}

void ShortKeyIndex::append_block_key(const std::vector<Value>& row) {
    if (finished_) {
        throw std::logic_error("short key index already finished");
    }
    std::vector<Value> key_values(
        row.begin(),
        row.begin() + static_cast<ptrdiff_t>(key_column_types_.size()));
    std::string encoded = encode_tuple(key_values);
    if (!block_keys_.empty() && encoded < block_keys_.back()) {
        throw std::invalid_argument(
            "block keys must be appended in non-decreasing order");
    }
    block_keys_.push_back(std::move(encoded));
}

void ShortKeyIndex::finish(uint32_t total_rows) {
    if (finished_) {
        throw std::logic_error("short key index already finished");
    }
    uint32_t expected =
        total_rows == 0 ? 0U
                        : (total_rows - 1) / options_.block_rows + 1U;
    if (static_cast<uint32_t>(block_keys_.size()) != expected) {
        throw std::invalid_argument(
            "number of block keys does not match total_rows / block_rows");
    }
    total_rows_ = total_rows;
    finished_ = true;
}

int ShortKeyIndex::truncated_compare(const std::string& stored_key,
                                     const std::string& bound) {
    size_t common = std::min(stored_key.size(), bound.size());
    int r = std::memcmp(stored_key.data(), bound.data(), common);
    if (r != 0) {
        return r;
    }
    // Prefix tie: a truncated key ending inside the bound cannot decide the
    // ordering, so it is deliberately treated as equal. This is the property
    // that makes truncated prefixes unable to produce false negatives.
    return 0;
}

std::string ShortKeyIndex::encode_lower_bound(
    const std::vector<const Value*>& bound_values) const {
    if (bound_values.size() != key_column_types_.size()) {
        throw std::invalid_argument("bound arity mismatch");
    }
    std::string out;
    for (size_t i = 0; i < key_column_types_.size(); ++i) {
        if (out.size() >= options_.max_key_bytes) {
            break;
        }
        const Value* v = bound_values[i];
        if (v == nullptr) {
            if (key_column_types_[i] == DataType::STRING) {
                // Unconstrained trailing string: fill with the minimum byte
                // to the budget so the bound stays a valid lower prefix.
                size_t avail =
                    static_cast<size_t>(options_.max_key_bytes) - out.size();
                out.append(avail, '\0');
                break;
            }
            size_t avail =
                static_cast<size_t>(options_.max_key_bytes) - out.size();
            out.append(std::min(avail, sizeof(uint64_t)), '\0');
            if (avail < sizeof(uint64_t)) {
                break;
            }
            continue;
        }
        if (value_is_null(*v) || value_type(*v) != key_column_types_[i]) {
            throw std::invalid_argument("invalid lower bound value");
        }
        if (key_column_types_[i] == DataType::STRING) {
            std::string field = std::get<std::string>(*v);
            if (field.size() > options_.varchar_field_bytes) {
                field.resize(options_.varchar_field_bytes);
            }
            size_t avail =
                static_cast<size_t>(options_.max_key_bytes) - out.size();
            out.append(field.data(), std::min(avail, field.size()));
            break;
        }
        append_numeric(out, key_column_types_[i], *v, options_.max_key_bytes);
    }
    return out;
}

std::string ShortKeyIndex::encode_upper_bound(
    const std::vector<const Value*>& bound_values) const {
    if (bound_values.size() != key_column_types_.size()) {
        throw std::invalid_argument("bound arity mismatch");
    }
    std::string out;
    const char ff = static_cast<char>(static_cast<unsigned char>(0xFF));
    for (size_t i = 0; i < key_column_types_.size(); ++i) {
        if (out.size() >= options_.max_key_bytes) {
            break;
        }
        const Value* v = bound_values[i];
        if (v == nullptr) {
            if (key_column_types_[i] == DataType::STRING) {
                // Unconstrained trailing string: fill with 0xFF to the
                // budget so no real key can sort above this upper bound.
                size_t avail =
                    static_cast<size_t>(options_.max_key_bytes) - out.size();
                out.append(avail, ff);
                break;
            }
            size_t avail =
                static_cast<size_t>(options_.max_key_bytes) - out.size();
            out.append(std::min(avail, sizeof(uint64_t)), ff);
            if (avail < sizeof(uint64_t)) {
                break;
            }
            continue;
        }
        if (value_is_null(*v) || value_type(*v) != key_column_types_[i]) {
            throw std::invalid_argument("invalid upper bound value");
        }
        if (key_column_types_[i] == DataType::STRING) {
            std::string field = std::get<std::string>(*v);
            if (field.size() > options_.varchar_field_bytes) {
                field.resize(options_.varchar_field_bytes);
            }
            size_t avail =
                static_cast<size_t>(options_.max_key_bytes) - out.size();
            out.append(field.data(), std::min(avail, field.size()));
            break;
        }
        append_numeric(out, key_column_types_[i], *v, options_.max_key_bytes);
    }
    return out;
}

RowRanges ShortKeyIndex::locate_encoded(const std::string& lower,
                                        const std::string& upper) const {
    if (!finished_ || total_rows_ == 0) {
        return RowRanges::none();
    }
    auto lex_less = [](const std::string& a, const std::string& b) {
        return a < b;
    };

    size_t first = 0;
    if (!lower.empty()) {
        // Standard lower bound over sampled block keys.
        first = static_cast<size_t>(
            std::lower_bound(block_keys_.begin(), block_keys_.end(), lower,
                             lex_less) -
            block_keys_.begin());
        // Walk back over preceding blocks whose truncated key is a strict
        // prefix of the search bound: their true ordering is undecidable, so
        // any of them may contain rows >= lower.
        while (first > 0) {
            const std::string& prev = block_keys_[first - 1];
            if (truncated_compare(prev, lower) == 0 &&
                prev.size() < lower.size()) {
                --first;
            } else {
                break;
            }
        }
        // Generic sparse-index backoff: the last block whose sampled key is
        // strictly below the bound may still straddle the bound, because only
        // its first row is sampled.
        if (first > 0) {
            --first;
        }
    }

    size_t after_last = block_keys_.size();
    if (!upper.empty()) {
        // First block whose sampled key is strictly beyond the upper bound.
        // Truncation can only shorten a key, so a sampled key beyond the bound
        // guarantees the whole block is beyond it; no walk-forward is needed.
        after_last = static_cast<size_t>(
            std::upper_bound(block_keys_.begin(), block_keys_.end(), upper,
                             lex_less) -
            block_keys_.begin());
    }

    if (first >= after_last) {
        return RowRanges::none();
    }
    uint32_t begin_row =
        static_cast<uint32_t>(first) * options_.block_rows;
    uint32_t end_row = std::min(
        static_cast<uint32_t>(after_last) * options_.block_rows, total_rows_);
    return RowRanges::single(begin_row, end_row);
}

RowRanges ShortKeyIndex::locate_conjunction(
    const Conjunction& conj) const {
    size_t keys = key_column_types_.size();
    std::vector<const Value*> lo(keys, nullptr);
    std::vector<const Value*> hi(keys, nullptr);

    for (const Predicate& pred : conj) {
        if (pred.column >= keys) {
            continue;  // non-key column: cannot narrow the sorted span
        }
        DataType t = key_column_types_[pred.column];
        if (pred.op == PredicateOp::IS_NULL) {
            return RowRanges::none();  // key columns are declared NOT NULL
        }
        if (pred.op == PredicateOp::NE ||
            pred.op == PredicateOp::IS_NOT_NULL) {
            continue;
        }
        if (pred.op == PredicateOp::IN) {
            // Conservative min/max fallback; locate() expands IN into EQs.
            const Value* mn = nullptr;
            const Value* mx = nullptr;
            for (const Value& v : pred.operands) {
                if (value_is_null(v) || value_type(v) != t) {
                    throw std::invalid_argument("IN value type mismatch");
                }
                if (mn == nullptr || compare_values(v, *mn) < 0) {
                    mn = &v;
                }
                if (mx == nullptr || compare_values(v, *mx) > 0) {
                    mx = &v;
                }
            }
            if (lo[pred.column] == nullptr ||
                compare_values(*mn, *lo[pred.column]) > 0) {
                lo[pred.column] = mn;
            }
            if (hi[pred.column] == nullptr ||
                compare_values(*mx, *hi[pred.column]) < 0) {
                hi[pred.column] = mx;
            }
            continue;
        }

        const Value& v = pred.operands[0];
        if (value_is_null(v) || value_type(v) != t) {
            throw std::invalid_argument("predicate value type mismatch");
        }
        if (pred.op == PredicateOp::EQ || pred.op == PredicateOp::GE ||
            pred.op == PredicateOp::GT) {
            if (lo[pred.column] == nullptr ||
                compare_values(v, *lo[pred.column]) > 0) {
                lo[pred.column] = &pred.operands[0];
            }
        }
        if (pred.op == PredicateOp::EQ || pred.op == PredicateOp::LE ||
            pred.op == PredicateOp::LT) {
            if (hi[pred.column] == nullptr ||
                compare_values(v, *hi[pred.column]) < 0) {
                hi[pred.column] = &pred.operands[0];
            }
        }
    }

    return locate_encoded(encode_lower_bound(lo), encode_upper_bound(hi));
}

RowRanges ShortKeyIndex::locate(const DNF& dnf) const {
    if (!finished_ || total_rows_ == 0) {
        return RowRanges::none();
    }
    if (dnf.empty()) {
        return RowRanges::all(total_rows_);
    }
    RowRanges unioned = RowRanges::none();
    for (const Conjunction& conj : dnf) {
        // Expand IN on key columns into OR-of-EQ conjunctions so each point
        // gets its own tight [lower, upper] span. All non-IN predicates are
        // preserved verbatim in every expanded conjunction.
        std::vector<Conjunction> work(1);
        for (const Predicate& pred : conj) {
            bool key_in = pred.column < key_column_types_.size() &&
                          pred.op == PredicateOp::IN;
            if (!key_in) {
                for (Conjunction& c : work) {
                    c.push_back(pred);
                }
                continue;
            }
            std::vector<Conjunction> next;
            next.reserve(work.size() * pred.operands.size());
            for (const Conjunction& base : work) {
                for (const Value& point : pred.operands) {
                    Conjunction branch = base;
                    branch.push_back(Predicate::make_binary(
                        pred.column, PredicateOp::EQ, point));
                    next.push_back(std::move(branch));
                }
            }
            work = std::move(next);
        }
        for (const Conjunction& expanded : work) {
            unioned = unioned.union_with(locate_conjunction(expanded));
        }
    }
    return unioned;
}

}  // namespace segment_v2

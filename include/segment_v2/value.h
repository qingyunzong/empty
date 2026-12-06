// Segment V2 embedded indexing library — typed scalar values.
#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <variant>

namespace segment_v2 {

enum class DataType : uint8_t {
    INT64 = 0,
    DOUBLE = 1,
    STRING = 2,
};

// NULL is represented by std::monostate inside the variant.
using Value = std::variant<std::monostate, int64_t, double, std::string>;

inline bool value_is_null(const Value& v) noexcept {
    return std::holds_alternative<std::monostate>(v);
}

inline std::string type_name(DataType t) {
    switch (t) {
    case DataType::INT64:
        return "INT64";
    case DataType::DOUBLE:
        return "DOUBLE";
    case DataType::STRING:
        return "STRING";
    }
    return "UNKNOWN";
}

inline DataType value_type(const Value& v) {
    if (value_is_null(v)) {
        throw std::invalid_argument("NULL value has no physical type");
    }
    if (std::holds_alternative<int64_t>(v)) {
        return DataType::INT64;
    }
    if (std::holds_alternative<double>(v)) {
        return DataType::DOUBLE;
    }
    return DataType::STRING;
}

// Three-way comparison; throws on type mismatch or NULL operands.
// Returns <0, 0 or >0.
inline int compare_values(const Value& a, const Value& b) {
    if (value_is_null(a) || value_is_null(b)) {
        throw std::invalid_argument("NULL cannot participate in ordering comparison");
    }
    DataType ta = value_type(a);
    DataType tb = value_type(b);
    if (ta != tb) {
        throw std::invalid_argument("type mismatch in value comparison: " +
                                    type_name(ta) + " vs " + type_name(tb));
    }
    switch (ta) {
    case DataType::INT64: {
        int64_t x = std::get<int64_t>(a);
        int64_t y = std::get<int64_t>(b);
        return x < y ? -1 : (x > y ? 1 : 0);
    }
    case DataType::DOUBLE: {
        double x = std::get<double>(a);
        double y = std::get<double>(b);
        return x < y ? -1 : (x > y ? 1 : 0);
    }
    case DataType::STRING: {
        const std::string& x = std::get<std::string>(a);
        const std::string& y = std::get<std::string>(b);
        int r = x.compare(y);
        return r < 0 ? -1 : (r > 0 ? 1 : 0);
    }
    }
    throw std::logic_error("unreachable");
}

inline bool values_equal(const Value& a, const Value& b) {
    if (value_is_null(a) || value_is_null(b)) {
        return false;
    }
    return compare_values(a, b) == 0;
}

}  // namespace segment_v2

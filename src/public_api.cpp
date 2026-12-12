#include "ps_column_store/column_store.hpp"

namespace ps_column_store {

BatchBuilder& BatchBuilder::add_int64(std::string name,
                                      std::span<const int64_t> values) {
  ColumnValues column;
  column.name = std::move(name);
  column.type = ColumnType::Int64;
  column.int64_values.assign(values.begin(), values.end());
  if (columns_.empty()) rows_ = values.size();
  if (rows_ != values.size()) throw Error("batch column row counts differ");
  columns_.push_back(std::move(column));
  return *this;
}

BatchBuilder& BatchBuilder::add_uint64(std::string name,
                                       std::span<const uint64_t> values) {
  ColumnValues column;
  column.name = std::move(name);
  column.type = ColumnType::UInt64;
  column.uint64_values.assign(values.begin(), values.end());
  if (columns_.empty()) rows_ = values.size();
  if (rows_ != values.size()) throw Error("batch column row counts differ");
  columns_.push_back(std::move(column));
  return *this;
}

BatchBuilder& BatchBuilder::add_float64(std::string name,
                                        std::span<const double> values) {
  ColumnValues column;
  column.name = std::move(name);
  column.type = ColumnType::Float64;
  column.float64_values.assign(values.begin(), values.end());
  if (columns_.empty()) rows_ = values.size();
  if (rows_ != values.size()) throw Error("batch column row counts differ");
  columns_.push_back(std::move(column));
  return *this;
}

BatchBuilder& BatchBuilder::add_string(
    std::string name, std::span<const std::string> values) {
  ColumnValues column;
  column.name = std::move(name);
  column.type = ColumnType::String;
  column.string_values.assign(values.begin(), values.end());
  if (columns_.empty()) rows_ = values.size();
  if (rows_ != values.size()) throw Error("batch column row counts differ");
  columns_.push_back(std::move(column));
  return *this;
}

std::size_t BatchBuilder::row_count() const noexcept { return rows_; }
Batch BatchBuilder::build() && { return Batch{std::move(columns_)}; }

namespace {

Predicate range_predicate(std::string column, ColumnType type, Scalar low,
                         Scalar high) {
  Predicate result;
  result.column = std::move(column);
  result.type = type;
  result.mode = PredicateMode::Range;
  result.low = std::move(low);
  result.high = std::move(high);
  return result;
}

Predicate bound_predicate(std::string column, ColumnType type,
                         PredicateMode mode, Scalar value, bool inclusive) {
  Predicate result;
  result.column = std::move(column);
  result.type = type;
  result.mode = mode;
  if (mode == PredicateMode::Equal) {
    result.low = value;
    result.high = std::move(value);
  } else if (mode == PredicateMode::Greater ||
             mode == PredicateMode::GreaterEqual) {
    result.low = std::move(value);
    result.low_inclusive = inclusive;
  } else {
    result.high = std::move(value);
    result.high_inclusive = inclusive;
  }
  return result;
}

}  // namespace

Predicate Predicate::between(std::string column, int64_t low, int64_t high) {
  return range_predicate(std::move(column), ColumnType::Int64, low, high);
}
Predicate Predicate::between(std::string column, uint64_t low, uint64_t high) {
  return range_predicate(std::move(column), ColumnType::UInt64, low, high);
}
Predicate Predicate::between(std::string column, long long low, long long high) {
  return Predicate::between(std::move(column), static_cast<int64_t>(low),
                           static_cast<int64_t>(high));
}
Predicate Predicate::between(std::string column, unsigned long long low,
                             unsigned long long high) {
  return Predicate::between(std::move(column), static_cast<uint64_t>(low),
                           static_cast<uint64_t>(high));
}
Predicate Predicate::between(std::string column, double low, double high) {
  return range_predicate(std::move(column), ColumnType::Float64, low, high);
}
Predicate Predicate::between(std::string column, const std::string& low,
                             const std::string& high) {
  return range_predicate(std::move(column), ColumnType::String, low, high);
}

Predicate Predicate::equal(std::string column, int64_t value) {
  return bound_predicate(std::move(column), ColumnType::Int64,
                         PredicateMode::Equal, value, true);
}
Predicate Predicate::equal(std::string column, uint64_t value) {
  return bound_predicate(std::move(column), ColumnType::UInt64,
                         PredicateMode::Equal, value, true);
}
Predicate Predicate::equal(std::string column, double value) {
  return bound_predicate(std::move(column), ColumnType::Float64,
                         PredicateMode::Equal, value, true);
}
Predicate Predicate::equal(std::string column, const std::string& value) {
  return bound_predicate(std::move(column), ColumnType::String,
                         PredicateMode::Equal, value, true);
}

Predicate Predicate::greater(std::string column, int64_t value, bool inclusive) {
  return bound_predicate(std::move(column), ColumnType::Int64,
                         inclusive ? PredicateMode::GreaterEqual
                                   : PredicateMode::Greater,
                         value, inclusive);
}
Predicate Predicate::greater(std::string column, uint64_t value,
                            bool inclusive) {
  return bound_predicate(std::move(column), ColumnType::UInt64,
                         inclusive ? PredicateMode::GreaterEqual
                                   : PredicateMode::Greater,
                         value, inclusive);
}
Predicate Predicate::greater(std::string column, double value, bool inclusive) {
  return bound_predicate(std::move(column), ColumnType::Float64,
                         inclusive ? PredicateMode::GreaterEqual
                                   : PredicateMode::Greater,
                         value, inclusive);
}
Predicate Predicate::greater(std::string column, const std::string& value,
                             bool inclusive) {
  return bound_predicate(std::move(column), ColumnType::String,
                         inclusive ? PredicateMode::GreaterEqual
                                   : PredicateMode::Greater,
                         value, inclusive);
}

Predicate Predicate::less(std::string column, int64_t value, bool inclusive) {
  return bound_predicate(std::move(column), ColumnType::Int64,
                         inclusive ? PredicateMode::LessEqual
                                   : PredicateMode::Less,
                         value, inclusive);
}
Predicate Predicate::less(std::string column, uint64_t value, bool inclusive) {
  return bound_predicate(std::move(column), ColumnType::UInt64,
                         inclusive ? PredicateMode::LessEqual
                                   : PredicateMode::Less,
                         value, inclusive);
}
Predicate Predicate::less(std::string column, double value, bool inclusive) {
  return bound_predicate(std::move(column), ColumnType::Float64,
                         inclusive ? PredicateMode::LessEqual
                                   : PredicateMode::Less,
                         value, inclusive);
}
Predicate Predicate::less(std::string column, const std::string& value,
                          bool inclusive) {
  return bound_predicate(std::move(column), ColumnType::String,
                         inclusive ? PredicateMode::LessEqual
                                   : PredicateMode::Less,
                         value, inclusive);
}

}  // namespace ps_column_store

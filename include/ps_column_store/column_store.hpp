#pragma once

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include <variant>

namespace ps_column_store {

inline constexpr uint32_t kFormatVersion = 1;

enum class ColumnType : uint8_t {
  Int64 = 1,
  UInt64 = 2,
  Float64 = 3,
  String = 4,
};

struct ColumnSpec {
  std::string name;
  ColumnType type = ColumnType::Int64;

  ColumnSpec() = default;
  ColumnSpec(std::string column_name, ColumnType column_type)
      : name(std::move(column_name)), type(column_type) {}
};

using Scalar = std::variant<int64_t, uint64_t, double, std::string>;

struct ColumnValues {
  std::string name;
  ColumnType type = ColumnType::Int64;
  std::vector<int64_t> int64_values;
  std::vector<uint64_t> uint64_values;
  std::vector<double> float64_values;
  std::vector<std::string> string_values;
};

struct Batch {
  std::vector<ColumnValues> columns;
};

class BatchBuilder {
 public:
  BatchBuilder& add_int64(std::string name, std::span<const int64_t> values);
  BatchBuilder& add_uint64(std::string name, std::span<const uint64_t> values);
  BatchBuilder& add_float64(std::string name, std::span<const double> values);
  BatchBuilder& add_string(std::string name, std::span<const std::string> values);

  [[nodiscard]] std::size_t row_count() const noexcept;
  [[nodiscard]] Batch build() &&;

 private:
  std::vector<ColumnValues> columns_;
  std::size_t rows_ = 0;
};

enum class PredicateMode : uint8_t {
  Range = 0,
  Equal = 1,
  Greater = 2,
  GreaterEqual = 3,
  Less = 4,
  LessEqual = 5,
};

struct Predicate {
  std::string column;
  ColumnType type = ColumnType::Int64;
  PredicateMode mode = PredicateMode::Range;
  std::optional<Scalar> low;
  std::optional<Scalar> high;
  bool low_inclusive = true;
  bool high_inclusive = true;

  static Predicate between(std::string column, int64_t low, int64_t high);
  static Predicate between(std::string column, uint64_t low, uint64_t high);
  static Predicate between(std::string column, long long low, long long high);
  static Predicate between(std::string column, unsigned long long low,
                           unsigned long long high);
  static Predicate between(std::string column, double low, double high);
  static Predicate between(std::string column, const std::string& low,
                           const std::string& high);

  static Predicate equal(std::string column, int64_t value);
  static Predicate equal(std::string column, uint64_t value);
  static Predicate equal(std::string column, double value);
  static Predicate equal(std::string column, const std::string& value);

  static Predicate greater(std::string column, int64_t value,
                           bool inclusive = false);
  static Predicate greater(std::string column, uint64_t value,
                           bool inclusive = false);
  static Predicate greater(std::string column, double value,
                           bool inclusive = false);
  static Predicate greater(std::string column, const std::string& value,
                           bool inclusive = false);

  static Predicate less(std::string column, int64_t value,
                        bool inclusive = false);
  static Predicate less(std::string column, uint64_t value,
                        bool inclusive = false);
  static Predicate less(std::string column, double value,
                        bool inclusive = false);
  static Predicate less(std::string column, const std::string& value,
                        bool inclusive = false);
};

struct QueryOptions {
  // Empty means every schema column is returned.
  std::vector<std::string> projected_columns;
  bool return_values = true;
  bool return_row_ids = true;
  uint64_t limit = 0;
};

struct QueryResult {
  uint64_t matched_rows = 0;
  bool truncated = false;
  std::vector<uint64_t> row_ids;
  std::vector<ColumnValues> columns;
};

struct StoreOptions {
  bool create_if_missing = true;
  bool sync_each_append = true;
  uint32_t wal_block_rows = 4096;
  uint32_t archive_block_rows = 16384;
  bool build_range_indexes = true;
  uint64_t archive_wal_bytes = 16ULL * 1024ULL * 1024ULL;
  uint32_t archive_min_batches = 4;
  std::chrono::milliseconds background_archive_interval{500};
  bool start_background_archive = false;
  std::function<void(const std::string&)> error_sink;
};

struct AppendResult {
  uint64_t batch_id = 0;
  uint64_t sequence = 0;
  uint64_t row_offset = 0;
  uint64_t rows = 0;
};

struct StoreStats {
  uint64_t total_rows = 0;
  uint64_t live_batches = 0;
  uint64_t archive_segments = 0;
  uint64_t pending_wal_batches = 0;
  uint64_t wal_bytes = 0;
  uint64_t archive_bytes = 0;
  uint64_t disk_bytes = 0;
  uint64_t logical_uncompressed_bytes = 0;
  bool background_archive_running = false;
  bool archive_in_progress = false;
};

class Error : public std::runtime_error {
 public:
  explicit Error(const std::string& message) : std::runtime_error(message) {}
};

class Store {
 public:
  Store(std::string directory, StoreOptions options = {});
  ~Store();

  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  [[nodiscard]] AppendResult append(const Batch& batch);

  [[nodiscard]] uint64_t count(const std::vector<Predicate>& predicates) const;
  [[nodiscard]] QueryResult query(const std::vector<Predicate>& predicates,
                                  QueryOptions options = {}) const;

  void archive();
  void start_background_archive(
      std::chrono::milliseconds interval = std::chrono::milliseconds(500));
  void stop_background_archive();

  [[nodiscard]] StoreStats stats() const;
  [[nodiscard]] std::vector<ColumnSpec> schema() const;
  [[nodiscard]] std::string directory() const;

  // Recovers and truncates torn/corrupt frame tails. The constructor already
  // performs recovery; this is useful after external damage or emergency repair.
  void repair();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace ps_column_store

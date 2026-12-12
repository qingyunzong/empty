#pragma once

#include "ps_column_store/column_store.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace ps_column_store::internal {

namespace fs = std::filesystem;

[[noreturn]] inline void throw_error(const std::string& message) {
  throw Error(message);
}

uint32_t crc32_ieee(const void* data, std::size_t size, uint32_t initial = 0);

void write_u8(std::vector<uint8_t>& out, uint8_t value);
void write_u32_le(std::vector<uint8_t>& out, uint32_t value);
void write_u64_le(std::vector<uint8_t>& out, uint64_t value);
void write_string(std::vector<uint8_t>& out, const std::string& value);

uint8_t read_u8(const uint8_t*& ptr, const uint8_t* end);
uint32_t read_u32_le(const uint8_t*& ptr, const uint8_t* end);
uint64_t read_u64_le(const uint8_t*& ptr, const uint8_t* end);
std::string read_string(const uint8_t*& ptr, const uint8_t* end);

inline void put_u32_le(uint8_t* dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>(value);
  dst[1] = static_cast<uint8_t>(value >> 8);
  dst[2] = static_cast<uint8_t>(value >> 16);
  dst[3] = static_cast<uint8_t>(value >> 24);
}

inline uint32_t get_u32_le(const uint8_t* src) {
  return static_cast<uint32_t>(src[0]) |
         (static_cast<uint32_t>(src[1]) << 8) |
         (static_cast<uint32_t>(src[2]) << 16) |
         (static_cast<uint32_t>(src[3]) << 24);
}

inline void put_u64_le(uint8_t* dst, uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    dst[i] = static_cast<uint8_t>(value >> (8 * i));
  }
}

inline uint64_t get_u64_le(const uint8_t* src) {
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<uint64_t>(src[i]) << (8 * i);
  }
  return value;
}

inline int64_t bit_cast_i64(uint64_t value) {
  int64_t result;
  std::memcpy(&result, &value, sizeof(result));
  return result;
}

inline uint64_t bit_cast_u64(int64_t value) {
  uint64_t result;
  std::memcpy(&result, &value, sizeof(result));
  return result;
}

inline uint64_t bit_cast_u64(double value) {
  uint64_t result;
  std::memcpy(&result, &value, sizeof(result));
  return result;
}

inline double bit_cast_f64(uint64_t value) {
  double result;
  std::memcpy(&result, &value, sizeof(result));
  return result;
}

class Bitmap {
 public:
  explicit Bitmap(uint64_t rows = 0) : words_((rows + 63) / 64, 0), rows_(rows) {}

  void set(uint64_t index) {
    words_[index >> 6] |= 1ULL << (index & 63ULL);
  }

  [[nodiscard]] bool get(uint64_t index) const {
    return (words_[index >> 6] >> (index & 63ULL)) & 1ULL;
  }

  void intersect_with(const Bitmap& other) {
    for (std::size_t i = 0; i < words_.size(); ++i) {
      words_[i] &= other.words_[i];
    }
  }

  [[nodiscard]] uint64_t count() const;

  template <class Function>
  void for_each_set(Function function) const {
    for (std::size_t word_index = 0; word_index < words_.size(); ++word_index) {
      uint64_t word = words_[word_index];
      while (word != 0) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctzll(word));
        const uint64_t row =
            static_cast<uint64_t>(word_index) * 64ULL + bit;
        if (row < rows_) {
          function(row);
        }
        word &= word - 1;
      }
    }
  }

  [[nodiscard]] const std::vector<uint64_t>& words() const { return words_; }
  [[nodiscard]] std::vector<uint64_t>& words() { return words_; }
  [[nodiscard]] uint64_t rows() const { return rows_; }

 private:
  std::vector<uint64_t> words_;
  uint64_t rows_;
};

struct BlockInfo {
  uint32_t row_start = 0;
  uint32_t row_count = 0;
  uint8_t codec = 0;
  uint8_t reserved = 0;
  uint32_t compressed_size = 0;
  uint32_t uncompressed_size = 0;
};

struct EncodedColumn {
  ColumnType type = ColumnType::Int64;
  std::vector<BlockInfo> blocks;
  std::vector<uint8_t> data;
};

struct TypedColumn {
  std::string name;
  ColumnType type = ColumnType::Int64;
  std::vector<int64_t> int64_values;
  std::vector<uint64_t> uint64_values;
  std::vector<double> float64_values;
  std::vector<std::string> string_values;

  // sorted_order[rank] is the original row ordinal at sorted rank.
  std::vector<uint32_t> sorted_order;
  std::vector<int64_t> sorted_int64;
  std::vector<uint64_t> sorted_uint64;
  std::vector<double> sorted_float64;
  std::vector<std::string> sorted_string;
};

struct IndexedTable {
  uint64_t source_id = 0;
  uint64_t sequence = 0;
  uint64_t row_offset = 0;
  uint64_t rows = 0;
  std::vector<ColumnSpec> schema;
  std::vector<TypedColumn> columns;
  std::vector<uint64_t> source_batch_ids;

  [[nodiscard]] std::size_t column_index(const std::string& name) const;
};

struct CheckpointArchive {
  uint64_t archive_id = 0;
  std::string filename;
  uint64_t row_offset = 0;
  uint64_t rows = 0;
  std::vector<uint64_t> source_batch_ids;
};

struct CheckpointRecord {
  uint64_t checkpoint_sequence = 0;
  uint64_t next_batch_sequence = 0;
  uint64_t wal_generation = 1;
  std::string wal_filename;
  std::vector<CheckpointArchive> archives;
  std::vector<uint64_t> archived_batch_ids;
};

void build_range_index(TypedColumn& column);

EncodedColumn encode_column(const TypedColumn& column, uint32_t block_rows);
EncodedColumn decode_column_payload(const uint8_t*& ptr, const uint8_t* end);
TypedColumn decode_encoded_column(const EncodedColumn& encoded,
                                  const std::string& name);

std::vector<uint8_t> serialize_table_payload(const IndexedTable& table,
                                            uint32_t block_rows = 4096);
IndexedTable parse_table_payload(const std::vector<uint8_t>& payload);

std::vector<uint8_t> serialize_checkpoint(const CheckpointRecord& record);
CheckpointRecord parse_checkpoint(const std::vector<uint8_t>& payload);

bool predicate_matches_value(const Predicate& predicate,
                            const TypedColumn& column, uint64_t ordinal);
void apply_predicate(const Predicate& predicate, const TypedColumn& column,
                    Bitmap& bitmap);

void write_all_fd(int fd, const void* data, std::size_t size);
void fsync_directory(const fs::path& directory);

}  // namespace ps_column_store::internal

#include "ps_internal.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <fcntl.h>
#include <numeric>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace ps_column_store::internal {

namespace {

constexpr uint8_t kCodecRaw = 0;
constexpr uint8_t kCodecVarInt = 1;
constexpr uint8_t kCodecDeltaVarInt = 2;
constexpr uint8_t kCodecLz77 = 3;

uint32_t crc_table[256];
bool crc_table_ready = false;

void init_crc_table() {
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t value = i;
    for (int bit = 0; bit < 8; ++bit) {
      value = (value & 1U) ? (0xEDB88320U ^ (value >> 1)) : (value >> 1);
    }
    crc_table[i] = value;
  }
  crc_table_ready = true;
}

uint64_t read_varint(const uint8_t*& ptr, const uint8_t* end) {
  uint64_t value = 0;
  int shift = 0;
  while (ptr < end) {
    const uint8_t byte = *ptr++;
    value |= static_cast<uint64_t>(byte & 0x7FU) << shift;
    if ((byte & 0x80U) == 0) {
      return value;
    }
    shift += 7;
    if (shift > 63) {
      throw_error("invalid varint encoding");
    }
  }
  throw_error("truncated varint");
}

void write_varint(std::vector<uint8_t>& out, uint64_t value) {
  while (value >= 0x80U) {
    out.push_back(static_cast<uint8_t>((value & 0x7FU) | 0x80U));
    value >>= 7;
  }
  out.push_back(static_cast<uint8_t>(value));
}

uint64_t zigzag_encode(int64_t value) {
  const uint64_t bits = bit_cast_u64(value);
  return (bits << 1) ^ static_cast<uint64_t>(value >> 63);
}

int64_t zigzag_decode(uint64_t value) {
  const uint64_t mask = 0ULL - (value & 1ULL);
  const uint64_t bits = (value >> 1) ^ mask;
  return bit_cast_i64(bits);
}

std::vector<uint8_t> lz77_compress(std::span<const uint8_t> input) {
  std::vector<uint8_t> output;
  output.reserve(input.size() + input.size() / 255 + 32);

  constexpr std::size_t kHashBits = 16;
  constexpr std::size_t kHashSize = 1U << kHashBits;
  std::vector<uint32_t> head(kHashSize, 0);

  auto hash4 = [](uint32_t value) -> std::size_t {
    return ((value * 2654435761U) >> (32 - kHashBits)) & (kHashSize - 1);
  };
  auto read32 = [&](std::size_t offset) -> uint32_t {
    return get_u32_le(input.data() + offset);
  };

  std::size_t position = 0;
  std::size_t literal_start = 0;

  auto emit_extra_length = [&](uint32_t length) {
    while (length >= 255U) {
      output.push_back(255);
      length -= 255;
    }
    output.push_back(static_cast<uint8_t>(length));
  };

  while (position + 4 <= input.size()) {
    const std::size_t hash = hash4(read32(position));
    const uint32_t candidate_marker = head[hash];
    head[hash] = static_cast<uint32_t>(position + 1);
    if (candidate_marker == 0) {
      ++position;
      continue;
    }
    const std::size_t candidate = candidate_marker - 1;
    if (position - candidate > 65535 ||
        std::memcmp(input.data() + candidate, input.data() + position, 4) != 0) {
      ++position;
      continue;
    }

    std::size_t match_length = 4;
    while (position + match_length < input.size() &&
           candidate + match_length < input.size() &&
           input[candidate + match_length] == input[position + match_length] &&
           match_length < (1U << 20)) {
      ++match_length;
    }

    const uint32_t literal_length = static_cast<uint32_t>(position - literal_start);
    const uint32_t match_extra = static_cast<uint32_t>(match_length - 4);
    const uint8_t literal_nibble =
        literal_length >= 15 ? 15 : static_cast<uint8_t>(literal_length);
    const uint8_t match_nibble =
        match_extra >= 15 ? 15 : static_cast<uint8_t>(match_extra);
    output.push_back(static_cast<uint8_t>((literal_nibble << 4) | match_nibble));
    if (literal_length >= 15) {
      emit_extra_length(literal_length - 15);
    }
    output.insert(output.end(), input.begin() + literal_start,
                  input.begin() + position);
    const uint16_t match_offset = static_cast<uint16_t>(position - candidate);
    output.push_back(static_cast<uint8_t>(match_offset & 0xFFU));
    output.push_back(static_cast<uint8_t>(match_offset >> 8));
    if (match_extra >= 15) {
      emit_extra_length(match_extra - 15);
    }

    position += match_length;
    literal_start = position;
  }

  const uint32_t final_literal_length =
      static_cast<uint32_t>(input.size() - literal_start);
  const uint8_t final_nibble =
      final_literal_length >= 15 ? 15
                                 : static_cast<uint8_t>(final_literal_length);
  output.push_back(static_cast<uint8_t>(final_nibble << 4));
  if (final_literal_length >= 15) {
    emit_extra_length(final_literal_length - 15);
  }
  output.insert(output.end(), input.begin() + literal_start, input.end());
  return output;
}

std::vector<uint8_t> lz77_decompress(std::span<const uint8_t> input,
                                       std::size_t expected_size) {
  std::vector<uint8_t> output;
  output.resize(expected_size);
  const uint8_t* src = input.data();
  const uint8_t* src_end = src + input.size();
  std::size_t dst = 0;

  auto read_length_field = [&](uint32_t base) -> uint32_t {
    uint32_t length = base;
    if (base == 15) {
      while (src < src_end) {
        const uint8_t byte = *src++;
        length += byte;
        if (byte != 255) {
          break;
        }
      }
    }
    return length;
  };

  while (src < src_end) {
    const uint8_t token = *src++;
    const uint32_t literal_nibble = (token >> 4) & 0x0FU;
    const uint32_t literal_length = read_length_field(literal_nibble);
    if (dst + literal_length > expected_size ||
        src + literal_length > src_end) {
      throw_error("corrupt LZ77 literal length");
    }
    std::memcpy(output.data() + dst, src, literal_length);
    dst += literal_length;
    src += literal_length;
    if (src == src_end) {
      break;
    }

    if (src + 2 > src_end) {
      throw_error("truncated LZ77 offset");
    }
    const uint16_t offset = static_cast<uint16_t>(src[0] | (src[1] << 8));
    src += 2;
    if (offset == 0 || offset > dst) {
      throw_error("invalid LZ77 match offset");
    }
    const uint32_t match_nibble = token & 0x0FU;
    const uint32_t match_length = read_length_field(match_nibble) + 4;
    if (dst + match_length > expected_size) {
      throw_error("corrupt LZ77 match length");
    }
    for (uint32_t i = 0; i < match_length; ++i) {
      output[dst + i] = output[dst + i - offset];
    }
    dst += match_length;
  }
  if (dst != expected_size) {
    throw_error("LZ77 output size mismatch");
  }
  return output;
}

struct CompressedBlock {
  uint8_t codec;
  std::vector<uint8_t> data;
};

CompressedBlock compress_integer_block(const uint8_t* raw, std::size_t count) {
  CompressedBlock best{kCodecRaw,
                       std::vector<uint8_t>(raw, raw + count * 8)};

  std::vector<uint8_t> varint;
  varint.reserve(count + count / 2);
  for (std::size_t i = 0; i < count; ++i) {
    write_varint(varint, get_u64_le(raw + i * 8));
  }
  if (varint.size() < best.data.size()) {
    best = {kCodecVarInt, std::move(varint)};
  }

  std::vector<uint8_t> delta;
  delta.reserve(count * 2);
  uint64_t previous = get_u64_le(raw);
  write_u64_le(delta, previous);
  for (std::size_t i = 1; i < count; ++i) {
    const uint64_t current = get_u64_le(raw + i * 8);
    const uint64_t difference = current - previous;
    write_varint(delta, zigzag_encode(bit_cast_i64(difference)));
    previous = current;
  }
  if (delta.size() < best.data.size()) {
    best = {kCodecDeltaVarInt, std::move(delta)};
  }
  return best;
}

CompressedBlock compress_block(const uint8_t* raw, std::size_t size,
                               ColumnType type, uint32_t row_count) {
  CompressedBlock best{kCodecRaw, std::vector<uint8_t>(raw, raw + size)};

  if ((type == ColumnType::Int64 || type == ColumnType::UInt64) &&
      size == static_cast<std::size_t>(row_count) * 8U) {
    CompressedBlock numeric = compress_integer_block(raw, row_count);
    if (numeric.data.size() < best.data.size()) {
      best = std::move(numeric);
    }
  }

  std::vector<uint8_t> lz = lz77_compress(std::span<const uint8_t>(raw, size));
  if (lz.size() < best.data.size()) {
    best = {kCodecLz77, std::move(lz)};
  }
  return best;
}

std::vector<uint8_t> decode_block(const BlockInfo& block,
                                   const uint8_t* source) {
  const std::size_t compressed_size = block.compressed_size;
  switch (block.codec) {
    case kCodecRaw:
      return std::vector<uint8_t>(source, source + compressed_size);

    case kCodecVarInt: {
      std::vector<uint8_t> raw(static_cast<std::size_t>(block.row_count) * 8U);
      const uint8_t* ptr = source;
      const uint8_t* end = source + compressed_size;
      for (uint32_t i = 0; i < block.row_count; ++i) {
        put_u64_le(raw.data() + i * 8, read_varint(ptr, end));
      }
      return raw;
    }

    case kCodecDeltaVarInt: {
      std::vector<uint8_t> raw(static_cast<std::size_t>(block.row_count) * 8U);
      const uint8_t* ptr = source;
      const uint8_t* end = source + compressed_size;
      uint64_t previous = read_u64_le(ptr, end);
      put_u64_le(raw.data(), previous);
      for (uint32_t i = 1; i < block.row_count; ++i) {
        const int64_t signed_delta = zigzag_decode(read_varint(ptr, end));
        previous += bit_cast_u64(signed_delta);
        put_u64_le(raw.data() + i * 8, previous);
      }
      return raw;
    }

    case kCodecLz77:
      return lz77_decompress(
          std::span<const uint8_t>(source, compressed_size),
          block.uncompressed_size);

    default:
      throw_error("unknown column block codec");
  }
}

}  // namespace

uint32_t crc32_ieee(const void* data, std::size_t size, uint32_t initial) {
  if (!crc_table_ready) {
    init_crc_table();
  }
  uint32_t crc = initial ^ 0xFFFFFFFFU;
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  for (std::size_t i = 0; i < size; ++i) {
    crc = crc_table[(crc ^ bytes[i]) & 0xFFU] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFU;
}

void write_u8(std::vector<uint8_t>& out, uint8_t value) { out.push_back(value); }

void write_u32_le(std::vector<uint8_t>& out, uint32_t value) {
  const std::size_t offset = out.size();
  out.resize(offset + 4);
  put_u32_le(out.data() + offset, value);
}

void write_u64_le(std::vector<uint8_t>& out, uint64_t value) {
  const std::size_t offset = out.size();
  out.resize(offset + 8);
  put_u64_le(out.data() + offset, value);
}

void write_string(std::vector<uint8_t>& out, const std::string& value) {
  write_u32_le(out, static_cast<uint32_t>(value.size()));
  out.insert(out.end(), value.data(), value.data() + value.size());
}

uint8_t read_u8(const uint8_t*& ptr, const uint8_t* end) {
  if (ptr >= end) throw_error("truncated payload");
  return *ptr++;
}

uint32_t read_u32_le(const uint8_t*& ptr, const uint8_t* end) {
  if (end - ptr < 4) throw_error("truncated u32");
  const uint32_t value = get_u32_le(ptr);
  ptr += 4;
  return value;
}

uint64_t read_u64_le(const uint8_t*& ptr, const uint8_t* end) {
  if (end - ptr < 8) throw_error("truncated u64");
  const uint64_t value = get_u64_le(ptr);
  ptr += 8;
  return value;
}

std::string read_string(const uint8_t*& ptr, const uint8_t* end) {
  const uint32_t length = read_u32_le(ptr, end);
  if (static_cast<uint64_t>(length) > static_cast<uint64_t>(end - ptr)) {
    throw_error("truncated string");
  }
  std::string value(reinterpret_cast<const char*>(ptr), length);
  ptr += length;
  return value;
}

void write_all_fd(int fd, const void* data, std::size_t size) {
  const uint8_t* ptr = static_cast<const uint8_t*>(data);
  while (size > 0) {
    ssize_t written = ::write(fd, ptr, size);
    if (written < 0) {
      if (errno == EINTR) continue;
      throw_error(std::string("write failed: ") + std::strerror(errno));
    }
    if (written == 0) throw_error("short write");
    ptr += static_cast<std::size_t>(written);
    size -= static_cast<std::size_t>(written);
  }
}

void fsync_directory(const fs::path& directory) {
  const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    throw_error(std::string("open directory failed: ") + std::strerror(errno));
  }
  if (::fsync(fd) != 0) {
    const int saved = errno;
    ::close(fd);
    throw_error(std::string("fsync directory failed: ") + std::strerror(saved));
  }
  if (::close(fd) != 0) {
    throw_error(std::string("close directory failed: ") + std::strerror(errno));
  }
}

uint64_t Bitmap::count() const {
  uint64_t total = 0;
  for (uint64_t word : words_) {
    total += static_cast<uint64_t>(__builtin_popcountll(word));
  }
  return total;
}

std::size_t IndexedTable::column_index(const std::string& name) const {
  for (std::size_t i = 0; i < schema.size(); ++i) {
    if (schema[i].name == name) return i;
  }
  throw_error("unknown column: " + name);
}

void build_range_index(TypedColumn& column) {
  const uint32_t rows = [&]() -> uint32_t {
    switch (column.type) {
      case ColumnType::Int64:
        return static_cast<uint32_t>(column.int64_values.size());
      case ColumnType::UInt64:
        return static_cast<uint32_t>(column.uint64_values.size());
      case ColumnType::Float64:
        return static_cast<uint32_t>(column.float64_values.size());
      case ColumnType::String:
        return static_cast<uint32_t>(column.string_values.size());
    }
    throw_error("unknown column type");
  }();

  column.sorted_order.resize(rows);
  std::iota(column.sorted_order.begin(), column.sorted_order.end(), 0U);

  switch (column.type) {
    case ColumnType::Int64: {
      std::sort(column.sorted_order.begin(), column.sorted_order.end(),
                [&](uint32_t left, uint32_t right) {
                  return column.int64_values[left] < column.int64_values[right];
                });
      column.sorted_int64.resize(rows);
      for (uint32_t rank = 0; rank < rows; ++rank) {
        column.sorted_int64[rank] =
            column.int64_values[column.sorted_order[rank]];
      }
      break;
    }
    case ColumnType::UInt64: {
      std::sort(column.sorted_order.begin(), column.sorted_order.end(),
                [&](uint32_t left, uint32_t right) {
                  return column.uint64_values[left] <
                         column.uint64_values[right];
                });
      column.sorted_uint64.resize(rows);
      for (uint32_t rank = 0; rank < rows; ++rank) {
        column.sorted_uint64[rank] =
            column.uint64_values[column.sorted_order[rank]];
      }
      break;
    }
    case ColumnType::Float64: {
      std::sort(column.sorted_order.begin(), column.sorted_order.end(),
                [&](uint32_t left, uint32_t right) {
                  return column.float64_values[left] <
                         column.float64_values[right];
                });
      column.sorted_float64.resize(rows);
      for (uint32_t rank = 0; rank < rows; ++rank) {
        column.sorted_float64[rank] =
            column.float64_values[column.sorted_order[rank]];
      }
      break;
    }
    case ColumnType::String: {
      std::sort(column.sorted_order.begin(), column.sorted_order.end(),
                [&](uint32_t left, uint32_t right) {
                  return column.string_values[left] <
                         column.string_values[right];
                });
      column.sorted_string.resize(rows);
      for (uint32_t rank = 0; rank < rows; ++rank) {
        column.sorted_string[rank] =
            column.string_values[column.sorted_order[rank]];
      }
      break;
    }
  }
}

EncodedColumn encode_column(const TypedColumn& column, uint32_t block_rows) {
  if (block_rows == 0) block_rows = 4096;
  EncodedColumn encoded;
  encoded.type = column.type;

  const uint32_t row_count = static_cast<uint32_t>(column.sorted_order.size());
  for (uint32_t start = 0; start < row_count; start += block_rows) {
    const uint32_t count = std::min(block_rows, row_count - start);
    std::vector<uint8_t> raw;

    switch (column.type) {
      case ColumnType::Int64:
        raw.resize(static_cast<std::size_t>(count) * 8U);
        std::memcpy(raw.data(), column.int64_values.data() + start,
                    raw.size());
        break;
      case ColumnType::UInt64:
        raw.resize(static_cast<std::size_t>(count) * 8U);
        std::memcpy(raw.data(), column.uint64_values.data() + start,
                    raw.size());
        break;
      case ColumnType::Float64:
        raw.resize(static_cast<std::size_t>(count) * 8U);
        std::memcpy(raw.data(), column.float64_values.data() + start,
                    raw.size());
        break;
      case ColumnType::String:
        for (uint32_t i = 0; i < count; ++i) {
          write_string(raw, column.string_values[start + i]);
        }
        break;
    }

    CompressedBlock compressed =
        compress_block(raw.data(), raw.size(), column.type, count);
    BlockInfo info;
    info.row_start = start;
    info.row_count = count;
    info.codec = compressed.codec;
    info.compressed_size = static_cast<uint32_t>(compressed.data.size());
    info.uncompressed_size = static_cast<uint32_t>(raw.size());
    encoded.blocks.push_back(info);
    encoded.data.insert(encoded.data.end(), compressed.data.begin(),
                        compressed.data.end());
  }
  return encoded;
}

EncodedColumn decode_column_payload(const uint8_t*& ptr,
                                    const uint8_t* end) {
  EncodedColumn encoded;
  encoded.type = static_cast<ColumnType>(read_u8(ptr, end));
  const uint32_t block_count = read_u32_le(ptr, end);
  encoded.blocks.reserve(block_count);
  for (uint32_t i = 0; i < block_count; ++i) {
    BlockInfo info;
    info.row_start = read_u32_le(ptr, end);
    info.row_count = read_u32_le(ptr, end);
    info.codec = read_u8(ptr, end);
    info.reserved = read_u8(ptr, end);
    info.compressed_size = read_u32_le(ptr, end);
    info.uncompressed_size = read_u32_le(ptr, end);
    encoded.blocks.push_back(info);
  }
  const uint64_t data_size = read_u64_le(ptr, end);
  if (data_size > static_cast<uint64_t>(end - ptr)) {
    throw_error("truncated column data");
  }
  encoded.data.assign(ptr, ptr + data_size);
  ptr += data_size;
  return encoded;
}

TypedColumn decode_encoded_column(const EncodedColumn& encoded,
                                  const std::string& name) {
  TypedColumn column;
  column.name = name;
  column.type = encoded.type;
  std::size_t data_offset = 0;

  for (const BlockInfo& info : encoded.blocks) {
    if (data_offset + info.compressed_size > encoded.data.size()) {
      throw_error("column block offset out of range");
    }
    const uint8_t* source = encoded.data.data() + data_offset;
    std::vector<uint8_t> raw = decode_block(info, source);
    data_offset += info.compressed_size;
    if (raw.size() != info.uncompressed_size) {
      throw_error("decoded block size mismatch");
    }

    switch (column.type) {
      case ColumnType::Int64: {
        const int64_t* values = reinterpret_cast<const int64_t*>(raw.data());
        column.int64_values.insert(column.int64_values.end(), values,
                                    values + info.row_count);
        break;
      }
      case ColumnType::UInt64: {
        const uint64_t* values = reinterpret_cast<const uint64_t*>(raw.data());
        column.uint64_values.insert(column.uint64_values.end(), values,
                                   values + info.row_count);
        break;
      }
      case ColumnType::Float64: {
        const double* values = reinterpret_cast<const double*>(raw.data());
        column.float64_values.insert(column.float64_values.end(), values,
                                     values + info.row_count);
        break;
      }
      case ColumnType::String: {
        const uint8_t* ptr = raw.data();
        const uint8_t* end = ptr + raw.size();
        for (uint32_t i = 0; i < info.row_count; ++i) {
          column.string_values.push_back(read_string(ptr, end));
        }
        if (ptr != end) throw_error("string block has trailing bytes");
        break;
      }
    }
  }
  return column;
}

void write_encoded_column(std::vector<uint8_t>& out,
                         const EncodedColumn& encoded) {
  write_u8(out, static_cast<uint8_t>(encoded.type));
  write_u32_le(out, static_cast<uint32_t>(encoded.blocks.size()));
  for (const BlockInfo& block : encoded.blocks) {
    write_u32_le(out, block.row_start);
    write_u32_le(out, block.row_count);
    write_u8(out, block.codec);
    write_u8(out, block.reserved);
    write_u32_le(out, block.compressed_size);
    write_u32_le(out, block.uncompressed_size);
  }
  write_u64_le(out, encoded.data.size());
  out.insert(out.end(), encoded.data.begin(), encoded.data.end());
}

std::vector<uint8_t> serialize_table_payload(const IndexedTable& table,
                                            uint32_t block_rows) {
  std::vector<uint8_t> out;
  out.reserve(1024);
  write_u64_le(out, table.source_id);
  write_u64_le(out, table.sequence);
  write_u64_le(out, table.row_offset);
  write_u64_le(out, table.rows);
  write_u32_le(out, static_cast<uint32_t>(table.schema.size()));
  for (const ColumnSpec& spec : table.schema) {
    write_string(out, spec.name);
    write_u8(out, static_cast<uint8_t>(spec.type));
  }

  write_u32_le(out, static_cast<uint32_t>(table.columns.size()));
  for (const TypedColumn& column : table.columns) {
    write_encoded_column(out, encode_column(column, block_rows));
  }

  write_u32_le(out, static_cast<uint32_t>(table.source_batch_ids.size()));
  for (uint64_t batch_id : table.source_batch_ids) {
    write_u64_le(out, batch_id);
  }
  return out;
}

IndexedTable parse_table_payload(const std::vector<uint8_t>& payload) {
  IndexedTable table;
  const uint8_t* ptr = payload.data();
  const uint8_t* end = ptr + payload.size();

  table.source_id = read_u64_le(ptr, end);
  table.sequence = read_u64_le(ptr, end);
  table.row_offset = read_u64_le(ptr, end);
  table.rows = read_u64_le(ptr, end);

  const uint32_t schema_count = read_u32_le(ptr, end);
  table.schema.reserve(schema_count);
  for (uint32_t i = 0; i < schema_count; ++i) {
    const std::string name = read_string(ptr, end);
    const ColumnType type = static_cast<ColumnType>(read_u8(ptr, end));
    table.schema.emplace_back(name, type);
  }

  const uint32_t column_count = read_u32_le(ptr, end);
  table.columns.reserve(column_count);
  for (uint32_t i = 0; i < column_count; ++i) {
    EncodedColumn encoded = decode_column_payload(ptr, end);
    const std::string name =
        i < table.schema.size() ? table.schema[i].name : std::string{};
    TypedColumn column = decode_encoded_column(encoded, name);
    build_range_index(column);
    table.columns.push_back(std::move(column));
  }

  const uint32_t source_count = read_u32_le(ptr, end);
  table.source_batch_ids.reserve(source_count);
  for (uint32_t i = 0; i < source_count; ++i) {
    table.source_batch_ids.push_back(read_u64_le(ptr, end));
  }
  if (ptr != end) throw_error("table payload has trailing bytes");
  return table;
}

std::vector<uint8_t> serialize_checkpoint(const CheckpointRecord& record) {
  std::vector<uint8_t> out;
  write_u64_le(out, record.checkpoint_sequence);
  write_u64_le(out, record.next_batch_sequence);
  write_u64_le(out, record.wal_generation);
  write_string(out, record.wal_filename);
  write_u32_le(out, static_cast<uint32_t>(record.archives.size()));
  for (const CheckpointArchive& archive : record.archives) {
    write_u64_le(out, archive.archive_id);
    write_string(out, archive.filename);
    write_u64_le(out, archive.row_offset);
    write_u64_le(out, archive.rows);
    write_u32_le(out, static_cast<uint32_t>(archive.source_batch_ids.size()));
    for (uint64_t batch_id : archive.source_batch_ids) {
      write_u64_le(out, batch_id);
    }
  }
  write_u32_le(out, static_cast<uint32_t>(record.archived_batch_ids.size()));
  for (uint64_t batch_id : record.archived_batch_ids) {
    write_u64_le(out, batch_id);
  }
  return out;
}

CheckpointRecord parse_checkpoint(const std::vector<uint8_t>& payload) {
  CheckpointRecord record;
  const uint8_t* ptr = payload.data();
  const uint8_t* end = ptr + payload.size();
  record.checkpoint_sequence = read_u64_le(ptr, end);
  record.next_batch_sequence = read_u64_le(ptr, end);
  record.wal_generation = read_u64_le(ptr, end);
  record.wal_filename = read_string(ptr, end);
  const uint32_t archive_count = read_u32_le(ptr, end);
  record.archives.reserve(archive_count);
  for (uint32_t i = 0; i < archive_count; ++i) {
    CheckpointArchive archive;
    archive.archive_id = read_u64_le(ptr, end);
    archive.filename = read_string(ptr, end);
    archive.row_offset = read_u64_le(ptr, end);
    archive.rows = read_u64_le(ptr, end);
    const uint32_t source_count = read_u32_le(ptr, end);
    archive.source_batch_ids.reserve(source_count);
    for (uint32_t j = 0; j < source_count; ++j) {
      archive.source_batch_ids.push_back(read_u64_le(ptr, end));
    }
    record.archives.push_back(std::move(archive));
  }
  const uint32_t archived_count = read_u32_le(ptr, end);
  record.archived_batch_ids.reserve(archived_count);
  for (uint32_t i = 0; i < archived_count; ++i) {
    record.archived_batch_ids.push_back(read_u64_le(ptr, end));
  }
  if (ptr != end) throw_error("checkpoint payload has trailing bytes");
  return record;
}

namespace {

template <class T>
std::size_t lower_rank(const std::vector<T>& keys,
                       const std::optional<Scalar>& bound, bool inclusive) {
  if (!bound.has_value()) return 0;
  const T value = std::get<T>(*bound);
  if (inclusive) {
    return static_cast<std::size_t>(
        std::lower_bound(keys.begin(), keys.end(), value,
                         [](const T& key, const T& candidate) {
                           return key < candidate;
                         }) -
        keys.begin());
  }
  return static_cast<std::size_t>(
      std::upper_bound(keys.begin(), keys.end(), value,
                       [](const T& candidate, const T& key) {
                         return candidate < key;
                       }) -
      keys.begin());
}

template <class T>
std::size_t upper_rank(const std::vector<T>& keys,
                       const std::optional<Scalar>& bound, bool inclusive) {
  if (!bound.has_value()) return keys.size();
  const T value = std::get<T>(*bound);
  if (inclusive) {
    return static_cast<std::size_t>(
        std::upper_bound(keys.begin(), keys.end(), value,
                         [](const T& candidate, const T& key) {
                           return candidate < key;
                         }) -
        keys.begin());
  }
  return static_cast<std::size_t>(
      std::lower_bound(keys.begin(), keys.end(), value,
                       [](const T& key, const T& candidate) {
                         return key < candidate;
                       }) -
      keys.begin());
}

template <class T>
void apply_numeric_predicate(const Predicate& predicate,
                            const std::vector<T>& keys,
                            const std::vector<uint32_t>& order,
                            Bitmap& bitmap) {
  const std::size_t begin =
      lower_rank<T>(keys, predicate.low, predicate.low_inclusive);
  const std::size_t end =
      upper_rank<T>(keys, predicate.high, predicate.high_inclusive);
  for (std::size_t rank = begin; rank < end && rank < order.size(); ++rank) {
    bitmap.set(order[rank]);
  }
}

}  // namespace

void apply_predicate(const Predicate& predicate, const TypedColumn& column,
                    Bitmap& bitmap) {
  switch (column.type) {
    case ColumnType::Int64:
      apply_numeric_predicate<int64_t>(predicate, column.sorted_int64,
                                       column.sorted_order, bitmap);
      break;
    case ColumnType::UInt64:
      apply_numeric_predicate<uint64_t>(predicate, column.sorted_uint64,
                                        column.sorted_order, bitmap);
      break;
    case ColumnType::Float64:
      apply_numeric_predicate<double>(predicate, column.sorted_float64,
                                      column.sorted_order, bitmap);
      break;
    case ColumnType::String:
      apply_numeric_predicate<std::string>(predicate, column.sorted_string,
                                           column.sorted_order, bitmap);
      break;
  }
}

}  // namespace ps_column_store::internal

#ifndef PSDB_RECORD_H
#define PSDB_RECORD_H

#include <cstddef>
#include <cstdint>

#include "psdb/bytes.h"
#include "psdb/page.h"
#include "psdb/status.h"

namespace psdb {

enum class RowFormat : std::uint8_t {
  compact = 0,
  dynamic = 1,
  compressed = 2,
  redundant = 3,
};

/**
 * One physical field in record order.  `fixed_length != 0` marks a fixed
 * length field; otherwise `max_length` controls the length-array width:
 * <= 255 uses one byte, > 255 uses a self-describing one/two byte entry.
 */
struct FieldSpec {
  std::uint32_t fixed_length = 0;
  std::uint32_t max_length = 0;
  bool nullable = false;

  [[nodiscard]] constexpr bool is_variable() const noexcept {
    return fixed_length == 0;
  }
};

struct RecordLayout {
  const FieldSpec* fields = nullptr;
  std::uint32_t field_count = 0;
  RowFormat format = RowFormat::dynamic;
};

struct RecordHeader {
  std::int16_t next_offset = 0;
  std::uint16_t heap_no = 0;
  std::uint16_t status = 0;
  std::uint8_t n_owned = 0;
  bool deleted = false;
  bool min_rec = false;
};

struct BlobRef {
  std::uint32_t space_id = 0;
  std::uint32_t page_no = 0;
  std::uint32_t offset = 0;
  std::uint64_t length = 0;
};

struct FieldValue {
  std::uint32_t offset = 0;   // relative to page start
  std::uint32_t length = 0;   // local bytes stored in the record
  bool is_null = false;
  bool is_external = false;
  BlobRef blob{};
};

struct RecordDecodeInfo {
  RecordHeader header{};
  std::uint32_t extra_size = 0;
  std::uint32_t null_bitmap_bytes = 0;
  std::uint32_t varlen_bytes = 0;
  std::uint32_t data_end = 0;
};

struct DecodeOptions {
  /// Exclusive upper bound for record payload.  0 means page.size()-8.
  std::uint32_t data_limit = 0;
  /// When nonzero, overflow page numbers are bounds checked against it.
  std::uint32_t file_pages = 0;
  bool validate_blob_refs = true;
};

[[nodiscard]] Status parse_record_header(ByteView page, std::uint32_t origin,
                                        RowFormat format,
                                        RecordHeader& out) noexcept;

/**
 * Decode the compact/DYNAMIC row prefix:
 *   [varlen lengths, reverse field order][null bitmap][5-byte header][data]
 *
 * `out` must have room for layout.field_count entries.  The function performs
 * all arithmetic in 64-bit and validates every byte access.  It never throws.
 */
[[nodiscard]] Status decode_record_fields(
    ByteView page, std::uint32_t origin, const RecordLayout& layout,
    FieldValue* out, std::size_t capacity, DecodeOptions options,
    RecordDecodeInfo& info) noexcept;

[[nodiscard]] Status encode_var_len_entry(std::uint32_t length,
                                          bool is_external,
                                          std::uint8_t* out,
                                          std::uint32_t& bytes_written) noexcept;

using BlobPageReader = Status (*)(void* context, std::uint32_t page_no,
                                  ByteView& page_view) noexcept;

struct BlobChainInfo {
  std::uint32_t pages = 0;
  std::uint32_t bytes = 0;
  bool saw_terminator = false;
};

/**
 * Follow a BLOB/overflow chain starting at `ref`.  `reader` returns a view
 * valid for the duration of the call.  Page-number cycles and malformed
 * chains are reported as errors.
 */
[[nodiscard]] Status validate_blob_chain(
    const BlobRef& ref, std::uint32_t page_size, std::uint32_t file_pages,
    BlobPageReader reader, void* context, BlobChainInfo& out) noexcept;

}  // namespace psdb

#endif  // PSDB_RECORD_H

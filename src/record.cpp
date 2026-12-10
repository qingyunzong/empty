#include "psdb/record.h"

#include <algorithm>

namespace psdb {
namespace {

}  // namespace

Status parse_record_header(ByteView page, std::uint32_t origin,
                           RowFormat format, RecordHeader& out) noexcept {
  if (format == RowFormat::redundant) {
    return status_error(ErrorCode::unsupported_row_format, origin);
  }
  if (origin < kRecNewExtraBytes || origin > page.size()) {
    return status_error(ErrorCode::record_out_of_bounds, origin);
  }

  const std::uint32_t hdr = origin - kRecNewExtraBytes;
  const std::uint8_t info = byte_at(page, hdr);
  const std::uint16_t heap_status = load_be16(page.data() + hdr + 1);
  const std::uint16_t next = load_be16(page.data() + hdr + 3);
  RecordHeader r{};
  r.next_offset = static_cast<std::int16_t>(next);
  r.status = static_cast<std::uint16_t>(heap_status & 0x7u);
  r.heap_no = static_cast<std::uint16_t>(heap_status >> 3);
  r.n_owned = static_cast<std::uint8_t>(info & 0x0Fu);
  r.deleted = (info & kRecInfoDeletedFlag) != 0;
  r.min_rec = (info & kRecInfoMinRecFlag) != 0;
  if (r.status > kRecStatusSupremum) {
    return status_error(ErrorCode::bad_record_header, hdr, r.status);
  }
  out = r;
  return status_ok();
}

Status encode_var_len_entry(std::uint32_t length, bool is_external,
                            std::uint8_t* out,
                            std::uint32_t& bytes_written) noexcept {
  if (out == nullptr) {
    return status_error(ErrorCode::invalid_argument);
  }
  if (length > 0x3FFFu) {
    return status_error(ErrorCode::bad_varlen_array, 0, length);
  }
  if (length <= 0x7Fu && !is_external) {
    out[0] = static_cast<std::uint8_t>(length);
    bytes_written = 1;
    return status_ok();
  }
  // Two-byte form is read high-address byte first by InnoDB:
  //   1exxxxxx xxxxxxxx
  const std::uint8_t high =
      static_cast<std::uint8_t>(0x80u |
                                (is_external ? 0x40u : 0u) |
                                ((length >> 8) & 0x3Fu));
  const std::uint8_t low = static_cast<std::uint8_t>(length & 0xFFu);
  out[0] = high;
  out[1] = low;
  bytes_written = 2;
  return status_ok();
}

Status decode_record_fields(ByteView page, std::uint32_t origin,
                            const RecordLayout& layout, FieldValue* out,
                            std::size_t capacity, DecodeOptions options,
                            RecordDecodeInfo& info) noexcept {
  if (layout.fields == nullptr && layout.field_count != 0) {
    return status_error(ErrorCode::invalid_argument, 0, layout.field_count);
  }
  if (layout.field_count > capacity) {
    return status_error(ErrorCode::invalid_argument, 0, layout.field_count);
  }
  if (layout.format == RowFormat::redundant) {
    return status_error(ErrorCode::unsupported_row_format, origin);
  }

  RecordHeader header{};
  const Status hstatus =
      parse_record_header(page, origin, layout.format, header);
  if (!hstatus.ok()) return hstatus;
  if (header.status != kRecStatusOrdinary &&
      header.status != kRecStatusNodePtr) {
    return status_error(ErrorCode::bad_record_header, origin, header.status);
  }

  const std::uint32_t data_limit =
      options.data_limit != 0 ? options.data_limit
                              : static_cast<std::uint32_t>(page.size()) -
                                    kFilPageDataEnd;
  if (data_limit > page.size() || origin >= data_limit) {
    return status_error(ErrorCode::record_out_of_bounds, origin);
  }

  std::uint32_t nullable_count = 0;
  for (std::uint32_t i = 0; i < layout.field_count; ++i) {
    const FieldSpec& f = layout.fields[i];
    if (f.nullable) ++nullable_count;
    if (!f.is_variable() && f.fixed_length > page.size()) {
      return status_error(ErrorCode::invalid_argument, i, f.fixed_length);
    }
  }

  const std::uint32_t null_bytes = (nullable_count + 7u) / 8u;
  if (origin < kRecNewExtraBytes + null_bytes) {
    return status_error(ErrorCode::bad_null_bitmap, origin, null_bytes);
    }

  // Pointer just below the null bitmap.  The first variable-length field's
  // length entry occupies the byte at [len_cursor - 1].
  std::uint32_t len_cursor = origin - kRecNewExtraBytes - null_bytes;
  if (len_cursor > origin) {
    return status_error(ErrorCode::bad_varlen_array, origin);
  }

  std::uint32_t varlen_bytes = 0;
  std::uint32_t data_offset = origin;
  const std::byte* const base = page.data();

  // Null bits are packed from the byte adjacent to the 5-byte header toward
  // lower addresses.  A shifting mask avoids a division per nullable field.
  std::uint32_t null_pos = origin >= 6 ? origin - 6 : 0;
  std::uint8_t null_mask = 1;

  for (std::uint32_t i = 0; i < layout.field_count; ++i) {
    const FieldSpec& spec = layout.fields[i];
    bool is_null = false;
    if (spec.nullable) {
      is_null = (std::to_integer<std::uint8_t>(base[null_pos]) & null_mask) != 0;
      null_mask = static_cast<std::uint8_t>(null_mask << 1);
      if (null_mask == 0) {
        null_mask = 1;
        --null_pos;
      }
    }

    FieldValue value{};
    value.offset = data_offset;
    value.is_null = is_null;
    std::uint32_t length = 0;
    bool external = false;

    if (!is_null) {
      if (!spec.is_variable()) {
        length = spec.fixed_length;
      } else {
        if (len_cursor == 0) {
          return status_error(ErrorCode::bad_varlen_array, i);
        }
        const std::uint8_t first =
            std::to_integer<std::uint8_t>(base[len_cursor - 1]);
        if (spec.max_length > 255u && (first & 0x80u) != 0) {
          if (len_cursor < 2) {
            return status_error(ErrorCode::bad_varlen_array, i, len_cursor);
          }
          const std::uint8_t second =
              std::to_integer<std::uint8_t>(base[len_cursor - 2]);
          const std::uint16_t raw =
              static_cast<std::uint16_t>((static_cast<std::uint16_t>(first) << 8) |
                                         second);
          length = raw & 0x3FFFu;
          external = (raw & 0x4000u) != 0;
          len_cursor -= 2;
          varlen_bytes += 2;
        } else {
          length = first;
          len_cursor -= 1;
          varlen_bytes += 1;
        }
      }
    }

    value.length = length;
    value.is_external = external;
    if (external) {
      if (!options.validate_blob_refs) {
        // Still expose the local pointer length, but do not dereference it.
        value.blob = BlobRef{};
      } else {
        if (length < kBlobRefSize) {
          return status_error(ErrorCode::bad_blob_reference, origin, length);
        }
        const std::uint32_t ref_off = data_offset + length - kBlobRefSize;
        if (ref_off > page.size() || page.size() - ref_off < kBlobRefSize ||
            ref_off + kBlobRefSize > data_limit) {
          return status_error(ErrorCode::bad_blob_reference, ref_off);
        }
        BlobRef ref{};
        checked_be32(page, ref_off, ref.space_id);
        checked_be32(page, ref_off + 4, ref.page_no);
        checked_be32(page, ref_off + 8, ref.offset);
        checked_be64(page, ref_off + 12, ref.length);
        if (options.file_pages != 0 && ref.page_no >= options.file_pages) {
          return status_error(ErrorCode::bad_blob_reference, ref_off, ref.page_no);
        }
        if (ref.offset >= page.size()) {
          return status_error(ErrorCode::bad_blob_reference, ref_off + 8,
                              ref.offset);
        }
        value.blob = ref;
      }
    }

    if (length > data_limit - data_offset) {
      return status_error(ErrorCode::field_out_of_bounds, data_offset, length);
    }
    data_offset += length;
    out[i] = value;
  }

  info.header = header;
  info.extra_size = kRecNewExtraBytes + null_bytes + varlen_bytes;
  info.null_bitmap_bytes = null_bytes;
  info.varlen_bytes = varlen_bytes;
  info.data_end = data_offset;
  return status_ok();
}

Status validate_blob_chain(const BlobRef& ref, std::uint32_t page_size,
                           std::uint32_t file_pages, BlobPageReader reader,
                           void* context, BlobChainInfo& out) noexcept {
  if (reader == nullptr) {
    return status_error(ErrorCode::invalid_argument);
  }
  if (!is_supported_page_size(page_size)) {
    return status_error(ErrorCode::bad_page_size, 0, page_size);
  }
  if (ref.page_no == kFilNull ||
      (file_pages != 0 && ref.page_no >= file_pages)) {
    return status_error(ErrorCode::bad_blob_reference, 0, ref.page_no);
  }

  BlobChainInfo info{};
  std::uint32_t page_no = ref.page_no;
  std::uint32_t offset = ref.offset;
  const std::uint32_t max_steps = file_pages != 0 ? file_pages : 1u << 20;

  for (std::uint32_t step = 0; step <= max_steps; ++step) {
    if (step == max_steps) {
      return status_error(ErrorCode::blob_chain_cycle, page_no);
    }
    ByteView page{};
    const Status rs = reader(context, page_no, page);
    if (!rs.ok()) return rs;
    if (page.size() != page_size) {
      return status_error(ErrorCode::bad_page_size, 0,
                          static_cast<std::uint32_t>(page.size()));
    }
    if (offset < kFilPageData || offset > page_size ||
        page_size - offset < kBtrBlobHdrData) {
      return status_error(ErrorCode::bad_blob_reference, offset);
    }

    std::uint32_t part_len = 0;
    std::uint32_t next_page = 0;
    checked_be32(page, offset + kBtrBlobHdrPartLen, part_len);
    checked_be32(page, offset + kBtrBlobHdrNextPageNo, next_page);
    if (part_len > page_size - offset - kBtrBlobHdrData) {
      return status_error(ErrorCode::bad_blob_reference, offset, part_len);
    }
    info.pages += 1;
    info.bytes += part_len;
    if (next_page == kFilNull) {
      info.saw_terminator = true;
      out = info;
      return status_ok();
    }
    if (file_pages != 0 && next_page >= file_pages) {
      return status_error(ErrorCode::bad_blob_reference,
                          offset + kBtrBlobHdrNextPageNo, next_page);
    }
    page_no = next_page;
    offset = kFilPageData;
  }

  return status_error(ErrorCode::blob_chain_cycle, page_no);
}

}  // namespace psdb

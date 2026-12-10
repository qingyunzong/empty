#ifndef PSDB_STATUS_H
#define PSDB_STATUS_H

#include <cstdint>

namespace psdb {

enum class ErrorCode : std::uint16_t {
  ok = 0,
  invalid_argument,
  short_buffer,
  bad_page_size,
  bad_page_number,
  page_type_mismatch,
  checksum_mismatch,
  trailer_lsn_mismatch,
  unsupported_row_format,
  corrupt_fil_header,
  corrupt_page_header,
  corrupt_fsp_header,
  corrupt_xdes,
  corrupt_inode,
  bad_list_node,
  bad_page_directory,
  bad_record_header,
  record_cycle,
  record_out_of_bounds,
  record_count_mismatch,
  bad_null_bitmap,
  bad_varlen_array,
  field_out_of_bounds,
  bad_blob_reference,
  blob_chain_cycle,
  io_error,
  file_too_small,
};

const char* error_name(ErrorCode code) noexcept;

struct Status {
  ErrorCode code = ErrorCode::ok;
  std::uint32_t offset = 0;
  std::uint32_t detail = 0;

  [[nodiscard]] constexpr bool ok() const noexcept {
    return code == ErrorCode::ok;
  }

  [[nodiscard]] explicit constexpr operator bool() const noexcept { return ok(); }

  [[nodiscard]] friend constexpr bool operator==(const Status& s,
                                                 ErrorCode c) noexcept {
    return s.code == c;
  }

  [[nodiscard]] friend constexpr bool operator!=(const Status& s,
                                                 ErrorCode c) noexcept {
    return s.code != c;
  }
};

[[nodiscard]] constexpr Status status_ok() noexcept { return Status{}; }

[[nodiscard]] constexpr Status status_error(
    ErrorCode code, std::uint32_t offset = 0,
    std::uint32_t detail = 0) noexcept {
  return Status{code, offset, detail};
}

}  // namespace psdb

#endif  // PSDB_STATUS_H

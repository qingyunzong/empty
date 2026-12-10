#include "psdb/status.h"

namespace psdb {

const char* error_name(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::ok:
      return "ok";
    case ErrorCode::invalid_argument:
      return "invalid argument";
    case ErrorCode::short_buffer:
      return "short buffer";
    case ErrorCode::bad_page_size:
      return "bad page size";
    case ErrorCode::bad_page_number:
      return "page number mismatch";
    case ErrorCode::page_type_mismatch:
      return "page type mismatch";
    case ErrorCode::checksum_mismatch:
      return "CRC32C checksum mismatch";
    case ErrorCode::trailer_lsn_mismatch:
      return "FIL header/trailer LSN mismatch";
    case ErrorCode::unsupported_row_format:
      return "unsupported row format";
    case ErrorCode::corrupt_fil_header:
      return "corrupt FIL header";
    case ErrorCode::corrupt_page_header:
      return "corrupt compact page header";
    case ErrorCode::corrupt_fsp_header:
      return "corrupt FSP header";
    case ErrorCode::corrupt_xdes:
      return "corrupt XDES descriptor";
    case ErrorCode::corrupt_inode:
      return "corrupt INODE entry";
    case ErrorCode::bad_list_node:
      return "bad file-list node";
    case ErrorCode::bad_page_directory:
      return "non-monotonic page directory";
    case ErrorCode::bad_record_header:
      return "bad record header";
    case ErrorCode::record_cycle:
      return "cycle in record chain";
    case ErrorCode::record_out_of_bounds:
      return "record pointer out of bounds";
    case ErrorCode::record_count_mismatch:
      return "record count mismatch";
    case ErrorCode::bad_null_bitmap:
      return "bad null bitmap";
    case ErrorCode::bad_varlen_array:
      return "bad variable-length array";
    case ErrorCode::field_out_of_bounds:
      return "field out of bounds";
    case ErrorCode::bad_blob_reference:
      return "bad overflow/BLOB reference";
    case ErrorCode::blob_chain_cycle:
      return "cycle in overflow page chain";
    case ErrorCode::io_error:
      return "I/O error";
    case ErrorCode::file_too_small:
      return "file too small";
  }
  return "unknown error";
}

}  // namespace psdb

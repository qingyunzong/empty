#include "fwimg/format.hpp"

namespace fwimg {

std::string_view Error::message() const noexcept {
  switch (code) {
    case ErrorCode::none:
      return "no error";
    case ErrorCode::truncated_header:
      return "input ended before the fixed 128-byte header was complete";
    case ErrorCode::bad_magic:
      return "bad container magic";
    case ErrorCode::unsupported_version:
      return "unsupported container format version";
    case ErrorCode::unsupported_header_size:
      return "unsupported header size";
    case ErrorCode::header_checksum_mismatch:
      return "header CRC32C mismatch";
    case ErrorCode::reserved_field_nonzero:
      return "reserved field is not zero";
    case ErrorCode::invalid_image_size:
      return "declared image size is smaller than the header";
    case ErrorCode::invalid_flags:
      return "unknown flags or inconsistent signature declaration";
    case ErrorCode::conflicting_flags:
      return "mutually exclusive flags are both set";
    case ErrorCode::rollback_detected:
      return "image generation is below the anti-rollback minimum";
    case ErrorCode::too_many_partitions:
      return "partition count exceeds the configured parser limit";
    case ErrorCode::invalid_partition_table:
      return "partition table range or entry size is invalid";
    case ErrorCode::partition_out_of_bounds:
      return "partition data range is outside the declared image";
    case ErrorCode::hash_region_out_of_bounds:
      return "declared hash region is outside the declared image";
    case ErrorCode::signature_out_of_bounds:
      return "declared signature region is outside the declared image";
    case ErrorCode::partition_overlap:
      return "two declared regions overlap";
    case ErrorCode::duplicate_partition_id:
      return "partition id is duplicated";
    case ErrorCode::truncated_image:
      return "input ended before the declared image size";
    case ErrorCode::trailing_data:
      return "unsigned data follows the declared end of the image";
  }
  return "unknown error";
}

}  // namespace fwimg

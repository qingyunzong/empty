#include "sqlite_recovery/diagnostic.hpp"

#include <sstream>

namespace sqlite_recovery {

std::string_view error_code_name(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::none: return "none";
    case ErrorCode::io_error: return "io_error";
    case ErrorCode::short_read: return "short_read";
    case ErrorCode::file_too_small: return "file_too_small";
    case ErrorCode::invalid_database_header: return "invalid_database_header";
    case ErrorCode::invalid_page_size: return "invalid_page_size";
    case ErrorCode::invalid_reserved_size: return "invalid_reserved_size";
    case ErrorCode::page_out_of_range: return "page_out_of_range";
    case ErrorCode::truncated_page: return "truncated_page";
    case ErrorCode::invalid_page_type: return "invalid_page_type";
    case ErrorCode::invalid_page_header: return "invalid_page_header";
    case ErrorCode::cell_pointer_array_overflow: return "cell_pointer_array_overflow";
    case ErrorCode::cell_pointer_out_of_range: return "cell_pointer_out_of_range";
    case ErrorCode::cell_pointer_overlap: return "cell_pointer_overlap";
    case ErrorCode::cell_extent_overflow: return "cell_extent_overflow";
    case ErrorCode::cell_overlap: return "cell_overlap";
    case ErrorCode::cell_content_start_invalid: return "cell_content_start_invalid";
    case ErrorCode::varint_truncated: return "varint_truncated";
    case ErrorCode::varint_overflow: return "varint_overflow";
    case ErrorCode::payload_too_large: return "payload_too_large";
    case ErrorCode::payload_truncated: return "payload_truncated";
    case ErrorCode::overflow_pointer_truncated: return "overflow_pointer_truncated";
    case ErrorCode::overflow_page_out_of_range: return "overflow_page_out_of_range";
    case ErrorCode::overflow_chain_truncated: return "overflow_chain_truncated";
    case ErrorCode::overflow_chain_cycle: return "overflow_chain_cycle";
    case ErrorCode::overflow_page_reused: return "overflow_page_reused";
    case ErrorCode::too_many_overflow_pages: return "too_many_overflow_pages";
    case ErrorCode::freeblock_out_of_range: return "freeblock_out_of_range";
    case ErrorCode::freeblock_bad_size: return "freeblock_bad_size";
    case ErrorCode::freeblock_overlap: return "freeblock_overlap";
    case ErrorCode::freeblock_cycle: return "freeblock_cycle";
    case ErrorCode::freeblock_out_of_order: return "freeblock_out_of_order";
    case ErrorCode::invalid_record_header: return "invalid_record_header";
    case ErrorCode::record_header_overflow: return "record_header_overflow";
    case ErrorCode::record_header_mismatch: return "record_header_mismatch";
    case ErrorCode::record_too_many_fields: return "record_too_many_fields";
    case ErrorCode::invalid_serial_type: return "invalid_serial_type";
    case ErrorCode::record_field_overflow: return "record_field_overflow";
    case ErrorCode::record_payload_mismatch: return "record_payload_mismatch";
    case ErrorCode::record_truncated: return "record_truncated";
    case ErrorCode::invalid_interior_child: return "invalid_interior_child";
    case ErrorCode::btree_page_cycle: return "btree_page_cycle";
    case ErrorCode::btree_page_reused: return "btree_page_reused";
    case ErrorCode::btree_depth_exceeded: return "btree_depth_exceeded";
    case ErrorCode::btree_page_limit: return "btree_page_limit";
    case ErrorCode::invalid_root_page: return "invalid_root_page";
    case ErrorCode::invalid_argument: return "invalid_argument";
    }
    return "unknown";
}

std::string Diagnostic::to_string() const {
    std::ostringstream out;
    out << error_code_name(code);
    if (page != 0) {
        out << " at page " << page << " offset " << page_offset;
    } else if (page_offset != 0) {
        out << " at offset " << page_offset;
    }
    if (cell_index != kNoCell) {
        out << " cell " << cell_index;
    }
    if (file_offset != 0) {
        out << " (file byte " << file_offset << ')';
    }
    if (related != 0) {
        out << " related=" << related;
    }
    if (!detail.empty()) {
        out << ": " << detail;
    }
    return out.str();
}

} // namespace sqlite_recovery

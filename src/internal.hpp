#pragma once

#include "sqlite_recovery/page.hpp"

#include <cstdint>
#include <span>

namespace sqlite_recovery::detail {

[[nodiscard]] Result<DatabaseHeader> parse_database_header(
    std::span<const std::uint8_t> first_page,
    std::uint64_t file_offset);

[[nodiscard]] Result<BtreePage> parse_btree_page(
    PageRef page,
    std::uint32_t usable_size,
    std::uint64_t max_payload_bytes,
    std::uint64_t file_base_offset);

[[nodiscard]] Result<CellInfo> parse_cell_at(
    const BtreePage& page,
    std::uint16_t cell_index,
    std::uint32_t usable_size,
    std::uint64_t max_payload_bytes,
    std::uint64_t file_base_offset);

[[nodiscard]] std::uint32_t local_payload_size(
    std::uint64_t payload_size,
    std::uint32_t usable_size,
    bool table_leaf) noexcept;

[[nodiscard]] Diagnostic locate(ErrorCode code,
                                std::uint32_t page,
                                std::uint32_t page_offset,
                                std::uint64_t file_base,
                                std::uint32_t cell_index = kNoCell,
                                std::string detail = {});

} // namespace sqlite_recovery::detail

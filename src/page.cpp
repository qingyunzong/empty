#include "internal.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace sqlite_recovery::detail {

namespace {

constexpr std::size_t kDatabaseHeaderSize = 100;
constexpr std::size_t kMinimumUsableSize = 480;
constexpr char kMagic[16] = {'S', 'Q', 'L', 'i', 't', 'e', ' ', 'f',
                            'o', 'r', 'm', 'a', 't', ' ', '3', '\0'};

std::uint16_t read_be16(std::span<const std::uint8_t> data, std::size_t offset) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(data[offset]) << 8u) |
        static_cast<std::uint16_t>(data[offset + 1u]));
}

std::uint32_t read_be32(std::span<const std::uint8_t> data, std::size_t offset) {
    return (static_cast<std::uint32_t>(data[offset]) << 24u) |
           (static_cast<std::uint32_t>(data[offset + 1u]) << 16u) |
           (static_cast<std::uint32_t>(data[offset + 2u]) << 8u) |
           static_cast<std::uint32_t>(data[offset + 3u]);
}

bool is_power_of_two(std::uint32_t value) noexcept {
    return value != 0u && (value & (value - 1u)) == 0u;
}

Diagnostic at(ErrorCode code,
              std::uint32_t page,
              std::uint32_t page_offset,
              std::uint64_t file_base,
              std::uint32_t cell_index,
              std::string detail) {
    Diagnostic diagnostic = make_diagnostic(code, page, page_offset, std::move(detail),
                                            cell_index);
    diagnostic.file_offset = file_base + page_offset;
    return diagnostic;
}

struct Extent {
    std::uint32_t start = 0;
    std::uint32_t end = 0;
    std::uint16_t index = 0;
};

bool overlaps(std::uint64_t left_start,
              std::uint64_t left_end,
              std::uint64_t right_start,
              std::uint64_t right_end) noexcept {
    return left_start < right_end && right_start < left_end;
}

} // namespace

Diagnostic locate(ErrorCode code,
                  std::uint32_t page,
                  std::uint32_t page_offset,
                  std::uint64_t file_base,
                  std::uint32_t cell_index,
                  std::string detail) {
    return at(code, page, page_offset, file_base, cell_index, std::move(detail));
}

Result<DatabaseHeader> parse_database_header(std::span<const std::uint8_t> first_page,
                                             std::uint64_t file_offset) {
    if (first_page.size() < kDatabaseHeaderSize) {
        return at(ErrorCode::file_too_small, 1, 0, file_offset, kNoCell,
                  "SQLite database header requires 100 bytes");
    }
    for (std::size_t i = 0; i < sizeof(kMagic); ++i) {
        if (first_page[i] != static_cast<std::uint8_t>(kMagic[i])) {
            return at(ErrorCode::invalid_database_header, 1, static_cast<std::uint32_t>(i),
                      file_offset, kNoCell, "bad SQLite format 3 magic");
        }
    }

    std::uint32_t page_size = read_be16(first_page, 16);
    if (page_size == 1u) {
        page_size = kMaxPageSize;
    }
    if (page_size < kMinPageSize || page_size > kMaxPageSize ||
        !is_power_of_two(page_size)) {
        return at(ErrorCode::invalid_page_size, 1, 16, file_offset, kNoCell,
                  "page size " + std::to_string(page_size) +
                      " is not a supported power of two");
    }
    const std::uint32_t reserved = first_page[20];
    if (reserved >= page_size || page_size - reserved < kMinimumUsableSize) {
        return at(ErrorCode::invalid_reserved_size, 1, 20, file_offset, kNoCell,
                  "reserved byte count " + std::to_string(reserved) +
                      " leaves an unusable page");
    }

    DatabaseHeader header;
    header.page_size = page_size;
    header.reserved_bytes = reserved;
    header.usable_size = page_size - reserved;
    header.write_version = first_page[18];
    header.read_version = first_page[19];
    header.max_payload_fraction = first_page[21];
    header.min_payload_fraction = first_page[22];
    header.leaf_payload_fraction = first_page[23];
    header.change_counter = read_be32(first_page, 24);
    header.database_size_pages = read_be32(first_page, 28);
    header.freelist_trunk_page = read_be32(first_page, 32);
    header.freelist_page_count = read_be32(first_page, 36);
    header.schema_cookie = read_be32(first_page, 40);
    header.schema_format = read_be32(first_page, 44);
    header.default_cache_size = read_be32(first_page, 48);
    header.largest_root_page = read_be32(first_page, 52);
    header.text_encoding = read_be32(first_page, 56);
    header.user_version = read_be32(first_page, 60);
    header.incremental_vacuum = read_be32(first_page, 64);
    header.application_id = read_be32(first_page, 68);
    header.version_valid_for = read_be32(first_page, 92);
    header.sqlite_version_number = read_be32(first_page, 96);

    return header;
}

std::uint32_t local_payload_size(std::uint64_t payload_size,
                                 std::uint32_t usable_size,
                                 bool table_leaf) noexcept {
    const std::uint64_t usable = usable_size;
    const std::uint64_t min_local = ((usable - 12u) * 32u) / 255u - 23u;
    const std::uint64_t max_local =
        table_leaf ? usable - 35u : ((usable - 12u) * 64u) / 255u - 23u;

    if (payload_size <= max_local) {
        return static_cast<std::uint32_t>(payload_size);
    }

    const std::uint64_t payload_per_overflow = usable - 4u;
    const std::uint64_t local =
        min_local + (payload_size - min_local) % payload_per_overflow;
    return static_cast<std::uint32_t>(local > max_local ? min_local : local);
}

Result<CellInfo> parse_cell_at(const BtreePage& page,
                               std::uint16_t cell_index,
                               std::uint32_t usable_size,
                               std::uint64_t max_payload_bytes,
                               std::uint64_t file_base_offset) {
    const auto& bytes = page.page.bytes();
    const std::uint32_t page_number = page.page.number();
    if (cell_index >= page.cell_offsets.size()) {
        return at(ErrorCode::invalid_argument, page_number, page.header_offset, file_base_offset,
                  cell_index, "cell index is outside the cell pointer array");
    }

    const std::uint32_t cell_offset = page.cell_offsets[cell_index];
    const auto cell_location = [&](std::uint32_t offset, std::string detail) {
        return at(ErrorCode::invalid_page_header, page_number, offset, file_base_offset,
                  cell_index, std::move(detail));
    };

    if (cell_offset < page.content_start || cell_offset >= usable_size) {
        return at(ErrorCode::cell_pointer_out_of_range, page_number, cell_offset,
                  file_base_offset, cell_index, "cell offset is outside the cell content area");
    }

    const std::span<const std::uint8_t> available = bytes.first(usable_size);
    const Diagnostic location =
        at(ErrorCode::none, page_number, cell_offset, file_base_offset, cell_index, {});

    CellInfo cell;
    cell.page = page.page;
    cell.page_number = page_number;
    cell.cell_index = cell_index;
    cell.page_type = page.type;
    cell.offset = cell_offset;

    std::uint32_t cursor = cell_offset;

    if (is_interior(page.type)) {
        if (static_cast<std::uint64_t>(cursor) + 4u > usable_size) {
            return cell_location(cursor, "interior cell child pointer is truncated");
        }
        cell.has_left_child = true;
        cell.left_child = read_be32(available, cursor);
        cursor += 4u;
        if (cell.left_child == 0u) {
            return at(ErrorCode::invalid_interior_child, page_number, cursor - 4u,
                      file_base_offset, cell_index, "interior cell has a zero child page");
        }
    }

    if (is_table(page.type) && page.type == PageType::leaf_table) {
        auto payload_varint = read_varint_bounded(available, cursor, max_payload_bytes, location);
        if (!payload_varint) {
            return payload_varint.diagnostic();
        }
        cell.payload_size = payload_varint.value().varint.value;
        cursor = payload_varint.value().next_offset;

        auto rowid_varint = read_varint(available, cursor, location);
        if (!rowid_varint) {
            return rowid_varint.diagnostic();
        }
        cell.has_rowid = true;
        cell.rowid = std::bit_cast<std::int64_t>(rowid_varint.value().varint.value);
        cursor = rowid_varint.value().next_offset;
    } else if (page.type == PageType::interior_table) {
        auto rowid_varint = read_varint(available, cursor, location);
        if (!rowid_varint) {
            return rowid_varint.diagnostic();
        }
        cell.has_rowid = true;
        cell.rowid = std::bit_cast<std::int64_t>(rowid_varint.value().varint.value);
        cursor = rowid_varint.value().next_offset;
    } else {
        auto payload_varint = read_varint_bounded(available, cursor, max_payload_bytes, location);
        if (!payload_varint) {
            return payload_varint.diagnostic();
        }
        cell.payload_size = payload_varint.value().varint.value;
        cursor = payload_varint.value().next_offset;
    }

    cell.header_end = cursor;
    const bool has_payload = page.type != PageType::interior_table;
    if (!has_payload) {
        cell.end = cursor;
        if (cell.end > usable_size) {
            return at(ErrorCode::cell_extent_overflow, page_number, cell_offset,
                      file_base_offset, cell_index, "cell header extends beyond usable page");
        }
        return cell;
    }

    const std::uint32_t local =
        local_payload_size(cell.payload_size, usable_size, page.type == PageType::leaf_table);
    cell.local_payload_size = local;
    cell.local_payload_offset = cursor;
    cell.has_overflow = local < cell.payload_size;

    std::uint64_t end = static_cast<std::uint64_t>(cursor) + local;
    if (cell.has_overflow) {
        end += 4u;
    }
    if (end > usable_size) {
        return at(ErrorCode::cell_extent_overflow, page_number, cell_offset,
                  file_base_offset, cell_index,
                  "cell payload/overflow pointer extends beyond usable page");
    }
    cell.end = static_cast<std::uint32_t>(end);

    if (cell.has_overflow) {
        cell.first_overflow_page =
            read_be32(available, static_cast<std::size_t>(cursor) + local);
    }

    return cell;
}

Result<BtreePage> parse_btree_page(PageRef page_ref,
                                   std::uint32_t usable_size,
                                   std::uint64_t max_payload_bytes,
                                   std::uint64_t file_base_offset) {
    if (!page_ref.valid()) {
        return at(ErrorCode::invalid_argument, 0, 0, file_base_offset, kNoCell,
                  "invalid page reference");
    }

    const auto& bytes = page_ref.bytes();
    const std::uint32_t page_number = page_ref.number();
    if (bytes.size() < usable_size) {
        return at(ErrorCode::truncated_page, page_number, 0, file_base_offset, kNoCell,
                  "page is shorter than the usable page size");
    }

    BtreePage page;
    page.page = page_ref;
    page.header_offset = page_number == 1u ? kDatabaseHeaderSize : 0u;
    const std::uint32_t header = page.header_offset;
    if (static_cast<std::uint64_t>(header) + 8u > usable_size) {
        return at(ErrorCode::invalid_page_header, page_number, header, file_base_offset, kNoCell,
                  "B-tree header does not fit in the usable page");
    }

    const std::uint8_t raw_type = bytes[header];
    switch (raw_type) {
    case 2: page.type = PageType::interior_table; break;
    case 5: page.type = PageType::interior_index; break;
    case 10: page.type = PageType::leaf_table; break;
    case 13: page.type = PageType::leaf_index; break;
    default:
        return at(ErrorCode::invalid_page_type, page_number, header, file_base_offset, kNoCell,
                  "unknown B-tree page type " + std::to_string(raw_type));
    }

    page.first_freeblock = read_be16(bytes, header + 1u);
    page.cell_count = read_be16(bytes, header + 3u);
    const std::uint32_t raw_content_start = read_be16(bytes, header + 5u);
    page.content_start = raw_content_start == 0u ? kMaxPageSize : raw_content_start;
    page.fragmented_free_bytes = bytes[header + 7u];

    const std::uint32_t header_size = is_interior(page.type) ? 12u : 8u;
    if (static_cast<std::uint64_t>(header) + header_size > usable_size) {
        return at(ErrorCode::invalid_page_header, page_number, header, file_base_offset, kNoCell,
                  "B-tree header size exceeds usable page");
    }
    if (is_interior(page.type)) {
        page.right_child = read_be32(bytes, header + 8u);
        if (page.right_child == 0u) {
            return at(ErrorCode::invalid_interior_child, page_number, header + 8u,
                      file_base_offset, kNoCell, "interior page has a zero right-child page");
        }
    }

    if (page.content_start > usable_size) {
        return at(ErrorCode::cell_content_start_invalid, page_number, header + 5u,
                  file_base_offset, kNoCell,
                  "cell content start " + std::to_string(page.content_start) +
                      " exceeds usable size " + std::to_string(usable_size));
    }

    const std::uint64_t pointer_begin = static_cast<std::uint64_t>(header) + header_size;
    const std::uint64_t pointer_end = pointer_begin + static_cast<std::uint64_t>(page.cell_count) * 2u;
    if (pointer_end > usable_size || pointer_end > page.content_start) {
        return at(ErrorCode::cell_pointer_array_overflow, page_number,
                  static_cast<std::uint32_t>(std::min<std::uint64_t>(pointer_begin, usable_size)),
                  file_base_offset, kNoCell,
                  "cell pointer array [" + std::to_string(pointer_begin) + ", " +
                      std::to_string(pointer_end) + ") overlaps content start " +
                      std::to_string(page.content_start));
    }

    page.cell_offsets.reserve(page.cell_count);
    for (std::uint32_t i = 0; i < page.cell_count; ++i) {
        const std::uint32_t pointer_location = static_cast<std::uint32_t>(pointer_begin + i * 2u);
        const std::uint32_t cell_offset = read_be16(bytes, pointer_location);
        page.cell_offsets.push_back(static_cast<std::uint16_t>(cell_offset));
    }

    std::vector<Extent> extents;
    extents.reserve(page.cell_count);
    for (std::uint32_t i = 0; i < page.cell_count; ++i) {
        auto cell = parse_cell_at(page, static_cast<std::uint16_t>(i), usable_size,
                                  max_payload_bytes, file_base_offset);
        if (!cell) {
            return cell.diagnostic();
        }
        extents.push_back(Extent{cell.value().offset, cell.value().end,
                                  static_cast<std::uint16_t>(i)});
    }

    std::sort(extents.begin(), extents.end(), [](const Extent& left, const Extent& right) {
        return left.start < right.start || (left.start == right.start && left.index < right.index);
    });
    for (std::size_t i = 0; i < extents.size(); ++i) {
        if (i > 0u) {
            const Extent& previous = extents[i - 1u];
            const Extent& current = extents[i];
            if (current.start == previous.start) {
                return at(ErrorCode::cell_pointer_overlap, page_number, current.start,
                          file_base_offset, current.index,
                          "cell " + std::to_string(current.index) + " duplicates cell " +
                              std::to_string(previous.index));
            }
            if (previous.end > current.start) {
                return at(ErrorCode::cell_overlap, page_number, current.start, file_base_offset,
                          current.index,
                          "cell " + std::to_string(current.index) + " overlaps cell " +
                              std::to_string(previous.index) + " ending at " +
                              std::to_string(previous.end));
            }
        }
    }

    if (page.first_freeblock != 0u) {
        std::uint32_t current = page.first_freeblock;
        std::uint32_t previous_end = 0u;
        std::uint32_t previous_offset = 0u;
        std::set<std::uint32_t> visited;
        while (current != 0u) {
            if (!visited.insert(current).second) {
                return at(ErrorCode::freeblock_cycle, page_number, current, file_base_offset,
                          kNoCell,
                          "freeblock chain revisits offset " + std::to_string(current));
            }
            if (current < page.content_start || current >= usable_size) {
                return at(ErrorCode::freeblock_out_of_range, page_number, current,
                          file_base_offset, kNoCell,
                          "freeblock offset is outside the cell content area");
            }
            if (static_cast<std::uint64_t>(current) + 4u > usable_size) {
                return at(ErrorCode::freeblock_out_of_range, page_number, current,
                          file_base_offset, kNoCell, "freeblock header crosses usable page end");
            }

            const std::uint32_t next = read_be16(bytes, current);
            const std::uint32_t size = read_be16(bytes, current + 2u);
            if (size < 4u) {
                return at(ErrorCode::freeblock_bad_size, page_number, current + 2u,
                          file_base_offset, kNoCell,
                          "freeblock size " + std::to_string(size) + " is below 4");
            }
            if (static_cast<std::uint64_t>(current) + size > usable_size) {
                return at(ErrorCode::freeblock_out_of_range, page_number, current,
                          file_base_offset, kNoCell,
                          "freeblock extent crosses usable page end");
            }

            if (previous_offset != 0u && current < previous_end) {
                return at(ErrorCode::freeblock_overlap, page_number, current, file_base_offset,
                          kNoCell,
                          "freeblock at " + std::to_string(current) +
                              " overlaps previous freeblock ending at " +
                              std::to_string(previous_end));
            }
            if (previous_offset != 0u && current <= previous_offset) {
                return at(ErrorCode::freeblock_out_of_order, page_number, current,
                          file_base_offset, kNoCell,
                          "freeblock chain is not strictly increasing");
            }

            for (const Extent& extent : extents) {
                if (overlaps(current, static_cast<std::uint64_t>(current) + size,
                             extent.start, extent.end)) {
                    return at(ErrorCode::freeblock_overlap, page_number, current,
                              file_base_offset, extent.index,
                              "freeblock [" + std::to_string(current) + ", " +
                                  std::to_string(current + size) + ") overlaps cell " +
                                  std::to_string(extent.index) + " [" +
                                  std::to_string(extent.start) + ", " +
                                  std::to_string(extent.end) + ")");
                }
            }

            if (next != 0u) {
                if (next < page.content_start || next >= usable_size) {
                    return at(ErrorCode::freeblock_out_of_range, page_number, current,
                              file_base_offset, kNoCell,
                              "freeblock next pointer " + std::to_string(next) +
                                  " is outside the cell content area");
                }
                if (next <= current) {
                    return at(ErrorCode::freeblock_cycle, page_number, current,
                              file_base_offset, kNoCell,
                              "freeblock next pointer " + std::to_string(next) +
                                  " does not advance from " + std::to_string(current));
                }
            }

            page.freeblocks.push_back(Freeblock{current, size, next});
            previous_offset = current;
            previous_end = static_cast<std::uint32_t>(
                static_cast<std::uint64_t>(current) + size);
            current = next;
        }
    }

    return page;
}

} // namespace sqlite_recovery::detail

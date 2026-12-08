#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fixture {

inline void put_be16(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value >> 8u);
    bytes[offset + 1u] = static_cast<std::uint8_t>(value);
}

inline void put_be32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value >> 24u);
    bytes[offset + 1u] = static_cast<std::uint8_t>(value >> 16u);
    bytes[offset + 2u] = static_cast<std::uint8_t>(value >> 8u);
    bytes[offset + 3u] = static_cast<std::uint8_t>(value);
}

inline void append_be32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 24u));
    bytes.push_back(static_cast<std::uint8_t>(value >> 16u));
    bytes.push_back(static_cast<std::uint8_t>(value >> 8u));
    bytes.push_back(static_cast<std::uint8_t>(value));
}

inline void append_varint(std::vector<std::uint8_t>& bytes, std::uint64_t value) {
    std::array<std::uint8_t, 9> encoded{};
    unsigned count = 0u;
    if ((value & 0xff00000000000000ull) != 0u) {
        encoded[8] = static_cast<std::uint8_t>(value & 0xffu);
        value >>= 8u;
        count = 8u;
    }
    for (unsigned i = count; i > 0u; --i) {
        encoded[i - 1u] = static_cast<std::uint8_t>((value & 0x7fu) | 0x80u);
        value >>= 7u;
    }
    if (count == 8u) {
        for (unsigned i = 0; i < 8u; ++i) {
            bytes.push_back(encoded[i]);
        }
        bytes.push_back(encoded[8]);
        return;
    }
    while (value >= 0x80u) {
        bytes.push_back(static_cast<std::uint8_t>((value & 0x7fu) | 0x80u));
        value >>= 7u;
    }
    bytes.push_back(static_cast<std::uint8_t>(value));
}

inline std::vector<std::uint8_t> varint_bytes(std::uint64_t value) {
    std::vector<std::uint8_t> result;
    append_varint(result, value);
    return result;
}

inline unsigned varint_length(std::uint64_t value) {
    unsigned length = 1u;
    while (value >= 0x80u) {
        value >>= 7u;
        ++length;
    }
    return length;
}

inline std::uint32_t local_payload_size(std::uint64_t payload,
                                        std::uint32_t usable,
                                        bool table_leaf) {
    const std::uint64_t minimum = ((static_cast<std::uint64_t>(usable) - 12u) * 32u) / 255u - 23u;
    const std::uint64_t maximum =
        table_leaf ? static_cast<std::uint64_t>(usable) - 35u
                   : ((static_cast<std::uint64_t>(usable) - 12u) * 64u) / 255u - 23u;
    if (payload <= maximum) {
        return static_cast<std::uint32_t>(payload);
    }
    const std::uint64_t chunk = static_cast<std::uint64_t>(usable) - 4u;
    const std::uint64_t local = minimum + (payload - minimum) % chunk;
    return static_cast<std::uint32_t>(local > maximum ? minimum : local);
}

inline std::vector<std::uint8_t> make_record(
    const std::vector<std::uint64_t>& serial_types,
    const std::vector<std::uint8_t>& data) {
    std::vector<std::uint8_t> serials;
    for (std::uint64_t serial : serial_types) {
        append_varint(serials, serial);
    }

    std::uint64_t header_size = serials.size() + 1u;
    for (;;) {
        const std::uint64_t candidate = serials.size() + varint_length(header_size);
        if (candidate == header_size) {
            break;
        }
        header_size = candidate;
    }

    std::vector<std::uint8_t> record;
    append_varint(record, header_size);
    record.insert(record.end(), serials.begin(), serials.end());
    record.insert(record.end(), data.begin(), data.end());
    return record;
}

inline std::uint64_t text_serial(std::size_t length) {
    return 13u + 2u * static_cast<std::uint64_t>(length);
}

inline std::uint64_t blob_serial(std::size_t length) {
    return 12u + 2u * static_cast<std::uint64_t>(length);
}

inline void append_text(std::vector<std::uint8_t>& data, std::string_view text) {
    data.insert(data.end(), text.begin(), text.end());
}

inline void append_i16(std::vector<std::uint8_t>& data, std::int16_t value) {
    data.push_back(static_cast<std::uint8_t>(static_cast<std::uint16_t>(value) >> 8u));
    data.push_back(static_cast<std::uint8_t>(value));
}

inline void append_i24(std::vector<std::uint8_t>& data, std::int32_t value) {
    data.push_back(static_cast<std::uint8_t>(value >> 16u));
    data.push_back(static_cast<std::uint8_t>(value >> 8u));
    data.push_back(static_cast<std::uint8_t>(value));
}

inline void append_i32(std::vector<std::uint8_t>& data, std::int32_t value) {
    append_be32(data, static_cast<std::uint32_t>(value));
}

inline void append_i64(std::vector<std::uint8_t>& data, std::int64_t value) {
    const std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
    for (int shift = 56; shift >= 0; shift -= 8) {
        data.push_back(static_cast<std::uint8_t>(bits >> shift));
    }
}

inline void append_f64(std::vector<std::uint8_t>& data, double value) {
    const std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
    for (int shift = 56; shift >= 0; shift -= 8) {
        data.push_back(static_cast<std::uint8_t>(bits >> shift));
    }
}

struct DatabaseImage {
    std::uint32_t page_size = 512u;
    std::uint32_t usable_size = 512u;
    std::vector<std::vector<std::uint8_t>> pages;

    static DatabaseImage create(std::uint32_t page_size, std::uint32_t page_count) {
        DatabaseImage image;
        image.page_size = page_size;
        image.usable_size = page_size;
        image.pages.assign(page_count, std::vector<std::uint8_t>(page_size, 0u));

        auto& header = image.pages[0];
        const char magic[16] = {'S', 'Q', 'L', 'i', 't', 'e', ' ', 'f',
                                'o', 'r', 'm', 'a', 't', ' ', '3', '\0'};
        std::copy_n(magic, 16, header.data());
        put_be16(header, 16u, page_size == 65536u ? 1u : page_size);
        header[18] = 1u;
        header[19] = 1u;
        header[20] = 0u;
        header[21] = 64u;
        header[22] = 32u;
        header[23] = 32u;
        put_be32(header, 24u, 1u);
        put_be32(header, 28u, page_count);
        put_be32(header, 44u, 4u);
        put_be32(header, 56u, 1u);
        put_be32(header, 96u, 3040000u);
        return image;
    }

    std::vector<std::uint8_t>& page(std::uint32_t page_number) {
        return pages.at(page_number - 1u);
    }

    const std::vector<std::uint8_t>& page(std::uint32_t page_number) const {
        return pages.at(page_number - 1u);
    }

    std::uint32_t header_offset(std::uint32_t page_number) const {
        return page_number == 1u ? 100u : 0u;
    }

    std::vector<std::uint8_t> bytes() const {
        std::vector<std::uint8_t> result;
        result.reserve(pages.size() * page_size);
        for (const auto& page : pages) {
            result.insert(result.end(), page.begin(), page.end());
        }
        return result;
    }
};

struct FreeblockSpec {
    std::uint16_t offset = 0;
    std::uint16_t size = 0;
};

inline bool ranges_overlap(std::uint32_t a_start,
                           std::uint32_t a_end,
                           std::uint32_t b_start,
                           std::uint32_t b_end) {
    return a_start < b_end && b_start < a_end;
}

inline void set_leaf_page(DatabaseImage& image,
                          std::uint32_t page_number,
                          const std::vector<std::vector<std::uint8_t>>& cells,
                          std::vector<FreeblockSpec> freeblocks = {},
                          std::uint32_t content_start_override = 0u) {
    auto& page = image.page(page_number);
    const std::uint32_t header = image.header_offset(page_number);
    const std::uint32_t usable = image.usable_size;
    page[header] = 10u;

    std::vector<std::uint16_t> offsets(cells.size());
    std::uint32_t cursor = usable;
    for (std::size_t i = 0; i < cells.size(); ++i) {
        cursor -= static_cast<std::uint32_t>(cells[i].size());
        offsets[i] = static_cast<std::uint16_t>(cursor);
        std::copy(cells[i].begin(), cells[i].end(), page.begin() + cursor);
    }

    const std::uint32_t content_start =
        content_start_override != 0u ? content_start_override
                                     : (cells.empty() ? usable : cursor);
    const std::uint32_t pointer_begin = header + 8u;
    const std::uint32_t pointer_end = pointer_begin + static_cast<std::uint32_t>(cells.size()) * 2u;

    put_be16(page, header + 3u, static_cast<std::uint32_t>(cells.size()));
    put_be16(page, header + 5u, content_start == 65536u ? 0u : content_start);
    page[header + 7u] = 0u;

    std::vector<FreeblockSpec> ordered = std::move(freeblocks);
    std::sort(ordered.begin(), ordered.end(), [](const FreeblockSpec& left, const FreeblockSpec& right) {
        return left.offset < right.offset;
    });
    put_be16(page, header + 1u, ordered.empty() ? 0u : ordered.front().offset);
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        const std::uint16_t next = i + 1u < ordered.size() ? ordered[i + 1u].offset : 0u;
        put_be16(page, ordered[i].offset, next);
        put_be16(page, ordered[i].offset + 2u, ordered[i].size);
    }

    for (std::size_t i = 0; i < cells.size(); ++i) {
        put_be16(page, pointer_begin + static_cast<std::uint32_t>(i) * 2u, offsets[i]);
    }
    (void)pointer_end;
}

inline void set_leaf_page_at(DatabaseImage& image,
                             std::uint32_t page_number,
                             const std::vector<std::vector<std::uint8_t>>& cells,
                             const std::vector<std::uint16_t>& offsets,
                             std::uint16_t content_start,
                             std::vector<FreeblockSpec> freeblocks = {}) {
    auto& page = image.page(page_number);
    const std::uint32_t header = image.header_offset(page_number);
    page[header] = 10u;
    for (std::size_t i = 0; i < cells.size(); ++i) {
        std::copy(cells[i].begin(), cells[i].end(), page.begin() + offsets[i]);
    }
    put_be16(page, header + 3u, static_cast<std::uint32_t>(cells.size()));
    put_be16(page, header + 5u, content_start);
    page[header + 7u] = 0u;

    std::sort(freeblocks.begin(), freeblocks.end(), [](const FreeblockSpec& left, const FreeblockSpec& right) {
        return left.offset < right.offset;
    });
    put_be16(page, header + 1u, freeblocks.empty() ? 0u : freeblocks.front().offset);
    for (std::size_t i = 0; i < freeblocks.size(); ++i) {
        const std::uint16_t next = i + 1u < freeblocks.size() ? freeblocks[i + 1u].offset : 0u;
        put_be16(page, freeblocks[i].offset, next);
        put_be16(page, freeblocks[i].offset + 2u, freeblocks[i].size);
    }

    for (std::size_t i = 0; i < cells.size(); ++i) {
        put_be16(page, header + 8u + static_cast<std::uint32_t>(i) * 2u, offsets[i]);
    }
}

inline void set_interior_page(DatabaseImage& image,
                              std::uint32_t page_number,
                              std::uint8_t type,
                              const std::vector<std::vector<std::uint8_t>>& cells,
                              std::uint32_t right_child) {
    auto& page = image.page(page_number);
    const std::uint32_t header = image.header_offset(page_number);
    const std::uint32_t usable = image.usable_size;
    page[header] = type;
    put_be16(page, header + 1u, 0u);
    put_be16(page, header + 3u, static_cast<std::uint32_t>(cells.size()));

    std::uint32_t cursor = usable;
    for (std::size_t i = 0; i < cells.size(); ++i) {
        cursor -= static_cast<std::uint32_t>(cells[i].size());
        std::copy(cells[i].begin(), cells[i].end(), page.begin() + cursor);
        put_be16(page, header + 12u + static_cast<std::uint32_t>(i) * 2u, cursor);
    }
    put_be16(page, header + 5u, cells.empty() ? usable : cursor);
    page[header + 7u] = 0u;
    put_be32(page, header + 8u, right_child);
}

inline std::vector<std::uint8_t> make_table_leaf_cell(std::span<const std::uint8_t> payload,
                                                      std::int64_t rowid,
                                                      std::uint32_t first_overflow,
                                                      std::uint32_t page_size = 512u) {
    std::vector<std::uint8_t> cell;
    append_varint(cell, payload.size());
    append_varint(cell, std::bit_cast<std::uint64_t>(rowid));
    const std::uint32_t local =
        local_payload_size(payload.size(), page_size, true);
    cell.insert(cell.end(), payload.begin(), payload.begin() + local);
    if (local < payload.size()) {
        append_be32(cell, first_overflow);
    }
    return cell;
}

inline std::vector<std::uint8_t> make_index_cell(std::span<const std::uint8_t> payload,
                                                 std::uint32_t first_overflow,
                                                 std::uint32_t page_size = 512u) {
    std::vector<std::uint8_t> cell;
    append_varint(cell, payload.size());
    const std::uint32_t local =
        local_payload_size(payload.size(), page_size, false);
    cell.insert(cell.end(), payload.begin(), payload.begin() + local);
    if (local < payload.size()) {
        append_be32(cell, first_overflow);
    }
    return cell;
}

inline std::vector<std::uint8_t> make_interior_table_cell(std::uint32_t child,
                                                          std::int64_t rowid) {
    std::vector<std::uint8_t> cell;
    append_be32(cell, child);
    append_varint(cell, std::bit_cast<std::uint64_t>(rowid));
    return cell;
}

inline std::vector<std::uint8_t> make_interior_index_cell(std::uint32_t child,
                                                          std::span<const std::uint8_t> payload,
                                                          std::uint32_t first_overflow,
                                                          std::uint32_t page_size = 512u) {
    std::vector<std::uint8_t> cell;
    append_be32(cell, child);
    append_varint(cell, payload.size());
    const std::uint32_t local =
        local_payload_size(payload.size(), page_size, false);
    cell.insert(cell.end(), payload.begin(), payload.begin() + local);
    if (local < payload.size()) {
        append_be32(cell, first_overflow);
    }
    return cell;
}

inline void set_overflow_page(DatabaseImage& image,
                              std::uint32_t page_number,
                              std::uint32_t next,
                              std::span<const std::uint8_t> data) {
    auto& page = image.page(page_number);
    std::fill(page.begin(), page.end(), 0u);
    put_be32(page, 0u, next);
    std::copy(data.begin(), data.end(), page.begin() + 4u);
}

inline std::vector<std::uint8_t> pattern(std::size_t length, std::uint8_t seed = 0x5a) {
    std::vector<std::uint8_t> result(length);
    for (std::size_t i = 0; i < length; ++i) {
        result[i] = static_cast<std::uint8_t>(seed + i * 17u);
    }
    return result;
}

struct MainFixture {
    DatabaseImage image;
    std::vector<std::uint8_t> row1_payload;
    std::vector<std::uint8_t> row2_payload;
    std::vector<std::uint8_t> index_payload;
};

inline MainFixture build_main() {
    MainFixture fixture;
    fixture.image = DatabaseImage::create(512u, 10u);

    auto schema_entry = [](std::string_view type, std::string_view name,
                           std::string_view table, std::int64_t root,
                           std::string_view sql) {
        std::vector<std::uint8_t> data;
        append_text(data, type);
        append_text(data, name);
        append_text(data, table);
        data.push_back(static_cast<std::uint8_t>(root));
        append_text(data, sql);
        return make_record({text_serial(type.size()), text_serial(name.size()),
                            text_serial(table.size()), 1u, text_serial(sql.size())},
                           data);
    };

    const auto table_schema = schema_entry("table", "t", "t", 2,
                                            "CREATE TABLE t(a,b,c)");
    const auto index_schema = schema_entry("index", "i", "t", 3,
                                            "CREATE INDEX i ON t(c)");
    set_leaf_page(fixture.image, 1u,
                  {make_table_leaf_cell(table_schema, 1, 0),
                   make_table_leaf_cell(index_schema, 2, 0)});

    std::vector<std::uint8_t> row1_data;
    append_i16(row1_data, -5);
    append_f64(row1_data, 1.5);
    append_text(row1_data, "hello");
    row1_data.insert(row1_data.end(), {1u, 2u, 3u});
    row1_data.push_back(0u);
    row1_data.push_back(0u);
    append_i64(row1_data, -1234567890123ll);
    fixture.row1_payload =
        make_record({0u, 2u, 7u, text_serial(5), blob_serial(3), 8u, 9u, 6u},
                    row1_data);

    const auto large_blob = pattern(990u, 0x31);
    fixture.row2_payload =
        make_record({blob_serial(large_blob.size())}, large_blob);

    const std::uint32_t row2_local = local_payload_size(
        fixture.row2_payload.size(), fixture.image.usable_size, true);
    const auto overflow_data = std::vector<std::uint8_t>(
        fixture.row2_payload.begin() + row2_local, fixture.row2_payload.end());
    const std::uint32_t chunk = fixture.image.usable_size - 4u;
    const std::size_t second_length =
        overflow_data.size() > chunk ? overflow_data.size() - chunk : 0u;
    set_overflow_page(fixture.image, 7u, second_length == 0u ? 0u : 8u,
                      std::span<const std::uint8_t>(overflow_data).first(
                          std::min<std::size_t>(chunk, overflow_data.size())));
    if (second_length != 0u) {
        set_overflow_page(fixture.image, 8u, 0u,
                          std::span<const std::uint8_t>(overflow_data).subspan(chunk));
    }

    const auto row1_cell =
        make_table_leaf_cell(fixture.row1_payload, 1, 0, fixture.image.page_size);
    const auto row2_cell =
        make_table_leaf_cell(fixture.row2_payload, 2, 7u, fixture.image.page_size);
    set_leaf_page(fixture.image, 2u, {row1_cell, row2_cell});

    fixture.index_payload =
        make_record({text_serial(3), 6u}, std::vector<std::uint8_t>{'a', 'b', 'c', 0, 0, 0, 0, 1});
    set_leaf_page(fixture.image, 3u,
                  {make_index_cell(fixture.index_payload, 0, fixture.image.page_size)});

    set_leaf_page(fixture.image, 4u, {});
    set_leaf_page(fixture.image, 5u, {});

    const auto free_cell1 = make_table_leaf_cell(
        make_record({9u}, {}), 10, 0, fixture.image.page_size);
    const auto free_cell2 = make_table_leaf_cell(
        make_record({8u}, {}), 11, 0, fixture.image.page_size);
    set_leaf_page_at(fixture.image, 6u, {free_cell1, free_cell2},
                     {450u, 500u}, 450u,
                     {FreeblockSpec{460u, 12u}, FreeblockSpec{480u, 12u}});

    set_interior_page(fixture.image, 9u, 2u,
                      {make_interior_table_cell(2u, 100ll)}, 4u);

    const auto interior_index_cell =
        make_interior_index_cell(3u, fixture.index_payload, 0, fixture.image.page_size);
    set_interior_page(fixture.image, 10u, 5u, {interior_index_cell}, 5u);

    return fixture;
}

} // namespace fixture

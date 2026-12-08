#include "fixture.hpp"

#include "sqlite_recovery/sqlite_recovery.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(condition)                                                                  \
    do {                                                                                  \
        if (!(condition)) {                                                               \
            std::cerr << __FILE__ << ':' << __LINE__ << ": check failed: " #condition     \
                      << "\n";                                                            \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (false)

bool code_is(const sqlite_recovery::Diagnostic& diagnostic,
             sqlite_recovery::ErrorCode code) {
    return diagnostic.code == code;
}

std::uint16_t page16(const std::vector<std::uint8_t>& file,
                     std::uint32_t page_size,
                     std::uint32_t page,
                     std::uint32_t offset) {
    const std::size_t at =
        (static_cast<std::size_t>(page) - 1u) * page_size + offset;
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(file[at]) << 8u) |
        static_cast<std::uint16_t>(file[at + 1u]));
}

void put_page16(std::vector<std::uint8_t>& file,
                std::uint32_t page_size,
                std::uint32_t page,
                std::uint32_t offset,
                std::uint16_t value) {
    const std::size_t at =
        (static_cast<std::size_t>(page) - 1u) * page_size + offset;
    file[at] = static_cast<std::uint8_t>(value >> 8u);
    file[at + 1u] = static_cast<std::uint8_t>(value);
}

void put_page32(std::vector<std::uint8_t>& file,
                std::uint32_t page_size,
                std::uint32_t page,
                std::uint32_t offset,
                std::uint32_t value) {
    const std::size_t at =
        (static_cast<std::size_t>(page) - 1u) * page_size + offset;
    file[at] = static_cast<std::uint8_t>(value >> 24u);
    file[at + 1u] = static_cast<std::uint8_t>(value >> 16u);
    file[at + 2u] = static_cast<std::uint8_t>(value >> 8u);
    file[at + 3u] = static_cast<std::uint8_t>(value);
}

std::uint32_t row2_overflow_link_offset(const fixture::MainFixture& fixture) {
    const auto& page = fixture.image.page(2u);
    const std::uint16_t cell_offset = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(page[10]) << 8u) | page[11]);
    const std::uint32_t local = fixture::local_payload_size(
        fixture.row2_payload.size(), fixture.image.usable_size, true);
    const std::uint32_t header =
        fixture::varint_length(fixture.row2_payload.size()) +
        fixture::varint_length(std::bit_cast<std::uint64_t>(std::int64_t{2}));
    return static_cast<std::uint32_t>(cell_offset) + header + local;
}

void test_open_and_schema() {
    auto fixture = fixture::build_main();
    auto db = sqlite_recovery::Database::open_memory(fixture.image.bytes());
    CHECK(db.ok());
    if (!db.ok()) {
        std::cerr << db.diagnostic().to_string() << '\n';
        return;
    }
    CHECK(db.value().page_size() == 512u);
    CHECK(db.value().usable_size() == 512u);
    CHECK(db.value().page_count() == 10u);
    CHECK(db.value().cache_bytes() <= sqlite_recovery::kMaxCacheBytes);

    auto schema = sqlite_recovery::read_schema(db.value());
    CHECK(schema.ok());
    if (schema.ok()) {
        CHECK(schema.value().size() == 2u);
        CHECK(schema.value()[0].type == "table");
        CHECK(schema.value()[0].name == "t");
        CHECK(schema.value()[0].root_page == 2);
        CHECK(schema.value()[1].type == "index");
        CHECK(schema.value()[1].root_page == 3);
    } else {
        std::cerr << schema.diagnostic().to_string() << '\n';
    }
}

void test_table_and_index_records() {
    auto fixture = fixture::build_main();
    auto db = sqlite_recovery::Database::open_memory(fixture.image.bytes());
    CHECK(db.ok());
    if (!db.ok()) {
        return;
    }

    std::vector<sqlite_recovery::RecoveredRecord> table_records;
    auto walk = sqlite_recovery::walk_table(
        db.value(), 2u,
        [&](const sqlite_recovery::RecoveredRecord& record) {
            table_records.push_back(record);
            return sqlite_recovery::Status{};
        });
    CHECK(walk.ok());
    if (walk.ok()) {
        CHECK(walk.value().stats.records_recovered == 2u);
        CHECK(walk.value().stats.pages_visited == 1u);
        CHECK(table_records.size() == 2u);
        if (table_records.size() == 2u) {
            const auto& first = table_records[0];
            CHECK(first.has_rowid);
            CHECK(first.rowid == 1);
            CHECK(first.record.fields.size() == 8u);
            if (first.record.fields.size() == 8u) {
                const auto& fields = first.record.fields;
                CHECK(fields[0].serial_type == 0u);
                CHECK(fields[0].is_null());
                CHECK(fields[1].serial_type == 2u);
                CHECK(std::get<std::int64_t>(fields[1].value) == -5);
                CHECK(fields[2].serial_type == 7u);
                CHECK(std::get<double>(fields[2].value) == 1.5);
                CHECK(fields[3].serial_type == fixture::text_serial(5));
                CHECK(std::get<std::string>(fields[3].value) == "hello");
                CHECK(fields[4].serial_type == fixture::blob_serial(3));
                CHECK(std::get<std::vector<std::uint8_t>>(fields[4].value) ==
                      std::vector<std::uint8_t>({1u, 2u, 3u}));
                CHECK(std::get<std::int64_t>(fields[5].value) == 0);
                CHECK(std::get<std::int64_t>(fields[6].value) == 1);
                CHECK(std::get<std::int64_t>(fields[7].value) == -1234567890123ll);
            }

            const auto& second = table_records[1];
            CHECK(second.rowid == 2);
            CHECK(second.payload.bytes.size() == fixture.row2_payload.size());
            CHECK(std::equal(second.payload.bytes.begin(), second.payload.bytes.end(),
                             fixture.row2_payload.begin()));
            CHECK(second.payload.segments.size() == 3u);
            CHECK(second.payload.segments[0].local);
            CHECK(second.payload.segments[1].page == 7u);
            CHECK(second.payload.segments[2].page == 8u);
            CHECK(second.record.fields.size() == 1u);
            if (second.record.fields.size() == 1u) {
                CHECK(second.record.fields[0].serial_type == fixture::blob_serial(990));
                const auto& blob =
                    std::get<std::vector<std::uint8_t>>(second.record.fields[0].value);
                CHECK(blob.size() == 990u);
                CHECK(blob == fixture::pattern(990u, 0x31));
            }
        }
    } else {
        std::cerr << walk.diagnostic().to_string() << '\n';
    }

    std::vector<sqlite_recovery::RecoveredRecord> index_records;
    auto index_walk = sqlite_recovery::walk_index(
        db.value(), 3u,
        [&](const sqlite_recovery::RecoveredRecord& record) {
            index_records.push_back(record);
            return sqlite_recovery::Status{};
        });
    CHECK(index_walk.ok());
    if (index_walk.ok()) {
        CHECK(index_records.size() == 1u);
        if (!index_records.empty()) {
            CHECK(!index_records[0].has_rowid);
            CHECK(index_records[0].record.fields.size() == 2u);
            CHECK(std::get<std::string>(index_records[0].record.fields[0].value) == "abc");
            CHECK(std::get<std::int64_t>(index_records[0].record.fields[1].value) == 1);
        }
    }

    std::vector<sqlite_recovery::RecoveredRecord> interior_table;
    auto interior = sqlite_recovery::walk_table(
        db.value(), 9u,
        [&](const sqlite_recovery::RecoveredRecord& record) {
            interior_table.push_back(record);
            return sqlite_recovery::Status{};
        });
    CHECK(interior.ok());
    if (interior.ok()) {
        CHECK(interior.value().stats.interior_pages == 1u);
        CHECK(interior.value().stats.leaf_pages == 2u);
        CHECK(interior_table.size() == 2u);
    }

    std::vector<sqlite_recovery::RecoveredRecord> interior_index;
    auto index_interior = sqlite_recovery::walk_index(
        db.value(), 10u,
        [&](const sqlite_recovery::RecoveredRecord& record) {
            interior_index.push_back(record);
            return sqlite_recovery::Status{};
        });
    CHECK(index_interior.ok());
    if (index_interior.ok()) {
        CHECK(interior_index.size() == 2u);
    }
}

void test_freeblocks_and_cache() {
    auto fixture = fixture::build_main();
    auto db = sqlite_recovery::Database::open_memory(fixture.image.bytes());
    CHECK(db.ok());
    if (!db.ok()) {
        return;
    }
    auto page6 = db.value().btree_page(6u);
    CHECK(page6.ok());
    if (page6.ok()) {
        CHECK(page6.value().freeblocks.size() == 2u);
        CHECK(page6.value().freeblocks[0].offset == 460u);
        CHECK(page6.value().freeblocks[0].next == 480u);
        CHECK(page6.value().freeblocks[1].offset == 480u);
    }

    sqlite_recovery::OpenOptions options;
    options.cache_bytes = 1024u;
    auto cached = sqlite_recovery::Database::open_memory(fixture.image.bytes(), options);
    CHECK(cached.ok());
    if (cached.ok()) {
        auto scan = cached.value().scan_pages();
        CHECK(scan.ok());
        if (scan.ok()) {
            CHECK(scan.value().pages_visited == 10u);
            CHECK(scan.value().bytes_visited == 10u * 512u);
        }
        CHECK(cached.value().cache_bytes() <= 1024u);
        CHECK(cached.value().peak_cache_bytes() <= 1024u);
        CHECK(cached.value().cache_evictions() > 0u);
    }
}

void test_varint_and_record_errors() {
    using namespace sqlite_recovery;

    std::vector<std::uint8_t> nine_bytes = {
        0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u,
    };
    auto raw = read_varint(nine_bytes, 0);
    CHECK(raw.ok());
    if (raw.ok()) {
        CHECK(raw.value().varint.bytes == 9u);
        CHECK(raw.value().next_offset == 9u);
    }
    auto bounded = read_varint_bounded(nine_bytes, 0, 64u * 1024u * 1024u);
    CHECK(!bounded.ok());
    CHECK(code_is(bounded.diagnostic(), ErrorCode::varint_overflow));

    std::vector<std::uint8_t> reserved_serial{0x02u, 0x0au};
    auto reserved = decode_record(reserved_serial);
    CHECK(!reserved.ok());
    CHECK(code_is(reserved.diagnostic(), ErrorCode::invalid_serial_type));

    std::vector<std::uint8_t> bad_header{0x05u, 0x00u, 0x00u};
    auto header = decode_record(bad_header);
    CHECK(!header.ok());
    CHECK(code_is(header.diagnostic(), ErrorCode::record_header_overflow));

    std::vector<std::uint8_t> trailing{0x02u, 0x01u, 0x7fu, 0x00u};
    auto payload = decode_record(trailing);
    CHECK(!payload.ok());
    CHECK(code_is(payload.diagnostic(), ErrorCode::record_payload_mismatch));

    auto fixture = fixture::build_main();
    auto db = Database::open_memory(fixture.image.bytes());
    CHECK(db.ok());
    if (db.ok()) {
        auto cell = db.value().cell(2u, 0u);
        CHECK(cell.ok());
        if (cell.ok()) {
            auto record = db.value().record(cell.value());
            CHECK(record.ok());
        }
    }
}

void test_corrupt_structures() {
    using namespace sqlite_recovery;
    auto fixture = fixture::build_main();
    auto clean = fixture.image.bytes();

    auto expect_page_error =
        [](std::vector<std::uint8_t> bytes, std::uint32_t page,
           ErrorCode expected, std::string_view label) {
            auto db = Database::open_memory(std::move(bytes));
            CHECK(db.ok());
            if (!db.ok()) {
                std::cerr << label << ": open failed: " << db.diagnostic().to_string() << '\n';
                return;
            }
            auto result = db.value().btree_page(page);
            CHECK(!result.ok());
            if (!result.ok()) {
                CHECK(code_is(result.diagnostic(), expected));
                CHECK(result.diagnostic().page == page);
                if (result.diagnostic().code != expected) {
                    std::cerr << label << ": " << result.diagnostic().to_string() << '\n';
                }
            }
        };

    auto pointer_array = clean;
    put_page16(pointer_array, 512u, 2u, 3u, 0xffffu);
    expect_page_error(std::move(pointer_array), 2u,
                      ErrorCode::cell_pointer_array_overflow, "pointer array");

    auto duplicate_pointer = clean;
    const std::uint16_t first_pointer = page16(duplicate_pointer, 512u, 2u, 8u);
    put_page16(duplicate_pointer, 512u, 2u, 10u, first_pointer);
    expect_page_error(std::move(duplicate_pointer), 2u,
                      ErrorCode::cell_pointer_overlap, "duplicate pointer");

    auto pointer_oob = clean;
    put_page16(pointer_oob, 512u, 2u, 10u, 512u);
    expect_page_error(std::move(pointer_oob), 2u,
                      ErrorCode::cell_pointer_out_of_range, "pointer out of range");

    auto huge_varint = clean;
    const std::uint16_t cell0 = page16(huge_varint, 512u, 6u, 8u);
    for (unsigned i = 0; i < 8u; ++i) {
        huge_varint[(6u - 1u) * 512u + cell0 + i] = 0xffu;
    }
    huge_varint[(6u - 1u) * 512u + cell0 + 8u] = 0x00u;
    expect_page_error(std::move(huge_varint), 6u,
                      ErrorCode::varint_overflow, "nine-byte varint");

    auto freeblock_self = clean;
    const std::uint16_t freeblock = page16(freeblock_self, 512u, 6u, 1u);
    put_page16(freeblock_self, 512u, 6u, freeblock, freeblock);
    expect_page_error(std::move(freeblock_self), 6u,
                      ErrorCode::freeblock_cycle, "freeblock self-loop");

    auto freeblock_cross = clean;
    put_page16(freeblock_cross, 512u, 6u, 480u, 460u);
    expect_page_error(std::move(freeblock_cross), 6u,
                      ErrorCode::freeblock_cycle, "freeblock cross-loop");

    auto freeblock_overlap = clean;
    put_page16(freeblock_overlap, 512u, 6u, 454u, 0u);
    put_page16(freeblock_overlap, 512u, 6u, 456u, 50u);
    put_page16(freeblock_overlap, 512u, 6u, 1u, 454u);
    expect_page_error(std::move(freeblock_overlap), 6u,
                      ErrorCode::freeblock_overlap, "freeblock overlaps cell");

    auto overflow_self = clean;
    put_page32(overflow_self, 512u, 7u, 0u, 7u);
    {
        auto db = Database::open_memory(std::move(overflow_self));
        CHECK(db.ok());
        if (db.ok()) {
            auto cell = db.value().cell(2u, 1u);
            CHECK(cell.ok());
            if (cell.ok()) {
                auto payload = db.value().payload(cell.value());
                CHECK(!payload.ok());
                CHECK(code_is(payload.diagnostic(), ErrorCode::overflow_chain_cycle));
            }
        }
    }

    auto overflow_cross = clean;
    put_page32(overflow_cross, 512u, 8u, 0u, 7u);
    {
        auto db = Database::open_memory(std::move(overflow_cross));
        CHECK(db.ok());
        if (db.ok()) {
            auto cell = db.value().cell(2u, 1u);
            CHECK(cell.ok());
            if (cell.ok()) {
                auto payload = db.value().payload(cell.value());
                CHECK(!payload.ok());
                CHECK(code_is(payload.diagnostic(), ErrorCode::overflow_chain_cycle));
            }
        }
    }

    auto overflow_oob = clean;
    const std::uint32_t link_offset = row2_overflow_link_offset(fixture);
    put_page32(overflow_oob, 512u, 2u, link_offset, 0xffffffffu);
    {
        auto db = Database::open_memory(std::move(overflow_oob));
        CHECK(db.ok());
        if (db.ok()) {
            auto cell = db.value().cell(2u, 1u);
            CHECK(cell.ok());
            if (cell.ok()) {
                auto payload = db.value().payload(cell.value());
                CHECK(!payload.ok());
                CHECK(code_is(payload.diagnostic(), ErrorCode::overflow_page_out_of_range));
            }
        }
    }
}

} // namespace

int main() {
    test_open_and_schema();
    test_table_and_index_records();
    test_freeblocks_and_cache();
    test_varint_and_record_errors();
    test_corrupt_structures();

    if (g_failures != 0) {
        std::cerr << g_failures << " test checks failed\n";
        return 1;
    }
    std::cout << "all recovery checks passed\n";
    return 0;
}

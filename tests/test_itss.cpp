#include "itss/itss_verifier.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace itss;

namespace {

int g_failures = 0;

#define ITSS_CHECK(condition)                                                                 \
    do {                                                                                     \
        if (!(condition)) {                                                                  \
            std::cerr << "CHECK failed: " << #condition << " at " << __FILE__ << ':'         \
                      << __LINE__ << '\n';                                                   \
            ++g_failures;                                                                    \
        }                                                                                    \
    } while (0)

void put_u16(std::vector<std::uint8_t>& buffer, std::size_t offset, std::uint16_t value) {
    std::memcpy(buffer.data() + offset, &value, sizeof(value));
}

void put_u32(std::vector<std::uint8_t>& buffer, std::size_t offset, std::uint32_t value) {
    std::memcpy(buffer.data() + offset, &value, sizeof(value));
}

void put_i32(std::vector<std::uint8_t>& buffer, std::size_t offset, std::int32_t value) {
    std::memcpy(buffer.data() + offset, &value, sizeof(value));
}

void put_u64(std::vector<std::uint8_t>& buffer, std::size_t offset, std::uint64_t value) {
    std::memcpy(buffer.data() + offset, &value, sizeof(value));
}

void append_le_u32(std::vector<std::uint8_t>& buffer, std::uint32_t value) {
    for (unsigned byte = 0; byte < 4; ++byte) {
        buffer.push_back(static_cast<std::uint8_t>((value >> (8 * byte)) & 0xFFU));
    }
}

void append_le_i32(std::vector<std::uint8_t>& buffer, std::int32_t value) {
    std::uint32_t raw;
    std::memcpy(&raw, &value, sizeof(raw));
    append_le_u32(buffer, raw);
}

void append_encint(std::vector<std::uint8_t>& buffer, std::uint64_t value) {
    std::uint8_t groups[10] = {};
    unsigned count = 0;
    do {
        groups[count++] = static_cast<std::uint8_t>(value & 0x7FU);
        value >>= 7;
    } while (value != 0 && count < 10);

    for (int index = static_cast<int>(count) - 1; index >= 0; --index) {
        std::uint8_t group = groups[index];
        if (index != 0) {
            group |= 0x80U;
        }
        buffer.push_back(group);
    }
}

struct ListEntrySpec {
    std::string name;
    std::uint64_t section;
    std::uint64_t offset;
    std::uint64_t length;
};

struct IndexEntrySpec {
    std::string name;
    std::uint32_t child;
};

struct BuiltChunk {
    std::vector<std::uint8_t> bytes;
    std::uint32_t count = 0;
    std::vector<std::uint32_t> starts;
    std::uint32_t quickref_length = 0;
};

BuiltChunk build_pmgl(std::int32_t previous, std::int32_t next,
                     const std::vector<ListEntrySpec>& entries,
                     std::uint32_t density = 2, std::uint32_t chunk_size = 4096) {
    std::vector<std::uint8_t> body;
    body.reserve(512);
    append_le_u32(body, kSignaturePmgl);
    append_le_u32(body, 0);
    append_le_u32(body, 0);
    append_le_i32(body, previous);
    append_le_i32(body, next);

    BuiltChunk result;
    result.count = static_cast<std::uint32_t>(entries.size());

    for (const ListEntrySpec& entry : entries) {
        result.starts.push_back(static_cast<std::uint32_t>(body.size()));
        append_encint(body, entry.name.size());
        body.insert(body.end(), entry.name.begin(), entry.name.end());
        append_encint(body, entry.section);
        append_encint(body, entry.offset);
        append_encint(body, entry.length);
    }

    const std::uint32_t active_end = static_cast<std::uint32_t>(body.size());
    result.quickref_length = chunk_size - active_end;
    result.bytes.assign(chunk_size, 0);
    std::copy(body.begin(), body.end(), result.bytes.begin());
    put_u32(result.bytes, 4, result.quickref_length);
    put_u16(result.bytes, chunk_size - 2, result.count);

    const std::uint64_t step = 1ULL + (1ULL << density);
    std::uint32_t quickref_index = 0;
    for (std::uint64_t sampled = step; sampled < result.count; sampled += step) {
        const std::size_t word_offset = chunk_size - 4 - 2ULL * quickref_index;
        const std::uint16_t expected =
            static_cast<std::uint16_t>(result.starts[static_cast<std::size_t>(sampled)] - 0x14);
        put_u16(result.bytes, word_offset, expected);
        ++quickref_index;
    }
    return result;
}

BuiltChunk build_pmgi(const std::vector<IndexEntrySpec>& entries,
                     std::uint32_t density = 2, std::uint32_t chunk_size = 4096) {
    std::vector<std::uint8_t> body;
    body.reserve(256);
    append_le_u32(body, kSignaturePmgi);
    append_le_u32(body, 0);

    BuiltChunk result;
    result.count = static_cast<std::uint32_t>(entries.size());

    for (const IndexEntrySpec& entry : entries) {
        result.starts.push_back(static_cast<std::uint32_t>(body.size()));
        append_encint(body, entry.name.size());
        body.insert(body.end(), entry.name.begin(), entry.name.end());
        append_encint(body, entry.child);
    }

    const std::uint32_t active_end = static_cast<std::uint32_t>(body.size());
    result.quickref_length = chunk_size - active_end;
    result.bytes.assign(chunk_size, 0);
    std::copy(body.begin(), body.end(), result.bytes.begin());
    put_u32(result.bytes, 4, result.quickref_length);
    put_u16(result.bytes, chunk_size - 2, result.count);

    const std::uint64_t step = 1ULL + (1ULL << density);
    std::uint32_t quickref_index = 0;
    for (std::uint64_t sampled = step; sampled < result.count; sampled += step) {
        const std::size_t word_offset = chunk_size - 4 - 2ULL * quickref_index;
        const std::uint16_t expected =
            static_cast<std::uint16_t>(result.starts[static_cast<std::size_t>(sampled)] - 0x08);
        put_u16(result.bytes, word_offset, expected);
        ++quickref_index;
    }
    return result;
}

struct FixtureLayout {
    std::uint64_t h0_file_size_field = 0x68;
    std::uint64_t itsp = 0x78;
    std::uint64_t chunk0 = 0xCC;
    std::uint64_t chunk1 = 0x10CC;
    std::uint64_t chunk2 = 0x20CC;
    std::uint64_t chunk_size_field = 0x88;
    std::uint64_t density_field = 0x8C;
    std::uint64_t root_field = 0x94;
    std::uint64_t first_listing_field = 0x98;
    std::uint64_t last_listing_field = 0x9C;
    std::uint64_t block_count_field = 0xA4;
    std::uint64_t pmgl0_next = 0xDC;
    std::uint64_t pmgl1_next = 0x10DC;
    std::uint64_t pmgl0_name_length0 = 0xE0;
    std::uint64_t pmgl0_quickref_word0 = 0x10C8;
    std::uint64_t pmgl0_count = 0x10CA;
    std::uint64_t pmgi_child0 = 0x20D6;
    std::uint64_t pmgi_child1 = 0x20DF;
    std::uint64_t reset_table = 0x30CC;
    std::uint64_t reset_count = 0x30D0;
    std::uint64_t reset_entry_size = 0x30D4;
    std::uint64_t reset_compressed_length = 0x30E4;
    std::uint64_t reset_offset2 = 0x3104;
    std::uint64_t reset_offset3 = 0x310C;
};

struct Fixture {
    std::vector<std::uint8_t> bytes;
    FixtureLayout layout;
};

Fixture build_valid_fixture() {
    const std::vector<ListEntrySpec> block0_entries = {
        {"/", 0, 0, 0},
        {"/a.html", 1, 0, 10},
        {"/b.html", 1, 10, 20},
        {"/c.html", 1, 30, 30},
        {"/d.html", 1, 60, 40},
        {"/e1.html", 1, 100, 50},
        {"/e2.html", 1, 150, 50},
    };
    const std::vector<ListEntrySpec> block1_entries = {
        {"/f.html", 1, 200, 100},
        {"::DataSpace/Storage/MSCompressed/Content", 0, 72, 300},
        {"::DataSpace/Storage/MSCompressed/Transform/"
         "{7FC28940-9D31-11D0-9B27-00A0C91E9C7C}/InstanceData/ResetTable",
         0, 0, 72},
    };
    const std::vector<IndexEntrySpec> index_entries = {
        {"/", 0},
        {"/f.html", 1},
    };

    BuiltChunk chunk0 = build_pmgl(-1, 1, block0_entries);
    BuiltChunk chunk1 = build_pmgl(0, -1, block1_entries);
    BuiltChunk chunk2 = build_pmgi(index_entries);

    std::vector<std::uint8_t> directory(0x54 + 3 * 4096, 0);
    put_u32(directory, 0x00, kSignatureItsp);
    put_u32(directory, 0x04, 1);
    put_u32(directory, 0x08, 0x54);
    put_u32(directory, 0x0C, 0x0A);
    put_u32(directory, 0x10, 0x1000);
    put_u32(directory, 0x14, 2);
    put_u32(directory, 0x18, 2);
    put_i32(directory, 0x1C, 2);
    put_i32(directory, 0x20, 0);
    put_i32(directory, 0x24, 1);
    put_i32(directory, 0x28, -1);
    put_u32(directory, 0x2C, 3);
    put_u32(directory, 0x30, 0x0409);
    const std::uint8_t itsp_guid[16] = {
        0x6A, 0x92, 0x02, 0x5D, 0x2E, 0x21, 0xD0, 0x11,
        0x9D, 0xF9, 0x00, 0xA0, 0xC9, 0x22, 0xE6, 0xEC};
    std::memcpy(directory.data() + 0x34, itsp_guid, sizeof(itsp_guid));
    put_u32(directory, 0x44, 0x54);
    put_i32(directory, 0x48, -1);
    put_i32(directory, 0x4C, -1);
    put_i32(directory, 0x50, -1);

    std::copy(chunk0.bytes.begin(), chunk0.bytes.end(), directory.begin() + 0x54);
    std::copy(chunk1.bytes.begin(), chunk1.bytes.end(), directory.begin() + 0x54 + 4096);
    std::copy(chunk2.bytes.begin(), chunk2.bytes.end(), directory.begin() + 0x54 + 2 * 4096);

    std::vector<std::uint8_t> content(372, 0);
    put_u32(content, 0x00, 2);
    put_u32(content, 0x04, 4);
    put_u32(content, 0x08, 8);
    put_u32(content, 0x0C, 40);
    put_u64(content, 0x10, 4096);
    put_u64(content, 0x18, 300);
    put_u64(content, 0x20, 1024);
    const std::uint64_t reset_offsets[4] = {0, 75, 150, 225};
    for (std::uint32_t index = 0; index < 4; ++index) {
        put_u64(content, 40 + index * 8, reset_offsets[index]);
    }
    for (std::size_t index = 72; index < content.size(); ++index) {
        content[index] = static_cast<std::uint8_t>((index * 17U + 3U) & 0xFFU);
    }

    const std::uint64_t content_offset = 0x30CC;
    Fixture fixture;
    fixture.bytes.assign(static_cast<std::size_t>(content_offset) + content.size(), 0);
    std::vector<std::uint8_t>& file = fixture.bytes;

    put_u32(file, 0x00, kSignatureItfs);
    put_u32(file, 0x04, 3);
    put_u32(file, 0x08, 0x60);
    put_u32(file, 0x0C, 1);
    put_u32(file, 0x10, 0x12345678);
    put_u32(file, 0x14, 0x0409);
    const std::uint8_t itsf_guid1[16] = {
        0x10, 0xFD, 0x01, 0x7C, 0xAA, 0x7B, 0xD0, 0x11,
        0x9E, 0x0C, 0x00, 0xA0, 0xC9, 0x22, 0xE6, 0xEC};
    const std::uint8_t itsf_guid2[16] = {
        0x11, 0xFD, 0x01, 0x7C, 0xAA, 0x7B, 0xD0, 0x11,
        0x9E, 0x0C, 0x00, 0xA0, 0xC9, 0x22, 0xE6, 0xEC};
    std::memcpy(file.data() + 0x18, itsf_guid1, sizeof(itsf_guid1));
    std::memcpy(file.data() + 0x28, itsf_guid2, sizeof(itsf_guid2));

    put_u64(file, 0x38, 0x60);
    put_u64(file, 0x40, 0x18);
    put_u64(file, 0x48, 0x78);
    put_u64(file, 0x50, directory.size());
    put_u64(file, 0x58, content_offset);

    put_u32(file, 0x60, 0x000001FEU);
    put_u32(file, 0x64, 0);
    put_u64(file, 0x68, file.size());
    put_u32(file, 0x70, 0);
    put_u32(file, 0x74, 0);

    std::copy(directory.begin(), directory.end(), file.begin() + 0x78);
    std::copy(content.begin(), content.end(), file.begin() + content_offset);

    return fixture;
}

std::vector<std::uint8_t> mutated_copy(const Fixture& fixture) {
    return fixture.bytes;
}

void expect_invalid(const std::vector<std::uint8_t>& container, ErrorCode expected,
                    const char* label) {
    const Report report = verify(container);
    if (report.valid) {
        std::cerr << "CASE FAIL: " << label << " was accepted\n";
        ++g_failures;
        return;
    }
    if (report.issues.empty() || report.issues.front().code != expected) {
        const ErrorCode actual = report.issues.empty() ? ErrorCode::InternalError
                                                        : report.issues.front().code;
        std::cerr << "CASE FAIL: " << label << " expected " << error_code_name(expected)
                  << ", got " << error_code_name(actual)
                  << " (" << report.diagnostic() << ")\n";
        ++g_failures;
    }
}

void run_structural_cases(const Fixture& fixture) {
    {
        const Report report = verify(fixture.bytes);
        ITSS_CHECK(report.valid);
        if (!report.valid) {
            std::cerr << "valid fixture rejected: " << report.diagnostic() << '\n';
        }
        ITSS_CHECK(report.entry_count == 12);
        ITSS_CHECK(report.blocks.size() == 3);
        ITSS_CHECK(report.reset_tables.size() == 1);
        if (!report.reset_tables.empty()) {
            const ResetTableInfo& table = report.reset_tables.front();
            ITSS_CHECK(table.block_count == 4);
            ITSS_CHECK(table.block_offsets.size() == 4);
            ITSS_CHECK(table.compressed_length == 300);
            ITSS_CHECK(table.content_stream_file_offset == 0x3114);
        }

        const std::filesystem::path path = "itss_test_fixture.chm";
        {
            std::ofstream output(path, std::ios::binary | std::ios::trunc);
            ITSS_CHECK(output.is_open());
            output.write(reinterpret_cast<const char*>(fixture.bytes.data()),
                         static_cast<std::streamsize>(fixture.bytes.size()));
        }
        const Report file_report = verify_file(path);
        ITSS_CHECK(file_report.valid);
        if (!file_report.valid) {
            std::cerr << "file helper rejected fixture: " << file_report.diagnostic() << '\n';
        }
        std::error_code remove_error;
        std::filesystem::remove(path, remove_error);
    }

    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u32(bad, 0, kSignatureItsp);
        expect_invalid(bad, ErrorCode::BadMagic, "bad ITSF magic");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u64(bad, fixture.layout.h0_file_size_field, fixture.bytes.size() + 1);
        expect_invalid(bad, ErrorCode::HeaderFileSizeMismatch, "header file size mismatch");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u64(bad, 0x50, 0x100000);
        expect_invalid(bad, ErrorCode::SectionRangeOutOfBounds, "directory section OOB");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u32(bad, fixture.layout.chunk_size_field, 512);
        expect_invalid(bad, ErrorCode::DirectoryLayoutMismatch, "chunk size layout");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u32(bad, fixture.layout.chunk0, 0x58585858U);
        expect_invalid(bad, ErrorCode::BadBlockSignature, "bad PMGL signature");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u32(bad, fixture.layout.pmgl0_next, 0);
        expect_invalid(bad, ErrorCode::ListingLinkCycle, "PMGL self loop");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u32(bad, fixture.layout.pmgl1_next, 0);
        expect_invalid(bad, ErrorCode::ListingLinkCycle, "PMGL two block cycle");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u32(bad, fixture.layout.pmgl0_next, 7);
        expect_invalid(bad, ErrorCode::ListingLinkMismatch, "invalid PMGL next");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u32(bad, fixture.layout.last_listing_field, 0);
        expect_invalid(bad, ErrorCode::ListingChainClosure, "ITSP last endpoint");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        const std::uint8_t overflow_encoding[10] = {
            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
        std::copy(std::begin(overflow_encoding), std::end(overflow_encoding),
                  bad.begin() + static_cast<std::ptrdiff_t>(
                                    fixture.layout.pmgl0_name_length0));
        expect_invalid(bad, ErrorCode::EncodedIntegerOverflow, "encint shift overflow");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u16(bad, fixture.layout.pmgl0_quickref_word0, 0x1234);
        expect_invalid(bad, ErrorCode::QuickrefOffsetMismatch, "quickref boundary");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u16(bad, fixture.layout.pmgl0_count, 8);
        expect_invalid(bad, ErrorCode::QuickrefCountMismatch, "quickref count");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        bad[fixture.layout.pmgi_child0] = 2;
        expect_invalid(bad, ErrorCode::IndexCycle, "PMGI self cycle");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        bad[fixture.layout.pmgi_child0] = 99;
        expect_invalid(bad, ErrorCode::IndexChildOutOfBounds, "PMGI child OOB");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        bad[fixture.layout.pmgi_child1] = 0;
        expect_invalid(bad, ErrorCode::IndexTreeClosure, "PMGI shared parent");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u64(bad, fixture.layout.reset_offset2, 10);
        expect_invalid(bad, ErrorCode::ResetTableOffsetOverlap, "reset overlap");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u64(bad, fixture.layout.reset_offset3, 301);
        expect_invalid(bad, ErrorCode::ResetTableOffsetOutOfBounds, "reset offset OOB");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u32(bad, fixture.layout.reset_entry_size, 4);
        expect_invalid(bad, ErrorCode::ResetTableHeaderInvalid, "reset entry size");
    }
    {
        std::vector<std::uint8_t> bad = mutated_copy(fixture);
        put_u64(bad, fixture.layout.reset_compressed_length, 250);
        expect_invalid(bad, ErrorCode::ResetTableContentMismatch, "reset content length");
    }
    {
        std::vector<std::uint8_t> bad = fixture.bytes;
        bad.resize(fixture.bytes.size() - 128);
        const Report report = verify(bad);
        ITSS_CHECK(!report.valid);
    }
}

std::vector<std::vector<std::uint8_t>> build_corruption_corpus(const Fixture& fixture) {
    std::vector<std::vector<std::uint8_t>> corpus;
    corpus.push_back(fixture.bytes);

    auto add_patched = [&](auto patch) {
        std::vector<std::uint8_t> candidate = fixture.bytes;
        patch(candidate, fixture.layout);
        corpus.push_back(std::move(candidate));
    };

    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout&) {
        put_u32(bytes, 0, kSignatureItsp);
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        put_u32(bytes, layout.chunk0, 0);
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        put_u32(bytes, layout.pmgl0_next, 0);
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        put_u32(bytes, layout.pmgl1_next, 0);
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        put_u16(bytes, layout.pmgl0_quickref_word0, 0xFFFF);
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        put_u16(bytes, layout.pmgl0_count, 0xFFFF);
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        bytes[layout.pmgi_child0] = 2;
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        bytes[layout.pmgi_child1] = 2;
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        put_u64(bytes, layout.reset_offset2, 1);
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        put_u64(bytes, layout.reset_offset3, std::numeric_limits<std::uint64_t>::max());
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        put_u32(bytes, layout.reset_count, 0xFFFFFFFFU);
    });
    add_patched([](std::vector<std::uint8_t>& bytes, const FixtureLayout& layout) {
        const std::uint8_t evil[11] = {0x80, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                       0xFF, 0xFF, 0xFF, 0xFF, 0x01};
        std::copy(std::begin(evil), std::end(evil),
                  bytes.begin() + static_cast<std::ptrdiff_t>(layout.pmgl0_name_length0));
    });
    return corpus;
}

void run_concurrency_stress(const Fixture& fixture,
                           const std::vector<std::vector<std::uint8_t>>& corpus) {
    const unsigned hardware_threads = std::thread::hardware_concurrency();
    const unsigned worker_count = hardware_threads == 0 ? 4U : std::min(hardware_threads, 8U);
    int rounds = 8;
    if (const char* environment = std::getenv("ITSS_STRESS_ROUNDS")) {
        rounds = std::atoi(environment);
        if (rounds < 1) {
            rounds = 1;
        }
    }

    std::atomic<int> unexpected_valid{0};
    std::atomic<unsigned long long> verifications{0};
    std::vector<std::thread> workers;
    workers.reserve(worker_count);

    for (unsigned worker = 0; worker < worker_count; ++worker) {
        workers.emplace_back([&, worker]() {
            std::uint64_t random_state = 0x9E3779B97F4A7C15ULL ^
                                         (static_cast<std::uint64_t>(worker + 1) *
                                          0xD1B54A32D192ED03ULL);
            auto next_random = [&random_state]() -> std::uint64_t {
                random_state ^= random_state << 13;
                random_state ^= random_state >> 7;
                random_state ^= random_state << 17;
                return random_state;
            };

            for (int round = 0; round < rounds; ++round) {
                for (const std::vector<std::uint8_t>& container : corpus) {
                    const Report report = verify(container);
                    verifications.fetch_add(1, std::memory_order_relaxed);
                    if (container == fixture.bytes && !report.valid) {
                        unexpected_valid.fetch_add(1, std::memory_order_relaxed);
                    }

                    Report copied_report = report;
                    (void)copied_report;
                }

                for (unsigned mutation = 0; mutation < 16; ++mutation) {
                    std::vector<std::uint8_t> local_corruption = fixture.bytes;
                    const std::size_t position =
                        static_cast<std::size_t>(next_random() % local_corruption.size());
                    local_corruption[position] =
                        static_cast<std::uint8_t>(next_random() & 0xFFU);
                    const Report report = verify(local_corruption);
                    verifications.fetch_add(1, std::memory_order_relaxed);
                    (void)report;
                }
            }
        });
    }

    for (std::thread& worker : workers) {
        worker.join();
    }

    std::cout << "concurrency stress: workers=" << worker_count << " rounds=" << rounds
              << " verifications=" << verifications.load() << '\n';
    ITSS_CHECK(unexpected_valid.load() == 0);
}

void run_shared_readers(const Fixture& fixture) {
    constexpr unsigned reader_count = 16;
    constexpr int calls_per_reader = 100;
    std::atomic<int> failures{0};
    std::vector<std::thread> readers;
    readers.reserve(reader_count);

    for (unsigned reader = 0; reader < reader_count; ++reader) {
        readers.emplace_back([&]() {
            for (int call = 0; call < calls_per_reader; ++call) {
                const Report report = verify(fixture.bytes);
                if (!report.valid) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (std::thread& reader : readers) {
        reader.join();
    }
    ITSS_CHECK(failures.load() == 0);
}

} // namespace

int main() {
    Fixture fixture = build_valid_fixture();
    run_structural_cases(fixture);
    const std::vector<std::vector<std::uint8_t>> corpus = build_corruption_corpus(fixture);
    run_shared_readers(fixture);
    run_concurrency_stress(fixture, corpus);

    if (g_failures == 0) {
        std::cout << "All ITSS verifier tests passed.\n";
        return 0;
    }
    std::cerr << g_failures << " ITSS test check(s) failed.\n";
    return 1;
}

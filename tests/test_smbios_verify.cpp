#include "smbios_verify/smbios_verify.hpp"
#include "test_helpers.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace smbios_verify;
using namespace testutil;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                           \
    do {                                                                      \
        ++g_checks;                                                           \
        if (!(cond)) {                                                        \
            ++g_failures;                                                     \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,      \
                         #cond);                                              \
        }                                                                     \
    } while (0)

#define CHECK_ERROR(report, expected)                                         \
    do {                                                                      \
        ++g_checks;                                                           \
        if (!((report).error == (expected))) {                                \
            ++g_failures;                                                     \
            std::fprintf(stderr, "FAIL %s:%d: expected %d got %d (%s)\n",     \
                         __FILE__, __LINE__, static_cast<int>(expected),      \
                         static_cast<int>((report).error),                    \
                         error_message((report).error));                      \
        }                                                                     \
    } while (0)

} // namespace

void test_scanner_basic() {
    CHECK(find_double_nul(nullptr, 8) == npos);
    CHECK(find_double_nul(reinterpret_cast<const std::uint8_t*>(""), 0) == npos);

    const std::uint8_t one[] = {0};
    CHECK(find_double_nul(one, sizeof(one)) == npos);

    const std::uint8_t pair[] = {0, 0};
    CHECK(find_double_nul(pair, sizeof(pair)) == 0U);

    const std::uint8_t data[] = {'a', 'b', 0, 'c', 0, 0, 'x'};
    CHECK(find_double_nul(data, sizeof(data)) == 4U);

    for (std::size_t gap = 0; gap <= 20; ++gap) {
        std::vector<std::uint8_t> buf(gap, 'A');
        buf.push_back(0);
        buf.push_back(0);
        buf.insert(buf.end(), 5, 'B');
        CHECK(find_double_nul(buf.data(), buf.size()) == gap);
    }

    for (std::size_t len = 0; len <= 24; ++len) {
        std::vector<std::uint8_t> buf(len, 0x41);
        const bool has_marker =
            len >= 2 && find_double_nul(buf.data(), buf.size()) != npos;
        CHECK(!has_marker);
    }

    for (std::size_t pos = 0; pos < 18; ++pos) {
        std::vector<std::uint8_t> buf(18, 0x7F);
        buf[pos] = 0;
        CHECK(find_double_nul(buf.data(), buf.size()) == npos);
    }
}

void test_checksum() {
    std::uint8_t good[8] = {1, 2, 3, 4, 5, 6, 7, 0};
    apply_checksum(good, sizeof(good), 7);
    CHECK(checksum8_valid(good, sizeof(good)));
    good[3] ^= 0x01;
    CHECK(!checksum8_valid(good, sizeof(good)));
    CHECK(!checksum8_valid(nullptr, 4));
}

void test_entry_2x_happy() {
    const auto e = make_entry_2x(0x100, 3);
    const auto r = verify_entry(e.data(), e.size());
    CHECK(r.ok());
    CHECK(r.entry.kind == EntryInfo::Kind::Smbios2x);
    CHECK(r.entry.major == 2 && r.entry.minor == 7);
    CHECK(r.entry.table_size == 0x100);
    CHECK(r.entry.structure_count == 3);
    CHECK(r.entry.max_structure_size == 0x200);
    CHECK(r.entry.entry_length == 0x1F);
    CHECK(verify_entry(std::span<const std::uint8_t>(e)).ok());
}

void test_entry_3x_happy() {
    const auto e = make_entry_3x(0x400);
    const auto r = verify_entry(e.data(), e.size());
    CHECK(r.ok());
    CHECK(r.entry.kind == EntryInfo::Kind::Smbios3x);
    CHECK(r.entry.major == 3);
    CHECK(r.entry.table_size == 0x400);
    CHECK(r.entry.table_address64 == 0x00000000000F0000ULL);
    CHECK(r.entry.entry_length == 0x18);
}

void test_entry_malformed() {
    CHECK_ERROR(verify_entry(nullptr, 16), ErrorCode::EmptyBuffer);

    const std::uint8_t tiny[2] = {'_', 'S'};
    CHECK_ERROR(verify_entry(tiny, sizeof(tiny)), ErrorCode::Truncated);

    const std::uint8_t bad_anchor[] = {'X', 'S', 'M', '_', 0};
    CHECK_ERROR(verify_entry(bad_anchor, sizeof(bad_anchor)),
                ErrorCode::BadAnchor);

    auto e2 = make_entry_2x(0x10, 1);
    CHECK_ERROR(verify_entry(e2.data(), 0x10), ErrorCode::Truncated);

    e2 = make_entry_2x(0x10, 1);
    e2[0x05] = 0x1E;
    CHECK_ERROR(verify_entry(e2.data(), e2.size()), ErrorCode::BadLength);

    e2 = make_entry_2x(0x10, 1);
    e2[0x00] = 'X';
    CHECK_ERROR(verify_entry(e2.data(), e2.size()), ErrorCode::BadAnchor);

    e2 = make_entry_2x(0x10, 1);
    e2[0x0A] ^= 0x80;
    CHECK_ERROR(verify_entry(e2.data(), e2.size()), ErrorCode::BadChecksum);

    e2 = make_entry_2x(0x10, 1);
    std::memcpy(e2.data() + 0x0F, "_DXX_", 5);
    apply_checksum(e2.data(), 0x1F, 0x04);
    CHECK_ERROR(verify_entry(e2.data(), e2.size()), ErrorCode::BadAnchor);

    e2 = make_entry_2x(0x10, 1);
    e2[0x17] ^= 0x40; // inside the 0x0F..0x1D intermediate region
    apply_checksum(e2.data(), 0x1F, 0x04);
    CHECK_ERROR(verify_entry(e2.data(), e2.size()), ErrorCode::BadChecksum);

    e2 = make_entry_2x(0x10, 1);
    e2[0x06] = 3;
    apply_checksum(e2.data() + 0x0F, 0x0F, 0x06);
    apply_checksum(e2.data(), 0x1F, 0x04);
    CHECK_ERROR(verify_entry(e2.data(), e2.size()), ErrorCode::BadVersion);

    auto e3 = make_entry_3x(0x20);
    CHECK_ERROR(verify_entry(e3.data(), 0x10), ErrorCode::Truncated);

    e3 = make_entry_3x(0x20);
    e3[0x06] = 0x10;
    CHECK_ERROR(verify_entry(e3.data(), e3.size()), ErrorCode::BadLength);

    e3 = make_entry_3x(0x20);
    e3[0x17] ^= 0x02;
    CHECK_ERROR(verify_entry(e3.data(), e3.size()), ErrorCode::BadChecksum);

    e3 = make_entry_3x(0x20);
    e3[0x07] = 2;
    apply_checksum(e3.data(), 0x18, 0x05);
    CHECK_ERROR(verify_entry(e3.data(), e3.size()), ErrorCode::BadVersion);
}

void test_table_happy_and_walk() {
    const auto table = valid_table().build();
    const auto r = verify_table(table.data(), table.size());
    CHECK(r.ok());
    CHECK(r.structures == 3);
    CHECK(r.bytes_consumed == table.size());

    std::vector<StructureView> views;
    const auto wr = walk_structures(
        table.data(), table.size(),
        [&](const StructureView& v) { views.push_back(v); });
    CHECK(wr.ok());
    CHECK(views.size() == 3);
    CHECK(views[0].type == 1 && views[0].handle == 1);
    CHECK(views[0].string_count() == 2);
    CHECK(views[0].string_by_index(1) == "System Manufacturer");
    CHECK(views[0].string_by_index(2) == "Product Name");
    CHECK(views[0].string_by_index(3).empty());
    CHECK(views[0].string_by_index(0).empty());
    CHECK(views[2].type == 127);
    CHECK(views[2].string_count() == 0);
}

void test_table_attacks() {
    CHECK_ERROR(verify_table(nullptr, 8), ErrorCode::EmptyBuffer);

    const std::uint8_t three[3] = {1, 4, 0};
    CHECK_ERROR(verify_table(three, sizeof(three)), ErrorCode::Truncated);

    {
        TableBuilder b;
        const std::vector<std::uint8_t> rogue = {1, 3, 0, 0, 0, 0};
        const auto t = b.raw(rogue).build();
        CHECK_ERROR(verify_table(t.data(), t.size()),
                    ErrorCode::StructureTooSmall);
    }

    {
        const std::vector<std::uint8_t> t = {1, 30, 0, 0};
        CHECK_ERROR(verify_table(t.data(), t.size()),
                    ErrorCode::StructureLengthOutOfBounds);
    }

    {
        std::vector<std::uint8_t> t(4, 0);
        t[0] = 1;
        t[1] = 4;
        t.insert(t.end(), {'a', 'b', 'c', 0, 'd'});
        CHECK_ERROR(verify_table(t.data(), t.size()),
                    ErrorCode::MissingDoubleNul);
    }

    {
        TableBuilder b;
        b.structure(1, 1, 4);
        const auto t = b.build();
        CHECK_ERROR(verify_table(t.data(), t.size()),
                    ErrorCode::Type127Missing);
    }

    {
        TableBuilder b;
        b.structure(1, 1, 4, {"vendor"});
        b.structure(127, 0xFFFF, 4);
        b.structure(2, 2, 8, {"forged"});
        const auto t = b.build();
        CHECK_ERROR(verify_table(t.data(), t.size()),
                    ErrorCode::Type127NotFinal);
    }

    {
        TableBuilder b;
        b.structure(127, 0xFFFF, 4);
        b.bytes("\x01\x02");
        const auto t = b.build();
        CHECK_ERROR(verify_table(t.data(), t.size()),
                    ErrorCode::TrailingBytes);
    }

    {
        TableBuilder b;
        b.structure(127, 0xFFFF, 4);
        b.pad(16, 0);
        const auto t = b.build();
        CHECK(verify_table(t.data(), t.size()).ok());
        VerifyOptions strict;
        strict.strict_trailing = true;
        CHECK_ERROR(verify_table(t.data(), t.size(), strict),
                    ErrorCode::TrailingBytes);
    }

    {
        TableBuilder b;
        b.structure(127, 0xFFFF, 4);
        b.structure(1, 1, 4);
        const auto t = b.build();
        CHECK_ERROR(verify_table(t.data(), t.size()),
                    ErrorCode::Type127NotFinal);
    }

    // Raw header-shaped bytes (valid length field) after Type 127: forged.
    {
        TableBuilder b;
        b.structure(127, 0xFFFF, 4);
        const std::vector<std::uint8_t> forged = {
            2, 8, 0x03, 0x00, 'a', 0, 0, 0};
        const auto t = b.raw(forged).build();
        CHECK_ERROR(verify_table(t.data(), t.size()),
                    ErrorCode::Type127NotFinal);
    }

    // Zero-length header bytes after Type 127 cannot be a real structure.
    {
        TableBuilder b;
        b.structure(127, 0xFFFF, 4);
        const std::vector<std::uint8_t> junk = {0, 0, 0, 0, 0x7F};
        const auto t = b.raw(junk).build();
        CHECK_ERROR(verify_table(t.data(), t.size()),
                    ErrorCode::TrailingBytes);
    }

    // A NUL inside a formatted area must not be mistaken for a terminator.
    {
        TableBuilder b;
        std::vector<std::uint8_t> s(6, 0); // type, len=6, handle, 2 data bytes
        s[0] = 3;
        s[1] = 6;
        s[4] = 0; // embedded NUL in formatted area
        s[5] = 0x41;
        b.raw(s);
        b.bytes(std::string("x\0\0", 3)); // one string "x" + closing NUL
        b.structure(127, 0xFFFF, 4);
        const auto t = b.build();
        const auto r = verify_table(t.data(), t.size());
        CHECK(r.ok());
        CHECK(r.structures == 2);
    }
}

void test_combined_verifiers() {
    const auto table = valid_table().build();
    const auto entry =
        make_entry_2x(static_cast<std::uint16_t>(table.size()), 3);

    auto er = verify_entry(entry.data(), entry.size());
    CHECK(er.ok());
    CHECK(verify_entry_and_table(er, table.data(), table.size()).ok());

    const auto bad_len =
        make_entry_2x(static_cast<std::uint16_t>(table.size() + 8), 3);
    er = verify_entry(bad_len.data(), bad_len.size());
    CHECK_ERROR(verify_entry_and_table(er, table.data(), table.size()),
                ErrorCode::TableLengthMismatch);

    VerifyOptions opts;
    opts.enforce_structure_count = true;
    er = verify_entry(entry.data(), entry.size());
    CHECK(verify_entry_and_table(er, table.data(), table.size(), opts).ok());

    const auto bad_count =
        make_entry_2x(static_cast<std::uint16_t>(table.size()), 9);
    er = verify_entry(bad_count.data(), bad_count.size());
    CHECK_ERROR(verify_entry_and_table(er, table.data(), table.size(), opts),
                ErrorCode::StructureCountMismatch);

    VerifyOptions size_opts;
    size_opts.enforce_max_structure_size = true;
    size_opts.max_structure_size = 4;
    er = verify_entry(entry.data(), entry.size());
    CHECK_ERROR(
        verify_entry_and_table(er, table.data(), table.size(), size_opts),
        ErrorCode::MaxStructureSizeExceeded);

    auto image = entry;
    image.insert(image.end(), table.begin(), table.end());
    CHECK(verify_contiguous_image(image.data(), image.size()).ok());

    const auto entry3 =
        make_entry_3x(static_cast<std::uint32_t>(table.size()));
    auto image3 = entry3;
    image3.insert(image3.end(), table.begin(), table.end());
    const auto r3 = verify_contiguous_image(image3.data(), image3.size());
    CHECK(r3.ok());
    CHECK(r3.entry.kind == EntryInfo::Kind::Smbios3x);
    CHECK(r3.structures == 3);

    image3.push_back(0x55);
    CHECK(verify_contiguous_image(image3.data(), image3.size()).ok());
}

void test_concurrency() {
    const auto table = valid_table().build();
    const auto entry =
        make_entry_2x(static_cast<std::uint16_t>(table.size()), 3);
    auto image = entry;
    image.insert(image.end(), table.begin(), table.end());

    constexpr int kThreads = 8;
    constexpr int kIterations = 20000;
    std::atomic<int> mismatches{0};
    std::vector<std::thread> pool;
    for (int t = 0; t < kThreads; ++t) {
        pool.emplace_back([&, t] {
            for (int i = 0; i < kIterations; ++i) {
                const auto r =
                    verify_contiguous_image(image.data(), image.size());
                if (!r.ok() || r.structures != 3) {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
                if ((i + t) % 97 == 0) {
                    auto tr = verify_table(table.data(), table.size());
                    if (!tr.ok()) {
                        mismatches.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto& th : pool) {
        th.join();
    }
    CHECK(mismatches.load() == 0);
}

void test_fuzz_robustness() {
    Rng rng(0xC0FFEE);

    for (int iter = 0; iter < 4000; ++iter) {
        const std::size_t len = static_cast<std::size_t>(iter) % 128;
        std::vector<std::uint8_t> blob(len);
        for (auto& b : blob) {
            b = rng.byte();
        }
        (void)verify_entry(blob.data(), blob.size());
        (void)verify_table(blob.data(), blob.size());
    }

    auto table = valid_table().build();
    auto entry =
        make_entry_2x(static_cast<std::uint16_t>(table.size()), 3);
    auto image = entry;
    image.insert(image.end(), table.begin(), table.end());

    for (std::size_t pos = 0; pos < image.size(); pos += 3) {
        auto mutated = image;
        mutated[pos] = rng.byte();
        (void)verify_contiguous_image(mutated.data(), mutated.size());
        (void)verify_entry(mutated.data(), mutated.size());
        (void)verify_table(mutated.data(), mutated.size());
    }

    for (std::size_t len = 1; len <= image.size(); len += 5) {
        (void)verify_contiguous_image(image.data(), len);
        (void)verify_table(table.data(), len % (table.size() + 1));
    }
}

int main() {
    test_scanner_basic();
    test_checksum();
    test_entry_2x_happy();
    test_entry_3x_happy();
    test_entry_malformed();
    test_table_happy_and_walk();
    test_table_attacks();
    test_combined_verifiers();
    test_concurrency();
    test_fuzz_robustness();

    std::printf("checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

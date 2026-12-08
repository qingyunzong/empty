#include "dwarfline/dwarfline.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace dwarfline;

namespace {

std::vector<uint8_t> g_buffer;

void putU8(uint8_t v) { g_buffer.push_back(v); }
void putU16(uint16_t v) {
    g_buffer.push_back(v & 0xff);
    g_buffer.push_back((v >> 8) & 0xff);
}
void putU32At(std::vector<uint8_t>& vec, size_t pos, uint32_t v) {
    for (int i = 0; i < 4; ++i) vec[pos + i] = (v >> (8 * i)) & 0xff;
}
void putU32(uint32_t v) {
    for (int i = 0; i < 4; ++i) g_buffer.push_back((v >> (8 * i)) & 0xff);
}
void putU64(uint64_t v) {
    for (int i = 0; i < 8; ++i)
        g_buffer.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void putBytes(const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    g_buffer.insert(g_buffer.end(), p, p + n);
}
void putCStr(const char* s) { putBytes(s, std::strlen(s) + 1); }
void putULEB(uint64_t value) {
    do {
        uint8_t byte = value & 0x7f;
        value >>= 7;
        if (value) byte |= 0x80;
        putU8(byte);
    } while (value);
}
void putSLEB(int64_t value) {
    bool more;
    do {
        uint8_t byte = value & 0x7f;
        value >>= 7;
        more = !((value == 0 && !(byte & 0x40)) ||
                 (value == -1 && (byte & 0x40)));
        if (more) byte |= 0x80;
        putU8(byte);
    } while (more);
}

std::vector<uint8_t> finishUnit() {
    std::vector<uint8_t> out;
    g_buffer.insert(g_buffer.begin(), {0, 0, 0, 0});
    out.swap(g_buffer);
    putU32At(out, 0, static_cast<uint32_t>(out.size() - 4));
    return out;
}

std::vector<uint8_t> buildV4Program() {
    g_buffer.clear();
    putU16(4);  // version
    const size_t hlenPos = g_buffer.size();
    putU32(0);  // header_length placeholder
    putU8(1);   // minimum_instruction_length
    putU8(1);   // max_ops_per_insn
    putU8(1);   // default_is_stmt
    putU8(static_cast<uint8_t>(-5));  // line_base
    putU8(14);                        // line_range
    putU8(13);                        // opcode_base
    const uint8_t stdLens[12] = {0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1};
    for (uint8_t len : stdLens) putU8(len);
    putCStr("/home/user/project");
    putCStr("");
    putCStr("main.cc");
    putULEB(1);
    putULEB(0);
    putULEB(0);
    putCStr("");
    putU32At(g_buffer, hlenPos,
             static_cast<uint32_t>(g_buffer.size() - hlenPos - 4));

    putU8(0);
    putULEB(9);
    putU8(2);  // DW_LNE_set_address
    putU64(0x1000);
    putU8(1);  // DW_LNS_copy -> row at line 1
    putU8(2);
    putULEB(4);  // advance_pc
    putU8(3);
    putSLEB(9);  // advance_line -> line 10
    putU8(5);
    putULEB(7);  // set_column
    putU8(1);    // copy
    putU8(0);
    putULEB(1);
    putU8(1);  // DW_LNE_end_sequence
    return finishUnit();
}

std::vector<uint8_t> buildV5Program(std::vector<uint8_t>& strings) {
    g_buffer.clear();
    strings.clear();
    auto strOffset = [&](const char* s) {
        uint32_t off = static_cast<uint32_t>(strings.size());
        strings.insert(strings.end(), s, s + std::strlen(s) + 1);
        return off;
    };
    const uint32_t dirOff = strOffset("/src");
    const uint32_t fileOff = strOffset("main.cc");

    putU16(5);
    putU8(8);  // address_size
    putU8(0);  // segment_selector_size
    const size_t hlenPos = g_buffer.size();
    putU32(0);
    putU8(1);
    putU8(1);
    putU8(1);
    putU8(static_cast<uint8_t>(-5));
    putU8(14);
    putU8(13);
    const uint8_t stdLens[12] = {0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1};
    for (uint8_t len : stdLens) putU8(len);

    putULEB(1);                 // directory entry format count
    putULEB(1);                 // DW_LNCT_path
    putULEB(0x1f);              // DW_FORM_line_strp
    putULEB(1);                 // directory count
    putU32(dirOff);

    putULEB(2);                 // file entry format count
    putULEB(1);                 // path
    putULEB(0x1f);              // line_strp
    putULEB(2);                 // DW_LNCT_directory_index
    putULEB(0x0f);              // DW_FORM_udata
    putULEB(1);                 // file count
    putU32(fileOff);
    putULEB(0);

    putU32At(g_buffer, hlenPos,
             static_cast<uint32_t>(g_buffer.size() - hlenPos - 4));

    putU8(0);
    putULEB(9);
    putU8(2);
    putU64(0x2000);
    putU8(1);
    putU8(2);
    putULEB(16);
    putU8(12);
    putULEB(2);  // set_isa
    putU8(1);
    putU8(0);
    putULEB(1);
    putU8(1);
    return finishUnit();
}

int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

void testTruncation() {
    auto bytes = buildV4Program();
    for (size_t cut = 4; cut < bytes.size(); cut += 3) {
        auto result = decodeLineProgram(Bytes(bytes.data(), cut));
        CHECK(!result.ok());
    }
}

void testBadVersion() {
    auto bytes = buildV4Program();
    bytes[4] = 6;
    auto result = decodeLineProgram(Bytes(bytes.data(), bytes.size()));
    CHECK(result.error() == ErrorCode::UnsupportedVersion);
}

void testZeroOpcodeBase() {
    auto bytes = buildV4Program();
    bytes[15] = 0;  // opcode_base
    auto result = decodeLineProgram(Bytes(bytes.data(), bytes.size()));
    CHECK(result.error() == ErrorCode::BadOpcodeBase);
}

void testZeroLineRange() {
    auto bytes = buildV4Program();
    bytes[14] = 0;  // line_range
    auto result = decodeLineProgram(Bytes(bytes.data(), bytes.size()));
    CHECK(result.error() == ErrorCode::BadRange);
}

void testLebTooLong() {
    // Reuse a valid v4 header, then append an extended opcode whose length
    // is an 11-byte ULEB128.
    std::vector<uint8_t> raw = buildV4Program();
    raw.resize(raw.size() - 3);  // strip the valid end_sequence
    raw.push_back(0);            // extended marker
    for (int i = 0; i < 11; ++i) raw.push_back(0x80);
    raw.push_back(0x01);
    putU32At(raw, 0, static_cast<uint32_t>(raw.size() - 4));
    auto result = decodeLineProgram(Bytes(raw.data(), raw.size()));
    CHECK(result.error() == ErrorCode::LebTooLong);
}

void testLebOverflow() {
    // 10-byte ULEB whose final payload carries more than one bit.
    std::vector<uint8_t> raw = buildV4Program();
    raw.resize(raw.size() - 3);
    raw.push_back(0);
    for (int i = 0; i < 9; ++i) raw.push_back(0x80);
    raw.push_back(0x02);
    putU32At(raw, 0, static_cast<uint32_t>(raw.size() - 4));
    auto result = decodeLineProgram(Bytes(raw.data(), raw.size()));
    CHECK(result.error() == ErrorCode::LebOverflow);
}

void testZeroLengthExtendedOpcode() {
    std::vector<uint8_t> bytes = buildV4Program();
    // Replace the end_sequence extended opcode (final 3 bytes) with a
    // zero-length one: marker, uleb length 0.
    bytes[bytes.size() - 3] = 0;
    bytes[bytes.size() - 2] = 0;
    bytes.pop_back();
    putU32At(bytes, 0, static_cast<uint32_t>(bytes.size() - 4));
    auto result = decodeLineProgram(Bytes(bytes.data(), bytes.size()));
    CHECK(result.error() == ErrorCode::BadExtendedOpcode);
}

void testFileIndexOutOfRange() {
    std::vector<uint8_t> bytes = buildV4Program();
    // Locate the extended set_address signature [00, 09, 02] inside the
    // program and inject right after its 8-byte address operand.
    size_t copyPos = 0;
    for (size_t i = 4; i + 10 < bytes.size(); ++i) {
        if (bytes[i] == 0x00 && bytes[i + 1] == 0x09 && bytes[i + 2] == 0x02) {
            copyPos = i + 3 + 8;
            break;
        }
    }
    CHECK(copyPos != 0);
    std::vector<uint8_t> patched;
    patched.insert(patched.end(), bytes.begin(), bytes.begin() + copyPos);
    patched.push_back(4);
    patched.push_back(0x80);
    patched.push_back(0x40);  // ULEB 8192
    patched.insert(patched.end(), bytes.begin() + copyPos, bytes.end());
    putU32At(patched, 0, static_cast<uint32_t>(patched.size() - 4));
    auto result = decodeLineProgram(Bytes(patched.data(), patched.size()));
    CHECK(result.error() == ErrorCode::IndexOutOfRange);
}

void testMemoryBudget() {
    auto bytes = buildV4Program();
    DecodeOptions options;
    options.scratchBudget = 64;  // too small for the header tables
    auto result = decodeLineProgram(Bytes(bytes.data(), bytes.size()),
                                    options);
    CHECK(result.error() == ErrorCode::MemoryBudgetExceeded);
}

void testMultiUnitSection() {
    auto a = buildV4Program();
    auto b = buildV4Program();
    std::vector<uint8_t> section = a;
    section.insert(section.end(), b.begin(), b.end());
    auto result = decodeLineSection(Bytes(section.data(), section.size()));
    CHECK(result.ok());
    if (result.ok()) {
        CHECK(result.value().programs.size() == 2);
        CHECK(result.value().flatRows.size() == 4);
        CHECK(result.value().find(0x1000) != nullptr);
    }
}

void testEmptySection() {
    auto result = decodeLineSection(Bytes{});
    CHECK(result.error() == ErrorCode::EmptySection);
}

void testBadUnitLength() {
    std::vector<uint8_t> bytes = buildV4Program();
    putU32At(bytes, 0, 0xfffffff0u);
    auto result = decodeLineProgram(Bytes(bytes.data(), bytes.size()));
    CHECK(result.error() == ErrorCode::BadUnitLength);
}

void testUnsupportedForm() {
    std::vector<uint8_t> strings;
    auto bytes = buildV5Program(strings);
    // The directory descriptor form is the first ULEB after the descriptor
    // count; replace DW_FORM_line_strp (0x1f) with DW_FORM_strx (0x25).
    for (size_t i = 4; i + 1 < bytes.size(); ++i) {
        if (bytes[i] == 1 && bytes[i + 1] == 0x1f) {
            bytes[i + 1] = 0x25;
            break;
        }
    }
    DecodeOptions options;
    options.lineStrSection = Bytes(strings.data(), strings.size());
    auto result = decodeLineProgram(Bytes(bytes.data(), bytes.size()),
                                    options);
    CHECK(result.error() == ErrorCode::UnsupportedForm);
}

void testV5SparseDirectoryIndex() {
    std::vector<uint8_t> strings;
    auto bytes = buildV5Program(strings);
    // The file's directory index ULEB (0) follows the file name offset;
    // bump it to an unresolved but legal sparse index.
    for (size_t i = 4; i + 1 < bytes.size(); ++i) {
        if (bytes[i] == 0x1f) {
            // locate the second line_strp occurrence (file entry) then its
            // trailing 4-byte offset + directory index byte.
            for (size_t j = i + 5; j + 1 < bytes.size(); ++j) {
                if (bytes[j] == 0x00 && bytes[j + 1] == 0x01 &&
                    bytes[j - 1] == 0x00) {
                    bytes[j + 1] = 3;  // directory index 3, no such dir
                    break;
                }
            }
            break;
        }
    }
    DecodeOptions options;
    options.lineStrSection = Bytes(strings.data(), strings.size());
    auto result =
        decodeLineProgram(Bytes(bytes.data(), bytes.size()), options);
    // Sparse/unresolved v5 directory indices are legal and must not fail.
    CHECK(result.ok());
}

void testDefineFileExtended() {
    std::vector<uint8_t> bytes = buildV4Program();
    // Inject DW_LNE_define_file right after set_address, before first copy.
    size_t inject = 0;
    for (size_t i = 4; i + 10 < bytes.size(); ++i) {
        if (bytes[i] == 0x00 && bytes[i + 1] == 0x09 && bytes[i + 2] == 0x02) {
            inject = i + 3 + 8;
            break;
        }
    }
    CHECK(inject != 0);
    std::vector<uint8_t> patched;
    patched.insert(patched.end(), bytes.begin(), bytes.begin() + inject);
    patched.push_back(0);  // extended marker
    std::vector<uint8_t> payload;
    payload.push_back(3);  // DW_LNE_define_file
    const char* name = "generated.cc";
    payload.insert(payload.end(), name, name + std::strlen(name) + 1);
    payload.push_back(0);  // dir index
    payload.push_back(0);  // mtime
    payload.push_back(0);  // size
    patched.push_back(static_cast<uint8_t>(payload.size()));
    patched.insert(patched.end(), payload.begin(), payload.end());
    patched.insert(patched.end(), bytes.begin() + inject, bytes.end());
    putU32At(patched, 0, static_cast<uint32_t>(patched.size() - 4));
    auto result =
        decodeLineProgram(Bytes(patched.data(), patched.size()));
    CHECK(result.ok());
    if (result.ok())
        CHECK(result.value().files.size() == 2);
}

void testRandomMutations() {
    struct Rng {
        uint64_t state = 0x123456789abcdef0ull;
        uint64_t next() {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            return state;
        }
    } rng;
    auto base = buildV4Program();
    std::vector<uint8_t> strings;
    auto base5 = buildV5Program(strings);
    DecodeOptions options;
    options.lineStrSection = Bytes(strings.data(), strings.size());

    for (int iteration = 0; iteration < 4000; ++iteration) {
        std::vector<uint8_t> sample =
            (iteration & 1) ? base : base5;
        const int mutations = 1 + static_cast<int>(rng.next() % 4);
        for (int m = 0; m < mutations; ++m) {
            const size_t pos = rng.next() % sample.size();
            switch (rng.next() % 4) {
            case 0:
                sample[pos] = static_cast<uint8_t>(rng.next());
                break;
            case 1:
                sample[pos] ^= static_cast<uint8_t>(1u << (rng.next() % 8));
                break;
            case 2:
                sample[pos] = 0;
                break;
            default:
                sample[pos] = 0xff;
                break;
            }
        }
        // Also randomly truncate.
        if ((rng.next() & 7) == 0 && sample.size() > 5)
            sample.resize(1 + rng.next() % (sample.size() - 1));
        auto program = decodeLineProgram(Bytes(sample.data(), sample.size()),
                                         options);
        if (program.ok()) {
            for (const LineRow& row : program.value().rows)
                CHECK(row.file != nullptr);
        }
        auto section =
            decodeLineSection(Bytes(sample.data(), sample.size()), options);
        (void)section;
    }
}

}  // namespace

int main() {
    testTruncation();
    testBadVersion();
    testZeroOpcodeBase();
    testZeroLineRange();
    testLebTooLong();
    testLebOverflow();
    testZeroLengthExtendedOpcode();
    testFileIndexOutOfRange();
    testMemoryBudget();
    testMultiUnitSection();
    testEmptySection();
    testBadUnitLength();
    testUnsupportedForm();
    testV5SparseDirectoryIndex();
    testDefineFileExtended();
    testRandomMutations();

    {
        auto bytes = buildV4Program();
        auto result = decodeLineProgram(Bytes(bytes.data(), bytes.size()));
        CHECK(result.ok());
        if (result.ok()) {
            const LineProgram& program = result.value();
            CHECK(program.version == 4);
            CHECK(program.files.size() == 1);
            CHECK(program.files[0].name == "main.cc");
            CHECK(program.directories[0].path == "/home/user/project");
            CHECK(program.rows.size() == 3);
            CHECK(program.rows[0].address == 0x1000);
            CHECK(program.rows[0].line == 1);
            CHECK(program.rows[1].address == 0x1004);
            CHECK(program.rows[1].line == 10);
            CHECK(program.rows[1].column == 7);
            CHECK(program.rows[2].endSequence);
            CHECK(program.find(0x1000)->line == 1);
            CHECK(program.find(0x1003)->line == 1);
            CHECK(program.find(0x1004)->line == 10);
            CHECK(program.find(0x0fff) == nullptr);
        }
    }

    {
        std::vector<uint8_t> strings;
        auto bytes = buildV5Program(strings);
        DecodeOptions options;
        options.lineStrSection = Bytes(strings.data(), strings.size());
        auto result = decodeLineProgram(Bytes(bytes.data(), bytes.size()),
                                        options);
        CHECK(result.ok());
        if (result.ok()) {
            const LineProgram& program = result.value();
            CHECK(program.version == 5);
            CHECK(program.addressSize == 8);
            CHECK(program.files[0].name == "main.cc");
            CHECK(program.directories[0].path == "/src");
            CHECK(program.rows.size() == 3);
            CHECK(program.rows[0].address == 0x2000);
            CHECK(program.rows[1].address == 0x2010);
            CHECK(program.rows[1].isa == 2);
            CHECK(program.rows[2].endSequence);
        }
    }

    if (g_failures == 0) std::printf("all tests passed\n");
    return g_failures == 0 ? 0 : 1;
}

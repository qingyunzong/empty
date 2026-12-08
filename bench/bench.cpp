#include "dwarfline/dwarfline.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace dwarfline;

namespace {

void putU8(std::vector<uint8_t>& v, uint8_t b) { v.push_back(b); }
void putU16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(x & 0xff);
    v.push_back((x >> 8) & 0xff);
}
void putU32At(std::vector<uint8_t>& v, size_t pos, uint32_t x) {
    for (int i = 0; i < 4; ++i) v[pos + i] = (x >> (8 * i)) & 0xff;
}
void putU32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back((x >> (8 * i)) & 0xff);
}
void putU64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 0; i < 8; ++i)
        v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
void putCStr(std::vector<uint8_t>& v, const char* s) {
    v.insert(v.end(), s, s + std::strlen(s) + 1);
}
void putULEB(std::vector<uint8_t>& v, uint64_t value) {
    do {
        uint8_t byte = value & 0x7f;
        value >>= 7;
        if (value) byte |= 0x80;
        v.push_back(byte);
    } while (value);
}

// Build a v4 line program emitting `rowCount` live rows across many address
// sequences, using the real standard + special opcode state machine.
std::vector<uint8_t> buildMillionRowProgram(uint32_t rowCount) {
    std::vector<uint8_t> v;
    putU32(v, 0);  // unit_length placeholder
    putU16(v, 4);
    const size_t hlenPos = v.size();
    putU32(v, 0);
    putU8(v, 1);   // min insn length
    putU8(v, 1);   // max ops
    putU8(v, 1);   // default is stmt
    putU8(v, 0);   // line_base: every special opcode grows the line
    putU8(v, 16);  // line_range
    putU8(v, 13);                        // opcode_base
    const uint8_t stdLens[12] = {0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1};
    for (uint8_t len : stdLens) putU8(v, len);
    putCStr(v, "");  // no dirs
    putCStr(v, "matrix.cc");
    putULEB(v, 0);
    putULEB(v, 0);
    putULEB(v, 0);
    putCStr(v, "");
    putU32At(v, hlenPos, static_cast<uint32_t>(v.size() - hlenPos - 4));

    constexpr uint32_t kRowsPerSequence = 1000;
    const uint32_t sequences = rowCount / kRowsPerSequence;
    for (uint32_t seq = 0; seq < sequences; ++seq) {
        // set_address
        putU8(v, 0);
        putULEB(v, 9);
        putU8(v, 2);
        putU64(v, static_cast<uint64_t>(seq) << 20);
        for (uint32_t i = 0; i < kRowsPerSequence; ++i) {
            // opcode 13: adjusted 0 -> op advance 0, line increment 0.
            putU8(v, 13);
        }
        putU8(v, 0);
        putULEB(v, 1);
        putU8(v, 1);  // end_sequence
    }
    putU32At(v, 0, static_cast<uint32_t>(v.size() - 4));
    return v;
}

}  // namespace

int main(int argc, char** argv) {
    uint32_t rows = 1'000'000;
    if (argc > 1) rows = static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10));
    auto section = buildMillionRowProgram(rows);

    DecodeOptions options;
    options.scratchBudget = 2u * 1024u * 1024u;
    options.rowBudget = 128ull * 1024ull * 1024ull;

    const auto start = std::chrono::steady_clock::now();
    auto result = decodeLineProgram(Bytes(section.data(), section.size()),
                                    options);
    const auto end = std::chrono::steady_clock::now();
    if (!result.ok()) {
        std::printf("decode failed: %s\n", errorMessage(result.error()));
        return 1;
    }
    const auto us =
        std::chrono::duration_cast<std::chrono::microseconds>(end - start)
            .count();
    const LineProgram& program = result.value();
    const size_t liveRows = program.addressIndex.size();
    std::printf("rows=%zu live=%zu time_ms=%lld section_KB=%zu\n",
                program.rows.size(), liveRows,
                static_cast<long long>(us / 1000), section.size() / 1024);
    if (liveRows != rows) {
        std::printf("row count mismatch\n");
        return 1;
    }
    return 0;
}

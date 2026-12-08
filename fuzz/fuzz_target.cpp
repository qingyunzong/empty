// Fuzz target for the DWARF .debug_line decoder.
//
// Build with a libFuzzer-compatible driver:
//   clang++ -std=c++20 -fsanitize=fuzzer,address,undefined \
//       -Iinclude src/dwarfline.cpp fuzz/fuzz_target.cpp -o fuzz_line
//
// A standalone regression mode (no libFuzzer) is also provided when built
// without -fsanitize=fuzzer: it either reads files given on the command line
// or drives an internal deterministic mutator over a synthetic corpus.
#include "dwarfline/dwarfline.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#if defined(__clang__) && defined(LIBFUZZER)
#define DWARFLINE_FUZZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) && defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PROCESSES)
#define DWARFLINE_FUZZER 1
#endif
#endif

using namespace dwarfline;

namespace {

// Every byte is treated as an untrusted .debug_line section. The decoder must
// either reject it with an ErrorCode or produce internally consistent rows.
void exercise(const uint8_t* data, size_t size) {
    Bytes section(data, size);
    DecodeOptions options;
    options.scratchBudget = 64u * 1024u;
    options.rowBudget = 256u * 1024u;

    if (auto one = decodeLineProgram(section, options); one.ok()) {
        for (const LineRow& row : one.value().rows) {
            if (!row.endSequence) {
                // Every live row must resolve to a valid backing file entry.
                if (row.file == nullptr) __builtin_trap();
            }
            const LineRow* found = one.value().find(row.address);
            (void)found;
        }
    }

    if (auto many = decodeLineSection(section, options); many.ok()) {
        for (const LineProgram& program : many.value().programs) {
            for (const LineRow& row : program.rows) {
                if (!row.endSequence && row.file == nullptr)
                    __builtin_trap();
            }
        }
        if (!many.value().flatRows.empty())
            (void)many.value().find(many.value().flatRows.front()->address);
    }
}

#ifndef DWARFLINE_FUZZER
struct Rng {
    uint64_t state = 0x9e3779b97f4a7c15ull;
    uint64_t next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }
};

// A small but structurally valid seed resembling a v4 unit.
std::vector<uint8_t> seed() {
    std::vector<uint8_t> v;
    auto u8 = [&](uint8_t b) { v.push_back(b); };
    auto u16 = [&](uint16_t x) { u8(x); u8(x >> 8); };
    auto u32 = [&](uint32_t x) {
        for (int i = 0; i < 4; ++i) u8(x >> (8 * i));
    };
    auto uleb = [&](uint64_t x) {
        do {
            uint8_t b = x & 0x7f;
            x >>= 7;
            if (x) b |= 0x80;
            u8(b);
        } while (x);
    };
    auto cstr = [&](const char* s) {
        v.insert(v.end(), s, s + std::strlen(s) + 1);
    };
    u32(0);
    u16(4);
    size_t hlen = v.size();
    u32(0);
    u8(1);
    u8(1);
    u8(1);
    u8(0xfb);
    u8(14);
    u8(13);
    for (int i = 0; i < 12; ++i)
        u8(static_cast<uint8_t>(i == 1 || i == 2 || i == 3 || i == 4 ||
                                        i == 8 || i == 11
                                    ? 1
                                    : 0));
    cstr("");
    cstr("f.cc");
    uleb(0);
    uleb(0);
    uleb(0);
    cstr("");
    u32(static_cast<uint32_t>(v.size() - hlen - 4));
    u8(0);
    uleb(9);
    u8(2);
    for (int i = 0; i < 8; ++i) u8(0);
    u8(1);
    u8(0);
    uleb(1);
    u8(1);
    u32(static_cast<uint32_t>(v.size() - 4));
    return v;
}
#endif

}  // namespace

#ifdef DWARFLINE_FUZZER
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    exercise(data, size);
    return 0;
}
#else
int main(int argc, char** argv) {
    if (argc > 1) {
        for (int i = 1; i < argc; ++i) {
            FILE* f = std::fopen(argv[i], "rb");
            if (!f) continue;
            std::fseek(f, 0, SEEK_END);
            long n = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            std::vector<uint8_t> buffer(n > 0 ? n : 0);
            if (n > 0 &&
                std::fread(buffer.data(), 1, buffer.size(), f) !=
                    buffer.size()) {
                std::fclose(f);
                continue;
            }
            std::fclose(f);
            exercise(buffer.data(), buffer.size());
        }
        std::printf("processed %d input(s)\n", argc - 1);
        return 0;
    }

    // Deterministic in-process mutation: mirrors what a coverage-guided fuzzer
    // would feed the decoder, so CI gets a smoke test without libFuzzer.
    std::vector<uint8_t> base = seed();
    Rng rng;
    for (int iteration = 0; iteration < 200000; ++iteration) {
        std::vector<uint8_t> sample = base;
        int mutations = 1 + static_cast<int>(rng.next() % 5);
        for (int m = 0; m < mutations; ++m) {
            size_t pos = rng.next() % sample.size();
            switch (rng.next() % 5) {
            case 0:
                sample[pos] = static_cast<uint8_t>(rng.next());
                break;
            case 1:
                sample[pos] ^= static_cast<uint8_t>(1u << (rng.next() % 8));
                break;
            case 2:
                sample[pos] = 0;
                break;
            case 3:
                sample[pos] = 0xff;
                break;
            default:
                sample.insert(sample.begin() + pos,
                              static_cast<uint8_t>(rng.next()));
                break;
            }
        }
        if ((rng.next() & 7) == 0 && sample.size() > 4)
            sample.resize(1 + rng.next() % (sample.size() - 1));
        exercise(sample.data(), sample.size());
    }
    std::printf("standalone fuzz smoke test passed\n");
    return 0;
}
#endif

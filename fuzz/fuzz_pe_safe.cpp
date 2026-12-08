// Standalone, dependency-free byte-mutation fuzzer for pe_safe.
//
// No libFuzzer is available in this environment, so this program implements
// its own engine:
//   * a corpus of well-formed PE32 / PE32+ images (structure-aware seeds),
//   * deterministic splitmix64 PRNG,
//   * byte flips, byte insertions/deletions, chunk copies, arithmetic on
//     random 1/2/4/8 byte words, and whole-buffer truncation/extension,
//   * repeated parse() under AddressSanitizer/UBSan.
//
// Every input is treated as hostile: the only correctness requirement is
// that parse() never reads out of bounds, never triggers UB and never leaks.
// Both accepted and rejected outcomes are valid; a crash is not.

#include "pe_safe/pe_safe.hpp"
#include "pe_builder.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

class Rng {
public:
    explicit Rng(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next() noexcept {
        std::uint64_t z = (state_ += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    std::size_t index(std::size_t bound) noexcept {
        return bound == 0 ? 0 : static_cast<std::size_t>(next() % bound);
    }
    bool one_in(std::size_t n) noexcept { return index(n) == 0; }

private:
    std::uint64_t state_;
};

using Bytes = std::vector<std::uint8_t>;

void mutate(Rng& rng, Bytes& buffer) {
    if (buffer.empty()) {
        buffer.push_back(static_cast<std::uint8_t>(rng.next()));
        return;
    }
    switch (rng.index(9)) {
    case 0: { // single byte flip
        std::size_t pos = rng.index(buffer.size());
        buffer[pos] ^= static_cast<std::uint8_t>(1u << rng.index(8));
        break;
    }
    case 1: { // random byte overwrite
        std::size_t pos = rng.index(buffer.size());
        buffer[pos] = static_cast<std::uint8_t>(rng.next());
        break;
    }
    case 2: { // word arithmetic (1/2/4/8 bytes)
        std::size_t width = std::size_t{1} << rng.index(4);
        if (buffer.size() >= width) {
            std::size_t pos = rng.index(buffer.size() - width + 1);
            std::uint64_t delta = rng.one_in(2)
                                      ? (rng.next() % 256)
                                      : static_cast<std::uint64_t>(-(rng.next() % 256));
            for (std::size_t i = 0; i < width; ++i) {
                buffer[pos + i] = static_cast<std::uint8_t>(
                    buffer[pos + i] + ((delta >> (8 * i)) & 0xff));
            }
        }
        break;
    }
    case 3: { // insert byte(s)
        std::size_t pos = rng.index(buffer.size() + 1);
        std::size_t count = 1 + rng.index(8);
        buffer.insert(buffer.begin() + pos, count,
                      static_cast<std::uint8_t>(rng.next()));
        break;
    }
    case 4: { // delete byte(s)
        std::size_t count = 1 + rng.index(std::min<std::size_t>(16, buffer.size()));
        std::size_t pos = rng.index(buffer.size() - count + 1);
        buffer.erase(buffer.begin() + pos, buffer.begin() + pos + count);
        break;
    }
    case 5: { // duplicate / move a chunk
        if (buffer.size() > 4) {
            std::size_t len = 1 + rng.index(std::min<std::size_t>(64, buffer.size() / 2));
            std::size_t src = rng.index(buffer.size() - len);
            std::size_t dst = rng.index(buffer.size());
            for (std::size_t i = 0; i < len && dst + i < buffer.size(); ++i)
                buffer[dst + i] = buffer[src + i];
        }
        break;
    }
    case 6: { // truncate
        std::size_t keep = rng.index(buffer.size() + 1);
        buffer.resize(keep);
        break;
    }
    case 7: { // append random bytes
        std::size_t count = rng.index(256);
        for (std::size_t i = 0; i < count; ++i)
            buffer.push_back(static_cast<std::uint8_t>(rng.next()));
        break;
    }
    default: { // multi-byte flip storm
        std::size_t flips = 1 + rng.index(8);
        for (std::size_t i = 0; i < flips && !buffer.empty(); ++i) {
            std::size_t pos = rng.index(buffer.size());
            buffer[pos] ^= static_cast<std::uint8_t>(rng.next());
        }
        break;
    }
    }

    // Cap the working set so a runaway input cannot dominate the run.
    constexpr std::size_t kMaxInput = 8u << 20; // 8 MiB fuzz ceiling
    if (buffer.size() > kMaxInput)
        buffer.resize(kMaxInput);
}

std::uint64_t parse_once(const Bytes& buffer) {
    std::unique_ptr<pe_safe::PeImage> image;
    pe_safe::ParseError error =
        pe_safe::parse(buffer.data(), buffer.size(), image);
    if (error == pe_safe::ParseError::kOk && image) {
        // Touch every parsed view so lazy-looking accesses are exercised.
        std::uint64_t acc = 0;
        for (const auto& section : image->sections())
            acc += section.virtual_address + section.characteristics;
        for (const auto& dll : image->imports()) {
            acc += dll.name.size();
            for (const auto& fn : dll.functions) acc += fn.name.size() + fn.ordinal;
        }
        for (const auto& fn : image->exports())
            acc += fn.ordinal + fn.name.size() + fn.forwarder.size();
        for (const auto& block : image->relocations())
            acc += block.page_rva + block.entries.size();
        for (const auto& cert : image->certificates())
            acc += cert.length + cert.data.size();
        for (const auto& part : image->authenticode().hash_parts)
            acc += part.size();
        return acc;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::size_t iterations = 200000;
    if (argc >= 2) iterations = std::stoull(argv[1]);
    std::uint64_t seed = 0xc0ffeeeeULL;
    if (argc >= 3) seed = std::stoull(argv[2]);

    Rng rng(seed);
    std::vector<Bytes> corpus;
    for (bool plus : {false, true}) {
        pe_test::Options opt;
        opt.pe32_plus = plus;
        corpus.push_back(pe_test::build_pe(opt));
        pe_test::Options stripped;
        stripped.pe32_plus = plus;
        stripped.with_certificate = false;
        corpus.push_back(pe_test::build_pe(stripped));
    }
    // A few deliberately degenerate starting points.
    corpus.emplace_back(1, 'M');
    corpus.emplace_back(64, 0);
    corpus.emplace_back(1024, 0xff);

    auto start = std::chrono::steady_clock::now();
    std::uint64_t accepted = 0;
    std::uint64_t sink = 0;

    for (std::size_t i = 0; i < iterations; ++i) {
        Bytes buffer = corpus[rng.index(corpus.size())];
        std::size_t rounds = 1 + rng.index(6);
        for (std::size_t r = 0; r < rounds; ++r) mutate(rng, buffer);
        sink += parse_once(buffer);
        std::unique_ptr<pe_safe::PeImage> image;
        if (pe_safe::parse(buffer.data(), buffer.size(), image) ==
            pe_safe::ParseError::kOk) {
            ++accepted;
            if (corpus.size() < 256 && rng.one_in(64))
                corpus.push_back(buffer); // keep interesting valid inputs
        }
    }

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();
    std::printf("fuzz: %zu iterations, %llu accepted, %lld ms, sink=%llu\n",
                iterations, static_cast<unsigned long long>(accepted),
                static_cast<long long>(elapsed),
                static_cast<unsigned long long>(sink));
    return 0;
}

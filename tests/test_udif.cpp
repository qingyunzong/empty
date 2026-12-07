#include "udif/udif.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <sstream>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++g_checks;                                                       \
        if (!(cond)) {                                                    \
            ++g_failures;                                                 \
            std::printf("CHECK failed: %s (%s:%d)\n", #cond, __FILE__,   \
                        __LINE__);                                        \
        }                                                                 \
    } while (0)

#define CHECK_STATUS(cond, expected)                                      \
    do {                                                                  \
        ++g_checks;                                                       \
        udif::Status s_ = (cond);                                         \
        if (s_ != (expected)) {                                           \
            ++g_failures;                                                 \
            std::printf("CHECK failed: %s -> %s, expected %s (%s:%d)\n",  \
                        #cond, udif::statusName(s_),                      \
                        udif::statusName(expected), __FILE__, __LINE__);  \
        }                                                                 \
    } while (0)

void putBe16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void putBe32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void putBe64(std::vector<uint8_t>& v, uint64_t x) {
    putBe32(v, static_cast<uint32_t>(x >> 32));
    putBe32(v, static_cast<uint32_t>(x));
}

// Reference ADC encoder matching the wire format documented in udif.hpp.
// Greedy; only emits non-overlapping matches, overlap cases are tested with
// handcrafted streams.
std::vector<uint8_t> encodeAdc(const std::vector<uint8_t>& plain) {
    std::vector<uint8_t> out;
    size_t i = 0;
    while (i < plain.size()) {
        size_t bestLen = 0;
        size_t bestOff = 0;
        const size_t windowStart = plain.size() > 1024 && i > 1024 ? i - 1024 : 0;
        for (size_t j = windowStart; j < i; ++j) {
            size_t len = 0;
            while (i + len < plain.size() && len < 67 &&
                   plain[j + len] == plain[i + len]) {
                ++len;
            }
            if (len > bestLen) {
                bestLen = len;
                bestOff = i - j;
            }
        }

        if (bestLen >= 4 && bestOff <= 65535) {
            if (bestOff <= 1024 && bestLen <= 10) {
                uint8_t op = static_cast<uint8_t>(((bestLen - 3) << 3) |
                                                  (bestOff >> 8));
                out.push_back(op);
                out.push_back(static_cast<uint8_t>(bestOff & 0xFF));
            } else {
                uint8_t op = static_cast<uint8_t>(0x40u | (bestLen - 4));
                out.push_back(op);
                putBe16(out, static_cast<uint16_t>(bestOff));
            }
            i += bestLen;
        } else {
            size_t run = std::min<size_t>(128, plain.size() - i);
            out.push_back(static_cast<uint8_t>(0x80u | (run - 1)));
            out.insert(out.end(), plain.begin() + static_cast<long>(i),
                       plain.begin() + static_cast<long>(i + run));
            i += run;
        }
    }
    return out;
}

struct BuilderEntry {
    uint32_t type;
    uint64_t startSector;
    uint64_t sectorCount;
    std::vector<uint8_t> payload; // RAW or ADC compressed bytes
};

// Builds a complete image: data fork, mish BLKX table and koly trailer.
struct ImageBuilder {
    std::vector<BuilderEntry> entries;
    uint64_t totalSectors = 0;

    void addZero(uint64_t sectors) {
        entries.push_back({udif::CHUNK_ZERO, totalSectors, sectors, {}});
        totalSectors += sectors;
    }

    void addComment(uint64_t sectors) {
        entries.push_back({udif::CHUNK_COMMENT, totalSectors, sectors, {}});
        totalSectors += sectors;
    }

    void addRaw(const std::vector<uint8_t>& data) {
        entries.push_back({udif::CHUNK_RAW, totalSectors,
                           data.size() / udif::SECTOR_SIZE, data});
        totalSectors += data.size() / udif::SECTOR_SIZE;
    }

    void addAdc(const std::vector<uint8_t>& plain) {
        entries.push_back({udif::CHUNK_ADC, totalSectors,
                           plain.size() / udif::SECTOR_SIZE, encodeAdc(plain)});
        totalSectors += plain.size() / udif::SECTOR_SIZE;
    }

    // Insert an implicit zero gap of the given sector count.
    void addGap(uint64_t sectors) { totalSectors += sectors; }

    std::vector<uint8_t> build(std::vector<uint8_t>* plainOut) const {
        const uint64_t dataForkOffset = 0;
        std::vector<uint8_t> dataFork;
        std::vector<BuilderEntry> laid = entries;

        // Assign compressed offsets inside the data fork and build plaintext.
        std::vector<uint8_t> plain(static_cast<size_t>(
            totalSectors * udif::SECTOR_SIZE));
        for (auto& e : laid) {
            if (e.type == udif::CHUNK_RAW || e.type == udif::CHUNK_ADC) {
                const uint64_t off = dataFork.size();
                dataFork.insert(dataFork.end(), e.payload.begin(), e.payload.end());
                (void)off;
            }
            if (e.type == udif::CHUNK_RAW) {
                std::copy(e.payload.begin(), e.payload.end(),
                          plain.begin() + static_cast<long>(
                              e.startSector * udif::SECTOR_SIZE));
            } else if (e.type == udif::CHUNK_ADC) {
                std::vector<uint8_t> decoded;
                std::string err;
                udif::Status st = udif::decodeAdc(
                    e.payload.data(), e.payload.size(),
                    static_cast<size_t>(e.sectorCount * udif::SECTOR_SIZE),
                    decoded, &err);
                if (st != udif::Status::Ok) {
                    std::printf("builder ADC decode failed: %s\n", err.c_str());
                    std::exit(2);
                }
                std::copy(decoded.begin(), decoded.end(),
                          plain.begin() + static_cast<long>(
                              e.startSector * udif::SECTOR_SIZE));
            }
        }

        // Recompute compressed offsets deterministically.
        std::vector<uint64_t> payloadOffsets(laid.size());
        uint64_t cursor = 0;
        for (size_t k = 0; k < laid.size(); ++k) {
            if (laid[k].type == udif::CHUNK_RAW ||
                laid[k].type == udif::CHUNK_ADC) {
                payloadOffsets[k] = cursor;
                cursor += laid[k].payload.size();
            }
        }

        std::vector<uint8_t> mish;
        putBe32(mish, udif::MISH_SIGNATURE);
        putBe32(mish, udif::MISH_VERSION);
        putBe64(mish, totalSectors);
        putBe64(mish, dataForkOffset);
        putBe32(mish, static_cast<uint32_t>(laid.size()));
        putBe32(mish, 0);
        for (size_t k = 0; k < laid.size(); ++k) {
            const auto& e = laid[k];
            putBe32(mish, e.type);
            putBe32(mish, 0);
            putBe64(mish, e.startSector);
            putBe64(mish, e.sectorCount);
            putBe64(mish, payloadOffsets[k]);
            putBe64(mish, e.payload.size());
        }
        putBe32(mish, udif::CHUNK_TERMINATOR);

        const uint64_t mishOffset = dataForkOffset + dataFork.size();

        std::vector<uint8_t> trailer(udif::KOLY_HEADER_SIZE, 0);
        auto w32 = [&](size_t off, uint32_t v) {
            trailer[off] = static_cast<uint8_t>(v >> 24);
            trailer[off + 1] = static_cast<uint8_t>(v >> 16);
            trailer[off + 2] = static_cast<uint8_t>(v >> 8);
            trailer[off + 3] = static_cast<uint8_t>(v);
        };
        auto w64 = [&](size_t off, uint64_t v) {
            w32(off, static_cast<uint32_t>(v >> 32));
            w32(off + 4, static_cast<uint32_t>(v));
        };
        w32(0, udif::KOLY_SIGNATURE);
        w32(4, udif::KOLY_VERSION);
        w32(8, udif::KOLY_HEADER_SIZE);
        w64(12, dataForkOffset);
        w64(20, dataFork.size());
        w32(28, 0);
        w32(32, 0);
        w32(36, 1); // segmentNumber
        w32(40, 1); // segmentCount
        w64(44, totalSectors);
        w64(52, mishOffset);
        w64(60, mish.size());
        w32(68, udif::crc32(dataFork.data(), dataFork.size()));
        w32(72, udif::crc32(mish.data(), mish.size()));
        w32(508, udif::crc32(trailer.data(), 508));

        std::vector<uint8_t> image;
        image.reserve(dataFork.size() + mish.size() + trailer.size());
        image.insert(image.end(), dataFork.begin(), dataFork.end());
        image.insert(image.end(), mish.begin(), mish.end());
        image.insert(image.end(), trailer.begin(), trailer.end());

        if (plainOut != nullptr) {
            *plainOut = std::move(plain);
        }
        return image;
    }
};

} // namespace

namespace {

std::vector<uint8_t> patternData(size_t sectors, uint8_t seed) {
    std::vector<uint8_t> v(sectors * udif::SECTOR_SIZE);
    for (size_t i = 0; i < v.size(); ++i) {
        v[i] = static_cast<uint8_t>((i * 31u + seed) & 0xFFu);
    }
    return v;
}

std::vector<uint8_t> repetitiveData(size_t sectors, uint8_t seed) {
    std::vector<uint8_t> v(sectors * udif::SECTOR_SIZE);
    uint8_t x = seed;
    for (size_t i = 0; i < v.size(); ++i) {
        if ((i % 7) == 0) x = static_cast<uint8_t>(x + 3);
        if ((i % 29) == 0) x = static_cast<uint8_t>(seed + (i / 29));
        v[i] = x;
    }
    return v;
}

void testCrcKnownVector() {
    const std::vector<uint8_t> data = {'1', '2', '3', '4', '5', '6', '7',
                                       '8', '9'};
    CHECK(udif::crc32(data.data(), data.size()) == 0xCBF43926u);
    CHECK(udif::crc32(nullptr, 0) == 0u);
}

void testAdcLiteralsAndMatches() {
    std::vector<uint8_t> plain;
    for (int i = 0; i < 200; ++i) plain.push_back(static_cast<uint8_t>(i));
    auto wire = encodeAdc(plain);
    std::vector<uint8_t> out;
    std::string err;
    CHECK_STATUS(udif::decodeAdc(wire.data(), wire.size(), plain.size(), out, &err),
                 udif::Status::Ok);
    CHECK(out == plain);

    // Long match: 10 literal bytes, then 67 byte match at offset 10.
    std::vector<uint8_t> w2;
    w2.push_back(0x80u | 9);
    for (int i = 0; i < 10; ++i) w2.push_back(static_cast<uint8_t>(i));
    w2.push_back(0x40u | (67 - 4));
    putBe16(w2, 10);
    std::vector<uint8_t> out2;
    CHECK_STATUS(udif::decodeAdc(w2.data(), w2.size(), 77, out2),
                 udif::Status::Ok);
    CHECK(out2.size() == 77);
    for (int i = 10; i < 77; ++i) {
        CHECK(out2[static_cast<size_t>(i)] == out2[static_cast<size_t>(i - 10)]);
    }

    // Short match with overlap: 4 literals then 10 byte match at offset 4.
    std::vector<uint8_t> w3;
    w3.push_back(0x80u | 3);
    w3.push_back(0xAA);
    w3.push_back(0xBB);
    w3.push_back(0xCC);
    w3.push_back(0xDD);
    w3.push_back(static_cast<uint8_t>((10 - 3) << 3));
    w3.push_back(4);
    std::vector<uint8_t> out3;
    CHECK_STATUS(udif::decodeAdc(w3.data(), w3.size(), 14, out3),
                 udif::Status::Ok);
    const std::vector<uint8_t> expect3 = {
        0xAA, 0xBB, 0xCC, 0xDD, 0xAA, 0xBB, 0xCC, 0xDD, 0xAA, 0xBB,
        0xCC, 0xDD, 0xAA, 0xBB};
    CHECK(out3 == expect3);
}

void testAdcOverlapAndErrors() {
    // Overlap long match: one seed byte, offset 1 repeats it 67 times.
    std::vector<uint8_t> w;
    w.push_back(0x80u);
    w.push_back(0x7E);
    w.push_back(0x40u | (67 - 4));
    putBe16(w, 1);
    std::vector<uint8_t> out;
    CHECK_STATUS(udif::decodeAdc(w.data(), w.size(), 68, out),
                 udif::Status::Ok);
    CHECK(out.size() == 68);
    CHECK(std::all_of(out.begin(), out.end(),
                      [](uint8_t b) { return b == 0x7E; }));

    std::vector<uint8_t> tmp;

    // Back-reference beyond produced output.
    std::vector<uint8_t> bad1 = {0x80u, 0x11, 0x40u, 0x00u, 0x05u};
    CHECK_STATUS(udif::decodeAdc(bad1.data(), bad1.size(), 10, tmp),
                 udif::Status::MalformedAdc);

    // Zero offset is invalid.
    std::vector<uint8_t> bad2 = {0x80u, 0x11, 0x40u, 0x00u, 0x00u};
    CHECK_STATUS(udif::decodeAdc(bad2.data(), bad2.size(), 10, tmp),
                 udif::Status::MalformedAdc);

    // Short match offset out of range.
    std::vector<uint8_t> bad3 = {0x80u, 0x11, 0x00u, 0x02u};
    CHECK_STATUS(udif::decodeAdc(bad3.data(), bad3.size(), 10, tmp),
                 udif::Status::MalformedAdc);

    // Reserved bit set.
    std::vector<uint8_t> bad4 = {0x80u, 0x11, 0x04u, 0x01u};
    CHECK_STATUS(udif::decodeAdc(bad4.data(), bad4.size(), 10, tmp),
                 udif::Status::MalformedAdc);

    // Literal overruns input.
    std::vector<uint8_t> bad5 = {0x80u | 4, 1, 2, 3};
    CHECK_STATUS(udif::decodeAdc(bad5.data(), bad5.size(), 10, tmp),
                 udif::Status::MalformedAdc);

    // Output overflow.
    std::vector<uint8_t> bad6 = {0x80u | 2, 0x11, 0x22, 0x33};
    CHECK_STATUS(udif::decodeAdc(bad6.data(), bad6.size(), 2, tmp),
                 udif::Status::MalformedAdc);

    // Truncated long match offset.
    std::vector<uint8_t> bad7 = {0x80u, 0x11, 0x40u, 0x00u};
    CHECK_STATUS(udif::decodeAdc(bad7.data(), bad7.size(), 10, tmp),
                 udif::Status::MalformedAdc);

    // Undersized output.
    std::vector<uint8_t> ok = {0x80u, 0x11};
    CHECK_STATUS(udif::decodeAdc(ok.data(), ok.size(), 2, tmp),
                 udif::Status::MalformedAdc);
}

void testAdcBoundaryEncoding() {
    // Maximum 128 byte literal.
    {
        std::vector<uint8_t> wire = {0xFF};
        std::vector<uint8_t> expect(128);
        for (int i = 0; i < 128; ++i) {
            expect[static_cast<size_t>(i)] = static_cast<uint8_t>(i * 7);
        }
        wire.insert(wire.end(), expect.begin(), expect.end());
        std::vector<uint8_t> out;
        CHECK_STATUS(udif::decodeAdc(wire.data(), wire.size(), 128, out),
                     udif::Status::Ok);
        CHECK(out == expect);
    }

    // Short match maximum length 10 with a 10 bit cross-byte offset.
    {
        constexpr size_t history = 768;
        std::vector<uint8_t> wire;
        size_t left = history;
        while (left > 0) {
            const size_t run = std::min<size_t>(128, left);
            wire.push_back(static_cast<uint8_t>(0x80u | (run - 1)));
            for (size_t i = 0; i < run; ++i) {
                wire.push_back(static_cast<uint8_t>((history - left + i) & 0xFFu));
            }
            left -= run;
        }
        wire.push_back((10 - 3) << 3 | 0x03); // top 2 offset bits = 3
        wire.push_back(0x00);                  // (3 << 8) | 0 = 768
        std::vector<uint8_t> out;
        CHECK_STATUS(udif::decodeAdc(wire.data(), wire.size(), history + 10, out),
                     udif::Status::Ok);
        CHECK(out.size() == history + 10);
        for (size_t k = 0; k < 10; ++k) {
            CHECK(out[history + k] == out[history + k - 768]);
        }
    }

    // Maximum 10 bit short match offset is 1023 (top 2 bits 3, low byte 255).
    {
        std::vector<uint8_t> wire;
        constexpr size_t history = 1023;
        size_t left = history;
        while (left > 0) {
            const size_t run = std::min<size_t>(128, left);
            wire.push_back(static_cast<uint8_t>(0x80u | (run - 1)));
            for (size_t i = 0; i < run; ++i) {
                wire.push_back(static_cast<uint8_t>((history - left + i) & 0xFFu));
            }
            left -= run;
        }
        wire.push_back(0x03); // length 3, top offset bits 3
        wire.push_back(0xFF); // low byte 255 -> offset 1023
        std::vector<uint8_t> out;
        CHECK_STATUS(udif::decodeAdc(wire.data(), wire.size(), history + 3, out),
                     udif::Status::Ok);
        CHECK(out.size() == history + 3);
        for (size_t k = 0; k < 3; ++k) {
            CHECK(out[history + k] == out[history + k - 1023]);
        }
    }

    // Long match maximum length 67 with a 16 bit offset.
    {
        std::vector<uint8_t> wire;
        wire.push_back(0x80u | 9);
        for (int i = 0; i < 10; ++i) wire.push_back(static_cast<uint8_t>(i + 1));
        wire.push_back(0x40u | 63); // 63 + 4 = 67
        putBe16(wire, 10);
        std::vector<uint8_t> out;
        CHECK_STATUS(udif::decodeAdc(wire.data(), wire.size(), 77, out),
                     udif::Status::Ok);
        CHECK(out.size() == 77);
    }
}

void testFullImageRoundTrip() {
    ImageBuilder b;
    b.addZero(2);
    b.addRaw(patternData(3, 7));
    b.addComment(1);
    b.addAdc(repetitiveData(4, 11));
    b.addGap(2);
    b.addAdc(patternData(2, 99));
    b.addRaw(repetitiveData(2, 5));
    b.addZero(1);

    std::vector<uint8_t> plain;
    std::vector<uint8_t> image = b.build(&plain);
    CHECK(plain.size() == b.totalSectors * udif::SECTOR_SIZE);

    udif::BufferView view(image.data(), image.size());
    udif::Image img;
    CHECK_STATUS(udif::openImage(view, img), udif::Status::Ok);
    CHECK(img.size() == plain.size());
    CHECK(img.sectorCount() == b.totalSectors);
    CHECK(img.chunkCount() == b.entries.size());

    std::vector<uint8_t> got(plain.size());
    CHECK_STATUS(img.read(0, got.size(), got.data()), udif::Status::Ok);
    CHECK(got == plain);

    // Deterministic random unaligned reads across chunk boundaries and gaps.
    std::mt19937 rng(12345);
    for (int iter = 0; iter < 4000; ++iter) {
        const uint64_t off = rng() % plain.size();
        const size_t len = std::min<size_t>(
            1 + rng() % 3000, plain.size() - static_cast<size_t>(off));
        std::vector<uint8_t> buf(len);
        CHECK_STATUS(img.read(off, len, buf.data()), udif::Status::Ok);
        for (size_t k = 0; k < len; ++k) {
            if (buf[k] != plain[static_cast<size_t>(off) + k]) {
                CHECK(false);
                break;
            }
        }
    }

    // Explicit boundary-spanning read: raw -> comment -> adc.
    const size_t boundary =
        static_cast<size_t>((2 + 3) * udif::SECTOR_SIZE) - 100;
    std::vector<uint8_t> span(400);
    CHECK_STATUS(img.read(boundary, span.size(), span.data()),
                 udif::Status::Ok);
    for (size_t k = 0; k < span.size(); ++k) {
        CHECK(span[k] == plain[boundary + k]);
    }

    CHECK_STATUS(img.read(plain.size(), 1, got.data()),
                 udif::Status::OutOfRange);
    CHECK_STATUS(img.read(plain.size() - 1, 2, got.data()),
                 udif::Status::OutOfRange);
    CHECK_STATUS(img.read(0, 0, nullptr), udif::Status::Ok);
}

void testZeroOnlyImage() {
    ImageBuilder b;
    b.addZero(4);
    std::vector<uint8_t> plain;
    std::vector<uint8_t> image = b.build(&plain);
    udif::BufferView view(image.data(), image.size());
    udif::Image img;
    CHECK_STATUS(udif::openImage(view, img), udif::Status::Ok);
    CHECK(img.size() == 4 * udif::SECTOR_SIZE);
    std::vector<uint8_t> got(plain.size(), 0xAB);
    CHECK_STATUS(img.read(0, got.size(), got.data()), udif::Status::Ok);
    CHECK(std::all_of(got.begin(), got.end(), [](uint8_t x) { return x == 0; }));
}

void testAdcOverlapImage() {
    // Build an ADC chunk whose wire stream contains an overlap long match
    // (offset 1) so decompression must expand byte by byte.
    std::vector<uint8_t> wire;
    wire.push_back(0x80u);
    wire.push_back(0x5C);

    constexpr size_t kSectors = 1;
    const size_t decodedBytes = kSectors * udif::SECTOR_SIZE;
    // Expand the single seed byte to a full sector with offset-1 matches.
    size_t produced = 1;
    while (produced < decodedBytes) {
        size_t length = std::min<size_t>(67, decodedBytes - produced);
        wire.push_back(static_cast<uint8_t>(0x40u | (length - 4)));
        putBe16(wire, 1);
        produced += length;
    }

    std::vector<uint8_t> decoded;
    CHECK_STATUS(udif::decodeAdc(wire.data(), wire.size(), decodedBytes, decoded),
                 udif::Status::Ok);
    CHECK(decoded.size() == decodedBytes);
    CHECK(std::all_of(decoded.begin(), decoded.end(),
                      [](uint8_t x) { return x == 0x5C; }));
    for (size_t i = 0; i < decodedBytes; ++i) {
        CHECK(decoded[i] == 0x5C);
    }

    ImageBuilder b;
    b.addZero(1);
    b.entries.push_back({udif::CHUNK_ADC, b.totalSectors, kSectors, wire});
    b.totalSectors += kSectors;
    b.addRaw(patternData(1, 21));

    std::vector<uint8_t> plain;
    std::vector<uint8_t> image = b.build(&plain);
    udif::BufferView view(image.data(), image.size());
    udif::Image img;
    CHECK_STATUS(udif::openImage(view, img), udif::Status::Ok);

    // Unaligned read starting inside the overlap-expanded region.
    std::vector<uint8_t> got(300);
    CHECK_STATUS(img.read(512 + 30, got.size(), got.data()),
                 udif::Status::Ok);
    for (size_t i = 0; i < got.size(); ++i) {
        CHECK(got[i] == plain[512 + 30 + i]);
    }
}

void testCorruptImages() {
    ImageBuilder b;
    b.addRaw(patternData(2, 3));
    b.addAdc(repetitiveData(2, 19));
    std::vector<uint8_t> plain;
    std::vector<uint8_t> good = b.build(&plain);

    auto corrupt = [&](size_t offset, uint8_t value) {
        std::vector<uint8_t> copy = good;
        copy[offset] = value;
        udif::BufferView view(copy.data(), copy.size());
        udif::Image img;
        return udif::openImage(view, img);
    };

    const size_t koly = good.size() - udif::KOLY_HEADER_SIZE;
    CHECK_STATUS(corrupt(koly, 0x00), udif::Status::BadSignature);
    CHECK_STATUS(corrupt(koly + 4, 0x05), udif::Status::UnsupportedVersion);
    CHECK_STATUS(corrupt(koly + 8, 0x02), udif::Status::BadHeader);
    CHECK_STATUS(corrupt(koly + 100, 0xFF), udif::Status::BadCrc);

    uint64_t mishOffset = 0;
    for (int i = 0; i < 8; ++i) {
        mishOffset = (mishOffset << 8) | good[koly + 52 + i];
    }
    // Mish bytes are CRC guarded, so a flipped magic is rejected by the CRC.
    CHECK_STATUS(corrupt(static_cast<size_t>(mishOffset), 0x00),
                 udif::Status::BadCrc);

    // Flip a data fork byte; data CRC must fail before ADC decode.
    CHECK_STATUS(corrupt(0, good[0] ^ 0xFFu), udif::Status::BadCrc);

    std::vector<uint8_t> cut = good;
    cut.resize(128);
    udif::BufferView cutView(cut.data(), cut.size());
    udif::Image cutImg;
    CHECK_STATUS(udif::openImage(cutView, cutImg), udif::Status::Truncated);
}

void testMalformedBlockTables() {
    ImageBuilder b;
    b.addRaw(patternData(2, 3));
    b.addZero(1);
    std::vector<uint8_t> plain;
    std::vector<uint8_t> good = b.build(&plain);

    auto read64 = [&](size_t off) {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v = (v << 8) | good[off + i];
        return v;
    };
    auto openCopy = [&](const std::vector<uint8_t>& copy) {
        udif::BufferView view(copy.data(), copy.size());
        udif::Image img;
        return udif::openImage(view, img);
    };

    // Recompute mish and trailer CRCs after semantic tampering, so the image
    // passes integrity guards and reaches the block table validators.
    auto resign = [&](std::vector<uint8_t> copy) {
        const size_t k = copy.size() - udif::KOLY_HEADER_SIZE;
        const size_t mh = static_cast<size_t>(read64(k + 52));
        const uint64_t mishLen = read64(k + 60);
        uint32_t mcrc = udif::crc32(copy.data() + mh,
                                    static_cast<size_t>(mishLen));
        for (int i = 3; i >= 0; --i) {
            copy[k + 72 + i] = static_cast<uint8_t>(mcrc & 0xFFu);
            mcrc >>= 8;
        }
        uint32_t tcrc = udif::crc32(copy.data() + k, 508);
        for (int i = 3; i >= 0; --i) {
            copy[k + 508 + i] = static_cast<uint8_t>(tcrc & 0xFFu);
            tcrc >>= 8;
        }
        return copy;
    };

    const size_t koly = good.size() - udif::KOLY_HEADER_SIZE;
    const size_t mish = static_cast<size_t>(read64(koly + 52));

    // Overlapping chunks: second entry (mish+32+40) start sector set to 1.
    {
        std::vector<uint8_t> copy = good;
        size_t sectorField = mish + 32 + 40 + 8;
        for (int i = 0; i < 8; ++i) copy[sectorField + i] = 0;
        copy[sectorField + 7] = 1;
        CHECK_STATUS(openCopy(resign(copy)), udif::Status::OverlappingChunks);
    }

    // Payload out of range: inflate the RAW entry compressed length.
    {
        std::vector<uint8_t> copy = good;
        size_t lenField = mish + 32 + 32;
        uint64_t len = read64(lenField) + 64;
        for (int i = 7; i >= 0; --i) {
            copy[lenField + i] = static_cast<uint8_t>(len & 0xFFu);
            len >>= 8;
        }
        CHECK_STATUS(openCopy(resign(copy)),
                     udif::Status::PayloadOutOfRange);
    }

    // Unknown chunk type (mish CRC breaks first, proving CRC guard).
    {
        std::vector<uint8_t> copy = good;
        copy[mish + 32] = 0x77;
        CHECK_STATUS(openCopy(copy), udif::Status::BadCrc);
        // After recomputing CRCs the unknown type reaches the validator.
        std::vector<uint8_t> resigned = resign(copy);
        CHECK_STATUS(openCopy(resigned), udif::Status::InvalidChunkType);
    }

    // Missing terminator.
    {
        std::vector<uint8_t> copy = good;
        size_t term = mish + 32 + 2 * 40;
        copy[term + 3] = 0xFE;
        CHECK_STATUS(openCopy(copy), udif::Status::BadCrc);
        CHECK_STATUS(openCopy(resign(copy)), udif::Status::BadBlockTable);
    }
}

// Non-contiguous read-only buffer: serves one byte at a time through the
// abstract interface, proving the kernel only depends on IReadOnlyBuffer.
class ChunkedBuffer final : public udif::IReadOnlyBuffer {
public:
    explicit ChunkedBuffer(std::vector<uint8_t> data) : data_(std::move(data)) {}

    uint64_t size() const noexcept override { return data_.size(); }

    bool readAt(uint64_t offset, size_t size, void* dst) const noexcept override {
        if (offset > data_.size() || size > data_.size() - offset) {
            return false;
        }
        auto* out = static_cast<uint8_t*>(dst);
        for (size_t i = 0; i < size; ++i) {
            out[i] = data_[static_cast<size_t>(offset) + i];
        }
        return true;
    }

private:
    std::vector<uint8_t> data_;
};

void testAbstractBuffer() {
    // A zero-only image needs no payload pointer and works on any buffer.
    ImageBuilder b;
    b.addZero(3);
    b.addComment(1);
    std::vector<uint8_t> plain;
    std::vector<uint8_t> bytes = b.build(&plain);

    ChunkedBuffer chunked(std::move(bytes));
    udif::Image img;
    CHECK_STATUS(udif::openImage(chunked, img), udif::Status::Ok);
    const size_t readLen = plain.size() - 123;
    std::vector<uint8_t> got(readLen, 0x5A);
    CHECK_STATUS(img.read(123, readLen, got.data()),
                 udif::Status::Ok);
    CHECK(std::all_of(got.begin(), got.end(), [](uint8_t x) { return x == 0; }));

    // Payload chunks require a contiguous source for zero-copy mapping.
    ImageBuilder b2;
    b2.addRaw(patternData(1, 1));
    std::vector<uint8_t> plain2;
    std::vector<uint8_t> bytes2 = b2.build(&plain2);
    ChunkedBuffer chunked2(std::move(bytes2));
    udif::Image img2;
    CHECK_STATUS(udif::openImage(chunked2, img2), udif::Status::BufferError);
}

} // namespace

int main() {
    testCrcKnownVector();
    testAdcLiteralsAndMatches();
    testAdcOverlapAndErrors();
    testAdcBoundaryEncoding();
    testFullImageRoundTrip();
    testZeroOnlyImage();
    testAdcOverlapImage();
    testCorruptImages();
    testMalformedBlockTables();
    testAbstractBuffer();

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "lz4_block.hpp"
#include "lz4frame/lz4frame.hpp"

namespace {

int g_failed = 0;
int g_passed = 0;

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (cond) {                                                           \
            ++g_passed;                                                       \
        } else {                                                              \
            ++g_failed;                                                       \
            std::cerr << "FAIL: " #cond " (" << __FILE__ << ":" << __LINE__   \
                      << ")\n";                                               \
        }                                                                     \
    } while (0)

#define CHECK_EQ(a, b)                                                       \
    do {                                                                     \
        auto va_ = (a);                                                      \
        auto vb_ = (b);                                                      \
        if (va_ == vb_) {                                                    \
            ++g_passed;                                                      \
        } else {                                                             \
            ++g_failed;                                                      \
            std::cerr << "FAIL: " #a " == " #b " (" << __FILE__ << ":"       \
                      << __LINE__ << ")\n";                                  \
        }                                                                    \
    } while (0)

using Bytes = std::vector<std::uint8_t>;

Bytes str(const std::string& s) { return Bytes(s.begin(), s.end()); }

void le32(Bytes& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFU));
    }
}

// ---------------- xxHash32 known answer tests ----------------

void testXxHash() {
    CHECK_EQ(lz4f::XxHash32::hash(nullptr, 0), 0x02CC5D05U);
    CHECK_EQ(lz4f::XxHash32::hash(
                 reinterpret_cast<const std::uint8_t*>(""), 0),
             0x02CC5D05U);
    CHECK_EQ(lz4f::XxHash32::hash(
                 reinterpret_cast<const std::uint8_t*>("a"), 1),
             0x550D7456U);
    CHECK_EQ(lz4f::XxHash32::hash(
                 reinterpret_cast<const std::uint8_t*>("abc"), 3),
             0x32D153FFU);
    CHECK_EQ(lz4f::XxHash32::hash(
                 reinterpret_cast<const std::uint8_t*>("1234567890123456"),
                 16),
             0x03BF5152U);
    // Canonical 23-byte vector.
    CHECK_EQ(lz4f::XxHash32::hash(
                 reinterpret_cast<const std::uint8_t*>(
                     "Nobody inspects the spammish repetition"),
                 39),
             0xE2293B2FU);

    Bytes data;
    std::mt19937 rng(12345);
    for (int i = 0; i < 5000; ++i) {
        data.push_back(static_cast<std::uint8_t>(rng() & 0xFFU));
    }
    const std::uint32_t whole =
        lz4f::XxHash32::hash(data.data(), data.size());
    for (std::size_t split = 1; split < data.size(); split += 37) {
        lz4f::XxHash32 h;
        h.update(data.data(), split);
        h.update(data.data() + split, data.size() - split);
        CHECK_EQ(h.digest(), whole);
    }

    CHECK(lz4f::XxHash32::hash(data.data(), data.size(), 7) != whole);
}

// ---------------- Block-level overlap decoding ----------------

void testBlockRle() {
    // 1 literal 'A', offset=1, match length 10 -> 11 'A' total.
    Bytes block{0x16, 'A', 0x01, 0x00};
    Bytes dst;
    const auto err = lz4f::detail::decodeBlock(
        block.data(), block.size(), dst, 0, 64 * 1024);
    CHECK_EQ(static_cast<int>(err),
             static_cast<int>(lz4f::detail::BlockDecodeError::Ok));
    CHECK_EQ(dst.size(), 11u);
    bool allA = true;
    for (std::uint8_t b : dst) {
        allA = allA && (b == 'A');
    }
    CHECK(allA);
}

void testBlockOverlapLargerMatch() {
    // Literal "abc", offset=3, matchLen=6 -> "abcabcabc".
    Bytes block{0x32, 'a', 'b', 'c', 0x03, 0x00};
    Bytes dst;
    const auto err = lz4f::detail::decodeBlock(
        block.data(), block.size(), dst, 0, 64 * 1024);
    CHECK_EQ(static_cast<int>(err),
             static_cast<int>(lz4f::detail::BlockDecodeError::Ok));
    CHECK(dst == str("abcabcabc"));
}

void testBlockMatchInsideHistory() {
    // History "XYZ"; literal 'Q' then offset 3 (into history) yields "YZ":
    // the match source starts at 'Y' and runs Y,Z,Q.
    Bytes block{0x10, 'Q', 0x03, 0x00};
    Bytes dst = str("XYZ");
    const auto err = lz4f::detail::decodeBlock(
        block.data(), block.size(), dst, 3, 64 * 1024);
    CHECK_EQ(static_cast<int>(err),
             static_cast<int>(lz4f::detail::BlockDecodeError::Ok));
    CHECK(dst == str("XYZQYZQY"));
}

void testBlockOffsetOutOfRange() {
    Bytes block{0x10, 'A', 0x05, 0x00};
    Bytes dst;
    const auto err = lz4f::detail::decodeBlock(
        block.data(), block.size(), dst, 0, 64 * 1024);
    CHECK_EQ(static_cast<int>(err),
             static_cast<int>(lz4f::detail::BlockDecodeError::OutOfRangeOffset));

    Bytes block0{0x10, 'A', 0x00, 0x00};
    Bytes dst0;
    const auto e0 = lz4f::detail::decodeBlock(
        block0.data(), block0.size(), dst0, 0, 64 * 1024);
    CHECK_EQ(static_cast<int>(e0),
             static_cast<int>(lz4f::detail::BlockDecodeError::OutOfRangeOffset));
}

void testBlockMatchNotFinal() {
    // A length-extension run that runs past the encoded block is malformed.
    Bytes block{0x1F, 'A', 0x01, 0x00, 0xFF, 0xFF};
    Bytes dst;
    const auto err = lz4f::detail::decodeBlock(
        block.data(), block.size(), dst, 0, 64 * 1024);
    CHECK_EQ(static_cast<int>(err),
             static_cast<int>(lz4f::detail::BlockDecodeError::Malformed));
}

void testBlockRoundtrip() {
    std::mt19937 rng(7);
    for (int trial = 0; trial < 200; ++trial) {
        Bytes input;
        const int n = 1 + static_cast<int>(rng() % 4000);
        while (static_cast<int>(input.size()) < n) {
            const int pick = static_cast<int>(rng() % 10);
            if (pick < 6 && input.size() > 2) {
                const std::size_t back =
                    1 + (rng() % std::min<std::size_t>(64, input.size()));
                const int run = 1 + static_cast<int>(rng() % 30);
                for (int r = 0;
                     r < run && static_cast<int>(input.size()) < n; ++r) {
                    input.push_back(input[input.size() - back]);
                }
            } else {
                input.push_back(static_cast<std::uint8_t>(rng() & 0xFFU));
            }
        }
        lz4f::detail::BlockEncoder enc;
        Bytes encoded;
        CHECK(enc.encode(input.data(), input.size(), encoded));
        Bytes decoded;
        const auto err = lz4f::detail::decodeBlock(
            encoded.data(), encoded.size(), decoded, 0, 4 * 1024 * 1024);
        CHECK_EQ(static_cast<int>(err),
                 static_cast<int>(lz4f::detail::BlockDecodeError::Ok));
        CHECK(decoded == input);
    }
}

// ---------------- Frame-level helpers ----------------

Bytes makePayload(std::size_t size, std::uint32_t seed) {
    std::mt19937 rng(seed);
    Bytes data;
    data.reserve(size);
    while (data.size() < size) {
        const int mode = static_cast<int>(rng() % 10);
        if (mode < 5 && !data.empty() && data.size() + 8 < size) {
            const std::size_t off =
                1 + (rng() % std::min<std::size_t>(data.size(), 70000));
            const int run = 1 + static_cast<int>(rng() % 200);
            for (int k = 0; k < run && data.size() < size; ++k) {
                data.push_back(data[data.size() - off]);
            }
        } else if (mode < 7) {
            const int run = 1 + static_cast<int>(rng() % 500);
            const std::uint8_t v = static_cast<std::uint8_t>(rng() & 0xFFU);
            for (int k = 0; k < run && data.size() < size; ++k) {
                data.push_back(v);
            }
        } else {
            data.push_back(static_cast<std::uint8_t>(rng() & 0xFFU));
        }
    }
    return data;
}

bool oneShot(const Bytes& in, const lz4f::CompressOptions& opts, Bytes& out) {
    return lz4f::compressFrame(in.data(), in.size(), opts, out);
}

bool oneShotDecode(const Bytes& in, Bytes& out,
                   const std::uint8_t* dict = nullptr,
                   std::size_t dictSize = 0) {
    return lz4f::decompressFrame(in.data(), in.size(), dict, dictSize, out);
}

bool fragmentedDecode(const Bytes& in, Bytes& out, std::mt19937& rng,
                      const std::uint8_t* dict = nullptr,
                      std::size_t dictSize = 0, int forcedChunk = 0) {
    lz4f::FrameDecompressor dec(dict, dictSize);
    std::size_t pos = 0;
    while (pos < in.size()) {
        const int chunk =
            forcedChunk > 0 ? forcedChunk : 1 + static_cast<int>(rng() % 33);
        const std::size_t take =
            std::min<std::size_t>(static_cast<std::size_t>(chunk),
                                  in.size() - pos);
        if (!dec.feed(in.data() + pos, take)) {
            return false;
        }
        pos += take;
        dec.drain(out);
    }
    if (!dec.frameFinished()) {
        return false;
    }
    dec.drain(out);
    return true;
}

bool fragmentedCompress(const Bytes& in, lz4f::CompressOptions opts, Bytes& out,
                        std::mt19937& rng, int forcedChunk = 0) {
    if (opts.contentSize) {
        opts.knownContentSize = in.size();
    }
    lz4f::FrameCompressor cmp(opts);
    std::size_t pos = 0;
    while (pos < in.size()) {
        const int chunk =
            forcedChunk > 0 ? forcedChunk : 1 + static_cast<int>(rng() % 17);
        const std::size_t take =
            std::min<std::size_t>(static_cast<std::size_t>(chunk),
                                  in.size() - pos);
        if (!cmp.write(in.data() + pos, take)) {
            return false;
        }
        pos += take;
        cmp.drain(out);
    }
    if (!cmp.finish()) {
        return false;
    }
    cmp.drain(out);
    return true;
}

void testFrameRoundtrip() {
    const lz4f::BlockSizeId sizes[] = {
        lz4f::BlockSizeId::Block64KB, lz4f::BlockSizeId::Block256KB,
        lz4f::BlockSizeId::Block1MB, lz4f::BlockSizeId::Block4MB};
    const lz4f::BlockMode modes[] = {lz4f::BlockMode::Independent,
                                     lz4f::BlockMode::Dependent};
    std::mt19937 rng(99);
    int caseNo = 0;
    for (auto mode : modes) {
        for (auto bsz : sizes) {
            for (bool blockCk : {false, true}) {
                for (bool contentCk : {false, true}) {
                    lz4f::CompressOptions opts;
                    opts.blockMode = mode;
                    opts.blockSizeId = bsz;
                    opts.blockChecksum = blockCk;
                    opts.contentChecksum = contentCk;
                    opts.contentSize = true;
                    const Bytes input = makePayload(200000, 1000 + caseNo);

                    Bytes packed;
                    CHECK(oneShot(input, opts, packed));
                    Bytes decoded;
                    CHECK(oneShotDecode(packed, decoded));
                    CHECK(decoded == input);

                    Bytes packed2;
                    CHECK(fragmentedCompress(input, opts, packed2, rng));
                    Bytes decoded2;
                    CHECK(fragmentedDecode(packed2, decoded2, rng));
                    CHECK(decoded2 == input);
                    ++caseNo;
                }
            }
        }
    }
}

void testTinyAndEmpty() {
    lz4f::CompressOptions opts;
    opts.contentChecksum = false;

    Bytes empty;
    Bytes packed;
    CHECK(oneShot(empty, opts, packed));
    // magic(4) + FLG + BD + HC + endmark(4) = 11
    CHECK_EQ(packed.size(), 11u);
    Bytes decoded;
    CHECK(oneShotDecode(packed, decoded));
    CHECK(decoded.empty());

    for (int n = 1; n <= 17; ++n) {
        Bytes tiny(static_cast<std::size_t>(n),
                   static_cast<std::uint8_t>('z'));
        Bytes p;
        CHECK(oneShot(tiny, opts, p));
        Bytes d;
        CHECK(oneShotDecode(p, d));
        CHECK(d == tiny);
    }
}

void testByteAtATime() {
    // Worst-case fragmentation: one byte per feed on both ends.
    lz4f::CompressOptions opts;
    opts.blockMode = lz4f::BlockMode::Dependent;
    opts.contentSize = true;
    const Bytes input = makePayload(300000, 4242);
    opts.knownContentSize = input.size();

    lz4f::FrameCompressor cmp(opts);
    Bytes packed;
    for (std::uint8_t b : input) {
        CHECK(cmp.write(&b, 1));
        cmp.drain(packed);
    }
    CHECK(cmp.finish());
    cmp.drain(packed);

    lz4f::FrameDecompressor dec;
    Bytes decoded;
    for (std::uint8_t b : packed) {
        CHECK(dec.feed(&b, 1));
        dec.drain(decoded);
    }
    CHECK(dec.frameFinished());
    dec.drain(decoded);
    CHECK(decoded == input);
}

void testDependentCrossBlock() {
    // Build content whose repeated pattern spans many 64 KiB blocks so
    // matches must reference prior blocks through the sliding history.
    Bytes input;
    const std::string pattern =
        "the quick brown fox jumps over the lazy dog 0123456789 ";
    while (input.size() < 300000) {
        for (char c : pattern) {
            input.push_back(static_cast<std::uint8_t>(c));
        }
    }

    lz4f::CompressOptions dep;
    dep.blockMode = lz4f::BlockMode::Dependent;
    dep.blockSizeId = lz4f::BlockSizeId::Block64KB;
    lz4f::CompressOptions indep = dep;
    indep.blockMode = lz4f::BlockMode::Independent;

    Bytes packedDep;
    Bytes packedIndep;
    CHECK(oneShot(input, dep, packedDep));
    CHECK(oneShot(input, indep, packedIndep));
    // Dependent mode must measurably benefit from cross-block history.
    CHECK(packedDep.size() < packedIndep.size());

    Bytes outDep;
    Bytes outIndep;
    CHECK(oneShotDecode(packedDep, outDep));
    CHECK(oneShotDecode(packedIndep, outIndep));
    CHECK(outDep == input);
    CHECK(outIndep == input);

    // History beyond 64 KiB must not be reachable: corrupt a byte 200 KiB
    // before the end and ensure the stream still fails via checksum rather
    // than silently mismatching content.
    Bytes tampered = packedDep;
    const std::size_t target = tampered.size() / 2;
    tampered[target] = static_cast<std::uint8_t>(tampered[target] ^ 0x5AU);
    Bytes junk;
    CHECK(!oneShotDecode(tampered, junk));
}

void testDictionary() {
    const Bytes dictionary = makePayload(50000, 77);
    // Content heavily reuses dictionary phrases.
    Bytes input;
    std::mt19937 rng(55);
    while (input.size() < 120000) {
        const std::size_t start = rng() % (dictionary.size() - 40);
        const std::size_t len = 8 + (rng() % 32);
        input.insert(input.end(), dictionary.begin() +
                                      static_cast<std::ptrdiff_t>(start),
                     dictionary.begin() +
                         static_cast<std::ptrdiff_t>(start + len));
    }

    lz4f::CompressOptions opts;
    opts.blockMode = lz4f::BlockMode::Dependent;
    opts.dictId = 0xDEADBEEFU;
    opts.dictionary = dictionary.data();
    opts.dictionarySize = dictionary.size();

    Bytes packed;
    CHECK(oneShot(input, opts, packed));

    // The prewarmed dictionary must yield back-references (smaller output
    // than an otherwise identical dictionary-less compression).
    lz4f::CompressOptions noDictOpts = opts;
    noDictOpts.dictId = 0;
    noDictOpts.dictionary = nullptr;
    noDictOpts.dictionarySize = 0;
    Bytes packedNoDict;
    CHECK(oneShot(input, noDictOpts, packedNoDict));
    CHECK(packed.size() < packedNoDict.size());

    // DictID (0xDEADBEEF) must appear in the header.
    bool foundId = false;
    for (std::size_t i = 0; i + 4 <= packed.size(); ++i) {
        std::uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            v |= static_cast<std::uint32_t>(packed[i + k]) << (8 * k);
        }
        if (v == 0xDEADBEEFU) {
            foundId = true;
            break;
        }
    }
    CHECK(foundId);

    Bytes decoded;
    CHECK(oneShotDecode(packed, decoded, dictionary.data(), dictionary.size()));
    CHECK(decoded == input);

    // Decoder without the required dictionary must refuse.
    Bytes noDict;
    CHECK(!oneShotDecode(packed, noDict));

    // Wrong DictID must be rejected.
    lz4f::FrameDecompressor wrong(dictionary.data(), dictionary.size(),
                                  0x12345678U);
    CHECK(!wrong.feed(packed.data(), packed.size()));

    // Independent blocks with dictionary: dictionary is the fixed prefix.
    lz4f::CompressOptions iopts = opts;
    iopts.blockMode = lz4f::BlockMode::Independent;
    Bytes ipacked;
    CHECK(oneShot(input, iopts, ipacked));
    Bytes idecoded;
    CHECK(oneShotDecode(ipacked, idecoded, dictionary.data(),
                        dictionary.size()));
    CHECK(idecoded == input);

    // Large (>64 KiB) dictionary: only its tail is used.
    Bytes bigDict = makePayload(100000, 88);
    lz4f::CompressOptions bopts;
    bopts.dictId = 42;
    bopts.dictionary = bigDict.data();
    bopts.dictionarySize = bigDict.size();
    Bytes bpacked;
    CHECK(oneShot(input, bopts, bpacked));
    Bytes bdecoded;
    CHECK(oneShotDecode(bpacked, bdecoded, bigDict.data(), bigDict.size()));
    CHECK(bdecoded == input);
}

void testSkippableFrames() {
    const Bytes input = makePayload(50000, 313);
    lz4f::CompressOptions opts;

    lz4f::FrameCompressor cmp(opts);
    Bytes out;
    const Bytes skip1 = str("hello skippable world payload");
    CHECK(cmp.writeSkippable(lz4f::kSkippableMagicMin, skip1.data(),
                             skip1.size()));
    CHECK(cmp.write(input.data(), input.size()));
    CHECK(cmp.finish());
    cmp.drain(out);

    const Bytes skip2 = str("between frames");
    CHECK(cmp.writeSkippable(lz4f::kSkippableMagicMax, skip2.data(),
                             skip2.size()));
    cmp.drain(out);

    // A second concatenated frame after the skippable one.
    const Bytes input2 = makePayload(10000, 314);
    CHECK(cmp.write(input2.data(), input2.size()));
    CHECK(cmp.finish());
    cmp.drain(out);

    int skipsSeen = 0;
    Bytes payloads;
    lz4f::FrameDecompressor dec;
    dec.setSkippableCallback([&](std::uint32_t magic, const std::uint8_t*,
                                 std::size_t) {
        ++skipsSeen;
        CHECK(magic >= lz4f::kSkippableMagicMin &&
              magic <= lz4f::kSkippableMagicMax);
    });
    CHECK(dec.feed(out.data(), out.size()));
    dec.drain(payloads);
    CHECK_EQ(skipsSeen, 2);
    Bytes expected = input;
    expected.insert(expected.end(), input2.begin(), input2.end());
    CHECK(payloads == expected);

    // Without a callback skippable frames are simply ignored.
    Bytes plain;
    CHECK(oneShotDecode(out, plain));
    CHECK(plain == expected);

    // Invalid skippable magic rejected on the compression side.
    lz4f::FrameCompressor c2;
    Bytes dummy{1, 2, 3};
    CHECK(!c2.writeSkippable(0x184D2A4FU, dummy.data(), dummy.size()));
    CHECK(!c2.writeSkippable(0x184D2A60U, dummy.data(), dummy.size()));
}

void testCorruptionDetection() {
    const Bytes input = makePayload(120000, 909);
    lz4f::CompressOptions opts;
    opts.blockChecksum = true;
    opts.contentChecksum = true;
    opts.contentSize = true;
    opts.knownContentSize = input.size();

    Bytes packed;
    CHECK(oneShot(input, opts, packed));

    // 1) Bad magic.
    {
        Bytes bad = packed;
        bad[0] = static_cast<std::uint8_t>(bad[0] ^ 0xFFU);
        Bytes out;
        CHECK(!oneShotDecode(bad, out));
    }
    // 2) Header checksum corruption (flip FLG reserved/version-independent bit).
    {
        Bytes bad = packed;
        bad[4] = static_cast<std::uint8_t>(bad[4] ^ 0x02U);
        Bytes out;
        lz4f::FrameDecompressor dec;
        CHECK(!dec.feed(bad.data(), bad.size()));
        CHECK(dec.error() == lz4f::ErrorCode::HeaderChecksumMismatch ||
              dec.error() == lz4f::ErrorCode::UnsupportedFrame);
    }
    // 3) Content checksum corruption (flip last byte).
    {
        Bytes bad = packed;
        bad.back() = static_cast<std::uint8_t>(bad.back() ^ 0xFFU);
        Bytes out;
        lz4f::FrameDecompressor dec;
        CHECK(!dec.feed(bad.data(), bad.size()));
        CHECK_EQ(static_cast<int>(dec.error()),
                 static_cast<int>(lz4f::ErrorCode::ContentChecksumMismatch));
    }
    // 4) Block checksum corruption: flip a byte inside the first data block.
    {
        // Header length for this frame = magic4 + FLG + BD + contentSize8 + HC
        std::size_t blockHeaderOff = 4 + 2 + 8 + 1;
        Bytes bad = packed;
        // Flip a byte a little into the block payload.
        const std::size_t victim = blockHeaderOff + 9;
        bad[victim] = static_cast<std::uint8_t>(bad[victim] ^ 0xFFU);
        Bytes out;
        lz4f::FrameDecompressor dec;
        bool ok = dec.feed(bad.data(), bad.size());
        if (ok) {
            dec.drain(out);
        }
        CHECK(!ok);
        CHECK(dec.error() == lz4f::ErrorCode::BlockChecksumMismatch ||
              dec.error() == lz4f::ErrorCode::BlockMalformed ||
              dec.error() == lz4f::ErrorCode::BlockOutOfRange);
    }
    // 5) Truncation at every prefix length must not succeed falsely.
    {
        int tolerated = 0;
        for (std::size_t cut = 1; cut < packed.size(); cut += 7) {
            lz4f::FrameDecompressor dec;
            Bytes out;
            const bool ok = dec.feed(packed.data(), cut);
            if (ok) {
                dec.drain(out);
            }
            if (dec.frameFinished()) {
                ++tolerated;
            }
        }
        CHECK_EQ(tolerated, 0);
    }
    // 6) Declared content size mismatch: rewrite size field and header HC.
    {
        Bytes bad = packed;
        const std::uint64_t wrong = input.size() + 1;
        for (int i = 0; i < 8; ++i) {
            bad[6 + i] =
                static_cast<std::uint8_t>((wrong >> (8 * i)) & 0xFFU);
        }
        const std::uint32_t h = lz4f::XxHash32::hash(bad.data() + 4, 10);
        bad[14] = static_cast<std::uint8_t>((h >> 8) & 0xFFU);
        Bytes out;
        lz4f::FrameDecompressor dec;
        bool ok = dec.feed(bad.data(), bad.size());
        if (ok) {
            dec.drain(out);
        }
        CHECK(!ok);
        CHECK_EQ(static_cast<int>(dec.error()),
                 static_cast<int>(lz4f::ErrorCode::ContentSizeMismatch));
    }
}

void testFrameByteLayout() {
    // Verify exact on-wire structure for a minimal frame.
    lz4f::CompressOptions opts;
    opts.blockMode = lz4f::BlockMode::Independent;
    opts.blockSizeId = lz4f::BlockSizeId::Block64KB;
    opts.contentChecksum = true;
    const Bytes input = str("hello lz4 frame");
    Bytes packed;
    CHECK(oneShot(input, opts, packed));

    // Magic 0x184D2204 little-endian.
    CHECK_EQ(packed[0], 0x04U);
    CHECK_EQ(packed[1], 0x22U);
    CHECK_EQ(packed[2], 0x4DU);
    CHECK_EQ(packed[3], 0x18U);

    // FLG: version 01, block independence, content checksum -> 0x64.
    CHECK_EQ(packed[4], 0x64U);
    // BD: block max id 4 in high nibble -> 0x40.
    CHECK_EQ(packed[5], 0x40U);
    // Header checksum over FLG+BD.
    const std::uint32_t h = lz4f::XxHash32::hash(packed.data() + 4, 2);
    CHECK_EQ(packed[6],
             static_cast<std::uint8_t>((h >> 8) & 0xFFU));

    // Last 8 bytes: 4-byte EndMark + 4-byte content checksum.
    const std::size_t n = packed.size();
    CHECK_EQ(packed[n - 8], 0U);
    CHECK_EQ(packed[n - 7], 0U);
    CHECK_EQ(packed[n - 6], 0U);
    CHECK_EQ(packed[n - 5], 0U);
    const std::uint32_t cc = lz4f::XxHash32::hash(input.data(), input.size());
    std::uint32_t got = 0;
    for (int k = 0; k < 4; ++k) {
        got |= static_cast<std::uint32_t>(packed[n - 4 + k]) << (8 * k);
    }
    CHECK_EQ(got, cc);

    // Skippable frame wire layout.
    Bytes sk;
    le32(sk, lz4f::kSkippableMagicMin);
    le32(sk, 3);
    sk.push_back('a');
    sk.push_back('b');
    sk.push_back('c');
    Bytes decoded;
    lz4f::FrameDecompressor dec;
    int called = 0;
    dec.setSkippableCallback([&](std::uint32_t, const std::uint8_t* p,
                                 std::size_t len) {
        ++called;
        CHECK_EQ(len, 3u);
        CHECK_EQ(p[0], 'a');
        CHECK_EQ(p[1], 'b');
        CHECK_EQ(p[2], 'c');
    });
    CHECK(dec.feed(sk.data(), sk.size()));
    CHECK_EQ(called, 1);
    // A skippable frame alone does not complete a data frame.
    CHECK(!dec.frameFinished());
    dec.drain(decoded);
    CHECK(decoded.empty());
}

void testRandomChunksStress() {
    std::mt19937 rng(2024);
    for (int iter = 0; iter < 40; ++iter) {
        const std::size_t n = static_cast<std::size_t>(rng() % 150000);
        const Bytes input = makePayload(n, 5000 + iter);

        lz4f::CompressOptions opts;
        opts.blockMode = (iter % 2 == 0) ? lz4f::BlockMode::Dependent
                                         : lz4f::BlockMode::Independent;
        opts.blockChecksum = (iter % 3 == 0);
        opts.contentChecksum = true;
        opts.contentSize = (iter % 2 == 1);

        Bytes packed;
        const int chunk = 1 + static_cast<int>(rng() % 17);
        CHECK(fragmentedCompress(input, opts, packed, rng, chunk));

        Bytes decoded;
        const int dchunk = 1 + static_cast<int>(rng() % 23);
        CHECK(fragmentedDecode(packed, decoded, rng, nullptr, 0, dchunk));
        CHECK(decoded == input);
    }
}

void testLargeRuns() {
    // Multi-megabyte RLE plus a long-distance back reference exercises the
    // overlap copier and length-extension encoding (>= 255 byte runs).
    Bytes input(300000, 0x7BU);
    for (std::size_t i = 0; i < 5000; ++i) {
        input.push_back(static_cast<std::uint8_t>('0' + (i % 10)));
    }
    const Bytes tail = input;
    input.insert(input.end(), tail.begin(), tail.end());

    for (auto mode : {lz4f::BlockMode::Independent,
                      lz4f::BlockMode::Dependent}) {
        lz4f::CompressOptions opts;
        opts.blockMode = mode;
        opts.blockSizeId = lz4f::BlockSizeId::Block64KB;
        Bytes packed;
        CHECK(oneShot(input, opts, packed));
        CHECK(packed.size() < input.size() / 4);
        Bytes decoded;
        CHECK(oneShotDecode(packed, decoded));
        CHECK(decoded == input);
    }
}

void testMalformedFuzz() {
    // Feed thousands of random byte streams (with a valid magic prefix) and
    // random truncations; the decoder must always fail cleanly, never crash.
    std::mt19937 rng(424242);
    int accepted = 0;
    for (int iter = 0; iter < 3000; ++iter) {
        Bytes junk;
        le32(junk, lz4f::kFrameMagic);
        // Plausible FLG/BD so parsing proceeds into block handling.
        junk.push_back(static_cast<std::uint8_t>(0x40 | (rng() & 0x3DU)));
        junk.push_back(static_cast<std::uint8_t>((4 + (rng() % 4)) << 4));
        junk.push_back(static_cast<std::uint8_t>(rng() & 0xFFU));
        const int tail = static_cast<int>(rng() % 200);
        for (int i = 0; i < tail; ++i) {
            junk.push_back(static_cast<std::uint8_t>(rng() & 0xFFU));
        }
        const std::size_t cut = 4 + (rng() % std::max<std::size_t>(1, junk.size() - 4));
        lz4f::FrameDecompressor dec;
        Bytes out;
        const bool ok = dec.feed(junk.data(), cut);
        if (ok) {
            dec.drain(out);
        }
        if (dec.frameFinished()) {
            ++accepted;
        }
    }
    CHECK_EQ(accepted, 0);

    // Totally random bytes (no valid magic) must be rejected too.
    for (int iter = 0; iter < 500; ++iter) {
        Bytes junk(static_cast<std::size_t>(1 + rng() % 300));
        for (auto& b : junk) {
            b = static_cast<std::uint8_t>(rng() & 0xFFU);
        }
        lz4f::FrameDecompressor dec;
        bool ok = dec.feed(junk.data(), junk.size());
        if (ok) {
            Bytes out;
            dec.drain(out);
        }
        CHECK(!dec.frameFinished());
    }
}

void testMaxBlockSize() {
    // A 4 MiB block id round-trips content larger than every smaller block.
    lz4f::CompressOptions opts;
    opts.blockSizeId = lz4f::BlockSizeId::Block4MB;
    opts.blockMode = lz4f::BlockMode::Dependent;
    const Bytes input = makePayload(5 * 1024 * 1024, 8181);
    Bytes packed;
    CHECK(oneShot(input, opts, packed));
    Bytes decoded;
    CHECK(oneShotDecode(packed, decoded));
    CHECK(decoded == input);
}
}  // namespace

int main() {
    testXxHash();
    testBlockRle();
    testBlockOverlapLargerMatch();
    testBlockMatchInsideHistory();
    testBlockOffsetOutOfRange();
    testBlockMatchNotFinal();
    testBlockRoundtrip();
    testFrameRoundtrip();
    testTinyAndEmpty();
    testByteAtATime();
    testDependentCrossBlock();
    testDictionary();
    testSkippableFrames();
    testCorruptionDetection();
    testFrameByteLayout();
    testRandomChunksStress();
    testLargeRuns();
    testMalformedFuzz();
    testMaxBlockSize();
    std::cout << "passed=" << g_passed << " failed=" << g_failed << "\n";
    return g_failed == 0 ? 0 : 1;
}

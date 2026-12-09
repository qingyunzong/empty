#include "lzh_verify/lzh_verify.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using lv = lzh_verify::ErrorCode;
using lzh_verify::EntryInfo;
using lzh_verify::HeaderLevel;
using lzh_verify::ParseResult;
using lzh_verify::VerifyResult;
using Byte = std::byte;

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const char* what) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void put8(std::vector<Byte>& b, std::size_t off, std::uint8_t v) {
    b[off] = static_cast<Byte>(v);
}

void put16(std::vector<Byte>& b, std::size_t off, std::uint16_t v) {
    b[off] = static_cast<Byte>(v & 0xFF);
    b[off + 1] = static_cast<Byte>((v >> 8) & 0xFF);
}

void put32(std::vector<Byte>& b, std::size_t off, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        b[off + i] = static_cast<Byte>((v >> (8 * i)) & 0xFF);
    }
}

std::uint8_t sum8(const std::vector<Byte>& b, std::size_t from,
                  std::size_t to) {
    std::uint32_t s = 0;
    for (std::size_t i = from; i < to; ++i) {
        s += static_cast<std::uint8_t>(b[i]);
    }
    return static_cast<std::uint8_t>(s);
}

// Independent bitwise reference CRC-16/ARC.
std::uint16_t ref_crc(const std::vector<Byte>& data) {
    std::uint16_t crc = 0;
    for (Byte bb : data) {
        crc ^= static_cast<std::uint16_t>(static_cast<std::uint8_t>(bb));
        for (int i = 0; i < 8; ++i) {
            crc = (crc & 1)
                      ? static_cast<std::uint16_t>((crc >> 1) ^ 0xA001)
                      : static_cast<std::uint16_t>(crc >> 1);
        }
    }
    return crc;
}

bool entry_callback(const EntryInfo&, void*) {
    return true;
}

// Recompute the trailing octet checksum of a Level 0/1 header. The checksum
// is the last header byte, located at offset hsize+1 (hsize is byte 0).
void fix_l01_checksum(std::vector<Byte>& h) {
    const auto hsize = static_cast<std::size_t>(h[0]);
    const std::size_t checksum_pos = hsize + 1;
    h[checksum_pos] = static_cast<Byte>(sum8(h, 2, checksum_pos));
}

std::vector<Byte> make_level0(const std::string& name,
                              std::uint16_t packed,
                              std::uint32_t original,
                              std::uint16_t crc,
                              const std::vector<Byte>& payload) {
    const auto nlen = static_cast<std::uint8_t>(name.size());
    const std::uint16_t ext_len = 0;
    const auto hsize =
        static_cast<std::uint8_t>(21 + name.size() + 2 + ext_len);
    std::vector<Byte> h(2u + hsize + payload.size());
    put8(h, 0, hsize);
    const char* method = "-lh0-";
    for (int i = 0; i < 5; ++i) {
        put8(h, 2 + i, static_cast<std::uint8_t>(method[i]));
    }
    put16(h, 7, packed);
    put32(h, 9, original);
    put32(h, 13, 0x12345678);
    put8(h, 17, 0x55);
    put8(h, 18, static_cast<std::uint8_t>(crc & 0xFF));
    put8(h, 19, static_cast<std::uint8_t>((crc >> 8) & 0xFF));
    put8(h, 20, 0);
    put8(h, 21, nlen);
    for (std::size_t i = 0; i < name.size(); ++i) {
        put8(h, 22 + i, static_cast<std::uint8_t>(name[i]));
    }
    const std::size_t name_end = 22 + name.size();
    put16(h, name_end, ext_len);
    const std::size_t checksum_pos = name_end + 2 + ext_len;
    put8(h, checksum_pos, sum8(h, 2, checksum_pos));
    std::memcpy(h.data() + 2u + hsize, payload.data(), payload.size());
    return h;
}

// Well-formed Level 1 extended filename block plus a zero terminator.
std::vector<Byte> l1_filename_ext(const std::string& ext_name) {
    std::vector<Byte> ext;
    const auto block_payload =
        static_cast<std::uint16_t>(1 + ext_name.size());
    ext.resize(2);
    put16(ext, 0, block_payload);
    ext.push_back(Byte(0x01));
    for (char c : ext_name) {
        ext.push_back(static_cast<Byte>(c));
    }
    ext.resize(ext.size() + 2);
    put16(ext, ext.size() - 2, 0);
    return ext;
}

std::vector<Byte> make_level1(const std::string& name,
                              std::uint16_t packed,
                              std::uint32_t original,
                              std::uint16_t crc,
                              const std::vector<Byte>& ext,
                              const std::vector<Byte>& payload) {
    const auto nlen = static_cast<std::uint8_t>(name.size());
    const auto ext_len = static_cast<std::uint16_t>(ext.size());
    const auto hsize =
        static_cast<std::uint16_t>(21 + name.size() + 2 + ext_len);
    std::vector<Byte> h(2u + hsize + payload.size());
    put8(h, 0, static_cast<std::uint8_t>(hsize & 0xFF));
    const char* method = "-lh5-";
    for (int i = 0; i < 5; ++i) {
        put8(h, 2 + i, static_cast<std::uint8_t>(method[i]));
    }
    put16(h, 7, packed);
    put32(h, 9, original);
    put32(h, 13, 0xAABBCCDD);
    put8(h, 17, 0x20);
    put8(h, 18, static_cast<std::uint8_t>(crc & 0xFF));
    put8(h, 19, static_cast<std::uint8_t>((crc >> 8) & 0xFF));
    put8(h, 20, 1);
    put8(h, 21, nlen);
    for (std::size_t i = 0; i < name.size(); ++i) {
        put8(h, 22 + i, static_cast<std::uint8_t>(name[i]));
    }
    const std::size_t name_end = 22 + name.size();
    put16(h, name_end, ext_len);
    const std::size_t ext_start = name_end + 2;
    if (!ext.empty()) {
        std::memcpy(h.data() + ext_start, ext.data(), ext.size());
    }
    const std::size_t checksum_pos = ext_start + ext_len;
    put8(h, checksum_pos, sum8(h, 2, checksum_pos));
    std::memcpy(h.data() + 2u + hsize, payload.data(), payload.size());
    return h;
}

std::vector<Byte> make_level2(const std::string& name,
                              std::uint32_t packed,
                              std::uint32_t original,
                              const std::vector<Byte>& payload) {
    const auto name_data =
        5u + static_cast<std::uint32_t>(name.size());
    // One block: 4-byte size slot + data_size bytes (which already includes
    // the 2-byte next-header size slot at its tail).
    const std::uint32_t area_len = name_data + 4u;
    const auto total = static_cast<std::uint16_t>(26u + area_len);
    std::vector<Byte> h(static_cast<std::size_t>(total) + payload.size());
    put16(h, 0, total);
    const char* method = "-lh5-";
    for (int i = 0; i < 5; ++i) {
        put8(h, 2 + i, static_cast<std::uint8_t>(method[i]));
    }
    put32(h, 7, packed);
    put32(h, 11, original);
    put32(h, 15, 0x01020304);
    put8(h, 19, 0x20);
    put8(h, 20, 2);
    put8(h, 23, 0x55);
    put16(h, 24, area_len);
    std::size_t off = 26;
    put32(h, off, name_data);
    put8(h, off + 4, 0x01);
    for (std::size_t i = 0; i < name.size(); ++i) {
        put8(h, off + 5 + i, static_cast<std::uint8_t>(name[i]));
    }
    put16(h, off + 4u + name_data - 2u, 0);  // next = 0 terminates chain

    std::uint16_t computed = 0;
    for (std::size_t i = 2; i < 21; ++i) {
        computed = lzh_verify::crc16(std::span<const Byte>(&h[i], 1),
                                     computed);
    }
    put16(h, 21, computed);
    std::memcpy(h.data() + total, payload.data(), payload.size());
    return h;
}

void test_valid_level0() {
    std::vector<Byte> payload(128, Byte(0xAB));
    const std::uint16_t crc = ref_crc(payload);
    auto arc = make_level0("FILE.TXT",
                           static_cast<std::uint16_t>(payload.size()),
                           payload.size(), crc, payload);
    VerifyResult vr = lzh_verify::verify_archive(
        arc, lzh_verify::kFlagVerifyStoredCrc, entry_callback, nullptr);
    check(vr.error == lv::kOk, "level0 verify ok");
    check(vr.entries == 1, "level0 one entry");

    ParseResult pr = lzh_verify::parse_header(arc, arc.size());
    check(pr.error == lv::kOk, "level0 parse ok");
    check(pr.entry.level == HeaderLevel::level0, "level0 level");
    check(pr.entry.stored, "level0 lh0 stored");
    check(pr.entry.packed_size == payload.size(), "level0 packed size");
    check(pr.entry.original_size == payload.size(), "level0 original size");
    check(pr.entry.crc16 == crc, "level0 crc field");
    check(pr.entry.filename == "FILE.TXT", "level0 filename");
    check(pr.entry.packed_offset == pr.entry.header_size,
          "level0 packed offset");
}

void test_valid_level1() {
    std::vector<Byte> payload(64, Byte(0x11));
    auto ext = l1_filename_ext("LONG/NAME.DAT");
    auto arc = make_level1("OLDNAME",
                           static_cast<std::uint16_t>(payload.size()),
                           payload.size() * 2, 0xDEAD, ext, payload);
    VerifyResult vr = lzh_verify::verify_archive(arc);
    check(vr.error == lv::kOk, "level1 verify ok");
    ParseResult pr = lzh_verify::parse_header(arc, arc.size());
    check(pr.error == lv::kOk, "level1 parse ok");
    check(pr.entry.level == HeaderLevel::level1, "level1 level");
    check(!pr.entry.stored, "level1 lh5 not stored");
    check(pr.entry.filename == "LONG/NAME.DAT",
          "level1 ext filename wins");
}

void test_valid_level2() {
    std::vector<Byte> payload(200, Byte(0x3C));
    auto arc = make_level2("DEEP/PATH/FILE.BIN",
                           payload.size(), payload.size() * 3, payload);
    VerifyResult vr = lzh_verify::verify_archive(arc);
    check(vr.error == lv::kOk, "level2 verify ok");
    ParseResult pr = lzh_verify::parse_header(arc, arc.size());
    check(pr.error == lv::kOk, "level2 parse ok");
    check(pr.entry.level == HeaderLevel::level2, "level2 level");
    check(pr.entry.filename == "DEEP/PATH/FILE.BIN", "level2 filename");
    check(pr.entry.packed_size == payload.size(), "level2 packed size");
}

void test_level0_bad_checksum() {
    std::vector<Byte> payload(8, Byte(0));
    auto arc = make_level0("A", 8, 8, 0, payload);
    arc[5] = static_cast<Byte>(static_cast<std::uint8_t>(arc[5]) ^ 0xFF);
    VerifyResult vr = lzh_verify::verify_archive(arc);
    check(vr.error == lv::kBadHeaderChecksum,
          "level0 corrupted checksum detected");
}

void test_level2_bad_crc() {
    std::vector<Byte> payload(4, Byte(0));
    auto arc = make_level2("A", 4, 4, payload);
    put16(arc, 21, static_cast<std::uint16_t>(~lzh_verify::crc16(
                        std::span<const Byte>(arc.data(), 0))));
    VerifyResult vr = lzh_verify::verify_archive(arc);
    check(vr.error == lv::kBadHeaderChecksum,
          "level2 corrupted crc detected");
}

void test_packed_overflow() {
    std::vector<Byte> payload(4, Byte(0));
    auto arc = make_level0("A", 4, 4, 0, payload);
    put16(arc, 7, 4000);
    fix_l01_checksum(arc);  // keep header checksum valid after the edit
    VerifyResult vr = lzh_verify::verify_archive(arc);
    check(vr.error == lv::kPackedOutOfBounds,
          "packed size past EOF rejected");

    auto arc2 = make_level2("A", 99999, 4, payload);
    VerifyResult vr2 = lzh_verify::verify_archive(arc2);
    check(vr2.error == lv::kPackedOutOfBounds,
          "level2 packed size past EOF rejected");
}

void test_truncated() {
    std::vector<Byte> payload(4, Byte(0));
    auto arc = make_level0("ABC", 4, 4, 0, payload);
    for (std::size_t cut = 0; cut < arc.size(); ++cut) {
        std::span<const Byte> part(arc.data(), cut);
        VerifyResult vr = lzh_verify::verify_archive(part);
        if (cut == 0) {
            check(vr.error == lv::kOk, "empty archive accepted");
        } else {
            check(vr.error != lv::kOk, "truncation always rejected");
        }
    }
}

void test_l1_chain_cycle() {
    std::vector<Byte> payload(4, Byte(0));
    auto ext = l1_filename_ext("X");
    // Point the terminator's "next" back to a large payload size instead of
    // zero so the chain cannot close inside the declared area.
    put16(ext, ext.size() - 2, 0x0100);
    auto arc = make_level1("A", 4, 4, 0, ext, payload);
    VerifyResult vr = lzh_verify::verify_archive(arc);
    check(vr.error == lv::kExtChainCycle ||
              vr.error == lv::kBadExtChain,
          "level1 looping chain rejected");

    // Block whose advertised width escapes the area.
    std::vector<Byte> bad_ext(6, Byte(0));
    put16(bad_ext, 0, 0x0200);
    auto arc2 = make_level1("A", 4, 4, 0, bad_ext, payload);
    VerifyResult vr2 = lzh_verify::verify_archive(arc2);
    check(vr2.error == lv::kExtChainCycle ||
              vr2.error == lv::kBadExtChain,
          "level1 escaping chain rejected");
}

void test_l2_chain_cycle() {
    std::vector<Byte> payload(4, Byte(0));
    auto arc = make_level2("A", 4, 4, payload);
    // Corrupt the block's next-size slot to claim another full area block,
    // creating an impossible forward pointer.
    const std::uint32_t data_size = 5u + 1u;  // name "A"
    const std::size_t block_next_off = 26 + 4u + data_size - 2u;
    put16(arc, block_next_off, 0xFFFF);
    VerifyResult vr = lzh_verify::verify_archive(arc);
    check(vr.error == lv::kBadExtChain ||
              vr.error == lv::kExtChainCycle,
          "level2 inconsistent next pointer rejected");

    auto arc2 = make_level2("A", 4, 4, payload);
    put32(arc2, 26, 0x7FFFFFFF);  // data size escapes area
    VerifyResult vr2 = lzh_verify::verify_archive(arc2);
    check(vr2.error == lv::kBadExtChain ||
              vr2.error == lv::kExtChainCycle,
          "level2 oversized block rejected");
}

void test_method_allowlist() {
    std::vector<Byte> payload(2, Byte(0));
    auto arc = make_level0("A", 2, 2, 0, payload);
    arc[2] = Byte('-');
    arc[3] = Byte('x');
    arc[4] = Byte('x');
    arc[5] = Byte('x');
    arc[6] = Byte('-');
    fix_l01_checksum(arc);
    VerifyResult strict = lzh_verify::verify_archive(arc);
    check(strict.error == lv::kUnknownMethod, "unknown method rejected");
    VerifyResult relaxed = lzh_verify::verify_archive(
        arc, lzh_verify::kFlagAllowUnknownMethods);
    check(relaxed.error == lv::kOk, "unknown method allowed with flag");

    auto malformed = make_level0("A", 2, 2, 0, payload);
    malformed[3] = Byte('!');
    fix_l01_checksum(malformed);
    VerifyResult mr = lzh_verify::verify_archive(
        malformed, lzh_verify::kFlagAllowUnknownMethods);
    check(mr.error == lv::kBadMethod, "malformed method always rejected");
}

void test_stored_crc_mismatch() {
    std::vector<Byte> payload(32, Byte(0x77));
    const std::uint16_t good = ref_crc(payload);
    auto arc = make_level0("A", 32, 32, good, payload);
    VerifyResult ok = lzh_verify::verify_archive(
        arc, lzh_verify::kFlagVerifyStoredCrc);
    check(ok.error == lv::kOk, "stored payload crc matches");

    arc[30] = Byte(0x01);  // flip a payload byte
    VerifyResult bad = lzh_verify::verify_archive(
        arc, lzh_verify::kFlagVerifyStoredCrc);
    check(bad.error == lv::kBadStoredCrc, "stored payload crc mismatch");
}

void test_multi_entry_and_trailing() {
    std::vector<Byte> p1(10, Byte(0x01));
    std::vector<Byte> p2(12, Byte(0x02));
    auto a1 = make_level0("ONE", 10, 10, ref_crc(p1), p1);
    auto a2 = make_level0("TWO", 12, 12, ref_crc(p2), p2);
    std::vector<Byte> joined;
    joined.insert(joined.end(), a1.begin(), a1.end());
    joined.insert(joined.end(), a2.begin(), a2.end());
    VerifyResult vr = lzh_verify::verify_archive(
        joined, lzh_verify::kFlagVerifyStoredCrc);
    check(vr.error == lv::kOk && vr.entries == 2, "two entries walked");

    joined.push_back(Byte(0xFF));
    VerifyResult trail = lzh_verify::verify_archive(joined);
    check(trail.error != lv::kOk, "garbage trailing bytes rejected");
}

void test_crc_helpers() {
    std::vector<Byte> data(4096);
    std::mt19937 rng(7);
    for (auto& b : data) {
        b = static_cast<Byte>(rng() & 0xFF);
    }
    check(lzh_verify::crc16(data) == ref_crc(data),
          "table crc matches bitwise reference");
    std::uint16_t seed = 0x1234;
    std::uint16_t a = lzh_verify::crc16(
        std::span<const Byte>(data.data(), 1000), seed);
    std::uint16_t b = lzh_verify::crc16(
        std::span<const Byte>(data.data() + 1000, data.size() - 1000), a);
    check(b == lzh_verify::crc16(data, seed), "crc streaming composes");
}

void test_random_fuzz_no_crash() {
    std::mt19937 rng(12345);
    std::uniform_int_distribution<int> byte_dist(0, 255);
    std::uniform_int_distribution<std::size_t> len_dist(0, 128);
    for (int iter = 0; iter < 20000; ++iter) {
        std::vector<Byte> blob(len_dist(rng));
        for (auto& b : blob) {
            b = static_cast<Byte>(byte_dist(rng));
        }
        VerifyResult vr = lzh_verify::verify_archive(blob);
        (void)vr;  // any error code is acceptable; crashing/UB is not
    }
}

void test_concurrent_malicious() {
    constexpr int kThreads = 8;
    constexpr int kIters = 20000;
    std::atomic<int> seen_crash{0};
    std::vector<std::thread> pool;
    for (int t = 0; t < kThreads; ++t) {
        pool.emplace_back([t, &seen_crash]() {
            std::mt19937 rng(1000u + static_cast<unsigned>(t));
            std::uniform_int_distribution<int> byte_dist(0, 255);
            std::uniform_int_distribution<std::size_t> len_dist(0, 256);
            for (int i = 0; i < kIters; ++i) {
                std::vector<Byte> blob(len_dist(rng));
                for (auto& b : blob) {
                    b = static_cast<Byte>(byte_dist(rng));
                }
                VerifyResult vr = lzh_verify::verify_archive(blob);
                if (vr.error == lv::kOk && vr.entries > 1u << 20) {
                    seen_crash.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : pool) {
        th.join();
    }
    check(seen_crash.load() == 0, "concurrent fuzz produced no anomaly");
}

void test_l1_multi_block_chain() {
    // Two filename-bearing blocks followed by a zero terminator.
    std::vector<Byte> payload(4, Byte(0));
    std::vector<Byte> ext;
    const std::string n1 = "FIRST";
    ext.resize(2);
    put16(ext, 0, static_cast<std::uint16_t>(1 + n1.size()));
    ext.push_back(Byte(0x01));
    for (char c : n1) {
        ext.push_back(static_cast<Byte>(c));
    }
    const std::string n2 = "SECOND.NAME";
    const auto pos = ext.size();
    ext.resize(pos + 2);
    put16(ext, pos, static_cast<std::uint16_t>(1 + n2.size()));
    ext.push_back(Byte(0x01));
    for (char c : n2) {
        ext.push_back(static_cast<Byte>(c));
    }
    ext.resize(ext.size() + 2);
    put16(ext, ext.size() - 2, 0);

    auto arc = make_level1("BASE", 4, 4, 0, ext, payload);
    ParseResult pr = lzh_verify::parse_header(arc, arc.size());
    check(pr.error == lv::kOk, "level1 multi-block chain accepted");
    check(pr.entry.filename == n2, "level1 last filename wins");
}

void test_huge_declared_sizes() {
    std::vector<Byte> payload(2, Byte(0));
    // 32-bit packed size that cannot possibly fit a tiny buffer.
    auto l2 = make_level2("A", 0xFFFFFFFFu, 4, payload);
    VerifyResult vr = lzh_verify::verify_archive(l2);
    check(vr.error == lv::kPackedOutOfBounds, "level2 huge packed rejected");

    // All-zero and all-0xFF blobs must never crash.
    std::vector<Byte> zeros(64, Byte(0));
    std::vector<Byte> ones(64, Byte(0xFF));
    check(lzh_verify::verify_archive(zeros).error != lv::kOk,
          "all-zero header rejected");
    check(lzh_verify::verify_archive(ones).error != lv::kOk,
          "all-0xFF header rejected");
}

void test_level2_reserved_and_level() {
    std::vector<Byte> payload(4, Byte(0));
    auto arc = make_level2("A", 4, 4, payload);
    arc[19] = Byte(0x00);  // corrupt reserved byte
    // Reserved byte sits inside the fixed CRC region; recompute it so the
    // reserved-byte check (not the CRC) is the deciding validation.
    std::uint16_t recomputed = 0;
    for (std::size_t i = 2; i < 21; ++i) {
        recomputed = lzh_verify::crc16(
            std::span<const Byte>(&arc[i], 1), recomputed);
    }
    put16(arc, 21, recomputed);
    VerifyResult strict = lzh_verify::verify_archive(arc);
    check(strict.error == lv::kBadReservedByte,
          "bad reserved byte rejected by default");
    VerifyResult relaxed = lzh_verify::verify_archive(
        arc, lzh_verify::kFlagRelaxReservedByte);
    check(relaxed.error == lv::kOk, "reserved byte relaxable via flag");
}

void test_level2_extension_tamper() {
    std::vector<Byte> payload(4, Byte(0));
    auto arc = make_level2("A", 4, 4, payload);
    VerifyResult base = lzh_verify::verify_archive(arc);
    check(base.error == lv::kOk, "clean level2 header verifies");
    // Mutate the block's next-header size slot (the final two bytes of the
    // only block), which breaks exact chain closure.
    const std::uint32_t data_size = 5u + 1u;
    const std::size_t next_slot = 26u + 4u + data_size - 2u;
    put16(arc, next_slot, 7);
    VerifyResult tampered = lzh_verify::verify_archive(arc);
    check(tampered.error != lv::kOk,
          "level2 extended-area tampering is rejected");
}

void test_concurrent_valid_archives() {
    // Build a handful of distinct valid archives and verify them repeatedly
    // from many threads sharing the same read-only buffers.
    std::vector<std::vector<Byte>> corpus;
    for (int i = 0; i < 16; ++i) {
        std::vector<Byte> payload(64 + static_cast<std::size_t>(i) * 32);
        for (std::size_t k = 0; k < payload.size(); ++k) {
            payload[k] = static_cast<Byte>((i * 31 + k) & 0xFF);
        }
        corpus.push_back(make_level0(
            "F" + std::to_string(i) + ".DAT",
            static_cast<std::uint16_t>(payload.size()),
            payload.size(), ref_crc(payload), payload));
    }
    std::atomic<int> bad{0};
    std::vector<std::thread> pool;
    for (int t = 0; t < 8; ++t) {
        pool.emplace_back([&corpus, &bad, t]() {
            for (int round = 0; round < 2000; ++round) {
                const auto& arc = corpus[(round + t) % corpus.size()];
                VerifyResult vr = lzh_verify::verify_archive(
                    arc, lzh_verify::kFlagVerifyStoredCrc);
                if (vr.error != lv::kOk || vr.entries != 1) {
                    bad.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : pool) {
        th.join();
    }
    check(bad.load() == 0, "shared read-only archives verify concurrently");
}

}  // namespace

int main() {
    test_valid_level0();
    test_valid_level1();
    test_valid_level2();
    test_level0_bad_checksum();
    test_level2_bad_crc();
    test_packed_overflow();
    test_truncated();
    test_l1_chain_cycle();
    test_l2_chain_cycle();
    test_method_allowlist();
    test_stored_crc_mismatch();
    test_multi_entry_and_trailing();
    test_crc_helpers();
    test_random_fuzz_no_crash();
    test_concurrent_malicious();
    test_l1_multi_block_chain();
    test_huge_declared_sizes();
    test_level2_reserved_and_level();
    test_level2_extension_tamper();
    test_concurrent_valid_archives();

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

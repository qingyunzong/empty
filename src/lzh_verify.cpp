#include "lzh_verify/lzh_verify.hpp"

#include <array>
#include <cstring>
#include <limits>

namespace lzh_verify {

namespace {

using Byte = std::byte;
using Span = std::span<const Byte>;

constexpr std::uint32_t kMinL01Total = 24;    // empty-name total header size
constexpr std::uint32_t kL2FixedHeader = 26;  // 24 core bytes + next-header size
constexpr std::uint32_t kExtMaxBlock = 512 * 1024 * 1024;
constexpr std::uint64_t kMaxEntries = 1u << 28;

// CRC-16/ARC: poly 0xA001 reflected, init/xorout 0. Eight slice tables let
// the hot loop consume 8 bytes per iteration, breaking the per-byte
// dependency chain that would otherwise cap throughput below the target.
struct CrcTables {
    std::array<std::uint16_t, 256> t[8]{};

    constexpr CrcTables() noexcept {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint16_t crc = static_cast<std::uint16_t>(i);
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1u)
                          ? static_cast<std::uint16_t>((crc >> 1) ^ 0xA001u)
                          : static_cast<std::uint16_t>(crc >> 1);
            }
            t[0][i] = crc;
        }
        for (int level = 1; level < 8; ++level) {
            for (std::uint32_t i = 0; i < 256; ++i) {
                const std::uint16_t prev = t[level - 1][i];
                t[level][i] = static_cast<std::uint16_t>(
                    t[0][prev & 0xFFu] ^ (prev >> 8));
            }
        }
    }
};

constexpr CrcTables kCrc{};

struct Reader {
    Span buf;

    [[nodiscard]] bool fits(std::size_t n) const noexcept {
        return n <= buf.size();
    }

    [[nodiscard]] std::uint8_t u8(std::size_t off) const noexcept {
        return static_cast<std::uint8_t>(buf[off]);
    }

    [[nodiscard]] bool le16(std::size_t off, std::uint16_t& out) const noexcept {
        if (off > buf.size() || buf.size() - off < 2) {
            return false;
        }
        std::array<std::uint8_t, 2> raw{};
        std::memcpy(raw.data(), buf.data() + off, 2);
        out = static_cast<std::uint16_t>(raw[0] |
                                         (static_cast<std::uint16_t>(raw[1]) << 8));
        return true;
    }

    [[nodiscard]] bool le32(std::size_t off, std::uint32_t& out) const noexcept {
        if (off > buf.size() || buf.size() - off < 4) {
            return false;
        }
        std::array<std::uint8_t, 4> raw{};
        std::memcpy(raw.data(), buf.data() + off, 4);
        out = static_cast<std::uint32_t>(raw[0]) |
              (static_cast<std::uint32_t>(raw[1]) << 8) |
              (static_cast<std::uint32_t>(raw[2]) << 16) |
              (static_cast<std::uint32_t>(raw[3]) << 24);
        return true;
    }

    [[nodiscard]] bool bytes(std::size_t off,
                             std::size_t n,
                             const Byte*& out) const noexcept {
        if (off > buf.size() || buf.size() - off < n) {
            return false;
        }
        out = buf.data() + off;
        return true;
    }
};

[[nodiscard]] bool add_overflow(std::uint64_t a, std::uint64_t b) noexcept {
    return a > std::numeric_limits<std::uint64_t>::max() - b;
}

[[nodiscard]] bool is_method_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
}

// Structural -xxx- token check. Allow-list enforcement happens separately.
[[nodiscard]] bool method_well_formed(const char m[6]) noexcept {
    return m[0] == '-' && m[4] == '-' &&
           is_method_char(m[1]) && is_method_char(m[2]) &&
           is_method_char(m[3]);
}

[[nodiscard]] bool method_allowed(const char m[6]) noexcept {
    static constexpr std::array<const char*, 12> kAllowed = {
        "-lh0-", "-lh1-", "-lh2-", "-lh3-", "-lh4-", "-lh5-",
        "-lh6-", "-lh7-", "-lz4-", "-lz5-", "-lz6-", "-lhd-",
    };
    for (const char* token : kAllowed) {
        if (std::memcmp(token, m, 6) == 0) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool has_flag(std::uint32_t flags, std::uint32_t bit) noexcept {
    return (flags & bit) != 0;
}

[[nodiscard]] ParseResult fail(ErrorCode code,
                               std::uint64_t base,
                               std::size_t pos) noexcept {
    ParseResult result;
    result.error = code;
    result.error_offset = base + static_cast<std::uint64_t>(pos);
    return result;
}

void copy_method(const Reader& r, char dst[6]) noexcept {
    dst[0] = static_cast<char>(r.u8(2));
    dst[1] = static_cast<char>(r.u8(3));
    dst[2] = static_cast<char>(r.u8(4));
    dst[3] = static_cast<char>(r.u8(5));
    dst[4] = static_cast<char>(r.u8(6));
    dst[5] = '\0';
}

[[nodiscard]] bool valid_filename(Span name) noexcept {
    if (name.empty()) {
        return false;
    }
    for (Byte b : name) {
        if (static_cast<unsigned char>(b) == 0) {
            return false;
        }
    }
    return true;
}

// Validate a Level 1 extended header area and return its effective filename.
// The area must be exactly consumed by strictly shrinking blocks, which makes
// cycles (a "next" offset reaching back into consumed bytes) and
// non-terminating loops impossible.
[[nodiscard]] ErrorCode walk_l1_chain(const Reader& r,
                                      std::size_t area_start,
                                      std::uint32_t area_len,
                                      Span& filename) noexcept {
    std::size_t rel = 0;
    std::uint32_t remaining = area_len;
    std::uint64_t steps = 0;
    const std::uint64_t max_steps = static_cast<std::uint64_t>(area_len) + 1;

    while (true) {
        if (++steps > max_steps) {
            return ErrorCode::kExtChainCycle;
        }
        if (remaining < 2) {
            return ErrorCode::kBadExtChain;
        }
        std::uint16_t next_len = 0;
        if (!r.le16(area_start + rel, next_len)) {
            return ErrorCode::kTruncated;
        }
        if (next_len == 0) {
            // Terminator: only the 2-byte size field remains.
            if (remaining != 2) {
                return ErrorCode::kBadExtChain;
            }
            return ErrorCode::kOk;
        }
        if (next_len < 3 || next_len > kExtMaxBlock) {
            return ErrorCode::kBadExtChain;
        }
        // Block width is the 2-byte size slot plus next_len payload bytes.
        const std::uint32_t block = 2u + static_cast<std::uint32_t>(next_len);
        if (block > remaining) {
            // Forward offset escapes the declared area: cycle/loop signature.
            return ErrorCode::kExtChainCycle;
        }
        const std::uint8_t type = r.u8(area_start + rel + 2);
        if (type == 0x01) {
            const Byte* ptr = nullptr;
            const std::size_t name_len =
                static_cast<std::size_t>(next_len) - 1u;
            if (!r.bytes(area_start + rel + 3, name_len, ptr)) {
                return ErrorCode::kTruncated;
            }
            if (!valid_filename(Span(ptr, name_len))) {
                return ErrorCode::kEmptyFilename;
            }
            filename = Span(ptr, name_len);
        }
        rel += block;
        remaining -= block;  // strict decrease guarantees termination
    }
}

// Validate a Level 2 extended header area. Every block advertises the size of
// the following block; the advertised size must match reality, blocks must
// stay inside the area and the final block must advertise zero.
[[nodiscard]] ErrorCode walk_l2_chain(const Reader& r,
                                      std::size_t area_start,
                                      std::uint32_t area_len,
                                      Span& filename) noexcept {
    std::size_t rel = 0;
    std::uint32_t remaining = area_len;
    std::uint64_t steps = 0;
    const std::uint64_t max_steps = static_cast<std::uint64_t>(area_len) + 1;

    while (true) {
        if (++steps > max_steps) {
            return ErrorCode::kExtChainCycle;
        }
        if (remaining < 4) {
            return ErrorCode::kBadExtChain;
        }
        std::uint32_t data_size = 0;
        if (!r.le32(area_start + rel, data_size)) {
            return ErrorCode::kTruncated;
        }
        if (data_size < 5 || data_size > kExtMaxBlock) {
            return ErrorCode::kBadExtChain;
        }
        // Block width is the 4-byte size slot plus data_size bytes.
        const std::uint64_t block64 =
            static_cast<std::uint64_t>(data_size) + 4ull;
        if (block64 > remaining) {
            return ErrorCode::kExtChainCycle;
        }
        const auto block = static_cast<std::uint32_t>(block64);
        std::uint16_t next_size = 0;
        if (!r.le16(area_start + rel + block - 2, next_size)) {
            return ErrorCode::kTruncated;
        }
        const std::uint8_t type = r.u8(area_start + rel + 4);
        if (type == 0x01) {
            const Byte* ptr = nullptr;
            // data_size spans its own 4 bytes, the type byte and payload;
            // the trailing two bytes are the next-header size slot.
            const std::size_t name_len =
                static_cast<std::size_t>(data_size) - 5u;
            if (!r.bytes(area_start + rel + 5, name_len, ptr)) {
                return ErrorCode::kTruncated;
            }
            if (!valid_filename(Span(ptr, name_len))) {
                return ErrorCode::kEmptyFilename;
            }
            filename = Span(ptr, name_len);
        }
        if (next_size == 0) {
            if (block != remaining) {
                return ErrorCode::kBadExtChain;
            }
            return ErrorCode::kOk;
        }
        if (next_size < 7 || next_size > kExtMaxBlock) {
            return ErrorCode::kBadExtChain;
        }
        // The advertised next block must begin exactly where this one ends.
        if (static_cast<std::uint64_t>(next_size) !=
            static_cast<std::uint64_t>(remaining) - block) {
            return ErrorCode::kBadExtChain;
        }
        rel += block;
        remaining -= block;  // strict decrease guarantees termination
    }
}
[[nodiscard]] ParseResult parse_level01(const Reader& r,
                                        std::uint8_t hsize,
                                        std::uint64_t archive_end,
                                        std::uint64_t base,
                                        std::uint32_t flags) noexcept {
    // Absolute Level 0/1 layout (libarchive H_* offsets):
    //   0 hsize | 1 checksum | 2..6 method | 7..8 packed | 9..12 original
    //   13..16 time | 17 attr | 18..19 crc | 20 level | 21 name_len
    //   22.. name | uint16 ext_len | extended area | checksum byte (last)
    if (hsize < 23) {
        return fail(ErrorCode::kBadHeaderSize, base, 0);
    }
    const auto total = static_cast<std::uint32_t>(hsize) + 2u;
    if (total < kMinL01Total || !r.fits(total)) {
        return fail(ErrorCode::kTruncated, base,
                    r.buf.size() < static_cast<std::size_t>(total)
                        ? r.buf.size()
                        : total);
    }
    const std::uint8_t level = r.u8(20);
    if (level > 1) {
        return fail(ErrorCode::kBadLevel, base, 20);
    }
    const std::uint8_t name_len = r.u8(21);
    const std::size_t name_start = 22;
    const std::size_t name_end = name_start + name_len;
    if (name_end + 3u > total) {  // ext_len(2) + trailing checksum(1)
        return fail(ErrorCode::kBadHeaderSize, base, 21);
    }
    std::uint16_t ext_len = 0;
    if (!r.le16(name_end, ext_len)) {
        return fail(ErrorCode::kTruncated, base, name_end);
    }
    const std::size_t ext_start = name_end + 2u;
    const std::size_t checksum_pos = ext_start + ext_len;
    if (checksum_pos + 1u != total) {
        return fail(ErrorCode::kBadHeaderSize, base, ext_start);
    }
    if (level == 0 && ext_len != 0) {
        return fail(ErrorCode::kBadHeaderSize, base, name_end);
    }

    // Octet checksum: sum of bytes 2..(checksum_pos-1) modulo 256. Byte 0
    // (hsize) and the trailing checksum byte itself are excluded.
    std::uint32_t sum = 0;
    for (std::size_t i = 2; i < checksum_pos; ++i) {
        sum += r.u8(i);
    }
    if (static_cast<std::uint8_t>(sum) != r.u8(checksum_pos)) {
        return fail(ErrorCode::kBadHeaderChecksum, base, checksum_pos);
    }

    char method[6];
    copy_method(r, method);
    if (!method_well_formed(method)) {
        return fail(ErrorCode::kBadMethod, base, 2);
    }
    if (!has_flag(flags, kFlagAllowUnknownMethods) &&
        !method_allowed(method)) {
        return fail(ErrorCode::kUnknownMethod, base, 2);
    }

    std::uint16_t packed16 = 0;
    std::uint32_t packed32 = 0;
    std::uint16_t crc = 0;
    if (!r.le16(7, packed16) || !r.le32(9, packed32) ||
        !r.le16(18, crc)) {
        return fail(ErrorCode::kTruncated, base, 18);
    }

    const Byte* name_ptr = nullptr;
    if (name_len == 0 || !r.bytes(name_start, name_len, name_ptr)) {
        return fail(ErrorCode::kEmptyFilename, base, name_start);
    }
    Span filename(name_ptr, name_len);

    if (ext_len != 0) {
        Span ext_filename;
        ErrorCode chain =
            walk_l1_chain(r, ext_start, ext_len, ext_filename);
        if (chain != ErrorCode::kOk) {
            return fail(chain, base, ext_start);
        }
        if (!ext_filename.empty()) {
            filename = ext_filename;
        }
    }

    EntryInfo entry;
    entry.header_offset = base;
    entry.header_size = total;
    entry.packed_size = static_cast<std::uint32_t>(packed16);
    entry.original_size = packed32;
    entry.crc16 = crc;
    entry.level = level == 0 ? HeaderLevel::level0 : HeaderLevel::level1;
    std::memcpy(entry.method, method, 6);
    entry.filename = std::string_view(
        reinterpret_cast<const char*>(filename.data()), filename.size());
    entry.stored = std::memcmp(method, "-lh0-", 6) == 0;
    const char last = entry.filename.empty()
                          ? '\0'
                          : entry.filename[entry.filename.size() - 1];
    entry.directory = last == '/' || last == '\\';
    if (add_overflow(base, total)) {
        return fail(ErrorCode::kBadHeaderSize, base, 0);
    }
    entry.packed_offset = base + total;
    if (add_overflow(entry.packed_offset, entry.packed_size) ||
        entry.packed_offset + entry.packed_size > archive_end) {
        return fail(ErrorCode::kPackedOutOfBounds, base, 0);
    }

    ParseResult result;
    result.entry = entry;
    return result;
}

[[nodiscard]] ParseResult parse_level2(const Reader& r,
                                       std::uint64_t archive_end,
                                       std::uint64_t base,
                                       std::uint32_t flags) noexcept {
    if (!r.fits(kL2FixedHeader)) {
        return fail(ErrorCode::kTruncated, base,
                    r.buf.size() < kL2FixedHeader ? r.buf.size()
                                                  : kL2FixedHeader);
    }
    std::uint16_t total16 = 0;
    if (!r.le16(0, total16) || total16 < kL2FixedHeader) {
        return fail(ErrorCode::kBadHeaderSize, base, 0);
    }
    const auto total = static_cast<std::uint32_t>(total16);
    if (!r.fits(total)) {
        return fail(ErrorCode::kTruncated, base,
                    r.buf.size() < total ? r.buf.size() : total);
    }
    if (r.u8(20) != 2) {
        return fail(ErrorCode::kBadLevel, base, 20);
    }
    if (r.u8(19) != 0x20 &&
        !has_flag(flags, kFlagRelaxReservedByte)) {
        return fail(ErrorCode::kBadReservedByte, base, 19);
    }

    char method[6];
    copy_method(r, method);
    if (!method_well_formed(method)) {
        return fail(ErrorCode::kBadMethod, base, 2);
    }
    if (!has_flag(flags, kFlagAllowUnknownMethods) &&
        !method_allowed(method)) {
        return fail(ErrorCode::kUnknownMethod, base, 2);
    }

    std::uint32_t packed = 0;
    std::uint32_t original = 0;
    std::uint16_t crc = 0;
    std::uint16_t first_next = 0;
    if (!r.le32(7, packed) || !r.le32(11, original) ||
        !r.le16(21, crc) ||
        !r.le16(24, first_next)) {
        return fail(ErrorCode::kTruncated, base, 24);
    }

    // De-facto Level 2 CRC: fixed header bytes 2..20 with the two CRC bytes
    // (21..22) treated as zero.
    std::uint16_t computed = 0;
    for (std::size_t i = 2; i < 21; ++i) {
        computed = static_cast<std::uint16_t>(
            kCrc.t[0][(computed ^ r.u8(i)) & 0xFFu] ^ (computed >> 8));
    }
    if (computed != crc) {
        return fail(ErrorCode::kBadHeaderChecksum, base, 21);
    }

    const std::uint32_t area_len = total - kL2FixedHeader;
    Span filename;
    if (area_len == 0) {
        if (first_next != 0) {
            return fail(ErrorCode::kBadExtChain, base, 24);
        }
        return fail(ErrorCode::kEmptyFilename, base, kL2FixedHeader);
    } else {
        if (first_next != area_len) {
            return fail(ErrorCode::kBadExtChain, base, 24);
        }
        ErrorCode chain =
            walk_l2_chain(r, kL2FixedHeader, area_len, filename);
        if (chain != ErrorCode::kOk) {
            return fail(chain, base, kL2FixedHeader);
        }
        if (!valid_filename(filename)) {
            return fail(ErrorCode::kEmptyFilename, base, kL2FixedHeader);
        }
    }

    EntryInfo entry;
    entry.header_offset = base;
    entry.header_size = total;
    entry.packed_size = packed;
    entry.original_size = original;
    entry.crc16 = crc;
    entry.level = HeaderLevel::level2;
    std::memcpy(entry.method, method, 6);
    entry.filename = std::string_view(
        reinterpret_cast<const char*>(filename.data()), filename.size());
    entry.stored = std::memcmp(method, "-lh0-", 6) == 0;
    const char last = entry.filename.empty()
                          ? '\0'
                          : entry.filename[entry.filename.size() - 1];
    entry.directory = last == '/' || last == '\\';
    if (add_overflow(base, total)) {
        return fail(ErrorCode::kBadHeaderSize, base, 0);
    }
    entry.packed_offset = base + total;
    if (add_overflow(entry.packed_offset, entry.packed_size) ||
        entry.packed_offset + entry.packed_size > archive_end) {
        return fail(ErrorCode::kPackedOutOfBounds, base, 0);
    }

    ParseResult result;
    result.entry = entry;
    return result;
}
}  // namespace

const char* error_message(ErrorCode error) noexcept {
    switch (error) {
        case ErrorCode::kOk:
            return "ok";
        case ErrorCode::kTruncated:
            return "input ends before the declared header completes";
        case ErrorCode::kBadHeaderSize:
            return "header size field is inconsistent with fixed fields";
        case ErrorCode::kBadLevel:
            return "header level byte is not 0, 1 or 2";
        case ErrorCode::kBadMethod:
            return "compression method token is malformed";
        case ErrorCode::kUnknownMethod:
            return "compression method is outside the allow-listed set";
        case ErrorCode::kBadReservedByte:
            return "Level 2 reserved byte is not 0x20";
        case ErrorCode::kEmptyFilename:
            return "header carries no usable filename";
        case ErrorCode::kBadHeaderChecksum:
            return "octet checksum or CRC16 of the header does not match";
        case ErrorCode::kBadExtChain:
            return "extended header chain is structurally malformed";
        case ErrorCode::kExtChainCycle:
            return "extended header chain loops or fails to terminate";
        case ErrorCode::kPackedOutOfBounds:
            return "declared packed size reaches past the physical file end";
        case ErrorCode::kBadStoredCrc:
            return "stored payload CRC16 does not match the header";
        case ErrorCode::kCallbackAborted:
            return "entry callback requested termination";
        case ErrorCode::kUnrecognized:
            return "bytes do not form a recognizable LHA header";
        case ErrorCode::kTrailingBytes:
            return "unparsed bytes remain after the final entry";
    }
    return "unknown error";
}

ParseResult parse_header(std::span<const std::byte> buffer,
                         std::uint64_t archive_end,
                         std::uint64_t base_offset,
                         std::uint32_t flags) noexcept {
    if (buffer.size() < 2) {
        return fail(ErrorCode::kTruncated, base_offset, buffer.size());
    }
    Reader r{buffer};
    const std::uint8_t hsize = r.u8(0);

    // Level 2 is identified by the level marker at fixed offset 20. It must
    // be probed before the Level 0/1 path because its 16-bit total size lives
    // in the same first two bytes as the Level 0/1 hsize word.
    if (buffer.size() >= 21 && r.u8(20) == 2) {
        return parse_level2(r, archive_end, base_offset, flags);
    }
    if (buffer.size() >= 21 && (r.u8(20) == 0 || r.u8(20) == 1)) {
        return parse_level01(r, hsize, archive_end, base_offset, flags);
    }
    return fail(ErrorCode::kUnrecognized, base_offset, buffer.size());
}

VerifyResult verify_archive(std::span<const std::byte> archive,
                            std::uint32_t flags,
                            EntryCallback callback,
                            void* user_data) noexcept {
    VerifyResult out;
    const auto total_size = static_cast<std::uint64_t>(archive.size());
    std::uint64_t pos = 0;

    while (pos < total_size) {
        if (out.entries >= kMaxEntries) {
            out.error = ErrorCode::kExtChainCycle;
            out.error_offset = pos;
            return out;
        }
        const Span remaining(archive.data() + pos,
                             static_cast<std::size_t>(total_size - pos));
        ParseResult parsed =
            parse_header(remaining, total_size, pos, flags);
        if (parsed.error != ErrorCode::kOk) {
            out.error = parsed.error;
            out.error_offset = parsed.error_offset;
            return out;
        }

        const EntryInfo& entry = parsed.entry;
        if (has_flag(flags, kFlagVerifyStoredCrc) && entry.stored &&
            entry.packed_size != 0) {
            const Span payload(
                archive.data() + entry.packed_offset,
                entry.packed_size);
            if (crc16(payload) != entry.crc16) {
                out.error = ErrorCode::kBadStoredCrc;
                out.error_offset = entry.packed_offset;
                return out;
            }
        }

        if (callback != nullptr && !callback(entry, user_data)) {
            out.error = ErrorCode::kCallbackAborted;
            out.error_offset = pos;
            return out;
        }

        ++out.entries;
        if (add_overflow(entry.packed_offset, entry.packed_size)) {
            out.error = ErrorCode::kPackedOutOfBounds;
            out.error_offset = entry.packed_offset;
            return out;
        }
        pos = entry.packed_offset + entry.packed_size;
        out.bytes_visited = pos;
    }

    if (pos != total_size) {
        // Normally unreachable: the loop condition plus packed-overflow
        // checks guarantee exact consumption, but keep the invariant explicit.
        if (!has_flag(flags, kFlagAllowTrailingBytes)) {
            out.error = ErrorCode::kTrailingBytes;
            out.error_offset = pos;
            return out;
        }
    }
    return out;
}

VerifyResult verify_archive(const void* data,
                            std::size_t size,
                            std::uint32_t flags,
                            EntryCallback callback,
                            void* user_data) noexcept {
    if (data == nullptr || size == 0) {
        VerifyResult out;
        return out;
    }
    return verify_archive(
        std::span<const std::byte>(static_cast<const std::byte*>(data), size),
        flags, callback, user_data);
}

std::uint16_t crc16(std::span<const std::byte> data,
                    std::uint16_t seed) noexcept {
    std::uint16_t crc = seed;
    const auto* p = reinterpret_cast<const std::uint8_t*>(data.data());
    std::size_t n = data.size();

    // Slice-by-8 hot path: eight independent table lookups per iteration
    // remove the per-byte serial dependency, sustaining >1 GiB/s. The 8-byte
    // load uses memcpy (alignment- and UB-safe) and is normalized to the
    // little-endian byte order of the slice tables.
    while (n >= 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, p, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        word = ((word & 0x00000000000000FFull) << 56) |
               ((word & 0x000000000000FF00ull) << 40) |
               ((word & 0x0000000000FF0000ull) << 24) |
               ((word & 0x00000000FF000000ull) << 8) |
               ((word & 0x000000FF00000000ull) >> 8) |
               ((word & 0x0000FF0000000000ull) >> 24) |
               ((word & 0x00FF000000000000ull) >> 40) |
               ((word & 0xFF00000000000000ull) >> 56);
#endif
        word ^= crc;  // running CRC occupies the low 16 bits
        const auto b0 = static_cast<std::uint8_t>(word);
        const auto b1 = static_cast<std::uint8_t>(word >> 8);
        const auto b2 = static_cast<std::uint8_t>(word >> 16);
        const auto b3 = static_cast<std::uint8_t>(word >> 24);
        const auto b4 = static_cast<std::uint8_t>(word >> 32);
        const auto b5 = static_cast<std::uint8_t>(word >> 40);
        const auto b6 = static_cast<std::uint8_t>(word >> 48);
        const auto b7 = static_cast<std::uint8_t>(word >> 56);
        crc = static_cast<std::uint16_t>(
            kCrc.t[7][b0] ^ kCrc.t[6][b1] ^ kCrc.t[5][b2] ^
            kCrc.t[4][b3] ^ kCrc.t[3][b4] ^ kCrc.t[2][b5] ^
            kCrc.t[1][b6] ^ kCrc.t[0][b7]);
        p += 8;
        n -= 8;
    }
    while (n-- != 0) {
        crc = static_cast<std::uint16_t>(
            kCrc.t[0][(crc ^ *p++) & 0xFFu] ^ (crc >> 8));
    }
    return crc;
}

std::uint16_t crc16(const void* data,
                    std::size_t size,
                    std::uint16_t seed) noexcept {
    if (data == nullptr || size == 0) {
        return seed;
    }
    return crc16(
        std::span<const std::byte>(static_cast<const std::byte*>(data), size),
        seed);
}

std::uint8_t checksum8(std::span<const std::byte> data) noexcept {
    std::uint32_t sum = 0;
    for (std::byte b : data) {
        sum += static_cast<std::uint8_t>(b);
    }
    return static_cast<std::uint8_t>(sum);
}

}  // namespace lzh_verify

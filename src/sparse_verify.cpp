#include "sparse_verify/sparse_verify.hpp"

#include <array>
#include <cstring>
#include <limits>

namespace sparse_verify {
namespace {

constexpr std::uint32_t kCrcPoly = 0xEDB88320u;

struct CrcTables {
    std::array<std::uint32_t, 256> flat{};
    std::array<std::array<std::uint32_t, 256>, 8> slice{};

    constexpr CrcTables() {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (kCrcPoly ^ (c >> 1)) : (c >> 1);
            }
            flat[i] = c;
        }
        for (std::uint32_t i = 0; i < 256; ++i) {
            slice[0][i] = flat[i];
        }
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = flat[i];
            for (std::size_t j = 1; j < 8; ++j) {
                c = flat[c & 0xFFu] ^ (c >> 8);
                slice[j][i] = c;
            }
        }
    }
};

constexpr CrcTables kCrcTables{};

constexpr std::uint16_t load_le16(const std::byte* p) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(static_cast<std::uint8_t>(p[0])) |
        (static_cast<std::uint16_t>(static_cast<std::uint8_t>(p[1])) << 8));
}

constexpr std::uint32_t load_le32(const std::byte* p) noexcept {
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[0])) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[3])) << 24);
}

bool add_u64(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
    return !__builtin_add_overflow(a, b, &out);
}

bool mul_u64(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
    return !__builtin_mul_overflow(a, b, &out);
}

bool range_in_bounds(const IReader& reader, std::uint64_t offset,
                     std::uint64_t length) noexcept {
    std::uint64_t end = 0;
    if (!add_u64(offset, length, end)) {
        return false;
    }
    return end <= reader.size();
}

bool read_bounded(IReader& reader, std::uint64_t offset,
                  std::span<std::byte> dst) {
    if (!range_in_bounds(reader, offset, dst.size())) {
        return false;
    }
    return reader.read_at(offset, dst);
}

struct Emitter {
    VerifyResult& result;
    const VerifyOptions& options;
    bool limit_marker_emitted = false;

    void emit(IssueCode code, bool fatal, std::size_t chunk_index,
              std::uint64_t file_offset, const char* message) {
        if (result.issues.size() >= options.max_issues) {
            if (!limit_marker_emitted) {
                result.issues.push_back(
                    {IssueCode::kIssueLimitReached, false,
                     std::numeric_limits<std::size_t>::max(), 0,
                     "issue limit reached; further problems suppressed"});
                limit_marker_emitted = true;
            }
            return;
        }
        result.issues.push_back(
            {code, fatal, chunk_index, file_offset, message});
    }
};

std::uint32_t crc_update_pattern(std::uint32_t crc,
                                 std::span<const std::byte> data) noexcept {
    std::size_t i = 0;
    const std::size_t n = data.size();
    for (; i + 8 <= n; i += 8) {
        const std::uint32_t w = load_le32(data.data() + i) ^ crc;
        const std::uint32_t w2 = load_le32(data.data() + i + 4);
        crc = kCrcTables.slice[7][w & 0xFFu] ^
              kCrcTables.slice[6][(w >> 8) & 0xFFu] ^
              kCrcTables.slice[5][(w >> 16) & 0xFFu] ^
              kCrcTables.slice[4][(w >> 24) & 0xFFu] ^
              kCrcTables.slice[3][w2 & 0xFFu] ^
              kCrcTables.slice[2][(w2 >> 8) & 0xFFu] ^
              kCrcTables.slice[1][(w2 >> 16) & 0xFFu] ^
              kCrcTables.slice[0][(w2 >> 24) & 0xFFu];
    }
    for (; i < n; ++i) {
        crc = kCrcTables.flat[(crc ^ static_cast<std::uint32_t>(
                                   static_cast<std::uint8_t>(data[i]))) &
                              0xFFu] ^
              (crc >> 8);
    }
    return crc;
}

}  // namespace

std::uint32_t crc32(std::uint32_t crc,
                    std::span<const std::byte> data) noexcept {
    return ~crc_update_pattern(~crc, data);
}

bool MemoryReader::read_at(std::uint64_t offset,
                           std::span<std::byte> dst) noexcept {
    if (!range_in_bounds(*this, offset, dst.size())) {
        return false;
    }
    const auto src = image_.subspan(static_cast<std::size_t>(offset),
                                    dst.size());
    std::memcpy(dst.data(), src.data(), dst.size());
    return true;
}

std::string_view to_string(ChunkType type) noexcept {
    switch (type) {
        case ChunkType::kRaw:
            return "RAW";
        case ChunkType::kFill:
            return "FILL";
        case ChunkType::kDontCare:
            return "DONTCARE";
        case ChunkType::kCrc32:
            return "CRC32";
    }
    return "UNKNOWN";
}

std::string_view to_string(IssueCode code) noexcept {
    switch (code) {
        case IssueCode::kTruncatedImage:
            return "truncated-image";
        case IssueCode::kBadMagic:
            return "bad-magic";
        case IssueCode::kUnsupportedVersion:
            return "unsupported-version";
        case IssueCode::kFileHeaderTooSmall:
            return "file-header-too-small";
        case IssueCode::kBlockSizeNotMultipleOf4:
            return "block-size-not-multiple-of-4";
        case IssueCode::kBlockSizeTooSmall:
            return "block-size-too-small";
        case IssueCode::kZeroTotalBlocks:
            return "zero-total-blocks";
        case IssueCode::kZeroChunkCount:
            return "zero-chunk-count";
        case IssueCode::kTruncatedChunkHeader:
            return "truncated-chunk-header";
        case IssueCode::kChunkHeaderTooSmall:
            return "chunk-header-too-small";
        case IssueCode::kUnknownChunkType:
            return "unknown-chunk-type";
        case IssueCode::kRawSizeMismatch:
            return "raw-size-mismatch";
        case IssueCode::kFillInvalidSize:
            return "fill-invalid-size";
        case IssueCode::kFillSizeMismatch:
            return "fill-size-mismatch";
        case IssueCode::kDontCareSizeMismatch:
            return "dontcare-size-mismatch";
        case IssueCode::kCrcSizeMismatch:
            return "crc-size-mismatch";
        case IssueCode::kCrcDigestNotFourBytes:
            return "crc-digest-not-four-bytes";
        case IssueCode::kPayloadOutOfBounds:
            return "payload-out-of-bounds";
        case IssueCode::kBlockOffsetOverflow:
            return "block-offset-overflow";
        case IssueCode::kTotalBlocksMismatch:
            return "total-blocks-mismatch";
        case IssueCode::kChunkCountMismatch:
            return "chunk-count-mismatch";
        case IssueCode::kCrcMismatch:
            return "crc-mismatch";
        case IssueCode::kTrailingBytes:
            return "trailing-bytes";
        case IssueCode::kIssueLimitReached:
            return "issue-limit-reached";
    }
    return "unknown";
}

VerifyResult verify_bytes(std::span<const std::byte> image,
                          const VerifyOptions& options,
                          ChunkVisitor visitor) {
    MemoryReader reader(image);
    return verify(reader, options, std::move(visitor));
}

VerifyResult verify(IReader& reader, const VerifyOptions& options,
                    ChunkVisitor visitor) {
    VerifyResult result{};
    Emitter emit{result, options};

    const std::uint32_t buffer_budget =
        std::min(std::max(options.max_buffer_bytes,
                          static_cast<std::uint32_t>(4096u)),
                 static_cast<std::uint32_t>(8u * 1024u * 1024u));
    const std::uint32_t io_window =
        std::min(buffer_budget, static_cast<std::uint32_t>(256u * 1024u));
    const std::uint32_t pattern_window =
        std::min(buffer_budget, static_cast<std::uint32_t>(64u * 1024u));

    std::vector<std::byte> io_buffer;
    std::vector<std::byte> pattern_buffer;
    auto track_buffer = [&](std::size_t bytes) {
        result.buffer_bytes_used =
            std::max(result.buffer_bytes_used, bytes);
    };

    std::array<std::byte, kFileHeaderSize> header{};
    if (reader.size() < kFileHeaderSize) {
        emit.emit(IssueCode::kTruncatedImage, true,
                  std::numeric_limits<std::size_t>::max(), reader.size(),
                  "image smaller than 28-byte sparse file header");
        return result;
    }
    if (!read_bounded(reader, 0, std::span<std::byte>(header))) {
        emit.emit(IssueCode::kTruncatedImage, true,
                  std::numeric_limits<std::size_t>::max(), 0,
                  "unreadable file header");
        return result;
    }

    const std::uint32_t magic = load_le32(header.data() + 0);
    const std::uint16_t major = load_le16(header.data() + 4);
    const std::uint16_t minor = load_le16(header.data() + 6);
    const std::uint16_t file_hdr_sz = load_le16(header.data() + 8);
    const std::uint16_t chunk_hdr_sz = load_le16(header.data() + 10);
    const std::uint32_t block_sz = load_le32(header.data() + 12);
    const std::uint32_t total_blks = load_le32(header.data() + 16);
    const std::uint32_t total_chunks = load_le32(header.data() + 20);
    const std::uint32_t image_checksum = load_le32(header.data() + 24);

    result.info.major_version = major;
    result.info.minor_version = minor;
    result.info.file_hdr_sz = file_hdr_sz;
    result.info.chunk_hdr_sz = chunk_hdr_sz;
    result.info.block_sz = block_sz;
    result.info.total_blks = total_blks;
    result.info.total_chunks = total_chunks;
    result.info.image_checksum = image_checksum;

    bool fatal = false;
    auto fail = [&](IssueCode code, std::size_t index, std::uint64_t offset,
                    const char* message) {
        emit.emit(code, true, index, offset, message);
        fatal = true;
    };

    if (magic != kSparseMagic) {
        fail(IssueCode::kBadMagic,
             std::numeric_limits<std::size_t>::max(), 0,
             "sparse magic 0xED26FF3A not found");
        return result;
    }
    if (major != kMajorVersion || minor != kMinorVersion) {
        fail(IssueCode::kUnsupportedVersion,
             std::numeric_limits<std::size_t>::max(), 0,
             "only sparse image version 1.0 is supported");
        return result;
    }
    if (file_hdr_sz < kFileHeaderSize) {
        fail(IssueCode::kFileHeaderTooSmall,
             std::numeric_limits<std::size_t>::max(), 0,
             "file_hdr_sz smaller than 28-byte base header");
        return result;
    }
    if (chunk_hdr_sz < kChunkHeaderSize) {
        fail(IssueCode::kChunkHeaderTooSmall,
             std::numeric_limits<std::size_t>::max(),
             static_cast<std::uint64_t>(file_hdr_sz),
             "chunk_hdr_sz smaller than 12-byte base chunk header");
        return result;
    }
    if (block_sz == 0u) {
        fail(IssueCode::kBlockSizeTooSmall,
             std::numeric_limits<std::size_t>::max(), 0,
             "block_sz must be non-zero");
        return result;
    }
    if ((block_sz & 0x3u) != 0u) {
        fail(IssueCode::kBlockSizeNotMultipleOf4,
             std::numeric_limits<std::size_t>::max(), 0,
             "block_sz must be a multiple of 4");
        return result;
    }
    if (total_blks == 0u) {
        emit.emit(IssueCode::kZeroTotalBlocks, false,
                  std::numeric_limits<std::size_t>::max(), 0,
                  "total_blks is zero; image declares no output blocks");
    }
    if (total_chunks == 0u) {
        emit.emit(IssueCode::kZeroChunkCount, false,
                  std::numeric_limits<std::size_t>::max(), 0,
                  "total_chunks is zero");
    }

    result.info.declared_image_size =
        static_cast<std::uint64_t>(file_hdr_sz);

    std::uint64_t cursor = static_cast<std::uint64_t>(file_hdr_sz);
    std::uint64_t blocks_seen = 0;
    std::uint32_t running_crc = 0;
    bool track_crc = options.verify_crc;

    auto ensure_io_buffer = [&](std::size_t bytes) {
        if (io_buffer.size() < bytes) {
            io_buffer.resize(bytes);
        }
        track_buffer(io_buffer.size() + pattern_buffer.size());
    };
    auto ensure_pattern_buffer = [&](std::size_t bytes) {
        if (pattern_buffer.size() < bytes) {
            pattern_buffer.resize(bytes);
        }
        track_buffer(io_buffer.size() + pattern_buffer.size());
    };

    for (std::uint32_t chunk_index = 0;
         chunk_index < total_chunks && !fatal; ++chunk_index) {
        if (!range_in_bounds(reader, cursor, chunk_hdr_sz)) {
            fail(IssueCode::kTruncatedChunkHeader, chunk_index, cursor,
                 "chunk header extends past end of image");
            break;
        }

        std::array<std::byte, kChunkHeaderSize> chunk_header{};
        if (!read_bounded(reader, cursor,
                          std::span<std::byte>(chunk_header)
                              .first(kChunkHeaderSize))) {
            fail(IssueCode::kTruncatedChunkHeader, chunk_index, cursor,
                 "unreadable chunk header");
            break;
        }

        const std::uint16_t chunk_type_raw =
            load_le16(chunk_header.data() + 0);
        const std::uint32_t chunk_sz = load_le32(chunk_header.data() + 4);
        const std::uint32_t total_sz = load_le32(chunk_header.data() + 8);

        const auto type = static_cast<ChunkType>(chunk_type_raw);
        const std::uint64_t payload_offset =
            cursor + static_cast<std::uint64_t>(chunk_hdr_sz);
        std::uint32_t expected_payload = 0;
        bool size_valid = true;

        switch (type) {
            case ChunkType::kRaw: {
                std::uint64_t need = 0;
                if (!mul_u64(static_cast<std::uint64_t>(total_sz),
                              static_cast<std::uint64_t>(block_sz), need)) {
                    fail(IssueCode::kBlockOffsetOverflow, chunk_index, cursor,
                         "RAW total_sz * block_sz overflows 64-bit offset");
                } else if (need >
                           std::numeric_limits<std::uint32_t>::max()) {
                    fail(IssueCode::kRawSizeMismatch, chunk_index, cursor,
                         "RAW payload size exceeds 32-bit chunk_sz range");
                } else {
                    expected_payload = static_cast<std::uint32_t>(need);
                    if (chunk_sz != expected_payload) {
                        size_valid = false;
                        fail(IssueCode::kRawSizeMismatch, chunk_index, cursor,
                             "RAW chunk_sz must equal total_sz * block_sz");
                    }
                }
                break;
            }
            case ChunkType::kFill: {
                if (total_sz == 0u) {
                    size_valid = false;
                    fail(IssueCode::kFillInvalidSize, chunk_index, cursor,
                         "FILL chunk must declare at least one block");
                }
                expected_payload = 4u;
                if (chunk_sz != expected_payload) {
                    size_valid = false;
                    fail(IssueCode::kFillSizeMismatch, chunk_index, cursor,
                         "FILL chunk_sz must be exactly the 4-byte fill value");
                }
                break;
            }
            case ChunkType::kDontCare: {
                expected_payload = 0u;
                if (chunk_sz != 0u) {
                    size_valid = false;
                    fail(IssueCode::kDontCareSizeMismatch, chunk_index, cursor,
                         "DONTCARE chunk_sz must be zero");
                }
                break;
            }
            case ChunkType::kCrc32: {
                if (total_sz != 0u) {
                    size_valid = false;
                    fail(IssueCode::kCrcSizeMismatch, chunk_index, cursor,
                         "CRC32 chunk total_sz must be zero output blocks");
                }
                expected_payload = kCrcDigestSize;
                if (chunk_sz != expected_payload) {
                    size_valid = false;
                    fail(IssueCode::kCrcDigestNotFourBytes, chunk_index, cursor,
                         "CRC32 chunk must carry exactly a 4-byte digest");
                }
                break;
            }
            default: {
                fail(IssueCode::kUnknownChunkType, chunk_index, cursor,
                     "unknown chunk type code");
                break;
            }
        }

        if (fatal) {
            break;
        }

        std::uint64_t next_cursor = 0;
        if (!add_u64(payload_offset, expected_payload, next_cursor) ||
            next_cursor > reader.size()) {
            fail(IssueCode::kPayloadOutOfBounds, chunk_index, cursor,
                 "declared chunk payload extends past end of image");
            break;
        }

        if (visitor) {
            visitor(ChunkRecord{type,
                                chunk_index,
                                chunk_sz,
                                total_sz,
                                cursor,
                                payload_offset,
                                blocks_seen,
                                expected_payload});
        }

        if (type == ChunkType::kRaw && track_crc && size_valid) {
            std::uint64_t remaining = expected_payload;
            std::uint64_t read_cursor = payload_offset;
            while (remaining > 0u && !fatal) {
                const std::uint32_t take = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(remaining, io_window));
                ensure_io_buffer(take);
                const auto dst = std::span<std::byte>(io_buffer).first(take);
                if (!read_bounded(reader, read_cursor, dst)) {
                    fail(IssueCode::kTruncatedImage, chunk_index,
                         read_cursor, "truncated RAW payload during CRC scan");
                    break;
                }
                running_crc =
                    crc32(running_crc,
                          std::span<const std::byte>(dst.data(), take));
                read_cursor += take;
                remaining -= take;
            }
        } else if (type == ChunkType::kFill && track_crc && size_valid) {
            std::array<std::byte, 4u> fill_word{};
            if (!read_bounded(reader, payload_offset,
                              std::span<std::byte>(fill_word))) {
                fail(IssueCode::kTruncatedImage, chunk_index, payload_offset,
                     "unreadable 4-byte FILL value");
                break;
            }
            std::uint64_t output_bytes = 0;
            if (!mul_u64(static_cast<std::uint64_t>(total_sz),
                         static_cast<std::uint64_t>(block_sz),
                         output_bytes)) {
                fail(IssueCode::kBlockOffsetOverflow, chunk_index, cursor,
                     "FILL total_sz * block_sz overflows 64-bit offset");
                break;
            }
            ensure_pattern_buffer(pattern_window);
            for (std::uint32_t off = 0; off < pattern_window; ++off) {
                pattern_buffer[off] = fill_word[off & 3u];
            }
            std::uint64_t remaining = output_bytes;
            while (remaining > 0u) {
                const std::uint32_t take = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(remaining, pattern_window));
                running_crc =
                    crc32(running_crc,
                          std::span<const std::byte>(pattern_buffer.data(),
                                                     take));
                remaining -= take;
            }
        } else if (type == ChunkType::kCrc32 && size_valid) {
            track_crc = true;
            result.crc_chunk_present = true;
            std::array<std::byte, kCrcDigestSize> digest_bytes{};
            if (!read_bounded(reader, payload_offset,
                              std::span<std::byte>(digest_bytes))) {
                fail(IssueCode::kTruncatedImage, chunk_index, payload_offset,
                     "unreadable 4-byte CRC32 digest");
                break;
            }
            const std::uint32_t expected = load_le32(digest_bytes.data());
            result.expected_crc32 = expected;
            if (running_crc != expected) {
                fail(IssueCode::kCrcMismatch, chunk_index, payload_offset,
                     "running CRC32 does not match CRC32 chunk digest");
                break;
            }
        }

        if (type != ChunkType::kCrc32) {
            std::uint64_t next_blocks = 0;
            if (!add_u64(blocks_seen, static_cast<std::uint64_t>(total_sz),
                         next_blocks)) {
                fail(IssueCode::kBlockOffsetOverflow, chunk_index, cursor,
                     "cumulative output block count overflows 64-bit counter");
                break;
            }
            blocks_seen = next_blocks;
        }

        cursor = next_cursor;
        ++result.chunks_seen;
    }

    if (!fatal && result.chunks_seen != total_chunks) {
        fail(IssueCode::kChunkCountMismatch, result.chunks_seen, cursor,
             "number of chunks found differs from file_hdr.total_chunks");
    }
    if (!fatal && blocks_seen != static_cast<std::uint64_t>(total_blks)) {
        fail(IssueCode::kTotalBlocksMismatch, result.chunks_seen, cursor,
             "cumulative DONTCARE/RAW/FILL blocks differ from total_blks");
    }
    if (!fatal && options.reject_trailing_bytes && cursor < reader.size()) {
        emit.emit(IssueCode::kTrailingBytes, true,
                  result.chunks_seen, cursor,
                  "unexpected trailing bytes after final chunk");
    }
    if (!fatal && result.crc_chunk_present && image_checksum != 0u &&
        image_checksum != result.expected_crc32) {
        fail(IssueCode::kCrcMismatch, result.chunks_seen,
             static_cast<std::uint64_t>(kFileHeaderSize),
             "file_hdr.image_checksum differs from CRC32 chunk digest");
    }

    result.blocks_seen = blocks_seen;
    result.bytes_consumed = cursor;
    result.computed_crc32 = running_crc;
    result.info.declared_image_size = cursor;
    return result;
}

}  // namespace sparse_verify

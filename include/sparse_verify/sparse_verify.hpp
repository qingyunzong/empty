// Android Sparse Image read-only verification library.
//
// The library parses and validates untrusted Android sparse images
// (magic 0xED26FF3A) in a single forward streaming pass.  It never writes to
// the image source, never performs an out-of-bounds read, keeps its bounded
// working set below the configured buffer budget, and holds no mutable global
// state, so independent verifications are safe to run concurrently.

#ifndef SPARSE_VERIFY_SPARSE_VERIFY_HPP
#define SPARSE_VERIFY_SPARSE_VERIFY_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sparse_verify {

// Android sparse image format constants.
inline constexpr std::uint32_t kSparseMagic = 0xED26FF3Au;
inline constexpr std::uint16_t kMajorVersion = 1u;
inline constexpr std::uint16_t kMinorVersion = 0u;
inline constexpr std::size_t kFileHeaderSize = 28u;
inline constexpr std::size_t kChunkHeaderSize = 12u;
inline constexpr std::size_t kCrcDigestSize = 4u;

// Chunk type codes stored in chunk_header::chunk_type.
enum class ChunkType : std::uint16_t {
    kRaw = 0xCAC1u,
    kFill = 0xCAC2u,
    kDontCare = 0xCAC3u,
    kCrc32 = 0xCAC4u,
};

// Every condition that can make an image invalid or suspicious gets a stable
// code so embedding gateways can map failures to precise reject reasons.
enum class IssueCode {
    kTruncatedImage,
    kBadMagic,
    kUnsupportedVersion,
    kFileHeaderTooSmall,
    kBlockSizeNotMultipleOf4,
    kBlockSizeTooSmall,
    kZeroTotalBlocks,
    kZeroChunkCount,
    kTruncatedChunkHeader,
    kChunkHeaderTooSmall,
    kUnknownChunkType,
    kRawSizeMismatch,
    kFillInvalidSize,
    kFillSizeMismatch,
    kDontCareSizeMismatch,
    kCrcSizeMismatch,
    kCrcDigestNotFourBytes,
    kPayloadOutOfBounds,
    kBlockOffsetOverflow,
    kTotalBlocksMismatch,
    kChunkCountMismatch,
    kCrcMismatch,
    kTrailingBytes,
    kIssueLimitReached,
};

struct Issue {
    IssueCode code;
    bool fatal;
    // Zero-based index of the offending chunk, or SIZE_MAX for file-header
    // and whole-image issues.
    std::size_t chunk_index;
    std::uint64_t file_offset;
    const char* message;
};

struct ChunkRecord {
    ChunkType type;
    std::size_t index;
    // Declared values, taken directly from the chunk header.
    std::uint32_t chunk_sz;   // payload size in bytes (on-disk)
    std::uint32_t total_sz;   // output size in blocks
    std::uint64_t file_offset;      // offset of the chunk header
    std::uint64_t payload_offset;   // offset of the payload, or the chunk
                                    // header end when there is no payload
    std::uint64_t output_block;     // first output block of this chunk
    std::uint32_t actual_payload_sz; // bytes the format rules require
};

struct VerifyOptions {
    // Recompute the running CRC32 over the reconstructed output and compare
    // it against the CRC32 chunk and, when present, file_hdr.image_checksum.
    bool verify_crc = false;
    // Reject bytes past the end of the final declared chunk.
    bool reject_trailing_bytes = true;
    // Maximum number of issues retained per verification.  Additional issues
    // are dropped and a single kIssueLimitReached marker is appended.
    std::size_t max_issues = 64u;
    // Maximum bytes the verifier is allowed to allocate for streaming I/O and
    // CRC pattern expansion.  The hard ceiling keeps the resident working set
    // below the 8 MiB gateway budget.
    std::uint32_t max_buffer_bytes = 4u * 1024u * 1024u;
};

struct SparseInfo {
    std::uint16_t major_version = 0;
    std::uint16_t minor_version = 0;
    std::uint16_t file_hdr_sz = 0;
    std::uint16_t chunk_hdr_sz = 0;
    std::uint32_t block_sz = 0;
    std::uint32_t total_blks = 0;
    std::uint32_t total_chunks = 0;
    std::uint32_t image_checksum = 0;
    std::uint64_t declared_image_size = 0;
};

struct VerifyResult {
    SparseInfo info;
    std::vector<Issue> issues;
    std::size_t chunks_seen = 0;
    std::uint64_t blocks_seen = 0;
    std::uint64_t bytes_consumed = 0;
    // Running CRC32 over the reconstructed output; zero unless verify_crc was
    // requested or a CRC32 chunk forced the verifier to track the digest.
    std::uint32_t computed_crc32 = 0;
    std::uint32_t expected_crc32 = 0;
    bool crc_chunk_present = false;
    std::size_t buffer_bytes_used = 0;

    [[nodiscard]] bool ok() const noexcept {
        for (const Issue& issue : issues) {
            if (issue.fatal) {
                return false;
            }
        }
        return true;
    }
    [[nodiscard]] bool has(IssueCode code) const noexcept {
        for (const Issue& issue : issues) {
            if (issue.code == code) {
                return true;
            }
        }
        return false;
    }
};

// Abstracts the image source.  A concrete reader only has to serve bounded
// random-access reads; the verifier itself scans strictly forward.
//
// Implementations must fill the full destination span or report failure by
// returning false.  read_at must never read beyond the image: the requested
// [offset, offset + size) range is always fully inside size().
class IReader {
public:
    virtual ~IReader() = default;
    [[nodiscard]] virtual std::uint64_t size() const = 0;
    [[nodiscard]] virtual bool read_at(std::uint64_t offset,
                                       std::span<std::byte> dst) = 0;
};

// Zero-copy reader over an immutable byte span.  The span must outlive the
// reader; no copy of the image is made.
class MemoryReader final : public IReader {
public:
    explicit MemoryReader(std::span<const std::byte> image) noexcept
        : image_(image) {}

    [[nodiscard]] std::uint64_t size() const override {
        return static_cast<std::uint64_t>(image_.size());
    }
    [[nodiscard]] bool read_at(std::uint64_t offset,
                               std::span<std::byte> dst) noexcept override;

private:
    std::span<const std::byte> image_;
};

// Streaming file reader backed by pread(); one open file per verification.
class FileReader final : public IReader {
public:
    explicit FileReader(const char* path);
    ~FileReader() override;

    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;
    FileReader(FileReader&&) = delete;
    FileReader& operator=(FileReader&&) = delete;

    [[nodiscard]] std::uint64_t size() const override;
    [[nodiscard]] bool read_at(std::uint64_t offset,
                               std::span<std::byte> dst) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Optional per-chunk callback, invoked in scan order after each chunk header
// has been parsed and cross-checked.
using ChunkVisitor = std::function<void(const ChunkRecord&)>;

// Main entry point: performs a single forward, read-only verification pass.
[[nodiscard]] VerifyResult verify(IReader& reader,
                                  const VerifyOptions& options = {},
                                  ChunkVisitor visitor = nullptr);

// Convenience overload for contiguous in-memory images.
[[nodiscard]] VerifyResult verify_bytes(std::span<const std::byte> image,
                                        const VerifyOptions& options = {},
                                        ChunkVisitor visitor = nullptr);

// zlib/PNG-compatible CRC32 (poly 0xEDB88320, init/final XOR 0xFFFFFFFF),
// exposed so embedding code can cross-check reconstructed payloads.
[[nodiscard]] std::uint32_t crc32(std::uint32_t crc,
                                  std::span<const std::byte> data) noexcept;

[[nodiscard]] std::string_view to_string(ChunkType type) noexcept;
[[nodiscard]] std::string_view to_string(IssueCode code) noexcept;

}  // namespace sparse_verify

#endif  // SPARSE_VERIFY_SPARSE_VERIFY_HPP

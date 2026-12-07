// udif.hpp - Embeddable Apple UDIF-style block mapping and ADC decode kernel.
//
// Pure C++17 standard library. The public API is noexcept and reports Status
// codes. The kernel operates on a user supplied read-only byte buffer and never
// takes ownership of it (the buffer must outlive the Image).
//
// All on-disk integers are big endian.
//
// koly trailer (last 512 bytes of the image):
//   off  size  field
//     0     4  signature, 'koly' (0x6B6F6C79)
//     4     4  version, must be 4
//     8     4  headerSize, must be 512
//    12     8  dataForkOffset (absolute)
//    20     8  dataForkLength
//    28     4  rsrcForkOffset (must be 0)
//    32     4  rsrcForkLength (must be 0)
//    36     4  segmentNumber
//    40     4  segmentCount
//    44     8  logical sector count (512 byte sectors)
//    52     8  mishOffset (absolute offset of the BLKX table)
//    60     8  mishLength
//    68     4  dataCrc32, CRC32 of the data fork
//    72     4  mishCrc32, CRC32 of the whole mish table
//    76   432  reserved, zero
//   508     4  trailerCrc32, CRC32 of trailer bytes [0,508)
//
// mish BLKX table:
//   header (32 bytes):
//     0     4  signature, 'mish' (0x6D697368)
//     4     4  version, must be 1
//     8     8  logical sector count (must match koly)
//    16     8  data fork anchor (must match koly); chunk compressed offsets
//              are relative to this anchor
//    24     4  chunkCount, number of non-terminator entries
//    28     4  reserved, zero
//   followed by chunkCount * 40 byte BLKXChunkEntry records and a final 4 byte
//   terminator (0xFFFFFFFF). mishLength == 32 + chunkCount*40 + 4.
//
// BLKXChunkEntry (40 bytes):
//     0     4  type
//     4     4  reserved, zero
//     8     8  first logical sector
//    16     8  sector count
//    24     8  compressed offset (relative to the data fork anchor)
//    32     8  compressed length
//
// Chunk types:
//   0x00000000 ZERO      logical range reads back as zero
//   0x00000001 RAW       uncompressed payload, length == sectorCount * 512
//   0x00000002 COMMENT   zero filled comment region, reads back as zero
//   0x80000004 ADC       ADC compressed payload, decompresses to sectors*512
//   0xFFFFFFFF terminator
//
// ADC wire format (big endian opcodes):
//   bit 7 set : literal run, count = (op & 0x7F) + 1 (1..128 bytes)
//   bit 6 set : long match, length = (op & 0x3F) + 4 (4..67), followed by a
//               16 bit big endian back-reference offset (1..65535)
//   otherwise : short match, length = ((op >> 3) & 0x07) + 3 (3..10),
//               bit 2 is reserved and must be zero, 10 bit cross-byte offset
//               = ((op & 0x03) << 8) | next byte (1..1024)
// Matches copy byte by byte so overlapping back-references (length > offset)
// expand as run length encoding. Offsets must reference already produced
// output and every operation must fit the advertised output size.

#ifndef UDIF_UDIF_HPP
#define UDIF_UDIF_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace udif {

constexpr uint32_t KOLY_SIGNATURE = 0x6B6F6C79u; // 'koly'
constexpr uint32_t MISH_SIGNATURE = 0x6D697368u; // 'mish'
constexpr uint32_t KOLY_VERSION = 4u;
constexpr uint32_t MISH_VERSION = 1u;
constexpr uint32_t KOLY_HEADER_SIZE = 512u;
constexpr uint32_t MISH_HEADER_SIZE = 32u;
constexpr uint32_t BLKX_ENTRY_SIZE = 40u;
constexpr uint32_t SECTOR_SIZE = 512u;

constexpr uint32_t CHUNK_ZERO = 0x00000000u;
constexpr uint32_t CHUNK_RAW = 0x00000001u;
constexpr uint32_t CHUNK_COMMENT = 0x00000002u;
constexpr uint32_t CHUNK_ADC = 0x80000004u;
constexpr uint32_t CHUNK_TERMINATOR = 0xFFFFFFFFu;

enum class Status {
    Ok = 0,
    Truncated,
    BadSignature,
    UnsupportedVersion,
    BadHeader,
    BadCrc,
    BadOffset,
    BadBlockTable,
    InvalidChunkType,
    OverlappingChunks,
    PayloadOutOfRange,
    MalformedAdc,
    OutOfRange,
    BufferError,
    InternalError
};

const char* statusName(Status s) noexcept;

// Abstract read-only random access byte source.
class IReadOnlyBuffer {
public:
    virtual ~IReadOnlyBuffer() = default;
    virtual uint64_t size() const noexcept = 0;
    virtual bool readAt(uint64_t offset, size_t size, void* dst) const noexcept = 0;
};

// Contiguous read-only buffer implementation.
class BufferView final : public IReadOnlyBuffer {
public:
    BufferView() noexcept = default;
    BufferView(const uint8_t* data, size_t size) noexcept : data_(data), size_(size) {}

    uint64_t size() const noexcept override { return size_; }

    const uint8_t* data() const noexcept { return data_; }

    bool readAt(uint64_t offset, size_t size, void* dst) const noexcept override {
        if (data_ == nullptr) {
            return size == 0;
        }
        if (offset > static_cast<uint64_t>(size_) ||
            size > size_ - static_cast<size_t>(offset)) {
            return false;
        }
        if (size != 0) {
            std::memcpy(dst, data_ + offset, size);
        }
        return true;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

// Standard CRC32 (IEEE/zlib polynomial, init and xor-out 0xFFFFFFFF).
uint32_t crc32(const uint8_t* data, size_t size) noexcept;
uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t size) noexcept;

// Decode one ADC stream into exactly expectedOutputSize bytes.
Status decodeAdc(const uint8_t* data, size_t size, size_t expectedOutputSize,
                 std::vector<uint8_t>& out, std::string* error = nullptr) noexcept;

struct Chunk {
    uint64_t startSector = 0;
    uint64_t sectorCount = 0;
    uint32_t type = 0;
    const uint8_t* payload = nullptr; // RAW: borrowed pointer into the source
    size_t payloadSize = 0;
    std::vector<uint8_t> storage;      // ADC: decompressed bytes
};

// Parsed, validated UDIF image. Move-only; the source buffer must stay alive.
class Image {
public:
    Image() = default;
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    Image(Image&&) noexcept = default;
    Image& operator=(Image&&) noexcept = default;

    uint64_t size() const noexcept { return totalSize_; }
    uint64_t sectorCount() const noexcept { return totalSectors_; }
    size_t chunkCount() const noexcept { return chunks_.size(); }
    const Chunk& chunk(size_t index) const noexcept { return chunks_[index]; }
    const std::string& lastError() const noexcept { return error_; }

    // Random access read. Zero size requests succeed; reads crossing chunk
    // boundaries and implicit zero gaps are stitched transparently.
    Status read(uint64_t offset, size_t size, void* dst) const noexcept;

private:
    friend Status openImage(const IReadOnlyBuffer& buffer, Image& image) noexcept;

    std::vector<Chunk> chunks_;
    uint64_t totalSectors_ = 0;
    uint64_t totalSize_ = 0;
    std::string error_;
};

// Parse and validate an image fully (all ADC blocks are eagerly decoded).
Status openImage(const IReadOnlyBuffer& buffer, Image& image) noexcept;

namespace detail {

inline bool addChecked(uint64_t a, uint64_t b, uint64_t& result) noexcept {
    if (a > UINT64_MAX - b) {
        return false;
    }
    result = a + b;
    return true;
}

inline bool mulChecked(uint64_t a, uint64_t b, uint64_t& result) noexcept {
    if (b != 0 && a > UINT64_MAX / b) {
        return false;
    }
    result = a * b;
    return true;
}

inline uint16_t be16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) |
                                 static_cast<uint16_t>(p[1]));
}

inline uint32_t be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline uint64_t be64(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(be32(p)) << 32) |
           static_cast<uint64_t>(be32(p + 4));
}

} // namespace detail

} // namespace udif

#endif // UDIF_UDIF_HPP

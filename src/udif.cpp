#include "udif/udif.hpp"

#include <algorithm>
#include <array>

namespace udif {

using detail::addChecked;
using detail::be16;
using detail::be32;
using detail::be64;
using detail::mulChecked;

namespace {

constexpr uint32_t CRC_POLY = 0xEDB88320u;

const std::array<uint32_t, 256>& crcTable() noexcept {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (CRC_POLY ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    return table;
}

void setError(std::string* error, const std::string& message) {
    if (error != nullptr) {
        *error = message;
    }
}

struct Koly {
    uint64_t dataOffset;
    uint64_t dataLength;
    uint64_t sectors;
    uint64_t mishOffset;
    uint64_t mishLength;
    uint32_t dataCrc;
    uint32_t mishCrc;
    uint32_t trailerCrc;
};

struct Entry {
    uint32_t type;
    uint64_t startSector;
    uint64_t sectorCount;
    uint64_t compressedOffset;
    uint64_t compressedLength;
};

bool readBuffer(const IReadOnlyBuffer& buffer, uint64_t offset, size_t size,
                std::vector<uint8_t>& scratch, std::string* error,
                const char* what) {
    uint64_t end;
    if (!addChecked(offset, static_cast<uint64_t>(size), end) ||
        end > buffer.size()) {
        setError(error, std::string("region out of image: ") + what);
        return false;
    }
    scratch.resize(size);
    if (!buffer.readAt(offset, size, scratch.data())) {
        setError(error, std::string("buffer read failed: ") + what);
        return false;
    }
    return true;
}

Status crcRegion(const IReadOnlyBuffer& buffer, uint64_t offset, uint64_t length,
                 uint32_t expected, std::string* error, const char* what) {
    constexpr size_t blockSize = 64u * 1024u;
    std::vector<uint8_t> block;
    uint32_t crc = 0;
    uint64_t done = 0;
    while (done < length) {
        size_t n = static_cast<size_t>(std::min<uint64_t>(blockSize, length - done));
        if (!readBuffer(buffer, offset + done, n, block, error, what)) {
            return Status::BufferError;
        }
        crc = crc32Update(crc, block.data(), block.size());
        done += n;
    }
    if (crc != expected) {
        setError(error, std::string("CRC32 mismatch: ") + what);
        return Status::BadCrc;
    }
    return Status::Ok;
}

} // namespace

const char* statusName(Status s) noexcept {
    switch (s) {
    case Status::Ok: return "Ok";
    case Status::Truncated: return "Truncated";
    case Status::BadSignature: return "BadSignature";
    case Status::UnsupportedVersion: return "UnsupportedVersion";
    case Status::BadHeader: return "BadHeader";
    case Status::BadCrc: return "BadCrc";
    case Status::BadOffset: return "BadOffset";
    case Status::BadBlockTable: return "BadBlockTable";
    case Status::InvalidChunkType: return "InvalidChunkType";
    case Status::OverlappingChunks: return "OverlappingChunks";
    case Status::PayloadOutOfRange: return "PayloadOutOfRange";
    case Status::MalformedAdc: return "MalformedAdc";
    case Status::OutOfRange: return "OutOfRange";
    case Status::BufferError: return "BufferError";
    case Status::InternalError: return "InternalError";
    }
    return "Unknown";
}

uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t size) noexcept {
    const auto& table = crcTable();
    crc = ~crc;
    for (size_t i = 0; i < size; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return ~crc;
}

uint32_t crc32(const uint8_t* data, size_t size) noexcept {
    return crc32Update(0, data, size);
}

Status decodeAdc(const uint8_t* data, size_t size, size_t expectedOutputSize,
                 std::vector<uint8_t>& out, std::string* error) noexcept {
    out.clear();
    out.reserve(expectedOutputSize);

    size_t in = 0;
    while (in < size) {
        const uint8_t op = data[in++];

        if (op & 0x80u) {
            const size_t count = static_cast<size_t>(op & 0x7Fu) + 1u;
            if (in + count > size) {
                setError(error, "ADC literal payload overruns input");
                return Status::MalformedAdc;
            }
            if (out.size() + count > expectedOutputSize) {
                setError(error, "ADC literal overruns output");
                return Status::MalformedAdc;
            }
            out.insert(out.end(), data + in, data + in + count);
            in += count;
        } else if (op & 0x40u) {
            const size_t length = static_cast<size_t>(op & 0x3Fu) + 4u;
            if (in + 2 > size) {
                setError(error, "ADC long match offset truncated");
                return Status::MalformedAdc;
            }
            const size_t offset = be16(data + in);
            in += 2;
            if (offset == 0 || offset > out.size()) {
                setError(error, "ADC long match back-reference out of range");
                return Status::MalformedAdc;
            }
            if (out.size() + length > expectedOutputSize) {
                setError(error, "ADC long match overruns output");
                return Status::MalformedAdc;
            }
            for (size_t i = 0; i < length; ++i) {
                out.push_back(out[out.size() - offset]);
            }
        } else {
            if (op & 0x04u) {
                setError(error, "ADC short match reserved bit set");
                return Status::MalformedAdc;
            }
            const size_t length = static_cast<size_t>((op >> 3) & 0x07u) + 3u;
            if (in >= size) {
                setError(error, "ADC short match offset truncated");
                return Status::MalformedAdc;
            }
            const size_t offset =
                (static_cast<size_t>(op & 0x03u) << 8) | static_cast<size_t>(data[in++]);
            if (offset == 0 || offset > out.size()) {
                setError(error, "ADC short match back-reference out of range");
                return Status::MalformedAdc;
            }
            if (out.size() + length > expectedOutputSize) {
                setError(error, "ADC short match overruns output");
                return Status::MalformedAdc;
            }
            for (size_t i = 0; i < length; ++i) {
                out.push_back(out[out.size() - offset]);
            }
        }
    }

    if (out.size() != expectedOutputSize) {
        setError(error, "ADC output size mismatch");
        return Status::MalformedAdc;
    }
    return Status::Ok;
}

Status openImage(const IReadOnlyBuffer& buffer, Image& image) noexcept {
    image = Image{};
    std::string* error = &image.error_;

    const uint64_t fileSize = buffer.size();
    if (fileSize < KOLY_HEADER_SIZE) {
        setError(error, "image too small for koly trailer");
        return Status::Truncated;
    }

    std::vector<uint8_t> trailer;
    if (!readBuffer(buffer, fileSize - KOLY_HEADER_SIZE, KOLY_HEADER_SIZE,
                    trailer, error, "koly trailer")) {
        return Status::Truncated;
    }

    if (be32(trailer.data()) != KOLY_SIGNATURE) {
        setError(error, "bad koly signature");
        return Status::BadSignature;
    }
    if (be32(trailer.data() + 4) != KOLY_VERSION) {
        setError(error, "unsupported koly version");
        return Status::UnsupportedVersion;
    }
    if (be32(trailer.data() + 8) != KOLY_HEADER_SIZE) {
        setError(error, "bad koly header size");
        return Status::BadHeader;
    }

    Koly koly;
    koly.dataOffset = be64(trailer.data() + 12);
    koly.dataLength = be64(trailer.data() + 20);
    const uint32_t rsrcOffset = be32(trailer.data() + 28);
    const uint32_t rsrcLength = be32(trailer.data() + 32);
    koly.sectors = be64(trailer.data() + 44);
    koly.mishOffset = be64(trailer.data() + 52);
    koly.mishLength = be64(trailer.data() + 60);
    koly.dataCrc = be32(trailer.data() + 68);
    koly.mishCrc = be32(trailer.data() + 72);
    koly.trailerCrc = be32(trailer.data() + 508);

    if (rsrcOffset != 0 || rsrcLength != 0) {
        setError(error, "resource fork must be empty for mish layout");
        return Status::BadHeader;
    }

    uint64_t dataEnd;
    if (!addChecked(koly.dataOffset, koly.dataLength, dataEnd)) {
        setError(error, "data fork range overflow");
        return Status::BadOffset;
    }
    uint64_t mishEnd;
    if (!addChecked(koly.mishOffset, koly.mishLength, mishEnd)) {
        setError(error, "mish range overflow");
        return Status::BadOffset;
    }
    const uint64_t trailerStart = fileSize - KOLY_HEADER_SIZE;
    const bool dataInRange =
        koly.dataOffset <= trailerStart && dataEnd <= trailerStart;
    const bool mishInRange =
        koly.mishOffset <= trailerStart && mishEnd <= trailerStart;
    const bool noOverlap =
        koly.mishOffset >= dataEnd ||
        (koly.dataLength == 0 && koly.mishOffset == koly.dataOffset);
    if (!dataInRange || !mishInRange || !noOverlap) {
        setError(error, "data fork, mish and trailer overlap or exceed image");
        return Status::BadOffset;
    }

    if (crc32(trailer.data(), 508) != koly.trailerCrc) {
        setError(error, "koly trailer CRC32 mismatch");
        return Status::BadCrc;
    }
    if (koly.dataLength != 0) {
        Status s = crcRegion(buffer, koly.dataOffset, koly.dataLength,
                             koly.dataCrc, error, "data fork");
        if (s != Status::Ok) return s;
    } else if (koly.dataCrc != 0) {
        setError(error, "empty data fork must carry zero CRC");
        return Status::BadCrc;
    }

    std::vector<uint8_t> mish;
    if (!readBuffer(buffer, koly.mishOffset, static_cast<size_t>(koly.mishLength),
                    mish, error, "mish table")) {
        return Status::BadOffset;
    }
    if (crc32(mish.data(), mish.size()) != koly.mishCrc) {
        setError(error, "mish table CRC32 mismatch");
        return Status::BadCrc;
    }

    if (mish.size() < MISH_HEADER_SIZE || be32(mish.data()) != MISH_SIGNATURE) {
        setError(error, "bad mish signature");
        return Status::BadSignature;
    }
    if (be32(mish.data() + 4) != MISH_VERSION) {
        setError(error, "unsupported mish version");
        return Status::UnsupportedVersion;
    }
    if (be64(mish.data() + 8) != koly.sectors) {
        setError(error, "mish sector count disagrees with koly");
        return Status::BadBlockTable;
    }
    if (be64(mish.data() + 16) != koly.dataOffset) {
        setError(error, "mish data fork anchor disagrees with koly");
        return Status::BadBlockTable;
    }
    const uint32_t chunkCount = be32(mish.data() + 24);
    if (be32(mish.data() + 28) != 0) {
        setError(error, "mish reserved field must be zero");
        return Status::BadBlockTable;
    }
    const uint64_t expectedMishSize =
        static_cast<uint64_t>(MISH_HEADER_SIZE) +
        static_cast<uint64_t>(chunkCount) * BLKX_ENTRY_SIZE + 4u;
    if (expectedMishSize != koly.mishLength) {
        setError(error, "mish length does not match entry count");
        return Status::BadBlockTable;
    }

    std::vector<Entry> entries;
    entries.reserve(chunkCount);
    for (uint32_t i = 0; i < chunkCount; ++i) {
        const uint8_t* p = mish.data() + MISH_HEADER_SIZE +
                           static_cast<size_t>(i) * BLKX_ENTRY_SIZE;
        Entry e;
        e.type = be32(p);
        if (be32(p + 4) != 0) {
            setError(error, "chunk reserved field must be zero");
            return Status::BadBlockTable;
        }
        e.startSector = be64(p + 8);
        e.sectorCount = be64(p + 16);
        e.compressedOffset = be64(p + 24);
        e.compressedLength = be64(p + 32);
        entries.push_back(e);
    }
    if (be32(mish.data() + MISH_HEADER_SIZE +
             static_cast<size_t>(chunkCount) * BLKX_ENTRY_SIZE) !=
        CHUNK_TERMINATOR) {
        setError(error, "missing BLKX terminator");
        return Status::BadBlockTable;
    }

    const BufferView* contiguous = dynamic_cast<const BufferView*>(&buffer);
    const uint8_t* base = contiguous != nullptr ? contiguous->data() : nullptr;

    uint64_t lastEnd = 0;
    uint64_t maxSector = 0;
    std::vector<Chunk> chunks;
    chunks.reserve(entries.size());

    for (const Entry& e : entries) {
        if (e.type != CHUNK_ZERO && e.type != CHUNK_RAW &&
            e.type != CHUNK_COMMENT && e.type != CHUNK_ADC) {
            setError(error, "unknown BLKX chunk type");
            return Status::InvalidChunkType;
        }
        if (e.sectorCount == 0) {
            setError(error, "zero length BLKX chunk");
            return Status::BadBlockTable;
        }
        if (e.startSector < lastEnd) {
            setError(error, "BLKX chunks overlap or are not monotonic");
            return Status::OverlappingChunks;
        }
        uint64_t endSector;
        if (!addChecked(e.startSector, e.sectorCount, endSector)) {
            setError(error, "sector range overflow");
            return Status::BadBlockTable;
        }
        lastEnd = endSector;
        if (endSector > maxSector) {
            maxSector = endSector;
        }

        uint64_t bytes;
        if (!mulChecked(e.sectorCount, SECTOR_SIZE, bytes)) {
            setError(error, "sector byte size overflow");
            return Status::BadBlockTable;
        }

        Chunk chunk;
        chunk.startSector = e.startSector;
        chunk.sectorCount = e.sectorCount;
        chunk.type = e.type;

        if (e.type == CHUNK_RAW || e.type == CHUNK_ADC) {
            if (e.compressedLength == 0) {
                setError(error, "payload chunk must have non-empty payload");
                return Status::PayloadOutOfRange;
            }
            uint64_t payloadEnd;
            if (!addChecked(e.compressedOffset, e.compressedLength, payloadEnd) ||
                payloadEnd > koly.dataLength) {
                setError(error, "chunk payload escapes data fork");
                return Status::PayloadOutOfRange;
            }
            uint64_t absolute;
            if (!addChecked(koly.dataOffset, e.compressedOffset, absolute) ||
                absolute + e.compressedLength > dataEnd) {
                setError(error, "chunk payload absolute range invalid");
                return Status::PayloadOutOfRange;
            }
            if (base == nullptr) {
                setError(error, "payload chunks require a contiguous source buffer");
                return Status::BufferError;
            }
            chunk.payload = base + absolute;
            chunk.payloadSize = static_cast<size_t>(e.compressedLength);

            if (e.type == CHUNK_RAW) {
                if (static_cast<uint64_t>(chunk.payloadSize) != bytes) {
                    setError(error, "RAW chunk length must equal sector bytes");
                    return Status::BadBlockTable;
                }
            } else {
                Status s = decodeAdc(chunk.payload, chunk.payloadSize,
                                     static_cast<size_t>(bytes), chunk.storage,
                                     error);
                if (s != Status::Ok) {
                    return s;
                }
            }
        } else if (e.compressedOffset != 0 || e.compressedLength != 0) {
            setError(error, "zero/comment chunk must carry no payload");
            return Status::BadBlockTable;
        }

        chunks.push_back(std::move(chunk));
    }

    if (maxSector != koly.sectors) {
        setError(error, "declared sectors do not match chunk coverage");
        return Status::BadBlockTable;
    }

    image.chunks_ = std::move(chunks);
    image.totalSectors_ = koly.sectors;
    if (!mulChecked(koly.sectors, SECTOR_SIZE, image.totalSize_)) {
        setError(error, "image size overflow");
        return Status::BadHeader;
    }
    image.error_.clear();
    return Status::Ok;
}

Status Image::read(uint64_t offset, size_t size, void* dst) const noexcept {
    if (size == 0) {
        return Status::Ok;
    }
    uint64_t end;
    if (!addChecked(offset, static_cast<uint64_t>(size), end) || end > totalSize_) {
        return Status::OutOfRange;
    }

    auto* out = static_cast<uint8_t*>(dst);
    uint64_t cursor = offset;
    size_t remaining = size;

    while (remaining > 0) {
        const uint64_t cursorSector = cursor / SECTOR_SIZE;
        const uint64_t inSector = cursor % SECTOR_SIZE;

        auto it = std::upper_bound(
            chunks_.begin(), chunks_.end(), cursorSector,
            [](uint64_t sector, const Chunk& c) {
                return sector < c.startSector;
            });

        const Chunk* chunk = nullptr;
        if (it != chunks_.begin()) {
            const Chunk& candidate = *(it - 1);
            if (cursorSector < candidate.startSector + candidate.sectorCount) {
                chunk = &candidate;
            }
        }

        uint64_t regionEndSector;
        if (chunk != nullptr) {
            regionEndSector = chunk->startSector + chunk->sectorCount;
        } else if (it == chunks_.end()) {
            regionEndSector = totalSectors_;
        } else {
            regionEndSector = it->startSector;
        }

        uint64_t regionEndByte;
        if (!mulChecked(regionEndSector, SECTOR_SIZE, regionEndByte)) {
            return Status::InternalError;
        }
        const size_t chunkBytes = static_cast<size_t>(
            std::min<uint64_t>(remaining, regionEndByte - cursor));

        if (chunk == nullptr || chunk->type == CHUNK_ZERO ||
            chunk->type == CHUNK_COMMENT) {
            std::memset(out, 0, chunkBytes);
        } else {
            const uint8_t* block = chunk->type == CHUNK_ADC
                                       ? chunk->storage.data()
                                       : chunk->payload;
            const uint64_t blockOffset =
                (cursorSector - chunk->startSector) * SECTOR_SIZE + inSector;
            std::memcpy(out, block + blockOffset, chunkBytes);
        }

        out += chunkBytes;
        cursor += chunkBytes;
        remaining -= chunkBytes;
    }

    return Status::Ok;
}

} // namespace udif

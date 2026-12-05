#include "lto_archive/index_codec.hpp"

#include <exception>
#include <limits>
#include <utility>

namespace lto_archive {

Bytes encodeIndex(const IndexRecord& record) {
    WireWriter writer;
    writer.writeU32(kIndexMagic);
    writer.writeU16(kWireFormatVersion);
    writer.writeU16(static_cast<std::uint16_t>(kIndexFixedHeaderSize));
    writer.writeU64(record.generation);
    writer.writeU64(record.self_pointer);
    writer.writeU64(record.backpointer);
    writer.writeU64(0); // total wire length, patched after encoding
    writer.writeU32(static_cast<std::uint32_t>(record.files.size()));
    writer.writeU32(0);  // CRC, patched after encoding

    for (const FileEntry& file : record.files) {
        writer.writeU64(file.file_id);
        writer.writeString(file.name);
        writer.writeU64(file.size);
        writer.writeU64(file.created_generation);
        writer.writeU64(file.updated_generation);
        writer.writeU32(static_cast<std::uint32_t>(file.extents.size()));
        for (const Extent& extent : file.extents) {
            writer.writeU64(extent.file_offset);
            writer.writeU64(extent.start_block);
            writer.writeU32(extent.byte_offset);
            writer.writeU64(extent.byte_count);
        }
    }

    Bytes wire = writer.release();
    writeU64At(wire, kIndexLengthOffset, static_cast<std::uint64_t>(wire.size()));
    const std::uint32_t crc = crc32Checksum(wire.data(), wire.size());
    writeU32At(wire, kIndexCrcOffset, crc);
    return wire;
}

IndexRecord decodeIndex(const Bytes& wire) {
    if (wire.size() < kIndexFixedHeaderSize) {
        throw FormatError("index block is shorter than its fixed header");
    }
    if (readU32At(wire, 0) != kIndexMagic) {
        throw FormatError("index block has an invalid magic");
    }
    if (readU16At(wire, 4) != kWireFormatVersion) {
        throw FormatError("unsupported index wire format version");
    }
    if (readU16At(wire, 6) != static_cast<std::uint16_t>(kIndexFixedHeaderSize)) {
        throw FormatError("index fixed header size mismatch");
    }

    const std::uint64_t wireLength = readU64At(wire, kIndexLengthOffset);
    if (wireLength != static_cast<std::uint64_t>(wire.size())) {
        throw FormatError("index wire length does not match encoded length");
    }

    const std::uint32_t storedCrc = readU32At(wire, kIndexCrcOffset);
    Bytes verified = wire;
    writeU32At(verified, kIndexCrcOffset, 0);
    if (crc32Checksum(verified.data(), verified.size()) != storedCrc) {
        throw CorruptIndexError("index block CRC mismatch");
    }

    WireReader reader(wire);
    if (reader.readU32() != kIndexMagic) {
        throw FormatError("index magic changed while decoding");
    }
    IndexRecord record;
    record.format_version = reader.readU16();
    const std::uint16_t headerSize = reader.readU16();
    if (headerSize != static_cast<std::uint16_t>(kIndexFixedHeaderSize)) {
        throw FormatError("invalid index header size");
    }
    record.generation = reader.readU64();
    record.self_pointer = reader.readU64();
    record.backpointer = reader.readU64();
    const std::uint64_t declaredLength = reader.readU64();
    if (declaredLength != static_cast<std::uint64_t>(wire.size())) {
        throw FormatError("index length mismatch");
    }
    const std::uint32_t fileCount = reader.readU32();
    reader.readU32(); // CRC was verified before structural decoding

    record.files.reserve(static_cast<std::size_t>(fileCount));
    for (std::uint32_t fileIndex = 0; fileIndex < fileCount; ++fileIndex) {
        FileEntry file;
        file.file_id = reader.readU64();
        file.name = reader.readString();
        file.size = reader.readU64();
        file.created_generation = reader.readU64();
        file.updated_generation = reader.readU64();
        const std::uint32_t extentCount = reader.readU32();
        file.extents.reserve(static_cast<std::size_t>(extentCount));
        for (std::uint32_t extentIndex = 0; extentIndex < extentCount; ++extentIndex) {
            Extent extent;
            extent.file_offset = reader.readU64();
            extent.start_block = reader.readU64();
            extent.byte_offset = reader.readU32();
            extent.byte_count = reader.readU64();
            file.extents.push_back(extent);
        }
        record.files.push_back(std::move(file));
    }

    if (!reader.atEnd()) {
        throw FormatError("index block contains trailing undecoded bytes");
    }
    if (record.generation == 0) {
        throw FormatError("index generation must be strictly positive");
    }
    return record;
}

std::optional<ScannedIndex> readIndexAt(const IBlockStore& store,
                                       std::uint64_t blockPosition) {
    try {
        const std::uint32_t blockSize = store.blockSize();
        if (blockPosition >= store.blockCount()) {
            return std::nullopt;
        }

        const Bytes firstBlock = store.readBlock(blockPosition);
        if (firstBlock.size() < kIndexFixedHeaderSize) {
            return std::nullopt;
        }
        if (readU32At(firstBlock, 0) != kIndexMagic) {
            return std::nullopt;
        }

        const std::uint64_t wireLength = readU64At(firstBlock, kIndexLengthOffset);
        const std::uint64_t blockSize64 = static_cast<std::uint64_t>(blockSize);
        if (wireLength < kIndexFixedHeaderSize ||
            wireLength > std::numeric_limits<std::uint64_t>::max() - (blockSize64 - 1)) {
            return std::nullopt;
        }
        const std::uint64_t blockSpan =
            (wireLength + blockSize64 - 1) / blockSize64;
        if (blockSpan == 0 || blockPosition > store.blockCount() ||
            blockSpan > store.blockCount() - blockPosition) {
            return std::nullopt;
        }

        Bytes wire = readContiguousBlocks(store, blockPosition, 0, wireLength);
        IndexRecord record = decodeIndex(wire);
        return ScannedIndex{std::move(record), blockSpan};
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::vector<ScannedIndex> scanDataIndexes(const TapePartition& data) {
    std::vector<ScannedIndex> indexes;
    std::uint64_t position = 0;
    while (position < data.blockCount()) {
        std::optional<ScannedIndex> found = readIndexAt(data.store(), position);
        if (found.has_value() && found->record.self_pointer == position) {
            const std::uint64_t span = found->block_span;
            indexes.push_back(std::move(*found));
            position += span;
        } else {
            ++position;
        }
    }
    return indexes;
}

} // namespace lto_archive

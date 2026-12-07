#include "wafl/wafl_engine.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <optional>
#include <unordered_set>

namespace wafl {

namespace {

constexpr uint32_t kFormatVersion = 1;
constexpr uint64_t kInvalidBlock = std::numeric_limits<uint64_t>::max();

constexpr size_t kSuperMagicOffset = 0;
constexpr size_t kSuperVersionOffset = 8;
constexpr size_t kSuperBlockSizeOffset = 12;
constexpr size_t kSuperBlockCountOffset = 16;
constexpr size_t kSuperSequenceOffset = 24;
constexpr size_t kSuperActiveRootOffset = 32;
constexpr size_t kSuperMaxFilesOffset = 40;
constexpr size_t kSuperSnapshotRootOffset = 48;
constexpr size_t kSuperSnapshotSequenceOffset = kSuperSnapshotRootOffset + 31 * sizeof(uint64_t);
constexpr size_t kSuperSummaryCrcOffset = kSuperSnapshotSequenceOffset + 31 * sizeof(uint64_t);
constexpr size_t kSuperBitmapCrcOffset = kSuperSummaryCrcOffset + sizeof(uint64_t);
constexpr size_t kSuperCrcOffset = kSuperBitmapCrcOffset + sizeof(uint64_t);
constexpr size_t kSuperFixedSize = kSuperCrcOffset + sizeof(uint64_t);

constexpr size_t kRootMagicOffset = 0;
constexpr size_t kRootVersionOffset = 8;
constexpr size_t kRootFileCountOffset = 12;
constexpr size_t kRootGenerationOffset = 16;
constexpr size_t kRootRecordOffset = 24;
constexpr size_t kRootRecordSize = 32;

constexpr uint64_t makeMagic(const char* text) {
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(static_cast<unsigned char>(text[i])) << (8 * i);
    }
    return value;
}

constexpr uint64_t kSuperMagic = makeMagic("WAFLSB01");
constexpr uint64_t kRootMagic = makeMagic("WAFLROOT");

void writeU32(uint8_t* destination, uint32_t value) {
    destination[0] = static_cast<uint8_t>(value);
    destination[1] = static_cast<uint8_t>(value >> 8);
    destination[2] = static_cast<uint8_t>(value >> 16);
    destination[3] = static_cast<uint8_t>(value >> 24);
}

uint32_t readU32(const uint8_t* source) {
    return static_cast<uint32_t>(source[0]) |
           (static_cast<uint32_t>(source[1]) << 8) |
           (static_cast<uint32_t>(source[2]) << 16) |
           (static_cast<uint32_t>(source[3]) << 24);
}

void writeU64(uint8_t* destination, uint64_t value) {
    for (size_t i = 0; i < 8; ++i) {
        destination[i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

uint64_t readU64(const uint8_t* source) {
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(source[i]) << (8 * i);
    }
    return value;
}

uint64_t fnv1a64(const uint8_t* data, size_t size) {
    constexpr uint64_t kOffsetBasis = 1469598103934665603ULL;
    constexpr uint64_t kPrime = 1099511628211ULL;
    uint64_t hash = kOffsetBasis;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= kPrime;
    }
    return hash;
}

uint64_t fnv1a64(const std::vector<uint8_t>& data) {
    return fnv1a64(data.data(), data.size());
}

struct Geometry {
    uint32_t blockSize = 0;
    uint64_t blockCount = 0;
    uint32_t pointersPerBlock = 0;
    uint32_t summaryBlocks = 0;
    uint32_t bitmapBlocks = 0;
    uint64_t bankStride = 0;
    std::array<uint64_t, 2> superBlock{};
    std::array<uint64_t, 2> summaryBase{};
    std::array<uint64_t, 2> bitmapBase{};
    uint64_t dataStart = 0;
};

Geometry makeGeometry(uint32_t blockSize, uint64_t blockCount) {
    if (blockSize < kSuperFixedSize || blockSize % 8 != 0) {
        throw EngineError("block size must be at least 568 bytes and divisible by 8");
    }
    if (blockCount < 256 || blockCount > std::numeric_limits<uint64_t>::max() / 4) {
        throw EngineError("invalid block count");
    }

    const uint64_t summaryBytes = blockCount * sizeof(uint32_t);
    const uint64_t bitmapBytes = (blockCount + 7) / 8;
    const uint64_t summaryBlocks = (summaryBytes + blockSize - 1) / blockSize;
    const uint64_t bitmapBlocks = (bitmapBytes + blockSize - 1) / blockSize;
    if (summaryBlocks > std::numeric_limits<uint32_t>::max() ||
        bitmapBlocks > std::numeric_limits<uint32_t>::max()) {
        throw EngineError("metadata geometry is too large");
    }

    Geometry geometry;
    geometry.blockSize = blockSize;
    geometry.blockCount = blockCount;
    geometry.pointersPerBlock = blockSize / sizeof(uint64_t);
    geometry.summaryBlocks = static_cast<uint32_t>(summaryBlocks);
    geometry.bitmapBlocks = static_cast<uint32_t>(bitmapBlocks);
    geometry.bankStride = 1 + geometry.summaryBlocks + geometry.bitmapBlocks;

    geometry.superBlock[0] = 0;
    geometry.summaryBase[0] = 1;
    geometry.bitmapBase[0] = 1 + geometry.summaryBlocks;

    geometry.superBlock[1] = geometry.bankStride;
    geometry.summaryBase[1] = geometry.bankStride + 1;
    geometry.bitmapBase[1] = geometry.bankStride + 1 + geometry.summaryBlocks;

    geometry.dataStart = 2 * geometry.bankStride;
    if (blockCount <= geometry.dataStart + 128) {
        throw EngineError("block device is too small for metadata and usable blocks");
    }
    return geometry;
}

class FreeBitmap {
public:
    explicit FreeBitmap(uint64_t blockCount)
        : blockCount_(blockCount), bits_((blockCount + 7) / 8, 0) {}

    bool isFree(uint64_t blockId) const {
        if (blockId >= blockCount_) {
            return false;
        }
        return (bits_[blockId >> 3] & (uint8_t{1} << (blockId & 7))) != 0;
    }

    void setFree(uint64_t blockId) {
        bits_[blockId >> 3] |= static_cast<uint8_t>(1u << (blockId & 7));
    }

    void setAllocated(uint64_t blockId) {
        bits_[blockId >> 3] &= static_cast<uint8_t>(~(1u << (blockId & 7)));
    }

    uint64_t allocate() {
        for (size_t byteIndex = 0; byteIndex < bits_.size(); ++byteIndex) {
            const uint8_t byte = bits_[byteIndex];
            if (byte == 0) {
                continue;
            }
            const int bit = __builtin_ctz(static_cast<unsigned>(byte));
            const uint64_t blockId = static_cast<uint64_t>(byteIndex) * 8 + static_cast<uint64_t>(bit);
            if (blockId >= blockCount_) {
                return kInvalidBlock;
            }
            bits_[byteIndex] &= static_cast<uint8_t>(byte & (byte - 1));
            return blockId;
        }
        return kInvalidBlock;
    }

    uint64_t popcount() const {
        uint64_t result = 0;
        for (uint8_t byte : bits_) {
            result += static_cast<uint64_t>(__builtin_popcount(static_cast<unsigned>(byte)));
        }
        return result;
    }

    const std::vector<uint8_t>& bytes() const noexcept {
        return bits_;
    }

    std::vector<uint8_t>& mutableBytes() noexcept {
        return bits_;
    }

private:
    uint64_t blockCount_;
    std::vector<uint8_t> bits_;
};

struct SuperblockImage {
    uint32_t blockSize = 0;
    uint64_t blockCount = 0;
    uint64_t sequence = 0;
    uint64_t activeRoot = 0;
    uint32_t maxFiles = 0;
    std::array<uint64_t, kMaxSnapshotSlots> snapshotRoot{};
    std::array<uint64_t, kMaxSnapshotSlots> snapshotSequence{};
    uint64_t summaryCrc = 0;
    uint64_t bitmapCrc = 0;
};

std::vector<uint8_t> encodeSuperblock(const SuperblockImage& image, uint32_t blockSize) {
    if (blockSize < kSuperFixedSize) {
        throw EngineError("superblock does not fit in configured block size");
    }
    std::vector<uint8_t> block(blockSize, 0);
    writeU64(block.data() + kSuperMagicOffset, kSuperMagic);
    writeU32(block.data() + kSuperVersionOffset, kFormatVersion);
    writeU32(block.data() + kSuperBlockSizeOffset, image.blockSize);
    writeU64(block.data() + kSuperBlockCountOffset, image.blockCount);
    writeU64(block.data() + kSuperSequenceOffset, image.sequence);
    writeU64(block.data() + kSuperActiveRootOffset, image.activeRoot);
    writeU32(block.data() + kSuperMaxFilesOffset, image.maxFiles);
    for (uint32_t i = 0; i < kMaxSnapshotSlots; ++i) {
        writeU64(block.data() + kSuperSnapshotRootOffset + i * 8, image.snapshotRoot[i]);
        writeU64(block.data() + kSuperSnapshotSequenceOffset + i * 8, image.snapshotSequence[i]);
    }
    writeU64(block.data() + kSuperSummaryCrcOffset, image.summaryCrc);
    writeU64(block.data() + kSuperBitmapCrcOffset, image.bitmapCrc);
    writeU64(block.data() + kSuperCrcOffset, fnv1a64(block.data(), kSuperCrcOffset));
    return block;
}

bool decodeSuperblock(const std::vector<uint8_t>& block, SuperblockImage& image) {
    if (block.size() < kSuperFixedSize) {
        return false;
    }
    if (readU64(block.data() + kSuperMagicOffset) != kSuperMagic) {
        return false;
    }
    if (readU32(block.data() + kSuperVersionOffset) != kFormatVersion) {
        return false;
    }
    if (fnv1a64(block.data(), kSuperCrcOffset) != readU64(block.data() + kSuperCrcOffset)) {
        return false;
    }
    image.blockSize = readU32(block.data() + kSuperBlockSizeOffset);
    image.blockCount = readU64(block.data() + kSuperBlockCountOffset);
    image.sequence = readU64(block.data() + kSuperSequenceOffset);
    image.activeRoot = readU64(block.data() + kSuperActiveRootOffset);
    image.maxFiles = readU32(block.data() + kSuperMaxFilesOffset);
    for (uint32_t i = 0; i < kMaxSnapshotSlots; ++i) {
        image.snapshotRoot[i] = readU64(block.data() + kSuperSnapshotRootOffset + i * 8);
        image.snapshotSequence[i] = readU64(block.data() + kSuperSnapshotSequenceOffset + i * 8);
    }
    image.summaryCrc = readU64(block.data() + kSuperSummaryCrcOffset);
    image.bitmapCrc = readU64(block.data() + kSuperBitmapCrcOffset);
    return true;
}

struct FileRecordState {
    uint64_t id = 0;
    uint64_t size = 0;
    uint64_t topIndirectBlock = 0;
    uint64_t generation = 0;
};

struct RootBlockState {
    uint64_t generation = 0;
    std::vector<FileRecordState> files;
};

struct SnapshotState {
    uint64_t rootBlock = 0;
    uint64_t sequence = 0;
};

uint64_t pointerAt(const std::vector<uint8_t>& block, uint32_t index) {
    return readU64(block.data() + static_cast<size_t>(index) * sizeof(uint64_t));
}

void setPointer(std::vector<uint8_t>& block, uint32_t index, uint64_t value) {
    writeU64(block.data() + static_cast<size_t>(index) * sizeof(uint64_t), value);
}

}  // namespace

class WaflVolume::Impl {
public:
    Impl(IBlockDevice& device, Config config, Geometry geometry)
        : device_(device),
          config_(config),
          geometry_(geometry),
          summary_(config.blockCount, 0),
          freeBitmap_(config.blockCount) {}

    IBlockDevice& device_;
    Config config_;
    Geometry geometry_;
    std::vector<uint32_t> summary_;
    FreeBitmap freeBitmap_;
    std::array<SnapshotState, kMaxSnapshotSlots> snapshots_{};
    uint64_t activeRoot_ = 0;
    uint64_t sequence_ = 0;
    uint32_t activeBank_ = 0;
    uint64_t nextFileId_ = 1;

    uint32_t blockSize() const noexcept {
        return geometry_.blockSize;
    }

    std::vector<uint8_t> readBlock(uint64_t blockId) const {
        if (blockId >= config_.blockCount) {
            throw EngineError("block id is outside volume");
        }
        std::vector<uint8_t> block(blockSize());
        device_.readBlock(blockId, block.data());
        return block;
    }

    void writeBlock(uint64_t blockId, const std::vector<uint8_t>& block) {
        if (blockId >= config_.blockCount || block.size() != blockSize()) {
            throw EngineError("invalid block write");
        }
        device_.writeBlock(blockId, block.data());
    }

    uint64_t allocateActiveBlock() {
        const uint64_t blockId = freeBitmap_.allocate();
        if (blockId == kInvalidBlock) {
            throw EngineError("no free physical blocks");
        }
        if (summary_[blockId] != 0) {
            throw EngineError("allocator returned a block with a non-empty SummaryMap word");
        }
        summary_[blockId] = kActiveOwnerBit;
        return blockId;
    }

    uint64_t writeNewBlock(const std::vector<uint8_t>& block) {
        const uint64_t blockId = allocateActiveBlock();
        writeBlock(blockId, block);
        return blockId;
    }

    void clearOwner(uint64_t blockId, uint32_t ownerBit) {
        if (blockId >= config_.blockCount) {
            throw EngineError("cannot clear ownership outside volume");
        }
        if ((summary_[blockId] & ownerBit) == 0) {
            throw EngineError("SummaryMap owner bit is not set");
        }
        summary_[blockId] &= ~ownerBit;
        if (summary_[blockId] == 0) {
            freeBitmap_.setFree(blockId);
        }
    }

    RootBlockState readRootBlock(uint64_t rootBlockId) const {
        const std::vector<uint8_t> block = readBlock(rootBlockId);
        if (readU64(block.data() + kRootMagicOffset) != kRootMagic) {
            throw EngineError("invalid Root Inode block magic");
        }
        if (readU32(block.data() + kRootVersionOffset) != kFormatVersion) {
            throw EngineError("unsupported Root Inode version");
        }
        const uint32_t fileCount = readU32(block.data() + kRootFileCountOffset);
        const uint32_t capacity = (blockSize() - kRootRecordOffset) / kRootRecordSize;
        if (fileCount > capacity) {
            throw EngineError("Root Inode file count exceeds block capacity");
        }

        RootBlockState root;
        root.generation = readU64(block.data() + kRootGenerationOffset);
        root.files.reserve(fileCount);
        for (uint32_t i = 0; i < fileCount; ++i) {
            const size_t offset = kRootRecordOffset + static_cast<size_t>(i) * kRootRecordSize;
            FileRecordState record;
            record.id = readU64(block.data() + offset);
            record.size = readU64(block.data() + offset + 8);
            record.topIndirectBlock = readU64(block.data() + offset + 16);
            record.generation = readU64(block.data() + offset + 24);
            root.files.push_back(record);
        }
        return root;
    }

    std::vector<uint8_t> encodeRootBlock(const RootBlockState& root) const {
        if (root.files.size() > config_.maxFiles) {
            throw EngineError("too many files for configured Root Inode capacity");
        }
        std::vector<uint8_t> block(blockSize(), 0);
        writeU64(block.data() + kRootMagicOffset, kRootMagic);
        writeU32(block.data() + kRootVersionOffset, kFormatVersion);
        writeU32(block.data() + kRootFileCountOffset, static_cast<uint32_t>(root.files.size()));
        writeU64(block.data() + kRootGenerationOffset, root.generation);
        for (uint32_t i = 0; i < root.files.size(); ++i) {
            const FileRecordState& record = root.files[i];
            const size_t offset = kRootRecordOffset + static_cast<size_t>(i) * kRootRecordSize;
            writeU64(block.data() + offset, record.id);
            writeU64(block.data() + offset + 8, record.size);
            writeU64(block.data() + offset + 16, record.topIndirectBlock);
            writeU64(block.data() + offset + 24, record.generation);
        }
        return block;
    }

    uint64_t writeRootBlock(const RootBlockState& root) {
        return writeNewBlock(encodeRootBlock(root));
    }

    const FileRecordState& requireFile(const RootBlockState& root, uint64_t fileId) const {
        for (const FileRecordState& record : root.files) {
            if (record.id == fileId) {
                return record;
            }
        }
        throw EngineError("unknown file id");
    }

    FileRecordState& requireFile(RootBlockState& root, uint64_t fileId) const {
        for (FileRecordState& record : root.files) {
            if (record.id == fileId) {
                return record;
            }
        }
        throw EngineError("unknown file id");
    }

    uint64_t createFile() {
        RootBlockState root = readRootBlock(activeRoot_);
        if (root.files.size() >= config_.maxFiles) {
            throw EngineError("file limit reached");
        }
        const uint64_t fileId = nextFileId_++;
        root.files.push_back(FileRecordState{fileId, 0, 0, root.generation + 1});
        ++root.generation;
        const uint64_t newRoot = writeRootBlock(root);
        clearOwner(activeRoot_, kActiveOwnerBit);
        activeRoot_ = newRoot;
        return fileId;
    }

    void writeOneDataBlock(uint64_t fileId, uint64_t blockIndex, uint32_t inOffset,
                           const uint8_t* source, size_t chunkSize, uint64_t newFileSize) {
        const uint32_t blockSizeBytes = blockSize();
        if (static_cast<uint64_t>(inOffset) + chunkSize > blockSizeBytes) {
            throw EngineError("write chunk crosses a block boundary");
        }

        RootBlockState root = readRootBlock(activeRoot_);
        FileRecordState record = requireFile(root, fileId);

        const uint64_t pointers = geometry_.pointersPerBlock;
        const uint32_t indexLevelOne = static_cast<uint32_t>(blockIndex / (pointers * pointers));
        const uint32_t indexLevelTwo = static_cast<uint32_t>((blockIndex / pointers) % pointers);
        const uint32_t indexLevelThree = static_cast<uint32_t>(blockIndex % pointers);

        std::vector<uint8_t> levelOneBlock(blockSizeBytes, 0);
        std::vector<uint8_t> levelTwoBlock(blockSizeBytes, 0);
        std::vector<uint8_t> levelThreeBlock(blockSizeBytes, 0);
        std::vector<uint8_t> dataBlock(blockSizeBytes, 0);

        std::vector<uint64_t> replacedPath;
        replacedPath.push_back(activeRoot_);

        uint64_t oldLevelOne = record.topIndirectBlock;
        uint64_t oldLevelTwo = 0;
        uint64_t oldLevelThree = 0;
        uint64_t oldData = 0;

        if (oldLevelOne != 0) {
            replacedPath.push_back(oldLevelOne);
            levelOneBlock = readBlock(oldLevelOne);
            oldLevelTwo = pointerAt(levelOneBlock, indexLevelOne);
        }
        if (oldLevelTwo != 0) {
            replacedPath.push_back(oldLevelTwo);
            levelTwoBlock = readBlock(oldLevelTwo);
            oldLevelThree = pointerAt(levelTwoBlock, indexLevelTwo);
        }
        if (oldLevelThree != 0) {
            replacedPath.push_back(oldLevelThree);
            levelThreeBlock = readBlock(oldLevelThree);
            oldData = pointerAt(levelThreeBlock, indexLevelThree);
        }
        if (oldData != 0) {
            replacedPath.push_back(oldData);
            dataBlock = readBlock(oldData);
        }

        if (chunkSize != 0) {
            std::memcpy(dataBlock.data() + inOffset, source, chunkSize);
        }
        const uint64_t newData = writeNewBlock(dataBlock);

        setPointer(levelThreeBlock, indexLevelThree, newData);
        const uint64_t newLevelThree = writeNewBlock(levelThreeBlock);

        setPointer(levelTwoBlock, indexLevelTwo, newLevelThree);
        const uint64_t newLevelTwo = writeNewBlock(levelTwoBlock);

        setPointer(levelOneBlock, indexLevelOne, newLevelTwo);
        const uint64_t newLevelOne = writeNewBlock(levelOneBlock);

        for (FileRecordState& file : root.files) {
            if (file.id == fileId) {
                file.topIndirectBlock = newLevelOne;
                file.size = std::max(file.size, newFileSize);
                ++file.generation;
            }
        }
        ++root.generation;
        const uint64_t newRoot = writeRootBlock(root);

        activeRoot_ = newRoot;
        for (uint64_t oldBlock : replacedPath) {
            clearOwner(oldBlock, kActiveOwnerBit);
        }
    }

    void write(uint64_t fileId, uint64_t offset, const void* data, size_t size) {
        if (size == 0) {
            return;
        }
        if (data == nullptr) {
            throw EngineError("null write buffer");
        }
        const uint64_t maxAddress =
            static_cast<uint64_t>(geometry_.pointersPerBlock) *
            geometry_.pointersPerBlock * geometry_.pointersPerBlock * blockSize();
        if (offset > maxAddress || size > maxAddress - offset) {
            throw EngineError("write exceeds three-level indirect tree address space");
        }

        const uint8_t* source = static_cast<const uint8_t*>(data);
        size_t sourcePosition = 0;
        uint64_t currentOffset = offset;
        const uint64_t endOffset = offset + static_cast<uint64_t>(size);
        while (sourcePosition < size) {
            const uint64_t blockIndex = currentOffset / blockSize();
            const uint32_t inBlockOffset = static_cast<uint32_t>(currentOffset % blockSize());
            const size_t chunkSize = std::min<size_t>(
                size - sourcePosition, static_cast<size_t>(blockSize() - inBlockOffset));
            writeOneDataBlock(fileId, blockIndex, inBlockOffset, source + sourcePosition,
                               chunkSize, endOffset);
            sourcePosition += chunkSize;
            currentOffset += chunkSize;
        }
    }

    uint64_t resolveDataBlock(uint64_t topIndirectBlock, uint64_t blockIndex) const {
        if (topIndirectBlock == 0) {
            return 0;
        }
        const uint64_t pointers = geometry_.pointersPerBlock;
        const uint32_t indexLevelOne = static_cast<uint32_t>(blockIndex / (pointers * pointers));
        const uint32_t indexLevelTwo = static_cast<uint32_t>((blockIndex / pointers) % pointers);
        const uint32_t indexLevelThree = static_cast<uint32_t>(blockIndex % pointers);

        const std::vector<uint8_t> levelOne = readBlock(topIndirectBlock);
        const uint64_t levelTwo = pointerAt(levelOne, indexLevelOne);
        if (levelTwo == 0) {
            return 0;
        }
        const std::vector<uint8_t> levelTwoBlock = readBlock(levelTwo);
        const uint64_t levelThree = pointerAt(levelTwoBlock, indexLevelTwo);
        if (levelThree == 0) {
            return 0;
        }
        const std::vector<uint8_t> levelThreeBlock = readBlock(levelThree);
        return pointerAt(levelThreeBlock, indexLevelThree);
    }

    size_t readFile(uint64_t rootBlockId, uint64_t fileId, uint64_t offset,
                    void* buffer, size_t size) const {
        if (buffer == nullptr && size != 0) {
            throw EngineError("null read buffer");
        }
        if (offset > std::numeric_limits<uint64_t>::max() - size) {
            throw EngineError("read range overflows");
        }
        const RootBlockState root = readRootBlock(rootBlockId);
        const FileRecordState& record = requireFile(root, fileId);
        if (offset >= record.size) {
            return 0;
        }
        const uint64_t endOffset = std::min(record.size, offset + static_cast<uint64_t>(size));
        uint8_t* output = static_cast<uint8_t*>(buffer);
        uint64_t currentOffset = offset;
        size_t outputPosition = 0;
        while (currentOffset < endOffset) {
            const uint64_t blockIndex = currentOffset / blockSize();
            const uint32_t inBlockOffset = static_cast<uint32_t>(currentOffset % blockSize());
            const size_t chunkSize = static_cast<size_t>(
                std::min<uint64_t>(endOffset - currentOffset, blockSize() - inBlockOffset));
            const uint64_t dataBlock = resolveDataBlock(record.topIndirectBlock, blockIndex);
            if (dataBlock == 0) {
                std::memset(output + outputPosition, 0, chunkSize);
            } else {
                const std::vector<uint8_t> block = readBlock(dataBlock);
                std::memcpy(output + outputPosition, block.data() + inBlockOffset, chunkSize);
            }
            outputPosition += chunkSize;
            currentOffset += chunkSize;
        }
        return outputPosition;
    }

    uint64_t fileSizeInRoot(uint64_t rootBlockId, uint64_t fileId) const {
        const RootBlockState root = readRootBlock(rootBlockId);
        return requireFile(root, fileId).size;
    }

    void visitIndirectBlocks(uint64_t blockId, int depth,
                             std::unordered_set<uint64_t>& visited) const {
        if (blockId == 0 || !visited.insert(blockId).second) {
            return;
        }
        const std::vector<uint8_t> block = readBlock(blockId);
        if (depth == 1) {
            for (uint32_t i = 0; i < geometry_.pointersPerBlock; ++i) {
                const uint64_t dataBlock = pointerAt(block, i);
                if (dataBlock != 0) {
                    visited.insert(dataBlock);
                }
            }
            return;
        }
        for (uint32_t i = 0; i < geometry_.pointersPerBlock; ++i) {
            const uint64_t child = pointerAt(block, i);
            if (child != 0) {
                visitIndirectBlocks(child, depth - 1, visited);
            }
        }
    }

    void visitRootBlocks(uint64_t rootBlockId, std::unordered_set<uint64_t>& visited) const {
        if (rootBlockId == 0 || !visited.insert(rootBlockId).second) {
            return;
        }
        const RootBlockState root = readRootBlock(rootBlockId);
        for (const FileRecordState& record : root.files) {
            if (record.topIndirectBlock != 0) {
                visitIndirectBlocks(record.topIndirectBlock, 3, visited);
            }
        }
    }

    std::unordered_set<uint64_t> enumerateReachable(uint64_t rootBlockId) const {
        std::unordered_set<uint64_t> visited;
        visitRootBlocks(rootBlockId, visited);
        return visited;
    }

    uint64_t pruneNode(uint64_t oldBlockId, int depth, uint64_t baseDataIndex,
                       uint64_t keepDataBlocks, uint64_t zeroTailBlock,
                       uint32_t zeroTailOffset) {
        if (oldBlockId == 0) {
            return 0;
        }

        uint64_t entrySpan = 1;
        for (int level = 1; level < depth; ++level) {
            entrySpan *= geometry_.pointersPerBlock;
        }
        const uint64_t nodeSpan = entrySpan * geometry_.pointersPerBlock;

        if (baseDataIndex >= keepDataBlocks) {
            return 0;
        }
        const bool zeroTailInNode =
            zeroTailOffset != 0 && zeroTailBlock >= baseDataIndex &&
            zeroTailBlock < baseDataIndex + nodeSpan;
        if (baseDataIndex + nodeSpan <= keepDataBlocks && !zeroTailInNode) {
            return oldBlockId;
        }

        std::vector<uint8_t> node = readBlock(oldBlockId);
        bool changed = false;
        for (uint32_t index = 0; index < geometry_.pointersPerBlock; ++index) {
            const uint64_t childBase = baseDataIndex + static_cast<uint64_t>(index) * entrySpan;
            const uint64_t oldChild = pointerAt(node, index);

            if (childBase >= keepDataBlocks) {
                setPointer(node, index, 0);
                changed = true;
                continue;
            }

            if (childBase + entrySpan <= keepDataBlocks) {
                if (depth == 1 && zeroTailOffset != 0 && childBase == zeroTailBlock) {
                    std::vector<uint8_t> dataBlock(blockSize(), 0);
                    if (oldChild != 0) {
                        dataBlock = readBlock(oldChild);
                    }
                    for (uint32_t offset = zeroTailOffset; offset < blockSize(); ++offset) {
                        dataBlock[offset] = 0;
                    }
                    setPointer(node, index, writeNewBlock(dataBlock));
                    changed = true;
                }
                continue;
            }

            if (depth == 1) {
                throw EngineError("invalid truncation boundary at data block");
            }
            const uint64_t newChild = pruneNode(oldChild, depth - 1, childBase,
                                                keepDataBlocks, zeroTailBlock, zeroTailOffset);
            setPointer(node, index, newChild);
            changed = true;
        }

        if (!changed) {
            return oldBlockId;
        }
        return writeNewBlock(node);
    }

    void truncateFile(uint64_t fileId, uint64_t newSize) {
        RootBlockState currentRoot = readRootBlock(activeRoot_);
        FileRecordState& record = requireFile(currentRoot, fileId);
        if (newSize == record.size) {
            return;
        }

        if (newSize > record.size) {
            RootBlockState updatedRoot = currentRoot;
            for (FileRecordState& file : updatedRoot.files) {
                if (file.id == fileId) {
                    file.size = newSize;
                    ++file.generation;
                }
            }
            ++updatedRoot.generation;
            const uint64_t newRoot = writeRootBlock(updatedRoot);
            clearOwner(activeRoot_, kActiveOwnerBit);
            activeRoot_ = newRoot;
            return;
        }

        const uint32_t blockSizeBytes = blockSize();
        const uint64_t keepDataBlocks =
            (newSize + blockSizeBytes - 1) / blockSizeBytes;
        const uint64_t boundaryBlock = newSize / blockSizeBytes;
        const uint32_t tailOffset = static_cast<uint32_t>(newSize % blockSizeBytes);
        const uint64_t zeroTailBlock = tailOffset != 0 ? boundaryBlock : kInvalidBlock;

        const std::unordered_set<uint64_t> oldReachable = enumerateReachable(activeRoot_);
        RootBlockState newRootState = currentRoot;
        const uint64_t newTop = pruneNode(record.topIndirectBlock, 3, 0, keepDataBlocks,
                                         zeroTailBlock, tailOffset);
        for (FileRecordState& file : newRootState.files) {
            if (file.id == fileId) {
                file.topIndirectBlock = newTop;
                file.size = newSize;
                ++file.generation;
            }
        }
        ++newRootState.generation;
        const uint64_t newRoot = writeRootBlock(newRootState);
        activeRoot_ = newRoot;

        const std::unordered_set<uint64_t> newReachable = enumerateReachable(newRoot);
        for (uint64_t oldBlock : oldReachable) {
            if (newReachable.find(oldBlock) == newReachable.end()) {
                clearOwner(oldBlock, kActiveOwnerBit);
            }
        }
    }

    uint32_t createSnapshot() {
        int slot = -1;
        for (uint32_t i = 0; i < kMaxSnapshotSlots; ++i) {
            if (snapshots_[i].rootBlock == 0) {
                slot = static_cast<int>(i);
                break;
            }
        }
        if (slot < 0) {
            throw EngineError("all 31 snapshot slots are occupied");
        }

        const uint32_t slotNumber = static_cast<uint32_t>(slot) + 1;
        const uint32_t ownerBit = 1u << slotNumber;
        for (uint64_t blockId = 0; blockId < config_.blockCount; ++blockId) {
            if ((summary_[blockId] & kActiveOwnerBit) != 0) {
                summary_[blockId] |= ownerBit;
            }
        }
        snapshots_[slot] = SnapshotState{activeRoot_, sequence_};
        return slotNumber;
    }

    SnapshotDeletionReport deleteSnapshot(uint32_t slotNumber) {
        if (slotNumber < 1 || slotNumber > kMaxSnapshotSlots) {
            throw EngineError("snapshot slot must be in [1,31]");
        }
        SnapshotState& snapshot = snapshots_[slotNumber - 1];
        if (snapshot.rootBlock == 0) {
            throw EngineError("snapshot slot is empty");
        }

        const uint32_t ownerBit = 1u << slotNumber;
        const std::unordered_set<uint64_t> reachable = enumerateReachable(snapshot.rootBlock);
        SnapshotDeletionReport report;
        report.slot = slotNumber;
        report.visitedBlocks = reachable.size();

        for (uint64_t blockId : reachable) {
            clearOwner(blockId, ownerBit);
            if (summary_[blockId] == 0) {
                ++report.reclaimedBlocks;
            }
        }
        report.reclaimedBytes = report.reclaimedBlocks * blockSize();
        snapshot = SnapshotState{};
        return report;
    }

    uint64_t snapshotReclaimableBytes(uint32_t slotNumber) const {
        if (slotNumber < 1 || slotNumber > kMaxSnapshotSlots) {
            throw EngineError("snapshot slot must be in [1,31]");
        }
        if (snapshots_[slotNumber - 1].rootBlock == 0) {
            return 0;
        }
        const uint32_t exclusiveWord = 1u << slotNumber;
        uint64_t exclusiveBlocks = 0;
        for (uint32_t word : summary_) {
            if (word == exclusiveWord) {
                ++exclusiveBlocks;
            }
        }
        return exclusiveBlocks * blockSize();
    }

    VolumeStats stats() const {
        VolumeStats result;
        result.totalBlocks = config_.blockCount;
        result.systemBlocks = geometry_.dataStart;
        result.dataBlocks = config_.blockCount - geometry_.dataStart;

        for (uint64_t blockId = 0; blockId < config_.blockCount; ++blockId) {
            const uint32_t word = summary_[blockId];
            if (word != 0) {
                ++result.summaryOwnedBlocks;
            }
            if ((word & kActiveOwnerBit) != 0) {
                ++result.activeOwnedBlocks;
            }
            for (uint32_t slot = 1; slot <= kMaxSnapshotSlots; ++slot) {
                const uint32_t bit = 1u << slot;
                if ((word & bit) != 0) {
                    ++result.snapshotOwnedBlocks[slot - 1];
                }
                if (word == bit) {
                    ++result.snapshotExclusiveBlocks[slot - 1];
                }
            }
        }

        result.freeBlocks = freeBitmap_.popcount();
        result.activeBytes = result.activeOwnedBlocks * blockSize();
        result.freeBytes = result.freeBlocks * blockSize();

        for (uint32_t i = 0; i < kMaxSnapshotSlots; ++i) {
            if (snapshots_[i].rootBlock == 0) {
                continue;
            }
            SnapshotStats snapshotStats;
            snapshotStats.slot = i + 1;
            snapshotStats.rootBlock = snapshots_[i].rootBlock;
            snapshotStats.ownedBlocks = result.snapshotOwnedBlocks[i];
            snapshotStats.exclusiveBlocks = result.snapshotExclusiveBlocks[i];
            snapshotStats.reclaimableBytes = snapshotStats.exclusiveBlocks * blockSize();
            result.snapshots.push_back(snapshotStats);
        }
        return result;
    }

    VerificationReport verify() const {
        VerificationReport report;
        report.ok = true;
        auto addError = [&](const std::string& message) {
            report.errors.push_back(message);
            report.ok = false;
        };

        uint64_t summaryOwned = 0;
        for (uint32_t word : summary_) {
            if (word != 0) {
                ++summaryOwned;
            }
        }
        const uint64_t freeBlocks = freeBitmap_.popcount();
        if (geometry_.dataStart + summaryOwned + freeBlocks != config_.blockCount) {
            addError("physical block conservation invariant is violated");
        }

        for (uint64_t blockId = 0; blockId < config_.blockCount; ++blockId) {
            const bool systemBlock = blockId < geometry_.dataStart;
            const bool freeBit = freeBitmap_.isFree(blockId);
            if (systemBlock) {
                if (summary_[blockId] != 0) {
                    addError("system metadata block has a SummaryMap owner word");
                }
                if (freeBit) {
                    addError("system metadata block is marked free");
                }
            } else if (summary_[blockId] == 0 && !freeBit) {
                addError("block has zero SummaryMap but is not in free bitmap");
            } else if (summary_[blockId] != 0 && freeBit) {
                addError("owned block is also marked free");
            }
        }

        const std::unordered_set<uint64_t> activeReachable = enumerateReachable(activeRoot_);
        report.activeReachableBlocks = activeReachable.size();
        for (uint64_t blockId : activeReachable) {
            if ((summary_[blockId] & kActiveOwnerBit) == 0) {
                addError("active reachable block lacks Active FS ownership");
            }
        }
        for (uint64_t blockId = geometry_.dataStart; blockId < config_.blockCount; ++blockId) {
            if ((summary_[blockId] & kActiveOwnerBit) != 0 &&
                activeReachable.find(blockId) == activeReachable.end()) {
                addError("Active FS ownership bit is set on unreachable block");
            }
        }

        for (uint32_t i = 0; i < kMaxSnapshotSlots; ++i) {
            const uint32_t slotNumber = i + 1;
            const uint32_t ownerBit = 1u << slotNumber;
            if (snapshots_[i].rootBlock == 0) {
                for (uint64_t blockId = geometry_.dataStart; blockId < config_.blockCount; ++blockId) {
                    if ((summary_[blockId] & ownerBit) != 0) {
                        addError("deleted snapshot slot still has SummaryMap bits");
                        break;
                    }
                }
                continue;
            }

            const std::unordered_set<uint64_t> reachable =
                enumerateReachable(snapshots_[i].rootBlock);
            report.snapshotReachableBlocks[i] = reachable.size();
            for (uint64_t blockId : reachable) {
                if ((summary_[blockId] & ownerBit) == 0) {
                    addError("snapshot reachable block lacks snapshot ownership");
                }
            }
            for (uint64_t blockId = geometry_.dataStart; blockId < config_.blockCount; ++blockId) {
                if ((summary_[blockId] & ownerBit) != 0 &&
                    reachable.find(blockId) == reachable.end()) {
                    addError("snapshot ownership bit is set on unreachable block");
                    break;
                }
            }
        }

        return report;
    }

    void persistCheckpoint(uint32_t bank, uint64_t sequence) {
        if (bank > 1) {
            throw EngineError("invalid checkpoint bank");
        }

        std::vector<uint8_t> summaryImage(config_.blockCount * sizeof(uint32_t), 0);
        for (uint64_t blockId = 0; blockId < config_.blockCount; ++blockId) {
            writeU32(summaryImage.data() + blockId * sizeof(uint32_t), summary_[blockId]);
        }
        const uint64_t summaryCrc = fnv1a64(summaryImage);
        const uint64_t bitmapCrc = fnv1a64(freeBitmap_.bytes());

        const uint32_t wordsPerBlock = blockSize() / sizeof(uint32_t);
        for (uint32_t mapBlock = 0; mapBlock < geometry_.summaryBlocks; ++mapBlock) {
            std::vector<uint8_t> block(blockSize(), 0);
            const uint64_t wordBase = static_cast<uint64_t>(mapBlock) * wordsPerBlock;
            const uint32_t wordCount = static_cast<uint32_t>(
                std::min<uint64_t>(wordsPerBlock, config_.blockCount - wordBase));
            std::memcpy(block.data(), summaryImage.data() + wordBase * sizeof(uint32_t),
                       static_cast<size_t>(wordCount) * sizeof(uint32_t));
            writeBlock(geometry_.summaryBase[bank] + mapBlock, block);
        }

        const std::vector<uint8_t>& bitmapImage = freeBitmap_.bytes();
        for (uint32_t mapBlock = 0; mapBlock < geometry_.bitmapBlocks; ++mapBlock) {
            std::vector<uint8_t> block(blockSize(), 0);
            const size_t byteBase = static_cast<size_t>(mapBlock) * blockSize();
            const size_t byteCount = std::min<size_t>(blockSize(), bitmapImage.size() - byteBase);
            std::memcpy(block.data(), bitmapImage.data() + byteBase, byteCount);
            writeBlock(geometry_.bitmapBase[bank] + mapBlock, block);
        }

        SuperblockImage superblock;
        superblock.blockSize = config_.blockSize;
        superblock.blockCount = config_.blockCount;
        superblock.sequence = sequence;
        superblock.activeRoot = activeRoot_;
        superblock.maxFiles = config_.maxFiles;
        for (uint32_t i = 0; i < kMaxSnapshotSlots; ++i) {
            superblock.snapshotRoot[i] = snapshots_[i].rootBlock;
            superblock.snapshotSequence[i] = snapshots_[i].sequence;
        }
        superblock.summaryCrc = summaryCrc;
        superblock.bitmapCrc = bitmapCrc;

        const std::vector<uint8_t> superblockBytes = encodeSuperblock(superblock, blockSize());
        writeBlock(geometry_.superBlock[bank], superblockBytes);
        sequence_ = sequence;
        activeBank_ = bank;
    }
};

MemoryBlockDevice::MemoryBlockDevice(uint64_t blockCount, uint32_t blockSize)
    : blockSize_(blockSize),
      blockCount_(blockCount),
      image_(static_cast<size_t>(blockCount) * static_cast<size_t>(blockSize), 0) {
    if (blockCount == 0 || blockSize == 0) {
        throw EngineError("block device geometry is invalid");
    }
}

uint32_t MemoryBlockDevice::blockSize() const {
    return blockSize_;
}

uint64_t MemoryBlockDevice::blockCount() const {
    return blockCount_;
}

void MemoryBlockDevice::readBlock(uint64_t blockId, void* destination) const {
    if (blockId >= blockCount_) {
        throw EngineError("block id is outside block device");
    }
    std::memcpy(destination, image_.data() + static_cast<size_t>(blockId) * blockSize_, blockSize_);
}

void MemoryBlockDevice::writeBlock(uint64_t blockId, const void* source) {
    if (blockId >= blockCount_) {
        throw EngineError("block id is outside block device");
    }
    std::memcpy(image_.data() + static_cast<size_t>(blockId) * blockSize_, source, blockSize_);
}

const std::vector<uint8_t>& MemoryBlockDevice::image() const noexcept {
    return image_;
}

WaflVolume::WaflVolume(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WaflVolume::~WaflVolume() = default;

std::unique_ptr<WaflVolume> WaflVolume::format(IBlockDevice& device, const Config& config) {
    if (device.blockSize() != config.blockSize || device.blockCount() != config.blockCount) {
        throw EngineError("device geometry does not match volume configuration");
    }
    const Geometry geometry = makeGeometry(config.blockSize, config.blockCount);
    const uint32_t rootCapacity = (config.blockSize - kRootRecordOffset) / kRootRecordSize;
    if (config.maxFiles == 0 || config.maxFiles > rootCapacity) {
        throw EngineError("maxFiles exceeds Root Inode block capacity");
    }

    auto impl = std::make_unique<Impl>(device, config, geometry);
    for (uint64_t blockId = geometry.dataStart; blockId < config.blockCount; ++blockId) {
        impl->freeBitmap_.setFree(blockId);
    }

    RootBlockState initialRoot;
    initialRoot.generation = 0;
    impl->activeRoot_ = impl->writeRootBlock(initialRoot);
    impl->persistCheckpoint(0, 0);
    return std::unique_ptr<WaflVolume>(new WaflVolume(std::move(impl)));
}

namespace {

bool readSuperblockCandidate(IBlockDevice& device, uint64_t blockId,
                             SuperblockImage& image) {
    std::vector<uint8_t> block(device.blockSize());
    device.readBlock(blockId, block.data());
    return decodeSuperblock(block, image);
}

std::unique_ptr<WaflVolume::Impl> loadCheckpointCandidate(IBlockDevice& device,
                                                         uint32_t bank,
                                                         const SuperblockImage& superblock) {
    const Geometry geometry = makeGeometry(superblock.blockSize, superblock.blockCount);
    Config config{superblock.blockSize, superblock.blockCount, superblock.maxFiles};
    auto impl = std::make_unique<WaflVolume::Impl>(device, config, geometry);

    const uint32_t wordsPerBlock = geometry.blockSize / sizeof(uint32_t);
    for (uint32_t mapBlock = 0; mapBlock < geometry.summaryBlocks; ++mapBlock) {
        std::vector<uint8_t> block(geometry.blockSize);
        device.readBlock(geometry.summaryBase[bank] + mapBlock, block.data());
        const uint64_t wordBase = static_cast<uint64_t>(mapBlock) * wordsPerBlock;
        const uint32_t wordCount = static_cast<uint32_t>(
            std::min<uint64_t>(wordsPerBlock, geometry.blockCount - wordBase));
        for (uint32_t i = 0; i < wordCount; ++i) {
            impl->summary_[wordBase + i] = readU32(block.data() + i * sizeof(uint32_t));
        }
    }

    for (uint32_t mapBlock = 0; mapBlock < geometry.bitmapBlocks; ++mapBlock) {
        std::vector<uint8_t> block(geometry.blockSize);
        device.readBlock(geometry.bitmapBase[bank] + mapBlock, block.data());
        const size_t byteBase = static_cast<size_t>(mapBlock) * geometry.blockSize;
        const size_t bitmapSize = impl->freeBitmap_.bytes().size();
        const size_t byteCount = std::min<size_t>(geometry.blockSize, bitmapSize - byteBase);
        std::memcpy(impl->freeBitmap_.mutableBytes().data() + byteBase, block.data(), byteCount);
    }

    std::vector<uint8_t> summaryImage(geometry.blockCount * sizeof(uint32_t), 0);
    for (uint64_t blockId = 0; blockId < geometry.blockCount; ++blockId) {
        writeU32(summaryImage.data() + blockId * sizeof(uint32_t), impl->summary_[blockId]);
    }
    if (fnv1a64(summaryImage) != superblock.summaryCrc ||
        fnv1a64(impl->freeBitmap_.bytes()) != superblock.bitmapCrc) {
        throw EngineError("checkpoint metadata checksum mismatch");
    }

    impl->activeRoot_ = superblock.activeRoot;
    impl->sequence_ = superblock.sequence;
    impl->activeBank_ = bank;
    for (uint32_t i = 0; i < kMaxSnapshotSlots; ++i) {
        impl->snapshots_[i] = SnapshotState{
            superblock.snapshotRoot[i], superblock.snapshotSequence[i]};
    }

    const RootBlockState root = impl->readRootBlock(impl->activeRoot_);
    uint64_t nextFileId = 1;
    for (const FileRecordState& record : root.files) {
        nextFileId = std::max(nextFileId, record.id + 1);
    }
    impl->nextFileId_ = nextFileId;
    return impl;
}

}  // namespace

std::unique_ptr<WaflVolume> WaflVolume::recover(IBlockDevice& device) {
    const Geometry geometry = makeGeometry(device.blockSize(), device.blockCount());

    struct Candidate {
        uint32_t bank;
        SuperblockImage image;
    };
    std::array<std::optional<Candidate>, 2> candidates;
    SuperblockImage primary;
    if (readSuperblockCandidate(device, geometry.superBlock[0], primary)) {
        candidates[0] = Candidate{0, primary};
    }
    SuperblockImage secondary;
    if (readSuperblockCandidate(device, geometry.superBlock[1], secondary)) {
        candidates[1] = Candidate{1, secondary};
    }
    if (!candidates[0].has_value() && !candidates[1].has_value()) {
        throw EngineError("no valid superblock in either CP slot");
    }

    std::vector<uint32_t> order = {0, 1};
    std::sort(order.begin(), order.end(), [&](uint32_t left, uint32_t right) {
        if (!candidates[left].has_value()) return false;
        if (!candidates[right].has_value()) return true;
        return candidates[left]->image.sequence > candidates[right]->image.sequence;
    });

    std::vector<std::string> failures;
    for (uint32_t bankIndex : order) {
        if (!candidates[bankIndex].has_value()) {
            continue;
        }
        try {
            auto impl = loadCheckpointCandidate(device, bankIndex, candidates[bankIndex]->image);
            return std::unique_ptr<WaflVolume>(new WaflVolume(std::move(impl)));
        } catch (const EngineError& error) {
            failures.push_back(std::to_string(bankIndex) + ": " + error.what());
        }
    }
    throw EngineError("recovery failed: " + (failures.empty() ? "no superblock" : failures.front()));
}

uint64_t WaflVolume::createFile() {
    return impl_->createFile();
}

void WaflVolume::write(uint64_t fileId, uint64_t offset, const void* data, size_t size) {
    impl_->write(fileId, offset, data, size);
}

size_t WaflVolume::read(uint64_t fileId, uint64_t offset, void* buffer, size_t size) const {
    return impl_->readFile(impl_->activeRoot_, fileId, offset, buffer, size);
}

uint64_t WaflVolume::fileSize(uint64_t fileId) const {
    return impl_->fileSizeInRoot(impl_->activeRoot_, fileId);
}

void WaflVolume::truncate(uint64_t fileId, uint64_t newSize) {
    impl_->truncateFile(fileId, newSize);
}

uint32_t WaflVolume::createSnapshot() {
    return impl_->createSnapshot();
}

void WaflVolume::deleteSnapshot(uint32_t slot) {
    impl_->deleteSnapshot(slot);
}

SnapshotDeletionReport WaflVolume::deleteSnapshotWithReport(uint32_t slot) {
    return impl_->deleteSnapshot(slot);
}

bool WaflVolume::hasSnapshot(uint32_t slot) const {
    if (slot < 1 || slot > kMaxSnapshotSlots) {
        return false;
    }
    return impl_->snapshots_[slot - 1].rootBlock != 0;
}

std::vector<SnapshotInfo> WaflVolume::snapshots() const {
    std::vector<SnapshotInfo> result;
    for (uint32_t i = 0; i < kMaxSnapshotSlots; ++i) {
        if (impl_->snapshots_[i].rootBlock == 0) {
            continue;
        }
        SnapshotInfo info;
        info.slot = i + 1;
        info.ownerBit = 1u << (i + 1);
        info.rootBlock = impl_->snapshots_[i].rootBlock;
        info.sequence = impl_->snapshots_[i].sequence;
        result.push_back(info);
    }
    return result;
}

size_t WaflVolume::readSnapshot(uint32_t slot, uint64_t fileId, uint64_t offset,
                                void* buffer, size_t size) const {
    if (slot < 1 || slot > kMaxSnapshotSlots) {
        throw EngineError("snapshot slot must be in [1,31]");
    }
    const SnapshotState& snapshot = impl_->snapshots_[slot - 1];
    if (snapshot.rootBlock == 0) {
        throw EngineError("snapshot slot is empty");
    }
    return impl_->readFile(snapshot.rootBlock, fileId, offset, buffer, size);
}

uint64_t WaflVolume::snapshotFileSize(uint32_t slot, uint64_t fileId) const {
    if (slot < 1 || slot > kMaxSnapshotSlots) {
        throw EngineError("snapshot slot must be in [1,31]");
    }
    const SnapshotState& snapshot = impl_->snapshots_[slot - 1];
    if (snapshot.rootBlock == 0) {
        throw EngineError("snapshot slot is empty");
    }
    return impl_->fileSizeInRoot(snapshot.rootBlock, fileId);
}

uint64_t WaflVolume::snapshotReclaimableBytes(uint32_t slot) const {
    return impl_->snapshotReclaimableBytes(slot);
}

VolumeStats WaflVolume::stats() const {
    return impl_->stats();
}

VerificationReport WaflVolume::verify() const {
    return impl_->verify();
}

void WaflVolume::checkpoint() {
    impl_->sequence_ += 1;
    const uint32_t bank = static_cast<uint32_t>(impl_->sequence_ & 1ULL);
    impl_->persistCheckpoint(bank, impl_->sequence_);
}

uint64_t WaflVolume::sequence() const {
    return impl_->sequence_;
}

uint32_t WaflVolume::activeCheckpointBank() const {
    return impl_->activeBank_;
}

const Config& WaflVolume::config() const {
    return impl_->config_;
}

}  // namespace wafl

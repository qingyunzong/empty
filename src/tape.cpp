#include "lto_archive/tape.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace lto_archive {

namespace {

void requireBlockSize(std::uint32_t blockSize) {
    if (blockSize < kIndexFixedHeaderSize) {
        throw TapeError("tape block size is smaller than the fixed index header");
    }
}

Bytes zeroBlock(std::uint32_t blockSize) {
    return Bytes(static_cast<std::size_t>(blockSize), 0);
}

} // namespace

MemoryBlockStore::MemoryBlockStore(std::uint32_t blockSize)
    : block_size_(blockSize) {
    requireBlockSize(block_size_);
}

std::uint32_t MemoryBlockStore::blockSize() const {
    return block_size_;
}

std::uint64_t MemoryBlockStore::blockCount() const {
    return static_cast<std::uint64_t>(blocks_.size());
}

void MemoryBlockStore::appendBlock(const Bytes& block) {
    if (block.size() != static_cast<std::size_t>(block_size_)) {
        throw TapeError("appendBlock received a block with the wrong fixed size");
    }
    blocks_.push_back(block);
}

Bytes MemoryBlockStore::readBlock(std::uint64_t block) const {
    if (block >= blocks_.size()) {
        throw TapeError("tape block position is out of range");
    }
    return blocks_[static_cast<std::size_t>(block)];
}

void MemoryBlockStore::truncateToBlocks(std::uint64_t blockCount) {
    if (blockCount > blocks_.size()) {
        throw TapeError("cannot truncate tape to more blocks than exist");
    }
    blocks_.resize(static_cast<std::size_t>(blockCount));
}

void MemoryBlockStore::sync() {}

void MemoryBlockStore::overwriteBlock(std::uint64_t block, const Bytes& blockData) {
    if (blockData.size() != static_cast<std::size_t>(block_size_)) {
        throw TapeError("overwriteBlock received a block with the wrong fixed size");
    }
    if (block > blocks_.size()) {
        throw TapeError("cannot overwrite a non-contiguous tape block position");
    }
    if (block == blocks_.size()) {
        blocks_.push_back(blockData);
    } else {
        blocks_[static_cast<std::size_t>(block)] = blockData;
    }
}

FileBlockStore::FileBlockStore(std::filesystem::path path, std::uint32_t blockSize)
    : path_(std::move(path)), block_size_(blockSize), block_count_(0) {
    requireBlockSize(block_size_);

    std::error_code error;
    if (!std::filesystem::exists(path_, error)) {
        std::ofstream creator(path_, std::ios::binary | std::ios::trunc);
        if (!creator) {
            throw TapeError("cannot create tape partition file: " + path_.string());
        }
        creator.close();
    }

    file_.open(path_, std::ios::in | std::ios::out | std::ios::binary);
    if (!file_) {
        throw TapeError("cannot open tape partition file: " + path_.string());
    }

    const std::uintmax_t fileSize = std::filesystem::file_size(path_, error);
    if (error) {
        throw TapeError("cannot inspect tape partition file: " + path_.string());
    }
    block_count_ = static_cast<std::uint64_t>(fileSize) /
                   static_cast<std::uint64_t>(block_size_);
}

FileBlockStore::~FileBlockStore() {
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
}

std::uint32_t FileBlockStore::blockSize() const {
    return block_size_;
}

std::uint64_t FileBlockStore::blockCount() const {
    return block_count_;
}

void FileBlockStore::appendBlock(const Bytes& block) {
    if (block.size() != static_cast<std::size_t>(block_size_)) {
        throw TapeError("appendBlock received a block with the wrong fixed size");
    }
    file_.seekp(0, std::ios::end);
    file_.write(reinterpret_cast<const char*>(block.data()),
                static_cast<std::streamsize>(block.size()));
    if (!file_) {
        throw TapeError("failed to append tape block to " + path_.string());
    }
    ++block_count_;
}

Bytes FileBlockStore::readBlock(std::uint64_t block) const {
    if (block >= block_count_) {
        throw TapeError("tape block position is out of range");
    }
    Bytes result(static_cast<std::size_t>(block_size_));
    const std::streamoff offset = static_cast<std::streamoff>(
        block * static_cast<std::uint64_t>(block_size_));
    file_.seekg(offset, std::ios::beg);
    file_.read(reinterpret_cast<char*>(result.data()),
               static_cast<std::streamsize>(result.size()));
    if (!file_ || file_.gcount() != static_cast<std::streamsize>(result.size())) {
        throw TapeError("failed to read tape block from " + path_.string());
    }
    return result;
}

void FileBlockStore::truncateToBlocks(std::uint64_t blockCount) {
    if (blockCount > block_count_) {
        throw TapeError("cannot truncate tape to more blocks than exist");
    }
    file_.flush();
    const std::uintmax_t newSize =
        static_cast<std::uintmax_t>(blockCount) * static_cast<std::uintmax_t>(block_size_);
    std::error_code error;
    std::filesystem::resize_file(path_, newSize, error);
    if (error) {
        throw TapeError("failed to truncate tape partition: " + path_.string() +
                         " (" + error.message() + ")");
    }
    block_count_ = blockCount;
}

void FileBlockStore::sync() {
    file_.flush();
    if (!file_) {
        throw TapeError("failed to flush tape partition: " + path_.string());
    }
}

void FileBlockStore::overwriteBlock(std::uint64_t block, const Bytes& blockData) {
    if (blockData.size() != static_cast<std::size_t>(block_size_)) {
        throw TapeError("overwriteBlock received a block with the wrong fixed size");
    }
    if (block > block_count_) {
        throw TapeError("cannot overwrite a non-contiguous tape block position");
    }
    file_.seekp(static_cast<std::streamoff>(
                    block * static_cast<std::uint64_t>(block_size_)),
                std::ios::beg);
    file_.write(reinterpret_cast<const char*>(blockData.data()),
                static_cast<std::streamsize>(blockData.size()));
    if (!file_) {
        throw TapeError("failed to overwrite index block in " + path_.string());
    }
    if (block == block_count_) {
        ++block_count_;
    }
}

Bytes readContiguousBlocks(const IBlockStore& store,
                           std::uint64_t startBlock,
                           std::uint32_t byteOffset,
                           std::uint64_t count) {
    if (count == 0) {
        return {};
    }
    const std::uint32_t blockSize = store.blockSize();
    if (byteOffset >= blockSize) {
        throw TapeError("byte offset is outside a fixed tape block");
    }

    Bytes result(static_cast<std::size_t>(count));
    std::uint64_t remaining = count;
    std::uint64_t blockPosition = startBlock;
    std::uint32_t offset = byteOffset;
    std::size_t outputPosition = 0;

    while (remaining > 0) {
        const Bytes block = store.readBlock(blockPosition);
        const std::uint32_t available = blockSize - offset;
        const std::uint64_t take =
            std::min(remaining, static_cast<std::uint64_t>(available));
        if (take == 0 || take > static_cast<std::uint64_t>(block.size() - offset)) {
            throw TapeError("contiguous tape read crossed an invalid block boundary");
        }
        std::memcpy(result.data() + outputPosition,
                    block.data() + offset,
                    static_cast<std::size_t>(take));
        outputPosition += static_cast<std::size_t>(take);
        remaining -= take;
        ++blockPosition;
        offset = 0;
    }
    return result;
}

TapePartition::TapePartition(IBlockStore& store, PartitionId partition)
    : store_(store), partition_(partition), block_size_(store.blockSize()) {
    requireBlockSize(block_size_);
}

PartitionId TapePartition::id() const {
    return partition_;
}

std::uint32_t TapePartition::blockSize() const {
    return block_size_;
}

std::uint64_t TapePartition::blockCount() const {
    return store_.blockCount();
}

IBlockStore& TapePartition::store() const {
    return store_;
}

Bytes TapePartition::readBlock(std::uint64_t block) const {
    return store_.readBlock(block);
}

void TapePartition::appendBlock(const Bytes& block) {
    if (block.size() != static_cast<std::size_t>(block_size_)) {
        throw TapeError("tape block size does not match partition block size");
    }
    store_.appendBlock(block);
}

void TapePartition::writeBlockAt(std::uint64_t blockPosition, const Bytes& blockData) {
    if (blockPosition != store_.blockCount()) {
        throw IllegalWriteError(
            "random middle overwrite is forbidden; data partition is append-only");
    }
    appendBlock(blockData);
}

std::uint64_t TapePartition::appendAlignedPayload(const Bytes& payload) {
    const std::uint64_t startBlock = store_.blockCount();
    if (payload.empty()) {
        return startBlock;
    }

    std::size_t offset = 0;
    while (offset < payload.size()) {
        const std::size_t chunk = std::min<std::size_t>(
            static_cast<std::size_t>(block_size_), payload.size() - offset);
        Bytes block = zeroBlock(block_size_);
        std::memcpy(block.data(), payload.data() + offset, chunk);
        store_.appendBlock(block);
        offset += chunk;
    }
    return startBlock;
}

void TapePartition::appendFilemark() {
    Bytes block = zeroBlock(block_size_);
    writeU32At(block, 0, kFilemarkMagic);
    writeU16At(block, 4, kWireFormatVersion);
    writeU16At(block, 6, 32);
    writeU64At(block, 8, store_.blockCount());
    const std::uint32_t crc = crc32Checksum(block.data(), 16);
    writeU32At(block, 16, crc);
    store_.appendBlock(block);
}

bool TapePartition::isFilemarkBlock(std::uint64_t block) const {
    if (block >= store_.blockCount() || block_size_ < 32) {
        return false;
    }
    const Bytes raw = store_.readBlock(block);
    if (readU32At(raw, 0) != kFilemarkMagic) {
        return false;
    }
    if (readU16At(raw, 4) != kWireFormatVersion || readU16At(raw, 6) != 32) {
        return false;
    }
    const std::uint64_t sequence = readU64At(raw, 8);
    const std::uint32_t storedCrc = readU32At(raw, 16);
    if (crc32Checksum(raw.data(), 16) != storedCrc) {
        return false;
    }
    return sequence == block;
}

std::vector<std::uint64_t> TapePartition::filemarkPositions() const {
    std::vector<std::uint64_t> positions;
    for (std::uint64_t block = 0; block < store_.blockCount(); ++block) {
        if (isFilemarkBlock(block)) {
            positions.push_back(block);
        }
    }
    return positions;
}

Bytes TapePartition::readContiguous(std::uint64_t startBlock,
                                    std::uint32_t byteOffset,
                                    std::uint64_t count) const {
    return readContiguousBlocks(store_, startBlock, byteOffset, count);
}

TapeLocation TapePartition::locate(std::uint64_t block, std::uint32_t byteOffset) const {
    if (block > store_.blockCount()) {
        throw TapeError("locate position is beyond end of partition");
    }
    if (byteOffset >= block_size_) {
        throw TapeError("locate byte offset is outside a fixed block");
    }
    if (block == store_.blockCount() && byteOffset != 0) {
        throw TapeError("end-of-partition location cannot have a byte offset");
    }
    return TapeLocation{partition_, block, byteOffset};
}

void TapePartition::truncateToBlocks(std::uint64_t blockCount) {
    store_.truncateToBlocks(blockCount);
}

void TapePartition::sync() {
    store_.sync();
}

IndexPartition::IndexPartition(IMutableBlockStore& store)
    : store_(store), block_size_(store.blockSize()) {
    requireBlockSize(block_size_);
}

std::uint32_t IndexPartition::blockSize() const {
    return block_size_;
}

std::uint64_t IndexPartition::blockCount() const {
    return store_.blockCount();
}

IMutableBlockStore& IndexPartition::store() const {
    return store_;
}

void IndexPartition::writeAlignedPayload(const Bytes& payload) {
    const std::uint64_t payloadSize = static_cast<std::uint64_t>(payload.size());
    const std::uint64_t blockSize = static_cast<std::uint64_t>(block_size_);
    const std::uint64_t requiredBlocks =
        (payloadSize + blockSize - 1) / blockSize;
    const std::uint64_t oldBlocks = store_.blockCount();

    for (std::uint64_t block = 0; block < requiredBlocks; ++block) {
        Bytes blockData = zeroBlock(block_size_);
        const std::uint64_t begin = block * blockSize;
        const std::size_t chunk = static_cast<std::size_t>(
            std::min(blockSize, payloadSize - begin));
        std::memcpy(blockData.data(), payload.data() + begin, chunk);
        store_.overwriteBlock(block, blockData);
    }

    for (std::uint64_t block = requiredBlocks; block < oldBlocks; ++block) {
        store_.overwriteBlock(block, zeroBlock(block_size_));
    }
    store_.sync();
}

Bytes IndexPartition::readContiguous(std::uint64_t startBlock,
                                     std::uint32_t byteOffset,
                                     std::uint64_t count) const {
    return readContiguousBlocks(store_, startBlock, byteOffset, count);
}

TapeLocation IndexPartition::locate(std::uint64_t block, std::uint32_t byteOffset) const {
    if (block > store_.blockCount()) {
        throw TapeError("index locate position is beyond end of partition");
    }
    if (byteOffset >= block_size_) {
        throw TapeError("index locate byte offset is outside a fixed block");
    }
    return TapeLocation{PartitionId::Index, block, byteOffset};
}

void IndexPartition::sync() {
    store_.sync();
}

TapeMedia::TapeMedia(std::unique_ptr<IBlockStore> dataStore,
                     std::unique_ptr<IMutableBlockStore> indexStore,
                     std::uint32_t blockSize)
    : data_store_(std::move(dataStore)),
      index_store_(std::move(indexStore)),
      data(*data_store_, PartitionId::Data),
      index(*index_store_) {
    if (data_store_->blockSize() != blockSize ||
        index_store_->blockSize() != blockSize) {
        throw TapeError("data and index partitions must use the same fixed block size");
    }
}

TapeMedia TapeMedia::inMemory(std::uint32_t blockSize) {
    return TapeMedia(std::make_unique<MemoryBlockStore>(blockSize),
                     std::make_unique<MemoryBlockStore>(blockSize),
                     blockSize);
}

TapeMedia TapeMedia::openFiles(const std::filesystem::path& directory,
                                std::uint32_t blockSize) {
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
        throw TapeError("cannot create tape directory: " + directory.string());
    }

    auto dataStore = std::make_unique<FileBlockStore>(directory / "data.part", blockSize);
    auto indexStore = std::make_unique<FileBlockStore>(directory / "index.part", blockSize);
    return TapeMedia(std::move(dataStore), std::move(indexStore), blockSize);
}

std::unique_ptr<TapeMedia> TapeMedia::createFileMedia(
    const std::filesystem::path& directory, std::uint32_t blockSize) {
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
        throw TapeError("cannot create tape directory: " + directory.string());
    }

    auto dataStore = std::make_unique<FileBlockStore>(directory / "data.part", blockSize);
    auto indexStore = std::make_unique<FileBlockStore>(directory / "index.part", blockSize);
    return std::make_unique<TapeMedia>(std::move(dataStore),
                                       std::move(indexStore),
                                       blockSize);
}

TapeLocation TapeMedia::locate(PartitionId partition,
                                std::uint64_t block,
                                std::uint32_t byteOffset) const {
    if (partition == PartitionId::Data) {
        return data.locate(block, byteOffset);
    }
    return index.locate(block, byteOffset);
}

} // namespace lto_archive

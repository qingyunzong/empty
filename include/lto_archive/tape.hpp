#ifndef LTO_ARCHIVE_TAPE_HPP
#define LTO_ARCHIVE_TAPE_HPP

#include "lto_archive/errors.hpp"
#include "lto_archive/wire.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace lto_archive {

enum class PartitionId : std::uint8_t {
    Data = 0,
    Index = 1,
};

struct TapeLocation {
    PartitionId partition;
    std::uint64_t block;
    std::uint32_t byte_offset;
};

class IBlockStore {
public:
    virtual ~IBlockStore() = default;

    virtual std::uint32_t blockSize() const = 0;
    virtual std::uint64_t blockCount() const = 0;
    virtual void appendBlock(const Bytes& block) = 0;
    virtual Bytes readBlock(std::uint64_t block) const = 0;
    virtual void truncateToBlocks(std::uint64_t blockCount) = 0;
    virtual void sync() = 0;
};

class IMutableBlockStore : public IBlockStore {
public:
    virtual void overwriteBlock(std::uint64_t block, const Bytes& blockData) = 0;
};

class MemoryBlockStore final : public IMutableBlockStore {
public:
    explicit MemoryBlockStore(std::uint32_t blockSize);

    std::uint32_t blockSize() const override;
    std::uint64_t blockCount() const override;
    void appendBlock(const Bytes& block) override;
    Bytes readBlock(std::uint64_t block) const override;
    void truncateToBlocks(std::uint64_t blockCount) override;
    void sync() override;
    void overwriteBlock(std::uint64_t block, const Bytes& blockData) override;

private:
    std::uint32_t block_size_;
    std::vector<Bytes> blocks_;
};

class FileBlockStore final : public IMutableBlockStore {
public:
    FileBlockStore(std::filesystem::path path, std::uint32_t blockSize);
    ~FileBlockStore() override;

    FileBlockStore(const FileBlockStore&) = delete;
    FileBlockStore& operator=(const FileBlockStore&) = delete;

    std::uint32_t blockSize() const override;
    std::uint64_t blockCount() const override;
    void appendBlock(const Bytes& block) override;
    Bytes readBlock(std::uint64_t block) const override;
    void truncateToBlocks(std::uint64_t blockCount) override;
    void sync() override;
    void overwriteBlock(std::uint64_t block, const Bytes& blockData) override;

private:
    std::filesystem::path path_;
    mutable std::fstream file_;
    std::uint32_t block_size_;
    std::uint64_t block_count_;
};

Bytes readContiguousBlocks(const IBlockStore& store,
                           std::uint64_t startBlock,
                           std::uint32_t byteOffset,
                           std::uint64_t count);

class TapePartition {
public:
    TapePartition(IBlockStore& store, PartitionId partition);

    PartitionId id() const;
    std::uint32_t blockSize() const;
    std::uint64_t blockCount() const;
    IBlockStore& store() const;

    void appendBlock(const Bytes& block);
    void writeBlockAt(std::uint64_t blockPosition, const Bytes& blockData);
    std::uint64_t appendAlignedPayload(const Bytes& payload);

    void appendFilemark();
    bool isFilemarkBlock(std::uint64_t block) const;
    std::vector<std::uint64_t> filemarkPositions() const;

    Bytes readBlock(std::uint64_t block) const;
    Bytes readContiguous(std::uint64_t startBlock,
                         std::uint32_t byteOffset,
                         std::uint64_t count) const;
    TapeLocation locate(std::uint64_t block, std::uint32_t byteOffset = 0) const;

    void truncateToBlocks(std::uint64_t blockCount);
    void sync();

private:
    IBlockStore& store_;
    PartitionId partition_;
    std::uint32_t block_size_;
};

class IndexPartition {
public:
    explicit IndexPartition(IMutableBlockStore& store);

    std::uint32_t blockSize() const;
    std::uint64_t blockCount() const;
    IMutableBlockStore& store() const;

    void writeAlignedPayload(const Bytes& payload);
    Bytes readContiguous(std::uint64_t startBlock,
                         std::uint32_t byteOffset,
                         std::uint64_t count) const;
    TapeLocation locate(std::uint64_t block, std::uint32_t byteOffset = 0) const;
    void sync();

private:
    IMutableBlockStore& store_;
    std::uint32_t block_size_;
};

class TapeMedia {
public:
    TapeMedia(std::unique_ptr<IBlockStore> dataStore,
               std::unique_ptr<IMutableBlockStore> indexStore,
               std::uint32_t blockSize);

    static TapeMedia inMemory(std::uint32_t blockSize = 4096);
    static TapeMedia openFiles(const std::filesystem::path& directory,
                                std::uint32_t blockSize = 4096);
    static std::unique_ptr<TapeMedia> createFileMedia(const std::filesystem::path& directory,
                                                       std::uint32_t blockSize = 4096);

    TapeLocation locate(PartitionId partition,
                        std::uint64_t block,
                        std::uint32_t byteOffset = 0) const;

private:
    std::unique_ptr<IBlockStore> data_store_;
    std::unique_ptr<IMutableBlockStore> index_store_;

public:
    TapePartition data;
    IndexPartition index;
};

} // namespace lto_archive

#endif

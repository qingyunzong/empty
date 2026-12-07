#pragma once

#include <array>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace vdi {

class VdiError : public std::exception {
public:
    explicit VdiError(std::string message) : message_(std::move(message)) {}
    const char* what() const noexcept override { return message_.c_str(); }

private:
    std::string message_;
};

struct Uuid {
    static constexpr std::size_t kBytes = 16;
    std::array<uint8_t, kBytes> bytes{};

    bool operator==(const Uuid& other) const { return bytes == other.bytes; }
    bool operator!=(const Uuid& other) const { return bytes != other.bytes; }
    bool isZero() const;
    std::string toString() const;

    static Uuid zero() { return Uuid{}; }
    static Uuid make(uint32_t seed);
};

// Random-access byte medium. readAt/writeAt fully honor the requested length
// or throw VdiError. writeAt grows the medium when the write extends past EOF.
class IByteMedia {
public:
    virtual ~IByteMedia() = default;
    virtual std::uint64_t size() const = 0;
    virtual void readAt(std::uint64_t offset, void* buffer, std::uint64_t length) const = 0;
    virtual void writeAt(std::uint64_t offset, const void* buffer, std::uint64_t length) = 0;
};

enum class ImageType : std::uint32_t {
    Dynamic = 1,
    Fixed = 2,
    Differencing = 3,
};

// BAT entry states.
constexpr std::uint32_t kBlockFree = 0xFFFFFFFFu;  // unallocated: transparent fall-through
constexpr std::uint32_t kBlockZero = 0xFFFFFFFEu;  // explicit zero: barrier, blocks fall-through

// VDI 1.1 on-disk constants.
constexpr std::uint32_t kVdiSignature = 0xBEDA107Fu;
constexpr std::uint32_t kVdiVersion = 0x00010001u;
constexpr std::uint32_t kHeaderSectorCount = 1;
constexpr std::uint32_t kHeaderBytes = 512;
constexpr std::uint32_t kMinCbHeader = 336;

struct ImageGeometry {
    std::uint32_t cylinders = 0;
    std::uint32_t heads = 0;
    std::uint32_t sectors = 0;
    std::uint32_t sectorSize = 512;
};

// One parsed VDI image bound to its backing byte medium.
class VdiImage {
public:
    static std::shared_ptr<VdiImage> open(std::shared_ptr<IByteMedia> media);

    const Uuid& imageUuid() const { return image_uuid_; }
    const Uuid& parentUuid() const { return parent_uuid_; }
    ImageType imageType() const { return image_type_; }
    std::uint32_t blockSize() const { return block_size_; }
    std::uint32_t blockCount() const { return block_count_; }
    std::uint64_t virtualSize() const { return virtual_size_; }
    std::uint64_t dataOffset() const { return offset_data_; }
    std::uint64_t batOffset() const { return offset_blocks_; }

    // Raw BAT entry for a virtual block. Throws when block is out of range.
    std::uint32_t batEntry(std::uint32_t virtual_block) const;

    // Read one whole physical block into dst (block_size_ bytes).
    void readPhysicalBlock(std::uint32_t physical_block, void* dst) const;
    // Write one whole physical block from src.
    void writePhysicalBlock(std::uint32_t physical_block, const void* src);

    std::uint32_t readBat(std::uint32_t virtual_block) const;
    void writeBat(std::uint32_t virtual_block, std::uint32_t entry);

    // Allocate a fresh physical block, extending the backing medium as needed.
    std::uint32_t allocatePhysicalBlock();
    // Return a physical block to the free list and shrink cBlocksAllocated.
    void releasePhysicalBlock(std::uint32_t physical_block);

    IByteMedia& media() const { return *media_; }

private:
    VdiImage() = default;
    friend class VdiChain;

    void parseHeader();
    void loadBat();
    void persistBatEntry(std::uint32_t virtual_block);
    void persistAllocatedCount();

    std::shared_ptr<IByteMedia> media_;

    ImageType image_type_ = ImageType::Dynamic;
    std::uint64_t virtual_size_ = 0;    // exposed guest capacity
    std::uint32_t block_size_ = 0;
    std::uint32_t block_count_ = 0;     // total virtual blocks
    std::uint32_t blocks_allocated_ = 0;
    std::uint64_t offset_blocks_ = 0;
    std::uint64_t offset_data_ = 0;
    Uuid image_uuid_;
    Uuid parent_uuid_;

    std::vector<uint32_t> bat_;
    std::vector<uint32_t> free_blocks_; // physical block indices available for reuse
};

// Ordered chain: base first, top (writable) last. Reads traverse from the top
// toward the base; writes always allocate on the top image via copy-on-write.
class VdiChain {
public:
    static VdiChain open(std::vector<std::shared_ptr<IByteMedia>> media_chain);

    // Reads length bytes at offset. Bytes past virtual capacity read as zero
    // (holes at the end of the virtual disk). Throws only for bad media I/O.
    std::uint64_t readAt(std::uint64_t offset, void* buffer, std::uint64_t length) const;
    // Writes length bytes at offset. Throws VdiError when the write crosses the
    // virtual capacity or the top image is not writable.
    void writeAt(std::uint64_t offset, const void* buffer, std::uint64_t length);

    std::uint64_t virtualSize() const { return images_.front()->virtual_size_; }
    std::uint32_t blockSize() const { return images_.front()->block_size_; }
    std::size_t depth() const { return images_.size(); }
    VdiImage& imageAt(std::size_t level) { return *images_.at(level); }
    const VdiImage& imageAt(std::size_t level) const { return *images_.at(level); }
    VdiImage& top() { return *images_.back(); }

private:
    VdiChain() = default;
    void validateLinks();
    // Read an entire virtual block at level into dst (block_size_ bytes),
    // applying free/zero entry semantics and parent fall-through.
    void readBlock(std::size_t level, std::uint32_t virtual_block, void* dst) const;
    // Write one virtual block's full contents to the top image (CoW entry point).
    void writeTopBlock(std::uint32_t virtual_block, const std::vector<uint8_t>& block);

    std::vector<std::shared_ptr<VdiImage>> images_;
};

// Linear in-memory byte medium; the default backing store used by the tests.
class MemoryMedia : public IByteMedia {
public:
    MemoryMedia() = default;
    explicit MemoryMedia(std::vector<uint8_t> initial) : data_(std::move(initial)) {}

    std::uint64_t size() const override { return data_.size(); }
    void readAt(std::uint64_t offset, void* buffer, std::uint64_t length) const override;
    void writeAt(std::uint64_t offset, const void* buffer, std::uint64_t length) override;
    void resize(std::uint64_t new_size);
    const std::vector<uint8_t>& bytes() const { return data_; }

private:
    std::vector<uint8_t> data_;
};

struct CreateOptions {
    ImageType type = ImageType::Dynamic;
    std::uint32_t blockSize = 1024 * 1024;   // 1 MiB, VDI default
    std::uint64_t virtualSize = 0;
    Uuid imageUuid = Uuid::zero();
    Uuid parentUuid = Uuid::zero();
    ImageGeometry geometry{};
    bool preallocateFixed = true;            // fully allocate fixed images
};

// Format a fresh VDI image on the (usually empty) backing medium.
void createImage(IByteMedia& media, const CreateOptions& options);

} // namespace vdi

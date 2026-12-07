#include "vdi/vdi.hpp"

#include <algorithm>
#include <cstring>
#include <sstream>

namespace vdi {

namespace {

constexpr std::uint64_t kSectorSize = 512;

// VDI 1.1 little-endian header field offsets inside the 512-byte header.
constexpr std::uint32_t kOffSignature = 64;
constexpr std::uint32_t kOffVersion = 68;
constexpr std::uint32_t kOffCbHeader = 72;
constexpr std::uint32_t kOffImageType = 76;
constexpr std::uint32_t kOffImageFlags = 80;
constexpr std::uint32_t kOffOffsetBlocks = 340;
constexpr std::uint32_t kOffOffsetData = 344;
constexpr std::uint32_t kOffCylinders = 348;
constexpr std::uint32_t kOffHeads = 352;
constexpr std::uint32_t kOffSectors = 356;
constexpr std::uint32_t kOffCbSector = 360;
constexpr std::uint32_t kOffCbBlock = 364;
constexpr std::uint32_t kOffCbBlockExtra = 368;
constexpr std::uint32_t kOffCBlocks = 372;
constexpr std::uint32_t kOffCBlocksAllocated = 376;
constexpr std::uint32_t kOffUuidCreate = 380;
constexpr std::uint32_t kOffUuidModify = 396;
constexpr std::uint32_t kOffUuidLinkage = 412;
constexpr std::uint32_t kOffUuidParentModify = 428;
constexpr std::uint32_t kOffSizeCreation = 444;
constexpr std::uint32_t kOffSizeData = 452; // 8 bytes; header ends at 460

const char kPreHeaderText[] = "<<< Oracle VM VirtualBox Disk Image >>>\n";

std::uint32_t loadLe32(const uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t loadLe64(const uint8_t* p) {
    return static_cast<std::uint64_t>(loadLe32(p)) |
           (static_cast<std::uint64_t>(loadLe32(p + 4)) << 32);
}

void storeLe32(uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

void storeLe64(uint8_t* p, std::uint64_t v) {
    storeLe32(p, static_cast<std::uint32_t>(v));
    storeLe32(p + 4, static_cast<std::uint32_t>(v >> 32));
}

bool isPowerOfTwo(std::uint32_t v) {
    return v != 0 && (v & (v - 1)) == 0;
}

std::uint64_t alignUp(std::uint64_t v, std::uint64_t alignment) {
    return (v + alignment - 1) / alignment * alignment;
}

bool addOverflow(std::uint64_t a, std::uint64_t b) {
    return a > UINT64_MAX - b;
}

std::uint64_t splitMix64(std::uint64_t& state) {
    state += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

} // namespace

bool Uuid::isZero() const {
    return std::all_of(bytes.begin(), bytes.end(),
                       [](uint8_t b) { return b == 0; });
}

std::string Uuid::toString() const {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(36);
    for (std::size_t i = 0; i < kBytes; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            out.push_back('-');
        }
        out.push_back(kHex[(bytes[i] >> 4) & 0x0F]);
        out.push_back(kHex[bytes[i] & 0x0F]);
    }
    return out;
}

Uuid Uuid::make(uint32_t seed) {
    Uuid uuid;
    std::uint64_t state =
        0x123456789ABCDEF0ULL ^ (static_cast<std::uint64_t>(seed) * 0x9E3779B1u);
    for (std::size_t i = 0; i < kBytes; i += 8) {
        std::uint64_t value = splitMix64(state);
        std::memcpy(uuid.bytes.data() + i, &value, 8);
    }
    return uuid;
}

void MemoryMedia::readAt(std::uint64_t offset, void* buffer,
                         std::uint64_t length) const {
    if (addOverflow(offset, length) || offset + length > data_.size()) {
        throw VdiError("MemoryMedia: read beyond end of medium");
    }
    if (length != 0) {
        std::memcpy(buffer, data_.data() + static_cast<std::size_t>(offset),
                    static_cast<std::size_t>(length));
    }
}

void MemoryMedia::writeAt(std::uint64_t offset, const void* buffer,
                          std::uint64_t length) {
    if (length == 0) {
        return;
    }
    if (addOverflow(offset, length)) {
        throw VdiError("MemoryMedia: write offset overflow");
    }
    if (offset + length > data_.size()) {
        data_.resize(static_cast<std::size_t>(offset + length), 0);
    }
    std::memcpy(data_.data() + static_cast<std::size_t>(offset), buffer,
                static_cast<std::size_t>(length));
}

void MemoryMedia::resize(std::uint64_t new_size) {
    data_.resize(static_cast<std::size_t>(new_size), 0);
}

void createImage(IByteMedia& media, const CreateOptions& options) {
    if (!isPowerOfTwo(options.blockSize) || options.blockSize < 512) {
        throw VdiError("createImage: block size must be a power of two >= 512");
    }
    if (options.virtualSize == 0) {
        throw VdiError("createImage: virtual size must be non-zero");
    }
    if (options.type != ImageType::Dynamic && options.type != ImageType::Fixed &&
        options.type != ImageType::Differencing) {
        throw VdiError("createImage: invalid image type");
    }

    Uuid image_uuid = options.imageUuid;
    if (image_uuid.isZero()) {
        image_uuid =
            Uuid::make(static_cast<uint32_t>(options.virtualSize ^ options.blockSize));
    }
    Uuid parent_uuid = options.parentUuid;
    if (options.type == ImageType::Differencing) {
        if (parent_uuid.isZero()) {
            throw VdiError(
                "createImage: differencing image requires a parent UUID");
        }
    } else {
        parent_uuid = Uuid::zero();
    }
    if (!parent_uuid.isZero() && parent_uuid == image_uuid) {
        throw VdiError(
            "createImage: image UUID and parent UUID must differ");
    }

    const std::uint64_t block_size = options.blockSize;
    const std::uint64_t block_count64 =
        (options.virtualSize + block_size - 1) / block_size;
    if (block_count64 > UINT32_MAX) {
        throw VdiError("createImage: block count exceeds 32-bit range");
    }
    const auto block_count = static_cast<std::uint32_t>(block_count64);

    const std::uint64_t bat_bytes = block_count64 * 4;
    const std::uint64_t offset_blocks = kHeaderBytes;
    const std::uint64_t offset_data =
        alignUp(offset_blocks + bat_bytes, block_size);
    const std::uint64_t data_bytes = block_count64 * block_size;
    if (addOverflow(offset_data, data_bytes)) {
        throw VdiError("createImage: image layout overflow");
    }
    const std::uint64_t image_size = offset_data + data_bytes;

    std::vector<uint8_t> header(kHeaderBytes, 0);
    const std::size_t text_len = sizeof(kPreHeaderText) - 1;
    std::memcpy(header.data(), kPreHeaderText, text_len);
    header[63] = '\n';

    storeLe32(header.data() + kOffSignature, kVdiSignature);
    storeLe32(header.data() + kOffVersion, kVdiVersion);
    storeLe32(header.data() + kOffCbHeader, 400);
    storeLe32(header.data() + kOffImageType,
              static_cast<std::uint32_t>(options.type));
    storeLe32(header.data() + kOffImageFlags, 0);
    storeLe32(header.data() + kOffOffsetBlocks,
              static_cast<std::uint32_t>(offset_blocks / kSectorSize));
    storeLe32(header.data() + kOffOffsetData,
              static_cast<std::uint32_t>(offset_data / kSectorSize));
    storeLe32(header.data() + kOffCylinders, options.geometry.cylinders);
    storeLe32(header.data() + kOffHeads, options.geometry.heads);
    storeLe32(header.data() + kOffSectors, options.geometry.sectors);
    storeLe32(header.data() + kOffCbSector,
              options.geometry.sectorSize == 0 ? 512
                                              : options.geometry.sectorSize);
    storeLe32(header.data() + kOffCbBlock, options.blockSize);
    storeLe32(header.data() + kOffCbBlockExtra, 0);
    storeLe32(header.data() + kOffCBlocks, block_count);

    const bool preallocate =
        options.type == ImageType::Fixed && options.preallocateFixed;
    const std::uint32_t blocks_allocated = preallocate ? block_count : 0;
    storeLe32(header.data() + kOffCBlocksAllocated, blocks_allocated);

    std::memcpy(header.data() + kOffUuidCreate, image_uuid.bytes.data(),
                Uuid::kBytes);
    std::memcpy(header.data() + kOffUuidModify, image_uuid.bytes.data(),
                Uuid::kBytes);
    std::memcpy(header.data() + kOffUuidLinkage, parent_uuid.bytes.data(),
                Uuid::kBytes);

    storeLe64(header.data() + kOffSizeCreation, image_size);
    storeLe64(header.data() + kOffSizeData, options.virtualSize);

    media.writeAt(0, header.data(), header.size());

    std::vector<uint8_t> bat(static_cast<std::size_t>(bat_bytes));
    for (std::uint32_t i = 0; i < block_count; ++i) {
        storeLe32(bat.data() + static_cast<std::size_t>(i) * 4,
                  preallocate ? i : kBlockFree);
    }
    media.writeAt(offset_blocks, bat.data(), bat.size());

    if (preallocate) {
        const std::vector<uint8_t> zeros(static_cast<std::size_t>(data_bytes), 0);
        media.writeAt(offset_data, zeros.data(), zeros.size());
    }
}

std::shared_ptr<VdiImage> VdiImage::open(
    std::shared_ptr<IByteMedia> media) {
    if (!media) {
        throw VdiError("VdiImage::open: null media");
    }
    auto image = std::shared_ptr<VdiImage>(new VdiImage());
    image->media_ = std::move(media);
    image->parseHeader();
    image->loadBat();
    return image;
}

void VdiImage::parseHeader() {
    if (media_->size() < kHeaderBytes) {
        throw VdiError("VDI header: media smaller than 512 bytes");
    }
    std::vector<uint8_t> header(kHeaderBytes);
    media_->readAt(0, header.data(), header.size());

    if (loadLe32(header.data() + kOffSignature) != kVdiSignature) {
        std::ostringstream os;
        os << "VDI header: bad signature 0x" << std::hex
           << loadLe32(header.data() + kOffSignature);
        throw VdiError(os.str());
    }
    if (loadLe32(header.data() + kOffVersion) != kVdiVersion) {
        throw VdiError(
            "VDI header: unsupported version (only VDI 1.1 is accepted)");
    }

    const std::uint32_t cb_header = loadLe32(header.data() + kOffCbHeader);
    if (cb_header < kMinCbHeader) {
        throw VdiError("VDI header: cbHeader too small for VDI 1.1 layout");
    }

    const std::uint32_t raw_type =
        loadLe32(header.data() + kOffImageType);
    if (raw_type < 1 || raw_type > 3) {
        throw VdiError("VDI header: invalid image type");
    }
    image_type_ = static_cast<ImageType>(raw_type);

    block_size_ = loadLe32(header.data() + kOffCbBlock);
    if (!isPowerOfTwo(block_size_) || block_size_ < kSectorSize) {
        throw VdiError("VDI header: block size must be a power of two >= 512");
    }
    if (loadLe32(header.data() + kOffCbBlockExtra) != 0) {
        throw VdiError("VDI header: non-zero extra block size is unsupported");
    }

    block_count_ = loadLe32(header.data() + kOffCBlocks);
    blocks_allocated_ = loadLe32(header.data() + kOffCBlocksAllocated);
    if (block_count_ == 0) {
        throw VdiError("VDI header: block count must be non-zero");
    }

    const std::uint64_t blocks_sector =
        loadLe32(header.data() + kOffOffsetBlocks);
    const std::uint64_t data_sector =
        loadLe32(header.data() + kOffOffsetData);
    if (blocks_sector == 0 || data_sector == 0) {
        throw VdiError("VDI header: BAT/data offsets must be non-zero");
    }
    offset_blocks_ = blocks_sector * kSectorSize;
    offset_data_ = data_sector * kSectorSize;

    const std::uint64_t bat_bytes =
        static_cast<std::uint64_t>(block_count_) * 4;
    if (addOverflow(offset_blocks_, bat_bytes) ||
        offset_blocks_ + bat_bytes > offset_data_) {
        throw VdiError("VDI header: BAT overlaps header or data region");
    }
    if (offset_blocks_ < kHeaderBytes) {
        throw VdiError("VDI header: BAT offset overlaps the 512-byte header");
    }
    if (offset_data_ < offset_blocks_ + bat_bytes) {
        throw VdiError("VDI header: data offset precedes end of BAT");
    }

    virtual_size_ = loadLe64(header.data() + kOffSizeData);
    if (virtual_size_ == 0) {
        throw VdiError("VDI header: virtual capacity must be non-zero");
    }
    const std::uint64_t expected_blocks =
        (virtual_size_ + block_size_ - 1) / block_size_;
    if (expected_blocks != block_count_) {
        throw VdiError(
            "VDI header: block count inconsistent with virtual size/block size");
    }

    const std::uint64_t needed_data =
        static_cast<std::uint64_t>(block_count_) * block_size_;
    if (addOverflow(offset_data_, needed_data)) {
        throw VdiError("VDI header: data region overflows 64-bit range");
    }

    std::memcpy(image_uuid_.bytes.data(), header.data() + kOffUuidCreate,
                Uuid::kBytes);
    std::memcpy(parent_uuid_.bytes.data(), header.data() + kOffUuidLinkage,
                Uuid::kBytes);
    if (image_uuid_.isZero()) {
        throw VdiError("VDI header: image UUID must not be zero");
    }
    if (image_type_ == ImageType::Differencing) {
        if (parent_uuid_.isZero()) {
            throw VdiError(
                "VDI header: differencing image must carry a parent UUID");
        }
        if (parent_uuid_ == image_uuid_) {
            throw VdiError(
                "VDI header: parent UUID equals image UUID (self reference)");
        }
    } else if (!parent_uuid_.isZero()) {
        throw VdiError(
            "VDI header: base image must carry a zero parent UUID");
    }

    // Sparse dynamic/differencing media may contain only header + BAT until
    // blocks are allocated; each mapped block is still bounds-checked in
    // loadBat(), and writes grow the medium through IByteMedia::writeAt.
    if (media_->size() < offset_blocks_ + bat_bytes) {
        throw VdiError("VDI header: backing media too small for header and BAT");
    }
    // Note: sizeCreation is the fully-expanded image size; sparse dynamic and
    // differencing media are allowed to be smaller until blocks are written.
}

void VdiImage::loadBat() {
    bat_.assign(block_count_, kBlockFree);
    std::vector<uint8_t> raw(static_cast<std::size_t>(block_count_) * 4);
    media_->readAt(offset_blocks_, raw.data(), raw.size());

    std::vector<bool> physical_used(block_count_, false);
    std::uint32_t used_count = 0;
    for (std::uint32_t vblock = 0; vblock < block_count_; ++vblock) {
        const std::uint32_t entry =
            loadLe32(raw.data() + static_cast<std::size_t>(vblock) * 4);
        if (entry == kBlockFree || entry == kBlockZero) {
            bat_[vblock] = entry;
            continue;
        }
        if (entry >= block_count_) {
            throw VdiError(
                "VDI BAT: physical block index out of range");
        }
        if (physical_used[entry]) {
            throw VdiError("VDI BAT: duplicate physical block mapping");
        }
        physical_used[entry] = true;
        bat_[vblock] = entry;
        ++used_count;

        const std::uint64_t block_start =
            offset_data_ + static_cast<std::uint64_t>(entry) * block_size_;
        if (addOverflow(block_start, block_size_) ||
            block_start + block_size_ > media_->size()) {
            throw VdiError(
                "VDI BAT: mapped physical block extends beyond media");
        }
    }

    if (blocks_allocated_ != 0 && blocks_allocated_ != used_count) {
        throw VdiError(
            "VDI BAT: cBlocksAllocated disagrees with live mappings");
    }
    blocks_allocated_ = used_count;

    // Descending order so back() yields the smallest unused physical index,
    // keeping early allocations dense starting at the data region.
    free_blocks_.clear();
    for (std::uint32_t pblock = block_count_; pblock > 0; --pblock) {
        if (!physical_used[pblock - 1]) {
            free_blocks_.push_back(pblock - 1);
        }
    }
}

std::uint32_t VdiImage::batEntry(std::uint32_t virtual_block) const {
    if (virtual_block >= block_count_) {
        throw VdiError("batEntry: virtual block out of range");
    }
    return bat_[virtual_block];
}

std::uint32_t VdiImage::readBat(std::uint32_t virtual_block) const {
    return batEntry(virtual_block);
}

void VdiImage::persistBatEntry(std::uint32_t virtual_block) {
    uint8_t raw[4];
    storeLe32(raw, bat_[virtual_block]);
    media_->writeAt(offset_blocks_ + static_cast<std::uint64_t>(virtual_block) * 4,
                    raw, sizeof(raw));
}

void VdiImage::persistAllocatedCount() {
    uint8_t raw[4];
    storeLe32(raw, blocks_allocated_);
    media_->writeAt(kOffCBlocksAllocated, raw, sizeof(raw));
}

void VdiImage::writeBat(std::uint32_t virtual_block, std::uint32_t entry) {
    if (virtual_block >= block_count_) {
        throw VdiError("writeBat: virtual block out of range");
    }
    if (entry != kBlockFree && entry != kBlockZero && entry >= block_count_) {
        throw VdiError("writeBat: physical block index out of range");
    }
    bat_[virtual_block] = entry;
    persistBatEntry(virtual_block);
}

void VdiImage::readPhysicalBlock(std::uint32_t physical_block, void* dst) const {
    if (physical_block >= block_count_) {
        throw VdiError("readPhysicalBlock: physical block out of range");
    }
    const std::uint64_t start =
        offset_data_ + static_cast<std::uint64_t>(physical_block) * block_size_;
    media_->readAt(start, dst, block_size_);
}

void VdiImage::writePhysicalBlock(std::uint32_t physical_block,
                                  const void* src) {
    if (physical_block >= block_count_) {
        throw VdiError("writePhysicalBlock: physical block out of range");
    }
    const std::uint64_t start =
        offset_data_ + static_cast<std::uint64_t>(physical_block) * block_size_;
    media_->writeAt(start, src, block_size_);
}

std::uint32_t VdiImage::allocatePhysicalBlock() {
    if (free_blocks_.empty()) {
        throw VdiError(
            "allocatePhysicalBlock: image has no free physical blocks");
    }
    const std::uint32_t physical = free_blocks_.back();
    free_blocks_.pop_back();
    ++blocks_allocated_;
    persistAllocatedCount();
    return physical;
}

void VdiImage::releasePhysicalBlock(std::uint32_t physical_block) {
    if (physical_block >= block_count_) {
        throw VdiError("releasePhysicalBlock: physical block out of range");
    }
    if (blocks_allocated_ == 0) {
        throw VdiError(
            "releasePhysicalBlock: no allocated blocks remain");
    }
    if (std::find(free_blocks_.begin(), free_blocks_.end(), physical_block) ==
        free_blocks_.end()) {
        free_blocks_.push_back(physical_block);
    }
    --blocks_allocated_;
    persistAllocatedCount();
}

VdiChain VdiChain::open(
    std::vector<std::shared_ptr<IByteMedia>> media_chain) {
    if (media_chain.empty()) {
        throw VdiError("VdiChain::open: media chain must not be empty");
    }
    VdiChain chain;
    chain.images_.reserve(media_chain.size());
    for (auto& media : media_chain) {
        chain.images_.push_back(VdiImage::open(std::move(media)));
    }
    chain.validateLinks();
    return chain;
}

void VdiChain::validateLinks() {
    const VdiImage& base = *images_.front();
    if (base.image_type_ == ImageType::Differencing) {
        throw VdiError(
            "VDI chain: bottom image must not be a differencing image");
    }

    std::vector<Uuid> seen;
    seen.reserve(images_.size());
    for (const auto& image : images_) {
        const Uuid& uuid = image->image_uuid_;
        if (std::find(seen.begin(), seen.end(), uuid) != seen.end()) {
            throw VdiError(
                "VDI chain: duplicated image UUID forms a reference cycle");
        }
        seen.push_back(uuid);
    }

    for (std::size_t i = 1; i < images_.size(); ++i) {
        const VdiImage& child = *images_[i];
        const VdiImage& parent = *images_[i - 1];

        if (child.image_type_ != ImageType::Differencing) {
            throw VdiError(
                "VDI chain: every non-bottom image must be differencing");
        }
        if (child.parent_uuid_ != parent.image_uuid_) {
            throw VdiError(
                "VDI chain: broken UUID linkage between parent and child");
        }
        if (child.virtual_size_ != parent.virtual_size_) {
            throw VdiError(
                "VDI chain: virtual capacity differs between parent and child");
        }
        if (child.block_size_ != parent.block_size_) {
            throw VdiError(
                "VDI chain: block size differs between parent and child");
        }
        if (child.block_count_ != parent.block_count_) {
            throw VdiError(
                "VDI chain: block count differs between parent and child");
        }
    }
}

void VdiChain::readBlock(std::size_t level, std::uint32_t virtual_block,
                         void* dst) const {
    const VdiImage& image = *images_[level];
    const std::uint32_t entry = image.bat_[virtual_block];

    if (entry == kBlockZero) {
        // Explicit zero barrier: never fall through to the parent.
        std::memset(dst, 0, image.block_size_);
        return;
    }
    if (entry == kBlockFree) {
        // Unallocated: transparent fall-through; base holes read as zeros.
        if (level == 0) {
            std::memset(dst, 0, image.block_size_);
        } else {
            readBlock(level - 1, virtual_block, dst);
        }
        return;
    }
    image.readPhysicalBlock(entry, dst);
}

std::uint64_t VdiChain::readAt(std::uint64_t offset, void* buffer,
                               std::uint64_t length) const {
    if (length == 0) {
        return 0;
    }
    const std::uint64_t capacity = virtualSize();
    const std::uint64_t readable =
        offset >= capacity ? 0 : std::min(length, capacity - offset);
    if (readable == 0) {
        std::memset(buffer, 0, static_cast<std::size_t>(length));
        return 0;
    }

    const std::uint32_t block_size = blockSize();
    const std::size_t top_level = images_.size() - 1;
    auto* out = static_cast<uint8_t*>(buffer);
    std::vector<uint8_t> block_buffer;

    std::uint64_t done = 0;
    while (done < readable) {
        const std::uint64_t pos = offset + done;
        const std::uint32_t virtual_block =
            static_cast<std::uint32_t>(pos / block_size);
        const std::uint32_t in_block =
            static_cast<std::uint32_t>(pos % block_size);
        const std::uint64_t chunk =
            std::min<std::uint64_t>(readable - done, block_size - in_block);

        if (in_block == 0 && chunk == block_size) {
            readBlock(top_level, virtual_block, out + done);
        } else {
            block_buffer.assign(block_size, 0);
            readBlock(top_level, virtual_block, block_buffer.data());
            std::memcpy(out + done, block_buffer.data() + in_block,
                        static_cast<std::size_t>(chunk));
        }
        done += chunk;
    }
    if (done < length) {
        std::memset(out + done, 0, static_cast<std::size_t>(length - done));
    }
    return done;
}

void VdiChain::writeTopBlock(std::uint32_t virtual_block,
                             const std::vector<uint8_t>& block) {
    VdiImage& top = *images_.back();
    const std::uint32_t entry = top.bat_[virtual_block];
    const bool all_zero =
        std::all_of(block.begin(), block.end(),
                    [](uint8_t b) { return b == 0; });
    const bool has_parent = images_.size() > 1;

    if (all_zero) {
        if (has_parent) {
            // Explicit zero barrier: hide parent history without spending a
            // physical block, preventing stale-byte resurrection and bloat.
            if (entry != kBlockFree && entry != kBlockZero) {
                top.releasePhysicalBlock(entry);
            }
            top.writeBat(virtual_block, kBlockZero);
        } else {
            // Base image: a hole already reads back as zero.
            if (entry != kBlockFree && entry != kBlockZero) {
                top.releasePhysicalBlock(entry);
            }
            top.writeBat(virtual_block, kBlockFree);
        }
        return;
    }

    if (entry == kBlockFree || entry == kBlockZero) {
        // Copy-on-write: allocate a fresh physical block for this layer.
        const std::uint32_t physical = top.allocatePhysicalBlock();
        top.writePhysicalBlock(physical, block.data());
        top.writeBat(virtual_block, physical);
    } else {
        top.writePhysicalBlock(entry, block.data());
    }
}

void VdiChain::writeAt(std::uint64_t offset, const void* buffer,
                       std::uint64_t length) {
    if (length == 0) {
        return;
    }
    if (addOverflow(offset, length)) {
        throw VdiError("writeAt: offset + length overflows");
    }
    const std::uint64_t capacity = virtualSize();
    if (offset + length > capacity) {
        throw VdiError("writeAt: write crosses virtual disk capacity");
    }

    const std::uint32_t block_size = blockSize();
    const std::size_t top_level = images_.size() - 1;
    const auto* src = static_cast<const uint8_t*>(buffer);

    std::uint64_t done = 0;
    while (done < length) {
        const std::uint64_t pos = offset + done;
        const std::uint32_t virtual_block =
            static_cast<std::uint32_t>(pos / block_size);
        const std::uint32_t in_block =
            static_cast<std::uint32_t>(pos % block_size);
        const std::uint64_t chunk =
            std::min<std::uint64_t>(length - done, block_size - in_block);

        std::vector<uint8_t> block(block_size);
        if (in_block == 0 && chunk == block_size) {
            std::memcpy(block.data(), src + done, block_size);
        } else {
            // Fill using read semantics so CoW preserves untouched bytes,
            // including parent fall-through and zero barriers.
            readBlock(top_level, virtual_block, block.data());
            std::memcpy(block.data() + in_block, src + done,
                        static_cast<std::size_t>(chunk));
        }
        writeTopBlock(virtual_block, block);
        done += chunk;
    }
}

} // namespace vdi

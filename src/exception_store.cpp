#include "dm_snapshot/exception_store.hpp"

#include <cstring>
#include <limits>
#include <stdexcept>

namespace dmsnap {

namespace {

void putU32LE(std::uint8_t* out, std::uint32_t value) {
    out[0] = static_cast<std::uint8_t>(value & 0xFFu);
    out[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    out[2] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
    out[3] = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
}

std::uint32_t getU32LE(const std::uint8_t* in) {
    return static_cast<std::uint32_t>(in[0]) |
           (static_cast<std::uint32_t>(in[1]) << 8) |
           (static_cast<std::uint32_t>(in[2]) << 16) |
           (static_cast<std::uint32_t>(in[3]) << 24);
}

void putU64LE(std::uint8_t* out, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        out[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu);
    }
}

std::uint64_t getU64LE(const std::uint8_t* in) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(in[i]) << (8 * i);
    }
    return value;
}

HeaderInfo decodeHeader(const std::uint8_t* raw) {
    HeaderInfo info;
    std::memcpy(info.magic, raw, 8);
    info.version = getU32LE(raw + 8);
    info.flags = getU32LE(raw + 12);
    info.chunk_size = getU32LE(raw + 16);
    info.m = getU32LE(raw + 20);
    return info;
}

}  // namespace

std::uint64_t ExceptionStore::metaChunkIndex(std::uint32_t m,
                                            std::uint64_t region) {
    return 1 + region * (static_cast<std::uint64_t>(m) + 1);
}

std::uint64_t ExceptionStore::dataChunkIndex(std::uint32_t m,
                                             std::uint64_t region,
                                             std::uint32_t slot) {
    return metaChunkIndex(m, region) + 1 + static_cast<std::uint64_t>(slot);
}

std::size_t ExceptionStore::recordOffset(std::uint32_t chunk_size,
                                        std::uint32_t m,
                                        std::uint64_t region,
                                        std::uint32_t slot) {
    return static_cast<std::size_t>(metaChunkIndex(m, region)) * chunk_size +
           static_cast<std::size_t>(slot) * kEntrySize;
}

HeaderInfo ExceptionStore::readHeader(ByteDevice& device) {
    std::uint8_t raw[kHeaderFieldsBytes] = {};
    if (device.size() < kHeaderFieldsBytes) {
        throw DmsnapError("COW device is too small to hold the header");
    }
    device.readBytes(0, raw, kHeaderFieldsBytes);
    return decodeHeader(raw);
}

std::unique_ptr<ExceptionStore> ExceptionStore::format(
    ByteDevice& device, std::uint32_t chunk_size, std::uint32_t m) {
    if (chunk_size < kHeaderFieldsBytes) {
        throw DmsnapError("chunk_size must be at least 24 bytes");
    }
    if (m == 0) {
        throw DmsnapError("M must be non-zero");
    }
    if (static_cast<std::uint64_t>(m) * kEntrySize > chunk_size) {
        throw DmsnapError(
            "chunk_size is too small to hold M 16-byte exception records");
    }
    if (device.size() < chunk_size) {
        throw DmsnapError("COW device is too small for one header chunk");
    }

    auto store = std::unique_ptr<ExceptionStore>(
        new ExceptionStore(device, chunk_size, m));
    store->writeHeader();
    return store;
}

std::unique_ptr<ExceptionStore> ExceptionStore::open(
    ByteDevice& device, const OpenOptions& options, RecoveryReport* report) {
    if (device.size() < kHeaderFieldsBytes) {
        throw DmsnapError("COW device is too small to hold the header");
    }
    const HeaderInfo info = readHeader(device);
    const HeaderInfo expected_magic;
    if (std::memcmp(info.magic, expected_magic.magic, sizeof(info.magic)) != 0) {
        throw DmsnapError("bad COW header magic: not a dm-snapshot store");
    }
    if (info.version != kFormatVersion) {
        throw DmsnapError("unsupported COW header version");
    }
    if ((info.flags & kHeaderValidFlag) == 0) {
        throw DmsnapError("COW header valid flag is clear");
    }
    if (info.chunk_size < kHeaderFieldsBytes || info.m == 0 ||
        static_cast<std::uint64_t>(info.m) * kEntrySize > info.chunk_size) {
        throw DmsnapError("COW header geometry (chunk_size/M) is invalid");
    }
    if (device.size() < info.chunk_size) {
        throw DmsnapError("COW device is smaller than the persisted chunk_size");
    }

    auto store = std::unique_ptr<ExceptionStore>(
        new ExceptionStore(device, info.chunk_size, info.m));
    store->scanAndRecover(options, report);
    return store;
}

ExceptionStore::ExceptionStore(ByteDevice& device,
                               std::uint32_t chunk_size, std::uint32_t m)
    : device_(device),
      chunk_size_(chunk_size),
      m_(m),
      total_chunks_(device.size() / chunk_size) {}

void ExceptionStore::writeHeader() {
    std::vector<std::uint8_t> header_chunk(chunk_size_, 0);
    const HeaderInfo header;
    std::memcpy(header_chunk.data(), header.magic, sizeof(header.magic));
    putU32LE(header_chunk.data() + 8, kFormatVersion);
    putU32LE(header_chunk.data() + 12, kHeaderValidFlag);
    putU32LE(header_chunk.data() + 16, chunk_size_);
    putU32LE(header_chunk.data() + 20, m_);
    device_.writeBytes(0, header_chunk.data(), header_chunk.size());
    device_.flush();
}

SlotLocation ExceptionStore::makeLocation(std::uint64_t region,
                                          std::uint32_t slot) const {
    SlotLocation location;
    location.region = region;
    location.slot = slot;
    location.meta_chunk = metaChunkIndex(m_, region);
    location.data_chunk = dataChunkIndex(m_, region, slot);
    location.meta_offset =
        recordOffset(chunk_size_, m_, region, slot);
    return location;
}

std::size_t ExceptionStore::regionCount() const {
    std::size_t count = 0;
    for (std::uint64_t region = 0;; ++region) {
        const std::uint64_t meta_chunk = metaChunkIndex(m_, region);
        if (meta_chunk >
            static_cast<std::uint64_t>(
                std::numeric_limits<std::size_t>::max() / chunk_size_)) {
            break;
        }
        const std::size_t meta_offset =
            static_cast<std::size_t>(meta_chunk) * chunk_size_;
        if (meta_offset >= device_.size()) {
            break;
        }
        ++count;
        if (count > 1'000'000U) {
            throw DmsnapError("COW layout geometry exceeds sane region limit");
        }
    }
    return count;
}

std::size_t ExceptionStore::capacityEntries() const {
    return regionCount() * static_cast<std::size_t>(m_);
}

bool ExceptionStore::slotOccupied(const SlotLocation& location) const {
    for (const LiveEntry& live : table_) {
        if (live.slot.meta_offset == location.meta_offset) {
            return true;
        }
    }
    return false;
}

SlotLocation ExceptionStore::allocateSlot() const {
    const std::size_t regions = regionCount();
    for (std::size_t region = 0; region < regions; ++region) {
        for (std::uint32_t slot = 0; slot < m_; ++slot) {
            const SlotLocation location =
                makeLocation(static_cast<std::uint64_t>(region), slot);
            if (!slotOccupied(location)) {
                return location;
            }
        }
    }
    throw DmsnapError(
        "COW exception store full: no free metadata/data slot");
}

ExceptionEntry ExceptionStore::readRecord(
    const SlotLocation& location) const {
    std::uint8_t raw[kEntrySize] = {};
    device_.readBytes(location.meta_offset, raw, kEntrySize);
    return ExceptionEntry{getU64LE(raw), getU64LE(raw + 8)};
}

void ExceptionStore::insertIntoTable(const ExceptionEntry& entry,
                                     const SlotLocation& location) {
    table_.push_back(LiveEntry{entry, location});
    table_by_old_.emplace(entry.old_chunk, LiveEntry{entry, location});
}

void ExceptionStore::appendRecord(const SlotLocation& location,
                                  std::uint64_t old_chunk) {
    if (table_by_old_.find(old_chunk) != table_by_old_.end()) {
        throw DmsnapError(
            "refusing to append duplicate exception for old chunk");
    }
    const ExceptionEntry entry{old_chunk, location.data_chunk};
    std::uint8_t raw[kEntrySize];
    putU64LE(raw, entry.old_chunk);
    putU64LE(raw + 8, entry.new_chunk);
    device_.writeBytes(location.meta_offset, raw, kEntrySize);
    device_.flush();
    insertIntoTable(entry, location);
}

void ExceptionStore::zeroRecord(const SlotLocation& location) {
    bool found = false;
    std::uint64_t old_chunk = 0;
    for (auto it = table_.begin(); it != table_.end(); ++it) {
        if (it->slot.meta_offset == location.meta_offset) {
            old_chunk = it->entry.old_chunk;
            table_.erase(it);
            found = true;
            break;
        }
    }
    if (!found) {
        throw DmsnapError("zeroRecord: slot is not part of the live table");
    }
    table_by_old_.erase(old_chunk);

    const std::uint8_t zeros[kEntrySize] = {};
    device_.writeBytes(location.meta_offset, zeros, kEntrySize);
    device_.flush();
}

bool ExceptionStore::lookup(std::uint64_t old_chunk,
                            ExceptionEntry& result) const {
    auto it = table_by_old_.find(old_chunk);
    if (it == table_by_old_.end()) {
        return false;
    }
    result = it->second.entry;
    return true;
}

bool ExceptionStore::hasException(std::uint64_t old_chunk) const {
    return table_by_old_.find(old_chunk) != table_by_old_.end();
}

SlotLocation ExceptionStore::locationOf(std::uint64_t old_chunk) const {
    auto it = table_by_old_.find(old_chunk);
    if (it == table_by_old_.end()) {
        throw DmsnapError("no exception recorded for old chunk");
    }
    return it->second.slot;
}

void ExceptionStore::scanAndRecover(const OpenOptions& options,
                                    RecoveryReport* report) {
    RecoveryReport local;

    for (std::uint64_t region = 0;; ++region) {
        const std::uint64_t meta_chunk = metaChunkIndex(m_, region);
        if (meta_chunk >
            static_cast<std::uint64_t>(
                std::numeric_limits<std::size_t>::max() / chunk_size_)) {
            break;
        }
        const std::size_t meta_offset =
            static_cast<std::size_t>(meta_chunk) * chunk_size_;
        if (meta_offset >= device_.size()) {
            break;
        }
        ++local.scanned_regions;

        for (std::uint32_t slot = 0; slot < m_; ++slot) {
            const SlotLocation location = makeLocation(region, slot);
            const ExceptionEntry record = readRecord(location);

            if (record.isSentinel()) {
                // Spec-defined scan terminator for this metadata region.
                break;
            }

            const bool positional_match =
                record.new_chunk == location.data_chunk;
            const bool origin_range_ok =
                options.origin_chunk_count == 0 ||
                record.old_chunk < options.origin_chunk_count;

            if (positional_match && origin_range_ok) {
                insertIntoTable(record, location);
                ++local.valid_entries;
                continue;
            }

            // Torn / corrupted tail record (e.g. interrupted 16-byte write or
            // truncated image). It cannot be a committed mapping because the
            // record is the commit marker written after the data block.
            if (options.repair_torn) {
                const std::uint8_t zeros[kEntrySize] = {};
                device_.writeBytes(location.meta_offset, zeros, kEntrySize);
                device_.flush();
                ++local.torn_slots_repaired;
            }
            break;
        }
    }

    if (report != nullptr) {
        *report = local;
    }
}

}  // namespace dmsnap

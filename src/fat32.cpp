#include "fat32/fat32.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>

namespace fat32 {

namespace {

constexpr uint32_t BPB_SIGNATURE = 0xAA55u;
constexpr uint32_t FSINFO_LEAD_SIG = 0x41615252u;
constexpr uint32_t FSINFO_STRUCT_SIG = 0x61417272u;
constexpr uint32_t FAT_EOC_MIN = 0x0FFFFFF8u;
constexpr uint32_t FAT_BAD = 0x0FFFFFF7u;
constexpr uint16_t FAT_FIXED_DATE = 0x5821u;  // 2024-01-01

void checkRange(const std::vector<uint8_t>& image, uint32_t offset, uint32_t size) {
    const uint64_t end = static_cast<uint64_t>(offset) + size;
    if (end > image.size()) {
        throw FatError("FAT image access out of bounds at offset " +
                       std::to_string(offset));
    }
}

bool nameMatch(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'a' && ca <= 'z') ca = static_cast<char>(ca - 'a' + 'A');
        if (cb >= 'a' && cb <= 'z') cb = static_cast<char>(cb - 'a' + 'A');
        if (ca != cb) return false;
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// RepairReport
// ---------------------------------------------------------------------------

void RepairReport::add(RepairActionKind kind, std::string path,
                       std::string detail, uint32_t clusters) {
    actions.push_back({kind, std::move(path), std::move(detail), clusters});
}

bool RepairReport::hasAction(RepairActionKind kind) const {
    return countAction(kind) > 0;
}

size_t RepairReport::countAction(RepairActionKind kind) const {
    size_t n = 0;
    for (const RepairAction& action : actions) {
        if (action.kind == kind) ++n;
    }
    return n;
}

std::string RepairReport::summary() const {
    std::string text = "FAT32 repair report: " + std::to_string(actions.size()) +
                       " action(s), " + std::to_string(errors.size()) + " error(s)";
    for (const RepairAction& action : actions) {
        text += "\n  - ";
        switch (action.kind) {
            case RepairActionKind::LoopTruncated: text += "loop truncated"; break;
            case RepairActionKind::ChainTruncated: text += "chain truncated"; break;
            case RepairActionKind::CrossLinkedCopied: text += "cross-link copy-separated"; break;
            case RepairActionKind::OrphanReclaimed: text += "orphan clusters reclaimed"; break;
            case RepairActionKind::OrphanToLostDir: text += "orphan chain recovered to LOST.DIR"; break;
            case RepairActionKind::LfnChecksumFixed: text += "LFN checksum fixed"; break;
            case RepairActionKind::LfnSlotsCleared: text += "orphan/broken LFN slots cleared"; break;
            case RepairActionKind::FatMirrorsSynced: text += "FAT mirrors synchronized"; break;
            case RepairActionKind::FsInfoRebuilt: text += "FSInfo rebuilt"; break;
        }
        if (!action.path.empty()) text += " [" + action.path + "]";
        if (action.clusters != 0) text += " (" + std::to_string(action.clusters) + " clusters)";
        if (!action.detail.empty()) text += ": " + action.detail;
    }
    for (const std::string& error : errors) text += "\n  ! " + error;
    return text;
}

std::vector<std::string> splitPath(const std::string& path) {
    std::vector<std::string> parts;
    std::string current;
    for (char ch : path) {
        if (ch == '/' || ch == '\\') {
            if (!current.empty()) {
                parts.push_back(current);
                current.clear();
            }
        } else {
            current.push_back(ch);
        }
    }
    if (!current.empty()) parts.push_back(current);
    return parts;
}

// ---------------------------------------------------------------------------
// Construction / loading / saving
// ---------------------------------------------------------------------------

FatImage FatImage::fromBytes(std::vector<uint8_t> image) {
    FatImage img;
    img.m_image = std::move(image);
    img.parseGeometry();
    return img;
}

FatImage FatImage::openFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw FatError("cannot open image file: " + path);
    std::vector<uint8_t> image((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
    if (file.bad()) throw FatError("error reading image file: " + path);
    return fromBytes(std::move(image));
}

void FatImage::saveFile(const std::string& path) const {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) throw FatError("cannot create image file: " + path);
    file.write(reinterpret_cast<const char*>(m_image.data()),
               static_cast<std::streamsize>(m_image.size()));
    if (!file) throw FatError("error writing image file: " + path);
}

FatImage FatImage::format(uint32_t totalSectors, uint16_t bytesPerSector,
                          uint8_t sectorsPerCluster, uint16_t reservedSectors) {
    if (bytesPerSector < 512 || bytesPerSector > 4096 ||
        (bytesPerSector & (bytesPerSector - 1)) != 0) {
        throw FatError("unsupported bytesPerSector");
    }
    if (sectorsPerCluster == 0 || reservedSectors < 32 || totalSectors == 0) {
        throw FatError("unsupported geometry");
    }
    constexpr uint8_t numFats = 2;

    // Solve fatSize so the FAT can address every data cluster. The cluster
    // count depends on fatSize (FAT sectors steal data sectors), so iterate
    // the relation to a monotonic fixed point starting from a lower bound.
    const uint64_t estimatedClusters =
        (static_cast<uint64_t>(totalSectors) - reservedSectors) / sectorsPerCluster;
    uint32_t fatSize = static_cast<uint32_t>(
        (estimatedClusters * 4u + static_cast<uint64_t>(bytesPerSector) + 3u) /
        bytesPerSector);
    for (int iteration = 0; iteration < 64; ++iteration) {
        const uint32_t dataSectors =
            totalSectors - reservedSectors - static_cast<uint32_t>(numFats) * fatSize;
        const uint32_t clusters = dataSectors / sectorsPerCluster;
        const uint32_t needed =
            static_cast<uint32_t>((static_cast<uint64_t>(clusters) + 2u) * 4u +
                                   static_cast<uint64_t>(bytesPerSector) - 1u) /
            bytesPerSector;
        if (needed <= fatSize) break;
        fatSize = needed;
    }

    const uint64_t imageSize = static_cast<uint64_t>(totalSectors) * bytesPerSector;
    FatImage img;
    img.m_image.assign(static_cast<size_t>(imageSize), 0);
    img.m_geo.bytesPerSector = bytesPerSector;
    img.m_geo.sectorsPerCluster = sectorsPerCluster;
    img.m_geo.reservedSectors = reservedSectors;
    img.m_geo.numFats = numFats;
    img.m_geo.totalSectors = totalSectors;
    img.m_geo.fatSizeSectors = fatSize;
    img.m_geo.rootCluster = 2;
    img.m_geo.fsInfoSector = 1;
    img.m_geo.backupBootSector = 6;
    img.m_geo.volumeId = 0x12345678u;

    auto put16 = [&](uint32_t off, uint16_t value) {
        img.writeLe16(off, value);
    };
    auto put32 = [&](uint32_t off, uint32_t value) {
        img.writeLe32(off, value);
    };

    // Boot sector / BPB.
    img.writeByte(0, 0xEB);
    img.writeByte(1, 0x58);
    img.writeByte(2, 0x90);
    const char oem[8] = {'M', 'S', 'D', 'O', 'S', '5', '.', '0'};
    for (uint32_t i = 0; i < 8; ++i) img.writeByte(3 + i, static_cast<uint8_t>(oem[i]));
    put16(11, bytesPerSector);
    img.writeByte(13, sectorsPerCluster);
    put16(14, reservedSectors);
    img.writeByte(16, numFats);
    put16(17, 0);  // rootEntCount (0 for FAT32)
    put16(19, 0);  // totalSectors16
    img.writeByte(21, img.m_geo.media);
    put16(22, 0);  // fatSize16
    put16(24, 63);   // sectorsPerTrack
    put16(26, 255);  // numHeads
    put32(28, 0);    // hiddenSectors
    put32(32, totalSectors);
    put32(36, fatSize);
    put16(40, 0);  // extFlags: both FATs enabled/mirrored
    put16(42, 0);  // fsVersion
    put32(44, img.m_geo.rootCluster);
    put16(48, img.m_geo.fsInfoSector);
    put16(50, img.m_geo.backupBootSector);
    img.writeByte(64, 0x80);  // driveNumber
    img.writeByte(66, 0x29);  // extended boot signature
    put32(67, img.m_geo.volumeId);
    const char label[11] = {'N', 'O', ' ', 'N', 'A', 'M', 'E', ' ', ' ', ' ', ' '};
    for (uint32_t i = 0; i < 11; ++i) img.writeByte(71 + i, static_cast<uint8_t>(label[i]));
    const char fsType[8] = {'F', 'A', 'T', '3', '2', ' ', ' ', ' '};
    for (uint32_t i = 0; i < 8; ++i) img.writeByte(82 + i, static_cast<uint8_t>(fsType[i]));
    put16(510, static_cast<uint16_t>(BPB_SIGNATURE));

    // Backup boot sector: identical copy of sector 0.
    const uint32_t backupOff =
        static_cast<uint32_t>(img.m_geo.backupBootSector) * bytesPerSector;
    std::memcpy(img.m_image.data() + backupOff, img.m_image.data(), bytesPerSector);

    // FSInfo sector.
    const uint32_t fsInfoOff = static_cast<uint32_t>(img.m_geo.fsInfoSector) * bytesPerSector;
    put32(fsInfoOff + 0, FSINFO_LEAD_SIG);
    put32(fsInfoOff + 484, FSINFO_STRUCT_SIG);
    put16(fsInfoOff + 508, static_cast<uint16_t>(BPB_SIGNATURE));

    // FAT[0] = media descriptor + EOC; FAT[1] = EOC.
    img.writeLe32(img.m_geo.fatEntryByteOffset(0), 0x0FFFFFF8u);
    img.writeLe32(img.m_geo.fatEntryByteOffset(1), 0x0FFFFFFFu);
    // Root directory cluster is allocated.
    img.writeLe32(img.m_geo.fatEntryByteOffset(img.m_geo.rootCluster), 0x0FFFFFFFu);
    img.fatSyncMirrors();

    // Root directory: "." and ".." entries.
    const uint32_t rootOff = img.m_geo.clusterByteOffset(img.m_geo.rootCluster);
    std::array<uint8_t, 11> dotField{};
    dotField.fill(static_cast<uint8_t>(' '));
    dotField[0] = static_cast<uint8_t>('.');
    img.writeShortEntry(rootOff, dotField, lfn::ATTR_DIRECTORY, img.m_geo.rootCluster, 0);
    std::array<uint8_t, 11> dotDotField{};
    dotDotField.fill(static_cast<uint8_t>(' '));
    dotDotField[0] = static_cast<uint8_t>('.');
    dotDotField[1] = static_cast<uint8_t>('.');
    img.writeShortEntry(rootOff + 32u, dotDotField, lfn::ATTR_DIRECTORY, 0, 0);

    const uint32_t freeClusters = img.countFreeClusters();
    img.writeFsInfo(freeClusters, img.firstFreeCluster(2));
    return img;
}

void FatImage::parseGeometry() {
    if (m_image.size() < 512) throw FatError("image too small for a boot sector");
    if (readLe16(510) != static_cast<uint16_t>(BPB_SIGNATURE)) {
        throw FatError("missing 0xAA55 boot signature");
    }
    m_geo.bytesPerSector = readLe16(11);
    m_geo.sectorsPerCluster = readByte(13);
    m_geo.reservedSectors = readLe16(14);
    m_geo.numFats = readByte(16);
    m_geo.totalSectors = readLe32(32);
    m_geo.fatSizeSectors = readLe32(36);
    m_geo.extFlags = readLe16(40);
    m_geo.rootCluster = readLe32(44);
    m_geo.fsInfoSector = readLe16(48);
    m_geo.backupBootSector = readLe16(50);
    m_geo.media = readByte(21);
    m_geo.volumeId = readLe32(67);

    if (m_geo.bytesPerSector < 512 || m_geo.bytesPerSector > 4096 ||
        (m_geo.bytesPerSector & (m_geo.bytesPerSector - 1)) != 0) {
        throw FatError("invalid bytesPerSector in BPB");
    }
    if (m_geo.sectorsPerCluster == 0 || m_geo.numFats == 0 ||
        m_geo.reservedSectors == 0 || m_geo.fatSizeSectors == 0 ||
        m_geo.totalSectors == 0 || m_geo.rootCluster < 2) {
        throw FatError("invalid FAT32 BPB geometry");
    }
    const uint64_t expectedSize =
        static_cast<uint64_t>(m_geo.totalSectors) * m_geo.bytesPerSector;
    if (expectedSize > m_image.size()) {
        throw FatError("image is smaller than BPB totalSectors*bytesPerSector");
    }
    if (m_geo.dataStartSector() >= m_geo.totalSectors) {
        throw FatError("FAT regions leave no data area");
    }
}

// ---------------------------------------------------------------------------
// LE accessors
// ---------------------------------------------------------------------------

uint8_t FatImage::readByte(uint32_t offset) const {
    checkRange(m_image, offset, 1);
    return m_image[offset];
}

void FatImage::writeByte(uint32_t offset, uint8_t value) {
    checkRange(m_image, offset, 1);
    m_image[offset] = value;
}

uint16_t FatImage::readLe16(uint32_t offset) const {
    checkRange(m_image, offset, 2);
    return static_cast<uint16_t>(m_image[offset] |
                                 (static_cast<uint16_t>(m_image[offset + 1]) << 8));
}

uint32_t FatImage::readLe32(uint32_t offset) const {
    checkRange(m_image, offset, 4);
    return static_cast<uint32_t>(m_image[offset]) |
           (static_cast<uint32_t>(m_image[offset + 1]) << 8) |
           (static_cast<uint32_t>(m_image[offset + 2]) << 16) |
           (static_cast<uint32_t>(m_image[offset + 3]) << 24);
}

void FatImage::writeLe16(uint32_t offset, uint16_t value) {
    checkRange(m_image, offset, 2);
    m_image[offset] = static_cast<uint8_t>(value & 0xFFu);
    m_image[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
}

void FatImage::writeLe32(uint32_t offset, uint32_t value) {
    checkRange(m_image, offset, 4);
    m_image[offset] = static_cast<uint8_t>(value & 0xFFu);
    m_image[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    m_image[offset + 2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    m_image[offset + 3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
}

// ---------------------------------------------------------------------------
// FAT
// ---------------------------------------------------------------------------

uint32_t FatImage::fatRaw(uint32_t cluster) const {
    return readLe32(m_geo.fatEntryByteOffset(cluster));
}

uint32_t FatImage::fatEntry(uint32_t cluster) const {
    return fatRaw(cluster) & 0x0FFFFFFFu;
}

void FatImage::fatWrite(uint32_t cluster, uint32_t value28) {
    const uint32_t masked = value28 & 0x0FFFFFFFu;
    for (uint8_t copy = 0; copy < m_geo.numFats; ++copy) {
        const uint32_t offset = m_geo.fatByteStart(copy) + cluster * 4u;
        const uint32_t existing = readLe32(offset);
        const uint32_t preserved = existing & 0xF0000000u;
        writeLe32(offset, preserved | masked);
    }
}

void FatImage::fatWriteRaw(uint32_t cluster, uint32_t raw) {
    for (uint8_t copy = 0; copy < m_geo.numFats; ++copy) {
        writeLe32(m_geo.fatByteStart(copy) + cluster * 4u, raw);
    }
}

void FatImage::fatSyncMirrors() {
    const uint32_t length = m_geo.fatRegionBytes();
    const uint32_t source = m_geo.fat0ByteStart();
    checkRange(m_image, source, length);
    for (uint8_t copy = 1; copy < m_geo.numFats; ++copy) {
        const uint32_t destination = m_geo.fatByteStart(copy);
        checkRange(m_image, destination, length);
        std::memcpy(m_image.data() + destination, m_image.data() + source, length);
    }
}

uint32_t FatImage::countFreeClusters() const {
    uint32_t free = 0;
    const uint32_t total = m_geo.totalDataClusters();
    for (uint32_t c = 2; c <= total; ++c) {
        if (fatEntry(c) == 0) ++free;
    }
    return free;
}

uint32_t FatImage::firstFreeCluster(uint32_t hint) const {
    const uint32_t total = m_geo.totalDataClusters();
    uint32_t start = hint < 2 ? 2 : hint;
    for (uint32_t c = start; c <= total; ++c) {
        if (fatEntry(c) == 0) return c;
    }
    for (uint32_t c = 2; c < start && c <= total; ++c) {
        if (fatEntry(c) == 0) return c;
    }
    return 0xFFFFFFFFu;
}

uint32_t FatImage::allocateCluster() {
    const uint32_t total = m_geo.totalDataClusters();
    for (uint32_t c = 2; c <= total; ++c) {
        if (fatEntry(c) == 0) {
            fatWrite(c, 0x0FFFFFFFu);  // allocate as chain tail
            const uint32_t offset = m_geo.clusterByteOffset(c);
            std::fill(m_image.begin() + offset,
                      m_image.begin() + offset + m_geo.clusterBytes(), 0);
            return c;
        }
    }
    throw FatError("no free clusters available");
}

void FatImage::freeChain(uint32_t start) {
    if (start < 2 || start > m_geo.totalDataClusters()) return;
    ChainWalk walk = walkChain(start);
    for (uint32_t c : walk.clusters) {
        fatWrite(c, 0);
    }
}

ChainWalk FatImage::walkChain(uint32_t start) const {
    ChainWalk result;
    const uint32_t total = m_geo.totalDataClusters();
    if (start < 2 || start > total) {
        result.status = ChainWalk::Status::InvalidCluster;
        return result;
    }
    uint32_t current = start;
    const uint32_t maxSteps = total + 2u;
    for (uint32_t step = 0; step < maxSteps; ++step) {
        if (current < 2 || current > total) {
            result.status = ChainWalk::Status::InvalidCluster;
            return result;
        }
        auto repeated = std::find(result.clusters.begin(), result.clusters.end(), current);
        if (repeated != result.clusters.end()) {
            result.status = ChainWalk::Status::Cycle;
            result.cycleStartIndex = static_cast<uint32_t>(
                std::distance(result.clusters.begin(), repeated));
            return result;
        }
        result.clusters.push_back(current);
        const uint32_t next = fatEntry(current);
        if (isEndOfChain(next)) {
            result.status = ChainWalk::Status::EndOfChain;
            return result;
        }
        if (isBadCluster(next)) {
            result.status = ChainWalk::Status::BadCluster;
            return result;
        }
        if (next == 0) {
            result.status = ChainWalk::Status::InvalidCluster;
            return result;
        }
        current = next;
    }
    result.status = ChainWalk::Status::TooLong;
    return result;
}

std::vector<uint8_t> FatImage::readCluster(uint32_t cluster) const {
    const uint32_t offset = m_geo.clusterByteOffset(cluster);
    const uint32_t length = m_geo.clusterBytes();
    checkRange(m_image, offset, length);
    return std::vector<uint8_t>(m_image.begin() + offset, m_image.begin() + offset + length);
}

void FatImage::writeCluster(uint32_t cluster, const uint8_t* data, uint32_t length) {
    const uint32_t offset = m_geo.clusterByteOffset(cluster);
    checkRange(m_image, offset, length);
    std::memcpy(m_image.data() + offset, data, length);
}

// ---------------------------------------------------------------------------
// FSInfo
// ---------------------------------------------------------------------------

FsInfoState FatImage::readFsInfo() const {
    FsInfoState state;
    const uint32_t base = static_cast<uint32_t>(m_geo.fsInfoSector) * m_geo.bytesPerSector;
    if (base + 512u <= m_image.size()) {
        state.leadSignatureOk = (readLe32(base + 0) == FSINFO_LEAD_SIG);
        state.structSignatureOk = (readLe32(base + 484) == FSINFO_STRUCT_SIG);
        state.trailSignatureOk = (readLe16(base + 508) == static_cast<uint16_t>(BPB_SIGNATURE));
        state.freeCount = readLe32(base + 488);
        state.nextFree = readLe32(base + 492);
    }
    return state;
}

void FatImage::writeFsInfo(uint32_t freeCount, uint32_t nextFree) {
    const uint32_t base = static_cast<uint32_t>(m_geo.fsInfoSector) * m_geo.bytesPerSector;
    writeLe32(base + 0, FSINFO_LEAD_SIG);
    writeLe32(base + 484, FSINFO_STRUCT_SIG);
    writeLe32(base + 488, freeCount);
    writeLe32(base + 492, nextFree);
    writeLe16(base + 508, static_cast<uint16_t>(BPB_SIGNATURE));
}

// ---------------------------------------------------------------------------
// Directory slots
// ---------------------------------------------------------------------------

std::vector<uint32_t> FatImage::directorySlotAddresses(uint32_t dirCluster) const {
    const ChainWalk walk = walkChain(dirCluster);
    std::vector<uint32_t> addresses;
    const uint32_t perCluster = slotsPerCluster();
    for (uint32_t cluster : walk.clusters) {
        const uint32_t base = m_geo.clusterByteOffset(cluster);
        for (uint32_t i = 0; i < perCluster; ++i) {
            addresses.push_back(base + i * 32u);
        }
    }
    return addresses;
}

std::vector<uint32_t> FatImage::allDirectorySlotAddresses(uint32_t dirCluster) const {
    return directorySlotAddresses(dirCluster);
}

uint32_t FatImage::lastClusterOfChain(uint32_t start) const {
    const ChainWalk walk = walkChain(start);
    if (walk.clusters.empty()) return 0;
    return walk.clusters.back();
}

std::vector<DirSlotGroup> FatImage::scanDirectorySlots(uint32_t dirCluster) const {
    std::vector<DirSlotGroup> groups;
    std::vector<uint32_t> pending;
    const std::vector<uint32_t> addresses = directorySlotAddresses(dirCluster);

    auto emitOrphan = [&]() {
        if (pending.empty()) return;
        DirSlotGroup group;
        group.lfnOffsets = pending;
        group.hasShort = false;
        groups.push_back(std::move(group));
        pending.clear();
    };

    for (uint32_t address : addresses) {
        const uint8_t first = readByte(address);
        const uint8_t attr = readByte(address + 11);
        if (first == 0x00) break;  // end of directory
        if (attr == lfn::ATTR_LONG_NAME) {
            if (first == lfn::SLOT_DELETED) {
                pending.clear();  // deleted LFN slot / run boundary
                continue;
            }
            pending.push_back(address);
            continue;
        }
        if (first == lfn::SLOT_DELETED) {
            // Deleted short entry: any surviving preceding LFN run is orphaned.
            emitOrphan();
            continue;
        }
        DirSlotGroup group;
        group.lfnOffsets = pending;
        group.shortOffset = address;
        group.hasShort = true;
        std::array<uint8_t, 11> field{};
        for (uint32_t i = 0; i < 11; ++i) field[i] = readByte(address + i);
        group.expectedChecksum = lfn::shortNameChecksum(field);
        if (!pending.empty()) group.checksumInLfn = readByte(pending.front() + 13);
        groups.push_back(std::move(group));
        pending.clear();
    }
    emitOrphan();
    return groups;
}

void FatImage::writeShortEntry(uint32_t offset,
                               const std::array<uint8_t, 11>& field,
                               uint8_t attr, uint32_t firstCluster, uint32_t size) {
    for (uint32_t i = 0; i < 32; ++i) writeByte(offset + i, 0);  // clear stale bytes
    for (uint32_t i = 0; i < 11; ++i) writeByte(offset + i, field[i]);
    writeByte(offset + 11, attr);
    writeByte(offset + 12, 0);  // NTRes
    writeByte(offset + 13, 0);  // CrtTimeTenth
    writeLe16(offset + 14, 0);                 // creation time
    writeLe16(offset + 16, FAT_FIXED_DATE);    // creation date
    writeLe16(offset + 18, FAT_FIXED_DATE);    // last access date
    writeLe16(offset + 20, static_cast<uint16_t>(firstCluster >> 16));
    writeLe16(offset + 22, 0);                 // write time
    writeLe16(offset + 24, FAT_FIXED_DATE);    // write date
    writeLe16(offset + 26, static_cast<uint16_t>(firstCluster & 0xFFFFu));
    writeLe32(offset + 28, size);
}

std::vector<ParsedEntry> FatImage::readDirectoryParsed(uint32_t dirCluster) const {
    std::vector<ParsedEntry> result;
    for (const DirSlotGroup& group : scanDirectorySlots(dirCluster)) {
        if (!group.hasShort) continue;
        ParsedEntry parsed;
        parsed.shortSlotOffset = group.shortOffset;
        parsed.lfnSlotOffsets = group.lfnOffsets;
        parsed.groupSlotOffsets = group.lfnOffsets;
        parsed.groupSlotOffsets.push_back(group.shortOffset);

        const uint32_t offset = group.shortOffset;
        std::array<uint8_t, 11> field{};
        for (uint32_t i = 0; i < 11; ++i) field[i] = readByte(offset + i);
        parsed.entry.shortName = lfn::formatShortField(field.data());
        parsed.entry.attr = readByte(offset + 11);
        const uint16_t high = readLe16(offset + 20);
        const uint16_t low = readLe16(offset + 26);
        parsed.entry.firstCluster =
            (static_cast<uint32_t>(high) << 16) | static_cast<uint32_t>(low);
        parsed.entry.size = readLe32(offset + 28);

        if (!group.lfnOffsets.empty()) {
            std::vector<lfn::SlotBytes> slots;
            slots.reserve(group.lfnOffsets.size());
            for (uint32_t lfnOffset : group.lfnOffsets) {
                lfn::SlotBytes slot{};
                for (uint32_t i = 0; i < 32; ++i) slot[i] = readByte(lfnOffset + i);
                slots.push_back(slot);
            }
            std::u16string longName;
            bool checksumOk = false;
            const bool structurallyValid = lfn::decodePhysicalSlots(
                slots, group.expectedChecksum, longName, &checksumOk);
            parsed.lfnChecksumOk = checksumOk;
            parsed.lfnStructurallyValid = structurallyValid;
            if (structurallyValid && checksumOk) {
                parsed.entry.longName = std::move(longName);
                parsed.entry.hasLfn = true;
                parsed.entry.name = lfn::utf16ToUtf8(parsed.entry.longName);
            } else {
                parsed.entry.name = parsed.entry.shortName;
            }
        } else {
            parsed.entry.name = parsed.entry.shortName;
        }
        result.push_back(std::move(parsed));
    }
    return result;
}

std::vector<uint32_t> FatImage::findFreeSlotRun(uint32_t dirCluster, uint32_t count) {
    auto isFreeSlot = [&](uint32_t address) {
        const uint8_t first = readByte(address);
        return first == 0x00 || first == lfn::SLOT_DELETED;
    };
    auto search = [&](const std::vector<uint32_t>& addresses) -> std::vector<uint32_t> {
        for (size_t i = 0; i + count <= addresses.size(); ++i) {
            bool free = true;
            for (uint32_t j = 0; j < count; ++j) {
                if (!isFreeSlot(addresses[i + j])) {
                    free = false;
                    break;
                }
            }
            if (free) {
                return std::vector<uint32_t>(addresses.begin() + static_cast<ptrdiff_t>(i),
                                            addresses.begin() +
                                                static_cast<ptrdiff_t>(i + count));
            }
        }
        return {};
    };

    std::vector<uint32_t> addresses = directorySlotAddresses(dirCluster);
    std::vector<uint32_t> run = search(addresses);
    if (!run.empty()) return run;

    // Directory chain is full: append a fresh cluster.
    const uint32_t last = lastClusterOfChain(dirCluster);
    const uint32_t newCluster = allocateCluster();
    if (last != 0) {
        fatWrite(last, newCluster);
    } else {
        fatWrite(dirCluster, newCluster);
    }
    addresses = directorySlotAddresses(dirCluster);
    run = search(addresses);
    if (run.empty()) throw FatError("no free directory slots");
    return run;
}

std::string FatImage::insertDirectoryEntry(uint32_t parentCluster,
                                           const std::u16string& longName,
                                           uint8_t attr,
                                           uint32_t firstCluster, uint32_t size) {
    std::vector<std::string> existing;
    for (const ParsedEntry& parsed : readDirectoryParsed(parentCluster)) {
        existing.push_back(parsed.entry.shortName);
    }
    const lfn::ShortNameResult shortResult =
        lfn::generateShortName(longName, existing);
    const uint8_t checksum = lfn::shortNameChecksum(shortResult.field);
    const bool needsLfn = (lfn::utf16ToUtf8(longName) != shortResult.shortName);

    std::vector<lfn::SlotBytes> lfnSlots;
    if (needsLfn) lfnSlots = lfn::encodeLongName(longName, checksum);
    const uint32_t groupCount = static_cast<uint32_t>(lfnSlots.size()) + 1u;
    const std::vector<uint32_t> run = findFreeSlotRun(parentCluster, groupCount);

    for (size_t i = 0; i < lfnSlots.size(); ++i) {
        const uint32_t address = run[i];
        for (uint32_t byte = 0; byte < 32; ++byte) {
            writeByte(address + byte, lfnSlots[i][byte]);
        }
    }
    const uint32_t shortAddress = run[lfnSlots.size()];
    writeShortEntry(shortAddress, shortResult.field, attr, firstCluster, size);
    return shortResult.shortName;
}

void FatImage::eraseGroup(const std::vector<uint32_t>& slotOffsets) {
    for (uint32_t offset : slotOffsets) {
        writeByte(offset, lfn::SLOT_DELETED);
    }
}

void FatImage::patchShortCluster(uint32_t shortSlotOffset, uint32_t cluster) {
    writeLe16(shortSlotOffset + 20, static_cast<uint16_t>(cluster >> 16));
    writeLe16(shortSlotOffset + 26, static_cast<uint16_t>(cluster & 0xFFFFu));
}

void FatImage::patchShortSize(uint32_t shortSlotOffset, uint32_t size) {
    writeLe32(shortSlotOffset + 28, size);
}

// ---------------------------------------------------------------------------
// Path resolution
// ---------------------------------------------------------------------------

uint32_t FatImage::parentClusterForPath(const std::string& path,
                                        std::string& baseName) const {
    const std::vector<std::string> parts = splitPath(path);
    if (parts.empty()) throw FatError("empty path");
    uint32_t current = m_geo.rootCluster;
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        ParsedEntry child;
        if (!findEntryInDir(current, parts[i], child)) {
            throw FatError("path component not found: " + parts[i]);
        }
        if (!child.entry.isDirectory()) {
            throw FatError("path component is not a directory: " + parts[i]);
        }
        if (child.entry.firstCluster < 2) {
            throw FatError("directory has no cluster: " + parts[i]);
        }
        current = child.entry.firstCluster;
    }
    baseName = parts.back();
    return current;
}

uint32_t FatImage::resolveDirectoryCluster(const std::string& path) const {
    const std::vector<std::string> parts = splitPath(path);
    if (parts.empty()) return m_geo.rootCluster;
    uint32_t current = m_geo.rootCluster;
    for (const std::string& part : parts) {
        ParsedEntry child;
        if (!findEntryInDir(current, part, child)) {
            throw FatError("directory not found: " + path);
        }
        if (!child.entry.isDirectory()) {
            throw FatError("not a directory: " + path);
        }
        current = child.entry.firstCluster;
    }
    return current;
}

bool FatImage::findEntryInDir(uint32_t dirCluster, const std::string& nameUtf8,
                             ParsedEntry& out) const {
    for (ParsedEntry& parsed : readDirectoryParsed(dirCluster)) {
        if (parsed.entry.name == nameUtf8 ||
            nameMatch(parsed.entry.shortName, nameUtf8)) {
            out = std::move(parsed);
            return true;
        }
    }
    return false;
}

bool FatImage::exists(const std::string& path) const {
    if (splitPath(path).empty()) return true;
    try {
        std::string base;
        const uint32_t parent = parentClusterForPath(path, base);
        ParsedEntry entry;
        return findEntryInDir(parent, base, entry);
    } catch (const FatError&) {
        return false;
    }
}

DirEntry FatImage::stat(const std::string& path) const {
    std::string base;
    const uint32_t parent = parentClusterForPath(path, base);
    ParsedEntry entry;
    if (!findEntryInDir(parent, base, entry)) throw FatError("not found: " + path);
    return entry.entry;
}

std::vector<DirEntry> FatImage::listDirectory(const std::string& path) const {
    const uint32_t cluster = resolveDirectoryCluster(path);
    std::vector<DirEntry> entries;
    for (const ParsedEntry& parsed : readDirectoryParsed(cluster)) {
        if (parsed.entry.shortName == "." || parsed.entry.shortName == "..") continue;
        if (parsed.entry.isVolumeLabel()) continue;
        entries.push_back(parsed.entry);
    }
    return entries;
}

std::vector<uint32_t> FatImage::chainOfPath(const std::string& path) const {
    const DirEntry entry = stat(path);
    return walkChain(entry.firstCluster).clusters;
}

// ---------------------------------------------------------------------------
// File / directory operations
// ---------------------------------------------------------------------------

uint32_t FatImage::allocateChain(const std::vector<uint8_t>& data) {
    if (data.empty()) return 0;
    const uint32_t clusterBytesValue = m_geo.clusterBytes();
    const uint32_t need = static_cast<uint32_t>(
        (data.size() + clusterBytesValue - 1u) / clusterBytesValue);
    uint32_t head = 0;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < need; ++i) {
        const uint32_t cluster = allocateCluster();
        if (i == 0) {
            head = cluster;
        } else {
            fatWrite(previous, cluster);
        }
        const size_t sourceOffset = static_cast<size_t>(i) * clusterBytesValue;
        const uint32_t chunk = static_cast<uint32_t>(
            std::min<size_t>(clusterBytesValue, data.size() - sourceOffset));
        const uint32_t offset = m_geo.clusterByteOffset(cluster);
        std::memcpy(m_image.data() + offset, data.data() + sourceOffset, chunk);
        previous = cluster;
    }
    return head;
}

std::vector<uint8_t> FatImage::readFile(const std::string& path) const {
    const DirEntry entry = stat(path);
    if (entry.isDirectory()) throw FatError("path is a directory: " + path);
    const ChainWalk walk = walkChain(entry.firstCluster);
    std::vector<uint8_t> data;
    data.reserve(entry.size);
    for (uint32_t cluster : walk.clusters) {
        const std::vector<uint8_t> block = readCluster(cluster);
        data.insert(data.end(), block.begin(), block.end());
    }
    if (data.size() < entry.size) {
        throw FatError("cluster chain shorter than file size: " + path);
    }
    data.resize(entry.size);
    return data;
}

void FatImage::writeFile(const std::string& path, const std::vector<uint8_t>& data) {
    if (data.size() > std::numeric_limits<uint32_t>::max()) {
        throw FatError("file too large");
    }
    std::string base;
    const uint32_t parent = parentClusterForPath(path, base);
    ParsedEntry existing;
    if (findEntryInDir(parent, base, existing)) {
        if (existing.entry.isDirectory()) throw FatError("path is a directory: " + path);
        if (existing.entry.firstCluster >= 2) freeChain(existing.entry.firstCluster);
        eraseGroup(existing.groupSlotOffsets);
    }
    const uint32_t head = allocateChain(data);
    insertDirectoryEntry(parent, lfn::utf8ToUtf16(base), lfn::ATTR_ARCHIVE,
                         head, static_cast<uint32_t>(data.size()));
    writeFsInfo(countFreeClusters(), firstFreeCluster(2));
}

void FatImage::writeFile(const std::string& path, const std::string& text) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(text.data());
    std::vector<uint8_t> data(bytes, bytes + text.size());
    writeFile(path, data);
}

void FatImage::createDirectory(const std::string& path) {
    std::string base;
    const uint32_t parent = parentClusterForPath(path, base);
    ParsedEntry existing;
    if (findEntryInDir(parent, base, existing)) {
        throw FatError("path already exists: " + path);
    }
    const uint32_t directoryCluster = allocateCluster();
    const uint32_t directoryOffset = m_geo.clusterByteOffset(directoryCluster);

    std::array<uint8_t, 11> dotField{};
    dotField.fill(static_cast<uint8_t>(' '));
    dotField[0] = static_cast<uint8_t>('.');
    writeShortEntry(directoryOffset, dotField, lfn::ATTR_DIRECTORY, directoryCluster, 0);

    std::array<uint8_t, 11> dotDotField{};
    dotDotField.fill(static_cast<uint8_t>(' '));
    dotDotField[0] = static_cast<uint8_t>('.');
    dotDotField[1] = static_cast<uint8_t>('.');
    writeShortEntry(directoryOffset + 32u, dotDotField, lfn::ATTR_DIRECTORY, parent, 0);

    insertDirectoryEntry(parent, lfn::utf8ToUtf16(base), lfn::ATTR_DIRECTORY,
                         directoryCluster, 0);
    writeFsInfo(countFreeClusters(), firstFreeCluster(2));
}

void FatImage::remove(const std::string& path) {
    std::string base;
    const uint32_t parent = parentClusterForPath(path, base);
    ParsedEntry entry;
    if (!findEntryInDir(parent, base, entry)) throw FatError("not found: " + path);
    if (entry.entry.isDirectory()) {
        for (const ParsedEntry& child : readDirectoryParsed(entry.entry.firstCluster)) {
            if (child.entry.shortName == "." || child.entry.shortName == "..") continue;
            throw FatError("directory not empty: " + path);
        }
    }
    if (entry.entry.firstCluster >= 2) freeChain(entry.entry.firstCluster);
    eraseGroup(entry.groupSlotOffsets);
    writeFsInfo(countFreeClusters(), firstFreeCluster(2));
}

void FatImage::rename(const std::string& oldPath, const std::string& newPath) {
    if (oldPath == newPath) return;
    std::string oldBase;
    const uint32_t oldParent = parentClusterForPath(oldPath, oldBase);
    ParsedEntry oldEntry;
    if (!findEntryInDir(oldParent, oldBase, oldEntry)) {
        throw FatError("source not found: " + oldPath);
    }
    std::string newBase;
    const uint32_t newParent = parentClusterForPath(newPath, newBase);
    ParsedEntry target;
    if (findEntryInDir(newParent, newBase, target)) {
        throw FatError("destination already exists: " + newPath);
    }
    // Write the new group first (same cluster chain / metadata), then clear
    // every slot of the old group.
    insertDirectoryEntry(newParent, lfn::utf8ToUtf16(newBase), oldEntry.entry.attr,
                         oldEntry.entry.firstCluster, oldEntry.entry.size);
    eraseGroup(oldEntry.groupSlotOffsets);
    writeFsInfo(countFreeClusters(), firstFreeCluster(2));
}

}  // namespace fat32

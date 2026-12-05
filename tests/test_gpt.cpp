#include "gpt/gpt.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

using namespace gpt;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                              \
    do {                                                                                         \
        ++g_checks;                                                                              \
        if (!(cond)) {                                                                           \
            ++g_failures;                                                                        \
            std::printf("  [FAIL] %s:%d CHECK(%s)\n", __FILE__, __LINE__, #cond);               \
        }                                                                                        \
    } while (0)

#define CHECK_THROWS(expr)                                                                       \
    do {                                                                                         \
        bool threw_ = false;                                                                     \
        try {                                                                                    \
            (void)(expr);                                                                        \
        } catch (const std::exception&) {                                                        \
            threw_ = true;                                                                       \
        }                                                                                        \
        ++g_checks;                                                                              \
        if (!threw_) {                                                                           \
            ++g_failures;                                                                        \
            std::printf("  [FAIL] %s:%d CHECK_THROWS(%s)\n", __FILE__, __LINE__, #expr);        \
        }                                                                                        \
    } while (0)

uint16_t rdLe16Test(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                  static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8));
}

uint32_t rdLe32Test(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t rdLe64Test(const uint8_t* p) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(p[i]) << (8 * i);
    }
    return value;
}

Guid fixedDiskGuid() {
    return Guid::parse("A1B2C3D4-1122-3344-5566-778899AABBCC");
}

bool hasRepairKind(const LoadReport& report, RepairKind kind) {
    for (const RepairAction& action : report.repairs) {
        if (action.kind == kind) {
            return true;
        }
    }
    return false;
}

bool hasPartitionName(const GptDisk& disk, const std::string& name) {
    for (const PartitionEntry& entry : disk.partitions()) {
        if (entry.name == name) {
            return true;
        }
    }
    return false;
}

void flipByte(MemoryBlockDevice& device, uint64_t offset, uint8_t bit) {
    device.buffer()[static_cast<std::size_t>(offset)] ^= static_cast<uint8_t>(1U << bit);
}

std::unique_ptr<GptDisk> createPopulatedDisk(MemoryBlockDevice& device, uint32_t sectorSize,
                                            uint64_t sizeBytes) {
    device.resize(sizeBytes);
    auto disk = GptDisk::create(device, sectorSize, CreateOptions{fixedDiskGuid()});
    PartitionRequest root;
    root.name = "root";
    root.typeGuid = Guid::linuxFilesystem();
    root.sizeBytes = 4ULL * 1024ULL * 1024ULL;
    root.alignmentBytes = kDefaultAlignmentBytes;
    disk->addPartition(root);

    PartitionRequest data;
    data.name = "data";
    data.typeGuid = Guid::microsoftBasicData();
    data.sizeBytes = 2ULL * 1024ULL * 1024ULL;
    disk->addPartition(data);
    return disk;
}

void testCrc32KnownVector() {
    std::printf("[RUN] crc32 known vector\n");
    const uint8_t input[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    CHECK(crc32Ieee(input, sizeof(input)) == 0xCBF43926U);
    CHECK(crc32Ieee("", 0) == 0x00000000U);
}

void testGuidMixedEndian() {
    std::printf("[RUN] GUID mixed-endian codec\n");
    const Guid efi = Guid::efiSystemPartition();
    const uint8_t expectedWire[16] = {0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
                                      0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B};
    for (std::size_t i = 0; i < 16; ++i) {
        CHECK(efi.wire[i] == expectedWire[i]);
    }
    CHECK(efi.toString() == "C12A7328-F81F-11D2-BA4B-00A0C93EC93B");

    const Guid braced = Guid::parse("{ebd0a0a2-b9e5-4433-87c0-68b6b72699c7}");
    CHECK(braced == Guid::microsoftBasicData());
    CHECK(braced.toString() == "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7");

    const Guid urn = Guid::parse("urn:uuid:0fc63daf-8483-4772-8e79-3d69d8477de4");
    CHECK(urn == Guid::linuxFilesystem());

    const Guid roundTrip = Guid::parse("DE94BBA4-06D1-4D40-A16A-BFD50179D6AC");
    CHECK(Guid::parse(roundTrip.toString()) == roundTrip);
    CHECK(Guid{}.isZero());
    CHECK(!Guid::parse("12345678-1234-5678-1234-1234567890AB").isZero());

    CHECK_THROWS(Guid::parse("not-a-guid"));
    CHECK_THROWS(Guid::parse("C12A7328-F81F-11D2-BA4B"));
    CHECK_THROWS(Guid::parse("ZZZZZZZZ-F81F-11D2-BA4B-00A0C93EC93B"));

    CHECK(knownGuidName(Guid::efiSystemPartition()) == "EFI System Partition");
    CHECK(knownGuidName(Guid::linuxSwap()) == "Linux swap");
    CHECK(knownGuidName(Guid{}).empty());
}

void testUtf16Names() {
    std::printf("[RUN] UTF-16LE partition names\n");
    const std::vector<uint8_t> encoded = encodePartitionNameUtf16Le("EFI\u7CFB\u7EDF");
    CHECK(encoded.size() == 72U);
    CHECK(rdLe16Test(encoded.data() + 0) == 0x0045U);
    CHECK(rdLe16Test(encoded.data() + 2) == 0x0046U);
    CHECK(rdLe16Test(encoded.data() + 4) == 0x0049U);
    CHECK(rdLe16Test(encoded.data() + 6) == 0x7CFBU);
    CHECK(rdLe16Test(encoded.data() + 8) == 0x7EDFU);
    CHECK(encoded[10] == 0U);
    CHECK(encoded[11] == 0U);
    CHECK(utf16LeToUtf8(encoded.data(), encoded.size()) == "EFI\u7CFB\u7EDF");

    const std::string thirtyFive(35, 'A');
    CHECK(encodePartitionNameUtf16Le(thirtyFive).size() == 72U);
    const std::string thirtySix(36, 'A');
    CHECK_THROWS(encodePartitionNameUtf16Le(thirtySix));
    CHECK_THROWS(encodePartitionNameUtf16Le(static_cast<std::string>("\xFF\xFE")));
}

void testProtectiveMbrCodec() {
    std::printf("[RUN] protective MBR codec\n");
    const uint64_t sectors = 209715200ULL;
    const std::array<uint8_t, 512> mbr = encodeProtectiveMbr(sectors);
    CHECK(mbr[510] == 0x55U);
    CHECK(mbr[511] == 0xAAU);
    CHECK(mbr[446] == 0x00U);
    CHECK(mbr[446 + 4] == 0xEEU);
    CHECK(rdLe32Test(mbr.data() + 446 + 8) == 1U);
    CHECK(rdLe32Test(mbr.data() + 446 + 12) == static_cast<uint32_t>(sectors - 1U));

    const ProtectiveMbrInfo info = decodeProtectiveMbr(mbr.data(), mbr.size());
    CHECK(info.signatureOk);
    CHECK(info.eeEntryPresent);
    CHECK(info.osType == 0xEEU);
    CHECK(info.eeStartLba == 1U);
    CHECK(info.validFor(sectors));
    CHECK(!info.validFor(sectors + 1));

    const std::array<uint8_t, 512> huge = encodeProtectiveMbr(0x100000064ULL);
    CHECK(rdLe32Test(huge.data() + 446 + 12) == 0xFFFFFFFFU);
    const ProtectiveMbrInfo hugeInfo = decodeProtectiveMbr(huge.data(), huge.size());
    CHECK(hugeInfo.validFor(0x100000064ULL));

    std::array<uint8_t, 512> badSignature = mbr;
    badSignature[510] = 0x00U;
    CHECK(!decodeProtectiveMbr(badSignature.data(), badSignature.size()).signatureOk);
    std::array<uint8_t, 512> wrongType = mbr;
    wrongType[446 + 4] = 0x04U;
    CHECK(!decodeProtectiveMbr(wrongType.data(), wrongType.size()).eeEntryPresent);
}

void testHeaderLayoutAndCrc() {
    std::printf("[RUN] 92-byte GPT header layout and CRC\n");
    GptHeaderRaw header;
    header.myLba = 1;
    header.alternateLba = 12345;
    header.firstUsableLba = 34;
    header.lastUsableLba = 12300;
    header.diskGuid = fixedDiskGuid();
    header.partitionEntryLba = 2;
    header.numberOfPartitionEntries = 128;
    header.sizeOfPartitionEntry = 128;
    header.partitionEntryArrayCrc32 = 0xDEADBEEFU;

    const std::vector<uint8_t> bytes = encodeGptHeader(header);
    CHECK(bytes.size() == 92U);
    CHECK(std::memcmp(bytes.data(), "EFI PART", 8) == 0);
    CHECK(rdLe32Test(bytes.data() + 8) == 0x00010000U);
    CHECK(rdLe32Test(bytes.data() + 12) == 92U);
    CHECK(rdLe64Test(bytes.data() + 24) == 1U);
    CHECK(rdLe64Test(bytes.data() + 32) == 12345U);
    CHECK(rdLe64Test(bytes.data() + 40) == 34U);
    CHECK(rdLe64Test(bytes.data() + 48) == 12300U);
    CHECK(std::memcmp(bytes.data() + 56, fixedDiskGuid().wire.data(), 16) == 0);
    CHECK(rdLe64Test(bytes.data() + 72) == 2U);
    CHECK(rdLe32Test(bytes.data() + 80) == 128U);
    CHECK(rdLe32Test(bytes.data() + 84) == 128U);
    CHECK(rdLe32Test(bytes.data() + 88) == 0xDEADBEEFU);

    const uint32_t storedHeaderCrc = rdLe32Test(bytes.data() + 16);
    std::vector<uint8_t> zeroCrc = bytes;
    std::memset(zeroCrc.data() + 16, 0, 4);
    CHECK(crc32Ieee(zeroCrc.data(), zeroCrc.size()) == storedHeaderCrc);
    CHECK(recomputeHeaderCrc(bytes.data(), 92U) == storedHeaderCrc);

    GptHeaderRaw decoded;
    CHECK(decodeGptHeader(bytes.data(), bytes.size(), decoded));
    CHECK(decoded.headerCrc32 == storedHeaderCrc);
    CHECK(headerCrcMatches(bytes.data(), bytes.size(), decoded));

    std::vector<uint8_t> corrupted = bytes;
    corrupted[30] ^= 0x01U;
    GptHeaderRaw corruptedDecoded;
    CHECK(decodeGptHeader(corrupted.data(), corrupted.size(), corruptedDecoded));
    CHECK(!headerCrcMatches(corrupted.data(), corrupted.size(), corruptedDecoded));

    CHECK(!gptSignaturePresent(std::vector<uint8_t>(8, 0).data(), 8));
}

void testCreateLayoutBothSectors() {
    std::printf("[RUN] create layout for 512B and 4096B sectors\n");
    struct Case {
        uint32_t sector;
        uint64_t imageBytes;
        uint64_t expectedFirstUsable;
    };
    const Case cases[] = {{512U, 64ULL * 1024ULL * 1024ULL, 34ULL},
                          {4096U, 64ULL * 1024ULL * 1024ULL, 6ULL}};
    for (const Case& tc : cases) {
        MemoryBlockDevice dev(tc.imageBytes);
        const Guid diskGuid = fixedDiskGuid();
        auto disk = GptDisk::create(dev, tc.sector, CreateOptions{diskGuid});
        const uint64_t total = tc.imageBytes / tc.sector;
        const uint64_t arraySectors = disk->entryArraySectors();
        CHECK(disk->totalSectors() == total);
        CHECK(disk->firstUsableLba() == tc.expectedFirstUsable);
        CHECK(disk->lastUsableLba() == total - arraySectors - 2U);
        CHECK(disk->backupHeaderLba() == total - 1U);
        CHECK(disk->backupEntryLba() == total - 1U - arraySectors);
        CHECK(disk->diskGuid() == diskGuid);

        std::vector<uint8_t> primarySector(tc.sector, 0);
        dev.readAt(1ULL * tc.sector, primarySector.data(), primarySector.size());
        GptHeaderRaw primaryHeader;
        CHECK(decodeGptHeader(primarySector.data(), primarySector.size(), primaryHeader));
        CHECK(headerCrcMatches(primarySector.data(), primarySector.size(), primaryHeader));
        CHECK(primaryHeader.myLba == 1U);
        CHECK(primaryHeader.alternateLba == total - 1U);
        CHECK(primaryHeader.partitionEntryLba == 2U);

        std::vector<uint8_t> backupSector(tc.sector, 0);
        dev.readAt((total - 1U) * tc.sector, backupSector.data(), backupSector.size());
        GptHeaderRaw backupHeader;
        CHECK(decodeGptHeader(backupSector.data(), backupSector.size(), backupHeader));
        CHECK(headerCrcMatches(backupSector.data(), backupSector.size(), backupHeader));
        CHECK(backupHeader.myLba == total - 1U);
        CHECK(backupHeader.alternateLba == 1U);
        CHECK(backupHeader.partitionEntryLba == total - 1U - arraySectors);

        const uint64_t arrayBytes = uint64_t(128U) * 128U;
        std::vector<uint8_t> primaryArray(static_cast<std::size_t>(arrayBytes), 0);
        dev.readAt(2ULL * tc.sector, primaryArray.data(), primaryArray.size());
        CHECK(crc32Ieee(primaryArray.data(), primaryArray.size()) ==
              primaryHeader.partitionEntryArrayCrc32);
        std::vector<uint8_t> backupArray(static_cast<std::size_t>(arrayBytes), 0);
        dev.readAt((total - 1U - arraySectors) * tc.sector, backupArray.data(), backupArray.size());
        CHECK(crc32Ieee(backupArray.data(), backupArray.size()) ==
              backupHeader.partitionEntryArrayCrc32);
        CHECK(primaryArray == backupArray);

        LoadReport report;
        auto reloaded = GptDisk::load(dev, tc.sector, &report);
        CHECK(reloaded != nullptr);
        CHECK(report.primaryTableValid);
        CHECK(report.backupTableValid);
        CHECK(!report.healed);
        CHECK(report.repairs.empty());
    }
}

void testAddModifyRemoveAndAlignment() {
    std::printf("[RUN] add / update / remove / alignment\n");
    MemoryBlockDevice dev(64ULL * 1024ULL * 1024ULL);
    auto disk = GptDisk::create(dev, 512U, CreateOptions{fixedDiskGuid()});

    PartitionRequest root;
    root.name = "root";
    root.typeGuid = Guid::linuxFilesystem();
    root.sizeBytes = 1ULL * 1024ULL * 1024ULL;
    PartitionInfo rootInfo = disk->addPartition(root);
    CHECK(rootInfo.index == 0U);
    CHECK(rootInfo.firstLba == 2048U);
    CHECK(rootInfo.lastLba == 4095U);
    CHECK(rootInfo.byteCount(512U) == 1024ULL * 1024ULL);

    PartitionRequest data;
    data.name = "data";
    data.typeGuid = Guid::microsoftBasicData();
    data.sizeBytes = 3ULL * 1024ULL * 1024ULL;
    PartitionInfo dataInfo = disk->addPartition(data);
    CHECK(dataInfo.firstLba == 4096U);
    CHECK(dataInfo.lastLba == 10239U);

    PartitionRequest explicitRange;
    explicitRange.name = "explicit";
    explicitRange.startLba = 100000;
    explicitRange.endLba = 100100;
    disk->addPartition(explicitRange);
    CHECK(disk->partitionCount() == 3U);

    disk->renamePartition(0, "root-renamed");
    disk->setPartitionAttributes(0, kAttributeLegacyBiosBootable | kAttributeRequiredPartition);
    disk->resizePartition(1, 4ULL * 1024ULL * 1024ULL);
    CHECK(disk->partitionInfo(1).lastLba == 12287U);
    disk->removePartition(2);
    CHECK(disk->partitionCount() == 2U);
    disk->renamePartition(1, "\u6570\u636E\u5206\u533A");

    LoadReport report;
    auto reloaded = GptDisk::load(dev, 512U, &report);
    CHECK(!report.healed);
    CHECK(reloaded->partitionCount() == 2U);
    CHECK(reloaded->partitionInfo(0).name == "root-renamed");
    CHECK(reloaded->partitionInfo(0).attributes ==
          (kAttributeLegacyBiosBootable | kAttributeRequiredPartition));
    CHECK(reloaded->partitionInfo(0).firstLba == 2048U);
    CHECK(reloaded->partitionInfo(1).name == "\u6570\u636E\u5206\u533A");
    CHECK(reloaded->partitionInfo(1).firstLba == 4096U);
    CHECK(reloaded->partitionInfo(1).lastLba == 12287U);
    CHECK(reloaded->diskGuid() == fixedDiskGuid());

    PartitionRequest moved;
    moved.name = "moved";
    moved.typeGuid = Guid::linuxLvm();
    moved.startLba = 50000;
    moved.endLba = 50099;
    disk->updatePartition(0, moved);
    CHECK(disk->partitionInfo(0).firstLba == 50000U);
    CHECK(disk->partitionInfo(0).typeGuid == Guid::linuxLvm());
    auto reloaded2 = GptDisk::load(dev, 512U);
    CHECK(reloaded2->partitionInfo(0).name == "moved");
    CHECK(reloaded2->partitionInfo(0).firstLba == 50000U);
}

void testOverlapAndOutOfBoundsRejection() {
    std::printf("[RUN] overlap and out-of-bounds interception\n");
    MemoryBlockDevice dev(64ULL * 1024ULL * 1024ULL);
    auto disk = GptDisk::create(dev, 512U, CreateOptions{fixedDiskGuid()});

    PartitionRequest first;
    first.name = "first";
    first.sizeBytes = 1ULL * 1024ULL * 1024ULL;
    disk->addPartition(first);

    PartitionRequest overlap;
    overlap.name = "overlap";
    overlap.startLba = 3000;
    overlap.endLba = 3100;
    CHECK_THROWS(disk->addPartition(overlap));

    PartitionRequest touching;
    touching.name = "touching";
    touching.startLba = 4096;
    touching.endLba = 5000;
    disk->addPartition(touching);

    PartitionRequest beforeUsable;
    beforeUsable.name = "before";
    beforeUsable.startLba = 10;
    beforeUsable.endLba = 20;
    CHECK_THROWS(disk->addPartition(beforeUsable));

    const uint64_t lastUsable = disk->lastUsableLba();
    PartitionRequest beyondEnd;
    beyondEnd.name = "beyond";
    beyondEnd.startLba = lastUsable + 1;
    beyondEnd.endLba = lastUsable + 10;
    CHECK_THROWS(disk->addPartition(beyondEnd));

    PartitionRequest huge;
    huge.name = "huge";
    huge.sizeBytes = 64ULL * 1024ULL * 1024ULL;
    CHECK_THROWS(disk->addPartition(huge));

    PartitionRequest noSize;
    noSize.name = "empty";
    CHECK_THROWS(disk->addPartition(noSize));

    PartitionRequest zeroType;
    zeroType.name = "zero-type";
    zeroType.typeGuid = Guid{};
    zeroType.sizeBytes = 512;
    CHECK_THROWS(disk->addPartition(zeroType));

    CHECK(disk->partitionCount() == 2U);
    auto reloaded = GptDisk::load(dev, 512U);
    CHECK(reloaded->partitionCount() == 2U);
}

void testEntryTableFull() {
    std::printf("[RUN] 128-entry table capacity\n");
    MemoryBlockDevice dev(32ULL * 1024ULL * 1024ULL);
    auto disk = GptDisk::create(dev, 512U, CreateOptions{fixedDiskGuid()});
    for (uint32_t i = 0; i < kDefaultNumberOfEntries; ++i) {
        PartitionRequest request;
        request.name = "slot" + std::to_string(i);
        request.alignmentBytes = kSectorSize512;
        request.sizeBytes = kSectorSize512;
        disk->addPartition(request);
    }
    CHECK(disk->partitionCount() == kDefaultNumberOfEntries);
    PartitionRequest extra;
    extra.name = "extra";
    extra.alignmentBytes = kSectorSize512;
    extra.sizeBytes = kSectorSize512;
    CHECK_THROWS(disk->addPartition(extra));

    LoadReport report;
    auto reloaded = GptDisk::load(dev, 512U, &report);
    CHECK(report.primaryTableValid && report.backupTableValid);
    CHECK(reloaded->partitionCount() == kDefaultNumberOfEntries);
}

void testBitFlipRepairMatrix() {
    std::printf("[RUN] bit-flip self-heal matrix (primary/backup x header/entries)\n");
    const uint32_t sectors[] = {512U, 4096U};
    for (uint32_t sector : sectors) {
        struct FlipCase {
            const char* label;
            int region;
            uint64_t headerFieldOffset;
            uint64_t entryFieldOffset;
        };
        const FlipCase cases[] = {
            {"primary-header", 0, 20, 0},
            {"primary-crc-field", 0, 16, 0},
            {"primary-entries", 1, 0, 0},
            {"backup-header", 2, 20, 0},
            {"backup-crc-field", 2, 16, 0},
            {"backup-entries", 3, 0, 32},
        };
        for (const FlipCase& tc : cases) {
            MemoryBlockDevice dev(16ULL * 1024ULL * 1024ULL);
            auto disk = createPopulatedDisk(dev, sector, 16ULL * 1024ULL * 1024ULL);
            const uint64_t total = dev.byteSize() / sector;
            const uint64_t last = total - 1U;
            const uint64_t arraySectors = disk->entryArraySectors();
            const uint64_t backupEntryLba = last - arraySectors;

            uint64_t offset = 0;
            RepairKind expectedKind = RepairKind::None;
            if (tc.region == 0) {
                offset = 1ULL * sector + tc.headerFieldOffset;
                expectedKind = RepairKind::PrimaryRebuiltFromBackup;
            } else if (tc.region == 1) {
                offset = 2ULL * sector + tc.entryFieldOffset;
                expectedKind = RepairKind::PrimaryRebuiltFromBackup;
            } else if (tc.region == 2) {
                offset = last * sector + tc.headerFieldOffset;
                expectedKind = RepairKind::BackupRebuiltFromPrimary;
            } else {
                offset = backupEntryLba * sector + tc.entryFieldOffset;
                expectedKind = RepairKind::BackupRebuiltFromPrimary;
            }
            const uint8_t originalByte = dev.buffer()[static_cast<std::size_t>(offset)];
            flipByte(dev, offset, 3);
            CHECK(dev.buffer()[static_cast<std::size_t>(offset)] != originalByte);

            LoadReport report;
            std::unique_ptr<GptDisk> healed;
            bool loadOk = true;
            try {
                healed = GptDisk::load(dev, sector, &report);
            } catch (const std::exception& ex) {
                loadOk = false;
                std::printf("    case %s/%u threw: %s\n", tc.label, sector, ex.what());
            }
            CHECK(loadOk);
            CHECK(report.healed);
            CHECK(hasRepairKind(report, expectedKind));
            CHECK(healed != nullptr);
            if (healed != nullptr) {
                CHECK(healed->partitionCount() == 2U);
                CHECK(hasPartitionName(*healed, "root"));
                CHECK(hasPartitionName(*healed, "data"));
                CHECK(healed->partitionInfo(0).firstLba == 2048U / (sector / 512U));
            }
            CHECK(dev.buffer()[static_cast<std::size_t>(offset)] == originalByte);

            LoadReport stableReport;
            auto stable = GptDisk::load(dev, sector, &stableReport);
            CHECK(stable != nullptr);
            CHECK(!stableReport.healed);
            CHECK(stableReport.primaryTableValid);
            CHECK(stableReport.backupTableValid);
            CHECK(stableReport.repairs.empty());
        }
    }
}

void testResizeRelocateBackup() {
    std::printf("[RUN] online resize relocates backup table\n");
    const uint32_t sectors[] = {512U, 4096U};
    for (uint32_t sector : sectors) {
        MemoryBlockDevice dev(32ULL * 1024ULL * 1024ULL);
        auto disk = GptDisk::create(dev, sector, CreateOptions{fixedDiskGuid()});
        PartitionRequest partition;
        partition.name = "growme";
        partition.sizeBytes = 4ULL * 1024ULL * 1024ULL;
        PartitionInfo info = disk->addPartition(partition);
        const uint64_t oldTotal = 32ULL * 1024ULL * 1024ULL / sector;
        const uint64_t oldLast = oldTotal - 1U;
        const uint64_t oldArraySectors = disk->entryArraySectors();
        const uint64_t oldBackupEntryLba = oldLast - oldArraySectors;

        const uint64_t newBytes = 64ULL * 1024ULL * 1024ULL;
        dev.resize(newBytes);
        const uint64_t newTotal = newBytes / sector;
        const uint64_t newLast = newTotal - 1U;
        const uint64_t expectedNewLastUsable = newLast - oldArraySectors - 1U;

        LoadReport report;
        auto resized = GptDisk::load(dev, sector, &report);
        CHECK(resized != nullptr);
        CHECK(report.resizeDetected);
        CHECK(report.healed);
        CHECK(hasRepairKind(report, RepairKind::BackupMigratedResize));
        CHECK(resized->lastLba() == newLast);
        CHECK(resized->lastUsableLba() == expectedNewLastUsable);
        CHECK(resized->partitionCount() == 1U);
        CHECK(resized->partitionInfo(0).firstLba == info.firstLba);
        CHECK(resized->partitionInfo(0).lastLba == info.lastLba);
        CHECK(resized->partitionInfo(0).name == "growme");

        std::vector<uint8_t> newBackupSector(sector, 0);
        dev.readAt(newLast * sector, newBackupSector.data(), newBackupSector.size());
        GptHeaderRaw newBackup;
        CHECK(decodeGptHeader(newBackupSector.data(), newBackupSector.size(), newBackup));
        CHECK(headerCrcMatches(newBackupSector.data(), newBackupSector.size(), newBackup));
        CHECK(newBackup.myLba == newLast);
        CHECK(newBackup.alternateLba == 1U);
        CHECK(newBackup.lastUsableLba == expectedNewLastUsable);
        CHECK(newBackup.partitionEntryLba == newLast - oldArraySectors);

        std::vector<uint8_t> primarySector(sector, 0);
        dev.readAt(1ULL * sector, primarySector.data(), primarySector.size());
        GptHeaderRaw updatedPrimary;
        CHECK(decodeGptHeader(primarySector.data(), primarySector.size(), updatedPrimary));
        CHECK(headerCrcMatches(primarySector.data(), primarySector.size(), updatedPrimary));
        CHECK(updatedPrimary.alternateLba == newLast);
        CHECK(updatedPrimary.lastUsableLba == expectedNewLastUsable);

        LoadReport stableReport;
        auto stable = GptDisk::load(dev, sector, &stableReport);
        CHECK(!stableReport.healed);
        CHECK(stableReport.primaryTableValid && stableReport.backupTableValid);

        PartitionRequest addedAfterResize;
        addedAfterResize.name = "after-resize";
        addedAfterResize.sizeBytes = 1ULL * 1024ULL * 1024ULL;
        PartitionInfo newInfo = stable->addPartition(addedAfterResize);
        CHECK(newInfo.firstLba > info.lastLba);
        auto finalReload = GptDisk::load(dev, sector);
        CHECK(finalReload->partitionCount() == 2U);

        CHECK(oldBackupEntryLba != newLast - oldArraySectors);
        (void)oldBackupEntryLba;
    }
}

void testSemanticValidationHealsAndRejects() {
    std::printf("[RUN] semantic overlap validation drives heal/reject\n");
    MemoryBlockDevice dev(32ULL * 1024ULL * 1024ULL);
    auto disk = GptDisk::create(dev, 512U, CreateOptions{fixedDiskGuid()});
    PartitionRequest request;
    request.name = "p";
    request.sizeBytes = 1ULL * 1024ULL * 1024ULL;
    disk->addPartition(request);

    GptHeaderRaw healthyHeader;
    std::vector<uint8_t> primarySector(512U, 0);
    dev.readAt(512, primarySector.data(), primarySector.size());
    CHECK(decodeGptHeader(primarySector.data(), primarySector.size(), healthyHeader));

    PartitionEntry bad0;
    bad0.typeGuid = Guid::linuxFilesystem();
    bad0.uniqueGuid = Guid::parse("11111111-1111-1111-1111-111111111111");
    bad0.firstLba = 2048;
    bad0.lastLba = 4095;
    bad0.name = "bad0";
    PartitionEntry bad1 = bad0;
    bad1.uniqueGuid = Guid::parse("22222222-2222-2222-2222-222222222222");
    bad1.firstLba = 3000;
    bad1.lastLba = 3100;
    bad1.name = "bad1";
    std::vector<PartitionEntry> badEntries = {bad0, bad1};

    std::vector<uint8_t> badArray = encodeEntryArray(
        badEntries, healthyHeader.numberOfPartitionEntries, healthyHeader.sizeOfPartitionEntry);
    healthyHeader.partitionEntryArrayCrc32 = crc32Ieee(badArray.data(), badArray.size());
    const std::vector<uint8_t> badPrimaryHeader = encodeGptHeader(healthyHeader);
    dev.writeAt(healthyHeader.partitionEntryLba * 512U, badArray.data(), badArray.size());
    dev.writeAt(512, badPrimaryHeader.data(), badPrimaryHeader.size());

    LoadReport report;
    auto healed = GptDisk::load(dev, 512U, &report);
    CHECK(report.primaryEntryCrcOk);
    CHECK(!report.primaryTableValid);
    CHECK(report.backupTableValid);
    CHECK(report.healed);
    CHECK(hasRepairKind(report, RepairKind::PrimaryRebuiltFromBackup));
    CHECK(healed->partitionCount() == 1U);
    CHECK(healed->partitions()[0].name == "p");

    const uint64_t total = dev.byteSize() / 512U;
    const uint64_t last = total - 1U;
    const uint64_t arraySectors = disk->entryArraySectors();

    const std::vector<uint8_t> badPrimaryAgain = encodeGptHeader(healthyHeader);
    dev.writeAt(2ULL * 512U, badArray.data(), badArray.size());
    dev.writeAt(512U, badPrimaryAgain.data(), badPrimaryAgain.size());

    GptHeaderRaw badBackupHeader = healthyHeader;
    badBackupHeader.myLba = last;
    badBackupHeader.alternateLba = 1;
    badBackupHeader.partitionEntryLba = last - arraySectors;
    const std::vector<uint8_t> badBackupBytes = encodeGptHeader(badBackupHeader);
    dev.writeAt((last - arraySectors) * 512U, badArray.data(), badArray.size());
    dev.writeAt(last * 512U, badBackupBytes.data(), badBackupBytes.size());

    CHECK_THROWS(GptDisk::load(dev, 512U));
}

void testMbrCorruptionRepair() {
    std::printf("[RUN] protective MBR corruption repair\n");
    MemoryBlockDevice dev(16ULL * 1024ULL * 1024ULL);
    auto disk = GptDisk::create(dev, 512U, CreateOptions{fixedDiskGuid()});
    PartitionRequest request;
    request.name = "mbr-test";
    request.sizeBytes = 1ULL * 1024ULL * 1024ULL;
    disk->addPartition(request);

    flipByte(dev, kMbrSignatureOffset, 0);
    LoadReport report;
    auto healed = GptDisk::load(dev, 512U, &report);
    CHECK(!report.mbrValidBefore);
    CHECK(hasRepairKind(report, RepairKind::ProtectiveMbrRewritten));
    CHECK(healed->partitionCount() == 1U);

    LoadReport stable;
    auto reloaded = GptDisk::load(dev, 512U, &stable);
    CHECK(stable.mbrValidBefore);
    CHECK(!stable.healed);
    CHECK(reloaded->partitionCount() == 1U);
}

void testEmptyAndBadOptionsRejected() {
    std::printf("[RUN] empty device and bad options rejected\n");
    MemoryBlockDevice dev(16ULL * 1024ULL * 1024ULL);
    CHECK_THROWS(GptDisk::load(dev, 512U));

    CreateOptions badEntrySize;
    badEntrySize.entrySize = 100;
    CHECK_THROWS(GptDisk::create(dev, 512U, badEntrySize));
    CreateOptions badEntrySizePower;
    badEntrySizePower.entrySize = 256;
    badEntrySizePower.numberOfEntries = 64;
    CHECK_THROWS(GptDisk::create(dev, 512U, badEntrySizePower));
    CHECK_THROWS(GptDisk::create(dev, 1023U, CreateOptions{}));
    CHECK_THROWS(GptDisk::load(dev, 1024U));
}

void testStrictHeaderFieldValidation() {
    std::printf("[RUN] strict header self-LBA and parameter checks\n");
    MemoryBlockDevice dev(16ULL * 1024ULL * 1024ULL);
    auto disk = GptDisk::create(dev, 512U, CreateOptions{fixedDiskGuid()});
    PartitionRequest request;
    request.name = "strict";
    request.sizeBytes = 1ULL * 1024ULL * 1024ULL;
    disk->addPartition(request);

    std::vector<uint8_t> sector(512U, 0);
    dev.readAt(512, sector.data(), sector.size());
    GptHeaderRaw healthy;
    CHECK(decodeGptHeader(sector.data(), sector.size(), healthy));

    GptHeaderRaw badSelfLba = healthy;
    badSelfLba.myLba = 999;
    const std::vector<uint8_t> badSelfBytes = encodeGptHeader(badSelfLba);
    dev.writeAt(512, badSelfBytes.data(), badSelfBytes.size());
    LoadReport selfReport;
    auto selfHealed = GptDisk::load(dev, 512U, &selfReport);
    CHECK(selfHealed != nullptr);
    CHECK(selfReport.primaryHeaderCrcOk);
    CHECK(!selfReport.primarySelfLbaOk);
    CHECK(!selfReport.primaryTableValid);
    CHECK(selfReport.backupTableValid);
    CHECK(hasRepairKind(selfReport, RepairKind::PrimaryRebuiltFromBackup));
    CHECK(selfHealed->partitionCount() == 1U);

    GptHeaderRaw badEntrySize = healthy;
    badEntrySize.sizeOfPartitionEntry = 100;
    const std::vector<uint8_t> badEntrySizeBytes = encodeGptHeader(badEntrySize);
    dev.writeAt(512, badEntrySizeBytes.data(), badEntrySizeBytes.size());
    LoadReport entrySizeReport;
    auto entrySizeHealed = GptDisk::load(dev, 512U, &entrySizeReport);
    CHECK(entrySizeHealed != nullptr);
    CHECK(entrySizeReport.primaryHeaderCrcOk);
    CHECK(!entrySizeReport.primaryTableValid);
    CHECK(hasRepairKind(entrySizeReport, RepairKind::PrimaryRebuiltFromBackup));
    CHECK(entrySizeHealed->partitionCount() == 1U);

    GptHeaderRaw badEntryCount = healthy;
    badEntryCount.numberOfPartitionEntries = 64;
    const std::vector<uint8_t> badEntryCountBytes = encodeGptHeader(badEntryCount);
    dev.writeAt(512, badEntryCountBytes.data(), badEntryCountBytes.size());
    LoadReport countReport;
    auto countHealed = GptDisk::load(dev, 512U, &countReport);
    CHECK(countHealed != nullptr);
    CHECK(!countReport.primaryTableValid);
    CHECK(hasRepairKind(countReport, RepairKind::PrimaryRebuiltFromBackup));
    CHECK(countHealed->partitionCount() == 1U);
}

class FaultDevice final : public BlockDevice {
public:
    explicit FaultDevice(BlockDevice& inner) : inner_(inner) {}

    uint64_t byteSize() const override { return inner_.byteSize(); }
    void readAt(uint64_t offset, void* destination, std::size_t size) override {
        inner_.readAt(offset, destination, size);
    }
    void writeAt(uint64_t offset, const void* source, std::size_t size) override {
        ++writeCount;
        inner_.writeAt(offset, source, size);
        if (failAtWrite == writeCount) {
            throw GptError("injected crash after write " + std::to_string(writeCount));
        }
    }

    int failAtWrite = -1;
    int writeCount = 0;

private:
    BlockDevice& inner_;
};

void testCrashSafeCommitOrder() {
    std::printf("[RUN] crash injection across backup-first commit windows\n");
    for (int crashWrite = 1; crashWrite <= 4; ++crashWrite) {
        MemoryBlockDevice dev(32ULL * 1024ULL * 1024ULL);
        auto base = GptDisk::create(dev, 512U, CreateOptions{fixedDiskGuid()});
        PartitionRequest baseRequest;
        baseRequest.name = "base";
        baseRequest.sizeBytes = 1ULL * 1024ULL * 1024ULL;
        base->addPartition(baseRequest);

        FaultDevice fault(dev);
        fault.failAtWrite = crashWrite;
        auto agent = GptDisk::load(fault, 512U);
        PartitionRequest fresh;
        fresh.name = "fresh-" + std::to_string(crashWrite);
        fresh.sizeBytes = 1ULL * 1024ULL * 1024ULL;
        bool crashed = false;
        try {
            agent->addPartition(fresh);
        } catch (const GptError&) {
            crashed = true;
        }
        CHECK(crashed);

        LoadReport report;
        auto restarted = GptDisk::load(dev, 512U, &report);
        CHECK(restarted != nullptr);
        if (crashWrite == 1) {
            CHECK(restarted->partitionCount() == 1U);
            CHECK(hasPartitionName(*restarted, "base"));
            CHECK(report.healed);
            CHECK(hasRepairKind(report, RepairKind::BackupRebuiltFromPrimary));
        } else if (crashWrite == 2) {
            CHECK(restarted->partitionCount() == 2U);
            CHECK(hasPartitionName(*restarted, "fresh-2"));
            CHECK(report.healed);
            CHECK(hasRepairKind(report, RepairKind::TablesReconciledFromBackup));
        } else if (crashWrite == 3) {
            CHECK(restarted->partitionCount() == 2U);
            CHECK(hasPartitionName(*restarted, "fresh-3"));
            CHECK(report.healed);
            CHECK(hasRepairKind(report, RepairKind::PrimaryRebuiltFromBackup));
        } else {
            CHECK(restarted->partitionCount() == 2U);
            CHECK(hasPartitionName(*restarted, "fresh-4"));
            CHECK(!report.healed);
        }

        LoadReport stableReport;
        auto stable = GptDisk::load(dev, 512U, &stableReport);
        CHECK(stable != nullptr);
        CHECK(!stableReport.healed);
        CHECK(stableReport.primaryTableValid && stableReport.backupTableValid);
    }
}

void testFileDeviceRoundTrip() {
    std::printf("[RUN] FileBlockDevice image round-trip (UTF-16 name)\n");
    const char* tempDirectory = std::getenv("TMPDIR");
    const std::string directory = (tempDirectory != nullptr && tempDirectory[0] != '\0')
                                       ? std::string(tempDirectory)
                                       : std::string(".");
    const std::string path = directory + "/gpt_core_test_" + std::to_string(::getpid()) + ".img";
    const uint64_t imageBytes = 8ULL * 1024ULL * 1024ULL;

    {
        std::unique_ptr<FileBlockDevice> file = FileBlockDevice::create(path, imageBytes);
        auto disk = GptDisk::create(*file, 512U, CreateOptions{fixedDiskGuid()});
        PartitionRequest request;
        request.name = "\u4E91\u76D8\u5206\u533A";
        request.typeGuid = Guid::microsoftBasicData();
        request.sizeBytes = 2ULL * 1024ULL * 1024ULL;
        PartitionInfo info = disk->addPartition(request);
        CHECK(info.firstLba == 2048U);
        file->flush();
    }

    {
        std::unique_ptr<FileBlockDevice> file = FileBlockDevice::open(path);
        CHECK(file->byteSize() == imageBytes);
        LoadReport report;
        auto disk = GptDisk::load(*file, 512U, &report);
        CHECK(!report.healed);
        CHECK(disk->partitionCount() == 1U);
        CHECK(disk->partitions()[0].name == "\u4E91\u76D8\u5206\u533A");
        CHECK(disk->partitions()[0].typeGuid == Guid::microsoftBasicData());
        CHECK(disk->partitionInfo(0).lastLba == 6143U);
    }

    std::remove(path.c_str());
}

void runTest(const char* name, void (*testFunction)()) {
    std::printf("=== %s ===\n", name);
    testFunction();
}

} // namespace

int main() {
    runTest("crc32", testCrc32KnownVector);
    runTest("guid", testGuidMixedEndian);
    runTest("utf16", testUtf16Names);
    runTest("mbr", testProtectiveMbrCodec);
    runTest("header", testHeaderLayoutAndCrc);
    runTest("layout", testCreateLayoutBothSectors);
    runTest("crud", testAddModifyRemoveAndAlignment);
    runTest("validation", testOverlapAndOutOfBoundsRejection);
    runTest("full-table", testEntryTableFull);
    runTest("bitflip-matrix", testBitFlipRepairMatrix);
    runTest("resize", testResizeRelocateBackup);
    runTest("semantic-heal", testSemanticValidationHealsAndRejects);
    runTest("mbr-repair", testMbrCorruptionRepair);
    runTest("reject-empty", testEmptyAndBadOptionsRejected);
    runTest("strict-header", testStrictHeaderFieldValidation);
    runTest("crash-order", testCrashSafeCommitOrder);
    runTest("file-roundtrip", testFileDeviceRoundTrip);

    std::printf("\nGPT core test summary: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

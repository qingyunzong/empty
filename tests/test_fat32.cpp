// Comprehensive tests for fat32core: BPB/FSInfo/FAT codec, VFAT LFN
// pairing and short-name collision generation, and the repair engine.
// Standard library only; built with -Wall -Wextra -Wconversion -Werror.

#include "fat32/fat32.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

struct TestRegistry {
    std::vector<std::pair<std::string, std::function<void()>>> tests;
};

TestRegistry& testRegistry() {
    static TestRegistry registry;
    return registry;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) {
        testRegistry().tests.emplace_back(name, std::move(fn));
    }
};

template <class T>
std::string fmtCheck(const T& value) {
    std::ostringstream stream;
    stream << value;
    return stream.str();
}
inline std::string fmtCheck(unsigned char value) {
    return std::to_string(static_cast<unsigned>(value));
}
inline std::string fmtCheck(signed char value) {
    return std::to_string(static_cast<int>(value));
}

#define CHECK(cond)                                                                 \
    do {                                                                           \
        ++g_checks;                                                                \
        if (!(cond)) {                                                             \
            ++g_failures;                                                          \
            std::cerr << "  CHECK FAILED " << __FILE__ << ":" << __LINE__ << " "   \
                      << #cond << "\n";                                            \
            throw std::runtime_error("check failed");                              \
        }                                                                          \
    } while (0)

#define CHECK_EQ(a, b)                                                             \
    do {                                                                           \
        auto _checkA = (a);                                                        \
        auto _checkB = (b);                                                        \
        ++g_checks;                                                                \
        if (!(_checkA == _checkB)) {                                               \
            ++g_failures;                                                          \
            std::cerr << "  CHECK_EQ FAILED " << __FILE__ << ":" << __LINE__       \
                      << " " << #a << " (" << fmtCheck(_checkA) << ") != " << #b   \
                      << " (" << fmtCheck(_checkB) << ")\n";                       \
            throw std::runtime_error("CHECK_EQ failed");                           \
        }                                                                          \
    } while (0)

#define TEST(name)                                                                 \
    static void name##_impl();                                                     \
    static Registrar registrar_##name(#name, name##_impl);                        \
    static void name##_impl()

fat32::FatImage makeImage() {
    // 2 MiB image: 4096 * 512 bytes, 1 sector/cluster (512 B clusters),
    // 32 reserved sectors, two 32-sector FATs.
    return fat32::FatImage::format(4096, 512, 1, 32);
}

std::vector<uint8_t> patterned(size_t length, uint8_t seed) {
    std::vector<uint8_t> data(length);
    for (size_t i = 0; i < length; ++i) {
        data[i] = static_cast<uint8_t>((static_cast<unsigned>(seed) + i * 7u) & 0xFFu);
    }
    return data;
}

bool containsName(const std::vector<std::string>& names, const std::string& wanted) {
    for (const std::string& name : names) {
        if (name == wanted) return true;
    }
    return false;
}

std::vector<std::string> rootShortNames(const fat32::FatImage& image) {
    std::vector<std::string> names;
    for (const fat32::DirEntry& entry : image.listDirectory("/")) {
        names.push_back(entry.shortName);
    }
    return names;
}

void assertFatMirrorsIdentical(const fat32::FatImage& image) {
    const fat32::Geometry& geo = image.geometry();
    const std::vector<uint8_t>& bytes = image.imageBytes();
    CHECK_EQ(std::memcmp(bytes.data() + geo.fat0ByteStart(),
                         bytes.data() + geo.fatByteStart(1),
                         geo.fatRegionBytes()),
             0);
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. BPB / FSInfo / FAT layout codec
// ---------------------------------------------------------------------------

TEST(bpb_fsinfo_fat_layout) {
    fat32::FatImage image = makeImage();

    CHECK_EQ(image.readLe16(510), 0xAA55u);
    CHECK_EQ(image.readLe16(11), 512u);
    CHECK_EQ(static_cast<unsigned>(image.readByte(13)), 1u);
    CHECK_EQ(image.readLe16(14), 32u);
    CHECK_EQ(static_cast<unsigned>(image.readByte(16)), 2u);
    CHECK_EQ(image.readLe32(32), 4096u);
    CHECK_EQ(image.readLe32(36), image.geometry().fatSizeSectors);
    CHECK(image.geometry().fatSizeSectors >= 32u);
    CHECK_EQ(image.readLe32(44), 2u);
    CHECK_EQ(image.readLe16(48), 1u);
    CHECK_EQ(image.readLe16(50), 6u);
    CHECK_EQ(image.readLe16(6 * 512u + 510u), 0xAA55u);  // backup boot sector

    const uint32_t fsInfo = 1u * 512u;
    CHECK_EQ(image.readLe32(fsInfo + 0), 0x41615252u);
    CHECK_EQ(image.readLe32(fsInfo + 484), 0x61417272u);
    CHECK_EQ(image.readLe16(fsInfo + 508), 0xAA55u);

    const fat32::FsInfoState fs = image.readFsInfo();
    CHECK(fs.leadSignatureOk);
    CHECK(fs.structSignatureOk);
    CHECK(fs.trailSignatureOk);
    CHECK_EQ(fs.freeCount, image.countFreeClusters());
    CHECK_EQ(fs.nextFree, 3u);

    CHECK_EQ(image.fatRaw(0), 0x0FFFFFF8u);
    CHECK_EQ(image.fatRaw(1), 0x0FFFFFFFu);
    CHECK_EQ(image.fatEntry(2), 0x0FFFFFFFu);  // root cluster
    CHECK(fat32::FatImage::isEndOfChain(image.fatEntry(2)));
    CHECK(!fat32::FatImage::isBadCluster(image.fatEntry(2)));
    assertFatMirrorsIdentical(image);

    // Geometry-derived offsets are self-consistent.
    const fat32::Geometry& geo = image.geometry();
    CHECK_EQ(geo.clusterBytes(), 512u);
    CHECK_EQ(geo.totalDataClusters(), 4000u);
    CHECK_EQ(geo.dataStartSector(), 96u);  // 32 reserved + 2 * 32 FAT sectors
    CHECK_EQ(geo.dataByteStart(), 96u * 512u);
    CHECK(geo.clusterByteOffset(2) == geo.dataByteStart());
}

// ---------------------------------------------------------------------------
// 2. LFN checksum known vectors
// ---------------------------------------------------------------------------

TEST(lfn_checksum_known_vectors) {
    using fat32::lfn::shortNameChecksum;
    using fat32::lfn::packShortField;
    CHECK_EQ(shortNameChecksum(packShortField("FILENAME.TXT")), 0x3Au);
    CHECK_EQ(shortNameChecksum(packShortField("VERYLO~1.TXT")), 0x43u);
    CHECK_EQ(shortNameChecksum(packShortField("VERYLO~2.TXT")), 0xA4u);
    CHECK_EQ(shortNameChecksum(packShortField("README.TXT")), 0x73u);
    CHECK_EQ(shortNameChecksum(packShortField("FILE0001.CHK")), 0xA8u);
    CHECK_EQ(shortNameChecksum(packShortField("LOST.DIR")), 0x04u);
    CHECK_EQ(shortNameChecksum(packShortField("LFN~1.TXT")), 0x62u);
    CHECK_EQ(shortNameChecksum(packShortField("LFN~2.TXT")), 0x66u);
}

// ---------------------------------------------------------------------------
// 3. LFN encode/decode round trips incl. Unicode and surrogate pairs
// ---------------------------------------------------------------------------

TEST(lfn_encode_decode_roundtrip) {
    const std::u16string names[] = {
        u"A",
        u"abcdefghijklm",          // exactly 13 units -> 2 slots
        u"abcdefghijklmn",         // 14 units -> 2 slots
        u"VeryLongFileNameOne.txt",
        u"报告文件甲_2026年度最终版.txt",
        u"emoji😀file🎉.dat",      // supplementary planes -> surrogate pairs
        std::u16string(200, u'X'),
    };
    const std::array<uint8_t, 11> field = fat32::lfn::packShortField("TEST~1.TXT");
    const uint8_t checksum = fat32::lfn::shortNameChecksum(field);

    for (const std::u16string& name : names) {
        const std::vector<fat32::lfn::SlotBytes> slots =
            fat32::lfn::encodeLongName(name, checksum);
        CHECK(!slots.empty());
        CHECK_EQ(slots.front()[0] & fat32::lfn::LFN_SEQ_LAST,
                 fat32::lfn::LFN_SEQ_LAST);
        CHECK_EQ(static_cast<unsigned>(slots.front()[0] & 0x1Fu), slots.size());
        CHECK_EQ(static_cast<unsigned>(slots.back()[0] & 0x1Fu), 1u);
        if (slots.size() > 1) CHECK_EQ(static_cast<unsigned>(slots.back()[0]), 1u);
        for (const fat32::lfn::SlotBytes& slot : slots) {
            CHECK_EQ(static_cast<unsigned>(slot[11]),
                     static_cast<unsigned>(fat32::lfn::ATTR_LONG_NAME));
            CHECK_EQ(static_cast<unsigned>(slot[13]),
                     static_cast<unsigned>(checksum));
        }
        std::u16string decoded;
        bool checksumOk = false;
        CHECK(fat32::lfn::decodePhysicalSlots(slots, checksum, decoded, &checksumOk));
        CHECK(checksumOk);
        CHECK(decoded == name);
    }

    // UTF-8 conversion round trip for the Unicode/surrogate case.
    const std::string utf8 = "长Unicode路径/报告😀.txt";
    CHECK(fat32::lfn::utf16ToUtf8(fat32::lfn::utf8ToUtf16(utf8)) == utf8);
}

// ---------------------------------------------------------------------------
// 4. Long Unicode / prefix-collision short name generation
// ---------------------------------------------------------------------------

TEST(short_name_collision_generation) {
    fat32::FatImage image = makeImage();

    image.writeFile("/VeryLongFileNameAlpha.txt", std::string("a"));
    image.writeFile("/VeryLongFileNameBeta.txt", std::string("b"));
    image.writeFile("/VeryLongFileNameGamma.txt", std::string("c"));

    std::vector<std::string> shorts = rootShortNames(image);
    CHECK(containsName(shorts, "VERYLO~1.TXT"));
    CHECK(containsName(shorts, "VERYLO~2.TXT"));
    CHECK(containsName(shorts, "VERYLO~3.TXT"));

    const fat32::DirEntry alpha = image.stat("/VeryLongFileNameAlpha.txt");
    CHECK(alpha.hasLfn);
    CHECK(alpha.name == "VeryLongFileNameAlpha.txt");
    CHECK(alpha.shortName == "VERYLO~1.TXT");

    // Unicode-only base names sanitize to an empty prefix -> deterministic
    // fallback prefix with numeric tails and no directory collision.
    image.writeFile("/临时报告文件甲.txt", std::vector<uint8_t>{0xE7, 0x94, 0xB2});
    image.writeFile("/临时报告文件乙.txt", std::vector<uint8_t>{0xE4, 0xB9, 0x99});
    const fat32::DirEntry unicode1 = image.stat("/临时报告文件甲.txt");
    const fat32::DirEntry unicode2 = image.stat("/临时报告文件乙.txt");
    CHECK(unicode1.hasLfn);
    CHECK(unicode2.hasLfn);
    CHECK(unicode1.shortName == "LFN~1.TXT");
    CHECK(unicode2.shortName == "LFN~2.TXT");
    CHECK(unicode1.name == "临时报告文件甲.txt");
    CHECK(unicode2.name == "临时报告文件乙.txt");

    // All generated short names in the directory are unique.
    shorts = rootShortNames(image);
    std::set<std::string> unique(shorts.begin(), shorts.end());
    CHECK_EQ(unique.size(), shorts.size());

    // Nested long Unicode path resolves and round-trips.
    image.createDirectory("/嵌入式引导目录");
    const std::string nested = "/嵌入式引导目录/很长的Unicode文件名_2026年度报告_final.dat";
    const std::vector<uint8_t> payload = patterned(4096, 0x55);
    image.writeFile(nested, payload);
    CHECK(image.exists(nested));
    CHECK(image.readFile(nested) == payload);
    const std::vector<fat32::DirEntry> sub = image.listDirectory("/嵌入式引导目录");
    CHECK_EQ(sub.size(), 1u);
    CHECK(sub[0].hasLfn);
    CHECK(sub[0].name == "很长的Unicode文件名_2026年度报告_final.dat");
}

// ---------------------------------------------------------------------------
// 5. Create / list / read / rename / delete lifecycle and slot cleanup
// ---------------------------------------------------------------------------

TEST(file_lifecycle_rename_delete) {
    fat32::FatImage image = makeImage();
    const std::vector<uint8_t> payload = patterned(1300, 0x11);

    image.createDirectory("/docs");
    const std::string longPath = "/docs/report long name.txt";
    image.writeFile(longPath, payload);
    CHECK(image.readFile(longPath) == payload);

    std::vector<fat32::DirEntry> entries = image.listDirectory("/docs");
    CHECK_EQ(entries.size(), 1u);
    CHECK(entries[0].hasLfn);
    CHECK(entries[0].name == "report long name.txt");

    // Rename across the same directory: content/chain preserved, old slots gone.
    const std::string newPath = "/docs/renamed report.dat";
    image.rename(longPath, newPath);
    CHECK(!image.exists(longPath));
    CHECK(image.exists(newPath));
    CHECK(image.readFile(newPath) == payload);

    const uint32_t docsCluster = image.resolveDirectoryCluster("/docs");
    const std::vector<fat32::ParsedEntry> parsed = image.readDirectoryParsed(docsCluster);
    size_t liveFiles = 0;
    size_t orphanRuns = 0;
    for (const fat32::ParsedEntry& pe : parsed) {
        if (pe.entry.shortName == "." || pe.entry.shortName == "..") continue;
        ++liveFiles;
        CHECK(pe.entry.name == "renamed report.dat");
    }
    for (const fat32::DirSlotGroup& group : image.scanDirectorySlots(docsCluster)) {
        if (!group.hasShort && !group.lfnOffsets.empty()) ++orphanRuns;
    }
    CHECK_EQ(liveFiles, 1u);
    CHECK_EQ(orphanRuns, 0u);

    // Delete the file: directory listing empty, FAT/FSInfo stay consistent.
    image.remove(newPath);
    CHECK(image.listDirectory("/docs").empty());
    CHECK_EQ(image.countFreeClusters(), image.readFsInfo().freeCount);

    // Deleted group slots carry the 0xE5 deletion marker on every slot.
    bool sawDeletedMarkers = false;
    const std::vector<uint32_t> slots = image.allDirectorySlotAddresses(docsCluster);
    for (uint32_t address : slots) {
        const uint8_t first = image.readByte(address);
        const uint8_t attr = image.readByte(address + 11);
        if (first == fat32::lfn::SLOT_DELETED &&
            (attr == fat32::lfn::ATTR_LONG_NAME || attr == fat32::lfn::ATTR_ARCHIVE)) {
            sawDeletedMarkers = true;
        }
    }
    CHECK(sawDeletedMarkers);

    image.remove("/docs");
    CHECK(!image.exists("/docs"));
    CHECK_EQ(image.countFreeClusters(), image.readFsInfo().freeCount);
}

// Overwrite an existing file replaces its chain without leaking clusters.
TEST(file_overwrite_replaces_chain) {
    fat32::FatImage image = makeImage();
    image.writeFile("/data.bin", patterned(3 * 512, 0x01));
    const uint32_t usedBefore = image.countFreeClusters();
    image.writeFile("/data.bin", patterned(10, 0x02));
    CHECK(image.readFile("/data.bin") == patterned(10, 0x02));
    // Old 3-cluster chain was freed; the tiny replacement consumes 1 cluster
    // (typically the first freed one), so free count rises by 2 net.
    CHECK_EQ(image.countFreeClusters(), usedBefore + 2u);
    CHECK_EQ(image.readFsInfo().freeCount, image.countFreeClusters());
}

// ---------------------------------------------------------------------------
// 6. LFN checksum mismatch repair
// ---------------------------------------------------------------------------

TEST(repair_lfn_checksum_mismatch) {
    fat32::FatImage image = makeImage();
    const std::string path = "/长文件名校验和测试文档.txt";
    image.writeFile(path, patterned(100, 0x22));

    const uint32_t root = image.geometry().rootCluster;
    const std::vector<fat32::DirSlotGroup> groups = image.scanDirectorySlots(root);
    const fat32::DirSlotGroup* target = nullptr;
    for (const fat32::DirSlotGroup& group : groups) {
        if (group.hasShort && !group.lfnOffsets.empty()) target = &group;
    }
    CHECK(target != nullptr);
    const uint8_t expected = target->expectedChecksum;
    for (uint32_t offset : target->lfnOffsets) {
        image.writeByte(offset + 13, 0x00);  // corrupt checksum byte
        CHECK_EQ(image.readByte(offset + 13), 0x00);
    }

    const fat32::RepairReport report = fat32::checkAndRepair(image);
    CHECK(report.ok);
    CHECK(report.hasAction(fat32::RepairActionKind::LfnChecksumFixed));
    CHECK_EQ(report.countAction(fat32::RepairActionKind::LfnChecksumFixed), 1u);

    for (uint32_t offset : target->lfnOffsets) {
        CHECK_EQ(static_cast<unsigned>(image.readByte(offset + 13)),
                 static_cast<unsigned>(expected));
    }
    CHECK(image.exists(path));
    const fat32::DirEntry entry = image.stat(path);
    CHECK(entry.hasLfn);
    CHECK(entry.name == "长文件名校验和测试文档.txt");
    CHECK(image.readFile(path) == patterned(100, 0x22));

    // Repair is idempotent on the healed image.
    const fat32::RepairReport second = fat32::checkAndRepair(image);
    CHECK(!second.hasAction(fat32::RepairActionKind::LfnChecksumFixed));
    CHECK_EQ(second.actions.size(), 0u);
}

// ---------------------------------------------------------------------------
// 7. Orphan / incomplete LFN slot cleanup
// ---------------------------------------------------------------------------

TEST(repair_orphan_lfn_slots) {
    fat32::FatImage image = makeImage();
    image.writeFile("/正常文件.txt", std::vector<uint8_t>{'o', 'k'});

    const uint32_t rootOffset = image.geometry().clusterByteOffset(image.geometry().rootCluster);
    // Slot 4 is the first 0x00 terminator right after the live file group
    // (LFN at slot 2, short at slot 3); an orphan LFN planted there is
    // reached by the directory scanner before the end marker.
    const uint32_t injectAddress = rootOffset + 4u * 32u;
    CHECK_EQ(image.readByte(injectAddress), 0x00);

    fat32::lfn::SlotBytes orphanSlot{};
    orphanSlot.fill(0);
    orphanSlot[0] = 0x41;  // claims a complete single-slot LFN
    orphanSlot[11] = fat32::lfn::ATTR_LONG_NAME;
    orphanSlot[13] = 0x5A;
    orphanSlot[1] = static_cast<uint8_t>('X');
    orphanSlot[2] = 0;
    for (uint32_t i = 0; i < 32; ++i) image.writeByte(injectAddress + i, orphanSlot[i]);

    const fat32::RepairReport report = fat32::checkAndRepair(image);
    CHECK(report.ok);
    CHECK(report.hasAction(fat32::RepairActionKind::LfnSlotsCleared));
    CHECK_EQ(static_cast<unsigned>(image.readByte(injectAddress)),
             static_cast<unsigned>(fat32::lfn::SLOT_DELETED));

    CHECK(image.exists("/正常文件.txt"));
    const std::vector<uint8_t> okBytes = {static_cast<uint8_t>('o'),
                                          static_cast<uint8_t>('k')};
    CHECK(image.readFile("/正常文件.txt") == okBytes);

    const fat32::RepairReport second = fat32::checkAndRepair(image);
    CHECK_EQ(second.actions.size(), 0u);
}

// ---------------------------------------------------------------------------
// 8. Cross-linked clusters: copy-separation, lossless, LOST.DIR recovery
// ---------------------------------------------------------------------------

TEST(repair_cross_link_copy_separation_lostdir) {
    fat32::FatImage image = makeImage();
    const uint32_t clusterSize = image.geometry().clusterBytes();
    const std::vector<uint8_t> alphaData = patterned(3u * clusterSize, 0xA0);
    const std::vector<uint8_t> betaData = patterned(3u * clusterSize, 0xB0);
    image.writeFile("/alpha.bin", alphaData);
    image.writeFile("/beta.bin", betaData);

    const std::vector<uint32_t> alphaChain = image.chainOfPath("/alpha.bin");
    const std::vector<uint32_t> betaChain = image.chainOfPath("/beta.bin");
    CHECK_EQ(alphaChain.size(), 3u);
    CHECK_EQ(betaChain.size(), 3u);
    const uint32_t a1 = alphaChain[1];
    const uint32_t b0 = betaChain[0];
    const uint32_t b1 = betaChain[1];
    const uint32_t b2 = betaChain[2];

    // Inject a cross-link: beta's middle cluster links into alpha's second
    // cluster, so a1/a2 are shared by both chains.
    image.fatWrite(b1, a1);
    const std::vector<uint8_t> corruptedBetaView = image.readFile("/beta.bin");
    CHECK_EQ(corruptedBetaView.size(), betaData.size());

    fat32::RepairOptions options;
    options.orphanPolicy = fat32::OrphanPolicy::LostDir;
    const fat32::RepairReport report = fat32::checkAndRepair(image, options);
    CHECK(report.ok);
    CHECK(report.hasAction(fat32::RepairActionKind::CrossLinkedCopied));
    CHECK(report.hasAction(fat32::RepairActionKind::OrphanToLostDir));

    // Alpha is untouched and fully readable.
    CHECK(image.readFile("/alpha.bin") == alphaData);
    // Beta's reachable bytes are preserved exactly by copy-separation.
    CHECK(image.readFile("/beta.bin") == corruptedBetaView);

    // No physical cluster is shared by two root-level file chains.
    std::set<uint32_t> owned;
    bool shared = false;
    for (const fat32::DirEntry& entry : image.listDirectory("/")) {
        if (entry.isDirectory()) continue;
        for (uint32_t cluster : image.chainOfPath("/" + entry.name)) {
            if (!owned.insert(cluster).second) shared = true;
        }
    }
    CHECK(!shared);

    // Abandoned beta clusters are recovered into /LOST.DIR as CHK files.
    const std::vector<fat32::DirEntry> lost = image.listDirectory("/LOST.DIR");
    CHECK(!lost.empty());
    std::vector<uint8_t> expectedChk1;
    const std::vector<uint8_t> cb0 = image.readCluster(b0);
    const std::vector<uint8_t> cb1 = image.readCluster(b1);
    expectedChk1.insert(expectedChk1.end(), cb0.begin(), cb0.end());
    expectedChk1.insert(expectedChk1.end(), cb1.begin(), cb1.end());
    CHECK(image.readFile("/LOST.DIR/FILE0001.CHK") == expectedChk1);
    CHECK(image.readFile("/LOST.DIR/FILE0002.CHK") == image.readCluster(b2));

    assertFatMirrorsIdentical(image);
    CHECK_EQ(image.readFsInfo().freeCount, image.countFreeClusters());

    // Second pass is a no-op: all chains disjoint, no orphans/LFN issues.
    const fat32::RepairReport second = fat32::checkAndRepair(image, options);
    CHECK_EQ(second.actions.size(), 0u);
}

// Same cross-link fault but the orphan policy reclaims the abandoned chain.
TEST(repair_cross_link_reclaim_policy) {
    fat32::FatImage image = makeImage();
    const uint32_t cs = image.geometry().clusterBytes();
    image.writeFile("/a.dat", patterned(2u * cs, 0xA1));
    image.writeFile("/b.dat", patterned(2u * cs, 0xB1));

    const std::vector<uint32_t> aChain = image.chainOfPath("/a.dat");
    const std::vector<uint32_t> bChain = image.chainOfPath("/b.dat");
    CHECK_EQ(aChain.size(), 2u);
    CHECK_EQ(bChain.size(), 2u);

    // Rewire beta's first link onto alpha's first cluster (shared suffix).
    image.fatWrite(bChain[0], aChain[0]);
    const std::vector<uint8_t> corruptedView = image.readFile("/b.dat");

    fat32::RepairOptions options;
    options.orphanPolicy = fat32::OrphanPolicy::Reclaim;
    const fat32::RepairReport report = fat32::checkAndRepair(image, options);
    CHECK(report.ok);
    CHECK(report.hasAction(fat32::RepairActionKind::CrossLinkedCopied));
    CHECK(report.hasAction(fat32::RepairActionKind::OrphanReclaimed));

    CHECK(image.readFile("/a.dat") == patterned(2u * cs, 0xA1));
    CHECK(image.readFile("/b.dat") == corruptedView);
    CHECK_EQ(image.fatEntry(bChain[0]), 0u);
    CHECK_EQ(image.fatEntry(bChain[1]), 0u);
    CHECK_EQ(image.readFsInfo().freeCount, image.countFreeClusters());
    assertFatMirrorsIdentical(image);
}

// ---------------------------------------------------------------------------
// 9. Self-loop cluster chain truncation with file-size correction
// ---------------------------------------------------------------------------

TEST(repair_self_loop_chain) {
    fat32::FatImage image = makeImage();
    const uint32_t cs = image.geometry().clusterBytes();
    const std::vector<uint8_t> data = patterned(4u * cs, 0x33);
    image.writeFile("/loop.bin", data);

    const std::vector<uint32_t> chain = image.chainOfPath("/loop.bin");
    CHECK_EQ(chain.size(), 4u);
    image.fatWrite(chain[2], chain[1]);  // c2 -> c1 creates c1..c2 loop

    const fat32::RepairReport report = fat32::checkAndRepair(image);
    CHECK(report.ok);
    CHECK(report.hasAction(fat32::RepairActionKind::LoopTruncated));

    const fat32::DirEntry fixed = image.stat("/loop.bin");
    CHECK_EQ(fixed.size, 3u * cs);
    CHECK_EQ(image.fatEntry(chain[2]), 0x0FFFFFFFu);
    const fat32::ChainWalk walk = image.walkChain(fixed.firstCluster);
    CHECK(walk.status == fat32::ChainWalk::Status::EndOfChain);
    CHECK_EQ(walk.clusters.size(), 3u);

    const std::vector<uint8_t> restored = image.readFile("/loop.bin");
    CHECK_EQ(restored.size(), 3u * cs);
    CHECK_EQ(std::memcmp(restored.data(), data.data(), 3u * cs), 0);

    // Head self-loop: only the first cluster is recoverable.
    fat32::FatImage image2 = makeImage();
    image2.writeFile("/self.bin", data);
    const std::vector<uint32_t> chain2 = image2.chainOfPath("/self.bin");
    image2.fatWrite(chain2[0], chain2[0]);
    const fat32::RepairReport report2 = fat32::checkAndRepair(image2);
    CHECK(report2.hasAction(fat32::RepairActionKind::LoopTruncated));
    CHECK_EQ(image2.stat("/self.bin").size, cs);
    const std::vector<uint8_t> firstCluster(data.begin(), data.begin() + cs);
    CHECK(image2.readFile("/self.bin") == firstCluster);
}

// ---------------------------------------------------------------------------
// 10. Dual-FAT divergence + FSInfo desync repair
// ---------------------------------------------------------------------------

TEST(repair_fat_mirror_desync) {
    fat32::FatImage image = makeImage();
    const std::vector<uint8_t> one = patterned(100, 0x01);
    const std::vector<uint8_t> two = patterned(2000, 0x02);
    image.writeFile("/one.txt", one);
    image.writeFile("/two long name.txt", two);

    const uint32_t fat1 = image.geometry().fatByteStart(1);
    // External power-loss style corruption of the second FAT copy.
    image.writeLe32(fat1 + 10u * 4u, 0xDEADBEEFu);
    image.writeLe32(fat1 + 20u * 4u, 0x12345678u);
    // Stale FSInfo free count.
    image.writeLe32(1u * 512u + 488, 12345u);

    const fat32::RepairReport report = fat32::checkAndRepair(image);
    CHECK(report.ok);
    CHECK(report.fatMirrorMismatchEntries >= 2u);
    CHECK(report.hasAction(fat32::RepairActionKind::FatMirrorsSynced));
    CHECK(report.hasAction(fat32::RepairActionKind::FsInfoRebuilt));

    assertFatMirrorsIdentical(image);
    CHECK_EQ(image.readFsInfo().freeCount, image.countFreeClusters());
    CHECK(image.readFile("/one.txt") == one);
    CHECK(image.readFile("/two long name.txt") == two);

    const fat32::RepairReport second = fat32::checkAndRepair(image);
    CHECK_EQ(second.actions.size(), 0u);
}

// ---------------------------------------------------------------------------
// 11. High 4 reserved bits of FAT entries are preserved on writes
// ---------------------------------------------------------------------------

TEST(fat_high_nibble_preserved) {
    const char* tempDir = std::getenv("TMPDIR");
    const std::string path =
        tempDir ? std::string(tempDir) + "/fat32_high_nibble.img"
                : std::string("fat32_high_nibble.img");

    // Part A: read-modify-write preserves the reserved high 4 bits, and
    // the bits survive save/load plus mirror writes.
    {
        fat32::FatImage image = makeImage();
        image.fatWriteRaw(100, 0x30000000u | 0x0FFFFFF8u);  // EOC + nibble 3
        image.fatWriteRaw(101, 0x70000000u | 2u);          // link + nibble 7

        CHECK(fat32::FatImage::isEndOfChain(image.fatEntry(100)));
        CHECK_EQ(image.fatRaw(100), 0x3FFFFFF8u);
        CHECK_EQ(image.fatEntry(101), 2u);
        CHECK(!fat32::FatImage::isBadCluster(image.fatEntry(101)));

        image.fatWrite(100, 0x0FFFFFFFu);
        CHECK_EQ(image.fatRaw(100), 0x3FFFFFFFu);
        image.fatWrite(101, 0x0FFFFFF7u);
        CHECK_EQ(image.fatRaw(101), 0x7FFFFFF7u);
        CHECK(fat32::FatImage::isBadCluster(image.fatEntry(101)));

        image.fatSyncMirrors();
        CHECK_EQ(image.readLe32(image.geometry().fatByteStart(1) + 100u * 4u),
                 0x3FFFFFFFu);
        CHECK_EQ(image.readLe32(image.geometry().fatByteStart(1) + 101u * 4u),
                 0x7FFFFFF7u);

        image.saveFile(path);
        fat32::FatImage loaded = fat32::FatImage::openFile(path);
        CHECK_EQ(loaded.fatRaw(100), 0x3FFFFFFFu);
        CHECK_EQ(loaded.fatRaw(101), 0x7FFFFFF7u);
        std::remove(path.c_str());
    }

    // Part B: a healthy image whose live chain tail carries a high nibble
    // is left untouched by repair and the nibble survives mirror sync.
    {
        fat32::FatImage image = makeImage();
        const std::vector<uint8_t> payload = patterned(512, 0x99);
        image.writeFile("/high.txt", payload);
        const std::vector<uint32_t> chain = image.chainOfPath("/high.txt");
        CHECK_EQ(chain.size(), 1u);
        const uint32_t tail = chain.back();
        image.fatWriteRaw(tail, 0x90000000u | 0x0FFFFFFFu);

        const fat32::RepairReport report = fat32::checkAndRepair(image);
        CHECK(report.ok);
        CHECK_EQ(report.actions.size(), 0u);
        CHECK_EQ(image.fatRaw(tail), 0x9FFFFFFFu);
        CHECK_EQ(image.readLe32(image.geometry().fatByteStart(1) + tail * 4u),
                 0x9FFFFFFFu);
        CHECK(image.readFile("/high.txt") == payload);
    }
}

// ---------------------------------------------------------------------------
// 12. Image save/load round trip with Unicode tree
// ---------------------------------------------------------------------------

TEST(image_save_load_roundtrip) {
    fat32::FatImage image = makeImage();
    image.createDirectory("/数据");
    const std::vector<uint8_t> payload = patterned(5000, 0x77);
    image.writeFile("/数据/测试文件.bin", payload);

    const char* tempDir = std::getenv("TMPDIR");
    const std::string path =
        tempDir ? std::string(tempDir) + "/fat32_roundtrip.img"
                : std::string("fat32_roundtrip.img");
    image.saveFile(path);

    fat32::FatImage loaded = fat32::FatImage::openFile(path);
    CHECK(loaded.exists("/数据/测试文件.bin"));
    CHECK(loaded.readFile("/数据/测试文件.bin") == payload);
    const std::vector<fat32::DirEntry> entries = loaded.listDirectory("/数据");
    CHECK_EQ(entries.size(), 1u);
    CHECK(entries[0].name == "测试文件.bin");
    assertFatMirrorsIdentical(loaded);
    std::remove(path.c_str());
}

// ---------------------------------------------------------------------------
// 13. Very long name spanning many LFN slots, end-to-end
// ---------------------------------------------------------------------------

TEST(long_name_many_lfn_slots_end_to_end) {
    fat32::FatImage image = makeImage();
    const std::string longName =
        std::string(110, 'A') + "_VeryLong_2026_" + "\xe6\x8a\xa5\xe5\x91\x8a" + ".txt";
    const std::string path = "/" + longName;
    const std::vector<uint8_t> payload = patterned(7000, 0x42);  // 14 clusters

    image.writeFile(path, payload);
    CHECK(image.exists(path));
    const fat32::DirEntry entry = image.stat(path);
    CHECK(entry.hasLfn);
    CHECK(entry.name == longName);
    CHECK(entry.shortName == "AAAAAA~1.TXT");  // 6-char prefix + numeric tail
    CHECK(image.readFile(path) == payload);

    const fat32::RepairReport report = fat32::checkAndRepair(image);
    CHECK(report.ok);
    CHECK_EQ(report.actions.size(), 0u);
    CHECK_EQ(image.readFsInfo().freeCount, image.countFreeClusters());
}

// ---------------------------------------------------------------------------
// 14. Directory chain extension across clusters (many 8.3 entries)
// ---------------------------------------------------------------------------

TEST(directory_chain_extension_many_entries) {
    fat32::FatImage image = makeImage();
    constexpr uint32_t fileCount = 25;

    for (uint32_t i = 0; i < fileCount; ++i) {
        char name[24] = {};
        std::snprintf(name, sizeof(name), "/FILE%03u.TXT", i);
        const std::vector<uint8_t> data(1, static_cast<uint8_t>(i));
        image.writeFile(name, data);
    }

    const std::vector<fat32::DirEntry> entries = image.listDirectory("/");
    CHECK_EQ(entries.size(), fileCount);
    for (uint32_t i = 0; i < fileCount; ++i) {
        char path[24] = {};
        std::snprintf(path, sizeof(path), "/FILE%03u.TXT", i);
        const std::vector<uint8_t> data = image.readFile(path);
        CHECK_EQ(data.size(), 1u);
        CHECK_EQ(static_cast<unsigned>(data[0]), static_cast<unsigned>(i));
    }

    // Root directory chain was extended with a second cluster.
    const fat32::ChainWalk rootWalk =
        image.walkChain(image.geometry().rootCluster);
    CHECK(rootWalk.status == fat32::ChainWalk::Status::EndOfChain);
    CHECK_EQ(rootWalk.clusters.size(), 2u);

    const fat32::RepairReport report = fat32::checkAndRepair(image);
    CHECK(report.ok);
    CHECK_EQ(report.actions.size(), 0u);
    CHECK_EQ(image.readFsInfo().freeCount, image.countFreeClusters());
    assertFatMirrorsIdentical(image);
}

int main() {
    int passed = 0;
    for (const auto& [name, fn] : testRegistry().tests) {
        std::cout << "[ RUN  ] " << name << '\n';
        try {
            fn();
            ++passed;
            std::cout << "[  OK  ] " << name << '\n';
        } catch (const std::exception& error) {
            std::cerr << "[ FAIL ] " << name << ": " << error.what() << '\n';
        }
    }
    std::cout << "\n" << passed << "/" << testRegistry().tests.size()
              << " test(s) passed; " << g_checks << " assertions; "
              << g_failures << " failed checks\n";
    return g_failures == 0 && passed == static_cast<int>(testRegistry().tests.size())
               ? 0
               : 1;
}

#include "fat32/fat32.hpp"

#include <cstdio>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace fat32 {

namespace {

struct Node {
    std::string path;
    uint32_t shortOffset = 0;
    ParsedEntry parsed;
};

bool sameName(const std::string& a, const std::string& b) {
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

std::string chkName(uint32_t index) {
    char number[16] = {};
    std::snprintf(number, sizeof(number), "%04u", index);
    return std::string("FILE") + number + ".CHK";
}

// Depth-first traversal of every directory reachable from the root.
void collectTree(FatImage& image, std::vector<Node>& nodes,
                 std::vector<uint32_t>& directoryClusters, RepairReport& report) {
    std::vector<std::pair<uint32_t, std::string>> stack;
    stack.emplace_back(image.geometry().rootCluster, std::string("/"));
    std::unordered_set<uint32_t> visitedDirectories;

    while (!stack.empty()) {
        const auto [cluster, path] = stack.back();
        stack.pop_back();
        if (!visitedDirectories.insert(cluster).second) continue;
        directoryClusters.push_back(cluster);

        std::vector<ParsedEntry> entries;
        try {
            entries = image.readDirectoryParsed(cluster);
        } catch (const FatError& error) {
            report.ok = false;
            report.errors.push_back(std::string("cannot read directory cluster ") +
                                    std::to_string(cluster) + ": " + error.what());
            continue;
        }

        for (const ParsedEntry& entry : entries) {
            if (entry.entry.shortName == "." || entry.entry.shortName == "..") continue;
            if (entry.entry.isVolumeLabel()) continue;
            const std::string childPath =
                (path == "/") ? ("/" + entry.entry.name) : (path + "/" + entry.entry.name);
            Node node;
            node.path = childPath;
            node.shortOffset = entry.shortSlotOffset;
            node.parsed = entry;
            nodes.push_back(std::move(node));
            if (entry.entry.isDirectory() && entry.entry.firstCluster >= 2) {
                stack.emplace_back(entry.entry.firstCluster, childPath);
            }
        }
    }
}

// Follow an orphan chain from `start` while staying inside the orphan set.
// Cycle-safe; marks every visited cluster as assigned. Returns the chain.
std::vector<uint32_t> walkOrphanChain(
    FatImage& image, uint32_t start, uint32_t totalClusters,
    const std::unordered_set<uint32_t>& orphanSet,
    std::unordered_set<uint32_t>& assigned) {
    std::vector<uint32_t> chain;
    std::unordered_set<uint32_t> seen;
    uint32_t current = start;
    while (current >= 2 && current <= totalClusters && orphanSet.count(current) != 0 &&
           seen.count(current) == 0) {
        seen.insert(current);
        assigned.insert(current);
        chain.push_back(current);
        const uint32_t next = image.fatEntry(current);
        if (FatImage::isEndOfChain(next) || FatImage::isBadCluster(next)) break;
        current = next;
    }
    // Normalize the tail: sever a link leaving the orphan set or close a loop.
    if (!chain.empty()) {
        const uint32_t last = chain.back();
        const uint32_t next = image.fatEntry(last);
        if (!FatImage::isEndOfChain(next)) {
            image.fatWrite(last, 0x0FFFFFFFu);
        }
    }
    return chain;
}

}  // namespace

RepairReport checkAndRepair(FatImage& image, const RepairOptions& options) {
    RepairReport report;
    const Geometry& geometry = image.geometry();
    const uint32_t totalClusters = geometry.totalDataClusters();
    report.freeClustersBefore = image.countFreeClusters();

    // ---- 0. Detect divergence between the two FAT mirrors -----------------
    uint32_t mirrorMismatches = 0;
    const uint32_t fatBytes = geometry.fatRegionBytes();
    for (uint32_t offset = 0; offset + 4 <= fatBytes; offset += 4) {
        const uint32_t first = image.readLe32(geometry.fat0ByteStart() + offset);
        const uint32_t second = image.readLe32(geometry.fatByteStart(1) + offset);
        if (first != second) ++mirrorMismatches;
    }
    report.fatMirrorMismatchEntries = mirrorMismatches;

    // ---- 1. Collect the directory tree and every referenced chain ---------
    std::vector<Node> nodes;
    std::vector<uint32_t> directoryClusters;
    collectTree(image, nodes, directoryClusters, report);

    // ---- 2. Self-loop / broken chain truncation --------------------------
    for (Node& node : nodes) {
        const uint32_t start = node.parsed.entry.firstCluster;
        if (start < 2) continue;
        const ChainWalk walk = image.walkChain(start);
        if (walk.status == ChainWalk::Status::EndOfChain) continue;
        if (walk.clusters.empty()) {
            report.ok = false;
            report.errors.push_back("cannot repair chain of " + node.path);
            continue;
        }
        const uint32_t lastCluster = walk.clusters.back();
        image.fatWrite(lastCluster, 0x0FFFFFFFu);  // truncate at prefix tail

        const bool loop = walk.status == ChainWalk::Status::Cycle;
        if (!node.parsed.entry.isDirectory()) {
            const uint64_t chainBytes =
                static_cast<uint64_t>(walk.clusters.size()) * geometry.clusterBytes();
            uint32_t newSize = node.parsed.entry.size;
            if (static_cast<uint64_t>(newSize) > chainBytes) {
                newSize = static_cast<uint32_t>(chainBytes);
            }
            if (newSize != node.parsed.entry.size) {
                image.patchShortSize(node.shortOffset, newSize);
                node.parsed.entry.size = newSize;
            }
        }
        report.add(loop ? RepairActionKind::LoopTruncated
                        : RepairActionKind::ChainTruncated,
                   node.path,
                   loop ? "cyclic cluster chain truncated at first repetition"
                        : "broken cluster chain truncated",
                   static_cast<uint32_t>(walk.clusters.size()));
    }

    // ---- 3. Cross-linked clusters: copy-separate later owners ------------
    std::vector<ChainWalk> walks(nodes.size());
    std::map<uint32_t, std::vector<size_t>> owners;
    for (size_t i = 0; i < nodes.size(); ++i) {
        const uint32_t start = nodes[i].parsed.entry.firstCluster;
        if (start < 2) continue;
        walks[i] = image.walkChain(start);
        for (uint32_t cluster : walks[i].clusters) {
            owners[cluster].push_back(i);  // indices ascending
        }
    }

    std::vector<bool> duplicateChain(nodes.size(), false);
    for (const auto& entry : owners) {
        const std::vector<size_t>& ownersOfCluster = entry.second;
        if (ownersOfCluster.size() <= 1) continue;
        const size_t canonical = ownersOfCluster.front();  // first traversed owner
        for (size_t owner : ownersOfCluster) {
            if (owner != canonical) duplicateChain[owner] = true;
        }
    }

    for (size_t i = 0; i < nodes.size(); ++i) {
        if (!duplicateChain[i] || walks[i].clusters.empty()) continue;
        const std::vector<uint32_t>& oldChain = walks[i].clusters;
        std::vector<uint32_t> privateChain;
        privateChain.reserve(oldChain.size());
        for (uint32_t oldCluster : oldChain) {
            const uint32_t freshCluster = image.allocateCluster();
            const std::vector<uint8_t> block = image.readCluster(oldCluster);
            image.writeCluster(freshCluster, block.data(), geometry.clusterBytes());
            privateChain.push_back(freshCluster);
        }
        for (size_t k = 0; k + 1 < privateChain.size(); ++k) {
            image.fatWrite(privateChain[k], privateChain[k + 1]);
        }
        // The final fresh cluster was marked EOC by allocateCluster().
        image.patchShortCluster(nodes[i].shortOffset, privateChain.front());
        nodes[i].parsed.entry.firstCluster = privateChain.front();
        report.add(RepairActionKind::CrossLinkedCopied, nodes[i].path,
                   "shared clusters copied into a private chain",
                   static_cast<uint32_t>(privateChain.size()));
    }

    // ---- 4. Orphaned allocated cluster chains ----------------------------
    std::unordered_set<uint32_t> reachable;
    // The root directory cluster is never represented as a Node; seed the
    // reachable set with its chain (and every directory chain via nodes).
    const ChainWalk rootDirectoryWalk = image.walkChain(geometry.rootCluster);
    for (uint32_t cluster : rootDirectoryWalk.clusters) reachable.insert(cluster);
    for (const Node& node : nodes) {
        const uint32_t start = node.parsed.entry.firstCluster;
        if (start < 2) continue;
        const ChainWalk walk = image.walkChain(start);
        for (uint32_t cluster : walk.clusters) reachable.insert(cluster);
    }

    std::vector<uint32_t> orphans;
    for (uint32_t cluster = 2; cluster <= totalClusters; ++cluster) {
        const uint32_t value = image.fatEntry(cluster);
        if (value == 0 || FatImage::isBadCluster(value)) continue;
        if (reachable.count(cluster) == 0) orphans.push_back(cluster);
    }

    std::unordered_set<uint32_t> orphanSet(orphans.begin(), orphans.end());
    std::unordered_map<uint32_t, std::vector<uint32_t>> predecessors;
    for (uint32_t cluster : orphans) {
        const uint32_t next = image.fatEntry(cluster);
        if (orphanSet.count(next) != 0) predecessors[next].push_back(cluster);
    }

    std::unordered_set<uint32_t> assigned;
    auto recoverChain = [&](const std::vector<uint32_t>& chain) {
        if (chain.empty()) return;
        if (options.orphanPolicy == OrphanPolicy::Reclaim) {
            for (uint32_t cluster : chain) image.fatWrite(cluster, 0);
            report.add(RepairActionKind::OrphanReclaimed, std::string(),
                       "orphan chain returned to free pool",
                       static_cast<uint32_t>(chain.size()));
            return;
        }

        if (!image.exists("/LOST.DIR")) image.createDirectory("/LOST.DIR");
        uint32_t lostCluster = 0;
        try {
            lostCluster = image.resolveDirectoryCluster("/LOST.DIR");
        } catch (const FatError& error) {
            report.ok = false;
            report.errors.push_back(std::string("cannot create LOST.DIR: ") + error.what());
            return;
        }
        const std::vector<DirEntry> existing = image.listDirectory("/LOST.DIR");
        uint32_t index = 1;
        std::string name = chkName(index);
        while (true) {
            bool used = false;
            for (const DirEntry& entry : existing) {
                if (sameName(entry.shortName, name) || sameName(entry.name, name)) {
                    used = true;
                    break;
                }
            }
            if (!used) break;
            ++index;
            name = chkName(index);
        }
        const uint64_t byteCount =
            static_cast<uint64_t>(chain.size()) * geometry.clusterBytes();
        const uint32_t size = byteCount > 0xFFFFFFFFu ? 0xFFFFFFFFu
                                                      : static_cast<uint32_t>(byteCount);
        image.insertDirectoryEntry(lostCluster, lfn::utf8ToUtf16(name),
                                   lfn::ATTR_ARCHIVE, chain.front(), size);
        report.add(RepairActionKind::OrphanToLostDir, "/LOST.DIR/" + name,
                   "orphan chain recovered as a CHK file",
                   static_cast<uint32_t>(chain.size()));
    };

    // Chain heads: orphan clusters with no orphan predecessor.
    std::vector<uint32_t> heads;
    for (uint32_t cluster : orphans) {
        if (predecessors.count(cluster) == 0) heads.push_back(cluster);
    }
    for (uint32_t head : heads) {
        if (assigned.count(head) != 0) continue;
        const std::vector<uint32_t> chain =
            walkOrphanChain(image, head, totalClusters, orphanSet, assigned);
        recoverChain(chain);
    }
    // Remaining orphans are cycle components (every node has a predecessor).
    for (uint32_t cluster : orphans) {
        if (assigned.count(cluster) != 0) continue;
        const std::vector<uint32_t> chain =
            walkOrphanChain(image, cluster, totalClusters, orphanSet, assigned);
        recoverChain(chain);
    }

    // ---- 5. Orphan / corrupted LFN slots ---------------------------------
    if (options.repairLfn) {
        std::vector<uint32_t> lfnDirectories = directoryClusters;
        if (options.orphanPolicy == OrphanPolicy::LostDir && image.exists("/LOST.DIR")) {
            try {
                lfnDirectories.push_back(image.resolveDirectoryCluster("/LOST.DIR"));
            } catch (const FatError&) {
                // LOST.DIR unavailable; nothing else to scan.
            }
        }
        for (uint32_t directoryCluster : lfnDirectories) {
            std::vector<DirSlotGroup> groups;
            try {
                groups = image.scanDirectorySlots(directoryCluster);
            } catch (const FatError& error) {
                report.ok = false;
                report.errors.push_back(std::string("cannot scan LFN slots in dir ") +
                                       std::to_string(directoryCluster) + ": " + error.what());
                continue;
            }
            for (const DirSlotGroup& group : groups) {
                if (group.lfnOffsets.empty()) continue;
                if (!group.hasShort) {
                    for (uint32_t offset : group.lfnOffsets) {
                        image.writeByte(offset, lfn::SLOT_DELETED);
                    }
                    report.add(RepairActionKind::LfnSlotsCleared,
                               "dir-cluster-" + std::to_string(directoryCluster),
                               "orphan LFN run without a short entry cleared",
                               static_cast<uint32_t>(group.lfnOffsets.size()));
                    continue;
                }
                std::vector<lfn::SlotBytes> slots;
                slots.reserve(group.lfnOffsets.size());
                for (uint32_t offset : group.lfnOffsets) {
                    lfn::SlotBytes slot{};
                    for (uint32_t i = 0; i < 32; ++i) {
                        slot[i] = image.readByte(offset + i);
                    }
                    slots.push_back(slot);
                }
                std::u16string decoded;
                bool checksumOk = false;
                const bool structuralOk = lfn::decodePhysicalSlots(
                    slots, group.expectedChecksum, decoded, &checksumOk);
                if (!structuralOk) {
                    for (uint32_t offset : group.lfnOffsets) {
                        image.writeByte(offset, lfn::SLOT_DELETED);
                    }
                    report.add(RepairActionKind::LfnSlotsCleared,
                                "dir-cluster-" + std::to_string(directoryCluster),
                                "malformed/incomplete LFN sequence cleared",
                                static_cast<uint32_t>(group.lfnOffsets.size()));
                } else if (!checksumOk) {
                    for (uint32_t offset : group.lfnOffsets) {
                        image.writeByte(offset + 13, group.expectedChecksum);
                    }
                    report.add(RepairActionKind::LfnChecksumFixed,
                               "dir-cluster-" + std::to_string(directoryCluster),
                               "LFN checksum recomputed from short name",
                               static_cast<uint32_t>(group.lfnOffsets.size()));
                }
            }
        }
    }

    // ---- 6. Resync dual FAT tables and FSInfo ----------------------------
    if (options.syncFatMirrors) {
        image.fatSyncMirrors();
        if (mirrorMismatches > 0) {
            report.add(RepairActionKind::FatMirrorsSynced, "/",
                       std::to_string(mirrorMismatches) +
                           " divergent FAT entry/entries overwritten from FAT0",
                       mirrorMismatches);
        }
    }
    report.freeClustersAfter = image.countFreeClusters();
    if (options.updateFsInfo) {
        const FsInfoState fsInfo = image.readFsInfo();
        const uint32_t nextFree = image.firstFreeCluster(2);
        const bool stale = !fsInfo.leadSignatureOk || !fsInfo.structSignatureOk ||
                           !fsInfo.trailSignatureOk ||
                           fsInfo.freeCount != report.freeClustersAfter ||
                           fsInfo.nextFree != nextFree;
        if (stale) {
            image.writeFsInfo(report.freeClustersAfter, nextFree);
            report.add(RepairActionKind::FsInfoRebuilt, "/",
                       "free cluster count and next-free hint recomputed");
        }
    }
    return report;
}

}  // namespace fat32

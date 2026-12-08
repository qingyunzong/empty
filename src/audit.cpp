#include "audit.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace su {
namespace {

void addIssue(AuditReport& report, std::string issue) {
  if (report.issues.size() < 64) {
    report.issues.push_back(std::move(issue));
  }
}

}  // namespace

AuditReport auditImage(const std::vector<uint8_t>& image,
                       uint32_t totalBlocks) {
  AuditReport report;
  const size_t expected = static_cast<size_t>(totalBlocks) * kBlockSize;
  if (image.size() < expected) {
    report.malformed++;
    report.ok = false;
    addIssue(report, "disk image shorter than expected geometry");
    return report;
  }

  const bool magicOk = image[0] == 'S' && image[1] == 'U' && image[2] == 'F' &&
                       image[3] == 'S';
  if (!magicOk) {
    report.malformed++;
    addIssue(report, "missing SUFS superblock magic");
  }

  const auto blockData = [&](uint32_t block) -> const uint8_t* {
    return image.data() + static_cast<size_t>(block) * kBlockSize;
  };

  std::vector<uint8_t> inodeBitmap(kBlockSize, 0);
  std::vector<uint8_t> blockBitmap(kBlockSize, 0);
  std::copy_n(blockData(kInodeBitmapBlock), kBlockSize, inodeBitmap.begin());
  std::copy_n(blockData(kBlockBitmapBlock), kBlockSize, blockBitmap.begin());

  for (uint32_t b = 0; b < kMetaBlockEnd; ++b) {
    if (!bitGet(blockBitmap, b)) {
      report.malformed++;
      addIssue(report, "metadata block " + std::to_string(b) +
                           " is marked free in the block bitmap");
    }
  }

  std::map<uint32_t, uint64_t> inodeRefs;
  std::map<uint32_t, uint64_t> blockRefs;
  std::map<uint32_t, std::set<std::string>> dirNames;
  std::vector<uint32_t> modes(kMaxInodes, 0);
  std::vector<uint32_t> nlinks(kMaxInodes, 0);

  for (uint32_t ino = 0; ino < kMaxInodes; ++ino) {
    const uint8_t* raw = blockData(inodeBlock(ino)) + inodeOffset(ino);
    DiskInode inode = decodeInode(raw);
    modes[ino] = inode.mode;
    nlinks[ino] = inode.nlink;

    const bool allocated = bitGet(inodeBitmap, ino);
    if (inode.mode != 0 && !allocated) {
      report.malformed++;
      addIssue(report, "inode " + std::to_string(ino) +
                           " is initialised but its bitmap bit is clear");
    }
    if (inode.mode == 0) {
      continue;
    }
    if (inode.mode != static_cast<uint32_t>(InodeMode::File) &&
        inode.mode != static_cast<uint32_t>(InodeMode::Directory)) {
      report.malformed++;
      addIssue(report, "inode " + std::to_string(ino) +
                           " has an unknown mode");
      continue;
    }
    if (!allocated) {
      continue;
    }

    for (uint32_t i = 0; i < kDirectBlocks; ++i) {
      const uint32_t block = inode.direct[i];
      if (block == kNoBlock) {
        continue;
      }
      if (block >= totalBlocks || block < kRootDirBlock) {
        report.danglingBlockPointers++;
        addIssue(report, "inode " + std::to_string(ino) + " direct[" +
                             std::to_string(i) + "] points outside payload: " +
                             std::to_string(block));
        continue;
      }
      blockRefs[block]++;

      if (inode.mode != static_cast<uint32_t>(InodeMode::Directory)) {
        continue;
      }
      for (uint32_t slot = 0; slot < kEntriesPerBlock; ++slot) {
        const uint8_t* rawEntry =
            blockData(block) + dirEntryOffset(slot);
        DiskDirEntry entry = decodeDirEntry(rawEntry);
        if (entry.inode == kEmptyInode) {
          continue;
        }
        if (entry.name.empty() || entry.name.size() > kNameMax ||
            entry.inode >= kMaxInodes) {
          report.danglingDirEntries++;
          addIssue(report, "directory block " + std::to_string(block) +
                               " slot " + std::to_string(slot) +
                               " has a malformed entry");
          continue;
        }
        if (!dirNames[ino].insert(entry.name).second) {
          report.malformed++;
          addIssue(report, "directory inode " + std::to_string(ino) +
                               " contains duplicate name " + entry.name);
        }
        inodeRefs[entry.inode]++;
        const DiskInode target = decodeInode(
            blockData(inodeBlock(entry.inode)) + inodeOffset(entry.inode));
        if (!bitGet(inodeBitmap, entry.inode) || target.mode == 0) {
          report.danglingDirEntries++;
          addIssue(report, "directory entry " + entry.name + " in block " +
                               std::to_string(block) + " points to a free inode " +
                               std::to_string(entry.inode));
        }
      }
    }
  }

  for (const auto& [block, refs] : blockRefs) {
    if (!bitGet(blockBitmap, block)) {
      report.danglingBlockPointers++;
      addIssue(report, "block " + std::to_string(block) +
                           " is referenced but marked free in the bitmap");
    }
    if (refs > 1) {
      report.doubleAllocatedBlocks++;
      addIssue(report, "block " + std::to_string(block) + " is referenced " +
                           std::to_string(refs) + " times");
    }
  }

  // Reachability from the root separates "bounded reclaimable leak" from a
  // structurally reachable object.  Intermediate Soft Updates states are
  // allowed to leak unreachable allocations in the safe direction.
  std::vector<bool> reachableInode(kMaxInodes, false);
  std::vector<bool> reachableBlock(totalBlocks, false);
  std::vector<uint32_t> pendingInodes;
  pendingInodes.push_back(kRootInode);
  while (!pendingInodes.empty()) {
    const uint32_t ino = pendingInodes.back();
    pendingInodes.pop_back();
    if (ino >= kMaxInodes || reachableInode[ino] ||
        !bitGet(inodeBitmap, ino) || modes[ino] == 0) {
      continue;
    }
    reachableInode[ino] = true;
    const uint8_t* raw = blockData(inodeBlock(ino)) + inodeOffset(ino);
    const DiskInode inode = decodeInode(raw);
    for (uint32_t i = 0; i < kDirectBlocks; ++i) {
      const uint32_t block = inode.direct[i];
      if (block == kNoBlock || block >= totalBlocks || block < kRootDirBlock) {
        continue;
      }
      reachableBlock[block] = true;
      if (inode.mode != static_cast<uint32_t>(InodeMode::Directory)) {
        continue;
      }
      for (uint32_t slot = 0; slot < kEntriesPerBlock; ++slot) {
        const DiskDirEntry entry =
            decodeDirEntry(blockData(block) + dirEntryOffset(slot));
        if (entry.inode != kEmptyInode && entry.inode < kMaxInodes) {
          pendingInodes.push_back(entry.inode);
        }
      }
    }
  }

  for (uint32_t ino = 0; ino < kMaxInodes; ++ino) {
    if (!bitGet(inodeBitmap, ino)) {
      continue;
    }
    const uint64_t refs = inodeRefs[ino];
    if (!reachableInode[ino]) {
      report.orphanInodes++;
    }
    if (modes[ino] != 0 && nlinks[ino] < refs) {
      report.linkCountTooLow++;
      addIssue(report, "inode " + std::to_string(ino) + " has nlink=" +
                           std::to_string(nlinks[ino]) + " but " +
                           std::to_string(refs) + " directory references");
    }
  }

  for (uint32_t b = kRootDirBlock; b < totalBlocks; ++b) {
    if (bitGet(blockBitmap, b) && !reachableBlock[b]) {
      report.orphanBlocks++;
    }
  }

  if (modes[kRootInode] != static_cast<uint32_t>(InodeMode::Directory) ||
      !bitGet(inodeBitmap, kRootInode)) {
    report.malformed++;
    addIssue(report, "root inode is missing or not a directory");
  }

  report.ok = report.danglingDirEntries == 0 &&
              report.danglingBlockPointers == 0 &&
              report.doubleAllocatedBlocks == 0 &&
              report.linkCountTooLow == 0 && report.malformed == 0;
  return report;
}

std::string AuditReport::summary() const {
  std::ostringstream out;
  out << (ok ? "CONSISTENT" : "INCONSISTENT")
      << " danglingDirEntries=" << danglingDirEntries
      << " danglingBlockPointers=" << danglingBlockPointers
      << " doubleAllocatedBlocks=" << doubleAllocatedBlocks
      << " linkCountTooLow=" << linkCountTooLow
      << " orphanBlocks=" << orphanBlocks
      << " orphanInodes=" << orphanInodes << " malformed=" << malformed;
  if (!issues.empty()) {
    out << " firstIssue=\"" << issues.front() << "\"";
  }
  return out.str();
}

}  // namespace su

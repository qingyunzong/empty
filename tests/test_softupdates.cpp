#include <algorithm>
#include <cstdint>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "soft_updates.hpp"

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::vector<uint8_t> patterned(size_t size, uint8_t seed = 0x5A) {
  std::vector<uint8_t> data(size);
  for (size_t i = 0; i < size; ++i) {
    data[i] = static_cast<uint8_t>(seed + i);
  }
  return data;
}

// Audits the durable image after every simulated block write.  A thrown
// exception here represents a power loss that exposed an inconsistency.
class AuditGuard {
 public:
  explicit AuditGuard(su::SoftUpdatesFS& fs) : fs_(fs) {}

  void install() {
    fs_.setFlushObserver([this](su::BlockId block) {
      su::AuditReport report = fs_.auditDisk();
      reports_.push_back(report);
      maxOrphanBlocks_ = std::max(maxOrphanBlocks_, report.orphanBlocks);
      maxOrphanInodes_ = std::max(maxOrphanInodes_, report.orphanInodes);
      if (!report.ok) {
        throw std::runtime_error("post-flush audit failed at block " +
                                 std::to_string(block) + ": " +
                                 report.summary());
      }
    });
  }

  const std::vector<su::AuditReport>& reports() const { return reports_; }
  uint64_t maxOrphanBlocks() const { return maxOrphanBlocks_; }
  uint64_t maxOrphanInodes() const { return maxOrphanInodes_; }

 private:
  su::SoftUpdatesFS& fs_;
  std::vector<su::AuditReport> reports_;
  uint64_t maxOrphanBlocks_{0};
  uint64_t maxOrphanInodes_{0};
};

void requireFinalClean(const su::SoftUpdatesFS& fs) {
  su::AuditReport report = fs.auditDisk();
  require(report.ok, "final audit failed: " + report.summary());
  require(report.danglingDirEntries == 0, "dangling directory entries");
  require(report.danglingBlockPointers == 0, "dangling block pointers");
  require(report.doubleAllocatedBlocks == 0, "double allocated blocks");
  require(report.linkCountTooLow == 0, "link count below reference count");
  require(report.orphanBlocks == 0, "final orphan blocks: " +
                                        report.summary());
  require(report.orphanInodes == 0, "final orphan inodes: " +
                                        report.summary());
}

void testFormatAndCreate() {
  su::SoftUpdatesFS fs;
  AuditGuard guard(fs);
  guard.install();

  require(fs.auditDisk().ok, "fresh format must be consistent");
  fs.create(su::kDir1Inode, "alpha", patterned(300));
  fs.create(su::kDir2Inode, "beta", patterned(900, 0x11));
  su::FlushStats stats = fs.flushAll();
  require(stats.blockWrites > 0, "expected block writes");
  requireFinalClean(fs);
  require(fs.nodeCount(su::DepKind::InodeDep) >= 2, "inodedep nodes");
  require(fs.nodeCount(su::DepKind::PageDep) >= 2, "pagedep nodes");
  require(fs.nodeCount(su::DepKind::AllocDirect) >= 3, "allocdirect nodes");
  require(fs.nodeCount(su::DepKind::DirAdd) >= 2, "diradd nodes");
  for (const auto& report : guard.reports()) {
    require(report.ok, "intermediate audit failed: " + report.summary());
  }
}

void testDeleteAndFreeChain() {
  su::SoftUpdatesFS fs;
  AuditGuard guard(fs);
  guard.install();

  fs.create(su::kDir1Inode, "big", patterned(1500));
  fs.flushAll();
  requireFinalClean(fs);

  fs.unlink(su::kDir1Inode, "big");
  su::FlushStats stats = fs.flushAll();
  require(stats.blockWrites > 0, "delete should write blocks");
  require(fs.nodeCount(su::DepKind::FreeFrag) >= 3, "freefrag nodes");
  require(fs.nodeCount(su::DepKind::DirRem) >= 1, "dirrem nodes");
  requireFinalClean(fs);
  for (const auto& report : guard.reports()) {
    require(report.ok, "intermediate audit failed: " + report.summary());
    require(report.doubleAllocatedBlocks == 0, "double allocation");
  }
}

void testForcedBlockCycle() {
  su::SoftUpdatesFS fs;
  AuditGuard guard(fs);
  guard.install();

  fs.create(su::kDir1Inode, "x", patterned(250, 0x20));
  fs.create(su::kDir2Inode, "y", patterned(400, 0x30));
  fs.create(su::kDir2Inode, "z", patterned(1100, 0x40));
  fs.flushAll();
  requireFinalClean(fs);

  // Concurrent create/delete plus two cross-directory renames.  d1 gets Y and
  // removes X, while d2 gets X and removes Y; the directory blocks require one
  // another and each inode block requires the matching removal.  A block-level
  // cycle is unavoidable regardless of allocation interleaving.
  su::FlushStats stats = fs.runBatch([](su::SoftUpdatesFS& target) {
    target.unlink(su::kDir2Inode, "z");
    target.rename(su::kDir1Inode, "x", su::kDir2Inode, "x2");
    target.rename(su::kDir2Inode, "y", su::kDir1Inode, "y2");
    target.create(su::kDir1Inode, "w", patterned(900, 0x50));
    target.create(su::kDir2Inode, "v", patterned(64, 0x60));
  });

  require(stats.cyclesDetected > 0,
          "expected at least one detected block-level cycle");
  require(stats.changesRolledBack > 0,
          "expected local in-memory rollback to break the cycle");
  require(stats.changesRolledForward == stats.changesRolledBack,
          "every rollback must be followed by rollforward");
  require(stats.edgesReleased > 0,
          "satisfied dependency edges must be released after confirmation");
  require(!stats.rollbackLog.empty(), "rollback log should describe victims");
  require(guard.maxOrphanBlocks() <= 64,
          "forced-cycle transient orphan blocks exceeded bound");

  requireFinalClean(fs);
  for (const auto& report : guard.reports()) {
    require(report.ok, "post-write audit failed: " + report.summary());
    require(report.danglingDirEntries == 0, "dangling directory entry");
    require(report.doubleAllocatedBlocks == 0, "double allocation");
  }
}

void testConcurrentCreateDeleteRename() {
  su::SoftUpdatesFS fs;
  AuditGuard guard(fs);
  guard.install();

  for (uint32_t i = 0; i < 6; ++i) {
    const su::InodeNo dir = (i % 2 == 0) ? su::kDir1Inode : su::kDir2Inode;
    fs.create(dir, "f" + std::to_string(i), patterned(150 + i * 90));
  }
  fs.flushAll();
  requireFinalClean(fs);

  fs.runBatch([](su::SoftUpdatesFS& target) {
    target.unlink(su::kDir1Inode, "f0");
    target.unlink(su::kDir2Inode, "f3");
    target.rename(su::kDir2Inode, "f1", su::kDir1Inode, "f1r");
    target.rename(su::kDir1Inode, "f4", su::kDir2Inode, "f4r");
    target.create(su::kDir1Inode, "g0", patterned(220, 0x60));
    target.create(su::kDir2Inode, "g1", patterned(640, 0x70));
    target.unlink(su::kDir2Inode, "f5");
  });
  requireFinalClean(fs);
  require(guard.maxOrphanBlocks() <= 64,
          "orphan blocks exceeded bounded allowance: " +
              std::to_string(guard.maxOrphanBlocks()));
  require(guard.maxOrphanInodes() <= 32,
          "orphan inodes exceeded bounded allowance");

  fs.runBatch([](su::SoftUpdatesFS& target) {
    target.unlink(su::kDir1Inode, "f1r");
    target.unlink(su::kDir2Inode, "f4r");
    target.unlink(su::kDir1Inode, "f2");
    target.unlink(su::kDir1Inode, "g0");
    target.unlink(su::kDir2Inode, "g1");
  });
  requireFinalClean(fs);
  require(fs.nodeCount(su::DepKind::InodeDep) > 0, "inodedep accounting");
  require(fs.nodeCount(su::DepKind::PageDep) > 0, "pagedep accounting");
  require(fs.nodeCount(su::DepKind::AllocDirect) > 0, "allocdirect accounting");
  require(fs.nodeCount(su::DepKind::FreeFrag) > 0, "freefrag accounting");
  require(fs.nodeCount(su::DepKind::DirAdd) > 0, "diradd accounting");
  require(fs.nodeCount(su::DepKind::DirRem) > 0, "dirrem accounting");
}

void testDirectoryGrowthAndBulkDelete() {
  su::SoftUpdatesFS fs;
  AuditGuard guard(fs);
  guard.install();

  for (uint32_t i = 0; i < 20; ++i) {
    fs.create(su::kDir1Inode, "bulk" + std::to_string(i), patterned(40 + i));
  }
  fs.flushAll();
  requireFinalClean(fs);
  require(guard.maxOrphanBlocks() <= 64,
          "bulk-create orphan blocks out of bounds");

  fs.runBatch([](su::SoftUpdatesFS& target) {
    for (uint32_t i = 0; i < 20; ++i) {
      target.unlink(su::kDir1Inode, "bulk" + std::to_string(i));
    }
  });
  requireFinalClean(fs);
}

void testRepeatedAllocationChains() {
  su::SoftUpdatesFS fs;
  AuditGuard guard(fs);
  guard.install();

  for (uint32_t round = 0; round < 5; ++round) {
    const std::string name = "round" + std::to_string(round);
    fs.create(su::kDir1Inode, name, patterned(4000, round));
    fs.flushAll();
    requireFinalClean(fs);
    fs.unlink(su::kDir1Inode, name);
    fs.flushAll();
    requireFinalClean(fs);
    require(guard.maxOrphanBlocks() <= 64, "orphan bound");
  }
}

void testCreateRenameUnlinkInOneBatch() {
  su::SoftUpdatesFS fs;
  AuditGuard guard(fs);
  guard.install();

  // A file that is created, moved and removed before anything reaches disk.
  fs.runBatch([](su::SoftUpdatesFS& target) {
    target.create(su::kDir1Inode, "ephemeral", patterned(260, 0x44));
    target.rename(su::kDir1Inode, "ephemeral", su::kDir2Inode, "ephemeral2");
    target.unlink(su::kDir2Inode, "ephemeral2");
  });
  requireFinalClean(fs);
  for (const auto& report : guard.reports()) {
    require(report.ok, "intermediate audit failed: " + report.summary());
  }
}

using Test = std::pair<std::string, void (*)()>;

}  // namespace

int main() {
  const Test tests[] = {
      {"format and create", testFormatAndCreate},
      {"delete and free chain", testDeleteAndFreeChain},
      {"forced block cycle", testForcedBlockCycle},
      {"concurrent create delete rename", testConcurrentCreateDeleteRename},
      {"directory growth and bulk delete", testDirectoryGrowthAndBulkDelete},
      {"repeated allocation chains", testRepeatedAllocationChains},
      {"create rename unlink one batch", testCreateRenameUnlinkInOneBatch},
  };

  uint32_t failures = 0;
  for (const auto& test : tests) {
    try {
      test.second();
      std::cout << "[PASS] " << test.first << "\n";
    } catch (const std::exception& error) {
      ++failures;
      std::cout << "[FAIL] " << test.first << ": " << error.what() << "\n";
    }
  }
  if (failures != 0) {
    std::cout << failures << " test(s) failed\n";
    return 1;
  }
  std::cout << "all soft updates tests passed\n";
  return 0;
}

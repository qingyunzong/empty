#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "audit.hpp"
#include "fs_types.hpp"

namespace su {

using BlockId = uint32_t;
using InodeNo = uint32_t;
using ChangeId = uint64_t;
using NodeId = uint64_t;

// ---------------------------------------------------------------------------
// The six fine-grained dependency node classes used by Soft Updates.
// ---------------------------------------------------------------------------
enum class DepKind : uint8_t {
  InodeDep = 0,
  PageDep = 1,
  AllocDirect = 2,
  FreeFrag = 3,
  DirAdd = 4,
  DirRem = 5,
};

const char* depKindName(DepKind kind);

// A change is either an absolute byte-range assignment or a composable
// operation.  Bitmap and counter fields must use composable operations so
// that rolling back one change cannot resurrect a value that a later
// absolute assignment captured from the provisional snapshot.
enum class ChangeOp : uint8_t {
  Assign = 0,
  SetBits = 1,
  ClearBits = 2,
  AddU32 = 3,
};

// A single byte-range mutation staged against an in-memory block snapshot.
// `before` and `after` together are the local snapshot used for rollback and
// rollforward.  A change may only be made durable when every change named in
// `requiredChanges` entries are already durable (or share this block and are applied, since a
// single block write is atomic with respect to a crash).
struct Change {
  ChangeId id{0};
  NodeId owner{0};
  BlockId block{0};
  uint32_t offset{0};
  std::vector<uint8_t> before;
  std::vector<uint8_t> after;
  ChangeOp op{ChangeOp::Assign};
  int32_t delta{0};
  uint64_t seq{0};
  bool applied{true};
  bool durable{false};
  bool rolledBack{false};
  std::vector<ChangeId> requiredChanges;
  std::string label;
};

struct BlockPage {
  BlockId block{0};
  std::vector<uint8_t> base;  // durable image when the page was first touched
  std::vector<ChangeId> changeIds;
};

struct DepNode {
  NodeId id{0};
  DepKind kind{DepKind::InodeDep};
  std::string label;
  std::vector<NodeId> prerequisites;
  std::vector<ChangeId> owned;
  std::vector<NodeId> members;  // used by PageDep to list dir adds/removes
  std::vector<std::string> notes;
};

// ---------------------------------------------------------------------------
// Simulated block device.  All reads and writes are block sized.
// ---------------------------------------------------------------------------
class SimBlockDevice {
 public:
  explicit SimBlockDevice(uint32_t totalBlocks = kTotalBlocks,
                          uint32_t blockSize = kBlockSize);

  void readBlock(BlockId block, uint8_t* out) const;
  std::vector<uint8_t> readBlock(BlockId block) const;
  void writeBlock(BlockId block, const std::vector<uint8_t>& bytes);

  const std::vector<uint8_t>& image() const { return image_; }
  uint32_t totalBlocks() const { return totalBlocks_; }
  uint32_t blockSize() const { return blockSize_; }
  uint64_t writeCount() const { return writeCount_; }

 private:
  uint32_t totalBlocks_;
  uint32_t blockSize_;
  std::vector<uint8_t> image_;
  uint64_t writeCount_{0};
};

class DependencyGraph {
 public:
  NodeId addNode(DepKind kind, std::string label,
                 std::vector<NodeId> prerequisites = {});
  ChangeId addChange(NodeId owner, BlockId block, uint32_t offset,
                     std::vector<uint8_t> before,
                     std::vector<uint8_t> after,
                     std::vector<ChangeId> requiredChanges, std::string label,
                     ChangeOp op = ChangeOp::Assign, int32_t delta = 0);

  Change& change(ChangeId id);
  const Change& change(ChangeId id) const;
  DepNode& node(NodeId id);
  const DepNode& node(NodeId id) const;

  bool requirementSatisfied(const Change& change) const;
  std::size_t releaseSatisfiedEdges();
  bool allResolved() const;
  std::size_t pendingChanges() const;
  std::size_t countNodes(DepKind kind) const;

  const std::map<ChangeId, Change>& changes() const { return changes_; }
  const std::map<NodeId, DepNode>& nodes() const { return nodes_; }

 private:
  std::map<ChangeId, Change> changes_;
  std::map<NodeId, DepNode> nodes_;
  ChangeId nextChange_{1};
  NodeId nextNode_{1};
};

class PageCache {
 public:
  PageCache(SimBlockDevice& device, DependencyGraph& graph);

  BlockPage& pageFor(BlockId block);
  std::vector<uint8_t> working(BlockId block);
  void stage(ChangeId id);

  bool dirty(BlockId block) const;
  bool flushable(BlockId block) const;
  bool flush(BlockId block);

  std::vector<BlockId> dirtyBlocks() const;
  bool hasAppliedPending(BlockId block) const;
  bool hasSatisfiedAppliedPending(
      BlockId block, std::vector<ChangeId>* blocked = nullptr) const;

  void rollback(ChangeId id);
  void rollforward(ChangeId id);

 private:
  const BlockPage* findPage(BlockId block) const;
  bool anyAppliedPending(const BlockPage& page) const;

  SimBlockDevice& device_;
  DependencyGraph& graph_;
  std::map<BlockId, BlockPage> pages_;
};

struct FlushStats {
  uint64_t blockWrites{0};
  uint64_t cyclesDetected{0};
  uint64_t changesRolledBack{0};
  uint64_t changesRolledForward{0};
  uint64_t edgesReleased{0};
  std::vector<std::string> rollbackLog;
};

// ---------------------------------------------------------------------------
// Soft Updates file system core.
// ---------------------------------------------------------------------------
class SoftUpdatesFS {
 public:
  SoftUpdatesFS();

  // All mutating operations are deferred: they update the in-memory snapshot
  // and dependency graph immediately, but no block reaches the device until
  // flushAll() is called.  This makes any sequence of calls a batch.
  InodeNo create(InodeNo directory, const std::string& name,
                 const std::vector<uint8_t>& content = {});
  void rename(InodeNo oldDirectory, const std::string& oldName,
              InodeNo newDirectory, const std::string& newName);
  void unlink(InodeNo directory, const std::string& name);

  FlushStats flushAll();
  FlushStats runBatch(const std::function<void(SoftUpdatesFS&)>& body);

  AuditReport auditDisk() const { return auditImage(device_.image()); }

  void setFlushObserver(std::function<void(BlockId)> observer);

  const SimBlockDevice& device() const { return device_; }
  const DependencyGraph& graph() const { return graph_; }
  const PageCache& cache() const { return cache_; }

  std::size_t nodeCount(DepKind kind) const { return graph_.countNodes(kind); }
  std::string dependencyReport() const;

 private:
  struct EntryLocation {
    BlockId block{kNoBlock};
    uint32_t offset{0};
    uint32_t inode{kEmptyInode};
    bool found{false};
  };

  struct FreeSlot {
    BlockId block{kNoBlock};
    uint32_t offset{0};
    bool ok{false};
  };

  struct BlockAllocation {
    BlockId block{kNoBlock};
    NodeId node{0};
    ChangeId bitmapChange{0};
    ChangeId contentChange{0};
  };

  void format();

  NodeId inodeNode(InodeNo inode);
  NodeId pageNode(BlockId block);

  ChangeId stage(NodeId owner, BlockId block, uint32_t offset,
                 std::vector<uint8_t> after,
                 std::vector<ChangeId> requiredChanges,
                 std::string label);
  ChangeId stageBit(NodeId owner, BlockId block, uint32_t offset, uint8_t mask,
                    bool set, std::vector<ChangeId> requiredChanges,
                    std::string label);
  ChangeId stageDelta(NodeId owner, BlockId block, uint32_t offset,
                      int32_t delta, std::vector<ChangeId> requiredChanges,
                      std::string label);

  DiskInode readInode(InodeNo inode);
  std::vector<BlockId> dirBlocks(InodeNo directory);
  EntryLocation findEntry(InodeNo directory, const std::string& name);
  FreeSlot ensureDirSlot(InodeNo directory, const std::string& name,
                         std::vector<ChangeId>* extraRequirements);

  InodeNo allocateInode();
  BlockId allocateBlockNumber();
  BlockAllocation allocateBlock(NodeId owner, const std::vector<uint8_t>& content,
                                const std::string& tag);

  ChangeId stageInodeBitmap(InodeNo inode, NodeId owner, bool allocated,
                            std::vector<ChangeId> requiredChanges,
                            std::string label);
  ChangeId stageBlockBitmap(BlockId block, NodeId owner, bool allocated,
                            std::vector<ChangeId> requiredChanges,
                            std::string label);

  SimBlockDevice device_;
  DependencyGraph graph_;
  PageCache cache_;

  std::map<InodeNo, NodeId> inodeNodes_;
  std::map<BlockId, NodeId> pageNodes_;
  std::map<InodeNo, ChangeId> inodeInitChanges_;
  std::map<std::pair<BlockId, std::string>, ChangeId> lastDirAdds_;
  std::map<InodeNo, std::vector<ChangeId>> pendingDirAddsByInode_;
  std::map<InodeNo, std::vector<ChangeId>> pendingDirRemsByInode_;

  BlockId blockHint_{kPayloadBlockStart};
  InodeNo inodeHint_{kFirstFreeInode};
  std::function<void(BlockId)> flushObserver_;
};

}  // namespace su

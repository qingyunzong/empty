#include "soft_updates.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <sstream>
#include <stdexcept>

namespace su {

const char* depKindName(DepKind kind) {
  switch (kind) {
    case DepKind::InodeDep:
      return "inodedep";
    case DepKind::PageDep:
      return "pagedep";
    case DepKind::AllocDirect:
      return "allocdirect";
    case DepKind::FreeFrag:
      return "freefrag";
    case DepKind::DirAdd:
      return "diradd";
    case DepKind::DirRem:
      return "dirrem";
  }
  return "unknown";
}

// ---------------------------------------------------------------------------
// Simulated block device
// ---------------------------------------------------------------------------
SimBlockDevice::SimBlockDevice(uint32_t totalBlocks, uint32_t blockSize)
    : totalBlocks_(totalBlocks),
      blockSize_(blockSize),
      image_(static_cast<size_t>(totalBlocks) * blockSize, 0) {
  if (blockSize_ != kBlockSize) {
    throw std::invalid_argument("only 512 byte blocks are supported");
  }
}

void SimBlockDevice::readBlock(BlockId block, uint8_t* out) const {
  if (block >= totalBlocks_) {
    throw std::out_of_range("block read out of range");
  }
  std::memcpy(out, image_.data() + static_cast<size_t>(block) * blockSize_,
              blockSize_);
}

std::vector<uint8_t> SimBlockDevice::readBlock(BlockId block) const {
  std::vector<uint8_t> out(blockSize_, 0);
  readBlock(block, out.data());
  return out;
}

void SimBlockDevice::writeBlock(BlockId block,
                                const std::vector<uint8_t>& bytes) {
  if (block >= totalBlocks_) {
    throw std::out_of_range("block write out of range");
  }
  if (bytes.size() != blockSize_) {
    throw std::invalid_argument("block write size mismatch");
  }
  std::memcpy(image_.data() + static_cast<size_t>(block) * blockSize_,
              bytes.data(), blockSize_);
  ++writeCount_;
}

// ---------------------------------------------------------------------------
// Dependency graph
// ---------------------------------------------------------------------------
NodeId DependencyGraph::addNode(DepKind kind, std::string label,
                                std::vector<NodeId> prerequisites) {
  NodeId id = nextNode_++;
  DepNode node;
  node.id = id;
  node.kind = kind;
  node.label = std::move(label);
  node.prerequisites = std::move(prerequisites);
  nodes_[id] = std::move(node);
  return id;
}

ChangeId DependencyGraph::addChange(NodeId owner, BlockId block,
                                    uint32_t offset,
                                    std::vector<uint8_t> before,
                                    std::vector<uint8_t> after,
                                    std::vector<ChangeId> requiredChanges,
                                    std::string label, ChangeOp op,
                                    int32_t delta) {
  if (op == ChangeOp::Assign && after.empty()) {
    throw std::invalid_argument("empty metadata change");
  }
  if ((op == ChangeOp::SetBits || op == ChangeOp::ClearBits) &&
      after.size() != 1) {
    throw std::invalid_argument("bitmap operation needs a one byte mask");
  }
  auto ownerIt = nodes_.find(owner);
  if (ownerIt == nodes_.end()) {
    throw std::invalid_argument("change owner node does not exist");
  }
  ChangeId id = nextChange_++;
  Change change;
  change.id = id;
  change.owner = owner;
  change.block = block;
  change.offset = offset;
  change.before = std::move(before);
  change.after = std::move(after);
  change.op = op;
  change.delta = delta;
  change.seq = id;
  change.requiredChanges = std::move(requiredChanges);
  change.label = std::move(label);
  changes_[id] = std::move(change);
  ownerIt->second.owned.push_back(id);
  return id;
}

Change& DependencyGraph::change(ChangeId id) {
  auto it = changes_.find(id);
  if (it == changes_.end()) {
    throw std::out_of_range("unknown change id");
  }
  return it->second;
}

const Change& DependencyGraph::change(ChangeId id) const {
  auto it = changes_.find(id);
  if (it == changes_.end()) {
    throw std::out_of_range("unknown change id");
  }
  return it->second;
}

DepNode& DependencyGraph::node(NodeId id) {
  auto it = nodes_.find(id);
  if (it == nodes_.end()) {
    throw std::out_of_range("unknown dependency node id");
  }
  return it->second;
}

const DepNode& DependencyGraph::node(NodeId id) const {
  auto it = nodes_.find(id);
  if (it == nodes_.end()) {
    throw std::out_of_range("unknown dependency node id");
  }
  return it->second;
}

bool DependencyGraph::requirementSatisfied(const Change& change) const {
  for (ChangeId required : change.requiredChanges) {
    const Change& provider = this->change(required);
    if (provider.durable) {
      continue;
    }
    // Changes in one block are committed by a single atomic block write, so
    // a same-block provider that is currently applied is already safe.
    if (provider.block == change.block && provider.applied) {
      continue;
    }
    return false;
  }
  return true;
}

std::size_t DependencyGraph::releaseSatisfiedEdges() {
  std::size_t released = 0;
  for (auto& [id, change] : changes_) {
    (void)id;
    auto& edges = change.requiredChanges;
    const auto firstRemoved =
        std::remove_if(edges.begin(), edges.end(), [&](ChangeId required) {
          return changes_.at(required).durable;
        });
    released += static_cast<std::size_t>(edges.end() - firstRemoved);
    edges.erase(firstRemoved, edges.end());
  }
  return released;
}

bool DependencyGraph::allResolved() const {
  for (const auto& [id, change] : changes_) {
    (void)id;
    if (!change.durable) {
      return false;
    }
  }
  return true;
}

std::size_t DependencyGraph::pendingChanges() const {
  std::size_t count = 0;
  for (const auto& [id, change] : changes_) {
    (void)id;
    if (!change.durable) {
      ++count;
    }
  }
  return count;
}

std::size_t DependencyGraph::countNodes(DepKind kind) const {
  std::size_t count = 0;
  for (const auto& [id, node] : nodes_) {
    (void)id;
    if (node.kind == kind) {
      ++count;
    }
  }
  return count;
}

// ---------------------------------------------------------------------------
// Page cache / buffer layer
// ---------------------------------------------------------------------------
PageCache::PageCache(SimBlockDevice& device, DependencyGraph& graph)
    : device_(device), graph_(graph) {}

BlockPage& PageCache::pageFor(BlockId block) {
  auto it = pages_.find(block);
  if (it != pages_.end()) {
    return it->second;
  }
  BlockPage page;
  page.block = block;
  page.base = device_.readBlock(block);
  auto result = pages_.emplace(block, std::move(page));
  return result.first->second;
}

const BlockPage* PageCache::findPage(BlockId block) const {
  auto it = pages_.find(block);
  return it == pages_.end() ? nullptr : &it->second;
}

std::vector<uint8_t> PageCache::working(BlockId block) {
  BlockPage& page = pageFor(block);
  std::vector<uint8_t> bytes = page.base;
  for (ChangeId id : page.changeIds) {
    const Change& change = graph_.change(id);
    if (!change.applied) {
      continue;
    }
    switch (change.op) {
      case ChangeOp::Assign: {
        if (change.offset + change.after.size() > bytes.size()) {
          throw std::out_of_range("metadata change outside block");
        }
        std::copy(change.after.begin(), change.after.end(),
                  bytes.begin() + static_cast<std::ptrdiff_t>(change.offset));
        break;
      }
      case ChangeOp::SetBits:
        bytes.at(change.offset) =
            static_cast<uint8_t>(bytes.at(change.offset) | change.after[0]);
        break;
      case ChangeOp::ClearBits:
        bytes.at(change.offset) =
            static_cast<uint8_t>(bytes.at(change.offset) & ~change.after[0]);
        break;
      case ChangeOp::AddU32: {
        const uint32_t value = getU32(bytes.data(), change.offset);
        putU32(bytes, change.offset,
               static_cast<uint32_t>(value +
                                     static_cast<uint32_t>(change.delta)));
        break;
      }
    }
  }
  return bytes;
}

void PageCache::stage(ChangeId id) {
  Change& change = graph_.change(id);
  pageFor(change.block).changeIds.push_back(id);
}

bool PageCache::anyAppliedPending(const BlockPage& page) const {
  for (ChangeId id : page.changeIds) {
    const Change& change = graph_.change(id);
    if (change.applied && !change.durable) {
      return true;
    }
  }
  return false;
}

bool PageCache::dirty(BlockId block) const {
  const BlockPage* page = findPage(block);
  return page != nullptr && anyAppliedPending(*page);
}

bool PageCache::hasAppliedPending(BlockId block) const {
  const BlockPage* page = findPage(block);
  return page != nullptr && anyAppliedPending(*page);
}

bool PageCache::flushable(BlockId block) const {
  const BlockPage* page = findPage(block);
  if (page == nullptr) {
    return false;
  }
  bool any = false;
  for (ChangeId id : page->changeIds) {
    const Change& change = graph_.change(id);
    if (!change.applied || change.durable) {
      continue;
    }
    any = true;
    if (!graph_.requirementSatisfied(change)) {
      return false;
    }
  }
  return any;
}

bool PageCache::hasSatisfiedAppliedPending(
    BlockId block, std::vector<ChangeId>* blocked) const {
  const BlockPage* page = findPage(block);
  if (page == nullptr) {
    return false;
  }
  bool hasSatisfied = false;
  for (ChangeId id : page->changeIds) {
    const Change& change = graph_.change(id);
    if (!change.applied || change.durable) {
      continue;
    }
    if (graph_.requirementSatisfied(change)) {
      hasSatisfied = true;
    } else if (blocked != nullptr) {
      blocked->push_back(id);
    }
  }
  return hasSatisfied;
}

std::vector<BlockId> PageCache::dirtyBlocks() const {
  std::vector<BlockId> blocks;
  for (const auto& [block, page] : pages_) {
    if (anyAppliedPending(page)) {
      blocks.push_back(block);
    }
  }
  return blocks;
}

bool PageCache::flush(BlockId block) {
  if (!flushable(block)) {
    return false;
  }
  const std::vector<uint8_t> bytes = working(block);
  device_.writeBlock(block, bytes);

  BlockPage& page = pageFor(block);
  bool allDurable = true;
  for (ChangeId id : page.changeIds) {
    Change& change = graph_.change(id);
    if (change.applied && !change.durable) {
      change.durable = true;
    }
    if (!change.durable) {
      allDurable = false;
    }
  }
  if (allDurable) {
    // Compact a fully durable page: the base becomes the just-flushed image.
    page.base = bytes;
    page.changeIds.clear();
  }
  return true;
}

void PageCache::rollback(ChangeId id) {
  Change& change = graph_.change(id);
  if (!change.applied) {
    return;
  }
  change.applied = false;
  change.rolledBack = true;
}

void PageCache::rollforward(ChangeId id) {
  Change& change = graph_.change(id);
  if (change.applied) {
    return;
  }
  change.applied = true;
  change.rolledBack = false;
}

// ---------------------------------------------------------------------------
// Soft Updates core
// ---------------------------------------------------------------------------
SoftUpdatesFS::SoftUpdatesFS()
    : device_(kTotalBlocks, kBlockSize),
      graph_(),
      cache_(device_, graph_) {
  format();
}

void SoftUpdatesFS::format() {
  std::vector<uint8_t> super(kBlockSize, 0);
  super[0] = 'S';
  super[1] = 'U';
  super[2] = 'F';
  super[3] = 'S';
  putU32(super, 4, kTotalBlocks);
  putU32(super, 8, kMaxInodes);
  putU32(super, 12, kInodeTableStart);
  putU32(super, 16, kPayloadBlockStart);
  device_.writeBlock(kSuperBlock, super);

  std::vector<uint8_t> inodeBitmap(kBlockSize, 0);
  bitAssign(inodeBitmap, kRootInode, true);
  bitAssign(inodeBitmap, kDir1Inode, true);
  bitAssign(inodeBitmap, kDir2Inode, true);
  device_.writeBlock(kInodeBitmapBlock, inodeBitmap);

  std::vector<uint8_t> blockBitmap(kBlockSize, 0);
  for (uint32_t block = 0; block < kPayloadBlockStart; ++block) {
    bitAssign(blockBitmap, block, true);
  }
  device_.writeBlock(kBlockBitmapBlock, blockBitmap);

  auto makeDirBlock = [](const std::vector<DiskDirEntry>& entries) {
    std::vector<uint8_t> bytes(kBlockSize, 0xFF);
    for (uint32_t slot = 0; slot < entries.size(); ++slot) {
      const std::vector<uint8_t> encoded = encodeDirEntry(entries[slot]);
      std::copy(encoded.begin(), encoded.end(),
                bytes.begin() + static_cast<std::ptrdiff_t>(
                                    dirEntryOffset(slot)));
    }
    return bytes;
  };

  device_.writeBlock(
      kRootDirBlock,
      makeDirBlock({{kRootInode, "."}, {kRootInode, ".."},
                    {kDir1Inode, "d1"}, {kDir2Inode, "d2"}}));
  device_.writeBlock(
      kDir1Block, makeDirBlock({{kDir1Inode, "."}, {kRootInode, ".."}}));
  device_.writeBlock(
      kDir2Block, makeDirBlock({{kDir2Inode, "."}, {kRootInode, ".."}}));

  DiskInode root;
  root.mode = static_cast<uint32_t>(InodeMode::Directory);
  root.nlink = 4;
  root.size = 4 * kDirEntrySize;
  root.direct[0] = kRootDirBlock;

  DiskInode d1;
  d1.mode = static_cast<uint32_t>(InodeMode::Directory);
  d1.nlink = 2;
  d1.size = 2 * kDirEntrySize;
  d1.direct[0] = kDir1Block;

  DiskInode d2 = d1;
  d2.direct[0] = kDir2Block;

  std::vector<uint8_t> inodeBlock(kBlockSize, 0);
  auto install = [&](InodeNo ino, const DiskInode& inode) {
    const std::vector<uint8_t> encoded = encodeInode(inode);
    std::copy(encoded.begin(), encoded.end(),
              inodeBlock.begin() + static_cast<std::ptrdiff_t>(
                                       inodeOffset(ino)));
  };
  install(kRootInode, root);
  install(kDir1Inode, d1);
  install(kDir2Inode, d2);

  device_.writeBlock(kInodeTableStart, inodeBlock);
  const std::vector<uint8_t> zeroBlock(kBlockSize, 0);
  for (uint32_t block = kInodeTableStart + 1; block < kMetaBlockEnd; ++block) {
    device_.writeBlock(block, zeroBlock);
  }
}

NodeId SoftUpdatesFS::inodeNode(InodeNo inode) {
  auto it = inodeNodes_.find(inode);
  if (it != inodeNodes_.end()) {
    return it->second;
  }
  NodeId id = graph_.addNode(DepKind::InodeDep,
                             "inodedep inode=" + std::to_string(inode));
  inodeNodes_[inode] = id;
  return id;
}

NodeId SoftUpdatesFS::pageNode(BlockId block) {
  auto it = pageNodes_.find(block);
  if (it != pageNodes_.end()) {
    return it->second;
  }
  NodeId id = graph_.addNode(DepKind::PageDep,
                             "pagedep block=" + std::to_string(block));
  pageNodes_[block] = id;
  return id;
}

ChangeId SoftUpdatesFS::stage(NodeId owner, BlockId block, uint32_t offset,
                              std::vector<uint8_t> after,
                              std::vector<ChangeId> requiredChanges,
                              std::string label) {
  const std::vector<uint8_t> current = cache_.working(block);
  if (offset + after.size() > current.size()) {
    throw std::out_of_range("staged change lies outside block");
  }
  std::vector<uint8_t> before(after.size(), 0);
  std::copy(current.begin() + static_cast<std::ptrdiff_t>(offset),
            current.begin() + static_cast<std::ptrdiff_t>(offset +
                                                          after.size()),
            before.begin());
  ChangeId id = graph_.addChange(owner, block, offset, std::move(before),
                                 std::move(after), std::move(requiredChanges),
                                 std::move(label));
  cache_.stage(id);
  return id;
}

ChangeId SoftUpdatesFS::stageBit(NodeId owner, BlockId block, uint32_t offset,
                                 uint8_t mask, bool set,
                                 std::vector<ChangeId> requiredChanges,
                                 std::string label) {
  const std::vector<uint8_t> current = cache_.working(block);
  if (offset >= current.size()) {
    throw std::out_of_range("bitmap change lies outside block");
  }
  ChangeId id = graph_.addChange(
      owner, block, offset, oneByte(current[offset]), oneByte(mask),
      std::move(requiredChanges), std::move(label),
      set ? ChangeOp::SetBits : ChangeOp::ClearBits, 0);
  cache_.stage(id);
  return id;
}

ChangeId SoftUpdatesFS::stageDelta(NodeId owner, BlockId block, uint32_t offset,
                                   int32_t delta,
                                   std::vector<ChangeId> requiredChanges,
                                   std::string label) {
  const std::vector<uint8_t> current = cache_.working(block);
  if (offset + 4 > current.size()) {
    throw std::out_of_range("counter change lies outside block");
  }
  std::vector<uint8_t> before(4, 0);
  std::copy(current.begin() + static_cast<std::ptrdiff_t>(offset),
            current.begin() + static_cast<std::ptrdiff_t>(offset + 4),
            before.begin());
  ChangeId id = graph_.addChange(owner, block, offset, std::move(before), {},
                                 std::move(requiredChanges), std::move(label),
                                 ChangeOp::AddU32, delta);
  cache_.stage(id);
  return id;
}

DiskInode SoftUpdatesFS::readInode(InodeNo inode) {
  if (inode >= kMaxInodes) {
    throw std::out_of_range("inode number out of range");
  }
  const std::vector<uint8_t> bytes = cache_.working(inodeBlock(inode));
  return decodeInode(bytes.data() + inodeOffset(inode));
}

std::vector<BlockId> SoftUpdatesFS::dirBlocks(InodeNo directory) {
  DiskInode inode = readInode(directory);
  if (inode.mode != static_cast<uint32_t>(InodeMode::Directory)) {
    throw std::invalid_argument("inode is not a directory");
  }
  std::vector<BlockId> blocks;
  for (uint32_t block : inode.direct) {
    if (block != kNoBlock) {
      blocks.push_back(block);
    }
  }
  return blocks;
}

SoftUpdatesFS::EntryLocation SoftUpdatesFS::findEntry(
    InodeNo directory, const std::string& name) {
  EntryLocation location;
  for (BlockId block : dirBlocks(directory)) {
    const std::vector<uint8_t> bytes = cache_.working(block);
    for (uint32_t slot = 0; slot < kEntriesPerBlock; ++slot) {
      DiskDirEntry entry =
          decodeDirEntry(bytes.data() + dirEntryOffset(slot));
      if (entry.inode == kEmptyInode || entry.name != name) {
        continue;
      }
      location.block = block;
      location.offset = dirEntryOffset(slot);
      location.inode = entry.inode;
      location.found = true;
      return location;
    }
  }
  return location;
}

SoftUpdatesFS::FreeSlot SoftUpdatesFS::ensureDirSlot(
    InodeNo directory, const std::string& requiredName,
    std::vector<ChangeId>* extraRequirements) {
  (void)requiredName;
  for (BlockId block : dirBlocks(directory)) {
    const std::vector<uint8_t> bytes = cache_.working(block);
    for (uint32_t slot = 0; slot < kEntriesPerBlock; ++slot) {
      DiskDirEntry entry =
          decodeDirEntry(bytes.data() + dirEntryOffset(slot));
      if (entry.inode == kEmptyInode) {
        return FreeSlot{block, dirEntryOffset(slot), true};
      }
    }
  }

  DiskInode dirInode = readInode(directory);
  uint32_t index = kDirectBlocks;
  for (uint32_t i = 0; i < kDirectBlocks; ++i) {
    if (dirInode.direct[i] == kNoBlock) {
      index = i;
      break;
    }
  }
  if (index == kDirectBlocks) {
    throw std::runtime_error("directory has exhausted its direct blocks");
  }

  std::vector<uint8_t> emptyDir(kBlockSize, 0xFF);
  BlockAllocation allocation =
      allocateBlock(inodeNode(directory), emptyDir,
                    "dir-extend inode=" + std::to_string(directory));
  ChangeId pointer = stage(
      inodeNode(directory), inodeBlock(directory),
      inodeOffset(directory) + 16 + 4 * index, u32Bytes(allocation.block),
      {allocation.bitmapChange, allocation.contentChange},
      "inode direct[" + std::to_string(index) + "]=" +
          std::to_string(allocation.block) + " dir-extend");
  if (extraRequirements != nullptr) {
    extraRequirements->push_back(pointer);
  }
  return FreeSlot{allocation.block, 0, true};
}

InodeNo SoftUpdatesFS::allocateInode() {
  const std::vector<uint8_t> durable = device_.readBlock(kInodeBitmapBlock);
  const std::vector<uint8_t> live = cache_.working(kInodeBitmapBlock);
  for (uint32_t offset = 0; offset < kMaxInodes; ++offset) {
    const uint32_t inode = (inodeHint_ + offset) % kMaxInodes;
    if (inode < kFirstFreeInode) {
      continue;
    }
    if (!bitGet(durable, inode) && !bitGet(live, inode)) {
      inodeHint_ = (inode + 1) % kMaxInodes;
      return inode;
    }
  }
  throw std::runtime_error("inode table exhausted");
}

BlockId SoftUpdatesFS::allocateBlockNumber() {
  const std::vector<uint8_t> durable = device_.readBlock(kBlockBitmapBlock);
  const std::vector<uint8_t> live = cache_.working(kBlockBitmapBlock);
  const uint32_t span = kTotalBlocks - kPayloadBlockStart;
  for (uint32_t offset = 0; offset < span; ++offset) {
    const uint32_t block =
        kPayloadBlockStart + (blockHint_ - kPayloadBlockStart + offset) % span;
    if (!bitGet(durable, block) && !bitGet(live, block)) {
      blockHint_ = block + 1;
      if (blockHint_ >= kTotalBlocks) {
        blockHint_ = kPayloadBlockStart;
      }
      return block;
    }
  }
  throw std::runtime_error("block device exhausted");
}

ChangeId SoftUpdatesFS::stageInodeBitmap(InodeNo inode, NodeId owner,
                                         bool allocated,
                                         std::vector<ChangeId> requiredChanges,
                                         std::string label) {
  if (inode >= kMaxInodes) {
    throw std::out_of_range("inode bitmap bit out of range");
  }
  return stageBit(owner, kInodeBitmapBlock, bitByteIndex(inode),
                  bitMask(inode), allocated, std::move(requiredChanges),
                  std::move(label));
}

ChangeId SoftUpdatesFS::stageBlockBitmap(BlockId block, NodeId owner,
                                         bool allocated,
                                         std::vector<ChangeId> requiredChanges,
                                         std::string label) {
  if (block >= kTotalBlocks) {
    throw std::out_of_range("block bitmap bit out of range");
  }
  return stageBit(owner, kBlockBitmapBlock, bitByteIndex(block),
                  bitMask(block), allocated, std::move(requiredChanges),
                  std::move(label));
}

SoftUpdatesFS::BlockAllocation SoftUpdatesFS::allocateBlock(
    NodeId owner, const std::vector<uint8_t>& content, const std::string& tag) {
  (void)owner;
  if (content.size() != kBlockSize) {
    throw std::invalid_argument("block initialisation size mismatch");
  }
  BlockAllocation allocation;
  allocation.block = allocateBlockNumber();
  allocation.node =
      graph_.addNode(DepKind::AllocDirect,
                     "allocdirect block=" + std::to_string(allocation.block) +
                         " " + tag);
  allocation.bitmapChange = stageBlockBitmap(
      allocation.block, allocation.node, true, {},
      "block alloc block=" + std::to_string(allocation.block));
  allocation.contentChange = stage(
      allocation.node, allocation.block, 0, content, {},
      "block init block=" + std::to_string(allocation.block));
  return allocation;
}

InodeNo SoftUpdatesFS::create(InodeNo directory, const std::string& rawName,
                              const std::vector<uint8_t>& content) {
  const std::string name = trimName(rawName);
  DiskInode parent = readInode(directory);
  if (parent.mode != static_cast<uint32_t>(InodeMode::Directory)) {
    throw std::invalid_argument("create target is not a directory");
  }
  if (findEntry(directory, name).found) {
    throw std::runtime_error("directory entry already exists: " + name);
  }
  if (content.size() > static_cast<size_t>(kDirectBlocks) * kBlockSize) {
    throw std::invalid_argument("file content exceeds direct block limit");
  }

  const InodeNo inode = allocateInode();
  NodeId inodeDep = inodeNode(inode);
  ChangeId inodeBitmap = stageInodeBitmap(
      inode, inodeDep, true, {},
      "inode bitmap alloc inode=" + std::to_string(inode));

  DiskInode fileInode;
  fileInode.mode = static_cast<uint32_t>(InodeMode::File);
  fileInode.nlink = 1;
  fileInode.size = content.size();
  ChangeId inodeInit = stage(
      inodeDep, inodeBlock(inode), inodeOffset(inode),
      encodeInode(fileInode), {inodeBitmap},
      "inode init inode=" + std::to_string(inode));
  inodeInitChanges_[inode] = inodeInit;

  const size_t blockCount =
      (content.size() + kBlockSize - 1) / kBlockSize;
  for (size_t i = 0; i < blockCount; ++i) {
    std::vector<uint8_t> chunk(kBlockSize, 0);
    const size_t begin = i * kBlockSize;
    const size_t end = std::min(content.size(), begin + kBlockSize);
    std::copy(content.begin() + static_cast<std::ptrdiff_t>(begin),
              content.begin() + static_cast<std::ptrdiff_t>(end),
              chunk.begin());
    BlockAllocation allocation = allocateBlock(
        inodeDep, chunk,
        "file=" + name + " index=" + std::to_string(i));
    stage(inodeDep, inodeBlock(inode),
          inodeOffset(inode) + 16 + 4 * static_cast<uint32_t>(i),
          u32Bytes(allocation.block),
          {inodeInit, allocation.bitmapChange, allocation.contentChange},
          "inode direct[" + std::to_string(i) + "]=" +
              std::to_string(allocation.block) + " file=" + name);
  }

  std::vector<ChangeId> slotRequirements;
  FreeSlot slot = ensureDirSlot(directory, name, &slotRequirements);
  NodeId pageDep = pageNode(slot.block);
  NodeId dirAdd = graph_.addNode(
      DepKind::DirAdd,
      "diradd dir=" + std::to_string(directory) + " name=" + name,
      {pageDep, inodeDep});
  graph_.node(pageDep).members.push_back(dirAdd);

  slotRequirements.push_back(inodeInit);
  ChangeId added = stage(
      dirAdd, slot.block, slot.offset,
      encodeDirEntry(DiskDirEntry{inode, name}), slotRequirements,
      "diradd name=" + name + " inode=" + std::to_string(inode));
  lastDirAdds_[{slot.block, name}] = added;
  pendingDirAddsByInode_[inode].push_back(added);
  return inode;
}

void SoftUpdatesFS::rename(InodeNo oldDirectory, const std::string& oldName,
                           InodeNo newDirectory, const std::string& newName) {
  const std::string cleanNewName = trimName(newName);
  EntryLocation oldLocation = findEntry(oldDirectory, oldName);
  if (!oldLocation.found) {
    throw std::runtime_error("rename source not found: " + oldName);
  }
  if (oldDirectory == newDirectory && oldName == cleanNewName) {
    return;
  }
  if (findEntry(newDirectory, cleanNewName).found) {
    throw std::runtime_error("rename target already exists: " + cleanNewName);
  }

  const InodeNo inode = oldLocation.inode;
  DiskInode inodeState = readInode(inode);
  if (inodeState.mode == 0) {
    throw std::runtime_error("rename source inode is free");
  }
  NodeId inodeDep = inodeNode(inode);

  std::vector<ChangeId> incrementRequirements;
  auto initIt = inodeInitChanges_.find(inode);
  if (initIt != inodeInitChanges_.end() &&
      !graph_.change(initIt->second).durable) {
    incrementRequirements.push_back(initIt->second);
  }
  ChangeId increment = stageDelta(
      inodeDep, inodeBlock(inode), inodeOffset(inode) + 4, +1,
      incrementRequirements,
      "nlink inc inode=" + std::to_string(inode) + " rename");

  std::vector<ChangeId> slotRequirements;
  FreeSlot slot =
      ensureDirSlot(newDirectory, cleanNewName, &slotRequirements);
  NodeId newPageDep = pageNode(slot.block);
  NodeId dirAdd = graph_.addNode(
      DepKind::DirAdd,
      "diradd dir=" + std::to_string(newDirectory) +
          " name=" + cleanNewName + " rename",
      {newPageDep, inodeDep});
  graph_.node(newPageDep).members.push_back(dirAdd);

  slotRequirements.push_back(increment);
  if (initIt != inodeInitChanges_.end()) {
    slotRequirements.push_back(initIt->second);
  }
  ChangeId added = stage(
      dirAdd, slot.block, slot.offset,
      encodeDirEntry(DiskDirEntry{inode, cleanNewName}), slotRequirements,
      "diradd name=" + cleanNewName + " inode=" + std::to_string(inode) +
          " rename");
  lastDirAdds_[{slot.block, cleanNewName}] = added;
  pendingDirAddsByInode_[inode].push_back(added);

  NodeId oldPageDep = pageNode(oldLocation.block);
  NodeId dirRem = graph_.addNode(
      DepKind::DirRem,
      "dirrem dir=" + std::to_string(oldDirectory) + " name=" + oldName +
          " rename",
      {oldPageDep});
  graph_.node(oldPageDep).members.push_back(dirRem);
  ChangeId removed = stage(
      dirRem, oldLocation.block, oldLocation.offset,
      encodeDirEntry(DiskDirEntry{}), {added},
      "dirrem name=" + oldName + " inode=" + std::to_string(inode) +
          " rename");
  pendingDirRemsByInode_[inode].push_back(removed);

  // The decrement must wait for the old directory entry to be gone.
  stageDelta(inodeDep, inodeBlock(inode), inodeOffset(inode) + 4, -1,
             {removed},
             "nlink dec inode=" + std::to_string(inode) + " rename");

  lastDirAdds_.erase({oldLocation.block, oldName});
}

void SoftUpdatesFS::unlink(InodeNo directory, const std::string& name) {
  EntryLocation location = findEntry(directory, name);
  if (!location.found) {
    throw std::runtime_error("unlink target not found: " + name);
  }
  DiskInode inodeState = readInode(location.inode);
  if (inodeState.mode == 0) {
    throw std::runtime_error("unlink target inode is already free");
  }
  const InodeNo inode = location.inode;
  NodeId inodeDep = inodeNode(inode);

  NodeId pageDep = pageNode(location.block);
  NodeId dirRem = graph_.addNode(
      DepKind::DirRem,
      "dirrem dir=" + std::to_string(directory) + " name=" + name + " unlink",
      {pageDep});
  graph_.node(pageDep).members.push_back(dirRem);

  std::vector<ChangeId> removalRequirements;
  auto addIt = lastDirAdds_.find({location.block, name});
  if (addIt != lastDirAdds_.end()) {
    removalRequirements.push_back(addIt->second);
  }
  if (inodeState.nlink == 1) {
    for (ChangeId pending : pendingDirAddsByInode_[inode]) {
      if (!graph_.change(pending).durable) {
        removalRequirements.push_back(pending);
      }
    }
  }
  ChangeId removed = stage(
      dirRem, location.block, location.offset,
      encodeDirEntry(DiskDirEntry{}), removalRequirements,
      "dirrem name=" + name + " inode=" + std::to_string(inode) + " unlink");
  pendingDirRemsByInode_[inode].push_back(removed);

  if (inodeState.nlink > 1) {
    stageDelta(inodeDep, inodeBlock(inode), inodeOffset(inode) + 4, -1,
               {removed},
               "nlink dec inode=" + std::to_string(inode) + " unlink");
    return;
  }

  // Final unlink: clear the inode image and every direct pointer first.  The
  // freefrag nodes may only release bitmap bits after that image is durable.
  std::vector<ChangeId> finalizeRequirements{removed};
  for (ChangeId pending : pendingDirRemsByInode_[inode]) {
    if (pending != removed && !graph_.change(pending).durable) {
      finalizeRequirements.push_back(pending);
    }
  }
  DiskInode freed;
  ChangeId finalize = stage(
      inodeDep, inodeBlock(inode), inodeOffset(inode), encodeInode(freed),
      finalizeRequirements,
      "inode finalize inode=" + std::to_string(inode));

  for (uint32_t i = 0; i < kDirectBlocks; ++i) {
    const BlockId block = inodeState.direct[i];
    if (block == kNoBlock) {
      continue;
    }
    NodeId freeNode = graph_.addNode(
        DepKind::FreeFrag,
        "freefrag block=" + std::to_string(block) +
            " inode=" + std::to_string(inode),
        {inodeDep});
    stageBlockBitmap(block, freeNode, false, {finalize},
                     "freefrag block=" + std::to_string(block));
    graph_.node(freeNode).notes.push_back("released after inode pointer clear");
  }
  stageInodeBitmap(inode, inodeDep, false, {finalize},
                   "inode bitmap free inode=" + std::to_string(inode));

  pendingDirAddsByInode_.erase(inode);
}

std::string SoftUpdatesFS::dependencyReport() const {
  std::ostringstream out;
  std::map<DepKind, std::size_t> counts;
  for (const auto& [id, node] : graph_.nodes()) {
    (void)id;
    counts[node.kind]++;
  }
  for (DepKind kind :
       {DepKind::InodeDep, DepKind::PageDep, DepKind::AllocDirect,
        DepKind::FreeFrag, DepKind::DirAdd, DepKind::DirRem}) {
    out << depKindName(kind) << "=" << counts[kind] << " ";
  }
  out << "pendingChanges=" << graph_.pendingChanges();
  return out.str();
}

void SoftUpdatesFS::setFlushObserver(
    std::function<void(BlockId)> observer) {
  flushObserver_ = std::move(observer);
}

FlushStats SoftUpdatesFS::runBatch(
    const std::function<void(SoftUpdatesFS&)>& body) {
  body(*this);
  return flushAll();
}

FlushStats SoftUpdatesFS::flushAll() {
  FlushStats stats;
  std::uint64_t guard = 0;
  const std::uint64_t maxSteps = 1000000;

  while (true) {
    if (++guard > maxSteps) {
      throw std::runtime_error("soft updates scheduler made no progress");
    }

    const std::vector<BlockId> dirty = cache_.dirtyBlocks();
    if (dirty.empty()) {
      break;
    }

    bool progressed = false;
    for (BlockId block : dirty) {
      if (cache_.flushable(block)) {
        cache_.flush(block);
        ++stats.blockWrites;
        stats.edgesReleased += graph_.releaseSatisfiedEdges();
        if (flushObserver_) {
          flushObserver_(block);
        }
        progressed = true;
        break;
      }
    }
    if (progressed) {
      continue;
    }

    // Every dirty page is blocked on a change in another dirty page.  The
    // block-level dependency graph therefore contains at least one cycle.
    ++stats.cyclesDetected;
    BlockId victim = kNoBlock;
    for (BlockId block : dirty) {
      if (cache_.hasSatisfiedAppliedPending(block)) {
        victim = block;
        break;
      }
    }
    if (victim == kNoBlock) {
      throw std::runtime_error(
          "unresolvable block-level dependency cycle with no safe rollback");
    }

    BlockPage& page = cache_.pageFor(victim);
    std::vector<ChangeId> blocked;
    for (ChangeId id : page.changeIds) {
      Change& change = graph_.change(id);
      if (!change.applied || change.durable) {
        continue;
      }
      if (!graph_.requirementSatisfied(change)) {
        blocked.push_back(id);
      }
    }
    if (blocked.empty()) {
      throw std::runtime_error("cycle detection and dependency state disagree");
    }

    // Local in-memory snapshot rollback: remove the unsatisfied changes only.
    for (auto it = blocked.rbegin(); it != blocked.rend(); ++it) {
      const Change& change = graph_.change(*it);
      stats.rollbackLog.push_back(
          "cycle block=" + std::to_string(victim) +
          " rollback '" + change.label + "'");
      cache_.rollback(*it);
      ++stats.changesRolledBack;
    }

    if (!cache_.flushable(victim)) {
      throw std::runtime_error("rollback did not produce a safe block image");
    }
    cache_.flush(victim);
    ++stats.blockWrites;
    stats.edgesReleased += graph_.releaseSatisfiedEdges();
    if (flushObserver_) {
      flushObserver_(victim);
    }

    // The safe image is durable.  Roll the in-memory buffer forward to the
    // newest state and leave the dependency edges in place; they are released
    // as later flushes satisfy them.
    for (ChangeId id : blocked) {
      cache_.rollforward(id);
      ++stats.changesRolledForward;
    }
  }

  if (!graph_.allResolved()) {
    throw std::runtime_error("flush completed with unresolved dependencies");
  }
  return stats;
}

}  // namespace su

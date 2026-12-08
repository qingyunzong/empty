#include "lsfs/filesystem.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "lsfs/ctz.hpp"

namespace lsfs {

Filesystem::Filesystem(BlockDevice& device, FilesystemConfig config)
    : dev_(device), config_(config), block_size_(device.blockSize()),
      block_count_(device.blockCount()), allocator_(block_count_) {}

ChainConfig Filesystem::chainConfig() const {
    ChainConfig config;
    config.blockSize = block_size_;
    const std::uint32_t numerator =
        config_.watermarkNumerator == 0 ? 3 : config_.watermarkNumerator;
    const std::uint32_t denominator =
        config_.watermarkDenominator == 0 ? 4 : config_.watermarkDenominator;
    config.watermarkBytes =
        static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(block_size_) * numerator /
            denominator);
    if (config.watermarkBytes >= block_size_) {
        config.watermarkBytes = block_size_ - 1;
    }
    return config;
}

AllocBlockFn Filesystem::allocBlockFn() {
    return [this](std::uint32_t& block) { return allocator_.allocate(block); };
}

std::unique_ptr<MetaChain> Filesystem::makeChain() {
    return std::make_unique<MetaChain>(
        dev_, chainConfig(), allocBlockFn(), foldDirectoryTags,
        [this](std::uint32_t block) { allocator_.free(block); });
}

std::vector<std::string> Filesystem::splitPath(const std::string& path) {
    std::vector<std::string> parts;
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') ++i;
        std::size_t begin = i;
        while (i < path.size() && path[i] != '/') ++i;
        if (i > begin) parts.push_back(path.substr(begin, i - begin));
    }
    return parts;
}

int Filesystem::format() {
    directories_.clear();

    auto chain = makeChain();
    int rc = chain->formatNew(ROOT_BLOCK0, ROOT_BLOCK1);
    if (rc != LSFS_OK) return rc;

    allocator_.reset(block_count_, {ROOT_BLOCK0, ROOT_BLOCK1});
    next_inode_ = ROOT_INODE + 1;
    return mount();
}

int Filesystem::mount() {
    std::set<std::uint32_t> reachable;
    std::uint32_t maxInode = ROOT_INODE;
    std::uint32_t directories = 0;
    std::uint32_t files = 0;
    std::uint32_t segments = 0;
    int rc = walkReachable(reachable, &maxInode, &directories, &files,
                           &segments);
    if (rc != LSFS_OK) return rc;

    allocator_.reset(block_count_, reachable);
    next_inode_ = maxInode + 1;

    Directory* root = nullptr;
    rc = loadDirectory(ROOT_INODE, ROOT_BLOCK0, ROOT_BLOCK1, root);
    if (rc != LSFS_OK) return rc;

    mounted_ = true;
    return LSFS_OK;
}

int Filesystem::loadDirectory(std::uint32_t inode, std::uint32_t block0,
                              std::uint32_t block1, Directory*& directory) {
    auto cached = directories_.find(inode);
    if (cached != directories_.end()) {
        directory = cached->second.get();
        return LSFS_OK;
    }

    auto dir = std::make_unique<Directory>();
    dir->inode = inode;
    dir->chain = makeChain();
    int rc = dir->chain->open(block0, block1);
    if (rc != LSFS_OK) return rc;
    foldChainInto(*dir);

    Directory* raw = dir.get();
    directories_.emplace(inode, std::move(dir));
    directory = raw;
    return LSFS_OK;
}

void Filesystem::foldChainInto(Directory& directory) const {
    std::vector<Tag> tags;
    directory.chain->collectTags(tags);
    std::vector<Tag> folded = foldDirectoryTags(tags);
    directory.entries.clear();
    for (const Tag& tag : folded) {
        EntryRecord entry;
        if (decodeEntryPayload(tag.payload, entry)) {
            directory.entries[entry.name] = entry;
        }
    }
}

int Filesystem::resolveParent(const std::string& path, Directory*& parent,
                              std::string& baseName) {
    const std::vector<std::string> parts = splitPath(path);
    if (parts.empty()) return LSFS_E_INVAL;

    auto rootIt = directories_.find(ROOT_INODE);
    if (rootIt == directories_.end()) return LSFS_E_IO;
    Directory* current = rootIt->second.get();

    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        const std::string& component = parts[i];
        auto found = current->entries.find(component);
        if (found == current->entries.end()) return LSFS_E_NOTFOUND;
        const EntryRecord& child = found->second;
        if (child.kind != KIND_DIRECTORY) return LSFS_E_INVAL;

        Directory* next = nullptr;
        int rc = loadDirectory(child.inode, child.dirBlock0,
                               child.dirBlock1, next);
        if (rc != LSFS_OK) return rc;
        current = next;
    }

    parent = current;
    baseName = parts.back();
    return LSFS_OK;
}

int Filesystem::resolveEntry(const std::string& path, Directory*& parent,
                              std::string& name, EntryRecord& entry) {
    int rc = resolveParent(path, parent, name);
    if (rc != LSFS_OK) return rc;
    auto found = parent->entries.find(name);
    if (found == parent->entries.end()) return LSFS_E_NOTFOUND;
    entry = found->second;
    return LSFS_OK;
}

int Filesystem::resolveDirectory(const std::string& path, Directory*& directory) {
    if (path == ROOT_PATH || path.empty()) {
        auto rootIt = directories_.find(ROOT_INODE);
        if (rootIt == directories_.end()) return LSFS_E_IO;
        directory = rootIt->second.get();
        return LSFS_OK;
    }
    Directory* parent = nullptr;
    std::string name;
    EntryRecord entry;
    int rc = resolveEntry(path, parent, name, entry);
    if (rc != LSFS_OK) return rc;
    if (entry.kind != KIND_DIRECTORY) return LSFS_E_INVAL;
    return loadDirectory(entry.inode, entry.dirBlock0, entry.dirBlock1,
                         directory);
}

int Filesystem::commitEntry(Directory& parent, const EntryRecord& entry) {
    return parent.chain->commit({makeEntryTag(entry)});
}

int Filesystem::mkdir(const std::string& path) {
    if (!mounted_) return LSFS_E_IO;
    Directory* parent = nullptr;
    std::string base;
    int rc = resolveParent(path, parent, base);
    if (rc != LSFS_OK) return rc;
    if (base.empty()) return LSFS_E_INVAL;
    if (parent->entries.count(base) != 0) return LSFS_E_EXISTS;

    const std::uint32_t inode = next_inode_++;
    std::uint32_t pair0 = 0;
    std::uint32_t pair1 = 0;
    rc = allocator_.allocate(pair0);
    if (rc != LSFS_OK) return rc;
    rc = allocator_.allocate(pair1);
    if (rc != LSFS_OK) {
        allocator_.free(pair0);
        return rc;
    }

    auto childChain = makeChain();
    rc = childChain->formatNew(pair0, pair1);
    if (rc != LSFS_OK) {
        allocator_.free(pair0);
        allocator_.free(pair1);
        return rc;
    }

    EntryRecord entry;
    entry.inode = inode;
    entry.kind = KIND_DIRECTORY;
    entry.name = base;
    entry.dirBlock0 = pair0;
    entry.dirBlock1 = pair1;

    rc = commitEntry(*parent, entry);
    if (rc != LSFS_OK) return rc;

    parent->entries.emplace(base, entry);

    auto child = std::make_unique<Directory>();
    child->inode = inode;
    child->chain = std::move(childChain);
    directories_.emplace(inode, std::move(child));
    return LSFS_OK;
}

int Filesystem::createFile(const std::string& path) {
    if (!mounted_) return LSFS_E_IO;
    Directory* parent = nullptr;
    std::string base;
    int rc = resolveParent(path, parent, base);
    if (rc != LSFS_OK) return rc;
    if (base.empty()) return LSFS_E_INVAL;
    if (parent->entries.count(base) != 0) return LSFS_E_EXISTS;

    EntryRecord entry;
    entry.inode = next_inode_++;
    entry.kind = KIND_FILE;
    entry.name = base;
    entry.size = 0;
    entry.hasHead = false;
    entry.headBlock = NO_DATA_BLOCK;

    rc = commitEntry(*parent, entry);
    if (rc != LSFS_OK) return rc;
    parent->entries.emplace(base, entry);
    return LSFS_OK;
}

int Filesystem::writeAll(const std::string& path,
                         const std::vector<std::uint8_t>& data) {
    int rc = writeAt(path, 0, data.data(), data.size());
    if (rc == LSFS_E_NOTFOUND) {
        rc = createFile(path);
        if (rc != LSFS_OK) return rc;
        return writeAt(path, 0, data.data(), data.size());
    }
    return rc;
}

int Filesystem::readAll(const std::string& path,
                       std::vector<std::uint8_t>& out) {
    Directory* parent = nullptr;
    std::string name;
    EntryRecord entry;
    int rc = resolveEntry(path, parent, name, entry);
    if (rc != LSFS_OK) return rc;
    if (entry.kind != KIND_FILE) return LSFS_E_INVAL;

    out.assign(entry.size, 0);
    if (entry.size == 0) return LSFS_OK;
    std::size_t read = 0;
    rc = readAt(path, 0, out.data(), out.size(), read);
    if (rc != LSFS_OK) return rc;
    out.resize(read);
    return LSFS_OK;
}

int Filesystem::rebuildFileChain(const EntryRecord& current,
                                 std::uint64_t newSize,
                                 std::uint64_t patchOffset,
                                 const std::uint8_t* patch,
                                 std::size_t patchLength,
                                 ChainVersion& version) {
    const std::uint32_t oldCount =
        current.hasHead ? current.headOrdinal + 1u : 0;
    std::vector<std::uint32_t> oldPhysical(oldCount, 0);
    if (oldCount > 0) {
        int rc = ctz::resolveAllOrdinals(dev_, current.headBlock,
                                          current.headOrdinal, oldPhysical);
        if (rc != LSFS_OK) return rc;
    }

    std::uint32_t newCount = 0;
    while (ctz::cumulativeDataBytes(newCount, block_size_) < newSize) {
        ++newCount;
        if (newCount > block_count_) return LSFS_E_NOSPC;
    }

    std::uint32_t reuseLimit = 0;
    if (patchLength > 0) {
        if (newCount == 0) return LSFS_E_INVAL;
        reuseLimit = ctz::ordinalForOffset(patchOffset, block_size_,
                                           newCount - 1);
    } else {
        reuseLimit = (newCount == 0 ? 0u : newCount - 1u);
    }

    std::vector<std::uint32_t> newPhysical(newCount, 0);
    for (std::uint32_t n = 0; n < newCount; ++n) {
        const bool reused = (n < reuseLimit && n < oldCount);
        if (reused) {
            newPhysical[n] = oldPhysical[n];
            continue;
        }

        std::uint32_t physical = 0;
        int rc = allocator_.allocate(physical);
        if (rc != LSFS_OK) return rc;
        rc = dev_.erase(physical);
        if (rc != LSFS_OK) return rc;

        const std::uint32_t headerLen = ctz::headerBytes(n);
        const std::uint32_t capacity = ctz::dataCapacity(n, block_size_);
        std::vector<std::uint8_t> region(capacity, 0x00);

        if (n < oldCount) {
            std::vector<std::uint8_t> oldRegion(capacity);
            rc = dev_.read(oldPhysical[n], headerLen, oldRegion.data(),
                           capacity);
            if (rc != LSFS_OK) return rc;
            region = std::move(oldRegion);
        }

        if (patchLength > 0) {
            const std::uint64_t regionStart =
                ctz::cumulativeDataBytes(n, block_size_);
            const std::uint64_t regionEnd =
                ctz::cumulativeDataBytes(n + 1, block_size_);
            const std::uint64_t overlapStart =
                std::max(patchOffset, regionStart);
            const std::uint64_t overlapEnd =
                std::min(patchOffset + static_cast<std::uint64_t>(patchLength),
                         regionEnd);
            for (std::uint64_t pos = overlapStart; pos < overlapEnd; ++pos) {
                region[static_cast<std::size_t>(pos - regionStart)] =
                    patch[static_cast<std::size_t>(pos - patchOffset)];
            }
        }

        std::vector<std::uint8_t> image(block_size_);
        if (n > 0) {
            const std::uint32_t pointerCount = ctz::pointerCount(n);
            for (std::uint32_t j = 0; j < pointerCount; ++j) {
                const std::uint32_t target = ctz::targetOrdinal(n, j);
                std::uint32_t targetPhysical;
                if (target < reuseLimit && target < oldCount) {
                    targetPhysical = oldPhysical[target];
                } else {
                    targetPhysical = newPhysical[target];
                }
                putU32(image.data() + 4u * j, targetPhysical);
            }
        }
        std::memcpy(image.data() + headerLen, region.data(), capacity);

        rc = dev_.program(physical, 0, image.data(), block_size_);
        if (rc != LSFS_OK) return rc;
        newPhysical[n] = physical;
    }

    version.oldPhysical = std::move(oldPhysical);
    version.reuseCount = std::min(reuseLimit, oldCount);
    version.entry = current;
    version.entry.size = static_cast<std::uint32_t>(newSize);
    if (newCount == 0) {
        version.entry.hasHead = false;
        version.entry.headBlock = NO_DATA_BLOCK;
        version.entry.headOrdinal = 0;
    } else {
        version.entry.hasHead = true;
        version.entry.headBlock = newPhysical[newCount - 1];
        version.entry.headOrdinal = newCount - 1;
    }
    return LSFS_OK;
}

int Filesystem::writeAt(const std::string& path, std::uint64_t offset,
                        const std::uint8_t* data, std::size_t length) {
    if (!mounted_) return LSFS_E_IO;
    if (length == 0) return LSFS_OK;
    if (data == nullptr) return LSFS_E_INVAL;

    Directory* parent = nullptr;
    std::string name;
    EntryRecord entry;
    int rc = resolveEntry(path, parent, name, entry);
    if (rc != LSFS_OK) return rc;
    if (entry.kind != KIND_FILE) return LSFS_E_INVAL;

    const std::uint64_t newSize =
        std::max<std::uint64_t>(entry.size, offset + length);
    ChainVersion version;
    rc = rebuildFileChain(entry, newSize, offset, data, length, version);
    if (rc != LSFS_OK) return rc;

    rc = commitEntry(*parent, version.entry);
    if (rc != LSFS_OK) return rc;

    for (std::uint32_t n = version.reuseCount;
         n < static_cast<std::uint32_t>(version.oldPhysical.size()); ++n) {
        allocator_.free(version.oldPhysical[n]);
    }
    parent->entries[name] = version.entry;
    return LSFS_OK;
}

int Filesystem::readAt(const std::string& path, std::uint64_t offset,
                       std::uint8_t* buffer, std::size_t length,
                       std::size_t& bytesRead) {
    bytesRead = 0;
    if (!mounted_) return LSFS_E_IO;
    Directory* parent = nullptr;
    std::string name;
    EntryRecord entry;
    int rc = resolveEntry(path, parent, name, entry);
    if (rc != LSFS_OK) return rc;
    if (entry.kind != KIND_FILE) return LSFS_E_INVAL;
    if (offset >= entry.size || length == 0 || !entry.hasHead) return LSFS_OK;

    const std::size_t wanted =
        std::min<std::size_t>(length, static_cast<std::size_t>(entry.size - offset));
    std::uint64_t pos = offset;
    std::size_t done = 0;
    while (done < wanted) {
        ctz::ByteLocate located;
        rc = ctz::locateByte(dev_, entry.headBlock, entry.headOrdinal, pos,
                             block_size_, located);
        if (rc != LSFS_OK) return rc;
        const std::uint32_t available =
            block_size_ - located.physicalOffset;
        const std::uint32_t chunk = static_cast<std::uint32_t>(
            std::min<std::size_t>(wanted - done, available));
        rc = dev_.read(located.physical, located.physicalOffset,
                       buffer + done, chunk);
        if (rc != LSFS_OK) return rc;
        done += chunk;
        pos += chunk;
    }
    bytesRead = done;
    return LSFS_OK;
}

int Filesystem::truncate(const std::string& path, std::uint64_t newSize) {
    if (!mounted_) return LSFS_E_IO;
    Directory* parent = nullptr;
    std::string name;
    EntryRecord entry;
    int rc = resolveEntry(path, parent, name, entry);
    if (rc != LSFS_OK) return rc;
    if (entry.kind != KIND_FILE) return LSFS_E_INVAL;
    if (newSize == entry.size) return LSFS_OK;

    if (newSize > entry.size) {
        const std::size_t extension =
            static_cast<std::size_t>(newSize - entry.size);
        std::vector<std::uint8_t> zeros(extension, 0x00);
        return writeAt(path, entry.size, zeros.data(), zeros.size());
    }

    ChainVersion version;
    rc = rebuildFileChain(entry, newSize, 0, nullptr, 0, version);
    if (rc != LSFS_OK) return rc;
    rc = commitEntry(*parent, version.entry);
    if (rc != LSFS_OK) return rc;
    for (std::uint32_t n = version.reuseCount;
         n < static_cast<std::uint32_t>(version.oldPhysical.size()); ++n) {
        allocator_.free(version.oldPhysical[n]);
    }
    parent->entries[name] = version.entry;
    return LSFS_OK;
}

void Filesystem::freeFileBlocks(const EntryRecord& entry) {
    if (!entry.hasHead) return;
    std::vector<std::uint32_t> physical;
    if (ctz::resolveAllOrdinals(dev_, entry.headBlock, entry.headOrdinal,
                                 physical) != LSFS_OK) {
        return;
    }
    for (std::uint32_t block : physical) allocator_.free(block);
}

void Filesystem::freeDirectoryBlocks(const Directory& directory) {
    if (!directory.chain) return;
    for (const auto& pair : directory.chain->pairBlocks()) {
        allocator_.free(pair.first);
        allocator_.free(pair.second);
    }
}

int Filesystem::unlink(const std::string& path) {
    if (!mounted_) return LSFS_E_IO;
    Directory* parent = nullptr;
    std::string name;
    EntryRecord entry;
    int rc = resolveEntry(path, parent, name, entry);
    if (rc != LSFS_OK) return rc;
    if (entry.kind != KIND_FILE) return LSFS_E_INVAL;

    Tag deleteTag = makeDeleteTag(static_cast<std::uint8_t>(entry.inode & 0xFFu),
                                  entry.inode);
    rc = parent->chain->commit({deleteTag});
    if (rc != LSFS_OK) return rc;

    freeFileBlocks(entry);
    parent->entries.erase(name);
    return LSFS_OK;
}

int Filesystem::rmdir(const std::string& path) {
    if (!mounted_) return LSFS_E_IO;
    Directory* target = nullptr;
    int rc = resolveDirectory(path, target);
    if (rc != LSFS_OK) return rc;
    if (!target->entries.empty()) return LSFS_E_NOTEMPTY;

    Directory* parent = nullptr;
    std::string name;
    EntryRecord entry;
    rc = resolveEntry(path, parent, name, entry);
    if (rc != LSFS_OK) return rc;
    if (entry.kind != KIND_DIRECTORY) return LSFS_E_INVAL;

    Tag deleteTag = makeDeleteTag(static_cast<std::uint8_t>(entry.inode & 0xFFu),
                                  entry.inode);
    rc = parent->chain->commit({deleteTag});
    if (rc != LSFS_OK) return rc;

    freeDirectoryBlocks(*target);
    directories_.erase(entry.inode);
    parent->entries.erase(name);
    return LSFS_OK;
}

int Filesystem::listDir(const std::string& path,
                        std::vector<DirEntryInfo>& out) {
    if (!mounted_) return LSFS_E_IO;
    Directory* directory = nullptr;
    int rc = resolveDirectory(path, directory);
    if (rc != LSFS_OK) return rc;
    out.clear();
    out.reserve(directory->entries.size());
    for (const auto& [name, entry] : directory->entries) {
        DirEntryInfo info;
        info.name = name;
        info.kind = entry.kind;
        info.inode = entry.inode;
        info.size = entry.size;
        out.push_back(info);
    }
    return LSFS_OK;
}

int Filesystem::stat(const std::string& path, DirEntryInfo& out) {
    Directory* parent = nullptr;
    std::string name;
    EntryRecord entry;
    int rc = resolveEntry(path, parent, name, entry);
    if (rc != LSFS_OK) return rc;
    out.name = entry.name;
    out.kind = entry.kind;
    out.inode = entry.inode;
    out.size = entry.size;
    return LSFS_OK;
}

int Filesystem::walkReachable(std::set<std::uint32_t>& blocks,
                             std::uint32_t* maxInode,
                             std::uint32_t* directoryCount,
                             std::uint32_t* fileCount,
                             std::uint32_t* pairSegments) const {
    std::set<std::pair<std::uint32_t, std::uint32_t>> queue;
    std::set<std::pair<std::uint32_t, std::uint32_t>> visitedPairs;
    queue.insert({ROOT_BLOCK0, ROOT_BLOCK1});

    std::uint32_t maxIno = ROOT_INODE;
    std::uint32_t dirs = 0;
    std::uint32_t files = 0;
    std::uint32_t segments = 0;

    while (!queue.empty()) {
        const auto pair = *queue.begin();
        queue.erase(queue.begin());
        if (!visitedPairs.insert(pair).second) continue;

        MetaChain chain(dev_, chainConfig(), AllocBlockFn{}, FoldTagsFn{});
        int rc = chain.open(pair.first, pair.second);
        if (rc != LSFS_OK) return rc;

        for (const auto& segmentPair : chain.pairBlocks()) {
            blocks.insert(segmentPair.first);
            blocks.insert(segmentPair.second);
            ++segments;
        }

        std::vector<Tag> tags;
        chain.collectTags(tags);
        // Fold the whole chain in replay order so superseded file versions
        // and deleted entries are not traversed as live blocks.
        std::vector<Tag> liveTags = foldDirectoryTags(tags);
        for (const Tag& tag : liveTags) {
            EntryRecord entry;
            if (!decodeEntryPayload(tag.payload, entry)) continue;
            maxIno = std::max(maxIno, entry.inode);

            if (entry.kind == KIND_DIRECTORY) {
                ++dirs;
                queue.insert({entry.dirBlock0, entry.dirBlock1});
            } else if (entry.kind == KIND_FILE) {
                ++files;
                if (entry.hasHead) {
                    std::vector<std::uint32_t> physical;
                    rc = ctz::resolveAllOrdinals(
                        dev_, entry.headBlock, entry.headOrdinal, physical);
                    if (rc != LSFS_OK) return rc;
                    for (std::uint32_t block : physical) blocks.insert(block);
                }
            }
        }
    }

    if (maxInode) *maxInode = maxIno;
    if (directoryCount) *directoryCount = dirs;
    if (fileCount) *fileCount = files;
    if (pairSegments) *pairSegments = segments;
    return LSFS_OK;
}

std::set<std::uint32_t> Filesystem::collectReachableBlocks() const {
    std::set<std::uint32_t> blocks;
    walkReachable(blocks, nullptr, nullptr, nullptr, nullptr);
    return blocks;
}

FsUsage Filesystem::usage() const {
    std::set<std::uint32_t> blocks;
    std::uint32_t maxInode = 0;
    std::uint32_t dirs = 0;
    std::uint32_t files = 0;
    std::uint32_t segments = 0;
    walkReachable(blocks, &maxInode, &dirs, &files, &segments);
    FsUsage usage;
    usage.blockSize = block_size_;
    usage.blockCount = block_count_;
    usage.usedBlocks = allocator_.usedCount();
    usage.freeBlocks = allocator_.freeCount();
    usage.metadataPairSegments = segments;
    usage.directoryCount = dirs;
    usage.fileCount = files;
    usage.maxInode = maxInode;
    return usage;
}

int Filesystem::checkConsistency(std::string* report) const {
    std::set<std::uint32_t> reachable;
    int rc = walkReachable(reachable, nullptr, nullptr, nullptr, nullptr);
    if (rc != LSFS_OK) {
        if (report) {
            std::ostringstream out;
            out << "walkReachable failed with code " << rc;
            *report = out.str();
        }
        return rc;
    }

    const std::set<std::uint32_t> allocated = allocator_.usedBlockSet();
    std::set<std::uint32_t> missing;
    std::set_difference(reachable.begin(), reachable.end(), allocated.begin(),
                        allocated.end(), std::inserter(missing, missing.begin()));
    std::set<std::uint32_t> extra;
    std::set_difference(allocated.begin(), allocated.end(), reachable.begin(),
                        reachable.end(), std::inserter(extra, extra.begin()));

    if (report) {
        std::ostringstream out;
        out << "reachable=" << reachable.size()
            << " allocated=" << allocated.size()
            << " missing=" << missing.size() << " extra=" << extra.size();
        if (!missing.empty()) {
            out << " missing-blocks:";
            for (std::uint32_t b : missing) out << ' ' << b;
        }
        if (!extra.empty()) {
            out << " extra-blocks:";
            for (std::uint32_t b : extra) out << ' ' << b;
        }
        *report = out.str();
    }
    return (missing.empty() && extra.empty()) ? LSFS_OK : LSFS_E_CORRUPT;
}

int Filesystem::debugSeekSteps(const std::string& path,
                               std::uint64_t offset, std::uint32_t& steps) {
    Directory* parent = nullptr;
    std::string name;
    EntryRecord entry;
    int rc = resolveEntry(path, parent, name, entry);
    if (rc != LSFS_OK) return rc;
    if (!entry.hasHead) {
        steps = 0;
        return LSFS_OK;
    }
    ctz::ByteLocate located;
    rc = ctz::locateByte(dev_, entry.headBlock, entry.headOrdinal, offset,
                         block_size_, located);
    steps = located.steps;
    return rc;
}

}  // namespace lsfs

#pragma once

#include "coda/cml_record.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace coda {

struct Inode {
    Fid fid = 0;
    Fid parent_fid = kRootFid;
    std::string name;
    NodeKind kind = NodeKind::File;
    std::uint32_t mode = kDefaultFileMode;
    std::vector<std::uint8_t> data;
    VersionVector vv;
    bool conflict = false;
    bool read_only = false;
    ConflictInfo conflict_info;
};

struct FileSystemSnapshot {
    std::map<Fid, Inode> nodes;
    Fid next_fid = 1000U;
};

class ReplicaFileSystem {
public:
    ReplicaFileSystem() {
        Inode root;
        root.fid = kRootFid;
        root.parent_fid = kRootFid;
        root.name = "";
        root.kind = NodeKind::Directory;
        root.mode = kDefaultDirectoryMode;
        root.vv.set("server", 1U);
        nodes_.emplace(kRootFid, std::move(root));
    }

    const std::map<Fid, Inode>& nodes() const {
        return nodes_;
    }

    const Inode* find(Fid fid) const {
        const auto it = nodes_.find(fid);
        return it == nodes_.end() ? nullptr : &it->second;
    }

    Inode* findMut(Fid fid) {
        const auto it = nodes_.find(fid);
        return it == nodes_.end() ? nullptr : &it->second;
    }

    Fid lookup(Fid parent, const std::string& name) const {
        if (name.empty()) {
            return 0;
        }
        for (const auto& entry : nodes_) {
            const Inode& node = entry.second;
            if (node.parent_fid == parent && node.name == name) {
                return entry.first;
            }
        }
        return 0;
    }

    std::string path(Fid fid) const {
        if (fid == kRootFid) {
            return "/";
        }
        std::vector<std::string> parts;
        Fid current = fid;
        for (int guard = 0; guard < 10000; ++guard) {
            const Inode* node = find(current);
            if (node == nullptr) {
                return "<unknown-fid-" + std::to_string(fid) + ">";
            }
            parts.push_back(node->name);
            if (node->parent_fid == kRootFid || node->parent_fid == current) {
                break;
            }
            current = node->parent_fid;
        }
        std::string result;
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            result += '/';
            result += *it;
        }
        return result.empty() ? "/" : result;
    }

    Fid allocateFid() {
        return next_fid_++;
    }

    void seedFile(Fid fid, Fid parent, std::string name, std::vector<std::uint8_t> data,
                  std::uint32_t mode = kDefaultFileMode,
                  VersionVector vv = VersionVector{{"server", 1U}}) {
        Inode node;
        node.fid = fid;
        node.parent_fid = parent == 0 ? kRootFid : parent;
        node.name = std::move(name);
        node.kind = NodeKind::File;
        node.mode = mode;
        node.data = std::move(data);
        node.vv = std::move(vv);
        nodes_[fid] = std::move(node);
        if (fid >= next_fid_) {
            next_fid_ = fid + 1U;
        }
    }

    void seedDirectory(Fid fid, Fid parent, std::string name,
                       std::uint32_t mode = kDefaultDirectoryMode,
                       VersionVector vv = VersionVector{{"server", 1U}}) {
        Inode node;
        node.fid = fid;
        node.parent_fid = parent == 0 ? kRootFid : parent;
        node.name = std::move(name);
        node.kind = NodeKind::Directory;
        node.mode = mode;
        node.vv = std::move(vv);
        nodes_[fid] = std::move(node);
        if (fid >= next_fid_) {
            next_fid_ = fid + 1U;
        }
    }

    FileSystemSnapshot snapshot() const {
        return FileSystemSnapshot{nodes_, next_fid_};
    }

    void restore(const FileSystemSnapshot& snapshot) {
        nodes_ = snapshot.nodes;
        next_fid_ = snapshot.next_fid;
    }

    void applyRecord(const CmlRecord& record) {
        const Fid effectiveParent = record.parent_fid == 0 ? kRootFid : record.parent_fid;
        const Fid effectiveTargetParent =
            record.target_parent_fid == 0 ? kRootFid : record.target_parent_fid;

        switch (record.op) {
        case OpType::Create: {
            if (nodes_.count(record.object_fid) != 0) {
                throw std::runtime_error("CREATE: Fid already exists: " +
                                         std::to_string(record.object_fid));
            }
            requireDirectory(effectiveParent);
            requireValidName(record.name);
            if (lookup(effectiveParent, record.name) != 0) {
                throw std::runtime_error("CREATE: name already exists: " + record.name);
            }
            Inode node;
            node.fid = record.object_fid;
            node.parent_fid = effectiveParent;
            node.name = record.name;
            node.kind = NodeKind::File;
            node.mode = record.mode == 0 ? kDefaultFileMode : record.mode;
            commitClientVersion(node, record);
            nodes_.emplace(record.object_fid, std::move(node));
            break;
        }
        case OpType::Mkdir: {
            if (nodes_.count(record.object_fid) != 0) {
                throw std::runtime_error("MKDIR: Fid already exists: " +
                                         std::to_string(record.object_fid));
            }
            requireDirectory(effectiveParent);
            requireValidName(record.name);
            if (lookup(effectiveParent, record.name) != 0) {
                throw std::runtime_error("MKDIR: name already exists: " + record.name);
            }
            Inode node;
            node.fid = record.object_fid;
            node.parent_fid = effectiveParent;
            node.name = record.name;
            node.kind = NodeKind::Directory;
            node.mode = record.mode == 0 ? kDefaultDirectoryMode : record.mode;
            commitClientVersion(node, record);
            nodes_.emplace(record.object_fid, std::move(node));
            break;
        }
        case OpType::Store: {
            Inode& node = requireFile(record.object_fid);
            node.data = record.data;
            commitClientVersion(node, record);
            break;
        }
        case OpType::Truncate: {
            Inode& node = requireFile(record.object_fid);
            if (record.size > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
                throw std::runtime_error("TRUNCATE: requested length is too large");
            }
            node.data.resize(static_cast<std::size_t>(record.size), 0);
            commitClientVersion(node, record);
            break;
        }
        case OpType::Chmod: {
            Inode& node = requireInode(record.object_fid);
            node.mode = record.mode;
            commitClientVersion(node, record);
            break;
        }
        case OpType::Unlink: {
            Inode& node = requireFile(record.object_fid);
            verifySourceBinding(node, effectiveParent, record.name);
            nodes_.erase(record.object_fid);
            break;
        }
        case OpType::Rmdir: {
            Inode& node = requireDirectory(record.object_fid);
            verifySourceBinding(node, effectiveParent, record.name);
            if (hasChildren(record.object_fid)) {
                throw std::runtime_error("RMDIR: directory is not empty: " + path(record.object_fid));
            }
            nodes_.erase(record.object_fid);
            break;
        }
        case OpType::Rename: {
            Inode& source = requireInode(record.object_fid);
            verifySourceBinding(source, effectiveParent, record.name);
            requireDirectory(effectiveTargetParent);
            requireValidName(record.target_name);
            if (source.kind == NodeKind::Directory &&
                isDirectoryOrDescendant(record.object_fid, effectiveTargetParent)) {
                throw std::runtime_error("RENAME: cannot move a directory into itself or its descendant");
            }

            Fid victimFid = lookup(effectiveTargetParent, record.target_name);
            if (victimFid == 0 && record.target_object_fid != 0 &&
                nodes_.count(record.target_object_fid) != 0) {
                victimFid = record.target_object_fid;
            }
            if (victimFid != 0 && victimFid != record.object_fid) {
                if (record.target_object_fid != 0 && record.target_object_fid != victimFid) {
                    throw std::runtime_error("RENAME: target Fid mismatch");
                }
                Inode& victim = nodes_.at(victimFid);
                if (source.kind == NodeKind::Directory) {
                    if (victim.kind != NodeKind::Directory) {
                        throw std::runtime_error("RENAME: cannot replace file with directory");
                    }
                    if (hasChildren(victimFid)) {
                        throw std::runtime_error("RENAME: target directory is not empty");
                    }
                } else if (victim.kind == NodeKind::Directory) {
                    throw std::runtime_error("RENAME: cannot replace directory with file");
                }
                nodes_.erase(victimFid);
            }

            source.parent_fid = effectiveTargetParent;
            source.name = record.target_name;
            commitClientVersion(source, record);
            break;
        }
        }
    }

    void applyRemoteStore(Fid fid, std::vector<std::uint8_t> data,
                          const std::string& replica = "server") {
        Inode& node = requireFile(fid);
        node.data = std::move(data);
        node.vv.increment(replica);
    }

    void applyRemoteChmod(Fid fid, std::uint32_t mode, const std::string& replica = "server") {
        Inode& node = requireInode(fid);
        node.mode = mode;
        node.vv.increment(replica);
    }

    void applyRemoteUnlink(Fid fid) {
        if (nodes_.erase(fid) == 0) {
            throw std::runtime_error("remote unlink: unknown Fid");
        }
    }

    void markConflict(const ConflictInfo& info) {
        Inode* node = findMut(info.fid);
        if (node == nullptr) {
            materializeConflictFromInfo(info);
            return;
        }
        node->conflict = true;
        node->read_only = true;
        node->mode = static_cast<std::uint32_t>(node->mode & 0555U);
        node->conflict_info = info;
        node->conflict_info.path = path(info.fid);
    }

    Fid isolateMissingClientChange(const CmlRecord& record, ConflictInfo& info) {
        Fid parent = record.parent_fid == 0 ? kRootFid : record.parent_fid;
        if (find(parent) == nullptr || find(parent)->kind != NodeKind::Directory) {
            parent = ensureConflictDirectory();
        }

        const std::string baseName = record.name.empty()
                                         ? ("fid-" + std::to_string(record.object_fid))
                                         : record.name;
        const std::string clientTag = record.client_id.empty() ? "client" : record.client_id;
        std::string conflictName = baseName + ".conflict-" + clientTag + "-" +
                                   std::to_string(info.record_index);
        Fid conflictFid = record.object_fid;
        if (find(conflictFid) != nullptr) {
            conflictFid = allocateFid();
        }
        while (lookup(parent, conflictName) != 0) {
            conflictName += "-" + std::to_string(allocateFid());
        }

        Inode node;
        node.fid = conflictFid;
        node.parent_fid = parent;
        node.name = conflictName;
        node.kind = record.op == OpType::Mkdir || record.op == OpType::Rmdir
                        ? NodeKind::Directory
                        : NodeKind::File;
        node.mode = record.mode == 0 ? kDefaultFileMode : record.mode;
        node.data = record.data;
        node.conflict = true;
        node.read_only = true;
        info.fid = conflictFid;
        info.path = path(parent) + "/" + conflictName;
        node.conflict_info = info;
        nodes_[conflictFid] = std::move(node);
        return conflictFid;
    }

private:
    Inode& requireInode(Fid fid) {
        const auto it = nodes_.find(fid);
        if (it == nodes_.end()) {
            throw std::runtime_error("CML replay: unknown Fid " + std::to_string(fid));
        }
        return it->second;
    }

    Inode& requireFile(Fid fid) {
        Inode& node = requireInode(fid);
        if (node.kind != NodeKind::File) {
            throw std::runtime_error("CML replay: Fid is not a file: " + std::to_string(fid));
        }
        return node;
    }

    Inode& requireDirectory(Fid fid) {
        Inode& node = requireInode(fid);
        if (node.kind != NodeKind::Directory) {
            throw std::runtime_error("CML replay: Fid is not a directory: " + std::to_string(fid));
        }
        return node;
    }

    static void requireValidName(const std::string& name) {
        if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) {
            throw std::runtime_error("CML replay: invalid POSIX name: " + name);
        }
    }

    void verifySourceBinding(const Inode& node, Fid expectedParent, const std::string& expectedName) const {
        if (expectedParent != 0 && node.parent_fid != expectedParent) {
            throw std::runtime_error("CML replay: parent Fid binding mismatch for " + node.name);
        }
        if (!expectedName.empty() && node.name != expectedName) {
            throw std::runtime_error("CML replay: name binding mismatch for " + expectedName);
        }
    }

    bool hasChildren(Fid directoryFid) const {
        for (const auto& entry : nodes_) {
            if (entry.second.parent_fid == directoryFid && entry.first != directoryFid) {
                return true;
            }
        }
        return false;
    }

    bool isDirectoryOrDescendant(Fid ancestorFid, Fid candidateFid) const {
        Fid current = candidateFid;
        for (int guard = 0; guard < 10000; ++guard) {
            if (current == ancestorFid) {
                return true;
            }
            const Inode* node = find(current);
            if (node == nullptr || node->parent_fid == kRootFid) {
                return false;
            }
            current = node->parent_fid;
        }
        return false;
    }

    void commitClientVersion(Inode& node, const CmlRecord& record) {
        if (!record.mutation_vv.empty()) {
            node.vv = node.vv.mergedWith(record.mutation_vv);
            return;
        }
        node.vv.increment(record.client_id.empty() ? std::string("client") : record.client_id);
    }

    Fid ensureConflictDirectory() {
        const std::string directoryName = ".coda-conflicts";
        const Fid existing = lookup(kRootFid, directoryName);
        if (existing != 0) {
            return existing;
        }
        const Fid fid = allocateFid();
        Inode directory;
        directory.fid = fid;
        directory.parent_fid = kRootFid;
        directory.name = directoryName;
        directory.kind = NodeKind::Directory;
        directory.mode = 0700U;
        nodes_[fid] = std::move(directory);
        return fid;
    }

    void materializeConflictFromInfo(const ConflictInfo& info) {
        ConflictInfo mutableInfo = info;
        CmlRecord synthetic;
        synthetic.object_fid = info.fid;
        synthetic.client_id = info.client_id;
        synthetic.op = ConflictKindNameToOp(info.kind);
        synthetic.name = info.path;
        isolateMissingClientChange(synthetic, mutableInfo);
    }

    static OpType ConflictKindNameToOp(ConflictKind kind) {
        switch (kind) {
        case ConflictKind::DeleteModify:
            return OpType::Unlink;
        case ConflictKind::ModifyDelete:
            return OpType::Store;
        case ConflictKind::MetadataConflict:
            return OpType::Chmod;
        case ConflictKind::RenameConflict:
            return OpType::Rename;
        case ConflictKind::CreateCollision:
            return OpType::Create;
        case ConflictKind::WriteWrite:
            return OpType::Store;
        }
        return OpType::Store;
    }

    std::map<Fid, Inode> nodes_;
    Fid next_fid_ = 1000U;
};

} // namespace coda

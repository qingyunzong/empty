#pragma once

#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "lsfs/block_device.hpp"
#include "lsfs/filesystem.hpp"
#include "test_framework.hpp"

namespace lsfs_test {

// Deterministic xorshift32 PRNG so every run is reproducible.
class Rng {
public:
    explicit Rng(std::uint32_t seed = 0x12345678u) : state_(seed | 1u) {}

    std::uint32_t nextU32() {
        std::uint32_t x = state_;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        state_ = x;
        return x;
    }

    std::uint8_t nextByte() {
        return static_cast<std::uint8_t>(nextU32() >> 24);
    }

    std::vector<std::uint8_t> bytes(std::size_t length) {
        std::vector<std::uint8_t> out(length);
        for (std::size_t i = 0; i < length; ++i) out[i] = nextByte();
        return out;
    }

private:
    std::uint32_t state_;
};

inline std::unique_ptr<lsfs::MemoryBlockDevice> makeDevice(
    std::uint32_t blockSize, std::uint32_t blockCount) {
    return std::make_unique<lsfs::MemoryBlockDevice>(blockSize, blockCount);
}

// ---------------------------------------------------------------------------
// Small filesystem operation script used by the crash matrix.  Every payload
// is generated deterministically from the operation index so the reference
// model and the kernel see identical bytes.
// ---------------------------------------------------------------------------

struct Op {
    enum Type { Mkdir, Create, Write, Truncate, Unlink, Rmdir } type = Create;
    std::string path;
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
    std::vector<std::uint8_t> data;

    static Op mkdir(std::string p) {
        Op op;
        op.type = Mkdir;
        op.path = std::move(p);
        return op;
    }
    static Op create(std::string p) {
        Op op;
        op.type = Create;
        op.path = std::move(p);
        return op;
    }
    static Op write(std::string p, std::uint64_t off,
                    std::vector<std::uint8_t> payload) {
        Op op;
        op.type = Write;
        op.path = std::move(p);
        op.offset = off;
        op.data = std::move(payload);
        return op;
    }
    static Op truncate(std::string p, std::uint64_t newSize) {
        Op op;
        op.type = Truncate;
        op.path = std::move(p);
        op.size = newSize;
        return op;
    }
    static Op unlink(std::string p) {
        Op op;
        op.type = Unlink;
        op.path = std::move(p);
        return op;
    }
    static Op rmdir(std::string p) {
        Op op;
        op.type = Rmdir;
        op.path = std::move(p);
        return op;
    }
};

inline int applyOp(lsfs::Filesystem& fs, const Op& op) {
    switch (op.type) {
        case Op::Mkdir:
            return fs.mkdir(op.path);
        case Op::Create:
            return fs.createFile(op.path);
        case Op::Write:
            return fs.writeAt(op.path, op.offset, op.data.data(),
                              op.data.size());
        case Op::Truncate:
            return fs.truncate(op.path, op.size);
        case Op::Unlink:
            return fs.unlink(op.path);
        case Op::Rmdir:
            return fs.rmdir(op.path);
    }
    return lsfs::LSFS_E_INVAL;
}

struct ModelNode {
    bool directory = false;
    std::vector<std::uint8_t> data;
};

// Reference in-memory model of the directory tree and file contents.
struct Model {
    std::map<std::string, ModelNode> nodes;  // absolute paths, "/" = root

    Model() { nodes["/"] = ModelNode{true, {}}; }

    void apply(const Op& op) {
        switch (op.type) {
            case Op::Mkdir:
                nodes[op.path] = ModelNode{true, {}};
                break;
            case Op::Create:
                nodes[op.path] = ModelNode{false, {}};
                break;
            case Op::Write: {
                ModelNode& node = nodes[op.path];
                node.directory = false;
                const std::uint64_t end = op.offset + op.data.size();
                if (node.data.size() < end) node.data.resize(static_cast<std::size_t>(end));
                std::memcpy(node.data.data() + op.offset, op.data.data(),
                            op.data.size());
                break;
            }
            case Op::Truncate:
                nodes[op.path].data.resize(static_cast<std::size_t>(op.size));
                break;
            case Op::Unlink:
            case Op::Rmdir:
                nodes.erase(op.path);
                break;
        }
    }

    // Recursively compare the mounted filesystem against the model.
    bool verify(lsfs::Filesystem& fs, std::string& diagnostic) const {
        std::map<std::string, std::uint8_t> actualKinds;
        std::vector<std::string> stack = {"/"};
        while (!stack.empty()) {
            const std::string dir = stack.back();
            stack.pop_back();
            std::vector<lsfs::DirEntryInfo> entries;
            int rc = fs.listDir(dir, entries);
            if (rc != lsfs::LSFS_OK) {
                diagnostic = "listDir(" + dir + ") failed rc=" +
                             std::to_string(rc);
                return false;
            }
            for (const auto& entry : entries) {
                std::string child = dir == "/" ? "/" + entry.name
                                                 : dir + "/" + entry.name;
                actualKinds[child] = entry.kind;
                if (entry.kind == lsfs::KIND_DIRECTORY) {
                    stack.push_back(child);
                }
            }
        }

        for (const auto& [path, node] : nodes) {
            if (path == "/") continue;
            auto kindIt = actualKinds.find(path);
            if (kindIt == actualKinds.end()) {
                diagnostic = "missing path in filesystem: " + path;
                return false;
            }
            const std::uint8_t expectedKind =
                node.directory ? lsfs::KIND_DIRECTORY : lsfs::KIND_FILE;
            if (kindIt->second != expectedKind) {
                diagnostic = "kind mismatch at " + path;
                return false;
            }
            if (!node.directory) {
                std::vector<std::uint8_t> actual;
                int rc = fs.readAll(path, actual);
                if (rc != lsfs::LSFS_OK) {
                    diagnostic = "readAll(" + path + ") rc=" +
                                 std::to_string(rc);
                    return false;
                }
                if (actual != node.data) {
                    std::size_t first = 0;
                    const std::size_t common =
                        std::min(actual.size(), node.data.size());
                    while (first < common && actual[first] == node.data[first])
                        ++first;
                    diagnostic = "content mismatch at " + path +
                                 " sizes actual=" + std::to_string(actual.size()) +
                                 " model=" + std::to_string(node.data.size()) +
                                 " firstDiff=" + std::to_string(first);
                    return false;
                }
            }
        }

        for (const auto& [path, kind] : actualKinds) {
            if (nodes.find(path) == nodes.end()) {
                diagnostic = "unexpected path in filesystem: " + path;
                return false;
            }
        }
        return true;
    }
};

// Build a fresh device with a formatted FS and replay ops[0, upto).
inline std::unique_ptr<lsfs::MemoryBlockDevice> buildFixture(
    const std::vector<Op>& ops, std::size_t upto, std::uint32_t blockSize,
    std::uint32_t blockCount, lsfs::FilesystemConfig config = {}) {
    auto device = makeDevice(blockSize, blockCount);
    {
        lsfs::Filesystem fs(*device, config);
        if (fs.format() != lsfs::LSFS_OK) {
            throw std::runtime_error("fixture format failed");
        }
        for (std::size_t i = 0; i < upto; ++i) {
            int rc = applyOp(fs, ops[i]);
            if (rc != lsfs::LSFS_OK) {
                throw std::runtime_error(
                    "fixture replay op " + std::to_string(i) +
                    " failed rc=" + std::to_string(rc));
            }
            if (fs.checkConsistency() != lsfs::LSFS_OK) {
                throw std::runtime_error("fixture consistency check failed at op " +
                                         std::to_string(i));
            }
        }
    }
    return device;
}

}  // namespace lsfs_test

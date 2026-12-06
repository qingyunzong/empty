#pragma once

#include "coda/version_vector.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace coda {

using Fid = std::uint64_t;

constexpr Fid kRootFid = 1U;
constexpr std::uint32_t kDefaultFileMode = 0644U;
constexpr std::uint32_t kDefaultDirectoryMode = 0755U;

enum class OpType : std::uint8_t {
    Create = 1,
    Store = 2,
    Unlink = 3,
    Mkdir = 4,
    Rmdir = 5,
    Rename = 6,
    Chmod = 7,
    Truncate = 8,
};

const char* opTypeName(OpType op);

enum class NodeKind : std::uint8_t {
    File = 0,
    Directory = 1,
};

enum class ConflictKind : std::uint8_t {
    WriteWrite = 0,
    MetadataConflict = 1,
    DeleteModify = 2,
    ModifyDelete = 3,
    CreateCollision = 4,
    RenameConflict = 5,
};

const char* conflictKindName(ConflictKind kind);

struct CmlRecord {
    std::uint64_t sequence = 0;
    OpType op = OpType::Store;

    Fid object_fid = 0;
    Fid parent_fid = 0;
    Fid target_object_fid = 0;
    Fid target_parent_fid = 0;

    std::string name;
    std::string target_name;

    std::uint32_t mode = 0;
    std::uint64_t size = 0;
    std::vector<std::uint8_t> data;

    VersionVector precondition_vv;
    VersionVector target_precondition_vv;
    VersionVector mutation_vv;

    std::string client_id;
    std::uint64_t lamport_timestamp = 0;
};

struct ConflictInfo {
    ConflictKind kind = ConflictKind::WriteWrite;
    std::string client_id;
    std::size_t record_index = 0;
    Fid fid = 0;
    std::string path;
    VersionVector expected_vv;
    VersionVector actual_vv;
    std::string detail;
    std::vector<std::uint8_t> client_data;
};

inline const char* opTypeName(OpType op) {
    switch (op) {
    case OpType::Create:
        return "CREATE";
    case OpType::Store:
        return "STORE";
    case OpType::Unlink:
        return "UNLINK";
    case OpType::Mkdir:
        return "MKDIR";
    case OpType::Rmdir:
        return "RMDIR";
    case OpType::Rename:
        return "RENAME";
    case OpType::Chmod:
        return "CHMOD";
    case OpType::Truncate:
        return "TRUNCATE";
    }
    return "UNKNOWN";
}

inline const char* conflictKindName(ConflictKind kind) {
    switch (kind) {
    case ConflictKind::WriteWrite:
        return "WRITE_WRITE";
    case ConflictKind::MetadataConflict:
        return "METADATA_CONFLICT";
    case ConflictKind::DeleteModify:
        return "DELETE_MODIFY";
    case ConflictKind::ModifyDelete:
        return "MODIFY_DELETE";
    case ConflictKind::CreateCollision:
        return "CREATE_COLLISION";
    case ConflictKind::RenameConflict:
        return "RENAME_CONFLICT";
    }
    return "UNKNOWN";
}

} // namespace coda

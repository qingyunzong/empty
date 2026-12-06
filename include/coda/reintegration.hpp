#pragma once

#include "coda/cml_codec.hpp"
#include "coda/replica_filesystem.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace coda {

enum class ReintegrationState {
    Idle,
    Running,
    Checkpointed,
    Completed,
    Conflict,
    Failed,
};

const char* reintegrationStateName(ReintegrationState state);

struct ReintegrationReport {
    ReintegrationState state = ReintegrationState::Idle;
    std::size_t total_records = 0;
    std::size_t applied_records = 0;
    std::size_t next_index = 0;
    std::vector<ConflictInfo> conflicts;
    std::string error;
    std::filesystem::path checkpoint_path;
};

struct ReintegrationOptions {
    bool isolate_conflicts = true;
    bool validate_preconditions = true;
    std::filesystem::path checkpoint_path;
};

struct ReintegrationCheckpoint {
    static constexpr std::uint32_t kMagic = 0x43434B31U;
    std::uint32_t magic = kMagic;
    std::uint64_t format_version = 1U;
    std::size_t next_index = 0;
    std::string client_id;
    std::uint32_t crc = 0;
};

inline bool remoteVectorDiverges(const VersionVector& precondition,
                                 const VersionVector& current,
                                 const std::string& effective_client_id) {
    for (const auto& entry : precondition.entries()) {
        if (entry.first == effective_client_id) {
            continue;
        }
        if (current.get(entry.first) != entry.second) {
            return true;
        }
    }
    for (const auto& entry : current.entries()) {
        if (entry.first == effective_client_id) {
            continue;
        }
        if (precondition.get(entry.first) != entry.second) {
            return true;
        }
    }
    return false;
}

inline std::optional<ConflictInfo> detectCmlConflict(const ReplicaFileSystem& fs,
                                                    const CmlRecord& record,
                                                    std::size_t record_index) {
    const std::string client_id =
        record.client_id.empty() ? std::string("client") : record.client_id;
    ConflictInfo conflict;
    conflict.record_index = record_index;
    conflict.client_id = record.client_id;
    conflict.fid = record.object_fid;
    conflict.expected_vv = record.precondition_vv;

    const Inode* primary = fs.find(record.object_fid);

    if (record.op == OpType::Create || record.op == OpType::Mkdir) {
        if (primary != nullptr) {
            conflict.kind = ConflictKind::CreateCollision;
            conflict.actual_vv = primary->vv;
            conflict.path = fs.path(record.object_fid);
            conflict.detail = "Fid already exists on server";
            return conflict;
        }
        const Fid parent = record.parent_fid == 0 ? kRootFid : record.parent_fid;
        const Fid nameFid = fs.lookup(parent, record.name);
        if (nameFid != 0) {
            const Inode* existing = fs.find(nameFid);
            conflict.kind = ConflictKind::CreateCollision;
            conflict.fid = nameFid;
            conflict.actual_vv = existing != nullptr ? existing->vv : VersionVector{};
            conflict.path = fs.path(nameFid);
            conflict.detail = "namespace name already exists on server";
            return conflict;
        }
        return std::nullopt;
    }

    if (record.op == OpType::Rename) {
        if (primary == nullptr) {
            return std::nullopt;
        }
        conflict.path = fs.path(record.object_fid);
        if (remoteVectorDiverges(record.precondition_vv, primary->vv, client_id)) {
            conflict.kind = ConflictKind::RenameConflict;
            conflict.actual_vv = primary->vv;
            conflict.detail = "rename source has a concurrent server version";
            return conflict;
        }

        const Fid targetParent =
            record.target_parent_fid == 0 ? kRootFid : record.target_parent_fid;
        Fid victimFid = fs.lookup(targetParent, record.target_name);
        if (victimFid == 0 && record.target_object_fid != 0) {
            victimFid = record.target_object_fid;
        }
        if (victimFid != 0 && victimFid != record.object_fid) {
            const Inode* victim = fs.find(victimFid);
            const VersionVector& targetPrecondition =
                record.target_precondition_vv.empty() ? record.precondition_vv
                                                      : record.target_precondition_vv;
            if (victim != nullptr &&
                remoteVectorDiverges(targetPrecondition, victim->vv, client_id)) {
                conflict.kind = ConflictKind::RenameConflict;
                conflict.fid = victimFid;
                conflict.expected_vv = targetPrecondition;
                conflict.actual_vv = victim->vv;
                conflict.path = fs.path(victimFid);
                conflict.detail = "rename target has a concurrent server version";
                return conflict;
            }
        }
        return std::nullopt;
    }

    if (record.op == OpType::Unlink || record.op == OpType::Rmdir) {
        if (primary == nullptr) {
            return std::nullopt;
        }
        conflict.path = fs.path(record.object_fid);
        if (remoteVectorDiverges(record.precondition_vv, primary->vv, client_id)) {
            conflict.kind = ConflictKind::DeleteModify;
            conflict.actual_vv = primary->vv;
            conflict.detail = "client deleted an object that the server concurrently modified";
            return conflict;
        }
        return std::nullopt;
    }

    if (primary == nullptr) {
        conflict.kind = ConflictKind::ModifyDelete;
        conflict.path = record.name.empty()
                            ? ("<fid-" + std::to_string(record.object_fid) + ">")
                            : record.name;
        conflict.actual_vv = VersionVector{};
        conflict.client_data = record.data;
        conflict.detail = "client modified an object that the server concurrently deleted";
        return conflict;
    }

    conflict.path = fs.path(record.object_fid);
    if (remoteVectorDiverges(record.precondition_vv, primary->vv, client_id)) {
        conflict.kind = record.op == OpType::Chmod ? ConflictKind::MetadataConflict
                                                    : ConflictKind::WriteWrite;
        conflict.actual_vv = primary->vv;
        conflict.client_data = record.data;
        conflict.detail = record.op == OpType::Chmod
                               ? "client changed metadata after a concurrent server change"
                               : "client wrote data after a concurrent server change";
        return conflict;
    }
    return std::nullopt;
}

inline void isolateCmlConflict(ReplicaFileSystem& fs, const CmlRecord& record,
                               ConflictInfo& conflict) {
    if (conflict.kind == ConflictKind::ModifyDelete ||
        (conflict.kind == ConflictKind::CreateCollision && fs.find(conflict.fid) == nullptr)) {
        fs.isolateMissingClientChange(record, conflict);
    } else {
        fs.markConflict(conflict);
    }
}

inline std::vector<std::uint8_t> encodeCheckpoint(const ReintegrationCheckpoint& checkpoint) {
    codec::ByteWriter body;
    body.writeU32(checkpoint.magic);
    body.writeU64(checkpoint.format_version);
    body.writeU64(static_cast<std::uint64_t>(checkpoint.next_index));
    body.writeString(checkpoint.client_id);

    codec::ByteWriter output;
    output.writeBytes(body.buffer().data(), body.buffer().size());
    output.writeU32(codec::crc32(body.buffer().data(), body.buffer().size()));
    return output.take();
}

inline ReintegrationCheckpoint decodeCheckpoint(const std::vector<std::uint8_t>& bytes) {
    constexpr std::size_t kMinimumCheckpointSize =
        sizeof(std::uint32_t) + sizeof(std::uint64_t) + sizeof(std::uint64_t) +
        sizeof(std::uint64_t) + sizeof(std::uint32_t);
    if (bytes.size() < kMinimumCheckpointSize) {
        throw codec::CmlFormatError("checkpoint is too short");
    }
    const std::size_t crcOffset = bytes.size() - sizeof(std::uint32_t);
    codec::ByteReader reader(bytes.data(), bytes.size());
    ReintegrationCheckpoint checkpoint;
    checkpoint.magic = reader.readU32();
    checkpoint.format_version = reader.readU64();
    checkpoint.next_index = static_cast<std::size_t>(reader.readU64());
    checkpoint.client_id = reader.readString();
    checkpoint.crc = reader.readU32();
    if (reader.remaining() != 0) {
        throw codec::CmlFormatError("trailing bytes in checkpoint");
    }
    const std::uint32_t expectedCrc = codec::crc32(bytes.data(), crcOffset);
    if (expectedCrc != checkpoint.crc || checkpoint.magic != ReintegrationCheckpoint::kMagic) {
        throw codec::CmlFormatError("invalid checkpoint checksum or magic");
    }
    return checkpoint;
}

inline void saveCheckpointToFile(const std::filesystem::path& path,
                                const ReintegrationCheckpoint& checkpoint) {
    const std::vector<std::uint8_t> bytes = encodeCheckpoint(checkpoint);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        throw std::runtime_error("unable to write reintegration checkpoint: " + path.string());
    }
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    output.flush();
    if (!output.good()) {
        throw std::runtime_error("failed to flush reintegration checkpoint: " + path.string());
    }
}

inline ReintegrationCheckpoint loadCheckpointFromFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("unable to read reintegration checkpoint: " + path.string());
    }
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)),
                                    std::istreambuf_iterator<char>());
    if (!input.good() && !input.eof()) {
        throw std::runtime_error("failed to read reintegration checkpoint: " + path.string());
    }
    return decodeCheckpoint(bytes);
}

class ReintegrationMachine {
public:
    ReintegrationMachine(ReplicaFileSystem& fs, std::vector<CmlRecord> records,
                         ReintegrationOptions options = {})
        : fs_(fs), records_(std::move(records)), options_(std::move(options)) {
        report_.total_records = records_.size();
        report_.checkpoint_path = options_.checkpoint_path;
    }

    ReintegrationReport runAll() {
        return runSteps(records_.size());
    }

    ReintegrationReport runSteps(std::uint64_t max_steps) {
        if (report_.state == ReintegrationState::Completed ||
            report_.state == ReintegrationState::Conflict ||
            report_.state == ReintegrationState::Failed) {
            return report_;
        }

        report_.state = ReintegrationState::Running;
        const std::size_t remaining = records_.size() - next_index_;
        const std::size_t steps =
            max_steps >= static_cast<std::uint64_t>(remaining)
                ? remaining
                : static_cast<std::size_t>(max_steps);
        const std::size_t target = next_index_ + steps;

        while (next_index_ < records_.size() && next_index_ < target) {
            const CmlRecord& record = records_[next_index_];
            if (options_.validate_preconditions) {
                std::optional<ConflictInfo> detected =
                    detectCmlConflict(fs_, record, next_index_);
                if (detected.has_value()) {
                    ConflictInfo conflict = std::move(*detected);
                    if (options_.isolate_conflicts) {
                        isolateCmlConflict(fs_, record, conflict);
                    }
                    report_.conflicts.push_back(std::move(conflict));
                    report_.state = ReintegrationState::Conflict;
                    report_.next_index = next_index_;
                    report_.applied_records = next_index_;
                    persistCheckpoint();
                    return report_;
                }
            }

            try {
                fs_.applyRecord(record);
            } catch (const std::exception& error) {
                report_.state = ReintegrationState::Failed;
                report_.error = error.what();
                report_.next_index = next_index_;
                report_.applied_records = next_index_;
                return report_;
            }
            ++next_index_;
            report_.applied_records = next_index_;
            report_.next_index = next_index_;
        }

        report_.state = next_index_ == records_.size()
                            ? ReintegrationState::Completed
                            : ReintegrationState::Checkpointed;
        persistCheckpoint();
        return report_;
    }

    ReintegrationReport resume(const ReintegrationCheckpoint& checkpoint) {
        if (checkpoint.next_index > records_.size()) {
            report_.state = ReintegrationState::Failed;
            report_.error = "checkpoint advances beyond CML length";
            return report_;
        }
        next_index_ = checkpoint.next_index;
        report_.applied_records = next_index_;
        report_.next_index = next_index_;
        report_.error.clear();
        return runSteps(records_.size() - next_index_);
    }

    ReintegrationCheckpoint checkpoint() const {
        ReintegrationCheckpoint result;
        result.next_index = next_index_;
        result.client_id = records_.empty() ? std::string{} : records_.front().client_id;
        return result;
    }

    void saveCheckpoint(const std::filesystem::path& path) const {
        saveCheckpointToFile(path, checkpoint());
    }

    static ReintegrationCheckpoint loadCheckpoint(const std::filesystem::path& path) {
        return loadCheckpointFromFile(path);
    }

    const ReintegrationReport& report() const {
        return report_;
    }

private:
    void persistCheckpoint() {
        if (!options_.checkpoint_path.empty()) {
            saveCheckpointToFile(options_.checkpoint_path, checkpoint());
        }
    }

    ReplicaFileSystem& fs_;
    std::vector<CmlRecord> records_;
    ReintegrationOptions options_;
    std::size_t next_index_ = 0;
    ReintegrationReport report_;
};

inline ReintegrationReport reintegrateAtomically(ReplicaFileSystem& fs,
                                                 const std::vector<CmlRecord>& records,
                                                 ReintegrationOptions options = {}) {
    ReintegrationReport report;
    report.total_records = records.size();
    report.checkpoint_path = options.checkpoint_path;
    report.state = ReintegrationState::Running;

    const FileSystemSnapshot snapshot = fs.snapshot();
    std::size_t applied = 0;

    for (std::size_t index = 0; index < records.size(); ++index) {
        const CmlRecord& record = records[index];
        if (options.validate_preconditions) {
            std::optional<ConflictInfo> detected = detectCmlConflict(fs, record, index);
            if (detected.has_value()) {
                ConflictInfo conflict = std::move(*detected);
                fs.restore(snapshot);
                if (options.isolate_conflicts) {
                    isolateCmlConflict(fs, record, conflict);
                }
                report.conflicts.push_back(std::move(conflict));
                report.state = ReintegrationState::Conflict;
                report.applied_records = applied;
                report.next_index = index;
                return report;
            }
        }

        try {
            fs.applyRecord(record);
        } catch (const std::exception& error) {
            fs.restore(snapshot);
            report.state = ReintegrationState::Failed;
            report.error = error.what();
            report.applied_records = applied;
            report.next_index = index;
            return report;
        }
        ++applied;
    }

    report.state = ReintegrationState::Completed;
    report.applied_records = applied;
    report.next_index = applied;
    return report;
}

inline const char* reintegrationStateName(ReintegrationState state) {
    switch (state) {
    case ReintegrationState::Idle:
        return "IDLE";
    case ReintegrationState::Running:
        return "RUNNING";
    case ReintegrationState::Checkpointed:
        return "CHECKPOINTED";
    case ReintegrationState::Completed:
        return "COMPLETED";
    case ReintegrationState::Conflict:
        return "CONFLICT";
    case ReintegrationState::Failed:
        return "FAILED";
    }
    return "UNKNOWN";
}

} // namespace coda

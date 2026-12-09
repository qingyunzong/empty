#include "manifest_kernel/manager.hpp"

#include <algorithm>
#include <unordered_set>

#include "manifest_kernel/crc32.hpp"
#include "manifest_kernel/error.hpp"

namespace mk {

std::unique_ptr<ManifestManager> ManifestManager::open(const std::filesystem::path& root,
                                                       const OpenOptions& options) {
    std::error_code create_error;
    std::filesystem::create_directories(root, create_error);
    if (create_error) {
        throw ManifestError(ErrorCode::Io,
                            "cannot create manifest root " + root.string() + ": " +
                                create_error.message());
    }

    const ManifestRecovery recovery(root);
    const bool has_pointer = fsutil::exists(root / "pointer.primary") ||
                             fsutil::exists(root / "pointer.backup");
    if (options.create_if_missing && !has_pointer && recovery.manifest_files().empty()) {
        return initialize_empty(root);
    }

    RecoveredManifest recovered = recovery.recover();
    auto manager = std::unique_ptr<ManifestManager>(new ManifestManager());
    manager->root_ = root;
    manager->pointers_ = PointerStore(root);
    manager->state_ = std::move(recovered.state);
    manager->active_manifest_path_ = recovered.path;
    manager->active_pointer_ = std::move(recovered.pointer);
    return manager;
}

std::unique_ptr<ManifestManager> ManifestManager::initialize_empty(
    const std::filesystem::path& root) {
    auto manager = std::unique_ptr<ManifestManager>(new ManifestManager());
    manager->root_ = root;
    manager->pointers_ = PointerStore(root);
    manager->state_.generation = 1;
    manager->state_.sequence = 0;

    const Bytes compact_bytes = ManifestCodec::encode_compact(manager->state_);
    const std::filesystem::path manifest_path = root / manifest_file_name(1);
    fsutil::write_file_atomic(manifest_path, compact_bytes);

    PointerRecord primary = manager->make_pointer_record(
        manager->state_, "primary", 0, manifest_path, compact_bytes);
    manager->pointers_.write_primary(primary);

    PointerRecord backup = primary;
    backup.role = "backup";
    backup.slot = 1;
    manager->pointers_.write_backup(backup);

    manager->active_manifest_path_ = manifest_path;
    manager->active_pointer_ = primary;
    return manager;
}

fsutil::AtomicWriteFaults ManifestManager::manifest_write_faults() {
    return {FaultPoint::ManifestTempFsynced,
            FaultPoint::BeforeManifestRename,
            FaultPoint::AfterManifestRename,
            FaultPoint::AfterManifestDirectoryFsync};
}

fsutil::AtomicWriteFaults ManifestManager::primary_pointer_faults() {
    return {FaultPoint::PointerTempFsynced,
            FaultPoint::BeforePointerRename,
            FaultPoint::AfterPointerRename,
            FaultPoint::AfterPointerDirectoryFsync};
}

fsutil::AtomicWriteFaults ManifestManager::backup_pointer_faults() {
    return {FaultPoint::BackupPointerTempFsynced,
            FaultPoint::BeforeBackupPointerRename,
            FaultPoint::AfterBackupPointerRename,
            FaultPoint::AfterBackupPointerDirectoryFsync};
}

PointerRecord ManifestManager::make_pointer_record(const ManifestState& state,
                                                  const std::string& role,
                                                  std::uint32_t slot,
                                                  const std::filesystem::path& manifest_path,
                                                  const Bytes& base_manifest_bytes) const {
    PointerRecord record;
    record.role = role;
    record.slot = slot;
    record.generation = state.generation;
    record.manifest_name = manifest_path.filename().string();
    record.manifest_size = base_manifest_bytes.size();
    record.manifest_crc32 = crc32_ieee(base_manifest_bytes);
    record.sequence = state.sequence;
    record.flags = 0;
    return record;
}

bool ManifestManager::has_manifest_or_pointer() const {
    return !ManifestRecovery(root_).manifest_files().empty() ||
           fsutil::exists(pointers_.primary_path()) ||
           fsutil::exists(pointers_.backup_path());
}

ManifestView ManifestManager::view() const {
    std::shared_lock<std::shared_mutex> lock(state_mutex_);
    return ManifestView{state_.generation, state_.sequence, state_.entries};
}

std::uint64_t ManifestManager::generation() const {
    std::shared_lock<std::shared_mutex> lock(state_mutex_);
    return state_.generation;
}

std::uint64_t ManifestManager::sequence() const {
    std::shared_lock<std::shared_mutex> lock(state_mutex_);
    return state_.sequence;
}

std::filesystem::path ManifestManager::active_manifest_path() const {
    std::shared_lock<std::shared_mutex> lock(state_mutex_);
    return active_manifest_path_;
}

PointerRecord ManifestManager::active_pointer_record() const {
    std::shared_lock<std::shared_mutex> lock(state_mutex_);
    return active_pointer_;
}

void ManifestManager::add_file(ManifestEntry entry) {
    if (entry.file_id == 0) throw ManifestError(ErrorCode::InvalidArgument, "file_id must be nonzero");
    if (entry.name.empty()) throw ManifestError(ErrorCode::InvalidArgument, "entry name is empty");

    std::unique_lock<std::shared_mutex> lock(state_mutex_);
    const std::uint64_t next_sequence = state_.sequence + 1;
    const Bytes frame = ManifestCodec::encode_add(entry, next_sequence);

    fault_check(FaultPoint::BeforeManifestAppend, active_manifest_path_.string());
    fsutil::append_file_durable(active_manifest_path_, frame);
    fault_check(FaultPoint::AfterManifestAppendFsync, active_manifest_path_.string());

    state_.sequence = next_sequence;
    state_.upsert(std::move(entry));
}

bool ManifestManager::remove_file(std::uint64_t file_id, std::string_view name) {
    if (file_id == 0) throw ManifestError(ErrorCode::InvalidArgument, "file_id must be nonzero");

    std::unique_lock<std::shared_mutex> lock(state_mutex_);
    const std::uint64_t next_sequence = state_.sequence + 1;
    const Bytes frame = ManifestCodec::encode_remove(file_id, name, next_sequence);

    fault_check(FaultPoint::BeforeManifestAppend, active_manifest_path_.string());
    fsutil::append_file_durable(active_manifest_path_, frame);
    fault_check(FaultPoint::AfterManifestAppendFsync, active_manifest_path_.string());

    state_.sequence = next_sequence;
    return state_.remove(file_id, name);
}

CompactionResult ManifestManager::compact(const CompactionOptions& options) {
    std::lock_guard<std::mutex> compaction_lock(compaction_mutex_);

    CompactionResult result;
    ManifestState base_state;
    std::uint64_t base_sequence = 0;
    std::filesystem::path old_path;
    PointerRecord old_active_pointer;

    {
        std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
        base_state = state_;
        base_sequence = state_.sequence;
        old_path = active_manifest_path_;
        old_active_pointer = active_pointer_;
        result.old_generation = state_.generation;
        result.old_manifest_bytes = fsutil::file_size(old_path);
    }

    const std::uint64_t scanned_generation = ManifestRecovery(root_).maximum_manifest_generation();
    const std::uint64_t new_generation =
        std::max(base_state.generation, scanned_generation) + 1;
    result.new_generation = new_generation;

    ManifestState compact_state = base_state;
    compact_state.generation = new_generation;
    compact_state.sequence = base_sequence;

    const Bytes compact_bytes = ManifestCodec::encode_compact(compact_state);
    const std::filesystem::path new_path = root_ / manifest_file_name(new_generation);
    fsutil::write_file_atomic(new_path, compact_bytes, manifest_write_faults());

    result.new_manifest_bytes = compact_bytes.size();
    result.live_entries = compact_state.size();
    result.new_manifest_path = new_path;
    result.primary_pointer_path = pointers_.primary_path();
    result.backup_pointer_path = pointers_.backup_path();

    PointerRecord new_primary =
        make_pointer_record(compact_state, "primary", 0, new_path, compact_bytes);

    Bytes delta_bytes;
    {
        std::unique_lock<std::shared_mutex> state_lock(state_mutex_);

        if (options.catch_up_concurrent_writes) {
            const Bytes old_bytes = fsutil::read_file(old_path);
            std::vector<Bytes> delta_frames =
                ManifestCodec::extract_raw_frames_after(old_bytes, base_sequence);
            result.delta_frames_copied = delta_frames.size();
            for (Bytes& frame : delta_frames) {
                delta_bytes.insert(delta_bytes.end(), frame.begin(), frame.end());
            }
            if (!delta_bytes.empty()) {
                fsutil::append_file_durable(new_path, delta_bytes);
            }
        }

        new_primary.sequence = state_.sequence;
        pointers_.write_primary(new_primary, primary_pointer_faults());

        PointerRecord backup_record = old_active_pointer;
        backup_record.role = "backup";
        backup_record.slot = 1;
        pointers_.write_backup(backup_record, backup_pointer_faults());

        active_manifest_path_ = new_path;
        active_pointer_ = new_primary;
        state_.generation = new_generation;
        result.new_manifest_bytes = fsutil::file_size(new_path);
    }

    const ManifestGcReport gc = garbage_collect_manifests(2);
    result.obsolete_manifests_removed = gc.removed_manifests;
    result.obsolete_bytes_reclaimed = gc.reclaimed_bytes;
    return result;
}

ReconcileReport ManifestManager::reconcile_orphans(const ReconcileOptions& options) const {
    ManifestView current = view();
    ManifestState state;
    state.generation = current.generation;
    state.sequence = current.sequence;
    state.entries = std::move(current.entries);
    for (std::size_t index = 0; index < state.entries.size(); ++index) {
        state.index_by_id.emplace(state.entries[index].file_id, index);
    }
    return reconcile_orphan_files(root_, state, options);
}

std::size_t ManifestManager::cleanup_temporary_metadata() {
    std::size_t removed = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(root_, error)) {
        if (error) break;
        std::error_code status_error;
        if (!entry.is_regular_file(status_error)) continue;
        const std::string filename = entry.path().filename().string();
        const bool temporary_pattern = filename.find(".tmp.") != std::string::npos ||
                                       filename.ends_with(".tmp") ||
                                       filename.find(".partial") != std::string::npos;
        if (!temporary_pattern) continue;
        if (!filename.starts_with("manifest-") && !filename.starts_with("pointer.")) continue;
        fsutil::remove_file_durable(entry.path());
        ++removed;
    }
    return removed;
}

ManifestGcReport ManifestManager::garbage_collect_manifests(std::uint64_t keep_newest_generations) {
    ManifestGcReport report;
    report.removed_temporary_metadata = cleanup_temporary_metadata();

    struct GenerationFile {
        std::uint64_t generation;
        std::filesystem::path path;
    };
    std::vector<GenerationFile> files;
    for (const std::filesystem::path& path : ManifestRecovery(root_).manifest_files()) {
        std::uint64_t generation = 0;
        ManifestCodec::is_manifest_file_name(path.filename().string(), &generation);
        files.push_back({generation, path});
    }
    std::sort(files.begin(), files.end(), [](const GenerationFile& left, const GenerationFile& right) {
        return left.generation < right.generation;
    });

    std::unordered_set<std::string> referenced_names;
    if (const auto primary = pointers_.read_primary()) {
        referenced_names.insert(primary->manifest_name);
    }
    if (const auto backup = pointers_.read_backup()) {
        referenced_names.insert(backup->manifest_name);
    }

    if (files.size() > keep_newest_generations) {
        const std::size_t obsolete_count = files.size() - keep_newest_generations;
        for (std::size_t index = 0; index < obsolete_count; ++index) {
            const GenerationFile& file = files[index];
            const std::string filename = file.path.filename().string();
            if (referenced_names.contains(filename)) continue;
            report.reclaimed_bytes += fsutil::file_size(file.path);
            fsutil::remove_file_durable(file.path,
                                        FaultPoint::BeforeObsoleteManifestDelete,
                                        FaultPoint::AfterObsoleteManifestDelete);
            ++report.removed_manifests;
        }
    }
    return report;
}

}  // namespace mk

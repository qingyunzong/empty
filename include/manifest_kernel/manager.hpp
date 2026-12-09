#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

#include "manifest_kernel/manifest.hpp"
#include "manifest_kernel/pointer.hpp"
#include "manifest_kernel/reconciler.hpp"
#include "manifest_kernel/recovery.hpp"

namespace mk {

struct ManifestView {
    std::uint64_t generation = 0;
    std::uint64_t sequence = 0;
    std::vector<ManifestEntry> entries;
};

struct OpenOptions {
    bool create_if_missing = true;
};

struct CompactionOptions {
    bool catch_up_concurrent_writes = true;
};

struct CompactionResult {
    std::uint64_t old_generation = 0;
    std::uint64_t new_generation = 0;
    std::size_t live_entries = 0;
    std::uint64_t old_manifest_bytes = 0;
    std::uint64_t new_manifest_bytes = 0;
    std::uint64_t delta_frames_copied = 0;
    std::size_t obsolete_manifests_removed = 0;
    std::uintmax_t obsolete_bytes_reclaimed = 0;
    std::filesystem::path new_manifest_path;
    std::filesystem::path primary_pointer_path;
    std::filesystem::path backup_pointer_path;
};

struct ManifestGcReport {
    std::size_t removed_manifests = 0;
    std::size_t removed_temporary_metadata = 0;
    std::uintmax_t reclaimed_bytes = 0;
};

class ManifestManager {
public:
    static std::unique_ptr<ManifestManager> open(const std::filesystem::path& root,
                                                 const OpenOptions& options = {});

    ManifestView view() const;
    std::uint64_t generation() const;
    std::uint64_t sequence() const;
    std::filesystem::path active_manifest_path() const;
    PointerRecord active_pointer_record() const;

    void add_file(ManifestEntry entry);
    bool remove_file(std::uint64_t file_id, std::string_view name = {});

    CompactionResult compact(const CompactionOptions& options = {});
    ReconcileReport reconcile_orphans(const ReconcileOptions& options = {}) const;

    ManifestGcReport garbage_collect_manifests(std::uint64_t keep_newest_generations = 2);
    std::size_t cleanup_temporary_metadata();

private:
    ManifestManager() = default;

    static std::unique_ptr<ManifestManager> initialize_empty(const std::filesystem::path& root);
    static fsutil::AtomicWriteFaults manifest_write_faults();
    static fsutil::AtomicWriteFaults primary_pointer_faults();
    static fsutil::AtomicWriteFaults backup_pointer_faults();
    PointerRecord make_pointer_record(const ManifestState& state,
                                       const std::string& role,
                                       std::uint32_t slot,
                                       const std::filesystem::path& manifest_path,
                                       const Bytes& base_manifest_bytes) const;
    bool has_manifest_or_pointer() const;

    std::filesystem::path root_;
    PointerStore pointers_{std::filesystem::path{}};

    mutable std::shared_mutex state_mutex_;
    std::mutex compaction_mutex_;
    ManifestState state_;
    std::filesystem::path active_manifest_path_;
    PointerRecord active_pointer_;
};

}  // namespace mk

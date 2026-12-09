#pragma once

#include "ps/types.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ps {

struct SnapshotData {
    Seq anchor_sequence = 0;
    std::uint64_t anchor_wal_segment = 0;
    std::uint64_t anchor_wal_offset = 0;
    std::vector<Entry> entries;
};

struct LoadedSnapshot {
    SnapshotData data;
    std::filesystem::path path;
    std::string filename;
};

struct SnapshotLoadResult {
    std::optional<LoadedSnapshot> best;
    std::uint64_t candidates = 0;
    std::uint64_t invalid_removed = 0;
};

struct WrittenSnapshot {
    std::filesystem::path path;
    std::string filename;
    std::uint64_t bytes = 0;
};

struct ManifestRecord {
    std::string snapshot_filename;
    Seq anchor_sequence = 0;
    std::uint64_t anchor_wal_segment = 0;
    std::uint64_t anchor_wal_offset = 0;
    std::uint64_t entry_count = 0;
};

class SnapshotStore {
public:
    SnapshotStore(std::filesystem::path directory, Config config);

    WrittenSnapshot write_snapshot(const SnapshotData& data);
    void publish_manifest(const SnapshotData& data, const std::string& snapshot_filename);
    std::optional<ManifestRecord> load_manifest() const;

    SnapshotLoadResult load_best_and_repair();
    std::uint64_t cleanup_temporary_files();
    std::uint64_t remove_old_snapshots(const std::string& keep_filename);

    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return directory_; }

    static std::string snapshot_filename(Seq anchor_sequence);

private:
    std::filesystem::path directory_;
    std::filesystem::path temporary_directory_;
    Config config_;
};

} // namespace ps

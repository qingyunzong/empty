#include "ps/snapshot.hpp"

#include "ps/crc32.hpp"
#include "ps/file_io.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>

namespace ps {

namespace {

constexpr std::array<char, 8> kSnapshotMagic = {'P', 'S', 'C', 'S', 'N', 'A', 'P', '1'};
constexpr std::array<char, 8> kManifestMagic = {'P', 'S', 'C', 'M', 'A', 'N', 'F', '1'};
constexpr std::uint16_t kSnapshotVersion = 1;
constexpr std::uint16_t kManifestVersion = 1;
constexpr std::size_t kSnapshotHeaderSize = 64;
constexpr std::size_t kManifestHeaderSize = 56;
constexpr std::size_t kEntryHeaderSize = 24;

void write_u16_le(std::uint8_t* output, std::uint16_t value) {
    output[0] = static_cast<std::uint8_t>(value & 0xFFU);
    output[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
}

void write_u32_le(std::uint8_t* output, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        output[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFU);
    }
}

void write_u64_le(std::uint8_t* output, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        output[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFU);
    }
}

std::uint16_t read_u16_le(const std::uint8_t* input) {
    return static_cast<std::uint16_t>(input[0]) |
           (static_cast<std::uint16_t>(input[1]) << 8);
}

std::uint32_t read_u32_le(const std::uint8_t* input) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(input[i]) << (8 * i);
    }
    return value;
}

std::uint64_t read_u64_le(const std::uint8_t* input) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(input[i]) << (8 * i);
    }
    return value;
}

std::vector<std::uint8_t> read_all_bytes(const std::filesystem::path& path) {
    File file = File::open_read(path);
    const std::uint64_t size = file.size();
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!bytes.empty()) {
        file.read_exact(bytes);
    }
    return bytes;
}

bool is_snapshot_filename(const std::string& filename) {
    constexpr std::string_view prefix = "snapshot-";
    constexpr std::string_view suffix = ".snap";
    return filename.size() >= prefix.size() + suffix.size() &&
           filename.compare(0, prefix.size(), prefix) == 0 &&
           filename.compare(filename.size() - suffix.size(), suffix.size(), suffix) == 0;
}

} // namespace

std::string SnapshotStore::snapshot_filename(Seq anchor_sequence) {
    std::string digits = std::to_string(anchor_sequence);
    std::string name = "snapshot-";
    if (digits.size() < 20) {
        name.append(20 - digits.size(), '0');
    }
    name += digits;
    name += ".snap";
    return name;
}

SnapshotStore::SnapshotStore(std::filesystem::path directory, Config config)
    : directory_(std::move(directory)),
      temporary_directory_(directory_ / "tmp"),
      config_(std::move(config)) {
    ensure_directory(directory_);
    ensure_directory(temporary_directory_);
}

WrittenSnapshot SnapshotStore::write_snapshot(const SnapshotData& data) {
    const std::string filename = snapshot_filename(data.anchor_sequence);
    const std::filesystem::path final_path = directory_ / filename;
    const std::filesystem::path temporary_path = temporary_directory_ / (filename + ".tmp");

    std::uint8_t header[kSnapshotHeaderSize]{};
    std::copy(kSnapshotMagic.begin(), kSnapshotMagic.end(), header);
    write_u16_le(header + 8, kSnapshotVersion);
    write_u16_le(header + 10, static_cast<std::uint16_t>(kSnapshotHeaderSize));
    write_u32_le(header + 12, 0);
    write_u64_le(header + 16, data.anchor_sequence);
    write_u64_le(header + 24, data.anchor_wal_segment);
    write_u64_le(header + 32, data.anchor_wal_offset);
    write_u64_le(header + 40, static_cast<std::uint64_t>(data.entries.size()));
    write_u64_le(header + 48, 0);
    write_u32_le(header + 56, Crc32::checksum(std::span<const std::uint8_t>(header, 56)));
    write_u32_le(header + 60, 0);

    Crc32 overall_crc;
    overall_crc.update(header, kSnapshotHeaderSize);
    std::uint64_t written_bytes = kSnapshotHeaderSize;

    {
        File temporary = File::open_write_create(temporary_path);
        temporary.write_all(std::span<const std::uint8_t>(header, kSnapshotHeaderSize));

        for (const Entry& entry : data.entries) {
            std::uint8_t entry_header[kEntryHeaderSize]{};
            write_u64_le(entry_header + 0, entry.key);
            write_u64_le(entry_header + 8, entry.version_seq);
            write_u32_le(entry_header + 16, static_cast<std::uint32_t>(entry.value.size()));
            write_u32_le(entry_header + 20, 0);

            overall_crc.update(entry_header, kEntryHeaderSize);
            temporary.write_all(std::span<const std::uint8_t>(entry_header, kEntryHeaderSize));
            written_bytes += kEntryHeaderSize;

            if (entry.value.size() > config_.max_value_size) {
                throw PsError("snapshot value exceeds configured maximum");
            }
            overall_crc.update(reinterpret_cast<const std::uint8_t*>(entry.value.data()),
                               entry.value.size());
            temporary.write_all(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(entry.value.data()), entry.value.size()));
            written_bytes += entry.value.size();
        }

        if (config_.faults.checkpoint_stage) {
            config_.faults.checkpoint_stage(CheckpointStage::SnapshotEntriesWritten);
        }

        std::uint8_t trailer[sizeof(std::uint32_t)];
        write_u32_le(trailer, overall_crc.finalize());
        temporary.write_all(trailer);
        written_bytes += sizeof(trailer);

        if (config_.artifact_fsync) {
            temporary.fsync();
        }
        temporary.close();
    }

    if (config_.faults.checkpoint_stage) {
        config_.faults.checkpoint_stage(CheckpointStage::SnapshotTempSynced);
    }

    rename_atomic(temporary_path, final_path);
    if (config_.artifact_fsync) {
        fsync_directory(directory_);
    }

    if (config_.faults.checkpoint_stage) {
        config_.faults.checkpoint_stage(CheckpointStage::SnapshotRenamed);
    }

    return WrittenSnapshot{final_path, filename, written_bytes};
}

void SnapshotStore::publish_manifest(const SnapshotData& data, const std::string& snapshot_filename) {
    const std::filesystem::path manifest_path = directory_ / "manifest";
    const std::filesystem::path temporary_path = directory_ / "manifest.tmp";
    const auto name_bytes = reinterpret_cast<const std::uint8_t*>(snapshot_filename.data());

    std::uint8_t header[kManifestHeaderSize]{};
    std::copy(kManifestMagic.begin(), kManifestMagic.end(), header);
    write_u16_le(header + 8, kManifestVersion);
    write_u16_le(header + 10, static_cast<std::uint16_t>(kManifestHeaderSize));
    write_u32_le(header + 12, 0);
    write_u64_le(header + 16, data.anchor_sequence);
    write_u64_le(header + 24, data.anchor_wal_segment);
    write_u64_le(header + 32, data.anchor_wal_offset);
    write_u64_le(header + 40, static_cast<std::uint64_t>(data.entries.size()));
    write_u32_le(header + 48, static_cast<std::uint32_t>(snapshot_filename.size()));
    write_u32_le(header + 52, Crc32::checksum(std::span<const std::uint8_t>(header, 52)));

    Crc32 overall_crc;
    overall_crc.update(header, kManifestHeaderSize);
    overall_crc.update(name_bytes, snapshot_filename.size());

    std::vector<std::uint8_t> body;
    body.reserve(kManifestHeaderSize + snapshot_filename.size() + sizeof(std::uint32_t));
    body.insert(body.end(), header, header + kManifestHeaderSize);
    body.insert(body.end(), name_bytes, name_bytes + snapshot_filename.size());
    std::uint8_t trailer[sizeof(std::uint32_t)];
    write_u32_le(trailer, overall_crc.finalize());
    body.insert(body.end(), trailer, trailer + sizeof(trailer));

    {
        File temporary = File::open_write_create(temporary_path);
        temporary.write_all(body);
        if (config_.artifact_fsync) {
            temporary.fsync();
        }
        temporary.close();
    }

    if (config_.faults.checkpoint_stage) {
        config_.faults.checkpoint_stage(CheckpointStage::ManifestTempWritten);
    }

    rename_atomic(temporary_path, manifest_path);
    if (config_.artifact_fsync) {
        fsync_directory(directory_);
    }

    if (config_.faults.checkpoint_stage) {
        config_.faults.checkpoint_stage(CheckpointStage::ManifestRenamed);
    }
}

std::optional<ManifestRecord> SnapshotStore::load_manifest() const {
    const std::filesystem::path manifest_path = directory_ / "manifest";
    if (!std::filesystem::exists(manifest_path)) {
        return std::nullopt;
    }

    const std::vector<std::uint8_t> bytes = read_all_bytes(manifest_path);
    if (bytes.size() < kManifestHeaderSize + sizeof(std::uint32_t)) {
        return std::nullopt;
    }

    const std::uint8_t* header = bytes.data();
    if (std::memcmp(header, kManifestMagic.data(), kManifestMagic.size()) != 0 ||
        read_u16_le(header + 8) != kManifestVersion ||
        read_u16_le(header + 10) != kManifestHeaderSize) {
        return std::nullopt;
    }
    if (read_u32_le(header + 52) != Crc32::checksum(std::span<const std::uint8_t>(header, 52))) {
        return std::nullopt;
    }

    const std::uint32_t name_length = read_u32_le(header + 48);
    const std::uint64_t expected_size =
        kManifestHeaderSize + static_cast<std::uint64_t>(name_length) + sizeof(std::uint32_t);
    if (expected_size != bytes.size()) {
        return std::nullopt;
    }

    const std::uint32_t stored_crc = read_u32_le(bytes.data() + bytes.size() - sizeof(std::uint32_t));
    const std::uint32_t actual_crc = Crc32::checksum(
        std::span<const std::uint8_t>(bytes.data(), bytes.size() - sizeof(std::uint32_t)));
    if (stored_crc != actual_crc) {
        return std::nullopt;
    }

    ManifestRecord record;
    record.anchor_sequence = read_u64_le(header + 16);
    record.anchor_wal_segment = read_u64_le(header + 24);
    record.anchor_wal_offset = read_u64_le(header + 32);
    record.entry_count = read_u64_le(header + 40);
    record.snapshot_filename.assign(
        reinterpret_cast<const char*>(bytes.data() + kManifestHeaderSize), name_length);
    return record;
}

namespace {

LoadedSnapshot load_snapshot_file(const std::filesystem::path& path, std::uint32_t max_value_size) {
    const std::vector<std::uint8_t> bytes = read_all_bytes(path);
    if (bytes.size() < kSnapshotHeaderSize + sizeof(std::uint32_t)) {
        throw CorruptionError("snapshot is too short: " + path.string());
    }

    const std::uint8_t* header = bytes.data();
    if (std::memcmp(header, kSnapshotMagic.data(), kSnapshotMagic.size()) != 0 ||
        read_u16_le(header + 8) != kSnapshotVersion ||
        read_u16_le(header + 10) != kSnapshotHeaderSize) {
        throw CorruptionError("invalid snapshot header: " + path.string());
    }
    if (read_u32_le(header + 56) != Crc32::checksum(std::span<const std::uint8_t>(header, 56))) {
        throw CorruptionError("snapshot header CRC mismatch: " + path.string());
    }

    const std::uint32_t stored_crc =
        read_u32_le(bytes.data() + bytes.size() - sizeof(std::uint32_t));
    const std::uint32_t actual_crc = Crc32::checksum(
        std::span<const std::uint8_t>(bytes.data(), bytes.size() - sizeof(std::uint32_t)));
    if (stored_crc != actual_crc) {
        throw CorruptionError("snapshot body CRC mismatch: " + path.string());
    }

    LoadedSnapshot loaded;
    loaded.path = path;
    loaded.filename = path.filename().string();
    loaded.data.anchor_sequence = read_u64_le(header + 16);
    loaded.data.anchor_wal_segment = read_u64_le(header + 24);
    loaded.data.anchor_wal_offset = read_u64_le(header + 32);
    const std::uint64_t declared_entries = read_u64_le(header + 40);

    std::size_t position = kSnapshotHeaderSize;
    const std::size_t payload_end = bytes.size() - sizeof(std::uint32_t);
    while (position < payload_end) {
        if (payload_end - position < kEntryHeaderSize) {
            throw CorruptionError("truncated snapshot entry header");
        }
        const std::uint8_t* entry_header = bytes.data() + position;
        Entry entry;
        entry.key = read_u64_le(entry_header + 0);
        entry.version_seq = read_u64_le(entry_header + 8);
        const std::uint32_t value_size = read_u32_le(entry_header + 16);
        if (value_size > max_value_size ||
            position + kEntryHeaderSize + value_size > payload_end) {
            throw CorruptionError("invalid snapshot entry size");
        }
        position += kEntryHeaderSize;
        entry.value.assign(reinterpret_cast<const char*>(bytes.data() + position), value_size);
        position += value_size;
        loaded.data.entries.push_back(std::move(entry));
    }

    if (position != payload_end || loaded.data.entries.size() != declared_entries) {
        throw CorruptionError("snapshot entry count or trailing bytes mismatch");
    }
    return loaded;
}

} // namespace

SnapshotLoadResult SnapshotStore::load_best_and_repair() {
    SnapshotLoadResult result;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory_, error)) {
        if (error || !entry.is_regular_file()) {
            continue;
        }
        const std::string filename = entry.path().filename().string();
        if (!is_snapshot_filename(filename)) {
            continue;
        }
        ++result.candidates;
        try {
            LoadedSnapshot candidate = load_snapshot_file(entry.path(), config_.max_value_size);
            if (!result.best.has_value() ||
                candidate.data.anchor_sequence > result.best->data.anchor_sequence) {
                result.best = std::move(candidate);
            }
        } catch (const PsError&) {
            remove_path_if_exists(entry.path());
            ++result.invalid_removed;
        }
    }
    return result;
}

std::uint64_t SnapshotStore::cleanup_temporary_files() {
    std::uint64_t removed = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(temporary_directory_, error)) {
        if (error || !entry.is_regular_file()) {
            continue;
        }
        remove_path_if_exists(entry.path());
        ++removed;
    }

    for (const auto& entry : std::filesystem::directory_iterator(directory_, error)) {
        if (error || !entry.is_regular_file()) {
            continue;
        }
        const std::string filename = entry.path().filename().string();
        if (filename.size() >= 4 && filename.compare(filename.size() - 4, 4, ".tmp") == 0) {
            remove_path_if_exists(entry.path());
            ++removed;
        }
    }

    if (removed > 0) {
        fsync_directory(directory_);
        fsync_directory(temporary_directory_);
    }
    return removed;
}

std::uint64_t SnapshotStore::remove_old_snapshots(const std::string& keep_filename) {
    std::uint64_t removed = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory_, error)) {
        if (error || !entry.is_regular_file()) {
            continue;
        }
        const std::string filename = entry.path().filename().string();
        if (is_snapshot_filename(filename) && filename != keep_filename) {
            remove_path_if_exists(entry.path());
            ++removed;
        }
    }
    if (removed > 0) {
        fsync_directory(directory_);
    }
    return removed;
}

} // namespace ps

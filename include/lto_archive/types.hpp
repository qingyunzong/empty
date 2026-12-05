#ifndef LTO_ARCHIVE_TYPES_HPP
#define LTO_ARCHIVE_TYPES_HPP

#include "lto_archive/wire.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace lto_archive {

struct Extent {
    std::uint64_t file_offset = 0;
    std::uint64_t start_block = 0;
    std::uint32_t byte_offset = 0;
    std::uint64_t byte_count = 0;
};

struct FileEntry {
    std::uint64_t file_id = 0;
    std::string name;
    std::uint64_t size = 0;
    std::uint64_t created_generation = 0;
    std::uint64_t updated_generation = 0;
    std::vector<Extent> extents;
};

struct IndexRecord {
    std::uint16_t format_version = kWireFormatVersion;
    std::uint64_t generation = 0;
    std::uint64_t self_pointer = 0;
    std::uint64_t backpointer = 0;
    std::vector<FileEntry> files;
};

struct FileInfo {
    std::uint64_t file_id = 0;
    std::string name;
    std::uint64_t size = 0;
    std::uint64_t updated_generation = 0;
    std::uint64_t extent_count = 0;
};

struct ReclaimReport {
    std::uint64_t generation = 0;
    std::uint64_t total_data_bytes = 0;
    std::uint64_t live_data_bytes = 0;
    std::uint64_t dead_data_bytes = 0;
    std::uint64_t extent_count = 0;
    std::uint64_t dead_extent_count = 0;

    double dead_ratio() const noexcept {
        if (total_data_bytes == 0) {
            return 0.0;
        }
        return static_cast<double>(dead_data_bytes) / static_cast<double>(total_data_bytes);
    }

    double live_ratio() const noexcept {
        if (total_data_bytes == 0) {
            return 0.0;
        }
        return static_cast<double>(live_data_bytes) / static_cast<double>(total_data_bytes);
    }
};

struct MountReport {
    std::uint64_t latest_generation = 0;
    std::uint64_t index_generation = 0;
    std::uint64_t scanned_index_blocks = 0;
    std::uint64_t truncated_blocks = 0;
    bool index_recovered = false;
    bool orphan_truncated = false;
    std::vector<std::uint64_t> generations;
};

} // namespace lto_archive

#endif

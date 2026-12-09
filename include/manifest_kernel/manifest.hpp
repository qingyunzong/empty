#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "manifest_kernel/binary.hpp"

namespace mk {

inline constexpr char kManifestMagic[8] = {'M', 'K', '_', 'M', 'A', 'N', 'I', 'F'};
inline constexpr std::uint32_t kManifestFormatVersion = 1;
inline constexpr std::uint32_t kManifestHeaderSize = 64;

enum class FrameType : std::uint32_t {
    Snapshot = 1,
    AddEntry = 2,
    RemoveEntry = 3,
};

struct ManifestEntry {
    std::uint64_t file_id = 0;
    std::string name;
    std::uint64_t size = 0;
    std::uint64_t checksum = 0;
    std::uint32_t level = 0;
    std::uint32_t flags = 0;

    bool operator==(const ManifestEntry& other) const {
        return file_id == other.file_id && name == other.name && size == other.size &&
               checksum == other.checksum && level == other.level && flags == other.flags;
    }
};

struct ManifestState {
    std::uint64_t generation = 0;
    std::uint64_t sequence = 0;
    std::vector<ManifestEntry> entries;
    std::unordered_map<std::uint64_t, std::size_t> index_by_id;

    void upsert(ManifestEntry entry);
    bool remove(std::uint64_t file_id, std::string_view name = {});
    const ManifestEntry* find(std::uint64_t file_id) const;
    std::vector<ManifestEntry> sorted_entries() const;
    std::size_t size() const noexcept { return entries.size(); }
    bool empty() const noexcept { return entries.empty(); }
};

struct ManifestHeaderInfo {
    std::uint64_t generation = 0;
    std::uint64_t sequence = 0;
    std::uint32_t frame_count = 0;
};

class ManifestCodec {
public:
    static Bytes encode_compact(const ManifestState& state);
    static Bytes encode_add(const ManifestEntry& entry, std::uint64_t sequence);
    static Bytes encode_remove(std::uint64_t file_id,
                               std::string_view name,
                               std::uint64_t sequence);

    struct DecodeResult {
        ManifestState state;
        std::uint64_t frame_count = 0;
        bool complete = true;
        bool truncated_tail = false;
    };

    static DecodeResult decode(std::span<const std::uint8_t> bytes);
    static std::optional<ManifestHeaderInfo> peek_header(std::span<const std::uint8_t> bytes);
    static std::vector<Bytes> extract_raw_frames_after(std::span<const std::uint8_t> bytes,
                                                      std::uint64_t after_sequence);
    static bool is_manifest_file_name(std::string_view file_name,
                                       std::uint64_t* generation = nullptr);
};

std::string manifest_file_name(std::uint64_t generation);

}  // namespace mk

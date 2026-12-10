#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ubifs {

inline constexpr std::uint32_t kNodeMagic = 0x06101831U;
inline constexpr std::uint32_t kUbiEcMagic = 0x55424923U;   // "UBI#"
inline constexpr std::uint32_t kUbiVidMagic = 0x55424921U;  // "UBI!"
inline constexpr std::uint32_t kInvalidLnum = 0xFFFFFFFFU;
inline constexpr std::uint32_t kInvalidOffset = 0xFFFFFFFFU;
inline constexpr std::uint32_t kBlockSize = 4096U;
inline constexpr std::uint32_t kMaxNameLen = 255U;
inline constexpr std::uint32_t kMaxNodeType = 13U;

enum class ErrorCode : std::uint32_t {
    io,
    truncated,
    bad_magic,
    bad_version,
    bad_crc,
    bad_length,
    bad_type,
    bad_geometry,
    offset_out_of_range,
    bad_ec_header,
    bad_vid_header,
    duplicate_mapping,
    missing_volume,
    bad_superblock,
    bad_master,
    missing_master,
    bad_lpt,
    missing_lpt,
    bad_key,
    key_order,
    bad_branch,
    branch_cycle,
    self_reference,
    bad_leaf_key,
    bad_data_length,
    bad_compression,
    incomplete_node,
    resource_limit,
};

enum class Severity : std::uint8_t { warning, error };

struct Diagnostic {
    Severity severity = Severity::error;
    ErrorCode code = ErrorCode::io;
    std::uint64_t physical_offset = 0;
    std::uint32_t lnum = kInvalidLnum;
    std::uint32_t node_offset = kInvalidOffset;
    std::string detail;
};

struct Geometry {
    std::uint32_t peb_size = 0;
    std::uint32_t leb_size = 0;
    std::uint32_t vid_hdr_offset = 64;
    std::uint32_t data_offset = 0;
    std::uint32_t min_io_size = 8;
};

enum class ImageFormat : std::uint8_t { auto_detect, ubi, ubifs };

struct Options {
    ImageFormat format = ImageFormat::auto_detect;
    bool strict = true;
    bool require_both_masters = true;
    bool verify_static_data_crc = true;
    bool scan_unreferenced_nodes = true;
    bool retain_nodes = false;
    std::uint32_t volume_id = kInvalidLnum;
    std::uint32_t max_errors = 128;
    std::uint32_t max_nodes = 8U * 1024U * 1024U;
    std::uint32_t max_tree_depth = 32;
};

struct UbiEcInfo {
    std::uint32_t version = 0;
    std::uint64_t erase_counter = 0;
    std::uint32_t vid_hdr_offset = 0;
    std::uint32_t data_offset = 0;
    std::uint32_t image_seq = 0;
};

struct UbiVidInfo {
    std::uint8_t version = 0;
    std::uint8_t volume_type = 0;
    bool copy_flag = false;
    std::uint8_t compat = 0;
    std::uint32_t volume_id = 0;
    std::uint32_t lnum = 0;
    std::uint32_t data_size = 0;
    std::uint32_t used_ebs = 0;
    std::uint32_t data_crc = 0;
    std::uint64_t sqnum = 0;
    std::uint64_t physical_offset = 0;
};

struct Superblock {
    std::uint8_t key_hash = 0;
    std::uint8_t key_format = 0;
    std::uint32_t flags = 0;
    std::uint32_t min_io_size = 0;
    std::uint32_t leb_size = 0;
    std::uint32_t leb_count = 0;
    std::uint32_t max_leb_count = 0;
    std::uint64_t max_bud_bytes = 0;
    std::uint32_t log_lebs = 0;
    std::uint32_t lpt_lebs = 0;
    std::uint32_t orph_lebs = 0;
    std::uint32_t jhead_count = 0;
    std::uint32_t fanout = 0;
    std::uint32_t lsave_count = 0;
    std::uint32_t format_version = 0;
    std::uint16_t default_compression = 0;
    std::uint32_t root_uid = 0;
    std::uint32_t root_gid = 0;
    std::uint64_t root_size = 0;
    std::uint32_t time_granularity = 0;
};

struct Master {
    bool present = false;
    bool valid = false;
    std::uint64_t commit_number = 0;
    std::uint64_t highest_inum = 0;
    std::uint32_t flags = 0;
    std::uint32_t lpt_lnum = kInvalidLnum;
    std::uint32_t lpt_offset = kInvalidOffset;
    std::uint32_t index_head_lnum = kInvalidLnum;
    std::uint32_t index_head_offset = kInvalidOffset;
    std::uint32_t ltab_lnum = kInvalidLnum;
    std::uint32_t ltab_offset = kInvalidOffset;
    std::uint32_t lsave_lnum = kInvalidLnum;
    std::uint32_t lsave_offset = kInvalidOffset;
    std::uint32_t lscan_lnum = kInvalidLnum;
    std::uint32_t empty_lebs = 0;
    std::uint32_t taken_empty_lebs = 0;
    std::uint32_t index_lebs = 0;
    std::uint32_t total_free = 0;
    std::uint64_t total_dirty = 0;
    std::uint64_t total_used = 0;
    std::uint64_t total_dead = 0;
    std::uint64_t total_dark = 0;
};

struct NodeInfo {
    std::uint32_t lnum = kInvalidLnum;
    std::uint32_t offset = kInvalidOffset;
    std::uint32_t length = 0;
    std::uint8_t type = 0;
    std::uint64_t sqnum = 0;
    std::uint8_t key[16] = {};
};

struct LptInfo {
    bool present = false;
    bool valid = false;
    std::uint32_t node_size = 512;
    std::uint32_t nodes_checked = 0;
    std::uint32_t lprops_nodes = 0;
    std::uint32_t ltab_nodes = 0;
};

struct Stats {
    std::uint64_t bytes_read = 0;
    std::uint64_t pebs = 0;
    std::uint64_t mapped_lebs = 0;
    std::uint64_t nodes_checked = 0;
    std::uint64_t nodes_skipped = 0;
    std::uint64_t index_nodes = 0;
    std::uint64_t leaf_nodes = 0;
    std::uint64_t data_nodes = 0;
    std::uint64_t crc_bytes = 0;
    std::uint64_t warnings = 0;
};

struct Report {
    bool valid() const noexcept {
        for (const auto &d : diagnostics) {
            if (d.severity == Severity::error) {
                return false;
            }
        }
        return true;
    }

    bool has_errors() const noexcept { return !valid(); }

    std::vector<Diagnostic> diagnostics;
    Geometry geometry;
    Superblock superblock;
    Master masters[2];
    LptInfo lpt;
    std::uint32_t volume_id = kInvalidLnum;
    Stats stats;
    std::vector<NodeInfo> nodes;
};

class Source {
public:
    virtual ~Source() = default;
    virtual std::uint64_t size() const noexcept = 0;
    virtual bool read(std::uint64_t offset, std::uint32_t length, void *destination) const = 0;

    // Sources backed by stable memory may expose a zero-copy view.
    virtual std::span<const std::byte> mapped_view() const noexcept { return {}; }
};

class MemorySource final : public Source {
public:
    explicit MemorySource(std::span<const std::byte> bytes) noexcept : bytes_(bytes) {}
    std::uint64_t size() const noexcept override { return bytes_.size(); }
    bool read(std::uint64_t offset, std::uint32_t length, void *destination) const override;
    std::span<const std::byte> mapped_view() const noexcept override { return bytes_; }

private:
    std::span<const std::byte> bytes_;
};

class FileSource final : public Source {
public:
    explicit FileSource(std::string_view path);
    ~FileSource() override;
    FileSource(const FileSource &) = delete;
    FileSource &operator=(const FileSource &) = delete;
    FileSource(FileSource &&) noexcept;
    FileSource &operator=(FileSource &&) noexcept;

    bool is_open() const noexcept;
    std::uint64_t size() const noexcept override;
    bool read(std::uint64_t offset, std::uint32_t length, void *destination) const override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

std::uint32_t crc32_ubi(std::uint32_t seed, const void *data, std::size_t length) noexcept;
std::string_view to_string(ErrorCode code) noexcept;
Report validate(Source &source, const Geometry &geometry = {}, const Options &options = {});

} // namespace ubifs

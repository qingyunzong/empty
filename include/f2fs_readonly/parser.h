#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "f2fs_readonly/reader.h"

namespace f2fsro {

constexpr uint32_t F2FS_SUPER_MAGIC = 0xF2F52010u;
constexpr uint32_t CP_MAGIC = 0x1C141644u;
constexpr uint32_t NULL_ADDR = 0u;
constexpr uint32_t NEW_ADDR = 1u;
constexpr uint32_t COMPR_ADDR = 3u;
constexpr uint32_t NAT_ENTRY_PER_BLOCK = 455u;
constexpr uint32_t SIT_ENTRY_PER_BLOCK = 34u;
constexpr uint32_t NAT_JOURNAL_ENTRIES = 908u;
constexpr uint32_t MIN_USER_NID = 3u;

enum class ErrorCode : int {
    Ok = 0,
    InvalidArgument,
    ReaderError,
    TruncatedImage,
    UnsupportedImage,
    InvalidSuperblock,
    SuperblockMismatch,
    InvalidCheckpointPack,
    CheckpointChecksum,
    NoValidCheckpoint,
    InvalidNat,
    InvalidNid,
    NidLoop,
    InvalidSit,
    OrphanSummary,
    ResourceLimit,
    InternalError,
};

const char* error_message(ErrorCode code) noexcept;

struct ParseError {
    ErrorCode code = ErrorCode::Ok;
    uint64_t offset = 0;
    uint32_t block = 0;
    uint32_t index = 0;
    std::string detail;

    explicit operator bool() const noexcept { return code != ErrorCode::Ok; }
};

struct ImageInfo {
    uint32_t block_size = 0;
    uint32_t blocks_per_segment = 0;
    uint32_t section_count = 0;
    uint32_t segments_per_section = 0;
    uint32_t main_segments = 0;
    uint32_t total_blocks = 0;
    uint32_t cp_payload_blocks = 0;
    uint64_t image_size = 0;
    uint64_t cp_base = 0;
    uint64_t sit_base = 0;
    uint64_t nat_base = 0;
    uint64_t main_base = 0;
    uint32_t selected_checkpoint = 0;
    uint64_t checkpoint_version = 0;
};

struct NatEntry {
    uint32_t nid = 0;
    uint32_t inode_nid = 0;
    uint32_t block_address = NULL_ADDR;
    uint32_t version = 0;
    bool journal_override = false;
};

struct SitEntry {
    uint32_t segment_number = 0;
    uint16_t valid_block_count = 0;
    std::array<uint8_t, 120> valid_bitmap{};
};

struct ParseOptions {
    // Hard budget for parser-owned NAT/SIT/view storage. Scratch blocks and
    // reader-owned storage are not included in this accounting.
    size_t metadata_heap_budget = 16u * 1024u * 1024u;
    bool require_sit_bitmap_consistency = true;
    bool reject_reserved_nat_address = true;
};

struct ParseStats {
    size_t parser_heap_bytes = 0;
    uint64_t block_reads = 0;
    uint64_t nat_journal_overrides = 0;
    uint64_t elapsed_nanoseconds = 0;
};

class Parser {
public:
    Parser() = default;
    ~Parser() = default;

    Parser(const Parser&) = delete;
    Parser& operator=(const Parser&) = delete;
    Parser(Parser&&) noexcept = default;
    Parser& operator=(Parser&&) noexcept = default;

    ErrorCode parse(RandomReader& reader, const ParseOptions& options = {});

    const ParseError& error() const noexcept { return error_; }
    const ImageInfo& image() const noexcept { return image_; }
    const ParseStats& stats() const noexcept { return stats_; }
    std::span<const NatEntry> nat() const noexcept { return nat_entries_; }
    std::span<const SitEntry> sit() const noexcept { return sit_entries_; }

    const NatEntry* find_nat(uint32_t nid) const noexcept;
    const SitEntry* find_sit(uint32_t segment_number) const noexcept;
    void reset() noexcept;

private:
    ParseError error_{};
    ImageInfo image_{};
    ParseStats stats_{};
    std::vector<NatEntry> nat_entries_;
    std::vector<SitEntry> sit_entries_;

    ErrorCode fail(ErrorCode code, uint64_t offset, uint32_t block,
                   uint32_t index, std::string detail);
};

}  // namespace f2fsro

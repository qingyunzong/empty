#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace itss {

inline constexpr std::uint32_t kSignatureItfs = 0x46535449U; // "ITSF" little-endian
inline constexpr std::uint32_t kSignatureItsp = 0x50535449U; // "ITSP"
inline constexpr std::uint32_t kSignaturePmgl = 0x4C474D50U; // "PMGL"
inline constexpr std::uint32_t kSignaturePmgi = 0x49474D50U; // "PMGI"

enum class ErrorCode : std::uint32_t {
    Ok = 0,
    InvalidArgument,
    InputTooLarge,
    TruncatedInput,
    BadMagic,
    UnsupportedVersion,
    InvalidHeaderLength,
    InvalidItsfHeader,
    InvalidHeaderSection,
    HeaderFileSizeMismatch,
    SectionRangeOutOfBounds,
    SectionOverlap,
    DirectoryHeaderTruncated,
    InvalidDirectoryHeader,
    InvalidChunkSize,
    InvalidQuickrefDensity,
    DirectoryLayoutMismatch,
    TooManyBlocks,
    BlockRangeOutOfBounds,
    BadBlockSignature,
    InvalidBlockNumber,
    ListingLinkCycle,
    ListingLinkMismatch,
    ListingChainClosure,
    DirectoryOrderMismatch,
    IndexRootInvalid,
    IndexCycle,
    IndexChildOutOfBounds,
    IndexTreeClosure,
    EncodedIntegerTruncated,
    EncodedIntegerOverflow,
    InvalidUtf8Name,
    NameTooLong,
    EntryRangeOutOfBounds,
    TooManyEntries,
    QuickrefLengthInvalid,
    QuickrefCountMismatch,
    QuickrefOffsetMismatch,
    ResetTableTruncated,
    ResetTableHeaderInvalid,
    ResetTableSizeMismatch,
    ResetTableCountMismatch,
    ResetTableBlockSizeInvalid,
    ResetTableOffsetOverlap,
    ResetTableOffsetOutOfBounds,
    ResetTableContentMismatch,
    ContentObjectOverlap,
    InternalError
};

[[nodiscard]] const char* error_code_name(ErrorCode code) noexcept;

struct Issue {
    ErrorCode code = ErrorCode::Ok;
    std::uint64_t offset = 0;
    std::uint64_t value = 0;
    std::string message;
};

struct DirectoryEntry {
    std::string name;
    std::uint32_t block_number = 0;
    std::uint32_t index_in_block = 0;
    std::uint64_t encoding_offset = 0;

    // PMGL listing fields.
    std::uint64_t section = 0;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;

    // PMGI index field.
    bool is_index = false;
    std::int64_t child_block = -1;
};

struct BlockRecord {
    std::uint32_t number = 0;
    std::uint64_t file_offset = 0;
    std::uint32_t signature = 0;
    bool is_listing = false;
    bool is_index = false;
    std::uint32_t quickref_length = 0;
    std::uint32_t entry_count = 0;
    std::int64_t previous_block = -1;
    std::int64_t next_block = -1;
    std::uint64_t entries_end_offset = 0;
};

struct ResetTableInfo {
    std::string entry_name;
    std::uint64_t directory_entry_offset = 0;
    std::uint64_t table_file_offset = 0;
    std::uint64_t declared_length = 0;

    std::uint32_t version = 0;
    std::uint32_t block_count = 0;
    std::uint32_t entry_size = 0;
    std::uint32_t header_size = 0;
    std::uint64_t uncompressed_length = 0;
    std::uint64_t compressed_length = 0;
    std::uint64_t block_length = 0;

    std::uint64_t content_stream_file_offset = 0;
    std::uint64_t content_stream_length = 0;
    std::vector<std::uint64_t> block_offsets;
};

struct Options {
    std::uint64_t max_input_bytes = 512ULL * 1024ULL * 1024ULL;
    std::uint64_t max_directory_blocks = 100000;
    std::uint64_t max_entries_per_block = 200000;
    std::uint64_t max_total_entries = 2000000;
    std::uint64_t max_name_bytes = 4096;
    std::uint64_t max_reset_blocks = 1000000;
    std::uint32_t max_quickref_density = 16;

    bool verify_quickref = true;
    bool verify_sort_order = true;
    bool verify_reset_tables = true;
    bool verify_content_ranges = true;
    bool strict_header_closure = true;
};

struct Report {
    bool valid = false;
    std::vector<Issue> issues;
    std::vector<DirectoryEntry> entries;
    std::vector<BlockRecord> blocks;
    std::vector<ResetTableInfo> reset_tables;

    std::uint64_t input_size = 0;
    std::uint64_t itsf_header_length = 0;
    std::uint64_t directory_offset = 0;
    std::uint64_t directory_length = 0;
    std::uint64_t content_offset = 0;

    std::uint32_t directory_version = 0;
    std::uint32_t directory_header_length = 0;
    std::uint32_t directory_chunk_size = 0;
    std::uint32_t quickref_density = 0;
    std::uint32_t index_depth = 0;
    std::int64_t root_index_block = -1;
    std::int64_t first_listing_block = -1;
    std::int64_t last_listing_block = -1;
    std::uint32_t directory_block_count = 0;
    std::uint64_t entry_count = 0;

    [[nodiscard]] const Issue* first_issue() const noexcept;
    [[nodiscard]] std::string diagnostic() const;
};

// Verifies an in-memory ITSF/ITSS container. The span is only read and may be
// shared by concurrent calls; the function has no mutable global state.
[[nodiscard]] Report verify(std::span<const std::uint8_t> container,
                           const Options& options = Options{});

// Convenience wrapper for gateway code that already has a file path.
[[nodiscard]] Report verify_file(const std::filesystem::path& path,
                                 const Options& options = Options{});

} // namespace itss

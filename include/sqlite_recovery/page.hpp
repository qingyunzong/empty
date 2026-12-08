#pragma once

#include "sqlite_recovery/diagnostic.hpp"
#include "sqlite_recovery/record.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace sqlite_recovery {

inline constexpr std::uint32_t kMinPageSize = 512;
inline constexpr std::uint32_t kMaxPageSize = 65536;
inline constexpr std::size_t kMaxCacheBytes = 8u * 1024u * 1024u;
inline constexpr std::size_t kDefaultCacheBytes = kMaxCacheBytes;
inline constexpr std::uint64_t kDefaultMaxPayloadBytes = 64u * 1024u * 1024u;
inline constexpr std::uint32_t kDefaultMaxBtreeDepth = 128;
inline constexpr std::uint64_t kDefaultMaxBtreePages = 1u << 30;

enum class PageType : std::uint8_t {
    interior_table = 2,
    interior_index = 5,
    leaf_table = 10,
    leaf_index = 13,
};

[[nodiscard]] constexpr bool is_interior(PageType type) noexcept {
    return type == PageType::interior_table || type == PageType::interior_index;
}

[[nodiscard]] constexpr bool is_table(PageType type) noexcept {
    return type == PageType::interior_table || type == PageType::leaf_table;
}

[[nodiscard]] constexpr bool is_index(PageType type) noexcept {
    return type == PageType::interior_index || type == PageType::leaf_index;
}

struct OpenOptions {
    // The cache is data-only and may never exceed kMaxCacheBytes.
    std::size_t cache_bytes = kDefaultCacheBytes;
    std::uint64_t max_payload_bytes = kDefaultMaxPayloadBytes;
    std::uint32_t max_btree_depth = kDefaultMaxBtreeDepth;
    std::uint64_t max_btree_pages = kDefaultMaxBtreePages;
};

struct DatabaseHeader {
    std::uint32_t page_size = 0;
    std::uint32_t reserved_bytes = 0;
    std::uint32_t usable_size = 0;
    std::uint8_t write_version = 0;
    std::uint8_t read_version = 0;
    std::uint8_t max_payload_fraction = 0;
    std::uint8_t min_payload_fraction = 0;
    std::uint8_t leaf_payload_fraction = 0;
    std::uint32_t change_counter = 0;
    std::uint32_t database_size_pages = 0;
    std::uint32_t freelist_trunk_page = 0;
    std::uint32_t freelist_page_count = 0;
    std::uint32_t schema_cookie = 0;
    std::uint32_t schema_format = 0;
    std::uint32_t default_cache_size = 0;
    std::uint32_t largest_root_page = 0;
    std::uint32_t text_encoding = 0;
    std::uint32_t user_version = 0;
    std::uint32_t incremental_vacuum = 0;
    std::uint32_t application_id = 0;
    std::uint32_t version_valid_for = 0;
    std::uint32_t sqlite_version_number = 0;
};

struct Page {
    std::uint32_t number = 0;
    std::uint32_t size = 0;
    std::vector<std::uint8_t> bytes;
};

class PageRef {
public:
    PageRef() = default;
    explicit PageRef(std::shared_ptr<const Page> page) : page_(std::move(page)) {}

    [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(page_); }
    [[nodiscard]] const Page& page() const { return *page_; }
    [[nodiscard]] std::uint32_t number() const noexcept { return page_ ? page_->number : 0; }
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept {
        return page_ ? std::span<const std::uint8_t>(page_->bytes) : std::span<const std::uint8_t>{};
    }
    [[nodiscard]] const std::uint8_t* data() const noexcept { return bytes().data(); }
    [[nodiscard]] std::size_t size() const noexcept { return bytes().size(); }

private:
    std::shared_ptr<const Page> page_;
};

struct Freeblock {
    std::uint32_t offset = 0;
    std::uint32_t size = 0;
    std::uint32_t next = 0;
};

struct BtreePage {
    PageRef page;
    std::uint32_t header_offset = 0;
    PageType type = PageType::leaf_table;
    std::uint16_t first_freeblock = 0;
    std::uint32_t cell_count = 0;
    std::uint32_t content_start = 0;
    std::uint16_t fragmented_free_bytes = 0;
    std::uint32_t right_child = 0;
    std::vector<std::uint16_t> cell_offsets;
    std::vector<Freeblock> freeblocks;

    [[nodiscard]] bool is_leaf() const noexcept { return !is_interior(type); }
    [[nodiscard]] bool is_table_page() const noexcept { return is_table(type); }
    [[nodiscard]] bool is_index_page() const noexcept { return is_index(type); }
};

struct CellInfo {
    PageRef page;
    std::uint32_t page_number = 0;
    std::uint16_t cell_index = 0;
    PageType page_type = PageType::leaf_table;
    std::uint32_t offset = 0;
    std::uint32_t header_end = 0;
    std::uint32_t end = 0; // end of the on-page portion of this cell

    bool has_left_child = false;
    std::uint32_t left_child = 0;

    bool has_rowid = false;
    std::int64_t rowid = 0;

    std::uint64_t payload_size = 0;
    std::uint32_t local_payload_offset = 0;
    std::uint32_t local_payload_size = 0;
    bool has_overflow = false;
    std::uint32_t first_overflow_page = 0;
};

struct PayloadSegment {
    std::uint32_t page = 0;
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
    bool local = false;
};

struct RecoveredPayload {
    std::vector<std::uint8_t> bytes;
    std::vector<PayloadSegment> segments;
};

struct RecoveredRecord {
    std::uint32_t page = 0;
    std::uint16_t cell_index = 0;
    bool has_rowid = false;
    std::int64_t rowid = 0;
    RecoveredPayload payload;
    Record record;
};

struct ScanStats {
    std::uint64_t pages_visited = 0;
    std::uint64_t bytes_visited = 0;
    std::uint64_t cache_hits = 0;
    std::uint64_t cache_misses = 0;
    std::uint64_t cache_evictions = 0;
    std::uint64_t peak_cache_bytes = 0;
};

struct BtreeStats {
    std::uint64_t pages_visited = 0;
    std::uint64_t interior_pages = 0;
    std::uint64_t leaf_pages = 0;
    std::uint64_t cells_visited = 0;
    std::uint64_t records_recovered = 0;
    std::uint32_t max_depth = 0;
};

} // namespace sqlite_recovery

#ifndef PSDB_INDEX_PAGE_H
#define PSDB_INDEX_PAGE_H

#include <cstdint>

#include "psdb/bytes.h"
#include "psdb/page.h"
#include "psdb/record.h"
#include "psdb/status.h"

namespace psdb {

inline constexpr std::uint32_t kPageNDirSlots = 0;
inline constexpr std::uint32_t kPageHeapTop = 2;
inline constexpr std::uint32_t kPageNHeap = 4;
inline constexpr std::uint32_t kPageFree = 6;
inline constexpr std::uint32_t kPageGarbage = 8;
inline constexpr std::uint32_t kPageLastInsert = 10;
inline constexpr std::uint32_t kPageDirection = 12;
inline constexpr std::uint32_t kPageNDirection = 14;
inline constexpr std::uint32_t kPageNRecs = 16;
inline constexpr std::uint32_t kPageMaxTrxId = 18;
inline constexpr std::uint32_t kPageLevel = 26;
inline constexpr std::uint32_t kPageIndexId = 28;
inline constexpr std::uint32_t kBtrSegLeaf = 36;
inline constexpr std::uint32_t kBtrSegTop = 46;

struct IndexHeader {
  std::uint16_t n_dir_slots = 0;
  std::uint16_t heap_top = 0;
  std::uint16_t n_heap = 0;
  std::uint16_t n_heap_records = 0;
  std::uint16_t free_offset = 0;
  std::uint16_t garbage = 0;
  std::uint16_t last_insert = 0;
  std::uint16_t direction = 0;
  std::uint16_t n_direction = 0;
  std::uint16_t n_recs = 0;
  std::uint64_t max_trx_id = 0;
  std::uint16_t level = 0;
  std::uint64_t index_id = 0;
  bool compact = false;
  std::uint16_t infimum = 0;
  std::uint16_t supremum = 0;
  std::uint32_t heap_data_end = 0;
};

struct DirectoryInfo {
  std::uint16_t slots = 0;
  std::uint32_t first_record = 0;
  std::uint32_t last_record = 0;
  std::uint32_t start_offset = 0;
  std::uint32_t record_bytes = 0;  // n_dir_slots * 2
};

struct RecordChainInfo {
  std::uint32_t steps = 0;
  std::uint32_t user_records = 0;
  std::uint32_t first_user = 0;
  std::uint32_t last_user = 0;
  bool acyclic = false;
  bool terminated_at_supremum = false;
};

struct IndexPageReport {
  IndexHeader header{};
  DirectoryInfo directory{};
  RecordChainInfo chain{};
  std::uint32_t owned_sum = 0;
  std::uint16_t matched_slots = 0;
};

[[nodiscard]] Status parse_index_header(ByteView page,
                                        IndexHeader& out) noexcept;

/**
 * Verify that page-directory entries are strictly increasing in key order,
 * start at infimum and converge on supremum.
 */
[[nodiscard]] Status validate_page_directory(ByteView page,
                                             const IndexHeader& header,
                                             DirectoryInfo& out) noexcept;

/**
 * Walk the singly linked record chain from infimum.  Every signed relative
 * pointer is bounds checked; any revisit is reported as a cycle before the
 * traversal can loop.
 */
[[nodiscard]] Status validate_record_chain(ByteView page,
                                           const IndexHeader& header,
                                           RecordChainInfo& out) noexcept;

/**
 * Full structural validation: compact header, page directory monotonicity,
 * acyclic record chain, slot reachability and n_owned convergence.
 */
[[nodiscard]] Status validate_index_page(ByteView page,
                                         IndexPageReport& out) noexcept;

[[nodiscard]] Status page_directory_slot_value(ByteView page,
                                               std::uint16_t slot_index,
                                               std::uint16_t& out) noexcept;

}  // namespace psdb

#endif  // PSDB_INDEX_PAGE_H

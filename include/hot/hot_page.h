#pragma once

#include <cstddef>
#include <cstdint>

namespace hot {

using TransactionId = std::uint32_t;
using OffsetNumber = std::uint16_t;

constexpr std::size_t kPageSize = 8192;
constexpr OffsetNumber kInvalidOffset = 0;

// Line pointer (ItemId) states, mirroring PostgreSQL's lp_flags.
enum LinePointerFlags : std::uint8_t {
  LP_UNUSED = 0,   // slot free for reuse
  LP_NORMAL = 1,   // points to a live tuple
  LP_REDIRECT = 2, // points to another OffsetNumber (HOT chain root after prune)
  LP_DEAD = 3,     // whole HOT chain dead, index entries may still point here
};

// Tuple infomask bits.
constexpr std::uint16_t kHeapHotUpdated = 0x0001; // old version: next version is a HOT update
constexpr std::uint16_t kHeapOnlyTuple = 0x0002;  // new version: not referenced by any index

struct ItemIdData {
  std::uint16_t lp_off;  // byte offset of tuple, or target OffsetNumber for LP_REDIRECT
  std::uint16_t lp_len;  // tuple length in bytes (header + payload); 0 if none
  std::uint8_t lp_flags;
  std::uint8_t lp_reserved;
};
static_assert(sizeof(ItemIdData) == 6, "ItemIdData layout changed");

struct PageHeaderData {
  std::uint64_t pd_lsn;    // reserved for WAL LSN
  std::uint16_t pd_lower;  // offset to end of line pointer array
  std::uint16_t pd_upper;  // offset to start of tuple space
  std::uint16_t pd_maxoff; // number of allocated line pointer slots
  std::uint16_t pd_flags;
};
static_assert(sizeof(PageHeaderData) == 16, "PageHeaderData layout changed");

struct TupleHeader {
  TransactionId xmin;     // inserting transaction
  TransactionId xmax;     // deleting/updating transaction, 0 if alive
  OffsetNumber ctid_off;  // OffsetNumber of next version on this page; == own offset if latest
  std::uint16_t infomask;
};
static_assert(sizeof(TupleHeader) == 12, "TupleHeader layout changed");

// Simplified snapshot: every xid < xmax is considered committed; xids in
// [xmin, xmax) were still in progress when the snapshot was taken.
struct Snapshot {
  TransactionId xmin;
  TransactionId xmax;
};

enum class UpdateStatus : std::uint8_t {
  kHot,             // in-page HOT update, no index entry needed
  kCrossPageNeeded, // no room on page (or indexed column changed): caller must relocate
  kNotFound,        // root offset invalid or chain broken
};

enum class ReadStatus : std::uint8_t {
  kVisible,     // a version visible to the snapshot was found
  kInvisible,   // chain intact but no version visible to this snapshot
  kDeadRoot,    // root is LP_DEAD: index entry still points here, tuple gone
  kChainBroken, // redirect/ctid link points at an invalid or unexpected slot
  kNotFound,    // root offset invalid or LP_UNUSED
};

struct ReadResult {
  ReadStatus status = ReadStatus::kNotFound;
  const TupleHeader* header = nullptr;
  const std::uint8_t* payload = nullptr;
  std::uint16_t payload_len = 0;
  OffsetNumber offset = kInvalidOffset; // OffsetNumber of the visible version
};

struct PruneReport {
  std::uint32_t chains_scanned = 0;
  std::uint32_t redirects_created = 0;      // roots rewritten to LP_REDIRECT
  std::uint32_t dead_roots = 0;             // roots marked LP_DEAD
  std::uint32_t line_pointers_recycled = 0; // slots returned to LP_UNUSED
  std::uint32_t bytes_reclaimed = 0;        // free space gained by compaction
};

// A fixed-size 8 KiB slotted page with HOT update chains, snapshot reads,
// pruning and fragmentation repair. Not thread-safe for writers; concurrent
// readers (GetVisible) on a stable page are safe.
class HotPage {
 public:
  static void Init(std::uint8_t* page); // page must point to kPageSize bytes
  explicit HotPage(std::uint8_t* page) : page_(page) {}

  // Insert a new tuple as its own chain root. Returns its OffsetNumber or
  // kInvalidOffset if the page is full.
  OffsetNumber Insert(const void* payload, std::uint16_t len, TransactionId xmin);

  // Update the latest version of the chain rooted at (or reachable from)
  // `off`. On a HOT update the old version gets kHeapHotUpdated and the new
  // version kHeapOnlyTuple; `new_off` receives the new version's offset.
  // Falls back to kCrossPageNeeded when indexed columns changed or the page
  // has no room; the old version's xmax is set and its ctid is invalidated
  // (the caller performs the cross-page insert).
  UpdateStatus Update(OffsetNumber off, const void* payload, std::uint16_t len,
                      TransactionId xid, bool indexed_columns_changed,
                      OffsetNumber* new_off);

  // Mark the chain head as deleted by xid.
  bool Delete(OffsetNumber off, TransactionId xid);

  // Index-driven read: resolve LP_REDIRECT (one hop), then walk the HOT
  // chain and return the unique version visible to `snap`.
  ReadResult GetVisible(OffsetNumber root_off, const Snapshot& snap) const;

  // heap_page_prune: given the cluster-wide oldest active snapshot horizon,
  // redirect roots past dead chain prefixes, recycle dead intermediate line
  // pointers, mark fully-dead roots LP_DEAD, and compact the page without
  // changing any live OffsetNumber.
  PruneReport Prune(TransactionId oldest_xmin);

  // VACUUM step: release LP_DEAD roots once index entries are gone.
  std::uint32_t RemoveDeadRoots();

  std::uint16_t free_space() const;
  OffsetNumber max_offset() const;

  // Introspection (VACUUM, debugging, tests).
  const ItemIdData* ItemId(OffsetNumber off) const;
  ItemIdData* ItemId(OffsetNumber off);
  const TupleHeader* TupleAt(const ItemIdData* id) const;
  TupleHeader* TupleAt(const ItemIdData* id);

 private:
  OffsetNumber AllocLinePointer();
  bool AllocTupleSpace(std::uint16_t payload_len, std::uint16_t* off_out);
  OffsetNumber ChainHead(OffsetNumber off) const;
  void Compact();

  std::uint8_t* page_;
};

} // namespace hot

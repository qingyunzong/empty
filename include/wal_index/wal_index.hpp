#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace walindex {

inline constexpr uint32_t kWalIndexFormatVersion = 3007000u;
inline constexpr uint32_t kSegmentFrameCount = 4096u;
inline constexpr uint32_t kHashSlotCount = 8192u;
inline constexpr uint32_t kReadMarkSlotCount = 5u;
inline constexpr uint32_t kReaderSlotBase = 1u;
inline constexpr uint32_t kHashMultiplier = 383u;
inline constexpr size_t kHeaderCopySize = 48;
inline constexpr size_t kHeaderCopyCount = 2;
inline constexpr size_t kReadMarkOffset = 2 * kHeaderCopySize;
inline constexpr size_t kReadMarkBytes = kReadMarkSlotCount * sizeof(uint32_t);
inline constexpr size_t kLockOffset = kReadMarkOffset + kReadMarkBytes;
inline constexpr size_t kIndexOffset = 128;
inline constexpr size_t kPageAlignment = 4096;

struct WalIndexHdr {
  uint32_t version;
  uint32_t reserved;
  uint32_t iChange;
  uint8_t isInit;
  uint8_t bigEndCksum;
  uint16_t pageSize;
  uint32_t mxFrame;
  uint32_t nPage;
  uint32_t aFrameCksum[2];
  uint32_t aSalt[2];
  uint32_t aCksum[2];
};

static_assert(sizeof(WalIndexHdr) == kHeaderCopySize,
              "WalIndexHdr must be exactly 48 bytes");
static_assert(offsetof(WalIndexHdr, version) == 0);
static_assert(offsetof(WalIndexHdr, iChange) == 8);
static_assert(offsetof(WalIndexHdr, isInit) == 12);
static_assert(offsetof(WalIndexHdr, bigEndCksum) == 13);
static_assert(offsetof(WalIndexHdr, pageSize) == 14);
static_assert(offsetof(WalIndexHdr, mxFrame) == 16);
static_assert(offsetof(WalIndexHdr, nPage) == 20);
static_assert(offsetof(WalIndexHdr, aFrameCksum) == 24);
static_assert(offsetof(WalIndexHdr, aSalt) == 32);
static_assert(offsetof(WalIndexHdr, aCksum) == 40);

struct WalIndexSegment {
  uint32_t aPgno[kSegmentFrameCount];
  uint16_t aHash[kHashSlotCount];
};

static_assert(sizeof(WalIndexSegment) == 32768,
              "each WAL-index segment must be 32 KiB");

struct WalLockArea {
  uint32_t writer;
  uint32_t checkpoint;
  uint32_t checkpointFrame;
};

static_assert(sizeof(WalLockArea) == 12);
static_assert(kLockOffset + sizeof(WalLockArea) <= kIndexOffset);

struct WalIndexOptions {
  uint32_t version = kWalIndexFormatVersion;
  uint32_t pageSize = 4096;
  uint32_t salt0 = 0x57414c31u;
  uint32_t salt1 = 0x57494458u;
  uint8_t bigEndianChecksum = 0;
};

struct FrameSpec {
  uint32_t pgno = 0;
  uint32_t databasePages = 0;
  std::vector<uint8_t> page;
};

enum class WalIndexStatus {
  Ok,
  InvalidArgument,
  CorruptHeader,
  HeaderCopiesDiffer,
  BadHeaderChecksum,
  UnsupportedVersion,
  InvalidPageSize,
  CorruptSegment,
  SegmentFull,
  ReaderSlotsFull,
  ReaderActive,
  LockBusy,
  NotFound,
};

const char* walIndexStatusName(WalIndexStatus status);

class WalIndex;

class ReaderLease {
 public:
  ReaderLease() = default;
  ~ReaderLease();
  ReaderLease(ReaderLease&& other) noexcept;
  ReaderLease& operator=(ReaderLease&& other) noexcept;
  ReaderLease(const ReaderLease&) = delete;
  ReaderLease& operator=(const ReaderLease&) = delete;

  bool valid() const noexcept { return active_; }
  uint32_t slot() const noexcept { return slot_; }
  uint32_t readMark() const noexcept { return read_mark_; }
  WalIndexStatus find(uint32_t pgno, uint32_t* frame) const;
  void release() noexcept;

 private:
  friend class WalIndex;

  WalIndex* index_ = nullptr;
  uint32_t slot_ = 0;
  uint32_t read_mark_ = 0;
  bool active_ = false;
};

class WalIndex {
 public:
  WalIndex(void* memory,
           size_t memory_bytes,
           const WalIndexOptions& options = WalIndexOptions{},
           bool initialize = true);
  ~WalIndex();
  WalIndex(const WalIndex&) = delete;
  WalIndex& operator=(const WalIndex&) = delete;

  static constexpr size_t requiredBytes(uint32_t segment_count) {
    return kIndexOffset +
           static_cast<size_t>(segment_count) * sizeof(WalIndexSegment);
  }

  static constexpr size_t pageAlignedBytes(uint32_t segment_count) {
    const size_t raw = requiredBytes(segment_count);
    return (raw + kPageAlignment - 1) & ~(kPageAlignment - 1);
  }

  uint32_t capacitySegments() const noexcept { return segment_capacity_; }
  uint32_t capacityFrames() const noexcept {
    return segment_capacity_ * kSegmentFrameCount;
  }

  WalIndexStatus validateHeader() const;
  WalIndexStatus repairHeader();
  WalIndexStatus reset(uint32_t salt0, uint32_t salt1);
  WalIndexStatus restart(uint32_t salt0, uint32_t salt1);
  WalIndexStatus rebuildFromFrames(const std::vector<FrameSpec>& frames,
                                   uint32_t salt0,
                                   uint32_t salt1);
  WalIndexStatus appendFrame(uint32_t pgno,
                             const void* page_data = nullptr,
                             size_t page_bytes = 0,
                             uint32_t database_pages = 0,
                             uint32_t* frame_out = nullptr);

  WalIndexStatus beginSnapshot(ReaderLease& lease);
  WalIndexStatus findFrame(uint32_t read_mark,
                           uint32_t pgno,
                           uint32_t* frame) const;

  WalIndexStatus getHeader(WalIndexHdr& header) const;
  uint32_t readMark(uint32_t slot) const;
  WalIndexStatus checkpointLimit(uint32_t* limit) const;
  uint32_t checkpointWatermark() const;
  WalIndexStatus advanceCheckpoint(uint32_t desired_frame,
                                    uint32_t* actual_frame = nullptr);

  WalIndexStatus acquireWriter();
  WalIndexStatus releaseWriter();
  WalIndexStatus acquireCheckpoint();
  WalIndexStatus releaseCheckpoint();
  void releaseSlot(uint32_t slot);

  uint8_t* memory() noexcept { return base_; }
  const uint8_t* memory() const noexcept { return base_; }
  size_t memoryBytes() const noexcept { return bytes_; }
  uint32_t* readMarks() noexcept {
    return reinterpret_cast<uint32_t*>(base_ + kReadMarkOffset);
  }
  const uint32_t* readMarks() const noexcept {
    return reinterpret_cast<const uint32_t*>(base_ + kReadMarkOffset);
  }
  WalLockArea* lockArea() noexcept {
    return reinterpret_cast<WalLockArea*>(base_ + kLockOffset);
  }
  const WalLockArea* lockArea() const noexcept {
    return reinterpret_cast<const WalLockArea*>(base_ + kLockOffset);
  }
  WalIndexSegment* segment(uint32_t segment_index) noexcept;
  const WalIndexSegment* segment(uint32_t segment_index) const noexcept;

 private:
  struct ChecksumPair {
    uint32_t first = 0;
    uint32_t second = 0;
  };

  mutable std::mutex mutex_;
  uint8_t* base_;
  size_t bytes_;
  uint32_t segment_capacity_;
  WalIndexOptions options_;
  std::array<uint32_t, kReadMarkSlotCount> lease_refs_{};

  static uint16_t encodePageSize(uint32_t page_size);
  static uint32_t decodePageSize(uint16_t stored_page_size);
  static uint32_t hashPgno(uint32_t pgno) noexcept;
  static uint32_t byteswap32(uint32_t value) noexcept;
  static ChecksumPair checksumBytes(const void* data,
                                    size_t length,
                                    ChecksumPair initial,
                                    bool swap_words);

  WalIndexSegment* segmentLocked(uint32_t segment_index) noexcept;
  uint32_t* readMarksLocked() noexcept;
  const uint32_t* readMarksLocked() const noexcept;
  WalLockArea* lockAreaLocked() noexcept;
  const WalLockArea* lockAreaLocked() const noexcept;
  WalIndexStatus validateHeaderLocked() const;
  WalIndexStatus loadValidHeaderLocked(WalIndexHdr& header) const;
  bool headerChecksumValidLocked(const WalIndexHdr& header) const;
  bool headerStructurallyValidLocked(const WalIndexHdr& header) const;
  void writeHeaderCopiesLocked(const WalIndexHdr& header);
  WalIndexStatus resetLocked(uint32_t salt0, uint32_t salt1);
  WalIndexStatus appendFrameLocked(uint32_t pgno,
                                   const void* page_data,
                                   size_t page_bytes,
                                   uint32_t database_pages,
                                   uint32_t* frame_out);
  WalIndexStatus checkpointLimitLocked(const WalIndexHdr& header,
                                       uint32_t* limit) const;
};

}  // namespace walindex

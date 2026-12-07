#include "wal_index/wal_index.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace walindex {

namespace {

uint32_t loadU32(const uint8_t* pointer) {
  uint32_t value = 0;
  std::memcpy(&value, pointer, sizeof(value));
  return value;
}

}  // namespace

const char* walIndexStatusName(WalIndexStatus status) {
  switch (status) {
    case WalIndexStatus::Ok:
      return "Ok";
    case WalIndexStatus::InvalidArgument:
      return "InvalidArgument";
    case WalIndexStatus::CorruptHeader:
      return "CorruptHeader";
    case WalIndexStatus::HeaderCopiesDiffer:
      return "HeaderCopiesDiffer";
    case WalIndexStatus::BadHeaderChecksum:
      return "BadHeaderChecksum";
    case WalIndexStatus::UnsupportedVersion:
      return "UnsupportedVersion";
    case WalIndexStatus::InvalidPageSize:
      return "InvalidPageSize";
    case WalIndexStatus::CorruptSegment:
      return "CorruptSegment";
    case WalIndexStatus::SegmentFull:
      return "SegmentFull";
    case WalIndexStatus::ReaderSlotsFull:
      return "ReaderSlotsFull";
    case WalIndexStatus::ReaderActive:
      return "ReaderActive";
    case WalIndexStatus::LockBusy:
      return "LockBusy";
    case WalIndexStatus::NotFound:
      return "NotFound";
  }
  return "Unknown";
}

uint16_t WalIndex::encodePageSize(uint32_t page_size) {
  switch (page_size) {
    case 512:
    case 1024:
    case 2048:
    case 4096:
    case 8192:
    case 16384:
    case 32768:
      return static_cast<uint16_t>(page_size);
    case 65536:
      return 1;
    default:
      return 0;
  }
}

uint32_t WalIndex::decodePageSize(uint16_t stored_page_size) {
  if (stored_page_size == 1) {
    return 65536;
  }
  switch (stored_page_size) {
    case 512:
    case 1024:
    case 2048:
    case 4096:
    case 8192:
    case 16384:
    case 32768:
      return stored_page_size;
    default:
      return 0;
  }
}

uint32_t WalIndex::byteswap32(uint32_t value) noexcept {
  return ((value & 0x000000ffu) << 24) | ((value & 0x0000ff00u) << 8) |
         ((value & 0x00ff0000u) >> 8) | ((value & 0xff000000u) >> 24);
}

uint32_t WalIndex::hashPgno(uint32_t pgno) noexcept {
  return (pgno * kHashMultiplier) & (kHashSlotCount - 1u);
}

WalIndex::ChecksumPair WalIndex::checksumBytes(const void* data,
                                                size_t length,
                                                ChecksumPair initial,
                                                bool swap_words) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  uint32_t first = initial.first;
  uint32_t second = initial.second;

  const size_t pair_count = length / (2 * sizeof(uint32_t));
  for (size_t pair = 0; pair < pair_count; ++pair) {
    const uint8_t* words = bytes + pair * 8;
    uint32_t left = loadU32(words);
    uint32_t right = loadU32(words + 4);
    if (swap_words) {
      left = byteswap32(left);
      right = byteswap32(right);
    }
    first += left + second;
    second += right + first;
  }
  return {first, second};
}

WalIndex::WalIndex(void* memory,
                   size_t memory_bytes,
                   const WalIndexOptions& options,
                   bool initialize)
    : base_(static_cast<uint8_t*>(memory)),
      bytes_(memory_bytes),
      segment_capacity_(0),
      options_(options) {
  if (memory == nullptr) {
    throw std::invalid_argument("WalIndex memory must not be null");
  }
  if (memory_bytes < requiredBytes(1)) {
    throw std::invalid_argument("WalIndex memory is too small for one segment");
  }
  if (reinterpret_cast<uintptr_t>(memory) % alignof(WalIndexHdr) != 0) {
    throw std::invalid_argument("WalIndex memory must be at least 4-byte aligned");
  }
  if (initialize && encodePageSize(options_.pageSize) == 0) {
    throw std::invalid_argument("WalIndex page size is not supported");
  }

  segment_capacity_ =
      static_cast<uint32_t>((memory_bytes - kIndexOffset) / sizeof(WalIndexSegment));
  if (segment_capacity_ == 0) {
    throw std::invalid_argument("WalIndex memory has no index segment");
  }

  if (initialize) {
    std::memset(base_, 0, bytes_);
    WalIndexHdr header{};
    header.version = options_.version;
    header.reserved = 0;
    header.iChange = 1;
    header.isInit = 1;
    header.bigEndCksum = options_.bigEndianChecksum;
    header.pageSize = encodePageSize(options_.pageSize);
    header.mxFrame = 0;
    header.nPage = 0;
    header.aFrameCksum[0] = 0;
    header.aFrameCksum[1] = 0;
    header.aSalt[0] = options_.salt0;
    header.aSalt[1] = options_.salt1;
    writeHeaderCopiesLocked(header);
  }
}

WalIndex::~WalIndex() = default;

WalIndexSegment* WalIndex::segmentLocked(uint32_t segment_index) noexcept {
  if (segment_index >= segment_capacity_) {
    return nullptr;
  }
  return reinterpret_cast<WalIndexSegment*>(
      base_ + kIndexOffset + static_cast<size_t>(segment_index) * sizeof(WalIndexSegment));
}

uint32_t* WalIndex::readMarksLocked() noexcept {
  return reinterpret_cast<uint32_t*>(base_ + kReadMarkOffset);
}

WalLockArea* WalIndex::lockAreaLocked() noexcept {
  return reinterpret_cast<WalLockArea*>(base_ + kLockOffset);
}

const uint32_t* WalIndex::readMarksLocked() const noexcept {
  return reinterpret_cast<const uint32_t*>(base_ + kReadMarkOffset);
}

const WalLockArea* WalIndex::lockAreaLocked() const noexcept {
  return reinterpret_cast<const WalLockArea*>(base_ + kLockOffset);
}

WalIndexSegment* WalIndex::segment(uint32_t segment_index) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return segmentLocked(segment_index);
}

const WalIndexSegment* WalIndex::segment(uint32_t segment_index) const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  if (segment_index >= segment_capacity_) {
    return nullptr;
  }
  return reinterpret_cast<const WalIndexSegment*>(
      base_ + kIndexOffset + static_cast<size_t>(segment_index) * sizeof(WalIndexSegment));
}

bool WalIndex::headerChecksumValidLocked(const WalIndexHdr& header) const {
  const ChecksumPair expected = checksumBytes(
      &header, offsetof(WalIndexHdr, aCksum), {0, 0}, header.bigEndCksum != 0);
  return expected.first == header.aCksum[0] &&
         expected.second == header.aCksum[1];
}

bool WalIndex::headerStructurallyValidLocked(const WalIndexHdr& header) const {
  return header.version == kWalIndexFormatVersion && header.reserved == 0 &&
         header.isInit == 1 && header.bigEndCksum <= 1 &&
         decodePageSize(header.pageSize) != 0 &&
         static_cast<uint64_t>(header.mxFrame) <= capacityFrames();
}

WalIndexStatus WalIndex::validateHeaderLocked() const {
  WalIndexHdr first{};
  WalIndexHdr second{};
  std::memcpy(&first, base_, sizeof(first));
  std::memcpy(&second, base_ + sizeof(WalIndexHdr), sizeof(second));

  if (!headerChecksumValidLocked(first) || !headerChecksumValidLocked(second)) {
    return WalIndexStatus::BadHeaderChecksum;
  }
  if (std::memcmp(base_, base_ + sizeof(WalIndexHdr), sizeof(WalIndexHdr)) != 0) {
    return WalIndexStatus::HeaderCopiesDiffer;
  }
  if (!headerStructurallyValidLocked(first)) {
    return WalIndexStatus::CorruptHeader;
  }
  if (first.version != kWalIndexFormatVersion) {
    return WalIndexStatus::UnsupportedVersion;
  }
  if (decodePageSize(first.pageSize) == 0) {
    return WalIndexStatus::InvalidPageSize;
  }
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::validateHeader() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return validateHeaderLocked();
}

WalIndexStatus WalIndex::loadValidHeaderLocked(WalIndexHdr& header) const {
  const WalIndexStatus status = validateHeaderLocked();
  if (status != WalIndexStatus::Ok) {
    return status;
  }
  std::memcpy(&header, base_, sizeof(header));
  return WalIndexStatus::Ok;
}

void WalIndex::writeHeaderCopiesLocked(const WalIndexHdr& header) {
  WalIndexHdr published = header;
  const ChecksumPair checksum =
      checksumBytes(&published, offsetof(WalIndexHdr, aCksum), {0, 0},
                    published.bigEndCksum != 0);
  published.aCksum[0] = checksum.first;
  published.aCksum[1] = checksum.second;

  std::memcpy(base_, &published, sizeof(published));
  std::memcpy(base_ + sizeof(WalIndexHdr), &published, sizeof(published));
}

WalIndexStatus WalIndex::repairHeader() {
  std::lock_guard<std::mutex> lock(mutex_);
  WalIndexHdr first{};
  WalIndexHdr second{};
  std::memcpy(&first, base_, sizeof(first));
  std::memcpy(&second, base_ + sizeof(WalIndexHdr), sizeof(second));

  const bool first_valid = headerChecksumValidLocked(first);
  const bool second_valid = headerChecksumValidLocked(second);
  if (!first_valid && !second_valid) {
    return WalIndexStatus::CorruptHeader;
  }

  WalIndexHdr chosen{};
  if (first_valid && second_valid) {
    if (std::memcmp(base_, base_ + sizeof(WalIndexHdr), sizeof(WalIndexHdr)) == 0) {
      chosen = first;
    } else {
      const bool first_newer =
          first.iChange != second.iChange
              ? first.iChange > second.iChange
              : first.mxFrame > second.mxFrame;
      chosen = first_newer ? first : second;
    }
  } else {
    chosen = first_valid ? first : second;
  }

  if (!headerStructurallyValidLocked(chosen)) {
    return WalIndexStatus::CorruptHeader;
  }
  writeHeaderCopiesLocked(chosen);
  return validateHeaderLocked();
}

WalIndexStatus WalIndex::getHeader(WalIndexHdr& header) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return loadValidHeaderLocked(header);
}

uint32_t WalIndex::readMark(uint32_t slot) const {
  if (slot >= kReadMarkSlotCount) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  return readMarksLocked()[slot];
}

WalIndexStatus WalIndex::checkpointLimitLocked(const WalIndexHdr& header,
                                               uint32_t* limit) const {
  if (limit == nullptr) {
    return WalIndexStatus::InvalidArgument;
  }
  uint32_t safe_limit = header.mxFrame;
  const uint32_t* marks = readMarksLocked();
  for (uint32_t slot = kReaderSlotBase; slot < kReadMarkSlotCount; ++slot) {
    if (marks[slot] != 0) {
      safe_limit = std::min(safe_limit, marks[slot]);
    }
  }
  *limit = safe_limit;
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::checkpointLimit(uint32_t* limit) const {
  std::lock_guard<std::mutex> lock(mutex_);
  WalIndexHdr header{};
  const WalIndexStatus status = loadValidHeaderLocked(header);
  if (status != WalIndexStatus::Ok) {
    return status;
  }
  return checkpointLimitLocked(header, limit);
}

uint32_t WalIndex::checkpointWatermark() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return lockAreaLocked()->checkpointFrame;
}

WalIndexStatus WalIndex::advanceCheckpoint(uint32_t desired_frame,
                                           uint32_t* actual_frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  WalIndexHdr header{};
  WalIndexStatus status = loadValidHeaderLocked(header);
  if (status != WalIndexStatus::Ok) {
    return status;
  }

  uint32_t safe_limit = 0;
  status = checkpointLimitLocked(header, &safe_limit);
  if (status != WalIndexStatus::Ok) {
    return status;
  }

  WalLockArea* locks = lockAreaLocked();
  uint32_t target = std::min(desired_frame, safe_limit);
  target = std::max(target, locks->checkpointFrame);
  locks->checkpointFrame = target;
  if (actual_frame != nullptr) {
    *actual_frame = target;
  }
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::acquireWriter() {
  std::lock_guard<std::mutex> lock(mutex_);
  WalLockArea* locks = lockAreaLocked();
  if (locks->writer != 0) {
    return WalIndexStatus::LockBusy;
  }
  locks->writer = 1;
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::releaseWriter() {
  std::lock_guard<std::mutex> lock(mutex_);
  lockAreaLocked()->writer = 0;
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::acquireCheckpoint() {
  std::lock_guard<std::mutex> lock(mutex_);
  WalLockArea* locks = lockAreaLocked();
  if (locks->checkpoint != 0) {
    return WalIndexStatus::LockBusy;
  }
  locks->checkpoint = 1;
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::releaseCheckpoint() {
  std::lock_guard<std::mutex> lock(mutex_);
  lockAreaLocked()->checkpoint = 0;
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::resetLocked(uint32_t salt0, uint32_t salt1) {
  std::memset(base_ + kIndexOffset, 0, bytes_ - kIndexOffset);
  std::memset(readMarksLocked(), 0, kReadMarkBytes);
  std::memset(lockAreaLocked(), 0, sizeof(WalLockArea));
  lease_refs_.fill(0);

  WalIndexHdr header{};
  WalIndexHdr current{};
  if (loadValidHeaderLocked(current) == WalIndexStatus::Ok) {
    header = current;
  } else {
    header.version = options_.version;
    header.reserved = 0;
    header.isInit = 1;
    header.bigEndCksum = options_.bigEndianChecksum;
    header.pageSize = encodePageSize(options_.pageSize);
  }

  header.iChange += 1;
  header.mxFrame = 0;
  header.nPage = 0;
  header.aSalt[0] = salt0;
  header.aSalt[1] = salt1;
  header.aFrameCksum[0] = 0;
  header.aFrameCksum[1] = 0;
  writeHeaderCopiesLocked(header);
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::reset(uint32_t salt0, uint32_t salt1) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (uint32_t slot = kReaderSlotBase; slot < kReadMarkSlotCount; ++slot) {
    if (lease_refs_[slot] != 0) {
      return WalIndexStatus::ReaderActive;
    }
  }
  return resetLocked(salt0, salt1);
}

WalIndexStatus WalIndex::restart(uint32_t salt0, uint32_t salt1) {
  return reset(salt0, salt1);
}

WalIndexStatus WalIndex::rebuildFromFrames(const std::vector<FrameSpec>& frames,
                                           uint32_t salt0,
                                           uint32_t salt1) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (frames.size() > capacityFrames()) {
    return WalIndexStatus::SegmentFull;
  }
  for (uint32_t slot = kReaderSlotBase; slot < kReadMarkSlotCount; ++slot) {
    if (lease_refs_[slot] != 0) {
      return WalIndexStatus::ReaderActive;
    }
  }

  WalIndexStatus status = resetLocked(salt0, salt1);
  if (status != WalIndexStatus::Ok) {
    return status;
  }
  for (const FrameSpec& frame : frames) {
    const void* page_data = frame.page.empty() ? nullptr : frame.page.data();
    status = appendFrameLocked(frame.pgno, page_data, frame.page.size(),
                               frame.databasePages, nullptr);
    if (status != WalIndexStatus::Ok) {
      return status;
    }
  }
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::appendFrame(uint32_t pgno,
                                     const void* page_data,
                                     size_t page_bytes,
                                     uint32_t database_pages,
                                     uint32_t* frame_out) {
  std::lock_guard<std::mutex> lock(mutex_);
  return appendFrameLocked(pgno, page_data, page_bytes, database_pages, frame_out);
}

WalIndexStatus WalIndex::appendFrameLocked(uint32_t pgno,
                                           const void* page_data,
                                           size_t page_bytes,
                                           uint32_t database_pages,
                                           uint32_t* frame_out) {
  WalIndexHdr header{};
  WalIndexStatus status = loadValidHeaderLocked(header);
  if (status != WalIndexStatus::Ok) {
    return status;
  }
  if (pgno == 0) {
    return WalIndexStatus::InvalidArgument;
  }
  if (page_bytes != 0 && page_bytes % (2 * sizeof(uint32_t)) != 0) {
    return WalIndexStatus::InvalidArgument;
  }
  if (header.mxFrame == std::numeric_limits<uint32_t>::max() ||
      static_cast<uint64_t>(header.mxFrame) + 1 > capacityFrames()) {
    return WalIndexStatus::SegmentFull;
  }

  const uint32_t new_frame = header.mxFrame + 1;
  const uint32_t segment_index = (new_frame - 1) / kSegmentFrameCount;
  const uint32_t local_frame = (new_frame - 1) % kSegmentFrameCount + 1;
  WalIndexSegment* segment = segmentLocked(segment_index);
  if (segment == nullptr) {
    return WalIndexStatus::SegmentFull;
  }

  const uint32_t home = hashPgno(pgno);
  int hash_slot = -1;
  for (uint32_t probe = 0; probe < kHashSlotCount; ++probe) {
    const uint32_t slot = (home + probe) & (kHashSlotCount - 1u);
    if (segment->aHash[slot] == 0) {
      hash_slot = static_cast<int>(slot);
      break;
    }
  }
  if (hash_slot < 0) {
    return WalIndexStatus::CorruptSegment;
  }

  segment->aPgno[local_frame - 1] = pgno;
  segment->aHash[static_cast<size_t>(hash_slot)] =
      static_cast<uint16_t>(local_frame);

  uint32_t metadata[4] = {pgno, database_pages, header.aSalt[0], header.aSalt[1]};
  ChecksumPair frame_checksum{header.aFrameCksum[0], header.aFrameCksum[1]};
  frame_checksum = checksumBytes(metadata, sizeof(metadata), frame_checksum,
                                 header.bigEndCksum != 0);
  if (page_data != nullptr && page_bytes != 0) {
    frame_checksum = checksumBytes(page_data, page_bytes, frame_checksum,
                                   header.bigEndCksum != 0);
  }

  header.aFrameCksum[0] = frame_checksum.first;
  header.aFrameCksum[1] = frame_checksum.second;
  header.mxFrame = new_frame;
  header.nPage = std::max(header.nPage, database_pages);
  header.iChange += 1;
  writeHeaderCopiesLocked(header);

  if (frame_out != nullptr) {
    *frame_out = new_frame;
  }
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::beginSnapshot(ReaderLease& lease) {
  std::lock_guard<std::mutex> lock(mutex_);
  WalIndexHdr header{};
  WalIndexStatus status = loadValidHeaderLocked(header);
  if (status != WalIndexStatus::Ok) {
    return status;
  }
  if (lease.active_) {
    return WalIndexStatus::InvalidArgument;
  }

  uint32_t* marks = readMarksLocked();
  marks[0] = 0;
  const uint32_t snapshot_mark = header.mxFrame;
  uint32_t chosen_slot = 0;

  for (uint32_t slot = kReaderSlotBase; slot < kReadMarkSlotCount; ++slot) {
    if (marks[slot] == snapshot_mark) {
      chosen_slot = slot;
      break;
    }
  }
  if (chosen_slot == 0) {
    for (uint32_t slot = kReaderSlotBase; slot < kReadMarkSlotCount; ++slot) {
      if (marks[slot] == 0) {
        chosen_slot = slot;
        break;
      }
    }
  }
  if (chosen_slot == 0) {
    return WalIndexStatus::ReaderSlotsFull;
  }

  marks[chosen_slot] = snapshot_mark;
  ++lease_refs_[chosen_slot];
  lease.index_ = this;
  lease.slot_ = chosen_slot;
  lease.read_mark_ = snapshot_mark;
  lease.active_ = true;
  return WalIndexStatus::Ok;
}

WalIndexStatus WalIndex::findFrame(uint32_t read_mark,
                                   uint32_t pgno,
                                   uint32_t* frame) const {
  if (frame == nullptr) {
    return WalIndexStatus::InvalidArgument;
  }
  *frame = 0;
  if (read_mark == 0 || pgno == 0) {
    return WalIndexStatus::NotFound;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  WalIndexHdr header{};
  WalIndexStatus status = loadValidHeaderLocked(header);
  if (status != WalIndexStatus::Ok) {
    return status;
  }

  const uint32_t limit = std::min(read_mark, header.mxFrame);
  if (limit == 0) {
    return WalIndexStatus::NotFound;
  }
  const uint32_t boundary_segment = (limit - 1) / kSegmentFrameCount;
  if (boundary_segment >= segment_capacity_) {
    return WalIndexStatus::CorruptHeader;
  }

  uint32_t best_frame = 0;
  const uint32_t hash_mask = kHashSlotCount - 1u;
  const uint32_t home = hashPgno(pgno);

  for (int64_t segment_index = static_cast<int64_t>(boundary_segment);
       segment_index >= 0; --segment_index) {
    const auto* segment = reinterpret_cast<const WalIndexSegment*>(
        base_ + kIndexOffset +
        static_cast<size_t>(segment_index) * sizeof(WalIndexSegment));
    const uint32_t segment_start =
        static_cast<uint32_t>(segment_index) * kSegmentFrameCount;
    const uint32_t local_limit =
        static_cast<uint32_t>(segment_index) == boundary_segment
            ? limit - segment_start
            : kSegmentFrameCount;

    for (uint32_t probe = 0; probe < kHashSlotCount; ++probe) {
      const uint32_t hash_slot = (home + probe) & hash_mask;
      const uint16_t encoded_frame = segment->aHash[hash_slot];
      if (encoded_frame == 0) {
        break;
      }
      const uint32_t local_frame = encoded_frame;
      if (local_frame > kSegmentFrameCount) {
        return WalIndexStatus::CorruptSegment;
      }
      if (local_frame > local_limit) {
        continue;
      }
      if (segment->aPgno[local_frame - 1] == pgno) {
        const uint32_t global_frame = segment_start + local_frame;
        if (global_frame <= limit && global_frame > best_frame) {
          best_frame = global_frame;
        }
      }
    }

    if (best_frame != 0) {
      *frame = best_frame;
      return WalIndexStatus::Ok;
    }
  }
  return WalIndexStatus::NotFound;
}

void WalIndex::releaseSlot(uint32_t slot) {
  if (slot >= kReadMarkSlotCount || slot == 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (lease_refs_[slot] > 0) {
    --lease_refs_[slot];
  }
  if (lease_refs_[slot] == 0) {
    readMarksLocked()[slot] = 0;
  }
}

ReaderLease::~ReaderLease() {
  release();
}

ReaderLease::ReaderLease(ReaderLease&& other) noexcept {
  *this = std::move(other);
}

ReaderLease& ReaderLease::operator=(ReaderLease&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  release();
  index_ = other.index_;
  slot_ = other.slot_;
  read_mark_ = other.read_mark_;
  active_ = other.active_;
  other.index_ = nullptr;
  other.slot_ = 0;
  other.read_mark_ = 0;
  other.active_ = false;
  return *this;
}

WalIndexStatus ReaderLease::find(uint32_t pgno, uint32_t* frame) const {
  if (!active_ || index_ == nullptr) {
    return WalIndexStatus::InvalidArgument;
  }
  return index_->findFrame(read_mark_, pgno, frame);
}

void ReaderLease::release() noexcept {
  if (active_ && index_ != nullptr) {
    index_->releaseSlot(slot_);
  }
  active_ = false;
  index_ = nullptr;
  slot_ = 0;
  read_mark_ = 0;
}

}  // namespace walindex

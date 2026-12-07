#include "wal_index/wal_index.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

using namespace walindex;

template <typename T>
const T& testPrintable(const T& value) {
  return value;
}

inline const char* testPrintable(WalIndexStatus status) {
  return walIndexStatusName(status);
}

#define REQUIRE(condition)                                                     \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::cerr << "REQUIRE failed: " #condition << " at line " << __LINE__  \
                << '\n';                                                       \
      return 1;                                                               \
    }                                                                          \
  } while (0)

#define REQUIRE_EQ(actual, expected)                                           \
  do {                                                                         \
    auto require_actual = (actual);                                            \
    auto require_expected = (expected);                                        \
    if (!(require_actual == require_expected)) {                               \
      std::cerr << "REQUIRE_EQ failed at line " << __LINE__ << ": "           \
                << #actual "=" << testPrintable(require_actual)               \
                << " vs " #expected "=" << testPrintable(require_expected)     \
                << '\n';                                                       \
      return 1;                                                               \
    }                                                                          \
  } while (0)

#define REQUIRE_NE(actual, expected)                                           \
  do {                                                                         \
    auto require_actual = (actual);                                            \
    auto require_expected = (expected);                                        \
    if (require_actual == require_expected) {                                  \
      std::cerr << "REQUIRE_NE failed at line " << __LINE__ << ": both are "  \
                << testPrintable(require_actual) << '\n';                      \
      return 1;                                                               \
    }                                                                          \
  } while (0)

#define RUN_TEST(test_function)                                                \
  do {                                                                         \
    std::cout << "Running " #test_function << "...\n";                         \
    if (test_function() != 0) {                                                \
      std::cerr << "Test failed: " #test_function << '\n';                     \
      return 1;                                                               \
    }                                                                          \
    std::cout << "  passed\n";                                                 \
  } while (0)

class ShmRegion {
 public:
  explicit ShmRegion(uint32_t segment_count)
      : bytes_(WalIndex::pageAlignedBytes(segment_count)),
        memory_(std::aligned_alloc(kPageAlignment, bytes_)) {
    if (memory_ == nullptr) {
      std::cerr << "aligned_alloc failed\n";
      std::abort();
    }
  }

  ~ShmRegion() { std::free(memory_); }
  ShmRegion(const ShmRegion&) = delete;
  ShmRegion& operator=(const ShmRegion&) = delete;

  void* data() noexcept { return memory_; }
  size_t size() const noexcept { return bytes_; }

 private:
  size_t bytes_;
  void* memory_;
};

class LinearOracle {
 public:
  void append(uint32_t pgno) { pages_.push_back(pgno); }
  uint32_t size() const { return static_cast<uint32_t>(pages_.size()); }

  uint32_t find(uint32_t read_mark, uint32_t pgno) const {
    const uint32_t limit = std::min(read_mark, size());
    uint32_t best_frame = 0;
    for (uint32_t frame = 1; frame <= limit; ++frame) {
      if (pages_[frame - 1] == pgno) {
        best_frame = frame;
      }
    }
    return best_frame;
  }

 private:
  std::vector<uint32_t> pages_;
};

static int verifyFind(WalIndex& index,
                      const LinearOracle& oracle,
                      uint32_t read_mark,
                      uint32_t pgno) {
  const uint32_t expected = oracle.find(read_mark, pgno);
  uint32_t actual = 0;
  const WalIndexStatus status = index.findFrame(read_mark, pgno, &actual);

  if (expected == 0) {
    if (status != WalIndexStatus::NotFound) {
      std::cerr << "expected NotFound mark=" << read_mark << " pgno=" << pgno
                << " status=" << walIndexStatusName(status)
                << " frame=" << actual << '\n';
      return 1;
    }
    return 0;
  }
  if (status != WalIndexStatus::Ok || actual != expected) {
    std::cerr << "mismatch mark=" << read_mark << " pgno=" << pgno
              << " expected=" << expected << " actual=" << actual
              << " status=" << walIndexStatusName(status) << '\n';
    return 1;
  }
  return 0;
}

static int verifyLease(const ReaderLease& lease,
                      const LinearOracle& oracle,
                      const std::vector<uint32_t>& pgnos) {
  for (uint32_t pgno : pgnos) {
    const uint32_t expected = oracle.find(lease.readMark(), pgno);
    uint32_t actual = 0;
    const WalIndexStatus status = lease.find(pgno, &actual);
    if (expected == 0) {
      if (status != WalIndexStatus::NotFound) {
        std::cerr << "lease expected NotFound slot=" << lease.slot()
                  << " mark=" << lease.readMark() << " pgno=" << pgno << '\n';
        return 1;
      }
    } else if (status != WalIndexStatus::Ok || actual != expected) {
      std::cerr << "lease mismatch slot=" << lease.slot()
                << " mark=" << lease.readMark() << " pgno=" << pgno
                << " expected=" << expected << " actual=" << actual << '\n';
      return 1;
    }
  }
  return 0;
}

static int appendPattern(WalIndex& index,
                         LinearOracle& oracle,
                         uint32_t count,
                         uint32_t phase,
                         uint32_t modulus = 31) {
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t frame = oracle.size() + 1;
    const uint32_t pgno = 1 + ((frame * 17u + phase) % modulus);
    if (index.appendFrame(pgno) != WalIndexStatus::Ok) {
      std::cerr << "appendPattern failed at frame " << frame << '\n';
      return 1;
    }
    oracle.append(pgno);
  }
  return 0;
}

static int test_layout_and_header() {
  ShmRegion shm(2);
  WalIndex index(shm.data(), shm.size());

  REQUIRE_EQ(index.validateHeader(), WalIndexStatus::Ok);

  WalIndexHdr first{};
  WalIndexHdr second{};
  std::memcpy(&first, shm.data(), sizeof(first));
  std::memcpy(&second, static_cast<uint8_t*>(shm.data()) + sizeof(WalIndexHdr),
              sizeof(second));
  REQUIRE(std::memcmp(&first, &second, sizeof(first)) == 0);
  REQUIRE(std::memcmp(shm.data(),
                      static_cast<uint8_t*>(shm.data()) + sizeof(WalIndexHdr),
                      sizeof(WalIndexHdr)) == 0);

  REQUIRE_EQ(sizeof(WalIndexHdr), 48u);
  REQUIRE_EQ(sizeof(WalIndexSegment), 32768u);
  REQUIRE_EQ(WalIndex::requiredBytes(1), 32896u);
  REQUIRE_EQ(first.version, kWalIndexFormatVersion);
  REQUIRE_EQ(first.reserved, 0u);
  REQUIRE_EQ(first.iChange, 1u);
  REQUIRE_EQ(first.isInit, 1u);
  REQUIRE_EQ(first.bigEndCksum, 0u);
  REQUIRE_EQ(first.pageSize, static_cast<uint16_t>(4096));
  REQUIRE_EQ(first.mxFrame, 0u);
  REQUIRE_EQ(first.nPage, 0u);
  REQUIRE_EQ(first.aSalt[0], 0x57414c31u);
  REQUIRE_EQ(first.aSalt[1], 0x57494458u);

  const uint32_t* marks = index.readMarks();
  for (uint32_t slot = 0; slot < kReadMarkSlotCount; ++slot) {
    REQUIRE_EQ(marks[slot], 0u);
  }
  REQUIRE_EQ(index.lockArea()->writer, 0u);
  REQUIRE_EQ(index.lockArea()->checkpoint, 0u);
  REQUIRE_EQ(index.lockArea()->checkpointFrame, 0u);
  REQUIRE_EQ(reinterpret_cast<uintptr_t>(index.readMarks()) -
                 reinterpret_cast<uintptr_t>(shm.data()),
             kReadMarkOffset);
  return 0;
}

static int test_reader_slots_and_interleaving() {
  ShmRegion shm(1);
  WalIndex index(shm.data(), shm.size());
  LinearOracle oracle;
  const std::vector<uint32_t> pages = {1, 2, 3, 7, 17, 31};

  REQUIRE(appendPattern(index, oracle, 10, 0) == 0);
  ReaderLease reader1;
  REQUIRE_EQ(index.beginSnapshot(reader1), WalIndexStatus::Ok);
  REQUIRE(reader1.valid());
  REQUIRE_EQ(reader1.readMark(), 10u);
  REQUIRE_EQ(reader1.slot(), 1u);
  REQUIRE_EQ(index.readMark(1), 10u);

  REQUIRE(appendPattern(index, oracle, 10, 1) == 0);
  ReaderLease reader2;
  REQUIRE_EQ(index.beginSnapshot(reader2), WalIndexStatus::Ok);
  REQUIRE_EQ(reader2.readMark(), 20u);
  REQUIRE_EQ(reader2.slot(), 2u);

  REQUIRE(appendPattern(index, oracle, 10, 2) == 0);
  ReaderLease reader3;
  REQUIRE_EQ(index.beginSnapshot(reader3), WalIndexStatus::Ok);
  REQUIRE_EQ(reader3.readMark(), 30u);
  REQUIRE_EQ(reader3.slot(), 3u);

  REQUIRE(appendPattern(index, oracle, 10, 3) == 0);
  ReaderLease reader4;
  REQUIRE_EQ(index.beginSnapshot(reader4), WalIndexStatus::Ok);
  REQUIRE_EQ(reader4.readMark(), 40u);
  REQUIRE_EQ(reader4.slot(), 4u);

  ReaderLease reused_reader;
  REQUIRE_EQ(index.beginSnapshot(reused_reader), WalIndexStatus::Ok);
  REQUIRE_EQ(reused_reader.readMark(), 40u);
  REQUIRE_EQ(reused_reader.slot(), 4u);
  REQUIRE_EQ(index.readMark(4), 40u);

  REQUIRE(verifyLease(reader1, oracle, pages) == 0);
  REQUIRE(verifyLease(reader2, oracle, pages) == 0);
  REQUIRE(verifyLease(reader3, oracle, pages) == 0);
  REQUIRE(verifyLease(reader4, oracle, pages) == 0);
  REQUIRE(verifyLease(reused_reader, oracle, pages) == 0);

  reader4.release();
  REQUIRE(reused_reader.valid());
  REQUIRE_EQ(index.readMark(4), 40u);
  reused_reader.release();
  REQUIRE_EQ(index.readMark(4), 0u);

  REQUIRE(appendPattern(index, oracle, 10, 4) == 0);
  ReaderLease reader5;
  REQUIRE_EQ(index.beginSnapshot(reader5), WalIndexStatus::Ok);
  REQUIRE_EQ(reader5.readMark(), 50u);
  REQUIRE_EQ(reader5.slot(), 4u);

  REQUIRE(appendPattern(index, oracle, 10, 5) == 0);
  reader1.release();
  REQUIRE_EQ(index.readMark(1), 0u);

  ReaderLease reader6;
  REQUIRE_EQ(index.beginSnapshot(reader6), WalIndexStatus::Ok);
  REQUIRE_EQ(reader6.readMark(), 60u);
  REQUIRE_EQ(reader6.slot(), 1u);

  ReaderLease same_mark_reader;
  REQUIRE_EQ(index.beginSnapshot(same_mark_reader), WalIndexStatus::Ok);
  REQUIRE_EQ(same_mark_reader.readMark(), 60u);
  REQUIRE_EQ(same_mark_reader.slot(), 1u);
  same_mark_reader.release();
  REQUIRE_EQ(index.readMark(1), 60u);

  REQUIRE(appendPattern(index, oracle, 1, 6) == 0);
  ReaderLease full_reader;
  REQUIRE_EQ(index.beginSnapshot(full_reader),
            WalIndexStatus::ReaderSlotsFull);
  REQUIRE(!full_reader.valid());

  REQUIRE(verifyLease(reader2, oracle, pages) == 0);
  REQUIRE(verifyLease(reader3, oracle, pages) == 0);
  REQUIRE(verifyLease(reader5, oracle, pages) == 0);
  REQUIRE(verifyLease(reader6, oracle, pages) == 0);
  REQUIRE(verifyFind(index, oracle, 10, 7) == 0);
  REQUIRE(verifyFind(index, oracle, 20, 3) == 0);
  REQUIRE(verifyFind(index, oracle, 60, 31) == 0);
  return 0;
}

static int test_segment_boundaries_and_reverse_probe() {
  ShmRegion shm(3);
  WalIndex index(shm.data(), shm.size());
  LinearOracle oracle;

  for (uint32_t frame = 1; frame <= kSegmentFrameCount; ++frame) {
    const uint32_t pgno = 1 + (frame % 128u);
    REQUIRE_EQ(index.appendFrame(pgno), WalIndexStatus::Ok);
    oracle.append(pgno);
  }
  ReaderLease snapshot_at_4096;
  REQUIRE_EQ(index.beginSnapshot(snapshot_at_4096), WalIndexStatus::Ok);
  REQUIRE_EQ(snapshot_at_4096.readMark(), 4096u);

  for (uint32_t frame = 4097; frame <= 8200; ++frame) {
    const uint32_t pgno = 1 + (frame % 256u);
    REQUIRE_EQ(index.appendFrame(pgno), WalIndexStatus::Ok);
    oracle.append(pgno);
  }
  ReaderLease snapshot_at_8200;
  REQUIRE_EQ(index.beginSnapshot(snapshot_at_8200), WalIndexStatus::Ok);
  REQUIRE_EQ(snapshot_at_8200.readMark(), 8200u);

  REQUIRE_EQ(index.segment(0)->aPgno[4095], 1u);
  REQUIRE_EQ(index.segment(1)->aPgno[0], 2u);
  REQUIRE_EQ(index.segment(1)->aPgno[4095], 1u);

  uint32_t frame = 0;
  REQUIRE_EQ(index.findFrame(4096, 1, &frame), WalIndexStatus::Ok);
  REQUIRE_EQ(frame, 4096u);
  REQUIRE_EQ(index.findFrame(4097, 1, &frame), WalIndexStatus::Ok);
  REQUIRE_EQ(frame, 4096u);
  REQUIRE_EQ(oracle.find(4097, 1), 4096u);
  REQUIRE_EQ(index.findFrame(8191, 1, &frame), WalIndexStatus::Ok);
  REQUIRE_EQ(frame, oracle.find(8191, 1));
  REQUIRE_EQ(index.findFrame(8192, 1, &frame), WalIndexStatus::Ok);
  REQUIRE_EQ(frame, 8192u);
  REQUIRE_EQ(snapshot_at_4096.find(1, &frame), WalIndexStatus::Ok);
  REQUIRE_EQ(frame, 4096u);
  REQUIRE_EQ(snapshot_at_8200.find(1, &frame), WalIndexStatus::Ok);
  REQUIRE_EQ(frame, 8192u);

  const std::vector<uint32_t> query_pages = {1, 2, 3, 7, 31, 64,
                                             127, 128, 129, 200, 255, 256};
  const uint32_t boundary_marks[] = {4090, 4091, 4092, 4093, 4094, 4095,
                                     4096, 4097, 4098, 4099, 4100, 4101,
                                     4102, 4103, 4104, 4105, 8185, 8186,
                                     8187, 8188, 8189, 8190, 8191, 8192,
                                     8193, 8194, 8195, 8196, 8197, 8198,
                                     8199, 8200};
  for (uint32_t mark : boundary_marks) {
    for (uint32_t pgno : query_pages) {
      if (verifyFind(index, oracle, mark, pgno) != 0) {
        return 1;
      }
    }
  }

  std::mt19937 rng(0x5eed1234u);
  for (uint32_t trial = 0; trial < 400; ++trial) {
    const uint32_t mark = 1 + rng() % 8200u;
    const uint32_t pgno = query_pages[rng() % query_pages.size()];
    if (verifyFind(index, oracle, mark, pgno) != 0) {
      return 1;
    }
  }
  return 0;
}

static int test_single_page_high_frequency_overwrite() {
  ShmRegion shm(3);
  WalIndex index(shm.data(), shm.size());
  LinearOracle oracle;

  for (uint32_t frame = 1; frame <= 6000; ++frame) {
    REQUIRE_EQ(index.appendFrame(7), WalIndexStatus::Ok);
    oracle.append(7);
  }
  ReaderLease old_snapshot;
  REQUIRE_EQ(index.beginSnapshot(old_snapshot), WalIndexStatus::Ok);
  REQUIRE_EQ(old_snapshot.readMark(), 6000u);

  for (uint32_t frame = 6001; frame <= 12000; ++frame) {
    REQUIRE_EQ(index.appendFrame(7), WalIndexStatus::Ok);
    oracle.append(7);
  }

  auto nonzero_hash_slots = [](const WalIndexSegment& segment) {
    return kHashSlotCount -
           static_cast<uint32_t>(
               std::count(segment.aHash, segment.aHash + kHashSlotCount,
                          static_cast<uint16_t>(0)));
  };
  REQUIRE_EQ(nonzero_hash_slots(*index.segment(0)), 4096u);
  REQUIRE_EQ(nonzero_hash_slots(*index.segment(1)), 4096u);
  REQUIRE_EQ(nonzero_hash_slots(*index.segment(2)), 3808u);
  for (uint32_t local = 0; local < kSegmentFrameCount; ++local) {
    if (index.segment(0)->aPgno[local] != 7 ||
        index.segment(1)->aPgno[local] != 7) {
      std::cerr << "hot page aPgno mismatch at " << local << '\n';
      return 1;
    }
  }

  const uint32_t marks[] = {1,    2,    100,  4095, 4096, 4097, 5000,
                            6000, 8192, 8193, 10000, 12000};
  uint32_t frame = 0;
  for (uint32_t mark : marks) {
    REQUIRE_EQ(index.findFrame(mark, 7, &frame), WalIndexStatus::Ok);
    REQUIRE_EQ(frame, mark);
    REQUIRE_EQ(oracle.find(mark, 7), mark);
  }
  REQUIRE_EQ(old_snapshot.find(7, &frame), WalIndexStatus::Ok);
  REQUIRE_EQ(frame, 6000u);
  REQUIRE_EQ(index.findFrame(12000, 999, &frame),
             WalIndexStatus::NotFound);

  uint32_t safe_limit = 0;
  REQUIRE_EQ(index.checkpointLimit(&safe_limit), WalIndexStatus::Ok);
  REQUIRE_EQ(safe_limit, 6000u);
  return 0;
}

static int test_checkpoint_watermark_coordination() {
  ShmRegion shm(1);
  WalIndex index(shm.data(), shm.size());
  LinearOracle oracle;
  const std::vector<uint32_t> pages = {1, 2, 3, 7, 17, 31};

  REQUIRE(appendPattern(index, oracle, 100, 0) == 0);
  ReaderLease reader_a;
  REQUIRE_EQ(index.beginSnapshot(reader_a), WalIndexStatus::Ok);
  REQUIRE_EQ(reader_a.readMark(), 100u);

  REQUIRE(appendPattern(index, oracle, 400, 1) == 0);
  ReaderLease reader_b;
  REQUIRE_EQ(index.beginSnapshot(reader_b), WalIndexStatus::Ok);
  REQUIRE_EQ(reader_b.readMark(), 500u);

  REQUIRE(appendPattern(index, oracle, 500, 2) == 0);
  ReaderLease reader_c;
  REQUIRE_EQ(index.beginSnapshot(reader_c), WalIndexStatus::Ok);
  REQUIRE_EQ(reader_c.readMark(), 1000u);
  ReaderLease reader_d;
  REQUIRE_EQ(index.beginSnapshot(reader_d), WalIndexStatus::Ok);
  REQUIRE_EQ(reader_d.slot(), reader_c.slot());

  REQUIRE(verifyLease(reader_a, oracle, pages) == 0);
  REQUIRE(verifyLease(reader_b, oracle, pages) == 0);
  REQUIRE(verifyLease(reader_c, oracle, pages) == 0);
  REQUIRE(verifyLease(reader_d, oracle, pages) == 0);

  uint32_t safe_limit = 0;
  REQUIRE_EQ(index.checkpointLimit(&safe_limit), WalIndexStatus::Ok);
  REQUIRE_EQ(safe_limit, 100u);

  REQUIRE_EQ(index.acquireCheckpoint(), WalIndexStatus::Ok);
  REQUIRE_EQ(index.acquireCheckpoint(), WalIndexStatus::LockBusy);
  REQUIRE_EQ(index.releaseCheckpoint(), WalIndexStatus::Ok);
  REQUIRE_EQ(index.acquireWriter(), WalIndexStatus::Ok);
  REQUIRE_EQ(index.acquireWriter(), WalIndexStatus::LockBusy);
  REQUIRE_EQ(index.releaseWriter(), WalIndexStatus::Ok);

  uint32_t actual = 0;
  REQUIRE_EQ(index.advanceCheckpoint(1000, &actual), WalIndexStatus::Ok);
  REQUIRE_EQ(actual, 100u);
  REQUIRE_EQ(index.checkpointWatermark(), 100u);
  REQUIRE_EQ(index.advanceCheckpoint(50, &actual), WalIndexStatus::Ok);
  REQUIRE_EQ(actual, 100u);

  reader_a.release();
  REQUIRE_EQ(index.checkpointLimit(&safe_limit), WalIndexStatus::Ok);
  REQUIRE_EQ(safe_limit, 500u);
  REQUIRE_EQ(index.advanceCheckpoint(1000, &actual), WalIndexStatus::Ok);
  REQUIRE_EQ(actual, 500u);

  reader_b.release();
  REQUIRE_EQ(index.checkpointLimit(&safe_limit), WalIndexStatus::Ok);
  REQUIRE_EQ(safe_limit, 1000u);
  REQUIRE_EQ(index.advanceCheckpoint(900, &actual), WalIndexStatus::Ok);
  REQUIRE_EQ(actual, 900u);
  REQUIRE_EQ(index.advanceCheckpoint(1000, &actual), WalIndexStatus::Ok);
  REQUIRE_EQ(actual, 1000u);

  reader_c.release();
  REQUIRE_EQ(index.readMark(reader_d.slot()), 1000u);
  reader_d.release();
  REQUIRE_EQ(index.checkpointLimit(&safe_limit), WalIndexStatus::Ok);
  REQUIRE_EQ(safe_limit, 1000u);
  REQUIRE_EQ(index.advanceCheckpoint(5000, &actual), WalIndexStatus::Ok);
  REQUIRE_EQ(actual, 1000u);
  return 0;
}

static int test_salt_switch_reset_clears_segments() {
  ShmRegion shm(3);
  WalIndex index(shm.data(), shm.size());
  LinearOracle old_oracle;

  for (uint32_t frame = 1; frame <= 5000; ++frame) {
    const uint32_t pgno = 1 + (frame % 173u);
    REQUIRE_EQ(index.appendFrame(pgno), WalIndexStatus::Ok);
    old_oracle.append(pgno);
  }
  WalIndexHdr old_header{};
  REQUIRE_EQ(index.getHeader(old_header), WalIndexStatus::Ok);
  const uint32_t old_change = old_header.iChange;

  ReaderLease active_reader;
  REQUIRE_EQ(index.beginSnapshot(active_reader), WalIndexStatus::Ok);
  REQUIRE_EQ(index.reset(0x11111111u, 0x22222222u),
             WalIndexStatus::ReaderActive);
  uint32_t frame = 0;
  REQUIRE_EQ(active_reader.find(1, &frame), WalIndexStatus::Ok);
  REQUIRE_EQ(frame, old_oracle.find(5000, 1));
  active_reader.release();

  REQUIRE_EQ(index.restart(0xA1B2C3D4u, 0x12345678u), WalIndexStatus::Ok);
  WalIndexHdr new_header{};
  REQUIRE_EQ(index.getHeader(new_header), WalIndexStatus::Ok);
  REQUIRE_EQ(new_header.aSalt[0], 0xA1B2C3D4u);
  REQUIRE_EQ(new_header.aSalt[1], 0x12345678u);
  REQUIRE_EQ(new_header.mxFrame, 0u);
  REQUIRE_EQ(new_header.nPage, 0u);
  REQUIRE_EQ(new_header.iChange, old_change + 1u);
  REQUIRE_EQ(index.validateHeader(), WalIndexStatus::Ok);
  REQUIRE_EQ(index.readMark(1), 0u);

  for (uint32_t segment = 0; segment < index.capacitySegments(); ++segment) {
    const WalIndexSegment* body = index.segment(segment);
    for (uint32_t i = 0; i < kSegmentFrameCount; ++i) {
      REQUIRE_EQ(body->aPgno[i], 0u);
    }
    for (uint32_t i = 0; i < kHashSlotCount; ++i) {
      REQUIRE_EQ(body->aHash[i], static_cast<uint16_t>(0));
    }
  }

  LinearOracle new_oracle;
  for (uint32_t frame_number = 1; frame_number <= 200; ++frame_number) {
    const uint32_t pgno = 1 + (frame_number % 53u);
    REQUIRE_EQ(index.appendFrame(pgno), WalIndexStatus::Ok);
    new_oracle.append(pgno);
  }

  const uint32_t marks[] = {1, 50, 100, 199, 200};
  const uint32_t pages[] = {1, 2, 7, 53};
  for (uint32_t mark : marks) {
    for (uint32_t pgno : pages) {
      if (verifyFind(index, new_oracle, mark, pgno) != 0) {
        return 1;
      }
    }
  }
  REQUIRE_EQ(index.findFrame(100, 54, &frame), WalIndexStatus::NotFound);
  REQUIRE_EQ(verifyFind(index, new_oracle, 200, 1), 0);
  return 0;
}

static int buildDeterministicLog(WalIndex& index,
                                 std::vector<FrameSpec>& log,
                                 LinearOracle& oracle,
                                 uint32_t count) {
  log.reserve(count);
  for (uint32_t frame = 1; frame <= count; ++frame) {
    FrameSpec spec;
    spec.pgno = 1 + ((frame * 31u + (frame / 97u)) % 211u);
    spec.databasePages = 256;
    spec.page.resize(8);
    for (size_t byte = 0; byte < spec.page.size(); ++byte) {
      spec.page[byte] = static_cast<uint8_t>((frame + byte * 17u) & 0xffu);
    }
    if (index.appendFrame(spec.pgno, spec.page.data(), spec.page.size(),
                          spec.databasePages) != WalIndexStatus::Ok) {
      std::cerr << "deterministic log append failed at " << frame << '\n';
      return 1;
    }
    log.push_back(spec);
    oracle.append(spec.pgno);
  }
  return 0;
}

static int test_dual_header_corruption_recovery() {
  ShmRegion shm(3);
  WalIndex index(shm.data(), shm.size());
  std::vector<FrameSpec> log;
  LinearOracle oracle;
  REQUIRE(buildDeterministicLog(index, log, oracle, 3000) == 0);

  WalIndexHdr good_header{};
  REQUIRE_EQ(index.getHeader(good_header), WalIndexStatus::Ok);
  const std::vector<uint32_t> pages = {1, 2, 3, 42, 100, 211};
  for (uint32_t mark : {100u, 1500u, 3000u}) {
    for (uint32_t pgno : pages) {
      if (verifyFind(index, oracle, mark, pgno) != 0) {
        return 1;
      }
    }
  }

  uint8_t* memory = index.memory();
  memory[10] ^= 0xa5u;
  REQUIRE_NE(index.validateHeader(), WalIndexStatus::Ok);
  REQUIRE_EQ(index.repairHeader(), WalIndexStatus::Ok);
  REQUIRE_EQ(index.validateHeader(), WalIndexStatus::Ok);
  REQUIRE(std::memcmp(memory, memory + sizeof(WalIndexHdr),
                      sizeof(WalIndexHdr)) == 0);
  WalIndexHdr repaired{};
  REQUIRE_EQ(index.getHeader(repaired), WalIndexStatus::Ok);
  REQUIRE_EQ(repaired.mxFrame, 3000u);
  REQUIRE_EQ(repaired.aSalt[0], good_header.aSalt[0]);
  REQUIRE_EQ(repaired.aSalt[1], good_header.aSalt[1]);
  if (verifyFind(index, oracle, 3000, 42) != 0) {
    return 1;
  }

  std::memset(memory, 0, 2 * sizeof(WalIndexHdr));
  REQUIRE_NE(index.validateHeader(), WalIndexStatus::Ok);
  REQUIRE_EQ(index.repairHeader(), WalIndexStatus::CorruptHeader);
  REQUIRE_EQ(index.rebuildFromFrames(log, good_header.aSalt[0],
                                     good_header.aSalt[1]),
             WalIndexStatus::Ok);
  REQUIRE_EQ(index.validateHeader(), WalIndexStatus::Ok);

  WalIndexHdr rebuilt{};
  REQUIRE_EQ(index.getHeader(rebuilt), WalIndexStatus::Ok);
  REQUIRE_EQ(rebuilt.mxFrame, 3000u);
  REQUIRE_EQ(rebuilt.nPage, 256u);
  REQUIRE_EQ(rebuilt.aSalt[0], good_header.aSalt[0]);
  REQUIRE_EQ(rebuilt.aSalt[1], good_header.aSalt[1]);
  REQUIRE_EQ(rebuilt.aFrameCksum[0], good_header.aFrameCksum[0]);
  REQUIRE_EQ(rebuilt.aFrameCksum[1], good_header.aFrameCksum[1]);

  for (uint32_t mark : {1u, 100u, 4096u, 4097u, 1500u, 3000u}) {
    for (uint32_t pgno : pages) {
      if (verifyFind(index, oracle, mark, pgno) != 0) {
        return 1;
      }
    }
  }
  ReaderLease recovered_reader;
  REQUIRE_EQ(index.beginSnapshot(recovered_reader), WalIndexStatus::Ok);
  REQUIRE_EQ(recovered_reader.readMark(), 3000u);
  REQUIRE(verifyLease(recovered_reader, oracle, pages) == 0);
  return 0;
}

static int test_concurrent_reader_writer_stress() {
  ShmRegion shm(3);
  WalIndex index(shm.data(), shm.size());
  LinearOracle oracle;
  std::mutex oracle_mutex;
  std::atomic<int> writer_failures{0};
  std::atomic<int> reader_failures{0};
  constexpr uint32_t frame_count = 4000;

  std::thread writer([&]() {
    for (uint32_t frame = 1; frame <= frame_count; ++frame) {
      const uint32_t pgno = 1 + (frame % 64u);
      {
        std::lock_guard<std::mutex> lock(oracle_mutex);
        oracle.append(pgno);
      }
      if (index.appendFrame(pgno) != WalIndexStatus::Ok) {
        writer_failures.fetch_add(1);
        return;
      }
    }
  });

  std::vector<std::thread> readers;
  for (uint32_t thread_index = 0; thread_index < 4; ++thread_index) {
    readers.emplace_back([&, thread_index]() {
      std::mt19937 rng(0x9182u + thread_index);
      for (uint32_t iteration = 0; iteration < 200; ++iteration) {
        ReaderLease lease;
        if (index.beginSnapshot(lease) != WalIndexStatus::Ok) {
          reader_failures.fetch_add(1);
          continue;
        }
        for (uint32_t query = 0; query < 8; ++query) {
          const uint32_t pgno = 1 + (rng() % 64u);
          uint32_t actual = 0;
          const WalIndexStatus status = lease.find(pgno, &actual);
          uint32_t expected = 0;
          {
            std::lock_guard<std::mutex> lock(oracle_mutex);
            expected = oracle.find(lease.readMark(), pgno);
          }
          if (expected == 0) {
            if (status != WalIndexStatus::NotFound) {
              reader_failures.fetch_add(1);
            }
          } else if (status != WalIndexStatus::Ok || actual != expected) {
            reader_failures.fetch_add(1);
          }
        }
      }
    });
  }

  writer.join();
  for (std::thread& reader : readers) {
    reader.join();
  }
  REQUIRE_EQ(writer_failures.load(), 0);
  REQUIRE_EQ(reader_failures.load(), 0);

  for (uint32_t pgno = 1; pgno <= 64; ++pgno) {
    if (verifyFind(index, oracle, frame_count, pgno) != 0) {
      return 1;
    }
  }
  return 0;
}

int main() {
  RUN_TEST(test_layout_and_header);
  RUN_TEST(test_reader_slots_and_interleaving);
  RUN_TEST(test_segment_boundaries_and_reverse_probe);
  RUN_TEST(test_single_page_high_frequency_overwrite);
  RUN_TEST(test_checkpoint_watermark_coordination);
  RUN_TEST(test_salt_switch_reset_clears_segments);
  RUN_TEST(test_dual_header_corruption_recovery);
  RUN_TEST(test_concurrent_reader_writer_stress);

  std::cout << "All WAL-index kernel tests passed\n";
  return 0;
}

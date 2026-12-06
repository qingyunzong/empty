#pragma once

#include <cstdint>

namespace blkmq {

enum class Op : std::uint8_t {
  kRead,
  kWrite,
  kFlush,   // FLUSH barrier: never merges
  kFuaWrite // FUA write: forced-unit-access barrier, never merges
};

inline bool is_write(Op op) noexcept {
  return op == Op::kWrite || op == Op::kFuaWrite;
}

// Barrier requests cannot be merged with anything and block merges across
// them (they must reach the device in order as standalone requests).
inline bool is_barrier(Op op) noexcept {
  return op == Op::kFlush || op == Op::kFuaWrite;
}

enum class ReqState : std::uint8_t {
  kFree,        // request slot unused
  kMerged,      // absorbed into another request (bio contributed, then retired)
  kElevator,    // queued in the software elevator awaiting dispatch
  kDispatched,  // handed to the driver
  kRequeued,    // driver returned BLK_STS_RESOURCE; awaiting re-dispatch
  kComplete     // finished by the device; tag about to be released
};

struct Request {
  std::uint64_t sector = 0;       // starting LBA
  std::uint32_t nr_sectors = 0;   // length in 512-byte sectors
  std::uint32_t segments = 0;     // scatter-gather segment count
  Op op = Op::kRead;
  int tag = -1;                   // sbitmap tag (kept across requeue)
  unsigned cpu = 0;               // submitting ctx / CPU
  unsigned hctx = 0;              // mapped hardware dispatch queue
  ReqState state = ReqState::kFree;

  std::uint64_t end_sector() const noexcept {
    return sector + nr_sectors;
  }
};

// Driver completion status, mirroring the block layer.
enum class BlkStatus : std::uint8_t {
  kOk,
  kResource  // device busy: keep the tag and requeue to dispatch
};

}  // namespace blkmq

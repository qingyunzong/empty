# Embedded WAL-Index Kernel

A pure C++17 standard-library implementation of the WAL-index (`-shm`) kernel
for an embedded relational database transaction layer. The kernel does not
allocate or own the shared region: the caller supplies a fixed-size,
page-aligned memory block and its capacity determines the number of 4096-frame
segments.

## Memory Layout

All offsets are byte offsets from the caller-provided region.

| Offset | Size | Contents |
|---:|---:|---|
| `0` | 48 | First `WalIndexHdr` copy |
| `48` | 48 | Identical second `WalIndexHdr` copy |
| `96` | 20 | `uint32_t aReadMark[5]`; slot `0` is always zero |
| `116` | 12 | `WalLockArea`: writer, checkpoint, checkpoint watermark |
| `128` | per segment | `WalIndexSegment` |

`WalIndexHdr` is exactly 48 bytes and uses the stable field order:

- `version = 3007000`
- `reserved`
- `iChange`
- `isInit`
- `bigEndCksum`
- `pageSize` (SQLite-style encoding: `1` means 65536)
- `mxFrame`, `nPage`
- `aFrameCksum[2]`
- `aSalt[2]`
- `aCksum[2]`, the paired cumulative checksum over the first 40 header bytes

Each `WalIndexSegment` is exactly 32 KiB:

```cpp
struct WalIndexSegment {
  uint32_t aPgno[4096];  // database page number for each local frame
  uint16_t aHash[8192];  // 1-based local frame index, 0 means empty
};
```

The hash home is `(pgno * 383) & 8191` and collisions use linear probing.
Every appended frame receives one hash entry, so repeated writes to one page
retain all historical frame candidates.

## Snapshot and Checkpoint Rules

- Before a snapshot is accepted, both header copies must be byte-identical and
  both header checksums must verify.
- Reader slots `1..4` store the snapshot maximum frame. A new reader first
  reuses a slot carrying the current `mxFrame`; otherwise it claims a zero slot.
- `ReaderLease` is RAII and keeps an in-instance reference count for shared
  marks; releasing one lease does not clear a slot still used by another lease.
- The checkpoint safe limit is the minimum nonzero `aReadMark[1..4]`, or
  `mxFrame` when no reader is active. Checkpoint advancement is clamped to that
  limit and never moves the watermark backwards.
- Lookup starts in the segment containing `read_mark` and walks segments down
  to zero. Inside the boundary segment, frames newer than `read_mark` are
  filtered out. The largest eligible frame is returned.
- `reset(salt0, salt1)` (also named `restart(...)`) performs a salt-generation restart, clears all segment
  residue, read marks and checkpoint state, and publishes a fresh twin header.
- `repairHeader()` restores one valid twin when the other copy is damaged or
  the copies diverged. `rebuildFromFrames()` reconstructs the complete index
  from a linear WAL frame sequence when both headers are unusable.

## Build and Test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2
ctest --test-dir build --output-on-failure
```

The self-contained test executable compares the index against a direct linear
scan of the frame sequence. It covers:

- 48-byte twin-header layout, equality and checksum validation
- interleaved multi-reader snapshots and slot reuse/exhaustion
- crossing 4096-frame segment boundaries and reverse segment lookup
- 12,000 frames repeatedly writing one hot page
- checkpoint watermark blocking and advancement as readers release
- salt-switch reset and removal of old segment residue
- single-twin repair and dual-header corruption rebuild
- a four-reader/one-writer threaded stress run

AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer builds were
also run successfully.

## Minimal Usage

```cpp
#include "wal_index/wal_index.hpp"

#include <cstdlib>

using namespace walindex;

int main() {
  constexpr uint32_t segment_count = 3;
  const size_t bytes = WalIndex::pageAlignedBytes(segment_count);
  void* region = std::aligned_alloc(kPageAlignment, bytes);

  {
    WalIndex index(region, bytes);

    index.appendFrame(/*pgno=*/7);
    index.appendFrame(/*pgno=*/9);

    ReaderLease snapshot;
    if (index.beginSnapshot(snapshot) != WalIndexStatus::Ok) {
      return 1;
    }

    uint32_t frame = 0;
    if (snapshot.find(7, &frame) != WalIndexStatus::Ok || frame != 1) {
      return 1;
    }
  }

  std::free(region);
  return 0;
}
```

The library target is `wal_index`; applications link against it and include
`wal_index/wal_index.hpp`.

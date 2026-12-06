# HAMMER2 BlockRef / Freemap Reference Component

A dependency-free C++17 implementation of a HAMMER2-style 128-byte `BlockRef`,
Merkle copy-on-write B+ tree, hierarchical 2-bit `Freemap`, four-slot volume
header ring, and `mirror_tid`-pruned incremental snapshot diff.

This is an embeddable reference model for a storage virtualization layer. It uses
an explicit little-endian descriptor and a self-contained SHA-256 implementation;
it is not a binary-compatible DragonFly BSD HAMMER2 disk image.

## Build and Test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Both `hammer2_core` and `hammer2_tests` are built with:

```text
-Wall -Wextra -Wconversion -Werror -Wpedantic
```

The Release test binary passes all checks in about four seconds in the
development container. The Debug/CTest run also passes and takes longer because
the 5,000-insert split stress test is unoptimized.

## Layout

- `include/hammer2/blockref.hpp`: exact 128-byte descriptor, radix/granule
  constants, explicit little-endian codec.
- `include/hammer2/sha256.hpp` and `src/sha256.cpp`: FIPS SHA-256 and constant
  time digest comparison.
- `include/hammer2/device.hpp`: `IBlockDevice` and in-memory `MemoryBlockDevice`.
- `include/hammer2/store.hpp`: block read/write wrapper with access counters.
- `include/hammer2/freemap.hpp` and `src/freemap.cpp`: 4 MiB zones, packed 2-bit
  granule states, aligned power-of-two allocation, reservations, `FREE_PENDING`
  queue, and reference-confirmed batch reclaim.
- `include/hammer2/tree.hpp` and `src/tree.cpp`: canonical node codec,
  SHA-256 Merkle verification, persistent B+ tree COW updates, leaf/internal
  splits, and path traversal.
- `include/hammer2/superblock.hpp` and `src/superblock.cpp`: checksummed 4 KiB
  volume headers in slots 0..3, oldest-sequence rotation, and best-valid
  fallback after corruption.
- `include/hammer2/diff.hpp` and `src/diff.cpp`: incremental diff with
  `mirror_tid + SHA-256` subtree pruning, changed-key merge, and added/released
  `BlockRef` sets plus node-access counting.
- `include/hammer2/volume.hpp` and `src/volume.cpp`: transaction facade tying
  update, delayed-free marking, checkpoint rotation, root reachability scan,
  and reclaim together.
- `tests/test_hammer2.cpp`: more than 10,000 assertion checks across the
  required failure and scale scenarios.

## Core Workflow

```cpp
hammer2::MemoryBlockDevice device(128ULL * 1024 * 1024);
hammer2::Hammer2Volume volume(device);

std::vector<hammer2::KeyValue> entries = {{1, 10}, {2, 20}, {3, 30}};
hammer2::BlockRef root_a = volume.format(entries);

volume.update(2, 200);                         // COW path + mirror_tid bump
hammer2::SuperBlock sb = volume.checkpoint();  // oldest slot + deferred reclaim
hammer2::BlockRef root_b = volume.tree().root();

hammer2::IncrementalDiffScanner scanner(volume.store());
hammer2::DiffResult diff = scanner.diff(root_a, root_b);
// diff.changed_keys == {2}
// diff.added_blocks / diff.released_blocks contain the COW path refs.
```

For a custom backend, implement `hammer2::IBlockDevice` and pass it to
`BlockStore` or `Hammer2Volume`.

## Reliability Semantics

- Freemap granule size is 16 KiB. Radix `10..16` selects block sizes
  `1 KiB..64 KiB`; sub-16 KiB allocations own one granule in this coarse
  metadata model, while 32 KiB and 64 KiB requests use aligned runs of two and
  four granules.
- Deleted/replaced extents first transition `ALLOCATED -> FREE_PENDING`.
  Allocation only consumes `UNALLOC` runs, so pending blocks cannot be
  overwritten.
- After a checksummed volume header is written, reclaim scans every valid
  superblock root and traverses its Merkle tree. A pending extent returns to
  `UNALLOC` only when no valid old/current root references its physical offset.
- The four slots rotate by lowest sequence after all slots are initialized;
  empty or invalid slots are filled/repaired first. `load_best()` validates
  SHA-256 checksums and selects the highest sequence, allowing corruption of
  up to three slots.
- Diff prunes a child subtree only when both `mirror_tid` and the 256-bit hash
  are unchanged. The 100,000-key test has 911 tree nodes, depth 3, 76 pruned
  sibling subtrees, and only 6 verified node reads for one key update.

## Test Coverage

- SHA-256 known vectors and exact 128-byte `BlockRef` serialization.
- All supported radix sizes, aligned contiguous runs, zone summaries/class
  hints, and `RESERVED -> ALLOCATED`.
- Clean four-slot rotation, oldest-slot overwrite, and two-phase delayed
  reclaim after the old root is evicted.
- Crash rollback to a fallback root after corrupting the newest slot while a
  pending block remains hash-readable and is not reused.
- Independent corruption of each of slots 0..3 plus simultaneous corruption of
  three slots and total slot failure.
- 100,000-key incremental diff: exact changed key, exact released path offsets,
  new root inclusion, and node-access count verification.
- Leaf split structural diff and a 5,000-insert split stress test including
  internal-node split propagation and snapshot diff.

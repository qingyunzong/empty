# DHT Layout / Linkto / Rebalance Library

An embeddable, dependency-free C++17 implementation of the GlusterFS
Distributed Hash Table (`DHT`) routing layer: full-ring directory layout
generation and anomaly self-heal, linkto-based file namespace protocols, and
an online rebalancer with version/offset-guarded migration.

## Components

- `include/dht/hash.hpp`, `src/hash.cpp` — 32-bit Davies-Meyer name hash.
  The compression primitive is a keyed 16-round 32-bit Feistel block cipher
  with the Davies-Meyer feed-forward `H = E_M(H) XOR H`, length-finalized so
  it stays on the DHT 32-bit ring without any external crypto dependency.
- `include/dht/layout.hpp`, `src/layout.cpp` — the `trusted.glusterfs.dht`
  layout model. Intervals are half-open `[start, stop)` with `stop == 0` as
  the ring sentinel for `0xFFFFFFFF`. `make_layout` produces a balanced
  full-ring split; `validate_layout` precisely reports holes, overlaps,
  boundary breaks, unknown subvolumes and generation/brick-count mismatch;
  `heal_layout` rebuilds a healthy ring and `route_hash` resolves a name.
- `include/dht/brick.hpp`, `src/brick.cpp` — thread-safe in-memory brick
  nodes holding data objects, zero-byte sticky linkto placeholders
  (`trusted.glusterfs.dht.linkto`, mode `01644`) and hidden staging copies.
- `include/dht/dht.hpp`, `src/dht.cpp` — the routing volume and protocols:
  create, lookup (linkto forwarding plus cached-subvolume broadcast
  fallback), rename, unlink, append/read, online `migrate_file` and
  `rebalance`.

## Concurrency and correctness model

- Every namespace operation takes a per-path mutex (distinct paths run in
  parallel; rename takes two path locks ordered by address) and then a short
  metadata mutex. Each brick has its own monitor lock.
- Lookup walks the hashed brick and its linkto chain. A pointer whose
  generation drifts or whose target is missing is reclaimed immediately; a
  miss falls back to a cached-subvolume broadcast and lazily materializes the
  missing linkto, so a fresh `fix-layout` never strands existing data.
- Rename keeps exactly one authoritative data copy. Cross-brick renames leave
  the payload on the cached brick under the new name and place a linkto on
  the new hashed brick. Ghost guards refuse a second data copy anywhere.
- Rebalance stages payload and attributes to a hidden key on the hashed
  brick, releases locks during the copy, then re-acquires them and commits
  only when the source version and byte offset are unchanged. A concurrent
  append, delete, rename or layout change returns `kBusy`/`kNotFound`,
  discards the staging copy and is retried on a later pass; crash leftovers
  are purged via `recover_staging`. The final switch promotes staging to the
  primary copy and deletes the old cached data and linkto atomically under
  the path lock.

## Build and test

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The library and tests compile with
`-Wall -Wextra -Wconversion -Wsign-conversion -pedantic -Werror` and use
C++17 only (standard library threads, no third-party dependencies).

## Test coverage

- `test_hash` — determinism, distinctness, full 32-bit spread, hex rendering.
- `test_layout` — hole/overlap/boundary/unknown-subvol/generation detection,
  self-heal, and hole-free rings for scale-out and scale-back sizes 1..12.
- `test_dht` — create/lookup, add-brick linkto forwarding, a 12-step
  cross-brick rename chain with payload survival, dangling and
  generation-drift linkto garbage collection, no-ghost invariant, online
  layout self-heal and guarded remove-brick.
- `test_rebalance` — full migration to hashed bricks, append-driven
  abort/resync, crash-staging recovery and convergence across expansions.
- `test_concurrency` — four writers appending while rebalance runs (exact
  byte-count and no-torn-write zero-loss checks) plus concurrent rename vs.
  rebalance with a single-owner invariant. Also verified clean under
  ThreadSanitizer.

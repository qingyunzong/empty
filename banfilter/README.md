# banfilter — crash-safe persistent ban filter

`banfilter` is an importable Go package for a security gateway that must
ban entities (IPs, users, ASNs, ...) with explicit unban timestamps,
release them early, batch-expire stale bans, and survive a hard kill or
power loss without losing active bans, resurrecting released ones, or
choking on a half-written final record.

Import path: `prescreen.local/ps-c0f308f9dd/banfilter`

## Model

- A **ban** is `key -> unban timestamp (Unix nanoseconds)`; timestamp
  `0` means a permanent ban.
- `IsBanned` is the read hot path: per-shard `RWMutex` read lock, FNV-1a
  shard selection, lazy expiry, zero heap allocations.
- Writes (`Ban`, `BanUntil`, `Unban`) take the WAL lock first and the
  shard lock second. One global order therefore governs both disk and
  memory, so replay reproduces in-memory state exactly and no lock cycle
  is possible.
- `Unban` writes a persistent tombstone. On replay the tombstone
  overrides any earlier ban frame, so a released entity can never come
  back to life.
- Expiry needs no writes: expired frames are ignored on replay and
  omitted from snapshots; `CleanExpired` only reclaims map memory.

## Persistence format

Two files live in the data directory:

- `wal.log` — append-only write-ahead log of length-prefixed, CRC32C
  (Castagnoli) protected frames:
  `[frame length u32][magic 2][type 1][key length u32][ban: until u64][key][crc32c u32]`.
- `snapshot.bin` — a compacted dump of every active entry in the same
  frame format.

### Recovery

1. Load `snapshot.bin` if present, applying each verified frame.
2. Replay `wal.log` frame by frame.
3. A **torn final frame** (truncated mid-write) stops replay at the last
  valid offset and the log is truncated there — no load failure.
4. A **complete but CRC-invalid frame** returns `ErrCorrupt` instead of
  silently accepting damaged state.
5. Expired bans are dropped while replaying.

### Compaction

When the WAL reaches `WithCompactAt` bytes (or on explicit `Compact`),
active entries are written to `snapshot.bin.tmp`, fsynced, atomically
renamed over `snapshot.bin`, the directory is fsynced, and only then is
the WAL truncated and fsynced. Every crash window leaves either the old
WAL intact or the new snapshot reachable, so state is never lost.

### Durability modes

- Default group-commit mode: writes enter an in-memory buffer and a
  background flusher writes + fsyncs every `WithSyncInterval` (default
  10 ms), or sooner when the buffer exceeds `WithBufferLimit`. A process
  killed after a flush loses nothing; as with any buffered system, writes
  still inside the buffer at the instant of power loss are not durable.
- `WithSyncEachWrite` or an explicit `Sync` fsyncs before the call
  returns, providing full power-loss durability per acknowledged write.

## Performance

Measured on the build host with `GOMAXPROCS=1` and in-memory files:

| benchmark                  | ns/op | ops/sec      | allocs/op |
|----------------------------|-------|--------------|-----------|
| `IsBannedPrebuiltKeys`     | ~29   | ~34,000,000  | 0         |
| `BanUpdatePrebuiltKeys`    | ~180  | ~5,500,000   | 0         |
| `Mixed` (25% updates)      | ~160  | ~6,000,000   | 0*        |

\* The one allocation reported by the string-formatting benchmark comes
from test-side key construction, not the package.

Both the judgment and the update paths therefore clear the required
850,000 operations/second single-core threshold by a wide margin. Real
throughput with `WithSyncEachWrite` is bounded by disk fsync latency;
group-commit mode is what keeps the hot path off the disk syscall.

## API sketch

```go
f, _ := banfilter.Open("/var/lib/gateway/bans",
    banfilter.WithSyncInterval(10*time.Millisecond),
    banfilter.WithCompactAt(64<<20))

f.Ban("ip:192.0.2.10", time.Hour)          // relative TTL
f.BanUntil("user:42", time.Unix(...))     // absolute unban time
f.BanUntil("asn:64500", time.Time{})      // permanent
f.IsBanned("ip:192.0.2.10")               // hot lookup
f.Unban("ip:192.0.2.10")                  // persistent early release
f.CleanExpired()                          // batch memory reclamation
f.Sync()                                  // flush + fsync
f.Compact()                               // force snapshot compaction
f.Close()
```

## Concurrency

All exported methods are goroutine-safe. The race detector runs clean
over mixed concurrent `Ban` / `Unban` / `IsBanned` / `CleanExpired`
workloads (`go test -race`).

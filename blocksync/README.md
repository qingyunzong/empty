# blocksync

An embeddable, Go-standard-library-only rsync/librsync-style block delta
package for cross-datacenter image sync and large-file backup. When a GB-scale
file changes by only a few bytes (or gains a head insertion), the receiver
reconstructs the new version without re-receiving the whole file.

## Three-phase protocol

1. **Signature** — the receiver splits its baseline into fixed-size blocks and
   records, per block, an O(1) rolling weak checksum plus a salted truncated
   SHA-256 strong hash. The whole-baseline SHA-256 is stored alongside.
2. **Delta** — the sender buckets block indices by weak checksum, then scans
   the new file with a rolling window. A strong hash is computed only when a
   window's weak checksum hits a bucket, so a weak collision can never cause a
   false match. The stream contains only `LITERAL` payloads and `COPY` block
   references; adjacent literals and consecutive block copies are coalesced.
3. **Patch** — the receiver verifies the baseline hash against the delta
   header, applies the instructions, then verifies the whole-output SHA-256
   against the delta trailer. Any mismatch is rejected; `PatchFile` writes a
   temp file and atomically renames it, so a failure never corrupts the
   destination.

## Weak checksum

Adler-32 variant over a block of length `L`:

```
a = sum(x_i)            mod 65536
b = sum((L - i) * x_i)  mod 65536
```

Rolling the window by one byte (`leave` out, `enter` in) is O(1) on the exact
running sums; the sums are kept signed because intermediate subtractions can
be negative:

```
a' = a - leave + enter
b' = b + a - (L+1)*leave + enter
```

## Key APIs

- `BuildSignature` / `Signature.WriteTo` / `ReadSignature`
- `GenerateDelta`
- `Patch` / `PatchFile`
- `ChooseBlockSize`, `Options{BlockSize, StrongHashLen, Salt, SaltLen}`

## Guarantees covered by tests

- One-byte head insertion reuses ~100% of baseline blocks (single LITERAL +
  single merged COPY).
- Random multi-point inserts, deletes, overwrites and block moves.
- Deliberately constructed weak-checksum collisions are rejected by the strong
  hash (no false reconstruction).
- Empty source/target, files smaller than one block, short tail blocks.
- Baseline mismatch, tampered payload, truncated stream and trailing garbage
  are all rejected via whole-file SHA-256 guards.

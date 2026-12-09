# sparse_verify

Embedded, read-only C++20 verification library for untrusted Android Sparse
Images (magic `0xED26FF3A`, 28-byte file header, 12-byte chunk headers).
It is designed for firmware flashing gateways that must reject malformed
uploaded images without ever trusting attacker-controlled length fields.

## Guarantees

- **Read-only, single forward pass.** The source is never modified and the
  verifier scans strictly from offset zero to the last declared chunk.
- **Zero out-of-bounds reads.** Every read is range-checked against the
  reported image size before it is issued; offset/end arithmetic uses
  compiler checked 64-bit add/multiply (`__builtin_add_overflow` /
  `__builtin_mul_overflow`), so contradictory sizes cannot wrap the cursor.
- **Thread safe.** The library holds no mutable global state. Each
  verification owns its buffers and result; concurrent calls on distinct
  readers (or distinct `FileReader` handles) run in parallel safely.
- **Bounded memory.** Streaming I/O and FILL pattern expansion buffers are
  capped by `VerifyOptions::max_buffer_bytes`, hard-clamped to 8 MiB. The
  verifier never allocates a chunk- or image-sized buffer.
- **Fast index scan.** Structural validation touches only headers. On the
  reference machine a 100 MiB RAW / 350 MiB output image (32 chunks) scans in
  ~0.2 µs from memory and ~9 µs via `FileReader`, far under the 12 ms budget.
  Full-data CRC32 (optional) runs at memory bandwidth (~2 GB/s).

## Format rules enforced

| Check | Failure code |
| --- | --- |
| Magic, version 1.0, header sizes | `kBadMagic`, `kUnsupportedVersion`, `kFileHeaderTooSmall`, `kChunkHeaderTooSmall` |
| `block_sz` non-zero and a multiple of 4 | `kBlockSizeTooSmall`, `kBlockSizeNotMultipleOf4` |
| RAW: `chunk_sz == total_sz * block_sz` | `kRawSizeMismatch`, `kBlockOffsetOverflow` |
| FILL: exactly 4-byte value, `total_sz > 0` | `kFillSizeMismatch`, `kFillInvalidSize` |
| DONTCARE: `chunk_sz == 0` | `kDontCareSizeMismatch` |
| CRC32: exactly 4-byte digest, zero output blocks | `kCrcDigestNotFourBytes`, `kCrcSizeMismatch` |
| Every payload stays inside the file | `kPayloadOutOfBounds`, `kTruncatedChunkHeader` |
| Cumulative blocks equal `total_blks` (DONTCARE included) | `kTotalBlocksMismatch`, `kBlockOffsetOverflow` |
| Declared and observed chunk counts agree | `kChunkCountMismatch` |
| Running CRC32 matches the CRC32 chunk / `image_checksum` | `kCrcMismatch` |
| No bytes past the final chunk (configurable) | `kTrailingBytes` |

CRC32 is the zlib/PNG variant (poly `0xEDB88320`), computed over the
reconstructed output: RAW bytes verbatim, FILL value repeated to its output
length, and DONTCARE contributing zero output bytes. A CRC32 chunk does not
advance the output block counter.

## Integration

The library is a small static target with a single public header:

```cpp
#include "sparse_verify/sparse_verify.hpp"

sparse_verify::FileReader reader("/data/upload.img");
sparse_verify::VerifyOptions options;
options.verify_crc = true;                 // full digest verification
options.max_buffer_bytes = 1u << 20;       // 1 MiB working-set cap

const sparse_verify::VerifyResult result = sparse_verify::verify(reader, options);
if (!result.ok()) {
    for (const auto& issue : result.issues) { /* reject with precise code */ }
}
```

For in-memory uploads use `verify_bytes(std::span<const std::byte>)`, which
performs a zero-copy scan. Any custom source only has to implement the
`IReader` interface (`size()` plus bounded `read_at()`). An optional
`ChunkVisitor` callback receives one `ChunkRecord` per validated chunk.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/benchmarks/sparse_verify_bench
./build/examples/sparse_verify_cli image.img [--crc] [--allow-trailing]
```

- `tests/` — 23 unit tests covering every rejection path, concurrency and
  bounded-buffer behavior.
- `benchmarks/` — single-core index-scan and full CRC32 timing with a hard
  12 ms budget assertion.
- `examples/` — minimal CLI returning exit code 0 on accept, 1 on reject.

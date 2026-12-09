# lzh_verify

A read-only, embeddable C++20 parser and verifier for LHA/LZH archive headers.
It is built for offline inspection of untrusted, externally delivered archives
inside an antivirus/sandbox pipeline.

## Scope

- Header generations **Level 0, Level 1 and Level 2**, including the
  `-lh0-` (stored) and `-lh5-` (LHarc) method families.
- Level 0/1 **octet checksum** validation and Level 2 **CRC-16/ARC** validation.
- Extended-header chain validation with **acyclic, exactly-closed** linkage.
- Packed-data bounds checks so a declared size can never reach past the
  physical end of the supplied buffer.
- Optional CRC-16 verification of stored (`-lh0-`) payloads.

The library never decompresses data: it only parses and verifies headers and,
when requested, checksums stored payloads.

## Safety model

- Operates on caller-owned `std::span<const std::byte>`: it never writes
  through the input pointer and never takes ownership.
- **No heap allocation, no exceptions, no RTTI, no mutable global state.**
  The symbol table contains no `malloc`/`new`/`throw` references.
- Every multi-byte load is bounds-checked and performed with `std::memcpy`,
  so there are no alignment or strict-aliasing undefined behaviors.
- Extended chains are walked with a strictly decreasing remaining-length
  invariant plus an iteration ceiling, which makes wrap-around cycles and
  non-terminating loops impossible regardless of attacker-controlled sizes.
- All offset arithmetic is checked for 64-bit overflow before use.
- Pure functions over independent spans are reentrant, so many threads can
  verify distinct archives concurrently with no shared mutable state.

## Error reporting

Every failure returns an `ErrorCode` plus the byte offset at which it was
detected. Key codes:

| Code                      | Meaning                                            |
|---------------------------|----------------------------------------------------|
| `kBadHeaderChecksum`      | Level 0/1 octet sum or Level 2 CRC-16 mismatch     |
| `kBadExtChain`            | extended block is structurally malformed           |
| `kExtChainCycle`          | chain loops, escapes its area, or cannot terminate |
| `kPackedOutOfBounds`      | packed size runs past the physical file end        |
| `kBadStoredCrc`           | stored payload CRC-16 does not match the header    |
| `kTruncated`              | fewer bytes present than the header claims         |
| `kUnknownMethod`          | method outside the allow-list (relaxable via flag) |

## API

```cpp
#include "lzh_verify/lzh_verify.hpp"

// Whole-archive walk; flags default to verifying stored payload CRCs.
lzh_verify::VerifyResult r =
    lzh_verify::verify_archive(span, lzh_verify::kFlagVerifyStoredCrc);

// Single-header parse for streaming callers.
lzh_verify::ParseResult p =
    lzh_verify::parse_header(span, /*archive_end=*/file_size);

// Standalone checksums.
std::uint16_t c = lzh_verify::crc16(data);          // CRC-16/ARC
std::uint8_t  s = lzh_verify::checksum8(header);   // octet sum mod 256
```

Optional relaxations are bit flags: `kFlagAllowUnknownMethods`,
`kFlagAllowTrailingBytes`, `kFlagRelaxReservedByte` and
`kFlagVerifyStoredCrc`. The Level 2 CRC-16 always covers the 19 fixed header
bytes (the de-facto reference behavior); the extended area is protected
instead by strict, exactly-closed chain validation.

## Building

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build
./build/lzh_verify_bench      # throughput benchmark
```

Sanitizer build (ASan + UBSan):

```sh
cmake -S . -B build-san -DLZH_VERIFY_SANITIZE=ON -DLZH_VERIFY_FUZZ=ON
cmake --build build-san -j
ASAN_OPTIONS=detect_leaks=0 ./build-san/lzh_verify_tests
ASAN_OPTIONS=detect_leaks=0 ./build-san/lzh_verify_fuzz 1000000
```

The fuzz target also exports an `LLVMFuzzerTestOneInput` entry point when
compiled with `-DLZH_LIBFUZZER` under a libFuzzer-capable toolchain.

## Performance

CRC-16 uses a compile-time-generated **slice-by-8** table so the hot loop
issues eight independent lookups per 8-byte word instead of a serial
dependency chain. Measured on a single core (GCC 15, `-O3 -march=native`,
256 MiB random buffer):

- Raw CRC-16/ARC: ~1.3–1.5 GiB/s
- End-to-end stored-archive verification: ~1.3–1.5 GiB/s

Both exceed the 800 MiB/s requirement. Throughput scales linearly with the
number of independent archives across cores because the library holds no
locks and performs no allocation.

## Layout notes

Level 0/1 absolute offsets follow the canonical LHA field map: byte 0 is the
header size, byte 1 the octet checksum, method at 2–6, packed size at 7–8,
original size at 9–12, CRC at 18–19, level at 20, filename length at 21,
the filename at 22 onward, then the 2-byte extended-area length, the extended
area, and finally the checksum byte. Level 2 uses a 16-bit total header size
with a 26-byte fixed prefix and 4-byte-granularity extended blocks.

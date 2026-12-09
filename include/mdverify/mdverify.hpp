#pragma once

// mdverify: embeddable, read-only Linux MD RAID v1.x metadata and external
// write-intent bitmap verification library.
//
// Design guarantees:
//   * C++20, header-only, no exceptions / RTTI required (-fno-exceptions).
//   * Every on-disk access goes through a bounds-checked little-endian reader;
//     hostile indices, truncated images and overlapping ranges become Error /
//     Issue values instead of out-of-bounds memory accesses.
//   * CRC32 (reflected IEEE polynomial, kernel crc32_le semantics) runs in
//     32-bit unsigned arithmetic, i.e. naturally wraps at 2^32.
//   * Parsing functions are pure: no global mutable state, safe to invoke
//     concurrently on independent outputs and on shared read-only inputs.

#include "mdverify/array_verify.hpp"
#include "mdverify/badblocks.hpp"
#include "mdverify/bitmap.hpp"
#include "mdverify/crc32.hpp"
#include "mdverify/endian.hpp"
#include "mdverify/superblock.hpp"
#include "mdverify/types.hpp"

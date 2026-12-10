#ifndef PSDB_CRC32C_H
#define PSDB_CRC32C_H

#include <cstddef>
#include <cstdint>
#include <span>

#include "psdb/bytes.h"

namespace psdb {

/** CRC-32C (Castagnoli) of the supplied bytes, finalised. */
[[nodiscard]] std::uint32_t crc32c(ByteView data) noexcept;
[[nodiscard]] std::uint32_t crc32c(const void* data, std::size_t size) noexcept;

/**
 * Raw CRC-32C state update.  The caller supplies an already-complemented
 * state (0xFFFFFFFF for a fresh CRC) and must complement the result itself.
 * Keeping this primitive public makes combining independently processed
 * page regions straightforward and testable.
 */
[[nodiscard]] std::uint32_t crc32c_raw(std::uint32_t state, const void* data,
                                       std::size_t size) noexcept;

/** Advance a raw CRC state over `bytes` zero bytes without reading memory. */
[[nodiscard]] std::uint32_t crc32c_shift(std::uint32_t state,
                                         std::uint64_t bytes) noexcept;

/** Combine two raw CRC states: first region followed by second region. */
[[nodiscard]] std::uint32_t crc32c_combine(std::uint32_t first,
                                           std::uint32_t second,
                                           std::uint64_t second_bytes) noexcept;

/** True when the runtime x86 SSE4.2 CRC instruction is usable. */
[[nodiscard]] bool crc32c_hardware_available() noexcept;

/**
 * Official InnoDB CRC-32C page checksum, as written by
 * `buf_calc_page_crc32()`:
 *
 *   CRC(page[4, 16)) XOR CRC(page[24, 38)) XOR CRC(page[38, size-8))
 *
 * The header checksum field, FIL_PAGE_LSN and the page trailer are excluded.
 */
[[nodiscard]] std::uint32_t innodb_page_crc32c(ByteView page) noexcept;

}  // namespace psdb

#endif  // PSDB_CRC32C_H

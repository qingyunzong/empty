#include "psdb/crc32c.h"

#include <array>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <nmmintrin.h>
#define PSDB_X86_CRC 1
#else
#define PSDB_X86_CRC 0
#endif

namespace psdb {
namespace {

constexpr std::uint32_t kReflectedPoly = 0x82F63B78u;

struct SoftTables {
  std::array<std::array<std::uint32_t, 256>, 8> t{};
};

[[nodiscard]] constexpr SoftTables make_soft_tables() noexcept {
  SoftTables tables{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t c = i;
    for (std::uint32_t k = 0; k < 8; ++k) {
      c = (c & 1u) != 0u ? ((c >> 1) ^ kReflectedPoly) : (c >> 1);
    }
    tables.t[0][i] = c;
  }
  for (std::uint32_t k = 1; k < 8; ++k) {
    for (std::uint32_t i = 0; i < 256; ++i) {
      const std::uint32_t prev = tables.t[k - 1][i];
      tables.t[k][i] = (prev >> 8) ^ tables.t[0][prev & 0xFFu];
    }
  }
  return tables;
}

inline constexpr SoftTables kSoft = make_soft_tables();

[[nodiscard]] inline std::uint32_t load_le32(const std::uint8_t* p) noexcept {
  std::uint32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

[[nodiscard]] inline std::uint64_t load_le64(const std::uint8_t* p) noexcept {
  std::uint64_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

[[nodiscard]] std::uint32_t crc32c_raw_soft(std::uint32_t crc,
                                            const std::uint8_t* p,
                                            std::size_t n) noexcept {
  while (n >= 8) {
    crc ^= load_le32(p);
    const std::uint32_t next = load_le32(p + 4);
    crc = kSoft.t[7][crc & 0xFFu] ^ kSoft.t[6][(crc >> 8) & 0xFFu] ^
          kSoft.t[5][(crc >> 16) & 0xFFu] ^ kSoft.t[4][crc >> 24] ^
          kSoft.t[3][next & 0xFFu] ^ kSoft.t[2][(next >> 8) & 0xFFu] ^
          kSoft.t[1][(next >> 16) & 0xFFu] ^ kSoft.t[0][next >> 24];
    p += 8;
    n -= 8;
  }
  while (n-- != 0) {
    crc = kSoft.t[0][(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
  }
  return crc;
}

#if PSDB_X86_CRC
__attribute__((target("sse4.2"))) std::uint32_t crc32c_raw_hw(
    std::uint32_t crc, const std::uint8_t* p, std::size_t n) noexcept {
  std::uint64_t c = crc;
  while (n >= 8) {
    c = _mm_crc32_u64(c, load_le64(p));
    p += 8;
    n -= 8;
  }
  std::uint32_t c32 = static_cast<std::uint32_t>(c);
  if (n >= 4) {
    c32 = _mm_crc32_u32(c32, load_le32(p));
    p += 4;
    n -= 4;
  }
  if (n >= 2) {
    c32 = _mm_crc32_u16(c32, static_cast<std::uint16_t>(p[0] | (p[1] << 8)));
    p += 2;
    n -= 2;
  }
  if (n != 0) {
    c32 = _mm_crc32_u8(c32, *p);
  }
  return c32;
}

[[nodiscard]] __attribute__((target("sse4.2"))) std::uint32_t
crc32c_raw_hw_parallel(std::uint32_t crc, const std::uint8_t* p,
                       std::size_t n) noexcept;
#endif

[[nodiscard]] std::uint32_t gf2_matrix_times(const std::uint32_t* matrix,
                                             std::uint32_t vector) noexcept {
  std::uint32_t sum = 0;
  while (vector != 0) {
    if ((vector & 1u) != 0u) sum ^= *matrix;
    vector >>= 1;
    ++matrix;
  }
  return sum;
}

void gf2_matrix_square(std::uint32_t* square,
                       const std::uint32_t* matrix) noexcept {
  for (std::uint32_t n = 0; n < 32; ++n) {
    square[n] = gf2_matrix_times(matrix, matrix[n]);
  }
}

#if PSDB_X86_CRC
__attribute__((target("sse4.2"))) std::uint32_t crc32c_raw_hw_parallel(
    std::uint32_t crc, const std::uint8_t* p, std::size_t n) noexcept {
  // Split long spans into three contiguous streams.  The three instruction
  // streams remove the latency dependency that limits a single CRC unit.
  std::size_t chunk = n / 3;
  chunk &= ~static_cast<std::size_t>(7);
  if (n < 48 || chunk < 8) {
    return crc32c_raw_hw(crc, p, n);
  }

  const std::uint32_t a = crc32c_raw_hw(crc, p, chunk);
  const std::uint32_t b = crc32c_raw_hw(0, p + chunk, chunk);
  const std::size_t tail = n - 2 * chunk;
  const std::uint32_t c = crc32c_raw_hw(0, p + 2 * chunk, tail);

  return crc32c_combine(crc32c_combine(a, b, chunk + tail), c, tail);
}

// Composition of two linear maps represented by column matrices:
// result[i] = matrixA * matrixB[i].
void gf2_matrix_compose(std::uint32_t* result, const std::uint32_t* matrix_a,
                        const std::uint32_t* matrix_b) noexcept {
  for (std::uint32_t i = 0; i < 32; ++i) {
    result[i] = gf2_matrix_times(matrix_a, matrix_b[i]);
  }
}

struct ShiftCacheEntry {
  std::uint64_t bytes = 0;
  bool valid = false;
  std::uint32_t matrix[32]{};
};

struct ShiftCache {
  ShiftCacheEntry entries[6]{};
  std::uint8_t next = 0;
};

inline ShiftCache& shift_cache() noexcept {
  static thread_local ShiftCache cache;
  return cache;
}

void build_shift_matrix(std::uint64_t bytes,
                        std::uint32_t* result) noexcept {
  // Matrix for advancing the raw reflected CRC state by one zero bit.
  std::uint32_t one_byte[32];
  std::uint32_t row = 1;
  one_byte[0] = kReflectedPoly;
  for (std::uint32_t n = 1; n < 32; ++n) {
    one_byte[n] = row;
    row <<= 1;
  }

  for (std::uint32_t i = 0; i < 32; ++i) {
    result[i] = static_cast<std::uint32_t>(1u) << i;
  }
  std::uint32_t power[32];
  std::uint32_t temp[32];
  for (std::uint32_t i = 0; i < 32; ++i) power[i] = one_byte[i];

  std::uint64_t bits = bytes * 8u;
  while (bits != 0) {
    if ((bits & 1u) != 0u) {
      gf2_matrix_compose(temp, power, result);
      for (std::uint32_t i = 0; i < 32; ++i) result[i] = temp[i];
    }
    bits >>= 1;
    if (bits != 0) {
      gf2_matrix_square(temp, power);
      for (std::uint32_t i = 0; i < 32; ++i) power[i] = temp[i];
    }
  }
}
#endif

}  // namespace

std::uint32_t crc32c_shift(std::uint32_t crc, std::uint64_t bytes) noexcept {
  if (bytes == 0) return crc;

  ShiftCache& cache = shift_cache();
  for (auto& entry : cache.entries) {
    if (entry.valid && entry.bytes == bytes) {
      return gf2_matrix_times(entry.matrix, crc);
    }
  }

  ShiftCacheEntry& slot =
      cache.entries[cache.next++ % (sizeof(cache.entries) /
                                     sizeof(cache.entries[0]))];
  slot.bytes = bytes;
  slot.valid = true;
  build_shift_matrix(bytes, slot.matrix);
  return gf2_matrix_times(slot.matrix, crc);
}

std::uint32_t crc32c_combine(std::uint32_t first, std::uint32_t second,
                             std::uint64_t second_bytes) noexcept {
  return crc32c_shift(first, second_bytes) ^ second;
}

bool crc32c_hardware_available() noexcept {
#if PSDB_X86_CRC
  return __builtin_cpu_supports("sse4.2");
#else
  return false;
#endif
}

std::uint32_t crc32c_raw(std::uint32_t state, const void* data,
                         std::size_t size) noexcept {
  if (size == 0) return state;
  const auto* p = static_cast<const std::uint8_t*>(data);
#if PSDB_X86_CRC
  if (crc32c_hardware_available()) {
    return crc32c_raw_hw_parallel(state, p, size);
  }
#endif
  return crc32c_raw_soft(state, p, size);
}

std::uint32_t crc32c(ByteView data) noexcept {
  return crc32c(data.data(), data.size());
}

std::uint32_t crc32c(const void* data, std::size_t size) noexcept {
  if (size == 0) return 0;
  return crc32c_raw(0xFFFFFFFFu, data, size) ^ 0xFFFFFFFFu;
}

std::uint32_t innodb_page_crc32c(ByteView page) noexcept {
  if (page.size() < 46) return 0;

  const std::size_t end = page.size() - 8;
  if (end < 38) return 0;

  const std::uint32_t c1 = crc32c(page.data() + 4, 12);
  const std::uint32_t c2 = crc32c(page.data() + 24, 14);
  const std::uint32_t c3 = crc32c(page.data() + 38, end - 38);
  return c1 ^ c2 ^ c3;
}

}  // namespace psdb

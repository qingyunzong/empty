#ifndef OBJVERIFY_VERIFIER_COMMON_HPP
#define OBJVERIFY_VERIFIER_COMMON_HPP

#include <cstdint>
#include <optional>

#include "bounded_reader.hpp"

namespace objverify::detail {

// Construct a region guarding against 64-bit multiplication overflow.
[[nodiscard]] inline std::optional<Region>
make_region(std::uint64_t offset, std::uint64_t count,
            std::uint64_t entry_size) noexcept {
  // Both operands fit in 64 bits; widen to 128 bits for the product.
  const __uint128_t bytes =
      static_cast<__uint128_t>(count) * static_cast<__uint128_t>(entry_size);
  const __uint128_t ending =
      static_cast<__uint128_t>(offset) + bytes;
  if (ending > static_cast<__uint128_t>(UINT64_MAX)) {
    return std::nullopt;
  }
  return Region{offset, static_cast<std::uint64_t>(bytes)};
}

[[nodiscard]] inline VerificationReport
fail(Status status, Format format, Endianness endianness,
     Machine machine, std::size_t image_size, const char* detail,
     std::size_t failing_offset = static_cast<std::size_t>(-1)) noexcept {
  VerificationReport report;
  report.status = status;
  report.format = format;
  report.endianness = endianness;
  report.machine = machine;
  report.image_size = image_size;
  report.failing_offset = failing_offset;
  report.detail = detail;
  return report;
}

}  // namespace objverify::detail

#endif  // OBJVERIFY_VERIFIER_COMMON_HPP

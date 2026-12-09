#ifndef OBJVERIFY_VERIFIERS_HPP
#define OBJVERIFY_VERIFIERS_HPP

#include <span>
#include <cstdint>

#include "objverify/object_verifier.hpp"

namespace objverify::detail {

[[nodiscard]] VerificationReport
verify_xcoff64(std::span<const std::uint8_t> image) noexcept;

[[nodiscard]] VerificationReport
verify_ecoff(std::span<const std::uint8_t> image) noexcept;

}  // namespace objverify::detail

#endif  // OBJVERIFY_VERIFIERS_HPP

#pragma once

#include "ikev2/codec.hpp"
#include "ikev2/encoder.hpp"
#include "ikev2/fragment.hpp"

namespace ikev2 {

constexpr const char* library_name() noexcept { return "ikev2-secure-codec"; }
constexpr const char* library_version() noexcept { return "1.0.0"; }

} // namespace ikev2

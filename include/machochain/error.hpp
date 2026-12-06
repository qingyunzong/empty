#pragma once

#include <stdexcept>
#include <string>

namespace machochain {

// Thrown for any malformed or unsafe input: truncated blobs, out-of-bounds
// offsets, ULEB128 overflow, cyclic tries/chains, unresolved symbols and
// chain links that leave their page.
class Error : public std::runtime_error {
public:
    explicit Error(const std::string& message) : std::runtime_error(message) {}
    explicit Error(const char* message) : std::runtime_error(message) {}
};

} // namespace machochain

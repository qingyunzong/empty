#pragma once

#include <stdexcept>
#include <string>

namespace per {

// Exception raised whenever a PER stream is malformed, truncated, or violates
// a runtime schema constraint. The kernel itself is otherwise allocation-light
// and has no third-party dependencies.
class PerError : public std::runtime_error {
public:
    explicit PerError(const std::string& message) : std::runtime_error(message) {}
};

}  // namespace per

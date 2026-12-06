#include "drbdal/types.hpp"

namespace drbdal {

AlError::AlError(const std::string& message)
    : std::runtime_error(message), status_(AlStatus::IoError) {}

AlError::AlError(AlStatus status, const std::string& message)
    : std::runtime_error(message), status_(status) {}

AlStatus AlError::status() const noexcept {
    return status_;
}

}  // namespace drbdal

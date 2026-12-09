#pragma once

#include <cstring>
#include <stdexcept>
#include <string>

namespace mk {

enum class ErrorCode {
    Ok = 0,
    Io,
    InvalidArgument,
    CorruptManifest,
    ChecksumMismatch,
    InvalidPointer,
    NoValidManifest,
    NotFound,
    Busy,
};

class ManifestError : public std::runtime_error {
public:
    ManifestError(ErrorCode code, std::string message, int error_number = 0)
        : std::runtime_error(std::move(message)), code_(code), error_number_(error_number) {}

    ErrorCode code() const noexcept { return code_; }
    int error_number() const noexcept { return error_number_; }

private:
    ErrorCode code_;
    int error_number_;
};

inline ManifestError make_io_error(const std::string& operation, int error_number) {
    return ManifestError(ErrorCode::Io,
                         operation + ": " + std::strerror(error_number),
                         error_number);
}

inline ManifestError corrupt_error(const std::string& message) {
    return ManifestError(ErrorCode::CorruptManifest, message);
}

inline ManifestError checksum_error(const std::string& message) {
    return ManifestError(ErrorCode::ChecksumMismatch, message);
}

}  // namespace mk

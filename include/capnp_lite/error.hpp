#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

namespace capnp_lite {

enum class ErrorCode : std::uint32_t {
  Ok = 0,
  FrameTooSmall,
  BadSegmentCount,
  SegmentOutOfRange,
  PointerOutOfBounds,
  PointerOffsetOutOfRange,
  BadPointerKind,
  BadLandingPad,
  BadCompositeTag,
  InvalidListSize,
  ArithmeticOverflow,
  TraversalLimitExceeded,
  NestingLimitExceeded,
  BadListElement,
  IndexOutOfRange,
  UnsupportedPointer,
};

[[nodiscard]] inline const char* errorCodeName(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::Ok:
      return "Ok";
    case ErrorCode::FrameTooSmall:
      return "FrameTooSmall";
    case ErrorCode::BadSegmentCount:
      return "BadSegmentCount";
    case ErrorCode::SegmentOutOfRange:
      return "SegmentOutOfRange";
    case ErrorCode::PointerOutOfBounds:
      return "PointerOutOfBounds";
    case ErrorCode::PointerOffsetOutOfRange:
      return "PointerOffsetOutOfRange";
    case ErrorCode::BadPointerKind:
      return "BadPointerKind";
    case ErrorCode::BadLandingPad:
      return "BadLandingPad";
    case ErrorCode::BadCompositeTag:
      return "BadCompositeTag";
    case ErrorCode::InvalidListSize:
      return "InvalidListSize";
    case ErrorCode::ArithmeticOverflow:
      return "ArithmeticOverflow";
    case ErrorCode::TraversalLimitExceeded:
      return "TraversalLimitExceeded";
    case ErrorCode::NestingLimitExceeded:
      return "NestingLimitExceeded";
    case ErrorCode::BadListElement:
      return "BadListElement";
    case ErrorCode::IndexOutOfRange:
      return "IndexOutOfRange";
    case ErrorCode::UnsupportedPointer:
      return "UnsupportedPointer";
  }
  return "Unknown";
}

class ValidationError : public std::runtime_error {
 public:
  ValidationError(ErrorCode code, const std::string& message)
      : std::runtime_error(std::string(errorCodeName(code)) + ": " + message),
        code_(code) {}

  [[nodiscard]] ErrorCode code() const noexcept { return code_; }

 private:
  ErrorCode code_;
};

}  // namespace capnp_lite

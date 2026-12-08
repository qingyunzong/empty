#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace atomwal {

// Error codes shared by the codec, storage and recovery kernel.
enum class WalError : std::uint8_t {
  Ok = 0,
  IoError,
  ShortRead,
  BadMagic,
  UnsupportedVersion,
  BadHeaderLength,
  UnsupportedFlags,
  HeaderCrcMismatch,
  PayloadCrcMismatch,
  TruncatedRecord,
  PayloadTooLarge,
  BadEntryEncoding,
  EntryCountMismatch,
  LengthOverflow,
  UnknownOp,
  InvalidArgument,
  SinkFailed,
  CrashInjected,
};

constexpr std::string_view wal_error_message(WalError code) noexcept {
  switch (code) {
    case WalError::Ok: return "ok";
    case WalError::IoError: return "i/o error";
    case WalError::ShortRead: return "short read";
    case WalError::BadMagic: return "bad record magic";
    case WalError::UnsupportedVersion: return "unsupported record version";
    case WalError::BadHeaderLength: return "unexpected header length";
    case WalError::UnsupportedFlags: return "unsupported record flags";
    case WalError::HeaderCrcMismatch: return "header segment checksum mismatch";
    case WalError::PayloadCrcMismatch: return "payload segment checksum mismatch";
    case WalError::TruncatedRecord: return "record truncated at log tail";
    case WalError::PayloadTooLarge: return "payload exceeds configured limit";
    case WalError::BadEntryEncoding: return "malformed batch entry encoding";
    case WalError::EntryCountMismatch: return "decoded entry count does not match header";
    case WalError::LengthOverflow: return "length field overflow";
    case WalError::UnknownOp: return "unknown entry operation";
    case WalError::InvalidArgument: return "invalid argument";
    case WalError::SinkFailed: return "state machine sink rejected batch";
    case WalError::CrashInjected: return "crash injection interrupted write";
  }
  return "unknown error";
}

// Minimal status object. The core kernel never throws for expected failure
// paths so it can be built with -fno-exceptions.
struct Status {
  WalError code = WalError::Ok;
  std::string message;

  Status() = default;
  Status(WalError error_code, std::string detail = {})
      : code(error_code), message(std::move(detail)) {}

  [[nodiscard]] bool ok() const noexcept { return code == WalError::Ok; }
  [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

  static Status success() { return Status{}; }

  static Status failure(WalError code, std::string detail = {}) {
    return Status{code, std::move(detail)};
  }
};

}  // namespace atomwal

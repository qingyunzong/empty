#pragma once

#include <string>
#include <utility>

namespace titan {

enum class StatusCode {
  Ok = 0,
  InvalidArgument,
  NotFound,
  Corruption,
  IoError,
  AlreadyExists,
  Busy,
  NotSupported
};

class Status {
 public:
  Status() : code_(StatusCode::Ok) {}

  static Status OK() { return Status(); }
  static Status InvalidArgument(std::string message) {
    return Status(StatusCode::InvalidArgument, std::move(message));
  }
  static Status NotFound(std::string message) {
    return Status(StatusCode::NotFound, std::move(message));
  }
  static Status Corruption(std::string message) {
    return Status(StatusCode::Corruption, std::move(message));
  }
  static Status IoError(std::string message) {
    return Status(StatusCode::IoError, std::move(message));
  }
  static Status AlreadyExists(std::string message) {
    return Status(StatusCode::AlreadyExists, std::move(message));
  }
  static Status Busy(std::string message) {
    return Status(StatusCode::Busy, std::move(message));
  }
  static Status NotSupported(std::string message) {
    return Status(StatusCode::NotSupported, std::move(message));
  }

  bool ok() const { return code_ == StatusCode::Ok; }
  StatusCode code() const { return code_; }
  const std::string& message() const { return message_; }

  std::string ToString() const;

 private:
  Status(StatusCode code, std::string message)
      : code_(code), message_(std::move(message)) {}

  StatusCode code_;
  std::string message_;
};

}  // namespace titan

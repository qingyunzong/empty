#pragma once

#include <optional>
#include <string>
#include <utility>

namespace sstable {

enum class StatusCode {
  Ok,
  InvalidArgument,
  Corruption,
  NotFound,
  NotImplemented,
};

class Status {
 public:
  Status() = default;
  Status(StatusCode code, std::string message)
      : code_(code), message_(std::move(message)) {}

  static Status Ok() { return Status(); }
  static Status InvalidArgument(std::string message) {
    return Status(StatusCode::InvalidArgument, std::move(message));
  }
  static Status Corruption(std::string message) {
    return Status(StatusCode::Corruption, std::move(message));
  }
  static Status NotFound(std::string message) {
    return Status(StatusCode::NotFound, std::move(message));
  }

  bool ok() const { return code_ == StatusCode::Ok; }
  StatusCode code() const { return code_; }
  const std::string& message() const { return message_; }
  std::string ToString() const {
    if (ok()) return "OK";
    return message_.empty() ? "error" : message_;
  }

 private:
  StatusCode code_ = StatusCode::Ok;
  std::string message_;
};

template <typename T>
class Result {
 public:
  explicit Result(T value) : value_(std::move(value)) {}
  explicit Result(Status status) : status_(std::move(status)) {}

  bool ok() const { return status_.ok(); }
  const Status& status() const { return status_; }

  const T& value() const { return *value_; }
  T& value() { return *value_; }
  T Take() { return std::move(*value_); }

  const T* operator->() const { return &*value_; }
  T* operator->() { return &*value_; }
  const T& operator*() const { return *value_; }
  T& operator*() { return *value_; }

 private:
  Status status_;
  std::optional<T> value_;
};

}  // namespace sstable

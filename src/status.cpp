#include "titan/status.h"

namespace titan {

std::string Status::ToString() const {
  const char* name = "Ok";
  switch (code_) {
    case StatusCode::Ok:
      name = "Ok";
      break;
    case StatusCode::InvalidArgument:
      name = "InvalidArgument";
      break;
    case StatusCode::NotFound:
      name = "NotFound";
      break;
    case StatusCode::Corruption:
      name = "Corruption";
      break;
    case StatusCode::IoError:
      name = "IoError";
      break;
    case StatusCode::AlreadyExists:
      name = "AlreadyExists";
      break;
    case StatusCode::Busy:
      name = "Busy";
      break;
    case StatusCode::NotSupported:
      name = "NotSupported";
      break;
  }
  if (message_.empty()) {
    return name;
  }
  return std::string(name) + ": " + message_;
}

}  // namespace titan

#include "psdb/tablespace.h"

#include <cerrno>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace psdb {

Tablespace::~Tablespace() noexcept { close(); }

Tablespace::Tablespace(Tablespace&& other) noexcept {
  fd_ = other.fd_;
  page_size_ = other.page_size_;
  file_size_ = other.file_size_;
  page_count_ = other.page_count_;
  path_ = std::move(other.path_);
  other.fd_ = -1;
  other.page_size_ = 16384;
  other.file_size_ = 0;
  other.page_count_ = 0;
  other.path_.clear();
}

Tablespace& Tablespace::operator=(Tablespace&& other) noexcept {
  if (this != &other) {
    close();
    fd_ = other.fd_;
    page_size_ = other.page_size_;
    file_size_ = other.file_size_;
    page_count_ = other.page_count_;
    path_ = std::move(other.path_);
    other.fd_ = -1;
    other.page_size_ = 16384;
    other.file_size_ = 0;
    other.page_count_ = 0;
    other.path_.clear();
  }
  return *this;
}

void Tablespace::close() noexcept {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  file_size_ = 0;
  page_count_ = 0;
  path_.clear();
}

Status Tablespace::open(const std::string& path,
                        std::uint32_t page_size) noexcept {
  close();
  if (!is_supported_page_size(page_size)) {
    return status_error(ErrorCode::bad_page_size, 0, page_size);
  }
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return status_error(ErrorCode::io_error, 0,
                        static_cast<std::uint32_t>(errno));
  }

  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size < 0) {
    ::close(fd);
    return status_error(ErrorCode::io_error, 0,
                        static_cast<std::uint32_t>(errno));
  }
  if (static_cast<std::uint64_t>(st.st_size) < page_size) {
    ::close(fd);
    return status_error(ErrorCode::file_too_small, 0,
                        static_cast<std::uint32_t>(st.st_size));
  }

  fd_ = fd;
  page_size_ = page_size;
  file_size_ = static_cast<std::uint64_t>(st.st_size);
  page_count_ = file_size_ / page_size;
  path_ = path;
  return status_ok();
}

Status Tablespace::read_page(std::uint64_t page_no,
                             MutableByteView out) const noexcept {
  if (fd_ < 0) {
    return status_error(ErrorCode::invalid_argument);
  }
  if (page_no >= page_count_) {
    return status_error(ErrorCode::bad_page_number, 0,
                        static_cast<std::uint32_t>(page_no));
  }
  if (out.size() < page_size_) {
    return status_error(ErrorCode::short_buffer, 0,
                        static_cast<std::uint32_t>(out.size()));
  }

  const std::uint64_t file_offset = page_no * page_size_;
  std::size_t done = 0;
  while (done < page_size_) {
    const ssize_t n = ::pread(fd_, out.data() + done, page_size_ - done,
                              static_cast<off_t>(file_offset + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      return status_error(ErrorCode::io_error,
                          static_cast<std::uint32_t>(file_offset + done),
                          static_cast<std::uint32_t>(errno));
    }
    if (n == 0) {
      return status_error(ErrorCode::io_error,
                          static_cast<std::uint32_t>(file_offset + done));
    }
    done += static_cast<std::size_t>(n);
  }
  return status_ok();
}

Status Tablespace::verify_page(std::uint64_t page_no, VerifyOptions options,
                               MutableByteView scratch,
                               PageVerification& out) const noexcept {
  const Status rs = read_page(page_no, scratch);
  if (!rs.ok()) return rs;
  if (options.expected_page_no == 0xFFFFFFFFu) {
    options.expected_page_no = static_cast<std::uint32_t>(page_no);
  }
  return psdb::verify_page(ByteView(scratch.data(), page_size_), options, out);
}

}  // namespace psdb

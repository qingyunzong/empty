#ifndef PSDB_TABLESPACE_H
#define PSDB_TABLESPACE_H

#include <cstdint>
#include <span>
#include <string>

#include "psdb/bytes.h"
#include "psdb/page.h"
#include "psdb/status.h"

namespace psdb {

/**
 * Read-only, descriptor-backed tablespace reader.  Pages are fetched with
 * pread into caller-owned buffers, so the library owns no page cache and can
 * be embedded in a larger extractor.
 */
class Tablespace {
 public:
  Tablespace() noexcept = default;
  ~Tablespace() noexcept;

  Tablespace(const Tablespace&) = delete;
  Tablespace& operator=(const Tablespace&) = delete;
  Tablespace(Tablespace&& other) noexcept;
  Tablespace& operator=(Tablespace&& other) noexcept;

  [[nodiscard]] Status open(const std::string& path,
                            std::uint32_t page_size = 16384) noexcept;
  void close() noexcept;

  [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }
  [[nodiscard]] std::uint32_t page_size() const noexcept { return page_size_; }
  [[nodiscard]] std::uint64_t page_count() const noexcept { return page_count_; }
  [[nodiscard]] std::uint64_t file_size() const noexcept { return file_size_; }
  [[nodiscard]] const std::string& path() const noexcept { return path_; }

  [[nodiscard]] Status read_page(std::uint64_t page_no,
                                 MutableByteView out) const noexcept;

  [[nodiscard]] Status verify_page(std::uint64_t page_no, VerifyOptions options,
                                   MutableByteView scratch,
                                   PageVerification& out) const noexcept;

 private:
  int fd_ = -1;
  std::uint32_t page_size_ = 16384;
  std::uint64_t file_size_ = 0;
  std::uint64_t page_count_ = 0;
  std::string path_{};
};

}  // namespace psdb

#endif  // PSDB_TABLESPACE_H

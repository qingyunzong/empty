#pragma once

#include <cstddef>
#include <cstdint>

namespace titan {

// CRC32C (Castagnoli, polynomial 0x82F63B78 reflected).
// The one-shot result for the ASCII string "123456789" is 0xE3069283.
class Crc32C {
 public:
  static uint32_t Compute(const void* data, std::size_t length);

  // Streaming hasher. The running state uses the same convention as Compute:
  // initialize with the default constructor, Update any number of buffers,
  // then Finalize to obtain the checksum.
  class Hasher {
   public:
    Hasher() = default;

    void Update(const void* data, std::size_t length);
    uint32_t Final() const;

   private:
    uint32_t state_ = 0xFFFFFFFFU;
  };
};

}  // namespace titan

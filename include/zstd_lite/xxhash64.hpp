#ifndef ZSTD_LITE_XXHASH64_HPP
#define ZSTD_LITE_XXHASH64_HPP

#include <cstddef>
#include <cstdint>

namespace zstd_lite {

// Incremental xxHash64 with seed 0, matching the checksum used by Zstandard.
class XxHash64 {
public:
    XxHash64();
    void reset();
    void update(const void* data, std::size_t size);
    std::uint64_t digest() const;

private:
    void consume_block(const std::uint8_t* block);
    std::uint64_t v_[4];
    std::uint64_t length_;
    std::uint8_t buffer_[32];
    std::size_t buffered_;
};

std::uint64_t xxhash64(const void* data, std::size_t size);

}  // namespace zstd_lite

#endif

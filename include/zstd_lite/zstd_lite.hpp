#ifndef ZSTD_LITE_ZSTD_LITE_HPP
#define ZSTD_LITE_ZSTD_LITE_HPP

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "zstd_lite/common.hpp"

namespace zstd_lite {

constexpr std::uint32_t kZstdMagic = 0xFD2FB528U;

struct CompressOptions {
    bool checksum = true;
    std::size_t block_size = 1U << 16;
    unsigned max_chain = 32;
    bool use_rle_blocks = true;
};

struct DecompressOptions {
    bool verify_checksum = true;
    std::size_t max_output_size = std::numeric_limits<std::size_t>::max();
};

bool compress(const void* source, std::size_t size,
              std::vector<std::uint8_t>& output,
              const CompressOptions& options = CompressOptions(),
              Error* error = nullptr);

bool decompress(const void* source, std::size_t size,
                std::vector<std::uint8_t>& output,
                const DecompressOptions& options = DecompressOptions(),
                Error* error = nullptr);

}  // namespace zstd_lite

#endif

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <system_error>

namespace f2fsro {

class RandomReader {
public:
    virtual ~RandomReader() = default;

    // Reads exactly size bytes at byte offset. A short read must return an
    // std::error_code; it must not throw or leave destination partially relied on.
    virtual std::error_code read(uint64_t offset, std::span<std::byte> dst) = 0;

    // Total image size in bytes. SIZE_MAX means "unknown / not seekable".
    virtual uint64_t size() const noexcept { return SIZE_MAX; }

    // Optional fast path. The default deliberately remains purely virtual-call
    // free for embedders which only implement read().
    virtual std::error_code read_blocks(uint64_t first_block,
                                        std::span<std::byte> dst,
                                        uint32_t block_size) {
        if (block_size == 0 || dst.size() % block_size != 0) {
            return std::make_error_code(std::errc::invalid_argument);
        }
        for (size_t done = 0; done < dst.size(); done += block_size) {
            if (block_size != 0 &&
                first_block >
                    (std::numeric_limits<uint64_t>::max() - done) / block_size) {
                return std::make_error_code(std::errc::value_too_large);
            }
            if (auto ec = read((first_block * block_size) + done,
                               dst.subspan(done, block_size));
                ec) {
                return ec;
            }
        }
        return {};
    }
};

}  // namespace f2fsro

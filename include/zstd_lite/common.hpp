#ifndef ZSTD_LITE_COMMON_HPP
#define ZSTD_LITE_COMMON_HPP

#include <cstddef>
#include <string>

namespace zstd_lite {

struct Error {
    std::string message;
    std::size_t offset = 0;

    void set(std::string text, std::size_t at = 0) {
        message = std::move(text);
        offset = at;
    }
};

}  // namespace zstd_lite

#endif

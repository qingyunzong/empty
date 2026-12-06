#include "bcache/bcache.hpp"

namespace bcache {

const char* build_identity() noexcept {
    return library_version();
}

} // namespace bcache

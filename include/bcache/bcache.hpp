#pragma once

#include "bcache/bplus_tree.hpp"
#include "bcache/bucket_table.hpp"
#include "bcache/cache_engine.hpp"
#include "bcache/dirty_scanner.hpp"
#include "bcache/pi_controller.hpp"
#include "bcache/priority_allocator.hpp"
#include "bcache/block_device.hpp"
#include "bcache/types.hpp"

namespace bcache {

inline const char* library_version() noexcept {
    return "bcache-cpp17-1.0.0";
}

} // namespace bcache

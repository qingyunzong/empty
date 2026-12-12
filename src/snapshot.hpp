#pragma once

#include "storage.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace gpi::detail {

struct Snapshot {
    std::uint64_t sequence = 0;
    PrimaryTable primary;
};

void writeSnapshot(const std::string& directory, std::uint64_t sequence,
                   const PrimaryTable& primary, bool fsync);

std::optional<Snapshot> loadSnapshot(const std::string& directory);

}  // namespace gpi::detail

#pragma once

#include <cstdint>
#include <vector>

namespace hexalloc {

struct Extent {
  uint64_t offset = 0;
  uint64_t length = 0;
};

using ExtentVector = std::vector<Extent>;

}  // namespace hexalloc

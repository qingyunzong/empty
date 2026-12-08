#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "fs_types.hpp"

namespace su {

// Result of an *offline* consistency audit.  The audit only reads the bytes
// that are presently durable on the simulated device; it never consults the
// page cache or the dependency graph.  Calling it after every simulated
// block write therefore models an immediate power loss at that instant.
struct AuditReport {
  bool ok{true};
  uint64_t danglingDirEntries{0};
  uint64_t danglingBlockPointers{0};
  uint64_t doubleAllocatedBlocks{0};
  uint64_t linkCountTooLow{0};
  uint64_t orphanBlocks{0};
  uint64_t orphanInodes{0};
  uint64_t malformed{0};
  std::vector<std::string> issues;

  std::string summary() const;
};

AuditReport auditImage(const std::vector<uint8_t>& image,
                       uint32_t totalBlocks = kTotalBlocks);

}  // namespace su

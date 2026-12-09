// SPDX-License-Identifier: MIT
//
// Minimal embedding example: validate an in-memory MRT snapshot buffer and
// report the first boundary/binding violation, if any.
#include "mrt_audit/mrt_audit.hpp"

#include <cstdio>

bool audit_snapshot(const unsigned char* data, std::size_t size) {
    const mrt_audit::Result result = mrt_audit::validate(data, size);
    if (!result.ok()) {
        std::fprintf(stderr, "MRT audit failed: %s at byte %zu (record %llu)\n",
                     mrt_audit::error_name(result.error).data(), result.offset,
                     static_cast<unsigned long long>(result.record_index));
        return false;
    }
    std::printf("audited %llu bytes, %llu RIB entries, %llu attributes\n",
                static_cast<unsigned long long>(result.stats.bytes_scanned),
                static_cast<unsigned long long>(result.stats.rib_entries),
                static_cast<unsigned long long>(result.stats.path_attributes));
    return true;
}

int main() {
    // An empty buffer is a trivially valid (empty) snapshot.
    return audit_snapshot(nullptr, 0) ? 0 : 1;
}

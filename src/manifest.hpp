#pragma once

#include "segdir_internal.hpp"

namespace segdir::detail {

struct ManifestSegment {
    SegmentInfo info;
    std::vector<uint8_t> bitmap;
    uint64_t deleted_count = 0;
};

struct Manifest {
    uint32_t version = kFormatVersion;
    uint64_t generation = 0;
    uint64_t base_wal_seq = 0; // first WAL generation after this snapshot
    uint64_t next_segment_id = 1;
    uint64_t next_lsn = 1;
    std::vector<ManifestSegment> segments;
};

std::vector<uint8_t> encodeManifest(const Manifest& m);

// Parses and validates one manifest file. Throws Error on corruption.
Manifest decodeManifest(std::span<const uint8_t> raw);

std::string manifestFileName(uint64_t generation);

// Returns the generation of the highest valid manifest in dir, or 0 if none.
uint64_t findLatestManifest(const std::string& dir);

// Writes manifest-<generation> via a temp file + atomic durable rename.
void writeManifestAtomic(const std::string& dir, const Manifest& m,
                         bool sync_directory);

} // namespace segdir::detail

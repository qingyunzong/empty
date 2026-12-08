#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "lsfs/metadata.hpp"

namespace lsfs {

constexpr std::uint8_t KIND_DIRECTORY = 1;
constexpr std::uint8_t KIND_FILE = 2;
constexpr std::uint32_t NO_DATA_BLOCK = 0xFFFFFFFFu;

// Logical directory entry carried inside a TAG_UPSERT payload.  The same
// record describes a child directory (its metadata-pair head blocks) or a
// regular file (its CTZ chain head and size).
struct EntryRecord {
    std::uint32_t inode = 0;
    std::uint8_t kind = 0;
    std::string name;

    // kind == KIND_DIRECTORY
    std::uint32_t dirBlock0 = 0;
    std::uint32_t dirBlock1 = 0;

    // kind == KIND_FILE
    std::uint32_t size = 0;
    std::uint32_t headBlock = NO_DATA_BLOCK;
    std::uint32_t headOrdinal = 0;
    bool hasHead = false;
};

std::vector<std::uint8_t> encodeEntryPayload(const EntryRecord& entry);
bool decodeEntryPayload(const std::vector<std::uint8_t>& payload,
                         EntryRecord& entry);

Tag makeEntryTag(const EntryRecord& entry);

// Directory-aware compaction fold: replay UPSERT/DELETE tags keyed by inode
// and return the latest UPSERT tag for every live entry.
std::vector<Tag> foldDirectoryTags(const std::vector<Tag>& history);

}  // namespace lsfs

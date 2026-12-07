#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "yaffs2lite/nand.hpp"

namespace yaffs2lite {

// Header types stored on chunk_id == 0 pages.
enum class HeaderType : uint32_t {
    Create = 1,    // object creation (name + initial length 0)
    Rename = 2,    // new name
    Truncate = 3,  // authoritative object length
    Delete = 4,    // deletion tombstone
};

// Serialized object header (52 bytes, fits in one data page).
struct ObjectHeader {
    static constexpr uint32_t kMaxNameLength = 31;

    HeaderType type = HeaderType::Create;
    uint32_t obj_id = 0;
    uint32_t length = 0;
    char name[kMaxNameLength + 1] = {};

    static constexpr std::size_t kSerializedSize = 52;
    void serialize(uint8_t out[kSerializedSize]) const;
    static ObjectHeader deserialize(const uint8_t in[kSerializedSize]);
};

class YaffsError : public std::runtime_error {
public:
    explicit YaffsError(const std::string& message)
        : std::runtime_error(message) {}
};

struct FsStats {
    uint32_t total_blocks = 0;
    uint32_t bad_blocks = 0;
    uint32_t free_blocks = 0;       // fully erased blocks
    uint32_t used_blocks = 0;       // blocks holding valid pages
    uint32_t gc_runs = 0;
    uint32_t relocations = 0;       // bad-block page migrations
    uint32_t next_seq_num = 0;
    uint32_t next_obj_id = 0;
    uint32_t object_count = 0;
    uint64_t valid_pages = 0;
    uint64_t total_used_pages = 0;
};

// YAFFS2-style log-structured flash file system kernel.
//
// Every mutation appends one or more tagged pages to the current active
// block. When the active block fills, a freshly erased block is allocated
// and tagged with the next monotonically increasing sequence number.
// Remount rebuilds all state purely from OOB tags by replaying blocks in
// descending sequence number and pages backwards inside each block.
class YaffsFS {
public:
    explicit YaffsFS(NandSim& nand);

    // Erase every usable block and start with an empty file system.
    void format();

    // Rebuild state from the on-flash contents (crash-safe mount).
    void mount();

    uint32_t create(const std::string& name);
    bool rename(uint32_t obj_id, const std::string& new_name);
    bool unlink(uint32_t obj_id);
    bool exists(uint32_t obj_id) const;

    // Write data at an absolute byte offset; the object grows as needed.
    void write(uint32_t obj_id, uint32_t offset, const uint8_t* data,
               std::size_t length);

    // Read up to length bytes from offset; returns bytes actually read.
    std::size_t read(uint32_t obj_id, uint32_t offset, uint8_t* buffer,
                     std::size_t length) const;

    // Set a new authoritative length, dropping any content past it.
    void truncate(uint32_t obj_id, uint32_t new_length);

    uint32_t objectSize(uint32_t obj_id) const;
    std::string objectName(uint32_t obj_id) const;
    std::vector<uint32_t> listObjects() const;

    // Garbage collection: one victim block per call / run until targets met.
    bool gcOnce();
    void collectGarbage(uint32_t desired_free_blocks = 1);

    FsStats stats() const;

    // Test helpers.
    uint32_t activeBlockForTest() const { return active_block_; }
    uint32_t nextSeqForTest() const { return next_seq_; }
    uint32_t liveChunksForTest(uint32_t obj_id) const;

private:
    struct ChunkLocation {
        uint32_t block;
        uint32_t page;
        bool operator==(const ChunkLocation& other) const {
            return block == other.block && page == other.page;
        }
    };

    struct ObjectInfo {
        uint32_t id = 0;
        std::string name;
        uint32_t length = 0;
        bool deleted = false;
        std::map<uint32_t, ChunkLocation> chunks; // chunk_id -> location
        ChunkLocation header{};
        bool has_header = false;
    };

    struct BlockInfo {
        uint32_t seq_num = 0; // 0 == free/erased
        uint32_t next_page = 0;
        bool is_free = true;
        bool sealed = false; // active blocks are open; GC targets are sealed
    };

    void requireMounted() const;
    ObjectInfo& requireObject(uint32_t obj_id);
    const ObjectInfo& requireObjectConst(uint32_t obj_id) const;

    uint32_t takeFreeBlock();
    void ensureActiveBlock();
    void appendPage(const std::vector<uint8_t>& data, const Tag& tag,
                    ChunkLocation& out_location);
    void relocateBadActiveBlock(uint32_t bad_block);

    void writeHeader(ObjectInfo& object, HeaderType type);
    void commitHeader(ObjectInfo& object, const ObjectHeader& header,
                      ChunkLocation location);
    void commitDataChunk(ObjectInfo& object, uint32_t chunk_id,
                         ChunkLocation location);

    bool pageIsLive(uint32_t block, uint32_t page, const Tag& tag) const;
    int selectVictimBlock() const;
    void replayMount();

    NandSim& nand_;
    bool mounted_ = false;
    uint32_t next_seq_ = 1;
    uint32_t next_obj_id_ = 1;
    uint32_t active_block_ = UINT32_MAX;
    uint32_t gc_runs_ = 0;
    uint32_t relocations_ = 0;

    std::vector<BlockInfo> blocks_;
    std::map<uint32_t, ObjectInfo> objects_;
};

} // namespace yaffs2lite

#include "yaffs2lite/yaffs2.hpp"

#include <algorithm>
#include <climits>
#include <cstring>
#include <limits>

namespace yaffs2lite {

namespace {

void putU32(uint8_t* out, uint32_t value) {
    out[0] = static_cast<uint8_t>(value);
    out[1] = static_cast<uint8_t>(value >> 8);
    out[2] = static_cast<uint8_t>(value >> 16);
    out[3] = static_cast<uint8_t>(value >> 24);
}

uint32_t getU32(const uint8_t* in) {
    return static_cast<uint32_t>(in[0]) |
           (static_cast<uint32_t>(in[1]) << 8) |
           (static_cast<uint32_t>(in[2]) << 16) |
           (static_cast<uint32_t>(in[3]) << 24);
}

} // namespace

void ObjectHeader::serialize(uint8_t out[kSerializedSize]) const {
    std::memset(out, 0, kSerializedSize);
    putU32(out + 0, static_cast<uint32_t>(type));
    putU32(out + 4, obj_id);
    putU32(out + 8, length);
    std::size_t name_length =
        std::min(std::strlen(name), static_cast<std::size_t>(kMaxNameLength));
    std::memcpy(out + 12, name, name_length);
}

ObjectHeader ObjectHeader::deserialize(const uint8_t in[kSerializedSize]) {
    ObjectHeader header;
    header.type = static_cast<HeaderType>(getU32(in + 0));
    header.obj_id = getU32(in + 4);
    header.length = getU32(in + 8);
    std::memcpy(header.name, in + 12, kMaxNameLength);
    header.name[kMaxNameLength] = '\0';
    return header;
}

YaffsFS::YaffsFS(NandSim& nand) : nand_(nand) {
    blocks_.resize(nand_.geometry().num_blocks);
}

void YaffsFS::requireMounted() const {
    if (!mounted_) {
        throw YaffsError("file system is not mounted");
    }
}

YaffsFS::ObjectInfo& YaffsFS::requireObject(uint32_t obj_id) {
    auto it = objects_.find(obj_id);
    if (it == objects_.end() || it->second.deleted) {
        throw YaffsError("object id does not exist");
    }
    return it->second;
}

const YaffsFS::ObjectInfo&
YaffsFS::requireObjectConst(uint32_t obj_id) const {
    auto it = objects_.find(obj_id);
    if (it == objects_.end() || it->second.deleted) {
        throw YaffsError("object id does not exist");
    }
    return it->second;
}

void YaffsFS::format() {
    objects_.clear();
    blocks_.assign(nand_.geometry().num_blocks, BlockInfo{});
    for (uint32_t block = 0; block < nand_.geometry().num_blocks; ++block) {
        if (nand_.isBadBlock(block)) {
            blocks_[block].is_free = false;
            continue;
        }
        NandStatus status = nand_.eraseBlock(block);
        if (status != NandStatus::Ok && status != NandStatus::BadBlock) {
            throw YaffsError("format: erase failed");
        }
    }
    next_seq_ = 1;
    next_obj_id_ = 1;
    active_block_ = UINT32_MAX;
    gc_runs_ = 0;
    relocations_ = 0;
    mounted_ = true;
}

uint32_t YaffsFS::takeFreeBlock() {
    for (uint32_t block = 0; block < blocks_.size(); ++block) {
        if (blocks_[block].is_free && !nand_.isBadBlock(block)) {
            return block;
        }
    }
    throw YaffsError("no free erase block available");
}

bool YaffsFS::exists(uint32_t obj_id) const {
    requireMounted();
    auto it = objects_.find(obj_id);
    return it != objects_.end() && !it->second.deleted;
}

uint32_t YaffsFS::objectSize(uint32_t obj_id) const {
    requireMounted();
    return requireObjectConst(obj_id).length;
}

std::string YaffsFS::objectName(uint32_t obj_id) const {
    requireMounted();
    return requireObjectConst(obj_id).name;
}

std::vector<uint32_t> YaffsFS::listObjects() const {
    requireMounted();
    std::vector<uint32_t> result;
    for (const auto& entry : objects_) {
        if (!entry.second.deleted) {
            result.push_back(entry.first);
        }
    }
    return result;
}

uint32_t YaffsFS::liveChunksForTest(uint32_t obj_id) const {
    auto it = objects_.find(obj_id);
    if (it == objects_.end()) {
        return 0;
    }
    return static_cast<uint32_t>(it->second.chunks.size());
}

void YaffsFS::ensureActiveBlock() {
    const uint32_t pages_per_block = nand_.geometry().pages_per_block;
    if (active_block_ != UINT32_MAX &&
        blocks_[active_block_].next_page < pages_per_block) {
        return;
    }
    if (active_block_ != UINT32_MAX) {
        // Any block we stop appending to is sealed and becomes a GC
        // candidate, even if it never reached its last page.
        blocks_[active_block_].sealed = true;
    }

    auto count_free = [&]() {
        uint32_t free_count = 0;
        for (uint32_t block = 0; block < blocks_.size(); ++block) {
            if (blocks_[block].is_free && !nand_.isBadBlock(block)) {
                ++free_count;
            }
        }
        return free_count;
    };

    // Reclaim space before the very last erased block is consumed so GC
    // always keeps scratch blocks available for GC and bad-block rescue.
    while (count_free() < 3) {
        if (!gcOnce()) {
            break;
        }
    }

    uint32_t block = takeFreeBlock();
    blocks_[block].seq_num = next_seq_++;
    blocks_[block].next_page = 0;
    blocks_[block].is_free = false;
    blocks_[block].sealed = false;
    active_block_ = block;
}

bool YaffsFS::pageIsLive(uint32_t block, uint32_t page,
                         const Tag& tag) const {
    auto it = objects_.find(tag.obj_id);
    if (it == objects_.end()) {
        return false;
    }
    const ObjectInfo& object = it->second;
    ChunkLocation here{block, page};
    if (tag.chunk_id == 0) {
        // Tombstones are reclaimed with the block; data chunks of deleted
        // objects were already dropped when the delete header was written.
        return !object.deleted && object.has_header &&
               object.header == here;
    }
    auto chunk_it = object.chunks.find(tag.chunk_id);
    return chunk_it != object.chunks.end() && chunk_it->second == here;
}

void YaffsFS::relocateBadActiveBlock(uint32_t bad_block) {
    const uint32_t page_count = blocks_[bad_block].next_page;

    // Phase 1: snapshot every still-readable live page before touching
    // block maps. Destinations that fail programming are abandoned and
    // retried from the beginning of the snapshot.
    struct SnapshotPage {
        std::vector<uint8_t> data;
        Tag tag;
        ChunkLocation old_location;
    };
    std::vector<SnapshotPage> snapshot;
    for (uint32_t source_page = 0; source_page < page_count; ++source_page) {
        std::vector<uint8_t> data;
        Tag tag;
        if (nand_.readPage(bad_block, source_page, data, tag) !=
            NandStatus::Ok) {
            continue;
        }
        if (!pageIsLive(bad_block, source_page, tag)) {
            continue;
        }
        snapshot.push_back(
            SnapshotPage{std::move(data), tag,
                         ChunkLocation{bad_block, source_page}});
    }

    uint32_t dest = takeFreeBlock();
    blocks_[dest].seq_num = next_seq_++;
    blocks_[dest].next_page = 0;
    blocks_[dest].is_free = false;
    blocks_[dest].sealed = false;
    uint32_t dest_page = 0;

    for (const SnapshotPage& snapshot_page : snapshot) {
        Tag tag = snapshot_page.tag;
        tag.seq_num = blocks_[dest].seq_num;
        NandStatus status =
            nand_.programPage(dest, dest_page, snapshot_page.data, tag);
        if (status == NandStatus::BadBlock) {
            blocks_[dest].seq_num = 0;
            blocks_[dest].next_page = 0;
            blocks_[dest].is_free = false; // NandSim marked it bad
            blocks_[dest].sealed = false;
            dest = takeFreeBlock();
            blocks_[dest].seq_num = next_seq_++;
            blocks_[dest].next_page = 0;
            blocks_[dest].is_free = false;
            blocks_[dest].sealed = false;
            dest_page = 0;
            for (const SnapshotPage& restart_page : snapshot) {
                Tag restart_tag = restart_page.tag;
                restart_tag.seq_num = blocks_[dest].seq_num;
                NandStatus restart_status = nand_.programPage(
                    dest, dest_page, restart_page.data, restart_tag);
                if (restart_status != NandStatus::Ok) {
                    throw YaffsError("bad block relocation exhausted spares");
                }
                ++dest_page;
            }
            break;
        }
        if (status != NandStatus::Ok) {
            throw YaffsError("bad block relocation: program rejected");
        }
        ++dest_page;
    }

    // Phase 2: repoint all logical locations to the new pages.
    dest_page = 0;
    for (const SnapshotPage& snapshot_page : snapshot) {
        ChunkLocation new_location{dest, dest_page++};
        auto object_it = objects_.find(snapshot_page.tag.obj_id);
        if (object_it == objects_.end()) {
            continue;
        }
        ObjectInfo& object = object_it->second;
        if (snapshot_page.tag.chunk_id == 0) {
            if (object.has_header &&
                object.header == snapshot_page.old_location) {
                object.header = new_location;
            }
        } else {
            auto chunk_it =
                object.chunks.find(snapshot_page.tag.chunk_id);
            if (chunk_it != object.chunks.end() &&
                chunk_it->second == snapshot_page.old_location) {
                chunk_it->second = new_location;
            }
        }
        ++relocations_;
    }

    blocks_[dest].next_page = dest_page;
    blocks_[bad_block].seq_num = 0; // stays marked bad in NandSim
    blocks_[bad_block].is_free = false;
    active_block_ = dest;
}

void YaffsFS::appendPage(const std::vector<uint8_t>& data, const Tag& tag,
                         ChunkLocation& out_location) {
    requireMounted();
    for (uint32_t attempts = 0; attempts <= blocks_.size(); ++attempts) {
        ensureActiveBlock();
        uint32_t block = active_block_;
        uint32_t page_index = blocks_[block].next_page;

        Tag programmed_tag = tag;
        programmed_tag.seq_num = blocks_[block].seq_num;
        NandStatus status =
            nand_.programPage(block, page_index, data, programmed_tag);
        if (status == NandStatus::Ok) {
            ++blocks_[block].next_page;
            out_location = ChunkLocation{block, page_index};
            return;
        }
        if (status == NandStatus::BadBlock) {
            relocateBadActiveBlock(block);
            continue;
        }
        throw YaffsError("page program rejected by NAND");
    }
    throw YaffsError("no healthy block left for programming");
}

void YaffsFS::commitHeader(ObjectInfo& object, const ObjectHeader& header,
                           ChunkLocation location) {
    object.header = location;
    object.has_header = true;
    object.name = header.name;
    object.length = header.length;
    object.deleted = (header.type == HeaderType::Delete);
    if (object.deleted) {
        object.chunks.clear();
    }
}

void YaffsFS::writeHeader(ObjectInfo& object, HeaderType type) {
    ObjectHeader header;
    header.type = type;
    header.obj_id = object.id;
    header.length = object.length;
    std::memset(header.name, 0, sizeof(header.name));
    std::strncpy(header.name, object.name.c_str(),
                 ObjectHeader::kMaxNameLength);

    std::vector<uint8_t> page(nand_.geometry().page_size, 0xFF);
    header.serialize(page.data());

    Tag tag;
    tag.obj_id = object.id;
    tag.chunk_id = 0;
    tag.n_bytes = ObjectHeader::kSerializedSize;

    ChunkLocation location;
    nand_.beginAtomicGroup();
    appendPage(page, tag, location);
    nand_.endAtomicGroup();
    commitHeader(object, header, location);
}

uint32_t YaffsFS::create(const std::string& name) {
    requireMounted();
    if (name.empty() || name.size() > ObjectHeader::kMaxNameLength) {
        throw YaffsError("invalid object name");
    }
    ObjectInfo object;
    object.id = next_obj_id_++;
    object.name = name;
    uint32_t id = object.id;
    objects_.emplace(id, std::move(object));
    writeHeader(objects_.find(id)->second, HeaderType::Create);
    return id;
}

bool YaffsFS::rename(uint32_t obj_id, const std::string& new_name) {
    requireMounted();
    if (new_name.empty() ||
        new_name.size() > ObjectHeader::kMaxNameLength) {
        throw YaffsError("invalid object name");
    }
    auto it = objects_.find(obj_id);
    if (it == objects_.end() || it->second.deleted) {
        return false;
    }
    it->second.name = new_name;
    writeHeader(it->second, HeaderType::Rename);
    return true;
}

bool YaffsFS::unlink(uint32_t obj_id) {
    requireMounted();
    auto it = objects_.find(obj_id);
    if (it == objects_.end() || it->second.deleted) {
        return false;
    }
    it->second.deleted = true;
    it->second.chunks.clear();
    writeHeader(it->second, HeaderType::Delete);
    return true;
}

void YaffsFS::write(uint32_t obj_id, uint32_t offset, const uint8_t* data,
                    std::size_t length) {
    requireMounted();
    if (length == 0) {
        return;
    }
    if (data == nullptr) {
        throw YaffsError("write: null buffer");
    }
    if (length > static_cast<std::size_t>(
                     std::numeric_limits<uint32_t>::max() - offset)) {
        throw YaffsError("write: range exceeds address space");
    }

    ObjectInfo& object = requireObject(obj_id);
    const uint32_t page_size = nand_.geometry().page_size;
    const uint32_t end = offset + static_cast<uint32_t>(length);
    const bool grew = end > object.length;
    const uint32_t new_length = std::max(end, object.length);

    const uint32_t first_chunk = offset / page_size;
    const uint32_t last_chunk = (end - 1) / page_size;

    nand_.beginAtomicGroup();
    try {
        for (uint32_t chunk = first_chunk; chunk <= last_chunk; ++chunk) {
            const uint32_t chunk_start = chunk * page_size;
            const uint32_t local_offset =
                offset > chunk_start ? offset - chunk_start : 0;
            const uint32_t local_end =
                std::min(end, chunk_start + page_size) - chunk_start;

            std::vector<uint8_t> page(page_size, 0xFF);
            auto existing = object.chunks.find(chunk + 1);
            if (existing != object.chunks.end()) {
                std::vector<uint8_t> old_data;
                Tag old_tag;
                if (nand_.readPage(existing->second.block,
                                   existing->second.page, old_data,
                                   old_tag) != NandStatus::Ok) {
                    throw YaffsError("write: existing chunk unreadable");
                }
                page = std::move(old_data);
            }

            for (uint32_t local = local_offset; local < local_end;
                 ++local) {
                page[local] = data[(chunk_start + local) - offset];
            }

            const uint32_t valid_bytes = std::min(
                page_size,
                new_length > chunk_start ? new_length - chunk_start : 0);
            Tag tag;
            tag.obj_id = object.id;
            tag.chunk_id = chunk + 1;
            tag.n_bytes = valid_bytes;

            ChunkLocation location;
            appendPage(page, tag, location);
            object.chunks[chunk + 1] = location;
        }
        if (grew) {
            // The authoritative length header commits in the same atomic
            // group as the data pages, so a crash never exposes new data
            // without the matching truncate boundary.
            object.length = new_length;
            writeHeader(object, HeaderType::Truncate);
        }
        nand_.endAtomicGroup();
    } catch (...) {
        nand_.endAtomicGroup();
        throw;
    }
}

std::size_t YaffsFS::read(uint32_t obj_id, uint32_t offset, uint8_t* buffer,
                          std::size_t length) const {
    requireMounted();
    if (length == 0 || buffer == nullptr) {
        return 0;
    }
    const ObjectInfo& object = requireObjectConst(obj_id);
    if (offset >= object.length) {
        return 0;
    }
    const std::size_t to_read =
        std::min(length, static_cast<std::size_t>(object.length - offset));
    const uint32_t page_size = nand_.geometry().page_size;

    std::size_t done = 0;
    while (done < to_read) {
        const uint32_t absolute = offset + static_cast<uint32_t>(done);
        const uint32_t chunk = absolute / page_size;
        const uint32_t local = absolute % page_size;

        auto chunk_it = object.chunks.find(chunk + 1);
        if (chunk_it == object.chunks.end()) {
            buffer[done++] = 0xFF; // erased hole
            continue;
        }

        std::vector<uint8_t> page;
        Tag tag;
        if (nand_.readPage(chunk_it->second.block, chunk_it->second.page,
                           page, tag) != NandStatus::Ok) {
            throw YaffsError("read: chunk storage failure");
        }
        const uint32_t chunk_bytes =
            std::min(page_size - local,
                     static_cast<uint32_t>(to_read - done));
        std::memcpy(buffer + done, page.data() + local, chunk_bytes);
        done += chunk_bytes;
    }
    return to_read;
}

void YaffsFS::truncate(uint32_t obj_id, uint32_t new_length) {
    requireMounted();
    ObjectInfo& object = requireObject(obj_id);
    if (new_length == object.length) {
        return;
    }

    // Chunk mappings are intentionally retained. The authoritative
    // Truncate header both hides out-of-range bytes on reads and masks
    // historical chunks during every future mount, so growing the object
    // again never has to reconstruct pages that still hold valid data.
    object.length = new_length;
    writeHeader(object, HeaderType::Truncate);
}

int YaffsFS::selectVictimBlock() const {
    int victim = -1;
    int best_seq = INT32_MAX;
    uint64_t best_valid = 0;
    uint64_t best_total = 1;

    for (uint32_t block = 0; block < blocks_.size(); ++block) {
        if (blocks_[block].is_free || nand_.isBadBlock(block) ||
            !blocks_[block].sealed || block == active_block_) {
            continue;
        }

        uint64_t valid = 0;
        uint64_t total = 0;
        const uint32_t page_count = blocks_[block].next_page;
        for (uint32_t page_index = 0; page_index < page_count; ++page_index) {
            std::vector<uint8_t> data;
            Tag tag;
            if (nand_.readPage(block, page_index, data, tag) !=
                NandStatus::Ok) {
                continue;
            }
            ++total;
            if (pageIsLive(block, page_index, tag)) {
                ++valid;
            }
        }
        if (total == 0) {
            continue;
        }

        // Lowest live-page ratio wins; ties favor the oldest block.
        bool take = victim == -1;
        if (!take && valid * best_total != best_valid * total) {
            take = valid * best_total < best_valid * total;
        } else if (!take &&
                   blocks_[block].seq_num !=
                       static_cast<uint32_t>(best_seq)) {
            take = blocks_[block].seq_num <
                   static_cast<uint32_t>(best_seq);
        }
        if (take) {
            victim = static_cast<int>(block);
            best_seq = static_cast<int>(blocks_[block].seq_num);
            best_valid = valid;
            best_total = total;
        }
    }
    return victim;
}

bool YaffsFS::gcOnce() {
    if (!mounted_) {
        return false;
    }
    int victim = selectVictimBlock();
    if (victim < 0) {
        return false;
    }
    const uint32_t victim_block = static_cast<uint32_t>(victim);

    struct MovePage {
        std::vector<uint8_t> data;
        Tag tag;
        ChunkLocation old_location;
    };
    std::vector<MovePage> moves;
    const uint32_t page_count = blocks_[victim_block].next_page;
    for (uint32_t page_index = 0; page_index < page_count; ++page_index) {
        std::vector<uint8_t> data;
        Tag tag;
        if (nand_.readPage(victim_block, page_index, data, tag) !=
            NandStatus::Ok) {
            continue;
        }
        if (!pageIsLive(victim_block, page_index, tag)) {
            continue;
        }
        moves.push_back(MovePage{std::move(data), tag,
                                 ChunkLocation{victim_block, page_index}});
    }

    std::vector<std::pair<ChunkLocation, ChunkLocation>> remap;
    uint32_t dest = takeFreeBlock();
    blocks_[dest].seq_num = next_seq_++;
    blocks_[dest].next_page = 0;
    blocks_[dest].is_free = false;
    blocks_[dest].sealed = true;
    uint32_t dest_page = 0;

    auto program_move = [&](const MovePage& move) -> NandStatus {
        Tag tag = move.tag;
        tag.seq_num = blocks_[dest].seq_num;
        return nand_.programPage(dest, dest_page, move.data, tag);
    };

    for (const MovePage& move : moves) {
        if (dest_page >= nand_.geometry().pages_per_block) {
            dest = takeFreeBlock();
            blocks_[dest].seq_num = next_seq_++;
            blocks_[dest].next_page = 0;
            blocks_[dest].is_free = false;
            blocks_[dest].sealed = true;
            dest_page = 0;
        }
        NandStatus status = program_move(move);
        if (status == NandStatus::BadBlock) {
            blocks_[dest].seq_num = 0;
            blocks_[dest].next_page = 0;
            blocks_[dest].is_free = false; // NandSim marked it bad
            blocks_[dest].sealed = false;
            remap.clear();
            dest = takeFreeBlock();
            blocks_[dest].seq_num = next_seq_++;
            blocks_[dest].next_page = 0;
            blocks_[dest].is_free = false;
            blocks_[dest].sealed = true;
            dest_page = 0;
            for (const MovePage& restart : moves) {
                if (dest_page >= nand_.geometry().pages_per_block) {
                    throw YaffsError("gc: not enough spare capacity");
                }
                NandStatus restart_status = program_move(restart);
                if (restart_status != NandStatus::Ok) {
                    throw YaffsError("gc: relocation failed");
                }
                remap.emplace_back(restart.old_location,
                                   ChunkLocation{dest, dest_page});
                ++dest_page;
            }
            break;
        }
        if (status != NandStatus::Ok) {
            throw YaffsError("gc: program rejected");
        }
        remap.emplace_back(move.old_location,
                           ChunkLocation{dest, dest_page});
        ++dest_page;
    }
    blocks_[dest].next_page = dest_page;

    for (const auto& change : remap) {
        const ChunkLocation& old_location = change.first;
        const ChunkLocation& new_location = change.second;
        std::vector<uint8_t> data;
        Tag tag;
        if (nand_.readPage(old_location.block, old_location.page, data,
                           tag) != NandStatus::Ok) {
            continue;
        }
        auto object_it = objects_.find(tag.obj_id);
        if (object_it == objects_.end()) {
            continue;
        }
        ObjectInfo& object = object_it->second;
        if (tag.chunk_id == 0) {
            if (object.has_header && object.header == old_location) {
                object.header = new_location;
            }
        } else {
            auto chunk_it = object.chunks.find(tag.chunk_id);
            if (chunk_it != object.chunks.end() &&
                chunk_it->second == old_location) {
                chunk_it->second = new_location;
            }
        }
        ++relocations_;
    }

    NandStatus erase_status = nand_.eraseBlock(victim_block);
    if (erase_status != NandStatus::Ok &&
        erase_status != NandStatus::BadBlock) {
        throw YaffsError("gc: erase rejected");
    }
    blocks_[victim_block].seq_num = 0;
    blocks_[victim_block].next_page = 0;
    blocks_[victim_block].is_free =
        (erase_status == NandStatus::Ok);
    blocks_[victim_block].sealed = false;
    // A partially filled migration block becomes the new open active
    // block; a full one stays sealed and eligible for later GC.
    if (blocks_[dest].next_page < nand_.geometry().pages_per_block) {
        blocks_[dest].sealed = false;
        active_block_ = dest;
    }
    ++gc_runs_;
    return true;
}

void YaffsFS::collectGarbage(uint32_t desired_free_blocks) {
    requireMounted();
    auto free_count = [&]() {
        uint32_t count = 0;
        for (uint32_t block = 0; block < blocks_.size(); ++block) {
            if (blocks_[block].is_free && !nand_.isBadBlock(block)) {
                ++count;
            }
        }
        return count;
    };
    for (uint32_t guard = 0; guard < blocks_.size(); ++guard) {
        if (free_count() >= desired_free_blocks) {
            return;
        }
        if (!gcOnce()) {
            return;
        }
    }
}

void YaffsFS::replayMount() {
    objects_.clear();
    blocks_.assign(nand_.geometry().num_blocks, BlockInfo{});
    next_seq_ = 1;
    next_obj_id_ = 1;
    active_block_ = UINT32_MAX;
    gc_runs_ = 0;
    relocations_ = 0;

    struct BlockRecord {
        uint32_t block;
        uint32_t seq_num;
        uint32_t last_valid_page;
        uint32_t programmed_pages;
    };
    std::vector<BlockRecord> records;

    for (uint32_t block = 0; block < nand_.geometry().num_blocks; ++block) {
        if (nand_.isBadBlock(block)) {
            blocks_[block].is_free = false;
            continue;
        }
        BlockRecord record{block, 0, UINT32_MAX, 0};
        bool has_tag = false;
        for (uint32_t page_index = 0;
             page_index < nand_.geometry().pages_per_block; ++page_index) {
            std::vector<uint8_t> data;
            Tag tag;
            if (nand_.readPage(block, page_index, data, tag) !=
                NandStatus::Ok) {
                continue;
            }
            has_tag = true;
            record.seq_num = tag.seq_num;
            record.last_valid_page = page_index;
            ++record.programmed_pages;
            next_obj_id_ = std::max(next_obj_id_, tag.obj_id + 1);
        }
        if (!has_tag) {
            continue;
        }
        blocks_[block].seq_num = record.seq_num;
        blocks_[block].next_page = record.last_valid_page + 1;
        blocks_[block].is_free = false;
        blocks_[block].sealed = true;
        next_seq_ = std::max(next_seq_, record.seq_num + 1);
        records.push_back(record);
    }

    // Block order: descending sequence number; page order inside each
    // block: last page back to first. First page seen for a key wins.
    std::sort(records.begin(), records.end(),
              [](const BlockRecord& left, const BlockRecord& right) {
                  if (left.seq_num != right.seq_num) {
                      return left.seq_num > right.seq_num;
                  }
                  return left.block < right.block;
              });

    struct HeaderState {
        ObjectHeader header;
        ChunkLocation location;
    };
    std::map<uint32_t, HeaderState> newest_headers;

    // Pass 1: newest object header for every object id.
    for (const BlockRecord& record : records) {
        for (uint32_t page_index = record.last_valid_page + 1;
             page_index-- > 0;) {
            std::vector<uint8_t> data;
            Tag tag;
            if (nand_.readPage(record.block, page_index, data, tag) !=
                NandStatus::Ok) {
                continue;
            }
            if (tag.chunk_id != 0 || newest_headers.count(tag.obj_id)) {
                continue;
            }
            newest_headers.emplace(
                tag.obj_id,
                HeaderState{ObjectHeader::deserialize(data.data()),
                            ChunkLocation{record.block, page_index}});
        }
    }

    for (const auto& entry : newest_headers) {
        const ObjectHeader& header = entry.second.header;
        next_obj_id_ = std::max(next_obj_id_, header.obj_id + 1);
        ObjectInfo object;
        object.id = header.obj_id;
        object.name = header.name;
        object.length = header.length;
        object.deleted = header.type == HeaderType::Delete;
        object.header = entry.second.location;
        object.has_header = true;
        objects_.emplace(header.obj_id, std::move(object));
    }

    // Pass 2: newest data chunk per (obj_id, chunk_id); chunks at or past
    // the newest truncate boundary are masked to prevent stale resurrection.
    for (const BlockRecord& record : records) {
        for (uint32_t page_index = record.last_valid_page + 1;
             page_index-- > 0;) {
            std::vector<uint8_t> data;
            Tag tag;
            if (nand_.readPage(record.block, page_index, data, tag) !=
                NandStatus::Ok) {
                continue;
            }
            if (tag.chunk_id == 0) {
                continue;
            }
            auto header_it = newest_headers.find(tag.obj_id);
            if (header_it == newest_headers.end() ||
                header_it->second.header.type == HeaderType::Delete) {
                continue;
            }
            const uint32_t chunk_start =
                (tag.chunk_id - 1) * nand_.geometry().page_size;
            if (chunk_start >= header_it->second.header.length) {
                continue;
            }
            ObjectInfo& object = objects_.find(tag.obj_id)->second;
            if (object.chunks.count(tag.chunk_id)) {
                continue;
            }
            object.chunks[tag.chunk_id] =
                ChunkLocation{record.block, page_index};
        }
    }

    for (const BlockRecord& record : records) {
        if (blocks_[record.block].next_page <
            nand_.geometry().pages_per_block) {
            active_block_ = record.block;
            blocks_[record.block].sealed = false;
            break;
        }
    }
    mounted_ = true;
}

void YaffsFS::mount() {
    replayMount();
}

FsStats YaffsFS::stats() const {
    requireMounted();
    FsStats result;
    result.total_blocks = static_cast<uint32_t>(blocks_.size());
    result.bad_blocks = nand_.badBlockCount();
    result.gc_runs = gc_runs_;
    result.relocations = relocations_;
    result.next_seq_num = next_seq_;
    result.next_obj_id = next_obj_id_;

    for (const BlockInfo& block : blocks_) {
        if (block.is_free) {
            ++result.free_blocks;
        } else {
            ++result.used_blocks;
            result.total_used_pages += block.next_page;
        }
    }

    for (const auto& entry : objects_) {
        if (!entry.second.deleted) {
            ++result.object_count;
            result.valid_pages += entry.second.chunks.size();
            if (entry.second.has_header) {
                ++result.valid_pages;
            }
        }
    }
    return result;
}

} // namespace yaffs2lite

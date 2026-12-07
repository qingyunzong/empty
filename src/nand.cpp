#include "yaffs2lite/nand.hpp"

#include <algorithm>
#include <cstring>

#include "yaffs2lite/crc32.hpp"

namespace yaffs2lite {

void Tag::serialize(uint8_t out[kSerializedSize]) const {
    auto put32 = [&](std::size_t offset, uint32_t value) {
        out[offset + 0] = static_cast<uint8_t>(value);
        out[offset + 1] = static_cast<uint8_t>(value >> 8);
        out[offset + 2] = static_cast<uint8_t>(value >> 16);
        out[offset + 3] = static_cast<uint8_t>(value >> 24);
    };
    put32(0, seq_num);
    put32(4, obj_id);
    put32(8, chunk_id);
    put32(12, n_bytes);
    put32(16, crc);
}

Tag Tag::deserialize(const uint8_t in[kSerializedSize]) {
    auto get32 = [&](std::size_t offset) {
        return static_cast<uint32_t>(in[offset]) |
               (static_cast<uint32_t>(in[offset + 1]) << 8) |
               (static_cast<uint32_t>(in[offset + 2]) << 16) |
               (static_cast<uint32_t>(in[offset + 3]) << 24);
    };
    Tag tag;
    tag.seq_num = get32(0);
    tag.obj_id = get32(4);
    tag.chunk_id = get32(8);
    tag.n_bytes = get32(12);
    tag.crc = get32(16);
    return tag;
}

NandSim::NandSim(NandGeometry geometry) : geometry_(geometry) {
    if (geometry_.num_blocks == 0 || geometry_.pages_per_block == 0 ||
        geometry_.page_size == 0 || geometry_.oob_size < Tag::kSerializedSize) {
        throw std::invalid_argument("invalid NAND geometry");
    }
    blocks_.resize(geometry_.num_blocks);
    for (BlockState& block : blocks_) {
        block.pages.resize(geometry_.pages_per_block);
        for (PageState& page_state : block.pages) {
            page_state.data.assign(geometry_.page_size, 0xFF);
            page_state.oob.assign(geometry_.oob_size, 0xFF);
        }
    }
}

bool NandSim::validPage(uint32_t block, uint32_t page) const {
    return block < geometry_.num_blocks &&
           page < geometry_.pages_per_block;
}

NandSim::PageState& NandSim::page(uint32_t block, uint32_t page) {
    return blocks_[block].pages[page];
}

const NandSim::PageState& NandSim::page(uint32_t block,
                                        uint32_t page) const {
    return blocks_[block].pages[page];
}

bool NandSim::isBadBlock(uint32_t block) const {
    return block < geometry_.num_blocks && blocks_[block].bad;
}

void NandSim::markBad(uint32_t block) {
    if (block >= geometry_.num_blocks) {
        return;
    }
    if (!blocks_[block].bad) {
        blocks_[block].bad = true;
        ++bad_block_count_;
    }
}

void NandSim::injectProgramFailure(uint32_t count) {
    program_failures_remaining_ = count;
}

void NandSim::injectEraseFailure(uint32_t count) {
    erase_failures_remaining_ = count;
}

void NandSim::armPowerLossAtProgram(uint64_t program_index) {
    power_loss_armed_ = true;
    power_loss_at_ = program_index;
}

void NandSim::disarmPowerLoss() noexcept {
    power_loss_armed_ = false;
}

bool NandSim::pageIsProgrammed(uint32_t block, uint32_t page) const {
    return validPage(block, page) && blocks_[block].pages[page].programmed;
}

NandStatus NandSim::programPage(uint32_t block, uint32_t page_index,
                                const std::vector<uint8_t>& data,
                                const Tag& tag) {
    if (!validPage(block, page_index) ||
        data.size() != geometry_.page_size) {
        return NandStatus::InvalidArg;
    }
    BlockState& block_state = blocks_[block];
    if (block_state.bad) {
        return NandStatus::BadBlock;
    }
    PageState& target = block_state.pages[page_index];
    if (target.programmed) {
        // NAND forbids in-place overwrite.
        return NandStatus::NotErased;
    }

    // Enforce strictly sequential programming inside the block.
    for (uint32_t earlier = 0; earlier < page_index; ++earlier) {
        if (!block_state.pages[earlier].programmed &&
            !block_state.pages[earlier].torn) {
            return NandStatus::NotErased;
        }
    }

    if (program_failures_remaining_ > 0) {
        --program_failures_remaining_;
        markBad(block);
        return NandStatus::BadBlock;
    }

    if (power_loss_armed_ && program_count_ == power_loss_at_) {
        // Power fails mid-program: the page is partially written and must
        // never be treated as a valid page after reboot.
        target.torn = true;
        target.data = data;
        target.oob.assign(geometry_.oob_size, 0xFF);
        ++program_count_;
        power_loss_armed_ = false;
        if (group_active_) {
            // Roll back every page already programmed in this atomic group.
            for (const auto& member : group_pages_) {
                PageState& rolled = blocks_[member.first].pages[member.second];
                rolled.programmed = false;
                rolled.torn = true;
            }
            group_pages_.clear();
            group_active_ = false;
            group_depth_ = 0;
        }
        throw PowerLossException("power loss during page program");
    }

    std::vector<uint8_t> oob(geometry_.oob_size, 0xFF);
    Tag stored = tag;
    uint8_t prefix[Tag::kSerializedSize - 4];
    auto put32 = [&](std::size_t offset, uint32_t value) {
        prefix[offset + 0] = static_cast<uint8_t>(value);
        prefix[offset + 1] = static_cast<uint8_t>(value >> 8);
        prefix[offset + 2] = static_cast<uint8_t>(value >> 16);
        prefix[offset + 3] = static_cast<uint8_t>(value >> 24);
    };
    put32(0, stored.seq_num);
    put32(4, stored.obj_id);
    put32(8, stored.chunk_id);
    put32(12, stored.n_bytes);

    uint32_t crc = crc32(data.data(), data.size());
    crc = crc32(prefix, sizeof(prefix), crc ^ 0xFFFFFFFFu);
    stored.crc = crc;
    stored.serialize(oob.data());

    target.data = data;
    target.oob = std::move(oob);
    target.programmed = true;
    target.torn = false;
    ++program_count_;
    if (group_active_) {
        group_pages_.emplace_back(block, page_index);
    }
    return NandStatus::Ok;
}

NandStatus NandSim::readPage(uint32_t block, uint32_t page_index,
                             std::vector<uint8_t>& data, Tag& tag) const {
    if (!validPage(block, page_index)) {
        return NandStatus::InvalidArg;
    }
    const BlockState& block_state = blocks_[block];
    const PageState& source = block_state.pages[page_index];
    if (!source.programmed || source.torn) {
        return NandStatus::CrcError;
    }

    Tag stored = Tag::deserialize(source.oob.data());
    uint8_t prefix[Tag::kSerializedSize - 4];
    std::memcpy(prefix, source.oob.data(), sizeof(prefix));
    uint32_t expected = crc32(source.data.data(), source.data.size());
    expected = crc32(prefix, sizeof(prefix), expected ^ 0xFFFFFFFFu);
    if (expected != stored.crc) {
        return NandStatus::CrcError;
    }

    data = source.data;
    tag = stored;
    return NandStatus::Ok;
}

NandStatus NandSim::eraseBlock(uint32_t block) {
    if (block >= geometry_.num_blocks) {
        return NandStatus::InvalidArg;
    }
    BlockState& block_state = blocks_[block];
    if (block_state.bad) {
        return NandStatus::BadBlock;
    }
    if (erase_failures_remaining_ > 0) {
        --erase_failures_remaining_;
        markBad(block);
        return NandStatus::BadBlock;
    }
    for (PageState& page_state : block_state.pages) {
        page_state.programmed = false;
        page_state.torn = false;
        std::fill(page_state.data.begin(), page_state.data.end(), 0xFF);
        std::fill(page_state.oob.begin(), page_state.oob.end(), 0xFF);
    }
    return NandStatus::Ok;
}

void NandSim::corruptPageDataForTest(uint32_t block, uint32_t page_index) {
    if (!validPage(block, page_index)) {
        return;
    }
    PageState& target = blocks_[block].pages[page_index];
    if (!target.programmed) {
        return;
    }
    target.data[0] = static_cast<uint8_t>(target.data[0] ^ 0xFFu);
}

} // namespace yaffs2lite

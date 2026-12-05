#include "ffs/ffs.h"

#include <cstring>
#include <stdexcept>

namespace ffscore {

namespace {

constexpr uint64_t kAllBits = 0xFFFFFFFFFFFFFFFFull;

// Portable C++17 population count (no compiler builtins beyond the standard).
uint32_t popcount64(uint64_t value) {
    value -= (value >> 1) & 0x5555555555555555ull;
    value = (value & 0x3333333333333333ull) + ((value >> 2) & 0x3333333333333333ull);
    value = (value + (value >> 4)) & 0x0F0F0F0F0F0F0F0Full;
    return static_cast<uint32_t>((value * 0x0101010101010101ull) >> 56);
}

Config validateConfig(Config config) {
    if (config.fragment_size == 0) {
        throw std::invalid_argument("ffs: fragment_size must be positive");
    }
    if (config.frags_per_block < 2 || config.frags_per_block > 64) {
        throw std::invalid_argument("ffs: frags_per_block must be in [2, 64]");
    }
    if (config.blocks_per_cg == 0) {
        throw std::invalid_argument("ffs: blocks_per_cg must be positive");
    }
    if (config.cg_count == 0) {
        throw std::invalid_argument("ffs: cg_count must be positive");
    }
    if (config.minfree_percent > 100u) {
        throw std::invalid_argument("ffs: minfree_percent out of range");
    }
    if (config.recovery_margin_percent > 100u - config.minfree_percent) {
        throw std::invalid_argument("ffs: minfree + recovery margin exceeds 100%");
    }
    const uint64_t total_blocks =
        static_cast<uint64_t>(config.cg_count) * config.blocks_per_cg;
    const uint64_t total_fragments = total_blocks * config.frags_per_block;
    if (total_blocks == 0 || total_fragments > 0xFFFFFFFFull) {
        throw std::invalid_argument("ffs: geometry exceeds uint32 addressing");
    }
    return config;
}

}  // namespace

const char* optimizationModeName(OptMode mode) noexcept {
    return mode == OptMode::Time ? "OPT_TIME" : "OPT_SPACE";
}

const char* AppendResult::outcomeName() const noexcept {
    switch (outcome) {
        case AppendOutcome::Noop:
            return "Noop";
        case AppendOutcome::NewTail:
            return "NewTail";
        case AppendOutcome::WholeBlocks:
            return "WholeBlocks";
        case AppendOutcome::InPlaceExtended:
            return "InPlaceExtended";
        case AppendOutcome::RelocatedTail:
            return "RelocatedTail";
        case AppendOutcome::UpgradedInPlace:
            return "UpgradedInPlace";
        case AppendOutcome::UpgradedRelocated:
            return "UpgradedRelocated";
        case AppendOutcome::IndirectBlocks:
            return "IndirectBlocks";
        case AppendOutcome::NoSpace:
            return "NoSpace";
    }
    return "Unknown";
}

uint32_t File::dataFragmentCount(uint32_t frags_per_block) const {
    uint32_t total = tail.valid() ? tail.length : 0u;
    for (const Extent& extent : extents) {
        total += extent.block_count * frags_per_block;
    }
    return total;
}

MemoryDevice::MemoryDevice(uint64_t size_bytes)
    : storage_(static_cast<std::size_t>(size_bytes)) {}

void MemoryDevice::readBytes(uint64_t offset, void* buffer, std::size_t length) {
    if (offset + static_cast<uint64_t>(length) > static_cast<uint64_t>(storage_.size())) {
        throw std::out_of_range("ffs: MemoryDevice read beyond end");
    }
    std::memcpy(buffer, storage_.data() + static_cast<std::size_t>(offset), length);
}

void MemoryDevice::writeBytes(uint64_t offset, const void* buffer, std::size_t length) {
    if (offset + static_cast<uint64_t>(length) > static_cast<uint64_t>(storage_.size())) {
        throw std::out_of_range("ffs: MemoryDevice write beyond end");
    }
    std::memcpy(storage_.data() + static_cast<std::size_t>(offset), buffer, length);
}

BitMap::BitMap(uint32_t bit_count, bool initial_value) {
    reset(bit_count, initial_value);
}

void BitMap::reset(uint32_t bit_count, bool initial_value) {
    bit_count_ = bit_count;
    const uint32_t word_count = (bit_count == 0u) ? 0u : (bit_count - 1u) / 64u + 1u;
    words_.assign(static_cast<std::size_t>(word_count), initial_value ? kAllBits : 0u);
    if (initial_value && (bit_count & 63u) != 0u && word_count != 0u) {
        const uint64_t tail_mask = (uint64_t(1) << (bit_count & 63u)) - 1u;
        words_.back() &= tail_mask;
    }
}

bool BitMap::test(uint32_t index) const {
    return ((words_[index >> 6] >> (index & 63u)) & 1u) != 0;
}

void BitMap::set(uint32_t index) {
    words_[index >> 6] |= uint64_t(1) << (index & 63u);
}

void BitMap::clear(uint32_t index) {
    words_[index >> 6] &= ~(uint64_t(1) << (index & 63u));
}

uint32_t BitMap::countSet() const noexcept {
    uint32_t total = 0;
    for (uint64_t word : words_) {
        total += popcount64(word);
    }
    return total;
}

CylinderGroup::CylinderGroup(uint32_t id, uint32_t first_block, uint32_t block_count,
                             uint32_t frags_per_block)
    : id_(id),
      first_block_(first_block),
      block_count_(block_count),
      frags_per_block_(frags_per_block),
      fragment_free_(block_count * frags_per_block, true),
      block_free_(block_count, true),
      histogram_(static_cast<std::size_t>(frags_per_block), 0u) {}

uint32_t CylinderGroup::freeFragmentCount() const {
    return fragment_free_.countSet();
}

uint32_t CylinderGroup::freeBlockCount() const {
    return block_free_.countSet();
}

CgSummary CylinderGroup::summary() const {
    CgSummary summary;
    summary.id = id_;
    summary.first_block = first_block_;
    summary.block_count = block_count_;
    summary.free_blocks = freeBlockCount();
    summary.free_fragments = freeFragmentCount();
    summary.fragment_histogram = histogram_;
    return summary;
}

std::vector<RunInfo> CylinderGroup::runsInBlock(uint32_t local_block) const {
    std::vector<RunInfo> runs;
    const uint32_t base = local_block * frags_per_block_;
    uint32_t cursor = 0;
    while (cursor < frags_per_block_) {
        if (!fragment_free_.test(base + cursor)) {
            ++cursor;
            continue;
        }
        const uint32_t start = cursor;
        while (cursor < frags_per_block_ && fragment_free_.test(base + cursor)) {
            ++cursor;
        }
        runs.push_back(RunInfo{start, cursor - start});
    }
    return runs;
}

bool CylinderGroup::rangeFreeInBlock(uint32_t local_block, uint32_t first_frag,
                                    uint32_t length) const {
    if (local_block >= block_count_ || length == 0u) {
        return false;
    }
    if (first_frag > frags_per_block_ || length > frags_per_block_ - first_frag) {
        return false;  // would cross the physical block boundary
    }
    const uint32_t base = local_block * frags_per_block_;
    for (uint32_t i = 0; i < length; ++i) {
        if (!fragment_free_.test(base + first_frag + i)) {
            return false;
        }
    }
    return true;
}

bool CylinderGroup::findFragmentSlot(uint32_t k, Location& out,
                                    uint32_t* maximal_run_length) const {
    if (k == 0u || k >= frags_per_block_) {
        return false;
    }
    for (uint32_t length = k; length < frags_per_block_; ++length) {
        if (histogram_[static_cast<std::size_t>(length)] == 0u) {
            continue;
        }
        for (uint32_t local_block = 0; local_block < block_count_; ++local_block) {
            for (const RunInfo& run : runsInBlock(local_block)) {
                if (run.length == length) {
                    out.cg = id_;
                    out.block = first_block_ + local_block;
                    out.frag = run.start;
                    if (maximal_run_length != nullptr) {
                        *maximal_run_length = length;
                    }
                    return true;
                }
            }
        }
    }
    return false;
}

uint32_t CylinderGroup::findBlockRunFirstFit(uint32_t block_count) const {
    if (block_count == 0u || block_count > block_count_) {
        return kInvalidId;
    }
    uint32_t start = kInvalidId;
    uint32_t current_length = 0;
    for (uint32_t local_block = 0; local_block < block_count_; ++local_block) {
        if (block_free_.test(local_block)) {
            if (current_length == 0u) {
                start = local_block;
            }
            ++current_length;
            if (current_length >= block_count) {
                return start;
            }
        } else {
            current_length = 0;
            start = kInvalidId;
        }
    }
    return kInvalidId;
}

bool CylinderGroup::findBlockRunBestFit(uint32_t block_count, uint32_t& start_local,
                                       uint32_t& run_length) const {
    if (block_count == 0u || block_count > block_count_) {
        return false;
    }
    bool found = false;
    uint32_t best_start = 0;
    uint32_t best_length = kInvalidId;
    uint32_t run_start = 0;
    uint32_t current_length = 0;

    auto consider = [&](uint32_t start, uint32_t length) {
        if (length >= block_count && (!found || length < best_length)) {
            found = true;
            best_start = start;
            best_length = length;
        }
    };

    for (uint32_t local_block = 0; local_block < block_count_; ++local_block) {
        if (block_free_.test(local_block)) {
            if (current_length == 0u) {
                run_start = local_block;
            }
            ++current_length;
        } else {
            consider(run_start, current_length);
            current_length = 0;
        }
    }
    consider(run_start, current_length);

    if (!found) {
        return false;
    }
    start_local = best_start;
    run_length = best_length;
    return true;
}

void CylinderGroup::updateHistogramForBlock(uint32_t local_block, bool add) {
    for (const RunInfo& run : runsInBlock(local_block)) {
        if (run.length >= frags_per_block_) {
            continue;  // full-block run belongs to the block bitmap
        }
        if (add) {
            ++histogram_[static_cast<std::size_t>(run.length)];
        } else if (histogram_[static_cast<std::size_t>(run.length)] > 0u) {
            --histogram_[static_cast<std::size_t>(run.length)];
        }
    }
}

void CylinderGroup::refreshBlockFreeBit(uint32_t local_block) {
    const uint32_t base = local_block * frags_per_block_;
    bool all_free = true;
    for (uint32_t frag = 0; frag < frags_per_block_; ++frag) {
        if (!fragment_free_.test(base + frag)) {
            all_free = false;
            break;
        }
    }
    if (all_free) {
        block_free_.set(local_block);
    } else {
        block_free_.clear(local_block);
    }
}

void CylinderGroup::allocateFragmentRangeLocal(uint32_t local_first_frag, uint32_t length) {
    const uint32_t local_block = local_first_frag / frags_per_block_;
    updateHistogramForBlock(local_block, false);
    for (uint32_t i = 0; i < length; ++i) {
        fragment_free_.clear(local_first_frag + i);
    }
    refreshBlockFreeBit(local_block);
    updateHistogramForBlock(local_block, true);
}

void CylinderGroup::freeFragmentRangeLocal(uint32_t local_first_frag, uint32_t length) {
    const uint32_t local_block = local_first_frag / frags_per_block_;
    updateHistogramForBlock(local_block, false);
    for (uint32_t i = 0; i < length; ++i) {
        fragment_free_.set(local_first_frag + i);
    }
    refreshBlockFreeBit(local_block);
    updateHistogramForBlock(local_block, true);
}

void CylinderGroup::allocateWholeBlockLocal(uint32_t local_block) {
    updateHistogramForBlock(local_block, false);
    block_free_.clear(local_block);
    const uint32_t base = local_block * frags_per_block_;
    for (uint32_t frag = 0; frag < frags_per_block_; ++frag) {
        fragment_free_.clear(base + frag);
    }
    updateHistogramForBlock(local_block, true);
}

void CylinderGroup::freeWholeBlockLocal(uint32_t local_block) {
    updateHistogramForBlock(local_block, false);
    block_free_.set(local_block);
    const uint32_t base = local_block * frags_per_block_;
    for (uint32_t frag = 0; frag < frags_per_block_; ++frag) {
        fragment_free_.set(base + frag);
    }
    updateHistogramForBlock(local_block, true);
}

bool CylinderGroup::verifyInvariants(std::string* error) const {
    auto fail = [&](const std::string& message) {
        if (error != nullptr) {
            *error = "CG " + std::to_string(id_) + ": " + message;
        }
        return false;
    };

    for (uint32_t local_block = 0; local_block < block_count_; ++local_block) {
        const uint32_t base = local_block * frags_per_block_;
        bool all_free = true;
        for (uint32_t frag = 0; frag < frags_per_block_; ++frag) {
            if (!fragment_free_.test(base + frag)) {
                all_free = false;
                break;
            }
        }
        if (block_free_.test(local_block) != all_free) {
            return fail("block bitmap disagrees with fragment bitmap at local block " +
                        std::to_string(local_block));
        }
    }

    std::vector<uint32_t> expected(static_cast<std::size_t>(frags_per_block_), 0u);
    for (uint32_t local_block = 0; local_block < block_count_; ++local_block) {
        for (const RunInfo& run : runsInBlock(local_block)) {
            if (run.length < frags_per_block_) {
                ++expected[static_cast<std::size_t>(run.length)];
            }
        }
    }
    for (uint32_t length = 1; length < frags_per_block_; ++length) {
        if (histogram_[static_cast<std::size_t>(length)] !=
            expected[static_cast<std::size_t>(length)]) {
            return fail("histogram bucket " + std::to_string(length) + " is " +
                        std::to_string(histogram_[static_cast<std::size_t>(length)]) +
                        ", expected " +
                        std::to_string(expected[static_cast<std::size_t>(length)]));
        }
    }
    return true;
}

FfsCore::FfsCore(Config config) : FfsCore(config, nullptr) {}

FfsCore::FfsCore(Config config, BlockDevice* device)
    : config_(validateConfig(config)), device_(device) {
    cgs_.reserve(config_.cg_count);
    for (uint32_t cg = 0; cg < config_.cg_count; ++cg) {
        cgs_.emplace_back(cg, cg * config_.blocks_per_cg, config_.blocks_per_cg,
                          config_.frags_per_block);
    }
}

CylinderGroup& FfsCore::cg(uint32_t id) {
    if (id >= static_cast<uint32_t>(cgs_.size())) {
        throw std::out_of_range("ffs: cylinder group id out of range");
    }
    return cgs_[id];
}

const CylinderGroup& FfsCore::cg(uint32_t id) const {
    if (id >= static_cast<uint32_t>(cgs_.size())) {
        throw std::out_of_range("ffs: cylinder group id out of range");
    }
    return cgs_[id];
}

uint32_t FfsCore::totalBlocks() const noexcept {
    return config_.cg_count * config_.blocks_per_cg;
}

uint32_t FfsCore::totalFragments() const noexcept {
    return totalBlocks() * config_.frags_per_block;
}

uint32_t FfsCore::freeBlocks() const {
    uint32_t total = 0;
    for (const CylinderGroup& group : cgs_) {
        total += group.freeBlockCount();
    }
    return total;
}

uint32_t FfsCore::freeFragments() const {
    uint32_t total = 0;
    for (const CylinderGroup& group : cgs_) {
        total += group.freeFragmentCount();
    }
    return total;
}

double FfsCore::freeRatio() const {
    return static_cast<double>(freeFragments()) / static_cast<double>(totalFragments());
}

OptMode FfsCore::evaluatePolicy() {
    const uint64_t free_fragments = static_cast<uint64_t>(freeFragments());
    const uint64_t total_fragments = static_cast<uint64_t>(totalFragments());
    const bool below_minfree =
        free_fragments * 100ull < total_fragments * static_cast<uint64_t>(config_.minfree_percent);
    const uint32_t recovery_percent =
        config_.minfree_percent + config_.recovery_margin_percent;
    const bool recovered =
        free_fragments * 100ull >= total_fragments * static_cast<uint64_t>(recovery_percent);

    if (mode_ == OptMode::Time && below_minfree) {
        mode_ = OptMode::Space;
        ++auto_switches_;
    } else if (mode_ == OptMode::Space && recovered) {
        mode_ = OptMode::Time;
        ++auto_switches_;
    }
    return mode_;
}

void FfsCore::afterMutation() {
    evaluatePolicy();
}

File FfsCore::createFile() {
    File file;
    file.id = next_file_id_++;
    return file;
}

uint32_t FfsCore::cgOfGlobalBlock(uint32_t global_block) const {
    return global_block / config_.blocks_per_cg;
}

uint64_t FfsCore::fragmentByteOffset(uint32_t global_fragment) const {
    return static_cast<uint64_t>(global_fragment) * config_.fragment_size;
}

uint64_t FfsCore::blockByteOffset(uint32_t global_block) const {
    return static_cast<uint64_t>(global_block) * config_.fragment_size *
           config_.frags_per_block;
}

uint32_t FfsCore::preferredCg(const File* hint) const {
    if (hint != nullptr) {
        if (hint->tail.valid()) {
            return cgOfGlobalBlock(hint->tail.start.block);
        }
        if (!hint->extents.empty()) {
            return cgOfGlobalBlock(hint->extents.back().start_block);
        }
        if (!hint->indirect_blocks.empty()) {
            return cgOfGlobalBlock(hint->indirect_blocks.back());
        }
    }
    return 0;
}

bool FfsCore::findFragmentSlot(uint32_t fragment_count, const File* hint, OptMode mode,
                               Location& out) const {
    if (fragment_count == 0u || fragment_count >= config_.frags_per_block) {
        return false;
    }
    const uint32_t preferred = preferredCg(hint);

    if (mode == OptMode::Time) {
        if (cgs_[preferred].findFragmentSlot(fragment_count, out, nullptr)) {
            return true;
        }
        for (uint32_t cg = 0; cg < cgCount(); ++cg) {
            if (cg == preferred) {
                continue;
            }
            if (cgs_[cg].findFragmentSlot(fragment_count, out, nullptr)) {
                return true;
            }
        }
        return false;
    }

    bool found = false;
    uint32_t best_length = kInvalidId;
    Location best{};
    for (uint32_t cg = 0; cg < cgCount(); ++cg) {
        Location candidate{};
        uint32_t run_length = 0;
        if (cgs_[cg].findFragmentSlot(fragment_count, candidate, &run_length) &&
            (!found || run_length < best_length)) {
            found = true;
            best_length = run_length;
            best = candidate;
        }
    }
    if (found) {
        out = best;
    }
    return found;
}

bool FfsCore::selectBlockRun(uint32_t block_count, const File* hint, OptMode mode,
                            uint32_t& cg_out, uint32_t& local_start_out) const {
    if (block_count == 0u) {
        return false;
    }
    const uint32_t preferred = preferredCg(hint);

    if (mode == OptMode::Time) {
        uint32_t local_start = cgs_[preferred].findBlockRunFirstFit(block_count);
        if (local_start != kInvalidId) {
            cg_out = preferred;
            local_start_out = local_start;
            return true;
        }
        for (uint32_t cg = 0; cg < cgCount(); ++cg) {
            if (cg == preferred) {
                continue;
            }
            local_start = cgs_[cg].findBlockRunFirstFit(block_count);
            if (local_start != kInvalidId) {
                cg_out = cg;
                local_start_out = local_start;
                return true;
            }
        }
        return false;
    }

    bool found = false;
    uint32_t best_length = kInvalidId;
    uint32_t best_cg = 0;
    uint32_t best_start = 0;
    for (uint32_t cg = 0; cg < cgCount(); ++cg) {
        uint32_t start = 0;
        uint32_t run_length = 0;
        if (cgs_[cg].findBlockRunBestFit(block_count, start, run_length) &&
            (!found || run_length < best_length)) {
            found = true;
            best_length = run_length;
            best_cg = cg;
            best_start = start;
        }
    }
    if (found) {
        cg_out = best_cg;
        local_start_out = best_start;
    }
    return found;
}

bool FfsCore::findBlockSlot(uint32_t block_count, const File* hint, OptMode mode,
                           Extent& out) const {
    uint32_t cg = 0;
    uint32_t local_start = 0;
    if (!selectBlockRun(block_count, hint, mode, cg, local_start)) {
        return false;
    }
    out.start_block = cgs_[cg].firstBlock() + local_start;
    out.block_count = block_count;
    return true;
}

Extent FfsCore::allocateBlocks(uint32_t block_count, const File* hint, OptMode mode) {
    uint32_t cg = 0;
    uint32_t local_start = 0;
    if (!selectBlockRun(block_count, hint, mode, cg, local_start)) {
        return Extent{};
    }
    CylinderGroup& group = cgs_[cg];
    for (uint32_t i = 0; i < block_count; ++i) {
        group.allocateWholeBlockLocal(local_start + i);
    }
    return Extent{group.firstBlock() + local_start, block_count};
}

bool FfsCore::allocateFragmentRun(uint32_t fragment_count, const File* hint, OptMode mode,
                                 Location& out) {
    Location slot;
    if (findFragmentSlot(fragment_count, hint, mode, slot)) {
        CylinderGroup& group = cgs_[slot.cg];
        const uint32_t local_block = slot.block - group.firstBlock();
        group.allocateFragmentRangeLocal(
            local_block * config_.frags_per_block + slot.frag, fragment_count);
        out = slot;
        return true;
    }

    // No partial run fits: carve the request out of a wholly free block at its
    // first fragment. This never crosses a block boundary.
    const uint32_t preferred = preferredCg(hint);
    auto carve_from_free_block = [&](uint32_t cg) -> bool {
        const uint32_t local_block = cgs_[cg].findBlockRunFirstFit(1);
        if (local_block == kInvalidId) {
            return false;
        }
        CylinderGroup& group = cgs_[cg];
        group.allocateFragmentRangeLocal(local_block * config_.frags_per_block,
                                         fragment_count);
        out.cg = cg;
        out.block = group.firstBlock() + local_block;
        out.frag = 0;
        return true;
    };

    if (mode == OptMode::Time) {
        if (carve_from_free_block(preferred)) {
            return true;
        }
        for (uint32_t cg = 0; cg < cgCount(); ++cg) {
            if (cg == preferred) {
                continue;
            }
            if (carve_from_free_block(cg)) {
                return true;
            }
        }
        return false;
    }

    for (uint32_t cg = 0; cg < cgCount(); ++cg) {
        if (carve_from_free_block(cg)) {
            return true;
        }
    }
    return false;
}

void FfsCore::migrateTailData(const Location& source, uint32_t fragment_count,
                             const Location& destination) const {
    if (device_ == nullptr || fragment_count == 0u) {
        return;
    }
    const uint64_t byte_count =
        static_cast<uint64_t>(fragment_count) * config_.fragment_size;
    std::vector<uint8_t> buffer(static_cast<std::size_t>(byte_count));
    const uint32_t source_fragment =
        source.block * config_.frags_per_block + source.frag;
    const uint32_t destination_fragment =
        destination.block * config_.frags_per_block + destination.frag;
    device_->readBytes(fragmentByteOffset(source_fragment), buffer.data(), buffer.size());
    device_->writeBytes(fragmentByteOffset(destination_fragment), buffer.data(),
                        buffer.size());
}

AppendResult FfsCore::allocateInitialTail(File& file, uint32_t fragments) {
    AppendResult result;
    if (fragments == 0u) {
        result.outcome = AppendOutcome::Noop;
        return result;
    }
    const uint32_t frags_per_block = config_.frags_per_block;
    const uint32_t whole_blocks = fragments / frags_per_block;
    const uint32_t remainder = fragments % frags_per_block;

    Extent whole_extent{};
    bool has_whole = false;
    if (whole_blocks > 0u) {
        whole_extent = allocateBlocks(whole_blocks, &file, mode_);
        if (!whole_extent.valid()) {
            result.outcome = AppendOutcome::NoSpace;
            return result;
        }
        file.extents.push_back(whole_extent);
        has_whole = true;
        result.blocks_allocated = whole_blocks;
    }
    if (remainder > 0u) {
        Location slot;
        if (!allocateFragmentRun(remainder, &file, mode_, slot)) {
            // Roll back the whole blocks already committed so a failed append
            // leaves no untracked allocation behind.
            if (has_whole) {
                for (uint32_t i = 0; i < whole_extent.block_count; ++i) {
                    releaseGlobalBlock(whole_extent.start_block + i);
                }
                file.extents.pop_back();
            }
            result.outcome = AppendOutcome::NoSpace;
            return result;
        }
        file.tail.start = slot;
        file.tail.length = remainder;
        result.location = slot;
        result.tail_length = remainder;
    }
    result.outcome =
        (whole_blocks > 0u) ? AppendOutcome::WholeBlocks : AppendOutcome::NewTail;
    return result;
}

AppendResult FfsCore::appendFragments(File& file, uint32_t fragments) {
    AppendResult result;
    if (fragments == 0u) {
        result.outcome = AppendOutcome::Noop;
        return result;
    }
    const uint64_t added_bytes =
        static_cast<uint64_t>(fragments) * config_.fragment_size;
    const uint32_t fpb = config_.frags_per_block;

    // Large file with indirect blocks: fragment tails are forbidden; append
    // in whole-block units (rounded up).
    if (file.has_indirect) {
        const uint32_t blocks_needed = (fragments - 1u) / fpb + 1u;
        Extent extent = allocateBlocks(blocks_needed, &file, mode_);
        if (!extent.valid()) {
            result.outcome = AppendOutcome::NoSpace;
            return result;
        }
        file.extents.push_back(extent);
        file.size_bytes += added_bytes;
        result.outcome = AppendOutcome::IndirectBlocks;
        result.blocks_allocated = blocks_needed;
        afterMutation();
        return result;
    }

    // File without a tail: allocate blocks and/or a fresh fragment tail.
    if (!file.tail.valid()) {
        result = allocateInitialTail(file, fragments);
        if (result.ok()) {
            file.size_bytes += added_bytes;
        }
        afterMutation();
        return result;
    }

    const uint32_t old_length = file.tail.length;
    const uint32_t target_length = old_length + fragments;
    const Location current = file.tail.start;
    CylinderGroup& group = cgs_[current.cg];
    const uint32_t local_block = current.block - group.firstBlock();
    const uint32_t extension_first_frag = current.frag + old_length;
    const bool within_block =
        static_cast<uint64_t>(current.frag) + static_cast<uint64_t>(target_length) <=
        static_cast<uint64_t>(fpb);
    const bool successors_free =
        within_block &&
        group.rangeFreeInBlock(local_block, extension_first_frag, fragments);

    // Classic m -> m+n growth that stays below a full block.
    if (target_length < fpb) {
        if (successors_free) {
            group.allocateFragmentRangeLocal(
                local_block * fpb + extension_first_frag, fragments);
            file.tail.length = target_length;
            file.size_bytes += added_bytes;
            result.outcome = AppendOutcome::InPlaceExtended;
            result.location = current;
            result.tail_length = target_length;
            afterMutation();
            return result;
        }

        // In-place extension impossible: best-fit relocation of the whole tail.
        Location new_slot;
        if (!allocateFragmentRun(target_length, &file, mode_, new_slot)) {
            result.outcome = AppendOutcome::NoSpace;
            return result;
        }
        migrateTailData(current, old_length, new_slot);
        group.freeFragmentRangeLocal(local_block * fpb + current.frag, old_length);
        file.tail.start = new_slot;
        file.tail.length = target_length;
        ++file.relocations;
        file.size_bytes += added_bytes;
        result.outcome = AppendOutcome::RelocatedTail;
        result.location = new_slot;
        result.tail_length = target_length;
        afterMutation();
        return result;
    }

    // The tail reaches exactly one full block: force whole-block upgrade.
    if (target_length == fpb) {
        if (successors_free && current.frag == 0) {
            group.allocateFragmentRangeLocal(
                local_block * fpb + extension_first_frag, fragments);
            file.extents.push_back(Extent{current.block, 1});
            file.tail = Tail{};
            file.size_bytes += added_bytes;
            result.outcome = AppendOutcome::UpgradedInPlace;
            result.location = current;
            result.blocks_allocated = 1;
            afterMutation();
            return result;
        }

        Extent block = allocateBlocks(1, &file, mode_);
        if (!block.valid()) {
            result.outcome = AppendOutcome::NoSpace;
            return result;
        }
        Location upgraded{cgOfGlobalBlock(block.start_block), block.start_block, 0};
        migrateTailData(current, old_length, upgraded);
        group.freeFragmentRangeLocal(local_block * fpb + current.frag, old_length);
        file.extents.push_back(block);
        file.tail = Tail{};
        ++file.relocations;
        file.size_bytes += added_bytes;
        result.outcome = AppendOutcome::UpgradedRelocated;
        result.location = upgraded;
        result.blocks_allocated = 1;
        afterMutation();
        return result;
    }

    // target_length > fpb: close the current tail into a whole block (in place
    // or via relocation upgrade), then place the overflow as fresh blocks and
    // possibly a new fragment tail.
    const uint32_t fill_needed = fpb - old_length;
    AppendOutcome upgrade_outcome = AppendOutcome::NoSpace;
    Location upgrade_location{};
    uint32_t upgrade_blocks = 0;

    if (current.frag == 0 && group.rangeFreeInBlock(local_block, old_length, fill_needed)) {
        group.allocateFragmentRangeLocal(local_block * fpb + old_length, fill_needed);
        file.extents.push_back(Extent{current.block, 1});
        upgrade_outcome = AppendOutcome::UpgradedInPlace;
        upgrade_location = current;
        upgrade_blocks = 1;
    } else {
        Extent block = allocateBlocks(1, &file, mode_);
        if (!block.valid()) {
            result.outcome = AppendOutcome::NoSpace;
            return result;
        }
        Location upgraded{cgOfGlobalBlock(block.start_block), block.start_block, 0};
        migrateTailData(current, old_length, upgraded);
        group.freeFragmentRangeLocal(local_block * fpb + current.frag, old_length);
        file.extents.push_back(block);
        ++file.relocations;
        upgrade_outcome = AppendOutcome::UpgradedRelocated;
        upgrade_location = upgraded;
        upgrade_blocks = 1;
    }
    file.tail = Tail{};

    const uint32_t overflow = fragments - fill_needed;  // == target_length - fpb
    AppendResult rest = allocateInitialTail(file, overflow);
    if (!rest.ok()) {
        return rest;
    }
    file.size_bytes += added_bytes;
    result.outcome = upgrade_outcome;
    result.location = rest.location.valid() ? rest.location : upgrade_location;
    result.tail_length = rest.tail_length;
    result.blocks_allocated = upgrade_blocks + rest.blocks_allocated;
    afterMutation();
    return result;
}

Extent FfsCore::allocateCluster(File& file, uint32_t block_count) {
    Extent extent = allocateBlocks(block_count, &file, mode_);
    if (extent.valid()) {
        file.extents.push_back(extent);
    }
    afterMutation();
    return extent;
}

uint32_t FfsCore::attachIndirectBlock(File& file) {
    Extent indirect = allocateBlocks(1, &file, mode_);
    if (!indirect.valid()) {
        return kInvalidId;
    }
    file.indirect_blocks.push_back(indirect.start_block);
    file.has_indirect = true;

    if (file.tail.valid()) {
        const Tail old_tail = file.tail;
        Extent data_block = allocateBlocks(1, &file, mode_);
        if (!data_block.valid()) {
            // Roll back the indirect allocation to keep state consistent.
            releaseGlobalBlock(indirect.start_block);
            file.indirect_blocks.pop_back();
            file.has_indirect = !file.indirect_blocks.empty();
            afterMutation();
            return kInvalidId;
        }

        Location upgraded{cgOfGlobalBlock(data_block.start_block),
                          data_block.start_block, 0};
        migrateTailData(old_tail.start, old_tail.length, upgraded);
        CylinderGroup& old_group = cgs_[old_tail.start.cg];
        const uint32_t old_local_block = old_tail.start.block - old_group.firstBlock();
        old_group.freeFragmentRangeLocal(
            old_local_block * config_.frags_per_block + old_tail.start.frag,
            old_tail.length);
        file.extents.push_back(data_block);
        file.tail = Tail{};
        ++file.relocations;
    }
    afterMutation();
    return indirect.start_block;
}

void FfsCore::releaseGlobalBlock(uint32_t global_block) {
    const uint32_t cg = cgOfGlobalBlock(global_block);
    CylinderGroup& group = cgs_[cg];
    group.freeWholeBlockLocal(global_block - group.firstBlock());
}

void FfsCore::releaseFile(File& file) {
    for (const Extent& extent : file.extents) {
        for (uint32_t i = 0; i < extent.block_count; ++i) {
            releaseGlobalBlock(extent.start_block + i);
        }
    }
    for (uint32_t indirect_block : file.indirect_blocks) {
        releaseGlobalBlock(indirect_block);
    }
    if (file.tail.valid()) {
        CylinderGroup& group = cgs_[file.tail.start.cg];
        const uint32_t local_block = file.tail.start.block - group.firstBlock();
        group.freeFragmentRangeLocal(
            local_block * config_.frags_per_block + file.tail.start.frag,
            file.tail.length);
    }

    file.extents.clear();
    file.indirect_blocks.clear();
    file.tail = Tail{};
    file.has_indirect = false;
    file.size_bytes = 0;
    file.relocations = 0;
    afterMutation();
}

bool FfsCore::verifyInvariants(std::string* error) const {
    for (uint32_t cg = 0; cg < cgCount(); ++cg) {
        if (!cgs_[cg].verifyInvariants(error)) {
            return false;
        }
    }
    return true;
}

bool FfsCore::verifyEmpty(std::string* error) const {
    if (!verifyInvariants(error)) {
        return false;
    }
    for (uint32_t cg = 0; cg < cgCount(); ++cg) {
        const CylinderGroup& group = cgs_[cg];
        const uint32_t expected_fragments = group.blockCount() * group.fragsPerBlock();
        if (group.freeFragmentCount() != expected_fragments) {
            if (error != nullptr) {
                *error = "CG " + std::to_string(cg) + " fragment bitmap not fully free";
            }
            return false;
        }
        if (group.freeBlockCount() != group.blockCount()) {
            if (error != nullptr) {
                *error = "CG " + std::to_string(cg) + " block bitmap not fully free";
            }
            return false;
        }
        for (uint32_t length = 1; length < group.fragsPerBlock(); ++length) {
            if (group.histogram()[static_cast<std::size_t>(length)] != 0u) {
                if (error != nullptr) {
                    *error = "CG " + std::to_string(cg) + " histogram bucket " +
                             std::to_string(length) + " leaked";
                }
                return false;
            }
        }
    }
    return true;
}

}  // namespace ffscore

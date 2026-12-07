#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace yaffs2lite {

// Geometry of the simulated NAND array. All sizes are in bytes.
struct NandGeometry {
    uint32_t num_blocks = 16;   // total erase blocks in the array
    uint32_t pages_per_block = 16;
    uint32_t page_size = 512;
    uint32_t oob_size = 32;     // spare area size per page

    uint64_t total_pages() const {
        return static_cast<uint64_t>(num_blocks) * pages_per_block;
    }
};

// OOB object label carried by every programmed page:
// (seq_num, obj_id, chunk_id, n_bytes). chunk_id == 0 marks an
// object header, chunk_id >= 1 marks a file data chunk.
struct Tag {
    uint32_t seq_num = 0;
    uint32_t obj_id = 0;
    uint32_t chunk_id = 0;
    uint32_t n_bytes = 0;
    uint32_t crc = 0; // covers data + serialized tag prefix

    static constexpr std::size_t kSerializedSize = 20;
    void serialize(uint8_t out[kSerializedSize]) const;
    static Tag deserialize(const uint8_t in[kSerializedSize]);
};

enum class NandStatus {
    Ok,
    BadBlock,       // block is marked bad
    NotErased,      // page was already programmed (no in-place overwrite)
    InvalidArg,
    CrcError,       // stored data/tag fails checksum on read
};

// Thrown when an armed power-loss point is reached during programming.
// The partially written page is left in a torn state and is ignored
// by every subsequent read, exactly like a write interrupted by reset.
class PowerLossException : public std::runtime_error {
public:
    explicit PowerLossException(const char* message)
        : std::runtime_error(message) {}
};

// In-memory simulated NAND array enforcing real NAND constraints:
//   * pages must be programmed sequentially inside an erased block
//   * pages cannot be overwritten in place
//   * an erase operation resets a whole block at once
//   * bad blocks reject all programming/erase operations
class NandSim {
public:
    explicit NandSim(NandGeometry geometry);

    const NandGeometry& geometry() const noexcept { return geometry_; }

    // Sequential page program. data length must equal page_size; the tag
    // is stored inside the OOB spare area together with a CRC.
    NandStatus programPage(uint32_t block, uint32_t page,
                           const std::vector<uint8_t>& data, const Tag& tag);

    // Read back one page and its tag. Torn (interrupted) pages and
    // erased pages return CrcError; checksum failures return CrcError.
    NandStatus readPage(uint32_t block, uint32_t page,
                        std::vector<uint8_t>& data, Tag& tag) const;

    // Erase a whole block.
    NandStatus eraseBlock(uint32_t block);

    bool isBadBlock(uint32_t block) const;
    void markBad(uint32_t block);

    // Fault injection: next N program attempts fail (program failure),
    // marking the affected block bad. 0 disables the injection.
    void injectProgramFailure(uint32_t count = 1);

    // Fault injection: next N erase attempts fail, marking the block bad.
    void injectEraseFailure(uint32_t count = 1);

    // Arm a deterministic power-loss point: the program call that reaches
    // this absolute program count leaves a torn page and throws.
    void armPowerLossAtProgram(uint64_t program_index);
    void disarmPowerLoss() noexcept;
    uint64_t programCount() const noexcept { return program_count_; }

    // Multi-page transaction barrier. When enabled, a power loss during
    // one program invalidates every page of the current group, so an
    // interrupted multi-page write never commits partially.
    void beginAtomicGroup() noexcept {
        if (group_depth_++ > 0) {
            return;
        }
        group_active_ = true;
        group_pages_.clear();
    }
    void endAtomicGroup() noexcept {
        if (group_depth_ > 0) {
            --group_depth_;
        }
        if (group_depth_ > 0) {
            return;
        }
        group_active_ = false;
        group_pages_.clear();
    }

    // Returns true when the page holds a completed (readable) program.
    bool pageIsProgrammed(uint32_t block, uint32_t page) const;

    // Test helper: flip a stored byte so the CRC check detects corruption.
    void corruptPageDataForTest(uint32_t block, uint32_t page);

    uint32_t badBlockCount() const noexcept { return bad_block_count_; }

private:
    struct PageState {
        bool programmed = false;
        bool torn = false;
        std::vector<uint8_t> data;
        std::vector<uint8_t> oob;
    };

    struct BlockState {
        bool bad = false;
        std::vector<PageState> pages;
    };

    bool validPage(uint32_t block, uint32_t page) const;
    PageState& page(uint32_t block, uint32_t page);
    const PageState& page(uint32_t block, uint32_t page) const;

    NandGeometry geometry_;
    std::vector<BlockState> blocks_;
    uint32_t program_failures_remaining_ = 0;
    uint32_t erase_failures_remaining_ = 0;
    bool power_loss_armed_ = false;
    uint64_t power_loss_at_ = 0;
    uint64_t program_count_ = 0;
    uint32_t bad_block_count_ = 0;
    bool group_active_ = false;
    uint32_t group_depth_ = 0;
    std::vector<std::pair<uint32_t, uint32_t>> group_pages_;
};

} // namespace yaffs2lite

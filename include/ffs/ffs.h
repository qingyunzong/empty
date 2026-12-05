// FFS/UFS2-style cylinder group bitmap, fragment tail upgrade and contiguous
// cluster allocation core. Embeddable C++17, standard library only.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ffscore {

inline constexpr uint32_t kInvalidId = 0xFFFFFFFFu;

// Allocation optimization policy (FFS fs_optim equivalent).
enum class OptMode : uint8_t {
    Time = 0,  // OPT_TIME: in-place / same-CG contiguity and locality first
    Space = 1  // OPT_SPACE: best-fit packing of small free runs first
};

const char* optimizationModeName(OptMode mode) noexcept;

// Geometry of the emulated volume. Defaults match the prompt: 1 KiB fragments,
// 8 fragments per 8 KiB physical block.
struct Config {
    uint32_t fragment_size = 1024;          // bytes per fragment
    uint32_t frags_per_block = 8;            // fragments per physical block
    uint32_t blocks_per_cg = 32;             // physical blocks per cylinder group
    uint32_t cg_count = 4;                   // number of cylinder groups
    uint32_t minfree_percent = 8;             // free-space floor for OPT_SPACE
    uint32_t recovery_margin_percent = 2;    // hysteresis to return to OPT_TIME
};

// A fragment/block address resolved through the CG geometry.
struct Location {
    uint32_t cg = kInvalidId;
    uint32_t block = kInvalidId;  // global physical block index
    uint32_t frag = kInvalidId;  // fragment index inside the block [0, fpb)

    bool valid() const noexcept {
        return cg != kInvalidId && block != kInvalidId && frag != kInvalidId;
    }
};

// A contiguous run of whole physical blocks (a cluster extent).
struct Extent {
    uint32_t start_block = kInvalidId;  // global physical block index
    uint32_t block_count = 0;           // number of contiguous whole blocks

    bool valid() const noexcept {
        return start_block != kInvalidId && block_count > 0;
    }
};

// The partial-block tail of a file: `length` contiguous fragments that never
// cross a physical block boundary (1 <= length < frags_per_block).
struct Tail {
    Location start;
    uint32_t length = 0;

    bool valid() const noexcept {
        return length > 0 && start.valid();
    }
};

struct File {
    uint32_t id = kInvalidId;
    std::vector<Extent> extents;             // whole-block data extents
    std::vector<uint32_t> indirect_blocks;   // global blocks holding indirect maps
    Tail tail;                               // optional fragment tail
    bool has_indirect = false;               // large file: fragment tails forbidden
    uint64_t size_bytes = 0;
    uint32_t relocations = 0;                // tail migration count

    uint32_t dataFragmentCount(uint32_t frags_per_block) const;
};

// Optional backing storage. The core only reads/writes it while migrating a
// tail, so an allocation-only embedding may pass nullptr.
class BlockDevice {
public:
    virtual ~BlockDevice() = default;
    virtual void readBytes(uint64_t offset, void* buffer, std::size_t length) = 0;
    virtual void writeBytes(uint64_t offset, const void* buffer, std::size_t length) = 0;
};

// RAM-backed device for tests and embedded bring-up.
class MemoryDevice final : public BlockDevice {
public:
    explicit MemoryDevice(uint64_t size_bytes);

    void readBytes(uint64_t offset, void* buffer, std::size_t length) override;
    void writeBytes(uint64_t offset, const void* buffer, std::size_t length) override;

    const std::vector<uint8_t>& buffer() const noexcept { return storage_; }
    uint64_t size() const noexcept { return static_cast<uint64_t>(storage_.size()); }

private:
    std::vector<uint8_t> storage_;
};

// Compact bit vector; a set bit means "free" in allocation maps.
class BitMap {
public:
    BitMap() = default;
    BitMap(uint32_t bit_count, bool initial_value);

    void reset(uint32_t bit_count, bool initial_value);
    uint32_t size() const noexcept { return bit_count_; }
    bool test(uint32_t index) const;
    void set(uint32_t index);
    void clear(uint32_t index);
    uint32_t countSet() const noexcept;

private:
    std::vector<uint64_t> words_;
    uint32_t bit_count_ = 0;
};

struct RunInfo {
    uint32_t start;
    uint32_t length;
};

// Snapshot of a cylinder group summary (CG summary / cg_frsum analog).
struct CgSummary {
    uint32_t id = 0;
    uint32_t first_block = 0;
    uint32_t block_count = 0;
    uint32_t free_blocks = 0;
    uint32_t free_fragments = 0;
    std::vector<uint32_t> fragment_histogram;  // index 1..frags_per_block-1
};

// One cylinder group. Maintains the fragment-level free bitmap, the histogram
// of maximal free fragment runs of length 1..fpb-1 inside each block, and the
// whole-block (cluster) free bitmap. A maximal run of exactly fpb fragments
// is a fully free block and is tracked by the block bitmap instead of the
// histogram. Every fragment run is confined to one physical block.
class CylinderGroup {
public:
    CylinderGroup(uint32_t id, uint32_t first_block, uint32_t block_count,
                  uint32_t frags_per_block);

    uint32_t id() const noexcept { return id_; }
    uint32_t firstBlock() const noexcept { return first_block_; }
    uint32_t blockCount() const noexcept { return block_count_; }
    uint32_t fragsPerBlock() const noexcept { return frags_per_block_; }
    uint32_t firstFragment() const noexcept { return first_block_ * frags_per_block_; }

    const BitMap& fragmentFreeMap() const noexcept { return fragment_free_; }
    const BitMap& blockFreeMap() const noexcept { return block_free_; }
    const std::vector<uint32_t>& histogram() const noexcept { return histogram_; }

    uint32_t freeFragmentCount() const;
    uint32_t freeBlockCount() const;

    CgSummary summary() const;
    std::vector<RunInfo> runsInBlock(uint32_t local_block) const;

    // True iff fragments [first_frag, first_frag+length) inside local_block
    // are all free and the range stays inside the block boundary.
    bool rangeFreeInBlock(uint32_t local_block, uint32_t first_frag,
                          uint32_t length) const;

    // Best-fit slot for k contiguous fragments (1 <= k < fpb) in this CG:
    // smallest maximal run length L >= k with histogram[L] > 0, ties resolved
    // by lowest local block then lowest run start. Returns the run start; the
    // caller carves exactly k fragments at that position.
    bool findFragmentSlot(uint32_t k, Location& out,
                          uint32_t* maximal_run_length = nullptr) const;

    // Contiguous free whole-block (cluster) searches.
    uint32_t findBlockRunFirstFit(uint32_t block_count) const;
    bool findBlockRunBestFit(uint32_t block_count, uint32_t& start_local,
                             uint32_t& run_length) const;

    // Mutation primitives; each keeps fragment map, block map and histogram
    // consistent. Local indices are relative to this CG.
    void allocateFragmentRangeLocal(uint32_t local_first_frag, uint32_t length);
    void freeFragmentRangeLocal(uint32_t local_first_frag, uint32_t length);
    void allocateWholeBlockLocal(uint32_t local_block);
    void freeWholeBlockLocal(uint32_t local_block);

    bool verifyInvariants(std::string* error = nullptr) const;

private:
    void updateHistogramForBlock(uint32_t local_block, bool add);
    void refreshBlockFreeBit(uint32_t local_block);

    uint32_t id_;
    uint32_t first_block_;
    uint32_t block_count_;
    uint32_t frags_per_block_;
    BitMap fragment_free_;  // local fragment index, 1 = free
    BitMap block_free_;     // local block index, 1 = wholly free
    std::vector<uint32_t> histogram_;  // histogram_[run_length], 1..fpb-1
};

enum class AppendOutcome : uint8_t {
    Noop = 0,
    NewTail,             // a fresh fragment tail was allocated
    WholeBlocks,         // fresh whole-block extent(s), optionally plus a tail
    InPlaceExtended,     // existing tail grew inside its current block
    RelocatedTail,       // tail moved to another fragment slot; old run freed
    UpgradedInPlace,     // tail reached a full block in its current block
    UpgradedRelocated,   // tail migrated into a fresh whole block
    IndirectBlocks,      // file with indirect blocks: whole blocks only
    NoSpace              // allocation failed; consistent state preserved
};

struct AppendResult {
    AppendOutcome outcome = AppendOutcome::NoSpace;
    Location location;            // new tail or upgrade location
    uint32_t tail_length = 0;     // resulting tail length (0 when no tail)
    uint32_t blocks_allocated = 0;  // whole blocks consumed by this call

    bool ok() const noexcept { return outcome != AppendOutcome::NoSpace; }
    const char* outcomeName() const noexcept;
};

// Top-level embeddable core: geometry, cylinder group array, global policy
// state and the file tail grow / in-place extend / relocate / upgrade
// state machine.
class FfsCore {
public:
    explicit FfsCore(Config config = Config{});
    FfsCore(Config config, BlockDevice* device);

    const Config& config() const noexcept { return config_; }
    BlockDevice* device() const noexcept { return device_; }

    uint32_t cgCount() const noexcept { return static_cast<uint32_t>(cgs_.size()); }
    CylinderGroup& cg(uint32_t id);
    const CylinderGroup& cg(uint32_t id) const;

    uint32_t totalBlocks() const noexcept;
    uint32_t totalFragments() const noexcept;
    uint32_t freeBlocks() const;
    uint32_t freeFragments() const;
    double freeRatio() const;

    OptMode mode() const noexcept { return mode_; }
    uint64_t autoSwitchCount() const noexcept { return auto_switches_; }
    void setMode(OptMode mode) noexcept { mode_ = mode; }
    OptMode evaluatePolicy();

    File createFile();

    // Append `fragments` fragment-units (one unit == fragment_size bytes) to
    // a file, implementing in-place extension, best-bucket relocation and
    // whole-block upgrade per the FFS tail rules.
    AppendResult appendFragments(File& file, uint32_t fragments);

    // Allocate a contiguous whole-block cluster and attach it to the file.
    Extent allocateCluster(File& file, uint32_t block_count);

    // Allocate an indirect metadata block, mark the file as indirect-bearing
    // and force any fragment tail to be upgraded to a whole block.
    uint32_t attachIndirectBlock(File& file);

    // Release every block, indirect block and tail fragment of a file.
    void releaseFile(File& file);

    // Strategy queries (selection without mutation). `hint` is the owning
    // file and drives OPT_TIME same-CG locality.
    bool findFragmentSlot(uint32_t fragment_count, const File* hint,
                          OptMode mode, Location& out) const;
    bool findBlockSlot(uint32_t block_count, const File* hint,
                       OptMode mode, Extent& out) const;

    uint32_t cgOfGlobalBlock(uint32_t global_block) const;
    uint64_t fragmentByteOffset(uint32_t global_fragment) const;
    uint64_t blockByteOffset(uint32_t global_block) const;

    bool verifyInvariants(std::string* error = nullptr) const;
    bool verifyEmpty(std::string* error = nullptr) const;

private:
    uint32_t preferredCg(const File* hint) const;
    bool selectBlockRun(uint32_t block_count, const File* hint, OptMode mode,
                        uint32_t& cg_out, uint32_t& local_start_out) const;
    Extent allocateBlocks(uint32_t block_count, const File* hint, OptMode mode);
    bool allocateFragmentRun(uint32_t fragment_count, const File* hint,
                            OptMode mode, Location& out);
    AppendResult allocateInitialTail(File& file, uint32_t fragments);
    void migrateTailData(const Location& source, uint32_t fragment_count,
                        const Location& destination) const;
    void releaseGlobalBlock(uint32_t global_block);
    void afterMutation();

    Config config_;
    BlockDevice* device_ = nullptr;
    std::vector<CylinderGroup> cgs_;
    OptMode mode_ = OptMode::Time;
    uint64_t auto_switches_ = 0;
    uint32_t next_file_id_ = 1;
};

}  // namespace ffscore

#pragma once

#include <cstdint>
#include <stdexcept>
#include <vector>

namespace lsfs {

constexpr int LSFS_OK = 0;
constexpr int LSFS_E_IO = -1;
constexpr int LSFS_E_RANGE = -2;
constexpr int LSFS_E_NOSPC = -3;
constexpr int LSFS_E_NOTFOUND = -4;
constexpr int LSFS_E_EXISTS = -5;
constexpr int LSFS_E_INVAL = -6;
constexpr int LSFS_E_CORRUPT = -7;
constexpr int LSFS_E_NOTEMPTY = -8;

// Thrown by FaultBlockDevice when a simulated power loss truncates a write.
// The whole kernel is designed so that unwinding through this exception and
// remounting the same device yields a consistent previous state.
class PowerLoss : public std::runtime_error {
public:
    PowerLoss() : std::runtime_error("simulated power-loss truncation") {}
};

// Minimal simulated NOR flash block device.
//
// Flash semantics modelled here:
//  - erase() returns a block to the all-0xFF state;
//  - program() can only clear bits (1 -> 0), so it applies a bitwise AND
//    between the current contents and the programmed bytes;
//  - all accesses are bounds checked.
class BlockDevice {
public:
    virtual ~BlockDevice() = default;

    virtual std::uint32_t blockSize() const = 0;
    virtual std::uint32_t blockCount() const = 0;

    virtual int read(std::uint32_t block, std::uint32_t offset, void* dst,
                     std::uint32_t len) = 0;
    virtual int program(std::uint32_t block, std::uint32_t offset,
                        const void* src, std::uint32_t len) = 0;
    virtual int erase(std::uint32_t block) = 0;
};

class MemoryBlockDevice : public BlockDevice {
public:
    MemoryBlockDevice(std::uint32_t blockSize, std::uint32_t blockCount);

    std::uint32_t blockSize() const override { return block_size_; }
    std::uint32_t blockCount() const override { return block_count_; }

    int read(std::uint32_t block, std::uint32_t offset, void* dst,
             std::uint32_t len) override;
    int program(std::uint32_t block, std::uint32_t offset, const void* src,
                std::uint32_t len) override;
    int erase(std::uint32_t block) override;

    // Direct access to the raw simulated flash bytes of one block
    // (tests / diagnostics); the returned pointer owns blockSize() bytes.
    std::uint8_t* blockData(std::uint32_t block);
    const std::uint8_t* blockData(std::uint32_t block) const;

    MemoryBlockDevice snapshot() const;

private:
    std::uint32_t block_size_;
    std::uint32_t block_count_;
    std::vector<std::uint8_t> memory_;
};

// Wraps a BlockDevice and injects power-loss truncation at a precise byte
// budget.  Two modes are provided:
//
//  - armCutAtBytes(k): a phase window starts; at most k payload bytes of
//    program() calls are persisted in order.  The program call that crosses
//    the budget is written only with its prefix and then PowerLoss is thrown.
//    k == total phase bytes lets the phase complete (the control case).
//  - armSingleCallPrefix(k): the very next program() call is truncated to its
//    first k bytes.
//
// In observe mode (no arming) every call is passed through and the number of
// programmed payload bytes is counted, which lets tests measure a phase's
// exact byte length before enumerating every cut position.
class FaultBlockDevice : public BlockDevice {
public:
    explicit FaultBlockDevice(BlockDevice& inner);

    std::uint32_t blockSize() const override { return inner_.blockSize(); }
    std::uint32_t blockCount() const override { return inner_.blockCount(); }

    int read(std::uint32_t block, std::uint32_t offset, void* dst,
             std::uint32_t len) override;
    int program(std::uint32_t block, std::uint32_t offset, const void* src,
                std::uint32_t len) override;
    int erase(std::uint32_t block) override;

    void armCutAtBytes(std::uint64_t cutBytes);
    void armSingleCallPrefix(std::uint32_t prefixBytes);
    void disarm();

    bool faultFired() const { return fired_; }
    bool armed() const { return armed_; }

    std::uint64_t programmedBytes() const { return total_programmed_; }
    void resetProgramCount() { total_programmed_ = 0; }

private:
    BlockDevice& inner_;
    bool armed_ = false;
    bool fired_ = false;
    bool single_call_ = false;
    std::uint64_t budget_ = 0;
    std::uint64_t window_used_ = 0;
    std::uint32_t single_prefix_ = 0;
    std::uint64_t total_programmed_ = 0;
};

// Little-endian helpers shared by the on-disk codecs.
void putU16(std::uint8_t* p, std::uint16_t v);
void putU32(std::uint8_t* p, std::uint32_t v);
std::uint16_t getU16(const std::uint8_t* p);
std::uint32_t getU32(const std::uint8_t* p);

}  // namespace lsfs

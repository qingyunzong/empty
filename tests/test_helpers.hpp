#pragma once

#include "dm_snapshot/byte_device.hpp"
#include "dm_snapshot/exception_store.hpp"
#include "dm_snapshot/snapshot.hpp"
#include "minitest.hpp"

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace dmsnap_test {

using namespace dmsnap;

// Small geometry used by most tests: a metadata chunk holds exactly M=4
// 16-byte records when chunk_size == 64.
constexpr std::uint32_t kSmallChunk = 64;
constexpr std::uint32_t kSmallM = 4;

std::uint8_t seedByte(std::uint64_t chunk, std::size_t position);
std::uint8_t writeByte(std::uint64_t chunk, std::size_t position);

void fillSeed(std::uint8_t* buffer, std::uint32_t chunk_size,
              std::uint64_t chunk);
void fillWrite(std::uint8_t* buffer, std::uint32_t chunk_size,
               std::uint64_t chunk);

bool bytesEqual(const std::uint8_t* a, const std::uint8_t* b,
                std::size_t length);

// Compares one device chunk against the deterministic seed/write pattern.
bool chunkMatches(ByteDevice& device, std::uint64_t chunk,
                  std::uint32_t chunk_size, bool write_pattern);

// RAII temporary directory rooted at $TMPDIR (the task-provided scratch).
class TempDir {
public:
    TempDir();
    ~TempDir();

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    std::filesystem::path subdir(const std::string& name) const;
    std::string file(const std::string& name) const;
    const std::filesystem::path& root() const { return root_; }

private:
    std::filesystem::path root_;
};

// Wraps a device and records every write range (for merge-order audits).
class LoggingDevice final : public ByteDevice {
public:
    struct Write {
        std::size_t offset;
        std::size_t length;
    };

    explicit LoggingDevice(ByteDevice& inner) : inner_(inner) {}

    std::size_t size() const override { return inner_.size(); }
    void readBytes(std::size_t offset, void* dst, std::size_t length) override {
        inner_.readBytes(offset, dst, length);
    }
    void writeBytes(std::size_t offset, const void* src,
                     std::size_t length) override {
        writes.push_back(Write{offset, length});
        inner_.writeBytes(offset, src, length);
    }
    void flush() override { inner_.flush(); }

    ByteDevice& inner() { return inner_; }
    std::vector<Write> writes;

private:
    ByteDevice& inner_;
};

// Thrown by CrashDevice to simulate sudden power loss mid-workload.
class PowerLoss : public std::runtime_error {
public:
    PowerLoss() : std::runtime_error("simulated power loss") {}
};

enum class CrashMode {
    // Crash before the write call reaches the device.
    Before,
    // Crash after the full write is durable.
    After,
    // Persist only the first half of a chunk-sized write, then crash
    // (simulates a truncated/torn block write). Metadata records (16 bytes)
    // are treated atomically and fall back to After.
    PartialChunk
};

struct CrashController {
    int target_ordinal = -1;  // 1-based global write ordinal that crashes
    int write_count = 0;
    CrashMode mode = CrashMode::After;

    bool hit = false;
    bool hit_on_cow = false;
    std::size_t hit_offset = 0;
    std::size_t hit_length = 0;
};

// Fault-injecting device wrapper shared by the origin and COW devices so the
// crash point is counted across the whole protocol.
class CrashDevice final : public ByteDevice {
public:
    CrashDevice(ByteDevice& inner, CrashController& controller, bool is_cow)
        : inner_(inner), controller_(controller), is_cow_(is_cow) {}

    std::size_t size() const override { return inner_.size(); }
    void readBytes(std::size_t offset, void* dst, std::size_t length) override {
        inner_.readBytes(offset, dst, length);
    }
    void writeBytes(std::size_t offset, const void* src,
                     std::size_t length) override {
        ++controller_.write_count;
        if (controller_.target_ordinal >= 0 &&
            controller_.write_count == controller_.target_ordinal) {
            controller_.hit = true;
            controller_.hit_on_cow = is_cow_;
            controller_.hit_offset = offset;
            controller_.hit_length = length;

            if (controller_.mode == CrashMode::Before) {
                throw PowerLoss();
            }
            if (controller_.mode == CrashMode::PartialChunk && length >= 32) {
                inner_.writeBytes(offset, src, length / 2);
                inner_.flush();
                throw PowerLoss();
            }
            inner_.writeBytes(offset, src, length);
            inner_.flush();
            throw PowerLoss();
        }
        inner_.writeBytes(offset, src, length);
    }
    void flush() override { inner_.flush(); }

private:
    ByteDevice& inner_;
    CrashController& controller_;
    bool is_cow_;
};

// Builds a zero-initialized origin memory device seeded with the pattern.
std::unique_ptr<MemoryByteDevice> makeSeededOrigin(std::uint64_t chunk_count,
                                                   std::uint32_t chunk_size);

// COW device capacity for `regions` full cycles plus the header chunk.
std::size_t cowCapacityBytes(std::uint32_t chunk_size, std::uint32_t m,
                             std::size_t regions);

}  // namespace dmsnap_test

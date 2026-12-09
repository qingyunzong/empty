#pragma once

#include "ringlog/memory_storage.hpp"
#include "ringlog/format.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>

namespace ringlog::sim {

class PowerLoss : public std::runtime_error {
public:
    explicit PowerLoss(const std::string& message) : std::runtime_error(message) {}
};

enum class TearKind {
    HalfSector,
    RandomByte,
    SectorBoundary,
};

struct WriteFault {
    bool power_loss = false;
    std::size_t persist_prefix = 0;
};

class CrashController {
public:
    CrashController(std::uint64_t seed, std::uint64_t crash_after_operation,
                    TearKind tear_kind)
        : rng_(seed), crash_after_operation_(crash_after_operation),
          tear_kind_(tear_kind) {}

    bool crashed() const noexcept { return crashed_.load(std::memory_order_acquire); }

    void force_crash() noexcept { crashed_.store(true, std::memory_order_release); }

    WriteFault before_write(std::uint64_t offset, std::size_t length) {
        if (crashed_.load(std::memory_order_acquire)) {
            throw PowerLoss("simulated power loss before write");
        }
        const std::uint64_t operation =
            operations_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (operation >= crash_after_operation_) {
            crashed_.store(true, std::memory_order_release);
            return WriteFault{true, choose_tear_prefix(offset, length)};
        }
        return {};
    }

    void before_sync() {
        if (crashed_.load(std::memory_order_acquire)) {
            throw PowerLoss("simulated power loss before sync");
        }
        const std::uint64_t operation =
            operations_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (operation >= crash_after_operation_) {
            crashed_.store(true, std::memory_order_release);
            throw PowerLoss("simulated power loss at flush boundary");
        }
    }

    std::size_t choose_tear_prefix(std::uint64_t offset, std::size_t length) {
        (void)offset;
        std::lock_guard lock(rng_mutex_);
        const std::size_t sector_count = length / ringlog::kSectorSize;
        if (sector_count == 0) {
            return length / 2;
        }
        std::uniform_int_distribution<std::size_t> sector_distribution(0, sector_count - 1);
        const std::size_t sector = sector_distribution(rng_);
        const std::size_t sector_start = sector * ringlog::kSectorSize;

        switch (tear_kind_) {
        case TearKind::HalfSector:
            return sector_start + ringlog::kSectorSize / 2;
        case TearKind::SectorBoundary:
            return sector_start;
        case TearKind::RandomByte:
        default: {
            std::uniform_int_distribution<std::size_t> byte_distribution(0,
                                                                         ringlog::kSectorSize - 1);
            return sector_start + byte_distribution(rng_);
        }
        }
    }

    TearKind tear_kind() const noexcept { return tear_kind_; }

private:
    std::mt19937_64 rng_;
    std::mutex rng_mutex_;
    std::atomic<std::uint64_t> operations_{0};
    std::atomic<bool> crashed_{false};
    std::uint64_t crash_after_operation_;
    TearKind tear_kind_;
};

class FaultStorage final : public ringlog::IStorage {
public:
    FaultStorage(std::shared_ptr<ringlog::IStorage> disk, CrashController* controller)
        : disk_(std::move(disk)), controller_(controller) {}

    std::uint64_t size() const override { return disk_->size(); }

    void read_at(std::uint64_t offset, void* destination,
                 std::uint64_t length) const override {
        disk_->read_at(offset, destination, length);
    }

    void write_at(std::uint64_t offset, const void* source, std::uint64_t length) override {
        const WriteFault fault = controller_->before_write(offset, length);
        if (fault.power_loss) {
            if (fault.persist_prefix != 0) {
                disk_->write_at(offset, source, fault.persist_prefix);
            }
            throw PowerLoss("simulated half-sector tear power loss");
        }
        disk_->write_at(offset, source, length);
    }

    void sync() override {
        controller_->before_sync();
        disk_->sync();
    }

private:
    std::shared_ptr<ringlog::IStorage> disk_;
    CrashController* controller_;
};

inline std::vector<std::uint8_t> make_random_payload(std::uint64_t seed, int worker,
                                                     int iteration, std::mt19937_64& rng,
                                                     std::uint32_t max_length) {
    std::uniform_int_distribution<std::uint32_t> length_distribution(0, max_length);
    const std::uint32_t length = length_distribution(rng);
    std::vector<std::uint8_t> payload(length);
    for (std::uint32_t index = 0; index < length; ++index) {
        payload[index] = static_cast<std::uint8_t>(rng() & 0xFFu);
    }
    if (length >= 16) {
        const std::uint64_t marker = 0x524C4F4745504C31ULL; // "RLG EPL1"
        std::memcpy(payload.data(), &marker, sizeof(marker));
        const std::uint64_t identity =
            seed ^ (static_cast<std::uint64_t>(worker) << 32) ^
            static_cast<std::uint64_t>(iteration) * 0x9E3779B97F4A7C15ULL;
        std::memcpy(payload.data() + 8, &identity, sizeof(identity));
    }
    return payload;
}

} // namespace ringlog::sim

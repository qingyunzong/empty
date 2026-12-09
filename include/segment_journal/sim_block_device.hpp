#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <vector>

#include "segment_journal/block_device.hpp"
#include "segment_journal/types.hpp"

namespace sj {

struct SimOptions {
    uint64_t capacity = 0;
    uint64_t rng_seed = 0x9e3779b97f4a7c15ULL;
    // 每个被 fsync 的脏页按该概率发生扇区级撕裂写（仅前 1~3 个扇区持久化），
    // 用于模拟掉电瞬间正在进行的页写被物理截断。
    uint32_t torn_prob_permille = 0;
};

// 仿真块设备：
//  - durable_ 代表介质，掉电后保留；page cache 代表易失写缓存，掉电即失；
//  - 只有 fsync 才把脏页推送到介质；推送可按概率产生撕裂页；
//  - lose_power() 立即清空缓存并令设备失活，模拟突发断电；
//  - power_cycle() 重新上电，介质内容保持不变。
class SimBlockDevice final : public IBlockDevice {
public:
    explicit SimBlockDevice(SimOptions options)
        : options_(options),
          state_(options.capacity, uint8_t{0}),
          cache_(options.capacity, uint8_t{0}),
          dirty_(page_count(options.capacity), false),
          rng_(options.rng_seed ? options.rng_seed : 1) {}

    static uint64_t required_bytes(uint64_t wanted) {
        return ((wanted + kPageSize - 1) / kPageSize) * kPageSize;
    }

    uint64_t capacity() const override { return options_.capacity; }

    void set_torn_probability(uint32_t permille) {
        std::lock_guard lock(mutex_);
        options_.torn_prob_permille = std::min(permille, 1000u);
    }

    void pwrite(uint64_t offset, std::span<const uint8_t> data) override {
        std::lock_guard lock(mutex_);
        ensure_alive();
        check_range(offset, data.size());
        if (data.empty()) {
            return;
        }
        std::memcpy(cache_.data() + offset, data.data(), data.size());
        const uint64_t first = offset / kPageSize;
        const uint64_t last = (offset + data.size() - 1) / kPageSize;
        for (uint64_t page = first; page <= last; ++page) {
            dirty_[page] = true;
        }
    }

    void pread(uint64_t offset, std::span<uint8_t> out) override {
        std::lock_guard lock(mutex_);
        check_range(offset, out.size());
        // 读同样需要加锁；设备失活后仍允许读取介质（恢复阶段）。
        std::memcpy(out.data(), state_.data() + offset, out.size());
    }

    void fsync() override {
        std::lock_guard lock(mutex_);
        ensure_alive();
        for (size_t page = 0; page < dirty_.size(); ++page) {
            if (!dirty_[page]) {
                continue;
            }
            const uint64_t page_offset = page * kPageSize;
            const uint64_t limit = std::min<uint64_t>(
                kPageSize, options_.capacity - page_offset);
            uint64_t persist_bytes = limit;

            if (options_.torn_prob_permille > 0 &&
                next_u32(1000) < options_.torn_prob_permille) {
                // 页内 8 个扇区，仅前 1..3 个扇区落盘，其余保持介质原值
                //（此处介质初值为零），形成可被校验和捕获的撕裂记录。
                constexpr uint32_t kSector = 512;
                const uint32_t sectors = 1 + next_u32(3);
                persist_bytes = std::min<uint64_t>(
                    limit, static_cast<uint64_t>(sectors) * kSector);

                // 撕裂写的物理成因就是掉电：落盘已完成的部分扇区后立即
                // 断电，丢失全部易失缓存，后续写/fsync 直接失败。
                std::memcpy(state_.data() + page_offset,
                            cache_.data() + page_offset, persist_bytes);
                std::fill(cache_.begin(), cache_.end(), uint8_t{0});
                std::fill(dirty_.begin(), dirty_.end(), false);
                alive_ = false;
                throw JournalError("power lost during torn flush");
            }

            std::memcpy(state_.data() + page_offset,
                        cache_.data() + page_offset, persist_bytes);
            dirty_[page] = false;
        }
    }

    // 突发断电：丢弃全部易失缓存与未落盘写，设备进入失活状态。
    void lose_power() {
        std::lock_guard lock(mutex_);
        std::fill(cache_.begin(), cache_.end(), uint8_t{0});
        std::fill(dirty_.begin(), dirty_.end(), false);
        alive_ = false;
    }

    void power_cycle() {
        std::lock_guard lock(mutex_);
        std::fill(cache_.begin(), cache_.end(), uint8_t{0});
        std::fill(dirty_.begin(), dirty_.end(), false);
        alive_ = true;
    }

    // 完全复位：连介质一并清空，供新一轮独立试验使用。
    void reset(uint64_t new_seed = 0) {
        std::lock_guard lock(mutex_);
        std::fill(state_.begin(), state_.end(), uint8_t{0});
        std::fill(cache_.begin(), cache_.end(), uint8_t{0});
        std::fill(dirty_.begin(), dirty_.end(), false);
        alive_ = true;
        if (new_seed != 0) {
            rng_ = new_seed;
        }
    }

    bool alive() const {
        std::lock_guard lock(mutex_);
        return alive_;
    }

    // 测试辅助：检查介质区间是否全零（用于验证截断尾部确实被丢弃）。
    bool durable_range_is_zero(uint64_t offset, uint64_t len) const {
        std::lock_guard lock(mutex_);
        check_range(offset, len);
        for (uint64_t i = offset; i < offset + len; ++i) {
            if (state_[i] != 0) {
                return false;
            }
        }
        return true;
    }

    void truncate(uint64_t offset) override {
        std::lock_guard lock(mutex_);
        ensure_alive();
        assert(offset <= options_.capacity);
        std::fill(state_.begin() + static_cast<ptrdiff_t>(offset), state_.end(),
                  uint8_t{0});
        std::fill(cache_.begin() + static_cast<ptrdiff_t>(offset), cache_.end(),
                  uint8_t{0});
        const uint64_t first_page = offset / kPageSize;
        for (uint64_t page = first_page; page < dirty_.size(); ++page) {
            dirty_[page] = false;
        }
    }

private:
    static size_t page_count(uint64_t capacity) {
        return static_cast<size_t>((capacity + kPageSize - 1) / kPageSize);
    }

    void ensure_alive() const {
        if (!alive_) {
            throw JournalError("simulated device lost power");
        }
    }

    void check_range(uint64_t offset, uint64_t len) const {
        if (len > options_.capacity || offset > options_.capacity - len) {
            throw JournalError("block device access out of range");
        }
    }

    uint32_t next_u32(uint32_t bound) {
        uint64_t x = rng_;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        rng_ = x;
        return static_cast<uint32_t>(x % bound);
    }

    SimOptions options_;
    mutable std::mutex mutex_;
    bool alive_ = true;
    std::vector<uint8_t> state_;
    std::vector<uint8_t> cache_;
    std::vector<bool> dirty_;
    uint64_t rng_;
};

}  // namespace sj

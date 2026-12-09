#pragma once

#include <atomic>
#include <bit>
#include <cassert>
#include <cstdint>
#include <new>
#include <vector>

namespace sj {

// 分段完成位图屏障。
//
// 每个段对应一个 64 位原子字，位 i 表示该段内第 i 个槽已经完成“数据 +
// 槽头”拷贝并提交。写线程在槽位内存上的所有普通写先于 release 发布；
// 刷盘线程通过 acquire 观察位图，因此一旦看到置位，就保证能读到完整、
// 一致的槽内容（release/acquire 同步）。
//
// 位图本身只驻留在预分配的段缓存中、不参与落盘：持久化恢复以槽头 magic、
// 严格递增 seq 与校验和作为更严格的完成判据，位图仅用于在线协调。
class SegmentedCompletionBitmap {
public:
    SegmentedCompletionBitmap(uint32_t segment_count, uint32_t slots_per_segment)
        : slots_per_segment_(slots_per_segment),
          segment_mask_(slots_per_segment == 64
                            ? ~uint64_t{0}
                            : ((uint64_t{1} << slots_per_segment) - 1)),
          words_(segment_count) {
        assert(slots_per_segment >= 1 && slots_per_segment <= 64);
        for (auto& word : words_) {
            word.store(0, std::memory_order_relaxed);
        }
    }

    // vector<atomic> 不可默认移动，显式实现以保证宿主 Journal 可移动。
    SegmentedCompletionBitmap(SegmentedCompletionBitmap&& other) noexcept
        : slots_per_segment_(other.slots_per_segment_),
          segment_mask_(other.segment_mask_),
          words_(other.words_.size()) {
        for (size_t i = 0; i < words_.size(); ++i) {
            words_[i].store(other.words_[i].load(std::memory_order_acquire),
                            std::memory_order_relaxed);
        }
    }

    SegmentedCompletionBitmap& operator=(
        SegmentedCompletionBitmap&& other) noexcept {
        if (this != &other) {
            this->~SegmentedCompletionBitmap();
            new (this) SegmentedCompletionBitmap(std::move(other));
        }
        return *this;
    }

    SegmentedCompletionBitmap(const SegmentedCompletionBitmap&) = delete;
    SegmentedCompletionBitmap& operator=(const SegmentedCompletionBitmap&) =
        delete;

    uint32_t segment_count() const noexcept {
        return static_cast<uint32_t>(words_.size());
    }

    uint32_t slots_per_segment() const noexcept { return slots_per_segment_; }

    uint64_t total_slots() const noexcept {
        return static_cast<uint64_t>(words_.size()) * slots_per_segment_;
    }

    // 发布一个已完成槽。每个全局槽位有且仅有一个属主线程，最多发布一次。
    void publish(uint64_t global_slot_index) noexcept {
        const uint64_t segment = global_slot_index / slots_per_segment_;
        const uint64_t bit = global_slot_index % slots_per_segment_;
        assert(segment < words_.size());
        const uint64_t mask = uint64_t{1} << bit;
        const uint64_t previous = words_[segment].fetch_or(
            mask, std::memory_order_release);
        assert((previous & mask) == 0 && "slot published twice");
        (void)previous;
    }

    bool is_published(uint64_t global_slot_index) const noexcept {
        const uint64_t segment = global_slot_index / slots_per_segment_;
        const uint64_t bit = global_slot_index % slots_per_segment_;
        if (segment >= words_.size()) {
            return false;
        }
        const uint64_t word = words_[segment].load(std::memory_order_acquire);
        return (word & (uint64_t{1} << bit)) != 0;
    }

    // 单个段内从槽 0 开始的连续已发布前缀长度，范围 [0, slots_per_segment]。
    uint32_t segment_prefix(uint32_t segment) const noexcept {
        assert(segment < words_.size());
        const uint64_t word =
            words_[segment].load(std::memory_order_acquire) & segment_mask_;
        // 位 i 置位表示槽 i 完成；连续前缀长度等于首个 0 位的下标。
        return static_cast<uint32_t>(std::countr_zero(~word));
    }

    // 全段视角下从槽 0 开始的连续已提交前缀长度（即“连续已提交前缀”）。
    // 任何空洞都会让扫描在该段内立即停止，绝不会被后续高偏移记录越过。
    uint64_t contiguous_prefix() const noexcept {
        for (uint64_t segment = 0; segment < words_.size(); ++segment) {
            const uint32_t prefix = segment_prefix(static_cast<uint32_t>(segment));
            if (prefix < slots_per_segment_) {
                return segment * slots_per_segment_ + prefix;
            }
        }
        return total_slots();
    }

private:
    uint32_t slots_per_segment_;
    uint64_t segment_mask_;
    std::vector<std::atomic<uint64_t>> words_;
};

}  // namespace sj

#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "segment_journal/block_device.hpp"
#include "segment_journal/completion_bitmap.hpp"
#include "segment_journal/types.hpp"

namespace sj {

struct JournalOptions {
    uint32_t slots_per_segment = kDefaultSlotsPerSegment;
    uint32_t segment_count = kDefaultSegmentCount;
    uint32_t slot_stride = kDefaultSlotStride;
};

struct Reservation {
    uint64_t seq;
    std::span<uint8_t> payload_buffer;
};

using ReplayFn =
    std::function<void(uint64_t seq, std::span<const uint8_t> payload)>;

struct RecoveryResult {
    uint64_t committed_records = 0;
    uint64_t recovered_segments = 0;
    bool hole_detected = false;
};

// 崩溃一致性分段日志内核（纯 C++20、无外部依赖、header-only 可嵌入）。
//
// 并发模型：
//  - 任意数量写线程并发 reserve()：基于原子自增分配全局偏移（seq），
//    随后并行向各自独占的预分配槽缓存拷贝记录；
//  - 拷贝完成后 commit() 在分段完成位图上 release 发布；
//  - 刷盘协调只落盘位图观察到的“连续已提交前缀”，未完成的慢线程槽形成
//    空洞，前缀刷盘绝不越过它；
//  - recover() 重放时在第一个无效槽位处自动截停并截断尾部，保证持久化
//    视图始终是 seq = 0..N-1 的严格连续前缀。
class Journal {
public:
    Journal(IBlockDevice& device, const JournalOptions& options)
        : device_(device),
          options_(options),
          layout_(compute_layout(options, device.capacity())),
          cache_(static_cast<size_t>(device.capacity()), uint8_t{0}),
          bitmap_(options.segment_count, options.slots_per_segment),
          hdr_durable_(options.segment_count, false),
          hdr_dirty_(options.segment_count, false),
          next_seq_(std::make_unique<std::atomic<uint64_t>>(0)),
          flushed_seq_(std::make_unique<std::atomic<uint64_t>>(0)) {
        validate_options(options_);
    }

    static uint64_t required_bytes(const JournalOptions& options) {
        validate_options(options);
        const uint64_t region =
            static_cast<uint64_t>(options.segment_count) *
            (kSegmentHeaderSize +
             static_cast<uint64_t>(options.slots_per_segment) *
                 options.slot_stride);
        return kSuperBlockSize + region;
    }

    uint32_t max_payload() const noexcept {
        return options_.slot_stride -
               static_cast<uint32_t>(sizeof(SlotHeader));
    }

    uint64_t capacity_slots() const noexcept {
        return static_cast<uint64_t>(options_.segment_count) *
               options_.slots_per_segment;
    }

    // 原子自增全局偏移。容量耗尽时返回 nullopt，由调用方退避或扩容。
    std::optional<Reservation> reserve() {
        const uint64_t seq =
            next_seq_->fetch_add(1, std::memory_order_relaxed);
        if (seq >= capacity_slots()) {
            next_seq_->fetch_sub(1, std::memory_order_relaxed);
            return std::nullopt;
        }
        const uint64_t offset = slot_offset(seq);
        uint8_t* payload = cache_.data() + offset + sizeof(SlotHeader);
        return Reservation{seq,
                           std::span<uint8_t>(payload, max_payload())};
    }

    // 提交：写入定长槽头并在分段位图上 release 发布，构成完成屏障。
    void commit(const Reservation& reservation, uint32_t payload_len) {
        if (payload_len > max_payload()) {
            throw JournalError("payload larger than slot capacity");
        }
        const uint64_t seq = reservation.seq;
        const uint64_t offset = slot_offset(seq);

        SlotHeader header{};
        header.magic = kSlotMagic;
        header.seq = seq;
        header.payload_len = payload_len;
        const uint8_t* payload = cache_.data() + offset + sizeof(SlotHeader);
        header.checksum = slot_checksum(header, payload, payload_len);
        std::memcpy(cache_.data() + offset, &header, sizeof(header));

        // release 保证此前所有槽内存写对 acquire 观察方可见。
        bitmap_.publish(seq);
    }

    uint64_t reserved_prefix() const noexcept {
        return next_seq_->load(std::memory_order_relaxed);
    }

    uint64_t committed_prefix() const noexcept {
        return bitmap_.contiguous_prefix();
    }

    uint64_t durable_prefix() const noexcept {
        return flushed_seq_->load(std::memory_order_acquire);
    }

    // 刷盘协调：把连续已提交前缀内、尚未持久化的槽按序写入设备，
    // 一次 fsync 作为持久化屏障，成功后才推进已持久化水位。
    uint64_t flush() {
        const uint64_t committed = bitmap_.contiguous_prefix();
        const uint64_t already =
            flushed_seq_->load(std::memory_order_relaxed);
        if (committed <= already) {
            return already;
        }

        for (uint64_t seq = already; seq < committed; ++seq) {
            const uint32_t segment =
                static_cast<uint32_t>(seq / options_.slots_per_segment);
            if (!hdr_durable_[segment] && !hdr_dirty_[segment]) {
                write_segment_header(segment);
            }
            const uint64_t offset = slot_offset(seq);
            std::span<const uint8_t> slot(cache_.data() + offset,
                                          options_.slot_stride);
            device_.pwrite(offset, slot);
        }

        device_.fsync();  // 持久化屏障：成功后所有槽写均已落介质。

        for (uint64_t seq = already; seq < committed; ++seq) {
            const uint32_t segment =
                static_cast<uint32_t>(seq / options_.slots_per_segment);
            hdr_durable_[segment] = true;
            hdr_dirty_[segment] = false;
        }
        flushed_seq_->store(committed, std::memory_order_release);
        return committed;
    }

    // 格式化全新设备并返回已初始化的日志（持久层已 fsync）。
    static Journal format(IBlockDevice& device,
                          const JournalOptions& options) {
        validate_options(options);
        if (device.capacity() < required_bytes(options)) {
            throw JournalError("device too small for requested journal layout");
        }
        Journal journal(device, options);
        journal.write_super_block();
        device.fsync();
        return journal;
    }

    // 打开已有设备：扫描介质、在第一个空洞处截停、截断尾部并回放前缀。
    // 新实例的预留序号从恢复点继续，保证重启后 seq 不回卷。
    static Journal open(IBlockDevice& device, ReplayFn replay = {}) {
        SuperBlock sb = read_super_block(device);
        JournalOptions options{sb.slots_per_segment, sb.segment_count,
                               sb.slot_stride};
        validate_options(options);
        if (sb.capacity_bytes != device.capacity()) {
            throw JournalError("super block capacity mismatch");
        }
        Journal journal(device, options);
        RecoveryResult result = journal.recover(std::move(replay));
        journal.next_seq_->store(result.committed_records,
                                 std::memory_order_relaxed);
        return journal;
    }

    // 独立恢复入口：扫描设备，自动截停于首个无效槽，截断尾部。
    static RecoveryResult recover(IBlockDevice& device,
                                  ReplayFn replay = {}) {
        SuperBlock sb = read_super_block(device);
        JournalOptions options{sb.slots_per_segment, sb.segment_count,
                               sb.slot_stride};
        validate_options(options);
        Journal journal(device, options);
        return journal.recover(std::move(replay));
    }

private:
    struct Layout {
        uint64_t segment_region;
        uint64_t segment_stride;
    };

    static void validate_options(const JournalOptions& options) {
        if (options.slots_per_segment == 0 ||
            options.slots_per_segment > 64) {
            throw JournalError("slots_per_segment must be in [1, 64]");
        }
        if (options.segment_count == 0) {
            throw JournalError("segment_count must be non-zero");
        }
        if (options.slot_stride < sizeof(SlotHeader) + 1) {
            throw JournalError("slot_stride too small");
        }
        if (options.slot_stride % 8 != 0) {
            throw JournalError("slot_stride must be 8-byte aligned");
        }
    }

    static Layout compute_layout(const JournalOptions& options,
                                 uint64_t device_capacity) {
        Layout layout{};
        layout.segment_stride =
            kSegmentHeaderSize +
            static_cast<uint64_t>(options.slots_per_segment) *
                options.slot_stride;
        layout.segment_region =
            static_cast<uint64_t>(options.segment_count) *
            layout.segment_stride;
        if (device_capacity != 0 &&
            device_capacity < kSuperBlockSize + layout.segment_region) {
            throw JournalError("device too small for requested journal layout");
        }
        return layout;
    }

    uint64_t segment_offset(uint32_t segment) const noexcept {
        return kSuperBlockSize +
               static_cast<uint64_t>(segment) * layout_.segment_stride;
    }

    uint64_t slot_offset(uint64_t seq) const noexcept {
        const uint64_t segment = seq / options_.slots_per_segment;
        const uint64_t index = seq % options_.slots_per_segment;
        return segment_offset(static_cast<uint32_t>(segment)) +
               kSegmentHeaderSize + index * options_.slot_stride;
    }

    void write_super_block() {
        SuperBlock sb{};
        sb.magic = kSuperMagic;
        sb.version = kJournalVersion;
        sb.header_size = kSuperBlockSize;
        sb.capacity_bytes = device_.capacity();
        sb.segment_count = options_.segment_count;
        sb.slots_per_segment = options_.slots_per_segment;
        sb.slot_stride = options_.slot_stride;
        sb.checksum = super_block_checksum(sb);
        std::memcpy(cache_.data(), &sb, sizeof(sb));
        device_.pwrite(
            0, std::span<const uint8_t>(cache_.data(), kSuperBlockSize));
    }

    void write_segment_header(uint32_t segment) {
        SegmentHeader header{};
        header.magic = kSegmentMagic;
        header.index = segment;
        header.checksum = segment_header_checksum(header);
        const uint64_t offset = segment_offset(segment);
        std::memcpy(cache_.data() + offset, &header, sizeof(header));
        device_.pwrite(
            offset,
            std::span<const uint8_t>(cache_.data() + offset,
                                     sizeof(header)));
        hdr_dirty_[segment] = true;
    }

    static SuperBlock read_super_block(IBlockDevice& device) {
        uint8_t page[kSuperBlockSize]{};
        device.pread(0, std::span<uint8_t>(page, sizeof(page)));
        SuperBlock sb{};
        std::memcpy(&sb, page, sizeof(sb));
        if (sb.magic != kSuperMagic || sb.version != kJournalVersion ||
            sb.checksum != super_block_checksum(sb)) {
            throw JournalError("invalid or unformatted journal super block");
        }
        return sb;
    }

    RecoveryResult recover(ReplayFn replay) {
        RecoveryResult result{};
        const uint64_t total_slots = capacity_slots();
        uint64_t seq = 0;
        std::vector<uint8_t> slot(options_.slot_stride, uint8_t{0});
        for (; seq < total_slots; ++seq) {
            const uint32_t segment =
                static_cast<uint32_t>(seq / options_.slots_per_segment);
            const uint64_t seg_off = segment_offset(segment);
            if (segment_header_valid(seg_off, segment)) {
                if (seq % options_.slots_per_segment == 0) {
                    result.recovered_segments = segment + 1;
                }
            }

            const uint64_t off = slot_offset(seq);
            device_.pread(off,
                          std::span<uint8_t>(slot.data(),
                                             options_.slot_stride));

            SlotHeader header{};
            std::memcpy(&header, slot.data(), sizeof(header));
            const bool structurally_valid =
                header.magic == kSlotMagic && header.seq == seq &&
                header.payload_len <= max_payload() &&
                header.checksum ==
                    slot_checksum(header, slot.data() + sizeof(header),
                                  header.payload_len);
            if (!structurally_valid) {
                // 无效槽立即截停，绝不越过该槽重放。magic 非零却校验失败
                // 是掉电撕裂的明确证据；magic 为零表示该槽从未落盘，
                // 可能是干净尾部或未提交空洞，二者恢复动作完全相同。
                result.hole_detected = (header.magic != 0);
                break;
            }

            if (replay) {
                replay(seq,
                       std::span<const uint8_t>(
                           slot.data() + sizeof(header),
                           header.payload_len));
            }
        }

        result.committed_records = seq;

        // 截停点之后的介质内容全部截断，杜绝高偏移“孤儿记录”残留。
        if (seq < total_slots) {
            device_.truncate(slot_offset(seq));
        }

        // 恢复前缀在内存中视为已发布、已持久化，后续 flush 从水位继续。
        for (uint64_t i = 0; i < seq; ++i) {
            bitmap_.publish(i);
        }
        for (uint32_t segment = 0;
             segment < result.recovered_segments; ++segment) {
            hdr_durable_[segment] = true;
            hdr_dirty_[segment] = false;
        }
        flushed_seq_->store(seq, std::memory_order_relaxed);
        return result;
    }

    bool segment_header_valid(uint64_t offset, uint32_t expected_index) {
        SegmentHeader header{};
        device_.pread(offset,
                      std::span<uint8_t>(
                          reinterpret_cast<uint8_t*>(&header),
                          sizeof(header)));
        return header.magic == kSegmentMagic &&
               header.index == expected_index &&
               header.checksum == segment_header_checksum(header);
    }

    IBlockDevice& device_;
    JournalOptions options_;
    Layout layout_;
    std::vector<uint8_t> cache_;
    SegmentedCompletionBitmap bitmap_;
    std::vector<bool> hdr_durable_;
    std::vector<bool> hdr_dirty_;
    std::unique_ptr<std::atomic<uint64_t>> next_seq_;
    std::unique_ptr<std::atomic<uint64_t>> flushed_seq_;

};

}  // namespace sj

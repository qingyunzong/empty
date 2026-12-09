#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "segment_journal/completion_bitmap.hpp"
#include "segment_journal/journal.hpp"
#include "test_helpers.hpp"

using namespace sj;
using namespace sj_test;

namespace {

void test_bitmap_prefix() {
    SegmentedCompletionBitmap bitmap(3, 8);
    SJ_CHECK(bitmap.contiguous_prefix() == 0);

    bitmap.publish(0);
    bitmap.publish(1);
    SJ_CHECK(bitmap.contiguous_prefix() == 2);

    // 高偏移记录先完成不能越过空洞：槽 3 已发布但槽 2 仍是空洞。
    bitmap.publish(3);
    SJ_CHECK(bitmap.is_published(3));
    SJ_CHECK(bitmap.contiguous_prefix() == 2);

    bitmap.publish(2);
    SJ_CHECK(bitmap.contiguous_prefix() == 4);

    // 填满第一段，确保跨段判断只由第二段状态决定。
    for (uint64_t i = 4; i < 8; ++i) {
        bitmap.publish(i);
    }
    SJ_CHECK(bitmap.contiguous_prefix() == 8);

    // 跨段空洞：第二段首槽缺失时前缀停在第一段末尾。
    bitmap.publish(9);
    SJ_CHECK(bitmap.contiguous_prefix() == 8);
    bitmap.publish(8);
    SJ_CHECK(bitmap.contiguous_prefix() == 10);

    // 64 槽满段掩码路径。
    SegmentedCompletionBitmap full(1, 64);
    for (uint64_t i = 0; i < 64; ++i) {
        full.publish(i);
    }
    SJ_CHECK(full.contiguous_prefix() == 64);
}

void test_full_recovery_preserves_everything() {
    for (const auto& options : make_geometries()) {
        SimBlockDevice device = make_device(options, 11);
        {
            Journal journal = Journal::format(device, options);
            const uint32_t len =
                std::min<uint32_t>(journal.max_payload(), 64);
            const uint64_t total = std::min<uint64_t>(20,
                                                       journal.capacity_slots());
            for (uint64_t seq = 0; seq < total; ++seq) {
                fill_record(journal, seq, len);
            }
            SJ_CHECK(journal.flush() == total);
            SJ_CHECK(journal.durable_prefix() == total);
        }

        PrefixValidator validator{.max_payload = options.slot_stride};
        RecoveryResult result = Journal::recover(device, std::ref(validator));
        SJ_CHECK(!result.hole_detected);
        SJ_CHECK(result.committed_records == validator.next);
        SJ_CHECK(result.committed_records ==
                 std::min<uint64_t>(20, options.slots_per_segment *
                                            options.segment_count));
    }
}

void test_hole_blocks_flush_and_recovery_truncates() {
    JournalOptions options{.slots_per_segment = 8,
                           .segment_count = 4,
                           .slot_stride = 128};
    SimBlockDevice device = make_device(options, 23);
    const uint64_t truncate_offset = [&] {
        Journal journal = Journal::format(device, options);
        auto first = journal.reserve();   // seq 0
        auto hole = journal.reserve();    // seq 1：慢线程，只预留不提交
        auto third = journal.reserve();   // seq 2：高偏移记录先完成
        auto fourth = journal.reserve();  // seq 3

        std::vector<uint8_t> payload =
            expected_payload(first->seq, 40);
        std::copy(payload.begin(), payload.end(),
                  first->payload_buffer.begin());
        journal.commit(*first, 40);

        payload = expected_payload(third->seq, 33);
        std::copy(payload.begin(), payload.end(),
                  third->payload_buffer.begin());
        journal.commit(*third, 33);

        payload = expected_payload(fourth->seq, 20);
        std::copy(payload.begin(), payload.end(),
                  fourth->payload_buffer.begin());
        journal.commit(*fourth, 20);

        SJ_CHECK(journal.reserved_prefix() == 4);
        SJ_CHECK(journal.committed_prefix() == 1);
        // 连续前缀只有 seq 0，高偏移已提交记录不允许越过空洞刷盘。
        SJ_CHECK(journal.flush() == 1);
        SJ_CHECK(journal.durable_prefix() == 1);
        (void)hole;

        // 计算 seq 1 槽的设备偏移，稍后验证截断尾部为零。
        const uint64_t stride =
            kSegmentHeaderSize +
            static_cast<uint64_t>(options.slots_per_segment) *
                options.slot_stride;
        return kSuperBlockSize + kSegmentHeaderSize +
               1ULL * options.slot_stride +
               0 * stride;  // seq 1 仍在第 0 段
    }();

    PrefixValidator validator{.max_payload = options.slot_stride};
    RecoveryResult result = Journal::recover(device, std::ref(validator));
    // 空洞槽从未刷盘（介质全零），与干净尾部同形；关键安全属性是
    // 截停在 seq=1 且其后介质被清零，高偏移记录不会被越界重放。
    SJ_CHECK(result.committed_records == 1);
    SJ_CHECK(validator.next == 1);
    SJ_CHECK(device.durable_range_is_zero(
        truncate_offset, options.slot_stride * 3 + kSegmentHeaderSize));
}

void test_cross_segment_hole() {
    JournalOptions options{.slots_per_segment = 4,
                           .segment_count = 3,
                           .slot_stride = 128};
    SimBlockDevice device = make_device(options, 37);
    {
        Journal journal = Journal::format(device, options);
        for (uint64_t seq = 0; seq < 4; ++seq) {
            fill_record(journal, seq, 16);
        }
        SJ_CHECK(journal.flush() == 4);

        // seq 4（第二段首槽）缺失，seq 5 先完成。
        auto slow = journal.reserve();
        auto fast = journal.reserve();
        SJ_CHECK(slow->seq == 4);
        SJ_CHECK(fast->seq == 5);
        std::vector<uint8_t> payload = expected_payload(5, 24);
        std::copy(payload.begin(), payload.end(),
                  fast->payload_buffer.begin());
        journal.commit(*fast, 24);
        SJ_CHECK(journal.committed_prefix() == 4);
        SJ_CHECK(journal.flush() == 4);
    }

    PrefixValidator validator{.max_payload = options.slot_stride};
    RecoveryResult result = Journal::recover(device, std::ref(validator));
    SJ_CHECK(result.committed_records == 4);
    SJ_CHECK(validator.next == 4);
    SJ_CHECK(result.recovered_segments == 1);
}

void test_torn_write_is_caught() {
    JournalOptions options{.slots_per_segment = 8,
                           .segment_count = 2,
                           .slot_stride = 256};
    SimBlockDevice device = make_device(options, 41);
    uint64_t expected_records = 0;
    {
        Journal journal = Journal::format(device, options);
        device.set_torn_probability(1000);  // 格式化后再开启，每个脏页必撕裂
        bool crashed = false;
        for (uint64_t seq = 0; seq < 8; ++seq) {
            fill_record(journal, seq, 120);
            try {
                journal.flush();
            } catch (const JournalError&) {
                crashed = true;
                break;
            }
            expected_records = seq + 1;
        }
        SJ_CHECK(crashed || expected_records == 8);
    }
    device.set_torn_probability(0);
    device.power_cycle();

    PrefixValidator validator{.max_payload = options.slot_stride};
    RecoveryResult result = Journal::recover(device, std::ref(validator));
    SJ_CHECK(validator.next == result.committed_records);
    // 撕裂发生在 fsync 内部时部分页可能已完整落盘，因此恢复数可超过
    // 成功 fsync 计数；安全底线是结果严格连续且不超过实际写过的槽数。
    SJ_CHECK(result.committed_records <= expected_records + 1);
    SJ_CHECK(result.committed_records <= 8);
}

void test_corrupt_payload_is_torn_hole() {
    JournalOptions options{.slots_per_segment = 4,
                           .segment_count = 2,
                           .slot_stride = 128};
    SimBlockDevice device = make_device(options, 61);
    uint64_t slot2_offset = 0;
    {
        Journal journal = Journal::format(device, options);
        for (uint64_t seq = 0; seq < 4; ++seq) {
            fill_record(journal, seq, 48);
        }
        SJ_CHECK(journal.flush() == 4);
        const uint64_t stride =
            kSegmentHeaderSize +
            static_cast<uint64_t>(options.slots_per_segment) *
                options.slot_stride;
        slot2_offset = kSuperBlockSize + kSegmentHeaderSize +
                       2ULL * options.slot_stride + 0 * stride;
    }

    // 篡改 seq=2 槽的载荷字节：magic 完好但校验和必然失败。
    std::vector<uint8_t> one(1, 0x7f);
    const uint64_t payload_corrupt_offset =
        slot2_offset + sizeof(SlotHeader) + 10;
    device.pwrite(payload_corrupt_offset, one);
    device.fsync();

    PrefixValidator validator{.max_payload = options.slot_stride};
    RecoveryResult result = Journal::recover(device, std::ref(validator));
    SJ_CHECK(result.hole_detected);
    SJ_CHECK(result.committed_records == 2);
    SJ_CHECK(validator.next == 2);
}

void test_capacity_exhaustion_and_reopen() {
    JournalOptions options{.slots_per_segment = 4,
                           .segment_count = 2,
                           .slot_stride = 128};
    SimBlockDevice device = make_device(options, 53);
    {
        Journal journal = Journal::format(device, options);
        for (uint64_t seq = 0; seq < journal.capacity_slots(); ++seq) {
            fill_record(journal, seq, 32);
        }
        SJ_CHECK(journal.flush() == journal.capacity_slots());
        SJ_CHECK(!journal.reserve().has_value());
    }

    PrefixValidator first{.max_payload = options.slot_stride};
    RecoveryResult result = Journal::recover(device, std::ref(first));
    SJ_CHECK(!result.hole_detected);
    SJ_CHECK(first.next == 8);

    // 重开后从恢复点继续预留，seq 不回卷。
    device.power_cycle();
    Journal reopened = Journal::open(device);
    SJ_CHECK(reopened.reserved_prefix() == 8);
    SJ_CHECK(!reopened.reserve().has_value());
}

}  // namespace

int main() {
    struct Case {
        const char* name;
        void (*fn)();
    };
    const Case cases[] = {
        {"bitmap_prefix", test_bitmap_prefix},
        {"full_recovery", test_full_recovery_preserves_everything},
        {"hole_flush_truncate", test_hole_blocks_flush_and_recovery_truncates},
        {"cross_segment_hole", test_cross_segment_hole},
        {"torn_write", test_torn_write_is_caught},
        {"corrupt_payload", test_corrupt_payload_is_torn_hole},
        {"capacity_and_reopen", test_capacity_exhaustion_and_reopen},
    };
    for (const auto& test_case : cases) {
        try {
            test_case.fn();
            std::printf("[ PASS ] %s\n", test_case.name);
        } catch (const std::exception& ex) {
            std::printf("[ FAIL ] %s: %s\n", test_case.name, ex.what());
            return 1;
        }
    }
    std::printf("deterministic tests: all %zu passed\n",
                sizeof(cases) / sizeof(cases[0]));
    return 0;
}

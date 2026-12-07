#include "ftrace_merge/ftrace_merge.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

int failures = 0;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::cerr << __FILE__ << ":" << __LINE__                            \
                      << ": CHECK failed: " #condition "\n";                   \
            ++failures;                                                         \
        }                                                                       \
    } while (false)

using namespace ftrace_merge;

std::vector<TraceEvent> graph_events(const DecodedPage& page) {
    std::vector<TraceEvent> result;
    for (const TraceEvent& event : page.events) {
        if (event.kind == TraceEventKind::FunctionEntry ||
            event.kind == TraceEventKind::FunctionExit) {
            result.push_back(event);
        }
    }
    return result;
}

std::vector<TraceEvent> graph_events(const MergeResult& merged) {
    std::vector<TraceEvent> result;
    for (const TimelineItem& item : merged.timeline) {
        if (item.kind == TimelineItemKind::Event &&
            (item.event.kind == TraceEventKind::FunctionEntry ||
             item.event.kind == TraceEventKind::FunctionExit)) {
            result.push_back(item.event);
        }
    }
    return result;
}

const TimelineItem* first_gap(const MergeResult& merged) {
    for (const TimelineItem& item : merged.timeline) {
        if (item.kind == TimelineItemKind::LostEventsGap) {
            return &item;
        }
    }
    return nullptr;
}

const FrameRecord* find_completed(const GraphAnalysis& analysis,
                                  std::int32_t tid,
                                  std::uint64_t ip) {
    for (const FrameRecord& frame : analysis.completed_frames) {
        if (frame.tid == tid && frame.ip == ip) {
            return &frame;
        }
    }
    return nullptr;
}

const FrameRecord* find_truncated(const GraphAnalysis& analysis,
                                  std::int32_t tid,
                                  std::uint64_t ip) {
    for (const FrameRecord& frame : analysis.truncated_frames) {
        if (frame.tid == tid && frame.ip == ip) {
            return &frame;
        }
    }
    return nullptr;
}

void check_monotonic(const std::vector<TimelineItem>& timeline) {
    for (std::size_t i = 1; i < timeline.size(); ++i) {
        CHECK(!timeline_item_less(timeline[i], timeline[i - 1]));
    }
}

void store_u32(std::vector<std::uint8_t>& bytes,
               std::size_t offset,
               std::uint32_t value) {
    bytes.at(offset) = static_cast<std::uint8_t>(value & 0xffU);
    bytes.at(offset + 1) = static_cast<std::uint8_t>((value >> 8) & 0xffU);
    bytes.at(offset + 2) = static_cast<std::uint8_t>((value >> 16) & 0xffU);
    bytes.at(offset + 3) = static_cast<std::uint8_t>((value >> 24) & 0xffU);
}

void store_u64(std::vector<std::uint8_t>& bytes,
               std::size_t offset,
               std::uint64_t value) {
    store_u32(bytes, offset, static_cast<std::uint32_t>(value));
    store_u32(bytes, offset + 4, static_cast<std::uint32_t>(value >> 32));
}

std::uint32_t ring_word(std::uint32_t type_len, std::uint32_t delta) {
    return (type_len & 0x1fU) | ((delta & ((1U << 27) - 1U)) << 5);
}

std::vector<std::uint8_t> make_native_graph_page(
    std::uint64_t base_timestamp,
    std::uint16_t native_type,
    std::int32_t tid,
    std::int32_t depth,
    std::uint64_t ip,
    std::uint64_t parent_ip,
    bool exit_event,
    std::uint32_t missed_events) {
    // trace_entry (8) + FTGP graph payload (48) = 56 payload bytes.
    std::vector<std::uint8_t> payload(56, 0);
    payload[0] = static_cast<std::uint8_t>(native_type & 0xffU);
    payload[1] = static_cast<std::uint8_t>((native_type >> 8) & 0xffU);
    payload[4] = static_cast<std::uint8_t>(tid & 0xff);
    payload[5] = static_cast<std::uint8_t>((tid >> 8) & 0xff);
    payload[6] = static_cast<std::uint8_t>((tid >> 16) & 0xff);
    payload[7] = static_cast<std::uint8_t>((tid >> 24) & 0xff);

    store_u32(payload, 8, kGraphPayloadMagic);
    payload[12] = static_cast<std::uint8_t>(exit_event ? 2 : 1);
    payload[14] = static_cast<std::uint8_t>(kGraphPayloadSize & 0xff);
    store_u32(payload, 16, static_cast<std::uint32_t>(tid));
    store_u32(payload, 20, static_cast<std::uint32_t>(depth));
    store_u64(payload, 32, ip);
    store_u64(payload, 40, parent_ip);

    std::vector<std::uint8_t> page(4096, 0);
    std::uint64_t committed = 8 + payload.size();
    store_u64(page, 0, base_timestamp);
    std::uint64_t commit = committed;
    if (missed_events > 0) {
        commit |= (std::uint64_t{1} << 31);
        commit |= (std::uint64_t{1} << 30);
        committed += 4;
        store_u32(page, 16 + committed - 4, missed_events);
        commit = (commit & ~((std::uint64_t{1} << 30) - 1U)) | committed;
    }
    store_u64(page, 8, commit);
    store_u32(page, 16, ring_word(0, 0));
    store_u32(page, 20, static_cast<std::uint32_t>(payload.size() + 4));
    std::copy(payload.begin(), payload.end(), page.begin() + 24);
    return page;
}

void test_time_extend_and_absolute_sync() {
    const std::uint64_t base = 1'000'000'000ULL;
    const std::uint64_t huge_delta = (std::uint64_t{1} << 27) * 3 + 55;
    const std::uint64_t sync_time = base + (std::uint64_t{1} << 34) + 1234;

    PageBuilder builder(2, 7, base);
    CHECK(builder.add_function_entry(base + 100, 11, 0, 0x1000, 0));
    CHECK(builder.add_function_exit(base + 200, 11, 0, 0x1000, 100));
    CHECK(builder.add_function_entry(base + huge_delta + 300, 11, 0,
                                     0x2000, 0));
    CHECK(builder.add_time_sync(sync_time));
    CHECK(builder.add_function_exit(sync_time + 500, 11, 0, 0x2000, 500));

    const std::vector<std::uint8_t> bytes = builder.build();
    Decoder decoder;
    DecodedPage page = decoder.decode(bytes.data(), bytes.size());
    CHECK(page.valid());
    CHECK(page.info.cpu_id == 2);
    CHECK(page.info.page_seq == 7);
    CHECK(page.info.base_timestamp_ns == base);
    CHECK(page.info.missed_events == 0);
    CHECK(page.info.committed_bytes ==
          bytes.size() - kPortablePageHeaderSize);

    const std::vector<TraceEvent> events = graph_events(page);
    CHECK(events.size() == 4);
    CHECK(events[0].timestamp_ns == base + 100);
    CHECK(events[1].timestamp_ns == base + 200);
    CHECK(events[2].timestamp_ns == base + huge_delta + 300);
    CHECK(events[3].timestamp_ns == sync_time + 500);

    bool saw_extend = false;
    bool saw_sync = false;
    for (const TraceEvent& event : page.events) {
        if (event.kind == TraceEventKind::TimeExtend) {
            saw_extend = true;
            CHECK(event.timestamp_ns == base + huge_delta + 300);
        }
        if (event.kind == TraceEventKind::AbsoluteTimeSync) {
            saw_sync = true;
            CHECK(event.timestamp_ns == sync_time);
        }
    }
    CHECK(saw_extend);
    CHECK(saw_sync);
}

void test_59_bit_time_records() {
    PageBuilder builder(3, 9, 0);
    const std::uint64_t extension = (std::uint64_t{1} << 40) + 77;
    CHECK(builder.add_time_extend(extension));
    CHECK(builder.add_function_entry(builder.current_timestamp_ns(), 21, 0,
                                     0x3000, 0));
    const std::uint64_t absolute = (std::uint64_t{1} << 45) + 19;
    CHECK(builder.add_time_sync(absolute));
    CHECK(builder.add_function_exit(builder.current_timestamp_ns() + 9, 21, 0,
                                    0x3000, 9));

    const std::vector<std::uint8_t> bytes = builder.build();
    Decoder decoder;
    DecodedPage page = decoder.decode(bytes.data(), bytes.size());
    CHECK(page.valid());
    const std::vector<TraceEvent> events = graph_events(page);
    CHECK(events.size() == 2);
    CHECK(events[0].timestamp_ns == extension);
    CHECK(events[1].timestamp_ns == absolute + 9);

    const TraceEvent* sync = nullptr;
    for (const TraceEvent& event : page.events) {
        if (event.kind == TraceEventKind::AbsoluteTimeSync) {
            sync = &event;
        }
    }
    CHECK(sync != nullptr);
    if (sync != nullptr) {
        CHECK(sync->timestamp_ns == absolute);
    }
}

void test_rejects_truncated_and_illegal_pages() {
    PageBuilder builder(0, 1, 1000);
    CHECK(builder.add_function_entry(1010, 5, 0, 0x4444, 0));
    std::vector<std::uint8_t> valid = builder.build();
    Decoder decoder;
    CHECK(decoder.decode(valid.data(), valid.size()).valid());

    // Header still advertises the original committed size.
    std::vector<std::uint8_t> truncated = valid;
    truncated.resize(truncated.size() - 4);
    DecodedPage cut = decoder.decode(truncated.data(), truncated.size());
    CHECK(!cut.valid());
    CHECK(!cut.issues.empty());
    CHECK(cut.events.empty());
    CHECK(cut.issues.front().code == IssueCode::CommittedBytesOutOfRange);

    // Long record points past the committed area.
    std::vector<std::uint8_t> overrun = valid;
    store_u32(overrun, kPortablePageHeaderSize + 4, 0xffffffU);
    DecodedPage bad_length =
        decoder.decode(overrun.data(), overrun.size());
    CHECK(!bad_length.valid());
    CHECK(bad_length.events.empty());

    PageBuilder raw(0, 2, 1000);
    raw.append_raw_record({0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    std::vector<std::uint8_t> zero_length = raw.build();
    DecodedPage illegal = decoder.decode(zero_length.data(), zero_length.size());
    CHECK(!illegal.valid());
    CHECK(illegal.issues.front().code == IssueCode::IllegalRecordLength);

    PageBuilder short_record(0, 3, 1000);
    short_record.append_raw_record({0x1c, 0x00, 0x00, 0x00}); // type_len 28
    std::vector<std::uint8_t> clipped = short_record.build();
    DecodedPage clipped_page = decoder.decode(clipped.data(), clipped.size());
    CHECK(!clipped_page.valid());
    CHECK(clipped_page.issues.front().code == IssueCode::RecordOverrun);

    std::vector<std::uint8_t> wrong_magic = valid;
    store_u32(wrong_magic, 0, 0xdeadbeefU);
    DecodedPage bad_magic = decoder.decode(wrong_magic.data(), wrong_magic.size(),
                                           kUnspecified, 0,
                                           PageFormat::Portable);
    CHECK(!bad_magic.valid());
    CHECK(bad_magic.issues.front().code == IssueCode::BadPageMagic);
}

void test_k_way_ordering_and_tie_break() {
    PageBuilder cpu2(2, 10, 1000);
    CHECK(cpu2.add_function_entry(1000, 20, 0, 0x2200, 0));
    const auto p2 = cpu2.build();

    PageBuilder cpu0(0, 30, 1000);
    CHECK(cpu0.add_function_entry(1000, 10, 0, 0x1000, 0));
    const auto p0 = cpu0.build();

    PageBuilder cpu1(1, 20, 900);
    CHECK(cpu1.add_function_entry(950, 11, 0, 0x1100, 0));
    CHECK(cpu1.add_function_entry(1000, 12, 0, 0x1200, 0));
    const auto p1 = cpu1.build();

    PageBuilder same_cpu_later_seq(0, 31, 900);
    CHECK(same_cpu_later_seq.add_function_entry(900, 13, 0, 0x1300, 0));
    const auto p0late = same_cpu_later_seq.build();

    TraceMerger merger;
    CHECK(merger.add_page(p2.data(), p2.size()));
    CHECK(merger.add_page(p0late.data(), p0late.size()));
    CHECK(merger.add_page(p1.data(), p1.size()));
    CHECK(merger.add_page(p0.data(), p0.size()));

    MergeResult merged = merger.merge();
    CHECK(merged.valid);
    CHECK(merged.timeline.size() == 5);
    check_monotonic(merged.timeline);

    const std::vector<TraceEvent> events = graph_events(merged);
    CHECK(events.size() == 5);
    CHECK(events[0].timestamp_ns == 900);
    CHECK(events[1].timestamp_ns == 950);
    // At 1000 the tuple (timestamp, cpu, page_seq) orders cpu 0, then cpu 1,
    // then cpu 2.  The cpu-0 page with the smaller page_seq comes first.
    CHECK(events[2].cpu_id == 0);
    CHECK(events[2].page_seq == 30);
    CHECK(events[3].cpu_id == 1);
    CHECK(events[3].page_seq == 20);
    CHECK(events[4].cpu_id == 2);
    CHECK(events[4].page_seq == 10);
}

void test_multicore_out_of_order_extensions() {
    PageBuilder cpu0(0, 1, 1000);
    CHECK(cpu0.add_function_entry(1000 + (std::uint64_t{1} << 35), 31, 0,
                                  0xf000, 0));
    CHECK(cpu0.add_function_exit(
        1000 + (std::uint64_t{1} << 35) + 20, 31, 0, 0xf000, 20));
    const auto p0 = cpu0.build();

    PageBuilder cpu1(1, 2, 500);
    CHECK(cpu1.add_function_entry(500 + (std::uint64_t{1} << 36), 32, 0,
                                  0xe000, 0));
    CHECK(cpu1.add_function_exit(
        500 + (std::uint64_t{1} << 36) + 30, 32, 0, 0xe000, 30));
    const auto p1 = cpu1.build();

    PageBuilder cpu2(2, 3, 2000);
    CHECK(cpu2.add_function_entry(2000 + (std::uint64_t{1} << 34), 33, 0,
                                  0xd000, 0));
    CHECK(cpu2.add_function_exit(
        2000 + (std::uint64_t{1} << 34) + 10, 33, 0, 0xd000, 10));
    const auto p2 = cpu2.build();

    TraceMerger merger;
    CHECK(merger.add_page(p1.data(), p1.size()));
    CHECK(merger.add_page(p2.data(), p2.size()));
    CHECK(merger.add_page(p0.data(), p0.size()));
    MergeResult merged = merger.merge();
    CHECK(merged.valid);
    check_monotonic(merged.timeline);

    std::size_t extend_count = 0;
    for (const TimelineItem& item : merged.timeline) {
        if (item.kind == TimelineItemKind::Event &&
            item.event.kind == TraceEventKind::TimeExtend) {
            ++extend_count;
        }
    }
    CHECK(extend_count == 3);

    GraphAnalyzer analyzer;
    GraphAnalysis analysis = analyzer.analyze(merged);
    CHECK(analysis.completed_frames.size() == 3);
    CHECK(analysis.frame_conserved());
    CHECK(analysis.truncated_frames.empty());
}

void test_cross_core_migration_pairing() {
    PageBuilder entry_page(0, 1, 100);
    CHECK(entry_page.add_function_entry(100, 42, 0, 0xabc0, 0));
    PageBuilder exit_page(1, 2, 190);
    CHECK(exit_page.add_function_exit(200, 42, 0, 0xabc0, 100));
    const auto entry_bytes = entry_page.build();
    const auto exit_bytes = exit_page.build();

    TraceMerger merger;
    CHECK(merger.add_page(exit_bytes.data(), exit_bytes.size()));
    CHECK(merger.add_page(entry_bytes.data(), entry_bytes.size()));
    MergeResult merged = merger.merge();
    check_monotonic(merged.timeline);

    GraphAnalyzer analyzer;
    GraphAnalysis analysis = analyzer.analyze(merged);
    CHECK(analysis.completed_frames.size() == 1);
    CHECK(analysis.truncated_frames.empty());
    CHECK(analysis.open_frames.empty());
    CHECK(analysis.unmatched_exits.empty());
    CHECK(analysis.frame_conserved());
    const FrameRecord& frame = analysis.completed_frames.front();
    CHECK(frame.tid == 42);
    CHECK(frame.duration_ns == 100);
    CHECK(frame.migrated);
    CHECK(frame.entry_cpu == 0);
    CHECK(frame.exit_cpu == 1);
}

void test_interrupt_nesting() {
    PageBuilder page0(0, 1, 100);
    CHECK(page0.add_function_entry(100, 55, 0, 0x100, 0));
    CHECK(page0.add_function_entry(110, 55, 1, 0x200, 0x100));
    CHECK(page0.add_function_exit(140, 55, 1, 0x200, 30));
    CHECK(page0.add_function_exit(150, 55, 0, 0x100, 50));
    PageBuilder page1(1, 2, 115);
    CHECK(page1.add_function_entry(115, 55, 2, 0x300, 0x200));
    CHECK(page1.add_function_exit(125, 55, 2, 0x300, 10));
    const auto bytes0 = page0.build();
    const auto bytes1 = page1.build();

    TraceMerger merger;
    CHECK(merger.add_page(bytes0.data(), bytes0.size()));
    CHECK(merger.add_page(bytes1.data(), bytes1.size()));
    MergeResult merged = merger.merge();
    check_monotonic(merged.timeline);

    GraphAnalyzer analyzer;
    GraphAnalysis analysis = analyzer.analyze(merged);
    CHECK(analysis.completed_frames.size() == 3);
    CHECK(analysis.frame_conserved());
    CHECK(analysis.truncated_frames.empty());
    CHECK(analysis.unmatched_exits.empty());

    CHECK(find_completed(analysis, 55, 0x100)->duration_ns == 50);
    CHECK(find_completed(analysis, 55, 0x200)->duration_ns == 30);
    const FrameRecord* nested = find_completed(analysis, 55, 0x300);
    CHECK(nested != nullptr);
    CHECK(nested->depth == 2);
    CHECK(nested->duration_ns == 10);
    CHECK(!nested->migrated);
}

void test_lost_events_repair_same_core() {
    PageBuilder first(0, 1, 100);
    CHECK(first.add_function_entry(100, 7, 0, 0x7000, 0));
    CHECK(first.add_function_entry(110, 7, 1, 0x7100, 0x7000));

    PageBuilder gap(0, 2, 130);
    gap.set_missed_events(2);
    CHECK(gap.add_function_entry(140, 7, 1, 0x7200, 0x7000));
    CHECK(gap.add_function_exit(150, 7, 1, 0x7200, 10));
    CHECK(gap.add_function_exit(170, 7, 0, 0x7000, 70));

    const auto first_bytes = first.build();
    const auto gap_bytes = gap.build();

    TraceMerger merger;
    CHECK(merger.add_page(first_bytes.data(), first_bytes.size()));
    CHECK(merger.add_page(gap_bytes.data(), gap_bytes.size()));
    MergeResult merged = merger.merge();
    check_monotonic(merged.timeline);
    CHECK(merged.valid);
    CHECK(merged.pages.back().missed_events == 2);
    const TimelineItem* gap_item = first_gap(merged);
    CHECK(gap_item != nullptr);
    if (gap_item != nullptr) {
        CHECK(gap_item->timestamp_ns == 130);
        CHECK(gap_item->missed_events == 2);
    }

    GraphAnalyzer analyzer;
    GraphAnalysis analysis = analyzer.analyze(merged);
    CHECK(analysis.entries_seen == 3);
    CHECK(analysis.completed_frames.size() == 2);
    CHECK(analysis.truncated_frames.size() == 1);
    CHECK(analysis.open_frames.empty());
    CHECK(analysis.frame_conserved());
    CHECK(analysis.lost_events_total == 2);
    CHECK(analysis.lost_event_gaps == 1);

    const FrameRecord* dangling = find_truncated(analysis, 7, 0x7100);
    CHECK(dangling != nullptr);
    if (dangling != nullptr) {
        CHECK(dangling->truncation_reason == TruncationReason::LostEvents);
        CHECK(dangling->lost_event_window);
        CHECK(dangling->depth == 1);
    }
    const FrameRecord* outer = find_completed(analysis, 7, 0x7000);
    CHECK(outer != nullptr);
    if (outer != nullptr) {
        CHECK(outer->duration_ns == 70);
    }
    const FrameRecord* replacement = find_completed(analysis, 7, 0x7200);
    CHECK(replacement != nullptr);
    if (replacement != nullptr) {
        CHECK(replacement->duration_ns == 10);
    }
}

void test_lost_events_with_migration_and_end() {
    PageBuilder first(0, 1, 100);
    CHECK(first.add_function_entry(100, 8, 0, 0x8000, 0));
    CHECK(first.add_function_entry(110, 8, 1, 0x8100, 0x8000));

    PageBuilder gap(0, 2, 120);
    gap.set_missed_events(1);

    PageBuilder migrated(1, 3, 130);
    CHECK(migrated.add_function_entry(130, 8, 1, 0x8200, 0x8000));
    CHECK(migrated.add_function_exit(150, 8, 1, 0x8200, 20));
    CHECK(migrated.add_function_exit(180, 8, 0, 0x8000, 80));

    const auto first_bytes = first.build();
    const auto gap_bytes = gap.build();
    const auto migrated_bytes = migrated.build();

    TraceMerger merger;
    CHECK(merger.add_page(first_bytes.data(), first_bytes.size()));
    CHECK(merger.add_page(gap_bytes.data(), gap_bytes.size()));
    CHECK(merger.add_page(migrated_bytes.data(), migrated_bytes.size()));
    MergeResult merged = merger.merge();
    check_monotonic(merged.timeline);

    GraphAnalyzer analyzer;
    GraphAnalysis analysis = analyzer.analyze(merged);
    CHECK(analysis.entries_seen == 3);
    CHECK(analysis.completed_frames.size() == 2);
    CHECK(analysis.truncated_frames.size() == 1);
    CHECK(analysis.frame_conserved());
    const FrameRecord* dangling = find_truncated(analysis, 8, 0x8100);
    CHECK(dangling != nullptr);
    if (dangling != nullptr) {
        CHECK(dangling->truncation_reason == TruncationReason::LostEvents);
    }
    const FrameRecord* outer = find_completed(analysis, 8, 0x8000);
    CHECK(outer != nullptr);
    if (outer != nullptr) {
        CHECK(outer->migrated);
        CHECK(outer->entry_cpu == 0);
        CHECK(outer->exit_cpu == 1);
        CHECK(outer->duration_ns == 80);
    }

    // No subsequent events: gap-tainted open frames become explicit
    // truncated frames rather than disappearing.
    PageBuilder open1(2, 1, 200);
    CHECK(open1.add_function_entry(200, 9, 0, 0x9000, 0));
    PageBuilder open_gap(2, 2, 210);
    open_gap.set_missed_events(3);
    const auto open1_bytes = open1.build();
    const auto open_gap_bytes = open_gap.build();

    TraceMerger open_merger;
    CHECK(open_merger.add_page(open1_bytes.data(), open1_bytes.size()));
    CHECK(open_merger.add_page(open_gap_bytes.data(), open_gap_bytes.size()));
    MergeResult open_merged = open_merger.merge();
    GraphAnalysis open_analysis = analyzer.analyze(open_merged);
    CHECK(open_analysis.entries_seen == 1);
    CHECK(open_analysis.truncated_frames.size() == 1);
    CHECK(open_analysis.open_frames.empty());
    CHECK(open_analysis.frame_conserved());
    CHECK(open_analysis.lost_events_total == 3);
    if (!open_analysis.truncated_frames.empty()) {
        CHECK(open_analysis.truncated_frames.front().truncation_reason ==
              TruncationReason::LostEventsAtEndOfTrace);
    }
}

void test_no_wrong_outer_pairing() {
    PageBuilder page(0, 1, 100);
    CHECK(page.add_function_entry(100, 77, 0, 0xa000, 0));
    CHECK(page.add_function_entry(110, 77, 1, 0xa100, 0xa000));
    CHECK(page.add_function_exit(120, 77, 0, 0xa000, 20));
    const auto bytes = page.build();

    TraceMerger merger;
    CHECK(merger.add_page(bytes.data(), bytes.size()));
    MergeResult merged = merger.merge();
    GraphAnalyzer analyzer;
    GraphAnalysis analysis = analyzer.analyze(merged);
    CHECK(analysis.entries_seen == 2);
    CHECK(analysis.completed_frames.size() == 1);
    CHECK(analysis.truncated_frames.size() == 1);
    CHECK(analysis.unmatched_exits.empty());
    CHECK(analysis.frame_conserved());
    const FrameRecord* outer = find_completed(analysis, 77, 0xa000);
    CHECK(outer != nullptr);
    if (outer != nullptr) {
        CHECK(outer->duration_ns == 20);
    }

    // An exit with a mismatched ip at the top depth must not consume the
    // outer frame.  It becomes unmatched and the frame remains open.
    PageBuilder mismatch(0, 2, 300);
    CHECK(mismatch.add_function_entry(300, 88, 0, 0xb000, 0));
    CHECK(mismatch.add_function_exit(310, 88, 0, 0xb999, 10));
    const auto mismatch_bytes = mismatch.build();
    TraceMerger mismatch_merger;
    CHECK(mismatch_merger.add_page(mismatch_bytes.data(),
                                   mismatch_bytes.size()));
    MergeResult mismatch_merged = mismatch_merger.merge();
    GraphAnalysis mismatch_analysis = analyzer.analyze(mismatch_merged);
    CHECK(mismatch_analysis.entries_seen == 1);
    CHECK(mismatch_analysis.completed_frames.empty());
    CHECK(mismatch_analysis.open_frames.size() == 1);
    CHECK(mismatch_analysis.unmatched_exits.size() == 1);
    CHECK(mismatch_analysis.frame_conserved());
    CHECK(mismatch_analysis.unmatched_exits.front().reason ==
          GraphIssueCode::ExitIpMismatch);
}

void test_native_page_and_missed_count() {
    const std::vector<std::uint8_t> page = make_native_graph_page(
        5000, 0x1234, 33, 0, 0xc000, 0, false, 4);
    Decoder decoder;
    DecodedPage decoded = decoder.decode(page.data(), page.size(), 5, 12,
                                         PageFormat::LinuxNative);
    CHECK(decoded.valid());
    CHECK(decoded.info.format == PageFormat::LinuxNative);
    CHECK(decoded.info.cpu_id == 5);
    CHECK(decoded.info.page_seq == 12);
    CHECK(decoded.info.missed_events == 4);
    CHECK(decoded.events.size() == 1);
    CHECK(decoded.events.front().kind == TraceEventKind::FunctionEntry);
    CHECK(decoded.events.front().timestamp_ns == 5000);
    CHECK(decoded.events.front().tid == 33);
    CHECK(decoded.events.front().depth == 0);
    CHECK(decoded.events.front().ip == 0xc000);
}

void test_native_field_mapping() {
    std::vector<std::uint8_t> page(4096, 0);
    std::uint16_t type = 0x2222;
    std::vector<std::uint8_t> payload(24, 0);
    payload[0] = static_cast<std::uint8_t>(type & 0xffU);
    payload[1] = static_cast<std::uint8_t>((type >> 8) & 0xffU);
    store_u32(payload, 4, 66);
    store_u64(payload, 8, 0xd000);
    store_u64(payload, 16, 0xcccc);
    store_u64(page, 0, 7000);
    store_u64(page, 8, 8 + payload.size());
    store_u32(page, 16, ring_word(0, 0));
    store_u32(page, 20, static_cast<std::uint32_t>(payload.size() + 4));
    std::copy(payload.begin(), payload.end(), page.begin() + 24);

    NativeEventMapping mapping;
    mapping.entry_type = type;
    Decoder decoder({}, mapping);
    DecodedPage decoded = decoder.decode(page.data(), page.size(), 6, 2,
                                         PageFormat::LinuxNative);
    CHECK(decoded.valid());
    CHECK(decoded.events.size() == 1);
    const TraceEvent& event = decoded.events.front();
    CHECK(event.kind == TraceEventKind::FunctionEntry);
    CHECK(event.tid == 66);
    CHECK(event.ip == 0xd000);
    CHECK(event.parent_ip == 0xcccc);
}

void test_native_absolute_time_reconstruction() {
    std::vector<std::uint8_t> page(4096, 0);
    const std::uint64_t base = (std::uint64_t{1} << 59) + 100;
    const std::uint64_t absolute_low = 200;
    store_u64(page, 0, base);

    std::size_t offset = 16;
    store_u32(page, offset, ring_word(31, static_cast<std::uint32_t>(
                                       absolute_low & ((1U << 27) - 1U))));
    store_u32(page, offset + 4,
              static_cast<std::uint32_t>(absolute_low >> 27));
    offset += 8;

    // A small data record (12 bytes of payload, no graph magic).
    store_u32(page, offset, ring_word(4, 10));
    offset += 16;
    store_u64(page, 8, offset - 16);

    Decoder decoder;
    DecodedPage decoded = decoder.decode(page.data(), page.size(), 8, 1,
                                         PageFormat::LinuxNative);
    CHECK(decoded.valid());
    CHECK(decoded.events.size() == 2);
    CHECK(decoded.events[0].kind == TraceEventKind::AbsoluteTimeSync);
    CHECK(decoded.events[0].timestamp_ns == (std::uint64_t{1} << 59) + 200);
    CHECK(decoded.events[1].kind == TraceEventKind::Other);
    CHECK(decoded.events[1].timestamp_ns == (std::uint64_t{1} << 59) + 210);
}

void test_hostile_offsets_and_depths() {
    std::vector<std::uint8_t> page(4096, 0);
    std::uint16_t type = 0x3333;
    std::vector<std::uint8_t> payload(24, 0);
    payload[0] = static_cast<std::uint8_t>(type & 0xffU);
    payload[1] = static_cast<std::uint8_t>((type >> 8) & 0xffU);
    store_u32(payload, 4, 67);
    store_u64(page, 0, 8000);
    store_u64(page, 8, 8 + payload.size());
    store_u32(page, 16, ring_word(0, 0));
    store_u32(page, 20, static_cast<std::uint32_t>(payload.size() + 4));
    std::copy(payload.begin(), payload.end(), page.begin() + 24);

    NativeEventMapping mapping;
    mapping.entry_type = type;
    mapping.entry_ip_offset = kUnspecified;
    Decoder decoder({}, mapping);
    DecodedPage decoded = decoder.decode(page.data(), page.size(), 7, 3,
                                         PageFormat::LinuxNative);
    CHECK(!decoded.valid());
    CHECK(!decoded.issues.empty());
    CHECK(decoded.issues.front().code == IssueCode::IllegalRecordLength);

    PageBuilder bad_depth(0, 1, 100);
    CHECK(bad_depth.add_function_entry(100, 99, -1, 0xe000, 0));
    CHECK(bad_depth.add_function_exit(110, 99, -1, 0xe000, 10));
    const auto bytes = bad_depth.build();
    TraceMerger merger;
    CHECK(merger.add_page(bytes.data(), bytes.size()));
    MergeResult merged = merger.merge();
    GraphAnalyzer analyzer;
    GraphAnalysis analysis = analyzer.analyze(merged);
    CHECK(analysis.entries_seen == 0);
    CHECK(analysis.completed_frames.empty());
    CHECK(analysis.truncated_frames.empty());
    CHECK(analysis.open_frames.empty());
    CHECK(analysis.frame_conserved());
    CHECK(analysis.unmatched_exits.size() == 1);
    for (const FrameRecord& frame : analysis.completed_frames) {
        CHECK(frame.depth >= 0);
    }
}

void test_aggregate_monotonic_and_conservation() {
    std::vector<std::vector<std::uint8_t>> pages;
    for (std::uint32_t cpu = 0; cpu < 6; ++cpu) {
        const std::uint64_t base = 10'000 + cpu * 37;
        PageBuilder page(cpu, 100 + cpu, base);
        for (std::int32_t thread = 0; thread < 8; ++thread) {
            const std::int32_t tid = static_cast<std::int32_t>(cpu) * 8 + thread;
            const std::uint64_t start =
                base + static_cast<std::uint64_t>(thread) * 100;
            const std::uint64_t root =
                0x100000ULL + static_cast<std::uint64_t>(cpu) * 0x1000 +
                static_cast<std::uint64_t>(thread) * 0x100;
            CHECK(page.add_function_entry(start + 1, tid, 0, root, 0));
            CHECK(page.add_function_entry(start + 10, tid, 1, root + 0x10, root));
            CHECK(page.add_function_entry(start + 20, tid, 2, root + 0x20,
                                          root + 0x10));
            CHECK(page.add_function_exit(start + 30, tid, 2, root + 0x20, 10));
            CHECK(page.add_function_exit(start + 40, tid, 1, root + 0x10, 30));
            CHECK(page.add_function_exit(start + 50, tid, 0, root, 50));
        }
        pages.push_back(page.build(8192));
    }

    TraceMerger merger;
    for (const auto& page : pages) {
        CHECK(merger.add_page(page.data(), page.size()));
    }
    MergeResult merged = merger.merge();
    CHECK(merged.valid);
    CHECK(!merged.timeline.empty());
    check_monotonic(merged.timeline);

    GraphAnalyzer analyzer;
    GraphAnalysis analysis = analyzer.analyze(merged);
    CHECK(analysis.frame_conserved());
    CHECK(analysis.completed_frames.size() == 6 * 8 * 3);
    CHECK(analysis.truncated_frames.empty());
    CHECK(analysis.open_frames.empty());
}

} // namespace

int main() {
    test_time_extend_and_absolute_sync();
    test_59_bit_time_records();
    test_rejects_truncated_and_illegal_pages();
    test_k_way_ordering_and_tie_break();
    test_multicore_out_of_order_extensions();
    test_cross_core_migration_pairing();
    test_interrupt_nesting();
    test_lost_events_repair_same_core();
    test_lost_events_with_migration_and_end();
    test_no_wrong_outer_pairing();
    test_native_page_and_missed_count();
    test_native_field_mapping();
    test_native_absolute_time_reconstruction();
    test_hostile_offsets_and_depths();
    test_aggregate_monotonic_and_conservation();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return 1;
    }
    std::cout << "all ftrace_merge tests passed\n";
    return 0;
}

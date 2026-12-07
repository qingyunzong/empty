#ifndef FTRACE_MERGE_FTRACE_MERGE_HPP
#define FTRACE_MERGE_FTRACE_MERGE_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ftrace_merge {

// -------------------------------------------------------------------------
// Binary page format
//
// ftrace_merge accepts two page layouts:
//
//  * Portable (the default builder output)
//      offset  size  field
//      0       4     magic = 'F','T','M','P' (0x46544d50)
//      4       2     version = 1
//      6       2     header_size (40 for version 1)
//      8       8     page_seq
//      16      8     base_timestamp_ns
//      24      4     committed_bytes (record bytes following the header)
//      28      4     missed_events
//      32      4     cpu_id
//      36      4     flags (reserved, must be zero for v1)
//
//    Records follow the header and use Linux ring_buffer_event framing:
//      bits 4..0 of word 0: type_len
//      bits 31..5 of word 0: a 27-bit timestamp delta
//    type_len 1..28 selects a small data record of type_len * 4 bytes.
//    type_len 0 selects a long record; word 1 is its payload byte count in
//    the portable format.  Native long records use the kernel's
//    "total bytes minus 4" convention.
//    type_len 29 is padding, 30 is TIME_EXTEND, and 31 is TIME_STAMP.
//    TIME_EXTEND/TIME_STAMP carry a 59-bit value:
//      (word[1] << 27) | (word[0] >> 5)
//
//    Data records emitted by PageBuilder carry a 48-byte graph payload
//    introduced by the 32-bit magic 'FTGP' (0x46544750):
//      offset  size  field
//      0       4     magic
//      4       2     kind (1 = entry, 2 = exit)
//      6       2     payload_size (48)
//      8       4     tid
//      12      4     signed depth
//      16      4     flags
//      20      4     reserved
//      24      8     function ip
//      32      8     parent ip (entry) / return ip (exit)
//      40      8     declared duration in ns (exit; informational)
//
//  * Linux native sub-buffer (auto-detected when the portable magic is absent)
//      offset 0: u64 base timestamp
//      offset 8: u64 commit word.  The low 30 bits are the committed offset
//                from the start of the data area.  Bit 31 (RB_MISSED_EVENTS)
//                marks lost events; bit 30 (RB_MISSED_STORED) says that a
//                u32 missed count is stored in the last four committed bytes.
//      offset 16: ring-buffer event data.
//
//    Native pages need an external cpu_id and page_seq (see PageView).
//    Native graph fields can be mapped with NativeEventMapping, or a native
//    event may embed a portable FTGP payload immediately after trace_entry.
//
// All integers are little-endian, matching the usual x86-64/arm64 trace
// export.  The implementation is shipped as a normal static C++17 library.
// -------------------------------------------------------------------------

constexpr std::uint32_t kPortablePageMagic = 0x46544d50U; // FTMP
constexpr std::uint32_t kGraphPayloadMagic = 0x46544750U; // FTGP
constexpr std::uint16_t kPortablePageVersion = 1;
constexpr std::uint16_t kPortablePageHeaderSize = 40;
constexpr std::uint16_t kGraphPayloadSize = 48;
constexpr std::uint32_t kUnspecified = 0xffffffffU;

enum class PageFormat : std::uint8_t {
    Auto = 0,
    Portable = 1,
    LinuxNative = 2,
};

enum class TraceEventKind : std::uint8_t {
    FunctionEntry = 0,
    FunctionExit = 1,
    AbsoluteTimeSync = 2,
    TimeExtend = 3,
    Other = 4,
};

enum class IssueCode : std::uint8_t {
    None = 0,
    PageTooSmall,
    BadPageMagic,
    UnsupportedPageVersion,
    InvalidPageHeader,
    TruncatedPage,
    CommittedBytesOutOfRange,
    IllegalRecordLength,
    RecordOverrun,
    TimestampOverflow,
    TimestampRegression,
    InvalidGraphPayload,
    NativePageMissingCpu,
    UnsupportedNativeRecord,
};

enum class TimelineItemKind : std::uint8_t {
    Event = 0,
    LostEventsGap = 1,
};

enum class TruncationReason : std::uint8_t {
    None = 0,
    LostEvents,
    LostEventsAtEndOfTrace,
    DepthResync,
    IpMismatch,
    InvalidTimestamp,
};

enum class GraphIssueCode : std::uint8_t {
    None = 0,
    MissingOuterFrames,
    ParentMismatch,
    ExitWithoutMatchingFrame,
    ExitAtWrongDepth,
    ExitIpMismatch,
    InvalidDepth,
    NegativeDuration,
    DeclaredDurationMismatch,
};

struct DecodeOptions {
    // Native TIME_STAMP records intentionally encode only 59 bits.  Rebuild
    // the upper five bits from the current timestamp, as the Linux reader does.
    bool reconstruct_native_absolute_high_bits = true;

    // Native pages occasionally end in zero-filled padding after a padding
    // record.  It is accepted only at the tail of a committed page.
    bool allow_native_zero_tail_padding = true;
};

struct NativeEventMapping {
    // Raw trace_entry type values for funcgraph entry/exit.  These are kernel
    // build dependent, so callers that consume real native pages set them.
    std::uint16_t entry_type = 0xffffU;
    std::uint16_t exit_type = 0xffffU;

    // Field offsets relative to the beginning of the event payload (the
    // trace_entry starts at offset zero; common_pid is at offset four).
    std::uint32_t entry_ip_offset = 8;
    std::uint32_t entry_parent_ip_offset = 16;
    std::uint32_t exit_ip_offset = 8;
    std::uint32_t exit_duration_offset = kUnspecified;
    std::uint32_t depth_offset = kUnspecified;
};

struct PageView {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;

    // Used by Linux native pages.  Portable pages carry these in their header.
    std::uint32_t cpu_id = kUnspecified;
    std::uint64_t page_seq = 0;
    PageFormat format = PageFormat::Auto;
};

struct DecodeIssue {
    IssueCode code = IssueCode::None;
    std::string message;
    std::uint32_t cpu_id = kUnspecified;
    std::uint64_t page_seq = 0;
    std::size_t page_offset = 0;
};

struct PageInfo {
    PageFormat format = PageFormat::Portable;
    std::uint32_t cpu_id = kUnspecified;
    std::uint64_t page_seq = 0;
    std::uint64_t base_timestamp_ns = 0;
    std::uint32_t committed_bytes = 0;
    std::uint32_t missed_events = 0;
    std::uint32_t event_count = 0;
    std::uint32_t padding_bytes = 0;
    std::uint32_t header_bytes = 0;
    bool valid = false;
};

struct TraceEvent {
    TraceEventKind kind = TraceEventKind::Other;

    // Global ordering key.  page_offset disambiguates records that share the
    // same (timestamp, cpu, page_seq) tuple.
    std::uint64_t timestamp_ns = 0;
    std::uint32_t cpu_id = kUnspecified;
    std::uint64_t page_seq = 0;
    std::uint32_t page_offset = 0;

    std::int32_t tid = 0;
    std::int32_t depth = 0;
    bool depth_valid = false;
    bool lost_event_window = false;

    std::uint64_t ip = 0;
    std::uint64_t parent_ip = 0;
    std::uint64_t declared_duration_ns = 0;

    std::uint16_t native_type = 0;
    std::uint32_t flags = 0;
};

struct DecodedPage {
    PageInfo info;
    std::vector<TraceEvent> events;
    std::vector<DecodeIssue> issues;

    bool valid() const { return info.valid; }
};

struct TimelineItem {
    TimelineItemKind kind = TimelineItemKind::Event;
    std::uint64_t timestamp_ns = 0;
    std::uint32_t cpu_id = kUnspecified;
    std::uint64_t page_seq = 0;
    std::uint32_t page_offset = 0;
    std::uint32_t missed_events = 0; // only for LostEventsGap
    TraceEvent event;
};

struct MergeResult {
    std::vector<TimelineItem> timeline;
    std::vector<PageInfo> pages;
    std::vector<DecodeIssue> issues;
    bool valid = true;
};

struct FrameRecord {
    std::int32_t tid = 0;
    std::int32_t depth = 0;
    std::uint64_t ip = 0;
    std::uint64_t parent_ip = 0;

    std::uint64_t start_timestamp_ns = 0;
    std::uint64_t end_timestamp_ns = 0;
    std::uint64_t duration_ns = 0;
    std::uint64_t declared_duration_ns = 0;

    std::uint32_t entry_cpu = kUnspecified;
    std::uint32_t exit_cpu = kUnspecified;
    std::uint64_t entry_page_seq = 0;
    std::uint64_t exit_page_seq = 0;

    bool migrated = false;
    bool lost_event_window = false;
    bool completed = false;
    TruncationReason truncation_reason = TruncationReason::None;
};

struct UnmatchedExit {
    std::int32_t tid = 0;
    std::int32_t depth = 0;
    std::uint64_t ip = 0;
    std::uint64_t timestamp_ns = 0;
    std::uint32_t cpu_id = kUnspecified;
    std::uint64_t page_seq = 0;
    GraphIssueCode reason = GraphIssueCode::ExitWithoutMatchingFrame;
};

struct GraphIssue {
    GraphIssueCode code = GraphIssueCode::None;
    std::string message;
    std::int32_t tid = 0;
    std::uint64_t timestamp_ns = 0;
    std::uint32_t cpu_id = kUnspecified;
    std::uint64_t page_seq = 0;
};

struct GraphOptions {
    // Root calls are depth zero by default.  A reader whose depth numbering
    // starts at one can set this to one.
    std::int32_t root_depth = 0;

    // When true, an entry whose parent_ip disagrees with the immediately
    // enclosing frame produces a diagnostic (but never causes an incorrect pop).
    bool verify_parent_ip = false;

    // Unclosed frames tainted by an observed missed-events gap are emitted as
    // truncated records at end of trace instead of as merely-open frames.
    bool truncate_gap_suspect_at_end = true;
};

struct GraphAnalysis {
    std::vector<FrameRecord> completed_frames;
    std::vector<FrameRecord> truncated_frames;
    std::vector<FrameRecord> open_frames;
    std::vector<UnmatchedExit> unmatched_exits;
    std::vector<GraphIssue> issues;

    std::uint64_t entries_seen = 0;
    std::uint64_t exits_seen = 0;
    std::uint64_t lost_events_total = 0;
    std::uint64_t lost_event_gaps = 0;

    // Every accepted entry must end in exactly one of completed, truncated,
    // or still-open.  This is the frame-conservation invariant.
    bool frame_conserved() const;
};

class Decoder {
public:
    explicit Decoder(DecodeOptions options = {}, NativeEventMapping native = {});

    DecodedPage decode(const PageView& page) const;
    DecodedPage decode(const std::uint8_t* data, std::size_t size,
                        std::uint32_t cpu_id = kUnspecified,
                        std::uint64_t page_seq = 0,
                        PageFormat format = PageFormat::Auto) const;

private:
    DecodeOptions options_;
    NativeEventMapping native_;
};

class TraceMerger {
public:
    explicit TraceMerger(DecodeOptions options = {}, NativeEventMapping native = {});

    bool add_page(const PageView& page);
    bool add_page(const std::uint8_t* data, std::size_t size,
                  std::uint32_t cpu_id = kUnspecified,
                  std::uint64_t page_seq = 0,
                  PageFormat format = PageFormat::Auto);

    MergeResult merge() const;
    const std::vector<DecodeIssue>& issues() const { return issues_; }

private:
    struct EventStream {
        std::uint32_t cpu_id = kUnspecified;
        std::vector<TimelineItem> items;
    };

    Decoder decoder_;
    std::vector<EventStream> streams_;
    std::vector<PageInfo> pages_;
    std::vector<DecodeIssue> issues_;
};

class GraphAnalyzer {
public:
    explicit GraphAnalyzer(GraphOptions options = {});

    GraphAnalysis analyze(const std::vector<TimelineItem>& timeline) const;
    GraphAnalysis analyze(const MergeResult& merged) const;

private:
    GraphOptions options_;
};

// Convenience for deterministic ordering and tests.
bool timeline_item_less(const TimelineItem& lhs, const TimelineItem& rhs);

// Read-only page builder used by tests and by embedding applications that
// need to create synthetic, deterministic page streams.  It performs checked
// timestamp encoding, inserting TIME_EXTEND records for deltas beyond 27 bits.
class PageBuilder {
public:
    PageBuilder(std::uint32_t cpu_id, std::uint64_t page_seq,
                std::uint64_t base_timestamp_ns);

    void set_missed_events(std::uint32_t missed_events);

    bool add_function_entry(std::uint64_t timestamp_ns,
                            std::int32_t tid,
                            std::int32_t depth,
                            std::uint64_t ip,
                            std::uint64_t parent_ip);

    bool add_function_exit(std::uint64_t timestamp_ns,
                           std::int32_t tid,
                           std::int32_t depth,
                           std::uint64_t ip,
                           std::uint64_t declared_duration_ns = 0);

    bool add_time_extend(std::uint64_t delta_ns);
    bool add_time_sync(std::uint64_t absolute_timestamp_ns);

    // Low-level escape hatch.  The byte sequence is copied verbatim and does
    // not change the builder's running timestamp.
    void append_raw_record(const std::vector<std::uint8_t>& record);

    std::uint64_t current_timestamp_ns() const { return current_timestamp_ns_; }
    std::uint32_t cpu_id() const { return cpu_id_; }
    std::uint64_t page_seq() const { return page_seq_; }

    // page_capacity zero means a compact page (header + committed bytes).
    // A nonzero capacity zero-fills the tail, which is useful for 4 KiB
    // sub-buffer fixtures.
    std::vector<std::uint8_t> build(std::size_t page_capacity = 0) const;

private:
    bool prepare_timestamp(std::uint64_t timestamp_ns);
    bool append_graph_record(std::uint64_t timestamp_ns,
                             TraceEventKind kind,
                             std::int32_t tid,
                             std::int32_t depth,
                             std::uint64_t ip,
                             std::uint64_t parent_ip,
                             std::uint64_t declared_duration_ns);
    bool emit_data_record(std::uint32_t delta, const std::vector<std::uint8_t>& payload);
    bool emit_time_record(std::uint8_t type_len, std::uint64_t value);

    std::uint32_t cpu_id_;
    std::uint64_t page_seq_;
    std::uint64_t base_timestamp_ns_;
    std::uint64_t current_timestamp_ns_;
    std::uint32_t missed_events_ = 0;
    std::vector<std::uint8_t> records_;
};

} // namespace ftrace_merge

#endif

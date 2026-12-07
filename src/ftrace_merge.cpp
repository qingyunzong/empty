#include "ftrace_merge/ftrace_merge.hpp"

#include <algorithm>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <utility>

namespace ftrace_merge {
namespace {

constexpr std::uint32_t kRingTypePadding = 29;
constexpr std::uint32_t kRingTypeTimeExtend = 30;
constexpr std::uint32_t kRingTypeTimeStamp = 31;
constexpr std::uint32_t kRingTypeMask = 0x1fU;
constexpr std::uint32_t kDeltaMask27 = (1U << 27) - 1U;
constexpr std::uint64_t kMask59 = (std::uint64_t{1} << 59) - 1U;
constexpr std::uint64_t kNativeCommitOffsetMask = (std::uint64_t{1} << 30) - 1U;
constexpr std::uint64_t kNativeMissedEvents = std::uint64_t{1} << 31;
constexpr std::uint64_t kNativeMissedStored = std::uint64_t{1} << 30;

std::uint16_t load_u16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t load_u32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t load_u64(const std::uint8_t* p) {
    return static_cast<std::uint64_t>(load_u32(p)) |
           (static_cast<std::uint64_t>(load_u32(p + 4)) << 32);
}

void store_u16(std::uint8_t* p, std::uint16_t value) {
    p[0] = static_cast<std::uint8_t>(value & 0xffU);
    p[1] = static_cast<std::uint8_t>((value >> 8) & 0xffU);
}

void store_u32(std::uint8_t* p, std::uint32_t value) {
    p[0] = static_cast<std::uint8_t>(value & 0xffU);
    p[1] = static_cast<std::uint8_t>((value >> 8) & 0xffU);
    p[2] = static_cast<std::uint8_t>((value >> 16) & 0xffU);
    p[3] = static_cast<std::uint8_t>((value >> 24) & 0xffU);
}

void store_u64(std::uint8_t* p, std::uint64_t value) {
    store_u32(p, static_cast<std::uint32_t>(value));
    store_u32(p + 4, static_cast<std::uint32_t>(value >> 32));
}

std::int32_t load_i32(const std::uint8_t* p) {
    return static_cast<std::int32_t>(load_u32(p));
}

void store_i32(std::uint8_t* p, std::int32_t value) {
    store_u32(p, static_cast<std::uint32_t>(value));
}

bool checked_add(std::uint64_t lhs, std::uint64_t rhs, std::uint64_t& out) {
    if (rhs > std::numeric_limits<std::uint64_t>::max() - lhs) {
        return false;
    }
    out = lhs + rhs;
    return true;
}

std::uint64_t decode_59(std::uint32_t word, std::uint32_t high) {
    return (static_cast<std::uint64_t>(high) << 27) |
           static_cast<std::uint64_t>(word >> 5);
}

std::uint32_t pack_ring_word(std::uint32_t type_len, std::uint32_t delta) {
    return (type_len & kRingTypeMask) | ((delta & kDeltaMask27) << 5);
}

DecodeIssue make_issue(IssueCode code,
                       std::uint32_t cpu_id,
                       std::uint64_t page_seq,
                       std::size_t offset,
                       std::string message) {
    DecodeIssue issue;
    issue.code = code;
    issue.cpu_id = cpu_id;
    issue.page_seq = page_seq;
    issue.page_offset = offset;
    issue.message = std::move(message);
    return issue;
}

bool has_zero_tail(const std::uint8_t* data, std::size_t begin, std::size_t end) {
    for (std::size_t i = begin; i < end; ++i) {
        if (data[i] != 0) {
            return false;
        }
    }
    return true;
}

bool field_fits(std::uint32_t offset, std::size_t width, std::size_t size) {
    return offset != kUnspecified && offset <= size &&
           width <= size - static_cast<std::size_t>(offset);
}

constexpr std::uint32_t kGraphEntry = 1;
constexpr std::uint32_t kGraphExit = 2;

} // namespace

Decoder::Decoder(DecodeOptions options, NativeEventMapping native)
    : options_(options), native_(native) {}

DecodedPage Decoder::decode(const std::uint8_t* data,
                            std::size_t size,
                            std::uint32_t cpu_id,
                            std::uint64_t page_seq,
                            PageFormat format) const {
    PageView view;
    view.data = data;
    view.size = size;
    view.cpu_id = cpu_id;
    view.page_seq = page_seq;
    view.format = format;
    return decode(view);
}

DecodedPage Decoder::decode(const PageView& page) const {
    DecodedPage result;
    if (page.data == nullptr || page.size < 4) {
        result.issues.push_back(make_issue(
            IssueCode::PageTooSmall, page.cpu_id, page.page_seq, 0,
            "page is nullptr or shorter than the detection header"));
        return result;
    }

    PageFormat format = page.format;
    if (format == PageFormat::Auto) {
        format = load_u32(page.data) == kPortablePageMagic
                     ? PageFormat::Portable
                     : PageFormat::LinuxNative;
    }

    result.info.format = format;
    result.info.cpu_id = page.cpu_id;
    result.info.page_seq = page.page_seq;

    const bool portable = format == PageFormat::Portable;
    std::size_t header_bytes = 0;
    std::size_t records_begin = 0;
    std::size_t records_end = 0;
    std::uint64_t base_timestamp = 0;
    std::uint32_t committed_bytes = 0;
    std::uint32_t missed_events = 0;
    std::uint32_t cpu_id = page.cpu_id;
    std::uint64_t page_seq = page.page_seq;

    auto fail = [&result](IssueCode code, std::uint32_t cpu,
                          std::uint64_t seq, std::size_t offset,
                          std::string message) {
        result.issues.push_back(
            make_issue(code, cpu, seq, offset, std::move(message)));
        result.info.valid = false;
        result.events.clear();
        return result;
    };

    if (portable) {
        if (page.size < kPortablePageHeaderSize) {
            return fail(IssueCode::PageTooSmall, page.cpu_id, page.page_seq,
                        page.size, "portable page is shorter than its header");
        }
        if (load_u32(page.data) != kPortablePageMagic) {
            return fail(IssueCode::BadPageMagic, page.cpu_id, page.page_seq, 0,
                        "portable page magic mismatch");
        }
        const std::uint16_t version = load_u16(page.data + 4);
        if (version != kPortablePageVersion) {
            return fail(IssueCode::UnsupportedPageVersion, page.cpu_id,
                        page.page_seq, 4, "unsupported portable page version");
        }
        header_bytes = load_u16(page.data + 6);
        if (header_bytes < kPortablePageHeaderSize || header_bytes > page.size) {
            return fail(IssueCode::InvalidPageHeader, page.cpu_id,
                        page.page_seq, 6, "invalid portable header size");
        }
        page_seq = load_u64(page.data + 8);
        base_timestamp = load_u64(page.data + 16);
        committed_bytes = load_u32(page.data + 24);
        missed_events = load_u32(page.data + 28);
        cpu_id = load_u32(page.data + 32);
        records_begin = header_bytes;
        if (static_cast<std::uint64_t>(committed_bytes) >
            page.size - records_begin) {
            return fail(IssueCode::CommittedBytesOutOfRange, cpu_id, page_seq,
                        records_begin,
                        "committed byte count exceeds page capacity");
        }
        records_end = records_begin + committed_bytes;
    } else {
        if (page.size < 16) {
            return fail(IssueCode::PageTooSmall, page.cpu_id, page.page_seq,
                        page.size, "native page is shorter than its header");
        }
        if (page.cpu_id == kUnspecified) {
            return fail(IssueCode::NativePageMissingCpu, page.cpu_id,
                        page.page_seq, 0,
                        "native pages require an external cpu id");
        }
        header_bytes = 16;
        base_timestamp = load_u64(page.data);
        const std::uint64_t commit = load_u64(page.data + 8);
        committed_bytes =
            static_cast<std::uint32_t>(commit & kNativeCommitOffsetMask);
        if (static_cast<std::uint64_t>(committed_bytes) > page.size - 16) {
            return fail(IssueCode::CommittedBytesOutOfRange, page.cpu_id,
                        page.page_seq, 16,
                        "native committed offset exceeds page capacity");
        }
        records_begin = 16;
        records_end = 16 + committed_bytes;
        if ((commit & kNativeMissedEvents) != 0) {
            missed_events = 1;
        }
        if ((commit & kNativeMissedStored) != 0) {
            if (committed_bytes < 4) {
                return fail(IssueCode::InvalidPageHeader, page.cpu_id,
                            page.page_seq, 8,
                            "native missed count is present but has no storage");
            }
            missed_events = load_u32(page.data + records_end - 4);
            records_end -= 4;
        }
    }

    result.info.cpu_id = cpu_id;
    result.info.page_seq = page_seq;
    result.info.base_timestamp_ns = base_timestamp;
    result.info.committed_bytes = committed_bytes;
    result.info.missed_events = missed_events;
    result.info.header_bytes = static_cast<std::uint32_t>(header_bytes);

    std::uint64_t current_timestamp = base_timestamp;
    std::size_t offset = records_begin;
    std::uint32_t event_count = 0;
    std::uint32_t padding_bytes = 0;

    while (offset < records_end) {
        const std::size_t remaining = records_end - offset;

        if (remaining < 4) {
            return fail(IssueCode::IllegalRecordLength, cpu_id, page_seq,
                        offset, "record header is truncated");
        }

        const std::uint32_t word = load_u32(page.data + offset);
        if (!portable && options_.allow_native_zero_tail_padding &&
            word == 0 && has_zero_tail(page.data, offset, records_end)) {
            padding_bytes += static_cast<std::uint32_t>(remaining);
            offset = records_end;
            break;
        }
        const std::uint32_t type_len = word & kRingTypeMask;
        const std::uint32_t delta27 = word >> 5;
        std::size_t record_size = 0;
        std::size_t payload_offset = offset + 4;
        std::size_t payload_size = 0;

        if (type_len >= 1 && type_len <= 28) {
            record_size = static_cast<std::size_t>(type_len) * 4;
            if (record_size > remaining) {
                return fail(IssueCode::RecordOverrun, cpu_id, page_seq,
                            offset, "small record extends past committed bytes");
            }
            payload_size = record_size - 4;
        } else if (type_len == 0) {
            if (remaining < 8) {
                return fail(IssueCode::IllegalRecordLength, cpu_id, page_seq,
                            offset, "long record length word is missing");
            }
            const std::uint32_t long_payload = load_u32(page.data + offset + 4);
            if (long_payload == 0 || (long_payload & 3U) != 0) {
                return fail(IssueCode::IllegalRecordLength, cpu_id, page_seq,
                            offset,
                            "long record has zero or unaligned payload length");
            }
            if (portable) {
                if (static_cast<std::size_t>(long_payload) > remaining - 8) {
                    return fail(IssueCode::RecordOverrun, cpu_id, page_seq,
                                offset,
                                "long record extends past committed bytes");
                }
                record_size = 8 + static_cast<std::size_t>(long_payload);
                payload_size = long_payload;
            } else {
                // Linux stores "total bytes minus the 4-byte event header" in
                // array[0].  The trace_entry/data therefore starts at +8 and
                // is four bytes shorter than array[0].
                if (long_payload < 4) {
                    return fail(IssueCode::IllegalRecordLength, cpu_id, page_seq,
                                offset,
                                "native long record length is too small");
                }
                const std::size_t native_total =
                    4 + static_cast<std::size_t>(long_payload);
                if (native_total > remaining) {
                    return fail(IssueCode::RecordOverrun, cpu_id, page_seq,
                                offset,
                                "native long record extends past committed bytes");
                }
                record_size = native_total;
                payload_size = long_payload - 4;
            }
            payload_offset = offset + 8;
        } else if (type_len == kRingTypePadding) {
            if (delta27 == 0) {
                // Linux uses a zero time_delta padding event to consume the
                // remainder of the page.
                padding_bytes += static_cast<std::uint32_t>(remaining);
                offset = records_end;
                continue;
            }
            if (remaining < 8) {
                return fail(IssueCode::RecordOverrun, cpu_id, page_seq, offset,
                            "padding record extends past committed bytes");
            }
            const std::uint32_t pad_length = load_u32(page.data + offset + 4);
            if (pad_length < 4) {
                return fail(IssueCode::IllegalRecordLength, cpu_id, page_seq,
                            offset, "padding record length is too small");
            }
            const std::size_t pad_total =
                4 + static_cast<std::size_t>(pad_length);
            if (pad_total > remaining) {
                return fail(IssueCode::RecordOverrun, cpu_id, page_seq, offset,
                            "padding record extends past committed bytes");
            }
            padding_bytes += static_cast<std::uint32_t>(pad_total);
            offset += pad_total;
            continue;
        } else if (type_len <= kRingTypeTimeStamp) {
            if (remaining < 8) {
                return fail(IssueCode::RecordOverrun, cpu_id, page_seq, offset,
                            "time/padding record extends past committed bytes");
            }
            record_size = 8;
            payload_offset = offset + 4;
            payload_size = 4;
        } else {
            return fail(IssueCode::IllegalRecordLength, cpu_id, page_seq,
                        offset, "unknown ring record type");
        }

        if (type_len == kRingTypeTimeExtend) {
            const std::uint64_t extend =
                decode_59(word, load_u32(page.data + offset + 4));
            std::uint64_t next = 0;
            if (!checked_add(current_timestamp, extend, next)) {
                return fail(IssueCode::TimestampOverflow, cpu_id, page_seq,
                            offset, "TIME_EXTEND overflows timestamp");
            }
            current_timestamp = next;

            TraceEvent event;
            event.kind = TraceEventKind::TimeExtend;
            event.timestamp_ns = current_timestamp;
            event.cpu_id = cpu_id;
            event.page_seq = page_seq;
            event.page_offset = static_cast<std::uint32_t>(offset);
            result.events.push_back(event);
            ++event_count;
            offset += record_size;
            continue;
        }

        if (type_len == kRingTypeTimeStamp) {
            const std::uint64_t encoded =
                decode_59(word, load_u32(page.data + offset + 4));
            if (portable || !options_.reconstruct_native_absolute_high_bits) {
                current_timestamp = encoded;
            } else {
                std::uint64_t candidate =
                    (current_timestamp & ~kMask59) | encoded;
                if (candidate < current_timestamp) {
                    std::uint64_t wrapped = 0;
                    if (!checked_add(candidate, std::uint64_t{1} << 59,
                                     wrapped)) {
                        return fail(IssueCode::TimestampOverflow, cpu_id,
                                    page_seq, offset,
                                    "native absolute timestamp overflow");
                    }
                    candidate = wrapped;
                }
                current_timestamp = candidate;
            }

            TraceEvent event;
            event.kind = TraceEventKind::AbsoluteTimeSync;
            event.timestamp_ns = current_timestamp;
            event.cpu_id = cpu_id;
            event.page_seq = page_seq;
            event.page_offset = static_cast<std::uint32_t>(offset);
            result.events.push_back(event);
            ++event_count;
            offset += record_size;
            continue;
        }

        std::uint64_t next = 0;
        if (!checked_add(current_timestamp, delta27, next)) {
            return fail(IssueCode::TimestampOverflow, cpu_id, page_seq, offset,
                        "event time delta overflows timestamp");
        }
        const std::uint64_t before = current_timestamp;
        current_timestamp = next;
        if (current_timestamp < before) {
            return fail(IssueCode::TimestampRegression, cpu_id, page_seq,
                        offset, "event timestamp regressed");
        }

        TraceEvent event;
        event.timestamp_ns = current_timestamp;
        event.cpu_id = cpu_id;
        event.page_seq = page_seq;
        event.page_offset = static_cast<std::uint32_t>(offset);

        const std::uint8_t* payload = page.data + payload_offset;
        if (portable) {
            if (payload_size >= 4 && load_u32(payload) == kGraphPayloadMagic) {
                if (payload_size < kGraphPayloadSize) {
                    return fail(IssueCode::InvalidGraphPayload, cpu_id, page_seq,
                                offset, "graph payload is shorter than 48 bytes");
                }
                const std::uint16_t payload_bytes = load_u16(payload + 6);
                if (payload_bytes < kGraphPayloadSize ||
                    payload_bytes > payload_size) {
                    return fail(IssueCode::InvalidGraphPayload, cpu_id, page_seq,
                                offset, "graph payload size field is invalid");
                }
                const std::uint32_t kind = load_u32(payload + 4) & 0xffffU;
                if (kind != kGraphEntry && kind != kGraphExit) {
                    return fail(IssueCode::InvalidGraphPayload, cpu_id, page_seq,
                                offset, "unknown graph payload kind");
                }
                event.kind = kind == kGraphEntry
                                 ? TraceEventKind::FunctionEntry
                                 : TraceEventKind::FunctionExit;
                event.tid = load_i32(payload + 8);
                event.depth = load_i32(payload + 12);
                event.depth_valid = true;
                event.flags = load_u32(payload + 16);
                event.ip = load_u64(payload + 24);
                event.parent_ip = load_u64(payload + 32);
                event.declared_duration_ns = load_u64(payload + 40);
            } else {
                event.kind = TraceEventKind::Other;
                if (payload_size >= 8) {
                    event.tid = load_i32(payload + 4);
                }
            }
        } else {
            event.kind = TraceEventKind::Other;
            if (payload_size >= 8) {
                event.native_type = load_u16(payload);
                event.tid = load_i32(payload + 4);
            }

            if (payload_size >= 8 + kGraphPayloadSize &&
                load_u32(payload + 8) == kGraphPayloadMagic) {
                const std::uint8_t* graph = payload + 8;
                const std::uint16_t payload_bytes = load_u16(graph + 6);
                if (payload_bytes < kGraphPayloadSize ||
                    payload_bytes > payload_size - 8) {
                    return fail(IssueCode::InvalidGraphPayload, cpu_id, page_seq,
                                offset, "embedded graph payload size is invalid");
                }
                const std::uint32_t kind = load_u32(graph + 4) & 0xffffU;
                if (kind != kGraphEntry && kind != kGraphExit) {
                    return fail(IssueCode::InvalidGraphPayload, cpu_id, page_seq,
                                offset, "embedded graph payload kind is invalid");
                }
                event.kind = kind == kGraphEntry
                                 ? TraceEventKind::FunctionEntry
                                 : TraceEventKind::FunctionExit;
                event.tid = load_i32(graph + 8);
                event.depth = load_i32(graph + 12);
                event.depth_valid = true;
                event.flags = load_u32(graph + 16);
                event.ip = load_u64(graph + 24);
                event.parent_ip = load_u64(graph + 32);
                event.declared_duration_ns = load_u64(graph + 40);
            } else if (payload_size >= 8 && native_.entry_type != 0xffffU &&
                       event.native_type == native_.entry_type) {
                event.kind = TraceEventKind::FunctionEntry;
                if (!field_fits(native_.entry_ip_offset, 8, payload_size) ||
                    !field_fits(native_.entry_parent_ip_offset, 8,
                                payload_size)) {
                    return fail(IssueCode::IllegalRecordLength, cpu_id, page_seq,
                                offset, "native entry field offset is out of range");
                }
                event.ip = load_u64(payload + native_.entry_ip_offset);
                event.parent_ip =
                    load_u64(payload + native_.entry_parent_ip_offset);
                if (native_.depth_offset != kUnspecified) {
                    if (!field_fits(native_.depth_offset, 4, payload_size)) {
                        return fail(IssueCode::IllegalRecordLength, cpu_id,
                                    page_seq, offset,
                                    "native depth field offset is out of range");
                    }
                    event.depth = load_i32(payload + native_.depth_offset);
                    event.depth_valid = true;
                }
            } else if (payload_size >= 8 && native_.exit_type != 0xffffU &&
                       event.native_type == native_.exit_type) {
                event.kind = TraceEventKind::FunctionExit;
                if (!field_fits(native_.exit_ip_offset, 8, payload_size)) {
                    return fail(IssueCode::IllegalRecordLength, cpu_id, page_seq,
                                offset, "native exit field offset is out of range");
                }
                event.ip = load_u64(payload + native_.exit_ip_offset);
                if (native_.exit_duration_offset != kUnspecified) {
                    if (!field_fits(native_.exit_duration_offset, 8,
                                    payload_size)) {
                        return fail(IssueCode::IllegalRecordLength, cpu_id,
                                    page_seq, offset,
                                    "native duration field offset is out of range");
                    }
                    event.declared_duration_ns =
                        load_u64(payload + native_.exit_duration_offset);
                }
                if (native_.depth_offset != kUnspecified) {
                    if (!field_fits(native_.depth_offset, 4, payload_size)) {
                        return fail(IssueCode::IllegalRecordLength, cpu_id,
                                    page_seq, offset,
                                    "native depth field offset is out of range");
                    }
                    event.depth = load_i32(payload + native_.depth_offset);
                    event.depth_valid = true;
                }
            }
        }

        result.events.push_back(event);
        ++event_count;
        offset += record_size;
    }

    if (offset != records_end) {
        return fail(IssueCode::TruncatedPage, cpu_id, page_seq, offset,
                    "records do not exactly fill committed bytes");
    }

    result.info.event_count = event_count;
    result.info.padding_bytes = padding_bytes;
    result.info.valid = true;
    return result;
}

bool timeline_item_less(const TimelineItem& lhs, const TimelineItem& rhs) {
    if (lhs.timestamp_ns != rhs.timestamp_ns) {
        return lhs.timestamp_ns < rhs.timestamp_ns;
    }
    if (lhs.cpu_id != rhs.cpu_id) {
        return lhs.cpu_id < rhs.cpu_id;
    }
    if (lhs.page_seq != rhs.page_seq) {
        return lhs.page_seq < rhs.page_seq;
    }
    if (lhs.page_offset != rhs.page_offset) {
        return lhs.page_offset < rhs.page_offset;
    }
    if (lhs.kind != rhs.kind) {
        return static_cast<std::uint8_t>(lhs.kind) <
               static_cast<std::uint8_t>(rhs.kind);
    }
    return false;
}

TraceMerger::TraceMerger(DecodeOptions options, NativeEventMapping native)
    : decoder_(options, native) {}

bool TraceMerger::add_page(const std::uint8_t* data,
                           std::size_t size,
                           std::uint32_t cpu_id,
                           std::uint64_t page_seq,
                           PageFormat format) {
    return add_page(PageView{data, size, cpu_id, page_seq, format});
}

bool TraceMerger::add_page(const PageView& page) {
    DecodedPage decoded = decoder_.decode(page);
    issues_.insert(issues_.end(), decoded.issues.begin(), decoded.issues.end());
    pages_.push_back(decoded.info);
    if (!decoded.valid()) {
        return false;
    }

    const std::uint32_t cpu_id = decoded.info.cpu_id;
    auto it = std::find_if(streams_.begin(), streams_.end(),
                           [cpu_id](const EventStream& stream) {
                               return stream.cpu_id == cpu_id;
                           });
    if (it == streams_.end()) {
        streams_.push_back(EventStream{cpu_id, {}});
        it = streams_.end() - 1;
    }

    if (decoded.info.missed_events > 0) {
        TimelineItem gap;
        gap.kind = TimelineItemKind::LostEventsGap;
        gap.timestamp_ns = decoded.info.base_timestamp_ns;
        gap.cpu_id = cpu_id;
        gap.page_seq = decoded.info.page_seq;
        gap.page_offset = 0;
        gap.missed_events = decoded.info.missed_events;
        it->items.push_back(gap);
    }

    for (const TraceEvent& event : decoded.events) {
        TimelineItem item;
        item.kind = TimelineItemKind::Event;
        item.timestamp_ns = event.timestamp_ns;
        item.cpu_id = event.cpu_id;
        item.page_seq = event.page_seq;
        item.page_offset = event.page_offset;
        item.event = event;
        it->items.push_back(std::move(item));
    }

    // A single CPU stream can still contain pages supplied out of order.
    std::sort(it->items.begin(), it->items.end(), timeline_item_less);
    return true;
}

MergeResult TraceMerger::merge() const {
    MergeResult result;
    result.pages = pages_;
    result.issues = issues_;
    result.valid = issues_.empty();

    struct Cursor {
        std::size_t stream = 0;
        std::size_t item = 0;
    };
    struct CursorGreater {
        const std::vector<EventStream>* streams = nullptr;
        bool operator()(const Cursor& lhs, const Cursor& rhs) const {
            const TimelineItem& a = streams->at(lhs.stream).items[lhs.item];
            const TimelineItem& b = streams->at(rhs.stream).items[rhs.item];
            if (timeline_item_less(a, b)) {
                return false;
            }
            if (timeline_item_less(b, a)) {
                return true;
            }
            return lhs.stream > rhs.stream || lhs.item > rhs.item;
        }
    };

    std::vector<Cursor> heap;
    heap.reserve(streams_.size());
    for (std::size_t i = 0; i < streams_.size(); ++i) {
        if (!streams_[i].items.empty()) {
            heap.push_back(Cursor{i, 0});
        }
    }
    CursorGreater greater{&streams_};
    std::make_heap(heap.begin(), heap.end(), greater);

    result.timeline.reserve(
        std::accumulate(streams_.begin(), streams_.end(), std::size_t{0},
                        [](std::size_t n, const EventStream& s) {
                            return n + s.items.size();
                        }));

    while (!heap.empty()) {
        std::pop_heap(heap.begin(), heap.end(), greater);
        Cursor cursor = heap.back();
        heap.pop_back();
        const EventStream& stream = streams_[cursor.stream];
        result.timeline.push_back(stream.items[cursor.item]);
        ++cursor.item;
        if (cursor.item < stream.items.size()) {
            heap.push_back(cursor);
            std::push_heap(heap.begin(), heap.end(), greater);
        }
    }

    return result;
}

bool GraphAnalysis::frame_conserved() const {
    return entries_seen ==
           completed_frames.size() + truncated_frames.size() + open_frames.size();
}

GraphAnalyzer::GraphAnalyzer(GraphOptions options) : options_(options) {}

GraphAnalysis GraphAnalyzer::analyze(const MergeResult& merged) const {
    return analyze(merged.timeline);
}

GraphAnalysis GraphAnalyzer::analyze(
    const std::vector<TimelineItem>& timeline) const {
    struct OpenFrame {
        FrameRecord record;
        bool gap_suspect = false;
    };
    struct ThreadState {
        std::vector<OpenFrame> stack;
        std::uint32_t last_cpu = kUnspecified;
    };

    GraphAnalysis result;
    std::unordered_map<std::int32_t, ThreadState> threads;

    auto add_issue = [&result](GraphIssueCode code,
                               std::int32_t tid,
                               std::uint64_t timestamp,
                               std::uint32_t cpu,
                               std::uint64_t page_seq,
                               std::string message) {
        GraphIssue issue;
        issue.code = code;
        issue.tid = tid;
        issue.timestamp_ns = timestamp;
        issue.cpu_id = cpu;
        issue.page_seq = page_seq;
        issue.message = std::move(message);
        result.issues.push_back(std::move(issue));
    };

    auto finish_frame = [&result](OpenFrame& frame,
                                  std::uint64_t end_timestamp,
                                  std::uint32_t end_cpu,
                                  std::uint64_t end_page_seq,
                                  TruncationReason reason,
                                  bool completed) {
        FrameRecord record = std::move(frame.record);
        record.end_timestamp_ns = end_timestamp;
        record.exit_cpu = end_cpu;
        record.exit_page_seq = end_page_seq;
        record.migrated = record.entry_cpu != end_cpu;
        record.completed = completed;
        record.truncation_reason = reason;
        if (completed) {
            if (end_timestamp >= record.start_timestamp_ns) {
                record.duration_ns = end_timestamp - record.start_timestamp_ns;
            } else {
                record.duration_ns = 0;
                record.truncation_reason = TruncationReason::InvalidTimestamp;
            }
            result.completed_frames.push_back(std::move(record));
        } else {
            record.duration_ns = 0;
            result.truncated_frames.push_back(std::move(record));
        }
    };

    const std::uint64_t empty_timestamp =
        timeline.empty() ? 0 : timeline.back().timestamp_ns;

    for (const TimelineItem& item : timeline) {
        if (item.kind == TimelineItemKind::LostEventsGap) {
            result.lost_events_total += item.missed_events;
            ++result.lost_event_gaps;
            for (auto& entry : threads) {
                ThreadState& state = entry.second;
                if (state.last_cpu == item.cpu_id && !state.stack.empty()) {
                    for (OpenFrame& frame : state.stack) {
                        frame.gap_suspect = true;
                        frame.record.lost_event_window = true;
                    }
                }
            }
            continue;
        }

        const TraceEvent& event = item.event;
        if (event.kind != TraceEventKind::FunctionEntry &&
            event.kind != TraceEventKind::FunctionExit) {
            continue;
        }

        ThreadState& state = threads[event.tid];
        state.last_cpu = event.cpu_id;

        if (event.kind == TraceEventKind::FunctionEntry) {
            std::int32_t depth = event.depth;
            if (!event.depth_valid) {
                depth = options_.root_depth +
                        static_cast<std::int32_t>(state.stack.size());
            }
            if (depth < options_.root_depth) {
                add_issue(GraphIssueCode::InvalidDepth, event.tid,
                          event.timestamp_ns, event.cpu_id, event.page_seq,
                          "entry depth is below the configured root depth");
                continue;
            }

            const std::int32_t expected_before = depth - options_.root_depth;

            if (static_cast<std::int32_t>(state.stack.size()) >
                expected_before) {
                while (static_cast<std::int32_t>(state.stack.size()) >
                       expected_before) {
                    OpenFrame frame = std::move(state.stack.back());
                    state.stack.pop_back();
                    TruncationReason reason =
                        frame.gap_suspect ? TruncationReason::LostEvents
                                          : TruncationReason::DepthResync;
                    finish_frame(frame, event.timestamp_ns, event.cpu_id,
                                 event.page_seq, reason, false);
                }
            } else if (static_cast<std::int32_t>(state.stack.size()) <
                       expected_before) {
                add_issue(GraphIssueCode::MissingOuterFrames, event.tid,
                          event.timestamp_ns, event.cpu_id, event.page_seq,
                          "entry depth skips one or more missing outer frames");
            }

            if (options_.verify_parent_ip && expected_before > 0 &&
                static_cast<std::int32_t>(state.stack.size()) ==
                    expected_before) {
                const OpenFrame& parent = state.stack.back();
                if (parent.record.ip != event.parent_ip) {
                    add_issue(GraphIssueCode::ParentMismatch, event.tid,
                              event.timestamp_ns, event.cpu_id,
                              event.page_seq,
                              "entry parent_ip does not match enclosing frame");
                }
            }

            OpenFrame frame;
            frame.record.tid = event.tid;
            frame.record.depth = depth;
            frame.record.ip = event.ip;
            frame.record.parent_ip = event.parent_ip;
            frame.record.start_timestamp_ns = event.timestamp_ns;
            frame.record.entry_cpu = event.cpu_id;
            frame.record.entry_page_seq = event.page_seq;
            frame.record.lost_event_window = event.lost_event_window;
            // Frames that existed when a gap was observed have already been
            // tainted in place.  A frame that starts after that gap is a fresh
            // observation and must not inherit the taint.
            frame.gap_suspect = false;
            ++result.entries_seen;
            state.stack.push_back(std::move(frame));
            continue;
        }

        // FunctionExit
        ++result.exits_seen;
        std::int32_t depth = event.depth;
        if (!event.depth_valid) {
            depth = state.stack.empty()
                        ? options_.root_depth
                        : state.stack.back().record.depth;
        }
        if (depth < options_.root_depth) {
            add_issue(GraphIssueCode::InvalidDepth, event.tid,
                      event.timestamp_ns, event.cpu_id, event.page_seq,
                      "exit depth is below the configured root depth");
            UnmatchedExit unmatched;
            unmatched.tid = event.tid;
            unmatched.depth = depth;
            unmatched.ip = event.ip;
            unmatched.timestamp_ns = event.timestamp_ns;
            unmatched.cpu_id = event.cpu_id;
            unmatched.page_seq = event.page_seq;
            unmatched.reason = GraphIssueCode::InvalidDepth;
            result.unmatched_exits.push_back(std::move(unmatched));
            continue;
        }

        const std::int32_t target_index = depth - options_.root_depth;
        auto unmatched = [&](GraphIssueCode reason, const std::string& message) {
            add_issue(reason, event.tid, event.timestamp_ns, event.cpu_id,
                      event.page_seq, message);
            UnmatchedExit exit;
            exit.tid = event.tid;
            exit.depth = depth;
            exit.ip = event.ip;
            exit.timestamp_ns = event.timestamp_ns;
            exit.cpu_id = event.cpu_id;
            exit.page_seq = event.page_seq;
            exit.reason = reason;
            result.unmatched_exits.push_back(std::move(exit));
        };

        if (state.stack.empty() ||
            static_cast<std::int32_t>(state.stack.size()) <= target_index) {
            unmatched(GraphIssueCode::ExitWithoutMatchingFrame,
                      "exit has no frame at the requested depth");
            continue;
        }

        // Frames above the depth named by the exit are necessarily dangling.
        while (static_cast<std::int32_t>(state.stack.size()) >
               target_index + 1) {
            OpenFrame frame = std::move(state.stack.back());
            state.stack.pop_back();
            TruncationReason reason =
                frame.gap_suspect ? TruncationReason::LostEvents
                                  : TruncationReason::DepthResync;
            finish_frame(frame, event.timestamp_ns, event.cpu_id,
                         event.page_seq, reason, false);
        }

        if (static_cast<std::int32_t>(state.stack.size()) <= target_index) {
            unmatched(GraphIssueCode::ExitAtWrongDepth,
                      "depth calibration removed the exit frame");
            continue;
        }
        OpenFrame& top = state.stack.back();
        if (top.record.depth != depth) {
            // Do not pop an outer frame merely because an exit arrived with a
            // smaller depth; that would manufacture a mismatched outer call.
            unmatched(GraphIssueCode::ExitAtWrongDepth,
                      "top frame depth does not match the exit depth");
            continue;
        }
        if (top.record.ip != event.ip) {
            unmatched(GraphIssueCode::ExitIpMismatch,
                      "exit ip does not match the top frame ip");
            continue;
        }

        if (event.declared_duration_ns != 0 &&
            event.timestamp_ns >= top.record.start_timestamp_ns) {
            const std::uint64_t measured =
                event.timestamp_ns - top.record.start_timestamp_ns;
            const std::uint64_t diff = measured > event.declared_duration_ns
                                           ? measured - event.declared_duration_ns
                                           : event.declared_duration_ns - measured;
            if (diff > event.declared_duration_ns) {
                add_issue(GraphIssueCode::DeclaredDurationMismatch,
                          event.tid, event.timestamp_ns, event.cpu_id,
                          event.page_seq,
                          "declared duration differs materially from timestamps");
            }
        }
        top.record.declared_duration_ns = event.declared_duration_ns;
        OpenFrame completed = std::move(state.stack.back());
        state.stack.pop_back();
        if (event.timestamp_ns < completed.record.start_timestamp_ns) {
            add_issue(GraphIssueCode::NegativeDuration, event.tid,
                      event.timestamp_ns, event.cpu_id, event.page_seq,
                      "exit timestamp is earlier than entry timestamp");
        }
        finish_frame(completed, event.timestamp_ns, event.cpu_id,
                     event.page_seq, TruncationReason::None, true);
    }

    // Close out remaining frames.  Frames touched by a missed-events window
    // are explicitly classified as truncated instead of silently disappearing.
    for (auto& entry : threads) {
        ThreadState& state = entry.second;
        for (OpenFrame& frame : state.stack) {
            if (frame.gap_suspect && options_.truncate_gap_suspect_at_end) {
                finish_frame(frame, empty_timestamp, kUnspecified, 0,
                             TruncationReason::LostEventsAtEndOfTrace, false);
            } else {
                FrameRecord record = std::move(frame.record);
                record.completed = false;
                record.truncation_reason = TruncationReason::None;
                result.open_frames.push_back(std::move(record));
            }
        }
        state.stack.clear();
    }

    return result;
}

PageBuilder::PageBuilder(std::uint32_t cpu_id,
                         std::uint64_t page_seq,
                         std::uint64_t base_timestamp_ns)
    : cpu_id_(cpu_id),
      page_seq_(page_seq),
      base_timestamp_ns_(base_timestamp_ns),
      current_timestamp_ns_(base_timestamp_ns) {}

void PageBuilder::set_missed_events(std::uint32_t missed_events) {
    missed_events_ = missed_events;
}

bool PageBuilder::add_function_entry(std::uint64_t timestamp_ns,
                                     std::int32_t tid,
                                     std::int32_t depth,
                                     std::uint64_t ip,
                                     std::uint64_t parent_ip) {
    return append_graph_record(timestamp_ns, TraceEventKind::FunctionEntry, tid,
                               depth, ip, parent_ip, 0);
}

bool PageBuilder::add_function_exit(std::uint64_t timestamp_ns,
                                    std::int32_t tid,
                                    std::int32_t depth,
                                    std::uint64_t ip,
                                    std::uint64_t declared_duration_ns) {
    return append_graph_record(timestamp_ns, TraceEventKind::FunctionExit, tid,
                               depth, ip, 0, declared_duration_ns);
}

bool PageBuilder::prepare_timestamp(std::uint64_t timestamp_ns) {
    if (timestamp_ns < current_timestamp_ns_) {
        return false;
    }
    const std::uint64_t delta = timestamp_ns - current_timestamp_ns_;
    if (delta > kMask59) {
        return false;
    }
    if (delta > kDeltaMask27) {
        const std::uint64_t encoded = delta;
        if (!emit_time_record(kRingTypeTimeExtend, encoded)) {
            return false;
        }
        current_timestamp_ns_ = timestamp_ns;
    }
    return true;
}

bool PageBuilder::append_graph_record(std::uint64_t timestamp_ns,
                                      TraceEventKind kind,
                                      std::int32_t tid,
                                      std::int32_t depth,
                                      std::uint64_t ip,
                                      std::uint64_t parent_ip,
                                      std::uint64_t declared_duration_ns) {
    if (!prepare_timestamp(timestamp_ns)) {
        return false;
    }

    const std::uint64_t delta = timestamp_ns - current_timestamp_ns_;
    if (delta > kDeltaMask27) {
        return false;
    }

    std::vector<std::uint8_t> payload(kGraphPayloadSize, 0);
    store_u32(payload.data(), kGraphPayloadMagic);
    store_u16(payload.data() + 4,
              static_cast<std::uint16_t>(kind == TraceEventKind::FunctionEntry
                                             ? kGraphEntry
                                             : kGraphExit));
    store_u16(payload.data() + 6, kGraphPayloadSize);
    store_i32(payload.data() + 8, tid);
    store_i32(payload.data() + 12, depth);
    store_u32(payload.data() + 16, 0);
    store_u64(payload.data() + 24, ip);
    store_u64(payload.data() + 32, parent_ip);
    store_u64(payload.data() + 40, declared_duration_ns);

    if (!emit_data_record(static_cast<std::uint32_t>(delta), payload)) {
        return false;
    }
    current_timestamp_ns_ = timestamp_ns;
    return true;
}

bool PageBuilder::emit_data_record(std::uint32_t delta,
                                   const std::vector<std::uint8_t>& payload) {
    if ((payload.size() & 3U) != 0) {
        return false;
    }
    const std::size_t begin = records_.size();
    records_.resize(records_.size() + 8 + payload.size());
    store_u32(records_.data() + begin, pack_ring_word(0, delta));
    store_u32(records_.data() + begin + 4,
              static_cast<std::uint32_t>(payload.size()));
    std::copy(payload.begin(), payload.end(),
              records_.begin() + static_cast<std::ptrdiff_t>(begin + 8));
    return true;
}

bool PageBuilder::emit_time_record(std::uint8_t type_len, std::uint64_t value) {
    if (value > kMask59) {
        return false;
    }
    const std::size_t begin = records_.size();
    records_.resize(records_.size() + 8);
    store_u32(records_.data() + begin,
              pack_ring_word(type_len, static_cast<std::uint32_t>(
                                           value & kDeltaMask27)));
    store_u32(records_.data() + begin + 4,
              static_cast<std::uint32_t>(value >> 27));
    return true;
}

bool PageBuilder::add_time_extend(std::uint64_t delta_ns) {
    if (delta_ns > kMask59) {
        return false;
    }
    std::uint64_t next = 0;
    if (!checked_add(current_timestamp_ns_, delta_ns, next)) {
        return false;
    }
    if (!emit_time_record(kRingTypeTimeExtend, delta_ns)) {
        return false;
    }
    current_timestamp_ns_ = next;
    return true;
}

bool PageBuilder::add_time_sync(std::uint64_t absolute_timestamp_ns) {
    if (absolute_timestamp_ns > kMask59) {
        return false;
    }
    if (!emit_time_record(kRingTypeTimeStamp, absolute_timestamp_ns)) {
        return false;
    }
    current_timestamp_ns_ = absolute_timestamp_ns;
    return true;
}

void PageBuilder::append_raw_record(const std::vector<std::uint8_t>& record) {
    records_.insert(records_.end(), record.begin(), record.end());
}

std::vector<std::uint8_t> PageBuilder::build(std::size_t page_capacity) const {
    const std::size_t required = kPortablePageHeaderSize + records_.size();
    const std::size_t capacity = std::max(required, page_capacity);
    std::vector<std::uint8_t> page(capacity, 0);
    store_u32(page.data(), kPortablePageMagic);
    store_u16(page.data() + 4, kPortablePageVersion);
    store_u16(page.data() + 6, kPortablePageHeaderSize);
    store_u64(page.data() + 8, page_seq_);
    store_u64(page.data() + 16, base_timestamp_ns_);
    store_u32(page.data() + 24,
              static_cast<std::uint32_t>(records_.size()));
    store_u32(page.data() + 28, missed_events_);
    store_u32(page.data() + 32, cpu_id_);
    store_u32(page.data() + 36, 0);
    std::copy(records_.begin(), records_.end(),
              page.begin() +
                  static_cast<std::ptrdiff_t>(kPortablePageHeaderSize));
    return page;
}

} // namespace ftrace_merge

#include "ebml_guard/ebml_guard.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace ebmlguard {
namespace {

constexpr std::uint32_t kEbmlHeader = 0x1A45DFA3u;
constexpr std::uint32_t kEbmlVersion = 0x4286u;
constexpr std::uint32_t kEbmlReadVersion = 0x42F7u;
constexpr std::uint32_t kEbmlMaxIdLength = 0x42F2u;
constexpr std::uint32_t kEbmlMaxSizeLength = 0x42F3u;
constexpr std::uint32_t kDocType = 0x4282u;
constexpr std::uint32_t kDocTypeVersion = 0x4287u;
constexpr std::uint32_t kDocTypeReadVersion = 0x4285u;
constexpr std::uint32_t kDocTypeExtension = 0x4281u;

constexpr std::uint32_t kSegment = 0x18538067u;
constexpr std::uint32_t kSeekHead = 0x114D9B74u;
constexpr std::uint32_t kSeek = 0x4DBBu;
constexpr std::uint32_t kSeekId = 0x53ABu;
constexpr std::uint32_t kSeekPosition = 0x53ACu;

constexpr std::uint32_t kInfo = 0x1549A966u;
constexpr std::uint32_t kTracks = 0x1654AE6Bu;
constexpr std::uint32_t kTrackEntry = 0xAEu;
constexpr std::uint32_t kTrackOperation = 0xE2u;
constexpr std::uint32_t kTrackCombinePlanes = 0xE3u;
constexpr std::uint32_t kTrackPlane = 0xE4u;
constexpr std::uint32_t kTrackJoinBlocks = 0xE9u;
constexpr std::uint32_t kContentEncodings = 0x6D80u;
constexpr std::uint32_t kContentEncoding = 0x5031u;
constexpr std::uint32_t kContentCompression = 0x5035u;
constexpr std::uint32_t kContentEncryption = 0x5036u;

constexpr std::uint32_t kCluster = 0x1F43B675u;
constexpr std::uint32_t kClusterTimecode = 0xE7u;
constexpr std::uint32_t kSimpleBlock = 0xA3u;
constexpr std::uint32_t kBlockGroup = 0xA0u;
constexpr std::uint32_t kBlock = 0xA1u;
constexpr std::uint32_t kBlockVirtual = 0xA2u;
constexpr std::uint32_t kBlockAdditions = 0x75A1u;
constexpr std::uint32_t kBlockMore = 0xA6u;
constexpr std::uint32_t kBlockAddId = 0xEEu;
constexpr std::uint32_t kBlockAdditional = 0xA5u;
constexpr std::uint32_t kBlockDuration = 0x9Bu;
constexpr std::uint32_t kReferenceBlock = 0xFBu;
constexpr std::uint32_t kReferenceVirtual = 0xFDu;
constexpr std::uint32_t kCodecState = 0xA4u;
constexpr std::uint32_t kEncryptedBlock = 0xAFu;

constexpr std::uint32_t kCues = 0x1C53BB6Bu;
constexpr std::uint32_t kCuePoint = 0xBBu;
constexpr std::uint32_t kCueTime = 0xB3u;
constexpr std::uint32_t kCueTrack = 0xB7u;
constexpr std::uint32_t kCueClusterPosition = 0xF7u;
constexpr std::uint32_t kCueBlockNumber = 0x537Fu;
constexpr std::uint32_t kCueCodecState = 0xEAu;
constexpr std::uint32_t kCueReference = 0xDBu;
constexpr std::uint32_t kCueRefTime = 0x96u;
constexpr std::uint32_t kCueRefCluster = 0x97u;
constexpr std::uint32_t kCueRefNumber = 0x535Fu;
constexpr std::uint32_t kCueRefCodecState = 0x42EAu;

constexpr std::uint32_t kAttachments = 0x1941A469u;
constexpr std::uint32_t kAttachedFile = 0x61A7u;
constexpr std::uint32_t kFileDescription = 0x467Eu;
constexpr std::uint32_t kFileName = 0x466Eu;
constexpr std::uint32_t kFileMediaType = 0x4660u;
constexpr std::uint32_t kFileData = 0x465Cu;
constexpr std::uint32_t kFileUid = 0x46AEu;

constexpr std::uint32_t kChapters = 0x1043A770u;
constexpr std::uint32_t kEditionEntry = 0x45B9u;
constexpr std::uint32_t kChapterAtom = 0x45B1u;
constexpr std::uint32_t kChapterDisplay = 0x80u;
constexpr std::uint32_t kChapterProcess = 0x6944u;
constexpr std::uint32_t kChapterProcessCommand = 0x6911u;

constexpr std::uint32_t kTags = 0x1254C367u;
constexpr std::uint32_t kTag = 0x7373u;
constexpr std::uint32_t kTargets = 0x63C0u;
constexpr std::uint32_t kSimpleTag = 0x67C8u;

constexpr std::uint32_t kVoid = 0xECu;
constexpr std::uint32_t kCrc32 = 0xBFu;

constexpr std::uint32_t kHardMaxDepth = 1024;
constexpr std::uint32_t kHardMaxSeekHeads = 16;
constexpr std::uint64_t kMaxDocTypeBytes = 64;

struct Header {
    std::uint64_t offset = 0;
    std::uint32_t id = 0;
    std::array<std::uint8_t, 8> id_bytes{};
    std::uint8_t id_len = 0;
    std::uint8_t size_len = 0;
    std::uint64_t header_end = 0;
    std::uint64_t end = 0;
    std::uint64_t size = 0;
    bool unknown = false;
};

struct Frame {
    std::uint64_t end = 0;
    std::uint64_t header_offset = 0;
    std::uint32_t id = 0;
    std::uint32_t depth = 0;
    bool unknown = false;
};

struct SeekHeadRange {
    std::uint64_t header_offset = 0;
    std::uint64_t data_offset = 0;
    std::uint64_t end = 0;
};

struct SegmentState {
    bool seen = false;
    std::uint64_t header_offset = 0;
    std::uint64_t data_offset = 0;
    std::uint64_t hard_end = 0;
};

struct IssueLocation {
    ErrorCode code = ErrorCode::Ok;
    std::uint64_t offset = 0;
    std::uint32_t depth = 0;
};

struct IdInfo {
    bool master;
    bool unknown_allowed;
    bool segment_top;
};

constexpr std::uint8_t vint_width(std::uint8_t first) noexcept {
    if (first & 0x80u) return 1;
    if (first & 0x40u) return 2;
    if (first & 0x20u) return 3;
    if (first & 0x10u) return 4;
    if (first & 0x08u) return 5;
    if (first & 0x04u) return 6;
    if (first & 0x02u) return 7;
    if (first & 0x01u) return 8;
    return 0;
}

constexpr IdInfo one_byte_id_info(std::uint32_t id) noexcept {
    switch (id) {
    case kTrackEntry:
    case kTrackOperation:
    case kTrackCombinePlanes:
    case kTrackPlane:
    case kTrackJoinBlocks:
    case kBlockGroup:
    case kBlockMore:
    case kCuePoint:
    case kCueReference:
    case kChapterDisplay:
        return {true, false, false};
    default:
        return {false, false, false};
    }
}

constexpr IdInfo multi_byte_id_info(std::uint32_t id) noexcept {
    switch (id) {
    case kEbmlHeader:
    case kDocTypeExtension:
    case kContentEncodings:
    case kContentEncoding:
    case kContentCompression:
    case kContentEncryption:
    case kBlockAdditions:
    case kAttachedFile:
    case kEditionEntry:
    case kChapterAtom:
    case kChapterProcess:
    case kChapterProcessCommand:
    case kTag:
    case kTargets:
    case kSimpleTag:
        return {true, false, false};

    case kSegment:
        return {true, true, true};
    case kCluster:
        return {true, true, true};
    case kSeekHead:
    case kInfo:
    case kTracks:
    case kCues:
    case kAttachments:
    case kChapters:
    case kTags:
        return {true, false, true};
    case kSeek:
        return {true, false, false};

    case kEbmlVersion:
    case kEbmlReadVersion:
    case kEbmlMaxIdLength:
    case kEbmlMaxSizeLength:
    case kDocType:
    case kDocTypeVersion:
    case kDocTypeReadVersion:
    case kSeekId:
    case kSeekPosition:
    case kClusterTimecode:
    case kSimpleBlock:
    case kBlock:
    case kBlockVirtual:
    case kBlockAddId:
    case kBlockAdditional:
    case kBlockDuration:
    case kReferenceBlock:
    case kReferenceVirtual:
    case kCodecState:
    case kEncryptedBlock:
    case kCueTime:
    case kCueTrack:
    case kCueClusterPosition:
    case kCueBlockNumber:
    case kCueCodecState:
    case kCueRefTime:
    case kCueRefCluster:
    case kCueRefNumber:
    case kCueRefCodecState:
    case kFileDescription:
    case kFileName:
    case kFileMediaType:
    case kFileData:
    case kFileUid:
        return {false, false, false};

    default:
        return {false, false, false};
    }
}

constexpr IdInfo id_info(std::uint32_t id) noexcept {
    if (id <= 0xFFu) {
        return one_byte_id_info(id);
    }
    return multi_byte_id_info(id);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline)) inline
#else
inline
#endif
ErrorCode parse_header(const std::uint8_t* base,
                       std::uint64_t input_size,
                       std::uint64_t offset,
                       std::uint64_t scope_end,
                       std::uint8_t max_id_bytes,
                       std::uint8_t max_size_bytes,
                       Header& header,
                       std::uint64_t* failure_offset = nullptr) noexcept {
    auto fail = [&](ErrorCode code, std::uint64_t error_offset) noexcept {
        if (failure_offset != nullptr) {
            *failure_offset = error_offset;
        }
        return code;
    };

    header.offset = offset;

    if (offset >= scope_end || scope_end > input_size) {
        return fail(ErrorCode::TruncatedVint, offset);
    }

    const std::uint64_t available = scope_end - offset;
    const std::uint8_t id_first = base[static_cast<std::size_t>(offset)];
    const std::uint8_t id_len = vint_width(id_first);
    if (id_len == 0) {
        return fail(ErrorCode::InvalidVintZero, offset);
    }
    if (id_len > max_id_bytes) {
        return fail(ErrorCode::VintTooLong, offset);
    }
    if (available < id_len) {
        return fail(ErrorCode::TruncatedVint, offset);
    }

    std::uint32_t id = 0;
    for (unsigned i = 0; i < id_len; ++i) {
        const std::uint8_t byte =
            base[static_cast<std::size_t>(offset + i)];
        header.id_bytes[i] = byte;
        id = static_cast<std::uint32_t>((id << 8) | byte);
    }
    header.id = id;
    header.id_len = id_len;

    const std::uint64_t size_offset = offset + id_len;
    if (size_offset >= scope_end) {
        return fail(ErrorCode::TruncatedVint, size_offset);
    }

    const std::uint8_t size_first =
        base[static_cast<std::size_t>(size_offset)];
    const std::uint8_t size_len = vint_width(size_first);
    if (size_len == 0) {
        return fail(ErrorCode::InvalidVintZero, size_offset);
    }
    if (size_len > max_size_bytes) {
        return fail(ErrorCode::VintTooLong, size_offset);
    }
    if (available < static_cast<std::uint64_t>(id_len) + size_len) {
        return fail(ErrorCode::TruncatedVint, size_offset);
    }

    std::uint64_t encoded_size = 0;
    for (std::uint8_t i = 0; i < size_len; ++i) {
        const std::uint8_t byte =
            base[static_cast<std::size_t>(size_offset + i)];
        encoded_size = (encoded_size << 8) | byte;
    }

    const unsigned data_bits = 7u * size_len;
    const std::uint64_t data_mask = (1ULL << data_bits) - 1ULL;
    header.size_len = size_len;
    header.header_end = size_offset + size_len;
    header.size = encoded_size & data_mask;
    header.unknown = header.size == data_mask;

    if (header.unknown) {
        header.end = scope_end;
        return ErrorCode::Ok;
    }

    if (header.size > scope_end - header.header_end) {
        return fail(ErrorCode::ElementBeyondScope, size_offset);
    }
    header.end = header.header_end + header.size;
    return ErrorCode::Ok;
}

std::uint64_t decode_big_endian(const std::uint8_t* pointer,
                                std::uint64_t size) noexcept {
    std::uint64_t value = 0;
    const std::uint64_t count = std::min<std::uint64_t>(size, 8);
    for (std::uint64_t i = 0; i < count; ++i) {
        value = (value << 8) | pointer[i];
    }
    return value;
}

bool closes_unknown_scope(std::uint32_t parent_id,
                          const IdInfo& next_info) noexcept {
    if (parent_id == kCluster) {
        return next_info.segment_top;
    }
    if (parent_id == kSegment) {
        return false;
    }
    return false;
}

IssueLocation audit_seek_heads(const std::uint8_t* data,
                               std::uint64_t input_size,
                               const SegmentState& segment,
                               const std::vector<SeekHeadRange>& heads,
                               Stats& stats) {
    std::vector<std::vector<std::uint32_t>> edges(heads.size());

    for (std::size_t head_index = 0; head_index < heads.size(); ++head_index) {
        const SeekHeadRange& head = heads[head_index];
        std::uint64_t cursor = head.data_offset;

        while (cursor < head.end) {
            Header seek;
            std::uint64_t seek_error_offset = cursor;
            ErrorCode code = parse_header(data, input_size, cursor, head.end,
                                          4, 8, seek, &seek_error_offset);
            if (code != ErrorCode::Ok) {
                return {code, seek_error_offset, 2};
            }
            if (seek.id != kSeek || seek.unknown) {
                return {ErrorCode::UnexpectedElement, cursor, 2};
            }

            bool has_seek_id = false;
            bool has_seek_position = false;
            std::array<std::uint8_t, 4> seek_id_bytes{};
            std::uint8_t seek_id_len = 0;
            std::uint64_t seek_position = 0;
            std::uint64_t child_cursor = seek.header_end;

            while (child_cursor < seek.end) {
                Header child;
                std::uint64_t child_error_offset = child_cursor;
                code = parse_header(data, input_size, child_cursor, seek.end,
                                    4, 8, child, &child_error_offset);
                if (code != ErrorCode::Ok) {
                    return {code, child_error_offset, 3};
                }
                if (child.unknown) {
                    return {ErrorCode::UnknownSizeNotAllowed, child_cursor, 3};
                }

                if (child.id == kSeekId) {
                    if (child.size < 1 || child.size > 4) {
                        return {ErrorCode::SeekInvalidId, child.header_end, 3};
                    }
                    seek_id_len = static_cast<std::uint8_t>(child.size);
                    std::memcpy(seek_id_bytes.data(),
                                data + child.header_end, seek_id_len);
                    if (vint_width(seek_id_bytes[0]) != seek_id_len) {
                        return {ErrorCode::SeekInvalidId, child.header_end, 3};
                    }
                    has_seek_id = true;
                } else if (child.id == kSeekPosition) {
                    if (child.size > 8) {
                        return {ErrorCode::SeekInvalidPosition,
                                child.header_end, 3};
                    }
                    seek_position =
                        decode_big_endian(data + child.header_end, child.size);
                    has_seek_position = true;
                } else {
                    return {ErrorCode::UnexpectedElement,
                            child_cursor, 3};
                }

                child_cursor = child.end;
            }

            if (!has_seek_id || !has_seek_position) {
                return {ErrorCode::SeekMissingField, seek.offset, 2};
            }
            ++stats.seek_entries;

            const std::uint64_t segment_capacity =
                segment.hard_end - segment.data_offset;
            if (seek_position > segment_capacity) {
                return {ErrorCode::SeekPositionOutOfRange,
                        seek.offset, 2};
            }

            const std::uint64_t target_offset =
                segment.data_offset + seek_position;
            Header target;
            std::uint64_t target_error_offset = target_offset;
            code = parse_header(data, input_size, target_offset,
                                 segment.hard_end, 4, 8, target,
                                 &target_error_offset);
            if (code != ErrorCode::Ok) {
                return {code, target_error_offset, 1};
            }

            if (target.id_len != seek_id_len ||
                std::memcmp(target.id_bytes.data(), seek_id_bytes.data(),
                            seek_id_len) != 0) {
                return {ErrorCode::SeekIdMismatch, seek.offset, 2};
            }

            const IdInfo target_info = id_info(target.id);
            if (!target_info.segment_top) {
                return {ErrorCode::SeekTargetInvalid, target_offset, 1};
            }

            if (target.id == kSeekHead) {
                std::uint32_t target_head = 0;
                bool found = false;
                for (std::uint32_t candidate = 0;
                     candidate < heads.size(); ++candidate) {
                    if (heads[candidate].header_offset == target_offset) {
                        target_head = candidate;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    return {ErrorCode::SeekTargetInvalid, target_offset, 1};
                }
                edges[head_index].push_back(target_head);
            }

            cursor = seek.end;
        }
    }

    const std::size_t node_count = edges.size();
    std::vector<std::uint8_t> color(node_count, 0);
    for (std::uint32_t start = 0; start < node_count; ++start) {
        if (color[start] != 0) {
            continue;
        }
        std::vector<std::pair<std::uint32_t, std::size_t>> dfs;
        color[start] = 1;
        dfs.emplace_back(start, 0);

        while (!dfs.empty()) {
            const std::uint32_t node = dfs.back().first;
            std::size_t edge_index = dfs.back().second;

            if (edge_index < edges[node].size()) {
                const std::uint32_t next = edges[node][edge_index];
                dfs.back().second++;
                if (color[next] == 0) {
                    color[next] = 1;
                    dfs.emplace_back(next, 0);
                } else if (color[next] == 1) {
                    return {ErrorCode::SeekCycle,
                            heads[node].header_offset, 1};
                }
            } else {
                color[node] = 2;
                dfs.pop_back();
            }
        }
    }

    return {ErrorCode::Ok, 0, 0};
}

Report run_validation(const std::uint8_t* data,
                      std::size_t size,
                      const Limits& requested_limits) {
    Report report;
    report.stats.input_bytes = size;

    if (data == nullptr || size == 0) {
        report.code = ErrorCode::InputEmpty;
        report.message = error_message(report.code);
        return report;
    }

    Limits limits = requested_limits;
    limits.max_id_vint_bytes = std::clamp<std::uint32_t>(
        limits.max_id_vint_bytes, 1, 4);
    limits.max_size_vint_bytes = std::clamp<std::uint32_t>(
        limits.max_size_vint_bytes, 1, 8);
    limits.max_depth = std::clamp<std::uint32_t>(
        limits.max_depth, 1, kHardMaxDepth);
    limits.max_seek_heads = std::clamp<std::uint32_t>(
        limits.max_seek_heads, 1, kHardMaxSeekHeads);

    std::vector<Frame> stack;
    stack.reserve(limits.max_depth + 1);
    stack.push_back(Frame{static_cast<std::uint64_t>(size), 0, 0, 0, false});

    std::vector<SeekHeadRange> seek_heads;
    seek_heads.reserve(limits.max_seek_heads);

    SegmentState segment;
    std::string doc_type;
    std::uint64_t doc_type_offset = 0;
    bool doc_type_seen = false;
    std::uint64_t ebml_header_offset = 0;
    std::uint32_t ebml_count = 0;
    std::uint8_t active_max_id =
        static_cast<std::uint8_t>(limits.max_id_vint_bytes);
    std::uint8_t active_max_size =
        static_cast<std::uint8_t>(limits.max_size_vint_bytes);
    std::uint64_t cursor = 0;

    auto fail = [&](ErrorCode code, std::uint64_t offset,
                    std::uint32_t depth) -> Report {
        report.valid = false;
        report.code = code;
        report.offset = offset;
        report.depth = depth;
        report.message = error_message(code);
        return report;
    };

    while (!stack.empty()) {
        Frame& current = stack.back();
        if (cursor >= current.end) {
            stack.pop_back();
            continue;
        }

        if (cursor + 2 <= current.end) {
            const std::uint8_t fast_id_first = data[static_cast<std::size_t>(cursor)];
            const std::uint8_t fast_size_first =
                data[static_cast<std::size_t>(cursor + 1)];

            if ((fast_id_first & 0x80u) != 0 &&
                (fast_size_first & 0x80u) != 0 &&
                fast_size_first != 0xFFu &&
                !one_byte_id_info(fast_id_first).master) {
                const std::uint32_t fast_depth = current.depth + 1;
                if (fast_depth > limits.max_depth) {
                    return fail(ErrorCode::DepthLimitExceeded, cursor,
                                fast_depth);
                }

                if (limits.profile == Profile::MatroskaSkeleton) {
                    if (report.stats.element_headers == 0 ||
                        fast_id_first == 0xFFu) {
                        return fail(ErrorCode::InvalidEbmlHeader, cursor,
                                    fast_depth);
                    }
                    if (current.id == 0) {
                        return fail(ErrorCode::UnexpectedElement, cursor,
                                    fast_depth);
                    }
                }

                const std::uint64_t fast_header_end = cursor + 2;
                const std::uint64_t fast_payload_size =
                    fast_size_first & 0x7Fu;
                if (fast_payload_size >
                    current.end - fast_header_end) {
                    return fail(ErrorCode::ElementBeyondScope, cursor + 1,
                                fast_depth);
                }

                ++report.stats.element_headers;
                report.stats.max_depth =
                    std::max(report.stats.max_depth,
                             static_cast<std::uint64_t>(fast_depth));
                cursor = fast_header_end + fast_payload_size;
                continue;
            }
        }

        Header header;
        std::uint64_t header_error_offset = cursor;
        ErrorCode code = parse_header(data, size, cursor, current.end,
                                      active_max_id, active_max_size, header,
                                      &header_error_offset);
        if (code != ErrorCode::Ok) {
            return fail(code, header_error_offset, current.depth);
        }

        const IdInfo info = id_info(header.id);
        if (current.unknown && closes_unknown_scope(current.id, info)) {
            stack.pop_back();
            continue;
        }

        const std::uint32_t child_depth = current.depth + 1;
        if (child_depth > limits.max_depth) {
            return fail(ErrorCode::DepthLimitExceeded, cursor, child_depth);
        }

        ++report.stats.element_headers;
        report.stats.max_depth =
            std::max(report.stats.max_depth, static_cast<std::uint64_t>(child_depth));

        if (limits.profile == Profile::MatroskaSkeleton) {
            if (report.stats.element_headers == 1 &&
                header.id != kEbmlHeader) {
                return fail(ErrorCode::InvalidEbmlHeader, cursor, child_depth);
            }

            if (header.id == kEbmlHeader) {
                ++ebml_count;
                ebml_header_offset = cursor;
                if (ebml_count > 1) {
                    return fail(ErrorCode::InvalidEbmlHeader, cursor, child_depth);
                }
            }

            if (current.id == 0 && header.id != kEbmlHeader &&
                header.id != kSegment) {
                return fail(ErrorCode::UnexpectedElement, cursor, child_depth);
            }

            if (header.id == kSegment) {
                if (segment.seen) {
                    return fail(ErrorCode::MultipleSegment, cursor, child_depth);
                }
                segment.seen = true;
                segment.header_offset = cursor;
                segment.data_offset = header.header_end;
                segment.hard_end =
                    header.unknown ? static_cast<std::uint64_t>(size)
                                   : header.end;
            }

            if (header.id == kSeekHead && current.id != kSegment) {
                return fail(ErrorCode::UnexpectedElement, cursor, child_depth);
            }

            if (header.id == kSeekHead) {
                if (seek_heads.size() >= limits.max_seek_heads) {
                    return fail(ErrorCode::TooManySeekHeads, cursor,
                                child_depth);
                }
                seek_heads.push_back(
                    {cursor, header.header_end, header.end});
                ++report.stats.seek_heads;
            }
        }

        if (header.unknown) {
            if (limits.profile == Profile::MatroskaSkeleton &&
                !info.unknown_allowed) {
                return fail(ErrorCode::UnknownSizeNotAllowed, cursor,
                            child_depth);
            }
            if (limits.profile == Profile::GenericEbml && !info.master) {
                return fail(ErrorCode::UnknownSizeNotAllowed, cursor,
                            child_depth);
            }

            Frame opened;
            opened.end = current.end;
            opened.header_offset = cursor;
            opened.id = header.id;
            opened.depth = child_depth;
            opened.unknown = true;
            stack.push_back(opened);
            cursor = header.header_end;
            ++report.stats.master_elements;
            continue;
        }

        if (info.master) {
            Frame opened;
            opened.end = header.end;
            opened.header_offset = cursor;
            opened.id = header.id;
            opened.depth = child_depth;
            opened.unknown = false;
            stack.push_back(opened);
            cursor = header.header_end;
            ++report.stats.master_elements;
            continue;
        }

        if (limits.profile == Profile::MatroskaSkeleton &&
            current.id == kEbmlHeader) {
            const std::uint8_t* payload = data + header.header_end;
            if (header.id == kDocType) {
                const std::uint64_t copied =
                    std::min(header.size, kMaxDocTypeBytes);
                doc_type.assign(reinterpret_cast<const char*>(payload),
                                static_cast<std::size_t>(copied));
                doc_type_offset = cursor;
                doc_type_seen = true;
            } else if (header.id == kEbmlMaxIdLength &&
                       header.size >= 1 && header.size <= 8) {
                const std::uint64_t value =
                    decode_big_endian(payload, header.size);
                if (value >= 1 && value <= 4) {
                    active_max_id = static_cast<std::uint8_t>(value);
                }
            } else if (header.id == kEbmlMaxSizeLength &&
                       header.size >= 1 && header.size <= 8) {
                const std::uint64_t value =
                    decode_big_endian(payload, header.size);
                if (value >= 1 && value <= 8) {
                    active_max_size = static_cast<std::uint8_t>(value);
                }
            }
        }

        cursor = header.end;
    }

    if (limits.profile == Profile::MatroskaSkeleton) {
        if (ebml_count == 0) {
            return fail(ErrorCode::InvalidEbmlHeader, 0, 0);
        }
        if (!doc_type_seen) {
            return fail(ErrorCode::MissingDocType, ebml_header_offset, 1);
        }

        bool doc_type_accepted = false;
        for (const std::string& accepted : limits.accepted_doc_types) {
            if (doc_type == accepted) {
                doc_type_accepted = true;
                break;
            }
        }
        if (!doc_type_accepted) {
            return fail(ErrorCode::UnsupportedDocType, doc_type_offset, 1);
        }
        if (!segment.seen) {
            return fail(ErrorCode::MissingSegment,
                        static_cast<std::uint64_t>(size), 1);
        }

        IssueLocation seek_issue = audit_seek_heads(
            data, size, segment, seek_heads, report.stats);
        if (seek_issue.code != ErrorCode::Ok) {
            return fail(seek_issue.code, seek_issue.offset,
                        seek_issue.depth);
        }
    }

    report.valid = true;
    report.code = ErrorCode::Ok;
    report.offset = 0;
    report.depth = 0;
    report.message.clear();
    return report;
}

} // namespace

const char* error_message(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::Ok: return "ok";
    case ErrorCode::InputEmpty: return "empty input";
    case ErrorCode::InvalidVintZero: return "invalid VINT: leading zero byte has no marker";
    case ErrorCode::TruncatedVint: return "truncated VINT or element header";
    case ErrorCode::VintTooLong: return "VINT length exceeds configured limit";
    case ErrorCode::InvalidElementId: return "invalid EBML element ID";
    case ErrorCode::SizeOverflow: return "element size overflow";
    case ErrorCode::ElementBeyondScope: return "element extends beyond its enclosing scope";
    case ErrorCode::TruncatedElement: return "element payload is truncated";
    case ErrorCode::DepthLimitExceeded: return "container nesting depth exceeds safety limit";
    case ErrorCode::UnknownSizeNotAllowed: return "unknown-size element is not allowed by the skeleton policy";
    case ErrorCode::InvalidEbmlHeader: return "document must start with EBML header 0x1A45DFA3";
    case ErrorCode::MissingDocType: return "EBML header lacks DocType";
    case ErrorCode::UnsupportedDocType: return "DocType is not accepted by this gateway";
    case ErrorCode::MissingSegment: return "Matroska Segment is missing";
    case ErrorCode::MultipleSegment: return "more than one Matroska Segment";
    case ErrorCode::TooManySeekHeads: return "too many SeekHead elements";
    case ErrorCode::UnexpectedElement: return "element is not valid in this skeleton context";
    case ErrorCode::SeekMissingField: return "Seek entry lacks SeekID or SeekPosition";
    case ErrorCode::SeekInvalidId: return "SeekID is not a valid EBML element ID";
    case ErrorCode::SeekInvalidPosition: return "SeekPosition is not a valid unsigned integer";
    case ErrorCode::SeekPositionOutOfRange: return "SeekPosition lies outside Segment data";
    case ErrorCode::SeekTargetInvalid: return "Seek target is not a bounded top-level Matroska element";
    case ErrorCode::SeekIdMismatch: return "SeekID does not match the target element ID";
    case ErrorCode::SeekCycle: return "SeekHead references form a cycle";
    case ErrorCode::InternalLimit: return "internal safety limit reached";
    }
    return "unknown error";
}

ErrorCode decode_vint(std::span<const std::uint8_t> data,
                      std::uint64_t offset,
                      std::uint8_t max_width,
                      VintDecode& result) noexcept {
    result = VintDecode{};
    if (offset >= static_cast<std::uint64_t>(data.size())) {
        return ErrorCode::TruncatedVint;
    }

    const std::uint8_t first = data[static_cast<std::size_t>(offset)];
    const std::uint8_t width = vint_width(first);
    if (width == 0) {
        return ErrorCode::InvalidVintZero;
    }
    if (width > max_width) {
        return ErrorCode::VintTooLong;
    }
    if (static_cast<std::uint64_t>(data.size()) - offset < width) {
        return ErrorCode::TruncatedVint;
    }

    std::uint64_t encoded = 0;
    for (std::uint8_t i = 0; i < width; ++i) {
        encoded = (encoded << 8) | data[static_cast<std::size_t>(offset + i)];
    }

    const unsigned data_bits = 7u * width;
    const std::uint64_t mask = (1ULL << data_bits) - 1ULL;
    result.width = width;
    result.value = encoded & mask;
    result.unknown = result.value == mask;
    return ErrorCode::Ok;
}

Report validate(std::span<const std::uint8_t> data,
                const Limits& limits) {
    return run_validation(data.data(), data.size(), limits);
}

Report validate(std::span<const std::byte> data,
                const Limits& limits) {
    return run_validation(reinterpret_cast<const std::uint8_t*>(data.data()),
                          data.size(), limits);
}

Report validate(const std::uint8_t* data, std::size_t size,
                const Limits& limits) {
    return run_validation(data, size, limits);
}

Report validate(const std::byte* data, std::size_t size,
                const Limits& limits) {
    return run_validation(reinterpret_cast<const std::uint8_t*>(data), size,
                           limits);
}

} // namespace ebmlguard

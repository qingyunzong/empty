#include "pnfs/layout_state_machine.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace pnfs {

bool Range::valid() const noexcept {
    return length > 0 && offset <= (std::numeric_limits<uint64_t>::max)() - length;
}

uint64_t Range::end() const noexcept {
    return offset + length;
}

bool Range::overlaps(const Range& other) const noexcept {
    return offset < other.end() && other.offset < end();
}

bool Range::contains(const Range& other) const noexcept {
    return offset <= other.offset && other.end() <= end();
}

bool Range::touches(const Range& other) const noexcept {
    return end() == other.offset || other.end() == offset;
}

std::optional<Range> intersectIntervals(const Range& left, const Range& right) {
    if (!left.valid() || !right.valid()) {
        return std::nullopt;
    }
    const uint64_t begin = std::max(left.offset, right.offset);
    const uint64_t finish = std::min(left.end(), right.end());
    if (begin >= finish) {
        return std::nullopt;
    }
    return Range{begin, finish - begin};
}

std::vector<Range> subtractInterval(const Range& source, const Range& removed) {
    const auto intersection = intersectIntervals(source, removed);
    if (!intersection.has_value()) {
        return {source};
    }

    std::vector<Range> pieces;
    if (source.offset < intersection->offset) {
        pieces.push_back(Range{source.offset, intersection->offset - source.offset});
    }
    if (intersection->end() < source.end()) {
        pieces.push_back(Range{intersection->end(), source.end() - intersection->end()});
    }
    return pieces;
}

std::vector<Range> mergeIntervals(std::vector<Range> ranges) {
    ranges.erase(std::remove_if(ranges.begin(), ranges.end(),
                                [](const Range& range) { return !range.valid(); }),
                 ranges.end());
    std::sort(ranges.begin(), ranges.end(), [](const Range& left, const Range& right) {
        if (left.offset != right.offset) {
            return left.offset < right.offset;
        }
        return left.length < right.length;
    });

    std::vector<Range> merged;
    for (const Range& range : ranges) {
        if (merged.empty() || range.offset > merged.back().end()) {
            merged.push_back(range);
            continue;
        }

        const uint64_t finish = std::max(merged.back().end(), range.end());
        merged.back().length = finish - merged.back().offset;
    }
    return merged;
}

bool StateId::operator==(const StateId& rhs) const noexcept {
    return seqid == rhs.seqid && other == rhs.other;
}

bool StateId::operator!=(const StateId& rhs) const noexcept {
    return !(*this == rhs);
}

const char* statusName(NfsStatus status) noexcept {
    switch (status) {
    case NfsStatus::Ok:
        return "NFS4_OK";
    case NfsStatus::InvalidArgument:
        return "NFS4ERR_INVAL";
    case NfsStatus::BadHandle:
        return "NFS4ERR_BADHANDLE";
    case NfsStatus::StaleStateid:
        return "NFS4ERR_STALE_STATEID";
    case NfsStatus::OldStateid:
        return "NFS4ERR_OLD_STATEID";
    case NfsStatus::BadStateid:
        return "NFS4ERR_BAD_STATEID";
    case NfsStatus::BadSequence:
        return "NFS4ERR_BAD_SEQID";
    case NfsStatus::LayoutTryLater:
        return "NFS4ERR_LAYOUTTRYLATER";
    case NfsStatus::LayoutUnavailable:
        return "NFS4ERR_LAYOUTUNAVAILABLE";
    case NfsStatus::NoMatchingLayout:
        return "NFS4ERR_NOMATCHING_LAYOUT";
    case NfsStatus::RecallConflict:
        return "NFS4ERR_RECALLCONFLICT";
    case NfsStatus::SequenceMisordered:
        return "NFS4ERR_SEQ_MISORDERED";
    case NfsStatus::Expired:
        return "NFS4ERR_EXPIRED";
    }
    return "NFS4ERR_SERVERFAULT";
}

const char* recallStateName(RecallState state) noexcept {
    switch (state) {
    case RecallState::Pending:
        return "pending";
    case RecallState::Delivered:
        return "delivered";
    case RecallState::Completed:
        return "completed";
    case RecallState::Reconciled:
        return "reconciled";
    case RecallState::Fenced:
        return "fenced";
    }
    return "unknown";
}

struct ClientLease {
    bool fenced = false;
    uint64_t fenced_at_ms = 0;
    std::string reason;
    uint64_t fence_epoch = 0;
};

struct ClientFileState {
    StateId state_id;
    uint32_t seqid = 0;
    std::array<uint8_t, 12> other{};
    uint64_t next_segment_id = 1;
    bool fenced = false;
    std::vector<LayoutSegment> segments;
};

class PnfsLayoutCoordinator::Impl {
public:
    Config config;
    mutable std::mutex mutex;
    std::map<FileHandle, FileMetadata> files;
    std::map<std::pair<ClientId, FileHandle>, ClientFileState> states;
    std::map<ClientId, ClientLease> leases;
    std::map<TokenId, DataServerToken> tokens;
    std::map<uint64_t, RecallRecord> recalls;
    std::vector<LayoutRecallEvent> callback_queue;
    std::vector<FenceEvent> fence_events;
    std::vector<CommitRecord> commit_records;
    uint64_t next_recall_id = 1;
    uint64_t next_callback_seq = 1;
    uint64_t next_fence_id = 1;
    uint64_t next_commit_id = 1;
    uint64_t next_token_id = 1;
};

namespace {

bool modesConflict(IoMode existing, IoMode requested) noexcept {
    if (existing == IoMode::Any || requested == IoMode::Any) {
        return false;
    }
    return !(existing == IoMode::Read && requested == IoMode::Read);
}

std::array<uint8_t, 12> deriveStateOther(const ClientId& client_id,
                                       const FileHandle& file_handle) {
    auto hash64 = [](const std::string& input, uint64_t seed) {
        uint64_t value = seed;
        for (unsigned char byte : input) {
            value ^= static_cast<uint64_t>(byte);
            value *= 1099511628211ULL;
        }
        return value;
    };

    const uint64_t first =
        hash64(client_id + "\x1f" + file_handle, 1469598103939282059ULL);
    const uint64_t second =
        hash64(file_handle + "\x1f" + client_id, 0x9e3779b97f4a7c15ULL);

    std::array<uint8_t, 12> other{};
    for (int index = 0; index < 8; ++index) {
        other[static_cast<std::size_t>(index)] =
            static_cast<uint8_t>((first >> (8 * index)) & 0xffULL);
    }
    for (int index = 0; index < 4; ++index) {
        other[static_cast<std::size_t>(8 + index)] =
            static_cast<uint8_t>((second >> (8 * index)) & 0xffULL);
    }
    return other;
}

StateId advanceSequence(ClientFileState& state) {
    state.seqid = (state.seqid == std::numeric_limits<uint32_t>::max())
                      ? 1U
                      : state.seqid + 1U;
    state.state_id = StateId{state.seqid, state.other};
    return state.state_id;
}

LayoutRecallEvent recallEventFromRecord(const RecallRecord& record) {
    LayoutRecallEvent event;
    event.event_seq = record.callback_sequence;
    event.recall_id = record.id;
    event.client_id = record.victim_client;
    event.file_handle = record.file_handle;
    event.mode = record.mode;
    event.range = record.range;
    event.state_id = record.state_id;
    event.target_state_id = record.target_state_id;
    event.issued_at_ms = record.issued_at_ms;
    event.deadline_ms = record.deadline_ms;
    event.reason = record.reason;
    event.conflicting_client_id = record.conflicting_client_id;
    return event;
}

uint64_t findActiveRecallForSegment(const class PnfsLayoutCoordinator::Impl& impl,
                                   uint64_t segment_id) {
    for (const auto& entry : impl.recalls) {
        const RecallRecord& record = entry.second;
        if (record.segment_id == segment_id &&
            (record.state == RecallState::Pending ||
             record.state == RecallState::Delivered)) {
            return record.id;
        }
    }
    return 0;
}

uint64_t findActiveRecallForRange(const class PnfsLayoutCoordinator::Impl& impl,
                                 const ClientId& client_id,
                                 const FileHandle& file_handle,
                                 const Range& range) {
    for (const auto& entry : impl.recalls) {
        const RecallRecord& record = entry.second;
        if (record.victim_client != client_id || record.file_handle != file_handle) {
            continue;
        }
        if (record.state != RecallState::Pending &&
            record.state != RecallState::Delivered) {
            continue;
        }
        if (intersectIntervals(record.range, range).has_value()) {
            return record.id;
        }
    }
    return 0;
}

TokenId issueDataServerTokenLocked(class PnfsLayoutCoordinator::Impl& impl,
                            const LayoutSegment& segment,
                            uint64_t now_ms) {
    DataServerToken token;
    token.id = "ds-token-" + std::to_string(impl.next_token_id++);
    token.data_server_id = impl.config.data_server_id;
    token.client_id = segment.client_id;
    token.file_handle = segment.file_handle;
    token.issued_at_ms = now_ms;
    token.valid = true;
    impl.tokens.emplace(token.id, token);
    return token.id;
}

LayoutSegment mergeSegmentPair(const LayoutSegment& left,
                               const LayoutSegment& right) {
    LayoutSegment merged = (left.id >= right.id) ? left : right;
    const uint64_t begin = std::min(left.range.offset, right.range.offset);
    const uint64_t finish = std::max(left.range.end(), right.range.end());
    merged.range = Range{begin, finish - begin};
    merged.return_on_close = left.return_on_close || right.return_on_close;
    merged.created_at_ms = std::max(left.created_at_ms, right.created_at_ms);
    merged.active = true;
    merged.recall_id = 0;
    return merged;
}

void normalizeSameClientState(class PnfsLayoutCoordinator::Impl& impl,
                             ClientFileState& state) {
    bool mode_changed = true;
    while (mode_changed) {
        mode_changed = false;
        std::vector<LayoutSegment> rebuilt;
        rebuilt.reserve(state.segments.size());

        for (const LayoutSegment& segment : state.segments) {
            if (!segment.active || segment.mode != IoMode::Read) {
                rebuilt.push_back(segment);
                continue;
            }

            std::vector<Range> remaining{segment.range};
            for (const LayoutSegment& writer : state.segments) {
                if (!writer.active || writer.mode != IoMode::Rw ||
                    writer.id == segment.id) {
                    continue;
                }

                std::vector<Range> next_ranges;
                next_ranges.reserve(remaining.size() * 2);
                for (const Range& range : remaining) {
                    std::vector<Range> pieces = subtractInterval(range, writer.range);
                    next_ranges.insert(next_ranges.end(), pieces.begin(), pieces.end());
                }
                remaining.swap(next_ranges);
            }

            if (remaining.size() == 1 && remaining.front().offset == segment.range.offset &&
                remaining.front().length == segment.range.length) {
                rebuilt.push_back(segment);
                continue;
            }

            mode_changed = true;
            for (const Range& piece : remaining) {
                LayoutSegment child = segment;
                child.id = state.next_segment_id++;
                child.range = piece;
                child.recall_id = 0;
                rebuilt.push_back(child);
            }
        }

        state.segments.swap(rebuilt);
    }

    bool merged = true;
    while (merged) {
        merged = false;
        std::vector<LayoutSegment> result;
        result.reserve(state.segments.size());
        std::vector<bool> consumed(state.segments.size(), false);

        for (std::size_t index = 0; index < state.segments.size(); ++index) {
            if (consumed[index]) {
                continue;
            }

            LayoutSegment current = state.segments[index];
            for (std::size_t other_index = index + 1;
                 other_index < state.segments.size(); ++other_index) {
                if (consumed[other_index]) {
                    continue;
                }
                const LayoutSegment& other = state.segments[other_index];
                if (!current.active || !other.active || current.mode != other.mode ||
                    current.recall_id != 0 || other.recall_id != 0) {
                    continue;
                }
                if (current.range.overlaps(other.range) ||
                    current.range.touches(other.range)) {
                    current = mergeSegmentPair(current, other);
                    consumed[other_index] = true;
                    merged = true;
                }
            }
            consumed[index] = true;
            result.push_back(current);
        }

        state.segments.swap(result);
    }

    std::sort(state.segments.begin(), state.segments.end(),
              [](const LayoutSegment& left, const LayoutSegment& right) {
                  if (left.range.offset != right.range.offset) {
                      return left.range.offset < right.range.offset;
                  }
                  return left.id < right.id;
              });
    (void)impl;
}

LayoutRecallEvent createRecallLocked(class PnfsLayoutCoordinator::Impl& impl,
                                    ClientFileState& victim_state,
                                    LayoutSegment& segment,
                                    const Range& target_range,
                                    const std::string& reason,
                                    const ClientId& conflicting_client,
                                    uint64_t now_ms) {
    const StateId barrier_state = advanceSequence(victim_state);

    RecallRecord record;
    record.id = impl.next_recall_id++;
    record.callback_sequence = impl.next_callback_seq++;
    record.segment_id = segment.id;
    record.victim_client = segment.client_id;
    record.file_handle = segment.file_handle;
    record.mode = segment.mode;
    record.range = target_range;
    record.state_id = barrier_state;
    record.target_state_id = segment.state_id;
    record.issued_at_ms = now_ms;
    record.deadline_ms = now_ms + impl.config.recall_timeout_ms;
    record.state = RecallState::Pending;
    record.reason = reason;
    record.conflicting_client_id = conflicting_client;

    segment.state_id = barrier_state;
    segment.recall_id = record.id;

    impl.recalls.emplace(record.id, record);
    LayoutRecallEvent event = recallEventFromRecord(record);
    impl.callback_queue.push_back(event);
    return event;
}

FenceEvent fenceClientLocked(class PnfsLayoutCoordinator::Impl& impl,
                             const ClientId& client_id,
                             const FileHandle& scope_file_handle,
                             uint64_t recall_id,
                             uint64_t now_ms,
                             const std::string& reason) {
    ClientLease& lease = impl.leases[client_id];
    lease.fenced = true;
    lease.fenced_at_ms = now_ms;
    lease.reason = reason;
    ++lease.fence_epoch;

    std::vector<TokenId> revoked_tokens;
    for (auto& state_entry : impl.states) {
        if (state_entry.first.first != client_id) {
            continue;
        }
        ClientFileState& state = state_entry.second;
        state.fenced = true;
        for (LayoutSegment& segment : state.segments) {
            segment.active = false;
        }
    }

    for (auto& token_entry : impl.tokens) {
        DataServerToken& token = token_entry.second;
        if (token.client_id == client_id && token.valid) {
            token.valid = false;
            token.revoked_at_ms = now_ms;
            token.revoke_reason = reason;
            revoked_tokens.push_back(token.id);
        }
    }

    for (auto& recall_entry : impl.recalls) {
        RecallRecord& record = recall_entry.second;
        if (record.victim_client == client_id &&
            (record.state == RecallState::Pending ||
             record.state == RecallState::Delivered)) {
            record.state = RecallState::Fenced;
            record.completed_at_ms = now_ms;
            record.revoked_token_ids = revoked_tokens;
        }
    }

    FenceEvent event;
    event.id = impl.next_fence_id++;
    event.at_ms = now_ms;
    event.client_id = client_id;
    event.file_handle = scope_file_handle;
    event.recall_id = recall_id;
    event.reason = reason;
    event.revoked_token_ids = std::move(revoked_tokens);
    impl.fence_events.push_back(event);
    return event;
}

std::vector<LayoutSegment> activeSegments(const ClientFileState& state) {
    std::vector<LayoutSegment> segments;
    for (const LayoutSegment& segment : state.segments) {
        if (segment.active) {
            segments.push_back(segment);
        }
    }
    std::sort(segments.begin(), segments.end(),
              [](const LayoutSegment& left, const LayoutSegment& right) {
                  if (left.range.offset != right.range.offset) {
                      return left.range.offset < right.range.offset;
                  }
                  return left.id < right.id;
              });
    return segments;
}

uint64_t completeGoneRecallsLocked(class PnfsLayoutCoordinator::Impl& impl,
                                   const ClientId& client_id,
                                   const FileHandle& file_handle,
                                   uint64_t explicit_recall_id,
                                   uint64_t now_ms) {
    uint64_t completed_id = 0;
    if (explicit_recall_id != 0) {
        auto record_it = impl.recalls.find(explicit_recall_id);
        if (record_it != impl.recalls.end() &&
            record_it->second.victim_client == client_id &&
            record_it->second.file_handle == file_handle &&
            (record_it->second.state == RecallState::Pending ||
             record_it->second.state == RecallState::Delivered)) {
            record_it->second.state = RecallState::Completed;
            record_it->second.completed_at_ms = now_ms;
            completed_id = explicit_recall_id;
        }
    }

    auto state_it = impl.states.find(std::make_pair(client_id, file_handle));
    for (auto& recall_entry : impl.recalls) {
        RecallRecord& record = recall_entry.second;
        if (record.victim_client != client_id || record.file_handle != file_handle) {
            continue;
        }
        if (record.state != RecallState::Pending &&
            record.state != RecallState::Delivered) {
            continue;
        }

        bool target_still_covered = false;
        if (state_it != impl.states.end()) {
            for (const LayoutSegment& segment : state_it->second.segments) {
                if (segment.active &&
                    intersectIntervals(segment.range, record.range).has_value()) {
                    target_still_covered = true;
                    break;
                }
            }
        }

        if (!target_still_covered) {
            record.state = RecallState::Completed;
            record.completed_at_ms = now_ms;
            if (completed_id == 0) {
                completed_id = record.id;
            }
        }
    }
    return completed_id;
}

} // namespace

PnfsLayoutCoordinator::PnfsLayoutCoordinator(Config config)
    : impl_(std::make_unique<Impl>()) {
    impl_->config = std::move(config);
}

PnfsLayoutCoordinator::~PnfsLayoutCoordinator() = default;

const Config& PnfsLayoutCoordinator::config() const {
    return impl_->config;
}

void PnfsLayoutCoordinator::registerFile(const FileHandle& file_handle, uint64_t size) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->files[file_handle] = FileMetadata{size};
}

LayoutGetResult PnfsLayoutCoordinator::layoutGet(const LayoutGetRequest& request) {
    LayoutGetResult result;

    if (request.client_id.empty() || request.file_handle.empty()) {
        result.status = NfsStatus::InvalidArgument;
        result.error = "client_id and file_handle are required";
        return result;
    }
    if (!request.range.valid()) {
        result.status = NfsStatus::InvalidArgument;
        result.error = "layout range offset and length overflow or length is zero";
        return result;
    }
    if (request.mode != IoMode::Read && request.mode != IoMode::Rw &&
        request.mode != IoMode::Any) {
        result.status = NfsStatus::InvalidArgument;
        result.error = "unsupported IOMODE";
        return result;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto lease_it = impl_->leases.find(request.client_id);
    if (lease_it != impl_->leases.end() && lease_it->second.fenced) {
        result.status = NfsStatus::Expired;
        result.error = "client lease has been fenced";
        return result;
    }

    const auto state_key = std::make_pair(request.client_id, request.file_handle);
    auto state_it = impl_->states.find(state_key);
    if (state_it == impl_->states.end()) {
        ClientFileState state;
        state.other = deriveStateOther(request.client_id, request.file_handle);
        state.state_id = StateId{0, state.other};
        state_it = impl_->states.emplace(state_key, std::move(state)).first;
    }
    ClientFileState& state = state_it->second;
    const IoMode effective_mode =
        (request.mode == IoMode::Any) ? IoMode::Read : request.mode;

    if (request.observed_state_id.seqid != 0) {
        if (request.observed_state_id.other != state.other) {
            result.status = NfsStatus::BadStateid;
            result.error = "layout stateid other does not match client/file";
            return result;
        }
        if (request.observed_state_id.seqid > state.seqid) {
            result.status = NfsStatus::BadStateid;
            result.error = "layout stateid seqid is ahead of MDS sequence";
            return result;
        }
        if (request.observed_state_id.seqid < state.seqid) {
            const uint64_t recall_id = findActiveRecallForRange(
                *impl_, request.client_id, request.file_handle, request.range);
            if (recall_id != 0) {
                const auto record_it = impl_->recalls.find(recall_id);
                result.status = NfsStatus::RecallConflict;
                result.error = "in-flight LAYOUTGET carries a pre-recall seqid";
                if (record_it != impl_->recalls.end()) {
                    result.callbacks.push_back(recallEventFromRecord(record_it->second));
                }
                return result;
            }
            result.status = NfsStatus::OldStateid;
            result.error = "layout stateid seqid is older than the current sequence";
            return result;
        }
    }

    const uint64_t active_recall_id = findActiveRecallForRange(
        *impl_, request.client_id, request.file_handle, request.range);
    if (active_recall_id != 0) {
        const auto record_it = impl_->recalls.find(active_recall_id);
        result.status = NfsStatus::RecallConflict;
        result.error = "CB_LAYOUTRECALL for an overlapping range is unresolved";
        if (record_it != impl_->recalls.end()) {
            result.callbacks.push_back(recallEventFromRecord(record_it->second));
        }
        return result;
    }

    bool conflict = false;
    for (auto& state_entry : impl_->states) {
        const auto& key = state_entry.first;
        if (key.second != request.file_handle || key.first == request.client_id) {
            continue;
        }
        ClientFileState& other_state = state_entry.second;
        for (LayoutSegment& segment : other_state.segments) {
            if (!segment.active) {
                continue;
            }
            const auto overlap = intersectIntervals(request.range, segment.range);
            if (!overlap.has_value() || !modesConflict(segment.mode, effective_mode)) {
                continue;
            }

            conflict = true;
            const uint64_t existing_recall =
                findActiveRecallForSegment(*impl_, segment.id);
            if (existing_recall == 0) {
                LayoutRecallEvent event = createRecallLocked(
                    *impl_, other_state, segment, *overlap,
                    "layout-get-mode-conflict", request.client_id, request.now_ms);
                result.callbacks.push_back(std::move(event));
            } else {
                const auto record_it = impl_->recalls.find(existing_recall);
                if (record_it != impl_->recalls.end()) {
                    result.callbacks.push_back(recallEventFromRecord(record_it->second));
                }
            }
        }
    }

    if (conflict) {
        result.status = NfsStatus::RecallConflict;
        result.error = "overlapping cross-client layout requires recall";
        return result;
    }

    impl_->files.try_emplace(request.file_handle, FileMetadata{0});

    LayoutSegment segment;
    segment.id = state.next_segment_id++;
    segment.client_id = request.client_id;
    segment.file_handle = request.file_handle;
    segment.mode = effective_mode;
    segment.range = request.range;
    segment.return_on_close = request.return_on_close;
    segment.created_at_ms = request.now_ms;
    segment.state_id = advanceSequence(state);
    segment.ds_token_id = issueDataServerTokenLocked(*impl_, segment, request.now_ms);
    segment.active = true;
    state.segments.push_back(segment);

    normalizeSameClientState(*impl_, state);

    for (LayoutSegment& current : state.segments) {
        if (current.active && current.range.overlaps(request.range)) {
            current.state_id = state.state_id;
        }
    }

    result.status = NfsStatus::Ok;
    for (const LayoutSegment& current : state.segments) {
        if (current.active && current.range.overlaps(request.range)) {
            result.layouts.push_back(current);
        }
    }
    return result;
}

LayoutReturnResult PnfsLayoutCoordinator::layoutReturn(const LayoutReturnRequest& request) {
    LayoutReturnResult result;
    if (request.client_id.empty() || request.file_handle.empty()) {
        result.status = NfsStatus::InvalidArgument;
        result.error = "client_id and file_handle are required";
        return result;
    }
    if (request.state_id.seqid == 0) {
        result.status = NfsStatus::BadStateid;
        result.error = "LAYOUTRETURN requires a layout stateid";
        return result;
    }
    if (request.partial && !request.range.valid()) {
        result.status = NfsStatus::InvalidArgument;
        result.error = "partial return range is invalid";
        return result;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto lease_it = impl_->leases.find(request.client_id);
    if (lease_it != impl_->leases.end() && lease_it->second.fenced) {
        result.status = NfsStatus::Expired;
        result.error = "client lease has been fenced";
        return result;
    }

    auto state_it = impl_->states.find(std::make_pair(request.client_id, request.file_handle));
    if (state_it == impl_->states.end()) {
        result.status = NfsStatus::NoMatchingLayout;
        result.error = "no layout state for client/file";
        return result;
    }
    ClientFileState& state = state_it->second;

    if (request.state_id.other != state.other) {
        result.status = NfsStatus::BadStateid;
        result.error = "layout stateid other does not match client/file";
        return result;
    }
    if (request.state_id.seqid > state.seqid) {
        result.status = NfsStatus::BadStateid;
        result.error = "layout stateid seqid is ahead of MDS sequence";
        return result;
    }
    if (request.state_id.seqid < state.seqid) {
        result.status = NfsStatus::OldStateid;
        result.error = "LAYOUTRETURN used a superseded layout stateid seqid";
        return result;
    }

    if (!request.partial) {
        bool matched = false;
        for (LayoutSegment& segment : state.segments) {
            if (segment.active && segment.state_id == request.state_id) {
                segment.active = false;
                matched = true;
            }
        }
        if (!matched) {
            result.status = NfsStatus::NoMatchingLayout;
            result.error = "no active layout matches the supplied stateid";
            return result;
        }
    } else {
        std::vector<LayoutSegment> rebuilt;
        rebuilt.reserve(state.segments.size() + 2);
        bool matched = false;

        for (const LayoutSegment& segment : state.segments) {
            if (!segment.active || segment.state_id != request.state_id ||
                !intersectIntervals(segment.range, request.range).has_value()) {
                rebuilt.push_back(segment);
                continue;
            }

            matched = true;
            std::vector<Range> pieces = subtractInterval(segment.range, request.range);
            for (const Range& piece : pieces) {
                if (piece.offset == segment.range.offset &&
                    piece.length == segment.range.length) {
                    rebuilt.push_back(segment);
                    continue;
                }
                LayoutSegment child = segment;
                child.id = state.next_segment_id++;
                child.range = piece;
                child.recall_id = 0;
                rebuilt.push_back(child);
            }
        }

        if (!matched) {
            result.status = NfsStatus::NoMatchingLayout;
            result.error = "partial return range matches no active layout";
            return result;
        }
        state.segments.swap(rebuilt);
    }

    result.completed_recall_id = completeGoneRecallsLocked(
        *impl_, request.client_id, request.file_handle, request.recall_id,
        request.now_ms);
    result.remaining = activeSegments(state);
    result.current_state_id = state.state_id;
    return result;
}

LayoutCommitResult PnfsLayoutCoordinator::layoutCommit(const LayoutCommitRequest& request) {
    LayoutCommitResult result;
    if (request.client_id.empty() || request.file_handle.empty()) {
        result.status = NfsStatus::InvalidArgument;
        result.error = "client_id and file_handle are required";
        return result;
    }
    if (request.state_id.seqid == 0) {
        result.status = NfsStatus::BadStateid;
        result.error = "LAYOUTCOMMIT requires a layout stateid";
        return result;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto lease_it = impl_->leases.find(request.client_id);
    if (lease_it != impl_->leases.end() && lease_it->second.fenced) {
        result.status = NfsStatus::Expired;
        result.error = "client lease has been fenced";
        return result;
    }

    auto state_it = impl_->states.find(std::make_pair(request.client_id, request.file_handle));
    if (state_it == impl_->states.end()) {
        result.status = NfsStatus::NoMatchingLayout;
        result.error = "no layout state for client/file";
        return result;
    }
    ClientFileState& state = state_it->second;

    if (request.state_id.other != state.other) {
        result.status = NfsStatus::BadStateid;
        result.error = "layout stateid other does not match client/file";
        return result;
    }
    if (request.state_id.seqid > state.seqid) {
        result.status = NfsStatus::BadStateid;
        result.error = "layout stateid seqid is ahead of MDS sequence";
        return result;
    }
    if (request.state_id.seqid < state.seqid) {
        result.status = NfsStatus::OldStateid;
        result.error = "LAYOUTCOMMIT used a superseded layout stateid seqid";
        return result;
    }

    const LayoutSegment* rw_segment = nullptr;
    bool read_segment_matched = false;
    for (const LayoutSegment& segment : state.segments) {
        if (!segment.active || segment.state_id != request.state_id) {
            continue;
        }
        if (segment.mode == IoMode::Rw) {
            rw_segment = &segment;
            break;
        }
        if (segment.mode == IoMode::Read) {
            read_segment_matched = true;
        }
    }

    if (rw_segment == nullptr) {
        result.status = read_segment_matched ? NfsStatus::InvalidArgument
                                              : NfsStatus::NoMatchingLayout;
        result.error = read_segment_matched
                           ? "LAYOUTCOMMIT requires an IOMODE_RW layout"
                           : "no active RW layout matches the supplied stateid";
        return result;
    }

    const TokenId token_id =
        request.ds_token_id.empty() ? rw_segment->ds_token_id : request.ds_token_id;
    const auto token_it = impl_->tokens.find(token_id);
    if (token_it == impl_->tokens.end() || !token_it->second.valid ||
        token_it->second.client_id != request.client_id ||
        token_it->second.file_handle != request.file_handle) {
        result.status = NfsStatus::BadStateid;
        result.error = "DS token is missing, revoked, or bound to another client/file";
        return result;
    }

    FileMetadata& metadata = impl_->files[request.file_handle];
    const uint64_t previous_size = metadata.size;
    metadata.size = std::max(previous_size, request.last_write_offset);

    CommitRecord record;
    record.id = impl_->next_commit_id++;
    record.client_id = request.client_id;
    record.file_handle = request.file_handle;
    record.state_seqid = request.state_id.seqid;
    record.last_write_offset = request.last_write_offset;
    record.previous_size = previous_size;
    record.new_size = metadata.size;
    record.at_ms = request.now_ms;
    impl_->commit_records.push_back(record);

    result.status = NfsStatus::Ok;
    result.commit_id = record.id;
    result.previous_size = previous_size;
    result.file_size = metadata.size;
    result.state_id = request.state_id;
    return result;
}

RecallOutcome PnfsLayoutCoordinator::requestLayoutRecall(const LayoutRecallRequest& request) {
    RecallOutcome outcome;
    if (request.client_id.empty() || request.file_handle.empty()) {
        outcome.status = NfsStatus::InvalidArgument;
        outcome.error = "client_id and file_handle are required";
        return outcome;
    }
    if (request.range.length != 0 && !request.range.valid()) {
        outcome.status = NfsStatus::InvalidArgument;
        outcome.error = "recall range is invalid";
        return outcome;
    }
    if (request.mode != IoMode::Read && request.mode != IoMode::Rw &&
        request.mode != IoMode::Any) {
        outcome.status = NfsStatus::InvalidArgument;
        outcome.error = "unsupported IOMODE";
        return outcome;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto lease_it = impl_->leases.find(request.client_id);
    if (lease_it != impl_->leases.end() && lease_it->second.fenced) {
        outcome.status = NfsStatus::Expired;
        outcome.error = "client lease has been fenced";
        return outcome;
    }

    auto state_it = impl_->states.find(std::make_pair(request.client_id, request.file_handle));
    if (state_it == impl_->states.end() || state_it->second.segments.empty()) {
        outcome.status = NfsStatus::NoMatchingLayout;
        outcome.error = "client has no layout for the requested file";
        return outcome;
    }
    ClientFileState& state = state_it->second;
    const std::string reason =
        request.reason.empty() ? "mds-initiated-layout-recall" : request.reason;

    for (LayoutSegment& segment : state.segments) {
        if (!segment.active || (request.mode != IoMode::Any && segment.mode != request.mode)) {
            continue;
        }

        Range target = segment.range;
        if (request.range.length != 0) {
            const auto overlap = intersectIntervals(request.range, segment.range);
            if (!overlap.has_value()) {
                continue;
            }
            target = *overlap;
        }

        const uint64_t existing_id = findActiveRecallForSegment(*impl_, segment.id);
        if (existing_id != 0) {
            const auto record_it = impl_->recalls.find(existing_id);
            if (record_it != impl_->recalls.end()) {
                outcome.callbacks.push_back(recallEventFromRecord(record_it->second));
            }
            continue;
        }

        outcome.callbacks.push_back(createRecallLocked(
            *impl_, state, segment, target, reason, ClientId{}, request.now_ms));
    }

    if (outcome.callbacks.empty()) {
        outcome.status = NfsStatus::NoMatchingLayout;
        outcome.error = "no active layout overlaps the recall request";
    }
    return outcome;
}

LayoutReturnResult PnfsLayoutCoordinator::closeFile(const ClientId& client_id,
                                                   const FileHandle& file_handle,
                                                   uint64_t now_ms) {
    LayoutReturnResult result;
    result.status = NfsStatus::Ok;
    std::lock_guard<std::mutex> lock(impl_->mutex);

    auto state_it = impl_->states.find(std::make_pair(client_id, file_handle));
    if (state_it != impl_->states.end()) {
        ClientFileState& state = state_it->second;
        for (LayoutSegment& segment : state.segments) {
            if (segment.active && segment.return_on_close) {
                segment.active = false;
            }
        }
        result.completed_recall_id =
            completeGoneRecallsLocked(*impl_, client_id, file_handle, 0, now_ms);
        result.remaining = activeSegments(state);
        result.current_state_id = state.state_id;
    }
    return result;
}

NfsStatus PnfsLayoutCoordinator::deliverCallback(uint64_t recall_id, uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto record_it = impl_->recalls.find(recall_id);
    if (record_it == impl_->recalls.end()) {
        return NfsStatus::NoMatchingLayout;
    }
    RecallRecord& record = record_it->second;
    if (record.state == RecallState::Pending) {
        record.state = RecallState::Delivered;
        record.delivered_at_ms = now_ms;
    }
    return NfsStatus::Ok;
}

NfsStatus PnfsLayoutCoordinator::reportCallbackResult(uint64_t recall_id,
                                                     NfsStatus callback_status,
                                                     uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto record_it = impl_->recalls.find(recall_id);
    if (record_it == impl_->recalls.end()) {
        return NfsStatus::NoMatchingLayout;
    }
    RecallRecord& record = record_it->second;

    if (callback_status == NfsStatus::Ok) {
        if (record.state == RecallState::Pending) {
            record.state = RecallState::Delivered;
            record.delivered_at_ms = now_ms;
        }
        return NfsStatus::Ok;
    }

    if (callback_status != NfsStatus::NoMatchingLayout) {
        return NfsStatus::InvalidArgument;
    }
    if (record.state != RecallState::Pending &&
        record.state != RecallState::Delivered) {
        return NfsStatus::Ok;
    }

    auto state_it =
        impl_->states.find(std::make_pair(record.victim_client, record.file_handle));
    if (state_it != impl_->states.end()) {
        ClientFileState& state = state_it->second;
        std::vector<LayoutSegment> rebuilt;
        rebuilt.reserve(state.segments.size() + 2);

        for (const LayoutSegment& segment : state.segments) {
            if (!segment.active ||
                !intersectIntervals(segment.range, record.range).has_value()) {
                rebuilt.push_back(segment);
                continue;
            }

            std::vector<Range> pieces = subtractInterval(segment.range, record.range);
            if (pieces.empty()) {
                auto token_it = impl_->tokens.find(segment.ds_token_id);
                if (token_it != impl_->tokens.end() && token_it->second.valid) {
                    token_it->second.valid = false;
                    token_it->second.revoked_at_ms = now_ms;
                    token_it->second.revoke_reason = "forgetful-client-no-matching-layout";
                    record.revoked_token_ids.push_back(segment.ds_token_id);
                }
                continue;
            }

            for (const Range& piece : pieces) {
                LayoutSegment child = segment;
                child.id = state.next_segment_id++;
                child.range = piece;
                child.recall_id = 0;
                rebuilt.push_back(child);
            }
        }
        state.segments.swap(rebuilt);
    }

    record.state = RecallState::Reconciled;
    record.completed_at_ms = now_ms;
    return NfsStatus::Ok;
}

uint64_t PnfsLayoutCoordinator::expireRecalls(uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<uint64_t> due_ids;
    for (const auto& entry : impl_->recalls) {
        const RecallRecord& record = entry.second;
        if ((record.state == RecallState::Pending ||
             record.state == RecallState::Delivered) &&
            record.deadline_ms <= now_ms) {
            due_ids.push_back(record.id);
        }
    }

    for (uint64_t recall_id : due_ids) {
        auto record_it = impl_->recalls.find(recall_id);
        if (record_it == impl_->recalls.end()) {
            continue;
        }
        const RecallRecord& record = record_it->second;
        FenceEvent event = fenceClientLocked(
            *impl_, record.victim_client, record.file_handle, recall_id, now_ms,
            "CB_LAYOUTRECALL timeout; lease fenced and DS tokens revoked");
        record_it->second.state = RecallState::Fenced;
        record_it->second.completed_at_ms = now_ms;
        record_it->second.revoked_token_ids = event.revoked_token_ids;
    }
    return static_cast<uint64_t>(due_ids.size());
}

FenceResult PnfsLayoutCoordinator::disconnectClient(const ClientId& client_id,
                                                   uint64_t now_ms,
                                                   const std::string& reason) {
    FenceResult result;
    if (client_id.empty()) {
        result.status = NfsStatus::InvalidArgument;
        result.error = "client_id is required";
        return result;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    result.event = fenceClientLocked(*impl_, client_id, FileHandle{}, 0, now_ms, reason);
    return result;
}

std::vector<LayoutRecallEvent> PnfsLayoutCoordinator::drainCallbackEvents() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<LayoutRecallEvent> events;
    events.swap(impl_->callback_queue);
    return events;
}

std::vector<LayoutSegment> PnfsLayoutCoordinator::layouts(
    const ClientId& client_id, const FileHandle& file_handle) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto state_it = impl_->states.find(std::make_pair(client_id, file_handle));
    if (state_it == impl_->states.end()) {
        return {};
    }
    return activeSegments(state_it->second);
}

std::vector<LayoutSegment> PnfsLayoutCoordinator::layoutsForFile(
    const FileHandle& file_handle) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<LayoutSegment> segments;
    for (const auto& entry : impl_->states) {
        if (entry.first.second == file_handle) {
            std::vector<LayoutSegment> current = activeSegments(entry.second);
            segments.insert(segments.end(), current.begin(), current.end());
        }
    }
    std::sort(segments.begin(), segments.end(),
              [](const LayoutSegment& left, const LayoutSegment& right) {
                  if (left.file_handle != right.file_handle) {
                      return left.file_handle < right.file_handle;
                  }
                  if (left.client_id != right.client_id) {
                      return left.client_id < right.client_id;
                  }
                  if (left.range.offset != right.range.offset) {
                      return left.range.offset < right.range.offset;
                  }
                  return left.id < right.id;
              });
    return segments;
}

std::vector<LayoutSegment> PnfsLayoutCoordinator::allLayouts() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<LayoutSegment> segments;
    for (const auto& entry : impl_->states) {
        std::vector<LayoutSegment> current = activeSegments(entry.second);
        segments.insert(segments.end(), current.begin(), current.end());
    }
    return segments;
}

std::vector<RecallRecord> PnfsLayoutCoordinator::recalls() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<RecallRecord> records;
    records.reserve(impl_->recalls.size());
    for (const auto& entry : impl_->recalls) {
        records.push_back(entry.second);
    }
    return records;
}

std::optional<RecallRecord> PnfsLayoutCoordinator::recall(uint64_t recall_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->recalls.find(recall_id);
    if (it == impl_->recalls.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<FenceEvent> PnfsLayoutCoordinator::fenceEvents() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->fence_events;
}

std::vector<CommitRecord> PnfsLayoutCoordinator::commits() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->commit_records;
}

std::optional<DataServerToken> PnfsLayoutCoordinator::token(const TokenId& token_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->tokens.find(token_id);
    if (it == impl_->tokens.end()) {
        return std::nullopt;
    }
    return it->second;
}

uint64_t PnfsLayoutCoordinator::fileSize(const FileHandle& file_handle) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->files.find(file_handle);
    if (it == impl_->files.end()) {
        return 0;
    }
    return it->second.size;
}

bool PnfsLayoutCoordinator::isClientFenced(const ClientId& client_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->leases.find(client_id);
    return it != impl_->leases.end() && it->second.fenced;
}

} // namespace pnfs

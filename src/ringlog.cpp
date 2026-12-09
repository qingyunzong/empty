#include "ringlog/ringlog.hpp"

#include "ringlog/posix_storage.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ringlog {

namespace {

bool load_best_descriptor(IStorage& storage, std::uint32_t segment_id,
                          SegmentDescriptor& best) {
    bool found = false;
    const std::uint64_t slot_offsets[2] = {0, static_cast<std::uint64_t>(kSectorSize)};
    for (const std::uint64_t slot_offset : slot_offsets) {
        SegmentDescriptor candidate{};
        std::array<std::uint8_t, kSectorSize> sector{};
        storage.read_at(slot_offset, sector.data(), sector.size());
        if (!decode_segment_descriptor(sector.data(), sector.size(), candidate)) {
            continue;
        }
        if (candidate.segment_id != segment_id) {
            continue;
        }
        if (!found || candidate.descriptor_sequence > best.descriptor_sequence ||
            (candidate.descriptor_sequence == best.descriptor_sequence &&
             candidate.epoch > best.epoch)) {
            best = candidate;
            found = true;
        }
    }
    return found;
}

RecoveredSegment scan_segment_storage(IStorage& storage, const Config& config,
                                       std::uint32_t segment_id) {
    RecoveredSegment result;
    result.segment_id = segment_id;

    SegmentDescriptor descriptor{};
    if (!load_best_descriptor(storage, segment_id, descriptor)) {
        return result;
    }

    result.descriptor_valid = true;
    result.descriptor = descriptor;
    result.write_high_water = descriptor.data_start;

    const std::uint64_t scan_end = descriptor.data_end;
    std::uint64_t position = descriptor.data_start;

    while (position + kFrameHeaderSize <= scan_end) {
        std::array<std::uint8_t, kFrameHeaderSize> header_bytes{};
        storage.read_at(position, header_bytes.data(), header_bytes.size());

        FrameHeaderFields header{};
        const HeaderDecodeError error =
            decode_frame_header(header_bytes.data(), header_bytes.size(), header);

        const bool current_generation_data =
            error == HeaderDecodeError::Ok && header.frame_type == FrameType::Data &&
            header.sequence != 0 && header.epoch == descriptor.epoch &&
            header.segment_epoch == descriptor.epoch &&
            header.segment_id == segment_id &&
            header.payload_length <= config.max_payload;

        bool accepted = false;
        if (current_generation_data) {
            const std::uint64_t total_size = header.total_size;
            if (total_size >= kSectorSize && (total_size % kSectorSize) == 0 &&
                position + total_size <= scan_end) {
                std::vector<std::uint8_t> frame(static_cast<std::size_t>(total_size));
                storage.read_at(position, frame.data(), frame.size());

                FrameHeaderFields validated{};
                if (validate_frame_bytes(frame.data(), frame.size(), validated) &&
                    validated.epoch == descriptor.epoch &&
                    validated.segment_epoch == descriptor.epoch &&
                    validated.segment_id == segment_id) {
                    Record record;
                    record.sequence = validated.sequence;
                    record.epoch = validated.epoch;
                    record.segment_id = segment_id;
                    record.offset = position;
                    record.frame_type = FrameType::Data;
                    record.payload.assign(frame.begin() + kFrameHeaderSize,
                                          frame.begin() + kFrameHeaderSize +
                                              validated.payload_length);
                    result.records.push_back(std::move(record));
                    result.write_high_water =
                        std::max(result.write_high_water, position + total_size);
                    result.max_sequence = std::max(result.max_sequence, validated.sequence);
                    position += total_size;
                    accepted = true;
                }
            }
        }

        if (!accepted) {
            // A torn reservation can leave a hole before a later fully durable frame.
            // Resynchronize at the next sector boundary; epoch/CRC filters prevent stale
            // prior generations from being accepted.
            position += kSectorSize;
        }
    }

    std::array<std::uint8_t, kSectorSize> guard_bytes{};
    storage.read_at(descriptor.data_end, guard_bytes.data(), guard_bytes.size());
    FrameHeaderFields guard{};
    if (validate_frame_bytes(guard_bytes.data(), guard_bytes.size(), guard) &&
        guard.frame_type == FrameType::BoundaryGuard && guard.epoch == descriptor.epoch &&
        guard.segment_id == segment_id) {
        result.active_boundary_token = guard.sequence;
        result.active_boundary_marked =
            (guard.flags & kFrameFlagActiveBoundary) != 0;
    }

    return result;
}

RecoveryResult finalize_recovery(RecoveryResult result) {
    std::uint64_t maximum_sequence = 0;
    std::uint64_t maximum_token = 0;
    std::uint32_t marked_active = 0;
    bool has_marked_active = false;

    for (std::uint32_t index = 0; index < result.segments.size(); ++index) {
        RecoveredSegment& segment = result.segments[index];
        for (Record& record : segment.records) {
            result.records.push_back(std::move(record));
            maximum_sequence = std::max(maximum_sequence, record.sequence);
        }
        segment.records.clear();

        if (segment.active_boundary_marked && segment.active_boundary_token > maximum_token) {
            maximum_token = segment.active_boundary_token;
            marked_active = index;
            has_marked_active = true;
        }
    }

    std::sort(result.records.begin(), result.records.end(),
              [](const Record& left, const Record& right) {
                  if (left.sequence != right.sequence) {
                      return left.sequence < right.sequence;
                  }
                  if (left.segment_id != right.segment_id) {
                      return left.segment_id < right.segment_id;
                  }
                  return left.offset < right.offset;
              });

    if (has_marked_active) {
        result.active_index = marked_active;
        result.rotation_token = maximum_token;
    } else {
        std::uint32_t chosen = 0;
        std::uint64_t best_sequence = 0;
        std::uint64_t best_water = kDataStartOffset;
        for (std::uint32_t index = 0; index < result.segments.size(); ++index) {
            const RecoveredSegment& segment = result.segments[index];
            if (segment.max_sequence > best_sequence ||
                (segment.max_sequence == best_sequence &&
                 segment.write_high_water > best_water)) {
                best_sequence = segment.max_sequence;
                best_water = segment.write_high_water;
                chosen = index;
            }
        }
        result.active_index = chosen;
        result.rotation_token = 0;
    }

    result.next_sequence = maximum_sequence + 1;
    return result;
}

} // namespace

RingLog::RingLog(Config config, StorageFactory factory)
    : config_(std::move(config)), factory_(std::move(factory)) {
    if (config_.segment_count == 0) {
        throw std::invalid_argument("segment_count must be non-zero");
    }
    if (config_.segment_count < 2) {
        throw std::invalid_argument("at least two ring segments are required");
    }
    if (config_.segment_capacity < 3 * kSectorSize) {
        throw std::invalid_argument("segment_capacity is too small for descriptors and guard");
    }
    if (config_.max_payload > std::numeric_limits<std::uint32_t>::max()) {
        throw std::invalid_argument("max_payload is too large");
    }
    const std::uint32_t maximum_frame = frame_total_size(config_.max_payload);
    const std::uint64_t data_capacity =
        config_.segment_capacity - kDescriptorAreaSize - kTailGuardSize;
    if (static_cast<std::uint64_t>(maximum_frame) > data_capacity) {
        throw std::invalid_argument("max_payload does not fit in one segment data area");
    }
    if (!factory_) {
        throw std::invalid_argument("storage factory is empty");
    }

    segments_.reserve(config_.segment_count);
    for (std::uint32_t id = 0; id < config_.segment_count; ++id) {
        auto segment = std::make_unique<Segment>();
        segment->id = id;
        segment->capacity = config_.segment_capacity;
        segment->storage = factory_(id, config_.segment_capacity);
        if (!segment->storage) {
            throw std::runtime_error("storage factory returned a null segment storage");
        }
        segments_.push_back(std::move(segment));
    }

    for (auto& segment : segments_) {
        SegmentDescriptor descriptor{};
        if (!load_best_descriptor(*segment->storage, segment->id, descriptor)) {
            format_segment(*segment, 1, 1, 0);
        } else {
            segment->epoch.store(descriptor.epoch, std::memory_order_release);
            segment->descriptor_sequence.store(descriptor.descriptor_sequence,
                                                std::memory_order_release);
        }
    }

    RecoveryResult recovery = scan_segments();
    next_sequence_.store(recovery.next_sequence, std::memory_order_release);
    rotation_token_.store(recovery.rotation_token, std::memory_order_release);

    std::uint32_t active_index = recovery.active_index;
    if (active_index >= segments_.size()) {
        active_index = 0;
    }
    active_index_.store(active_index, std::memory_order_release);

    for (std::uint32_t index = 0; index < segments_.size(); ++index) {
        Segment& segment = *segments_[index];
        const RecoveredSegment& recovered = recovery.segments[index];
        segment.max_sequence.store(recovered.max_sequence, std::memory_order_release);
        segment.recovered_high_water = recovered.write_high_water;
        segment.write_offset.store(recovered.write_high_water, std::memory_order_release);

        if (index == active_index) {
            segment.state.store(SegmentState::Active, std::memory_order_release);
        } else if (!recovered.records.empty()) {
            segment.state.store(SegmentState::Sealed, std::memory_order_release);
        } else {
            segment.state.store(SegmentState::Ready, std::memory_order_release);
        }
    }

    std::uint64_t active_token = rotation_token_.load(std::memory_order_acquire);
    if (active_token == 0) {
        active_token = 1;
        rotation_token_.store(active_token, std::memory_order_release);
    }
    publish_active_boundary(*segments_[active_index], active_token);

    if (config_.start_reclaimer) {
        start_reclaimer();
    }
}

RingLog::RingLog(Config config)
    : RingLog(std::move(config), make_posix_storage_factory(config.directory)) {}

RingLog::~RingLog() {
    stop_reclaimer();
}

RecoveryResult RingLog::scan(const Config& config, const StorageFactory& factory) {
    if (!factory) {
        throw std::invalid_argument("storage factory is empty");
    }
    if (config.segment_count == 0 || config.segment_count < 2) {
        throw std::invalid_argument("segment_count must be at least two");
    }
    if (config.segment_capacity < 3 * kSectorSize) {
        throw std::invalid_argument("segment_capacity is too small");
    }

    RecoveryResult result;
    result.segments.resize(config.segment_count);
    for (std::uint32_t id = 0; id < config.segment_count; ++id) {
        std::unique_ptr<IStorage> storage = factory(id, config.segment_capacity);
        if (!storage) {
            throw std::runtime_error("storage factory returned a null segment storage");
        }
        result.segments[id] = scan_segment_storage(*storage, config, id);
    }
    return finalize_recovery(std::move(result));
}

RecoveryResult RingLog::scan_segments() const {
    RecoveryResult result;
    result.segments.resize(segments_.size());
    for (const auto& segment : segments_) {
        result.segments[segment->id] =
            scan_segment_storage(*segment->storage, config_, segment->id);
    }
    return finalize_recovery(std::move(result));
}

RecoveryResult RingLog::recovery_snapshot() const {
    return scan_segments();
}

std::vector<Record> RingLog::read_all() const {
    return recovery_snapshot().records;
}

void RingLog::write_boundary_guard(Segment& segment, std::uint64_t epoch,
                                  std::uint64_t token, std::uint32_t flags) {
    std::vector<std::uint8_t> guard(kSectorSize, 0);
    EncodeFrameOptions options;
    options.frame_type = FrameType::BoundaryGuard;
    options.flags = flags;
    options.epoch = epoch;
    options.sequence = token;
    options.segment_id = segment.id;
    options.segment_epoch = epoch;
    encode_frame(guard, options);

    const std::uint64_t offset = segment.capacity - kTailGuardSize;
    segment.storage->write_at(offset, guard.data(), guard.size());
    segment.storage->sync();
}

void RingLog::format_segment(Segment& segment, std::uint64_t epoch,
                             std::uint64_t descriptor_sequence,
                             std::uint64_t last_sequence) {
    SegmentDescriptor descriptor;
    descriptor.descriptor_sequence = descriptor_sequence;
    descriptor.epoch = epoch;
    descriptor.segment_id = segment.id;
    descriptor.sector_size = kSectorSize;
    descriptor.capacity = segment.capacity;
    descriptor.data_start = kDataStartOffset;
    descriptor.data_end = segment.capacity - kTailGuardSize;
    descriptor.last_sequence = last_sequence;
    descriptor.state = static_cast<std::uint32_t>(SegmentState::Ready);
    descriptor.flags = 0;

    std::array<std::uint8_t, kSectorSize> sector{};
    encode_segment_descriptor(sector, descriptor);
    segment.storage->write_at(0, sector.data(), sector.size());
    segment.storage->sync();
    segment.storage->write_at(kSectorSize, sector.data(), sector.size());
    segment.storage->sync();
    write_boundary_guard(segment, epoch, 0, 0);

    segment.epoch.store(epoch, std::memory_order_release);
    segment.descriptor_sequence.store(descriptor_sequence, std::memory_order_release);
    segment.write_offset.store(kDataStartOffset, std::memory_order_release);
    segment.max_sequence.store(last_sequence, std::memory_order_release);
}

void RingLog::publish_active_boundary(Segment& segment, std::uint64_t token) {
    write_boundary_guard(segment, segment.epoch.load(std::memory_order_acquire), token,
                         kFrameFlagActiveBoundary);
}

AppendResult RingLog::append(std::span<const std::uint8_t> payload) {
    if (payload.size() > config_.max_payload) {
        throw std::invalid_argument("payload exceeds configured max_payload");
    }

    const std::uint64_t sequence = next_sequence_.fetch_add(1, std::memory_order_acq_rel);
    const std::uint64_t data_limit = config_.segment_capacity - kDescriptorAreaSize -
                                     kTailGuardSize;
    const std::uint32_t frame_size = frame_total_size(static_cast<std::uint32_t>(payload.size()));

    while (true) {
        const std::uint32_t active_index = active_index_.load(std::memory_order_acquire);
        Segment& segment = *segments_[active_index];

        segment.references.fetch_add(1, std::memory_order_acq_rel);
        const SegmentState state = segment.state.load(std::memory_order_acquire);
        if (state != SegmentState::Active && state != SegmentState::Draining) {
            segment.references.fetch_sub(1, std::memory_order_acq_rel);
            std::this_thread::yield();
            continue;
        }

        std::uint64_t current_offset =
            segment.write_offset.load(std::memory_order_relaxed);
        std::uint64_t reserved_offset = 0;
        bool reserved = false;

        while (true) {
            if (current_offset < kDataStartOffset ||
                current_offset + frame_size > data_limit) {
                break;
            }
            const std::uint64_t desired_offset = current_offset + frame_size;
            if (segment.write_offset.compare_exchange_weak(
                    current_offset, desired_offset, std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                reserved_offset = current_offset;
                reserved = true;
                break;
            }
        }

        if (!reserved) {
            segment.references.fetch_sub(1, std::memory_order_acq_rel);
            rotate_to_next(segment);
            continue;
        }

        try {
            std::vector<std::uint8_t> frame(frame_size, 0);
            EncodeFrameOptions options;
            options.frame_type = FrameType::Data;
            options.epoch = segment.epoch.load(std::memory_order_acquire);
            options.sequence = sequence;
            options.segment_id = segment.id;
            options.segment_epoch = options.epoch;
            options.payload = payload;
            encode_frame(std::span<std::uint8_t>{frame}, options);

            segment.storage->write_at(reserved_offset, frame.data(), frame.size());
            if (config_.fsync_each_append) {
                segment.storage->sync();
            }

            std::uint64_t observed_max = segment.max_sequence.load(std::memory_order_relaxed);
            while (observed_max < sequence &&
                   !segment.max_sequence.compare_exchange_weak(
                       observed_max, sequence, std::memory_order_acq_rel,
                       std::memory_order_relaxed)) {
            }

            segment.references.fetch_sub(1, std::memory_order_acq_rel);
            return AppendResult{sequence, options.epoch, segment.id, reserved_offset,
                                frame_size};
        } catch (...) {
            segment.references.fetch_sub(1, std::memory_order_acq_rel);
            throw;
        }
    }
}

RingLog::Segment* RingLog::rotate_to_next(Segment& current) {
    (void)current;
    while (true) {
        const std::uint32_t current_index = active_index_.load(std::memory_order_acquire);
        const std::uint32_t next_index =
            (current_index + 1) % config_.segment_count;
        Segment& current_segment = *segments_[current_index];
        Segment& next_segment = *segments_[next_index];
        const SegmentState next_state = next_segment.state.load(std::memory_order_acquire);

        if (next_state == SegmentState::Ready) {
            std::uint32_t expected_index = current_index;
            if (active_index_.compare_exchange_strong(
                    expected_index, next_index, std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                next_segment.state.store(SegmentState::Active, std::memory_order_release);
                current_segment.state.exchange(SegmentState::Draining,
                                               std::memory_order_acq_rel);

                const std::uint64_t token =
                    rotation_token_.fetch_add(1, std::memory_order_acq_rel) + 1;
                publish_active_boundary(next_segment, token);
                return &next_segment;
            }
            continue;
        }

        if (next_state == SegmentState::Sealed || next_state == SegmentState::Draining) {
            reclaim_segment(next_index);
            std::this_thread::yield();
            continue;
        }

        std::this_thread::yield();
    }
}

std::size_t RingLog::reclaim_available() {
    std::size_t reclaimed = 0;
    for (std::uint32_t id = 0; id < segments_.size(); ++id) {
        Segment& segment = *segments_[id];
        const SegmentState state = segment.state.load(std::memory_order_acquire);
        if (state != SegmentState::Sealed && state != SegmentState::Draining) {
            continue;
        }
        if (config_.reclaim_mode == Config::ReclaimMode::None) {
            continue;
        }
        if (config_.reclaim_mode == Config::ReclaimMode::Checkpoint &&
            segment.max_sequence.load(std::memory_order_acquire) >
                reclaim_watermark_.load(std::memory_order_acquire)) {
            continue;
        }
        if (reclaim_segment(id)) {
            ++reclaimed;
        }
    }
    return reclaimed;
}

bool RingLog::reclaim_segment(std::uint32_t segment_id) {
    if (segment_id >= segments_.size()) {
        return false;
    }

    Segment& segment = *segments_[segment_id];
    SegmentState expected = segment.state.load(std::memory_order_acquire);
    if (expected != SegmentState::Sealed && expected != SegmentState::Draining) {
        return false;
    }
    if (!segment.state.compare_exchange_strong(expected, SegmentState::Reclaiming,
                                               std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
        return false;
    }

    while (segment.references.load(std::memory_order_acquire) != 0) {
        std::this_thread::yield();
    }

    const std::uint64_t old_epoch = segment.epoch.load(std::memory_order_acquire);
    const std::uint64_t new_epoch = old_epoch + 1;
    const std::uint64_t new_descriptor_sequence =
        segment.descriptor_sequence.load(std::memory_order_acquire) + 1;

    try {
        format_segment(segment, new_epoch, new_descriptor_sequence, 0);
    } catch (...) {
        // The durable format update may be partial. Leave the segment eligible for
        // another reclaim attempt; a full process restart uses the dual descriptors.
        segment.state.store(SegmentState::Sealed, std::memory_order_release);
        throw;
    }
    segment.state.store(SegmentState::Ready, std::memory_order_release);

    ReclaimCallback callback;
    {
        std::lock_guard lock(callback_mutex_);
        callback = reclaim_callback_;
    }
    if (callback) {
        callback(ReclaimEvent{segment_id, old_epoch, new_epoch, new_descriptor_sequence});
    }
    return true;
}

void RingLog::start_reclaimer() {
    if (reclaimer_thread_.joinable()) {
        return;
    }
    stop_reclaimer_.store(false, std::memory_order_release);
    reclaimer_thread_ = std::thread([this] { reclaimer_loop(); });
}

void RingLog::stop_reclaimer() {
    stop_reclaimer_.store(true, std::memory_order_release);
    if (reclaimer_thread_.joinable()) {
        reclaimer_thread_.join();
    }
}

bool RingLog::reclaimer_running() const noexcept {
    return reclaimer_thread_.joinable();
}

void RingLog::set_reclaim_watermark(std::uint64_t sequence) noexcept {
    reclaim_watermark_.store(sequence, std::memory_order_release);
}

std::uint64_t RingLog::reclaim_watermark() const noexcept {
    return reclaim_watermark_.load(std::memory_order_acquire);
}

void RingLog::set_reclaim_callback(ReclaimCallback callback) {
    std::lock_guard lock(callback_mutex_);
    reclaim_callback_ = std::move(callback);
}

std::uint64_t RingLog::next_sequence() const noexcept {
    return next_sequence_.load(std::memory_order_acquire);
}

void RingLog::reclaimer_loop() {
    while (!stop_reclaimer_.load(std::memory_order_acquire)) {
        try {
            reclaim_available();
        } catch (const std::exception&) {
            // A fault-injected power loss or temporary I/O error must not kill the
            // background worker. The next non-faulted cycle retries the state machine.
        }
        for (std::chrono::milliseconds::rep slept = 0;
             slept < config_.reclaim_interval.count() &&
             !stop_reclaimer_.load(std::memory_order_acquire);
             ++slept) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }
}

} // namespace ringlog

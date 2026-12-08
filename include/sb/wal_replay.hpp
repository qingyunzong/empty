#pragma once

#include "sb/wal.hpp"

#include <cerrno>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace sb {

enum class ReplayPolicy {
    ContiguousPrefix,
    SortedAvailable,
};

enum class IngestStatus {
    Applied,
    Buffered,
    Duplicate,
    Rejected,
};

struct ReplayStats {
    std::uint64_t ingested = 0;
    std::uint64_t applied = 0;
    std::uint64_t duplicates = 0;
    std::uint64_t buffered = 0;
    Sequence next_expected = kFirstSequence;
    Sequence last_applied_sequence = 0;
    Sequence max_sequence = 0;
};

struct ReplayReport {
    FrameDecodeError stop_error = FrameDecodeError::Ok;
    std::size_t valid_bytes = 0;
    std::size_t trailing_bytes = 0;
    std::uint64_t frames_decoded = 0;
    ReplayStats stats;
};

class WalState {
public:
    void apply(const WalRecord& record) {
        if (record.operation == WalOp::Put) {
            values_[record.key] = record.value;
        } else {
            values_.erase(record.key);
        }
    }

    const std::unordered_map<std::string, std::string>& values() const noexcept {
        return values_;
    }

    std::unordered_map<std::string, std::string>& values() noexcept {
        return values_;
    }

    bool contains(const std::string& key) const {
        return values_.find(key) != values_.end();
    }

    const std::string& at(const std::string& key) const {
        return values_.at(key);
    }

    std::size_t size() const noexcept {
        return values_.size();
    }

private:
    std::unordered_map<std::string, std::string> values_;
};

class WalReplayCoordinator {
public:
    using ApplyCallback = std::function<void(const WalRecord&)>;

    WalReplayCoordinator(ApplyCallback apply,
                         ReplayPolicy policy = ReplayPolicy::ContiguousPrefix)
        : apply_(std::move(apply)), policy_(policy) {}

    IngestStatus ingest(const WalRecord& record) {
        if (record.sequence == 0) {
            return IngestStatus::Rejected;
        }

        std::unique_lock lock(mutex_);
        ++stats_.ingested;
        stats_.max_sequence = std::max(stats_.max_sequence, record.sequence);

        if (policy_ == ReplayPolicy::SortedAvailable) {
            auto [it, inserted] = ordered_records_.emplace(record.sequence, record);
            if (!inserted) {
                ++stats_.duplicates;
                return IngestStatus::Duplicate;
            }
            stats_.buffered = ordered_records_.size();
            return IngestStatus::Buffered;
        }

        if (record.sequence < stats_.next_expected) {
            ++stats_.duplicates;
            return IngestStatus::Duplicate;
        }

        if (record.sequence > stats_.next_expected) {
            auto [it, inserted] = pending_.emplace(record.sequence, record);
            if (!inserted) {
                ++stats_.duplicates;
                return IngestStatus::Duplicate;
            }
            stats_.buffered = pending_.size();
            return IngestStatus::Buffered;
        }

        apply_locked(record);
        drain_contiguous_locked();
        return IngestStatus::Applied;
    }

    void finish() {
        std::unique_lock lock(mutex_);
        if (policy_ == ReplayPolicy::SortedAvailable) {
            for (const auto& [sequence, record] : ordered_records_) {
                apply_(record);
                ++stats_.applied;
                stats_.last_applied_sequence = sequence;
            }
            stats_.buffered = 0;
            ordered_records_.clear();
        } else {
            stats_.buffered = pending_.size();
        }
        finished_ = true;
    }

    ReplayStats stats() const {
        std::lock_guard lock(mutex_);
        return stats_;
    }

    bool finished() const {
        std::lock_guard lock(mutex_);
        return finished_;
    }

private:
    void apply_locked(const WalRecord& record) {
        apply_(record);
        ++stats_.applied;
        stats_.last_applied_sequence = record.sequence;
        stats_.next_expected = record.sequence + 1;
    }

    void drain_contiguous_locked() {
        while (true) {
            auto it = pending_.find(stats_.next_expected);
            if (it == pending_.end()) {
                break;
            }
            WalRecord record = std::move(it->second);
            pending_.erase(it);
            apply_locked(record);
        }
        stats_.buffered = pending_.size();
    }

    mutable std::mutex mutex_;
    ApplyCallback apply_;
    ReplayPolicy policy_;
    ReplayStats stats_;
    std::map<Sequence, WalRecord> pending_;
    std::map<Sequence, WalRecord> ordered_records_;
    bool finished_ = false;
};

inline std::vector<std::uint8_t> read_wal_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::system_error(errno, std::generic_category(),
                                "failed to open WAL for replay");
    }

    std::istreambuf_iterator<char> begin(input);
    std::istreambuf_iterator<char> end;
    std::vector<std::uint8_t> data(begin, end);
    if (input.bad()) {
        throw std::system_error(errno, std::generic_category(),
                                "failed to read WAL for replay");
    }
    return data;
}

template <typename Apply>
ReplayReport replay_wal_bytes(std::span<const std::uint8_t> data,
                               Apply&& apply,
                               ReplayPolicy policy = ReplayPolicy::ContiguousPrefix,
                               std::uint32_t max_payload_bytes =
                                   kDefaultMaxWalPayload) {
    WalReplayCoordinator coordinator(
        [&apply](const WalRecord& record) { apply(record); }, policy);

    ReplayReport report;
    std::size_t offset = 0;

    while (offset < data.size()) {
        WalRecord record;
        std::size_t consumed = 0;
        const FrameDecodeResult decode = decode_wal_frame(
            data.subspan(offset), record, consumed, max_payload_bytes);

        if (decode.error != FrameDecodeError::Ok) {
            report.stop_error = decode.error;
            report.trailing_bytes = data.size() - offset;
            break;
        }

        offset += consumed;
        report.valid_bytes += consumed;
        ++report.frames_decoded;
        coordinator.ingest(record);
    }

    coordinator.finish();
    report.stats = coordinator.stats();
    return report;
}

template <typename Apply>
ReplayReport replay_wal_file(const std::filesystem::path& path,
                             Apply&& apply,
                             ReplayPolicy policy = ReplayPolicy::ContiguousPrefix,
                             std::uint32_t max_payload_bytes =
                                 kDefaultMaxWalPayload) {
    const std::vector<std::uint8_t> data = read_wal_file(path);
    return replay_wal_bytes(std::span<const std::uint8_t>(data),
                            std::forward<Apply>(apply), policy, max_payload_bytes);
}

} // namespace sb

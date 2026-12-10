#pragma once

#include "ikev2/codec.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

namespace ikev2 {

class MemoryBudget {
public:
    explicit MemoryBudget(std::size_t limit_bytes = std::numeric_limits<std::size_t>::max())
        : limit_(limit_bytes) {}

    bool try_reserve(std::size_t bytes) noexcept {
        std::size_t current = used_.load(std::memory_order_relaxed);
        while (true) {
            if (current > limit_ || bytes > limit_ - current) {
                return false;
            }
            if (used_.compare_exchange_weak(current, current + bytes,
                                           std::memory_order_acq_rel,
                                           std::memory_order_relaxed)) {
                return true;
            }
        }
    }

    void release(std::size_t bytes) noexcept {
        used_.fetch_sub(bytes, std::memory_order_acq_rel);
    }

    std::size_t used() const noexcept { return used_.load(std::memory_order_acquire); }
    std::size_t limit() const noexcept { return limit_; }

private:
    std::atomic<std::size_t> used_{0};
    std::size_t limit_;
};

struct SkfView {
    ByteSpan header;
    ByteSpan body;
    std::uint16_t fragment_number = 0;
    std::uint16_t total_fragments = 0;
    ByteSpan protected_content;
};

inline Error parse_skf(const PayloadView& payload, SkfView& skf) {
    if (payload.type != payload_type::EncryptedFragment) {
        return Error::MissingFragmentPayload;
    }
    if (payload.body.size() < 4U) {
        return Error::SkfHeaderTruncated;
    }
    const Byte* cursor = payload.body.data();
    skf.header = payload.header;
    skf.body = payload.body;
    skf.fragment_number = load_be16(cursor);
    skf.total_fragments = load_be16(cursor + 2);
    skf.protected_content = payload.body.subspan(4U);

    if (skf.total_fragments == 0U) {
        return Error::SkfTotalInvalid;
    }
    if (skf.fragment_number == 0U || skf.fragment_number > skf.total_fragments) {
        return Error::SkfNumberInvalid;
    }
    return Error::Ok;
}

struct FragmentMessageView {
    IkeHeaderView header;
    PayloadView payload;
    SkfView skf;
};

inline Error parse_fragment_message(ByteSpan packet, const ParseOptions& options,
                                    FragmentMessageView& fragment_message) {
    MessageView message;
    const Error message_error = decode_message(packet, options, message);
    if (message_error != Error::Ok) {
        return message_error;
    }

    const PayloadView* skf_payload = nullptr;
    for (const PayloadView& payload : message.payloads) {
        if (payload.type == payload_type::EncryptedFragment) {
            if (skf_payload != nullptr) {
                return Error::ChainNextPayloadInvalid;
            }
            skf_payload = &payload;
        }
    }
    if (skf_payload == nullptr) {
        return Error::MissingFragmentPayload;
    }

    fragment_message.header = message.header;
    fragment_message.payload = *skf_payload;
    return parse_skf(*skf_payload, fragment_message.skf);
}

enum class TotalMismatchPolicy : std::uint8_t {
    Reject,
    RestartIfLarger,
    AlwaysRestart,
};

struct FragmentLimits {
    std::uint16_t max_total_fragments = 256;
    std::size_t max_chunk_bytes = 64U * 1024U;
    std::size_t max_group_bytes = 1U * 1024U * 1024U;
    std::size_t max_groups = 64;
    std::size_t max_session_bytes = 8U * 1024U * 1024U;
    std::chrono::milliseconds max_group_age{30000};
    TotalMismatchPolicy total_mismatch = TotalMismatchPolicy::RestartIfLarger;
};

struct FragmentGroupKey {
    std::uint64_t initiator_spi = 0;
    std::uint64_t responder_spi = 0;
    std::uint32_t message_id = 0;
    Byte flags = 0;

    bool operator==(const FragmentGroupKey& other) const noexcept {
        return initiator_spi == other.initiator_spi && responder_spi == other.responder_spi &&
               message_id == other.message_id && flags == other.flags;
    }
};

struct FragmentGroupKeyHash {
    std::size_t operator()(const FragmentGroupKey& key) const noexcept {
        std::uint64_t hash = key.initiator_spi;
        hash ^= key.responder_spi + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
        hash ^= static_cast<std::uint64_t>(key.message_id) + 0xbf58476d1ce4e5b9ULL +
                (hash << 6) + (hash >> 2);
        hash ^= static_cast<std::uint64_t>(key.flags) * 0x94d049bb133111ebULL;
        return static_cast<std::size_t>(hash);
    }
};

struct FragmentPart {
    std::uint16_t number = 0;
    std::vector<Byte> data;
};

struct ReassembledGroup {
    FragmentGroupKey key;
    std::uint16_t total_fragments = 0;
    std::vector<FragmentPart> parts;
    std::vector<Byte> merged;
};

enum class FragmentEvent : std::uint8_t {
    Accepted,
    Duplicate,
    Replaced,
    Completed,
};

struct FragmentOutput {
    FragmentEvent event = FragmentEvent::Accepted;
    std::uint16_t number = 0;
    std::uint16_t total_fragments = 0;
    std::size_t received_count = 0;
    bool complete = false;
    bool duplicate_conflict = false;
    std::shared_ptr<ReassembledGroup> completed;
};

struct FragmentStats {
    std::size_t groups = 0;
    std::size_t fragments = 0;
    std::size_t stored_bytes = 0;
    std::size_t session_limit = 0;
    std::size_t global_bytes = 0;
    std::size_t global_limit = 0;
};

using FragmentClock = std::chrono::steady_clock;
using FragmentTimePoint = FragmentClock::time_point;

class FragmentReassembler {
public:
    explicit FragmentReassembler(FragmentLimits limits = {},
                                 std::shared_ptr<MemoryBudget> global_budget = nullptr)
        : limits_(std::move(limits)), global_budget_(std::move(global_budget)) {}

    Error submit(const FragmentGroupKey& key, std::uint16_t fragment_number,
                 std::uint16_t total_fragments, ByteSpan chunk, FragmentOutput& output,
                 FragmentTimePoint now = FragmentClock::now()) {
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            return submit_locked(key, fragment_number, total_fragments, chunk, output, now);
        } catch (const std::bad_alloc&) {
            return Error::OutOfMemory;
        }
    }

    Error sweep(FragmentTimePoint now = FragmentClock::now()) {
        std::lock_guard<std::mutex> lock(mutex_);
        sweep_expired_locked(now);
        return Error::Ok;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : groups_) {
            release_bytes_locked(entry.second->bytes);
        }
        groups_.clear();
        used_bytes_ = 0;
    }

    FragmentStats stats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        FragmentStats result;
        result.groups = groups_.size();
        result.stored_bytes = used_bytes_;
        result.session_limit = limits_.max_session_bytes;
        for (const auto& entry : groups_) {
            result.fragments += entry.second->chunks.size();
        }
        if (global_budget_) {
            result.global_bytes = global_budget_->used();
            result.global_limit = global_budget_->limit();
        }
        return result;
    }

    const FragmentLimits& limits() const noexcept { return limits_; }

private:
    struct Group {
        FragmentGroupKey key;
        std::uint16_t total = 0;
        std::size_t bytes = 0;
        std::map<std::uint16_t, std::vector<Byte>> chunks;
        FragmentTimePoint last_activity;
    };

    struct ReservationGuard {
        FragmentReassembler* owner;
        std::size_t bytes;
        bool committed = false;

        ~ReservationGuard() {
            if (!committed) {
                owner->release_bytes_locked(bytes);
            }
        }
    };

    Error reserve_bytes_locked(std::size_t bytes) {
        if (limits_.max_session_bytes != 0U && used_bytes_ + bytes > limits_.max_session_bytes) {
            return Error::FragmentSessionBytesLimit;
        }
        if (global_budget_ != nullptr && !global_budget_->try_reserve(bytes)) {
            return Error::FragmentGlobalBytesLimit;
        }
        used_bytes_ += bytes;
        return Error::Ok;
    }

    void release_bytes_locked(std::size_t bytes) noexcept {
        used_bytes_ -= bytes;
        if (global_budget_ != nullptr) {
            global_budget_->release(bytes);
        }
    }

    void sweep_expired_locked(FragmentTimePoint now) {
        for (auto iterator = groups_.begin(); iterator != groups_.end();) {
            const Group& group = *iterator->second;
            if (now - group.last_activity > limits_.max_group_age) {
                release_bytes_locked(group.bytes);
                iterator = groups_.erase(iterator);
            } else {
                ++iterator;
            }
        }
    }

    Error complete_group_locked(const FragmentGroupKey& key, Group& group,
                                FragmentOutput& output) {
        for (std::size_t number = 1; number <= static_cast<std::size_t>(group.total); ++number) {
            const std::uint16_t number_key = static_cast<std::uint16_t>(number);
            if (group.chunks.find(number_key) == group.chunks.end()) {
                return Error::FragmentSequenceInvalid;
            }
        }

        auto completed = std::make_shared<ReassembledGroup>();
        completed->key = key;
        completed->total_fragments = group.total;
        completed->parts.reserve(group.chunks.size());
        std::size_t merged_size = 0;
        for (auto& entry : group.chunks) {
            merged_size += entry.second.size();
            completed->parts.push_back(FragmentPart{entry.first, std::move(entry.second)});
        }

        completed->merged.resize(merged_size);
        std::size_t offset = 0;
        for (const FragmentPart& part : completed->parts) {
            if (!part.data.empty()) {
                std::copy(part.data.begin(), part.data.end(),
                          completed->merged.begin() + static_cast<std::ptrdiff_t>(offset));
            }
            offset += part.data.size();
        }

        release_bytes_locked(group.bytes);
        output.event = FragmentEvent::Completed;
        output.complete = true;
        output.received_count = group.total;
        output.completed = std::move(completed);
        return Error::Ok;
    }

    Error insert_new_group_locked(const FragmentGroupKey& key, std::uint16_t number,
                                  std::uint16_t total, ByteSpan chunk, FragmentOutput& output,
                                  FragmentTimePoint now) {
        if (groups_.size() >= limits_.max_groups) {
            return Error::FragmentGroupLimit;
        }
        if (chunk.size() > limits_.max_group_bytes) {
            return Error::FragmentGroupBytesLimit;
        }
        const Error reservation_error = reserve_bytes_locked(chunk.size());
        if (reservation_error != Error::Ok) {
            return reservation_error;
        }
        ReservationGuard reservation{this, chunk.size(), false};

        auto group = std::make_unique<Group>();
        group->key = key;
        group->total = total;
        group->last_activity = now;
        group->bytes = chunk.size();
        group->chunks.emplace(number, std::vector<Byte>(chunk.begin(), chunk.end()));

        const std::uint16_t group_total = total;
        groups_.emplace(key, std::move(group));
        reservation.committed = true;

        output.number = number;
        output.total_fragments = total;
        output.received_count = 1;
        if (group_total == 1U) {
            auto iterator = groups_.find(key);
            const Error completion_error = complete_group_locked(key, *iterator->second, output);
            if (completion_error != Error::Ok) {
                return completion_error;
            }
            groups_.erase(iterator);
        }
        return Error::Ok;
    }

    Error submit_locked(const FragmentGroupKey& key, std::uint16_t fragment_number,
                        std::uint16_t total_fragments, ByteSpan chunk, FragmentOutput& output,
                        FragmentTimePoint now) {
        output = FragmentOutput{};
        output.number = fragment_number;
        output.total_fragments = total_fragments;

        if (fragment_number == 0U || total_fragments == 0U ||
            fragment_number > total_fragments) {
            return Error::SkfNumberInvalid;
        }
        if (total_fragments > limits_.max_total_fragments) {
            return Error::FragmentTotalTooLarge;
        }
        if (chunk.size() > limits_.max_chunk_bytes) {
            return Error::FragmentChunkTooLarge;
        }

        sweep_expired_locked(now);
        auto iterator = groups_.find(key);

        if (iterator == groups_.end()) {
            const Error insert_error =
                insert_new_group_locked(key, fragment_number, total_fragments, chunk, output, now);
            if (insert_error != Error::Ok) {
                return insert_error;
            }
            if (!output.complete) {
                output.event = FragmentEvent::Accepted;
            }
            return Error::Ok;
        }

        Group& group = *iterator->second;
        if (group.total != total_fragments) {
            const bool restart =
                limits_.total_mismatch == TotalMismatchPolicy::AlwaysRestart ||
                (limits_.total_mismatch == TotalMismatchPolicy::RestartIfLarger &&
                 total_fragments > group.total);
            if (!restart) {
                return Error::FragmentTotalMismatch;
            }
            release_bytes_locked(group.bytes);
            groups_.erase(iterator);
            output.event = FragmentEvent::Replaced;
            const Error insert_error =
                insert_new_group_locked(key, fragment_number, total_fragments, chunk, output, now);
            if (insert_error != Error::Ok) {
                return insert_error;
            }
            if (!output.complete) {
                output.event = FragmentEvent::Replaced;
            }
            return Error::Ok;
        }

        auto existing = group.chunks.find(fragment_number);
        if (existing != group.chunks.end()) {
            output.event = FragmentEvent::Duplicate;
            output.received_count = group.chunks.size();
            output.duplicate_conflict =
                existing->second.size() != chunk.size() ||
                !std::equal(existing->second.begin(), existing->second.end(), chunk.begin(),
                             chunk.end());
            return Error::Ok;
        }

        if (group.bytes + chunk.size() > limits_.max_group_bytes) {
            return Error::FragmentGroupBytesLimit;
        }
        const Error reservation_error = reserve_bytes_locked(chunk.size());
        if (reservation_error != Error::Ok) {
            return reservation_error;
        }
        ReservationGuard reservation{this, chunk.size(), false};
        group.chunks.emplace(fragment_number, std::vector<Byte>(chunk.begin(), chunk.end()));
        group.bytes += chunk.size();
        group.last_activity = now;
        reservation.committed = true;

        output.event = FragmentEvent::Accepted;
        output.received_count = group.chunks.size();

        if (group.chunks.size() == group.total) {
            const Error completion_error = complete_group_locked(key, group, output);
            if (completion_error != Error::Ok) {
                return completion_error;
            }
            groups_.erase(iterator);
        }
        return Error::Ok;
    }

    FragmentLimits limits_;
    std::shared_ptr<MemoryBudget> global_budget_;
    mutable std::mutex mutex_;
    std::unordered_map<FragmentGroupKey, std::unique_ptr<Group>, FragmentGroupKeyHash> groups_;
    std::size_t used_bytes_ = 0;
};

class FragmentSessionRegistry {
public:
    explicit FragmentSessionRegistry(FragmentLimits limits = {},
                                     std::size_t global_budget_bytes = 64U * 1024U * 1024U)
        : limits_(std::move(limits)),
          global_budget_(std::make_shared<MemoryBudget>(global_budget_bytes)) {}

    std::shared_ptr<FragmentReassembler> session(const std::string& session_id) {
        std::lock_guard<std::mutex> lock(map_mutex_);
        auto iterator = sessions_.find(session_id);
        if (iterator != sessions_.end()) {
            return iterator->second;
        }
        auto reassembler = std::make_shared<FragmentReassembler>(limits_, global_budget_);
        sessions_.emplace(session_id, reassembler);
        return reassembler;
    }

    bool remove(const std::string& session_id) {
        std::lock_guard<std::mutex> lock(map_mutex_);
        return sessions_.erase(session_id) != 0;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(map_mutex_);
        return sessions_.size();
    }

    std::shared_ptr<MemoryBudget> global_budget() const { return global_budget_; }

private:
    FragmentLimits limits_;
    std::shared_ptr<MemoryBudget> global_budget_;
    mutable std::mutex map_mutex_;
    std::unordered_map<std::string, std::shared_ptr<FragmentReassembler>> sessions_;
};

class FragmentPacketReceiver {
public:
    FragmentPacketReceiver(FragmentLimits limits = {}, ParseOptions parse_options = {},
                           std::shared_ptr<MemoryBudget> global_budget = nullptr)
        : parse_options_(parse_options), reassembler_(std::move(limits), std::move(global_budget)) {}

    Error submit_packet(ByteSpan packet, FragmentOutput& output) {
        FragmentMessageView fragment_message;
        const Error parse_error = parse_fragment_message(packet, parse_options_, fragment_message);
        if (parse_error != Error::Ok) {
            return parse_error;
        }
        const FragmentGroupKey key{
            fragment_message.header.initiator_spi,
            fragment_message.header.responder_spi,
            fragment_message.header.message_id,
            fragment_message.header.flags,
        };
        return reassembler_.submit(key, fragment_message.skf.fragment_number,
                                   fragment_message.skf.total_fragments,
                                   fragment_message.skf.protected_content, output);
    }

    FragmentReassembler& reassembler() noexcept { return reassembler_; }
    const FragmentReassembler& reassembler() const noexcept { return reassembler_; }

private:
    ParseOptions parse_options_;
    FragmentReassembler reassembler_;
};

} // namespace ikev2

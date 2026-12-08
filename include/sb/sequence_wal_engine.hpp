#pragma once

#include "sb/sequence_barrier.hpp"
#include "sb/wal_replay.hpp"
#include "sb/versioned_memtable.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

namespace sb {

struct SequenceWalEngineConfig {
    bool sync_wal = false;
    ReplayPolicy recovery_policy = ReplayPolicy::SortedAvailable;
    std::uint32_t max_payload_bytes = kDefaultMaxWalPayload;
};

struct SequenceSnapshot {
    Sequence sequence = 0;
    std::unordered_map<std::string, std::string> values;
};

class SequenceWalEngine;

struct RecoveryOutcome {
    std::unique_ptr<SequenceWalEngine> engine;
    ReplayReport report;
};

class SequenceWalEngine {
public:
    SequenceWalEngine(std::unique_ptr<IWalSink> sink,
                      SequenceWalEngineConfig config = {})
        : wal_(std::move(sink)), config_(config) {}

    static std::unique_ptr<SequenceWalEngine> open_file(
        const std::filesystem::path& path,
        SequenceWalEngineConfig config = {}) {
        return std::make_unique<SequenceWalEngine>(
            std::make_unique<FileWalSink>(path), config);
    }

    SequenceBarrier& barrier() noexcept {
        return barrier_;
    }

    const SequenceBarrier& barrier() const noexcept {
        return barrier_;
    }

    VersionedMemTable& memtable() noexcept {
        return memtable_;
    }

    const VersionedMemTable& memtable() const noexcept {
        return memtable_;
    }

    SequenceSnapshot read_snapshot() const {
        const Sequence snapshot = barrier_.visible();
        return SequenceSnapshot{snapshot, memtable_.materialize(snapshot)};
    }

    Sequence submit_put(std::string key, std::string value) {
        return submit_put_sequence(
            std::move(key),
            [value = std::move(value)](Sequence) -> const std::string& {
                return value;
            });
    }

    template <typename ValueFactory>
    Sequence submit_put_sequence(std::string key, ValueFactory make_value) {
        const Sequence sequence = barrier_.allocate();
        std::string value = make_value(sequence);
        WalRecord record{sequence, WalOp::Put, std::move(key), std::move(value)};
        return commit_record(std::move(record));
    }

    Sequence submit_delete(std::string key) {
        const Sequence sequence = barrier_.allocate();
        WalRecord record{sequence, WalOp::Delete, std::move(key), {}};
        return commit_record(std::move(record));
    }

    static RecoveryOutcome recover_from_file(
        const std::filesystem::path& path,
        SequenceWalEngineConfig config = {}) {
        auto engine = std::make_unique<SequenceWalEngine>(
            std::make_unique<FileWalSink>(path), config);

        ReplayReport report = replay_wal_file(
            path,
            [&](const WalRecord& record) {
                engine->memtable_.append(record);
            },
            config.recovery_policy,
            config.max_payload_bytes);

        engine->barrier_.reset(report.stats.max_sequence,
                               report.stats.max_sequence + kFirstSequence);
        return RecoveryOutcome{std::move(engine), std::move(report)};
    }

private:
    Sequence commit_record(WalRecord record) {
        const Sequence sequence = record.sequence;
        try {
            wal_.append(record, config_.sync_wal);
            memtable_.append(record);
            barrier_.publish(sequence);
        } catch (...) {
            barrier_.discard(sequence);
            throw;
        }
        return sequence;
    }

    SequenceBarrier barrier_;
    OrderedWalLog wal_;
    VersionedMemTable memtable_;
    SequenceWalEngineConfig config_;
};

} // namespace sb

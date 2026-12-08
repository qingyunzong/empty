#pragma once

#include "sb/wal_codec.hpp"

#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace sb {

class VersionedMemTable {
public:
    void append(WalRecord record) {
        auto entry = std::make_shared<const WalRecord>(std::move(record));
        std::unique_lock lock(mutex_);
        records_.push_back(std::move(entry));
    }

    std::size_t size() const {
        std::shared_lock lock(mutex_);
        return records_.size();
    }

    std::vector<WalRecord> all_records() const {
        std::vector<std::shared_ptr<const WalRecord>> entries;
        {
            std::shared_lock lock(mutex_);
            entries = records_;
        }

        std::vector<WalRecord> result;
        result.reserve(entries.size());
        for (const auto& entry : entries) {
            result.push_back(*entry);
        }
        return result;
    }

    std::vector<WalRecord> records_up_to(Sequence snapshot) const {
        std::vector<std::shared_ptr<const WalRecord>> entries;
        {
            std::shared_lock lock(mutex_);
            entries = records_;
        }

        std::vector<WalRecord> result;
        result.reserve(entries.size());
        for (const auto& entry : entries) {
            if (entry->sequence <= snapshot) {
                result.push_back(*entry);
            }
        }
        return result;
    }

    std::unordered_map<std::string, std::string> materialize(Sequence snapshot) const {
        struct Version {
            Sequence sequence = 0;
            bool deleted = false;
            std::string value;
        };

        std::vector<std::shared_ptr<const WalRecord>> entries;
        {
            std::shared_lock lock(mutex_);
            entries = records_;
        }

        std::unordered_map<std::string, Version> latest;
        latest.reserve(entries.size());

        for (const auto& entry : entries) {
            const WalRecord& record = *entry;
            if (record.sequence > snapshot) {
                continue;
            }

            auto it = latest.find(record.key);
            if (it == latest.end() || record.sequence > it->second.sequence) {
                latest[record.key] = Version{
                    record.sequence,
                    record.operation != WalOp::Put,
                    record.value,
                };
            }
        }

        std::unordered_map<std::string, std::string> state;
        state.reserve(latest.size());
        for (auto& [key, version] : latest) {
            if (!version.deleted) {
                state.emplace(std::move(key), std::move(version.value));
            }
        }
        return state;
    }

private:
    mutable std::shared_mutex mutex_;
    std::vector<std::shared_ptr<const WalRecord>> records_;
};

} // namespace sb

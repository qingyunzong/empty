#pragma once

#include "bcache/types.hpp"

#include <cstdint>
#include <map>
#include <vector>

namespace bcache {

class DirtyKeyScanner {
public:
    explicit DirtyKeyScanner(uint64_t lba_size_bytes = kDefaultLbaSizeBytes)
        : lba_size_bytes_(lba_size_bytes) {}

    uint64_t lba_size_bytes() const noexcept {
        return lba_size_bytes_;
    }

    void mark_dirty(Lba start_lba, uint64_t count) {
        if (count == 0) {
            throw BcacheError("dirty LBA range must be non-empty");
        }

        Lba merged_start = start_lba;
        Lba merged_finish = start_lba + count;

        auto iterator = intervals_.lower_bound(start_lba);
        if (iterator != intervals_.begin()) {
            auto previous = std::prev(iterator);
            const Lba previous_finish = previous->first + previous->second;
            if (previous_finish >= start_lba) {
                merged_start = previous->first;
                merged_finish = std::max(merged_finish, previous_finish);
                intervals_.erase(previous);
            }
        }

        iterator = intervals_.lower_bound(merged_start);
        while (iterator != intervals_.end() && iterator->first <= merged_finish) {
            merged_finish = std::max(merged_finish, iterator->first + iterator->second);
            iterator = intervals_.erase(iterator);
        }

        intervals_.emplace(merged_start, merged_finish - merged_start);
    }

    void clear_range(Lba start_lba, uint64_t count) {
        if (count == 0) {
            return;
        }
        const Lba clear_finish = start_lba + count;

        auto iterator = intervals_.lower_bound(start_lba);
        if (iterator != intervals_.begin()) {
            auto previous = std::prev(iterator);
            if (previous->first + previous->second > start_lba) {
                iterator = previous;
            }
        }

        while (iterator != intervals_.end() && iterator->first < clear_finish) {
            const Lba interval_start = iterator->first;
            const uint64_t interval_count = iterator->second;
            const Lba interval_finish = interval_start + interval_count;

            iterator = intervals_.erase(iterator);

            if (interval_start < start_lba) {
                intervals_.emplace(interval_start, start_lba - interval_start);
            }
            if (interval_finish > clear_finish) {
                intervals_.emplace(clear_finish, interval_finish - clear_finish);
            }
        }
    }

    std::vector<LbaRange> merged_ranges() const {
        std::vector<LbaRange> ranges;
        ranges.reserve(intervals_.size());
        for (const auto& [start_lba, count] : intervals_) {
            ranges.push_back(LbaRange{start_lba, count});
        }
        return ranges;
    }

    std::vector<LbaRange> take_batch(uint64_t max_bytes) const {
        std::vector<LbaRange> batch;
        if (max_bytes < lba_size_bytes_) {
            return batch;
        }

        uint64_t remaining_lbas = max_bytes / lba_size_bytes_;
        for (const auto& [start_lba, count] : intervals_) {
            const uint64_t taken = std::min(count, remaining_lbas);
            if (taken == 0) {
                break;
            }
            batch.push_back(LbaRange{start_lba, taken});
            remaining_lbas -= taken;
            if (remaining_lbas == 0) {
                break;
            }
        }
        return batch;
    }

    uint64_t dirty_lba_count() const noexcept {
        uint64_t total = 0;
        for (const auto& [start_lba, count] : intervals_) {
            (void)start_lba;
            total += count;
        }
        return total;
    }

    uint64_t dirty_bytes() const noexcept {
        return dirty_lba_count() * lba_size_bytes_;
    }

    size_t interval_count() const noexcept {
        return intervals_.size();
    }

    void clear() noexcept {
        intervals_.clear();
    }

private:
    uint64_t lba_size_bytes_;
    std::map<Lba, uint64_t> intervals_;
};

} // namespace bcache

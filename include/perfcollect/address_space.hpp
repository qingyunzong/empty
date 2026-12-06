#ifndef PERFCOLLECT_ADDRESS_SPACE_HPP
#define PERFCOLLECT_ADDRESS_SPACE_HPP

#include "perfcollect/perf_event.hpp"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace perfcollect {

struct AddressMapping {
    std::uint64_t start = 0;
    std::uint64_t end = 0;
    std::uint64_t pgoff = 0;
    std::uint32_t prot = 0;
    std::uint32_t flags = 0;
    std::uint64_t mapped_at = 0;
    std::string module;

    std::uint64_t length() const noexcept { return end - start; }
};

struct AddressResolution {
    const AddressMapping* mapping = nullptr;
    std::uint64_t offset = 0;
};

// An ordered, non-overlapping virtual-address interval tree. std::map provides
// the balanced tree; lookup is upper_bound(ip) followed by a range check.
//
// insert() is a replacement operation: any old coverage under the new mapping
// is clipped on the left/right or split into two pieces. remove() performs the
// same clipping without inserting a replacement.
class MappingIntervalTree {
public:
    bool insert(std::uint64_t start,
                std::uint64_t length,
                std::uint64_t pgoff,
                std::uint32_t prot,
                std::uint32_t flags,
                std::uint64_t mapped_at,
                std::string module) {
        if (length == 0U || length > UINT64_MAX - start) {
            return false;
        }
        const std::uint64_t end = start + length;

        std::vector<AddressMapping> clipped;
        cut(start, end, clipped);

        AddressMapping mapping;
        mapping.start = start;
        mapping.end = end;
        mapping.pgoff = pgoff;
        mapping.prot = prot;
        mapping.flags = flags;
        mapping.mapped_at = mapped_at;
        mapping.module = std::move(module);
        intervals_.emplace(start, std::move(mapping));

        for (const AddressMapping& piece : clipped) {
            intervals_.emplace(piece.start, piece);
        }
        return true;
    }

    bool remove(std::uint64_t start, std::uint64_t length) {
        if (length == 0U || length > UINT64_MAX - start) {
            return false;
        }
        const std::uint64_t end = start + length;
        std::vector<AddressMapping> clipped;
        cut(start, end, clipped);
        for (const AddressMapping& piece : clipped) {
            intervals_.emplace(piece.start, piece);
        }
        return true;
    }

    bool remove_containing(std::uint64_t address) {
        auto it = intervals_.upper_bound(address);
        if (it == intervals_.begin()) {
            return false;
        }
        --it;
        if (address < it->second.start || address >= it->second.end) {
            return false;
        }
        intervals_.erase(it);
        return true;
    }

    const AddressMapping* find(std::uint64_t address) const noexcept {
        auto it = intervals_.upper_bound(address);
        if (it == intervals_.begin()) {
            return nullptr;
        }
        --it;
        if (address < it->second.start || address >= it->second.end) {
            return nullptr;
        }
        return &it->second;
    }

    std::optional<AddressResolution> resolve(std::uint64_t address) const noexcept {
        const AddressMapping* mapping = find(address);
        if (mapping == nullptr) {
            return std::nullopt;
        }
        const std::uint64_t delta = address - mapping->start;
        if (delta > UINT64_MAX - mapping->pgoff) {
            return std::nullopt;
        }
        return AddressResolution{mapping, mapping->pgoff + delta};
    }

    std::size_t size() const noexcept { return intervals_.size(); }

    std::vector<AddressMapping> intervals() const {
        std::vector<AddressMapping> result;
        result.reserve(intervals_.size());
        for (const auto& entry : intervals_) {
            result.push_back(entry.second);
        }
        return result;
    }

    void clear() noexcept { intervals_.clear(); }

private:
    void cut(std::uint64_t begin,
             std::uint64_t end,
             std::vector<AddressMapping>& clipped) {
        auto it = intervals_.lower_bound(begin);
        if (it != intervals_.begin()) {
            auto previous = std::prev(it);
            if (previous->second.end > begin) {
                it = previous;
            }
        }

        while (it != intervals_.end() && it->first < end) {
            AddressMapping current = it->second;
            if (current.end <= begin) {
                ++it;
                continue;
            }
            if (current.start >= end) {
                break;
            }

            it = intervals_.erase(it);

            if (current.start < begin) {
                AddressMapping left = current;
                left.end = begin;
                clipped.push_back(std::move(left));
            }
            if (current.end > end) {
                AddressMapping right = current;
                const std::uint64_t delta = end - current.start;
                right.start = end;
                right.pgoff = saturating_add_u64(current.pgoff, delta);
                clipped.push_back(std::move(right));
            }
        }
    }

    std::map<std::uint64_t, AddressMapping> intervals_;
};

// The resolver applies MMAP2 records in the exact order emitted by
// OrderedEvents. A record with length == 0 or kMmapEntryRemoved removes the
// encompassing/range mapping; otherwise it replaces overlapping coverage.
class AddressSpaceResolver {
public:
    bool apply(const PerfEvent& event) {
        if (event.type != static_cast<std::uint32_t>(PerfRecordType::Mmap2)) {
            return false;
        }

        if (event.length == 0U) {
            return tree_.remove_containing(event.addr);
        }
        if ((event.flags & kMmapEntryRemoved) != 0U) {
            return tree_.remove(event.addr, event.length);
        }
        return tree_.insert(event.addr,
                            event.length,
                            event.pgoff,
                            event.prot,
                            event.flags,
                            event.timestamp,
                            event.name);
    }

    std::optional<AddressResolution> resolve(std::uint64_t ip) const noexcept {
        return tree_.resolve(ip);
    }

    const MappingIntervalTree& tree() const noexcept { return tree_; }
    MappingIntervalTree& tree() noexcept { return tree_; }

private:
    MappingIntervalTree tree_;
};

} // namespace perfcollect

#endif

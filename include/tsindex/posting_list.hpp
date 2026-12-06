#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

#include "tsindex/varint.hpp"

namespace tsindex {

// A fixed-size block of sorted TSIDs compressed independently with
// Delta-Varint (absolute first value + unsigned LEB128 deltas).
inline constexpr std::uint32_t kDefaultBlockSize = 128;

struct BlockInfo {
    std::uint64_t max_tsid = 0;  // Block Max TSID skip index
    std::uint32_t count = 0;
    std::uint32_t offset = 0;    // byte offset inside PostingList encoded buffer
    std::uint32_t length = 0;     // encoded byte length of this block
};

struct IteratorStats {
    std::uint64_t advance_calls = 0;
    std::uint64_t step_calls = 0;
    std::uint64_t blocks_decoded = 0;
    std::uint64_t blocks_skipped = 0;  // blocks bypassed via the max index
};

class PostingList;

// Forward iterator over a compressed PostingList. Only the block containing the
// current position is decompressed; `advance(target)` locates the candidate
// block through the Block Max skip index with exponential (galloping) probes
// followed by binary search, then binary-searches inside the decoded block.
// Method definitions follow PostingList because they touch its internals.
class PostingIterator {
public:
    PostingIterator() = default;
    PostingIterator(const PostingList& list, bool at_end);

    bool Valid() const;
    Tsid Value() const;
    void Next();

    // Move to the first TSID >= target. Returns true when such a value exists.
    // Calls on a single iterator are expected to use monotonically increasing
    // targets (the skip-pointer intersection pattern).
    bool Advance(Tsid target);

    const IteratorStats& Stats() const noexcept { return stats_; }

private:
    void LoadBlock(std::uint32_t block_index);

    // First block whose max_tsid >= target. Uses exponential probes from the
    // current block (galloping) and then binary search over BlockInfo entries;
    // encoded block payloads are never touched by this search.
    std::uint32_t FindBlockIndex(Tsid target) const;

    const PostingList* list_ = nullptr;
    std::uint32_t block_index_ = 0;
    std::uint32_t position_ = 0;
    std::vector<Tsid> block_values_;
    IteratorStats stats_;
};

// Immutable, block-compressed sorted posting list.
class PostingList {
public:
    PostingList() = default;

    // Compresses the given values. The input is sorted and de-duplicated
    // defensively so callers may pass builder output directly.
    explicit PostingList(std::vector<Tsid> values) {
        std::sort(values.begin(), values.end());
        values.erase(std::unique(values.begin(), values.end()), values.end());
        Encode(values);
    }

    PostingList(const PostingList&) = default;
    PostingList(PostingList&&) noexcept = default;
    PostingList& operator=(const PostingList&) = default;
    PostingList& operator=(PostingList&&) noexcept = default;

    bool empty() const noexcept { return size_ == 0; }

    std::size_t size() const noexcept { return size_; }

    std::size_t block_count() const noexcept { return blocks_.size(); }

    const std::vector<BlockInfo>& blocks() const noexcept { return blocks_; }

    std::size_t raw_bytes() const noexcept { return size_ * sizeof(Tsid); }

    std::size_t compressed_bytes() const noexcept { return data_.size(); }

    // Raw 8-byte-per-TSID storage divided by compressed bytes.
    double compression_ratio() const noexcept {
        if (data_.empty()) {
            return 1.0;
        }
        return static_cast<double>(raw_bytes()) /
               static_cast<double>(compressed_bytes());
    }

    PostingIterator begin() const { return PostingIterator(*this, false); }

    PostingIterator end() const { return PostingIterator(*this, true); }

    // First iterator positioned at the first TSID >= target.
    PostingIterator Find(Tsid target) const {
        PostingIterator it = begin();
        it.Advance(target);
        return it;
    }

    bool Contains(Tsid target) const {
        PostingIterator it = Find(target);
        return it.Valid() && it.Value() == target;
    }

    std::vector<Tsid> ToVector() const {
        std::vector<Tsid> result;
        result.reserve(size_);
        for (std::uint32_t i = 0; i < blocks_.size(); ++i) {
            std::vector<Tsid> block = DecodeBlock(i);
            result.insert(result.end(), block.begin(), block.end());
        }
        return result;
    }

    // Decode a single block. Used by PostingIterator and tests.
    std::vector<Tsid> DecodeBlock(std::uint32_t block_index) const {
        const BlockInfo& info = blocks_.at(block_index);
        const std::uint8_t* ptr = data_.data() + info.offset;
        const std::uint8_t* end = ptr + info.length;
        const std::uint64_t encoded_count = varint::DecodeU64(ptr, end);
        if (encoded_count != static_cast<std::uint64_t>(info.count)) {
            throw std::runtime_error("tsindex: block count mismatch");
        }
        const Tsid base = static_cast<Tsid>(varint::DecodeU64(ptr, end));
        std::vector<Tsid> values;
        values.reserve(static_cast<std::size_t>(info.count));
        Tsid current = base;
        values.push_back(current);
        for (std::uint32_t i = 1; i < info.count; ++i) {
            const std::uint64_t delta = varint::DecodeU64(ptr, end);
            current += static_cast<Tsid>(delta);
            values.push_back(current);
        }
        if (ptr != end) {
            throw std::runtime_error("tsindex: block length mismatch");
        }
        return values;
    }

private:
    void Encode(const std::vector<Tsid>& sorted_unique) {
        size_ = sorted_unique.size();
        blocks_.clear();
        data_.clear();
        if (size_ == 0) {
            return;
        }
        data_.reserve(sorted_unique.size() * 2U);
        for (std::size_t begin = 0; begin < sorted_unique.size();
             begin += kDefaultBlockSize) {
            const std::size_t remaining = sorted_unique.size() - begin;
            const std::uint32_t count = static_cast<std::uint32_t>(
                std::min<std::size_t>(remaining, kDefaultBlockSize));
            BlockInfo info;
            info.count = count;
            info.offset = static_cast<std::uint32_t>(data_.size());
            varint::EncodeU64(data_, static_cast<std::uint64_t>(count));
            varint::EncodeU64(data_, sorted_unique[begin]);
            Tsid previous = sorted_unique[begin];
            for (std::uint32_t i = 1; i < count; ++i) {
                const Tsid current =
                    sorted_unique[begin + static_cast<std::size_t>(i)];
                varint::EncodeU64(data_, static_cast<std::uint64_t>(current - previous));
                previous = current;
            }
            info.length = static_cast<std::uint32_t>(data_.size() - info.offset);
            info.max_tsid =
                sorted_unique[begin + static_cast<std::size_t>(count - 1U)];
            blocks_.push_back(info);
        }
    }

    std::vector<std::uint8_t> data_;
    std::vector<BlockInfo> blocks_;
    std::size_t size_ = 0;
};

// Process-wide empty list returned for lookups of absent postings.
inline const PostingList& EmptyPostingList() {
    static const PostingList empty;
    return empty;
}

inline PostingIterator::PostingIterator(const PostingList& list, bool at_end)
    : list_(&list) {
    if (at_end || list.blocks().empty()) {
        block_index_ = static_cast<std::uint32_t>(list.blocks().size());
        position_ = 0;
        return;
    }
    LoadBlock(0);
}

inline bool PostingIterator::Valid() const {
    return list_ != nullptr &&
           block_index_ < static_cast<std::uint32_t>(list_->blocks().size()) &&
           position_ < block_values_.size();
}

inline Tsid PostingIterator::Value() const {
    if (!Valid()) {
        throw std::out_of_range("tsindex: PostingIterator out of range");
    }
    return block_values_[static_cast<std::size_t>(position_)];
}

inline void PostingIterator::Next() {
    if (!Valid()) {
        return;
    }
    ++stats_.step_calls;
    ++position_;
    if (position_ < block_values_.size()) {
        return;
    }
    const std::uint32_t next_block = block_index_ + 1U;
    if (next_block < static_cast<std::uint32_t>(list_->blocks().size())) {
        LoadBlock(next_block);
    } else {
        block_index_ = static_cast<std::uint32_t>(list_->blocks().size());
        position_ = 0;
        block_values_.clear();
    }
}

inline bool PostingIterator::Advance(Tsid target) {
    ++stats_.advance_calls;
    if (!Valid()) {
        return false;
    }
    if (Value() >= target) {
        return true;
    }
    const std::uint32_t target_block = FindBlockIndex(target);
    const std::uint32_t block_count =
        static_cast<std::uint32_t>(list_->blocks().size());
    if (target_block >= block_count) {
        block_index_ = block_count;
        position_ = 0;
        block_values_.clear();
        return false;
    }
    if (target_block == block_index_) {
        const auto begin = block_values_.begin() +
                           static_cast<std::ptrdiff_t>(position_ + 1U);
        const auto it = std::lower_bound(begin, block_values_.end(), target);
        position_ = static_cast<std::uint32_t>(it - block_values_.begin());
        return position_ < block_values_.size();
    }
    stats_.blocks_skipped += target_block - block_index_ - 1U;
    LoadBlock(target_block);
    const auto it = std::lower_bound(block_values_.begin(),
                                     block_values_.end(), target);
    position_ = static_cast<std::uint32_t>(it - block_values_.begin());
    return position_ < block_values_.size();
}

inline void PostingIterator::LoadBlock(std::uint32_t block_index) {
    block_values_ = list_->DecodeBlock(block_index);
    block_index_ = block_index;
    position_ = 0;
    ++stats_.blocks_decoded;
}

inline std::uint32_t PostingIterator::FindBlockIndex(Tsid target) const {
    const std::vector<BlockInfo>& blocks = list_->blocks();
    const std::uint32_t count = static_cast<std::uint32_t>(blocks.size());
    if (count == 0) {
        return 0;
    }
    if (block_index_ >= count) {
        return count;
    }
    if (blocks[block_index_].max_tsid >= target) {
        return block_index_;
    }

    std::uint32_t low = block_index_ + 1U;
    std::uint32_t high = low;
    std::uint64_t gap = 1;
    while (high < count && blocks[high].max_tsid < target) {
        low = high + 1U;
        gap *= 2U;
        const std::uint64_t probe =
            static_cast<std::uint64_t>(block_index_) + gap;
        high = (probe >= static_cast<std::uint64_t>(count))
                   ? count
                   : static_cast<std::uint32_t>(probe);
    }
    if (high >= count) {
        return blocks[count - 1U].max_tsid >= target ? count - 1U : count;
    }
    while (low < high) {
        const std::uint32_t mid = low + (high - low) / 2U;
        if (blocks[mid].max_tsid >= target) {
            high = mid;
        } else {
            low = mid + 1U;
        }
    }
    return low;
}

}  // namespace tsindex

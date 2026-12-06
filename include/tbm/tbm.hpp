#ifndef TBM_TIDBITMAP_HPP
#define TBM_TIDBITMAP_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

namespace tbm {

using BlockNumber = std::uint32_t;
using OffsetNumber = std::uint32_t;

constexpr OffsetNumber kFirstOffsetNumber = 1;
constexpr std::size_t kChunkPages = 64;
constexpr BlockNumber kChunkPageMask =
    static_cast<BlockNumber>(kChunkPages - 1U);
constexpr std::size_t kDefaultMaxBytes = 64U * 1024U;
constexpr std::size_t kMapNodeAccountingBytes = 64U;

struct TID {
    BlockNumber block = 0;
    OffsetNumber offset = 0;

    bool operator==(const TID& other) const noexcept {
        return block == other.block && offset == other.offset;
    }
};

class OffsetBitmap {
public:
    OffsetBitmap() = default;
    explicit OffsetBitmap(std::vector<std::uint64_t> words) noexcept
        : words_(std::move(words)) {}

    bool empty() const noexcept { return words_.empty(); }
    std::size_t word_count() const noexcept { return words_.size(); }
    const std::vector<std::uint64_t>& words() const noexcept {
        return words_;
    }
    std::size_t capacity_bytes() const noexcept {
        return words_.capacity() * sizeof(std::uint64_t);
    }

    void set(OffsetNumber offset) {
        if (offset == kFirstOffsetNumber - 1U) {
            throw std::invalid_argument("OffsetNumber is one-based");
        }

        const std::size_t position = static_cast<std::size_t>(offset - 1U);
        const std::size_t word_index = position / 64U;
        const unsigned bit_index = static_cast<unsigned>(position % 64U);

        if (word_index >= words_.size()) {
            words_.resize(word_index + 1U, 0);
        }
        words_[word_index] |= std::uint64_t{1} << bit_index;
    }

    bool test(OffsetNumber offset) const noexcept {
        if (offset == 0) {
            return false;
        }

        const std::size_t position = static_cast<std::size_t>(offset - 1U);
        const std::size_t word_index = position / 64U;
        const unsigned bit_index = static_cast<unsigned>(position % 64U);
        if (word_index >= words_.size()) {
            return false;
        }
        return (words_[word_index] & (std::uint64_t{1} << bit_index)) != 0;
    }

    void merge(const OffsetBitmap& other) {
        if (other.words_.size() > words_.size()) {
            words_.resize(other.words_.size(), 0);
        }
        for (std::size_t index = 0; index < other.words_.size(); ++index) {
            words_[index] |= other.words_[index];
        }
    }

    static OffsetBitmap intersect(const OffsetBitmap& left,
                                   const OffsetBitmap& right) {
        const std::size_t word_count =
            std::min(left.words_.size(), right.words_.size());
        std::vector<std::uint64_t> words(word_count, 0);

        for (std::size_t index = 0; index < word_count; ++index) {
            words[index] = left.words_[index] & right.words_[index];
        }
        while (!words.empty() && words.back() == 0) {
            words.pop_back();
        }
        return OffsetBitmap(std::move(words));
    }

    std::vector<OffsetNumber> offsets() const {
        std::vector<OffsetNumber> result;
        for_each([&](OffsetNumber offset) { result.push_back(offset); });
        return result;
    }

    template <class Function>
    void for_each(Function function) const {
        for (std::size_t word_index = 0; word_index < words_.size();
             ++word_index) {
            std::uint64_t word = words_[word_index];
            unsigned bit = 0;
            while (word != 0) {
                if ((word & std::uint64_t{1}) != 0) {
                    const std::size_t position = word_index * 64U + bit;
                    function(static_cast<OffsetNumber>(position + 1U));
                }
                word >>= 1;
                ++bit;
            }
        }
    }

private:
    std::vector<std::uint64_t> words_;
};

struct LossyChunk {
    BlockNumber base = 0;
    std::uint64_t page_bits = 0;

    void set_page(BlockNumber block) noexcept {
        const BlockNumber local = block & kChunkPageMask;
        page_bits |= std::uint64_t{1} << static_cast<unsigned>(local);
    }

    bool has_page(BlockNumber block) const noexcept {
        const BlockNumber local = block & kChunkPageMask;
        return (page_bits &
                (std::uint64_t{1} << static_cast<unsigned>(local))) != 0;
    }

    std::size_t page_count() const noexcept {
        std::uint64_t bits = page_bits;
        std::size_t count = 0;
        while (bits != 0) {
            bits &= bits - 1;
            ++count;
        }
        return count;
    }
};

struct LossyRange {
    BlockNumber first = 0;
    BlockNumber last = 0;
};

struct ExactPage {
    OffsetBitmap offsets;
    bool recheck = false;
};

struct BitmapStats {
    std::size_t max_bytes = 0;
    std::size_t tracked_bytes = 0;
    std::size_t exact_pages = 0;
    std::size_t lossy_chunk_records = 0;
    std::size_t lossy_range_records = 0;
    std::uint64_t lossy_pages = 0;
    std::size_t recheck_exact_pages = 0;
    std::uint64_t downgrade_rounds = 0;
    std::uint64_t downgraded_exact_pages = 0;
    bool universal_lossy = false;
};

class TIDBitmap {
    using ExactPageMap = std::map<BlockNumber, ExactPage>;

public:
    explicit TIDBitmap(std::size_t max_bytes = kDefaultMaxBytes)
        : max_bytes_(max_bytes) {}

    TIDBitmap(const TIDBitmap&) = default;
    TIDBitmap(TIDBitmap&&) noexcept = default;
    TIDBitmap& operator=(const TIDBitmap&) = default;
    TIDBitmap& operator=(TIDBitmap&&) noexcept = default;
    ~TIDBitmap() = default;

    std::size_t max_bytes() const noexcept { return max_bytes_; }

    void set_max_bytes(std::size_t max_bytes) {
        max_bytes_ = max_bytes;
        enforce_budget();
    }

    void add(BlockNumber block, OffsetNumber offset,
             bool recheck = false) {
        OffsetBitmap bitmap;
        bitmap.set(offset);
        add_exact_bitmap(block, bitmap, recheck);
    }

    void add_exact_bitmap(BlockNumber block, const OffsetBitmap& bitmap,
                          bool recheck) {
        if (universal_lossy_ || bitmap.empty()) {
            return;
        }

        auto existing = exact_pages_.find(block);
        if (existing != exact_pages_.end()) {
            existing->second.offsets.merge(bitmap);
            existing->second.recheck =
                existing->second.recheck || recheck;
            enforce_budget();
            return;
        }

        if (lossy_covers(block)) {
            return;
        }

        ExactPage page;
        page.offsets = bitmap;
        page.recheck = recheck;
        exact_pages_.emplace(block, std::move(page));
        enforce_budget();
    }

    void mark_lossy(BlockNumber block) {
        if (universal_lossy_) {
            return;
        }

        auto exact = exact_pages_.find(block);
        if (exact != exact_pages_.end()) {
            exact_pages_.erase(exact);
        }
        add_lossy_block(block);
        enforce_budget();
    }

    void mark_universal_lossy() { make_universal_lossy(); }

    bool universal_lossy() const noexcept { return universal_lossy_; }

    bool has_exact_tid(BlockNumber block, OffsetNumber offset) const {
        auto exact = exact_pages_.find(block);
        if (exact == exact_pages_.end()) {
            return false;
        }
        return exact->second.offsets.test(offset);
    }

    bool page_is_lossy(BlockNumber block) const {
        return universal_lossy_ || lossy_covers(block);
    }

    std::size_t memory_bytes() const noexcept {
        std::size_t bytes = 0;
        bytes += exact_pages_.size() *
                 (sizeof(ExactPageMap::value_type) +
                  kMapNodeAccountingBytes);
        for (const auto& entry : exact_pages_) {
            bytes += entry.second.offsets.capacity_bytes();
        }
        bytes += chunks_.capacity() * sizeof(LossyChunk);
        bytes += ranges_.capacity() * sizeof(LossyRange);
        return bytes;
    }

    std::size_t exact_page_count() const noexcept {
        return exact_pages_.size();
    }

    std::size_t lossy_chunk_count() const noexcept {
        return chunks_.size();
    }

    std::size_t lossy_range_count() const noexcept {
        return ranges_.size();
    }

    std::uint64_t lossy_page_count() const noexcept {
        std::uint64_t count = 0;
        for (const LossyChunk& chunk : chunks_) {
            count += static_cast<std::uint64_t>(chunk.page_count());
        }
        for (const LossyRange& range : ranges_) {
            count += static_cast<std::uint64_t>(range.last) -
                     static_cast<std::uint64_t>(range.first) + 1U;
        }
        return count;
    }

    std::uint64_t downgrade_rounds() const noexcept {
        return downgrade_rounds_;
    }

    std::uint64_t downgraded_exact_pages() const noexcept {
        return downgraded_exact_pages_;
    }

    BitmapStats stats() const {
        BitmapStats result;
        result.max_bytes = max_bytes_;
        result.tracked_bytes = memory_bytes();
        result.exact_pages = exact_pages_.size();
        result.lossy_chunk_records = chunks_.size();
        result.lossy_range_records = ranges_.size();
        result.lossy_pages = lossy_page_count();
        for (const auto& entry : exact_pages_) {
            if (entry.second.recheck) {
                ++result.recheck_exact_pages;
            }
        }
        result.downgrade_rounds = downgrade_rounds_;
        result.downgraded_exact_pages = downgraded_exact_pages_;
        result.universal_lossy = universal_lossy_;
        return result;
    }

    class PageCursor {
    public:
        struct Page {
            BlockNumber block = 0;
            bool lossy = false;
            bool recheck = false;
            const OffsetBitmap* offsets = nullptr;
        };

        explicit PageCursor(const TIDBitmap& bitmap)
            : bitmap_(&bitmap),
              exact_it_(bitmap.exact_pages_.begin()),
              chunk_it_(bitmap.chunks_.begin()),
              range_it_(bitmap.ranges_.begin()) {}

        bool next(Page& page) {
            if (!lossy_primed_) {
                lossy_primed_ = true;
                advance_lossy_current();
            }

            const bool has_exact =
                exact_it_ != bitmap_->exact_pages_.end();
            const bool has_lossy = lossy_has_current_;
            if (!has_exact && !has_lossy) {
                return false;
            }

            bool choose_exact = true;
            if (has_exact && has_lossy) {
                choose_exact = exact_it_->first < lossy_current_block_;
            } else if (!has_exact) {
                choose_exact = false;
            }

            if (choose_exact) {
                const ExactPage& entry = exact_it_->second;
                current_page_.block = exact_it_->first;
                current_page_.lossy = false;
                current_page_.recheck = entry.recheck;
                current_page_.offsets = &entry.offsets;
                ++exact_it_;
            } else {
                current_page_.block = lossy_current_block_;
                current_page_.lossy = true;
                current_page_.recheck = true;
                current_page_.offsets = nullptr;
                advance_lossy_current();
            }

            page = current_page_;
            return true;
        }

    private:
        const TIDBitmap* bitmap_;
        ExactPageMap::const_iterator exact_it_;
        std::vector<LossyChunk>::const_iterator chunk_it_;
        std::vector<LossyRange>::const_iterator range_it_;
        unsigned next_chunk_bit_ = 0;
        BlockNumber lossy_current_block_ = 0;
        bool lossy_has_current_ = false;
        bool lossy_primed_ = false;
        bool range_active_ = false;
        std::uint64_t range_position_ = 0;
        Page current_page_{};

        void advance_lossy_current() {
            while (true) {
                if (range_it_ != bitmap_->ranges_.end()) {
                    const LossyRange& range = *range_it_;
                    if (!range_active_) {
                        range_position_ = static_cast<std::uint64_t>(range.first);
                        range_active_ = true;
                    }
                    if (range_position_ <=
                        static_cast<std::uint64_t>(range.last)) {
                        lossy_current_block_ =
                            static_cast<BlockNumber>(range_position_);
                        ++range_position_;
                        lossy_has_current_ = true;
                        return;
                    }
                    ++range_it_;
                    range_active_ = false;
                    continue;
                }

                if (chunk_it_ != bitmap_->chunks_.end()) {
                    const LossyChunk& chunk = *chunk_it_;
                    for (unsigned bit = next_chunk_bit_;
                         bit < static_cast<unsigned>(kChunkPages); ++bit) {
                        const std::uint64_t mask =
                            std::uint64_t{1} << bit;
                        if ((chunk.page_bits & mask) != 0) {
                            lossy_current_block_ =
                                chunk.base + static_cast<BlockNumber>(bit);
                            next_chunk_bit_ = bit + 1U;
                            lossy_has_current_ = true;
                            return;
                        }
                    }
                    ++chunk_it_;
                    next_chunk_bit_ = 0;
                    continue;
                }

                lossy_has_current_ = false;
                return;
            }
        }
    };

    PageCursor pages() const { return PageCursor(*this); }

private:
    std::size_t max_bytes_;
    ExactPageMap exact_pages_;
    std::vector<LossyChunk> chunks_;
    std::vector<LossyRange> ranges_;
    std::uint64_t downgrade_rounds_ = 0;
    std::uint64_t downgraded_exact_pages_ = 0;
    bool universal_lossy_ = false;

    static BlockNumber chunk_base(BlockNumber block) noexcept {
        return block - (block & kChunkPageMask);
    }

    bool lossy_covers(BlockNumber block) const {
        for (const LossyRange& range : ranges_) {
            if (range.first <= block && block <= range.last) {
                return true;
            }
        }

        const BlockNumber base = chunk_base(block);
        auto chunk = std::lower_bound(
            chunks_.begin(), chunks_.end(), base,
            [](const LossyChunk& candidate, BlockNumber value) {
                return candidate.base < value;
            });
        return chunk != chunks_.end() && chunk->base == base &&
               chunk->has_page(block);
    }

    void add_lossy_block(BlockNumber block) {
        for (const LossyRange& range : ranges_) {
            if (range.first <= block && block <= range.last) {
                return;
            }
        }

        if (!ranges_.empty()) {
            coarsen_lossy_to_range();
            if (ranges_.empty()) {
                ranges_.push_back(LossyRange{block, block});
            } else {
                ranges_.front().first =
                    std::min(ranges_.front().first, block);
                ranges_.front().last =
                    std::max(ranges_.front().last, block);
            }
            return;
        }

        const BlockNumber base = chunk_base(block);
        auto position = std::lower_bound(
            chunks_.begin(), chunks_.end(), base,
            [](const LossyChunk& candidate, BlockNumber value) {
                return candidate.base < value;
            });

        if (position != chunks_.end() && position->base == base) {
            position->set_page(block);
            return;
        }

        LossyChunk chunk;
        chunk.base = base;
        chunk.set_page(block);
        chunks_.insert(position, chunk);
    }

    void compact_lossy_vectors() {
        if (chunks_.capacity() > chunks_.size()) {
            std::vector<LossyChunk> compacted(chunks_);
            chunks_.swap(compacted);
        }
        if (ranges_.capacity() > ranges_.size()) {
            std::vector<LossyRange> compacted(ranges_);
            ranges_.swap(compacted);
        }
    }

    bool downgrade_largest_exact_page() {
        auto selected = exact_pages_.end();
        for (auto current = exact_pages_.begin();
             current != exact_pages_.end(); ++current) {
            if (selected == exact_pages_.end() ||
                current->second.offsets.capacity_bytes() >
                    selected->second.offsets.capacity_bytes() ||
                (current->second.offsets.capacity_bytes() ==
                     selected->second.offsets.capacity_bytes() &&
                 current->first < selected->first)) {
                selected = current;
            }
        }

        if (selected == exact_pages_.end()) {
            return false;
        }

        const BlockNumber block = selected->first;
        exact_pages_.erase(selected);
        add_lossy_block(block);
        ++downgraded_exact_pages_;
        return true;
    }

    void coarsen_lossy_to_range() {
        BlockNumber first = std::numeric_limits<BlockNumber>::max();
        BlockNumber last = 0;

        auto include_block = [&](BlockNumber block) noexcept {
            first = std::min(first, block);
            last = std::max(last, block);
        };

        for (const LossyChunk& chunk : chunks_) {
            std::uint64_t bits = chunk.page_bits;
            unsigned bit = 0;
            while (bits != 0) {
                if ((bits & std::uint64_t{1}) != 0) {
                    include_block(chunk.base +
                                  static_cast<BlockNumber>(bit));
                }
                bits >>= 1;
                ++bit;
            }
        }
        for (const LossyRange& range : ranges_) {
            include_block(range.first);
            include_block(range.last);
        }

        if (first == std::numeric_limits<BlockNumber>::max()) {
            return;
        }

        std::vector<LossyChunk>().swap(chunks_);
        std::vector<LossyRange>().swap(ranges_);
        ranges_.push_back(LossyRange{first, last});
    }

    void make_universal_lossy() {
        exact_pages_.clear();
        std::vector<LossyChunk>().swap(chunks_);
        std::vector<LossyRange>().swap(ranges_);
        universal_lossy_ = true;
    }

    void enforce_budget() {
        while (memory_bytes() > max_bytes_) {
            if (downgrade_largest_exact_page()) {
                ++downgrade_rounds_;
                continue;
            }

            compact_lossy_vectors();
            if (memory_bytes() <= max_bytes_) {
                return;
            }

            coarsen_lossy_to_range();
            compact_lossy_vectors();
            if (memory_bytes() <= max_bytes_) {
                return;
            }

            make_universal_lossy();
            return;
        }
    }
};

inline void append_exact_page(TIDBitmap& result,
                              const TIDBitmap::PageCursor::Page& page) {
    result.add_exact_bitmap(page.block, *page.offsets, page.recheck);
}

inline TIDBitmap TBMUnion(const TIDBitmap& left, const TIDBitmap& right,
                          std::size_t max_bytes) {
    TIDBitmap result(max_bytes);
    if (left.universal_lossy() || right.universal_lossy()) {
        result.mark_universal_lossy();
        return result;
    }

    auto left_cursor = left.pages();
    auto right_cursor = right.pages();
    TIDBitmap::PageCursor::Page left_page;
    TIDBitmap::PageCursor::Page right_page;
    bool has_left = left_cursor.next(left_page);
    bool has_right = right_cursor.next(right_page);

    while (has_left || has_right) {
        if (!has_right || (has_left && left_page.block < right_page.block)) {
            if (left_page.lossy) {
                result.mark_lossy(left_page.block);
            } else {
                append_exact_page(result, left_page);
            }
            has_left = left_cursor.next(left_page);
        } else if (!has_left || right_page.block < left_page.block) {
            if (right_page.lossy) {
                result.mark_lossy(right_page.block);
            } else {
                append_exact_page(result, right_page);
            }
            has_right = right_cursor.next(right_page);
        } else {
            if (left_page.lossy || right_page.lossy) {
                result.mark_lossy(left_page.block);
            } else {
                OffsetBitmap combined = *left_page.offsets;
                combined.merge(*right_page.offsets);
                result.add_exact_bitmap(
                    left_page.block, combined,
                    left_page.recheck || right_page.recheck);
            }
            has_left = left_cursor.next(left_page);
            has_right = right_cursor.next(right_page);
        }
    }

    return result;
}

inline TIDBitmap TBMUnion(const TIDBitmap& left,
                          const TIDBitmap& right) {
    return TBMUnion(left, right,
                    std::max(left.max_bytes(), right.max_bytes()));
}

inline TIDBitmap TBMIntersect(const TIDBitmap& left,
                              const TIDBitmap& right,
                              std::size_t max_bytes) {
    TIDBitmap result(max_bytes);

    if (left.universal_lossy() && right.universal_lossy()) {
        result.mark_universal_lossy();
        return result;
    }

    if (left.universal_lossy()) {
        auto cursor = right.pages();
        TIDBitmap::PageCursor::Page page;
        while (cursor.next(page)) {
            if (page.lossy) {
                result.mark_lossy(page.block);
            } else {
                result.add_exact_bitmap(page.block, *page.offsets, true);
            }
        }
        return result;
    }

    if (right.universal_lossy()) {
        auto cursor = left.pages();
        TIDBitmap::PageCursor::Page page;
        while (cursor.next(page)) {
            if (page.lossy) {
                result.mark_lossy(page.block);
            } else {
                result.add_exact_bitmap(page.block, *page.offsets, true);
            }
        }
        return result;
    }

    auto left_cursor = left.pages();
    auto right_cursor = right.pages();
    TIDBitmap::PageCursor::Page left_page;
    TIDBitmap::PageCursor::Page right_page;
    bool has_left = left_cursor.next(left_page);
    bool has_right = right_cursor.next(right_page);

    while (has_left && has_right) {
        if (left_page.block < right_page.block) {
            has_left = left_cursor.next(left_page);
        } else if (right_page.block < left_page.block) {
            has_right = right_cursor.next(right_page);
        } else {
            if (left_page.lossy && right_page.lossy) {
                result.mark_lossy(left_page.block);
            } else if (left_page.lossy && !right_page.lossy) {
                result.add_exact_bitmap(
                    left_page.block, *right_page.offsets,
                    true || right_page.recheck);
            } else if (!left_page.lossy && right_page.lossy) {
                result.add_exact_bitmap(
                    left_page.block, *left_page.offsets,
                    true || left_page.recheck);
            } else {
                OffsetBitmap intersection =
                    OffsetBitmap::intersect(*left_page.offsets,
                                           *right_page.offsets);
                if (!intersection.empty()) {
                    result.add_exact_bitmap(
                        left_page.block, intersection,
                        left_page.recheck || right_page.recheck);
                }
            }

            has_left = left_cursor.next(left_page);
            has_right = right_cursor.next(right_page);
        }
    }

    return result;
}

inline TIDBitmap TBMIntersect(const TIDBitmap& left,
                              const TIDBitmap& right) {
    return TBMIntersect(left, right,
                        std::max(left.max_bytes(), right.max_bytes()));
}

}  // namespace tbm

#endif

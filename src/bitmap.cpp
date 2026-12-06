#include "vmig/bitmap.hpp"

#include <bitset>
#include <stdexcept>

namespace vmig {

Bitmap::Bitmap(std::size_t page_count)
    : page_count_(page_count), words_((page_count + 63U) / 64U) {
    for (auto& word : words_) {
        word.store(0, std::memory_order_relaxed);
    }
}

std::size_t Bitmap::wordIndex(PageId page) const {
    if (static_cast<std::size_t>(page) >= page_count_) {
        throw std::out_of_range("bitmap page id is out of range");
    }
    return static_cast<std::size_t>(page) / 64U;
}

std::uint64_t Bitmap::bitMask(PageId page) {
    const unsigned bit = static_cast<unsigned>(static_cast<std::uint32_t>(page) % 64U);
    return std::uint64_t{1} << bit;
}

void Bitmap::set(PageId page) {
    const std::size_t index = wordIndex(page);
    words_[index].fetch_or(bitMask(page), std::memory_order_acq_rel);
}

bool Bitmap::test(PageId page) const {
    const std::size_t index = wordIndex(page);
    const std::uint64_t word = words_[index].load(std::memory_order_acquire);
    return (word & bitMask(page)) != 0;
}

void Bitmap::clear() {
    for (auto& word : words_) {
        word.store(0, std::memory_order_release);
    }
}

std::size_t Bitmap::count() const {
    std::size_t result = 0;
    for (const auto& word : words_) {
        result += static_cast<std::size_t>(std::bitset<64>(
            word.load(std::memory_order_acquire)).count());
    }
    return result;
}

bool Bitmap::allSet() const {
    if (page_count_ == 0) {
        return false;
    }

    const std::size_t full_words = page_count_ / 64U;
    for (std::size_t i = 0; i < full_words; ++i) {
        if (words_[i].load(std::memory_order_acquire) != ~std::uint64_t{0}) {
            return false;
        }
    }

    const unsigned remainder = static_cast<unsigned>(page_count_ % 64U);
    if (remainder != 0) {
        const std::uint64_t mask = (std::uint64_t{1} << remainder) - std::uint64_t{1};
        const std::uint64_t last = words_[full_words].load(std::memory_order_acquire);
        if ((last & mask) != mask) {
            return false;
        }
    }
    return true;
}

std::vector<PageId> Bitmap::takeAllAndClear() {
    std::vector<PageId> pages;
    pages.reserve(page_count_);

    for (std::size_t word_index = 0; word_index < words_.size(); ++word_index) {
        std::uint64_t bits = words_[word_index].exchange(0, std::memory_order_acq_rel);
        while (bits != 0) {
            unsigned bit = 0U;
            while ((bits & (std::uint64_t{1} << bit)) == 0U) {
                ++bit;
            }
            const std::size_t page = word_index * 64U + static_cast<std::size_t>(bit);
            if (page < page_count_) {
                pages.push_back(static_cast<PageId>(page));
            }
            bits &= bits - 1U;
        }
    }

    return pages;
}

DirtyBitmapDoubleBuffer::DirtyBitmapDoubleBuffer(std::size_t page_count)
    : front_(page_count), back_(page_count), active_(&front_) {}

void DirtyBitmapDoubleBuffer::markDirty(PageId page) {
    active_.load(std::memory_order_acquire)->set(page);
}

std::vector<PageId> DirtyBitmapDoubleBuffer::snapshotAndClear() {
    std::lock_guard<std::mutex> lock(exchange_mutex_);
    Bitmap* current = active_.load(std::memory_order_acquire);
    Bitmap* next = (current == &front_) ? &back_ : &front_;
    active_.store(next, std::memory_order_release);
    return current->takeAllAndClear();
}

const Bitmap& DirtyBitmapDoubleBuffer::activeBitmap() const {
    return *active_.load(std::memory_order_acquire);
}

} // namespace vmig

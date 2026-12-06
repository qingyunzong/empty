#pragma once

#include "vmig/types.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace vmig {

// Fixed-size, lock-free-for-marks atomic bitmap. Each word is cleared with an
// atomic exchange, so a snapshot cannot lose a mark racing with collection.
class Bitmap {
public:
    explicit Bitmap(std::size_t page_count = 0);

    void set(PageId page);
    bool test(PageId page) const;
    void clear();
    std::size_t count() const;
    bool allSet() const;

    // Atomically removes and returns every currently set page. Bits marked by
    // a concurrent writer after a word exchange remain in that zeroed word and
    // are returned by the next snapshot of this buffer.
    std::vector<PageId> takeAllAndClear();

    std::size_t pageCount() const noexcept { return page_count_; }

private:
    std::size_t wordIndex(PageId page) const;
    static std::uint64_t bitMask(PageId page);

    std::size_t page_count_;
    std::vector<std::atomic<std::uint64_t>> words_;
};

using DirtyBitmap = Bitmap;
using ReceivedBitmap = Bitmap;

// Double-buffered dirty log. Writers mark the active buffer; snapshotting
// exchanges active and standby and atomically drains the old active buffer.
class DirtyBitmapDoubleBuffer {
public:
    explicit DirtyBitmapDoubleBuffer(std::size_t page_count);

    void markDirty(PageId page);

    // Returns the complete set captured at the exchange boundary and resets
    // the returned buffer for its next turn as the active buffer.
    std::vector<PageId> snapshotAndClear();

    const Bitmap& activeBitmap() const;

private:
    Bitmap front_;
    Bitmap back_;
    std::atomic<Bitmap*> active_;
    std::mutex exchange_mutex_;
};

} // namespace vmig

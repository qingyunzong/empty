#pragma once

#include "vmig/bitmap.hpp"
#include "vmig/sha256.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace vmig {

struct PageFrame {
    PageId page_id = 0;
    bool zero_page = false;
    std::vector<std::uint8_t> data;

    std::size_t payloadBytes() const noexcept {
        return zero_page ? 0U : data.size();
    }
};

// Coherent in-process guest RAM. Every page has its own mutex so concurrent
// vCPU writers and migration readers can operate without tearing a page image.
class GuestMemory {
public:
    GuestMemory(std::size_t page_count, std::size_t page_size = kDefaultPageSize);

    std::size_t pageCount() const noexcept { return page_count_; }
    std::size_t pageSize() const noexcept { return page_size_; }
    std::size_t totalBytes() const noexcept { return memory_.size(); }

    void fillPattern(std::uint64_t seed);
    void zeroAll();
    void zeroPage(PageId page);
    void writeBytes(PageId page, std::size_t offset, const std::uint8_t* data,
                    std::size_t length);
    void writePattern(PageId page, std::uint64_t seed);

    void readPage(PageId page, std::uint8_t* output) const;
    bool readFrame(PageId page, PageFrame& frame) const;
    bool isZeroPage(PageId page) const;
    std::array<std::uint8_t, kSha256DigestSize> sha256Page(PageId page) const;

    std::unique_lock<std::mutex> lockPage(PageId page) const;
    const std::uint8_t* pageData(PageId page) const;

private:
    void validatePage(PageId page) const;

    std::size_t page_count_;
    std::size_t page_size_;
    std::vector<std::uint8_t> memory_;
    mutable std::vector<std::mutex> page_locks_;
};

// Destination RAM plus the authoritative received bitmap. Delivery is serialized
// per page and rechecks the bitmap under the delivery lock, making a late
// background frame unable to overwrite a page already fetched on demand.
class TargetMemory {
public:
    TargetMemory(std::size_t page_count, std::size_t page_size = kDefaultPageSize);

    GuestMemory& memory() noexcept { return memory_; }
    const GuestMemory& memory() const noexcept { return memory_; }
    ReceivedBitmap& receivedBitmap() noexcept { return received_; }
    const ReceivedBitmap& receivedBitmap() const noexcept { return received_; }

    bool isReceived(PageId page) const { return received_.test(page); }
    std::size_t receivedCount() const { return received_.count(); }
    bool allReceived() const { return received_.allSet(); }

    enum class DeliverResult { Delivered, AlreadyReceived };
    DeliverResult deliver(const PageFrame& frame);
    DeliverResult applyFrame(const PageFrame& frame);

    // Background-channel delivery. Returns false when received_bitmap already
    // contains the page and the stale/late packet was discarded.
    bool deliverBackground(const PageFrame& frame);

private:
    void applyFrameUnderLock(const PageFrame& frame);

private:
    GuestMemory memory_;
    ReceivedBitmap received_;
    std::vector<std::mutex> delivery_locks_;
};

} // namespace vmig

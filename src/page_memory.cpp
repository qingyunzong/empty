#include "vmig/page_memory.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace vmig {

namespace {

std::uint64_t splitMix64(std::uint64_t& state) {
    state += UINT64_C(0x9E3779B97F4A7C15);
    std::uint64_t value = state;
    value ^= value >> 30U;
    value *= UINT64_C(0xBF58476D1CE4E5B9);
    value ^= value >> 27U;
    value *= UINT64_C(0x94D049BB133111EB);
    value ^= value >> 31U;
    return value;
}

} // namespace

GuestMemory::GuestMemory(std::size_t page_count, std::size_t page_size)
    : page_count_(page_count),
      page_size_(page_size),
      memory_(page_count * page_size, 0U),
      page_locks_(page_count) {
    if (page_count == 0 || page_size == 0) {
        throw std::invalid_argument("GuestMemory requires non-zero page count and size");
    }
}

void GuestMemory::validatePage(PageId page) const {
    if (static_cast<std::size_t>(page) >= page_count_) {
        throw std::out_of_range("guest page id is out of range");
    }
}

std::unique_lock<std::mutex> GuestMemory::lockPage(PageId page) const {
    validatePage(page);
    return std::unique_lock<std::mutex>(page_locks_[static_cast<std::size_t>(page)]);
}

const std::uint8_t* GuestMemory::pageData(PageId page) const {
    validatePage(page);
    return memory_.data() + static_cast<std::size_t>(page) * page_size_;
}

void GuestMemory::zeroAll() {
    std::fill(memory_.begin(), memory_.end(), std::uint8_t{0});
}

void GuestMemory::zeroPage(PageId page) {
    auto lock = lockPage(page);
    std::fill_n(memory_.begin() + static_cast<std::ptrdiff_t>(
                    static_cast<std::size_t>(page) * page_size_),
                static_cast<std::ptrdiff_t>(page_size_), std::uint8_t{0});
}

void GuestMemory::writeBytes(PageId page, std::size_t offset,
                             const std::uint8_t* data, std::size_t length) {
    auto lock = lockPage(page);
    if (offset > page_size_ || length > page_size_ - offset) {
        throw std::out_of_range("page write exceeds page boundary");
    }
    if (length > 0 && data == nullptr) {
        throw std::invalid_argument("page write data is null");
    }
    std::memcpy(memory_.data() + static_cast<std::size_t>(page) * page_size_ + offset,
                data, length);
}

void GuestMemory::fillPattern(std::uint64_t seed) {
    for (PageId page = 0; static_cast<std::size_t>(page) < page_count_; ++page) {
        writePattern(page, seed);
    }
}

void GuestMemory::writePattern(PageId page, std::uint64_t seed) {
    auto lock = lockPage(page);
    std::uint64_t random_state =
        seed ^ (static_cast<std::uint64_t>(page) * UINT64_C(0x9E3779B97F4A7C15));
    std::uint8_t* base = memory_.data() + static_cast<std::size_t>(page) * page_size_;

    for (std::size_t offset = 0; offset < page_size_; offset += sizeof(std::uint64_t)) {
        const std::uint64_t value = splitMix64(random_state);
        std::uint8_t bytes[sizeof(std::uint64_t)]{};
        std::memcpy(bytes, &value, sizeof(value));
        const std::size_t chunk = std::min(page_size_ - offset, sizeof(std::uint64_t));
        std::memcpy(base + offset, bytes, chunk);
    }
}

void GuestMemory::readPage(PageId page, std::uint8_t* output) const {
    auto lock = lockPage(page);
    if (output == nullptr) {
        throw std::invalid_argument("page output is null");
    }
    std::memcpy(output, pageData(page), page_size_);
}

bool GuestMemory::readFrame(PageId page, PageFrame& frame) const {
    auto lock = lockPage(page);
    const std::uint8_t* base = pageData(page);

    bool zero = true;
    for (std::size_t i = 0; i < page_size_; ++i) {
        if (base[i] != 0U) {
            zero = false;
            break;
        }
    }

    frame.page_id = page;
    frame.zero_page = zero;
    if (zero) {
        frame.data.clear();
    } else {
        frame.data.resize(page_size_);
        std::memcpy(frame.data.data(), base, page_size_);
    }
    return true;
}

bool GuestMemory::isZeroPage(PageId page) const {
    auto lock = lockPage(page);
    const std::uint8_t* base = pageData(page);
    for (std::size_t i = 0; i < page_size_; ++i) {
        if (base[i] != 0U) {
            return false;
        }
    }
    return true;
}

std::array<std::uint8_t, kSha256DigestSize> GuestMemory::sha256Page(PageId page) const {
    auto lock = lockPage(page);
    Sha256 hasher;
    hasher.update(pageData(page), page_size_);
    std::array<std::uint8_t, kSha256DigestSize> digest{};
    hasher.finalize(digest);
    return digest;
}

TargetMemory::TargetMemory(std::size_t page_count, std::size_t page_size)
    : memory_(page_count, page_size), received_(page_count), delivery_locks_(page_count) {}

TargetMemory::DeliverResult TargetMemory::deliver(const PageFrame& frame) {
    if (static_cast<std::size_t>(frame.page_id) >= memory_.pageCount()) {
        throw std::out_of_range("received page id is out of range");
    }

    std::lock_guard<std::mutex> delivery_lock(
        delivery_locks_[static_cast<std::size_t>(frame.page_id)]);

    if (received_.test(frame.page_id)) {
        return DeliverResult::AlreadyReceived;
    }

    applyFrameUnderLock(frame);
    return DeliverResult::Delivered;
}

TargetMemory::DeliverResult TargetMemory::applyFrame(const PageFrame& frame) {
    if (static_cast<std::size_t>(frame.page_id) >= memory_.pageCount()) {
        throw std::out_of_range("received page id is out of range");
    }

    std::lock_guard<std::mutex> delivery_lock(
        delivery_locks_[static_cast<std::size_t>(frame.page_id)]);
    applyFrameUnderLock(frame);
    return DeliverResult::Delivered;
}

void TargetMemory::applyFrameUnderLock(const PageFrame& frame) {
    if (frame.zero_page) {
        memory_.zeroPage(frame.page_id);
    } else {
        if (frame.data.size() != memory_.pageSize()) {
            throw std::invalid_argument("non-zero page frame has an invalid payload size");
        }
        memory_.writeBytes(frame.page_id, 0, frame.data.data(), frame.data.size());
    }
    received_.set(frame.page_id);
}

bool TargetMemory::deliverBackground(const PageFrame& frame) {
    return deliver(frame) == DeliverResult::Delivered;
}

} // namespace vmig

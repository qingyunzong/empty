#pragma once

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace kfifo {

// One contiguous physical fragment of a (possibly wrap-around) ring view.
template <typename T>
class SegmentT {
public:
    SegmentT() = default;
    SegmentT(T* data, std::size_t length) : data_(data), length_(length) {}

    T* data() const noexcept { return data_; }
    std::size_t size() const noexcept { return length_; }
    bool empty() const noexcept { return length_ == 0; }

    T* begin() const noexcept { return data_; }
    T* end() const noexcept { return data_ + length_; }

    T& operator[](std::size_t index) const noexcept {
        assert(index < length_);
        return data_[index];
    }

private:
    T* data_ = nullptr;
    std::size_t length_ = 0;
};

using Segment = SegmentT<std::byte>;
using ConstSegment = SegmentT<const std::byte>;

// Scatter-gather view over at most two contiguous segments. The view never
// owns memory: it references the backing ring storage and stays valid until
// the corresponding commit/consume call (or the ring is reset).
template <typename T>
class ScatterViewT {
public:
    using SegmentType = SegmentT<T>;

    ScatterViewT() = default;

    ScatterViewT(T* first, std::size_t first_len, T* second,
                 std::size_t second_len)
        : segments_{SegmentType(first, first_len),
                    SegmentType(second, second_len)},
          size_(first_len + second_len) {}

    // View over a single contiguous (possibly empty) fragment.
    ScatterViewT(T* data, std::size_t length) : ScatterViewT(data, length, nullptr, 0) {}

    const SegmentType& segment(std::size_t index) const noexcept {
        assert(index < 2);
        return segments_[index];
    }

    std::size_t segments_count() const noexcept {
        return (segments_[0].empty() ? 0U : 1U) + (segments_[1].empty() ? 0U : 1U);
    }

    bool empty() const noexcept { return size_ == 0; }
    std::size_t size() const noexcept { return size_; }

    // Logical byte offset across both fragments.
    T* at(std::size_t offset) const noexcept {
        assert(offset < size_);
        if (offset < segments_[0].size()) {
            return segments_[0].data() + offset;
        }
        return segments_[1].data() + (offset - segments_[0].size());
    }

    T& operator[](std::size_t offset) const noexcept { return *at(offset); }

    // New view with the first `bytes_to_drop` logical bytes removed.
    ScatterViewT<T> drop_prefix(std::size_t bytes_to_drop) const noexcept {
        assert(bytes_to_drop <= size_);
        std::size_t remaining = bytes_to_drop;
        T* first = segments_[0].data();
        std::size_t first_len = segments_[0].size();
        T* second = segments_[1].data();
        std::size_t second_len = segments_[1].size();

        if (remaining >= first_len) {
            remaining -= first_len;
            first = second;
            first_len = second_len;
            second = nullptr;
            second_len = 0;
        }
        if (remaining > 0) {
            first += remaining;
            first_len -= remaining;
        }
        return ScatterViewT<T>(first, first_len, second, second_len);
    }

private:
    std::array<SegmentType, 2> segments_{};
    std::size_t size_ = 0;
};

using MutableScatterView = ScatterViewT<std::byte>;
using ConstScatterView = ScatterViewT<const std::byte>;

// Fill a writable view from a contiguous source buffer. Returns false if
// `source_len` exceeds the view capacity; nothing is copied in that case.
inline bool copy_in(const MutableScatterView& destination, const void* source,
                    std::size_t source_len) noexcept {
    if (source_len > destination.size()) {
        return false;
    }
    auto* cursor = static_cast<const std::byte*>(source);
    std::size_t remaining = source_len;
    for (std::size_t i = 0; i < 2 && remaining > 0; ++i) {
        const Segment& seg = destination.segment(i);
        const std::size_t chunk = seg.size() < remaining ? seg.size() : remaining;
        if (chunk > 0) {
            std::memcpy(seg.data(), cursor, chunk);
            cursor += chunk;
            remaining -= chunk;
        }
    }
    return true;
}

// Copy a (sub-)view into a contiguous destination buffer. Returns false if
// the destination is too small; nothing is copied in that case.
inline bool copy_out(void* destination, std::size_t destination_len,
                     const ConstScatterView& source) noexcept {
    if (destination_len < source.size()) {
        return false;
    }
    auto* cursor = static_cast<std::byte*>(destination);
    std::size_t remaining = source.size();
    for (std::size_t i = 0; i < 2 && remaining > 0; ++i) {
        const ConstSegment& seg = source.segment(i);
        const std::size_t chunk = seg.size() < remaining ? seg.size() : remaining;
        if (chunk > 0) {
            std::memcpy(cursor, seg.data(), chunk);
            cursor += chunk;
            remaining -= chunk;
        }
    }
    return true;
}

static_assert(std::is_copy_constructible<ConstScatterView>::value,
              "scatter views must be cheap copyable value types");

}  // namespace kfifo

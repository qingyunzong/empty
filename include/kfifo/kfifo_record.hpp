#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>

#include "kfifo_bytes.hpp"
#include "kfifo_span.hpp"

namespace kfifo {

namespace detail {

// Fixed-width, little-endian length-prefix policy. The width is selected at
// compile time (1, 2 or 4 bytes); the stored value always counts payload
// bytes only and excludes the header itself.
template <std::size_t Width>
struct HeaderTraits;

template <>
struct HeaderTraits<1> {
    using Type = std::uint8_t;
    static constexpr std::size_t kSize = 1;
    static constexpr std::uint32_t kMaxPayload =
        static_cast<std::uint32_t>(std::numeric_limits<Type>::max());

    static void encode(std::byte* destination, std::uint32_t payload_length) {
        destination[0] = static_cast<std::byte>(payload_length & 0xFFU);
    }
    static std::uint32_t decode(const std::byte* source) {
        return static_cast<std::uint32_t>(source[0]);
    }
};

template <>
struct HeaderTraits<2> {
    using Type = std::uint16_t;
    static constexpr std::size_t kSize = 2;
    static constexpr std::uint32_t kMaxPayload =
        static_cast<std::uint32_t>(std::numeric_limits<Type>::max());

    static void encode(std::byte* destination, std::uint32_t payload_length) {
        destination[0] = static_cast<std::byte>(payload_length & 0xFFU);
        destination[1] = static_cast<std::byte>((payload_length >> 8) & 0xFFU);
    }
    static std::uint32_t decode(const std::byte* source) {
        return static_cast<std::uint32_t>(source[0]) |
               (static_cast<std::uint32_t>(source[1]) << 8);
    }
};

template <>
struct HeaderTraits<4> {
    using Type = std::uint32_t;
    static constexpr std::size_t kSize = 4;
    // A full 4 GiB frame can never fit the ring anyway; cap at what the
    // free-space arithmetic can represent without overflow.
    static constexpr std::uint32_t kMaxPayload =
        std::numeric_limits<std::uint32_t>::max() - kSize;

    static void encode(std::byte* destination, std::uint32_t payload_length) {
        destination[0] = static_cast<std::byte>(payload_length & 0xFFU);
        destination[1] = static_cast<std::byte>((payload_length >> 8) & 0xFFU);
        destination[2] = static_cast<std::byte>((payload_length >> 16) & 0xFFU);
        destination[3] = static_cast<std::byte>((payload_length >> 24) & 0xFFU);
    }
    static std::uint32_t decode(const std::byte* source) {
        return static_cast<std::uint32_t>(source[0]) |
               (static_cast<std::uint32_t>(source[1]) << 8) |
               (static_cast<std::uint32_t>(source[2]) << 16) |
               (static_cast<std::uint32_t>(source[3]) << 24);
    }
};

}  // namespace detail

// Variable-length record ring layered on KfifoBytes.
//
// Every record is stored as [HeaderWidth length prefix][payload], the whole
// frame being all-or-nothing: if header+payload do not fit, the push fails
// without touching the ring (no half-written records are ever visible).
// The length prefix itself may straddle the physical end of the backing
// array; all framing uses the two-segment scatter-gather views.
//
// Threading contract is identical to KfifoBytes: one producer thread, one
// consumer thread, acquire/release only.
template <std::size_t HeaderBytes = 2>
class KfifoRecord {
    using Traits = detail::HeaderTraits<HeaderBytes>;

public:
    static constexpr std::size_t kHeaderSize = Traits::kSize;
    static constexpr std::uint32_t kMaxPayloadLength = Traits::kMaxPayload;

    explicit KfifoRecord(std::size_t capacity) : bytes_(capacity) {}

    KfifoRecord(const KfifoRecord&) = delete;
    KfifoRecord& operator=(const KfifoRecord&) = delete;
    KfifoRecord(KfifoRecord&&) = delete;
    KfifoRecord& operator=(KfifoRecord&&) = delete;

    std::size_t capacity() const noexcept { return bytes_.capacity(); }
    bool empty() const noexcept { return bytes_.empty(); }
    std::size_t byte_size() const noexcept { return bytes_.size(); }

    // Producer side -------------------------------------------------------

    // Append one complete record. Zero-length payloads are legal.
    bool push_record(const void* payload, std::size_t payload_length) noexcept {
        if (payload_length > kMaxPayloadLength) {
            return false;
        }
        const std::size_t frame_length = kHeaderSize + payload_length;
        const std::uint32_t head = bytes_.in_.load(std::memory_order_relaxed);
        const std::uint32_t tail = bytes_.out_.load(std::memory_order_acquire);
        const std::uint32_t free_space =
            (bytes_.mask_ + 1U) - (head - tail);
        if (frame_length > free_space) {
            return false;
        }

        std::byte header[kHeaderSize];
        Traits::encode(header, static_cast<std::uint32_t>(payload_length));
        MutableScatterView view = bytes_.write_view(head, frame_length);
        bool header_ok = copy_in(view, header, kHeaderSize);
        assert(header_ok);
        (void)header_ok;
        if (payload_length > 0) {
            MutableScatterView payload_view = view.drop_prefix(kHeaderSize);
            bool payload_ok =
                copy_in(payload_view, payload, payload_length);
            assert(payload_ok);
            (void)payload_ok;
        }
        bytes_.publish(head, frame_length);
        return true;
    }

    // Zero-copy producer reservation. The returned view covers payload bytes
    // only; the length prefix has already been accounted for and is written
    // atomically together with the payload at commit time. An empty view
    // signals insufficient space (nothing reserved).
    MutableScatterView reserve_record(std::size_t payload_length) noexcept {
        if (payload_length > kMaxPayloadLength) {
            return MutableScatterView{};
        }
        const std::size_t frame_length = kHeaderSize + payload_length;
        const std::uint32_t head = bytes_.in_.load(std::memory_order_relaxed);
        const std::uint32_t tail = bytes_.out_.load(std::memory_order_acquire);
        const std::uint32_t free_space =
            (bytes_.mask_ + 1U) - (head - tail);
        if (frame_length > free_space) {
            return MutableScatterView{};
        }

        MutableScatterView frame_view = bytes_.write_view(head, frame_length);
        std::byte header[kHeaderSize];
        Traits::encode(header, static_cast<std::uint32_t>(payload_length));
        bool header_ok = copy_in(frame_view, header, kHeaderSize);
        assert(header_ok);
        (void)header_ok;
        return frame_view.drop_prefix(kHeaderSize);
    }

    void commit_record(std::size_t payload_length) noexcept {
        bytes_.commit_write(kHeaderSize + payload_length);
    }

    void commit_record(const MutableScatterView& reserved_payload) noexcept {
        commit_record(reserved_payload.size());
    }

    // Reservation cancellation: no bytes were published, so there is nothing
    // to roll back. Kept for API symmetry/readability.
    void cancel_record() noexcept {}

    // Consumer side -------------------------------------------------------

    // Payload length of the next record, or a negative value when the ring
    // is empty (-1) or does not yet hold a complete frame (-2). A well
    // behaved producer (all-or-nothing pushes) makes -2 unreachable; it is
    // still reported defensively instead of reading out of bounds.
    long peek_length() const noexcept {
        const std::uint32_t head = bytes_.in_.load(std::memory_order_acquire);
        const std::uint32_t tail = bytes_.out_.load(std::memory_order_relaxed);
        const std::uint32_t used = head - tail;
        if (used == 0U) {
            return -1;
        }
        if (used < static_cast<std::uint32_t>(kHeaderSize)) {
            return -2;
        }
        const ConstScatterView header_view = bytes_.read_view(tail, kHeaderSize);
        std::byte header[kHeaderSize];
        bool ok = copy_out(header, kHeaderSize, header_view);
        assert(ok);
        (void)ok;
        const std::uint32_t payload_length = Traits::decode(header);
        if (static_cast<std::uint64_t>(kHeaderSize) + payload_length > used) {
            return -2;
        }
        return static_cast<long>(payload_length);
    }

    // Read-only two-segment view over the next record's payload without
    // consuming it. Empty view when no complete record is available.
    ConstScatterView peek_record() const noexcept {
        const long length = peek_length();
        if (length < 0) {
            return ConstScatterView{};
        }
        const std::uint32_t tail = bytes_.out_.load(std::memory_order_relaxed);
        return bytes_.read_view(tail + static_cast<std::uint32_t>(kHeaderSize),
                                static_cast<std::size_t>(length));
    }

    void consume_record(std::size_t payload_length) noexcept {
        bytes_.consume_read(kHeaderSize + payload_length);
    }

    void consume_record(const ConstScatterView& payload_view) noexcept {
        consume_record(payload_view.size());
    }

    // Drop the next record (header+payload). Returns false when empty.
    bool skip_record() noexcept {
        const long length = peek_length();
        if (length < 0) {
            return false;
        }
        consume_record(static_cast<std::size_t>(length));
        return true;
    }

    // Drop up to `max_count` complete records. Returns the number skipped.
    std::size_t skip_records(std::size_t max_count) noexcept {
        std::size_t skipped = 0;
        while (skipped < max_count && skip_record()) {
            ++skipped;
        }
        return skipped;
    }

    // Copy the next record's payload into `destination`. Returns the payload
    // length, 0 for an empty ring (a genuine zero-length record is reported
    // via peek_length()/peek_record() instead), or the negative
    // peek_length() error codes. The record stays queued when the buffer is
    // too small (-3), so callers can retry with a larger buffer.
    long pop_record(void* destination, std::size_t destination_length) noexcept {
        const long length = peek_length();
        if (length <= 0) {
            return length;
        }
        if (static_cast<std::size_t>(length) > destination_length) {
            return -3;
        }
        const ConstScatterView view = peek_record();
        bool ok = copy_out(destination, destination_length, view);
        assert(ok);
        (void)ok;
        consume_record(view.size());
        return length;
    }

    // Apply `visitor` to each queued record's read-only payload view and
    // consume it when the visitor returns true; stop (keeping the record and
    // everything after it) when it returns false. Returns records consumed.
    // The release on `out` happens once for the whole batch.
    std::size_t drain(const std::function<bool(ConstScatterView)>& visitor) {
        std::size_t consumed_frames = 0;
        while (true) {
            const long length = peek_length();
            if (length < 0) {
                break;
            }
            const ConstScatterView view = peek_record();
            if (!visitor(view)) {
                break;
            }
            bytes_.consume_read(kHeaderSize + view.size());
            ++consumed_frames;
        }
        return consumed_frames;
    }

    void reset() noexcept { bytes_.reset(); }
    void clear() noexcept { bytes_.clear(); }

    // Test helper: position the byte ring near the 2^32 wrap boundary.
    void debug_reset_at(std::uint32_t new_out, std::uint32_t used) noexcept {
        bytes_.debug_reset_at(new_out, used);
    }

    KfifoBytes& bytes() noexcept { return bytes_; }
    const KfifoBytes& bytes() const noexcept { return bytes_; }

private:
    KfifoBytes bytes_;
};

}  // namespace kfifo

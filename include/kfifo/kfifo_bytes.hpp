#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

#include "kfifo_span.hpp"

namespace kfifo {

template <std::size_t HeaderBytes>
class KfifoRecord;

// Lock-free SPSC byte ring in the style of the kernel kfifo.
//
// * Capacity is fixed at construction time and must be a power of two and
//   no larger than 2^31 bytes (so every in/out delta fits in uint32_t).
// * The 32-bit producer (`in`) and consumer (`out`) indices keep growing
//   monotonically and are allowed to wrap naturally at 2^32. They are only
//   folded onto the physical slot with `index & mask`.
// * Occupancy is the unsigned subtraction `in - out`, which is correct
//   across the 2^32 wrap.
// * Exactly one thread may call the producer-side (push/reserve/commit)
//   methods and exactly one different thread may call the consumer-side
//   (pop/peek/consume) methods.
// * No operation uses seq_cst: stores are release, matching loads acquire.
class KfifoBytes {
    struct AlignedDeleter {
        void operator()(std::byte* pointer) const noexcept {
            // Matches the aligned allocation in make_storage(); a plain
            // operator delete[] would be a new/delete type mismatch for
            // over-aligned allocations.
            ::operator delete[](pointer, std::align_val_t{kStorageAlignment});
        }
    };

    using Storage = std::unique_ptr<std::byte[], AlignedDeleter>;

public:
    explicit KfifoBytes(std::size_t capacity)
        : mask_(compute_mask(capacity)),
          storage_(make_storage(capacity)),
          in_(0),
          out_(0) {}

    KfifoBytes(const KfifoBytes&) = delete;
    KfifoBytes& operator=(const KfifoBytes&) = delete;
    KfifoBytes(KfifoBytes&&) = delete;
    KfifoBytes& operator=(KfifoBytes&&) = delete;

    std::size_t capacity() const noexcept {
        return static_cast<std::size_t>(mask_) + 1U;
    }

    // Bytes currently stored. Acquire so the consumer observes producer
    // payload writes published with the release store in commit/push.
    std::size_t size() const noexcept {
        return static_cast<std::size_t>(in_.load(std::memory_order_acquire) -
                                        out_.load(std::memory_order_acquire));
    }

    bool empty() const noexcept {
        return in_.load(std::memory_order_acquire) ==
               out_.load(std::memory_order_acquire);
    }

    // Producer side -------------------------------------------------------

    // Append `length` bytes. Returns false (and writes nothing) when the
    // free space cannot hold the whole request: a producer never leaves a
    // partially written frame behind.
    bool push(const void* source, std::size_t length) noexcept {
        const std::uint32_t head = in_.load(std::memory_order_relaxed);
        const std::uint32_t tail = out_.load(std::memory_order_acquire);
        const std::uint32_t free_space = (mask_ + 1U) - (head - tail);
        if (length > free_space) {
            return false;
        }
        const MutableScatterView view = write_view(head, length);
        copy_in(view, source, length);
        publish(head, length);
        return true;
    }

    // Zero-copy producer reservation. The returned view references the ring
    // storage directly; fill it and call commit_write() with the bytes used.
    // Returns an empty view when not enough contiguous reservation space is
    // available (nothing is reserved in that case).
    MutableScatterView reserve_write(std::size_t length) noexcept {
        const std::uint32_t head = in_.load(std::memory_order_relaxed);
        const std::uint32_t tail = out_.load(std::memory_order_acquire);
        const std::uint32_t free_space = (mask_ + 1U) - (head - tail);
        if (length > free_space) {
            return MutableScatterView{};
        }
        return write_view(head, length);
    }

    void commit_write(std::size_t length) noexcept {
        const std::uint32_t head = in_.load(std::memory_order_relaxed);
        publish(head, length);
    }

    void commit_write(const MutableScatterView& reserved) noexcept {
        commit_write(reserved.size());
    }

    // Consumer side -------------------------------------------------------

    // Remove up to `max_length` bytes into `destination`. Returns the number
    // of bytes actually copied (zero when empty). A null `destination`
    // simply discards the bytes.
    std::size_t pop(void* destination, std::size_t max_length) noexcept {
        const ConstScatterView view =
            peek_read(max_length, std::memory_order_acquire);
        if (view.size() > 0 && destination != nullptr) {
            copy_out(destination, max_length, view);
        }
        consume_read(view.size());
        return view.size();
    }

    // Read-only view of up to `max_length` stored bytes without consuming.
    // Empty when the ring is empty.
    ConstScatterView peek_read(std::size_t max_length) const noexcept {
        return peek_read(max_length, std::memory_order_acquire);
    }

    // Relaxed variant for the consumer thread that already holds an acquire
    // snapshot (e.g. internal record framing reusing the same snapshot).
    ConstScatterView peek_read_relaxed(std::size_t max_length) const noexcept {
        return peek_read(max_length, std::memory_order_relaxed);
    }

    void consume_read(std::size_t length) noexcept {
        const std::uint32_t tail = out_.load(std::memory_order_relaxed);
        assert(length <= static_cast<std::size_t>(
                            in_.load(std::memory_order_acquire) - tail));
        // Release pairs with the producer's acquire load of `out`.
        out_.store(tail + static_cast<std::uint32_t>(length),
                   std::memory_order_release);
    }

    // Reset to empty. Both threads must be quiescent.
    void reset() noexcept {
        in_.store(0, std::memory_order_relaxed);
        out_.store(0, std::memory_order_relaxed);
    }

    void clear() noexcept { reset(); }

    // Test/debug accessors.
    std::uint32_t in_index() const noexcept {
        return in_.load(std::memory_order_acquire);
    }
    std::uint32_t out_index() const noexcept {
        return out_.load(std::memory_order_acquire);
    }

    // Force the monotonic indices near a chosen value so tests can drive the
    // real 2^32 natural wrap. Caller guarantees `used <= capacity()`.
    // Single-threaded/quiescent use only.
    void debug_reset_at(std::uint32_t new_out, std::uint32_t used) noexcept {
        assert(static_cast<std::size_t>(used) <= capacity());
        out_.store(new_out, std::memory_order_relaxed);
        in_.store(new_out + used, std::memory_order_relaxed);
    }

private:
    static constexpr std::size_t kStorageAlignment = 64;

    template <std::size_t>
    friend class KfifoRecord;

    static std::uint32_t compute_mask(std::size_t capacity) {
        assert(capacity >= 2 && (capacity & (capacity - 1)) == 0 &&
               "kfifo capacity must be a power of two >= 2");
        assert(capacity <= (std::size_t{1} << 31) &&
               "kfifo capacity must fit in uint32_t arithmetic");
        return static_cast<std::uint32_t>(capacity - 1U);
    }

    static Storage make_storage(std::size_t capacity) {
        // Over-aligned allocation keeps every physical slot naturally aligned
        // for callers that overlay POD telemetry records on the byte stream.
        return Storage(static_cast<std::byte*>(::operator new[](
            capacity, std::align_val_t{kStorageAlignment})));
    }

    std::byte* slot(std::uint32_t index) noexcept {
        return storage_.get() + (index & mask_);
    }
    const std::byte* slot(std::uint32_t index) const noexcept {
        return storage_.get() + (index & mask_);
    }

    MutableScatterView write_view(std::uint32_t head,
                                  std::size_t length) noexcept {
        if (length == 0) {
            return MutableScatterView{};
        }
        const std::size_t offset = static_cast<std::size_t>(head & mask_);
        const std::size_t first = capacity() - offset;
        if (first >= length) {
            return MutableScatterView{slot(head), length};
        }
        return MutableScatterView{slot(head), first, storage_.get(),
                                  length - first};
    }

    ConstScatterView read_view(std::uint32_t tail,
                               std::size_t length) const noexcept {
        if (length == 0) {
            return ConstScatterView{};
        }
        const std::size_t offset = static_cast<std::size_t>(tail & mask_);
        const std::size_t first = capacity() - offset;
        if (first >= length) {
            return ConstScatterView{slot(tail), length};
        }
        return ConstScatterView{slot(tail), first, storage_.get(),
                                length - first};
    }

    ConstScatterView peek_read(std::size_t max_length,
                               std::memory_order order) const noexcept {
        const std::uint32_t head = in_.load(order);
        const std::uint32_t tail = out_.load(std::memory_order_relaxed);
        const std::size_t used = static_cast<std::size_t>(head - tail);
        const std::size_t length = max_length < used ? max_length : used;
        return read_view(tail, length);
    }

    void publish(std::uint32_t head, std::size_t length) noexcept {
        if (length == 0) {
            return;
        }
        // Release publishes the payload memcpy above; the consumer's acquire
        // load of `in` synchronizes-with this store.
        in_.store(head + static_cast<std::uint32_t>(length),
                  std::memory_order_release);
    }

    const std::uint32_t mask_;
    const Storage storage_;

    alignas(64) std::atomic<std::uint32_t> in_;
    alignas(64) std::atomic<std::uint32_t> out_;
};

}  // namespace kfifo

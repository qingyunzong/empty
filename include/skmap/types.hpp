// SPDX-License-Identifier: MIT
//
// skmap-engine: pure C++17 sockmap/sockhash zero-copy redirect fabric.
//
// Shared primitive types, kernel-compatible verdict constants and the
// four-tuple key used by `SockHash`.
#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace skmap {

// SK_MSG verdict codes, values match the kernel SK_* enum.
constexpr int SK_PASS = 0;
constexpr int SK_DROP = 1;
constexpr int SK_REDIRECT = 2;

// bpf_redirect flags.
constexpr std::uint32_t BPF_F_INGRESS = 0x1U;

// Virtual socket lifecycle states. `TcpClose` mirrors TCP_CLOSE and `Error`
// mirrors the error state that triggers automatic map unbinding.
enum class SocketState : std::uint8_t {
    Established = 0, // TCP_ESTABLISHED
    CloseWait = 1,
    TcpClose = 2,    // TCP_CLOSE
    Error = 3,
};

constexpr SocketState TCP_CLOSE = SocketState::TcpClose;
constexpr SocketState TCP_ERROR = SocketState::Error;

const char* socket_state_name(SocketState state) noexcept;

// Error / result codes used by the data-plane API.
enum class Status : std::uint8_t {
    Ok = 0,
    Again = 1,        // EAGAIN: destination queue full, delivery is pending
    Closed = 2,        // socket is in TCP_CLOSE / error state
    InvalidArgument = 3,
    NoSpace = 4,
    Overflow = 5,      // cork buffer crossed its configured watermark
    Loop = 6,          // redirect cycle was detected and broken
    NotFound = 7,
    Corked = 8,        // bytes accumulated in a cork half-packet buffer
};

const char* status_name(Status status) noexcept;

using Byte = std::uint8_t;

// Minimal non-owning contiguous view (C++17 replacement for std::span).
template <typename T>
class Span {
public:
    Span() noexcept = default;
    Span(T* pointer, std::size_t length) noexcept : pointer_(pointer), length_(length) {}

    template <std::size_t N>
    Span(T (&array)[N]) noexcept : pointer_(array), length_(N) {}

    Span(std::vector<Byte>& bytes) noexcept : pointer_(bytes.data()), length_(bytes.size()) {
        static_assert(std::is_same<std::remove_const_t<T>, Byte>::value, "Span element mismatch");
    }
    Span(const std::vector<Byte>& bytes) noexcept
        : pointer_(bytes.data()), length_(bytes.size()) {
        static_assert(std::is_const<T>::value, "const vector only binds to const Span");
    }

    T* data() const noexcept { return pointer_; }
    std::size_t size() const noexcept { return length_; }
    bool empty() const noexcept { return length_ == 0; }

    T& operator[](std::size_t index) const noexcept { return pointer_[index]; }
    T* begin() const noexcept { return pointer_; }
    T* end() const noexcept { return pointer_ + length_; }

    Span<T> subspan(std::size_t offset, std::size_t count) const noexcept {
        const std::size_t clamped = offset > length_ ? length_ : offset;
        const std::size_t available = length_ - clamped;
        return Span<T>(pointer_ + clamped, count < available ? count : available);
    }
    Span<T> subspan(std::size_t offset) const noexcept {
        return subspan(offset, length_ - (offset > length_ ? length_ : offset));
    }

private:
    T* pointer_ = nullptr;
    std::size_t length_ = 0;
};

using ByteView = Span<const Byte>;
using MutableByteView = Span<Byte>;

// Four-tuple key for `SockHash` (addresses are host-order 32-bit values).
struct Tuple4 {
    std::uint32_t local_addr = 0;
    std::uint32_t remote_addr = 0;
    std::uint16_t local_port = 0;
    std::uint16_t remote_port = 0;

    bool operator==(const Tuple4& other) const noexcept {
        return local_addr == other.local_addr && remote_addr == other.remote_addr &&
               local_port == other.local_port && remote_port == other.remote_port;
    }

    bool operator!=(const Tuple4& other) const noexcept { return !(*this == other); }
};

struct Tuple4Hash {
    std::size_t operator()(const Tuple4& key) const noexcept;
};

// Which bounded queue a redirect lands in.
enum class QueueKind : std::uint8_t {
    Tx = 0, // default SK_REDIRECT target: peer send queue
    Rx = 1, // BPF_F_INGRESS target: peer receive queue
};

const char* queue_kind_name(QueueKind kind) noexcept;

// Per-socket watermarks and scheduling limits.
struct SocketConfig {
    std::size_t tx_capacity_bytes = 64ULL * 1024ULL;
    std::size_t rx_capacity_bytes = 64ULL * 1024ULL;
    // Maximum cork accumulation before a forced safe flush / overflow report.
    std::size_t cork_max_bytes = 1ULL * 1024ULL * 1024ULL;
    // Maximum number of synchronous-style redirect hops in one chain.
    int chain_max_depth = 8;
};

} // namespace skmap

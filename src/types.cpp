// SPDX-License-Identifier: MIT
#include "skmap/types.hpp"

#include <functional>

namespace skmap {

std::size_t Tuple4Hash::operator()(const Tuple4& key) const noexcept {
    // FNV-1a over the four fields, mixed with a strong finalizer.
    std::size_t hash = static_cast<std::size_t>(1469598103934665603ULL);
    auto mix_byte = [&](std::uint8_t value) {
        hash ^= static_cast<std::size_t>(value);
        hash *= static_cast<std::size_t>(1099511628211ULL);
    };
    auto mix_words = [&](const void* ptr, std::size_t length) {
        const auto* bytes = static_cast<const std::uint8_t*>(ptr);
        for (std::size_t i = 0; i < length; ++i) {
            mix_byte(bytes[i]);
        }
    };

    mix_words(&key.local_addr, sizeof(key.local_addr));
    mix_words(&key.remote_addr, sizeof(key.remote_addr));
    mix_words(&key.local_port, sizeof(key.local_port));
    mix_words(&key.remote_port, sizeof(key.remote_port));

    hash ^= hash >> 33;
    hash *= static_cast<std::size_t>(0xff51afd7ed558ccdULL);
    hash ^= hash >> 33;
    hash *= static_cast<std::size_t>(0xc4ceb9fe1a85ec53ULL);
    hash ^= hash >> 33;
    return hash;
}

const char* socket_state_name(SocketState state) noexcept {
    switch (state) {
    case SocketState::Established: return "TCP_ESTABLISHED";
    case SocketState::CloseWait: return "TCP_CLOSE_WAIT";
    case SocketState::TcpClose: return "TCP_CLOSE";
    case SocketState::Error: return "TCP_ERROR";
    }
    return "UNKNOWN";
}

const char* status_name(Status status) noexcept {
    switch (status) {
    case Status::Ok: return "OK";
    case Status::Again: return "EAGAIN";
    case Status::Closed: return "EPIPE";
    case Status::InvalidArgument: return "EINVAL";
    case Status::NoSpace: return "ENOBUFS";
    case Status::Overflow: return "EOVERFLOW";
    case Status::Loop: return "ELOOP";
    case Status::NotFound: return "ENOENT";
    case Status::Corked: return "CORKED";
    }
    return "UNKNOWN";
}

const char* queue_kind_name(QueueKind kind) noexcept {
    return kind == QueueKind::Rx ? "rx" : "tx";
}

} // namespace skmap

// SPDX-License-Identifier: MIT
//
// `sockmap` fixed-length slot array and `sockhash` four-tuple hash table,
// both binding virtual socket handles and supporting whole-socket unbind.
#pragma once

#include "skmap/types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace skmap {

class SkSocket;

// Fixed-size array map (BPF_MAP_TYPE_SOCKMAP). A socket handle may be mounted
// in several slots (and in several maps at once).
class SockMap {
public:
    explicit SockMap(std::size_t max_entries);

    std::size_t max_entries() const noexcept { return entries_.size(); }
    std::size_t size() const;
    bool empty() const;

    // Mount `socket` at `index`. Returns false for an out-of-range index or a
    // null handle. Overwriting a slot releases the previous handle.
    bool set(std::size_t index, std::shared_ptr<SkSocket> socket);
    bool insert(std::size_t index, std::shared_ptr<SkSocket> socket) {
        return set(index, std::move(socket));
    }

    std::shared_ptr<SkSocket> get(std::size_t index) const;
    bool contains(std::size_t index) const;
    bool erase(std::size_t index);

    // Atomically (under the map lock) remove every slot bound to
    // `socket_id`. Idempotent: a second call removes nothing.
    std::size_t unbind_socket(std::uint64_t socket_id);

    // Snapshot of occupied `(index, socket_id)` pairs.
    std::vector<std::pair<std::size_t, std::uint64_t>> snapshot() const;

private:
    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<SkSocket>> entries_;
};

// Four-tuple hash map (BPF_MAP_TYPE_SOCKHASH).
class SockHash {
public:
    SockHash();

    // Insert/replace the entry for `key`. Null handles are rejected.
    Status insert(const Tuple4& key, std::shared_ptr<SkSocket> socket);
    std::shared_ptr<SkSocket> lookup(const Tuple4& key) const;
    bool contains(const Tuple4& key) const;
    bool erase(const Tuple4& key);

    std::size_t size() const;
    bool empty() const;

    // Remove every tuple key currently bound to `socket_id`.
    std::size_t unbind_socket(std::uint64_t socket_id);

    std::vector<std::pair<Tuple4, std::uint64_t>> snapshot() const;

private:
    mutable std::mutex mutex_;
    std::unordered_map<Tuple4, std::shared_ptr<SkSocket>, Tuple4Hash> entries_;
};

} // namespace skmap

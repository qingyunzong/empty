// SPDX-License-Identifier: MIT
#include "skmap/sock_map.hpp"

#include "skmap/socket.hpp"

#include <utility>

namespace skmap {

SockMap::SockMap(std::size_t max_entries) {
    entries_.resize(max_entries);
}

std::size_t SockMap::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t occupied = 0;
    for (const auto& entry : entries_) {
        if (entry != nullptr) {
            ++occupied;
        }
    }
    return occupied;
}

bool SockMap::empty() const {
    return size() == 0;
}

bool SockMap::set(std::size_t index, std::shared_ptr<SkSocket> socket) {
    if (socket == nullptr || index >= entries_.size()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    entries_[index] = std::move(socket);
    return true;
}

std::shared_ptr<SkSocket> SockMap::get(std::size_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= entries_.size()) {
        return nullptr;
    }
    return entries_[index];
}

bool SockMap::contains(std::size_t index) const {
    return get(index) != nullptr;
}

bool SockMap::erase(std::size_t index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= entries_.size() || entries_[index] == nullptr) {
        return false;
    }
    entries_[index].reset();
    return true;
}

std::size_t SockMap::unbind_socket(std::uint64_t socket_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t removed = 0;
    for (auto& entry : entries_) {
        if (entry != nullptr && entry->id() == socket_id) {
            entry.reset();
            ++removed;
        }
    }
    return removed;
}

std::vector<std::pair<std::size_t, std::uint64_t>> SockMap::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<std::size_t, std::uint64_t>> result;
    result.reserve(entries_.size());
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i] != nullptr) {
            result.emplace_back(i, entries_[i]->id());
        }
    }
    return result;
}

SockHash::SockHash() = default;

Status SockHash::insert(const Tuple4& key, std::shared_ptr<SkSocket> socket) {
    if (socket == nullptr) {
        return Status::InvalidArgument;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    entries_[key] = std::move(socket);
    return Status::Ok;
}

std::shared_ptr<SkSocket> SockHash::lookup(const Tuple4& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    return it == entries_.end() ? nullptr : it->second;
}

bool SockHash::contains(const Tuple4& key) const {
    return lookup(key) != nullptr;
}

bool SockHash::erase(const Tuple4& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.erase(key) > 0;
}

std::size_t SockHash::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

bool SockHash::empty() const {
    return size() == 0;
}

std::size_t SockHash::unbind_socket(std::uint64_t socket_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second != nullptr && it->second->id() == socket_id) {
            it = entries_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

std::vector<std::pair<Tuple4, std::uint64_t>> SockHash::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<Tuple4, std::uint64_t>> result;
    result.reserve(entries_.size());
    for (const auto& entry : entries_) {
        result.emplace_back(entry.first, entry.second->id());
    }
    return result;
}

} // namespace skmap

// SPDX-License-Identifier: MIT
#include "skmap/socket.hpp"

#include <algorithm>
#include <utility>

namespace skmap {

BoundedByteQueue::BoundedByteQueue(std::size_t capacity_bytes)
    : capacity_bytes_(capacity_bytes == 0 ? 1 : capacity_bytes) {}

std::size_t BoundedByteQueue::pending_bytes() const noexcept {
    std::size_t total = 0;
    for (const PendingDelivery& delivery : pending_) {
        total += delivery.message.size();
    }
    return total;
}

void BoundedByteQueue::push_item(SkMsg message) {
    queued_bytes_ += message.size();
    items_.push_back(std::move(message));
}

BoundedByteQueue::SubmitResult BoundedByteQueue::submit(SkMsg message,
                                                       std::uint64_t sequence,
                                                       std::uint64_t origin_id) {
    const std::size_t length = message.size();
    if (pending_.empty() && fits(length)) {
        push_item(std::move(message));
        return SubmitResult::Accepted;
    }
    pending_.push_back(PendingDelivery{std::move(message), sequence, origin_id});
    return SubmitResult::Pending;
}

std::size_t BoundedByteQueue::pump_pending() {
    std::size_t resumed = 0;
    while (!pending_.empty()) {
        const SkMsg& head = pending_.front().message;
        if (!fits(head.size())) {
            break;
        }
        SkMsg message = std::move(pending_.front().message);
        pending_.pop_front();
        push_item(std::move(message));
        ++resumed;
    }
    return resumed;
}

std::size_t BoundedByteQueue::read(MutableByteView output) {
    std::size_t copied = 0;
    while (copied < output.size() && !items_.empty()) {
        SkMsg& front = items_.front();
        const std::size_t wanted =
            std::min(output.size() - copied, front.size());
        const std::size_t taken = front.copy_to(output.data() + copied, wanted);
        if (taken == 0) {
            break;
        }
        const bool trimmed = front.pop_data(0, taken);
        (void)trimmed;
        queued_bytes_ -= taken;
        copied += taken;
        if (front.empty()) {
            items_.pop_front();
        }
    }
    return copied;
}

std::size_t BoundedByteQueue::discard(std::size_t count) {
    std::size_t consumed = 0;
    while (consumed < count && !items_.empty()) {
        SkMsg& front = items_.front();
        const std::size_t wanted = std::min(count - consumed, front.size());
        const bool trimmed = front.pop_data(0, wanted);
        (void)trimmed;
        queued_bytes_ -= wanted;
        consumed += wanted;
        if (front.empty()) {
            items_.pop_front();
        }
    }
    return consumed;
}

std::vector<Byte> BoundedByteQueue::drain_all() {
    std::vector<Byte> result;
    result.resize(queued_bytes_);
    const std::size_t read_count = read(MutableByteView(result.data(), result.size()));
    result.resize(read_count);
    return result;
}

std::size_t BoundedByteQueue::clear_pending() {
    const std::size_t cancelled = pending_.size();
    pending_.clear();
    return cancelled;
}

void BoundedByteQueue::clear_items() {
    items_.clear();
    queued_bytes_ = 0;
}

std::size_t BoundedByteQueue::clear_all() {
    const std::size_t cancelled = clear_pending();
    clear_items();
    return cancelled;
}

SkSocket::SkSocket(std::uint64_t id, Tuple4 tuple, SocketConfig config)
    : id_(id),
      tuple_(tuple),
      config_(config),
      state_(SocketState::Established),
      tx_queue_(config.tx_capacity_bytes),
      rx_queue_(config.rx_capacity_bytes) {}

void SkSocket::append_passed(ByteView bytes) {
    passed_sink_.insert(passed_sink_.end(), bytes.begin(), bytes.end());
    passed_total_ += bytes.size();
}

void SkSocket::append_passed_message(const SkMsg& message) {
    const std::vector<Byte> bytes = message.to_vector();
    append_passed(ByteView(bytes));
}

std::vector<Byte> SkSocket::take_passed() {
    std::vector<Byte> result;
    result.swap(passed_sink_);
    passed_total_ = 0;
    return result;
}

} // namespace skmap

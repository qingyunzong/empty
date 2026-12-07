// SPDX-License-Identifier: MIT
#include "skmap/scatterlist.hpp"

#include <cstring>
#include <stdexcept>
#include <utility>

namespace skmap {

namespace {

// Append `len` zero bytes to a freshly allocated shared block.
std::shared_ptr<std::vector<Byte>> make_zero_block(std::size_t len) {
    auto block = std::make_shared<std::vector<Byte>>();
    block->resize(len);
    return block;
}

} // namespace

Fragment::Fragment(std::shared_ptr<std::vector<Byte>> block, std::size_t offset,
                   std::size_t length)
    : block_(std::move(block)), offset_(offset), length_(length) {}

Fragment Fragment::owned(ByteView bytes) {
    auto block = std::make_shared<std::vector<Byte>>(bytes.begin(), bytes.end());
    return Fragment(std::move(block), 0, bytes.size());
}

Fragment Fragment::owned(std::vector<Byte> bytes) {
    auto block = std::make_shared<std::vector<Byte>>(std::move(bytes));
    return Fragment(std::move(block), 0, block->size());
}

Byte* Fragment::data() noexcept {
    if (block_ == nullptr) {
        return nullptr;
    }
    return block_->data() + offset_;
}

const Byte* Fragment::data() const noexcept {
    if (block_ == nullptr) {
        return nullptr;
    }
    return block_->data() + offset_;
}

Fragment Fragment::slice(std::size_t offset, std::size_t length) const {
    return Fragment(block_, offset_ + offset, length);
}

FragmentRing::FragmentRing(std::size_t initial_capacity) {
    ring_.resize(initial_capacity == 0 ? 8 : initial_capacity);
}

void FragmentRing::grow() {
    const std::size_t old_capacity = ring_.size();
    const std::size_t new_capacity = old_capacity == 0 ? 8 : old_capacity * 2;
    std::vector<Fragment> grown;
    grown.resize(new_capacity);
    for (std::size_t i = 0; i < count_; ++i) {
        grown[i] = std::move(ring_[slot(i)]);
    }
    ring_.swap(grown);
    head_ = 0;
}

void FragmentRing::push_back(Fragment fragment) {
    if (count_ == ring_.size()) {
        grow();
    }
    ring_[slot(count_)] = std::move(fragment);
    ++count_;
}

Fragment& FragmentRing::front() {
    if (count_ == 0) {
        throw std::out_of_range("FragmentRing::front on empty ring");
    }
    return ring_[slot(0)];
}

const Fragment& FragmentRing::front() const {
    if (count_ == 0) {
        throw std::out_of_range("FragmentRing::front on empty ring");
    }
    return ring_[slot(0)];
}

Fragment& FragmentRing::back() {
    if (count_ == 0) {
        throw std::out_of_range("FragmentRing::back on empty ring");
    }
    return ring_[slot(count_ - 1)];
}

const Fragment& FragmentRing::back() const {
    if (count_ == 0) {
        throw std::out_of_range("FragmentRing::back on empty ring");
    }
    return ring_[slot(count_ - 1)];
}

void FragmentRing::pop_front() {
    if (count_ == 0) {
        throw std::out_of_range("FragmentRing::pop_front on empty ring");
    }
    ring_[head_] = Fragment{};
    head_ = (head_ + 1) % ring_.size();
    --count_;
}

Fragment& FragmentRing::at(std::size_t index) {
    if (index >= count_) {
        throw std::out_of_range("FragmentRing::at index out of range");
    }
    return ring_[slot(index)];
}

const Fragment& FragmentRing::at(std::size_t index) const {
    if (index >= count_) {
        throw std::out_of_range("FragmentRing::at index out of range");
    }
    return ring_[slot(index)];
}

void FragmentRing::insert(std::size_t index, Fragment fragment) {
    if (index > count_) {
        throw std::out_of_range("FragmentRing::insert index out of range");
    }
    if (count_ == ring_.size()) {
        grow();
    }
    for (std::size_t i = count_; i > index; --i) {
        ring_[slot(i)] = std::move(ring_[slot(i - 1)]);
    }
    ring_[slot(index)] = std::move(fragment);
    ++count_;
}

void FragmentRing::erase(std::size_t index) {
    if (index >= count_) {
        throw std::out_of_range("FragmentRing::erase index out of range");
    }
    for (std::size_t i = index; i + 1 < count_; ++i) {
        ring_[slot(i)] = std::move(ring_[slot(i + 1)]);
    }
    ring_[slot(count_ - 1)] = Fragment{};
    --count_;
}

void FragmentRing::replace_all(std::vector<Fragment> fragments) {
    ring_ = std::move(fragments);
    head_ = 0;
    count_ = ring_.size();
}

void FragmentRing::clear() {
    ring_.clear();
    head_ = 0;
    count_ = 0;
}

SkMsg::SkMsg() = default;

SkMsg::SkMsg(ByteView bytes) { append(bytes); }

SkMsg::SkMsg(std::vector<Byte> bytes) {
    if (!bytes.empty()) {
        total_len_ += bytes.size();
        fragments_.push_back(Fragment::owned(std::move(bytes)));
    }
}

void SkMsg::append(ByteView bytes) {
    if (bytes.empty()) {
        return;
    }
    total_len_ += bytes.size();
    fragments_.push_back(Fragment::owned(bytes));
    invalidate_view();
}

void SkMsg::append_fragment(Fragment fragment) {
    if (fragment.empty()) {
        return;
    }
    total_len_ += fragment.length();
    fragments_.push_back(std::move(fragment));
    invalidate_view();
}

void SkMsg::invalidate_view() noexcept {
    data_ = nullptr;
    data_end_ = nullptr;
    view_is_copy_ = false;
}

std::size_t SkMsg::data_length() const noexcept {
    if (data_ == nullptr || data_end_ == nullptr || data_end_ < data_) {
        return 0;
    }
    return static_cast<std::size_t>(data_end_ - data_);
}

void SkMsg::copy_range(std::size_t start, std::size_t end, Byte* destination) const {
    std::size_t absolute = 0;
    std::size_t written = 0;
    for (std::size_t i = 0; i < fragments_.size(); ++i) {
        const Fragment& fragment = fragments_.at(i);
        const std::size_t fragment_start = absolute;
        const std::size_t fragment_end = absolute + fragment.length();

        if (end <= fragment_start) {
            break;
        }
        if (start < fragment_end) {
            const std::size_t local_begin =
                (start > fragment_start ? start - fragment_start : 0);
            const std::size_t local_end =
                (end < fragment_end ? end - fragment_start : fragment.length());
            const Byte* source = fragment.data() + local_begin;
            const std::size_t chunk = local_end - local_begin;
            std::memcpy(destination + written, source, chunk);
            written += chunk;
        }
        absolute = fragment_end;
    }
}

bool SkMsg::pull_data(std::size_t start, std::size_t end) {
    if (start > end || end > total_len_) {
        return false;
    }
    invalidate_view();
    if (start == end) {
        return true;
    }

    std::size_t absolute = 0;
    std::size_t start_fragment = 0;
    std::size_t start_within = 0;
    for (std::size_t i = 0; i < fragments_.size(); ++i) {
        const Fragment& fragment = fragments_.at(i);
        const std::size_t fragment_end = absolute + fragment.length();
        if (start < fragment_end) {
            start_fragment = i;
            start_within = start - absolute;
            break;
        }
        absolute = fragment_end;
    }

    std::size_t end_absolute = 0;
    std::size_t end_fragment = 0;
    for (std::size_t i = 0; i < fragments_.size(); ++i) {
        const Fragment& fragment = fragments_.at(i);
        const std::size_t fragment_end = end_absolute + fragment.length();
        if (end - 1 < fragment_end) {
            end_fragment = i;
            break;
        }
        end_absolute = fragment_end;
    }

    const std::size_t span_length = end - start;
    if (start_fragment == end_fragment) {
        Fragment& fragment = fragments_.at(start_fragment);
        data_ = fragment.data() + start_within;
        data_end_ = data_ + span_length;
        view_is_copy_ = false;
        return true;
    }

    linear_.resize(span_length);
    copy_range(start, end, linear_.data());
    data_ = linear_.data();
    data_end_ = data_ + span_length;
    view_is_copy_ = true;
    return true;
}

MutableByteView SkMsg::push_data(std::size_t start, std::size_t len) {
    if (len == 0 || start > total_len_) {
        return {};
    }

    Fragment header(make_zero_block(len), 0, len);
    Byte* header_bytes = header.data();

    std::vector<Fragment> next;
    next.reserve(fragments_.size() + 2);

    std::size_t absolute = 0;
    bool inserted = false;
    for (std::size_t i = 0; i < fragments_.size(); ++i) {
        Fragment fragment = fragments_.at(i);
        const std::size_t fragment_start = absolute;
        const std::size_t fragment_end = absolute + fragment.length();

        if (!inserted && start <= fragment_start) {
            next.push_back(header);
            next.push_back(std::move(fragment));
            inserted = true;
        } else if (!inserted && start < fragment_end) {
            const std::size_t within = start - fragment_start;
            if (within > 0) {
                next.push_back(fragment.slice(0, within));
            }
            next.push_back(header);
            if (within < fragment.length()) {
                next.push_back(fragment.slice(within, fragment.length() - within));
            }
            inserted = true;
        } else {
            next.push_back(std::move(fragment));
        }
        absolute = fragment_end;
    }

    if (!inserted) {
        next.push_back(header);
    }

    rebuild(std::move(next), total_len_ + len);
    return MutableByteView(header_bytes, len);
}

bool SkMsg::pop_data(std::size_t start, std::size_t len) {
    if (start > total_len_ || len > total_len_ - start) {
        return false;
    }
    if (len == 0) {
        return true;
    }

    const std::size_t end = start + len;
    std::vector<Fragment> next;
    next.reserve(fragments_.size());

    std::size_t absolute = 0;
    for (std::size_t i = 0; i < fragments_.size(); ++i) {
        const Fragment& fragment = fragments_.at(i);
        const std::size_t fragment_start = absolute;
        const std::size_t fragment_end = absolute + fragment.length();

        if (end <= fragment_start || start >= fragment_end) {
            next.push_back(fragment);
        } else {
            const std::size_t prefix_length =
                (start > fragment_start ? start - fragment_start : 0);
            const std::size_t suffix_begin =
                (end < fragment_end ? end - fragment_start : fragment.length());
            if (prefix_length > 0) {
                next.push_back(fragment.slice(0, prefix_length));
            }
            if (suffix_begin < fragment.length()) {
                next.push_back(fragment.slice(suffix_begin, fragment.length() - suffix_begin));
            }
        }
        absolute = fragment_end;
    }

    rebuild(std::move(next), total_len_ - len);
    return true;
}

void SkMsg::rebuild(std::vector<Fragment> next, std::size_t new_total) {
    fragments_.replace_all(std::move(next));
    total_len_ = new_total;
    invalidate_view();
}

std::vector<Byte> SkMsg::to_vector() const {
    std::vector<Byte> result;
    result.resize(total_len_);
    if (total_len_ != 0) {
        copy_range(0, total_len_, result.data());
    }
    return result;
}

std::size_t SkMsg::copy_to(Byte* destination, std::size_t capacity) const {
    const std::size_t count = capacity < total_len_ ? capacity : total_len_;
    if (count != 0) {
        copy_range(0, count, destination);
    }
    return count;
}

Byte SkMsg::byte_at(std::size_t index) const {
    if (index >= total_len_) {
        throw std::out_of_range("SkMsg::byte_at index out of range");
    }
    Byte value = 0;
    copy_range(index, index + 1, &value);
    return value;
}

bool SkMsg::equals(ByteView expected) const {
    if (expected.size() != total_len_) {
        return false;
    }
    std::vector<Byte> actual = to_vector();
    return std::memcmp(actual.data(), expected.data(), expected.size()) == 0;
}

SkMsg SkMsg::split_front(std::size_t count) {
    if (count > total_len_) {
        throw std::out_of_range("SkMsg::split_front count out of range");
    }
    SkMsg head;
    std::vector<Fragment> head_fragments;
    std::size_t absolute = 0;
    for (std::size_t i = 0; i < fragments_.size(); ++i) {
        const Fragment& fragment = fragments_.at(i);
        const std::size_t fragment_start = absolute;
        const std::size_t fragment_end = absolute + fragment.length();
        if (count <= fragment_start) {
            break;
        }
        if (count < fragment_end) {
            const std::size_t local_end = count - fragment_start;
            head_fragments.push_back(fragment.slice(0, local_end));
        } else {
            head_fragments.push_back(fragment);
        }
        absolute = fragment_end;
    }
    head.fragments_.replace_all(std::move(head_fragments));
    head.total_len_ = count;

    pop_data(0, count);
    return head;
}

void SkMsg::swap(SkMsg& other) noexcept {
    using std::swap;
    swap(fragments_, other.fragments_);
    swap(total_len_, other.total_len_);
    swap(linear_, other.linear_);
    swap(data_, other.data_);
    swap(data_end_, other.data_end_);
    swap(view_is_copy_, other.view_is_copy_);
    swap(apply_request_, other.apply_request_);
    swap(cork_request_, other.cork_request_);
}

} // namespace skmap

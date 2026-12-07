// SPDX-License-Identifier: MIT
//
// Scatter-gather `sk_msg` model: a ring of non-contiguous page fragments with
// the `msg_pull_data` / `msg_push_data` / `msg_pop_data` slice semantics and
// the `msg_apply_bytes` / `msg_cork_bytes` policy request state.
#pragma once

#include "skmap/types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace skmap {

// One non-contiguous scatterlist page fragment. The backing byte block is
// shared (`shared_ptr`) so slicing a message never copies payload bytes.
class Fragment {
public:
    Fragment() = default;
    Fragment(std::shared_ptr<std::vector<Byte>> block, std::size_t offset, std::size_t length);

    static Fragment owned(ByteView bytes);
    static Fragment owned(std::vector<Byte> bytes);

    bool valid() const noexcept { return static_cast<bool>(block_) && length_ != 0; }
    bool empty() const noexcept { return length_ == 0; }
    std::size_t offset() const noexcept { return offset_; }
    std::size_t length() const noexcept { return length_; }
    std::size_t block_size() const noexcept { return block_ != nullptr ? block_->size() : 0; }

    Byte* data() noexcept;
    const Byte* data() const noexcept;

    // Share the same backing block but restrict the visible range.
    Fragment slice(std::size_t offset, std::size_t length) const;

private:
    std::shared_ptr<std::vector<Byte>> block_;
    std::size_t offset_ = 0;
    std::size_t length_ = 0;
};

// Circular ring of fragments (logical index `i` maps to `(head + i) % cap`).
// Grows and compacts transparently; structural edits rebuild the logical
// sequence while keeping payload blocks shared.
class FragmentRing {
public:
    explicit FragmentRing(std::size_t initial_capacity = 8);

    std::size_t size() const noexcept { return count_; }
    bool empty() const noexcept { return count_ == 0; }
    std::size_t capacity() const noexcept { return ring_.size(); }

    void push_back(Fragment fragment);
    Fragment& front();
    const Fragment& front() const;
    Fragment& back();
    const Fragment& back() const;
    void pop_front();

    Fragment& at(std::size_t index);
    const Fragment& at(std::size_t index) const;

    void insert(std::size_t index, Fragment fragment);
    void erase(std::size_t index);
    void replace_all(std::vector<Fragment> fragments);
    void clear();

private:
    void grow();
    std::size_t slot(std::size_t logical_index) const noexcept {
        return (head_ + logical_index) % ring_.size();
    }

    std::vector<Fragment> ring_;
    std::size_t head_ = 0;
    std::size_t count_ = 0;
};

// A `sk_msg`: an ordered byte stream represented by a ring of scatterlist
// fragments plus an optional contiguous linear view produced by pull_data.
class SkMsg {
public:
    SkMsg();
    explicit SkMsg(ByteView bytes);
    explicit SkMsg(std::vector<Byte> bytes);

    void append(ByteView bytes);
    void append_fragment(Fragment fragment);

    std::size_t size() const noexcept { return total_len_; }
    bool empty() const noexcept { return total_len_ == 0; }
    std::size_t fragment_count() const noexcept { return fragments_.size(); }
    const FragmentRing& fragments() const noexcept { return fragments_; }

    // Linearize the absolute byte interval [start, end). If it lives inside a
    // single fragment `data()/data_end()` alias that fragment (zero copy);
    // otherwise the interval is copied into an internal contiguous view.
    // Returns false for start > end or end > size().
    bool pull_data(std::size_t start, std::size_t end);
    bool pull_all() { return pull_data(0, total_len_); }

    Byte* data() noexcept { return data_; }
    Byte* data_end() noexcept { return data_end_; }
    const Byte* data() const noexcept { return data_; }
    const Byte* data_end() const noexcept { return data_end_; }
    std::size_t data_length() const noexcept;
    bool view_is_copy() const noexcept { return view_is_copy_; }
    bool has_view() const noexcept { return data_ != nullptr; }

    // Insert `len` zero bytes at absolute offset `start` (protocol header
    // headroom). Returns the writable span of inserted bytes. An invalid
    // `start` or zero `len` yields an empty span.
    MutableByteView push_data(std::size_t start, std::size_t len);

    // Remove the absolute interval [start, start + len), trimming fragment
    // offsets and reclaiming fragments that become empty. False on OOB.
    bool pop_data(std::size_t start, std::size_t len);

    std::vector<Byte> to_vector() const;
    std::size_t copy_to(Byte* destination, std::size_t capacity) const;
    Byte byte_at(std::size_t index) const;
    bool equals(ByteView expected) const;

    // Split the first `count` bytes into a new message (shared fragments);
    // the remainder stays in this message. Throws std::out_of_range if
    // count > size().
    SkMsg split_front(std::size_t count);

    // BPF helper state recorded by a SK_MSG policy and consumed by the engine.
    void apply_bytes(std::uint64_t bytes) noexcept { apply_request_ = bytes; }
    void cork_bytes(std::uint64_t bytes) noexcept { cork_request_ = bytes; }
    std::uint64_t apply_request() const noexcept { return apply_request_; }
    std::uint64_t cork_request() const noexcept { return cork_request_; }
    std::uint64_t apply_bytes() const noexcept { return apply_request_; }
    std::uint64_t cork_bytes() const noexcept { return cork_request_; }
    void clear_requests() noexcept {
        apply_request_ = 0;
        cork_request_ = 0;
    }
    std::uint64_t take_apply_request() noexcept {
        std::uint64_t value = apply_request_;
        apply_request_ = 0;
        return value;
    }
    std::uint64_t take_cork_request() noexcept {
        std::uint64_t value = cork_request_;
        cork_request_ = 0;
        return value;
    }

    void swap(SkMsg& other) noexcept;

private:
    void invalidate_view() noexcept;
    void copy_range(std::size_t start, std::size_t end, Byte* destination) const;
    void rebuild(std::vector<Fragment> next, std::size_t new_total);

    FragmentRing fragments_;
    std::size_t total_len_ = 0;
    std::vector<Byte> linear_;
    Byte* data_ = nullptr;
    Byte* data_end_ = nullptr;
    bool view_is_copy_ = false;
    std::uint64_t apply_request_ = 0;
    std::uint64_t cork_request_ = 0;
};

// Kernel-helper-compatible free functions forwarding to the `SkMsg` methods.
inline bool msg_pull_data(SkMsg& msg, std::size_t start, std::size_t end) {
    return msg.pull_data(start, end);
}

inline MutableByteView msg_push_data(SkMsg& msg, std::size_t start, std::size_t len) {
    return msg.push_data(start, len);
}

inline bool msg_pop_data(SkMsg& msg, std::size_t start, std::size_t len) {
    return msg.pop_data(start, len);
}

inline void msg_apply_bytes(SkMsg& msg, std::uint64_t bytes) noexcept {
    msg.apply_bytes(bytes);
}

inline void msg_cork_bytes(SkMsg& msg, std::uint64_t bytes) noexcept {
    msg.cork_bytes(bytes);
}

} // namespace skmap

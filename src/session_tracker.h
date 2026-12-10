// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <list>
#include <unordered_map>

#include "tacacspp/tacacspp.h"

namespace tacacspp::detail {

struct SessionState {
  // Next sequence number expected on this direction of the session.
  std::uint8_t expected_seq = 0;
  std::uint8_t version = 0;
  std::uint8_t flags = 0;
};

// Per-connection, session-id keyed state machine. The backing store is an
// LRU map so a single TCP connection can safely multiplex many TACACS+
// sessions without unbounded growth.
class SessionTracker {
 public:
  explicit SessionTracker(std::size_t capacity) : capacity_(capacity) {}

  Error check(const Header& header, Role role, bool check_parity,
              bool check_reserved_flags) {
    if (check_reserved_flags && (header.flags & ~kFlagDefinedMask) != 0) {
      return Error::ReservedFlags;
    }

    const bool client_packet = role == Role::Client;
    const bool odd = (header.seq_no & 1u) != 0;
    if (check_parity && odd != client_packet) {
      return Error::SequenceParity;
    }

    const std::uint8_t first_seq = role == Role::Client ? 1 : 2;
    auto found = index_.find(header.session_id);
    if (found == index_.end()) {
      if (header.seq_no != first_seq) {
        // A new session must start at this direction's first sequence.
        return Error::SequenceRegression;
      }
      create(header, first_seq);
      return Error::Ok;
    }

    auto node = found->second;
    SessionState& state = node->second;

    if (header.seq_no == first_seq) {
      // Reusing a live session_id for a fresh exchange is a restart attempt.
      return Error::SessionRestart;
    }
    if (header.seq_no != state.expected_seq) {
      return Error::SequenceRegression;
    }
    if (header.version != state.version) {
      return Error::VersionChanged;
    }
    const bool was_unencrypted =
        (state.flags & kFlagUnencrypted) != 0;
    const bool is_unencrypted =
        (header.flags & kFlagUnencrypted) != 0;
    if (was_unencrypted != is_unencrypted) {
      return Error::UnencryptedChanged;
    }
    // Only the first packet of a session may carry the single-connect bit.
    if ((header.flags & kFlagSingleConnect) != 0) {
      return Error::SingleConnectInvalid;
    }

    // Each direction only observes its own parity, so the next packet on
    // this stream is two sequence numbers away (the peer's packet in
    // between is seen on the opposite connection/stream).
    state.expected_seq = static_cast<std::uint8_t>(header.seq_no + 2);
    lru_.splice(lru_.begin(), lru_, node);
    return Error::Ok;
  }

  void forget(std::uint32_t session_id) {
    auto found = index_.find(session_id);
    if (found != index_.end()) {
      lru_.erase(found->second);
      index_.erase(found);
    }
  }

  void clear() noexcept {
    index_.clear();
    lru_.clear();
  }

  std::size_t size() const noexcept { return index_.size(); }

 private:
  using Node = std::list<std::pair<std::uint32_t, SessionState>>::iterator;

  void create(const Header& header, std::uint8_t first_seq) {
    if (index_.size() >= capacity_ && !lru_.empty()) {
      const std::uint32_t evicted = lru_.back().first;
      lru_.pop_back();
      index_.erase(evicted);
    }
    lru_.emplace_front(header.session_id,
                       SessionState{static_cast<std::uint8_t>(first_seq + 2),
                                    header.version,
                                    header.flags});
    index_[header.session_id] = lru_.begin();
  }

  std::size_t capacity_;
  std::list<std::pair<std::uint32_t, SessionState>> lru_;
  std::unordered_map<std::uint32_t, Node> index_;
};

}  // namespace tacacspp::detail

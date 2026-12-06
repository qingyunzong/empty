#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <unordered_map>
#include <vector>

namespace smb3lease {

// MS-SMB2 wire lease-state bit positions.  Note that HANDLE_CACHING is 0x02
// and WRITE_CACHING is 0x04 on the wire even though the conceptual names are
// R, W and H.
inline constexpr std::uint32_t kLeaseNone = 0x00U;
inline constexpr std::uint32_t kLeaseReadCaching = 0x01U;   // R
inline constexpr std::uint32_t kLeaseHandleCaching = 0x02U;  // H
inline constexpr std::uint32_t kLeaseWriteCaching = 0x04U;   // W
inline constexpr std::uint32_t kLeaseStateMask = 0x07U;

inline constexpr std::uint32_t kBreakAckRequiredFlag = 0x00000001U;

inline constexpr std::uint32_t kLegalLeaseR = kLeaseReadCaching;
inline constexpr std::uint32_t kLegalLeaseRH =
    kLeaseReadCaching | kLeaseHandleCaching;
inline constexpr std::uint32_t kLegalLeaseRW =
    kLeaseReadCaching | kLeaseWriteCaching;
inline constexpr std::uint32_t kLegalLeaseRWH =
    kLeaseReadCaching | kLeaseHandleCaching | kLeaseWriteCaching;

struct LeaseKey {
  std::array<std::uint8_t, 16> bytes{};

  bool operator==(const LeaseKey& other) const { return bytes == other.bytes; }
  bool operator!=(const LeaseKey& other) const { return !(*this == other); }
  bool operator<(const LeaseKey& other) const { return bytes < other.bytes; }
};

struct LeaseKeyHash {
  std::size_t operator()(const LeaseKey& key) const noexcept {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (std::uint8_t byte : key.bytes) {
      hash ^= static_cast<std::uint64_t>(byte);
      hash *= 0x100000001b3ULL;
    }
    return static_cast<std::size_t>(hash);
  }
};

struct FileId {
  std::uint64_t persistent = 0;
  std::uint64_t volatile_id = 0;

  bool operator==(const FileId& other) const {
    return persistent == other.persistent && volatile_id == other.volatile_id;
  }
  bool operator!=(const FileId& other) const { return !(*this == other); }
  bool operator<(const FileId& other) const {
    if (persistent != other.persistent) {
      return persistent < other.persistent;
    }
    return volatile_id < other.volatile_id;
  }
};

struct FileIdHash {
  static std::uint64_t mix(std::uint64_t value) noexcept {
    value += 0x9e3779b97f4a7c15ULL;
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return value;
  }

  std::size_t operator()(const FileId& file) const noexcept {
    const std::uint64_t hash =
        mix(file.persistent) ^ (mix(file.volatile_id) + 0x9e3779b97f4a7c15ULL);
    return static_cast<std::size_t>(hash);
  }
};

inline LeaseKey make_lease_key(std::uint64_t seed) noexcept {
  LeaseKey key{};
  for (unsigned int index = 0; index < 8U; ++index) {
    key.bytes[index] =
        static_cast<std::uint8_t>((seed >> (index * 8U)) & 0xffU);
  }
  for (unsigned int index = 8U; index < 16U; ++index) {
    const unsigned int source = index - 8U;
    key.bytes[index] = static_cast<std::uint8_t>(
        ((seed >> (source * 8U)) & 0xffU) ^ 0x5aU);
  }
  return key;
}

inline FileId make_file_id(std::uint64_t persistent,
                           std::uint64_t volatile_id = 0) noexcept {
  return FileId{persistent, volatile_id};
}

constexpr bool is_legal_lease_state(std::uint32_t state) noexcept {
  return state == kLeaseNone || state == kLegalLeaseR ||
         state == kLegalLeaseRH || state == kLegalLeaseRW ||
         state == kLegalLeaseRWH;
}

// SMB2 permits only NONE, R, RH, RW and RWH.  A request without R cannot
// carry W or H in a grantable state; canonicalize such requests to NONE.
constexpr std::uint32_t canonicalize_lease_state(std::uint32_t requested) noexcept {
  const std::uint32_t masked = requested & kLeaseStateMask;
  if ((masked & kLeaseReadCaching) == 0U) {
    return kLeaseNone;
  }
  return masked;
}

inline const char* lease_state_name(std::uint32_t state) noexcept {
  switch (state) {
    case kLeaseNone:
      return "NONE";
    case kLegalLeaseR:
      return "R";
    case kLegalLeaseRH:
      return "RH";
    case kLegalLeaseRW:
      return "RW";
    case kLegalLeaseRWH:
      return "RWH";
    default:
      return "INVALID";
  }
}

enum class LeaseVersion : std::uint8_t { V1 = 1, V2 = 2 };

enum class OpenIntent : std::uint8_t {
  Read,
  Write,
  Delete,
  RenameOverwrite,
};

enum class ConflictClass : std::uint8_t {
  None,
  ReadOpen,
  WriteOpen,
  DeleteOpen,
  RenameOverwrite,
  ShareModeConflict,
  DirectoryMutation,
};

enum class OpenStatus : std::uint8_t {
  Granted,
  BreakPending,
  SharingViolation,
  InvalidRequest,
};

enum class AckResult : std::uint8_t {
  Accepted,
  UnknownLease,
  NoPendingBreak,
  StaleEpoch,
  InvalidLeaseState,
  NotSubset,
};

enum class DirectoryChange : std::uint8_t {
  Created,
  Deleted,
  Renamed,
};

enum class AccessMask : std::uint32_t {
  None = 0x00U,
  Read = 0x01U,
  Write = 0x02U,
  Delete = 0x04U,
};

enum class ShareMask : std::uint32_t {
  None = 0x00U,
  Read = 0x01U,
  Write = 0x02U,
  Delete = 0x04U,
  ReadWriteDelete = 0x07U,
};

constexpr std::uint32_t access_bits(AccessMask mask) noexcept {
  return static_cast<std::uint32_t>(mask);
}

constexpr std::uint32_t share_bits(ShareMask mask) noexcept {
  return static_cast<std::uint32_t>(mask);
}

AccessMask access_mask_for_intent(OpenIntent intent) noexcept;

struct BreakDecision {
  bool should_break = false;
  std::uint32_t target_state = kLeaseNone;
  bool ack_required = false;
  ConflictClass reason = ConflictClass::None;
};

// Pure conflict matrix.  It is intentionally independent of the coordinator
// so gateway integrations and tests can reason about the wire transition.
BreakDecision plan_lease_break(std::uint32_t current_state,
                               ConflictClass cause) noexcept;

struct LeaseRequest {
  LeaseKey key{};
  std::uint32_t requested_state = kLegalLeaseRH;
  LeaseVersion version = LeaseVersion::V2;
  std::optional<LeaseKey> parent_key;
};

struct OpenRequest {
  FileId file{};
  OpenIntent intent = OpenIntent::Read;
  AccessMask desired_access = AccessMask::Read;
  ShareMask share_access = ShareMask::ReadWriteDelete;
  bool is_directory = false;
  std::optional<LeaseRequest> lease;
  std::uint64_t channel_id = 0;
  std::uint64_t now_ms = 0;
  std::uint64_t ack_timeout_ms = 0;  // 0 selects coordinator default.
  std::optional<FileId> parent_directory;
  DirectoryChange parent_change = DirectoryChange::Created;
  bool notify_parent_directory = false;
};

struct LeaseBreakNotification {
  std::uint64_t break_id = 0;
  LeaseKey lease_key{};
  FileId file{};
  bool is_directory = false;
  std::uint64_t epoch = 0;
  std::uint32_t current_state = kLeaseNone;
  std::uint32_t target_state = kLeaseNone;
  std::uint32_t flags = 0;
  ConflictClass reason = ConflictClass::None;
  std::uint64_t issued_at_ms = 0;
  std::uint64_t deadline_ms = 0;
  std::uint64_t channel_id = 0;

  bool ack_required() const noexcept {
    return (flags & kBreakAckRequiredFlag) != 0;
  }
};

struct LeaseBreakAck {
  LeaseKey lease_key{};
  FileId file{};
  std::uint64_t epoch = 0;
  std::uint32_t lease_state = kLeaseNone;
  std::uint64_t now_ms = 0;
  std::uint64_t channel_id = 0;
};

struct OpenOutcome {
  OpenStatus status = OpenStatus::InvalidRequest;
  std::uint64_t handle_id = 0;
  std::uint64_t waiter_id = 0;
  std::uint32_t granted_lease_state = kLeaseNone;
  bool canonicalized = false;
  bool break_in_progress = false;
  std::vector<LeaseBreakNotification> notifications;
  std::string error;
};

struct AckOutcome {
  AckResult result = AckResult::UnknownLease;
  std::uint64_t expected_epoch = 0;
  std::uint64_t accepted_epoch = 0;
  std::uint32_t applied_state = kLeaseNone;
  std::vector<std::uint64_t> resolved_waiters;
};

struct HandleInfo {
  std::uint64_t id = 0;
  FileId file{};
  bool has_lease = false;
  LeaseKey lease_key{};
  AccessMask desired_access = AccessMask::None;
  ShareMask share_access = ShareMask::None;
  std::uint64_t channel_id = 0;
  std::uint64_t opened_at_ms = 0;
  std::uint32_t requested_lease_state = kLeaseNone;
};

struct LeaseSnapshot {
  LeaseKey key{};
  FileId file{};
  bool is_directory = false;
  std::uint32_t state = kLeaseNone;
  std::uint64_t epoch = 0;
  LeaseVersion version = LeaseVersion::V2;
  bool has_parent_key = false;
  LeaseKey parent_key{};
  std::vector<std::uint64_t> handle_ids;
  bool breaking = false;
  std::uint32_t break_target = kLeaseNone;
  std::uint64_t break_epoch = 0;
  ConflictClass break_reason = ConflictClass::None;
  std::uint64_t deadline_ms = 0;
};

struct DirectoryMutationRequest {
  FileId directory{};
  std::optional<LeaseKey> parent_lease_key;
  DirectoryChange change = DirectoryChange::Created;
  std::optional<LeaseKey> actor_key;
  std::string child_name;
  std::uint64_t now_ms = 0;
  std::uint64_t ack_timeout_ms = 0;
  std::uint64_t channel_id = 0;
};

struct DirectoryMutationResult {
  std::vector<LeaseBreakNotification> notifications;
  std::vector<LeaseKey> immediate_keys;
  std::vector<LeaseKey> ack_required_keys;
};

struct ForcedBreak {
  LeaseKey lease_key{};
  FileId file{};
  std::uint64_t epoch = 0;
  std::uint32_t forced_state = kLeaseNone;
  ConflictClass reason = ConflictClass::None;
};

struct TimeoutReport {
  std::uint64_t now_ms = 0;
  std::vector<ForcedBreak> forced_breaks;
  std::vector<std::uint64_t> resolved_waiters;
};

struct CloseHandleResult {
  bool found = false;
  std::uint64_t handle_id = 0;
  bool lease_cleared = false;
  bool implicit_break_acknowledged = false;
};

struct CoordinatorConfig {
  std::uint64_t default_ack_timeout_ms = 35000;
  bool enforce_share_modes = true;
};

class LeaseCoordinator {
 public:
  explicit LeaseCoordinator(CoordinatorConfig config = CoordinatorConfig{});

  OpenOutcome open(const OpenRequest& request);
  AckOutcome acknowledge(const LeaseBreakAck& ack);
  TimeoutReport expire_due(std::uint64_t now_ms);
  DirectoryMutationResult notify_directory_mutation(
      const DirectoryMutationRequest& mutation);
  CloseHandleResult close_handle(std::uint64_t handle_id,
                                 std::uint64_t now_ms = 0);

  std::vector<LeaseBreakNotification> drain_events();

  std::optional<LeaseSnapshot> lease_snapshot(const FileId& file,
                                              const LeaseKey& key) const;
  std::vector<LeaseSnapshot> leases_on_file(const FileId& file) const;
  std::vector<HandleInfo> handles_on_file(const FileId& file) const;
  std::optional<OpenOutcome> waiter_result(std::uint64_t waiter_id) const;
  std::size_t lease_count() const;

 private:
  struct HandleRecord {
    std::uint64_t id = 0;
    bool has_lease = false;
    LeaseKey lease_key{};
    AccessMask desired_access = AccessMask::None;
    ShareMask share_access = ShareMask::None;
    std::uint64_t channel_id = 0;
    std::uint64_t opened_at_ms = 0;
    std::uint32_t requested_lease_state = kLeaseNone;
  };

  struct PendingBreak {
    std::uint64_t break_id = 0;
    std::uint64_t epoch = 0;
    std::uint32_t current_state = kLeaseNone;
    std::uint32_t target_state = kLeaseNone;
    ConflictClass reason = ConflictClass::None;
    std::uint64_t issued_at_ms = 0;
    std::uint64_t deadline_ms = 0;
    std::uint64_t channel_id = 0;
    std::vector<std::uint64_t> waiter_ids;
  };

  struct LeaseEntry {
    LeaseKey key{};
    FileId file{};
    bool is_directory = false;
    std::uint32_t state = kLeaseNone;
    std::uint64_t epoch = 0;
    LeaseVersion version = LeaseVersion::V2;
    std::optional<LeaseKey> parent_key;
    std::vector<std::uint64_t> handle_ids;
    std::optional<PendingBreak> pending;
  };

  struct FileEntry {
    FileId id{};
    bool is_directory = false;
    std::map<LeaseKey, LeaseEntry> leases;
    std::vector<HandleRecord> handles;
  };

  struct HandleLocation {
    FileId file{};
    bool has_lease = false;
    LeaseKey lease_key{};
  };

  struct PendingOpenRecord {
    std::uint64_t id = 0;
    OpenRequest request;
    std::vector<LeaseKey> awaited_keys;
    OpenOutcome outcome;
    bool completed = false;
  };

  struct BreakDispatchContext {
    std::uint64_t now_ms = 0;
    std::uint64_t ack_timeout_ms = 35000;
    std::uint64_t channel_id = 0;
  };

  FileEntry& get_or_create_file_locked(const FileId& file, bool is_directory);
  std::uint64_t timeout_for(const OpenRequest& request) const;
  std::uint64_t timeout_for(const DirectoryMutationRequest& mutation) const;
  BreakDecision decision_for_request(const OpenRequest& request,
                                     std::uint32_t current_state) const;
  std::vector<std::pair<std::uint64_t, LeaseKey>> find_share_conflicts_locked(
      const FileEntry& file, const OpenRequest& request) const;
  LeaseBreakNotification issue_break_locked(LeaseEntry& lease,
                                             const BreakDecision& decision,
                                             const BreakDispatchContext& context,
                                             std::uint64_t waiter_id);
  OpenOutcome process_open_locked(const OpenRequest& request,
                                  PendingOpenRecord* reuse_waiter);
  OpenOutcome grant_open_locked(const OpenRequest& request);
  void resolve_break_locked(LeaseEntry& lease, std::uint32_t applied_state,
                             bool forced, std::uint64_t now_ms,
                             TimeoutReport* report);
  void pump_pending_opens_locked(std::uint64_t now_ms);
  PendingOpenRecord* find_waiter_locked(std::uint64_t waiter_id);
  LeaseSnapshot snapshot_of_locked(const LeaseEntry& lease) const;

  mutable std::mutex mutex_;
  CoordinatorConfig config_;
  std::unordered_map<FileId, FileEntry, FileIdHash> files_;
  std::unordered_map<std::uint64_t, HandleLocation> handle_index_;
  std::vector<PendingOpenRecord> pending_opens_;
  std::vector<LeaseBreakNotification> event_queue_;
  std::uint64_t next_handle_id_ = 1;
  std::uint64_t next_waiter_id_ = 1;
  std::uint64_t next_break_id_ = 1;
  std::uint64_t current_time_ms_ = 0;
};

}  // namespace smb3lease

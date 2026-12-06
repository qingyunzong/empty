#include "smb3/lease_coordinator.hpp"

#include <algorithm>
#include <utility>

namespace smb3lease {

namespace {

constexpr std::uint32_t kRWMask = kLeaseReadCaching | kLeaseWriteCaching;
constexpr std::uint32_t kRHHMask = kLeaseReadCaching | kLeaseHandleCaching;

bool mask_is_subset(std::uint32_t candidate, std::uint32_t allowed) noexcept {
  return (candidate & (kLeaseStateMask ^ allowed)) == 0U ||
         (candidate & ~allowed) == 0U;
}

std::uint32_t merge_break_targets(std::uint32_t first,
                                  std::uint32_t second) noexcept {
  return canonicalize_lease_state(first & second);
}

}  // namespace

AccessMask access_mask_for_intent(OpenIntent intent) noexcept {
  switch (intent) {
    case OpenIntent::Read:
      return AccessMask::Read;
    case OpenIntent::Write:
      return AccessMask::Write;
    case OpenIntent::Delete:
      return AccessMask::Delete;
    case OpenIntent::RenameOverwrite:
      return static_cast<AccessMask>(
          access_bits(AccessMask::Write) | access_bits(AccessMask::Delete));
  }
  return AccessMask::None;
}

BreakDecision plan_lease_break(std::uint32_t current_state,
                               ConflictClass cause) noexcept {
  BreakDecision decision;
  decision.reason = cause;

  const std::uint32_t current = canonicalize_lease_state(current_state);
  if (current == kLeaseNone || cause == ConflictClass::None) {
    return decision;
  }

  switch (cause) {
    case ConflictClass::ReadOpen: {
      if ((current & kLeaseWriteCaching) != 0U) {
        decision.should_break = true;
        decision.target_state =
            canonicalize_lease_state(current & (kLeaseStateMask ^
                                              kLeaseWriteCaching));
        decision.ack_required = current != kLegalLeaseR;
      }
      break;
    }

    case ConflictClass::ShareModeConflict: {
      if ((current & kLeaseHandleCaching) != 0U) {
        decision.should_break = true;
        decision.target_state =
            canonicalize_lease_state(current & (kLeaseStateMask ^
                                              kLeaseHandleCaching));
        decision.ack_required = current != kLegalLeaseR;
      }
      break;
    }

    case ConflictClass::WriteOpen:
    case ConflictClass::DeleteOpen:
    case ConflictClass::RenameOverwrite:
    case ConflictClass::DirectoryMutation:
      decision.should_break = true;
      decision.target_state = kLeaseNone;
      // MS-SMB2 sends ACK_REQUIRED for every non-R current lease.  A pure R
      // break is an asynchronous cache invalidation with no acknowledgment.
      decision.ack_required = current != kLegalLeaseR;
      break;

    case ConflictClass::None:
      break;
  }

  return decision;
}

LeaseCoordinator::LeaseCoordinator(CoordinatorConfig config)
    : config_(std::move(config)) {}

std::uint64_t LeaseCoordinator::timeout_for(
    const OpenRequest& request) const {
  return request.ack_timeout_ms != 0U ? request.ack_timeout_ms
                                     : config_.default_ack_timeout_ms;
}

std::uint64_t LeaseCoordinator::timeout_for(
    const DirectoryMutationRequest& mutation) const {
  return mutation.ack_timeout_ms != 0U ? mutation.ack_timeout_ms
                                       : config_.default_ack_timeout_ms;
}

LeaseCoordinator::FileEntry& LeaseCoordinator::get_or_create_file_locked(
    const FileId& file, bool is_directory) {
  auto iterator = files_.find(file);
  if (iterator == files_.end()) {
    FileEntry entry;
    entry.id = file;
    entry.is_directory = is_directory;
    iterator = files_.emplace(file, std::move(entry)).first;
  } else if (is_directory) {
    iterator->second.is_directory = true;
  }
  return iterator->second;
}

BreakDecision LeaseCoordinator::decision_for_request(
    const OpenRequest& request, std::uint32_t current_state) const {
  ConflictClass cause = ConflictClass::None;
  switch (request.intent) {
    case OpenIntent::Read:
      cause = ConflictClass::ReadOpen;
      break;
    case OpenIntent::Write:
      cause = ConflictClass::WriteOpen;
      break;
    case OpenIntent::Delete:
      cause = ConflictClass::DeleteOpen;
      break;
    case OpenIntent::RenameOverwrite:
      cause = ConflictClass::RenameOverwrite;
      break;
  }
  return plan_lease_break(current_state, cause);
}

std::vector<std::pair<std::uint64_t, LeaseKey>>
LeaseCoordinator::find_share_conflicts_locked(
    const FileEntry& file, const OpenRequest& request) const {
  std::vector<std::pair<std::uint64_t, LeaseKey>> conflicts;

  std::uint32_t new_desired = access_bits(request.desired_access);
  if (new_desired == 0U) {
    new_desired = access_bits(access_mask_for_intent(request.intent));
  }
  const std::uint32_t new_share = share_bits(request.share_access);

  for (const HandleRecord& handle : file.handles) {
    const std::uint32_t old_desired = access_bits(handle.desired_access);
    const std::uint32_t old_share = share_bits(handle.share_access);

    const bool old_access_shared_by_new =
        mask_is_subset(old_desired, new_share);
    const bool new_access_shared_by_old =
        mask_is_subset(new_desired, old_share);

    if (!old_access_shared_by_new || !new_access_shared_by_old) {
      conflicts.emplace_back(handle.id,
                             handle.has_lease ? handle.lease_key : LeaseKey{});
    }
  }

  return conflicts;
}

LeaseBreakNotification LeaseCoordinator::issue_break_locked(
    LeaseEntry& lease, const BreakDecision& decision,
    const BreakDispatchContext& context, std::uint64_t waiter_id) {
  LeaseBreakNotification notification;
  notification.break_id = next_break_id_++;
  notification.lease_key = lease.key;
  notification.file = lease.file;
  notification.is_directory = lease.is_directory;
  notification.current_state = lease.state;
  notification.target_state = decision.target_state;
  notification.flags =
      decision.ack_required ? kBreakAckRequiredFlag : kLeaseNone;
  notification.reason = decision.reason;
  notification.issued_at_ms = context.now_ms;
  notification.channel_id = context.channel_id;

  ++lease.epoch;
  notification.epoch = lease.epoch;

  if (decision.ack_required) {
    PendingBreak pending;
    pending.break_id = notification.break_id;
    pending.epoch = notification.epoch;
    pending.current_state = notification.current_state;
    pending.target_state = notification.target_state;
    pending.reason = decision.reason;
    pending.issued_at_ms = context.now_ms;
    pending.deadline_ms = context.now_ms + context.ack_timeout_ms;
    pending.channel_id = context.channel_id;

    if (lease.pending.has_value()) {
      pending.waiter_ids = lease.pending->waiter_ids;
      pending.deadline_ms =
          std::min(pending.deadline_ms, lease.pending->deadline_ms);
    }

    if (waiter_id != 0U &&
        std::find(pending.waiter_ids.begin(), pending.waiter_ids.end(),
                  waiter_id) == pending.waiter_ids.end()) {
      pending.waiter_ids.push_back(waiter_id);
    }

    notification.deadline_ms = pending.deadline_ms;
    lease.pending.emplace(std::move(pending));
  } else {
    lease.state = decision.target_state;
    notification.deadline_ms = 0;
  }

  event_queue_.push_back(notification);
  return notification;
}

OpenOutcome LeaseCoordinator::grant_open_locked(const OpenRequest& request) {
  OpenOutcome outcome;
  outcome.status = OpenStatus::Granted;

  FileEntry& file =
      get_or_create_file_locked(request.file, request.is_directory);
  const std::uint64_t handle_id = next_handle_id_++;

  HandleRecord handle;
  handle.id = handle_id;
  handle.desired_access = request.desired_access;
  handle.share_access = request.share_access;
  handle.channel_id = request.channel_id;
  handle.opened_at_ms = request.now_ms;

  std::uint32_t requested_state = kLeaseNone;
  bool canonicalized = false;
  if (request.lease.has_value()) {
    const LeaseRequest& lease_request = *request.lease;
    requested_state = canonicalize_lease_state(lease_request.requested_state);
    canonicalized = requested_state != lease_request.requested_state;
    handle.has_lease = true;
    handle.lease_key = lease_request.key;
    handle.requested_lease_state = requested_state;
  }

  file.handles.push_back(handle);
  handle_index_.emplace(
      handle_id,
      HandleLocation{request.file, handle.has_lease, handle.lease_key});

  outcome.handle_id = handle_id;
  outcome.canonicalized = canonicalized;

  if (request.lease.has_value()) {
    const LeaseKey& key = request.lease->key;
    auto insertion = file.leases.emplace(key, LeaseEntry{});
    LeaseEntry& lease = insertion.first->second;

    if (insertion.second) {
      lease.key = key;
      lease.file = request.file;
      lease.is_directory = request.is_directory;
      lease.state = requested_state;
      lease.epoch = 0;
      lease.version = request.lease->version;
      lease.parent_key = request.lease->parent_key;
    } else {
      lease.is_directory = lease.is_directory || request.is_directory;
      if (request.lease->parent_key.has_value()) {
        lease.parent_key = request.lease->parent_key;
      }
      if (!lease.pending.has_value()) {
        lease.state = canonicalize_lease_state(lease.state | requested_state);
      }
    }

    lease.handle_ids.push_back(handle_id);
    outcome.granted_lease_state = lease.state;
    outcome.break_in_progress = lease.pending.has_value();
  }

  return outcome;
}

LeaseCoordinator::PendingOpenRecord* LeaseCoordinator::find_waiter_locked(
    std::uint64_t waiter_id) {
  for (PendingOpenRecord& waiter : pending_opens_) {
    if (waiter.id == waiter_id) {
      return &waiter;
    }
  }
  return nullptr;
}

OpenOutcome LeaseCoordinator::process_open_locked(
    const OpenRequest& request, PendingOpenRecord* reuse_waiter) {
  OpenOutcome outcome;

  if (request.lease.has_value() &&
      request.lease->key == LeaseKey{}) {
    outcome.status = OpenStatus::InvalidRequest;
    outcome.error = "LeaseKey must be non-zero";
    return outcome;
  }
  if (request.lease.has_value() &&
      (request.lease->requested_state & ~kLeaseStateMask) != 0U) {
    outcome.status = OpenStatus::InvalidRequest;
    outcome.error = "LeaseState contains reserved bits";
    return outcome;
  }

  FileEntry& file =
      get_or_create_file_locked(request.file, request.is_directory);

  if (config_.enforce_share_modes) {
    const std::vector<std::pair<std::uint64_t, LeaseKey>> conflicts =
        find_share_conflicts_locked(file, request);
    if (!conflicts.empty()) {
      outcome.status = OpenStatus::SharingViolation;
      outcome.error = "Requested access/share mode conflicts with an open handle";

      std::vector<LeaseKey> conflict_keys;
      for (const auto& [conflicting_handle, lease_key] : conflicts) {
        (void)conflicting_handle;
        if (request.lease.has_value() && request.lease->key == lease_key) {
          continue;
        }
        if (std::find(conflict_keys.begin(), conflict_keys.end(), lease_key) ==
            conflict_keys.end()) {
          conflict_keys.push_back(lease_key);
        }
      }

      for (const LeaseKey& lease_key : conflict_keys) {
        auto lease_iterator = file.leases.find(lease_key);
        if (lease_iterator == file.leases.end() ||
            lease_iterator->second.state == kLeaseNone) {
          continue;
        }

        BreakDecision decision = plan_lease_break(
            lease_iterator->second.state, ConflictClass::ShareModeConflict);
        if (lease_iterator->second.pending.has_value() &&
            decision.should_break) {
          decision.target_state = merge_break_targets(
              lease_iterator->second.pending->target_state,
              decision.target_state);
        }
        if (!decision.should_break) {
          continue;
        }

        const BreakDispatchContext context{request.now_ms,
                                           timeout_for(request),
                                           request.channel_id};
        outcome.notifications.push_back(
            issue_break_locked(lease_iterator->second, decision, context, 0));
      }
      return outcome;
    }
  }

  if (request.lease.has_value()) {
    auto existing_lease = file.leases.find(request.lease->key);
    if (existing_lease != file.leases.end()) {
      return grant_open_locked(request);
    }
  }

  struct PlannedBreak {
    LeaseKey key;
    BreakDecision decision;
  };
  std::vector<PlannedBreak> planned;

  for (auto& [key, lease] : file.leases) {
    if (request.lease.has_value() && request.lease->key == key) {
      continue;
    }
    if (lease.state == kLeaseNone) {
      continue;
    }

    BreakDecision decision = decision_for_request(request, lease.state);
    if (!decision.should_break) {
      continue;
    }
    if (lease.pending.has_value()) {
      decision.target_state =
          merge_break_targets(lease.pending->target_state,
                              decision.target_state);
      decision.ack_required = true;
    }
    planned.push_back(PlannedBreak{key, decision});
  }

  const bool has_ack_break =
      std::any_of(planned.begin(), planned.end(),
                  [](const PlannedBreak& item) {
                    return item.decision.ack_required;
                  });

  PendingOpenRecord* waiter = reuse_waiter;
  std::uint64_t waiter_id = 0;
  if (has_ack_break) {
    if (waiter == nullptr) {
      waiter_id = next_waiter_id_++;
      pending_opens_.push_back(PendingOpenRecord{});
      waiter = &pending_opens_.back();
      waiter->id = waiter_id;
      waiter->request = request;
    } else {
      waiter_id = waiter->id;
      waiter->awaited_keys.clear();
      waiter->completed = false;
    }
  }

  const BreakDispatchContext context{request.now_ms, timeout_for(request),
                                      request.channel_id};
  for (PlannedBreak& item : planned) {
    auto lease_iterator = file.leases.find(item.key);
    if (lease_iterator == file.leases.end()) {
      continue;
    }

    LeaseBreakNotification notification = issue_break_locked(
        lease_iterator->second, item.decision, context, waiter_id);
    outcome.notifications.push_back(notification);

    if (item.decision.ack_required && waiter != nullptr) {
      waiter->awaited_keys.push_back(item.key);
    }
  }

  if (!has_ack_break) {
    OpenOutcome granted = grant_open_locked(request);
    granted.notifications = std::move(outcome.notifications);
    return granted;
  }

  outcome.status = OpenStatus::BreakPending;
  outcome.waiter_id = waiter->id;
  waiter->outcome = outcome;
  return outcome;
}

OpenOutcome LeaseCoordinator::open(const OpenRequest& request) {
  std::lock_guard<std::mutex> lock(mutex_);
  current_time_ms_ = std::max(current_time_ms_, request.now_ms);
  return process_open_locked(request, nullptr);
}

void LeaseCoordinator::resolve_break_locked(
    LeaseEntry& lease, std::uint32_t applied_state, bool forced,
    std::uint64_t now_ms, TimeoutReport* report) {
  if (!lease.pending.has_value()) {
    return;
  }

  PendingBreak pending = std::move(*lease.pending);
  lease.pending.reset();
  lease.state = applied_state;
  (void)now_ms;
  (void)forced;

  for (std::uint64_t waiter_id : pending.waiter_ids) {
    PendingOpenRecord* waiter = find_waiter_locked(waiter_id);
    if (waiter == nullptr) {
      continue;
    }
    auto key_iterator = std::find(waiter->awaited_keys.begin(),
                                  waiter->awaited_keys.end(), lease.key);
    if (key_iterator != waiter->awaited_keys.end()) {
      waiter->awaited_keys.erase(key_iterator);
    }
    if (report != nullptr) {
      report->resolved_waiters.push_back(waiter_id);
    }
  }

  if (report != nullptr) {
    report->forced_breaks.push_back(ForcedBreak{
        lease.key, lease.file, pending.epoch, applied_state, pending.reason});
  }
}

void LeaseCoordinator::pump_pending_opens_locked(std::uint64_t now_ms) {
  (void)now_ms;
  for (PendingOpenRecord& waiter : pending_opens_) {
    if (waiter.completed || !waiter.awaited_keys.empty()) {
      continue;
    }

    OpenOutcome result = process_open_locked(waiter.request, &waiter);
    waiter.outcome = result;
    if (result.status == OpenStatus::Granted ||
        result.status == OpenStatus::SharingViolation ||
        result.status == OpenStatus::InvalidRequest) {
      waiter.completed = true;
    }
  }
}

AckOutcome LeaseCoordinator::acknowledge(const LeaseBreakAck& ack) {
  std::lock_guard<std::mutex> lock(mutex_);
  current_time_ms_ = std::max(current_time_ms_, ack.now_ms);

  AckOutcome result;
  auto file_iterator = files_.find(ack.file);
  if (file_iterator == files_.end()) {
    result.result = AckResult::UnknownLease;
    return result;
  }
  auto lease_iterator = file_iterator->second.leases.find(ack.lease_key);
  if (lease_iterator == file_iterator->second.leases.end()) {
    result.result = AckResult::UnknownLease;
    return result;
  }

  LeaseEntry& lease = lease_iterator->second;
  if (!lease.pending.has_value()) {
    result.result = AckResult::NoPendingBreak;
    return result;
  }

  const PendingBreak& pending = *lease.pending;
  result.expected_epoch = pending.epoch;
  if (ack.epoch != pending.epoch) {
    result.result = AckResult::StaleEpoch;
    return result;
  }

  if (!is_legal_lease_state(ack.lease_state)) {
    result.result = AckResult::InvalidLeaseState;
    return result;
  }
  if ((ack.lease_state & ~pending.target_state) != 0U) {
    result.result = AckResult::NotSubset;
    return result;
  }

  result.result = AckResult::Accepted;
  result.accepted_epoch = pending.epoch;
  result.applied_state = ack.lease_state;
  result.resolved_waiters = pending.waiter_ids;

  resolve_break_locked(lease, ack.lease_state, false, ack.now_ms, nullptr);
  pump_pending_opens_locked(ack.now_ms);
  return result;
}

TimeoutReport LeaseCoordinator::expire_due(std::uint64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  current_time_ms_ = std::max(current_time_ms_, now_ms);

  TimeoutReport report;
  report.now_ms = now_ms;

  for (auto& [file_id, file] : files_) {
    (void)file_id;
    for (auto& [key, lease] : file.leases) {
      (void)key;
      if (lease.pending.has_value() &&
          lease.pending->deadline_ms <= now_ms) {
        const std::uint32_t forced_state = lease.pending->target_state;
        resolve_break_locked(lease, forced_state, true, now_ms, &report);
      }
    }
  }

  pump_pending_opens_locked(now_ms);
  return report;
}

DirectoryMutationResult LeaseCoordinator::notify_directory_mutation(
    const DirectoryMutationRequest& mutation) {
  std::lock_guard<std::mutex> lock(mutex_);
  current_time_ms_ = std::max(current_time_ms_, mutation.now_ms);

  DirectoryMutationResult result;
  FileId resolved_directory = mutation.directory;
  auto file_iterator = files_.find(resolved_directory);
  if (file_iterator == files_.end() && mutation.parent_lease_key.has_value()) {
    for (auto& [candidate_id, candidate_file] : files_) {
      for (const auto& [candidate_key, candidate_lease] :
           candidate_file.leases) {
        if (candidate_key == *mutation.parent_lease_key &&
            candidate_lease.is_directory) {
          resolved_directory = candidate_id;
          break;
        }
      }
      if (resolved_directory == candidate_id) {
        break;
      }
    }
    file_iterator = files_.find(resolved_directory);
  }
  if (file_iterator == files_.end() || !file_iterator->second.is_directory) {
    return result;
  }

  FileEntry& directory = file_iterator->second;
  const BreakDispatchContext context{mutation.now_ms,
                                    timeout_for(mutation),
                                    mutation.channel_id};

  for (auto& [key, lease] : directory.leases) {
    if (mutation.actor_key.has_value() && key == *mutation.actor_key) {
      continue;
    }
    if (lease.state == kLeaseNone && !lease.pending.has_value()) {
      continue;
    }

    BreakDecision decision =
        plan_lease_break(lease.state, ConflictClass::DirectoryMutation);
    if (!decision.should_break) {
      continue;
    }
    if (lease.pending.has_value()) {
      decision.target_state =
          merge_break_targets(lease.pending->target_state,
                              decision.target_state);
      decision.ack_required = true;
    }

    result.notifications.push_back(
        issue_break_locked(lease, decision, context, 0));
    if (decision.ack_required) {
      result.ack_required_keys.push_back(key);
    } else {
      result.immediate_keys.push_back(key);
    }
  }

  return result;
}

CloseHandleResult LeaseCoordinator::close_handle(
    std::uint64_t handle_id, std::uint64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  current_time_ms_ = std::max(current_time_ms_, now_ms);

  CloseHandleResult result;
  auto index_iterator = handle_index_.find(handle_id);
  if (index_iterator == handle_index_.end()) {
    return result;
  }

  const HandleLocation location = index_iterator->second;
  auto file_iterator = files_.find(location.file);
  if (file_iterator == files_.end()) {
    handle_index_.erase(index_iterator);
    return result;
  }

  FileEntry& file = file_iterator->second;
  auto handle_iterator = std::find_if(
      file.handles.begin(), file.handles.end(),
      [handle_id](const HandleRecord& handle) {
        return handle.id == handle_id;
      });
  if (handle_iterator == file.handles.end()) {
    handle_index_.erase(index_iterator);
    return result;
  }

  file.handles.erase(handle_iterator);
  handle_index_.erase(index_iterator);

  result.found = true;
  result.handle_id = handle_id;

  LeaseEntry* lease = nullptr;
  if (location.has_lease) {
    auto lease_iterator = file.leases.find(location.lease_key);
    if (lease_iterator != file.leases.end()) {
      lease = &lease_iterator->second;
      auto id_iterator = std::find(lease->handle_ids.begin(),
                                    lease->handle_ids.end(), handle_id);
      if (id_iterator != lease->handle_ids.end()) {
        lease->handle_ids.erase(id_iterator);
      }
    }
  }

  if (lease != nullptr) {
    if (lease->pending.has_value() && lease->handle_ids.empty()) {
      const std::uint32_t implicit_state = lease->pending->target_state;
      resolve_break_locked(*lease, implicit_state, true, now_ms, nullptr);
      result.implicit_break_acknowledged = true;
      pump_pending_opens_locked(now_ms);
    } else if (!lease->pending.has_value()) {
      std::uint32_t remaining_state = kLeaseNone;
      for (std::uint64_t remaining_id : lease->handle_ids) {
        auto remaining = std::find_if(
            file.handles.begin(), file.handles.end(),
            [remaining_id](const HandleRecord& handle) {
              return handle.id == remaining_id;
            });
        if (remaining != file.handles.end() && remaining->has_lease &&
            remaining->lease_key == lease->key) {
          remaining_state |= remaining->requested_lease_state;
        }
      }
      lease->state = canonicalize_lease_state(remaining_state);
      if (lease->handle_ids.empty()) {
        result.lease_cleared = true;
      }
    }
  }

  return result;
}

std::vector<LeaseBreakNotification> LeaseCoordinator::drain_events() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<LeaseBreakNotification> events;
  events.swap(event_queue_);
  return events;
}

LeaseSnapshot LeaseCoordinator::snapshot_of_locked(
    const LeaseEntry& lease) const {
  LeaseSnapshot snapshot;
  snapshot.key = lease.key;
  snapshot.file = lease.file;
  snapshot.is_directory = lease.is_directory;
  snapshot.state = lease.state;
  snapshot.epoch = lease.epoch;
  snapshot.version = lease.version;
  snapshot.has_parent_key = lease.parent_key.has_value();
  if (lease.parent_key.has_value()) {
    snapshot.parent_key = *lease.parent_key;
  }
  snapshot.handle_ids = lease.handle_ids;
  snapshot.breaking = lease.pending.has_value();
  if (lease.pending.has_value()) {
    snapshot.break_target = lease.pending->target_state;
    snapshot.break_epoch = lease.pending->epoch;
    snapshot.break_reason = lease.pending->reason;
    snapshot.deadline_ms = lease.pending->deadline_ms;
  }
  return snapshot;
}

std::optional<LeaseSnapshot> LeaseCoordinator::lease_snapshot(
    const FileId& file, const LeaseKey& key) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto file_iterator = files_.find(file);
  if (file_iterator == files_.end()) {
    return std::nullopt;
  }
  auto lease_iterator = file_iterator->second.leases.find(key);
  if (lease_iterator == file_iterator->second.leases.end()) {
    return std::nullopt;
  }
  return snapshot_of_locked(lease_iterator->second);
}

std::vector<LeaseSnapshot> LeaseCoordinator::leases_on_file(
    const FileId& file) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<LeaseSnapshot> snapshots;
  auto file_iterator = files_.find(file);
  if (file_iterator == files_.end()) {
    return snapshots;
  }
  snapshots.reserve(file_iterator->second.leases.size());
  for (const auto& [key, lease] : file_iterator->second.leases) {
    (void)key;
    snapshots.push_back(snapshot_of_locked(lease));
  }
  return snapshots;
}

std::vector<HandleInfo> LeaseCoordinator::handles_on_file(
    const FileId& file) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<HandleInfo> handles;
  auto file_iterator = files_.find(file);
  if (file_iterator == files_.end()) {
    return handles;
  }
  handles.reserve(file_iterator->second.handles.size());
  for (const HandleRecord& record : file_iterator->second.handles) {
    HandleInfo info;
    info.id = record.id;
    info.file = file;
    info.has_lease = record.has_lease;
    info.lease_key = record.lease_key;
    info.desired_access = record.desired_access;
    info.share_access = record.share_access;
    info.channel_id = record.channel_id;
    info.opened_at_ms = record.opened_at_ms;
    info.requested_lease_state = record.requested_lease_state;
    handles.push_back(info);
  }
  return handles;
}

std::optional<OpenOutcome> LeaseCoordinator::waiter_result(
    std::uint64_t waiter_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const PendingOpenRecord& waiter : pending_opens_) {
    if (waiter.id == waiter_id) {
      return waiter.outcome;
    }
  }
  return std::nullopt;
}

std::size_t LeaseCoordinator::lease_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::size_t count = 0;
  for (const auto& [file_id, file] : files_) {
    (void)file_id;
    count += file.leases.size();
  }
  return count;
}

}  // namespace smb3lease

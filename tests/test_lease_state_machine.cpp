#include "smb3/lease_coordinator.hpp"

#include <iostream>
#include <string>
#include <vector>

using namespace smb3lease;

namespace {

int g_check_count = 0;
int g_failure_count = 0;

#define CHECK(condition)                                                      \
  do {                                                                         \
    ++g_check_count;                                                           \
    if (!(condition)) {                                                        \
      ++g_failure_count;                                                       \
      std::cerr << "CHECK failed: " << __FILE__ << ':' << __LINE__            \
                 << " [" << #condition << "]\n";                                \
    }                                                                          \
  } while (0)

#define CHECK_EQ(actual, expected)                                              \
  do {                                                                         \
    auto check_actual = (actual);                                              \
    auto check_expected = (expected);                                         \
    ++g_check_count;                                                           \
    if (!(check_actual == check_expected)) {                                   \
      ++g_failure_count;                                                       \
      std::cerr << "CHECK_EQ failed: " << __FILE__ << ':' << __LINE__          \
                 << " [" << #actual << " == " << #expected << "]\n";           \
    }                                                                          \
  } while (0)

LeaseKey client_key(std::uint64_t seed) { return make_lease_key(seed); }

FileId target_file(std::uint64_t id) { return make_file_id(id); }

OpenRequest make_open_request(const FileId& file, const LeaseKey& key,
                               OpenIntent intent, std::uint64_t now_ms,
                               std::uint32_t lease_state = kLegalLeaseRWH,
                               bool include_lease = true) {
  OpenRequest request;
  request.file = file;
  request.intent = intent;
  request.desired_access = access_mask_for_intent(intent);
  request.share_access = ShareMask::ReadWriteDelete;
  request.now_ms = now_ms;
  if (include_lease) {
    LeaseRequest lease;
    lease.key = key;
    lease.requested_state = lease_state;
    lease.version = LeaseVersion::V2;
    request.lease = lease;
  }
  return request;
}

LeaseBreakAck make_ack(const LeaseKey& key, const FileId& file,
                       std::uint64_t epoch, std::uint32_t state,
                       std::uint64_t now_ms,
                       std::uint64_t channel_id = 0) {
  LeaseBreakAck ack;
  ack.lease_key = key;
  ack.file = file;
  ack.epoch = epoch;
  ack.lease_state = state;
  ack.now_ms = now_ms;
  ack.channel_id = channel_id;
  return ack;
}

const LeaseBreakNotification* find_notification(
    const OpenOutcome& outcome, const LeaseKey& key) {
  for (const LeaseBreakNotification& notification : outcome.notifications) {
    if (notification.lease_key == key) {
      return &notification;
    }
  }
  return nullptr;
}

void check_decision(std::uint32_t current, ConflictClass cause,
                    bool should_break, std::uint32_t target,
                    bool ack_required) {
  const BreakDecision decision = plan_lease_break(current, cause);
  CHECK_EQ(decision.should_break, should_break);
  CHECK_EQ(decision.target_state, target);
  CHECK_EQ(decision.ack_required, ack_required);
  CHECK_EQ(static_cast<int>(decision.reason), static_cast<int>(cause));
}

void test_mask_canonicalization() {
  CHECK(is_legal_lease_state(kLeaseNone));
  CHECK(is_legal_lease_state(kLegalLeaseR));
  CHECK(is_legal_lease_state(kLegalLeaseRH));
  CHECK(is_legal_lease_state(kLegalLeaseRW));
  CHECK(is_legal_lease_state(kLegalLeaseRWH));
  CHECK(!is_legal_lease_state(kLeaseWriteCaching));
  CHECK(!is_legal_lease_state(kLeaseHandleCaching));
  CHECK(!is_legal_lease_state(kLeaseWriteCaching | kLeaseHandleCaching));

  CHECK_EQ(canonicalize_lease_state(kLeaseNone), kLeaseNone);
  CHECK_EQ(canonicalize_lease_state(kLeaseWriteCaching), kLeaseNone);
  CHECK_EQ(canonicalize_lease_state(kLeaseHandleCaching), kLeaseNone);
  CHECK_EQ(canonicalize_lease_state(
               kLeaseWriteCaching | kLeaseHandleCaching),
           kLeaseNone);
  CHECK_EQ(canonicalize_lease_state(kLegalLeaseRWH), kLegalLeaseRWH);
  CHECK_EQ(canonicalize_lease_state(kLegalLeaseRH | 0x10U), kLegalLeaseRH);

  CHECK_EQ(std::string(lease_state_name(kLegalLeaseR)), std::string("R"));
  CHECK_EQ(std::string(lease_state_name(kLegalLeaseRH)), std::string("RH"));
  CHECK_EQ(std::string(lease_state_name(kLegalLeaseRW)), std::string("RW"));
  CHECK_EQ(std::string(lease_state_name(kLegalLeaseRWH)),
           std::string("RWH"));
}

void test_conflict_matrix() {
  check_decision(kLegalLeaseR, ConflictClass::ReadOpen, false, kLeaseNone,
                 false);
  check_decision(kLegalLeaseRH, ConflictClass::ReadOpen, false, kLeaseNone,
                 false);
  check_decision(kLegalLeaseRW, ConflictClass::ReadOpen, true,
                 kLegalLeaseR, true);
  check_decision(kLegalLeaseRWH, ConflictClass::ReadOpen, true,
                 kLegalLeaseRH, true);

  const ConflictClass all_break_causes[] = {
      ConflictClass::WriteOpen,
      ConflictClass::DeleteOpen,
      ConflictClass::RenameOverwrite,
      ConflictClass::DirectoryMutation,
  };
  const std::uint32_t states[] = {kLegalLeaseR, kLegalLeaseRH,
                                  kLegalLeaseRW, kLegalLeaseRWH};
  for (ConflictClass cause : all_break_causes) {
    check_decision(kLegalLeaseR, cause, true, kLeaseNone, false);
    check_decision(kLegalLeaseRH, cause, true, kLeaseNone, true);
    check_decision(kLegalLeaseRW, cause, true, kLeaseNone, true);
    check_decision(kLegalLeaseRWH, cause, true, kLeaseNone, true);
    for (std::uint32_t state : states) {
      const BreakDecision decision = plan_lease_break(state, cause);
      CHECK(decision.should_break);
      CHECK_EQ(decision.target_state, kLeaseNone);
    }
  }

  check_decision(kLegalLeaseR, ConflictClass::ShareModeConflict, false,
                 kLeaseNone, false);
  check_decision(kLegalLeaseRH, ConflictClass::ShareModeConflict, true,
                 kLegalLeaseR, true);
  check_decision(kLegalLeaseRW, ConflictClass::ShareModeConflict, false,
                 kLeaseNone, false);
  check_decision(kLegalLeaseRWH, ConflictClass::ShareModeConflict, true,
                 kLegalLeaseRW, true);
}

void test_same_client_multiple_handles_share_without_break() {
  LeaseCoordinator coordinator;
  const FileId file = target_file(1001);
  const LeaseKey client = client_key(1001);

  OpenRequest first =
      make_open_request(file, client, OpenIntent::Write, 0, kLegalLeaseRWH);
  const OpenOutcome first_outcome = coordinator.open(first);
  CHECK_EQ(first_outcome.status, OpenStatus::Granted);
  CHECK_EQ(first_outcome.notifications.size(), 0U);
  const std::uint64_t first_handle = first_outcome.handle_id;

  OpenRequest second =
      make_open_request(file, client, OpenIntent::Read, 10, kLegalLeaseRWH);
  const OpenOutcome second_outcome = coordinator.open(second);
  CHECK_EQ(second_outcome.status, OpenStatus::Granted);
  CHECK_EQ(second_outcome.notifications.size(), 0U);
  CHECK(second_outcome.handle_id != first_handle);

  const std::optional<LeaseSnapshot> snapshot =
      coordinator.lease_snapshot(file, client);
  CHECK(snapshot.has_value());
  CHECK_EQ(snapshot->state, kLegalLeaseRWH);
  CHECK_EQ(snapshot->handle_ids.size(), 2U);
  CHECK(coordinator.drain_events().empty());

  const FileId upgrade_file = target_file(1002);
  const OpenOutcome read_only = coordinator.open(
      make_open_request(upgrade_file, client, OpenIntent::Read, 0,
                        kLegalLeaseR));
  CHECK_EQ(read_only.status, OpenStatus::Granted);
  CHECK_EQ(coordinator.lease_snapshot(upgrade_file, client)->state,
           kLegalLeaseR);

  const OpenOutcome upgraded = coordinator.open(
      make_open_request(upgrade_file, client, OpenIntent::Write, 1,
                        kLegalLeaseRWH));
  CHECK_EQ(upgraded.status, OpenStatus::Granted);
  CHECK_EQ(upgraded.notifications.size(), 0U);
  CHECK_EQ(coordinator.lease_snapshot(upgrade_file, client)->state,
           kLegalLeaseRWH);
  CHECK_EQ(
      coordinator.lease_snapshot(upgrade_file, client)->handle_ids.size(),
      2U);

  const CloseHandleResult close_first =
      coordinator.close_handle(first_handle, 20);
  CHECK(close_first.found);
  CHECK(!close_first.lease_cleared);
  CHECK_EQ(coordinator.lease_snapshot(file, client)->state,
           kLegalLeaseRWH);
  CHECK_EQ(coordinator.lease_snapshot(file, client)->handle_ids.size(), 1U);

  const std::vector<HandleInfo> remaining =
      coordinator.handles_on_file(file);
  CHECK_EQ(remaining.size(), 1U);
  const CloseHandleResult close_last =
      coordinator.close_handle(remaining.front().id, 30);
  CHECK(close_last.found);
  CHECK(close_last.lease_cleared);
  CHECK_EQ(coordinator.lease_snapshot(file, client)->state, kLeaseNone);
  CHECK_EQ(coordinator.lease_snapshot(file, client)->handle_ids.size(), 0U);
}

void test_read_break_rwh_to_rh_requires_epoch_ack() {
  CoordinatorConfig config;
  config.default_ack_timeout_ms = 1000;
  LeaseCoordinator coordinator(config);

  const FileId file = target_file(2001);
  const LeaseKey owner = client_key(2001);
  const LeaseKey reader = client_key(2002);

  const OpenOutcome owner_open = coordinator.open(
      make_open_request(file, owner, OpenIntent::Write, 0, kLegalLeaseRWH));
  CHECK_EQ(owner_open.status, OpenStatus::Granted);

  OpenRequest read_request =
      make_open_request(file, reader, OpenIntent::Read, 100, kLegalLeaseR);
  read_request.channel_id = 7;
  const OpenOutcome read_open = coordinator.open(read_request);
  CHECK_EQ(read_open.status, OpenStatus::BreakPending);
  CHECK(read_open.waiter_id != 0);
  CHECK_EQ(read_open.notifications.size(), 1U);

  const LeaseBreakNotification* notification =
      find_notification(read_open, owner);
  CHECK(notification != nullptr);
  if (notification != nullptr) {
    CHECK_EQ(notification->current_state, kLegalLeaseRWH);
    CHECK_EQ(notification->target_state, kLegalLeaseRH);
    CHECK(notification->ack_required());
    CHECK_EQ(notification->flags, kBreakAckRequiredFlag);
    CHECK_EQ(notification->epoch, 1U);
    CHECK_EQ(notification->channel_id, 7U);
    CHECK_EQ(notification->reason, ConflictClass::ReadOpen);
  }

  const std::optional<LeaseSnapshot> breaking =
      coordinator.lease_snapshot(file, owner);
  CHECK(breaking.has_value());
  CHECK(breaking->breaking);
  CHECK_EQ(breaking->state, kLegalLeaseRWH);
  CHECK_EQ(breaking->break_target, kLegalLeaseRH);
  CHECK_EQ(breaking->break_epoch, 1U);

  const AckOutcome stale_epoch = coordinator.acknowledge(
      make_ack(owner, file, 0, kLegalLeaseRH, 110, 7));
  CHECK_EQ(stale_epoch.result, AckResult::StaleEpoch);
  CHECK_EQ(stale_epoch.expected_epoch, 1U);
  CHECK(coordinator.lease_snapshot(file, owner)->breaking);

  const AckOutcome non_subset = coordinator.acknowledge(
      make_ack(owner, file, 1, kLegalLeaseRWH, 120, 7));
  CHECK_EQ(non_subset.result, AckResult::NotSubset);
  CHECK(coordinator.lease_snapshot(file, owner)->breaking);

  const AckOutcome accepted = coordinator.acknowledge(
      make_ack(owner, file, 1, kLegalLeaseRH, 130, 7));
  CHECK_EQ(accepted.result, AckResult::Accepted);
  CHECK_EQ(accepted.applied_state, kLegalLeaseRH);
  CHECK_EQ(accepted.resolved_waiters.size(), 1U);

  const std::optional<LeaseSnapshot> owner_after =
      coordinator.lease_snapshot(file, owner);
  CHECK(owner_after.has_value());
  CHECK(!owner_after->breaking);
  CHECK_EQ(owner_after->state, kLegalLeaseRH);

  const std::optional<OpenOutcome> reader_result =
      coordinator.waiter_result(read_open.waiter_id);
  CHECK(reader_result.has_value());
  CHECK_EQ(reader_result->status, OpenStatus::Granted);
  CHECK(reader_result->handle_id != 0);
  CHECK_EQ(coordinator.lease_snapshot(file, reader)->state,
           kLegalLeaseR);
  CHECK_EQ(coordinator.handles_on_file(file).size(), 2U);
}

void test_cross_client_write_delete_rename_protocol() {
  {
    LeaseCoordinator coordinator;
    const FileId file = target_file(3001);
    const LeaseKey reader_owner = client_key(3001);
    const LeaseKey writer = client_key(3002);
    coordinator.open(make_open_request(file, reader_owner, OpenIntent::Read, 0,
                                       kLegalLeaseR));

    const OpenOutcome write_open = coordinator.open(
        make_open_request(file, writer, OpenIntent::Write, 10,
                         kLegalLeaseRWH));
    CHECK_EQ(write_open.status, OpenStatus::Granted);
    CHECK_EQ(write_open.notifications.size(), 1U);
    const LeaseBreakNotification* notification =
        find_notification(write_open, reader_owner);
    CHECK(notification != nullptr);
    if (notification != nullptr) {
      CHECK_EQ(notification->target_state, kLeaseNone);
      CHECK(!notification->ack_required());
      CHECK_EQ(notification->flags, 0U);
    }
    CHECK_EQ(coordinator.lease_snapshot(file, reader_owner)->state,
             kLeaseNone);
    CHECK_EQ(coordinator.lease_snapshot(file, writer)->state,
             kLegalLeaseRWH);
  }

  const struct Case {
    const char* name;
    std::uint32_t initial_state;
    OpenIntent intent;
    ConflictClass reason;
  } cases[] = {
      {"rh-write", kLegalLeaseRH, OpenIntent::Write,
       ConflictClass::WriteOpen},
      {"rwh-delete", kLegalLeaseRWH, OpenIntent::Delete,
       ConflictClass::DeleteOpen},
      {"rwh-rename-overwrite", kLegalLeaseRWH,
       OpenIntent::RenameOverwrite, ConflictClass::RenameOverwrite},
      {"rw-read-clear-w", kLegalLeaseRW, OpenIntent::Read,
       ConflictClass::ReadOpen},
  };

  for (std::size_t case_index = 0; case_index < sizeof(cases) / sizeof(cases[0]);
       ++case_index) {
    const Case& test_case = cases[case_index];
    LeaseCoordinator coordinator;
    const FileId file = target_file(3100 + case_index);
    const LeaseKey owner = client_key(3200);
    const LeaseKey challenger = client_key(3300);

    const OpenIntent owner_intent =
        test_case.initial_state == kLegalLeaseR ||
                test_case.initial_state == kLegalLeaseRH
            ? OpenIntent::Read
            : OpenIntent::Write;
    const OpenOutcome owner_open = coordinator.open(make_open_request(
        file, owner, owner_intent, 0, test_case.initial_state));
    CHECK_EQ(owner_open.status, OpenStatus::Granted);

    OpenRequest challenge = make_open_request(
        file, challenger, test_case.intent, 20, kLegalLeaseR);
    const OpenOutcome challenge_open = coordinator.open(challenge);
    CHECK_EQ(challenge_open.status, OpenStatus::BreakPending);

    const LeaseBreakNotification* notification =
        find_notification(challenge_open, owner);
    CHECK(notification != nullptr);
    if (notification != nullptr) {
      CHECK(notification->ack_required());
      CHECK_EQ(notification->reason, test_case.reason);
      if (test_case.intent == OpenIntent::Read) {
        CHECK_EQ(test_case.initial_state, kLegalLeaseRW);
        CHECK_EQ(notification->target_state, kLegalLeaseR);
      } else {
        CHECK_EQ(notification->target_state, kLeaseNone);
      }
    }

    const AckOutcome ack = coordinator.acknowledge(
        make_ack(owner, file, 1, notification == nullptr
                                     ? kLeaseNone
                                     : notification->target_state,
                 30));
    CHECK_EQ(ack.result, AckResult::Accepted);

    const std::optional<OpenOutcome> waiter =
        coordinator.waiter_result(challenge_open.waiter_id);
    CHECK(waiter.has_value());
    CHECK_EQ(waiter->status, OpenStatus::Granted);
  }
}

void test_share_mode_conflict_drops_only_handle_caching() {
  LeaseCoordinator coordinator;
  const FileId file = target_file(4001);
  const LeaseKey owner = client_key(4001);
  const LeaseKey restrictive_client = client_key(4002);

  const OpenOutcome owner_open = coordinator.open(
      make_open_request(file, owner, OpenIntent::Write, 0, kLegalLeaseRWH));
  CHECK_EQ(owner_open.status, OpenStatus::Granted);
  const std::uint64_t owner_handle = owner_open.handle_id;

  OpenRequest restrictive_open = make_open_request(
      file, restrictive_client, OpenIntent::Read, 100, kLegalLeaseR);
  restrictive_open.share_access = ShareMask::Read;

  const OpenOutcome conflict = coordinator.open(restrictive_open);
  CHECK_EQ(conflict.status, OpenStatus::SharingViolation);
  CHECK_EQ(conflict.handle_id, 0U);
  CHECK_EQ(conflict.notifications.size(), 1U);

  const LeaseBreakNotification* break_notification =
      find_notification(conflict, owner);
  CHECK(break_notification != nullptr);
  if (break_notification != nullptr) {
    CHECK_EQ(break_notification->current_state, kLegalLeaseRWH);
    CHECK_EQ(break_notification->target_state, kLegalLeaseRW);
    CHECK(break_notification->ack_required());
    CHECK_EQ(break_notification->reason,
             ConflictClass::ShareModeConflict);
  }
  CHECK_EQ(coordinator.lease_snapshot(file, owner)->break_target,
           kLegalLeaseRW);

  const AckOutcome ack = coordinator.acknowledge(
      make_ack(owner, file, 1, kLegalLeaseRW, 110));
  CHECK_EQ(ack.result, AckResult::Accepted);
  CHECK_EQ(coordinator.lease_snapshot(file, owner)->state,
           kLegalLeaseRW);

  const OpenOutcome retry_while_handle_open =
      coordinator.open(restrictive_open);
  CHECK_EQ(retry_while_handle_open.status, OpenStatus::SharingViolation);
  CHECK_EQ(retry_while_handle_open.notifications.size(), 0U);

  const CloseHandleResult close_owner =
      coordinator.close_handle(owner_handle, 200);
  CHECK(close_owner.found);

  const OpenOutcome retry_after_close =
      coordinator.open(restrictive_open);
  CHECK_EQ(retry_after_close.status, OpenStatus::Granted);
  CHECK(retry_after_close.handle_id != 0);
}

void test_directory_mutation_breaks_other_directory_leases() {
  const DirectoryChange changes[] = {DirectoryChange::Created,
                                     DirectoryChange::Deleted,
                                     DirectoryChange::Renamed};
  for (DirectoryChange change : changes) {
    LeaseCoordinator coordinator;
    const FileId directory = target_file(5000 + static_cast<std::uint64_t>(
                                            static_cast<int>(change)));
    const FileId unrelated_directory = target_file(5100);
    const LeaseKey directory_r = client_key(5200 + static_cast<std::uint64_t>(
                                                        static_cast<int>(change)));
    const LeaseKey directory_rh = client_key(5300 + static_cast<std::uint64_t>(
                                                         static_cast<int>(change)));
    const LeaseKey unrelated = client_key(5400);
    const LeaseKey actor = client_key(5500);

    OpenRequest r_request = make_open_request(
        directory, directory_r, OpenIntent::Read, 0, kLegalLeaseR);
    r_request.is_directory = true;
    CHECK_EQ(coordinator.open(r_request).status, OpenStatus::Granted);

    OpenRequest rh_request = make_open_request(
        directory, directory_rh, OpenIntent::Read, 0, kLegalLeaseRH);
    rh_request.is_directory = true;
    CHECK_EQ(coordinator.open(rh_request).status, OpenStatus::Granted);

    OpenRequest unrelated_request = make_open_request(
        unrelated_directory, unrelated, OpenIntent::Read, 0,
        kLegalLeaseRWH);
    unrelated_request.is_directory = true;
    CHECK_EQ(coordinator.open(unrelated_request).status,
             OpenStatus::Granted);

    DirectoryMutationRequest mutation;
    mutation.directory = directory;
    mutation.change = change;
    mutation.actor_key = actor;
    mutation.child_name = "child.dat";
    mutation.now_ms = 50;
    const DirectoryMutationResult result =
        coordinator.notify_directory_mutation(mutation);

    CHECK_EQ(result.notifications.size(), 2U);
    CHECK_EQ(result.immediate_keys.size(), 1U);
    CHECK_EQ(result.ack_required_keys.size(), 1U);

    const LeaseBreakNotification* r_direct = nullptr;
    const LeaseBreakNotification* rh_direct = nullptr;
    for (const LeaseBreakNotification& notification : result.notifications) {
      if (notification.lease_key == directory_r) {
        r_direct = &notification;
      }
      if (notification.lease_key == directory_rh) {
        rh_direct = &notification;
      }
    }
    CHECK(r_direct != nullptr);
    CHECK(rh_direct != nullptr);
    if (r_direct != nullptr) {
      CHECK_EQ(r_direct->target_state, kLeaseNone);
      CHECK(!r_direct->ack_required());
      CHECK_EQ(r_direct->reason, ConflictClass::DirectoryMutation);
    }
    if (rh_direct != nullptr) {
      CHECK_EQ(rh_direct->target_state, kLeaseNone);
      CHECK(rh_direct->ack_required());
    }

    CHECK_EQ(coordinator.lease_snapshot(directory, directory_r)->state,
             kLeaseNone);
    CHECK(coordinator.lease_snapshot(directory, directory_rh)->breaking);
    CHECK_EQ(coordinator.lease_snapshot(unrelated_directory, unrelated)->state,
             kLegalLeaseRWH);

    const AckOutcome rh_ack = coordinator.acknowledge(
        make_ack(directory_rh, directory, 1, kLeaseNone, 60));
    CHECK_EQ(rh_ack.result, AckResult::Accepted);
  }

  {
    LeaseCoordinator coordinator;
    const FileId directory = target_file(5600);
    const LeaseKey directory_owner = client_key(5601);
    const LeaseKey other_directory_client = client_key(5602);
    const LeaseKey child_client = client_key(5603);

    OpenRequest owner_directory = make_open_request(
        directory, directory_owner, OpenIntent::Read, 0, kLegalLeaseR);
    owner_directory.is_directory = true;
    coordinator.open(owner_directory);

    OpenRequest other_directory = make_open_request(
        directory, other_directory_client, OpenIntent::Read, 0,
        kLegalLeaseRH);
    other_directory.is_directory = true;
    coordinator.open(other_directory);

    OpenRequest child = make_open_request(
        target_file(5601), child_client, OpenIntent::Write, 0,
        kLegalLeaseRWH);
    child.lease->parent_key = directory_owner;
    const OpenOutcome child_outcome = coordinator.open(child);
    CHECK_EQ(child_outcome.status, OpenStatus::Granted);
    CHECK(coordinator.lease_snapshot(target_file(5601), child_client)
              ->has_parent_key);
    CHECK_EQ(coordinator.lease_snapshot(target_file(5601), child_client)
                 ->parent_key,
             directory_owner);

    DirectoryMutationRequest parent_key_mutation;
    parent_key_mutation.parent_lease_key = directory_owner;
    parent_key_mutation.change = DirectoryChange::Created;
    parent_key_mutation.actor_key = child_client;
    parent_key_mutation.now_ms = 20;
    const DirectoryMutationResult result =
        coordinator.notify_directory_mutation(parent_key_mutation);
    CHECK_EQ(result.notifications.size(), 2U);
    CHECK_EQ(coordinator.lease_snapshot(directory, directory_owner)->state,
             kLeaseNone);
    CHECK(coordinator.lease_snapshot(directory, other_directory_client)
              ->breaking);
    CHECK_EQ(coordinator.lease_snapshot(target_file(5601), child_client)->state,
             kLegalLeaseRWH);
  }

  {
    LeaseCoordinator coordinator;
    const FileId directory = target_file(5700);
    const LeaseKey actor_directory = client_key(5701);
    const LeaseKey other_directory = client_key(5702);

    OpenRequest actor_request = make_open_request(
        directory, actor_directory, OpenIntent::Read, 0, kLegalLeaseR);
    actor_request.is_directory = true;
    coordinator.open(actor_request);

    OpenRequest other_request = make_open_request(
        directory, other_directory, OpenIntent::Read, 0, kLegalLeaseRH);
    other_request.is_directory = true;
    coordinator.open(other_request);

    DirectoryMutationRequest mutation;
    mutation.directory = directory;
    mutation.change = DirectoryChange::Deleted;
    mutation.actor_key = actor_directory;
    mutation.now_ms = 10;
    const DirectoryMutationResult result =
        coordinator.notify_directory_mutation(mutation);

    CHECK_EQ(result.notifications.size(), 1U);
    if (!result.notifications.empty()) {
      CHECK_EQ(result.notifications.front().lease_key, other_directory);
      CHECK_EQ(result.notifications.front().target_state, kLeaseNone);
    }
    CHECK_EQ(coordinator.lease_snapshot(directory, actor_directory)->state,
             kLegalLeaseR);
    CHECK(coordinator.lease_snapshot(directory, other_directory)->breaking);
  }
}

void test_epoch_reorders_old_ack_across_channels() {
  CoordinatorConfig config;
  config.default_ack_timeout_ms = 10000;
  LeaseCoordinator coordinator(config);

  const FileId file = target_file(6001);
  const LeaseKey owner = client_key(6001);
  const LeaseKey reader = client_key(6002);
  const LeaseKey writer = client_key(6003);

  coordinator.open(
      make_open_request(file, owner, OpenIntent::Write, 0, kLegalLeaseRWH));

  OpenRequest read_request =
      make_open_request(file, reader, OpenIntent::Read, 100, kLegalLeaseR);
  read_request.channel_id = 1;
  const OpenOutcome read_open = coordinator.open(read_request);
  CHECK_EQ(read_open.status, OpenStatus::BreakPending);
  const LeaseBreakNotification* first = find_notification(read_open, owner);
  CHECK(first != nullptr);
  if (first != nullptr) {
    CHECK_EQ(first->epoch, 1U);
    CHECK_EQ(first->target_state, kLegalLeaseRH);
  }

  const AckOutcome old_epoch_ack = coordinator.acknowledge(
      make_ack(owner, file, 0, kLegalLeaseRH, 110, 1));
  CHECK_EQ(old_epoch_ack.result, AckResult::StaleEpoch);

  OpenRequest write_request =
      make_open_request(file, writer, OpenIntent::Write, 200,
                        kLegalLeaseRWH);
  write_request.channel_id = 2;
  const OpenOutcome write_open = coordinator.open(write_request);
  CHECK_EQ(write_open.status, OpenStatus::BreakPending);
  const LeaseBreakNotification* second = find_notification(write_open, owner);
  CHECK(second != nullptr);
  if (second != nullptr) {
    CHECK_EQ(second->epoch, 2U);
    CHECK_EQ(second->target_state, kLeaseNone);
    CHECK_EQ(second->channel_id, 2U);
  }

  const AckOutcome reordered_old_ack = coordinator.acknowledge(
      make_ack(owner, file, 1, kLegalLeaseRH, 210, 1));
  CHECK_EQ(reordered_old_ack.result, AckResult::StaleEpoch);
  CHECK_EQ(coordinator.lease_snapshot(file, owner)->break_epoch, 2U);

  const AckOutcome current_ack = coordinator.acknowledge(
      make_ack(owner, file, 2, kLeaseNone, 300, 2));
  CHECK_EQ(current_ack.result, AckResult::Accepted);

  const std::optional<OpenOutcome> read_result =
      coordinator.waiter_result(read_open.waiter_id);
  const std::optional<OpenOutcome> write_result =
      coordinator.waiter_result(write_open.waiter_id);
  CHECK(read_result.has_value());
  CHECK(write_result.has_value());
  if (read_result.has_value()) {
    CHECK_EQ(read_result->status, OpenStatus::Granted);
  }
  if (write_result.has_value()) {
    CHECK_EQ(write_result->status, OpenStatus::Granted);
  }
  CHECK_EQ(coordinator.lease_snapshot(file, writer)->state,
           kLegalLeaseRWH);
}

void test_timeout_forces_break_and_reclaims_open() {
  CoordinatorConfig config;
  config.default_ack_timeout_ms = 35000;
  LeaseCoordinator coordinator(config);

  const FileId file = target_file(7001);
  const LeaseKey owner = client_key(7001);
  const LeaseKey writer = client_key(7002);
  const OpenOutcome owner_open = coordinator.open(
      make_open_request(file, owner, OpenIntent::Write, 0, kLegalLeaseRWH));
  CHECK_EQ(owner_open.status, OpenStatus::Granted);

  OpenRequest write_request =
      make_open_request(file, writer, OpenIntent::Write, 100,
                        kLegalLeaseRWH);
  write_request.ack_timeout_ms = 500;
  const OpenOutcome write_open = coordinator.open(write_request);
  CHECK_EQ(write_open.status, OpenStatus::BreakPending);
  CHECK_EQ(find_notification(write_open, owner)->deadline_ms, 600U);

  const TimeoutReport before_deadline = coordinator.expire_due(599);
  CHECK_EQ(before_deadline.forced_breaks.size(), 0U);
  CHECK(coordinator.lease_snapshot(file, owner)->breaking);

  const TimeoutReport at_deadline = coordinator.expire_due(600);
  CHECK_EQ(at_deadline.forced_breaks.size(), 1U);
  CHECK_EQ(at_deadline.forced_breaks.front().forced_state, kLeaseNone);
  CHECK_EQ(at_deadline.resolved_waiters.size(), 1U);
  CHECK(!coordinator.lease_snapshot(file, owner)->breaking);
  CHECK_EQ(coordinator.lease_snapshot(file, owner)->state, kLeaseNone);

  const std::optional<OpenOutcome> writer_result =
      coordinator.waiter_result(write_open.waiter_id);
  CHECK(writer_result.has_value());
  CHECK_EQ(writer_result->status, OpenStatus::Granted);
  CHECK_EQ(coordinator.lease_snapshot(file, writer)->state,
           kLegalLeaseRWH);

  const AckOutcome late_ack = coordinator.acknowledge(
      make_ack(owner, file, 1, kLeaseNone, 601));
  CHECK_EQ(late_ack.result, AckResult::NoPendingBreak);
}

void test_last_handle_close_is_implicit_ack() {
  LeaseCoordinator coordinator;
  const FileId file = target_file(8001);
  const LeaseKey owner = client_key(8001);
  const LeaseKey writer = client_key(8002);

  const OpenOutcome owner_open = coordinator.open(
      make_open_request(file, owner, OpenIntent::Read, 0, kLegalLeaseRH));
  CHECK_EQ(owner_open.status, OpenStatus::Granted);

  const OpenOutcome write_open = coordinator.open(
      make_open_request(file, writer, OpenIntent::Write, 10,
                        kLegalLeaseRWH));
  CHECK_EQ(write_open.status, OpenStatus::BreakPending);

  const CloseHandleResult close_result =
      coordinator.close_handle(owner_open.handle_id, 20);
  CHECK(close_result.found);
  CHECK(close_result.implicit_break_acknowledged);

  const std::optional<OpenOutcome> writer_result =
      coordinator.waiter_result(write_open.waiter_id);
  CHECK(writer_result.has_value());
  CHECK_EQ(writer_result->status, OpenStatus::Granted);
  CHECK_EQ(coordinator.lease_snapshot(file, writer)->state,
           kLegalLeaseRWH);
}

void run_test(const char* name, void (*test)()) {
  const int before_failures = g_failure_count;
  test();
  if (g_failure_count == before_failures) {
    std::cout << "[PASS] " << name << '\n';
  } else {
    std::cerr << "[FAIL] " << name << '\n';
  }
}

}  // namespace

int main() {
  run_test("mask canonicalization", test_mask_canonicalization);
  run_test("conflict matrix", test_conflict_matrix);
  run_test("same client shared handles",
            test_same_client_multiple_handles_share_without_break);
  run_test("read break and epoch ack",
            test_read_break_rwh_to_rh_requires_epoch_ack);
  run_test("cross client write delete rename",
            test_cross_client_write_delete_rename_protocol);
  run_test("share mode conflict", test_share_mode_conflict_drops_only_handle_caching);
  run_test("directory parent linkage",
            test_directory_mutation_breaks_other_directory_leases);
  run_test("epoch reordering", test_epoch_reorders_old_ack_across_channels);
  run_test("timeout forced reclaim", test_timeout_forces_break_and_reclaims_open);
  run_test("last handle implicit ack", test_last_handle_close_is_implicit_ack);

  std::cout << "Checks: " << g_check_count << ", failures: "
            << g_failure_count << '\n';
  return g_failure_count == 0 ? 0 : 1;
}

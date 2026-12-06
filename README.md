# SMB3 Lease State Machine

A zero-dependency, embeddable C++17 implementation of the SMB 3.x / MS-SMB2
Lease table and cross-client lease-break coordination logic.

The library models the protocol-facing state machine rather than a network
transport: callers own socket delivery, timers, and persistence, while
`smb3lease::LeaseCoordinator` computes legal grants, conflict transitions,
break notifications, acknowledgments, Epoch validation, timeouts, and
directory-lease invalidation.

## Build and test

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

The library and tests are built with `-Wall -Wextra -Wconversion -Werror`.
There are no third-party dependencies.

## Layout

- `include/smb3/lease_coordinator.hpp` — public types and coordinator API.
- `src/lease_coordinator.cpp` — lease table, conflict matrix, break protocol,
  Epoch handling, timeout recovery, and directory linkage.
- `tests/test_lease_state_machine.cpp` — deterministic coverage for sharing,
  the full conflict matrix, Ack/Epoch ordering, timeouts, and directories.

## Lease masks

The constants use the MS-SMB2 wire bit positions:

| Concept | Constant | Wire value |
| --- | --- | ---: |
| `R` Read Caching | `kLeaseReadCaching` | `0x01` |
| `H` Handle Caching | `kLeaseHandleCaching` | `0x02` |
| `W` Write Caching | `kLeaseWriteCaching` | `0x04` |

The grantable states are exactly `NONE=0x00`, `R=0x01`, `RH=0x03`,
`RW=0x05`, and `RWH=0x07`. Requests without `R`, including standalone `W`,
`H`, and `WH`, are canonicalized to `NONE`.

## Conflict matrix

`plan_lease_break(current, cause)` is the pure transition function used by
the coordinator.

| New operation | Current lease | Target | `ACK_REQUIRED` |
| --- | --- | --- | --- |
| Read open | `R` / `RH` | unchanged | no |
| Read open | `RW` | `R` | yes |
| Read open | `RWH` | `RH` | yes |
| Write / Delete / Rename-overwrite | `R` | `NONE` | no, immediate |
| Write / Delete / Rename-overwrite | `RH`, `RW`, `RWH` | `NONE` | yes |
| Share-mode conflict | `R` / `RW` | unchanged | no |
| Share-mode conflict | `RH` | `R` | yes |
| Share-mode conflict | `RWH` | `RW` | yes |
| Directory create/delete/rename mutation | `R` | `NONE` | no, immediate |
| Directory create/delete/rename mutation | `RH`, `RW`, `RWH` | `NONE` | yes |

The share-mode rule removes only `H`; it does not apply the ordinary
write-cache break calculation. A share violation is returned to the triggering
open while the corresponding handle-caching break is emitted.

For an actual downgrade, MS-SMB2 sets
`SMB2_NOTIFY_BREAK_LEASE_FLAG_ACK_REQUIRED` when the current lease is not
exactly pure `R`. Pure `R -> NONE` is an asynchronous invalidation and is
applied immediately.

## Example flow

```cpp
#include "smb3/lease_coordinator.hpp"

using namespace smb3lease;

LeaseCoordinator coordinator;

OpenRequest owner_request;
owner_request.file = make_file_id(42);
owner_request.intent = OpenIntent::Write;
owner_request.now_ms = 0;
owner_request.lease = LeaseRequest{make_lease_key(1), kLegalLeaseRWH};

OpenOutcome owner = coordinator.open(owner_request);

OpenRequest reader_request;
reader_request.file = make_file_id(42);
reader_request.intent = OpenIntent::Read;
reader_request.now_ms = 100;
reader_request.lease = LeaseRequest{make_lease_key(2), kLegalLeaseR};

OpenOutcome reader = coordinator.open(reader_request);
// reader.status == OpenStatus::BreakPending
// reader.notifications[0].target_state == kLegalLeaseRH

LeaseBreakAck ack;
ack.lease_key = make_lease_key(1);
ack.file = make_file_id(42);
ack.epoch = reader.notifications[0].epoch;
ack.lease_state = kLegalLeaseRH;
ack.now_ms = 130;

AckOutcome ack_result = coordinator.acknowledge(ack);
// ack_result.result == AckResult::Accepted

std::optional<OpenOutcome> granted =
    coordinator.waiter_result(reader.waiter_id);
```

If no acknowledgment arrives, call `expire_due(deadline_ms)` with a
monotonic/virtual timestamp. The coordinator applies the notified target
state forcibly and completes queued opens. Timestamps are supplied by the
embedding gateway, which makes timeout tests deterministic.

## Epoch and multi-channel ordering

V2 leases start at Epoch `0`. Every server-emitted break increments the lease
Epoch and stores the pending notification Epoch. An acknowledgment is accepted
only when its Epoch equals the current pending Epoch and its state is a legal
subset of the notified target. Old-channel or reordered Acks receive
`AckResult::StaleEpoch` and leave the break pending.

## Directory leases and `ParentLeaseKey`

Directory mutations are scoped to one exact directory `FileId`. A
`DirectoryMutationRequest` may name that `FileId` directly or supply the
V2 `ParentLeaseKey`; the coordinator resolves the key to its directory lease
entry. The mutating client's own key can be excluded with `actor_key`.
Unrelated directories and child-file leases are untouched.

The coordinator is internally synchronized with a mutex and is safe to share
between gateway worker threads. Notification vectors returned from `open`,
`notify_directory_mutation`, and `drain_events` are intended for the gateway's
SMB2 transport layer.

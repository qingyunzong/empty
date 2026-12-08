# Hot Handle: C++20 Lock-Free Index Handle Publishing

This repository provides an embeddable C++20 header-only component for safely
hot-swapping immutable kernel index handle sets. It solves the dangerous
window where a background replacement thread publishes a new handle collection
and immediately closes old file handles or unmaps old index memory while
worker threads are still binary-searching the previous version.

The implementation is in `include/hot_handle/hot_handle.hpp` and has no
external dependencies beyond the C++20 standard library and POSIX thread
support.

## Lifetime Protocol

- `HandlePublisher<Payload, Releaser>` owns an atomic publication pointer to
  `HandleVersion<Payload>`.
- A worker creates one long-lived `ReaderContext` per thread and reuses its
  `HazardSlot`.
- `acquire(slot)` loads the current version, publishes the candidate in the
  hazard slot, revalidates the atomic publication slot, and then increments the
  intrusive reference count through the returned `Snapshot`.
- A `Snapshot` is a strong reference to one immutable version. Copying it
  increments the count; moving transfers ownership; destruction releases one
  reference.
- Retired versions enter a lock-free intrusive stack. The background reaper
  scans hazard slots before releasing the publisher's anchor reference. A
  version protected by an in-flight acquisition is retried later.
- When the final strong reference disappears, the version enters the deferred
  physical-unregister queue. The reaper invokes `Releaser::release(payload)`
  and then deletes the control block. This is the point where the kernel may
  close file descriptors, release mappings, or unregister underlying handles.
- `wait_settled()` waits for retired anchors and queued physical cleanups.
  `shutdown()` (also called by the destructor) releases the active version,
  stops the reaper, and joins it after draining all queued work.

Reader acquisition never takes a mutex and never waits for the replacement or
reaper thread. Cold-path hazard registration uses a mutex; publication and
retirement queues use atomic CAS stacks.

## Embedding Example

```cpp
#include "hot_handle/hot_handle.hpp"

struct IndexHandleSet {
  // Immutable sorted keys, mapped index memory, file descriptors, ...
};

struct IndexReleaser {
  void release(IndexHandleSet& handles) noexcept {
    // close(handles.fd);
    // munmap(handles.mapping, handles.size);
  }
};

hot_handle::HazardDomain hazards;
hot_handle::HandlePublisher<IndexHandleSet, IndexReleaser> publisher(
    IndexReleaser{}, hazards);

// Background replacement thread:
publisher.publish(std::move(new_index_handle_set));

// One per worker thread:
hot_handle::ReaderContext reader(hazards);

// Worker search path:
auto snapshot = publisher.acquire(reader.slot());
if (snapshot.valid()) {
  const IndexHandleSet& index = *snapshot;
  // Binary search over index without blocking publication.
}
// snapshot releases the version at scope exit.
```

The publisher, hazard domain, and all reader contexts must outlive all
`Snapshot` objects. In a kernel shutdown sequence, stop and join worker threads
first, destroy their snapshots/contexts, and then destroy the publisher.

## Build And Test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/hot_handle_index_example
./build/hot_handle_stress_test --quick
```

The stress program supports deterministic configuration through command-line
arguments or environment variables:

```sh
./build/hot_handle_stress_test \
  --readers=16 --switchers=1 --switches=20000 --reads=100000

HG_STRESS_READERS=12 \
HG_STRESS_SWITCHERS=2 \
HG_STRESS_SWITCHES=1500 \
HG_STRESS_READ_OPS=30000 \
./build/hot_handle_stress_test
```

## Sanitizer Verification

ThreadSanitizer build:

```sh
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DHOT_HANDLE_SANITIZE_THREAD=ON
cmake --build build-tsan -j
ctest --test-dir build-tsan --output-on-failure
HG_STRESS_READERS=12 HG_STRESS_SWITCHERS=2 \
HG_STRESS_SWITCHES=1500 HG_STRESS_READ_OPS=30000 \
TSAN_OPTIONS='halt_on_error=1:second_deadlock_stack=1' \
./build-tsan/hot_handle_stress_test
```

AddressSanitizer plus UndefinedBehaviorSanitizer build:

```sh
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DHOT_HANDLE_SANITIZE_ADDRESS=ON
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure
```

The implemented checks include exact published/retired/live/released counts and
fingerprint validation for every binary search result. The high-concurrency
TSAN run used 12 readers and 2 concurrent publishers, performed 360,000
validated searches across 3,001 published versions, and finished with 3,000
old versions deferred-unregistered, exactly one current live set before
shutdown, and zero live sets after publisher destruction.

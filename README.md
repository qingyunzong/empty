# Plasma-Style Object Pool

A zero-third-party-dependency, embeddable C++17 implementation of a
Ray/Plasma-style in-memory object store. It provides immutable sealed objects,
per-client reference counts, LRU eviction, seal notifications/wait thresholds,
client disconnect cleanup, and a spill-to-disk hook.

## Build and Test

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2
ctest --test-dir build --output-on-failure
```

The library and test targets are compiled with:

```text
-Wall -Wextra -Wconversion -Werror -Wpedantic
```

The test executable covers the required scenarios with no external test
framework. The implementation was also exercised with ThreadSanitizer and
AddressSanitizer/UBSan builds.

## Public API

The main type is `plasma_pool::PlasmaObjectPool`, declared in
`include/plasma_pool/plasma_pool.hpp`.

```cpp
#include <cstring>

#include "plasma_pool/plasma_pool.hpp"

using namespace plasma_pool;

PlasmaObjectPool pool(64ULL * 1024 * 1024);

// Writer lifecycle: allocate, write data + metadata, then seal.
MutableObjectView writer;
Status status = pool.Create("object-1", /*data_size=*/1024,
                            /*metadata_size=*/64, &writer);
std::memset(writer.data(), 0xAB, writer.data_size());
std::memset(writer.metadata(), 0xCD, writer.metadata_size());

Digest digest{};
status = pool.Seal("object-1", &digest);  // SHA-256 over data and metadata

// Reader lifecycle: blocking wait until sealed, pin, use, release.
ObjectView view;
status = pool.Get("client-1", "object-1", view, std::chrono::seconds(5));
const std::uint8_t* payload = view.data();
pool.Release("client-1", "object-1");

// Multi-object threshold wait and callback subscription.
WaitResult result;
pool.Wait({"object-1", "object-2"}, /*num_ready=*/2,
           std::chrono::seconds(10), result);

pool.Subscribe({"object-2"}, 1, [](const WaitResult& notification) {
  // Fired after the seal transition and waiter update are atomic under the
  // pool mutex; callbacks are invoked outside the internal lock.
});
```

`ObjectLease` is an optional RAII wrapper around one successful `Get`
reference.

## Semantics

- Object states follow `PLASMA_CREATED -> PLASMA_SEALED -> PLASMA_EVICTED`
  or `PLASMA_DELETED`. `Abort` cancels an unsealed object and releases its
  payload immediately. Terminal tombstones allow the same ObjectID to be used
  by a later lifecycle.
- `Create` makes an object visible only to the writer. `TryGet`/`Get` cannot
  pin a `CREATED` object; blocking `Get` waits for `Seal`, `Abort`, or deletion.
- Reference counts are stored as `ClientId -> ObjectId -> count`. One
  `Release` removes exactly one reference for that client. A duplicate or
  foreign `Release` returns `RefNotFound` or `ClientNotFound` without changing
  other clients.
- `DisconnectClient` removes the client's entire table and subtracts every
  outstanding count. Objects whose global count reaches zero return to the LRU
  queue.
- The LRU queue contains only sealed, globally unreferenced objects. A `Get`
  removes the object from LRU and pins it; the final `Release` reinserts it at
  the most-recently-used end.
- When `Create` needs space, the oldest eligible LRU objects are evicted until
  the request fits. Pinned and unsealed objects are never evicted. If no
  eligible bytes remain, `Create` returns `OutOfMemory`.
- `SetSpillHook` accepts a callback receiving an immutable `SpillDescriptor`.
  `RequestSpill` moves a cold sealed object to `Spilling`; the hook may perform
  synchronous or asynchronous persistence. The completion thread calls
  `CompleteSpill`/`MarkSpilled`, which marks the object `Spilled` and releases
  its in-memory payload for an unreferenced object. A rejected hook restores
  the object to the LRU queue.
- `Wait` and `Subscribe` support duplicate-free object sets, a `num_ready`
  threshold, timeouts for blocking waits, and terminal `Aborted`/`Deleted`/
  `Evicted` outcomes.

## Files

- `include/plasma_pool/plasma_pool.hpp`: embeddable public C++17 API.
- `src/plasma_pool.cpp`: mutex-protected pool, state machine, SHA-256 digest,
  LRU eviction, wait registry, and spill state machine.
- `tests/test_plasma_pool.cpp`: deterministic plus concurrent coverage.
- `CMakeLists.txt`: static library and CTest target with strict warnings.

# MLDv2 C++17 Router State Machine

A zero-dependency, embeddable C++17 implementation of the router-side
MLDv2 state machine from RFC 3810. It provides wire codec for MLDv2
Listener Queries and Listener Reports, ICMPv6 checksum helpers, link-local
source validation, the full `INCLUDE`/`EXCLUDE` transition matrix, virtual
millisecond timers, and a last-listener query retransmission queue.

The library is intentionally protocol-core only: it does not perform IPv6 or
ICMPv6 socket I/O, querier election, MLDv1 compatibility, or Router Alert/Hop
Limit parsing from an IPv6 header. The embedding engine supplies parsed
messages, packet context, and a logical clock.

## Build and Test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/mldv2_demo
```

The test executable can also be run directly:

```sh
./build/mldv2_tests
```

The current acceptance suite contains 308 checks covering:

- QQIC and Maximum Response Code floating-point decoding and encoding.
- Exact MLDv2 Query byte layout, including the post-multicast-address
  `Resv/S/QRV/QQIC/Number of Sources` word.
- MLDv2 Report records, source lists, auxiliary data, truncation, and
  ICMPv6 checksum verification.
- Link-local packet source validation, unspecified-source policy, Hop Limit,
  and Router Alert context checks.
- All 12 report/current-mode transitions.
- `EXCLUDE` Requested (`timer > 0`) versus Excluded (`timer == 0`) subsets.
- EXCLUDE Filter Timer expiry downgrade and group deletion.
- `LLQC`/`LLQI` query scheduling, attempt numbering, timing, and S-Flag
  values on first and retransmitted queries.
- Inbound Query S-Flag suppression of router timer updates.
- Multiple hosts using different INCLUDE/EXCLUDE source sets.

## Embedding

Add `include/` to the include path and link the `mldv2` static target:

```cmake
add_subdirectory(path/to/mldv2)
target_link_libraries(your_router PRIVATE mldv2)
```

```cpp
#include "mldv2/mldv2.hpp"

using namespace mldv2;

MldConfig config;
Mldv2Interface router(config);

ReportMessage report;
PacketContext context;
context.source = Ipv6Address::from_string("fe80::1").value();

ReportResult result = router.handle_report(report, now_ms, context);
for (const OutgoingQuery& query : result.queries) {
    std::vector<uint8_t> wire;
    encode_query_icmpv6(query.query, source, destination, wire);
}

TickResult tick = router.advance(now_ms);
for (const OutgoingQuery& retry : tick.queries) {
    // Send scheduled retransmissions whose due time has arrived.
}
```

`Mldv2Router` is a type alias for `Mldv2Interface`. Instances are not
internally synchronized; a multithreaded router should serialize calls per
interface.

## Wire Format Notes

MLDv2 Query fields follow the RFC 3810 byte order used for MLDv1
compatibility:

| Offset | Field |
|---:|---|
| 0 | Type `130` |
| 1 | Code `0` |
| 2–3 | ICMPv6 checksum |
| 4–5 | Maximum Response Code |
| 6–7 | Reserved |
| 8–23 | Multicast Address |
| 24 | `Resv[4] | S[1] | QRV[3]` |
| 25 | QQIC |
| 26–27 | Number of Sources |
| 28+ | Source Addresses, 16 bytes each |

For QQIC, values below `128` are seconds directly. For values `>= 128`:

```text
QQI = (0x10 | mantissa) << (exponent + 3)
exponent = (code >> 4) & 0x07
mantissa = code & 0x0f
```

The Maximum Response Code uses the analogous 16-bit floating-point encoding
in milliseconds.

The MLDv2 Report uses Type `143`, a 16-bit reserved field, and a 16-bit
record count. Each record contains its type, auxiliary-data length in 32-bit
words, source count, group address, source addresses, and optional auxiliary
data. Record types `1..6` are `IS_IN`, `IS_EX`, `TO_IN`, `TO_EX`, `ALLOW`,
and `BLOCK`.

## Timer Defaults

`MldConfig` defaults to the RFC 3810 values:

- Robustness Variable: `2`
- Query Interval: `125` seconds
- Query Response Interval: `10000` ms
- MALI: `RV * QI * 1000 + QRI = 260000` ms when `mali_ms == 0`
- Last Listener Query Interval: `1000` ms
- Last Listener Query Count: `RV = 2` when `last_listener_query_count == 0`
- Last Listener Query Time: `LLQI * LLQC = 2000` ms

Tests use shorter explicit timers so transitions and retransmission queues
can be exercised deterministically with the integer millisecond clock.

## RFC 3810 Section 7.4 Matrix

Sets use `+` for union, `*`/intersection, and `-` for difference. Query
actions create the first query immediately and schedule `LLQC - 1`
retransmissions at `LLQI` intervals. The first query has `S=0`; scheduled
retransmissions have `S=1`.

| Current state | Report | New state and actions |
|---|---|---|
| `INCLUDE(A)` | `IS_IN(B)` | `INCLUDE(A+B)`; `B=MALI` |
| `INCLUDE(A)` | `IS_EX(B)` | `EXCLUDE(A*B, B-A)`; `B-A=0`; delete `A-B`; Filter Timer `=MALI` |
| `INCLUDE(A)` | `TO_IN(B)` | `INCLUDE(A+B)`; `B=MALI`; send `Q(MA,A-B)` |
| `INCLUDE(A)` | `TO_EX(B)` | `EXCLUDE(A*B, B-A)`; `B-A=0`; delete `A-B`; send `Q(MA,A*B)`; Filter Timer `=MALI` |
| `INCLUDE(A)` | `ALLOW(B)` | `INCLUDE(A+B)`; `B=MALI` |
| `INCLUDE(A)` | `BLOCK(B)` | `INCLUDE(A)`; send `Q(MA,A*B)` |
| `EXCLUDE(X,Y)` | `IS_IN(A)` | `EXCLUDE(X+A,Y-A)`; `A=MALI` |
| `EXCLUDE(X,Y)` | `IS_EX(A)` | `EXCLUDE(A-Y,Y*A)`; new `A-X-Y=MALI`; delete `X-A` and `Y-A`; Filter Timer `=MALI` |
| `EXCLUDE(X,Y)` | `TO_IN(A)` | `EXCLUDE(X+A,Y-A)`; `A=MALI`; send `Q(MA,X-A)` and group-specific `Q(MA)` |
| `EXCLUDE(X,Y)` | `TO_EX(A)` | `EXCLUDE(A-Y,Y*A)`; new `A-X-Y` inherits the Filter Timer; delete `X-A` and `Y-A`; send `Q(MA,A-Y)`; Filter Timer `=MALI` |
| `EXCLUDE(X,Y)` | `ALLOW(A)` | `EXCLUDE(X+A,Y-A)`; `A=MALI` |
| `EXCLUDE(X,Y)` | `BLOCK(A)` | `EXCLUDE(X+(A-Y),Y)`; new `A-X-Y` inherits the Filter Timer; send `Q(MA,A-Y)` |

When query timer shortening is enabled, sources and group timers named by a
generated query are capped at `now + LLQT`. A later report that refreshes a
source through `MALI` replaces that short deadline.

## Timer Transitions

- In `INCLUDE`, a source timer expiry removes that source; an empty Include
  list removes the group.
- In `EXCLUDE`, an active Requested source whose timer reaches zero moves
  from `X` to `Y` and is represented with deadline zero.
- When the EXCLUDE Filter Timer expires:
  - If at least one Requested source still has `deadline > now`, the group
    changes to `INCLUDE(X)` and retains those sources; Excluded sources are
    discarded.
  - Otherwise the group is deleted.
- In EXCLUDE forwarding semantics, traffic is allowed from every source not
  in `Y`; sources absent from the tracked `X/Y` maps are therefore allowed by
  the default EXCLUDE rule. `Y` is the blocked Exclude List.

## S-Flag Behavior

- Queries generated by this engine's retransmission schedule set `S=0` for
  attempt one and `S=1` for later attempts.
- When `handle_query` receives `S=1`, it still adopts nonzero QRV/QQIC
  values and performs querier parameter synchronization, but it suppresses
  the normal timer lowering for the queried group or sources.
- When `S=0`, a group-specific query lowers the EXCLUDE Filter Timer to
  `LLQT`; a source-specific query lowers the matching tracked source timers
  to `LLQT`.

## Files

- `include/mldv2/mldv2.hpp` — public API and data structures.
- `src/codec.cpp` — IPv6 addresses, codecs, checksum, and packet context.
- `src/engine.cpp` — transition matrix, timers, snapshots, and query queue.
- `tests/test_mldv2.cpp` — dependency-free acceptance tests.
- `examples/basic.cpp` — minimal embedding and scheduling example.

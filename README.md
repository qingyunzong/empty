# EEVDF C++17 Scheduler Core

A zero-dependency, embeddable C++17 implementation of the Earliest Eligible
Virtual Deadline First scheduling rule used by Linux 6.6. The library is
header-only at the API level: `include/eevdf/eevdf.hpp` contains the augmented
red-black tree, fixed-point virtual-time accounting, scheduler state, sleep
lag restoration, and dynamic weight/slice updates.

## Scheduling Model

For each task `i`:

- `w_i`: positive integer weight. Larger weights receive proportionally more
  CPU time.
- `r_i`: requested slice in nanoseconds.
- `vruntime_i`: fixed-point virtual runtime in Q20 nanosecond units.
- `vd_i = vruntime_i + round(r_i * 2^20 / w_i)`.

The runqueue maintains the weighted average virtual time
`V = sum(w_i * vruntime_i) / sum(w_i)`. A task is eligible when
`vruntime_i <= V`. Among eligible tasks, the scheduler returns the smallest
`(vdeadline, task_id)` pair.

The tree is keyed by `(vruntime, task_id)` so equal `vruntime` values remain
unique. Every subtree caches its minimum `(vdeadline, task_id)`. The prefix
search for `vruntime <= V` follows one root-to-leaf path and uses left-subtree
augmented minima for all fully included prefixes, giving `O(log N)` selection.

## Accounting And Anti-Abuse

- Execution advances `vruntime` by
  `round(delta_ns * 2^20 / weight)`, matching `d(vruntime) = dt / w`.
- Weighted runtime sums are maintained with `__int128` intermediates; stored
  scheduling coordinates remain `int64_t` Q20 values.
- `V` is the floor of the exact weighted average. The rational weighted-lag
  identity is therefore exact before fixed-point rounding; the integer
  `V - vruntime` view has at most one Q20 tick of rounding residual.
- When a task blocks, its lag is clamped to
  `[-2 * virtual_slice, +2 * virtual_slice]` and saved. Wake restores
  `vruntime = V - saved_lag` before reinsertion and weighted-average update.
  Repeated short sleep/wake cycles cannot accumulate an unbounded positive
  lag credit.
- Coordinates are translated by a configurable rebase step near the int64
  high-water mark. The translation subtracts the same offset from `V`, every
  task coordinate, and the weighted sum, so ordering and lag differences are
  preserved.
- Slice exhaustion resets the used-slice counter and recomputes
  `deadline = vruntime + r_i / w_i`.
- `set_weight` and `set_slice` update the weighted aggregate, tree augmentation,
  and deadline immediately. `set_nice` uses the Linux nice-to-weight table for
  nice values `[-20, 19]`.

The core is a cooperative simulation/scheduling core: the caller owns time
advancement and drives `select()` and `run_for()`. It does not create threads or
call the operating system scheduler.

## Build And Test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/eevdf_demo
```

The CMake target `eevdf_core` is an `INTERFACE` library and applies
`-Wall -Wextra -Wconversion -Werror` to consumers. To embed the library, add
`include/` to the include path or use:

```cmake
add_subdirectory(path/to/eevdf-workspace)
target_link_libraries(your_target PRIVATE eevdf_core)
```

## Minimal API

```cpp
#include "eevdf/eevdf.hpp"

eevdf::Scheduler scheduler;

eevdf::TaskSpec spec;
spec.weight = 2;
spec.slice_ns = 4'000'000; // 4 ms
eevdf::TaskId task = scheduler.add_task(spec);

if (auto next = scheduler.select()) {
    scheduler.run_for(*next, 100'000); // 100 us; handles slice boundaries
}

scheduler.block_task(task);
scheduler.wake_task(task);
scheduler.set_nice(task, -5);
scheduler.set_slice(task, 500'000);
scheduler.validate(); // optional RB, augmentation, and accounting checks
```

## Verification

`tests/test_eevdf.cpp` contains deterministic checks for:

- 3,000 randomized RB insertions/deletions and brute-force prefix-query
  comparison, plus RB color/parent/augmentation validation.
- Deadline ordering by weight and slice, slice exhaustion, and requeue.
- Long-run CPU share convergence for weights `1:2:3`.
- Short-slice interactive jobs versus long-slice batch jobs, including p99 and
  maximum response latency.
- 1,000 frequent block/wake cycles with exact rational weighted-lag checks,
  rounded-average residual bounds, and saved-lag clamping.
- Dynamic weight changes and nice/slice updates.
- Q20 coordinate rebasing and tree consistency under repeated translation.

Representative Release test output in this environment:

```text
[fairness] cpu_ns=13333000000,26667000000,40000000000 shares=0.166662,0.333338,0.5
[latency] interactive p99/max/start-p99=3300000/3300000/100000 ns; batch p99/max=431900000/432000000 ns
[sleep] cycles=1000 wake_count=1000 max_sleeper_lag=86251508494 limit=524288000000
[reweight] phase CPU delta=22500000000,7500000000 ratio=3
All EEVDF tests passed.
```

The test binary also passes under AddressSanitizer and UndefinedBehaviorSanitizer
when LeakSanitizer is disabled in the restricted container.

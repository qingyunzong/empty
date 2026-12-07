# ftrace_merge

`ftrace_merge` is a zero-dependency C++17 library for turning per-CPU
`ftrace` binary ring-buffer pages into one deterministic function-graph
timeline.  It is intended to be linked into a kernel-performance diagnostic
engine, not to shell out to `perf`, `libtraceevent`, or Python tooling.

The implementation has three layers:

1. **Page decoding and time restoration** - validates every committed byte,
   applies 27-bit event deltas, 59-bit `TIME_EXTEND` records and absolute
   `TIME_STAMP` synchronization records, and reports truncation or illegal
   record lengths before any event is merged.
2. **K-way merge** - an arbitrary number of per-CPU streams are merged with a
   deterministic total order of
   `(timestamp_ns, cpu_id, page_seq, page_offset)`.
3. **Function-graph reconciliation** - `funcgraph_entry` and
   `funcgraph_exit` are paired per thread.  The thread stack is global to the
   thread, so an entry on one CPU and an exit on another are paired normally.
   Interrupt nesting follows the depth field.  A page-level
   `missed_events > 0` gap taints the threads last seen on that CPU; dangling
   frames are closed as `LostEvents` when later depth information proves that
   they cannot still be live.  The analyzer never pops an outer frame to make
   a mismatched inner exit fit.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

There are no third-party dependencies.  The test executable is a plain C++
program and can also be compiled directly:

```sh
g++ -std=c++17 -Iinclude src/ftrace_merge.cpp tests/test_ftrace_merge.cpp
```

## Embedding

```cpp
#include "ftrace_merge/ftrace_merge.hpp"

ftrace_merge::TraceMerger merger;       // accepts any number of CPUs/pages
for (const auto& page : raw_pages) {
    // Portable FTMP pages carry cpu/seq in their header.  Native pages need
    // the per-CPU trace_pipe_raw identity supplied here.
    merger.add_page(page.data(), page.size(),
                    page.cpu_id, page.page_seq,
                    ftrace_merge::PageFormat::Auto);
}

auto merged = merger.merge();
auto graph = ftrace_merge::GraphAnalyzer{}.analyze(merged);

for (const auto& frame : graph.completed_frames) {
    // frame.start_timestamp_ns, frame.duration_ns, frame.entry_cpu,
    // frame.exit_cpu, frame.migrated ...
}
```

`MergeResult::valid` is false if any page was rejected.  Rejected pages do not
contribute partial records to the timeline.  Their diagnostics are available
in `MergeResult::issues`; a page can also be decoded independently with
`Decoder::decode`.

## Time restoration

All timestamps are unsigned 64-bit nanoseconds.

- A data record advances `running_ts` by its 27-bit `time_delta`.
- `TIME_EXTEND` carries a 59-bit delta in
  `(word1 << 27) | (word0 >> 5)` and advances `running_ts` by that amount.
- `TIME_STAMP` carries an absolute value in the same 59-bit layout.  Portable
  pages use it exactly.  Native pages rebuild the omitted upper five bits from
  the current timestamp, matching the Linux ring-buffer reader; wrap to the
  next 59-bit epoch is handled with overflow checking.
- `TIME_EXTEND` and `TIME_STAMP` are retained as observable
  `TraceEventKind::TimeExtend` / `AbsoluteTimeSync` timeline items.  They are
  ignored by the graph stacker.

A normal event is never allowed to overflow `uint64_t`.  A page whose committed
length or record framing does not fit is rejected atomically.

## Lost-event compensation

A portable system page declares `missed_events` directly.  A Linux native page
uses the commit-word flags:

- bit 31 (`RB_MISSED_EVENTS`) means at least one event was lost;
- bit 30 (`RB_MISSED_STORED`) means the exact 32-bit count is stored in the
  final four committed bytes;
- the low 30 bits are the committed data offset.

The merger turns every such page into a `LostEventsGap` item at the page's base
timestamp.  Threads whose last event was on that CPU have their open frames
marked as being in a loss window.  Later entries/exits carry authoritative
depth values:

- an entry at depth `d` truncates any still-open frames at depth `>= d` before
  pushing the new frame;
- an exit at depth `d` truncates frames above depth `d`, then completes the
  frame at depth `d` only if its `ip` matches;
- an exit that cannot be matched becomes an `UnmatchedExit`, never a forced pop
  of an enclosing call;
- unclosed loss-window frames are emitted as truncated at end of trace.

The invariant `entries_seen == completed + truncated + open` is available as
`GraphAnalysis::frame_conserved()`.  Depths are signed but no operation can
produce a negative stack depth.

## Binary page layouts

### Portable page (default for `PageBuilder`)

Little-endian, 40-byte header:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | magic `FTMP` (`0x46544d50`) |
| 4 | 2 | version 1 |
| 6 | 2 | header size 40 |
| 8 | 8 | `page_seq` |
| 16 | 8 | `base_timestamp_ns` |
| 24 | 4 | committed record bytes |
| 28 | 4 | `missed_events` |
| 32 | 4 | `cpu_id` |
| 36 | 4 | reserved |

Records use the Linux `ring_buffer_event` framing.  `type_len` 1..28 means a
record of `type_len * 4` bytes.  `type_len == 0` is a long record with its
payload byte count in word 1.  Types 29/30/31 are padding, `TIME_EXTEND` and
`TIME_STAMP`.  `PageBuilder` emits graph events as long records containing this
48-byte payload:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | magic `FTGP` (`0x46544750`) |
| 4 | 2 | 1 = entry, 2 = exit |
| 6 | 2 | payload size 48 |
| 8 | 4 | thread id (`tid`) |
| 12 | 4 | signed call depth |
| 16 | 4 | flags |
| 20 | 4 | reserved |
| 24 | 8 | function `ip` |
| 32 | 8 | `parent_ip` (entry) / return `ip` (exit) |
| 40 | 8 | declared duration (informational) |

### Linux native sub-buffer

Auto-detected when the portable magic is absent.  The 16-byte header is the
kernel's `buffer_data_page` header (`base_timestamp`, commit word).  Event data
uses native record framing.  A native event may contain an embedded `FTGP`
payload immediately after its 8-byte `trace_entry`, or the caller may configure
`NativeEventMapping` for the kernel-build-specific raw event type ids and field
offsets.  Native pages require the CPU id and page sequence from
`trace_pipe_raw`/splice metadata.

For native long records, `array[0]` follows the kernel convention
(`total_bytes - 4`), so the trace-entry payload starts at byte 8.  The portable
format stores the payload byte count directly in `array[0]`; the decoder keeps
the two conventions distinct.

The decoder is intentionally strict: little-endian input, no partial page
merging, and no speculative stack repair.  This makes corrupt overwrite
windows visible instead of silently corrupting the global timeline.

# Exchange Buffer Library

`gsb::exchange::ExchangeBuffer` is a header-plus-static-library C++17 component
for pull-based exchange between upstream page producers and downstream query
workers. It uses only the C++ standard library and is thread-safe.

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

The `gsb_exchange_buffer` target exposes `include/` as a public include path.
Consumers can link against `gsb_exchange_buffer`.

## Modes

| Mode | Routing and ownership | Reference counting |
| --- | --- | --- |
| `Partitioned` | A consumer registers with a partition id; pages for that partition are returned only to that consumer. | One queue/consumer ownership per page; Ack through a boundary releases the page. |
| `Broadcast` | Every registered broadcast consumer is entitled to every page published after registration and to retained pages before registration. | One physical payload is stored; `ref_count` is the number of entitled consumers. A page is charged to `buffered_bytes` until the last reference is released. |
| `Arbitrary` | Any worker can claim the next batch of unclaimed pages. Claimed pages stay owned by that consumer until Ack. | One ownership reference per page; retry replays only the owner's unacknowledged pages. |

## Token protocol

A token is a contiguous page boundary. Page sequences start at `1`; the initial
boundary is `0`. `PullResult::token` is the next boundary to pass to `Get` or
`Ack`.

```cpp
using namespace gsb::exchange;

BufferConfig config;
config.max_buffered_bytes = 128 * 1024;
config.resume_watermark_bytes = 64 * 1024;

ExchangeBuffer buffer(ExchangeMode::Broadcast, config);
buffer.AddConsumer("worker-0");

buffer.Push(/*partition=*/0, std::vector<std::uint8_t>{1, 2, 3});

PullResult batch = buffer.Get("worker-0", /*token=*/0, /*max_bytes=*/64 * 1024);
if (batch.status == PullStatus::Ok) {
    buffer.Ack("worker-0", batch.token);
}

// A lost response is retried with the same request token. The buffer returns
// the still-unacknowledged pages and sets PullResult::replayed.
PullResult retry = buffer.Get("worker-0", 0, 64 * 1024);

buffer.MarkNoMoreBuffers();
buffer.Finish();
buffer.WaitForFinished(std::chrono::seconds(5));
```

Token rules:

- `token <= acknowledged cursor` is accepted by `Ack` as an idempotent duplicate.
- A repeated `Get` request token for the most recent batch replays that batch's
  pages which have not yet been acknowledged.
- A token beyond the consumer's delivered cursor is rejected with
  `PullStatus::InvalidToken`.
- A stale token behind the acknowledged cursor that is not an exact retry of the
  last request is rejected as out-of-order.

## Backpressure

`max_buffered_bytes` is the hard resident-byte limit. A push whose page does
not fit enters a FIFO `PushAsync` promise queue instead of overflowing the limit.

After acknowledgments release pages, the buffer stays paused until
`resident_bytes <= resume_watermark_bytes` (default: half the hard limit). It
then emits `BackpressureEventType::Resumed`, drains the producer queue in FIFO
order, and may emit `Blocked` again once the hard limit is reached.

Events can be consumed with:

- `WaitForBackpressureEvent(timeout, event)`
- `PollBackpressureEvents()`
- `SetBackpressureCallback(callback)`

## Lifecycle

```text
Open --MarkNoMoreBuffers()--> NoMoreBuffers --Finish()--> Flushing
                                                              |
                                             all pages released
                                                              v
                                                          Finished

Any active state --Abort(reason)--> Aborted
```

`AddConsumer` is accepted only in `Open`, so broadcast workers can join before
`MarkNoMoreBuffers` and receive currently retained history. `Abort` fails queued
producer futures, clears retained buffer accounting, and wakes blocked `Get`
callers with `PullStatus::Aborted`.

## Conservation invariant

After normal completion:

```text
total_bytes_pushed == total_bytes_released + buffered_bytes + total_bytes_discarded
```

For broadcast, `total_bytes_released` counts each physical page once, when its
last consumer reference is acknowledged. The concurrency test verifies this
invariant together with unique sequence delivery and payload integrity.

# rpcbalancer

A pure-Go, third-party-dependency-free RPC client load-balancing core.

Import path:

```go
import "prescreen.local/ps-b2f4cb535b/rpcbalancer"
```

## Core model

- `Subchannel`: five-state transport lifecycle (`IDLE`, `CONNECTING`, `READY`,
  `TRANSIENT_FAILURE`, `SHUTDOWN`) plus Health Check Watch overlay.
- `Dialer`: injects the real transport dialer.
- `Conn`: represents one transport connection (`Done`, `Close`).
- `HealthWatcher` / `HealthStream`: optional server health watch implemented
  by a `Conn`; statuses are `HealthServing` and `HealthNotServing`.
- `Picker`: immutable snapshot published atomically by a policy.
- `PickFirst`: ordered Happy Eyeballs-style staggered attempts; the first
  effective READY address is pinned and other candidates are stopped.
- `RoundRobin`: lock-free atomic round-robin over the sorted READY set; when
  nothing is READY, aggregation uses `CONNECTING > IDLE > TRANSIENT_FAILURE`.
- `ClientConn`: owns a policy, atomically swaps Pickers, and implements
  `Pick` waiting/fail-fast behavior.

## Quick start

```go
type myDialer struct{}

func (myDialer) Dial(ctx context.Context, addr rpcbalancer.Address) (rpcbalancer.Conn, error) {
    // Dial a TCP/HTTP2/RPC transport and return a Conn. If the connection
    // implements rpcbalancer.HealthWatcher, the package starts health watch.
    return dialMyTransport(ctx, addr)
}

client, err := rpcbalancer.NewClientConn(
    []rpcbalancer.Address{"10.0.0.1:9000", "10.0.0.2:9000"},
    rpcbalancer.WithRoundRobin(),
    rpcbalancer.WithClientDialer(myDialer{}),
    rpcbalancer.WithClientGracefulShutdownTimeout(5*time.Second),
)
if err != nil {
    log.Fatal(err)
}
defer client.Close()

result, err := client.Pick(ctx, rpcbalancer.WithWaitForReady())
if err != nil {
    return err
}
defer result.Release()

// Use result.Conn for the RPC, then Release when the RPC finishes.
```

For fail-fast on the current snapshot:

```go
result, err := client.PickFailFast(ctx)
```

The default `Pick` loop follows the picker-update semantics: `CONNECTING` and
`IDLE` wait for a newer Picker; `TRANSIENT_FAILURE` returns immediately unless
`WithWaitForReady` is supplied. `WithFailFast` makes any non-READY snapshot
return immediately.

## Address updates

```go
err := client.UpdateAddresses([]rpcbalancer.Address{"10.0.0.1:9000", "10.0.0.3:9000"})
```

Common live addresses keep their `Subchannel` and `Conn`. Removed addresses
enter `SHUTDOWN`, stop new selection, and keep their connection until active
`PickResult` leases are released or the graceful deadline expires.

## Tests

```sh
go test ./rpcbalancer -count=1
go test ./rpcbalancer -race -count=3
```

The test suite uses deterministic fake transports and covers:

- five-state transitions and `SERVING` / `NOT_SERVING` overlay oscillation;
- address hot update and connection reuse;
- graceful drain of in-flight Pick leases;
- PickFirst staggered attempts, pinning, recovery, and failover;
- RoundRobin atomic distribution and aggregate priority;
- concurrent Picks with atomic Picker swaps under `-race`;
- WaitForReady wakeup and context timeout/cancellation.

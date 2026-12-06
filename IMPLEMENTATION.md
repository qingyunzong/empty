# Resource-Pressure Eviction Package

Stdlib-only Go package (`package eviction`, import path
`prescreen.local/ps-2855dd9a1a`) implementing a Kubelet Eviction
Manager-style decision and node-condition state machine for the five node
signals `memory.available`, `nodefs.available`, `nodefs.inodesFree`,
`imagefs.available` and `pid.available`.

## Layout

- `quantity.go` — `Threshold` parsing for absolute (`500Mi`, `1Gi`, `1000`,
  `1.5Gi`) and percentage (`10%`) values; binary/decimal suffixes;
  capacity resolution with ceil semantics for strict `<` breach checks.
- `signal.go` — signals, signal→condition mapping
  (`MemoryPressure` / `DiskPressure` / `PIDPressure`), observations, triggers.
- `config.go` — `Config` (hard/soft thresholds, per-signal soft grace periods,
  `MinimumReclaim`, `PressureTransitionPeriod`, `MaxPodGracePeriodSeconds`)
  and stringly-typed `ConfigSpec` parsing + validation; `DefaultConfig` mirrors
  the Kubelet default hard thresholds and the 5m transition period.
- `pod.go` — `Pod`/`ContainerUsage`/`VolumeUsage` model, whole-pod metric
  aggregation, QoS derivation, static/critical/inactive exemption rules and
  critical-priority constants (`2000000000`/`2000000002`).
- `rank.go` — signal-specific ranked orderers.
- `state.go` — `Engine`: per-signal uninterrupted soft-breach timers and the
  hysteretic condition state machine.
- `plan.go` — `PlanReclaim` (GC-first phased plan, one-by-one pod selection to
  the `threshold + minimumReclaim` water mark, grace computation) and
  `Manager` driving `Engine` + GC/eviction hooks.

## Semantics

- A hard threshold activates on the first sample with
  `available < resolvedThreshold`; soft activation requires the same strict
  breach to persist for the configured per-signal grace period. Any sample at
  or above the soft threshold clears the episode timer.
- A pressure condition goes `True` while any mapped signal has an active
  trigger. It returns to `False` only after every mapped observed signal is at
  or above `threshold + minimumReclaim` and that safe water mark holds
  continuously for `PressureTransitionPeriod` (`0` clears immediately). A dip
  below the water mark restarts the dwell; a re-breach cancels it.
- Memory eviction order (first = evict first):
  1. usage strictly exceeds the summed memory request (this places
     request-`0` `BestEffort` pods with positive usage first);
  2. lower `Priority`;
  3. larger `usage - request` excess;
  4. larger raw usage, then stable identity tie-breaks. QoS is derived
     metadata and is not a comparator key, matching Kubelet.
- `nodefs.available` ranks by writable layers + logs + `emptyDir` + local
  volumes; `imagefs.available` by all containers' writable layers;
  `nodefs.inodesFree` by consumed inodes; `pid.available` by aggregated PID
  count. All rankers sum multi-container usage and exclude static pods,
  critical system pods (explicit flag or priority ≥
  `system-cluster-critical`) and inactive/terminating pods.
- Disk cycles call the GC hook first (`nodefs.*` → container GC,
  `imagefs.available` → image GC via `AdaptGC`/`ContainerImageGC`). If
  `available + gcFreed` is still below `activeThreshold + minimumReclaim`,
  pods are appended from the ranked order until the water mark is reached or
  candidates are exhausted. Hard triggers set `gracePeriodSeconds=0`; soft
  triggers use `min(pod.TerminationGracePeriodSeconds` (default 30),
  `MaxPodGracePeriodSeconds)` when the cap is positive (zero means no cap,
  matching the Kubelet default).

## Usage sketch

```go
cfg, err := eviction.ParseConfig(eviction.ConfigSpec{
    HardThresholds:   map[string]string{"memory.available": "500Mi", "nodefs.available": "10%"},
    SoftThresholds:    map[string]string{"memory.available": "700Mi"},
    SoftGracePeriods:  map[string]string{"memory.available": "30s"},
    MinimumReclaim:    map[string]string{"memory.available": "200Mi"},
    PressureTransitionPeriod: "5m",
    MaxPodGracePeriodSeconds: 60,
}, true)
if err != nil { panic(err) }

mgr := eviction.MustNewManager(cfg,
    eviction.WithContainerImageGC(runtimeGC), // node runtime container/image GC
    eviction.WithEvictor(func(ctx context.Context, pod *eviction.Pod, grace int64) error {
        return runtime.Evict(ctx, pod.UID, grace)
    }),
)

result, err := mgr.RunAt(ctx, now, snapshot, pods)
for _, plan := range result.Plans {
    for _, decision := range plan.Decisions {
        // decision.Pod / decision.GracePeriodSeconds / decision.ReclaimAmount
    }
}
```

For deterministic testing/replay, use `Engine.ObserveAt(t, snapshot)` directly;
the timer and transition timestamps are driven by the supplied `time.Time`.

## Tests

```sh
go test -count=1 ./...
go test -race ./...
```

The suite covers, among others:

- `TestSoftTimerResetsOnBriefRecovery` — a mid-grace healthy sample resets the
  continuous-breach timer; activation only after a fresh full grace span.
- `TestHysteresisTransitionPeriod`, `TestHysteresisDwellResetsOnDip`,
  `TestMinimumReclaimBandWithZeroTransition` — the condition stays `True`
  through the reclaim band and transition dwell, and the dwell restarts on
  dips.
- `TestMemoryRankingMixedQoSPriorityExcess` — exact eight-pod order across
  BestEffort/Burstable/Guaranteed, priorities `0/5/10/100`, equal-request
  boundary and excess tie-breaks, plus static/critical exemption.
- `TestNodeFSRanking`, `TestImageFSRanking`, `TestInodesRanking`,
  `TestPIDRanking`, `TestMultiContainerAggregation` — per-signal metrics and
  aggregation.
- `TestPlanGCOnlyReachesSafeWater`, `TestPlanEvictsRankedPodsUntilSafe`,
  `TestPlanSoftGraceCap`, `TestManagerDiskCycleOrderingAndGraces`,
  `TestManagerSoftCycleWaitsForGraceAndCapsGrace` — phased GC→eviction
  ordering, stop at the water mark, and hard/soft grace rules.

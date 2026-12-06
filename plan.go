package eviction

import (
	"context"
	"fmt"
	"time"
)

// IsDiskSignal reports whether the signal is backed by a filesystem and the
// phased GC-first reclaim strategy applies.
func IsDiskSignal(signal Signal) bool {
	return signal == SignalNodeFSAvailable ||
		signal == SignalNodeFSInodesFree ||
		signal == SignalImageFSAvailable
}

// GCFunc reclaims reclaimable resources for a disk signal. The returned amount
// must be in the signal's native unit (bytes for *.available space signals,
// inodes for nodefs.inodesFree). The node runtime wires this to container
// GC (dead containers/logs) or image GC (unused images).
type GCFunc func(ctx context.Context, signal Signal) (freed int64, err error)

// EvictFunc performs the actual pod termination. gracePeriodSeconds is 0 for
// hard evictions and the capped soft grace period otherwise.
type EvictFunc func(ctx context.Context, pod *Pod, gracePeriodSeconds int64) error

// ContainerImageGC is the runtime garbage-collection surface consumed by the
// reclaim phase. The package only depends on this interface; the container
// runtime provides the implementation.
type ContainerImageGC interface {
	// CollectContainers garbage-collects stopped/dead containers and their
	// writable layers and logs.
	CollectContainers(ctx context.Context, signal Signal) (freed int64, err error)
	// CollectImages garbage-collects unused images and their layers.
	CollectImages(ctx context.Context, signal Signal) (freed int64, err error)
}

// AdaptGC routes disk signals to the appropriate GC pass: nodefs.* signals go
// to container GC, imagefs.available to image GC.
func AdaptGC(gc ContainerImageGC) GCFunc {
	return func(ctx context.Context, signal Signal) (int64, error) {
		switch signal {
		case SignalImageFSAvailable:
			return gc.CollectImages(ctx, signal)
		case SignalNodeFSAvailable, SignalNodeFSInodesFree:
			return gc.CollectContainers(ctx, signal)
		default:
			return 0, fmt.Errorf("eviction: GC is not defined for signal %s", signal)
		}
	}
}

// EvictionDecision is one selected pod in a reclaim plan, with the grace
// period and the resource amount its termination is expected to release.
type EvictionDecision struct {
	Signal             Signal
	Trigger            TriggerKind
	Pod                *Pod
	Rank               int
	GracePeriodSeconds int64
	ReclaimAmount      int64
	Metrics            PodMetrics
	Reason             string
}

// ReclaimPlan is the pure decision result for one active signal: the GC phase
// accounting followed by the ordered pod eviction sequence required to reach
// the threshold+minimumReclaim safe water mark.
type ReclaimPlan struct {
	Signal  Signal
	Trigger TriggerKind

	ObservedAvailable int64
	Capacity          int64
	ActiveThreshold   int64
	MinimumReclaim    int64
	SafeWater         int64

	GCAttempted      bool
	GCFreed          int64
	GCError          error
	AfterGCAvailable int64
	// GCReachedTarget is true when GC alone brought the signal to the safe
	// water mark and no pod eviction is needed.
	GCReachedTarget bool

	Candidates []*RankedPod
	Exempt     []ExemptPod
	// Decisions is the prefix of Candidates that must be evicted, in order.
	Decisions []EvictionDecision
	// ProjectedAvailable is the estimated available amount after GC plus all
	// planned evictions.
	ProjectedAvailable int64
	// Satisfied reports whether the plan reaches the safe water mark.
	Satisfied bool
}

// PlanReclaim computes the phased reclaim plan for one active signal.
//
// gcAttempted/gcFreed describe the already-executed GC pass (zero values when
// GC was not attempted). The plan first checks whether
// observation.Available + gcFreed reaches ActiveThreshold + MinimumReclaim;
// otherwise it walks the signal's ranked candidates and appends eviction
// decisions one by one until the safe water mark is reached or candidates
// are exhausted.
func PlanReclaim(cfg Config, signal Signal, observation SignalObservation, trigger TriggerKind, pods []*Pod, gcAttempted bool, gcFreed int64, gcErr error) (*ReclaimPlan, error) {
	if !signal.Valid() {
		return nil, fmt.Errorf("eviction: unknown signal %q", signal)
	}
	if trigger != TriggerHard && trigger != TriggerSoft {
		return nil, fmt.Errorf("eviction: PlanReclaim requires an active trigger, got %q", trigger)
	}

	var threshold Threshold
	var thresholdConfigured bool
	if trigger == TriggerHard {
		threshold, thresholdConfigured = cfg.HardThresholds[signal]
	} else {
		threshold, thresholdConfigured = cfg.SoftThresholds[signal]
	}
	if !thresholdConfigured {
		return nil, fmt.Errorf("eviction: no %s threshold configured for signal %s", trigger, signal)
	}
	activeThreshold, err := threshold.Resolve(observation.Capacity)
	if err != nil {
		return nil, err
	}

	minimumReclaim := int64(0)
	if reclaim, ok := cfg.MinimumReclaim[signal]; ok {
		minimumReclaim, err = reclaim.Resolve(observation.Capacity)
		if err != nil {
			return nil, err
		}
	}
	safeWater := activeThreshold + minimumReclaim
	afterGC := observation.Available + gcFreed

	rankResult := RankResultFor(signal, pods)
	plan := &ReclaimPlan{
		Signal:             signal,
		Trigger:            trigger,
		ObservedAvailable:  observation.Available,
		Capacity:           observation.Capacity,
		ActiveThreshold:    activeThreshold,
		MinimumReclaim:     minimumReclaim,
		SafeWater:          safeWater,
		GCAttempted:        gcAttempted,
		GCFreed:            gcFreed,
		GCError:            gcErr,
		AfterGCAvailable:   afterGC,
		Candidates:         rankResult.Candidates,
		Exempt:             rankResult.Exempt,
		ProjectedAvailable: afterGC,
	}

	if afterGC >= safeWater {
		plan.GCReachedTarget = true
		plan.Satisfied = true
		return plan, nil
	}

	projected := afterGC
	for _, candidate := range rankResult.Candidates {
		reclaimAmount := ReclaimAmountFor(signal, candidate.Metrics)
		grace := GracePeriodSeconds(candidate.Pod.TerminationGraceSeconds(), cfg.MaxPodGracePeriodSeconds, trigger)
		decision := EvictionDecision{
			Signal:             signal,
			Trigger:            trigger,
			Pod:                candidate.Pod,
			Rank:               candidate.Rank,
			GracePeriodSeconds: grace,
			ReclaimAmount:      reclaimAmount,
			Metrics:            candidate.Metrics,
			Reason:             decisionReason(signal, candidate),
		}
		plan.Decisions = append(plan.Decisions, decision)
		projected += reclaimAmount
		if projected >= safeWater {
			plan.Satisfied = true
			break
		}
	}
	plan.ProjectedAvailable = projected
	return plan, nil
}

func decisionReason(signal Signal, ranked *RankedPod) string {
	switch signal {
	case SignalMemoryAvailable:
		if ranked.ExceedsMemoryRequest {
			return fmt.Sprintf("memory usage %d exceeds request %d (priority %d); eviction rank %d",
				ranked.Metrics.MemoryUsage, ranked.Metrics.MemoryRequest, ranked.Pod.Priority, ranked.Rank)
		}
		return fmt.Sprintf("memory usage %d within request %d (priority %d); eviction rank %d",
			ranked.Metrics.MemoryUsage, ranked.Metrics.MemoryRequest, ranked.Pod.Priority, ranked.Rank)
	case SignalNodeFSAvailable:
		return fmt.Sprintf("nodefs usage %d (writable %d, logs %d, emptyDir %d, local %d); eviction rank %d",
			ranked.Metrics.NodeFSUsage, ranked.Metrics.ImageFSUsage, ranked.Metrics.LogsUsage,
			ranked.Metrics.EmptyDirUsage, ranked.Metrics.LocalVolumeUsage, ranked.Rank)
	case SignalNodeFSInodesFree:
		return fmt.Sprintf("inode consumption %d; eviction rank %d", ranked.Metrics.InodesUsed, ranked.Rank)
	case SignalImageFSAvailable:
		return fmt.Sprintf("writable layer usage %d; eviction rank %d", ranked.Metrics.ImageFSUsage, ranked.Rank)
	case SignalPIDAvailable:
		return fmt.Sprintf("PID usage %d; eviction rank %d", ranked.Metrics.PIDs, ranked.Rank)
	default:
		return fmt.Sprintf("rank %d for %s", ranked.Rank, signal)
	}
}

// ExecutedEviction records the outcome of invoking the EvictFunc for one
// decision.
type ExecutedEviction struct {
	Decision EvictionDecision
	Err      error
}

// CycleResult is the outcome of one Manager monitoring cycle.
type CycleResult struct {
	At         time.Time
	Report     Report
	Plans      []*ReclaimPlan
	Executions []ExecutedEviction
	Errors     []error
}

// Manager ties the Engine state machine to the phased reclaim planner and the
// runtime GC/eviction hooks.
type Manager struct {
	cfg    Config
	engine *Engine
	gc     GCFunc
	evict  EvictFunc
	clock  func() time.Time
}

// ManagerOption configures a Manager.
type ManagerOption func(*Manager)

// WithGCFunc installs the GC hook used for disk signals.
func WithGCFunc(gc GCFunc) ManagerOption {
	return func(manager *Manager) { manager.gc = gc }
}

// WithContainerImageGC installs a ContainerImageGC adapted to the GC hook.
func WithContainerImageGC(gc ContainerImageGC) ManagerOption {
	return func(manager *Manager) { manager.gc = AdaptGC(gc) }
}

// WithEvictor installs the pod termination hook.
func WithEvictor(evict EvictFunc) ManagerOption {
	return func(manager *Manager) { manager.evict = evict }
}

// WithManagerClock overrides the clock used by Manager.Run.
func WithManagerClock(clock func() time.Time) ManagerOption {
	return func(manager *Manager) {
		if clock != nil {
			manager.clock = clock
		}
	}
}

// WithEngine supplies a pre-built Engine (e.g. sharing state with another
// driver). The manager still uses its own Config copy for planning.
func WithEngine(engine *Engine) ManagerOption {
	return func(manager *Manager) { manager.engine = engine }
}

// NewManager constructs a Manager and its embedded Engine.
func NewManager(cfg Config, opts ...ManagerOption) (*Manager, error) {
	engine, err := NewEngine(cfg)
	if err != nil {
		return nil, err
	}
	manager := &Manager{
		cfg:    cfg.Clone(),
		engine: engine,
		clock:  time.Now,
	}
	for _, opt := range opts {
		opt(manager)
	}
	if manager.clock == nil {
		manager.clock = time.Now
	}
	if manager.engine == nil {
		manager.engine = engine
	}
	return manager, nil
}

// MustNewManager constructs a Manager or panics on invalid configuration.
func MustNewManager(cfg Config, opts ...ManagerOption) *Manager {
	manager, err := NewManager(cfg, opts...)
	if err != nil {
		panic(err)
	}
	return manager
}

// Engine exposes the embedded state machine for timer/condition inspection.
func (m *Manager) Engine() *Engine { return m.engine }

// Run evaluates the snapshot at the current clock time and executes the
// phased reclaim cycle for every active signal.
func (m *Manager) Run(ctx context.Context, snapshot NodeSnapshot, pods []*Pod) (*CycleResult, error) {
	return m.RunAt(ctx, m.clock(), snapshot, pods)
}

// RunAt evaluates the snapshot at at and runs GC + planning + eviction hooks
// for each active signal in priority order.
func (m *Manager) RunAt(ctx context.Context, at time.Time, snapshot NodeSnapshot, pods []*Pod) (*CycleResult, error) {
	report := m.engine.ObserveAt(at, snapshot)
	result := &CycleResult{At: at, Report: report}

	for _, signal := range report.ActiveSignals {
		state := report.Signals[signal]
		observation := snapshot.Signals[signal]
		if _, ok := snapshot.Signals[signal]; !ok {
			// The snapshot omitted this signal; reuse the engine's latest
			// sampled values so planning still has consistent units/capacity.
			observation = SignalObservation{Available: state.Available, Capacity: state.Capacity}
		}

		gcAttempted := false
		var gcFreed int64
		var gcErr error
		if IsDiskSignal(signal) && m.gc != nil {
			gcAttempted = true
			gcFreed, gcErr = m.gc(ctx, signal)
		}

		plan, err := PlanReclaim(m.cfg, signal, observation, state.Trigger, pods, gcAttempted, gcFreed, gcErr)
		if err != nil {
			result.Errors = append(result.Errors, err)
			continue
		}
		result.Plans = append(result.Plans, plan)

		if m.evict != nil {
			for _, decision := range plan.Decisions {
				err := m.evict(ctx, decision.Pod, decision.GracePeriodSeconds)
				result.Executions = append(result.Executions, ExecutedEviction{Decision: decision, Err: err})
				if err != nil {
					result.Errors = append(result.Errors, fmt.Errorf("evict pod %s: %w", decision.Pod.DisplayName(), err))
				}
			}
		}
	}
	return result, nil
}

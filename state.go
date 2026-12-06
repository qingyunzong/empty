package eviction

import (
	"sort"
	"sync"
	"time"
)

// SignalState is an immutable point-in-time view of one signal's threshold and
// continuous-breach timer state.
type SignalState struct {
	Signal Signal
	// ObservedAt is the timestamp of the latest observation that included the
	// signal.
	ObservedAt time.Time
	Available  int64
	Capacity   int64

	HardConfigured bool
	HardThreshold  int64
	HardBreached   bool

	SoftConfigured  bool
	SoftThreshold   int64
	SoftGracePeriod time.Duration
	SoftBreached    bool
	// SoftTimerStart is the start of the current uninterrupted soft-breach
	// episode; nil when the signal is currently above its soft threshold.
	SoftTimerStart *time.Time
	SoftElapsed    time.Duration
	SoftActive     bool

	MinimumReclaim    int64
	RecoveryWaterMark int64
	// Safe reports whether the latest observation is at/above the recovery
	// water mark (threshold base + minimum reclaim).
	Safe bool

	EvictionActive bool
	Trigger        TriggerKind
}

// ConditionState is a point-in-time view of a node pressure condition.
type ConditionState struct {
	Type           ConditionType
	Status         ConditionStatus
	TransitionedAt time.Time
	// RecoverySince is the first timestamp at which the condition's signals
	// were all at/above their recovery water marks while the condition was True.
	RecoverySince *time.Time
	// Dwell is how long the recovery water mark has held continuously.
	Dwell time.Duration
	// DwellRemaining is the time still required before the condition may flip
	// to False.
	DwellRemaining  time.Duration
	PressureSignals []Signal
}

// ConditionChange records a condition status transition produced by an
// Observe call.
type ConditionChange struct {
	Type ConditionType
	From ConditionStatus
	To   ConditionStatus
	At   time.Time
}

// Report is the result of one Engine observation pass.
type Report struct {
	At         time.Time
	Signals    map[Signal]SignalState
	Conditions map[ConditionType]ConditionState
	// Changes lists condition transitions in this pass (empty when stable).
	Changes []ConditionChange
	// ActiveSignals lists the signals with an active eviction trigger, ordered
	// hard-first then by canonical signal order.
	ActiveSignals []Signal
}

type signalRuntime struct {
	view      SignalState
	softSince *time.Time
}

type conditionRuntime struct {
	status         ConditionStatus
	transitionedAt time.Time
	recoverySince  *time.Time
}

// Engine evaluates NodeSnapshots against Config and maintains the continuous
// soft-breach timers and the hysteretic node condition state machine. It is
// safe for concurrent use.
//
// Time is supplied explicitly to ObserveAt so tests and replay drivers can
// exercise timer and transition behavior deterministically. Observe uses the
// configured clock (time.Now by default).
type Engine struct {
	cfg   Config
	clock func() time.Time
	mu    sync.Mutex

	signals    map[Signal]*signalRuntime
	conditions map[ConditionType]*conditionRuntime
	last       *Report
}

// EngineOption configures an Engine.
type EngineOption func(*Engine)

// WithClock overrides the clock used by Engine.Observe.
func WithClock(clock func() time.Time) EngineOption {
	return func(engine *Engine) {
		if clock != nil {
			engine.clock = clock
		}
	}
}

// NewEngine validates cfg and constructs an Engine.
func NewEngine(cfg Config, opts ...EngineOption) (*Engine, error) {
	if err := cfg.Validate(); err != nil {
		return nil, err
	}
	engine := &Engine{
		cfg:        cfg.Clone(),
		clock:      time.Now,
		signals:    make(map[Signal]*signalRuntime, len(AllSignals())),
		conditions: make(map[ConditionType]*conditionRuntime, len(AllConditions())),
	}
	for _, signal := range AllSignals() {
		engine.signals[signal] = &signalRuntime{}
	}
	for _, condition := range AllConditions() {
		engine.conditions[condition] = &conditionRuntime{status: ConditionUnknown}
	}
	for _, opt := range opts {
		opt(engine)
	}
	if engine.clock == nil {
		engine.clock = time.Now
	}
	return engine, nil
}

// MustNewEngine constructs an Engine or panics if the configuration is invalid.
func MustNewEngine(cfg Config, opts ...EngineOption) *Engine {
	engine, err := NewEngine(cfg, opts...)
	if err != nil {
		panic(err)
	}
	return engine
}

// Config returns a copy of the engine configuration.
func (e *Engine) Config() Config {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.cfg.Clone()
}

// Observe evaluates a snapshot at the current clock time.
func (e *Engine) Observe(snapshot NodeSnapshot) Report {
	return e.ObserveAt(e.clock(), snapshot)
}

// ObserveAt evaluates a snapshot as of time at and advances all timers and
// condition state. It returns the full report for this pass.
func (e *Engine) ObserveAt(at time.Time, snapshot NodeSnapshot) Report {
	e.mu.Lock()
	defer e.mu.Unlock()

	report := Report{
		At:         at,
		Signals:    make(map[Signal]SignalState, len(AllSignals())),
		Conditions: make(map[ConditionType]ConditionState, len(AllConditions())),
	}

	for _, signal := range AllSignals() {
		runtime := e.signals[signal]
		state := &runtime.view
		state.Signal = signal

		observation, present := snapshot.Signals[signal]
		if present {
			state.ObservedAt = at
			state.Available = observation.Available
			state.Capacity = observation.Capacity
		}

		e.updateSignal(signal, runtime, at, present)
		report.Signals[signal] = runtime.view
	}

	for _, condition := range AllConditions() {
		e.updateCondition(condition, at, &report)
		report.Conditions[condition] = e.conditionView(condition, at)
	}

	active := make([]Signal, 0, len(AllSignals()))
	for _, signal := range AllSignals() {
		if report.Signals[signal].EvictionActive {
			active = append(active, signal)
		}
	}
	sort.SliceStable(active, func(i, j int) bool {
		left := report.Signals[active[i]]
		right := report.Signals[active[j]]
		if left.Trigger != right.Trigger {
			return left.Trigger == TriggerHard // hard before soft
		}
		return signalIndex(active[i]) < signalIndex(active[j])
	})
	report.ActiveSignals = active

	e.last = &report
	return report
}

func signalIndex(signal Signal) int {
	for index, candidate := range AllSignals() {
		if candidate == signal {
			return index
		}
	}
	return len(AllSignals())
}

func (e *Engine) updateSignal(signal Signal, runtime *signalRuntime, at time.Time, present bool) {
	state := &runtime.view
	cfg := e.cfg

	hardThreshold, hasHard := cfg.HardThresholds[signal]
	softThreshold, hasSoft := cfg.SoftThresholds[signal]
	reclaimThreshold, hasReclaim := cfg.MinimumReclaim[signal]

	state.HardConfigured = hasHard
	state.HardThreshold = resolveThreshold(hardThreshold, state.Capacity, hasHard)
	state.SoftConfigured = hasSoft
	state.SoftThreshold = resolveThreshold(softThreshold, state.Capacity, hasSoft)
	state.MinimumReclaim = resolveThreshold(reclaimThreshold, state.Capacity, hasReclaim)

	baseForRecovery := int64(0)
	if hasHard {
		baseForRecovery = state.HardThreshold
	} else if hasSoft {
		baseForRecovery = state.SoftThreshold
	}
	state.RecoveryWaterMark = baseForRecovery + state.MinimumReclaim
	state.Safe = state.ObservedAt.IsZero() || state.Available >= state.RecoveryWaterMark

	if !present {
		// No fresh sample for this signal: keep the previous breach/timer
		// state, only refresh derived trigger fields below.
		state.Trigger = triggerFor(state)
		state.EvictionActive = state.Trigger != TriggerNone
		return
	}

	state.HardBreached = hasHard && state.HardThreshold >= 0 && state.Available < state.HardThreshold

	if hasSoft {
		grace := cfg.SoftGracePeriods[signal]
		state.SoftGracePeriod = grace
		state.SoftBreached = state.SoftThreshold >= 0 && state.Available < state.SoftThreshold
		if state.SoftBreached {
			if runtime.softSince == nil {
				start := at
				runtime.softSince = &start
			}
			elapsed := at.Sub(*runtime.softSince)
			if elapsed < 0 {
				elapsed = 0
			}
			state.SoftTimerStart = runtime.softSince
			state.SoftElapsed = elapsed
			state.SoftActive = elapsed >= grace
		} else {
			// A single sample at/above the soft threshold restarts the timer.
			runtime.softSince = nil
			state.SoftTimerStart = nil
			state.SoftElapsed = 0
			state.SoftBreached = false
			state.SoftActive = false
		}
	} else {
		runtime.softSince = nil
		state.SoftTimerStart = nil
		state.SoftElapsed = 0
		state.SoftBreached = false
		state.SoftActive = false
		state.SoftGracePeriod = 0
	}

	state.Trigger = triggerFor(state)
	state.EvictionActive = state.Trigger != TriggerNone
}

func triggerFor(state *SignalState) TriggerKind {
	if state.HardBreached {
		return TriggerHard
	}
	if state.SoftActive {
		return TriggerSoft
	}
	return TriggerNone
}

// resolveThreshold resolves a configured threshold against capacity. When the
// threshold is absent it returns zero; when resolution fails (e.g. a
// percentage without capacity) it returns -1 so breach checks treat the
// threshold as inactive rather than matching everything.
func resolveThreshold(threshold Threshold, capacity int64, configured bool) int64 {
	if !configured {
		return 0
	}
	resolved, err := threshold.Resolve(capacity)
	if err != nil {
		return -1
	}
	return resolved
}

func (e *Engine) updateCondition(condition ConditionType, at time.Time, report *Report) {
	runtime := e.conditions[condition]
	members := SignalsForCondition(condition)

	pressure := false
	allSafe := true
	anyObserved := false
	for _, signal := range members {
		state := e.signals[signal].view
		if state.ObservedAt.IsZero() {
			continue
		}
		anyObserved = true
		if state.EvictionActive {
			pressure = true
		}
		if !state.Safe {
			allSafe = false
		}
	}

	previous := runtime.status
	switch runtime.status {
	case ConditionUnknown:
		if !anyObserved {
			return
		}
		if pressure {
			runtime.status = ConditionTrue
			runtime.transitionedAt = at
			runtime.recoverySince = nil
			report.Changes = append(report.Changes, ConditionChange{Type: condition, From: previous, To: ConditionTrue, At: at})
		} else {
			runtime.status = ConditionFalse
			runtime.transitionedAt = at
		}

	case ConditionTrue:
		switch {
		case pressure:
			// Pressure persists or re-occurs: the recovery dwell is cancelled.
			runtime.recoverySince = nil
		case allSafe:
			if runtime.recoverySince == nil {
				start := at
				runtime.recoverySince = &start
			}
			dwell := at.Sub(*runtime.recoverySince)
			if dwell >= e.cfg.PressureTransitionPeriod {
				runtime.status = ConditionFalse
				runtime.transitionedAt = at
				runtime.recoverySince = nil
				report.Changes = append(report.Changes, ConditionChange{Type: condition, From: ConditionTrue, To: ConditionFalse, At: at})
			}
		default:
			// Signal recovered past the eviction threshold but has not yet
			// reached the threshold+minimumReclaim water mark: stay True and
			// (re)start the dwell only once the water mark is reached.
			runtime.recoverySince = nil
		}

	case ConditionFalse:
		if pressure {
			runtime.status = ConditionTrue
			runtime.transitionedAt = at
			runtime.recoverySince = nil
			report.Changes = append(report.Changes, ConditionChange{Type: condition, From: ConditionFalse, To: ConditionTrue, At: at})
		}
	}
}

func (e *Engine) conditionView(condition ConditionType, at time.Time) ConditionState {
	runtime := e.conditions[condition]
	view := ConditionState{
		Type:            condition,
		Status:          runtime.status,
		TransitionedAt:  runtime.transitionedAt,
		RecoverySince:   runtime.recoverySince,
		PressureSignals: SignalsForCondition(condition),
	}
	if runtime.recoverySince != nil {
		view.Dwell = at.Sub(*runtime.recoverySince)
		remaining := e.cfg.PressureTransitionPeriod - view.Dwell
		if remaining < 0 {
			remaining = 0
		}
		view.DwellRemaining = remaining
	}
	return view
}

// ConditionStatus returns the current status of a condition.
func (e *Engine) ConditionStatus(condition ConditionType) ConditionStatus {
	e.mu.Lock()
	defer e.mu.Unlock()
	if runtime, ok := e.conditions[condition]; ok {
		return runtime.status
	}
	return ConditionUnknown
}

// SignalState returns the latest state view for a signal.
func (e *Engine) SignalState(signal Signal) (SignalState, bool) {
	e.mu.Lock()
	defer e.mu.Unlock()
	runtime, ok := e.signals[signal]
	if !ok {
		return SignalState{}, false
	}
	return runtime.view, true
}

// LastReport returns the most recent Report produced by Observe/ObserveAt and
// true when at least one observation has been processed.
func (e *Engine) LastReport() (Report, bool) {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.last == nil {
		return Report{}, false
	}
	return *e.last, true
}

package chaosguard

import (
	"errors"
	"fmt"
	"sync"
)

// State is a circuit-breaker lifecycle state.
type State int

const (
	// StatePending is the initial idle state before any probe runs.
	StatePending State = iota + 1
	// StatePreCheck means the drill is awaiting its start-up hypothesis check.
	StatePreCheck
	// StateInjecting means fault actions are active and probes tick.
	StateInjecting
	// StateRecovering means actions are revoked and the grace window is open.
	StateRecovering
	// StateCompleted is a successful terminal state.
	StateCompleted
	// StateAborted is a non-emergency terminal state (failed pre/post check).
	StateAborted
	// StateEmergencyHalted is the irreversible circuit-breaker terminal state.
	StateEmergencyHalted
)

// String returns the canonical state name.
func (s State) String() string {
	switch s {
	case StatePending:
		return "Pending"
	case StatePreCheck:
		return "PreCheck"
	case StateInjecting:
		return "Injecting"
	case StateRecovering:
		return "Recovering"
	case StateCompleted:
		return "Completed"
	case StateAborted:
		return "Aborted"
	case StateEmergencyHalted:
		return "EmergencyHalted"
	default:
		return fmt.Sprintf("Unknown(%d)", int(s))
	}
}

var (
	// ErrInvalidTransition reports a lifecycle call in the wrong state.
	ErrInvalidTransition = errors.New("chaosguard: invalid state transition")
	// ErrLateTelemetry reports telemetry arriving after a terminal state.
	ErrLateTelemetry = errors.New("chaosguard: late telemetry rejected; terminal state is irreversible")
)

// Action is one applied fault-injection step. Sequence assigns the
// application order; rollback always executes in reverse sequence order.
type Action struct {
	Sequence   int
	Target     Target
	ActionType string
	Parameters map[string]string
}

// RollbackInstruction is a deterministic, self-contained undo command.
type RollbackInstruction struct {
	Order      int
	Sequence   int
	ActionType string
	Target     Target
	Parameters map[string]string
	Command    string
}

// Transition is an auditable lifecycle state change.
type Transition struct {
	From   State
	To     State
	Tick   int64
	Reason string
}

// ExperimentConfig configures one guarded drill experiment.
type ExperimentConfig struct {
	ID                string
	FailureThresholdK int
	GracePeriod       int64
	Cooldown          int64
}

// Experiment is the irreversible emergency circuit-breaker state machine.
type Experiment struct {
	mu sync.Mutex

	cfg   ExperimentConfig
	probe *Probe
	clock *VirtualClock

	state               State
	consecutiveFailures int
	injected            []Action
	rollback            []RollbackInstruction
	transitions         []Transition

	haltedAt         int64
	cooldownUntil    int64
	recoverStartedAt int64
}

// NewExperiment constructs an experiment in Pending. A nil clock is replaced
// by a deterministic virtual clock anchored at tick zero.
func NewExperiment(cfg ExperimentConfig, probe *Probe, clock *VirtualClock) (*Experiment, error) {
	if cfg.ID == "" {
		return nil, errors.New("chaosguard: experiment id must not be empty")
	}
	if probe == nil {
		return nil, errors.New("chaosguard: steady-state probe is required")
	}
	if cfg.FailureThresholdK < 1 {
		cfg.FailureThresholdK = 1
	}
	if cfg.GracePeriod < 0 {
		cfg.GracePeriod = 0
	}
	if cfg.Cooldown < 0 {
		cfg.Cooldown = 0
	}
	if clock == nil {
		clock = NewVirtualClock(0)
	}
	return &Experiment{
		cfg:   cfg,
		probe: probe,
		clock: clock,
		state: StatePending,
	}, nil
}

// ID returns the experiment identifier.
func (e *Experiment) ID() string { return e.cfg.ID }

// State returns the current lifecycle state.
func (e *Experiment) State() State {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.state
}

// ConsecutiveFailures returns the running continuous-check failure streak.
func (e *Experiment) ConsecutiveFailures() int {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.consecutiveFailures
}

// Transitions returns a defensive copy of the audit trail in occurrence order.
func (e *Experiment) Transitions() []Transition {
	e.mu.Lock()
	defer e.mu.Unlock()
	out := make([]Transition, len(e.transitions))
	copy(out, e.transitions)
	return out
}

// InjectedActions returns applied actions in application order.
func (e *Experiment) InjectedActions() []Action {
	e.mu.Lock()
	defer e.mu.Unlock()
	out := make([]Action, len(e.injected))
	copy(out, e.injected)
	return out
}

// RollbackInstructions returns the deterministic reverse-order undo plan.
func (e *Experiment) RollbackInstructions() []RollbackInstruction {
	e.mu.Lock()
	defer e.mu.Unlock()
	out := make([]RollbackInstruction, len(e.rollback))
	copy(out, e.rollback)
	return out
}

// InCooldown reports whether the emergency-halt cooldown lock is still active
// on the virtual clock.
func (e *Experiment) InCooldown() bool {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.state != StateEmergencyHalted {
		return false
	}
	return e.clock.Now() < e.cooldownUntil
}

func (e *Experiment) transitionLocked(to State, reason string) {
	from := e.state
	e.state = to
	e.transitions = append(e.transitions, Transition{
		From:   from,
		To:     to,
		Tick:   e.clock.Now(),
		Reason: reason,
	})
}

func (e *Experiment) rejectLateTelemetryLocked() error {
	switch e.state {
	case StateCompleted, StateAborted, StateEmergencyHalted:
		return ErrLateTelemetry
	default:
		return nil
	}
}

// Start moves Pending -> PreCheck when the drill is scheduled to begin.
func (e *Experiment) Start() error {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.state != StatePending {
		return fmt.Errorf("%w: Start requires Pending, got %s", ErrInvalidTransition, e.state)
	}
	e.transitionLocked(StatePreCheck, "drill scheduled")
	return nil
}

// PreCheck evaluates the start-up hypothesis. A passing check enters
// Injecting; a critical violation halts the breaker, any other failure
// aborts before injection begins.
func (e *Experiment) PreCheck(sample Telemetry) (Report, error) {
	e.mu.Lock()
	defer e.mu.Unlock()
	if err := e.rejectLateTelemetryLocked(); err != nil {
		return Report{}, err
	}
	if e.state != StatePreCheck {
		return Report{}, fmt.Errorf("%w: PreCheck requires PreCheck state, got %s", ErrInvalidTransition, e.state)
	}
	report, err := e.probe.Evaluate(sample)
	if err != nil {
		return Report{}, err
	}
	switch {
	case report.Passed:
		e.consecutiveFailures = 0
		e.transitionLocked(StateInjecting, "pre-check passed")
	case report.HasCritical:
		e.haltLocked("critical pre-check violation")
	default:
		e.transitionLocked(StateAborted, "pre-check failed; injection forbidden")
	}
	return report, nil
}

// Inject records an applied fault action and is only legal while Injecting.
func (e *Experiment) Inject(action Action) error {
	e.mu.Lock()
	defer e.mu.Unlock()
	if err := e.rejectLateTelemetryLocked(); err != nil {
		return err
	}
	if e.state != StateInjecting {
		return fmt.Errorf("%w: Inject requires Injecting, got %s", ErrInvalidTransition, e.state)
	}
	if action.Sequence <= 0 {
		action.Sequence = len(e.injected) + 1
	}
	e.injected = append(e.injected, action)
	return nil
}

// ContinuousCheck evaluates one virtual-clock tick while fault actions are
// active. A clean sample resets the failure streak; K consecutive mismatches
// or any critical violation trips the breaker.
func (e *Experiment) ContinuousCheck(sample Telemetry) (Report, error) {
	e.mu.Lock()
	defer e.mu.Unlock()
	if err := e.rejectLateTelemetryLocked(); err != nil {
		return Report{}, err
	}
	if e.state != StateInjecting {
		return Report{}, fmt.Errorf("%w: ContinuousCheck requires Injecting, got %s", ErrInvalidTransition, e.state)
	}
	report, err := e.probe.Evaluate(sample)
	if err != nil {
		return Report{}, err
	}
	if report.Passed {
		e.consecutiveFailures = 0
		return report, nil
	}
	e.consecutiveFailures++
	switch {
	case report.HasCritical:
		e.haltLocked("critical continuous-check violation")
	case e.consecutiveFailures >= e.cfg.FailureThresholdK:
		e.haltLocked(fmt.Sprintf("reached %d consecutive probe mismatches", e.consecutiveFailures))
	}
	return report, nil
}

// BeginRecovery revokes injection by materializing the reverse-order rollback
// plan and enters the recovery grace window.
func (e *Experiment) BeginRecovery() error {
	e.mu.Lock()
	defer e.mu.Unlock()
	if err := e.rejectLateTelemetryLocked(); err != nil {
		return err
	}
	if e.state != StateInjecting {
		return fmt.Errorf("%w: BeginRecovery requires Injecting, got %s", ErrInvalidTransition, e.state)
	}
	e.buildRollbackLocked()
	e.recoverStartedAt = e.clock.Now()
	e.transitionLocked(StateRecovering, "injection revoked; awaiting recovery")
	return nil
}

// PostCheck evaluates recovery telemetry inside the grace window. A passing
// sample completes the drill; a critical violation halts the breaker; any
// other failure aborts once the grace window is exhausted.
func (e *Experiment) PostCheck(sample Telemetry) (Report, error) {
	e.mu.Lock()
	defer e.mu.Unlock()
	if err := e.rejectLateTelemetryLocked(); err != nil {
		return Report{}, err
	}
	if e.state != StateRecovering {
		return Report{}, fmt.Errorf("%w: PostCheck requires Recovering, got %s", ErrInvalidTransition, e.state)
	}
	report, err := e.probe.Evaluate(sample)
	if err != nil {
		return Report{}, err
	}
	switch {
	case report.Passed:
		e.transitionLocked(StateCompleted, "post-check passed within grace window")
	case report.HasCritical:
		e.haltLocked("critical post-check violation")
	case e.clock.Now()-e.recoverStartedAt >= e.cfg.GracePeriod:
		e.transitionLocked(StateAborted, "recovery not confirmed before grace window expired")
	}
	return report, nil
}

// Halt trips the emergency breaker from any non-terminal state. It is
// idempotent for an already halted experiment and never resurrects a
// Completed or Aborted terminal state.
func (e *Experiment) Halt(reason string) error {
	e.mu.Lock()
	defer e.mu.Unlock()
	switch e.state {
	case StateEmergencyHalted:
		return nil
	case StateCompleted, StateAborted:
		return fmt.Errorf("%w: terminal state %s cannot be halted", ErrInvalidTransition, e.state)
	default:
		e.haltLocked(reason)
		return nil
	}
}

// haltLocked is the single emergency-halt entry point. It freezes the
// rollback plan and locks the cooldown window; the resulting terminal state
// can never be left.
func (e *Experiment) haltLocked(reason string) {
	e.buildRollbackLocked()
	e.haltedAt = e.clock.Now()
	e.cooldownUntil = e.haltedAt + e.cfg.Cooldown
	e.transitionLocked(StateEmergencyHalted, reason)
}

// buildRollbackLocked emits one undo command per injected action, strictly in
// reverse application order. Parameters are copied so later mutation cannot
// alter the frozen plan.
func (e *Experiment) buildRollbackLocked() {
	if len(e.rollback) > 0 || len(e.injected) == 0 {
		return
	}
	plan := make([]RollbackInstruction, 0, len(e.injected))
	for i := len(e.injected) - 1; i >= 0; i-- {
		action := e.injected[i]
		params := make(map[string]string, len(action.Parameters))
		for k, v := range action.Parameters {
			params[k] = v
		}
		plan = append(plan, RollbackInstruction{
			Order:      len(plan) + 1,
			Sequence:   action.Sequence,
			ActionType: action.ActionType,
			Target:     action.Target,
			Parameters: params,
			Command:    fmt.Sprintf("rollback:%s:seq=%d", action.ActionType, action.Sequence),
		})
	}
	e.rollback = plan
}

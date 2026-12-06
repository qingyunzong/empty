package rpcbalancer

import (
	"errors"
	"fmt"
)

// State is the five-state Subchannel connectivity lifecycle.
type State uint8

const (
	StateIdle State = iota
	StateConnecting
	StateReady
	StateTransientFailure
	StateShutdown
)

// Short aliases for callers that prefer the gRPC-style names.
const (
	Idle             = StateIdle
	Connecting       = StateConnecting
	Ready            = StateReady
	TransientFailure = StateTransientFailure
	Shutdown         = StateShutdown
)

func (s State) String() string {
	switch s {
	case StateIdle:
		return "IDLE"
	case StateConnecting:
		return "CONNECTING"
	case StateReady:
		return "READY"
	case StateTransientFailure:
		return "TRANSIENT_FAILURE"
	case StateShutdown:
		return "SHUTDOWN"
	default:
		return fmt.Sprintf("UNKNOWN(%d)", uint8(s))
	}
}

// HealthState is the result of the server health check watch.
type HealthState uint8

const (
	HealthUnknown HealthState = iota
	HealthServing
	HealthNotServing
)

const (
	Serving    = HealthServing
	NotServing = HealthNotServing
)

func (h HealthState) String() string {
	switch h {
	case HealthServing:
		return "SERVING"
	case HealthNotServing:
		return "NOT_SERVING"
	case HealthUnknown:
		return "HEALTH_UNKNOWN"
	default:
		return fmt.Sprintf("HEALTH_UNKNOWN(%d)", uint8(h))
	}
}

// Address identifies one backend endpoint.
type Address string

var (
	ErrNoReadySubchannel  = errors.New("rpcbalancer: no READY subchannel")
	ErrTransientFailure   = errors.New("rpcbalancer: subchannel is TRANSIENT_FAILURE")
	ErrSubchannelShutdown = errors.New("rpcbalancer: subchannel is SHUTDOWN")
	ErrClientClosed       = errors.New("rpcbalancer: client connection is closed")
	ErrInvalidAddress     = errors.New("rpcbalancer: invalid backend address")
	ErrStalePicker        = errors.New("rpcbalancer: picker snapshot is stale")
	ErrNoDialer           = errors.New("rpcbalancer: no dialer configured")
)

// PickError describes a non-READY pick snapshot.
type PickError struct {
	State   State
	Address Address
	Cause   error
}

func (e *PickError) Error() string {
	if e.Address != "" {
		return fmt.Sprintf("rpcbalancer: pick %s failed: %s: %v", e.Address, e.State, e.Cause)
	}
	return fmt.Sprintf("rpcbalancer: pick failed: %s: %v", e.State, e.Cause)
}

func (e *PickError) Unwrap() error {
	if e.Cause != nil {
		return e.Cause
	}
	return ErrNoReadySubchannel
}

// PickOptions controls one Pick call.
type PickOptions struct {
	// WaitForReady makes Pick keep waiting for a newer Picker instead of
	// fast-failing on TRANSIENT_FAILURE.
	WaitForReady bool
	// FailFast returns the current snapshot error immediately, even when the
	// aggregated state is CONNECTING or IDLE.
	FailFast bool
}

// PickOption mutates PickOptions.
type PickOption func(*PickOptions)

// WithWaitForReady enables blocking until a READY Picker is published.
func WithWaitForReady() PickOption {
	return func(options *PickOptions) {
		options.WaitForReady = true
	}
}

// WithFailFast selects one non-blocking snapshot attempt.
func WithFailFast() PickOption {
	return func(options *PickOptions) {
		options.FailFast = true
	}
}

func resolvePickOptions(options []PickOption) PickOptions {
	var resolved PickOptions
	for _, option := range options {
		option(&resolved)
	}
	return resolved
}

// AggregateStates folds child Subchannel states into one channel state.
//
// READY wins immediately. When no child is READY, the deterministic priority
// is CONNECTING > IDLE > TRANSIENT_FAILURE, as required by the balancer spec.
// SHUTDOWN is lower than all active non-terminal states.
func AggregateStates(states ...State) State {
	hasConnecting := false
	hasIdle := false
	hasTransientFailure := false
	hasShutdown := false

	for _, state := range states {
		switch state {
		case StateReady:
			return StateReady
		case StateConnecting:
			hasConnecting = true
		case StateIdle:
			hasIdle = true
		case StateTransientFailure:
			hasTransientFailure = true
		case StateShutdown:
			hasShutdown = true
		}
	}

	switch {
	case hasConnecting:
		return StateConnecting
	case hasIdle:
		return StateIdle
	case hasTransientFailure:
		return StateTransientFailure
	case hasShutdown:
		return StateShutdown
	default:
		return StateIdle
	}
}

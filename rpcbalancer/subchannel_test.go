package rpcbalancer_test

import (
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-b2f4cb535b/rpcbalancer"
)

type stateRecorder struct {
	mu     sync.Mutex
	states []rpcbalancer.State
}

func (r *stateRecorder) record(_ *rpcbalancer.Subchannel, state rpcbalancer.State) {
	r.mu.Lock()
	r.states = append(r.states, state)
	r.mu.Unlock()
}

func (r *stateRecorder) snapshot() []rpcbalancer.State {
	r.mu.Lock()
	defer r.mu.Unlock()
	return append([]rpcbalancer.State(nil), r.states...)
}

func containsState(states []rpcbalancer.State, wanted rpcbalancer.State) bool {
	for _, state := range states {
		if state == wanted {
			return true
		}
	}
	return false
}

func TestSubchannelHealthOverlayAndStateTransitions(t *testing.T) {
	dialer := newFakeDialer()
	recorder := &stateRecorder{}
	subchannel := rpcbalancer.NewSubchannel(rpcbalancer.SubchannelConfig{
		Address: "backend-a",
		Config: rpcbalancer.Config{
			Dialer:         dialer,
			DialTimeout:    time.Second,
			InitialBackoff: time.Millisecond,
			MaxBackoff:     10 * time.Millisecond,
		},
	})
	subchannel.Subscribe(recorder.record)
	subchannel.Start()

	waitForCondition(t, time.Second, func() bool {
		return dialer.Conn("backend-a") != nil
	}, "dial to backend-a")
	conn := dialer.Conn("backend-a")

	waitForCondition(t, time.Second, func() bool {
		return subchannel.TransportState() == rpcbalancer.Ready
	}, "transport READY")
	waitForCondition(t, time.Second, func() bool {
		return subchannel.State() == rpcbalancer.Connecting
	}, "health unknown maps to CONNECTING")

	conn.health.Push(rpcbalancer.Serving)
	waitForCondition(t, time.Second, func() bool {
		return subchannel.State() == rpcbalancer.Ready
	}, "health SERVING exposes READY")

	conn.health.Push(rpcbalancer.NotServing)
	waitForCondition(t, time.Second, func() bool {
		return subchannel.State() == rpcbalancer.TransientFailure
	}, "health NOT_SERVING exposes TRANSIENT_FAILURE")
	if subchannel.TransportState() != rpcbalancer.Ready {
		t.Fatalf("transport state = %s, want READY while health is overlaid", subchannel.TransportState())
	}

	conn.health.Push(rpcbalancer.Serving)
	waitForCondition(t, time.Second, func() bool {
		return subchannel.State() == rpcbalancer.Ready
	}, "health recovery exposes READY")

	subchannel.GracefulShutdown(time.Hour)
	waitForCondition(t, time.Second, func() bool {
		return subchannel.State() == rpcbalancer.Shutdown
	}, "SHUTDOWN")
	waitConnClosed(t, conn)

	states := recorder.snapshot()
	for _, wanted := range []rpcbalancer.State{
		rpcbalancer.Connecting,
		rpcbalancer.Ready,
		rpcbalancer.TransientFailure,
		rpcbalancer.Shutdown,
	} {
		if !containsState(states, wanted) {
			t.Fatalf("listener states %v do not contain %s", states, wanted)
		}
	}

	if err := subchannel.Close(); err != nil {
		t.Fatalf("Close() error = %v", err)
	}
}

func TestAggregateStatesDeterministicPriority(t *testing.T) {
	tests := []struct {
		name   string
		states []rpcbalancer.State
		want   rpcbalancer.State
	}{
		{name: "ready wins", states: []rpcbalancer.State{rpcbalancer.TransientFailure, rpcbalancer.Ready}, want: rpcbalancer.Ready},
		{name: "connecting over failure", states: []rpcbalancer.State{rpcbalancer.TransientFailure, rpcbalancer.Connecting}, want: rpcbalancer.Connecting},
		{name: "idle over failure", states: []rpcbalancer.State{rpcbalancer.TransientFailure, rpcbalancer.Idle}, want: rpcbalancer.Idle},
		{name: "connecting over idle", states: []rpcbalancer.State{rpcbalancer.Idle, rpcbalancer.Connecting}, want: rpcbalancer.Connecting},
		{name: "failure only", states: []rpcbalancer.State{rpcbalancer.TransientFailure}, want: rpcbalancer.TransientFailure},
		{name: "shutdown only", states: []rpcbalancer.State{rpcbalancer.Shutdown}, want: rpcbalancer.Shutdown},
		{name: "empty is idle", states: nil, want: rpcbalancer.Idle},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			if got := rpcbalancer.AggregateStates(tt.states...); got != tt.want {
				t.Fatalf("AggregateStates(%v) = %s, want %s", tt.states, got, tt.want)
			}
		})
	}
}

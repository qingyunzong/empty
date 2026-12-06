package rpcbalancer

import (
	"testing"
	"time"
)

func TestTransportStateMachineRejectsIllegalTransitions(t *testing.T) {
	subchannel := NewSubchannel(SubchannelConfig{
		Address: "internal",
		Config:  Config{InitialBackoff: time.Millisecond, MaxBackoff: time.Millisecond},
	})

	if subchannel.TransportState() != StateIdle {
		t.Fatalf("initial transport state = %s, want IDLE", subchannel.TransportState())
	}
	if subchannel.changeTransport(StateReady) {
		t.Fatal("IDLE -> READY must be rejected")
	}
	if subchannel.TransportState() != StateIdle {
		t.Fatalf("state changed to %s after rejected transition", subchannel.TransportState())
	}

	transitions := []State{
		StateConnecting,
		StateReady,
		StateTransientFailure,
		StateConnecting,
		StateShutdown,
	}
	for _, next := range transitions {
		if !subchannel.changeTransport(next) {
			t.Fatalf("transition to %s was rejected from %s", next, subchannel.TransportState())
		}
	}
	if subchannel.changeTransport(StateReady) {
		t.Fatal("SHUTDOWN -> READY must be rejected")
	}
	if subchannel.TransportState() != StateShutdown {
		t.Fatalf("terminal state = %s, want SHUTDOWN", subchannel.TransportState())
	}
}

func TestValidTransportTransitionTable(t *testing.T) {
	if !validTransportTransition(StateConnecting, StateTransientFailure) {
		t.Fatal("CONNECTING -> TRANSIENT_FAILURE should be valid")
	}
	if !validTransportTransition(StateTransientFailure, StateConnecting) {
		t.Fatal("TRANSIENT_FAILURE -> CONNECTING should be valid")
	}
	if !validTransportTransition(StateReady, StateTransientFailure) {
		t.Fatal("READY -> TRANSIENT_FAILURE should be valid")
	}
	if validTransportTransition(StateShutdown, StateConnecting) {
		t.Fatal("SHUTDOWN -> CONNECTING must be invalid")
	}
	if validTransportTransition(StateIdle, StateReady) {
		t.Fatal("IDLE -> READY must be invalid")
	}
	if validTransportTransition(StateConnecting, StateIdle) {
		t.Fatal("CONNECTING -> IDLE must be invalid")
	}
}

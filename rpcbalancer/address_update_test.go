package rpcbalancer_test

import (
	"context"
	"testing"
	"time"

	"prescreen.local/ps-b2f4cb535b/rpcbalancer"
)

func TestAddressHotUpdateReusesLiveConnections(t *testing.T) {
	dialer := newFakeDialer()
	client := newRoundRobinClient(t, []rpcbalancer.Address{"a", "b"}, dialer)
	serveAll(t, dialer, "a", "b")
	waitClientState(t, client, rpcbalancer.Ready)

	connA := dialer.Conn("a")
	connB := dialer.Conn("b")

	if err := client.UpdateAddresses([]rpcbalancer.Address{"a", "c"}); err != nil {
		t.Fatalf("UpdateAddresses([a,c]) error = %v", err)
	}
	waitForCondition(t, time.Second, func() bool {
		return dialer.CallCount("c") == 1 && dialer.Conn("c") != nil
	}, "dial new address c")
	dialer.Conn("c").health.Push(rpcbalancer.Serving)
	waitClientState(t, client, rpcbalancer.Ready)
	waitForPickedAddress(t, client, "c")

	if dialer.CallCount("a") != 1 {
		t.Fatalf("existing a redialed %d times", dialer.CallCount("a"))
	}
	if dialer.CallCount("b") != 1 {
		t.Fatalf("removed b dial count changed to %d", dialer.CallCount("b"))
	}
	if connA.closed.Load() {
		t.Fatal("retained address a connection was closed during hot update")
	}
	waitConnClosed(t, connB)

	seen := map[rpcbalancer.Address]bool{}
	for i := 0; i < 2; i++ {
		result, err := client.PickFailFast(context.Background())
		if err != nil {
			t.Fatalf("PickFailFast after update #%d error = %v", i, err)
		}
		seen[result.Address] = true
		if result.Address == "a" && result.Conn != rpcbalancer.Conn(connA) {
			t.Fatal("Pick did not reuse the retained a connection")
		}
		result.Release()
	}
	if !seen["a"] || !seen["c"] {
		t.Fatalf("RR after update saw addresses %v, want a and c", seen)
	}
}

func TestGracefulShutdownDrainsInFlightPick(t *testing.T) {
	dialer := newFakeDialer()
	client, err := rpcbalancer.NewClientConn([]rpcbalancer.Address{"a"},
		rpcbalancer.WithRoundRobin(),
		rpcbalancer.WithClientDialer(dialer),
		rpcbalancer.WithClientDialTimeout(time.Second),
		rpcbalancer.WithClientGracefulShutdownTimeout(time.Hour),
	)
	if err != nil {
		t.Fatalf("NewClientConn() error = %v", err)
	}
	defer func() { _ = client.Close() }()

	waitForCondition(t, time.Second, func() bool { return dialer.Conn("a") != nil }, "dial a")
	connA := dialer.Conn("a")
	connA.health.Push(rpcbalancer.Serving)
	waitClientState(t, client, rpcbalancer.Ready)

	lease, err := client.Pick(context.Background())
	if err != nil {
		t.Fatalf("Pick() before removal error = %v", err)
	}
	if lease.Address != "a" || lease.Conn != rpcbalancer.Conn(connA) {
		t.Fatalf("unexpected lease %s/%p", lease.Address, lease.Conn)
	}

	if err := client.UpdateAddresses(nil); err != nil {
		t.Fatalf("UpdateAddresses(nil) error = %v", err)
	}
	waitForCondition(t, time.Second, func() bool {
		return lease.Subchannel.State() == rpcbalancer.Shutdown
	}, "removed Subchannel SHUTDOWN")
	assertConnNotClosed(t, connA, 25*time.Millisecond)
	if lease.Subchannel.InFlight() != 1 {
		t.Fatalf("InFlight = %d, want 1", lease.Subchannel.InFlight())
	}

	lease.Release()
	waitConnClosed(t, connA)

	if lease.Subchannel.InFlight() != 0 {
		t.Fatalf("InFlight after release = %d, want 0", lease.Subchannel.InFlight())
	}
}

func TestWaitForReadyTimeoutOnConnecting(t *testing.T) {
	dialer := newBlockingDialer()
	client, err := rpcbalancer.NewClientConn([]rpcbalancer.Address{"blocked"},
		rpcbalancer.WithRoundRobin(),
		rpcbalancer.WithClientDialer(dialer),
		rpcbalancer.WithClientDialTimeout(0),
	)
	if err != nil {
		t.Fatalf("NewClientConn() error = %v", err)
	}
	defer func() { _ = client.Close() }()

	select {
	case <-dialer.started:
	case <-time.After(time.Second):
		t.Fatal("blocking dial did not start")
	}
	waitClientState(t, client, rpcbalancer.Connecting)

	ctx, cancel := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel()
	start := time.Now()
	_, err = client.Pick(ctx, rpcbalancer.WithWaitForReady())
	if err != context.DeadlineExceeded {
		t.Fatalf("Pick() error = %v, want context.DeadlineExceeded", err)
	}
	if elapsed := time.Since(start); elapsed > time.Second {
		t.Fatalf("timeout Pick took %s", elapsed)
	}
}

package rpcbalancer_test

import (
	"context"
	"testing"
	"time"

	"prescreen.local/ps-b2f4cb535b/rpcbalancer"
)

func newPickFirstClient(t *testing.T, addresses []rpcbalancer.Address, dialer *fakeDialer, delay time.Duration) *rpcbalancer.ClientConn {
	t.Helper()
	client, err := rpcbalancer.NewClientConn(addresses,
		rpcbalancer.WithPickFirst(),
		rpcbalancer.WithClientDialer(dialer),
		rpcbalancer.WithClientHappyEyeballsDelay(delay),
		rpcbalancer.WithClientGracefulShutdownTimeout(time.Hour),
		rpcbalancer.WithClientDialTimeout(time.Second),
	)
	if err != nil {
		t.Fatalf("NewClientConn(PickFirst) error = %v", err)
	}
	t.Cleanup(func() { _ = client.Close() })
	return client
}

func TestPickFirstHappyEyeballsStaggerAndPin(t *testing.T) {
	dialer := newFakeDialer()
	addresses := []rpcbalancer.Address{"a", "b", "c"}
	client := newPickFirstClient(t, addresses, dialer, 15*time.Millisecond)

	waitForCondition(t, time.Second, func() bool {
		return len(dialer.Calls()) == 3
	}, "staggered dial attempts for all addresses")
	if calls := dialer.Calls(); len(calls) != 3 || calls[0] != "a" || calls[1] != "b" || calls[2] != "c" {
		t.Fatalf("dial order = %v, want [a b c]", calls)
	}

	connA := dialer.Conn("a")
	connB := dialer.Conn("b")
	connC := dialer.Conn("c")
	connA.health.Push(rpcbalancer.Serving)
	waitClientState(t, client, rpcbalancer.Ready)

	result, err := client.PickFailFast(context.Background())
	if err != nil {
		t.Fatalf("PickFailFast() error = %v", err)
	}
	if result.Address != "a" || result.Conn != rpcbalancer.Conn(connA) {
		t.Fatalf("first pick = %s/%p, want a/%p", result.Address, result.Conn, connA)
	}
	result.Release()

	for i := 0; i < 10; i++ {
		result, err := client.Pick(context.Background())
		if err != nil {
			t.Fatalf("pinned Pick() #%d error = %v", i, err)
		}
		if result.Address != "a" || result.Conn != rpcbalancer.Conn(connA) {
			t.Fatalf("pinned Pick #%d = %s/%p, want a/%p", i, result.Address, result.Conn, connA)
		}
		result.Release()
	}

	waitConnClosed(t, connB)
	waitConnClosed(t, connC)
	if connA.closed.Load() {
		t.Fatal("selected connection a was closed after pinning")
	}
	if got := dialer.CallCount("a"); got != 1 {
		t.Fatalf("selected address a dialed %d times, want 1", got)
	}
}

func TestPickFirstHealthRecoveryReusesPinnedConnection(t *testing.T) {
	dialer := newFakeDialer()
	client := newPickFirstClient(t, []rpcbalancer.Address{"a", "b"}, dialer, 10*time.Millisecond)

	waitForCondition(t, time.Second, func() bool { return dialer.Conn("a") != nil }, "dial a")
	waitForCondition(t, time.Second, func() bool { return dialer.Conn("b") != nil }, "dial b")
	connA := dialer.Conn("a")
	connA.health.Push(rpcbalancer.Serving)
	waitClientState(t, client, rpcbalancer.Ready)

	result, err := client.PickFailFast(context.Background())
	if err != nil {
		t.Fatalf("initial Pick() error = %v", err)
	}
	if result.Address != "a" {
		t.Fatalf("initial address = %s, want a", result.Address)
	}
	result.Release()

	connA.health.Push(rpcbalancer.NotServing)
	waitForCondition(t, 2*time.Second, func() bool {
		return dialer.CallCount("b") >= 2
	}, "replacement b attempt after pinned health failure")

	connA.health.Push(rpcbalancer.Serving)
	waitClientState(t, client, rpcbalancer.Ready)
	result, err = client.PickFailFast(context.Background())
	if err != nil {
		t.Fatalf("Pick() after health recovery error = %v", err)
	}
	if result.Address != "a" || result.Conn != rpcbalancer.Conn(connA) {
		t.Fatalf("recovery pick = %s/%p, want reused a/%p", result.Address, result.Conn, connA)
	}
	result.Release()

	if dialer.CallCount("a") != 1 {
		t.Fatalf("a was redialed %d times, want 1", dialer.CallCount("a"))
	}
	if connA.closed.Load() {
		t.Fatal("recovered pinned connection was closed")
	}
}

func TestPickFirstFailsOverToNextReadyAddress(t *testing.T) {
	dialer := newFakeDialer()
	client := newPickFirstClient(t, []rpcbalancer.Address{"a", "b"}, dialer, 10*time.Millisecond)

	waitForCondition(t, time.Second, func() bool { return dialer.Conn("a") != nil }, "dial a")
	waitForCondition(t, time.Second, func() bool { return dialer.Conn("b") != nil }, "dial b")
	connA := dialer.Conn("a")
	oldConnB := dialer.Conn("b")
	connA.health.Push(rpcbalancer.Serving)
	waitClientState(t, client, rpcbalancer.Ready)

	result, err := client.PickFailFast(context.Background())
	if err != nil {
		t.Fatalf("Pick a error = %v", err)
	}
	result.Release()
	waitConnClosed(t, oldConnB)

	connA.health.Push(rpcbalancer.NotServing)
	waitForCondition(t, 2*time.Second, func() bool {
		return dialer.CallCount("b") == 2 && dialer.Conn("b") != oldConnB
	}, "fresh b subchannel after failover")
	newConnB := dialer.Conn("b")
	newConnB.health.Push(rpcbalancer.Serving)

	waitForPickedAddress(t, client, "b")

	result, err = client.PickFailFast(context.Background())
	if err != nil {
		t.Fatalf("Pick b error = %v", err)
	}
	if result.Conn != rpcbalancer.Conn(newConnB) {
		t.Fatalf("picked conn %p, want new b conn %p", result.Conn, newConnB)
	}
	result.Release()
	waitConnClosed(t, connA)
}

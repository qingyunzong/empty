package rpcbalancer_test

import (
	"context"
	"testing"
	"time"

	"prescreen.local/ps-b2f4cb535b/rpcbalancer"
)

func TestWaitForReadyWakesOnPickerPush(t *testing.T) {
	dialer := newFakeDialer()
	client := newRoundRobinClient(t, []rpcbalancer.Address{"a"}, dialer)

	waitForCondition(t, time.Second, func() bool { return dialer.Conn("a") != nil }, "dial a")
	connA := dialer.Conn("a")
	waitClientState(t, client, rpcbalancer.Connecting)

	type pickOutcome struct {
		result *rpcbalancer.PickResult
		err    error
	}
	outcome := make(chan pickOutcome, 1)
	go func() {
		result, err := client.Pick(context.Background(), rpcbalancer.WithWaitForReady())
		outcome <- pickOutcome{result: result, err: err}
	}()

	time.Sleep(20 * time.Millisecond)
	connA.health.Push(rpcbalancer.Serving)

	select {
	case got := <-outcome:
		if got.err != nil {
			t.Fatalf("WaitForReady Pick error = %v", got.err)
		}
		if got.result.Address != "a" || got.result.Conn != rpcbalancer.Conn(connA) {
			t.Fatalf("unexpected WaitForReady result %s/%p", got.result.Address, got.result.Conn)
		}
		got.result.Release()
	case <-time.After(2 * time.Second):
		t.Fatal("WaitForReady Pick was not awakened by READY Picker push")
	}
}

func TestPickFirstAddressUpdateRetainsPinnedConnection(t *testing.T) {
	dialer := newFakeDialer()
	client := newPickFirstClient(t, []rpcbalancer.Address{"a"}, dialer, 10*time.Millisecond)

	waitForCondition(t, time.Second, func() bool { return dialer.Conn("a") != nil }, "dial a")
	connA := dialer.Conn("a")
	connA.health.Push(rpcbalancer.Serving)
	waitClientState(t, client, rpcbalancer.Ready)

	result, err := client.PickFailFast(context.Background())
	if err != nil {
		t.Fatalf("initial Pick error = %v", err)
	}
	result.Release()

	if err := client.UpdateAddresses([]rpcbalancer.Address{"a", "b"}); err != nil {
		t.Fatalf("UpdateAddresses error = %v", err)
	}
	if dialer.CallCount("a") != 1 {
		t.Fatalf("pinned a redialed %d times after update", dialer.CallCount("a"))
	}
	if connA.closed.Load() {
		t.Fatal("pinned connection a closed after address update")
	}

	result, err = client.PickFailFast(context.Background())
	if err != nil {
		t.Fatalf("Pick after update error = %v", err)
	}
	if result.Address != "a" || result.Conn != rpcbalancer.Conn(connA) {
		t.Fatalf("post-update pick = %s/%p, want retained a/%p", result.Address, result.Conn, connA)
	}
	result.Release()
}

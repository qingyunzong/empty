package rpcbalancer_test

import (
	"context"
	"errors"
	"testing"
	"time"

	"prescreen.local/ps-b2f4cb535b/rpcbalancer"
)

func newRoundRobinClient(t *testing.T, addresses []rpcbalancer.Address, dialer *fakeDialer) *rpcbalancer.ClientConn {
	t.Helper()
	client, err := rpcbalancer.NewClientConn(addresses,
		rpcbalancer.WithRoundRobin(),
		rpcbalancer.WithClientDialer(dialer),
		rpcbalancer.WithClientDialTimeout(time.Second),
		rpcbalancer.WithClientGracefulShutdownTimeout(time.Hour),
	)
	if err != nil {
		t.Fatalf("NewClientConn() error = %v", err)
	}
	t.Cleanup(func() { _ = client.Close() })
	return client
}

func serveAll(t *testing.T, dialer *fakeDialer, addresses ...rpcbalancer.Address) {
	t.Helper()
	for _, address := range addresses {
		waitForCondition(t, time.Second, func() bool {
			return dialer.Conn(address) != nil
		}, "dial "+string(address))
		dialer.Conn(address).health.Push(rpcbalancer.Serving)
	}
}

func TestRoundRobinAtomicDistributionAcrossReadySet(t *testing.T) {
	dialer := newFakeDialer()
	addresses := []rpcbalancer.Address{"a", "b", "c"}
	client := newRoundRobinClient(t, addresses, dialer)
	serveAll(t, dialer, addresses...)
	waitClientState(t, client, rpcbalancer.Ready)

	counts := make(map[rpcbalancer.Address]int)
	for i := 0; i < 6; i++ {
		result, err := client.PickFailFast(context.Background())
		if err != nil {
			t.Fatalf("PickFailFast() #%d error = %v", i, err)
		}
		counts[result.Address]++
		result.Release()
	}

	for _, address := range addresses {
		if counts[address] != 2 {
			t.Fatalf("address %s picked %d times, want 2; counts=%v", address, counts[address], counts)
		}
		if got := dialer.CallCount(address); got != 1 {
			t.Fatalf("address %s dialed %d times, want 1", address, got)
		}
	}
}

func TestRoundRobinHealthOscillationAggregation(t *testing.T) {
	dialer := newFakeDialer()
	addresses := []rpcbalancer.Address{"a", "b", "c"}
	client := newRoundRobinClient(t, addresses, dialer)

	for _, address := range addresses {
		waitForCondition(t, time.Second, func() bool {
			return dialer.Conn(address) != nil
		}, "dial "+string(address))
	}
	waitClientState(t, client, rpcbalancer.Connecting)

	for _, address := range addresses {
		dialer.Conn(address).health.Push(rpcbalancer.NotServing)
	}
	waitClientState(t, client, rpcbalancer.TransientFailure)

	start := time.Now()
	_, err := client.Pick(context.Background())
	if err == nil {
		t.Fatal("Pick() with fail-fast on TRANSIENT_FAILURE returned nil error")
	}
	var pickError *rpcbalancer.PickError
	if !errors.As(err, &pickError) || pickError.State != rpcbalancer.TransientFailure {
		t.Fatalf("Pick() error = %v, want *PickError TRANSIENT_FAILURE", err)
	}
	if !errors.Is(err, rpcbalancer.ErrTransientFailure) {
		t.Fatalf("Pick() error %v does not wrap ErrTransientFailure", err)
	}
	if elapsed := time.Since(start); elapsed > 200*time.Millisecond {
		t.Fatalf("fail-fast Pick took %s, want immediate return", elapsed)
	}

	dialer.Conn("a").health.Push(rpcbalancer.Serving)
	waitClientState(t, client, rpcbalancer.Ready)
	for i := 0; i < 3; i++ {
		result, err := client.PickFailFast(context.Background())
		if err != nil {
			t.Fatalf("PickFailFast() while only a serving error = %v", err)
		}
		if result.Address != "a" {
			t.Fatalf("picked %s, want only READY address a", result.Address)
		}
		result.Release()
	}

	dialer.Conn("a").health.Push(rpcbalancer.NotServing)
	dialer.Conn("b").health.Push(rpcbalancer.Serving)
	waitForCondition(t, 2*time.Second, func() bool {
		ready := client.ReadyAddresses()
		return len(ready) == 1 && ready[0] == "b"
	}, "b becomes the sole READY address")
	result, err := client.PickFailFast(context.Background())
	if err != nil {
		t.Fatalf("PickFailFast() after b healthy error = %v", err)
	}
	if result.Address != "b" {
		t.Fatalf("picked %s, want b", result.Address)
	}
	result.Release()

	for _, address := range addresses {
		dialer.Conn(address).health.Push(rpcbalancer.NotServing)
	}
	waitClientState(t, client, rpcbalancer.TransientFailure)

	waitContext, cancel := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel()
	_, err = client.Pick(waitContext, rpcbalancer.WithWaitForReady())
	if !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("WaitForReady Pick error = %v, want context.DeadlineExceeded", err)
	}
}

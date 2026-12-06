package rpcbalancer_test

import (
	"context"
	"errors"
	"testing"
	"time"

	"prescreen.local/ps-b2f4cb535b/rpcbalancer"
)

func TestFailFastReturnsConnectingImmediately(t *testing.T) {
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

	start := time.Now()
	_, err = client.Pick(context.Background(), rpcbalancer.WithFailFast())
	if err == nil {
		t.Fatal("Pick(WithFailFast) on CONNECTING returned nil error")
	}
	var pickError *rpcbalancer.PickError
	if !errors.As(err, &pickError) || pickError.State != rpcbalancer.Connecting {
		t.Fatalf("Pick(WithFailFast) error = %v, want CONNECTING PickError", err)
	}
	if elapsed := time.Since(start); elapsed > 200*time.Millisecond {
		t.Fatalf("fail-fast Pick took %s", elapsed)
	}

	_, err = client.PickFailFast(context.Background())
	if !errors.As(err, &pickError) || pickError.State != rpcbalancer.Connecting {
		t.Fatalf("PickFailFast() error = %v, want CONNECTING PickError", err)
	}
}

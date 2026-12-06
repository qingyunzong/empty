package rpcbalancer_test

import (
	"context"
	"errors"
	"sync/atomic"
	"testing"
	"time"

	"prescreen.local/ps-b2f4cb535b/rpcbalancer"
)

type retryDialer struct {
	attempts  atomic.Int64
	failFirst int64
}

func (d *retryDialer) Dial(_ context.Context, _ rpcbalancer.Address) (rpcbalancer.Conn, error) {
	attempt := d.attempts.Add(1)
	if attempt <= d.failFirst {
		return nil, errors.New("connection refused")
	}
	conn := newFakeConn("retry")
	conn.health.Push(rpcbalancer.Serving)
	return conn, nil
}

func TestSubchannelRetriesAfterTransientFailure(t *testing.T) {
	dialer := &retryDialer{failFirst: 2}
	client, err := rpcbalancer.NewClientConn([]rpcbalancer.Address{"retry"},
		rpcbalancer.WithRoundRobin(),
		rpcbalancer.WithClientDialer(dialer),
		rpcbalancer.WithClientDialTimeout(time.Second),
		rpcbalancer.WithClientBackoff(5*time.Millisecond, 20*time.Millisecond),
	)
	if err != nil {
		t.Fatalf("NewClientConn() error = %v", err)
	}
	defer func() { _ = client.Close() }()

	waitClientState(t, client, rpcbalancer.TransientFailure)
	waitForCondition(t, 2*time.Second, func() bool {
		return dialer.attempts.Load() >= 3
	}, "reconnect attempts after backoff")
	waitClientState(t, client, rpcbalancer.Ready)

	result, err := client.Pick(context.Background(), rpcbalancer.WithWaitForReady())
	if err != nil {
		t.Fatalf("Pick after reconnect error = %v", err)
	}
	if result.Address != "retry" {
		t.Fatalf("reconnect pick address = %s", result.Address)
	}
	result.Release()
}

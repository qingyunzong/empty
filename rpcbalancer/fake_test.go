package rpcbalancer_test

import (
	"context"
	"io"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"prescreen.local/ps-b2f4cb535b/rpcbalancer"
)

type fakeHealthStream struct {
	mu        sync.Mutex
	channel   chan rpcbalancer.HealthState
	closed    bool
	closeOnce sync.Once
}

func newFakeHealthStream() *fakeHealthStream {
	return &fakeHealthStream{channel: make(chan rpcbalancer.HealthState, 128)}
}

func (h *fakeHealthStream) Recv() (rpcbalancer.HealthState, error) {
	status, ok := <-h.channel
	if !ok {
		return rpcbalancer.HealthUnknown, io.EOF
	}
	return status, nil
}

func (h *fakeHealthStream) Push(status rpcbalancer.HealthState) {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed {
		return
	}
	h.channel <- status
}

func (h *fakeHealthStream) Close() error {
	h.closeOnce.Do(func() {
		h.mu.Lock()
		h.closed = true
		close(h.channel)
		h.mu.Unlock()
	})
	return nil
}

type fakeConn struct {
	address   rpcbalancer.Address
	done      chan struct{}
	closeOnce sync.Once
	closed    atomic.Bool
	health    *fakeHealthStream
}

func newFakeConn(address rpcbalancer.Address) *fakeConn {
	return &fakeConn{
		address: address,
		done:    make(chan struct{}),
		health:  newFakeHealthStream(),
	}
}

func (c *fakeConn) Done() <-chan struct{} {
	return c.done
}

func (c *fakeConn) Close() error {
	c.closeOnce.Do(func() {
		c.closed.Store(true)
		_ = c.health.Close()
		close(c.done)
	})
	return nil
}

func (c *fakeConn) WatchHealth(context.Context) (rpcbalancer.HealthStream, error) {
	return c.health, nil
}

type fakeDialer struct {
	mu        sync.Mutex
	calls     []rpcbalancer.Address
	conns     map[rpcbalancer.Address][]*fakeConn
	autoServe bool
}

func newFakeDialer() *fakeDialer {
	return &fakeDialer{conns: make(map[rpcbalancer.Address][]*fakeConn)}
}

func (d *fakeDialer) Dial(_ context.Context, address rpcbalancer.Address) (rpcbalancer.Conn, error) {
	d.mu.Lock()
	d.calls = append(d.calls, address)
	conn := newFakeConn(address)
	d.conns[address] = append(d.conns[address], conn)
	autoServe := d.autoServe
	d.mu.Unlock()

	if autoServe {
		conn.health.Push(rpcbalancer.Serving)
	}
	return conn, nil
}

func (d *fakeDialer) CallCount(address rpcbalancer.Address) int {
	d.mu.Lock()
	defer d.mu.Unlock()
	count := 0
	for _, call := range d.calls {
		if call == address {
			count++
		}
	}
	return count
}

func (d *fakeDialer) Calls() []rpcbalancer.Address {
	d.mu.Lock()
	defer d.mu.Unlock()
	return append([]rpcbalancer.Address(nil), d.calls...)
}

func (d *fakeDialer) Conn(address rpcbalancer.Address) *fakeConn {
	d.mu.Lock()
	defer d.mu.Unlock()
	connections := d.conns[address]
	if len(connections) == 0 {
		return nil
	}
	return connections[len(connections)-1]
}

func waitForCondition(t *testing.T, timeout time.Duration, condition func() bool, message string) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if condition() {
			return
		}
		time.Sleep(time.Millisecond)
	}
	if condition() {
		return
	}
	t.Fatalf("timed out waiting for %s", message)
}

func waitClientState(t *testing.T, client *rpcbalancer.ClientConn, wanted rpcbalancer.State) {
	t.Helper()
	waitForCondition(t, 2*time.Second, func() bool {
		return client.State() == wanted
	}, "client state "+wanted.String())
}

func waitForPickedAddress(t *testing.T, client *rpcbalancer.ClientConn, wanted rpcbalancer.Address) {
	t.Helper()
	waitForCondition(t, 2*time.Second, func() bool {
		result, err := client.PickFailFast(context.Background())
		if err != nil {
			return false
		}
		defer result.Release()
		return result.Address == wanted
	}, "Pick address "+string(wanted))
}

func waitConnClosed(t *testing.T, conn *fakeConn) {
	t.Helper()
	waitForCondition(t, time.Second, conn.closed.Load, "fake connection closed")
}

func assertConnNotClosed(t *testing.T, conn *fakeConn, wait time.Duration) {
	t.Helper()
	time.Sleep(wait)
	if conn.closed.Load() {
		t.Fatalf("connection %s was closed while a Pick lease was still active", conn.address)
	}
}

type blockingDialer struct {
	started chan struct{}
	once    sync.Once
}

func newBlockingDialer() *blockingDialer {
	return &blockingDialer{started: make(chan struct{})}
}

func (d *blockingDialer) Dial(ctx context.Context, _ rpcbalancer.Address) (rpcbalancer.Conn, error) {
	d.once.Do(func() { close(d.started) })
	<-ctx.Done()
	return nil, ctx.Err()
}

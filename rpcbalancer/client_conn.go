package rpcbalancer

import (
	"context"
	"errors"
	"sync"
	"sync/atomic"
	"time"
)

// PolicyKind selects the built-in load balancing policy.
type PolicyKind uint8

const (
	PolicyRoundRobin PolicyKind = iota
	PolicyPickFirst
)

// ClientOption configures a ClientConn.
type ClientOption func(*clientOptions)

type clientOptions struct {
	policy PolicyKind
	config Config
}

// WithRoundRobin selects the round_robin policy (default).
func WithRoundRobin() ClientOption {
	return func(options *clientOptions) {
		options.policy = PolicyRoundRobin
	}
}

// WithPickFirst selects the pick_first policy.
func WithPickFirst() ClientOption {
	return func(options *clientOptions) {
		options.policy = PolicyPickFirst
	}
}

// WithClientDialer sets the transport dialer.
func WithClientDialer(dialer Dialer) ClientOption {
	return func(options *clientOptions) {
		options.config.Dialer = dialer
	}
}

// WithClientHappyEyeballsDelay sets PickFirst stagger delay.
func WithClientHappyEyeballsDelay(delay time.Duration) ClientOption {
	return func(options *clientOptions) {
		options.config.HappyEyeballsDelay = delay
	}
}

// WithClientGracefulShutdownTimeout sets removed-address drain deadline.
func WithClientGracefulShutdownTimeout(timeout time.Duration) ClientOption {
	return func(options *clientOptions) {
		options.config.GracefulShutdownTimeout = timeout
	}
}

// WithClientDialTimeout sets dial attempt timeout.
func WithClientDialTimeout(timeout time.Duration) ClientOption {
	return func(options *clientOptions) {
		options.config.DialTimeout = timeout
	}
}

// WithClientBackoff sets reconnect backoff bounds.
func WithClientBackoff(initial, maximum time.Duration) ClientOption {
	return func(options *clientOptions) {
		options.config.InitialBackoff = initial
		options.config.MaxBackoff = maximum
	}
}

// ClientConn is the importable RPC client load-balancing entry point.
type ClientConn struct {
	balancer  Balancer
	hub       *Broadcast
	picker    atomic.Pointer[pickerHolder]
	closed    atomic.Bool
	closeOnce sync.Once
}

type pickerHolder struct {
	picker Picker
}

// NewClientConn creates a client with the default RoundRobin policy unless
// WithPickFirst is supplied.
func NewClientConn(addresses []Address, options ...ClientOption) (*ClientConn, error) {
	normalized, err := normalizeAddresses(addresses)
	if err != nil {
		return nil, err
	}

	optionsState := clientOptions{
		policy: PolicyRoundRobin,
		config: DefaultConfig(),
	}
	for _, option := range options {
		option(&optionsState)
	}
	optionsState.config = optionsState.config.withDefaults()

	client := &ClientConn{hub: NewBroadcast()}

	var balancer Balancer
	switch optionsState.policy {
	case PolicyPickFirst:
		balancer = NewPickFirstWithConfig(normalized, optionsState.config)
	default:
		balancer = NewRoundRobinWithConfig(normalized, optionsState.config)
	}

	client.balancer = balancer
	client.picker.Store(&pickerHolder{picker: balancer.Picker()})
	balancer.SetPickerSink(client.publish)
	return client, nil
}

// NewClientConnWithBalancer wraps a custom Balancer implementation.
func NewClientConnWithBalancer(balancer Balancer) *ClientConn {
	client := &ClientConn{hub: NewBroadcast()}
	client.balancer = balancer
	client.picker.Store(&pickerHolder{picker: balancer.Picker()})
	balancer.SetPickerSink(client.publish)
	return client
}

// State returns the current aggregated channel state.
func (c *ClientConn) State() State {
	return c.currentPicker().State()
}

// Picker returns the current immutable Picker snapshot.
func (c *ClientConn) Picker() Picker {
	return c.currentPicker()
}

// ReadyAddresses returns the address set in the current Picker snapshot.
func (c *ClientConn) ReadyAddresses() []Address {
	type readyAddressPicker interface {
		ReadyAddresses() []Address
	}
	picker := c.currentPicker()
	if readyPicker, ok := picker.(readyAddressPicker); ok {
		return readyPicker.ReadyAddresses()
	}
	return nil
}

// UpdateAddresses hot-updates the backend address list. Live common
// Subchannels and their connections are retained.
func (c *ClientConn) UpdateAddresses(addresses []Address) error {
	if c.closed.Load() {
		return ErrClientClosed
	}
	return c.balancer.UpdateAddresses(addresses)
}

// Pick selects a ready Subchannel lease.
//
// In the default fail-fast mode, TRANSIENT_FAILURE returns immediately.
// CONNECTING/IDLE wait for the next atomic Picker push, matching the
// gRPC-style picker update loop. With WithWaitForReady, TRANSIENT_FAILURE
// also waits until a READY Picker or context cancellation.
func (c *ClientConn) Pick(ctx context.Context, options ...PickOption) (*PickResult, error) {
	if ctx == nil {
		ctx = context.Background()
	}
	resolved := resolvePickOptions(options)

	for {
		if c.closed.Load() {
			return nil, ErrClientClosed
		}
		if err := ctx.Err(); err != nil {
			return nil, err
		}

		picker := c.currentPicker()
		result, err := picker.Pick(resolved)
		if err == nil {
			return result, nil
		}
		if resolved.FailFast {
			return nil, err
		}

		var pickError *PickError
		if errors.As(err, &pickError) &&
			pickError.State == StateTransientFailure &&
			!resolved.WaitForReady {
			return nil, err
		}

		wake, unsubscribe := c.hub.Subscribe()
		latest := c.currentPicker()
		if latest != picker {
			unsubscribe()
			continue
		}

		select {
		case <-ctx.Done():
			unsubscribe()
			return nil, ctx.Err()
		case <-wake:
			unsubscribe()
		}
	}
}

// PickFailFast performs exactly one non-blocking snapshot selection and returns
// an error for any non-READY aggregate state.
func (c *ClientConn) PickFailFast(ctx context.Context) (*PickResult, error) {
	if ctx != nil {
		if err := ctx.Err(); err != nil {
			return nil, err
		}
	}
	if c.closed.Load() {
		return nil, ErrClientClosed
	}
	return c.currentPicker().Pick(PickOptions{})
}

// Close closes the balancer and all Subchannels.
func (c *ClientConn) Close() error {
	var closeErr error
	c.closeOnce.Do(func() {
		c.closed.Store(true)
		closeErr = c.balancer.Close()
		c.publish(&staticPicker{state: StateShutdown, cause: ErrClientClosed})
	})
	return closeErr
}

func (c *ClientConn) currentPicker() Picker {
	holder := c.picker.Load()
	if holder == nil || holder.picker == nil {
		return &staticPicker{state: StateIdle, cause: ErrNoReadySubchannel}
	}
	return holder.picker
}

func (c *ClientConn) publish(picker Picker) {
	c.picker.Store(&pickerHolder{picker: picker})
	c.hub.Notify()
}

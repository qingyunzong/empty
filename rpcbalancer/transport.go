package rpcbalancer

import (
	"context"
	"time"
)

// Conn is the transport connection owned by a Subchannel.
type Conn interface {
	// Done is closed when the transport connection terminates.
	Done() <-chan struct{}
	// Close closes the transport connection. It must be safe to call once or
	// repeatedly from the Subchannel lifecycle code.
	Close() error
}

// HealthStream is one server health-check watch stream.
type HealthStream interface {
	// Recv blocks until the next health status, stream end, or error.
	Recv() (HealthState, error)
	// Close terminates the watch stream.
	Close() error
}

// HealthWatcher is optionally implemented by a Conn to start a Health Check
// Watch after the transport reaches READY.
type HealthWatcher interface {
	WatchHealth(ctx context.Context) (HealthStream, error)
}

// Dialer creates transport connections for backend addresses.
type Dialer interface {
	Dial(ctx context.Context, address Address) (Conn, error)
}

// DialFunc adapts a function to Dialer.
type DialFunc func(ctx context.Context, address Address) (Conn, error)

// Dial implements Dialer.
func (f DialFunc) Dial(ctx context.Context, address Address) (Conn, error) {
	return f(ctx, address)
}

// Config contains timing and lifecycle settings shared by policies.
type Config struct {
	Dialer Dialer

	// HappyEyeballsDelay is the staggered delay before PickFirst tries the
	// next address.
	HappyEyeballsDelay time.Duration

	// GracefulShutdownTimeout is the maximum time a removed Subchannel keeps
	// an active connection for in-flight leases. A positive timeout forces
	// closure after it elapses.
	GracefulShutdownTimeout time.Duration

	// DialTimeout limits one dial attempt. Zero means no per-attempt timeout.
	DialTimeout time.Duration

	// InitialBackoff and MaxBackoff control retry after dial/transport failure.
	InitialBackoff time.Duration
	MaxBackoff     time.Duration
}

// Option configures a policy or client.
type Option func(*Config)

// WithDialer sets the transport dialer.
func WithDialer(dialer Dialer) Option {
	return func(config *Config) {
		config.Dialer = dialer
	}
}

// WithHappyEyeballsDelay sets the staggered PickFirst attempt delay.
func WithHappyEyeballsDelay(delay time.Duration) Option {
	return func(config *Config) {
		config.HappyEyeballsDelay = delay
	}
}

// WithGracefulShutdownTimeout sets the drain deadline for removed addresses.
func WithGracefulShutdownTimeout(timeout time.Duration) Option {
	return func(config *Config) {
		config.GracefulShutdownTimeout = timeout
	}
}

// WithDialTimeout sets one dial attempt timeout.
func WithDialTimeout(timeout time.Duration) Option {
	return func(config *Config) {
		config.DialTimeout = timeout
	}
}

// WithBackoff sets initial and maximum reconnect backoff.
func WithBackoff(initial, maximum time.Duration) Option {
	return func(config *Config) {
		config.InitialBackoff = initial
		config.MaxBackoff = maximum
	}
}

// WithConfig copies an already resolved configuration.
func WithConfig(config Config) Option {
	return func(target *Config) {
		*target = config.withDefaults()
	}
}

// DefaultConfig returns production-oriented timing defaults.
func DefaultConfig() Config {
	return Config{
		HappyEyeballsDelay:      100 * time.Millisecond,
		GracefulShutdownTimeout: 30 * time.Second,
		DialTimeout:             5 * time.Second,
		InitialBackoff:          100 * time.Millisecond,
		MaxBackoff:              5 * time.Second,
	}
}

func (c Config) withDefaults() Config {
	if c.Dialer == nil {
		c.Dialer = DialFunc(func(context.Context, Address) (Conn, error) {
			return nil, ErrNoDialer
		})
	}
	if c.HappyEyeballsDelay <= 0 {
		c.HappyEyeballsDelay = 100 * time.Millisecond
	}
	if c.GracefulShutdownTimeout <= 0 {
		c.GracefulShutdownTimeout = 30 * time.Second
	}
	if c.DialTimeout < 0 {
		c.DialTimeout = 5 * time.Second
	}
	if c.InitialBackoff <= 0 {
		c.InitialBackoff = 100 * time.Millisecond
	}
	if c.MaxBackoff <= 0 || c.MaxBackoff < c.InitialBackoff {
		c.MaxBackoff = c.InitialBackoff
	}
	return c
}

func applyOptions(base Config, options ...Option) Config {
	for _, option := range options {
		option(&base)
	}
	return base.withDefaults()
}

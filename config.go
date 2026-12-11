package delayidx

import "time"

// SyncMode selects how aggressively the WAL is flushed to stable storage.
type SyncMode uint8

const (
	// SyncOS leaves flushing to the operating system. Records survive a
	// process crash or SIGKILL because they are already in the page cache.
	SyncOS SyncMode = iota
	// SyncAlways performs an msync after every mutation. This survives
	// power loss but is substantially slower.
	SyncAlways
	// SyncInterval performs an msync from a background goroutine.
	SyncInterval
)

// Config controls index behavior. The zero value is not used directly; call
// DefaultConfig and modify fields, or pass Options to Open.
type Config struct {
	// Tick is the timing-wheel resolution. Defaults to one millisecond.
	Tick time.Duration
	// Sync selects the WAL durability policy.
	Sync SyncMode
	// SyncInterval is used when Sync is SyncInterval. Defaults to 250ms.
	SyncInterval time.Duration
	// WALInitialSize is the initial mmap size of a WAL file.
	WALInitialSize int64
	// WALMaxSize is the largest a WAL grows before it is compacted.
	WALMaxSize int64
	// MaxRecordSize bounds one WAL record, including key and payload.
	MaxRecordSize int
	// RebuildThreshold is the clock jump, in ticks, above which Advance
	// rebuilds the wheel instead of walking every elapsed slot.
	RebuildThreshold int64
	// Now supplies the wall clock. It is mainly useful in tests.
	Now func() time.Time
	// DisableLock permits opening the same directory from multiple
	// processes. It is false by default.
	DisableLock bool
}

// DefaultConfig returns production defaults.
func DefaultConfig() Config {
	return Config{
		Tick:             time.Millisecond,
		Sync:             SyncOS,
		SyncInterval:     250 * time.Millisecond,
		WALInitialSize:   64 << 20,
		WALMaxSize:       1 << 30,
		MaxRecordSize:    16 << 20,
		RebuildThreshold: 1 << 16,
		Now:              time.Now,
	}
}

// Option customizes Open.
type Option func(*Config)

func WithTick(d time.Duration) Option {
	return func(c *Config) { c.Tick = d }
}

func WithSyncMode(m SyncMode) Option {
	return func(c *Config) { c.Sync = m }
}

func WithSyncInterval(d time.Duration) Option {
	return func(c *Config) { c.Sync = SyncInterval; c.SyncInterval = d }
}

func WithWALSize(initial, max int64) Option {
	return func(c *Config) {
		c.WALInitialSize = initial
		c.WALMaxSize = max
	}
}

func WithMaxRecordSize(n int) Option {
	return func(c *Config) { c.MaxRecordSize = n }
}

func WithClock(now func() time.Time) Option {
	return func(c *Config) { c.Now = now }
}

func WithoutLock() Option {
	return func(c *Config) { c.DisableLock = true }
}

func (c *Config) normalize() {
	if c.Tick <= 0 {
		c.Tick = time.Millisecond
	}
	if c.SyncInterval <= 0 {
		c.SyncInterval = 250 * time.Millisecond
	}
	if c.WALInitialSize < walHeaderSize {
		c.WALInitialSize = 64 << 20
	}
	if c.WALMaxSize < c.WALInitialSize {
		c.WALMaxSize = c.WALInitialSize
	}
	if c.MaxRecordSize < 1024 {
		c.MaxRecordSize = 16 << 20
	}
	if int64(c.MaxRecordSize) > c.WALMaxSize {
		c.MaxRecordSize = int(c.WALMaxSize)
	}
	if c.RebuildThreshold < 1 {
		c.RebuildThreshold = 1 << 16
	}
	if c.Now == nil {
		c.Now = time.Now
	}
}

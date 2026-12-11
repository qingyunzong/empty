package dedup

import (
	"errors"
	"fmt"
	"io/fs"
	"runtime"
	"time"
)

// AckMode controls when a mutating operation is acknowledged.
type AckMode uint8

const (
	// AckDurable waits until the record is written and fsynced. It is the
	// default and the only mode that survives an actual power failure.
	AckDurable AckMode = iota
	// AckWritten waits until the record has reached the operating system
	// page cache. It survives a process kill, but a power failure can lose
	// the last records.
	AckWritten
	// AckBuffered returns as soon as the record is placed in the group
	// commit buffer. This mode is intended for measurements and workloads
	// that can reconstruct uncommitted events from another source.
	AckBuffered
)

func (m AckMode) String() string {
	switch m {
	case AckDurable:
		return "durable"
	case AckWritten:
		return "written"
	case AckBuffered:
		return "buffered"
	default:
		return fmt.Sprintf("AckMode(%d)", uint8(m))
	}
}

// Options configures a Ledger.
type Options struct {
	// Shards is the number of independent map/heap shards. It is rounded up
	// to a power of two. A larger value reduces lock contention.
	Shards int

	// InitialCapacity is the initial total map capacity. It is divided
	// across shards.
	InitialCapacity int

	// SweepInterval controls background expiration sweeping and automatic
	// compaction checks. Values <= 0 disable the background worker; Sweep and
	// Compact can still be called explicitly.
	SweepInterval time.Duration

	// MaxLogBytes requests automatic compaction once the append-only WAL
	// reaches this size. Values <= 0 disable automatic compaction.
	MaxLogBytes int64

	// MaxPendingBytes bounds the group-commit buffer. Writers block when the
	// buffer is full, providing backpressure instead of unbounded memory use.
	MaxPendingBytes int

	// MaxRecordBytes bounds one decoded WAL record. It also bounds the size
	// of a key accepted by the ledger.
	MaxRecordBytes uint32

	// Ack selects the acknowledgement point.
	Ack AckMode

	// Clock is used for time.Now-equivalent calls. It must be safe for
	// concurrent use. Nil means time.Now.
	Clock func() time.Time

	// FileMode and DirMode are used for newly created files and directories.
	FileMode fs.FileMode
	DirMode  fs.FileMode
}

// DefaultOptions returns production-oriented defaults.
func DefaultOptions() Options {
	shards := 64
	if runtime.GOMAXPROCS(0) < 8 {
		shards = 32
	}
	return Options{
		Shards:          shards,
		InitialCapacity: 1 << 16,
		SweepInterval:   time.Second,
		MaxLogBytes:     1 << 30,
		MaxPendingBytes: 64 << 20,
		MaxRecordBytes:  16 << 20,
		Ack:             AckDurable,
		Clock:           time.Now,
		FileMode:        0o600,
		DirMode:         0o700,
	}
}

// Option mutates Options during Open.
type Option func(*Options) error

// WithShards sets the number of index shards.
func WithShards(n int) Option {
	return func(o *Options) error {
		if n <= 0 {
			return errors.New("dedup: shards must be positive")
		}
		o.Shards = n
		return nil
	}
}

// WithInitialCapacity sets the initial total map capacity.
func WithInitialCapacity(n int) Option {
	return func(o *Options) error {
		if n < 0 {
			return errors.New("dedup: initial capacity must not be negative")
		}
		o.InitialCapacity = n
		return nil
	}
}

// WithSweepInterval configures background expiration maintenance.
func WithSweepInterval(d time.Duration) Option {
	return func(o *Options) error {
		o.SweepInterval = d
		return nil
	}
}

// WithMaxLogBytes configures automatic WAL compaction.
func WithMaxLogBytes(n int64) Option {
	return func(o *Options) error {
		if n < 0 {
			return errors.New("dedup: max log bytes must not be negative")
		}
		o.MaxLogBytes = n
		return nil
	}
}

// WithMaxPendingBytes bounds uncommitted WAL data.
func WithMaxPendingBytes(n int) Option {
	return func(o *Options) error {
		if n <= 0 {
			return errors.New("dedup: max pending bytes must be positive")
		}
		o.MaxPendingBytes = n
		return nil
	}
}

// WithAck selects the acknowledgement point.
func WithAck(m AckMode) Option {
	return func(o *Options) error {
		if m > AckBuffered {
			return fmt.Errorf("dedup: invalid ack mode %d", m)
		}
		o.Ack = m
		return nil
	}
}

// WithClock supplies a deterministic clock, primarily for tests.
func WithClock(now func() time.Time) Option {
	return func(o *Options) error {
		if now == nil {
			return errors.New("dedup: clock must not be nil")
		}
		o.Clock = now
		return nil
	}
}

// WithFileMode sets permissions for newly created files.
func WithFileMode(mode fs.FileMode) Option {
	return func(o *Options) error {
		o.FileMode = mode
		return nil
	}
}

func validateOptions(o *Options) error {
	if o.Shards <= 0 {
		return errors.New("dedup: options.Shards must be positive")
	}
	if o.MaxPendingBytes <= 0 {
		return errors.New("dedup: options.MaxPendingBytes must be positive")
	}
	if o.MaxRecordBytes < 32 {
		return errors.New("dedup: options.MaxRecordBytes is too small")
	}
	if o.MaxRecordBytes > 1<<30 {
		return errors.New("dedup: options.MaxRecordBytes is too large")
	}
	if o.Ack > AckBuffered {
		return fmt.Errorf("dedup: invalid ack mode %d", o.Ack)
	}
	if o.Clock == nil {
		o.Clock = time.Now
	}
	if o.FileMode == 0 {
		o.FileMode = 0o600
	}
	if o.DirMode == 0 {
		o.DirMode = 0o700
	}
	return nil
}

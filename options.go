package taskstate

import "time"

// Durability selects when a mutating call may return.
type Durability uint8

const (
	// DurabilityStrict returns only after the record has been written and the
	// file data has been flushed with fdatasync. This is the default and is
	// safe against process crashes and sudden power loss.
	DurabilityStrict Durability = iota

	// DurabilityProcess returns after the record has reached the operating
	// system. It survives a process kill but not necessarily a power loss.
	DurabilityProcess

	// DurabilityNone returns without waiting for the WAL writer. It is intended
	// for benchmarks and tests of the state machine, not for durable use.
	DurabilityNone
)

// Aliases for callers that prefer the Sync* spelling.
const (
	SyncAlways  = DurabilityStrict
	SyncProcess = DurabilityProcess
	SyncNone    = DurabilityNone
)

// Options configures a Store. The zero value uses strict durability, a real
// clock, 1 MiB batches and a 64 MiB maximum record.
type Options struct {
	Durability     Durability
	Clock          func() time.Time
	MaxBatchBytes  int
	MaxRecordBytes int
}

// Option mutates Options.
type Option func(*Options)

func defaultOptions() Options {
	return Options{
		Durability:     DurabilityStrict,
		Clock:          time.Now,
		MaxBatchBytes:  1 << 20,
		MaxRecordBytes: 64 << 20,
	}
}

func normalizeOptions(o Options) (Options, error) {
	d := defaultOptions()
	if o.Clock != nil {
		d.Clock = o.Clock
	}
	if o.MaxBatchBytes != 0 {
		if o.MaxBatchBytes < 0 {
			return Options{}, ErrInvalid
		}
		d.MaxBatchBytes = o.MaxBatchBytes
	}
	if o.MaxRecordBytes != 0 {
		if o.MaxRecordBytes < 0 || o.MaxRecordBytes > replayMaxRecordBytes {
			return Options{}, ErrInvalid
		}
		d.MaxRecordBytes = o.MaxRecordBytes
	}
	if o.Durability > DurabilityNone {
		return Options{}, ErrInvalid
	}
	d.Durability = o.Durability
	return d, nil
}

// WithDurability selects the acknowledgement barrier.
func WithDurability(d Durability) Option {
	return func(o *Options) { o.Durability = d }
}

// WithClock injects a clock. It is useful for deterministic lease tests.
func WithClock(clock func() time.Time) Option {
	return func(o *Options) {
		if clock != nil {
			o.Clock = clock
		}
	}
}

// WithMaxBatchBytes changes the group-commit target size.
func WithMaxBatchBytes(n int) Option {
	return func(o *Options) { o.MaxBatchBytes = n }
}

// WithMaxRecordBytes changes the maximum accepted WAL record size.
func WithMaxRecordBytes(n int) Option {
	return func(o *Options) { o.MaxRecordBytes = n }
}

func applyOptions(opts []Option) Options {
	o := defaultOptions()
	for _, fn := range opts {
		if fn != nil {
			fn(&o)
		}
	}
	return o
}

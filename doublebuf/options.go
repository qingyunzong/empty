package doublebuf

import (
	"errors"
	"time"
)

// Options configures a Store. Zero-valued fields are replaced with defaults
// in Open.
type Options struct {
	// BufferBytes is the approximate payload byte threshold at which the
	// active buffer is sealed and swapped.
	BufferBytes int64

	// BufferRecords is the record-count threshold at which the active
	// buffer is sealed.
	BufferRecords int

	// HighWatermark caps the total payload bytes held in the active buffer
	// and in the sealed persistence queue.
	HighWatermark int64

	// LowWatermark is the drain threshold: once blocked at the high watermark,
	// producers stay blocked until buffered payload falls below this level,
	// preventing watermark oscillation. Default 70% of high.
	LowWatermark int64

	// SegmentBytes rotates the WAL segment once it grows past this size.
	SegmentBytes int64

	// FlushInterval bounds how long low-traffic writes stay in the active
	// buffer before a timer-driven seal.
	FlushInterval time.Duration

	// RetryBase is the initial backoff for a failed flush attempt.
	RetryBase time.Duration

	// RetryMax caps the exponential backoff for flush retries.
	RetryMax time.Duration

	// FS abstracts the filesystem, primarily to allow fault-injecting test
	// implementations. Defaults to an OS-backed filesystem.
	FS FS
}

func (o *Options) applyDefaults() error {
	if o.BufferBytes <= 0 {
		o.BufferBytes = 4 << 20
	}
	if o.BufferRecords <= 0 {
		o.BufferRecords = 4096
	}
	if o.HighWatermark <= 0 {
		o.HighWatermark = 64 << 20
	}
	if o.LowWatermark <= 0 {
		o.LowWatermark = o.HighWatermark * 7 / 10
	}
	if o.SegmentBytes <= 0 {
		o.SegmentBytes = 64 << 20
	}
	if o.FlushInterval <= 0 {
		o.FlushInterval = 50 * time.Millisecond
	}
	if o.RetryBase <= 0 {
		o.RetryBase = 10 * time.Millisecond
	}
	if o.RetryMax <= 0 {
		o.RetryMax = time.Second
	}
	if o.LowWatermark >= o.HighWatermark {
		return errors.New("doublebuf: LowWatermark must be below HighWatermark")
	}
	if o.BufferBytes > o.HighWatermark {
		return errors.New("doublebuf: BufferBytes must not exceed HighWatermark")
	}
	if o.RetryMax < o.RetryBase {
		return errors.New("doublebuf: RetryMax must not be below RetryBase")
	}
	return nil
}

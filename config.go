package segmentpool

import (
	"errors"
	"fmt"
	"time"
)

const (
	// HeaderSize is the number of bytes reserved for the segment epoch header.
	// Records always start at this offset and on a page boundary.
	HeaderSize int64 = 4096

	// FrameOverhead is the number of bytes each record adds to its payload.
	FrameOverhead int64 = 16

	// DefaultSegmentSize is the default total on-disk size of a segment,
	// including HeaderSize.
	DefaultSegmentSize int64 = 64 << 20

	// MinSegmentSize is the smallest segment size accepted by Open. It leaves
	// room for at least a few thousand payload bytes.
	MinSegmentSize int64 = HeaderSize + 4096
)

// Config controls a Pool.
type Config struct {
	// Dir is the root directory. It must be non-empty. The directory is
	// created if necessary.
	Dir string

	// SegmentSize is the total size of every segment file, including the
	// 4 KiB header. Values <= 0 use DefaultSegmentSize.
	SegmentSize int64

	// PoolTarget is the number of ready spare files the background warmer
	// attempts to maintain. Zero disables background warming; rollover then
	// falls back to synchronous preparation unless RequirePrewarmed is set.
	PoolTarget int

	// SpareWait bounds how long a rollover waits for the background warmer
	// before preparing a spare synchronously. Values <= 0 use two seconds.
	// It is ignored when RequirePrewarmed is true.
	SpareWait time.Duration

	// RequirePrewarmed makes a rollover fail with ErrNoSpare instead of
	// preparing a file synchronously after SpareWait. This preserves the
	// zero-glitch property at the cost of availability when the pool is
	// exhausted.
	RequirePrewarmed bool

	// SyncOnAppend fsyncs the active segment after every successful append.
	// It is false by default because it turns each append into a durability
	// barrier.
	SyncOnAppend bool

	// SyncDirsOnRollover fsyncs both directories before Rollover returns.
	// When false (the default), directory fsyncs are coalesced on a
	// background worker. Either way the atomic rename is visible immediately
	// to readers in the same running process; the background sync protects
	// the rename against a later power loss.
	SyncDirsOnRollover bool

	// RefillInterval is the maximum idle delay of the background warmer.
	// Values <= 0 use 20ms.
	RefillInterval time.Duration
}

func (c Config) normalized() (Config, error) {
	if c.Dir == "" {
		return c, errors.New("segmentpool: Config.Dir is required")
	}
	if c.SegmentSize <= 0 {
		c.SegmentSize = DefaultSegmentSize
	}
	if c.SegmentSize < MinSegmentSize {
		return c, fmt.Errorf("segmentpool: SegmentSize %d is smaller than minimum %d", c.SegmentSize, MinSegmentSize)
	}
	if c.PoolTarget < 0 {
		return c, errors.New("segmentpool: PoolTarget must not be negative")
	}
	if c.SpareWait <= 0 {
		c.SpareWait = 2 * time.Second
	}
	if c.RefillInterval <= 0 {
		c.RefillInterval = 20 * time.Millisecond
	}
	return c, nil
}

func (c Config) dataCapacity() int64 {
	return c.SegmentSize - HeaderSize
}

func (c Config) maxPayload() int64 {
	return c.dataCapacity() - FrameOverhead
}

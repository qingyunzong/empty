package pfc

import (
	"errors"
	"fmt"
	"time"
)

// BufferAction describes a control action required after a buffer operation.
type BufferAction uint8

const (
	// BufferNoAction means the occupancy changed without crossing a watermark.
	BufferNoAction BufferAction = iota
	// BufferXOFF means the occupancy crossed the XOFF watermark and the
	// upstream transmitter must be paused.
	BufferXOFF
	// BufferXON means the occupancy fell to or below the XON watermark and
	// the upstream transmitter must be resumed with PauseTime=0.
	BufferXON
)

// BufferConfig describes one traffic class ingress queue and its headroom.
//
// DepthBytes is the nominal queue depth. HeadroomBytes is additional space
// reserved to absorb frames already in flight after an XOFF has been sent.
// The hard admission limit is therefore DepthBytes+HeadroomBytes. XOFFBytes
// must be at or below DepthBytes, and XONBytes must be below XOFFBytes.
//
// RefreshInterval controls how often an active XOFF is repeated before the
// receiver's pause timer can expire. A zero value asks the port to derive
// half of the PauseQuanta duration from the link rate.
type BufferConfig struct {
	DepthBytes      int
	XOFFBytes       int
	XONBytes        int
	HeadroomBytes   int
	PauseQuanta     uint16
	RefreshInterval time.Duration
}

// Validate checks the watermark ordering and capacity arithmetic.
func (c BufferConfig) Validate() error {
	if c.DepthBytes <= 0 {
		return errors.New("pfc: buffer depth must be positive")
	}
	if c.XOFFBytes <= 0 {
		return errors.New("pfc: XOFF watermark must be positive")
	}
	if c.XONBytes < 0 {
		return errors.New("pfc: XON watermark must not be negative")
	}
	if c.XONBytes >= c.XOFFBytes {
		return fmt.Errorf("pfc: XON watermark %d must be below XOFF watermark %d", c.XONBytes, c.XOFFBytes)
	}
	if c.XOFFBytes > c.DepthBytes {
		return fmt.Errorf("pfc: XOFF watermark %d exceeds nominal depth %d", c.XOFFBytes, c.DepthBytes)
	}
	if c.HeadroomBytes < 0 {
		return errors.New("pfc: headroom must not be negative")
	}
	if c.PauseQuanta == 0 {
		return errors.New("pfc: XOFF pause quanta must be positive")
	}
	if c.RefreshInterval < 0 {
		return errors.New("pfc: refresh interval must not be negative")
	}
	return nil
}

// Buffer is a single traffic class ingress buffer with independent XOFF/XON
// watermarks and a dedicated headroom region.
type Buffer struct {
	cfg      BufferConfig
	occupied int
	xoff     bool
	drops    uint64
	peak     int
}

// NewBuffer constructs a validated buffer.
func NewBuffer(cfg BufferConfig) (*Buffer, error) {
	if err := cfg.Validate(); err != nil {
		return nil, err
	}
	return &Buffer{cfg: cfg}, nil
}

// Config returns the buffer configuration.
func (b *Buffer) Config() BufferConfig { return b.cfg }

// Occupancy returns the number of bytes currently admitted to the buffer.
func (b *Buffer) Occupancy() int { return b.occupied }

// Capacity returns DepthBytes+HeadroomBytes.
func (b *Buffer) Capacity() int { return b.cfg.DepthBytes + b.cfg.HeadroomBytes }

// HeadroomUsed returns the number of bytes currently occupying the dedicated
// headroom region beyond DepthBytes, capped at HeadroomBytes.
func (b *Buffer) HeadroomUsed() int {
	used := b.occupied - b.cfg.DepthBytes
	if used < 0 {
		return 0
	}
	if used > b.cfg.HeadroomBytes {
		return b.cfg.HeadroomBytes
	}
	return used
}

// XOFFActive reports whether the XOFF state is currently asserted.
func (b *Buffer) XOFFActive() bool { return b.xoff }

// Drops returns the number of bytes rejected because the hard admission limit
// was exceeded.
func (b *Buffer) Drops() uint64 { return b.drops }

// Peak returns the highest occupancy ever observed.
func (b *Buffer) Peak() int { return b.peak }

// Enqueue admits n bytes and reports a required control action. The second
// result is false when the frame was dropped.
func (b *Buffer) Enqueue(n int) (BufferAction, bool) {
	if n <= 0 {
		return BufferNoAction, true
	}
	if b.occupied+n > b.Capacity() {
		b.drops += uint64(n)
		return BufferNoAction, false
	}
	b.occupied += n
	if b.occupied > b.peak {
		b.peak = b.occupied
	}
	if !b.xoff && b.occupied >= b.cfg.XOFFBytes {
		b.xoff = true
		return BufferXOFF, true
	}
	return BufferNoAction, true
}

// Dequeue removes n bytes and reports a required control action.
func (b *Buffer) Dequeue(n int) BufferAction {
	if n <= 0 {
		return BufferNoAction
	}
	b.occupied -= n
	if b.occupied < 0 {
		b.occupied = 0
	}
	if b.xoff && b.occupied <= b.cfg.XONBytes {
		b.xoff = false
		return BufferXON
	}
	return BufferNoAction
}

// Reset clears the buffer state and statistics. It is mainly useful in tests.
func (b *Buffer) Reset() {
	b.occupied = 0
	b.xoff = false
	b.drops = 0
	b.peak = 0
}

// DefaultBufferConfig returns a conventional 3:1:1 buffer layout for a
// nominal depth: XOFF at 75%, XON at 25%, and headroom equal to 25% of the
// nominal depth. The pause quanta are the maximum representable value.
func DefaultBufferConfig(depthBytes int) BufferConfig {
	if depthBytes < 4 {
		depthBytes = 4
	}
	return BufferConfig{
		DepthBytes:    depthBytes,
		XOFFBytes:     depthBytes * 3 / 4,
		XONBytes:      depthBytes / 4,
		HeadroomBytes: depthBytes / 4,
		PauseQuanta:   65535,
	}
}

// UniformBufferConfig returns the same buffer configuration for all eight
// traffic classes.
func UniformBufferConfig(depthBytes int) [PFCClassCount]BufferConfig {
	cfg := DefaultBufferConfig(depthBytes)
	var out [PFCClassCount]BufferConfig
	for i := range out {
		out[i] = cfg
	}
	return out
}

package framecodec

import (
	"fmt"
	"io"
	"sync"
)

const streamInitialCapacity = 2048

var _ io.Writer = (*StreamDecoder)(nil)

// StreamDecoder accumulates one packet at a time. Packet boundaries are
// explicit because a raw Frame Relay byte stream has no self-describing frame
// delimiter. Methods are serialized and safe for concurrent calls, though a
// single logical stream should still have one producer.
type StreamDecoder struct {
	mu    sync.Mutex
	limit int
	buf   []byte
}

// NewStreamDecoder returns a decoder with the 8 MiB packet limit.
func NewStreamDecoder() *StreamDecoder {
	return &StreamDecoder{limit: MaxPacketSize}
}

// NewStreamDecoderWithLimit returns a decoder with a smaller packet limit.
func NewStreamDecoderWithLimit(limit int) (*StreamDecoder, error) {
	if limit < 1 || limit > MaxPacketSize {
		return nil, fmt.Errorf("%w: got %d", ErrInvalidLimit, limit)
	}
	return &StreamDecoder{limit: limit}, nil
}

// Write appends captured packet bytes. It copies the input, so callers may
// reuse p immediately after Write returns.
func (d *StreamDecoder) Write(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}

	d.mu.Lock()
	defer d.mu.Unlock()

	if len(p) > d.limit-len(d.buf) {
		return 0, fmt.Errorf("%w: buffered=%d incoming=%d limit=%d", ErrPacketTooLarge, len(d.buf), len(p), d.limit)
	}
	if d.buf == nil {
		capacity := d.limit
		if capacity > streamInitialCapacity {
			capacity = streamInitialCapacity
		}
		d.buf = make([]byte, 0, capacity)
	}
	d.buf = append(d.buf, p...)
	return len(p), nil
}

// Feed is equivalent to Write and returns only the error.
func (d *StreamDecoder) Feed(p []byte) error {
	_, err := d.Write(p)
	return err
}

// FinishFrameRelay consumes the accumulated bytes and decodes a Frame Relay
// frame. The packet is detached from the stream buffer, so its slices remain
// valid after future Write calls.
func (d *StreamDecoder) FinishFrameRelay() (FrameRelayFrame, error) {
	d.mu.Lock()
	packet := d.take()
	d.mu.Unlock()
	return DecodeFrameRelay(packet)
}

// FinishAAL5 consumes the accumulated bytes and decodes an AAL5 CPCS-PDU.
func (d *StreamDecoder) FinishAAL5() (AAL5PDU, error) {
	return d.FinishAAL5WithOptions(AAL5Options{})
}

// FinishAAL5WithOptions consumes the accumulated bytes and decodes an AAL5
// CPCS-PDU with explicit validation options.
func (d *StreamDecoder) FinishAAL5WithOptions(options AAL5Options) (AAL5PDU, error) {
	d.mu.Lock()
	packet := d.take()
	d.mu.Unlock()
	return DecodeAAL5WithOptions(packet, options)
}

// Len returns the number of buffered bytes.
func (d *StreamDecoder) Len() int {
	d.mu.Lock()
	defer d.mu.Unlock()
	return len(d.buf)
}

// Reset discards all buffered bytes. Previously finished packet slices remain
// valid because each finished packet is detached from the current buffer.
func (d *StreamDecoder) Reset() {
	d.mu.Lock()
	d.buf = nil
	d.mu.Unlock()
}

func (d *StreamDecoder) take() []byte {
	packet := d.buf
	d.buf = nil
	return packet
}

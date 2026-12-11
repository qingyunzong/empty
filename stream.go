package cyphal

import (
	"fmt"
	"sync"
)

// StreamDecoder incrementally parses the canonical byte-stream frame format
// used by AppendFrame and ReadFrame. It retains at most one frame of data and
// therefore produces identical frame sequences for whole, fragmented, and
// one-byte-at-a-time feeds.
type StreamDecoder struct {
	mu           sync.Mutex
	maxFrameData int
	buf          [StreamHeaderSize + MaxFrameData]byte
	n            int
	need         int
	canID        uint32
}

// NewStreamDecoder creates a decoder. With no argument the maximum CAN FD
// frame size (64 data bytes including the tail byte) is used.
func NewStreamDecoder(maxFrameData ...int) (*StreamDecoder, error) {
	if len(maxFrameData) > 1 {
		return nil, fmt.Errorf("%w: at most one maximum frame size is accepted", ErrInvalidOptions)
	}
	limit := MaxFrameData
	if len(maxFrameData) == 1 {
		limit = maxFrameData[0]
	}
	if limit < 2 || limit > MaxFrameData {
		return nil, fmt.Errorf("%w: frame limit must be in [2, %d]", ErrInvalidOptions, MaxFrameData)
	}
	return &StreamDecoder{maxFrameData: limit}, nil
}

// Reset discards any partial frame.
func (d *StreamDecoder) Reset() {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.resetLocked()
}

func (d *StreamDecoder) resetLocked() {
	d.n = 0
	d.need = 0
	d.canID = 0
}

// Finish reports whether the stream ended in the middle of a frame.
func (d *StreamDecoder) Finish() error {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.n != 0 {
		return ErrStreamTruncated
	}
	return nil
}

// FeedFunc parses every complete frame in p and invokes emit synchronously.
// Frame.Data aliases the decoder's internal buffer and is valid only during the
// callback. emit may return an error to stop processing.
//
// FeedFunc itself never allocates; a partial frame is retained for the next
// call.
func (d *StreamDecoder) FeedFunc(p []byte, emit func(Frame) error) error {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.feedFuncLocked(p, emit)
}

func (d *StreamDecoder) feedFuncLocked(p []byte, emit func(Frame) error) error {
	if emit == nil {
		return fmt.Errorf("%w: nil frame sink", ErrInvalidOptions)
	}
	for len(p) > 0 {
		if d.n < StreamHeaderSize {
			n := len(p)
			if n > StreamHeaderSize-d.n {
				n = StreamHeaderSize - d.n
			}
			copy(d.buf[d.n:], p[:n])
			d.n += n
			p = p[n:]
			if d.n < StreamHeaderSize {
				continue
			}

			canID := uint32(d.buf[0]) |
				uint32(d.buf[1])<<8 |
				uint32(d.buf[2])<<16 |
				uint32(d.buf[3])<<24
			if canID > MaxCANID {
				d.resetLocked()
				return fmt.Errorf("%w: CAN ID %#x", ErrInvalidCANID, canID)
			}
			dlc := int(d.buf[4])
			if dlc < 1 || dlc > d.maxFrameData {
				d.resetLocked()
				return fmt.Errorf("%w: DLC %d", ErrStreamInvalid, dlc)
			}
			d.canID = canID
			d.need = StreamHeaderSize + dlc
		}

		if d.n < d.need {
			n := len(p)
			if n > d.need-d.n {
				n = d.need - d.n
			}
			copy(d.buf[d.n:], p[:n])
			d.n += n
			p = p[n:]
		}
		if d.n == d.need {
			frame := Frame{
				CANID: d.canID,
				Data:  d.buf[StreamHeaderSize:d.need],
			}
			d.n = 0
			d.need = 0
			d.canID = 0
			if err := emit(frame); err != nil {
				return err
			}
		}
	}
	return nil
}

// Feed parses all complete frames and returns copies of their data.
func (d *StreamDecoder) Feed(p []byte) ([]Frame, error) {
	d.mu.Lock()
	defer d.mu.Unlock()
	var frames []Frame
	err := d.feedFuncLocked(p, func(f Frame) error {
		data := append([]byte(nil), f.Data...)
		frames = append(frames, Frame{CANID: f.CANID, Data: data})
		return nil
	})
	return frames, err
}

// FeedAll is an alias for Feed.
func (d *StreamDecoder) FeedAll(p []byte) ([]Frame, error) {
	return d.Feed(p)
}

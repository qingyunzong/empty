package adsb

import (
	"errors"
	"io"
	"sync"
)

// Result is one frame extracted from a StreamDecoder feed.
type Result struct {
	// Frame is the parsed frame. It is non-nil for a complete 7/14-byte frame,
	// including CRC-invalid frames.
	Frame *Frame
	// Err is nil for a validated frame; otherwise it describes the failure.
	Err error
	// Start is the frame's byte offset in the logical concatenated stream.
	Start int64
}

// StreamDecoder incrementally parses concatenated Mode-S frames.
//
// A decoder keeps at most one incomplete prefix (fewer than 14 bytes), so its
// resident state is bounded independently of capture size. Methods are safe
// for concurrent use; concurrent Feed calls are serialized and their output
// order follows call order.
type StreamDecoder struct {
	mu        sync.Mutex
	pending   [MaxFrameBytes]byte
	pendingN  int
	streamOff int64
}

// NewStreamDecoder creates an empty streaming decoder.
func NewStreamDecoder() *StreamDecoder {
	return &StreamDecoder{}
}

// Decoder is a concise alias for StreamDecoder.
type Decoder = StreamDecoder

// NewDecoder creates an empty streaming decoder.
func NewDecoder() *Decoder {
	return NewStreamDecoder()
}

// Buffered returns the number of bytes held for an incomplete frame.
func (d *StreamDecoder) Buffered() int {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.pendingN
}

// Offset returns the logical stream offset of the next unconsumed byte.
func (d *StreamDecoder) Offset() int64 {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.streamOff + int64(d.pendingN)
}

// Reset discards all buffered prefix and stream offset state.
func (d *StreamDecoder) Reset() {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.pendingN = 0
	d.streamOff = 0
	for index := range d.pending {
		d.pending[index] = 0
	}
}

// Feed consumes one arbitrary chunk and returns every complete frame found.
// The same logical byte sequence produces the same Results whether it is fed
// as one block, random slices or one byte at a time. Call Finish after EOF to
// obtain a truncated-prefix error, if any.
func (d *StreamDecoder) Feed(chunk []byte) []Result {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.feedLocked(chunk)
}

// FeedByte feeds exactly one byte and returns the completed result, if any.
func (d *StreamDecoder) FeedByte(value byte) (Result, bool) {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.feedByteLocked(value)
}

func (d *StreamDecoder) feedByteLocked(value byte) (Result, bool) {
	if d.pendingN == 0 {
		d.pending[0] = value
		d.pendingN = 1
	} else {
		d.pending[d.pendingN] = value
		d.pendingN++
	}

	df := d.pending[0] >> 3
	expected := FrameBytesForDF(df)
	if d.pendingN < expected {
		return Result{}, false
	}

	data := d.pending[:expected]
	frame, err := decodeAtOffset(data, d.streamOff)
	result := Result{Frame: frame, Err: err, Start: d.streamOff}
	d.streamOff += int64(expected)
	d.pendingN = 0
	return result, true
}

// Finish reports and clears a final incomplete prefix. It returns at most one
// Result with Err wrapping ErrTruncated.
func (d *StreamDecoder) Finish() []Result {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.pendingN == 0 {
		return nil
	}
	prefix := d.pending[:d.pendingN]
	df := prefix[0] >> 3
	expected := FrameBytesForDF(df)
	result := Result{
		Start: d.streamOff,
		Err: &Error{
			Kind:          ErrTruncated,
			DF:            df,
			ExpectedBytes: expected,
			ActualBytes:   d.pendingN,
			Offset:        d.streamOff,
		},
	}
	d.pendingN = 0
	d.streamOff += int64(len(prefix))
	return []Result{result}
}

func (d *StreamDecoder) feedLocked(chunk []byte) []Result {
	results := make([]Result, 0)
	remaining := chunk

	if d.pendingN > 0 {
		df := d.pending[0] >> 3
		expected := FrameBytesForDF(df)
		needed := expected - d.pendingN
		take := len(remaining)
		if take > needed {
			take = needed
		}
		copy(d.pending[d.pendingN:], remaining[:take])
		d.pendingN += take
		remaining = remaining[take:]

		if d.pendingN < expected {
			return results
		}

		data := d.pending[:expected]
		frame, err := decodeAtOffset(data, d.streamOff)
		results = append(results, Result{Frame: frame, Err: err, Start: d.streamOff})
		d.streamOff += int64(expected)
		d.pendingN = 0
	}

	for index := 0; index < len(remaining); {
		df := remaining[index] >> 3
		expected := FrameBytesForDF(df)
		if len(remaining)-index < expected {
			copy(d.pending[:], remaining[index:])
			d.pendingN = len(remaining) - index
			break
		}

		data := remaining[index : index+expected]
		frame, err := decodeAtOffset(data, d.streamOff)
		results = append(results, Result{Frame: frame, Err: err, Start: d.streamOff})
		index += expected
		d.streamOff += int64(expected)
	}

	return results
}

func decodeAtOffset(data []byte, offset int64) (*Frame, error) {
	frame, err := DecodeFrame(data)
	if err != nil {
		var frameError *Error
		if errors.As(err, &frameError) {
			frameError.Offset = offset
		}
	}
	return frame, err
}

// DecodeStream reads r until EOF and returns all frames that pass CRC and
// length validation. CRC-invalid and truncated input cause an error after any
// earlier valid frames are returned.
func DecodeStream(r io.Reader) ([]*Frame, error) {
	decoder := NewStreamDecoder()
	buffer := make([]byte, 4096)
	frames := make([]*Frame, 0)

	for {
		n, readErr := r.Read(buffer)
		for _, result := range decoder.Feed(buffer[:n]) {
			if result.Err != nil {
				return frames, result.Err
			}
			frames = append(frames, result.Frame)
		}
		if readErr == io.EOF {
			for _, result := range decoder.Finish() {
				return frames, result.Err
			}
			return frames, nil
		}
		if readErr != nil {
			return frames, readErr
		}
	}
}

// DecodeBytes is a convenience for decoding one contiguous concatenated stream.
// It returns validated frames and stops at the first malformed frame.
func DecodeBytes(data []byte) ([]*Frame, error) {
	decoder := NewStreamDecoder()
	results := decoder.Feed(data)
	frames := make([]*Frame, 0, len(results))
	for _, result := range results {
		if result.Err != nil {
			return frames, result.Err
		}
		frames = append(frames, result.Frame)
	}
	if tail := decoder.Finish(); len(tail) > 0 {
		return frames, tail[0].Err
	}
	return frames, nil
}

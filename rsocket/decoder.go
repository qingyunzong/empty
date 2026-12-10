package rsocket

import (
	"errors"
	"fmt"
	"io"
	"sync"
)

// Decoder is a stateful TCP-length-prefixed RSocket byte-stream decoder. One
// Decoder should be used by one connection's read goroutine. It is safe for
// concurrent use only because its methods serialize access; a connection still
// normally feeds it from a single reader.
type Decoder struct {
	mu  sync.Mutex
	cfg Config

	inputOffset int64
	carry       []byte
	carryOffset int64
	finished    bool
	failed      *ProtocolError
}

// NewDecoder creates a streaming decoder with normalized configuration.
func NewDecoder(cfg Config) *Decoder {
	return &Decoder{cfg: cfg.normalize()}
}

// Config returns the normalized configuration.
func (d *Decoder) Config() Config {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.cfg
}

// MemoryBytes returns the number of input bytes currently retained for a
// partial TCP frame.
func (d *Decoder) MemoryBytes() int {
	d.mu.Lock()
	defer d.mu.Unlock()
	return len(d.carry)
}

// Err returns the fatal protocol error, if decoding has failed.
func (d *Decoder) Err() error {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.failed == nil {
		return nil
	}
	return d.failed
}

// Reset clears all stream state and error state. It is mainly useful for tests
// and for reusing a decoder after an explicit connection reset.
func (d *Decoder) Reset() {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.inputOffset = 0
	d.carry = nil
	d.carryOffset = 0
	d.finished = false
	d.failed = nil
}

// Feed consumes one arbitrary chunk of the continuous TCP byte stream and
// returns all complete RSocket frames in that chunk. Chunk boundaries do not
// affect frame contents or rejection offsets.
func (d *Decoder) Feed(chunk []byte) ([]*Frame, error) {
	d.mu.Lock()
	defer d.mu.Unlock()

	if d.failed != nil {
		return nil, d.failed
	}
	if d.finished {
		return nil, ErrDecoderFailed
	}
	if len(chunk) == 0 {
		return nil, nil
	}

	baseOffset := d.inputOffset
	d.inputOffset += int64(len(chunk))

	var frames []*Frame
	consumed := 0
	if len(d.carry) > 0 {
		used, carriedFrames, err := d.resolveCarryLocked(chunk, baseOffset)
		frames = append(frames, carriedFrames...)
		if err != nil {
			d.failLocked(err)
			return frames, d.failed
		}
		consumed = used
		if len(d.carry) > 0 {
			return frames, nil
		}
	}

	var err error
	frames, err = d.processChunkLocked(chunk[consumed:], baseOffset+int64(consumed), frames)
	if err != nil {
		d.failLocked(err)
		return frames, d.failed
	}
	return frames, nil
}

// Finish reports whether the byte stream ended with a complete frame. A
// partial frame produces a deterministic truncated-stream protocol error.
func (d *Decoder) Finish() error {
	d.mu.Lock()
	defer d.mu.Unlock()

	if d.failed != nil {
		return d.failed
	}
	if len(d.carry) > 0 {
		err := &ProtocolError{
			Offset: d.carryOffset,
			Reason: fmt.Errorf("%w: %d byte(s) retained for an incomplete frame",
				ErrTruncated, len(d.carry)),
		}
		d.failed = err
		return err
	}
	d.finished = true
	return nil
}

func (d *Decoder) failLocked(err error) {
	var protocolErr *ProtocolError
	if errors.As(err, &protocolErr) {
		d.failed = protocolErr
		return
	}
	d.failed = &ProtocolError{Offset: -1, Reason: err}
}

func newProtocolError(offset int64, reason error) *ProtocolError {
	return &ProtocolError{Offset: offset, Reason: reason}
}

// resolveCarryLocked completes a frame started in an earlier Feed call using
// bytes from the current chunk. It returns how many current-chunk bytes were
// consumed.
func (d *Decoder) resolveCarryLocked(chunk []byte, baseOffset int64) (int, []*Frame, error) {
	carry := d.carry
	carryStart := d.carryOffset
	consumed := 0

	if len(carry) < LengthPrefixSize {
		needed := LengthPrefixSize - len(carry)
		if len(chunk) < needed {
			carry = append(carry, chunk...)
			d.carry = carry
			return len(chunk), nil, nil
		}
		carry = append(carry, chunk[:needed]...)
		consumed += needed
	}

	length := int(readUint24(carry[:LengthPrefixSize]))
	if length < MinFrameLength {
		return consumed, nil, newProtocolError(carryStart, fmt.Errorf(
			"%w: 24-bit length %d is smaller than the %d-byte RSocket header",
			ErrInvalidFrameLength, length, HeaderSize))
	}
	if length > d.cfg.MaxFrameLength {
		return consumed, nil, newProtocolError(carryStart, fmt.Errorf(
			"%w: declared length %d exceeds decoder limit %d",
			ErrFrameTooLarge, length, d.cfg.MaxFrameLength))
	}

	totalLength := LengthPrefixSize + length
	if len(carry) < totalLength {
		needed := totalLength - len(carry)
		remaining := chunk[consumed:]
		if len(remaining) < needed {
			carry = append(carry, remaining...)
			consumed += len(remaining)
			d.carry = carry
			d.carryOffset = carryStart
			return consumed, nil, nil
		}
		carry = append(carry, remaining[:needed]...)
		consumed += needed
	}

	frame, err := DecodeFrame(carry[LengthPrefixSize:totalLength])
	if err != nil {
		return consumed, nil, newProtocolError(carryStart, err)
	}

	d.carry = nil
	d.carryOffset = 0
	return consumed, []*Frame{frame}, nil
}

func (d *Decoder) processChunkLocked(chunk []byte, baseOffset int64, frames []*Frame) ([]*Frame, error) {
	pos := 0

	for pos < len(chunk) {
		if len(chunk)-pos < LengthPrefixSize {
			d.carry = cloneBytes(chunk[pos:])
			d.carryOffset = baseOffset + int64(pos)
			return frames, nil
		}

		frameStart := baseOffset + int64(pos)
		length := int(readUint24(chunk[pos : pos+LengthPrefixSize]))
		if length < MinFrameLength {
			return frames, newProtocolError(frameStart, fmt.Errorf(
				"%w: 24-bit length %d is smaller than the %d-byte RSocket header",
				ErrInvalidFrameLength, length, HeaderSize))
		}
		if length > d.cfg.MaxFrameLength {
			return frames, newProtocolError(frameStart, fmt.Errorf(
				"%w: declared length %d exceeds decoder limit %d",
				ErrFrameTooLarge, length, d.cfg.MaxFrameLength))
		}

		totalLength := LengthPrefixSize + length
		if pos+totalLength > len(chunk) {
			d.carry = cloneBytes(chunk[pos:])
			d.carryOffset = frameStart
			return frames, nil
		}

		frame, err := DecodeFrame(chunk[pos+LengthPrefixSize : pos+totalLength])
		if err != nil {
			return frames, newProtocolError(frameStart, err)
		}
		frames = append(frames, frame)
		pos += totalLength
	}

	return frames, nil
}

// ReadFrame reads one TCP length-prefixed frame from r and decodes it. It is a
// convenience for simple blocking transports; high-throughput proxies should
// use Decoder.Feed with reused read buffers.
func ReadFrame(r io.Reader) (*Frame, error) {
	var prefix [LengthPrefixSize]byte
	if _, err := io.ReadFull(r, prefix[:]); err != nil {
		return nil, err
	}
	length := int(readUint24(prefix[:]))
	if length < MinFrameLength {
		return nil, fmt.Errorf("%w: length %d", ErrInvalidFrameLength, length)
	}
	if length > MaxWireFrameLength {
		return nil, fmt.Errorf("%w: length %d", ErrFrameTooLarge, length)
	}
	raw := make([]byte, length)
	if _, err := io.ReadFull(r, raw); err != nil {
		return nil, fmt.Errorf("%w: %v", ErrTruncated, err)
	}
	return DecodeFrame(raw)
}

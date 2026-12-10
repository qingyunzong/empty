package sctp

import (
	"encoding/binary"
	"io"
	"sync"
)

const (
	// framePrefixLength is the big-endian uint32 length prefix used by the
	// framed stream codec.
	framePrefixLength = 4

	// defaultMaxFrameSize bounds a single framed packet so a corrupt or
	// malicious length prefix cannot drive unbounded buffering.
	defaultMaxFrameSize = 1 << 20 // 1 MiB, well above common SCTP PMTUs
)

// FrameDecoder recovers length-prefixed SCTP packets from an arbitrary byte
// stream. Write accepts any fragment boundaries (one byte at a time, whole
// packets or mixed splits) and the sequence returned by Next/Read is always
// identical to the sequence fed to the encoder.
//
// FrameDecoder is safe for concurrent use: a single mutex serializes writes
// and reads.
type FrameDecoder struct {
	mu       *sync.Cond
	buffer   []byte
	maxSize  int
	closed   bool
	fatalErr error
}

// FrameOption configures a FrameDecoder.
type FrameOption func(*FrameDecoder)

// WithMaxFrameSize sets the maximum accepted framed packet size in bytes
// (including the four-byte prefix). A zero or negative value restores the
// 1 MiB default.
func WithMaxFrameSize(maxSize int) FrameOption {
	return func(d *FrameDecoder) {
		if maxSize > 0 {
			d.maxSize = maxSize
		}
	}
}

// NewFrameDecoder constructs a framed-stream decoder.
func NewFrameDecoder(opts ...FrameOption) *FrameDecoder {
	d := &FrameDecoder{
		maxSize: defaultMaxFrameSize,
	}
	d.mu = sync.NewCond(&sync.Mutex{})
	for _, opt := range opts {
		opt(d)
	}
	return d
}

func (d *FrameDecoder) lock()   { d.mu.L.Lock() }
func (d *FrameDecoder) unlock() { d.mu.L.Unlock() }

// Write appends stream fragments. It implements io.Writer: the returned count
// always equals len(p) unless a panic is recovered. Once a fatal framing error
// is detected (oversized or undersized frame) the decoder is poisoned and
// subsequent writes return the same error.
func (d *FrameDecoder) Write(p []byte) (n int, err error) {
	defer recoverError(&err)
	d.lock()
	defer d.unlock()

	if d.fatalErr != nil {
		return len(p), d.fatalErr
	}
	if d.closed {
		return len(p), ErrDecoderClosed
	}
	d.buffer = append(d.buffer, p...)
	// Wake any blocked Read regardless of whether a full frame arrived: the
	// reader re-checks the condition under the lock.
	defer d.mu.Broadcast()

	// Validate every fully available prefix eagerly so an adversarial length
	// field fails fast instead of waiting for the frame to arrive.
	probe := d.buffer
	for len(probe) >= framePrefixLength {
		frameLen := int(binary.BigEndian.Uint32(probe))
		if frameLen < CommonHeaderLength {
			d.fatalErr = ErrInvalidFrame
			return len(p), d.fatalErr
		}
		if frameLen > d.maxSize {
			d.fatalErr = ErrFrameTooLarge
			return len(p), d.fatalErr
		}
		if len(probe) < framePrefixLength+frameLen {
			break
		}
		probe = probe[framePrefixLength+frameLen:]
	}
	return len(p), nil
}

// Next returns one complete SCTP packet without blocking. It returns
// ErrNoPacket when no complete frame is buffered and ErrDecoderClosed once the
// decoder is closed and every buffered packet has been drained.
func (d *FrameDecoder) Next() (packet []byte, err error) {
	defer recoverError(&err)
	d.lock()
	defer d.unlock()

	if len(d.buffer) < framePrefixLength {
		if d.closed {
			return nil, ErrDecoderClosed
		}
		return nil, ErrNoPacket
	}
	frameLen := int(binary.BigEndian.Uint32(d.buffer))
	if frameLen < CommonHeaderLength || frameLen > d.maxSize {
		// Defensive: Write should have poisoned the decoder already.
		d.fatalErr = ErrInvalidFrame
		return nil, d.fatalErr
	}
	if len(d.buffer) < framePrefixLength+frameLen {
		if d.closed {
			return nil, ErrDecoderClosed
		}
		return nil, ErrNoPacket
	}

	packet = make([]byte, frameLen)
	copy(packet, d.buffer[framePrefixLength:framePrefixLength+frameLen])
	d.buffer = append(d.buffer[:0], d.buffer[framePrefixLength+frameLen:]...)
	return packet, nil
}

// Read implements io.Reader in packet-oriented mode: each successful call
// returns exactly one complete packet. It blocks until a packet is available,
// the decoder closes or an internal panic is recovered.
func (d *FrameDecoder) Read(p []byte) (n int, err error) {
	defer recoverError(&err)
	d.lock()
	defer d.unlock()
	for {
		if len(d.buffer) >= framePrefixLength {
			frameLen := int(binary.BigEndian.Uint32(d.buffer))
			if frameLen >= CommonHeaderLength && frameLen <= d.maxSize &&
				len(d.buffer) >= framePrefixLength+frameLen {
				if len(p) < frameLen {
					return 0, ErrShortBuffer
				}
				copy(p, d.buffer[framePrefixLength:framePrefixLength+frameLen])
				d.buffer = append(d.buffer[:0], d.buffer[framePrefixLength+frameLen:]...)
				return frameLen, nil
			}
			if frameLen < CommonHeaderLength || frameLen > d.maxSize {
				d.fatalErr = ErrInvalidFrame
				return 0, d.fatalErr
			}
		}
		if d.closed {
			return 0, ErrDecoderClosed
		}
		d.mu.Wait()
	}
}

// Close marks the decoder closed. Buffered packets remain readable via
// Next/Read until drained; afterwards ErrDecoderClosed is returned.
func (d *FrameDecoder) Close() error {
	d.lock()
	d.closed = true
	d.unlock()
	d.mu.Broadcast()
	return nil
}

// Buffered reports the number of bytes currently held in the decoder.
func (d *FrameDecoder) Buffered() int {
	d.lock()
	n := len(d.buffer)
	d.unlock()
	return n
}

// FrameEncoder emits the length-prefixed stream consumed by FrameDecoder.
// A frame is fully materialized before the underlying writer is called, so a
// single frame never interleaves with itself. Goroutines sharing one encoder
// are serialized; goroutines sharing an external io.Writer must synchronize
// that writer themselves (or share one encoder instance).
type FrameEncoder struct {
	mu sync.Mutex
}

// NewFrameEncoder constructs a framed-stream encoder.
func NewFrameEncoder() *FrameEncoder { return &FrameEncoder{} }

// EncodeFrame is the stateless equivalent of FrameEncoder.Encode.
func EncodeFrame(packet []byte) (frame []byte, err error) {
	defer recoverError(&err)
	if len(packet) < CommonHeaderLength {
		return nil, ErrShortPacket
	}
	frame = make([]byte, framePrefixLength+len(packet))
	binary.BigEndian.PutUint32(frame, uint32(len(packet)))
	copy(frame[framePrefixLength:], packet)
	return frame, nil
}

// Encode returns the framed representation of one SCTP packet.
func (e *FrameEncoder) Encode(packet []byte) (frame []byte, err error) {
	return EncodeFrame(packet)
}

// Write frames packet and writes the complete frame to w in one call, so
// callers sharing this encoder never interleave frames.
func (e *FrameEncoder) Write(w io.Writer, packet []byte) (n int, err error) {
	defer recoverError(&err)
	e.mu.Lock()
	defer e.mu.Unlock()

	frame, err := e.Encode(packet)
	if err != nil {
		return 0, err
	}
	written, err := w.Write(frame)
	if err != nil {
		return written, err
	}
	if written != len(frame) {
		return written, ErrShortBuffer
	}
	return written, nil
}

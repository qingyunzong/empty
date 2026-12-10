package srtcodec

import (
	"encoding/binary"
	"fmt"
	"io"
)

// Decoder incrementally parses length-prefixed SRT frames from an underlying
// reader. A Decoder is not safe for concurrent use; give every channel its
// own decoder (the encoding entry points are stateless and concurrency
// safe).
type Decoder struct {
	r         io.Reader
	maxBuffer int

	buf      []byte
	consumed int   // Start of unconsumed data within buf.
	position int64 // Stream bytes already consumed (frame prefix offsets).

	packet Packet
	err    error
}

// Option configures a Decoder.
type Option func(*Decoder)

// WithMaxBuffer sets the strict upper bound on bytes retained by the
// decoder. The bound counts every buffered byte, including the four-byte
// length prefix of an in-flight frame; therefore the largest decodable
// packet is maxBuffer-4 bytes. Values smaller than LengthFieldSize+1 are
// rejected.
func WithMaxBuffer(maxBuffer int) Option {
	return func(d *Decoder) {
		d.maxBuffer = maxBuffer
	}
}

// NewDecoder builds a stream decoder over r with the given options.
func NewDecoder(r io.Reader, opts ...Option) (*Decoder, error) {
	if r == nil {
		return nil, ErrMalformed
	}
	d := &Decoder{r: r, maxBuffer: DefaultMaxBuffer}
	for _, opt := range opts {
		opt(d)
	}
	if d.maxBuffer < LengthFieldSize+1 {
		return nil, ErrBufferLimit
	}
	return d, nil
}

// MaxBuffer returns the configured buffer bound.
func (d *Decoder) MaxBuffer() int { return d.maxBuffer }

// Buffered returns the number of unconsumed bytes currently retained.
func (d *Decoder) Buffered() int { return len(d.buf) - d.consumed }

// Next reads the next complete frame and decodes it. It returns io.EOF
// only when the stream ends cleanly at a frame boundary; a stream ending
// mid-frame returns ErrTruncated (wrapped in *FrameError). Every other
// failure is permanent: later calls keep returning the same error.
//
// The packet's payload slices alias the decoder buffer and must be copied
// if they need to outlive the next Next call.
func (d *Decoder) Next() (*Packet, error) {
	if d.err != nil {
		return nil, fmt.Errorf("%w: %v", ErrBroken, d.err)
	}
	pkt, err := d.next()
	if err != nil {
		d.err = err
	}
	return pkt, err
}

func (d *Decoder) next() (*Packet, error) {
	if err := d.fill(LengthFieldSize); err != nil {
		return nil, d.ioEnd(err, -1)
	}
	frameStart := d.position
	frameLen := int(binary.BigEndian.Uint32(d.buf[d.consumed : d.consumed+LengthFieldSize]))
	if frameLen == 0 || frameLen > d.maxBuffer-LengthFieldSize {
		return nil, &FrameError{
			Op:   "decode",
			Err:  ErrBufferLimit,
			At:   frameStart,
			Size: frameLen,
		}
	}
	if err := d.fill(LengthFieldSize + frameLen); err != nil {
		return nil, d.ioEnd(err, frameLen)
	}

	frame := d.buf[d.consumed+LengthFieldSize : d.consumed+LengthFieldSize+frameLen]
	if err := parseInto(&d.packet, frame); err != nil {
		return nil, &FrameError{
			Op:   "decode",
			Err:  err,
			At:   frameStart,
			Size: frameLen,
		}
	}
	// The whole frame (prefix + packet) is consumed only after success so
	// the reported rejection offset stays independent of input chunking.
	d.consumed += LengthFieldSize + frameLen
	d.position += int64(LengthFieldSize) + int64(frameLen)
	d.compact()
	return &d.packet, nil
}

// fill makes sure at least n unconsumed bytes are buffered, growing the
// buffer without ever exceeding maxBuffer.
func (d *Decoder) fill(n int) error {
	if d.Buffered() >= n {
		return nil
	}
	d.compact()
	need := n - len(d.buf)
	if need <= 0 {
		return nil
	}
	target := len(d.buf) * 2
	if target < 64 {
		target = 64
	}
	if target < n {
		target = n
	}
	if target > d.maxBuffer {
		return ErrBufferLimit
	}
	if cap(d.buf) < target {
		grown := make([]byte, len(d.buf), target)
		copy(grown, d.buf)
		d.buf = grown
	}
	// Never read beyond the requested need: extra bytes sitting in the
	// buffer must not change how frame slices are formed.
	limit := cap(d.buf)
	if n < cap(d.buf)-len(d.buf) {
		limit = len(d.buf) + n
	}
	for len(d.buf) < n {
		m, err := d.r.Read(d.buf[len(d.buf):limit])
		if m > 0 {
			d.buf = d.buf[:len(d.buf)+m]
		}
		if err != nil {
			if err == io.EOF && len(d.buf) >= n {
				return nil
			}
			return err
		}
	}
	return nil
}

func (d *Decoder) compact() {
	if d.consumed == 0 {
		return
	}
	if d.consumed == len(d.buf) {
		d.buf = d.buf[:0]
		d.consumed = 0
		return
	}
	n := copy(d.buf, d.buf[d.consumed:])
	d.buf = d.buf[:n]
	d.consumed = 0
}

func (d *Decoder) ioEnd(err error, frameLen int) error {
	if err == io.EOF {
		if d.Buffered() == 0 && frameLen < 0 {
			return io.EOF
		}
		return &FrameError{
			Op:   "decode",
			Err:  ErrTruncated,
			At:   d.position,
			Size: frameLen,
		}
	}
	return err
}

// Feed is a convenience push-style entry point: it returns a decoder bound
// to the supplied bytes together with that decoder. It is meant for callers
// that already hold a contiguous byte buffer rather than an io.Reader.
func Feed(data []byte, opts ...Option) (*Decoder, error) {
	return NewDecoder(&byteReader{data: data}, opts...)
}

type byteReader struct {
	data []byte
}

func (r *byteReader) Read(p []byte) (int, error) {
	if len(r.data) == 0 {
		return 0, io.EOF
	}
	n := copy(p, r.data)
	r.data = r.data[n:]
	return n, nil
}

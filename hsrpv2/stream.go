package hsrpv2

import (
	"encoding/binary"
	"fmt"
	"io"
)

const (
	// DefaultMaxFrameSize is the default upper bound for a single
	// encapsulated packet, in bytes.
	DefaultMaxFrameSize = 2048
	// DefaultMaxBufferSize is the default upper bound for the bytes a
	// Decoder may buffer, in bytes (4 MiB).
	DefaultMaxBufferSize = 4 << 20
)

// Option configures a Decoder or Encoder.
type Option func(*config)

type config struct {
	maxFrame  int
	maxBuffer int
}

// WithMaxFrameSize sets the maximum accepted packet length in bytes
// (excluding the 2-octet stream length prefix). Frames declaring a larger
// length are rejected. n must be between MinPacketLen and maxPacketLen.
func WithMaxFrameSize(n int) Option {
	return func(c *config) { c.maxFrame = n }
}

// WithMaxBufferSize sets the maximum number of bytes a Decoder buffers
// for incomplete frames. Writes that would exceed the limit fail with
// ErrBufferFull. n must be at least the maximum frame size.
func WithMaxBufferSize(n int) Option {
	return func(c *config) { c.maxBuffer = n }
}

func resolveConfig(opts []Option) (config, error) {
	c := config{maxFrame: DefaultMaxFrameSize, maxBuffer: DefaultMaxBufferSize}
	for _, o := range opts {
		o(&c)
	}
	if c.maxFrame < MinPacketLen || c.maxFrame > maxPacketLen {
		return config{}, fmt.Errorf("hsrpv2: max frame size %d out of range [%d, %d]", c.maxFrame, MinPacketLen, maxPacketLen)
	}
	if c.maxBuffer < c.maxFrame {
		return config{}, fmt.Errorf("hsrpv2: max buffer size %d smaller than max frame size %d", c.maxBuffer, c.maxFrame)
	}
	return c, nil
}

// FrameError reports the rejection of a single stream frame. Offset is the
// absolute stream offset of the frame's length prefix; Length is the
// declared payload length in bytes.
type FrameError struct {
	Offset uint64
	Length int
	Err    error
}

func (e *FrameError) Error() string {
	return fmt.Sprintf("hsrpv2: frame at stream offset %d (length %d): %v", e.Offset, e.Length, e.Err)
}

func (e *FrameError) Unwrap() error { return e.Err }

// Decoder incrementally decodes a stream of length-prefixed HSRP v2
// advertisements. Bytes are supplied with Write in arbitrarily sized
// chunks; complete frames are retrieved with Next. The decoded frame
// sequence and the positions of rejected frames depend only on the byte
// stream, never on chunk boundaries.
//
// A Decoder buffers at most the configured maximum buffer size (default
// DefaultMaxBufferSize, 4 MiB); its memory use is strictly bounded by that
// limit. A Decoder is not safe for concurrent use.
type Decoder struct {
	maxFrame  int
	maxBuffer int

	buf    []byte // buffered stream bytes; valid data is buf[off:]
	off    int    // offset of the first unparsed byte in buf
	abs    uint64 // absolute stream offset of buf[off]
	failed error  // sticky fatal framing error
}

// NewDecoder returns a Decoder with the given options. Invalid option
// combinations are silently clamped to valid defaults; use NewDecoderE to
// surface them.
func NewDecoder(opts ...Option) *Decoder {
	d, _ := NewDecoderE(opts...)
	return d
}

// NewDecoderE is like NewDecoder but reports invalid option combinations.
func NewDecoderE(opts ...Option) (*Decoder, error) {
	c, err := resolveConfig(opts)
	if err != nil {
		return nil, err
	}
	return &Decoder{maxFrame: c.maxFrame, maxBuffer: c.maxBuffer}, nil
}

// Write appends stream bytes to the decoder. It returns ErrBufferFull
// without consuming anything if the buffered data would exceed the
// configured buffer limit; the caller must drain frames with Next and
// retry. After a fatal framing error, Write returns that error.
func (d *Decoder) Write(p []byte) (int, error) {
	if d.failed != nil {
		return 0, d.failed
	}
	buffered := len(d.buf) - d.off
	if buffered+len(p) > d.maxBuffer {
		return 0, ErrBufferFull
	}
	if len(d.buf)+len(p) > cap(d.buf) && d.off > 0 {
		// Reclaim space consumed from the front before growing.
		copy(d.buf, d.buf[d.off:])
		d.buf = d.buf[:buffered]
		d.off = 0
	}
	if len(d.buf)+len(p) > cap(d.buf) {
		newCap := 2 * cap(d.buf)
		if need := len(d.buf) + len(p); newCap < need {
			newCap = need
		}
		if newCap > d.maxBuffer {
			newCap = d.maxBuffer
		}
		nb := make([]byte, len(d.buf), newCap)
		copy(nb, d.buf)
		d.buf = nb
	}
	d.buf = append(d.buf, p...)
	return len(p), nil
}

// Next returns the next complete frame from the buffered stream.
//
// If more bytes are needed, Next returns (nil, nil). If the next frame is
// malformed, Next consumes it and returns a *FrameError describing the
// rejection; the decoder stays synchronized and subsequent calls continue
// with the following frame. If the frame's length prefix itself is invalid
// (smaller than MinPacketLen or larger than the configured maximum frame
// size), stream synchronization is impossible: the returned *FrameError
// wraps ErrFrameLength and becomes sticky, and all later Write and Next
// calls return the same error until Reset is called.
func (d *Decoder) Next() (*Frame, error) {
	if d.failed != nil {
		return nil, d.failed
	}
	data := d.buf[d.off:]
	if len(data) < lengthPrefixLen {
		return nil, nil
	}
	flen := int(binary.BigEndian.Uint16(data))
	if flen < MinPacketLen || flen > d.maxFrame {
		d.failed = &FrameError{Offset: d.abs, Length: flen, Err: ErrFrameLength}
		return nil, d.failed
	}
	if len(data) < lengthPrefixLen+flen {
		return nil, nil
	}
	f, err := Decode(data[lengthPrefixLen : lengthPrefixLen+flen])
	offset := d.abs
	d.advance(lengthPrefixLen + flen)
	if err != nil {
		return nil, &FrameError{Offset: offset, Length: flen, Err: err}
	}
	return f, nil
}

// advance consumes n bytes from the front of the buffer.
func (d *Decoder) advance(n int) {
	d.off += n
	d.abs += uint64(n)
	if d.off == len(d.buf) {
		d.off = 0
		d.buf = d.buf[:0]
	}
}

// Buffered returns the number of buffered, not yet decoded stream bytes.
func (d *Decoder) Buffered() int { return len(d.buf) - d.off }

// Offset returns the absolute stream offset of the next byte Next will
// examine, i.e. the total number of bytes consumed so far.
func (d *Decoder) Offset() uint64 { return d.abs }

// Failed reports whether the decoder is in the sticky failed state.
func (d *Decoder) Failed() bool { return d.failed != nil }

// Reset discards all buffered data and clears the sticky error while
// keeping the stream offset accounting.
func (d *Decoder) Reset() {
	d.off = 0
	d.buf = d.buf[:0]
	d.failed = nil
}

// AppendStream validates f and appends its stream encapsulation (length
// prefix plus packet) to dst, returning the extended slice.
func AppendStream(dst []byte, f *Frame) ([]byte, error) {
	pkt, err := Marshal(f)
	if err != nil {
		return nil, err
	}
	dst = binary.BigEndian.AppendUint16(dst, uint16(len(pkt)))
	return append(dst, pkt...), nil
}

// Encoder writes stream-encapsulated HSRP v2 advertisements to an
// io.Writer.
type Encoder struct {
	w        io.Writer
	maxFrame int
}

// NewEncoder returns an Encoder writing to w. Invalid option combinations
// are silently clamped to valid defaults; use NewEncoderE to surface them.
func NewEncoder(w io.Writer, opts ...Option) *Encoder {
	e, _ := NewEncoderE(w, opts...)
	return e
}

// NewEncoderE is like NewEncoder but reports invalid option combinations.
func NewEncoderE(w io.Writer, opts ...Option) (*Encoder, error) {
	c, err := resolveConfig(opts)
	if err != nil {
		return nil, err
	}
	return &Encoder{w: w, maxFrame: c.maxFrame}, nil
}

// Encode validates f and writes its stream encapsulation to the
// underlying writer.
func (e *Encoder) Encode(f *Frame) error {
	pkt, err := Marshal(f)
	if err != nil {
		return err
	}
	if len(pkt) > e.maxFrame {
		return fmt.Errorf("%w: %d bytes exceeds limit %d", ErrPacketTooLarge, len(pkt), e.maxFrame)
	}
	var prefix [lengthPrefixLen]byte
	binary.BigEndian.PutUint16(prefix[:], uint16(len(pkt)))
	if _, err := e.w.Write(prefix[:]); err != nil {
		return err
	}
	_, err = e.w.Write(pkt)
	return err
}

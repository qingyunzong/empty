package amqp

import (
	"bufio"
	"io"
)

// ProtocolHeader is the fixed 8-byte AMQP 1.0 protocol header
// "AMQP" NUL 1 0 0.
var ProtocolHeader = [8]byte{'A', 'M', 'Q', 'P', 0, 1, 0, 0}

// SASLProtocolHeader is the protocol header used on SASL-secured
// connections: "AMQP" NUL 1 0 0 1.
var SASLProtocolHeader = [8]byte{'A', 'M', 'Q', 'P', 0, 1, 0, 1}

const (
	frameHeaderSize = 8
	defaultMaxFrame = 16 * 1024 * 1024
)

// Frame types per spec section 2.3.
const (
	FrameTypeAMQP   byte = 0x00
	FrameTypeSASL   byte = 0x01
	FrameTypeHeader byte = 0x02
)

// Frame is one delimited AMQP frame. The Reader owns Body and the slice is
// only valid until the next ReadFrame call; copy it if retention is needed.
type Frame struct {
	Channel uint16
	Type    byte
	Body    []byte
}

// FrameReader reassembles length-prefixed AMQP frames from any io.Reader,
// including fragmented or one-byte-at-a-time streams.
type FrameReader struct {
	r         io.Reader
	maxFrame  int
	hdr       [frameHeaderSize]byte
	body      []byte
	headerErr error
}

// NewFrameReader wraps r. Frames larger than maxFrameSize are rejected; pass
// 0 to select the 16 MiB safety default.
func NewFrameReader(r io.Reader, maxFrameSize int) *FrameReader {
	if maxFrameSize <= 0 {
		maxFrameSize = defaultMaxFrame
	}
	return &FrameReader{
		r:        r,
		maxFrame: maxFrameSize,
		body:     make([]byte, 0, 1024),
	}
}

// ReadProtocolHeader consumes and validates the 8-byte AMQP protocol header.
// It must be called before ReadFrame on a freshly accepted connection.
func (f *FrameReader) ReadProtocolHeader() error {
	if f.headerErr != nil {
		return f.headerErr
	}
	var got [8]byte
	if _, err := io.ReadFull(f.r, got[:]); err != nil {
		f.headerErr = err
		return err
	}
	if got != ProtocolHeader && got != SASLProtocolHeader {
		f.headerErr = codecError("invalid AMQP protocol header % x", got)
		return f.headerErr
	}
	return nil
}

// ReadFrame blocks until one complete frame is available. The returned
// Frame's Body is reused on the next call.
func (f *FrameReader) ReadFrame() (*Frame, error) {
	if _, err := io.ReadFull(f.r, f.hdr[:]); err != nil {
		return nil, err
	}
	size := int(uint32(f.hdr[0])<<24 | uint32(f.hdr[1])<<16 | uint32(f.hdr[2])<<8 | uint32(f.hdr[3]))
	doff := int(f.hdr[4])
	frameType := f.hdr[5]
	channel := uint16(f.hdr[6])<<8 | uint16(f.hdr[7])

	if size < frameHeaderSize {
		return nil, codecError("frame size %d is smaller than the 8-byte header", size)
	}
	if doff < 2 {
		return nil, codecError("illegal DOFF %d: minimum is 2", doff)
	}
	if doff*4 > size {
		return nil, codecError("DOFF %d (%d bytes) exceeds frame size %d", doff, doff*4, size)
	}
	if size > f.maxFrame {
		return nil, codecError("frame size %d exceeds negotiated maximum %d", size, f.maxFrame)
	}
	if frameType > FrameTypeSASL {
		return nil, codecError("unknown frame type 0x%02x", frameType)
	}

	need := size - frameHeaderSize
	if cap(f.body) < need {
		// Bounded by maxFrame above; a hostile length cannot exhaust memory.
		f.body = make([]byte, need)
	} else {
		f.body = f.body[:need]
	}
	if _, err := io.ReadFull(f.r, f.body); err != nil {
		return nil, err
	}

	ext := doff*4 - frameHeaderSize
	// An extended header, when present, ends in a zero terminator byte.
	if ext > 0 {
		if ext > len(f.body) || f.body[ext-1] != 0 {
			return nil, codecError("extended header is not zero-terminated")
		}
	}
	return &Frame{
		Channel: channel,
		Type:    frameType,
		Body:    f.body[ext:],
	}, nil
}

// FrameWriter emits length-prefixed AMQP frames. It is safe for serial use
// by a single goroutine; concurrent writers must synchronize externally.
type FrameWriter struct {
	w        *bufio.Writer
	maxFrame int
}

// NewFrameWriter wraps w with the given maximum frame size (0 selects the
// safety default).
func NewFrameWriter(w io.Writer, maxFrameSize int) *FrameWriter {
	if maxFrameSize <= 0 {
		maxFrameSize = defaultMaxFrame
	}
	bw, ok := w.(*bufio.Writer)
	if !ok {
		bw = bufio.NewWriter(w)
	}
	return &FrameWriter{w: bw, maxFrame: maxFrameSize}
}

// WriteProtocolHeader emits the standard AMQP 1.0 protocol header.
func (f *FrameWriter) WriteProtocolHeader() error {
	_, err := f.w.Write(ProtocolHeader[:])
	return err
}

// WriteFrame writes one frame with DOFF 2 (no extended header). Body must be
// the encoded performative plus any payload.
func (f *FrameWriter) WriteFrame(frameType byte, channel uint16, body []byte) error {
	size := frameHeaderSize + len(body)
	if size > f.maxFrame {
		return codecError("frame of %d bytes exceeds maximum %d", size, f.maxFrame)
	}
	var hdr [frameHeaderSize]byte
	hdr[0] = byte(size >> 24)
	hdr[1] = byte(size >> 16)
	hdr[2] = byte(size >> 8)
	hdr[3] = byte(size)
	hdr[4] = 2
	hdr[5] = frameType
	hdr[6] = byte(channel >> 8)
	hdr[7] = byte(channel)
	if _, err := f.w.Write(hdr[:]); err != nil {
		return err
	}
	if _, err := f.w.Write(body); err != nil {
		return err
	}
	return f.w.Flush()
}

// WriteValueFrame encodes c as the frame body's leading performative and
// appends payload bytes (may be nil).
func (f *FrameWriter) WriteValueFrame(frameType byte, channel uint16, c any, payload []byte) error {
	body, err := MarshalValue(c)
	if err != nil {
		return err
	}
	if len(payload) > 0 {
		body = append(body, payload...)
	}
	return f.WriteFrame(frameType, channel, body)
}

// DecodeFrameValue decodes the leading performative of a frame body and
// reports how many bytes it occupied, leaving payload bytes to the caller.
func DecodeFrameValue(body []byte) (any, int, error) {
	return Decode(body)
}

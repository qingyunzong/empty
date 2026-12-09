package streamcodec

import (
	"encoding/binary"
	"fmt"
	"io"
)

// Kind identifies the payload format of a stream frame.
type Kind byte

const (
	// KindDisplayID frames carry a DisplayID 2.0 binary structure.
	KindDisplayID Kind = 0x01
	// KindSPD frames carry a JEDEC DDR5 SPD binary configuration frame.
	KindSPD Kind = 0x02
)

const (
	headerSize = 3 // kind byte + 2-byte little-endian payload length
	// MaxPayload is the largest frame payload the stream format can express.
	MaxPayload = 1<<16 - 1
)

// Frame is one decoded stream frame. Exactly one of DisplayID or SPD is
// non-nil, selected by Kind.
type Frame struct {
	Kind      Kind
	DisplayID *DisplayID
	SPD       *SPD
}

// Marshal serializes the frame including its stream header.
func (f Frame) Marshal() ([]byte, error) {
	return AppendFrame(nil, f)
}

// AppendFrame appends the serialized frame (header + payload) to dst.
func AppendFrame(dst []byte, f Frame) ([]byte, error) {
	var payload []byte
	var err error
	switch f.Kind {
	case KindDisplayID:
		if f.DisplayID == nil {
			return nil, fmt.Errorf("streamcodec: DisplayID frame with nil payload")
		}
		payload, err = f.DisplayID.Marshal()
	case KindSPD:
		if f.SPD == nil {
			return nil, fmt.Errorf("streamcodec: SPD frame with nil payload")
		}
		payload = f.SPD.Bytes()
	default:
		return nil, fmt.Errorf("%w: 0x%02x", ErrUnknownKind, byte(f.Kind))
	}
	if err != nil {
		return nil, err
	}
	if len(payload) > MaxPayload {
		return nil, fmt.Errorf("%w: %d bytes", ErrFrameTooLarge, len(payload))
	}
	var hdr [headerSize]byte
	hdr[0] = byte(f.Kind)
	binary.LittleEndian.PutUint16(hdr[1:], uint16(len(payload)))
	dst = append(dst, hdr[:]...)
	return append(dst, payload...), nil
}

// Encode writes one frame to w.
func Encode(w io.Writer, f Frame) error {
	b, err := f.Marshal()
	if err != nil {
		return err
	}
	_, err = w.Write(b)
	return err
}

// Decoder incrementally decodes a stream of frames. Bytes may be supplied
// in arbitrarily small pieces (down to a single byte at a time); the decoded
// frame sequence is identical regardless of how the input is split.
//
// A Decoder is stateful and must not be used concurrently from multiple
// goroutines; the package-level parse and marshal functions are stateless
// and safe for concurrent use.
type Decoder struct {
	buf []byte
	off int
	max int
}

// NewDecoder returns a Decoder with the default maximum payload size.
func NewDecoder() *Decoder { return &Decoder{max: MaxPayload} }

// SetMaxPayload limits the accepted frame payload size. Frames declaring a
// larger payload are rejected with ErrFrameTooLarge.
func (d *Decoder) SetMaxPayload(n int) { d.max = n }

// Write appends bytes to the decoder's internal buffer.
func (d *Decoder) Write(p []byte) {
	// Reclaim consumed space lazily so steady-state decode stays O(1)
	// per frame instead of memmoving the backlog on every frame.
	if d.off > 0 && (d.off == len(d.buf) || d.off >= 4096 && d.off*2 >= len(d.buf)) {
		d.buf = append(d.buf[:0], d.buf[d.off:]...)
		d.off = 0
	}
	d.buf = append(d.buf, p...)
}

// Buffered returns the number of undecoded bytes currently buffered.
func (d *Decoder) Buffered() int { return len(d.buf) - d.off }

// Next decodes and removes the next frame from the buffer. It returns
// ErrNeedMoreData if the buffer does not yet hold a complete frame. If a
// complete frame fails validation, the frame is consumed and the error is
// returned, allowing the caller to continue with subsequent frames.
func (d *Decoder) Next() (*Frame, error) {
	if len(d.buf)-d.off < headerSize {
		return nil, ErrNeedMoreData
	}
	length := int(binary.LittleEndian.Uint16(d.buf[d.off+1 : d.off+headerSize]))
	if length > d.max {
		return nil, fmt.Errorf("%w: %d > %d", ErrFrameTooLarge, length, d.max)
	}
	if len(d.buf)-d.off < headerSize+length {
		return nil, ErrNeedMoreData
	}
	payload := d.buf[d.off+headerSize : d.off+headerSize+length]
	kind := Kind(d.buf[d.off])

	f := &Frame{Kind: kind}
	var err error
	switch kind {
	case KindDisplayID:
		f.DisplayID, err = ParseDisplayID(payload)
	case KindSPD:
		f.SPD, err = ParseSPD(payload)
	default:
		err = fmt.Errorf("%w: 0x%02x", ErrUnknownKind, byte(kind))
	}
	// Consume the frame only after parsing: parse functions copy what they
	// keep, so advancing the offset earlier would clobber payload.
	d.off += headerSize + length
	if d.off == len(d.buf) {
		d.buf = d.buf[:0]
		d.off = 0
	}
	if err != nil {
		return nil, err
	}
	return f, nil
}

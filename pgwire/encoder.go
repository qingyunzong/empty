package pgwire

import "encoding/binary"

// Encoder builds PostgreSQL v3 frames with bounded single-frame capacity.
// The zero value is ready with DefaultMaxFrameSize.
type Encoder struct {
	// MaxFrameSize bounds tag+length+payload. Zero means DefaultMaxFrameSize.
	MaxFrameSize int
}

func (e *Encoder) maxFrame() int {
	if e.MaxFrameSize == 0 {
		return DefaultMaxFrameSize
	}
	if e.MaxFrameSize < minFrameCap {
		return minFrameCap
	}
	return e.MaxFrameSize
}

// Labeled encodes a normal tagged frame. It returns ErrFrameTooLarge if the
// resulting frame exceeds the configured bound.
func (e *Encoder) Labeled(tag Tag, payload []byte) ([]byte, error) {
	total := 1 + 4 + len(payload)
	if total > e.maxFrame() {
		return nil, join(ErrFrameTooLarge, "pgwire: frame %c needs %d bytes, limit %d", tag, total, e.maxFrame())
	}
	out := make([]byte, total)
	out[0] = byte(tag)
	length := uint32(len(payload) + 4)
	out[1] = byte(length >> 24)
	out[2] = byte(length >> 16)
	out[3] = byte(length >> 8)
	out[4] = byte(length)
	copy(out[5:], payload)
	return out, nil
}

// Startup encodes an untyped startup-phase frame from its payload (which
// must begin with the protocol/request code).
func (e *Encoder) Startup(payload []byte) ([]byte, error) {
	total := 4 + len(payload)
	if total > e.maxFrame() {
		return nil, join(ErrFrameTooLarge, "pgwire: startup frame needs %d bytes, limit %d", total, e.maxFrame())
	}
	out := make([]byte, total)
	out[0] = byte(total >> 24)
	out[1] = byte(total >> 16)
	out[2] = byte(total >> 8)
	out[3] = byte(total)
	copy(out[4:], payload)
	return out, nil
}

// Negotiation encodes a single SSL/GSS response byte ('S', 'N' or 'G').
func Negotiation(reply byte) []byte {
	return []byte{reply}
}

// Builder streams one frame's payload into a growable buffer and finalizes
// it with Finish. A Builder must not be reused after Finish without Reset.
type Builder struct {
	maxFrame int
	tag      Tag
	startup  bool
	buf      []byte
	err      error
}

// NewBuilder creates a labelled-frame builder.
func NewBuilder(tag Tag, maxFrame int) *Builder {
	if maxFrame <= 0 {
		maxFrame = DefaultMaxFrameSize
	}
	return &Builder{tag: tag, maxFrame: maxFrame, buf: make([]byte, 0, 64)}
}

// NewStartupBuilder creates an untyped startup-frame builder.
func NewStartupBuilder(maxFrame int) *Builder {
	if maxFrame <= 0 {
		maxFrame = DefaultMaxFrameSize
	}
	return &Builder{startup: true, maxFrame: maxFrame, buf: make([]byte, 0, 64)}
}

func (b *Builder) guard(n int) bool {
	if b.err != nil {
		return false
	}
	header := 5
	if b.startup {
		header = 4
	}
	if header+len(b.buf)+n > b.maxFrame {
		b.err = join(ErrFrameTooLarge, "pgwire: frame exceeds %d bytes", b.maxFrame)
		return false
	}
	return true
}

// Write appends raw bytes.
func (b *Builder) Write(p []byte) (int, error) {
	if !b.guard(len(p)) {
		return 0, b.err
	}
	b.buf = append(b.buf, p...)
	return len(p), nil
}

// WriteByte appends one byte.
func (b *Builder) WriteByte(v byte) error {
	if !b.guard(1) {
		return b.err
	}
	b.buf = append(b.buf, v)
	return nil
}

// WriteInt16 appends a big-endian int16.
func (b *Builder) WriteInt16(v int16) error { return b.WriteUint16(uint16(v)) }

// WriteUint16 appends a big-endian uint16.
func (b *Builder) WriteUint16(v uint16) error {
	if !b.guard(2) {
		return b.err
	}
	b.buf = binary.BigEndian.AppendUint16(b.buf, v)
	return nil
}

// WriteInt32 appends a big-endian int32.
func (b *Builder) WriteInt32(v int32) error { return b.WriteUint32(uint32(v)) }

// WriteUint32 appends a big-endian uint32.
func (b *Builder) WriteUint32(v uint32) error {
	if !b.guard(4) {
		return b.err
	}
	b.buf = binary.BigEndian.AppendUint32(b.buf, v)
	return nil
}

// WriteCString appends a NUL-terminated string. A NUL inside s is rejected.
func (b *Builder) WriteCString(s string) error {
	for i := 0; i < len(s); i++ {
		if s[i] == 0 {
			b.err = join(ErrUnterminatedString, "pgwire: cstring contains embedded NUL")
			return b.err
		}
	}
	if !b.guard(len(s) + 1) {
		return b.err
	}
	b.buf = append(b.buf, s...)
	b.buf = append(b.buf, 0)
	return nil
}

// WriteCStringBytes is the []byte form of WriteCString.
func (b *Builder) WriteCStringBytes(s []byte) error {
	return b.WriteCString(string(s))
}

// Len returns the payload length accumulated so far.
func (b *Builder) Len() int { return len(b.buf) }

// Err returns any builder error (e.g. oversize).
func (b *Builder) Err() error { return b.err }

// Reset restores the builder for a new frame, reusing capacity.
func (b *Builder) Reset() {
	b.buf = b.buf[:0]
	b.err = nil
}

// Finish returns the fully framed message. The builder is consumed; call
// Reset before building another frame.
func (b *Builder) Finish() ([]byte, error) {
	if b.err != nil {
		return nil, b.err
	}
	if b.startup {
		total := 4 + len(b.buf)
		if total > b.maxFrame {
			return nil, join(ErrFrameTooLarge, "pgwire: startup frame exceeds %d bytes", b.maxFrame)
		}
		out := make([]byte, total)
		binary.BigEndian.PutUint32(out[:4], uint32(total))
		copy(out[4:], b.buf)
		return out, nil
	}
	total := 5 + len(b.buf)
	if total > b.maxFrame {
		return nil, join(ErrFrameTooLarge, "pgwire: frame exceeds %d bytes", b.maxFrame)
	}
	out := make([]byte, total)
	out[0] = byte(b.tag)
	binary.BigEndian.PutUint32(out[1:5], uint32(len(b.buf)+4))
	copy(out[5:], b.buf)
	return out, nil
}

// BindSpec describes a Bind frame. ParamFormats semantics follow the wire
// protocol: zero entries means all-text; one entry applies to every
// parameter; otherwise the slice must have one entry per parameter.
type BindSpec struct {
	Portal        string
	Statement     string
	ParamFormats  []uint16
	Params        [][]byte // nil element encodes SQL NULL (-1 length)
	ResultFormats []uint16
}

// EncodeBind builds a Bind frame and rejects format/parameter count
// mismatches before any bytes are emitted.
func (e *Encoder) EncodeBind(spec BindSpec) ([]byte, error) {
	n := len(spec.Params)
	switch len(spec.ParamFormats) {
	case 0, 1:
	default:
		if len(spec.ParamFormats) != n {
			return nil, join(ErrCountMismatch, "pgwire: %d parameters but %d format codes", n, len(spec.ParamFormats))
		}
	}

	b := NewBuilder(TagBind, e.maxFrame())
	if err := b.WriteCString(spec.Portal); err != nil {
		return nil, err
	}
	if err := b.WriteCString(spec.Statement); err != nil {
		return nil, err
	}
	if err := b.WriteUint16(uint16(len(spec.ParamFormats))); err != nil {
		return nil, err
	}
	for _, f := range spec.ParamFormats {
		if err := b.WriteUint16(f); err != nil {
			return nil, err
		}
	}
	if err := b.WriteUint16(uint16(n)); err != nil {
		return nil, err
	}
	for i, p := range spec.Params {
		if p == nil {
			if err := b.WriteInt32(-1); err != nil {
				return nil, err
			}
			continue
		}
		if err := b.WriteInt32(int32(len(p))); err != nil {
			return nil, err
		}
		if _, err := b.Write(p); err != nil {
			return nil, err
		}
		_ = i
	}
	if err := b.WriteUint16(uint16(len(spec.ResultFormats))); err != nil {
		return nil, err
	}
	for _, f := range spec.ResultFormats {
		if err := b.WriteUint16(f); err != nil {
			return nil, err
		}
	}
	return b.Finish()
}

// EncodeParse builds a Parse frame.
func (e *Encoder) EncodeParse(name, query string, paramOIDs []uint32) ([]byte, error) {
	b := NewBuilder(TagParse, e.maxFrame())
	if err := b.WriteCString(name); err != nil {
		return nil, err
	}
	if err := b.WriteCString(query); err != nil {
		return nil, err
	}
	if err := b.WriteUint16(uint16(len(paramOIDs))); err != nil {
		return nil, err
	}
	for _, oid := range paramOIDs {
		if err := b.WriteUint32(oid); err != nil {
			return nil, err
		}
	}
	return b.Finish()
}

// EncodeExecute builds an Execute frame.
func (e *Encoder) EncodeExecute(portal string, maxRows uint32) ([]byte, error) {
	b := NewBuilder(TagExecute, e.maxFrame())
	if err := b.WriteCString(portal); err != nil {
		return nil, err
	}
	if err := b.WriteUint32(maxRows); err != nil {
		return nil, err
	}
	return b.Finish()
}

// EncodeQuery builds a simple Query frame.
func (e *Encoder) EncodeQuery(query string) ([]byte, error) {
	b := NewBuilder(TagQuery, e.maxFrame())
	if err := b.WriteCString(query); err != nil {
		return nil, err
	}
	return b.Finish()
}

// EncodeCopyData wraps raw copy sub-protocol bytes in a CopyData frame.
func (e *Encoder) EncodeCopyData(data []byte) ([]byte, error) {
	return e.Labeled(TagCopyData, data)
}

package zcl

import "encoding/binary"

// Reader is a strictly bounded cursor over an immutable byte slice. Every
// read checks the remaining length first, so malformed input can never trigger
// an out-of-range panic; callers receive ErrTruncated instead.
type Reader struct {
	buf []byte
	pos int
}

// NewReader returns a Reader positioned at the start of buf. The reader keeps
// a reference to buf; callers must not mutate buf while decoding.
func NewReader(buf []byte) *Reader { return &Reader{buf: buf} }

// Len reports the total number of bytes in the underlying slice.
func (r *Reader) Len() int { return len(r.buf) }

// Pos reports the current byte offset.
func (r *Reader) Pos() int { return r.pos }

// Remaining reports how many bytes have not yet been consumed.
func (r *Reader) Remaining() int { return len(r.buf) - r.pos }

// Done reports whether every byte has been consumed.
func (r *Reader) Done() bool { return r.pos >= len(r.buf) }

// need returns ErrTruncated when fewer than n bytes remain.
func (r *Reader) need(n int) error {
	if r.Remaining() < n {
		return ErrTruncated
	}
	return nil
}

// Peek returns the next n bytes without advancing the cursor.
func (r *Reader) Peek(n int) ([]byte, error) {
	if err := r.need(n); err != nil {
		return nil, err
	}
	return r.buf[r.pos : r.pos+n], nil
}

// Read returns the next n bytes as an independent copy so later reuse of the
// source buffer cannot mutate decoded payloads.
func (r *Reader) Read(n int) ([]byte, error) {
	b, err := r.Peek(n)
	if err != nil {
		return nil, err
	}
	out := make([]byte, n)
	copy(out, b)
	r.pos += n
	return out, nil
}

// ReadUint8 consumes one byte.
func (r *Reader) ReadUint8() (uint8, error) {
	if err := r.need(1); err != nil {
		return 0, err
	}
	v := r.buf[r.pos]
	r.pos++
	return v, nil
}

// ReadUint16 consumes a little-endian 16-bit value.
func (r *Reader) ReadUint16() (uint16, error) {
	if err := r.need(2); err != nil {
		return 0, err
	}
	v := binary.LittleEndian.Uint16(r.buf[r.pos:])
	r.pos += 2
	return v, nil
}

// ReadUint32 consumes a little-endian 32-bit value.
func (r *Reader) ReadUint32() (uint32, error) {
	if err := r.need(4); err != nil {
		return 0, err
	}
	v := binary.LittleEndian.Uint32(r.buf[r.pos:])
	r.pos += 4
	return v, nil
}

// ReadUint48 consumes a little-endian 48-bit value returned in the low 6 bytes
// of a uint64.
func (r *Reader) ReadUint48() (uint64, error) {
	b, err := r.Read(6)
	if err != nil {
		return 0, err
	}
	return uint64(b[0]) | uint64(b[1])<<8 | uint64(b[2])<<16 |
		uint64(b[3])<<24 | uint64(b[4])<<32 | uint64(b[5])<<40, nil
}

// ReadUint64 consumes a little-endian 64-bit value.
func (r *Reader) ReadUint64() (uint64, error) {
	if err := r.need(8); err != nil {
		return 0, err
	}
	v := binary.LittleEndian.Uint64(r.buf[r.pos:])
	r.pos += 8
	return v, nil
}

// Writer is a growing byte buffer used by every encoder. Writes never fail on
// their own; range errors are reported by the typed encoder before any byte is
// emitted, keeping output all-or-nothing per value.
type Writer struct {
	buf []byte
}

// NewWriter returns an empty Writer with the given initial capacity hint.
func NewWriter(capHint int) *Writer {
	if capHint < 0 {
		capHint = 0
	}
	return &Writer{buf: make([]byte, 0, capHint)}
}

// Bytes returns the accumulated bytes. The returned slice is owned by the
// caller and is unaffected by subsequent writes.
func (w *Writer) Bytes() []byte {
	out := make([]byte, len(w.buf))
	copy(out, w.buf)
	return out
}

// Len reports how many bytes have been written.
func (w *Writer) Len() int { return len(w.buf) }

// Reset empties the writer while retaining its capacity.
func (w *Writer) Reset() { w.buf = w.buf[:0] }

// Write appends raw bytes.
func (w *Writer) Write(b []byte) { w.buf = append(w.buf, b...) }

// WriteUint8 appends one byte.
func (w *Writer) WriteUint8(v uint8) { w.buf = append(w.buf, v) }

// WriteUint16 appends a little-endian 16-bit value.
func (w *Writer) WriteUint16(v uint16) {
	w.buf = binary.LittleEndian.AppendUint16(w.buf, v)
}

// WriteUint32 appends a little-endian 32-bit value.
func (w *Writer) WriteUint32(v uint32) {
	w.buf = binary.LittleEndian.AppendUint32(w.buf, v)
}

// WriteUint48 appends the low six bytes of v in little-endian order.
func (w *Writer) WriteUint48(v uint64) {
	w.buf = append(w.buf,
		byte(v), byte(v>>8), byte(v>>16),
		byte(v>>24), byte(v>>32), byte(v>>40))
}

// WriteUint64 appends a little-endian 64-bit value.
func (w *Writer) WriteUint64(v uint64) {
	w.buf = binary.LittleEndian.AppendUint64(w.buf, v)
}

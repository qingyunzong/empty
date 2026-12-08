// Package xdr implements bounded, strict XDR (RFC 4506) encoding and decoding.
//
// The Reader never allocates a slice from an untrusted length before proving
// that the encoded bytes are present. Variable-length data is returned as a
// sub-slice of the input packet, while padding bytes are checked to be zero.
package xdr

import (
	"encoding/binary"
	"errors"
	"fmt"
	"math"
	"unicode/utf8"
)

var (
	// ErrTruncated means that the packet ended before an XDR item was complete.
	ErrTruncated = errors.New("xdr: truncated XDR data")
	// ErrAlignment means that a scalar read started outside a four-byte boundary.
	ErrAlignment = errors.New("xdr: XDR offset is not four-byte aligned")
	// ErrNonZeroPadding means that required XDR padding contained nonzero bytes.
	ErrNonZeroPadding = errors.New("xdr: nonzero XDR padding")
	// ErrLength means that an encoded length cannot be represented or is invalid.
	ErrLength = errors.New("xdr: invalid XDR length")
	// ErrArrayLimit means that an array count exceeded the caller's safe limit.
	ErrArrayLimit = errors.New("xdr: XDR array count exceeds configured limit")
	// ErrBoolean means that a boolean discriminator was not zero or one.
	ErrBoolean = errors.New("xdr: invalid XDR boolean")
	// ErrUTF8 means that an XDR string was not valid UTF-8.
	ErrUTF8 = errors.New("xdr: invalid UTF-8 string")
)

var zeroPadding [4]byte

// PaddingLength returns the number of zero bytes needed after n data bytes.
func PaddingLength(n int) int {
	return (4 - n&3) & 3
}

// AlignUp returns n rounded up to the next multiple of four.
func AlignUp(n int) int {
	return (n + 3) &^ 3
}

// Reader is a sequential, bounds-checked XDR decoder over one packet.
//
// A Reader is not safe for concurrent use. Decode separate packets with
// separate Reader values; the underlying byte slice is never modified.
type Reader struct {
	data   []byte
	offset int
}

// NewReader creates an XDR reader for data.
func NewReader(data []byte) *Reader {
	return &Reader{data: data}
}

// Data returns the complete input packet.
func (r *Reader) Data() []byte { return r.data }

// Offset returns the current byte offset.
func (r *Reader) Offset() int { return r.offset }

// Remaining returns the number of unconsumed bytes.
func (r *Reader) Remaining() int { return len(r.data) - r.offset }

// RemainingBytes returns all unconsumed bytes as a sub-slice of the input.
func (r *Reader) RemainingBytes() []byte { return r.data[r.offset:] }

// Aligned reports whether the current offset is four-byte aligned.
func (r *Reader) Aligned() bool { return r.offset&3 == 0 }

// ReadUint32 reads a big-endian unsigned 32-bit integer.
func (r *Reader) ReadUint32() (uint32, error) {
	if r.offset&3 != 0 {
		return 0, fmt.Errorf("read uint32 at offset %d: %w", r.offset, ErrAlignment)
	}
	if r.offset+4 > len(r.data) {
		return 0, fmt.Errorf("read uint32 at offset %d: %w", r.offset, ErrTruncated)
	}
	value := binary.BigEndian.Uint32(r.data[r.offset:])
	r.offset += 4
	return value, nil
}

// ReadInt32 reads a big-endian signed 32-bit integer.
func (r *Reader) ReadInt32() (int32, error) {
	value, err := r.ReadUint32()
	return int32(value), err
}

// ReadUint64 reads a big-endian unsigned 64-bit integer.
func (r *Reader) ReadUint64() (uint64, error) {
	if r.offset&3 != 0 {
		return 0, fmt.Errorf("read uint64 at offset %d: %w", r.offset, ErrAlignment)
	}
	if r.offset+8 > len(r.data) {
		return 0, fmt.Errorf("read uint64 at offset %d: %w", r.offset, ErrTruncated)
	}
	value := binary.BigEndian.Uint64(r.data[r.offset:])
	r.offset += 8
	return value, nil
}

// ReadInt64 reads a big-endian signed 64-bit integer.
func (r *Reader) ReadInt64() (int64, error) {
	value, err := r.ReadUint64()
	return int64(value), err
}

// ReadBool reads an XDR boolean and accepts only the canonical values 0 and 1.
func (r *Reader) ReadBool() (bool, error) {
	value, err := r.ReadUint32()
	if err != nil {
		return false, err
	}
	if value > 1 {
		return false, fmt.Errorf("boolean value %d: %w", value, ErrBoolean)
	}
	return value == 1, nil
}

// ReadPadding consumes and validates the alignment padding following n bytes.
func (r *Reader) ReadPadding(n int) error {
	padding := PaddingLength(n)
	if padding == 0 {
		return nil
	}
	if r.offset+padding > len(r.data) {
		return fmt.Errorf("padding for %d data bytes at offset %d: %w", n, r.offset, ErrTruncated)
	}
	for i := 0; i < padding; i++ {
		if r.data[r.offset+i] != 0 {
			return fmt.Errorf("padding byte %d at offset %d: %w", i, r.offset+i, ErrNonZeroPadding)
		}
	}
	r.offset += padding
	return nil
}

// ReadOpaque reads a variable-length opaque value. The returned slice aliases
// the input and is valid for the lifetime of the packet.
func (r *Reader) ReadOpaque() ([]byte, error) {
	length32, err := r.ReadUint32()
	if err != nil {
		return nil, err
	}
	length := uint64(length32)
	padding := uint64(PaddingLength(int(length32)))
	encodedSize := length + padding
	if encodedSize > uint64(r.Remaining()) {
		return nil, fmt.Errorf("opaque length %d requires %d encoded bytes but %d remain: %w",
			length, encodedSize, r.Remaining(), ErrTruncated)
	}
	dataLength := int(length)
	value := r.data[r.offset : r.offset+dataLength]
	r.offset += dataLength
	if err := r.ReadPadding(dataLength); err != nil {
		return nil, err
	}
	return value, nil
}

// ReadString reads an XDR string without imposing UTF-8 validation.
func (r *Reader) ReadString() (string, error) {
	value, err := r.ReadOpaque()
	if err != nil {
		return "", err
	}
	return string(value), nil
}

// ReadUTF8String reads an XDR string and validates its UTF-8 encoding.
func (r *Reader) ReadUTF8String() (string, error) {
	value, err := r.ReadOpaque()
	if err != nil {
		return "", err
	}
	if !utf8.Valid(value) {
		return "", fmt.Errorf("string at offset %d is not valid UTF-8: %w", r.offset-len(value), ErrUTF8)
	}
	return string(value), nil
}

// ReadFixedOpaque reads a fixed-length opaque field and its trailing padding.
func (r *Reader) ReadFixedOpaque(size int) ([]byte, error) {
	if size < 0 {
		return nil, fmt.Errorf("fixed opaque size %d: %w", size, ErrLength)
	}
	encodedSize := AlignUp(size)
	if encodedSize > r.Remaining() {
		return nil, fmt.Errorf("fixed opaque size %d requires %d encoded bytes but %d remain: %w",
			size, encodedSize, r.Remaining(), ErrTruncated)
	}
	value := r.data[r.offset : r.offset+size]
	r.offset += size
	if err := r.ReadPadding(size); err != nil {
		return nil, err
	}
	return value, nil
}

// ReadUint32Array reads a counted array of uint32 values.
//
// maxCount is a protocol-specific safety cap. The count is checked against
// both the cap and the remaining wire bytes before allocating the result.
func (r *Reader) ReadUint32Array(maxCount int) ([]uint32, error) {
	count32, err := r.ReadUint32()
	if err != nil {
		return nil, err
	}
	count := uint64(count32)
	if maxCount >= 0 && count > uint64(maxCount) {
		return nil, fmt.Errorf("uint32 array count %d exceeds limit %d: %w", count, maxCount, ErrArrayLimit)
	}
	if count > uint64(r.Remaining())/4 {
		return nil, fmt.Errorf("uint32 array count %d requires %d bytes but %d remain: %w",
			count, count*4, r.Remaining(), ErrTruncated)
	}
	values := make([]uint32, int(count))
	for i := range values {
		values[i], err = r.ReadUint32()
		if err != nil {
			return nil, err
		}
	}
	return values, nil
}

// ReadUint64Array reads a counted array of uint64 values.
func (r *Reader) ReadUint64Array(maxCount int) ([]uint64, error) {
	count32, err := r.ReadUint32()
	if err != nil {
		return nil, err
	}
	count := uint64(count32)
	if maxCount >= 0 && count > uint64(maxCount) {
		return nil, fmt.Errorf("uint64 array count %d exceeds limit %d: %w", count, maxCount, ErrArrayLimit)
	}
	if count > uint64(r.Remaining())/8 {
		return nil, fmt.Errorf("uint64 array count %d requires %d bytes but %d remain: %w",
			count, count*8, r.Remaining(), ErrTruncated)
	}
	values := make([]uint64, int(count))
	for i := range values {
		values[i], err = r.ReadUint64()
		if err != nil {
			return nil, err
		}
	}
	return values, nil
}

// Writer is a grow-only big-endian XDR encoder.
type Writer struct {
	buf []byte
}

// NewWriter creates a writer with a small initial capacity.
func NewWriter() *Writer {
	return NewWriterSize(128)
}

// NewWriterSize creates a writer with the requested initial capacity.
func NewWriterSize(capacity int) *Writer {
	if capacity < 0 {
		capacity = 0
	}
	return &Writer{buf: make([]byte, 0, capacity)}
}

// Reset discards encoded bytes while retaining the underlying capacity.
func (w *Writer) Reset() {
	w.buf = w.buf[:0]
}

// Len returns the number of encoded bytes.
func (w *Writer) Len() int { return len(w.buf) }

// Cap returns the capacity of the underlying buffer.
func (w *Writer) Cap() int { return cap(w.buf) }

// Bytes returns the encoded bytes. The returned slice is owned by the writer
// and remains valid until the writer is reset or reused.
func (w *Writer) Bytes() []byte { return w.buf }

// AppendRaw appends already-encoded XDR bytes without alignment processing.
// Callers must ensure that the bytes are correctly aligned and padded.
func (w *Writer) AppendRaw(raw []byte) {
	w.buf = append(w.buf, raw...)
}

// WriteUint32 writes a big-endian unsigned 32-bit integer.
func (w *Writer) WriteUint32(value uint32) {
	var encoded [4]byte
	binary.BigEndian.PutUint32(encoded[:], value)
	w.buf = append(w.buf, encoded[:]...)
}

// WriteInt32 writes a big-endian signed 32-bit integer.
func (w *Writer) WriteInt32(value int32) { w.WriteUint32(uint32(value)) }

// WriteUint64 writes a big-endian unsigned 64-bit integer.
func (w *Writer) WriteUint64(value uint64) {
	var encoded [8]byte
	binary.BigEndian.PutUint64(encoded[:], value)
	w.buf = append(w.buf, encoded[:]...)
}

// WriteInt64 writes a big-endian signed 64-bit integer.
func (w *Writer) WriteInt64(value int64) { w.WriteUint64(uint64(value)) }

// WriteBool writes an XDR boolean.
func (w *Writer) WriteBool(value bool) {
	if value {
		w.WriteUint32(1)
	} else {
		w.WriteUint32(0)
	}
}

// WriteLength writes a counted-array or variable-length length field.
func (w *Writer) WriteLength(length int) error {
	if length < 0 || uint64(length) > math.MaxUint32 {
		return fmt.Errorf("XDR length %d: %w", length, ErrLength)
	}
	w.WriteUint32(uint32(length))
	return nil
}

func (w *Writer) writePadding(dataLength int) {
	padding := PaddingLength(dataLength)
	if padding > 0 {
		w.buf = append(w.buf, zeroPadding[:padding]...)
	}
}

// WriteOpaque writes a variable-length opaque value with zero padding.
func (w *Writer) WriteOpaque(value []byte) error {
	if err := w.WriteLength(len(value)); err != nil {
		return err
	}
	w.buf = append(w.buf, value...)
	w.writePadding(len(value))
	return nil
}

// WriteString writes an XDR string with zero padding.
func (w *Writer) WriteString(value string) error {
	if err := w.WriteLength(len(value)); err != nil {
		return err
	}
	w.buf = append(w.buf, value...)
	w.writePadding(len(value))
	return nil
}

// WriteFixedOpaque writes fixed-length opaque bytes and alignment padding.
func (w *Writer) WriteFixedOpaque(value []byte) {
	w.buf = append(w.buf, value...)
	w.writePadding(len(value))
}

// WriteUint32Array writes a counted uint32 array.
func (w *Writer) WriteUint32Array(values []uint32) error {
	if err := w.WriteLength(len(values)); err != nil {
		return err
	}
	for _, value := range values {
		w.WriteUint32(value)
	}
	return nil
}

package openssh

import (
	"encoding/binary"
	"math/big"
)

// reader is a bounds-checked cursor over an SSH wire byte slice. Every method
// fails with a wrapped error instead of panicking when the input is truncated
// or contains implausible length prefixes.
type reader struct {
	buf []byte
	pos int
	err error
}

func newReader(b []byte) *reader {
	return &reader{buf: b}
}

func (r *reader) failed() bool { return r.err != nil }

func (r *reader) fail(err error) {
	if r.err == nil {
		r.err = err
	}
}

// remaining reports how many bytes have not yet been consumed.
func (r *reader) remaining() int {
	if r.failed() {
		return 0
	}
	return len(r.buf) - r.pos
}

func (r *reader) byteN(n int) []byte {
	if r.failed() {
		return nil
	}
	if n < 0 || r.pos+n > len(r.buf) || r.pos+n < r.pos {
		r.fail(ErrTruncated)
		return nil
	}
	out := r.buf[r.pos : r.pos+n : r.pos+n]
	r.pos += n
	return out
}

func (r *reader) u32() uint32 {
	b := r.byteN(4)
	if b == nil {
		return 0
	}
	return binary.BigEndian.Uint32(b)
}

func (r *reader) u64() uint64 {
	b := r.byteN(8)
	if b == nil {
		return 0
	}
	return binary.BigEndian.Uint64(b)
}

// string returns the next SSH string (RFC 4251: uint32 length prefix followed
// by that many octets). A length prefix that reaches past the remaining input
// is rejected before any slice index is taken.
func (r *reader) string() []byte {
	if r.failed() {
		return nil
	}
	n := int(r.u32())
	if r.failed() {
		return nil
	}
	if n < 0 || n > r.remaining() {
		r.fail(ErrBadLength)
		return nil
	}
	return r.byteN(n)
}

// copyString behaves like string but returns an owned copy, used when the
// returned value must outlive the input buffer.
func (r *reader) copyString() []byte {
	b := r.string()
	if b == nil {
		return nil
	}
	out := make([]byte, len(b))
	copy(out, b)
	return out
}

// mpint reads an RFC 4251 mpint and enforces the canonical wire encoding.
// Rejected encodings include:
//   - redundant leading zero octets (e.g. 00 00 7f for 127),
//   - redundant leading 0xff octets,
//   - a leading 0x00 that is not needed to clear the high bit of a positive
//     value,
//   - negative values when the field is specified as unsigned.
func (r *reader) mpint(unsigned bool) *big.Int {
	b := r.string()
	if b == nil {
		return nil
	}
	if len(b) == 0 {
		return new(big.Int)
	}
	negative := b[0]&0x80 != 0
	if len(b) > 1 {
		switch b[0] {
		case 0x00:
			if b[1]&0x80 == 0 {
				r.fail(ErrBadMPInt)
				return nil
			}
			negative = false
		case 0xff:
			if b[1]&0x80 != 0 {
				r.fail(ErrBadMPInt)
				return nil
			}
			negative = true
		}
	}
	v := new(big.Int).SetBytes(b)
	if negative {
		// Two's-complement negative value.
		v.Sub(v, new(big.Int).Lsh(big.NewInt(1), uint(len(b)*8)))
	}
	if unsigned && v.Sign() < 0 {
		r.fail(ErrNegativeMPInt)
		return nil
	}
	return v
}

// sub opens a bounded sub-reader over the next length-prefixed string. The
// inner reader must be fully consumed by the caller (see requireEmpty).
func (r *reader) sub() *reader {
	b := r.string()
	if b == nil {
		return &reader{err: r.err}
	}
	return newReader(b)
}

// requireEmpty fails if any unconsumed octets remain, which would indicate
// trailing garbage inside a nested length-prefixed structure.
func (r *reader) requireEmpty() {
	if r.failed() {
		return
	}
	if r.remaining() != 0 {
		r.fail(ErrTrailingBytes)
	}
}

// builder serializes SSH wire values into a growing byte slice.
type builder struct {
	buf []byte
}

func (b *builder) u32(v uint32) {
	var tmp [4]byte
	binary.BigEndian.PutUint32(tmp[:], v)
	b.buf = append(b.buf, tmp[:]...)
}

func (b *builder) u64(v uint64) {
	var tmp [8]byte
	binary.BigEndian.PutUint64(tmp[:], v)
	b.buf = append(b.buf, tmp[:]...)
}

func (b *builder) bytes(v []byte) {
	b.u32(uint32(len(v)))
	b.buf = append(b.buf, v...)
}

func (b *builder) str(v string) {
	b.bytes([]byte(v))
}

func (b *builder) mpint(v *big.Int) {
	if v.Sign() == 0 {
		b.bytes(nil)
		return
	}
	raw := v.Bytes()
	if raw[0]&0x80 != 0 {
		raw = append([]byte{0x00}, raw...)
	}
	b.bytes(raw)
}

func (b *builder) raw(v []byte) {
	b.buf = append(b.buf, v...)
}

// validateNestedStrings consumes a blob that must contain zero or more
// length-prefixed strings and nothing else. Certificate option payloads use
// this encoding.
func validateNestedStrings(b []byte) error {
	sr := newReader(b)
	for sr.remaining() > 0 {
		if sr.string() == nil {
			break
		}
	}
	if sr.failed() {
		return sr.err
	}
	sr.requireEmpty()
	return sr.err
}

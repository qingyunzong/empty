package sshwire

import (
	"encoding/binary"
	"errors"
	"math/big"
)

// Cursor is a bounds-checked, allocation-free reader over an SSH wire byte
// string (RFC 4251 section 5). Once any access fails, Err records the cause
// and every subsequent access becomes a no-op, allowing callers to parse a
// whole frame and check Err once at the end.
type Cursor struct {
	b      []byte
	pos    int
	strict bool
	err    error
}

// NewCursor returns a strict cursor over b. Strict mode rejects trailing
// bytes at Close and enforces minimal mpint/name-list encodings.
func NewCursor(b []byte) *Cursor {
	return &Cursor{b: b, strict: true}
}

// Lenient disables strict canonical checks.
func (c *Cursor) Lenient() *Cursor { c.strict = false; return c }

// Err returns the first error encountered, or nil.
func (c *Cursor) Err() error { return c.err }

// Pos returns the current read offset.
func (c *Cursor) Pos() int { return c.pos }

// Len returns the number of unread bytes.
func (c *Cursor) Len() int { return len(c.b) - c.pos }

func (c *Cursor) fail(err error) {
	if c.err == nil {
		c.err = err
	}
}

func (c *Cursor) need(n int) bool {
	if c.err != nil {
		return false
	}
	if n < 0 || c.pos+n > len(c.b) || c.pos+n < c.pos {
		c.fail(ErrTruncated)
		return false
	}
	return true
}

// Byte reads a single byte.
func (c *Cursor) Byte() byte {
	if !c.need(1) {
		return 0
	}
	v := c.b[c.pos]
	c.pos++
	return v
}

// Bool reads a boolean (non-zero is true; zero is false).
func (c *Cursor) Bool() bool { return c.Byte() != 0 }

// Uint32 reads a big-endian uint32.
func (c *Cursor) Uint32() uint32 {
	if !c.need(4) {
		return 0
	}
	v := binary.BigEndian.Uint32(c.b[c.pos:])
	c.pos += 4
	return v
}

// Uint64 reads a big-endian uint64.
func (c *Cursor) Uint64() uint64 {
	if !c.need(8) {
		return 0
	}
	v := binary.BigEndian.Uint64(c.b[c.pos:])
	c.pos += 8
	return v
}

// String reads a length-prefixed string and aliases the cursor buffer.
func (c *Cursor) String() []byte {
	n := int(c.Uint32())
	if c.err != nil {
		return nil
	}
	if !c.need(n) {
		return nil
	}
	v := c.b[c.pos : c.pos+n]
	c.pos += n
	return v
}

// Bytes is an alias for String (RFC 4251 "string" vs "opaque data").
func (c *Cursor) Bytes() []byte { return c.String() }

// Remaining returns the still-unread suffix.
func (c *Cursor) Remaining() []byte {
	if c.err != nil {
		return nil
	}
	return c.b[c.pos:]
}

// Skip advances by n bytes, failing if the cursor is too short.
func (c *Cursor) Skip(n int) {
	if c.need(n) {
		c.pos += n
	}
}

// Close verifies that the whole input was consumed. In lenient mode trailing
// bytes are simply ignored.
func (c *Cursor) Close() error {
	if c.err != nil {
		return c.err
	}
	if c.strict && c.pos != len(c.b) {
		c.fail(errors.New("sshwire: trailing bytes after frame"))
	}
	return c.err
}

// MPInt reads an RFC 4251 mpint without allocating: it returns the signed
// magnitude bytes (minimal big-endian two's complement payload), whether the
// value is negative, and an error wrapping ErrMalformedMPInt when the
// encoding is not canonical (superfluous leading zero/0xff bytes).
func (c *Cursor) MPInt() (mag []byte, negative bool, err error) {
	n := int(c.Uint32())
	if c.err != nil {
		return nil, false, c.err
	}
	if !c.need(n) {
		return nil, false, c.err
	}
	raw := c.b[c.pos : c.pos+n]
	c.pos += n
	if n == 0 {
		return nil, false, nil
	}
	if c.strict {
		if n == 1 && raw[0] == 0x00 {
			c.fail(ErrMalformedMPInt)
			return nil, false, c.err
		}
		if n >= 2 {
			first, second := raw[0], raw[1]
			if first == 0x00 && second&0x80 == 0 {
				c.fail(ErrMalformedMPInt)
				return nil, false, c.err
			}
			if first == 0xff && second&0x80 != 0 {
				c.fail(ErrMalformedMPInt)
				return nil, false, c.err
			}
		}
	}
	negative = raw[0]&0x80 != 0
	if !negative {
		// A canonical positive mpint starts with 0x00 only to clear the sign
		// bit; the magnitude is everything after it.
		if raw[0] == 0x00 {
			mag = raw[1:]
		} else {
			mag = raw
		}
		return mag, false, nil
	}
	// Two's complement -> magnitude.
	mag = make([]byte, n)
	carry := byte(1)
	for i := n - 1; i >= 0; i-- {
		v := ^raw[i] + carry
		if carry != 0 && ^raw[i] != 0xff {
			carry = 0
		}
		mag[i] = v
	}
	// Drop leading zero bytes introduced when the encoding was wider than
	// the minimal magnitude (only possible in lenient mode for raw, always
	// harmless otherwise).
	for len(mag) > 1 && mag[0] == 0 {
		mag = mag[1:]
	}
	return mag, true, nil
}

// BigMPInt reads an mpint into a math/big.Int. This is the only allocating
// mpint accessor; use MPInt on hot paths.
func (c *Cursor) BigMPInt() *big.Int {
	n := int(c.Uint32())
	if c.err != nil {
		return nil
	}
	if !c.need(n) {
		return nil
	}
	raw := c.b[c.pos : c.pos+n]
	c.pos += n
	if n == 0 {
		return new(big.Int)
	}
	if c.strict {
		if n == 1 && raw[0] == 0x00 {
			c.fail(ErrMalformedMPInt)
			return nil
		}
		if n >= 2 {
			if (raw[0] == 0x00 && raw[1]&0x80 == 0) || (raw[0] == 0xff && raw[1]&0x80 != 0) {
				c.fail(ErrMalformedMPInt)
				return nil
			}
		}
	}
	v := new(big.Int).SetBytes(raw)
	if raw[0]&0x80 != 0 {
		shift := new(big.Int).Lsh(big.NewInt(1), uint(n)*8)
		v.Sub(v, shift)
	}
	return v
}

// NameList reads an RFC 4251 name-list (comma-separated token strings). In
// strict mode empty elements and bytes outside US-ASCII printable range are
// rejected. The returned list aliases the cursor buffer; no allocation is
// performed beyond the slice headers.
func (c *Cursor) NameList() [][]byte {
	raw := c.String()
	if c.err != nil {
		return nil
	}
	if len(raw) == 0 {
		return nil
	}
	if !c.strict {
		return splitComma(raw)
	}
	start := 0
	var out [][]byte
	for i := 0; i <= len(raw); i++ {
		if i == len(raw) || raw[i] == ',' {
			tok := raw[start:i]
			if len(tok) == 0 || !validNameToken(tok) {
				c.fail(ErrMalformedNameList)
				return nil
			}
			out = append(out, tok)
			start = i + 1
		}
	}
	return out
}

// NameListStrings is the string-owning convenience form of NameList.
func (c *Cursor) NameListStrings() []string {
	toks := c.NameList()
	if c.err != nil || toks == nil {
		return nil
	}
	out := make([]string, len(toks))
	for i, t := range toks {
		out[i] = string(t)
	}
	return out
}

func validNameToken(tok []byte) bool {
	for _, ch := range tok {
		if ch < 0x21 || ch > 0x7e || ch == ',' {
			return false
		}
	}
	return true
}

func splitComma(raw []byte) [][]byte {
	var out [][]byte
	start := 0
	for i, ch := range raw {
		if ch == ',' {
			out = append(out, raw[start:i])
			start = i + 1
		}
	}
	out = append(out, raw[start:])
	return out
}

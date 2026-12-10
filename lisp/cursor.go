package lisp

import (
	"encoding/binary"
	"fmt"
	"net"
)

// cursor is a bounds-checked read/write position over a byte slice. A failed
// read records a FrameError; once failed, every subsequent access is a no-op
// so callers can parse linearly without per-line error handling.
type cursor struct {
	b     []byte
	limit int
	pos   int
	err   *FrameError
}

func newReadCursor(b []byte) *cursor {
	return &cursor{b: b, limit: len(b)}
}

func (c *cursor) fail(kind ErrorKind, detail string) {
	if c.err == nil {
		c.err = frameError(kind, detail)
	}
}

func (c *cursor) remaining() int { return c.limit - c.pos }

// need reserves n bytes and reports whether they are available.
func (c *cursor) need(n int) bool {
	if c.err != nil {
		return false
	}
	if n < 0 || c.pos+n > c.limit {
		c.fail(KindTruncated, "frame ends before all declared fields were read")
		return false
	}
	return true
}

func (c *cursor) u8() uint8 {
	if !c.need(1) {
		return 0
	}
	v := c.b[c.pos]
	c.pos++
	return v
}

func (c *cursor) u16() uint16 {
	if !c.need(2) {
		return 0
	}
	v := binary.BigEndian.Uint16(c.b[c.pos:])
	c.pos += 2
	return v
}

func (c *cursor) u32() uint32 {
	if !c.need(4) {
		return 0
	}
	v := binary.BigEndian.Uint32(c.b[c.pos:])
	c.pos += 4
	return v
}

func (c *cursor) u64() uint64 {
	if !c.need(8) {
		return 0
	}
	v := binary.BigEndian.Uint64(c.b[c.pos:])
	c.pos += 8
	return v
}

// take returns a copy of the next n bytes so callers can retain the result
// after the frame buffer is reused.
func (c *cursor) take(n int) []byte {
	if !c.need(n) {
		return nil
	}
	out := make([]byte, n)
	copy(out, c.b[c.pos:c.pos+n])
	c.pos += n
	return out
}

func (c *cursor) skip(n int) {
	if c.need(n) {
		c.pos += n
	}
}

// readAFI reads a 16-bit AFI and rejects any family the codec cannot parse.
func (c *cursor) readAFI() AFI {
	afi := AFI(c.u16())
	if c.err != nil {
		return 0
	}
	if afi != AFINone && afi != AFIIPv4 && afi != AFIIPv6 {
		c.fail(KindBadAFI, fmt.Sprintf("AFI value %d is not supported", afi))
		return afi
	}
	return afi
}

// readAddr reads an address of the given family. AFINone yields a nil address.
func (c *cursor) readAddr(afi AFI) net.IP {
	if afi == AFINone {
		return nil
	}
	width, ok := afi.addrWidth()
	if !ok {
		c.fail(KindBadAFI, fmt.Sprintf("cannot decode address for AFI %d", afi))
		return nil
	}
	raw := c.take(width)
	if raw == nil {
		return nil
	}
	return net.IP(raw)
}

// checkMask validates that maskLen fits the address family width.
func checkMask(afi AFI, maskLen uint8) *FrameError {
	width, ok := afi.addrWidth()
	if !ok {
		return frameError(KindBadAFI, fmt.Sprintf("cannot validate mask for AFI %d", afi))
	}
	if int(maskLen) > width*8 {
		return frameError(KindBadMask, fmt.Sprintf("mask length %d exceeds %d-bit address width", maskLen, width*8))
	}
	return nil
}

// safeMul multiplies two non-negative lengths without overflowing int.
func safeMul(a, b int) (int, bool) {
	if a < 0 || b < 0 {
		return 0, false
	}
	if a != 0 && b > (1<<31-1)/a {
		return 0, false
	}
	return a * b, true
}

// addCap adds two non-negative lengths without overflowing int.
func addCap(a, b int) (int, bool) {
	if a < 0 || b < 0 || a > (1<<31-1)-b {
		return 0, false
	}
	return a + b, true
}

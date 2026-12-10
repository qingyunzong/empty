package ads

import "encoding/binary"

var le = binary.LittleEndian

// cursor is a bounds-checked reader over a byte slice. Every accessor returns
// ErrTruncated instead of panicking on short input.
type cursor struct {
	b   []byte
	pos int
}

func (c *cursor) need(n int) error {
	if c.pos+n > len(c.b) {
		return ErrTruncated
	}
	return nil
}

func (c *cursor) u8() (uint8, error) {
	if err := c.need(1); err != nil {
		return 0, err
	}
	v := c.b[c.pos]
	c.pos++
	return v, nil
}

func (c *cursor) u16() (uint16, error) {
	if err := c.need(2); err != nil {
		return 0, err
	}
	v := le.Uint16(c.b[c.pos:])
	c.pos += 2
	return v, nil
}

func (c *cursor) u32() (uint32, error) {
	if err := c.need(4); err != nil {
		return 0, err
	}
	v := le.Uint32(c.b[c.pos:])
	c.pos += 4
	return v, nil
}

// bytes returns a copy of the next n bytes so decoded frames never alias the
// decoder's reusable buffer.
func (c *cursor) bytes(n int) ([]byte, error) {
	if n < 0 || c.pos+n > len(c.b) {
		return nil, ErrTruncated
	}
	if n == 0 {
		c.pos += 0
		return nil, nil
	}
	out := make([]byte, n)
	copy(out, c.b[c.pos:c.pos+n])
	c.pos += n
	return out, nil
}

func (c *cursor) remaining() int { return len(c.b) - c.pos }

func appendU16(dst []byte, v uint16) []byte {
	return binary.LittleEndian.AppendUint16(dst, v)
}

func appendU32(dst []byte, v uint32) []byte {
	return binary.LittleEndian.AppendUint32(dst, v)
}

func checkLimit(declared uint32, limit int) error {
	if limit > 0 && uint64(declared) > uint64(limit) {
		return ErrTooLarge
	}
	return nil
}

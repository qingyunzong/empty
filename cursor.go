package binlog

import (
	"encoding/binary"
	"fmt"
	"math"
)

// cursor is a bounds-checked reader over one event body. Every accessor
// returns ErrTruncated instead of allowing a slice past the event boundary.
type cursor struct {
	b   []byte
	off int
}

func (c *cursor) remaining() int {
	return len(c.b) - c.off
}

func (c *cursor) pos() int {
	return c.off
}

func (c *cursor) u8() (byte, error) {
	if c.remaining() < 1 {
		return 0, fmt.Errorf("%w: need 1 byte at offset %d", ErrTruncated, c.off)
	}
	v := c.b[c.off]
	c.off++
	return v, nil
}

func (c *cursor) u16() (uint16, error) {
	if c.remaining() < 2 {
		return 0, fmt.Errorf("%w: need 2 bytes at offset %d", ErrTruncated, c.off)
	}
	v := binary.LittleEndian.Uint16(c.b[c.off:])
	c.off += 2
	return v, nil
}

func (c *cursor) u32() (uint32, error) {
	if c.remaining() < 4 {
		return 0, fmt.Errorf("%w: need 4 bytes at offset %d", ErrTruncated, c.off)
	}
	v := binary.LittleEndian.Uint32(c.b[c.off:])
	c.off += 4
	return v, nil
}

func (c *cursor) u48() (uint64, error) {
	if c.remaining() < 6 {
		return 0, fmt.Errorf("%w: need 6 bytes at offset %d", ErrTruncated, c.off)
	}
	v := uint64(c.b[c.off]) |
		uint64(c.b[c.off+1])<<8 |
		uint64(c.b[c.off+2])<<16 |
		uint64(c.b[c.off+3])<<24 |
		uint64(c.b[c.off+4])<<32 |
		uint64(c.b[c.off+5])<<40
	c.off += 6
	return v, nil
}

func (c *cursor) u64() (uint64, error) {
	if c.remaining() < 8 {
		return 0, fmt.Errorf("%w: need 8 bytes at offset %d", ErrTruncated, c.off)
	}
	v := binary.LittleEndian.Uint64(c.b[c.off:])
	c.off += 8
	return v, nil
}

func (c *cursor) take(n int) ([]byte, error) {
	if n < 0 || n > c.remaining() {
		return nil, fmt.Errorf("%w: need %d bytes at offset %d, have %d",
			ErrTruncated, n, c.off, c.remaining())
	}
	v := c.b[c.off : c.off+n]
	c.off += n
	return v, nil
}

func (c *cursor) skip(n int) error {
	_, err := c.take(n)
	return err
}

// packedInt decodes MySQL's length-encoded integer. The 0xfb NULL marker is
// rejected because every use here is a structural length.
func (c *cursor) packedInt() (uint64, error) {
	first, err := c.u8()
	if err != nil {
		return 0, err
	}
	switch first {
	case 0xfb:
		return 0, fmt.Errorf("%w: NULL length marker at offset %d", ErrTruncated, c.off-1)
	case 0xfc:
		v, err := c.u16()
		return uint64(v), err
	case 0xfd:
		if c.remaining() < 3 {
			return 0, fmt.Errorf("%w: need 3 length bytes at offset %d", ErrTruncated, c.off)
		}
		v := uint64(c.b[c.off]) | uint64(c.b[c.off+1])<<8 | uint64(c.b[c.off+2])<<16
		c.off += 3
		return v, nil
	case 0xfe:
		v, err := c.u64()
		return v, err
	case 0xff:
		return 0, fmt.Errorf("binlog: invalid length marker 0xff at offset %d", c.off-1)
	default:
		return uint64(first), nil
	}
}

func intFromUint64(v uint64, what string) (int, error) {
	if v > uint64(math.MaxInt) {
		return 0, fmt.Errorf("%w: %s overflows int", ErrTruncated, what)
	}
	return int(v), nil
}

// lengthPrefixed reads a 1..4-byte little-endian length followed by that many
// bytes. It is used by BLOB/JSON/GEOMETRY row values.
func (c *cursor) lengthPrefixed(prefixBytes int) ([]byte, error) {
	if prefixBytes < 1 || prefixBytes > 4 {
		return nil, fmt.Errorf("%w: invalid length prefix size %d", ErrRows, prefixBytes)
	}
	if c.remaining() < prefixBytes {
		return nil, fmt.Errorf("%w: need %d length bytes at offset %d",
			ErrTruncated, prefixBytes, c.off)
	}
	var n uint64
	for i := 0; i < prefixBytes; i++ {
		n |= uint64(c.b[c.off+i]) << (8 * i)
	}
	c.off += prefixBytes
	size, err := intFromUint64(n, "value length")
	if err != nil {
		return nil, err
	}
	return c.take(size)
}

func (c *cursor) varBytes(prefixBytes int) ([]byte, error) {
	if prefixBytes == 1 {
		n, err := c.u8()
		if err != nil {
			return nil, err
		}
		return c.take(int(n))
	}
	if prefixBytes == 2 {
		n, err := c.u16()
		if err != nil {
			return nil, err
		}
		return c.take(int(n))
	}
	return nil, fmt.Errorf("%w: invalid varint prefix size %d", ErrRows, prefixBytes)
}

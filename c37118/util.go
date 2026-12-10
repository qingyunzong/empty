package c37118

import (
	"encoding/binary"
	"fmt"
	"math"
)

func appendU16(b []byte, v uint16) []byte {
	return append(b, byte(v>>8), byte(v))
}

func appendU32(b []byte, v uint32) []byte {
	return append(b, byte(v>>24), byte(v>>16), byte(v>>8), byte(v))
}

func appendF32(b []byte, v float32) []byte {
	return appendU32(b, math.Float32bits(v))
}

// toI16 converts a raw numeric channel value to its 16-bit signed wire form.
func toI16(v float64) (int16, error) {
	r := math.Round(v)
	if r < math.MinInt16 || r > math.MaxInt16 {
		return 0, fmt.Errorf("c37118: value %v out of int16 range", v)
	}
	return int16(r), nil
}

// toU16 converts a raw numeric channel value to its 16-bit unsigned wire form.
func toU16(v float64) (uint16, error) {
	r := math.Round(v)
	if r < 0 || r > math.MaxUint16 {
		return 0, fmt.Errorf("c37118: value %v out of uint16 range", v)
	}
	return uint16(r), nil
}

// cursor is a bounds-checked reader over a frame payload. Every failed read
// returns an error instead of panicking on out-of-range slices.
type cursor struct {
	b   []byte
	pos int
}

func (c *cursor) remaining() int { return len(c.b) - c.pos }

func (c *cursor) u16() (uint16, error) {
	if c.remaining() < 2 {
		return 0, fmt.Errorf("c37118: payload truncated at offset %d", c.pos)
	}
	v := binary.BigEndian.Uint16(c.b[c.pos:])
	c.pos += 2
	return v, nil
}

func (c *cursor) u32() (uint32, error) {
	if c.remaining() < 4 {
		return 0, fmt.Errorf("c37118: payload truncated at offset %d", c.pos)
	}
	v := binary.BigEndian.Uint32(c.b[c.pos:])
	c.pos += 4
	return v, nil
}

func (c *cursor) f32() (float32, error) {
	v, err := c.u32()
	if err != nil {
		return 0, err
	}
	return math.Float32frombits(v), nil
}

func (c *cursor) bytes(n int) ([]byte, error) {
	if n < 0 || c.remaining() < n {
		return nil, fmt.Errorf("c37118: payload truncated at offset %d", c.pos)
	}
	v := c.b[c.pos : c.pos+n : c.pos+n]
	c.pos += n
	return v, nil
}

package mqtt5

// cursor is a bounded view over a packet body. Every accessor fails with
// ErrTruncated instead of panicking when the frame is exhausted.
type cursor struct {
	buf []byte
	pos int
}

func (c *cursor) remaining() int { return len(c.buf) - c.pos }

func (c *cursor) byte() (byte, error) {
	if c.pos >= len(c.buf) {
		return 0, ErrTruncated
	}
	v := c.buf[c.pos]
	c.pos++
	return v, nil
}

func (c *cursor) u16() (uint16, error) {
	if c.remaining() < 2 {
		return 0, ErrTruncated
	}
	v := uint16(c.buf[c.pos])<<8 | uint16(c.buf[c.pos+1])
	c.pos += 2
	return v, nil
}

func (c *cursor) u32() (uint32, error) {
	if c.remaining() < 4 {
		return 0, ErrTruncated
	}
	v := uint32(c.buf[c.pos])<<24 | uint32(c.buf[c.pos+1])<<16 |
		uint32(c.buf[c.pos+2])<<8 | uint32(c.buf[c.pos+3])
	c.pos += 4
	return v, nil
}

// raw returns the next n bytes without copying.
func (c *cursor) raw(n int) ([]byte, error) {
	if n < 0 || c.remaining() < n {
		return nil, ErrTruncated
	}
	v := c.buf[c.pos : c.pos+n]
	c.pos += n
	return v, nil
}

// binary reads a 16-bit length-prefixed Binary Data field.
func (c *cursor) binary() ([]byte, error) {
	n, err := c.u16()
	if err != nil {
		return nil, err
	}
	return c.raw(int(n))
}

// mqttString reads a 16-bit length-prefixed UTF-8 string and enforces the
// MQTT string rules (no NUL, no surrogates, well-formed UTF-8).
func (c *cursor) mqttString() (string, error) {
	n, err := c.u16()
	if err != nil {
		return "", err
	}
	v, err := c.raw(int(n))
	if err != nil {
		return "", err
	}
	if err := validateMQTTString(v); err != nil {
		return "", err
	}
	return string(v), nil
}

// vbi reads a variable byte integer, enforcing minimal encoding.
func (c *cursor) vbi() (uint32, error) {
	v, n, err := decodeVBI(c.buf[c.pos:])
	if err != nil {
		return 0, err
	}
	c.pos += n
	return v, nil
}

// subCursor returns a bounded cursor spanning the next n bytes. It is used
// so property parsing cannot read past the declared Property Length even
// when the property stream is malformed.
func (c *cursor) subCursor(n int) (*cursor, error) {
	v, err := c.raw(n)
	if err != nil {
		return nil, err
	}
	return &cursor{buf: v}, nil
}

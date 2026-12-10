// Package bgp implements a streaming BGP-4 (RFC 4271) codec for a
// backbone route collector. It decodes OPEN, UPDATE, NOTIFICATION and
// KEEPALIVE messages from a continuous byte stream, tolerating arbitrary
// fragmentation, and rejects malformed input (bad markers, out-of-range
// lengths, oversize prefix bit lengths, duplicate attributes, truncated
// encodings) deterministically without panicking.
package bgp

import (
	"encoding/binary"
	"errors"
	"fmt"
)

const (
	// HeaderLen is the fixed BGP message header size: 16-byte marker,
	// 2-byte length, 1-byte type.
	HeaderLen = 19
	// MaxMessageLen is the RFC 4271 upper bound on a BGP message.
	MaxMessageLen = 4096
	// MinMessageLen is the smallest legal BGP message (KEEPALIVE).
	MinMessageLen = HeaderLen
	// DefaultMaxBuffer bounds the per-session buffering of a Decoder.
	DefaultMaxBuffer = 4 << 20 // 4 MiB
)

// Type is a BGP message type code.
type Type uint8

const (
	OpenMsg         Type = 1
	UpdateMsg       Type = 2
	NotificationMsg Type = 3
	KeepaliveMsg    Type = 4
)

func (t Type) String() string {
	switch t {
	case OpenMsg:
		return "OPEN"
	case UpdateMsg:
		return "UPDATE"
	case NotificationMsg:
		return "NOTIFICATION"
	case KeepaliveMsg:
		return "KEEPALIVE"
	default:
		return fmt.Sprintf("UNKNOWN(%d)", uint8(t))
	}
}

// Sentinel errors. Wrapped with detail via fmt.Errorf("%w: ...").
var (
	ErrMarker         = errors.New("bgp: invalid header marker")
	ErrLength         = errors.New("bgp: invalid message length")
	ErrType           = errors.New("bgp: unknown message type")
	ErrTruncated      = errors.New("bgp: truncated data")
	ErrAttrFlags      = errors.New("bgp: invalid attribute flags")
	ErrAttrLength     = errors.New("bgp: invalid attribute length")
	ErrAttrValue      = errors.New("bgp: invalid attribute value")
	ErrDuplicateAttr  = errors.New("bgp: duplicate path attribute")
	ErrMissingAttr    = errors.New("bgp: missing mandatory path attribute")
	ErrPrefixLen      = errors.New("bgp: invalid prefix bit length")
	ErrBufferOverflow = errors.New("bgp: session buffer limit exceeded")
	ErrTooLarge       = errors.New("bgp: message exceeds maximum size")
)

var marker = [16]byte{
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
}

// Message is a decoded BGP message.
type Message interface {
	Type() Type
	// marshalBody returns the message body (everything after the header).
	marshalBody() ([]byte, error)
}

// Marshal encodes a message with its header. The result is at most
// MaxMessageLen bytes; larger bodies are rejected with ErrTooLarge.
func Marshal(m Message) ([]byte, error) {
	body, err := m.marshalBody()
	if err != nil {
		return nil, err
	}
	ln := HeaderLen + len(body)
	if ln > MaxMessageLen {
		return nil, fmt.Errorf("%w: %d bytes", ErrTooLarge, ln)
	}
	out := make([]byte, ln)
	copy(out, marker[:])
	binary.BigEndian.PutUint16(out[16:18], uint16(ln))
	out[18] = byte(m.Type())
	copy(out[HeaderLen:], body)
	return out, nil
}

// cursor is a bounds-checked reader over a byte slice. The first failed
// read sticks and poisons subsequent reads.
type cursor struct {
	b   []byte
	err error
}

func (c *cursor) take(n int) []byte {
	if c.err != nil {
		return nil
	}
	if n < 0 || len(c.b) < n {
		c.err = fmt.Errorf("%w: need %d bytes, have %d", ErrTruncated, n, len(c.b))
		return nil
	}
	v := c.b[:n]
	c.b = c.b[n:]
	return v
}

func (c *cursor) u8() uint8 {
	b := c.take(1)
	if b == nil {
		return 0
	}
	return b[0]
}

func (c *cursor) u16() uint16 {
	b := c.take(2)
	if b == nil {
		return 0
	}
	return binary.BigEndian.Uint16(b)
}

func (c *cursor) u32() uint32 {
	b := c.take(4)
	if b == nil {
		return 0
	}
	return binary.BigEndian.Uint32(b)
}

func (c *cursor) empty() bool { return len(c.b) == 0 }

func unmarshal(typ Type, body []byte) (Message, error) {
	switch typ {
	case OpenMsg:
		return unmarshalOpen(body)
	case UpdateMsg:
		return unmarshalUpdate(body)
	case NotificationMsg:
		return unmarshalNotification(body)
	case KeepaliveMsg:
		if len(body) != 0 {
			return nil, fmt.Errorf("%w: KEEPALIVE with %d body bytes", ErrLength, len(body))
		}
		return Keepalive{}, nil
	default:
		return nil, fmt.Errorf("%w: %d", ErrType, uint8(typ))
	}
}

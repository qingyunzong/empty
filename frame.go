package wsframe

import (
	"errors"
	"math"
)

const (
	defaultMaxFramePayload   = 1 << 20
	defaultMaxMessagePayload = 4 << 20
	maxControlPayload        = 125
	maxHeaderLength          = 14
)

// Opcode is the four-bit WebSocket frame operation code.
type Opcode byte

const (
	Continuation Opcode = 0x0
	Text         Opcode = 0x1
	Binary       Opcode = 0x2
	Close        Opcode = 0x8
	Ping         Opcode = 0x9
	Pong         Opcode = 0xA
)

func (o Opcode) String() string {
	switch o {
	case Continuation:
		return "continuation"
	case Text:
		return "text"
	case Binary:
		return "binary"
	case Close:
		return "close"
	case Ping:
		return "ping"
	case Pong:
		return "pong"
	default:
		return "reserved"
	}
}

// Direction identifies the masking direction required by the connection role.
type Direction int

const (
	// UnknownDirection rejects construction instead of silently choosing a masking policy.
	UnknownDirection Direction = iota
	// ClientToServer requires every wire frame to carry a masking key.
	ClientToServer
	// ServerToClient rejects masked wire frames.
	ServerToClient
)

// Config contains the immutable limits and masking policy for a connection.
type Config struct {
	Direction         Direction
	MaxFramePayload   int
	MaxMessagePayload int
}

func (c Config) normalized() (Config, error) {
	if c.Direction != ClientToServer && c.Direction != ServerToClient {
		return c, errors.New("wsframe: direction must be ClientToServer or ServerToClient")
	}
	if c.MaxFramePayload < 0 || c.MaxMessagePayload < 0 {
		return c, errors.New("wsframe: size limits must not be negative")
	}
	if c.MaxFramePayload == 0 {
		c.MaxFramePayload = defaultMaxFramePayload
	}
	if c.MaxMessagePayload == 0 {
		c.MaxMessagePayload = defaultMaxMessagePayload
	}
	if c.MaxFramePayload > c.MaxMessagePayload {
		return c, errors.New("wsframe: MaxFramePayload must not exceed MaxMessagePayload")
	}
	if c.MaxFramePayload > math.MaxInt-maxHeaderLength {
		return c, errors.New("wsframe: frame payload limit is too large")
	}
	return c, nil
}

// Frame represents one RFC 6455 frame after direction-specific unmasking.
type Frame struct {
	Fin        bool
	RSV1       bool
	RSV2       bool
	RSV3       bool
	Opcode     Opcode
	Masked     bool
	MaskingKey [4]byte
	Payload    []byte
}

// Message is a fully reassembled text or binary WebSocket message.
type Message struct {
	Type    Opcode
	Payload []byte
}

// EventKind distinguishes control frames from complete reassembled messages.
type EventKind int

const (
	// ControlEvent contains an interleaved close, ping, or pong frame.
	ControlEvent EventKind = iota + 1
	// MessageEvent contains a complete reassembled data message.
	MessageEvent
)

// Event is returned by Reassembler as either a control frame or complete message.
type Event struct {
	Kind    EventKind
	Frame   *Frame
	Message *Message
}

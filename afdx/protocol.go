// Package afdx provides a bounded, streaming codec for encapsulated ARINC 664
// (AFDX) virtual-link traffic.
//
// The package uses a small length-prefixed record framing over a continuous
// byte stream. Multi-frame feeds and arbitrary chunk boundaries are parsed by
// StreamDecoder; Decoder adapts an io.Reader.
package afdx

import (
	"encoding/binary"
	"fmt"
	"math"
)

const (
	// MagicString is the fixed link prefix at the start of every record.
	MagicString = "AFDX"
	// ProtocolVersion is the only supported wire version.
	ProtocolVersion byte = 1
	// HeaderSize is the fixed record header size.
	HeaderSize = 12
	// DefaultMaxPayloadSize is the default bounded avionics payload size.
	DefaultMaxPayloadSize = 1500
	// DefaultDedupWindow is the default number of recent sequence slots kept
	// per virtual link for dual-network redundancy deduplication.
	DefaultDedupWindow = 32
	// DefaultMaxMemory is the default retained-memory budget for one decoder.
	DefaultMaxMemory = 4 << 20
	// DefaultReadChunkSize is the fixed read buffer used by Decoder.
	DefaultReadChunkSize = 4096
)

// Magic is the four-byte link prefix.
var Magic = [4]byte{'A', 'F', 'D', 'X'}

// Channel identifies the redundant AFDX network carrying a copy.
type Channel uint8

const (
	// ChannelA is redundant network A.
	ChannelA Channel = 0
	// ChannelB is redundant network B.
	ChannelB Channel = 1
)

// Valid reports whether c is a supported redundancy channel.
func (c Channel) Valid() bool {
	return c == ChannelA || c == ChannelB
}

// String returns the stable channel name.
func (c Channel) String() string {
	switch c {
	case ChannelA:
		return "A"
	case ChannelB:
		return "B"
	default:
		return fmt.Sprintf("unknown(%d)", byte(c))
	}
}

// Frame is one decoded AFDX virtual-link record.
type Frame struct {
	VLID     uint16
	Sequence uint8
	Channel  Channel
	Payload  []byte
}

// Size returns the complete encoded record size.
func (f *Frame) Size() int {
	if f == nil {
		return HeaderSize
	}
	return HeaderSize + len(f.Payload)
}

// Header is the fixed part of a wire record.
type Header struct {
	Version       byte
	Flags         byte
	VLID          uint16
	Sequence      uint8
	Channel       Channel
	PayloadLength int
}

// AppendFrame appends the canonical big-endian encoding of f to dst and
// returns the resulting slice.
//
// Wire layout, all integers big-endian:
//
//	offset 0  4 bytes  magic "AFDX"
//	offset 4  1 byte   protocol version (1)
//	offset 5  1 byte   reserved flags (0)
//	offset 6  2 bytes  virtual link identifier
//	offset 8  1 byte   AFDX sequence number
//	offset 9  1 byte   redundancy channel (0=A, 1=B)
//	offset 10 2 bytes  payload length
//	offset 12 N bytes  avionics payload
func AppendFrame(dst []byte, frame *Frame) ([]byte, error) {
	if frame == nil {
		return nil, ErrNilFrame
	}
	if !frame.Channel.Valid() {
		return nil, fmt.Errorf("%w: channel=%d", ErrInvalidChannel, byte(frame.Channel))
	}
	if len(frame.Payload) > math.MaxUint16 {
		return nil, fmt.Errorf("%w: payload length %d exceeds uint16", ErrLengthOutOfRange, len(frame.Payload))
	}

	dst = append(dst, Magic[:]...)
	dst = append(dst, ProtocolVersion, 0)
	dst = binary.BigEndian.AppendUint16(dst, frame.VLID)
	dst = append(dst, frame.Sequence, byte(frame.Channel))
	dst = binary.BigEndian.AppendUint16(dst, uint16(len(frame.Payload)))
	dst = append(dst, frame.Payload...)
	return dst, nil
}

// EncodeFrame returns the canonical encoding of frame.
func EncodeFrame(frame *Frame) ([]byte, error) {
	return AppendFrame(nil, frame)
}

// ParseHeader parses and validates the fixed header from b. It requires at
// least HeaderSize bytes; payload availability is checked by DecodeFrame or
// the streaming decoder.
func ParseHeader(b []byte) (Header, error) {
	if len(b) < HeaderSize {
		return Header{}, &DecodeError{
			Kind:   KindTruncated,
			Offset: 0,
			Cause: fmt.Errorf("%w: header requires %d bytes, have %d",
				ErrTruncated, HeaderSize, len(b)),
			Available: len(b),
		}
	}
	if string(b[:MagicSize()]) != MagicString {
		got := append([]byte(nil), b[:4]...)
		return Header{}, &DecodeError{
			Kind:   KindBadPrefix,
			Offset: 0,
			Cause: fmt.Errorf("%w: expected %q, got %02x",
				ErrBadPrefix, MagicString, got),
		}
	}
	if b[4] != ProtocolVersion {
		return Header{}, &DecodeError{
			Kind:   KindUnsupportedVersion,
			Offset: 0,
			Cause:  fmt.Errorf("%w: version=%d", ErrUnsupportedVersion, b[4]),
		}
	}
	if b[5] != 0 {
		return Header{}, &DecodeError{
			Kind:   KindUnsupportedFlags,
			Offset: 0,
			Cause:  fmt.Errorf("%w: flags=0x%02x", ErrUnsupportedFlags, b[5]),
		}
	}
	channel := Channel(b[9])
	if !channel.Valid() {
		return Header{}, &DecodeError{
			Kind:     KindInvalidChannel,
			Offset:   0,
			Cause:    fmt.Errorf("%w: channel=%d", ErrInvalidChannel, byte(channel)),
			Sequence: b[8],
		}
	}

	return Header{
		Version:       b[4],
		Flags:         b[5],
		VLID:          binary.BigEndian.Uint16(b[6:8]),
		Sequence:      b[8],
		Channel:       channel,
		PayloadLength: int(binary.BigEndian.Uint16(b[10:12])),
	}, nil
}

// DecodeFrame decodes the first complete record in b and returns the number of
// consumed bytes. The payload is copied so the returned Frame does not alias b.
func DecodeFrame(b []byte) (*Frame, int, error) {
	header, err := ParseHeader(b)
	if err != nil {
		return nil, 0, err
	}
	frameSize := HeaderSize + header.PayloadLength
	if len(b) < frameSize {
		return nil, 0, &DecodeError{
			Kind:   KindTruncated,
			Offset: 0,
			Cause: fmt.Errorf("%w: record needs %d bytes, have %d",
				ErrTruncated, frameSize, len(b)),
			VLID:           header.VLID,
			Sequence:       header.Sequence,
			DeclaredLength: header.PayloadLength,
			Available:      len(b),
		}
	}

	payload := make([]byte, header.PayloadLength)
	copy(payload, b[HeaderSize:frameSize])
	frame := &Frame{
		VLID:     header.VLID,
		Sequence: header.Sequence,
		Channel:  header.Channel,
		Payload:  payload,
	}
	return frame, frameSize, nil
}

func MagicSize() int { return len(Magic) }

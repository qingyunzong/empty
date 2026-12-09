package coaptcp

import (
	"encoding/binary"
	"fmt"
	"sort"
)

// Token is an opaque CoAP token of at most MaxTokenLen bytes.
type Token []byte

// Option is one CoAP option instance. Number is the absolute option number;
// the wire format carries relative deltas only.
type Option struct {
	Number uint16
	Value  []byte
}

// Options is an ordered collection of options.
type Options []Option

// Message is a decoded RFC 8323 CoAP-over-TCP message. There is no version,
// type or message ID: those fields do not exist in CoAP-over-TCP.
type Message struct {
	Code    Code
	Token   Token
	Options Options
	// Payload is nil for messages without a payload marker. A zero-length
	// payload behind a marker is rejected at parse time.
	Payload []byte
	// HasPayload reports whether a Payload Marker was present.
	HasPayload bool
}

// Code is the 8-bit CoAP code (3-bit class in the high nibble, 5-bit detail).
type Code byte

// Standard CoAP codes.
const (
	CodeEmpty  Code = 0x00
	CodeGET    Code = 0x01
	CodePOST   Code = 0x02
	CodePUT    Code = 0x03
	CodeDELETE Code = 0x04
	CodeFetch  Code = 0x05
	CodePatch  Code = 0x06
	CodeiPATCH Code = 0x07

	CodeCreated      Code = 0x41
	CodeDeleted      Code = 0x42
	CodeValid        Code = 0x43
	CodeChanged      Code = 0x44
	CodeContent      Code = 0x45
	CodeContinue     Code = 0x5F
	CodeBadRequest   Code = 0x80
	CodeUnauthorized Code = 0x81
	CodeNotFound     Code = 0x84
	CodeServerError  Code = 0xA0
)

// Class returns the 3-bit code class (0..7).
func (c Code) Class() int { return int(c >> 5) }

// Detail returns the 5-bit code detail (0..31).
func (c Code) Detail() int { return int(c & 0x1F) }

// IsEmpty reports whether the code is the 0.00 Empty code.
func (c Code) IsEmpty() bool { return c == CodeEmpty }

// validCode enforces RFC 7252 Section 3. Class 0 only permits the Empty code
// 0.00 and request details 1..31; class 7 is reserved; every other class must
// carry a non-zero detail.
func validCode(c Code) bool {
	if c == CodeEmpty {
		return true
	}
	class := c.Class()
	detail := c.Detail()
	// class 7 occupies codes 0xE0..0xFF.
	if class == 7 || (class != 0 && detail == 0) {
		return false
	}
	if class == 0 && detail > 31 {
		return false
	}
	return true
}

// cursor is a bounds-checked reader over a fixed byte window. Every accessor
// returns ErrTruncatedFrame instead of slicing past the end.
type cursor struct {
	buf []byte
	pos int
}

func (c *cursor) remaining() int { return len(c.buf) - c.pos }

func (c *cursor) byte() (byte, error) {
	if c.pos >= len(c.buf) {
		return 0, fmt.Errorf("%w: option header", ErrTruncatedFrame)
	}
	v := c.buf[c.pos]
	c.pos++
	return v, nil
}

func (c *cursor) bytes(n int) ([]byte, error) {
	if n < 0 || c.pos+n > len(c.buf) {
		return nil, fmt.Errorf("%w: need %d bytes at offset %d of %d", ErrTruncatedFrame, n, c.pos, len(c.buf))
	}
	v := c.buf[c.pos : c.pos+n : c.pos+n]
	c.pos += n
	return v, nil
}

// ParseMessage decodes an RFC 8323 frame body: Code, Token (tokenLength comes
// from the frame header), Options and optional Payload.
//
// The returned option values and payload alias body; the token is copied
// because it is small and typically retained independently of the frame. The
// function is stateless and safe for concurrent invocation on distinct (or
// shared, read-only) inputs.
func ParseMessage(body []byte, tokenLength int) (*Message, error) {
	if tokenLength < 0 || tokenLength > MaxTokenLen {
		return nil, fmt.Errorf("%w: TKL=%d", ErrTokenTooLong, tokenLength)
	}
	if len(body) < 1+tokenLength {
		return nil, fmt.Errorf("%w: body shorter than code+token", ErrTruncatedFrame)
	}

	msg := &Message{}
	msg.Code = Code(body[0])
	if !validCode(msg.Code) {
		return nil, fmt.Errorf("%w: 0x%02X", ErrInvalidCode, byte(msg.Code))
	}

	if tokenLength > 0 {
		if msg.Code.IsEmpty() {
			return nil, fmt.Errorf("%w: Empty message carries a %d-byte token", ErrInvalidCode, tokenLength)
		}
		token := make(Token, tokenLength)
		copy(token, body[1:1+tokenLength])
		msg.Token = token
	}

	cur := &cursor{buf: body, pos: 1 + tokenLength}

	var prevNumber uint16
	for cur.remaining() > 0 {
		first, err := cur.byte()
		if err != nil {
			return nil, err
		}
		if first == payloadMarker {
			// The marker terminates options; everything left is payload.
			payload, perr := cur.bytes(cur.remaining())
			if perr != nil {
				return nil, perr
			}
			if len(payload) == 0 {
				// RFC 7252 Section 3: a marker without any payload byte is
				// a message format error.
				return nil, fmt.Errorf("%w: zero-length payload", ErrPayloadMarker)
			}
			msg.HasPayload = true
			msg.Payload = payload
			break
		}

		deltaNibble := first >> 4
		lengthNibble := first & 0x0F

		delta, err := readExtended(cur, deltaNibble, "delta")
		if err != nil {
			return nil, err
		}
		optLen, err := readExtended(cur, lengthNibble, "length")
		if err != nil {
			return nil, err
		}

		number64 := uint64(prevNumber) + uint64(delta)
		if number64 == 0 {
			// Option number 0 is reserved (RFC 7252 Section 12.2).
			return nil, fmt.Errorf("%w: reserved option number 0", ErrInvalidOption)
		}
		if number64 > 0xFFFF {
			return nil, fmt.Errorf("%w: number %d exceeds 65535", ErrInvalidOption, number64)
		}
		number := uint16(number64)
		if number < prevNumber {
			return nil, fmt.Errorf("%w: options not in ascending order at %d", ErrInvalidOption, number)
		}

		value, err := cur.bytes(optLen)
		if err != nil {
			return nil, err
		}
		msg.Options = append(msg.Options, Option{Number: number, Value: value})
		prevNumber = number
	}

	if cur.remaining() != 0 {
		return nil, fmt.Errorf("%w: %d byte(s) left after decode", ErrTrailingBytes, cur.remaining())
	}

	// An Empty message can only be the single Code byte.
	if msg.Code.IsEmpty() && (len(msg.Options) != 0 || msg.HasPayload) {
		return nil, fmt.Errorf("%w: Empty message must have no options or payload", ErrInvalidCode)
	}
	return msg, nil
}

// readExtended decodes a 4-bit option Delta or Length field, including the
// 13 (one-byte) and 14 (two-byte) extensions. Nibble 15 is reserved: in a
// delta/length position it is always an error (the standalone 0xFF marker is
// handled by the caller before reaching here).
func readExtended(cur *cursor, nibble byte, field string) (int, error) {
	switch nibble {
	case 13:
		ext, err := cur.byte()
		if err != nil {
			return 0, err
		}
		return 13 + int(ext), nil
	case 14:
		ext, err := cur.bytes(2)
		if err != nil {
			return 0, err
		}
		return 269 + int(binary.BigEndian.Uint16(ext)), nil
	case 15:
		return 0, fmt.Errorf("%w: reserved %s nibble 15", ErrInvalidOption, field)
	default:
		return int(nibble), nil
	}
}

// Marshal serializes msg into canonical on-wire form: options sorted by
// number, minimal extended nibble encoding, and a Payload Marker emitted only
// when the payload is non-empty.
func Marshal(msg *Message) ([]byte, error) {
	if msg == nil {
		return nil, fmt.Errorf("%w: nil message", ErrInvalidCode)
	}
	if !validCode(msg.Code) {
		return nil, fmt.Errorf("%w: 0x%02X", ErrInvalidCode, byte(msg.Code))
	}
	if len(msg.Token) > MaxTokenLen {
		return nil, fmt.Errorf("%w: TKL=%d", ErrTokenTooLong, len(msg.Token))
	}

	body := make([]byte, 0, 1+len(msg.Token)+estimateOptions(msg.Options)+len(msg.Payload)+1)
	body = append(body, byte(msg.Code))
	body = append(body, msg.Token...)

	// Sort a copy so serialization never mutates the caller's slice.
	ordered := make(Options, len(msg.Options))
	copy(ordered, msg.Options)
	sort.SliceStable(ordered, func(i, j int) bool { return ordered[i].Number < ordered[j].Number })

	var prevNumber uint16
	for _, opt := range ordered {
		if opt.Number == 0 {
			return nil, fmt.Errorf("%w: reserved option number 0", ErrInvalidOption)
		}

		delta := int(opt.Number - prevNumber)
		head, err := appendExtended(nil, delta, len(opt.Value))
		if err != nil {
			return nil, err
		}
		body = append(body, head...)
		body = append(body, opt.Value...)
		prevNumber = opt.Number
	}

	if len(msg.Payload) > 0 {
		body = append(body, payloadMarker)
		body = append(body, msg.Payload...)
	} else if msg.HasPayload {
		// Refuse to emit the malformed empty-payload-marker form.
		return nil, fmt.Errorf("%w: zero-length payload", ErrPayloadMarker)
	}

	if msg.Code.IsEmpty() && (len(msg.Options) != 0 || len(msg.Payload) != 0 || len(msg.Token) != 0) {
		return nil, fmt.Errorf("%w: Empty message must contain only the code", ErrInvalidCode)
	}

	header, err := encodeFrameHeader(len(body), len(msg.Token), 0)
	if err != nil {
		return nil, err
	}
	// encodeFrameHeader leaves the low nibble equal to the token length, which
	// is exactly the required TKL nibble of the first byte.
	return append(header, body...), nil
}

// estimateOptions gives a cheap upper bound for buffer preallocation.
func estimateOptions(opts Options) int {
	n := 0
	for _, opt := range opts {
		n += 3 + len(opt.Value)
	}
	return n
}

// appendExtended encodes a relative Delta and option Length into the option
// header plus 0/1/2 extension bytes, choosing the minimal legal form.
func appendExtended(dst []byte, delta, length int) ([]byte, error) {
	deltaNibble, deltaExt, err := encodeNibble(delta)
	if err != nil {
		return nil, err
	}
	lengthNibble, lengthExt, err := encodeNibble(length)
	if err != nil {
		return nil, err
	}
	dst = append(dst, deltaNibble<<4|lengthNibble)
	dst = append(dst, deltaExt...)
	dst = append(dst, lengthExt...)
	return dst, nil
}

// encodeNibble maps an unsigned value to its RFC 7252 4-bit representation.
// Values above 65804 (269 + 65535) cannot be expressed and are rejected.
func encodeNibble(value int) (nibble byte, ext []byte, err error) {
	switch {
	case value < 0:
		return 0, nil, fmt.Errorf("%w: negative value %d", ErrLengthOverflow, value)
	case value < 13:
		return byte(value), nil, nil
	case value <= 268:
		return 13, []byte{byte(value - 13)}, nil
	case value <= 65804:
		extVal := uint16(value - 269)
		return 14, []byte{byte(extVal >> 8), byte(extVal)}, nil
	default:
		return 0, nil, fmt.Errorf("%w: value %d exceeds option extension range", ErrLengthOverflow, value)
	}
}

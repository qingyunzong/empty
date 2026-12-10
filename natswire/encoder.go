package natswire

import (
	"encoding/json"
	"strconv"
)

// AppendMessage encodes m in NATS wire format and appends it to dst.
// Validation mirrors the Decoder, so any Message accepted here can be
// decoded again byte-for-byte; invalid Messages return an error wrapping
// the matching sentinel and leave dst untouched.
func AppendMessage(dst []byte, m *Message) ([]byte, error) {
	if m == nil {
		return dst, ErrMalformed
	}
	out := dst
	var err error

	switch m.Op {
	case OpConnect, OpInfo:
		if !json.Valid(m.JSON) {
			return dst, ErrInvalidJSON
		}
		out = append(out, m.Op.String()...)
		out = append(out, ' ')
		out = append(out, m.JSON...)
		out = append(out, '\r', '\n')

	case OpPing:
		out = append(out, "PING\r\n"...)
	case OpPong:
		out = append(out, "PONG\r\n"...)
	case OpOK:
		out = append(out, "+OK\r\n"...)

	case OpErr:
		if !isReasonText([]byte(m.ErrText)) {
			return dst, ErrMalformed
		}
		out = append(out, "-ERR '"...)
		out = append(out, m.ErrText...)
		out = append(out, '\'', '\r', '\n')

	case OpSub:
		if !isValidSubSubject([]byte(m.Subject)) ||
			!isValidSubject([]byte(m.Reply)) ||
			!isPrintableToken([]byte(m.SID)) {
			return dst, ErrBadSubject
		}
		out = append(out, "SUB "...)
		out = append(out, m.Subject...)
		out = append(out, ' ')
		out = append(out, m.Reply...)
		out = append(out, ' ')
		out = append(out, m.SID...)
		out = append(out, '\r', '\n')

	case OpUnsub:
		if !isPrintableToken([]byte(m.SID)) {
			return dst, ErrMalformed
		}
		out = append(out, "UNSUB "...)
		out = append(out, m.SID...)
		if m.HasMax {
			if m.MaxMsgs < 0 {
				return dst, ErrNegativeLength
			}
			out = append(out, ' ')
			out = strconv.AppendInt(out, int64(m.MaxMsgs), 10)
		}
		out = append(out, '\r', '\n')

	case OpPub, OpMsg:
		if err = validateDelivery(m, false); err != nil {
			return dst, err
		}
		out = append(out, m.Op.String()...)
		out = append(out, ' ')
		out = append(out, m.Subject...)
		out = append(out, ' ')
		out = append(out, m.Reply...)
		out = append(out, ' ')
		out = strconv.AppendInt(out, int64(len(m.Data)), 10)
		out = append(out, '\r', '\n')
		out = append(out, m.Data...)
		out = append(out, '\r', '\n')

	case OpHPub, OpHMsg:
		if err = validateDelivery(m, true); err != nil {
			return dst, err
		}
		out = append(out, m.Op.String()...)
		out = append(out, ' ')
		out = append(out, m.Subject...)
		out = append(out, ' ')
		out = append(out, m.Reply...)
		out = append(out, ' ')
		out = strconv.AppendInt(out, int64(m.HeaderLen), 10)
		out = append(out, ' ')
		out = strconv.AppendInt(out, int64(len(m.Data)), 10)
		out = append(out, '\r', '\n')
		out = append(out, m.Data...)
		out = append(out, '\r', '\n')

	default:
		return dst, ErrUnknownOperation
	}
	return out, nil
}

// validateDelivery enforces the decoder's delivery rules: valid wildcard
// free subjects, non-negative lengths and, for header frames, a header
// block no larger than the payload it prefixes.
func validateDelivery(m *Message, header bool) error {
	subject := []byte(m.Subject)
	reply := []byte(m.Reply)
	if !isValidSubject(subject) || hasWildcard(subject) || !isValidSubject(reply) {
		return ErrBadSubject
	}
	if m.HeaderLen < 0 || m.TotalLen < 0 {
		return ErrNegativeLength
	}
	if len(m.Data) > maxInt() {
		return ErrPayloadTooLarge
	}
	if header {
		if m.HeaderLen > len(m.Data) {
			return ErrHeaderExceedsTotal
		}
	}
	return nil
}

func maxInt() int { return int(^uint(0) >> 1) }

// Encode returns a freshly allocated wire representation of m.
func Encode(m *Message) ([]byte, error) {
	return AppendMessage(nil, m)

}

// DecodeAll feeds stream to a Decoder using cfg and returns every frame in
// order. It is a convenience for bounded inputs; streaming callers should
// use Decoder.Feed directly. A nil/zero cfg selects DefaultConfig.
func DecodeAll(stream []byte, cfg Config) ([]*Message, error) {
	dec, err := NewDecoder(cfg)
	if err != nil {
		return nil, err
	}
	var frames []*Message
	err = dec.Feed(stream, func(m *Message) {
		frames = append(frames, m.Clone())
	})
	if err != nil {
		return frames, err
	}
	return frames, nil
}

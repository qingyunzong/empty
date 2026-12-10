package mbus

// AppendFrame appends the wire encoding of a frame to dst and returns the
// extended slice. payload holds the checksummed C A [user data] bytes.
//
// The frame type is selected by typ:
//   - FrameControl: payload must be empty; emits E5.
//   - FrameShort:   payload must contain exactly C and A (two bytes).
//   - FrameLong:    payload must contain 3..252 bytes (C A [user data]).
func AppendFrame(dst []byte, typ FrameType, payload []byte) ([]byte, error) {
	switch typ {
	case FrameControl:
		if len(payload) != 0 {
			return dst, ErrLengthRange
		}
		return append(dst, CharSingle), nil

	case FrameShort:
		if len(payload) != 2 {
			return dst, ErrLengthRange
		}
		dst = append(dst, CharStartShort)
		dst = append(dst, payload...)
		dst = append(dst, checksum(payload), CharStop)
		return dst, nil

	case FrameLong:
		n := len(payload)
		if n < MinLongPayload || n > MaxLongPayload {
			return dst, ErrLengthRange
		}
		dst = append(dst, CharStartLong, byte(n), byte(n), CharStartLong)
		dst = append(dst, payload...)
		dst = append(dst, checksum(payload), CharStop)
		return dst, nil

	default:
		return dst, ErrLengthRange
	}
}

// MarshalFrame allocates and returns the wire encoding of a frame.
func MarshalFrame(typ FrameType, payload []byte) ([]byte, error) {
	size := 0
	switch typ {
	case FrameControl:
		size = 1
	case FrameShort:
		size = 5
	case FrameLong:
		if len(payload) < MinLongPayload || len(payload) > MaxLongPayload {
			return nil, ErrLengthRange
		}
		size = 4 + len(payload) + 2
	default:
		return nil, ErrLengthRange
	}
	out := make([]byte, 0, size)
	return AppendFrame(out, typ, payload)
}

// Encoder writes M-Bus frames to an io.Writer using a single bounded buffer.
// An Encoder is not safe for concurrent use; use one Encoder per goroutine
// or synchronize externally.
type Encoder struct {
	w   interface{ Write([]byte) (int, error) }
	buf [MaxLongFrame]byte
}

// NewEncoder wraps w. The argument is typed as a minimal write interface so
// that any io.Writer is accepted without importing io in the hot path.
func NewEncoder(w interface{ Write([]byte) (int, error) }) *Encoder {
	return &Encoder{w: w}
}

// WriteFrame encodes and writes one frame. It performs no heap allocation.
func (e *Encoder) WriteFrame(typ FrameType, payload []byte) error {
	raw, err := AppendFrame(e.buf[:0], typ, payload)
	if err != nil {
		return err
	}
	_, err = e.w.Write(raw)
	return err
}

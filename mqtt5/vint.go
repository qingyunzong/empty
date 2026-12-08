package mqtt5

// MaxVBI is the largest value encodable in an MQTT variable byte integer
// (4 bytes, 28 bits).
const MaxVBI = 1<<28 - 1

// vbiLen returns the minimal number of bytes needed to encode v.
func vbiLen(v uint32) int {
	switch {
	case v <= 0x7F:
		return 1
	case v <= 0x3FFF:
		return 2
	case v <= 0x1FFFFF:
		return 3
	default:
		return 4
	}
}

// appendVBI appends the minimal encoding of v to dst. Values above MaxVBI
// are rejected because they cannot be represented on the wire.
func appendVBI(dst []byte, v uint32) ([]byte, error) {
	if v > MaxVBI {
		return nil, newError(CodeBadPropertyValue, "variable byte integer out of range")
	}
	for {
		b := byte(v & 0x7F)
		v >>= 7
		if v != 0 {
			dst = append(dst, b|0x80)
		} else {
			dst = append(dst, b)
			return dst, nil
		}
	}
}

// decodeVBI reads a variable byte integer from the front of b. It returns
// the value, the number of bytes consumed and an error. ErrTruncated means
// the integer is incomplete and more input may complete it; a 5th
// continuation byte or a non-minimal encoding is a hard protocol error.
func decodeVBI(b []byte) (uint32, int, error) {
	var value uint32
	for i := 0; i < 5; i++ {
		if i >= len(b) {
			return 0, 0, ErrTruncated
		}
		cur := b[i]
		if i == 4 {
			// A continuation bit on the 4th byte demands a 5th byte,
			// which MQTT forbids outright.
			return 0, 0, ErrFiveByteVBI
		}
		value |= uint32(cur&0x7F) << (7 * i)
		if cur&0x80 == 0 {
			// Minimality: any encoding shorter than the natural length
			// must have had its high continuation bits set.
			if i > 0 && value < uint32(1)<<(7*uint(i)) {
				return 0, 0, ErrNonMinimalVBI
			}
			return value, i + 1, nil
		}
	}
	return 0, 0, ErrFiveByteVBI
}

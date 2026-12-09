package chblock

import (
	"encoding/binary"
	"fmt"
)

// MaxVarUIntBytes is the maximum legal length for a uint64 LEB128/VarUInt.
const MaxVarUIntBytes = 10

// DecodeVarUInt decodes a strict unsigned LEB128 VarUInt from p. It returns the
// number of consumed bytes. Inputs longer than ten bytes or a tenth payload
// bit beyond uint64 are rejected instead of producing shifted garbage.
func DecodeVarUInt(p []byte) (uint64, int, error) {
	var value uint64
	for i := 0; i < MaxVarUIntBytes && i < len(p); i++ {
		b := p[i]
		payload := uint64(b & 0x7f)
		if i == MaxVarUIntBytes-1 {
			if b&0x80 != 0 {
				return 0, i + 1, fmt.Errorf("%w: tenth byte has continuation bit", ErrVarUIntTooLong)
			}
			if payload > 1 {
				return 0, i + 1, fmt.Errorf("%w: tenth payload %#x has bits above uint64", ErrVarUIntOverflow, payload)
			}
			value |= payload << 63
			return value, i + 1, nil
		}
		if b&0x80 == 0 {
			value |= payload << (7 * i)
			return value, i + 1, nil
		}
		value |= payload << (7 * i)
	}
	if len(p) >= MaxVarUIntBytes {
		return 0, MaxVarUIntBytes, fmt.Errorf("%w: missing terminator in ten-byte encoding", ErrVarUIntTooLong)
	}
	return 0, len(p), fmt.Errorf("%w: truncated after %d bytes", ErrVarUInt, len(p))
}

// AppendVarUInt appends the minimal unsigned LEB128 encoding of v.
func AppendVarUInt(dst []byte, v uint64) []byte {
	for v >= 0x80 {
		dst = append(dst, byte(v)|0x80)
		v >>= 7
	}
	return append(dst, byte(v))
}

// PutVarUInt writes v in minimal VarUInt form into buf and returns bytes written.
func PutVarUInt(buf []byte, v uint64) int {
	var encoded [MaxVarUIntBytes]byte
	n := binary.PutUvarint(encoded[:], v)
	if n > len(buf) {
		return 0
	}
	copy(buf, encoded[:n])
	return n
}

func appendUintLE(dst []byte, value uint64, width int) []byte {
	var buf [8]byte
	binary.LittleEndian.PutUint64(buf[:], value)
	return append(dst, buf[:width]...)
}

func readUintLE(buf []byte) uint64 {
	switch len(buf) {
	case 1:
		return uint64(buf[0])
	case 2:
		return uint64(binary.LittleEndian.Uint16(buf))
	case 4:
		return uint64(binary.LittleEndian.Uint32(buf))
	case 8:
		return binary.LittleEndian.Uint64(buf)
	default:
		return 0
	}
}

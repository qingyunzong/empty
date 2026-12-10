package amqp

import (
	"time"
	"unicode/utf8"
)

// Unmarshaler is implemented by composites that decode themselves.
type Unmarshaler interface {
	UnmarshalAMQP(List) error
}

// Decode reads exactly one AMQP value from the front of data, returning the
// decoded value and the number of bytes consumed. A malformed encoding
// produces an error and never panics, regardless of the input bytes.
func Decode(data []byte) (value any, n int, err error) {
	return decodeValue(data, 0)
}

func decodeValue(data []byte, depth int) (value any, n int, err error) {
	if depth > maxNesting {
		return nil, 0, codecError("described/container nesting exceeds limit of %d", maxNesting)
	}
	if len(data) == 0 {
		return nil, 0, codecError("truncated value: expected type constructor")
	}
	code := data[0]
	switch code {
	case codeNull:
		return nil, 1, nil
	case codeBoolTrue:
		return true, 1, nil
	case codeBoolFalse:
		return false, 1, nil
	case codeBool:
		if len(data) < 2 {
			return nil, 0, codecError("truncated bool")
		}
		return data[1] != 0, 2, nil
	case codeUByte:
		if len(data) < 2 {
			return nil, 0, codecError("truncated ubyte")
		}
		return UByte(data[1]), 2, nil
	case codeByte:
		if len(data) < 2 {
			return nil, 0, codecError("truncated byte")
		}
		return Byte(data[1]), 2, nil
	case codeUShort:
		if len(data) < 3 {
			return nil, 0, codecError("truncated ushort")
		}
		return UShort(be16(data[1:])), 3, nil
	case codeShort:
		if len(data) < 3 {
			return nil, 0, codecError("truncated short")
		}
		return Short(be16(data[1:])), 3, nil
	case codeUInt0:
		return UInt(0), 1, nil
	case codeUIntSmall:
		if len(data) < 2 {
			return nil, 0, codecError("truncated small uint")
		}
		return UInt(data[1]), 2, nil
	case codeUInt:
		if len(data) < 5 {
			return nil, 0, codecError("truncated uint")
		}
		return UInt(be32(data[1:])), 5, nil
	case codeIntSmall:
		if len(data) < 2 {
			return nil, 0, codecError("truncated small int")
		}
		return Int(int8(data[1])), 2, nil
	case codeInt:
		if len(data) < 5 {
			return nil, 0, codecError("truncated int")
		}
		return Int(int32(be32(data[1:]))), 5, nil
	case codeULong0:
		return ULong(0), 1, nil
	case codeULongSmall:
		if len(data) < 2 {
			return nil, 0, codecError("truncated small ulong")
		}
		return ULong(data[1]), 2, nil
	case codeULong:
		if len(data) < 9 {
			return nil, 0, codecError("truncated ulong")
		}
		return ULong(be64(data[1:])), 9, nil
	case codeLongSmall:
		if len(data) < 2 {
			return nil, 0, codecError("truncated small long")
		}
		return Long(int8(data[1])), 2, nil
	case codeLong:
		if len(data) < 9 {
			return nil, 0, codecError("truncated long")
		}
		return Long(int64(be64(data[1:]))), 9, nil
	case codeFloat:
		if len(data) < 5 {
			return nil, 0, codecError("truncated float")
		}
		return Float(float32fromBits(be32(data[1:]))), 5, nil
	case codeDouble:
		if len(data) < 9 {
			return nil, 0, codecError("truncated double")
		}
		return Double(float64fromBits(be64(data[1:]))), 9, nil
	case codeDecimal32:
		if len(data) < 5 {
			return nil, 0, codecError("truncated decimal32")
		}
		return Decimal32(be32(data[1:])), 5, nil
	case codeDecimal64:
		if len(data) < 9 {
			return nil, 0, codecError("truncated decimal64")
		}
		return Decimal64(be64(data[1:])), 9, nil
	case codeDecimal128:
		if len(data) < 17 {
			return nil, 0, codecError("truncated decimal128")
		}
		var d Decimal128
		copy(d[:], data[1:17])
		return d, 17, nil
	case codeChar:
		if len(data) < 5 {
			return nil, 0, codecError("truncated char")
		}
		return Char(rune(be32(data[1:]))), 5, nil
	case codeTimestamp:
		if len(data) < 9 {
			return nil, 0, codecError("truncated timestamp")
		}
		return Timestamp(time.UnixMilli(int64(be64(data[1:]))).UTC()), 9, nil
	case codeUUID:
		if len(data) < 17 {
			return nil, 0, codecError("truncated uuid")
		}
		var u UUID
		copy(u[:], data[1:17])
		return u, 17, nil
	case codeVbin8, codeStr8, codeSym8:
		return decodeVariable8(data, code)
	case codeVbin32, codeStr32, codeSym32:
		return decodeVariable32(data, code)
	case codeList0:
		return List{}, 1, nil
	case codeList8:
		return decodeList8(data, depth)
	case codeList32:
		return decodeList32(data, depth)
	case codeMap8:
		return decodeMap8(data, depth)
	case codeMap32:
		return decodeMap32(data, depth)
	case codeArray8:
		return decodeArray8(data, depth)
	case codeArray32:
		return decodeArray32(data, depth)
	case codeDescribed:
		return decodeDescribed(data, depth)
	default:
		return nil, 0, codecError("unknown format code 0x%02x", code)
	}
}

func decodeVariable8(data []byte, code byte) (any, int, error) {
	if len(data) < 2 {
		return nil, 0, codecError("truncated variable-width header")
	}
	size := int(data[1])
	if len(data) < 2+size {
		return nil, 0, codecError("variable-width value exceeds available bytes")
	}
	v, err := variableValue(code, data[2:2+size])
	return v, 2 + size, err
}

func decodeVariable32(data []byte, code byte) (any, int, error) {
	if len(data) < 5 {
		return nil, 0, codecError("truncated variable32 header")
	}
	size := int(be32(data[1:]))
	if size > len(data)-5 {
		return nil, 0, codecError("variable32 size %d exceeds available %d bytes", size, len(data)-5)
	}
	v, err := variableValue(code, data[5:5+size])
	return v, 5 + size, err
}

func variableValue(code byte, raw []byte) (any, error) {
	switch code {
	case codeStr8, codeStr32:
		if !utf8.Valid(raw) {
			return nil, codecError("invalid UTF-8 in string value")
		}
		return string(raw), nil
	case codeSym8, codeSym32:
		return Symbol(raw), nil
	default:
		out := make(Binary, len(raw))
		copy(out, raw)
		return out, nil
	}
}

func be16(b []byte) uint16 { return uint16(b[0])<<8 | uint16(b[1]) }
func be32(b []byte) uint32 {
	return uint32(b[0])<<24 | uint32(b[1])<<16 | uint32(b[2])<<8 | uint32(b[3])
}
func be64(b []byte) uint64 {
	return uint64(be32(b[:4]))<<32 | uint64(be32(b[4:8]))
}

package amqp

import (
	"math"
	"time"
)

// Marshaler is implemented by values that own their AMQP wire encoding.
type Marshaler interface {
	MarshalAMQP() ([]byte, error)
}

// Composite is implemented by typed AMQP composite performatives and message
// components. Descriptor returns the spec descriptor code and Fields returns
// the positional field list, with trailing unset fields omitted.
type Composite interface {
	Descriptor() ULong
	Fields() ([]any, error)
}

// Marshal encodes v as a complete AMQP value, appending to dst.
func Marshal(dst []byte, v any) ([]byte, error) {
	return encodeValue(dst, v, 0)
}

// MarshalValue returns the standalone AMQP encoding of v.
func MarshalValue(v any) ([]byte, error) {
	return Marshal(nil, v)
}

func encodeValue(dst []byte, v any, depth int) ([]byte, error) {
	if depth > maxNesting {
		return nil, codecError("described/container nesting exceeds limit of %d", maxNesting)
	}
	if isNilValue(v) {
		return append(dst, codeNull), nil
	}
	switch t := v.(type) {
	case nil:
		return append(dst, codeNull), nil
	case Marshaler:
		raw, err := t.MarshalAMQP()
		if err != nil {
			return nil, err
		}
		return append(dst, raw...), nil
	case Composite:
		return encodeComposite(dst, t, depth)
	case *Described:
		return encodeDescribed(dst, t, depth)
	case Described:
		return encodeDescribed(dst, &t, depth)
	case *Array:
		return encodeArray(dst, t, depth)
	case Map:
		return encodeMap(dst, t, depth)
	case List:
		return encodeList(dst, t, depth)
	case bool:
		if t {
			return append(dst, codeBoolTrue), nil
		}
		return append(dst, codeBoolFalse), nil
	case UByte:
		return append(dst, codeUByte, byte(t)), nil
	case Byte:
		return append(dst, codeByte, byte(t)), nil
	case UShort:
		dst = append(dst, codeUShort, 0, 0)
		putUint(dst[len(dst)-2:], uint64(t), 2)
		return dst, nil
	case Short:
		dst = append(dst, codeShort, 0, 0)
		putUint(dst[len(dst)-2:], uint64(t), 2)
		return dst, nil
	case UInt:
		switch {
		case t == 0:
			return append(dst, codeUInt0), nil
		case t <= 0xff:
			return append(dst, codeUIntSmall, byte(t)), nil
		default:
			dst = append(dst, codeUInt)
			return appendUint(dst, uint64(t), 4), nil
		}
	case Int:
		if t >= 0 && t <= 0xff {
			return append(dst, codeIntSmall, byte(t)), nil
		}
		dst = append(dst, codeInt)
		return appendUint(dst, uint64(t), 4), nil
	case ULong:
		switch {
		case t == 0:
			return append(dst, codeULong0), nil
		case t <= 0xff:
			return append(dst, codeULongSmall, byte(t)), nil
		default:
			dst = append(dst, codeULong)
			return appendUint(dst, uint64(t), 8), nil
		}
	case Long:
		if t >= 0 && t <= 0xff {
			return append(dst, codeLongSmall, byte(t)), nil
		}
		dst = append(dst, codeLong)
		return appendUint(dst, uint64(t), 8), nil
	case Float:
		dst = append(dst, codeFloat)
		return appendUint(dst, uint64(math.Float32bits(float32(t))), 4), nil
	case Double:
		dst = append(dst, codeDouble)
		return appendUint(dst, math.Float64bits(float64(t)), 8), nil
	case Decimal32:
		dst = append(dst, codeDecimal32)
		return appendUint(dst, uint64(t), 4), nil
	case Decimal64:
		dst = append(dst, codeDecimal64)
		return appendUint(dst, uint64(t), 8), nil
	case Decimal128:
		return append(dst, append([]byte{codeDecimal128}, t[:]...)...), nil
	case Char:
		dst = append(dst, codeChar)
		return appendUint(dst, uint64(rune(t)), 4), nil
	case Timestamp:
		dst = append(dst, codeTimestamp)
		return appendUint(dst, uint64(time.Time(t).UnixMilli()), 8), nil
	case UUID:
		return append(dst, append([]byte{codeUUID}, t[:]...)...), nil
	case Binary:
		return encodeBytes(dst, t, codeVbin8, codeVbin32), nil
	case string:
		return encodeBytes(dst, []byte(t), codeStr8, codeStr32), nil
	case Symbol:
		return encodeBytes(dst, []byte(t), codeSym8, codeSym32), nil
	case int:
		dst = append(dst, codeLong)
		return appendUint(dst, uint64(int64(t)), 8), nil
	case int64:
		dst = append(dst, codeLong)
		return appendUint(dst, uint64(t), 8), nil
	case uint64:
		dst = append(dst, codeULong)
		return appendUint(dst, t, 8), nil
	case []byte:
		return encodeBytes(dst, t, codeVbin8, codeVbin32), nil
	default:
		return nil, codecError("unsupported Go type %T for AMQP encoding", v)
	}
}

func encodeBytes(dst, b []byte, code8, code32 byte) []byte {
	if len(b) <= 0xff {
		dst = append(dst, code8, byte(len(b)))
	} else {
		dst = append(dst, code32, 0, 0, 0, 0)
		putUint(dst[len(dst)-4:], uint64(len(b)), 4)
	}
	return append(dst, b...)
}

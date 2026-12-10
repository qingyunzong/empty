package amqp

import (
	"math"
	"time"
)

func float32bits(f Float) uint32    { return math.Float32bits(float32(f)) }
func float64bits(f Double) uint64   { return math.Float64bits(float64(f)) }
func timeToMilli(t Timestamp) int64 { return time.Time(t).UnixMilli() }

func encodeArray(dst []byte, a *Array, depth int) ([]byte, error) {
	if err := a.validate(); err != nil {
		return nil, err
	}
	first := a.Elements[0]
	code, desc, err := elementConstructor(first)
	if err != nil {
		return nil, err
	}

	// The array constructor carries one type code; each element payload is
	// written without its own constructor. Described arrays repeat the 0x00
	// marker and descriptor per element per spec section 1.3.
	var body []byte
	for _, el := range a.Elements {
		if desc != nil {
			body = append(body, codeDescribed)
			body, err = encodeValue(body, desc, depth+1)
			if err != nil {
				return nil, err
			}
			switch c := el.(type) {
			case Composite:
				fields, ferr := c.Fields()
				if ferr != nil {
					return nil, ferr
				}
				if len(fields) == 0 {
					body = append(body, codeList0)
				} else {
					body, err = encodeList(body, List(fields), depth+1)
				}
			case *Described:
				body, err = encodeValue(body, c.Value, depth+1)
			case Described:
				body, err = encodeValue(body, c.Value, depth+1)
			default:
				return nil, codecError("invalid described array element %T", el)
			}
			if err != nil {
				return nil, err
			}
			continue
		}
		body, err = encodeBareValue(body, el, code, depth)
		if err != nil {
			return nil, err
		}
	}

	count := len(a.Elements)
	if len(body)+1 <= 0xff {
		dst = append(dst, codeArray8, byte(len(body)+1), byte(count), constructorByte(code, desc))
	} else {
		dst = append(dst, codeArray32, 0, 0, 0, 0, 0, 0, 0, 0, constructorByte(code, desc))
		putUint(dst[len(dst)-9:], uint64(len(body)+5), 4)
		putUint(dst[len(dst)-5:], uint64(count), 4)
	}
	return append(dst, body...), nil
}

func constructorByte(code byte, desc any) byte {
	if desc != nil {
		return codeDescribed
	}
	return code
}

// encodeBareValue writes an element payload using the array's declared
// constructor, with no per-element constructor byte.
func encodeBareValue(dst []byte, v any, code byte, depth int) ([]byte, error) {
	width := fixedWidth(code)
	if width > 0 {
		var seg []byte
		dst, seg = grow(dst, width)
		if err := writeFixed(seg, v, code); err != nil {
			return nil, err
		}
		return dst, nil
	}
	// Variable-width and container elements still carry their own size.
	full, err := encodeValue(nil, v, depth+1)
	if err != nil {
		return nil, err
	}
	if len(full) == 0 || full[0] != code {
		return nil, codecError("array element does not match declared constructor 0x%02x", code)
	}
	return append(dst, full[1:]...), nil
}

func fixedWidth(code byte) int {
	switch code {
	case codeUByte, codeByte:
		return 1
	case codeUShort, codeShort:
		return 2
	case codeInt, codeUInt, codeFloat, codeChar, codeDecimal32:
		return 4
	case codeLong, codeULong, codeDouble, codeTimestamp, codeDecimal64:
		return 8
	case codeDecimal128, codeUUID:
		return 16
	}
	return 0
}

func writeFixed(dst []byte, v any, code byte) error {
	switch code {
	case codeUByte:
		dst[0] = byte(v.(UByte))
	case codeByte:
		dst[0] = byte(v.(Byte))
	case codeUShort:
		putUint(dst, uint64(v.(UShort)), 2)
	case codeShort:
		putUint(dst, uint64(v.(Short)), 2)
	case codeUInt:
		putUint(dst, uint64(v.(UInt)), 4)
	case codeInt:
		putUint(dst, uint64(v.(Int)), 4)
	case codeULong:
		putUint(dst, uint64(v.(ULong)), 8)
	case codeLong:
		putUint(dst, uint64(v.(Long)), 8)
	case codeFloat:
		putUint(dst, uint64(float32bits(v.(Float))), 4)
	case codeDouble:
		putUint(dst, float64bits(v.(Double)), 8)
	case codeChar:
		putUint(dst, uint64(v.(Char)), 4)
	case codeTimestamp:
		putUint(dst, uint64(timeToMilli(v.(Timestamp))), 8)
	case codeDecimal32:
		putUint(dst, uint64(v.(Decimal32)), 4)
	case codeDecimal64:
		putUint(dst, uint64(v.(Decimal64)), 8)
	case codeUUID:
		u := v.(UUID)
		copy(dst, u[:])
	case codeDecimal128:
		d := v.(Decimal128)
		copy(dst, d[:])
	default:
		return codecError("array constructor 0x%02x is not fixed width", code)
	}
	return nil
}

package zcl

import (
	"fmt"
	"math"
)

// DecodeValue decodes a single attribute value of type t from r, validating
// that the complete value fits within the remaining bytes. It never reads past
// the buffer; truncated or malformed input returns an error and leaves r at an
// in-bounds position.
func DecodeValue(r *Reader, t DataType) (any, error) {
	return decodeValue(r, t, 0)
}

func decodeValue(r *Reader, t DataType, depth int) (any, error) {
	if depth > maxCompositeDepth {
		return nil, ErrNestedTooDeep
	}
	if !t.valid() {
		return nil, fmt.Errorf("%w: 0x%02x", ErrUnknownType, uint8(t))
	}
	if n, ok := t.FixedSize(); ok {
		return decodeFixed(r, t, n)
	}
	switch t {
	case TypeOctetString, TypeCharString:
		return decodeShortString(r, t)
	case TypeLongOctetString, TypeLongCharString:
		return decodeLongString(r, t)
	default:
		return decodeComposite(r, t, depth)
	}
}

func decodeFixed(r *Reader, t DataType, n int) (any, error) {
	if n == 0 { // TypeNoData
		return nil, nil
	}
	if err := r.need(n); err != nil {
		return nil, err
	}
	switch t {
	case TypeBoolean:
		v, err := r.ReadUint8()
		if err != nil {
			return nil, err
		}
		if v > 1 {
			return nil, fmt.Errorf("%w: 0x%02x", ErrBoolValue, v)
		}
		return v == 1, nil
	case TypeInt8, TypeInt16, TypeInt24, TypeInt32, TypeInt40,
		TypeInt48, TypeInt56, TypeInt64:
		raw, err := readUnsigned(r, n)
		if err != nil {
			return nil, err
		}
		return int64(signExtend(raw, uint(n*8))), nil
	case TypeFloat16:
		v, err := r.ReadUint16()
		if err != nil {
			return nil, err
		}
		return Float16(v), nil
	case TypeFloat32:
		v, err := r.ReadUint32()
		if err != nil {
			return nil, err
		}
		return math.Float32frombits(v), nil
	case TypeFloat64:
		v, err := r.ReadUint64()
		if err != nil {
			return nil, err
		}
		return math.Float64frombits(v), nil
	case TypeTimeOfDay:
		b, err := r.Read(4)
		if err != nil {
			return nil, err
		}
		return TimeOfDay{Hour: b[0], Minute: b[1], Second: b[2], Hundredths: b[3]}, nil
	case TypeDate:
		b, err := r.Read(4)
		if err != nil {
			return nil, err
		}
		return Date{Year: b[0], Month: b[1], DayOfMonth: b[2], DayOfWeek: b[3]}, nil
	case TypeUTCTime, TypeBACnetOID:
		return r.ReadUint32()
	case TypeClusterID, TypeAttributeID:
		return r.ReadUint16()
	case TypeIEEEAddress:
		b, err := r.Read(8)
		if err != nil {
			return nil, err
		}
		var addr IEEEAddress
		copy(addr[:], b)
		return addr, nil
	case TypeKey128:
		b, err := r.Read(16)
		if err != nil {
			return nil, err
		}
		var key Key128
		copy(key[:], b)
		return key, nil
	default:
		// Data*, Bitmap*, Uint* and Enum*: unsigned integer in low n bytes.
		return readUnsigned(r, n)
	}
}

func decodeShortString(r *Reader, t DataType) (any, error) {
	start := r.Pos()
	prefix, err := r.ReadUint8()
	if err != nil {
		return nil, err
	}
	if prefix == 0xff {
		return invalidString(t), nil
	}
	if int(prefix) > r.Remaining() {
		r.pos = start
		return nil, ErrTruncated
	}
	data, err := r.Read(int(prefix))
	if err != nil {
		return nil, fmt.Errorf("%w: string needs %d bytes", ErrTruncated, prefix)
	}
	return makeString(t, data), nil
}

func decodeLongString(r *Reader, t DataType) (any, error) {
	start := r.Pos()
	prefix, err := r.ReadUint16()
	if err != nil {
		return nil, err
	}
	if prefix == 0xffff {
		return invalidString(t), nil
	}
	if int(prefix) > r.Remaining() {
		r.pos = start
		return nil, ErrTruncated
	}
	data, err := r.Read(int(prefix))
	if err != nil {
		return nil, fmt.Errorf("%w: long string needs %d bytes", ErrTruncated, prefix)
	}
	return makeString(t, data), nil
}

func invalidString(t DataType) any {
	if t == TypeCharString || t == TypeLongCharString {
		return CharString{Invalid: true}
	}
	return OctetString{Invalid: true}
}

func makeString(t DataType, data []byte) any {
	if t == TypeCharString || t == TypeLongCharString {
		return CharString{Data: string(data)}
	}
	return OctetString{Data: data}
}

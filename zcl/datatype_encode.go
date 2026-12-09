package zcl

import (
	"fmt"
	"math"
)

// EncodeValue appends a single attribute value of type t to w. value must be a
// Go type compatible with t; an incompatible kind or an out-of-range integer
// returns an ErrValue-derived error and leaves w untouched.
func EncodeValue(w *Writer, t DataType, value any) error {
	if !t.valid() {
		return fmt.Errorf("%w: 0x%02x", ErrUnknownType, uint8(t))
	}
	if n, ok := t.FixedSize(); ok {
		return encodeFixed(w, t, n, value)
	}
	switch t {
	case TypeOctetString, TypeCharString:
		return encodeShortString(w, t, value)
	case TypeLongOctetString, TypeLongCharString:
		return encodeLongString(w, t, value)
	default:
		return encodeComposite(w, t, value, 0)
	}
}

func encodeFixed(w *Writer, t DataType, n int, value any) error {
	if n == 0 { // TypeNoData carries no bytes and no value.
		if value != nil {
			return fmt.Errorf("%w: NoData must be nil", ErrValue)
		}
		return nil
	}
	switch t {
	case TypeBoolean:
		b, ok := value.(bool)
		if !ok {
			return fmt.Errorf("%w: boolean needs bool, got %T", ErrValue, value)
		}
		if b {
			w.WriteUint8(1)
		} else {
			w.WriteUint8(0)
		}
		return nil
	case TypeInt8, TypeInt16, TypeInt24, TypeInt32, TypeInt40,
		TypeInt48, TypeInt56, TypeInt64:
		signed, ok := value.(int64)
		if !ok {
			return fmt.Errorf("%w: signed type needs int64, got %T", ErrValue, value)
		}
		bits := uint(n * 8)
		if !fitsSigned(signed, bits) {
			return fmt.Errorf("%w: %d does not fit %d-bit", ErrValue, signed, bits)
		}
		writeUnsigned(w, uint64(signed), n)
		return nil
	case TypeFloat16:
		f, ok := value.(Float16)
		if !ok {
			return fmt.Errorf("%w: float16 needs zcl.Float16, got %T", ErrValue, value)
		}
		w.WriteUint16(uint16(f))
		return nil
	case TypeFloat32:
		f, ok := value.(float32)
		if !ok {
			return fmt.Errorf("%w: float32 needs float32, got %T", ErrValue, value)
		}
		w.WriteUint32(math.Float32bits(f))
		return nil
	case TypeFloat64:
		f, ok := value.(float64)
		if !ok {
			return fmt.Errorf("%w: float64 needs float64, got %T", ErrValue, value)
		}
		w.WriteUint64(math.Float64bits(f))
		return nil
	case TypeTimeOfDay:
		v, ok := value.(TimeOfDay)
		if !ok {
			return fmt.Errorf("%w: needs zcl.TimeOfDay, got %T", ErrValue, value)
		}
		w.Write([]byte{v.Hour, v.Minute, v.Second, v.Hundredths})
		return nil
	case TypeDate:
		v, ok := value.(Date)
		if !ok {
			return fmt.Errorf("%w: needs zcl.Date, got %T", ErrValue, value)
		}
		w.Write([]byte{v.Year, v.Month, v.DayOfMonth, v.DayOfWeek})
		return nil
	case TypeUTCTime, TypeBACnetOID:
		v, ok := value.(uint32)
		if !ok {
			return fmt.Errorf("%w: needs uint32, got %T", ErrValue, value)
		}
		w.WriteUint32(v)
		return nil
	case TypeClusterID, TypeAttributeID:
		v, ok := value.(uint16)
		if !ok {
			return fmt.Errorf("%w: needs uint16, got %T", ErrValue, value)
		}
		w.WriteUint16(v)
		return nil
	case TypeIEEEAddress:
		v, ok := value.(IEEEAddress)
		if !ok {
			return fmt.Errorf("%w: needs zcl.IEEEAddress, got %T", ErrValue, value)
		}
		w.Write(v[:])
		return nil
	case TypeKey128:
		v, ok := value.(Key128)
		if !ok {
			return fmt.Errorf("%w: needs zcl.Key128, got %T", ErrValue, value)
		}
		w.Write(v[:])
		return nil
	default:
		// Data*, Bitmap*, Uint* and Enum*: unsigned integer.
		unsigned, ok := value.(uint64)
		if !ok {
			return fmt.Errorf("%w: unsigned type needs uint64, got %T", ErrValue, value)
		}
		bits := uint(n * 8)
		if bits < 64 && unsigned >= (uint64(1)<<bits) {
			return fmt.Errorf("%w: %d does not fit %d-bit", ErrValue, unsigned, bits)
		}
		writeUnsigned(w, unsigned, n)
		return nil
	}
}

func encodeShortString(w *Writer, t DataType, value any) error {
	switch s := value.(type) {
	case OctetString:
		if s.Invalid {
			w.WriteUint8(0xff)
			return nil
		}
		if len(s.Data) > 0xfe {
			return fmt.Errorf("%w: octet string length %d", ErrLengthOverflow, len(s.Data))
		}
		w.WriteUint8(uint8(len(s.Data)))
		w.Write(s.Data)
		return nil
	case CharString:
		if s.Invalid {
			w.WriteUint8(0xff)
			return nil
		}
		if len(s.Data) > 0xfe {
			return fmt.Errorf("%w: char string length %d", ErrLengthOverflow, len(s.Data))
		}
		w.WriteUint8(uint8(len(s.Data)))
		w.Write([]byte(s.Data))
		return nil
	default:
		return fmt.Errorf("%w: short string needs OctetString/CharString, got %T", ErrValue, value)
	}
}

func encodeLongString(w *Writer, t DataType, value any) error {
	switch s := value.(type) {
	case OctetString:
		if s.Invalid {
			w.WriteUint16(0xffff)
			return nil
		}
		if len(s.Data) > 0xfffe {
			return fmt.Errorf("%w: long octet string length %d", ErrLengthOverflow, len(s.Data))
		}
		w.WriteUint16(uint16(len(s.Data)))
		w.Write(s.Data)
		return nil
	case CharString:
		if s.Invalid {
			w.WriteUint16(0xffff)
			return nil
		}
		if len(s.Data) > 0xfffe {
			return fmt.Errorf("%w: long char string length %d", ErrLengthOverflow, len(s.Data))
		}
		w.WriteUint16(uint16(len(s.Data)))
		w.Write([]byte(s.Data))
		return nil
	default:
		return fmt.Errorf("%w: long string needs OctetString/CharString, got %T", ErrValue, value)
	}
}

func encodeComposite(w *Writer, t DataType, value any, depth int) error {
	if depth > maxCompositeDepth {
		return ErrNestedTooDeep
	}
	comp, ok := value.(Composite)
	if !ok {
		return fmt.Errorf("%w: composite needs zcl.Composite, got %T", ErrValue, value)
	}
	if len(comp.Members) > math.MaxUint16 {
		return fmt.Errorf("%w: composite count %d", ErrLengthOverflow, len(comp.Members))
	}
	w.WriteUint16(uint16(len(comp.Members)))
	if t == TypeArray {
		if !comp.ElementType.valid() {
			return fmt.Errorf("%w: array element 0x%02x", ErrUnknownType, uint8(comp.ElementType))
		}
		w.WriteUint8(uint8(comp.ElementType))
	}
	for _, member := range comp.Members {
		memberType := member.Type
		if t == TypeArray {
			memberType = comp.ElementType
			if member.Type != 0 && member.Type != comp.ElementType {
				return fmt.Errorf("%w: array member type mismatch", ErrValue)
			}
		} else if !memberType.valid() {
			return fmt.Errorf("%w: member 0x%02x", ErrUnknownType, uint8(memberType))
		}
		if t != TypeArray {
			w.WriteUint8(uint8(memberType))
		}
		if err := EncodeValueWithDepth(w, memberType, member.Value, depth+1); err != nil {
			return err
		}
	}
	return nil
}

// EncodeValueWithDepth threads the nesting limit through composite encoding.
func EncodeValueWithDepth(w *Writer, t DataType, value any, depth int) error {
	if depth > maxCompositeDepth {
		return ErrNestedTooDeep
	}
	if _, ok := t.FixedSize(); ok {
		return encodeFixed(w, t, mustSize(t), value)
	}
	switch t {
	case TypeOctetString, TypeCharString:
		return encodeShortString(w, t, value)
	case TypeLongOctetString, TypeLongCharString:
		return encodeLongString(w, t, value)
	default:
		return encodeComposite(w, t, value, depth)
	}
}

func mustSize(t DataType) int {
	n, _ := t.FixedSize()
	return n
}

// writeUnsigned emits the low width bytes of v in little-endian order.
func writeUnsigned(w *Writer, v uint64, width int) {
	for i := 0; i < width; i++ {
		w.WriteUint8(byte(v >> (8 * i)))
	}
}

func fitsSigned(v int64, bits uint) bool {
	if bits >= 64 {
		return true
	}
	limit := int64(1) << (bits - 1)
	return v >= -limit && v < limit
}

package tplcodec

// The accessors below decode little-endian scalars from slices that have
// already been bounds-checked by the decoder. They mirror
// encoding/binary.LittleEndian without going through its interface, keeping
// the hot path inlineable and allocation-free.

func readU16(b []byte) uint16 {
	return uint16(b[0]) | uint16(b[1])<<8
}

func readU32(b []byte) uint32 {
	return uint32(b[0]) | uint32(b[1])<<8 | uint32(b[2])<<16 | uint32(b[3])<<24
}

func readU64(b []byte) uint64 {
	_ = b[7]
	return uint64(b[0]) | uint64(b[1])<<8 | uint64(b[2])<<16 | uint64(b[3])<<24 |
		uint64(b[4])<<32 | uint64(b[5])<<40 | uint64(b[6])<<48 | uint64(b[7])<<56
}

// Scalar reads a fixed field with the correct signedness for its declared
// type. It is meant for Visitor.OnField implementations.
func Scalar(f FieldSpec, data []byte) (uint64, bool) {
	if len(data) == 0 {
		return 0, false
	}
	switch f.Type {
	case TypeU8:
		return uint64(data[0]), true
	case TypeI8:
		return uint64(int64(int8(data[0]))), true
	case TypeU16:
		if len(data) < 2 {
			return 0, false
		}
		return uint64(readU16(data)), true
	case TypeI16:
		if len(data) < 2 {
			return 0, false
		}
		return uint64(int64(int16(readU16(data)))), true
	case TypeU32:
		if len(data) < 4 {
			return 0, false
		}
		return uint64(readU32(data)), true
	case TypeI32:
		if len(data) < 4 {
			return 0, false
		}
		return uint64(int64(int32(readU32(data)))), true
	case TypeU64:
		if len(data) < 8 {
			return 0, false
		}
		return readU64(data), true
	case TypeI64:
		if len(data) < 8 {
			return 0, false
		}
		return readU64(data), true
	case TypeRaw:
		return 0, false
	default:
		return 0, false
	}
}

// IntScalar reads a fixed field and sign-extends the result.
func IntScalar(f FieldSpec, data []byte) (int64, bool) {
	v, ok := Scalar(f, data)
	if !ok {
		return 0, false
	}
	switch f.Type {
	case TypeI8:
		return int64(int8(v)), true
	case TypeI16:
		return int64(int16(v)), true
	case TypeI32:
		return int64(int32(v)), true
	case TypeI64:
		return int64(v), true
	default:
		return int64(v), true
	}
}

// UintScalar reads a fixed field as an unsigned integer.
func UintScalar(f FieldSpec, data []byte) (uint64, bool) {
	return Scalar(f, data)
}

// MaxFieldWidth is the widest supported fixed scalar.
const MaxFieldWidth = 8

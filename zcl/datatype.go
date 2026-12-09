package zcl

// DataType is a ZCL attribute data type identifier (ZCL 7, section 2.5.2).
type DataType uint8

// Assigned attribute data type identifiers.
const (
	TypeNoData  DataType = 0x00
	TypeData8   DataType = 0x08
	TypeData16  DataType = 0x09
	TypeData24  DataType = 0x0a
	TypeData32  DataType = 0x0b
	TypeData40  DataType = 0x0c
	TypeData48  DataType = 0x0d
	TypeData56  DataType = 0x0e
	TypeData64  DataType = 0x0f
	TypeBoolean DataType = 0x10

	TypeBitmap8  DataType = 0x18
	TypeBitmap16 DataType = 0x19
	TypeBitmap24 DataType = 0x1a
	TypeBitmap32 DataType = 0x1b
	TypeBitmap40 DataType = 0x1c
	TypeBitmap48 DataType = 0x1d
	TypeBitmap56 DataType = 0x1e
	TypeBitmap64 DataType = 0x1f

	TypeUint8  DataType = 0x20
	TypeUint16 DataType = 0x21
	TypeUint24 DataType = 0x22
	TypeUint32 DataType = 0x23
	TypeUint40 DataType = 0x24
	TypeUint48 DataType = 0x25
	TypeUint56 DataType = 0x26
	TypeUint64 DataType = 0x27

	TypeInt8  DataType = 0x28
	TypeInt16 DataType = 0x29
	TypeInt24 DataType = 0x2a
	TypeInt32 DataType = 0x2b
	TypeInt40 DataType = 0x2c
	TypeInt48 DataType = 0x2d
	TypeInt56 DataType = 0x2e
	TypeInt64 DataType = 0x2f

	TypeEnum8  DataType = 0x30
	TypeEnum16 DataType = 0x31

	TypeFloat16 DataType = 0x38
	TypeFloat32 DataType = 0x39
	TypeFloat64 DataType = 0x3a

	TypeArray           DataType = 0x40
	TypeOctetString     DataType = 0x41
	TypeCharString      DataType = 0x42
	TypeLongOctetString DataType = 0x43
	TypeLongCharString  DataType = 0x44

	TypeStructure DataType = 0x4c
	TypeSet       DataType = 0x4d
	TypeBag       DataType = 0x4e

	TypeTimeOfDay   DataType = 0xe0
	TypeDate        DataType = 0xe1
	TypeUTCTime     DataType = 0xe2
	TypeClusterID   DataType = 0xe8
	TypeAttributeID DataType = 0xe9
	TypeBACnetOID   DataType = 0xea
	TypeIEEEAddress DataType = 0xf0
	TypeKey128      DataType = 0xf1
)

// maxCompositeDepth bounds recursive decoding of arrays, structures, sets and
// bags so a pathological self-nesting frame cannot exhaust the stack.
const maxCompositeDepth = 32

// TimeOfDay holds the four bytes of a ZCL time-of-day value.
type TimeOfDay struct {
	Hour       uint8
	Minute     uint8
	Second     uint8
	Hundredths uint8
}

// Date holds the four bytes of a ZCL date value.
type Date struct {
	Year       uint8
	Month      uint8
	DayOfMonth uint8
	DayOfWeek  uint8
}

// IEEEAddress is an EUI-64 address.
type IEEEAddress [8]byte

// Key128 is a 128-bit key.
type Key128 [16]byte

// OctetString is a length-prefixed binary string. Invalid mirrors the ZCL
// "invalid value" marker (length prefix 0xff / 0xffff).
type OctetString struct {
	Data    []byte
	Invalid bool
}

// CharString is a length-prefixed character string with an explicit invalid
// marker so an empty string is distinguishable from an invalid one.
type CharString struct {
	Data    string
	Invalid bool
}

// Float16 stores an IEEE 754 binary16 value by its raw bit pattern. Keeping
// the raw pattern makes Decode->Encode byte-exact for every value, including
// NaN payloads; use Float32 and FromFloat32 for arithmetic.
type Float16 uint16

// Float32 converts the binary16 bit pattern to a binary32 value.
func (f Float16) Float32() float32 { return f16tof32(uint16(f)) }

// FromFloat32 rounds a binary32 value to the nearest binary16 value using
// round-to-nearest-even, saturating out-of-range magnitudes to infinity.
func FromFloat32(f float32) Float16 { return Float16(f32tof16(f)) }

// Element is one typed member of a composite attribute value.
type Element struct {
	Type  DataType
	Value any
}

// Composite models array, structure, set and bag values. For arrays,
// ElementType records the homogeneous member type and each Members element
// repeats it; for structures, sets and bags ElementType is zero and every
// member carries its own type.
type Composite struct {
	ElementType DataType
	Members     []Element
}

// FixedSize reports the wire width in bytes for fixed-length types. Variable
// length types return ok == false.
func (t DataType) FixedSize() (n int, ok bool) {
	switch t {
	case TypeNoData:
		return 0, true
	case TypeBoolean, TypeData8, TypeBitmap8, TypeUint8, TypeInt8, TypeEnum8:
		return 1, true
	case TypeData16, TypeBitmap16, TypeUint16, TypeInt16, TypeEnum16,
		TypeClusterID, TypeAttributeID:
		return 2, true
	case TypeData24, TypeBitmap24, TypeUint24, TypeInt24:
		return 3, true
	case TypeData32, TypeBitmap32, TypeUint32, TypeInt32, TypeFloat32,
		TypeUTCTime, TypeBACnetOID, TypeTimeOfDay, TypeDate:
		return 4, true
	case TypeData40, TypeBitmap40, TypeUint40, TypeInt40:
		return 5, true
	case TypeData48, TypeBitmap48, TypeUint48, TypeInt48:
		return 6, true
	case TypeData56, TypeBitmap56, TypeUint56, TypeInt56:
		return 7, true
	case TypeData64, TypeBitmap64, TypeUint64, TypeInt64, TypeFloat64:
		return 8, true
	case TypeFloat16:
		return 2, true
	case TypeIEEEAddress:
		return 8, true
	case TypeKey128:
		return 16, true
	default:
		return 0, false
	}
}

// IsDiscrete reports whether the type is a discrete type. Discrete types never
// hold fractional data and may not use min/max reporting-change fields.
func (t DataType) IsDiscrete() bool {
	switch {
	case t == TypeNoData:
		return true
	case t >= TypeData8 && t <= TypeBoolean: // 0x08..0x10
		return true
	case t >= TypeBitmap8 && t <= TypeBitmap64: // 0x18..0x1f
		return true
	case t >= TypeEnum8 && t <= TypeEnum16: // 0x30..0x31
		return true
	default:
		return false
	}
}

// valid reports whether t is an assigned type identifier.
func (t DataType) valid() bool {
	if _, ok := t.FixedSize(); ok {
		return true
	}
	switch t {
	case TypeOctetString, TypeCharString, TypeLongOctetString, TypeLongCharString,
		TypeArray, TypeStructure, TypeSet, TypeBag:
		return true
	default:
		return false
	}
}

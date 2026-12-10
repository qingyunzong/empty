// Package amqp implements a memory-safe AMQP 1.0 (OASIS AMQP 1.0, ISO/IEC
// 19464) streaming framer and type-system codec.
//
// The decoder is hardened against hostile byte streams: every length and
// element count is validated against the bytes actually present, container
// preallocation is capped by the remaining frame body, nesting depth of
// described types is bounded, and all failure modes are returned as errors
// instead of panicking.
package amqp

import "time"

// AMQP 1.0 format codes (spec section 4.1 / table 1.2).
const (
	codeNull       byte = 0x40
	codeBoolTrue   byte = 0x41
	codeBoolFalse  byte = 0x42
	codeBool       byte = 0x56
	codeUByte      byte = 0x50
	codeByte       byte = 0x51
	codeUShort     byte = 0x60
	codeShort      byte = 0x61
	codeUInt0      byte = 0x43
	codeUIntSmall  byte = 0x52
	codeUInt       byte = 0x70
	codeULong0     byte = 0x44
	codeULongSmall byte = 0x53
	codeULong      byte = 0x80
	codeIntSmall   byte = 0x54
	codeInt        byte = 0x71
	codeLongSmall  byte = 0x55
	codeLong       byte = 0x81
	codeFloat      byte = 0x72
	codeDouble     byte = 0x82
	codeDecimal32  byte = 0x74
	codeDecimal64  byte = 0x83
	codeDecimal128 byte = 0x94
	codeChar       byte = 0x73
	codeTimestamp  byte = 0x84
	codeUUID       byte = 0x98
	codeVbin8      byte = 0xa0
	codeVbin32     byte = 0xb0
	codeStr8       byte = 0xa1
	codeStr32      byte = 0xb1
	codeSym8       byte = 0xa3
	codeSym32      byte = 0xb3
	codeList0      byte = 0x45
	codeList8      byte = 0xc0
	codeList32     byte = 0xd0
	codeMap8       byte = 0xc1
	codeMap32      byte = 0xd1
	codeArray8     byte = 0xe0
	codeArray32    byte = 0xf0
	codeDescribed  byte = 0x00
)

const (
	// maxNesting bounds recursive descent into described types and
	// containers so that a depth bomb (for example a chain of 0x00
	// descriptors) fails fast with an error.
	maxNesting = 128
)

// Scalar AMQP types. Native Go types are used where their semantics match
// (bool, string); named types disambiguate the AMQP width families.
type (
	// UByte is the AMQP unsigned 8-bit integer.
	UByte uint8
	// Byte is the AMQP signed 8-bit integer.
	Byte int8
	// UShort is the AMQP unsigned 16-bit integer.
	UShort uint16
	// Short is the AMQP signed 16-bit integer.
	Short int16
	// UInt is the AMQP unsigned 32-bit integer.
	UInt uint32
	// Int is the AMQP signed 32-bit integer.
	Int int32
	// ULong is the AMQP unsigned 64-bit integer (also used for descriptors).
	ULong uint64
	// Long is the AMQP signed 64-bit integer.
	Long int64
	// Float is the AMQP 32-bit IEEE float.
	Float float32
	// Double is the AMQP 64-bit IEEE float.
	Double float64
	// Char is a UTF-32 code point.
	Char rune
	// Symbol is an AMQP symbolic string (ASCII subset).
	Symbol string
	// Binary is an opaque byte sequence.
	Binary []byte
	// Timestamp is milliseconds since the Unix epoch.
	Timestamp time.Time
	// UUID is an RFC 4122 UUID.
	UUID [16]byte
	// Decimal32 carries the raw IEEE 754 decimal32 encoding.
	Decimal32 uint32
	// Decimal64 carries the raw IEEE 754 decimal64 encoding.
	Decimal64 uint64
	// Decimal128 carries the raw IEEE 754 decimal128 encoding.
	Decimal128 [16]byte
)

// List is an ordered AMQP list of arbitrary values.
type List []any

// Pair is a single key/value entry of an AMQP map.
type Pair struct {
	Key   any
	Value any
}

// Map is an AMQP map represented as an ordered entry list. The ordered
// representation preserves wire order and supports strict duplicate-key
// validation.
type Map []Pair

// NewMap builds a Map from interleaved key/value arguments. It returns an
// error when the argument count is odd or when keys are duplicated.
func NewMap(kv ...any) (Map, error) {
	if len(kv)%2 != 0 {
		return nil, &CodecError{msg: "amqp: NewMap requires an even number of key/value arguments"}
	}
	m := make(Map, 0, len(kv)/2)
	for i := 0; i < len(kv); i += 2 {
		if err := m.add(kv[i], kv[i+1]); err != nil {
			return nil, err
		}
	}
	return m, nil
}

// MustMap is like NewMap but panics on construction error. It is intended
// for compile-time-known, well-formed maps.
func MustMap(kv ...any) Map {
	m, err := NewMap(kv...)
	if err != nil {
		panic(err)
	}
	return m
}

func (m *Map) add(key, value any) error {
	for _, p := range *m {
		if valuesEqual(p.Key, key) {
			return &CodecError{msg: "amqp: duplicate map key"}
		}
	}
	*m = append(*m, Pair{Key: key, Value: value})
	return nil
}

// Add inserts a key/value pair, rejecting duplicate keys.
func (m *Map) Add(key, value any) error { return m.add(key, value) }

// Lookup returns the value associated with key and whether it was present.
func (m Map) Lookup(key any) (any, bool) {
	for _, p := range m {
		if valuesEqual(p.Key, key) {
			return p.Value, true
		}
	}
	return nil, false
}

// Array is an AMQP array. Every element must share the same AMQP type
// constructor; described arrays must additionally share one descriptor.
type Array struct {
	Elements []any
}

// NewArray constructs an array and validates element homogeneity.
func NewArray(elements ...any) (*Array, error) {
	a := &Array{Elements: elements}
	if err := a.validate(); err != nil {
		return nil, err
	}
	return a, nil
}

// MustArray is like NewArray but panics on construction error.
func MustArray(elements ...any) *Array {
	a, err := NewArray(elements...)
	if err != nil {
		panic(err)
	}
	return a
}

func (a *Array) validate() error {
	if len(a.Elements) == 0 {
		return &CodecError{msg: "amqp: cannot encode an empty array: element constructor is unknown"}
	}
	var firstCode byte
	var firstDesc any
	for i, v := range a.Elements {
		code, desc, err := elementConstructor(v)
		if err != nil {
			return err
		}
		if i == 0 {
			firstCode, firstDesc = code, desc
			continue
		}
		if code != firstCode || !valuesEqual(desc, firstDesc) {
			return &CodecError{msg: "amqp: array elements must be homogeneous"}
		}
	}
	return nil
}

// Described is an AMQP described type: a descriptor (ULONG code, SYMBOL or
// otherwise) paired with a value (almost always a List).
type Described struct {
	Descriptor any
	Value      any
}

// CodecError reports a malformed AMQP encoding. All decoder failures are
// returned as CodecError values rather than panics.
type CodecError struct {
	msg string
}

func (e *CodecError) Error() string { return e.msg }

func codecError(format string, args ...any) error {
	return &CodecError{msg: "amqp: " + sprintf(format, args...)}
}

// Package ply implements a streaming, bounded-memory codec for binary PLY
// (Polygon File Format) streams.
//
// The decoder tokenizes a PLY stream into delimited Events without loading
// element blocks into memory. Header layouts are validated before any body
// byte is consumed: declared counts multiplied by property widths are
// overflow-checked, list count fields cannot cross block boundaries
// unnoticed, and the declared byte-order marker governs every multi-byte
// field. Malformed and truncated input is rejected with a non-nil error and
// can never panic. Each Decoder and Encoder owns its own buffers and state,
// so independent streams may be processed concurrently.
package ply

import (
	"encoding/binary"
	"errors"
	"math"
)

// Sentinel errors returned by the codec. Concrete failures wrap one of these
// values, so callers can use errors.Is to classify a rejection.
var (
	// ErrMalformed reports a structurally invalid PLY stream.
	ErrMalformed = errors.New("ply: malformed stream")

	// ErrTruncated reports that the stream ended while more bytes were
	// required by the declared layout.
	ErrTruncated = errors.New("ply: truncated stream")

	// ErrUnsupportedFormat reports a PLY variant the codec does not handle,
	// for example an ASCII PLY stream.
	ErrUnsupportedFormat = errors.New("ply: unsupported format")

	// ErrOverflow reports that a declared count/width product or an encoded
	// value exceeds the representable range.
	ErrOverflow = errors.New("ply: integer overflow in declared layout")

	// ErrClosed reports use of a codec after it has been closed.
	ErrClosed = errors.New("ply: codec is closed")
)

// Format identifies the wire format declared by the PLY header.
type Format uint8

const (
	FormatUnknown Format = iota
	// FormatBinaryLittleEndian is binary_little_endian PLY.
	FormatBinaryLittleEndian
	// FormatBinaryBigEndian is binary_big_endian PLY.
	FormatBinaryBigEndian
)

// String returns the PLY keyword for the format.
func (f Format) String() string {
	switch f {
	case FormatBinaryLittleEndian:
		return "binary_little_endian"
	case FormatBinaryBigEndian:
		return "binary_big_endian"
	default:
		return "unknown"
	}
}

func (f Format) byteOrder() (binary.ByteOrder, bool) {
	switch f {
	case FormatBinaryLittleEndian:
		return binary.LittleEndian, true
	case FormatBinaryBigEndian:
		return binary.BigEndian, true
	default:
		return nil, false
	}
}

// ScalarType is a PLY scalar property type.
type ScalarType uint8

const (
	TypeInvalid ScalarType = iota
	TypeChar               // int8
	TypeUChar              // uint8
	TypeShort              // int16
	TypeUShort             // uint16
	TypeInt                // int32
	TypeUInt               // uint32
	TypeFloat              // float32
	TypeDouble             // float64
)

// Valid reports whether t is a known scalar type.
func (t ScalarType) Valid() bool {
	return t >= TypeChar && t <= TypeDouble
}

// Size returns the wire width in bytes. It returns 0 for TypeInvalid.
func (t ScalarType) Size() int {
	switch t {
	case TypeChar, TypeUChar:
		return 1
	case TypeShort, TypeUShort:
		return 2
	case TypeInt, TypeUInt, TypeFloat:
		return 4
	case TypeDouble:
		return 8
	default:
		return 0
	}
}

// Signed reports whether the type is a signed integer type.
func (t ScalarType) Signed() bool {
	switch t {
	case TypeChar, TypeShort, TypeInt:
		return true
	default:
		return false
	}
}

// String returns the canonical PLY keyword for the type.
func (t ScalarType) String() string {
	switch t {
	case TypeChar:
		return "char"
	case TypeUChar:
		return "uchar"
	case TypeShort:
		return "short"
	case TypeUShort:
		return "ushort"
	case TypeInt:
		return "int"
	case TypeUInt:
		return "uint"
	case TypeFloat:
		return "float"
	case TypeDouble:
		return "double"
	default:
		return "invalid"
	}
}

// Property describes one property of a PLY element.
type Property struct {
	// Name is the property identifier from the header.
	Name string

	// Type is the scalar value type, or the item type for a list.
	Type ScalarType

	// IsList marks a "property list" declaration.
	IsList bool

	// CountType is the integer type of the per-record list length. It is
	// TypeInvalid for scalar properties.
	CountType ScalarType
}

// Element describes one element block in the PLY layout.
type Element struct {
	// Name is the element identifier from the header.
	Name string

	// Count is the declared number of records in the block.
	Count uint64

	// Properties is the ordered per-record property layout.
	Properties []Property
}

// Header is the parsed PLY header.
type Header struct {
	// Format is the declared wire format.
	Format Format

	// Version is the version token from the format line.
	Version string

	// Elements is the ordered list of element blocks.
	Elements []Element

	// Comments holds comment lines in declaration order, without the
	// leading "comment" keyword.
	Comments []string

	// ObjInfo holds obj_info lines in declaration order, without the
	// leading "obj_info" keyword.
	ObjInfo []string
}

// EventKind classifies a streaming decoder event.
type EventKind uint8

const (
	// EventElementStart marks the beginning of an element block.
	EventElementStart EventKind = iota + 1

	// EventElementEnd marks the end of an element block, after all of its
	// records and properties have been delivered.
	EventElementEnd

	// EventScalar carries one scalar property value.
	EventScalar

	// EventListStart carries the list length in Event.Value and the count
	// type in Event.Type.
	EventListStart

	// EventListValue carries one list item value.
	EventListValue

	// EventListEnd marks the end of one list property.
	EventListEnd
)

// String returns a human-readable event name.
func (k EventKind) String() string {
	switch k {
	case EventElementStart:
		return "element_start"
	case EventElementEnd:
		return "element_end"
	case EventScalar:
		return "scalar"
	case EventListStart:
		return "list_start"
	case EventListValue:
		return "list_value"
	case EventListEnd:
		return "list_end"
	default:
		return "unknown"
	}
}

// Event is one delimited token of a PLY stream.
//
// The decoder reuses a single Event value, so the pointed-to struct is only
// valid until the next call to Next.
type Event struct {
	// Kind classifies the event.
	Kind EventKind

	// ElementIndex is the index of the element in Header.Elements.
	ElementIndex int

	// PropertyIndex is the index of the property within the element, or -1
	// for element boundary events.
	PropertyIndex int

	// Type is the scalar type of the carried value. For EventListStart it
	// is the list count type; for boundary events it is TypeInvalid.
	Type ScalarType

	// Value carries the raw zero-extended bits of the scalar, list count,
	// or list item.
	Value uint64
}

// Uint returns the value as an unsigned integer.
func (e Event) Uint() uint64 { return e.Value }

// Int sign-extends the value according to Type and returns it as int64.
func (e Event) Int() int64 {
	switch e.Type.Size() {
	case 1:
		return int64(int8(e.Value))
	case 2:
		return int64(int16(e.Value))
	case 4:
		return int64(int32(e.Value))
	default:
		return int64(e.Value)
	}
}

// Float32 interprets the value as an IEEE-754 float32 bit pattern.
func (e Event) Float32() float32 {
	return math.Float32frombits(uint32(e.Value))
}

// Float64 interprets the value as an IEEE-754 float64 bit pattern.
func (e Event) Float64() float64 {
	return math.Float64frombits(e.Value)
}

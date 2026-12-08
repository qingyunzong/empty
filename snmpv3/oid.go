package snmpv3

import (
	"strconv"
	"strings"
)

// MaxOIDArcs bounds the number of subidentifiers accepted in one OID.
// Real SNMP MIB OIDs are far shorter; the bound keeps malformed inputs
// proportional to their wire size and prevents pathological allocation.
const MaxOIDArcs = 256

// OID is an SNMP OBJECT IDENTIFIER represented as unsigned subidentifiers.
type OID []uint64

// ParseOID parses a dotted decimal OID such as "1.3.6.1.2.1.1.3.0".
func ParseOID(text string) (OID, error) {
	if text == "" {
		return nil, wrapParse("OID", ErrInvalidOID)
	}
	parts := strings.Split(text, ".")
	if len(parts) < 2 || len(parts) > MaxOIDArcs {
		return nil, wrapParse("OID", ErrInvalidOID)
	}

	oid := make(OID, len(parts))
	for i, part := range parts {
		if part == "" || (len(part) > 1 && part[0] == '0') {
			return nil, wrapParse("OID", ErrInvalidOID)
		}
		value, err := strconv.ParseUint(part, 10, 64)
		if err != nil {
			return nil, wrapParse("OID", ErrInvalidOID)
		}
		oid[i] = value
	}
	if oid[0] > 2 || (oid[0] < 2 && oid[1] > 39) {
		return nil, wrapParse("OID", ErrInvalidOID)
	}
	return oid, nil
}

// MustParseOID parses a dotted OID and panics on invalid input. It is intended
// for compile-time-known MIB OIDs in tests and application startup constants.
func MustParseOID(text string) OID {
	oid, err := ParseOID(text)
	if err != nil {
		panic(err)
	}
	return oid
}

// String returns the dotted decimal representation.
func (o OID) String() string {
	if len(o) == 0 {
		return ""
	}
	var builder strings.Builder
	builder.Grow(len(o) * 4)
	builder.WriteString(strconv.FormatUint(o[0], 10))
	for _, arc := range o[1:] {
		builder.WriteByte('.')
		builder.WriteString(strconv.FormatUint(arc, 10))
	}
	return builder.String()
}

// Equal reports whether two OIDs contain identical arcs.
func (o OID) Equal(other OID) bool {
	if len(o) != len(other) {
		return false
	}
	for i := range o {
		if o[i] != other[i] {
			return false
		}
	}
	return true
}

func decodeOID(content []byte) (OID, error) {
	if len(content) == 0 {
		return nil, wrapParse("OID", ErrInvalidOID)
	}

	oid := make(OID, 0, min(MaxOIDArcs+1, len(content)+1))
	pos := 0
	for pos < len(content) {
		groupStart := pos
		var arc uint64
		for {
			if pos >= len(content) {
				return nil, wrapParse("OID", ErrTruncated)
			}
			octet := content[pos]
			pos++
			payload := uint64(octet & 0x7F)
			if arc > (^uint64(0)-payload)/128 {
				return nil, wrapParse("OID", ErrIntegerOverflow)
			}
			arc = arc*128 + payload
			if octet&0x80 == 0 {
				break
			}
			if pos-groupStart > 10 {
				return nil, wrapParse("OID", ErrIntegerOverflow)
			}
		}

		if content[groupStart] == 0x80 {
			return nil, wrapParse("OID", ErrNonCanonicalInteger)
		}
		oid = append(oid, arc)
		if len(oid) > MaxOIDArcs {
			return nil, wrapParse("OID", ErrInvalidOID)
		}
	}

	if len(oid) < 2 {
		return nil, wrapParse("OID", ErrInvalidOID)
	}

	// The first two arcs share one base-128 subidentifier:
	// 0.x occupies [0,39], 1.x occupies [40,79], and 2.y is 80+y.
	var first, second uint64
	switch {
	case oid[0] < 40:
		first = 0
		second = oid[0]
	case oid[0] < 80:
		first = 1
		second = oid[0] - 40
	default:
		first = 2
		second = oid[0] - 80
	}
	oid = append(oid, 0)
	copy(oid[2:], oid[1:len(oid)-1])
	oid[0] = uint64(first)
	oid[1] = uint64(second)
	if len(oid) > MaxOIDArcs {
		return nil, wrapParse("OID", ErrInvalidOID)
	}
	return oid, nil
}

func encodeOIDContent(oid OID) ([]byte, error) {
	if len(oid) < 2 || len(oid) > MaxOIDArcs {
		return nil, wrapParse("OID", ErrInvalidOID)
	}
	if oid[0] > 2 || (oid[0] < 2 && oid[1] > 39) {
		return nil, wrapParse("OID", ErrInvalidOID)
	}

	combined := oid[0]*40 + oid[1]
	content := appendBase128(nil, combined)
	for _, arc := range oid[2:] {
		content = appendBase128(content, arc)
	}
	return content, nil
}

func encodeOIDTLV(oid OID) ([]byte, error) {
	content, err := encodeOIDContent(oid)
	if err != nil {
		return nil, err
	}
	return encodeTLV(tagOID, content), nil
}

func appendBase128(dst []byte, value uint64) []byte {
	if value == 0 {
		return append(dst, 0)
	}

	var encoded [10]byte
	position := len(encoded)
	for value > 0 {
		position--
		encoded[position] = byte(value & 0x7F)
		value >>= 7
	}

	for i := position; i < len(encoded); i++ {
		octet := encoded[i]
		if i < len(encoded)-1 {
			octet |= 0x80
		}
		dst = append(dst, octet)
	}
	return dst
}

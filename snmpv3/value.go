package snmpv3

import (
	"fmt"
	"net"
	"strconv"
)

// ValueType is the exact BER tag of a VarBind value.
type ValueType byte

const (
	ValueInteger        ValueType = tagInteger
	ValueOctetString    ValueType = tagOctetString
	ValueNull           ValueType = tagNull
	ValueOID            ValueType = tagOID
	ValueIPAddress      ValueType = tagIPAddress
	ValueCounter32      ValueType = tagCounter32
	ValueGauge32        ValueType = tagGauge32
	ValueTimeTicks      ValueType = tagTimeTicks
	ValueOpaque         ValueType = tagOpaque
	ValueCounter64      ValueType = tagCounter64
	ValueNoSuchObject   ValueType = tagNoSuchObject
	ValueNoSuchInstance ValueType = tagNoSuchInstance
	ValueEndOfMibView   ValueType = tagEndOfMibView
)

// Value is a decoded SMIv2 VarBind value. The relevant field is selected by
// Type: Int for Integer, Uint for unsigned application types, Bytes for
// strings/IP/Opaque and OID for OBJECT IDENTIFIER.
type Value struct {
	Type  ValueType
	Int   int64
	Uint  uint64
	Bytes []byte
	OID   OID
}

// IntegerValue constructs an Integer32 value.
func IntegerValue(value int64) Value { return Value{Type: ValueInteger, Int: value} }

// OctetStringValue constructs an OCTET STRING value.
func OctetStringValue(value []byte) Value {
	return Value{Type: ValueOctetString, Bytes: value}
}

// NullValue constructs a NULL value.
func NullValue() Value { return Value{Type: ValueNull} }

// OIDValue constructs an OBJECT IDENTIFIER value.
func OIDValue(value OID) Value { return Value{Type: ValueOID, OID: value} }

// IPAddressValue constructs an IpAddress value from four octets.
func IPAddressValue(ip [4]byte) Value {
	return Value{Type: ValueIPAddress, Bytes: append([]byte(nil), ip[:]...)}
}

// Counter32Value constructs a Counter32 value.
func Counter32Value(value uint32) Value { return Value{Type: ValueCounter32, Uint: uint64(value)} }

// Gauge32Value constructs a Gauge32/Unsigned32 value.
func Gauge32Value(value uint32) Value { return Value{Type: ValueGauge32, Uint: uint64(value)} }

// TimeTicksValue constructs a TimeTicks value.
func TimeTicksValue(value uint32) Value { return Value{Type: ValueTimeTicks, Uint: uint64(value)} }

// OpaqueValue constructs an Opaque application-wide value.
func OpaqueValue(value []byte) Value { return Value{Type: ValueOpaque, Bytes: value} }

// Counter64Value constructs a Counter64 value.
func Counter64Value(value uint64) Value { return Value{Type: ValueCounter64, Uint: value} }

// NoSuchObjectValue constructs a noSuchObject exception value.
func NoSuchObjectValue() Value { return Value{Type: ValueNoSuchObject} }

// NoSuchInstanceValue constructs a noSuchInstance exception value.
func NoSuchInstanceValue() Value { return Value{Type: ValueNoSuchInstance} }

// EndOfMibViewValue constructs an endOfMibView exception value.
func EndOfMibViewValue() Value { return Value{Type: ValueEndOfMibView} }

// AsInt64 returns the Integer value.
func (v Value) AsInt64() (int64, bool) {
	if v.Type == ValueInteger {
		return v.Int, true
	}
	return 0, false
}

// AsUint64 returns a Counter32, Gauge32, TimeTicks or Counter64 value.
func (v Value) AsUint64() (uint64, bool) {
	switch v.Type {
	case ValueCounter32, ValueGauge32, ValueTimeTicks, ValueCounter64:
		return v.Uint, true
	default:
		return 0, false
	}
}

// AsBytes returns OCTET STRING, IpAddress or Opaque content.
func (v Value) AsBytes() ([]byte, bool) {
	switch v.Type {
	case ValueOctetString, ValueIPAddress, ValueOpaque:
		return v.Bytes, true
	default:
		return nil, false
	}
}

// AsOID returns an OBJECT IDENTIFIER value.
func (v Value) AsOID() (OID, bool) {
	if v.Type == ValueOID {
		return v.OID, true
	}
	return nil, false
}

// AsIP returns an IPv4 address for an IpAddress value.
func (v Value) AsIP() (net.IP, bool) {
	if v.Type != ValueIPAddress || len(v.Bytes) != 4 {
		return nil, false
	}
	return net.IPv4(v.Bytes[0], v.Bytes[1], v.Bytes[2], v.Bytes[3]), true
}

// String renders a compact human-readable representation.
func (v Value) String() string {
	switch v.Type {
	case ValueInteger:
		return strconv.FormatInt(v.Int, 10)
	case ValueOctetString:
		return "OCTET STRING(" + quoteBytes(v.Bytes) + ")"
	case ValueNull:
		return "NULL"
	case ValueOID:
		return v.OID.String()
	case ValueIPAddress:
		if ip, ok := v.AsIP(); ok {
			return ip.String()
		}
		return "IpAddress(invalid)"
	case ValueCounter32:
		return "Counter32(" + strconv.FormatUint(v.Uint, 10) + ")"
	case ValueGauge32:
		return "Gauge32(" + strconv.FormatUint(v.Uint, 10) + ")"
	case ValueTimeTicks:
		return "TimeTicks(" + strconv.FormatUint(v.Uint, 10) + ")"
	case ValueOpaque:
		return "Opaque(" + quoteBytes(v.Bytes) + ")"
	case ValueCounter64:
		return "Counter64(" + strconv.FormatUint(v.Uint, 10) + ")"
	case ValueNoSuchObject:
		return "noSuchObject"
	case ValueNoSuchInstance:
		return "noSuchInstance"
	case ValueEndOfMibView:
		return "endOfMibView"
	default:
		return fmt.Sprintf("UnknownValue(%#02x)", byte(v.Type))
	}
}

func quoteBytes(value []byte) string {
	if len(value) == 0 {
		return `""`
	}
	if isPrintableASCII(value) {
		return strconv.Quote(string(value))
	}
	return fmt.Sprintf("0x%x", value)
}

func isPrintableASCII(value []byte) bool {
	for _, octet := range value {
		if octet < 0x20 || octet > 0x7e {
			return false
		}
	}
	return true
}

func decodeValue(tag byte, content []byte) (Value, error) {
	return decodeValueWithOID(tag, content, decodeOID)
}

func decodeValueWithOID(tag byte, content []byte, decodeOID OIDDecoder) (Value, error) {
	switch ValueType(tag) {
	case ValueInteger:
		value, err := decodeCanonicalInteger(content)
		if err != nil {
			return Value{}, wrapParse("VarBind value INTEGER", err)
		}
		return Value{Type: ValueInteger, Int: value}, nil

	case ValueOctetString:
		return Value{Type: ValueOctetString, Bytes: content}, nil

	case ValueNull:
		if len(content) != 0 {
			return Value{}, wrapParse("VarBind value NULL", ErrInvalidValue)
		}
		return NullValue(), nil

	case ValueOID:
		oid, err := decodeOID(content)
		if err != nil {
			return Value{}, wrapParse("VarBind value OID", err)
		}
		return OIDValue(oid), nil

	case ValueIPAddress:
		if len(content) != 4 {
			return Value{}, wrapParse("IpAddress", fmtErrorf("%w: expected 4 octets, got %d", ErrInvalidValue, len(content)))
		}
		return Value{Type: ValueIPAddress, Bytes: content}, nil

	case ValueCounter32, ValueGauge32, ValueTimeTicks:
		value, err := decodeUnsignedApplication(content, 32)
		if err != nil {
			return Value{}, wrapParse("SMIv2 unsigned value", err)
		}
		return Value{Type: ValueType(tag), Uint: value}, nil

	case ValueOpaque:
		return OpaqueValue(content), nil

	case ValueCounter64:
		value, err := decodeUnsignedApplication(content, 64)
		if err != nil {
			return Value{}, wrapParse("Counter64", err)
		}
		return Counter64Value(value), nil

	case ValueNoSuchObject, ValueNoSuchInstance, ValueEndOfMibView:
		if len(content) != 0 {
			return Value{}, wrapParse("SNMP exception value", ErrInvalidValue)
		}
		return Value{Type: ValueType(tag)}, nil

	default:
		return Value{}, wrapParse("VarBind value", fmtErrorf("%w: unsupported tag %#02x", ErrInvalidValue, tag))
	}
}

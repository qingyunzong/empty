package stun

import (
	"crypto/hmac"
	"crypto/sha1"
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"net"
)

// Errors returned by the strict parser / verifier.
var (
	ErrShortMessage        = errors.New("stun: message shorter than 20-byte header")
	ErrBadCookie           = errors.New("stun: magic cookie mismatch")
	ErrBadLength           = errors.New("stun: header length inconsistent with buffer")
	ErrBadAttributePadding = errors.New("stun: attribute value not 4-byte aligned")
	ErrAttributeOverflow   = errors.New("stun: attribute length exceeds message bounds")
	ErrUnknownMethod       = errors.New("stun: unknown comprehension-required attribute")
	ErrMissingIntegrity    = errors.New("stun: MESSAGE-INTEGRITY attribute missing")
	ErrBadIntegrity        = errors.New("stun: MESSAGE-INTEGRITY HMAC mismatch")
	ErrBadFingerprint      = errors.New("stun: FINGERPRINT CRC-32 mismatch")
	ErrFingerprintPosition = errors.New("stun: FINGERPRINT must be the final attribute")
	ErrIntegrityPosition   = errors.New("stun: MESSAGE-INTEGRITY must precede FINGERPRINT")
	ErrBadFamily           = errors.New("stun: unsupported address family")
	ErrBadAddressLength    = errors.New("stun: malformed address attribute length")
)

// AddrValue is a parsed MAPPED-ADDRESS-family value.
type AddrValue struct {
	Family byte
	Port   uint16
	IP     net.IP
}

// Attribute is a decoded TLV attribute. Raw retains the value bytes only;
// padding bytes are never included.
type Attribute struct {
	Type uint16
	Raw  []byte
}

// Message is a parsed or constructed STUN message.
type Message struct {
	Method        uint16
	Class         uint16
	TransactionID [12]byte
	Attributes    []Attribute

	// integrityOffset is the attribute-body offset of MESSAGE-INTEGRITY in
	// the original wire buffer; -1 when absent or when constructed locally.
	integrityOffset int
	// fingerprintOffset is the attribute-body offset of FINGERPRINT.
	fingerprintOffset int
	// wire retains the original wire bytes when parsed.
	wire []byte
	// UnknownRequired lists comprehension-required attribute types that the
	// parser does not understand (reported back in UNKNOWN-ATTRIBUTES, 420).
	UnknownRequired []uint16
}

// NewMessage builds an empty message with a fresh transaction ID.
func NewMessage(method, class uint16, txnID [12]byte) *Message {
	return &Message{
		Method:            method,
		Class:             class,
		TransactionID:     txnID,
		integrityOffset:   -1,
		fingerprintOffset: -1,
	}
}

// MessageType encodes method and class into the 14-bit wire type field
// (RFC 8489 §5: class bits are split around the method bits).
func MessageType(method, class uint16) uint16 {
	m := method & 0x0FFF
	c := class & 0x03
	return (m&0x0F80)<<2 | (c&0x02)<<7 | (m&0x0070)<<1 | (c&0x01)<<4 | (m & 0x000F)
}

// DecodeType splits a wire type field into method and class.
func DecodeType(t uint16) (method, class uint16) {
	method = (t&0x3E00)>>2 | (t&0x00E0)>>1 | (t & 0x000F)
	class = ((t >> 7) & 0x02) | ((t >> 4) & 0x01)
	return
}

// IsIndication reports whether the class is Indication.
func (m *Message) IsIndication() bool { return m.Class == ClassIndication }

// Add appends an attribute.
func (m *Message) Add(typ uint16, value []byte) {
	m.Attributes = append(m.Attributes, Attribute{Type: typ, Raw: append([]byte(nil), value...)})
}

// AddString appends a UTF-8 string attribute.
func (m *Message) AddString(typ uint16, value string) { m.Add(typ, []byte(value)) }

// AddUint32 appends a 32-bit integer attribute.
func (m *Message) AddUint32(typ uint16, value uint32) {
	buf := make([]byte, 4)
	binary.BigEndian.PutUint32(buf, value)
	m.Add(typ, buf)
}

// AddBytes appends an opaque value (DATA, RESERVATION-TOKEN, ...).
func (m *Message) AddBytes(typ uint16, value []byte) { m.Add(typ, value) }

// AddAddress appends a plain MAPPED-ADDRESS style attribute.
func (m *Message) AddAddress(typ uint16, addr *AddrValue) {
	m.Add(typ, encodeAddress(addr, false, m.TransactionID))
}

// AddXORAddress appends an XOR-MAPPED-ADDRESS family attribute.
func (m *Message) AddXORAddress(typ uint16, addr *AddrValue) {
	m.Add(typ, encodeAddress(addr, true, m.TransactionID))
}

// AddChannelNumber appends a CHANNEL-NUMBER attribute (number + 2 RFFU bytes).
func (m *Message) AddChannelNumber(number uint16) {
	buf := make([]byte, 4)
	binary.BigEndian.PutUint16(buf, number)
	m.Add(AttrChannelNumber, buf)
}

// AddErrorCode appends an ERROR-CODE attribute.
func (m *Message) AddErrorCode(code int, reason string) {
	class := byte(code / 100)
	number := byte(code % 100)
	buf := make([]byte, 4+len(reason))
	buf[2] = class
	buf[3] = number
	copy(buf[4:], reason)
	m.Add(AttrErrorCode, buf)
}

// Get returns the first attribute of the given type and whether it exists.
func (m *Message) Get(typ uint16) (Attribute, bool) {
	for _, a := range m.Attributes {
		if a.Type == typ {
			return a, true
		}
	}
	return Attribute{}, false
}

// All returns every attribute of the given type.
func (m *Message) All(typ uint16) []Attribute {
	var out []Attribute
	for _, a := range m.Attributes {
		if a.Type == typ {
			out = append(out, a)
		}
	}
	return out
}

// String decodes a string attribute.
func (a Attribute) String() string { return string(a.Raw) }

// Uint32 decodes a 32-bit integer attribute.
func (a Attribute) Uint32() (uint32, error) {
	if len(a.Raw) != 4 {
		return 0, fmt.Errorf("stun: attribute %#x is not 4 bytes", a.Type)
	}
	return binary.BigEndian.Uint32(a.Raw), nil
}

// Address decodes a plain MAPPED-ADDRESS attribute.
func (a Attribute) Address() (*AddrValue, error) { return decodeAddress(a.Raw) }

// XORAddress decodes an XOR-MAPPED-ADDRESS family attribute.
func (a Attribute) XORAddress(txnID [12]byte) (*AddrValue, error) {
	return decodeAddressXOR(a.Raw, txnID)
}

// ErrorCode decodes an ERROR-CODE attribute into numeric code and reason.
func (a Attribute) ErrorCode() (int, string, error) {
	if len(a.Raw) < 4 {
		return 0, "", ErrBadAddressLength
	}
	code := int(a.Raw[2]&0x07)*100 + int(a.Raw[3])
	return code, string(a.Raw[4:]), nil
}

// ChannelNumber decodes a CHANNEL-NUMBER attribute.
func (a Attribute) ChannelNumber() (uint16, error) {
	if len(a.Raw) != 4 {
		return 0, fmt.Errorf("stun: CHANNEL-NUMBER is not 4 bytes")
	}
	return binary.BigEndian.Uint16(a.Raw), nil
}

func encodeAddress(addr *AddrValue, xor bool, txnID [12]byte) []byte {
	family := addr.Family
	isV6 := addr.IP.To4() == nil
	if isV6 {
		family = FamilyIPv6
	} else if family == 0 {
		family = FamilyIPv4
	}
	var ipBytes []byte
	if family == FamilyIPv6 {
		ipBytes = addr.IP.To16()
	} else {
		ipBytes = addr.IP.To4()
	}
	buf := make([]byte, 4+len(ipBytes))
	buf[1] = family
	port := addr.Port
	if xor {
		port ^= uint16(MagicCookie >> 16)
	}
	binary.BigEndian.PutUint16(buf[2:4], port)
	copy(buf[4:], ipBytes)
	if xor {
		xorIP(buf[4:], txnXORMaskWith(family, txnID))
	}
	return buf
}

func decodeAddress(raw []byte) (*AddrValue, error) {
	if len(raw) < 4 {
		return nil, ErrBadAddressLength
	}
	family := raw[1]
	port := binary.BigEndian.Uint16(raw[2:4])
	var ipLen int
	switch family {
	case FamilyIPv4:
		ipLen = net.IPv4len
	case FamilyIPv6:
		ipLen = net.IPv6len
	default:
		return nil, ErrBadFamily
	}
	if len(raw) != 4+ipLen {
		return nil, ErrBadAddressLength
	}
	ip := append(net.IP(nil), raw[4:]...)
	return &AddrValue{Family: family, Port: port, IP: ip}, nil
}

func decodeAddressXOR(raw []byte, txnID [12]byte) (*AddrValue, error) {
	if len(raw) < 4 {
		return nil, ErrBadAddressLength
	}
	family := raw[1]
	port := binary.BigEndian.Uint16(raw[2:4]) ^ uint16(MagicCookie>>16)
	var ipLen int
	switch family {
	case FamilyIPv4:
		ipLen = net.IPv4len
	case FamilyIPv6:
		ipLen = net.IPv6len
	default:
		return nil, ErrBadFamily
	}
	if len(raw) != 4+ipLen {
		return nil, ErrBadAddressLength
	}
	ip := append(net.IP(nil), raw[4:]...)
	xorIP(ip, txnXORMaskWith(family, txnID))
	return &AddrValue{Family: family, Port: port, IP: ip}, nil
}

// txnXORMaskWith builds the per-family XOR mask: cookie (4 bytes) or
// cookie || transaction ID (16 bytes).
func txnXORMaskWith(family byte, txnID [12]byte) []byte {
	mask := make([]byte, 4)
	binary.BigEndian.PutUint32(mask, MagicCookie)
	if family == FamilyIPv6 {
		mask = append(mask, txnID[:]...)
	}
	return mask
}

func xorIP(dst, mask []byte) {
	for i := range dst {
		dst[i] ^= mask[i]
	}
}

// hmacSHA1 computes the long-term-credential HMAC-SHA1.
func hmacSHA1(key, data []byte) []byte {
	mac := hmac.New(sha1.New, key)
	mac.Write(data)
	return mac.Sum(nil)
}

func crc32IEEE(data []byte) uint32 { return crc32.ChecksumIEEE(data) }

func pad4(n int) int { return (n + 3) &^ 3 }

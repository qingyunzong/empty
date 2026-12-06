package stun

import (
	"crypto/hmac"
	"crypto/rand"
	"encoding/binary"
	"errors"
	"fmt"
)

// Frame kind returned by Demux.
const (
	FrameSTUN    = 1
	FrameChannel = 2
)

// ErrNotSTUN is returned when a buffer cannot be a STUN or ChannelData frame.
var ErrNotSTUN = errors.New("stun: buffer is neither a STUN nor a ChannelData frame")

// Unmarshal strictly parses a complete STUN datagram. It validates the fixed
// header, 4-byte attribute alignment and comprehension-required attribute
// bounds. MESSAGE-INTEGRITY and FINGERPRINT are located but only verified on
// demand via VerifyIntegrity / VerifyFingerprint.
func Unmarshal(data []byte) (*Message, error) {
	if len(data) < HeaderSize {
		return nil, ErrShortMessage
	}
	if data[0]>>6 != 0 {
		return nil, ErrNotSTUN
	}
	if binary.BigEndian.Uint32(data[4:8]) != MagicCookie {
		return nil, ErrBadCookie
	}
	bodyLen := int(binary.BigEndian.Uint16(data[2:4]))
	if HeaderSize+bodyLen != len(data) {
		return nil, ErrBadLength
	}

	method, class := DecodeType(binary.BigEndian.Uint16(data[0:2]))
	msg := &Message{
		Method:            method,
		Class:             class,
		integrityOffset:   -1,
		fingerprintOffset: -1,
	}
	copy(msg.TransactionID[:], data[8:20])
	msg.wire = append([]byte(nil), data...)

	var unknownRequired []uint16
	off := HeaderSize
	end := HeaderSize + bodyLen
	for off < end {
		if end-off < 4 {
			return nil, ErrBadLength
		}
		attrType := binary.BigEndian.Uint16(data[off : off+2])
		attrLen := int(binary.BigEndian.Uint16(data[off+2 : off+4]))
		valStart := off + 4
		valEnd := valStart + attrLen
		if valEnd > end {
			return nil, ErrAttributeOverflow
		}
		if attrLen%4 != 0 {
			// STUN values are padded to a 4-byte boundary on the wire.
			if pad4(attrLen)+valStart > end {
				return nil, ErrBadAttributePadding
			}
		}
		msg.Attributes = append(msg.Attributes, Attribute{
			Type: attrType,
			Raw:  append([]byte(nil), data[valStart:valEnd]...),
		})
		switch attrType {
		case AttrMessageIntegrity:
			if attrLen != 20 {
				return nil, fmt.Errorf("stun: MESSAGE-INTEGRITY must be 20 bytes, got %d", attrLen)
			}
			msg.integrityOffset = off - HeaderSize
		case AttrFingerprint:
			if attrLen != 4 {
				return nil, fmt.Errorf("stun: FINGERPRINT must be 4 bytes, got %d", attrLen)
			}
			msg.fingerprintOffset = off - HeaderSize
		default:
			if attrType < AttrOptionalFlag && !isKnownRequired(attrType) {
				unknownRequired = append(unknownRequired, attrType)
			}
		}
		off = valStart + pad4(attrLen)
	}
	if off != end {
		return nil, ErrBadLength
	}

	// FINGERPRINT, when present, must be the very last attribute.
	if msg.fingerprintOffset >= 0 && msg.fingerprintOffset != bodyLen-8 {
		return nil, ErrFingerprintPosition
	}
	// MESSAGE-INTEGRITY must precede FINGERPRINT.
	if msg.integrityOffset >= 0 && msg.fingerprintOffset >= 0 &&
		msg.integrityOffset >= msg.fingerprintOffset {
		return nil, ErrIntegrityPosition
	}
	msg.UnknownRequired = unknownRequired
	return msg, nil
}

func isKnownRequired(typ uint16) bool {
	switch typ {
	case AttrMappedAddress, AttrUsername, AttrMessageIntegrity, AttrErrorCode,
		AttrUnknownAttributes, AttrChannelNumber, AttrLifetime, AttrXORPeerAddress,
		AttrData, AttrRealm, AttrNonce, AttrXORRelayedAddress, AttrEvenPort,
		AttrRequestedTransport, AttrReservationToken, AttrXORMappedAddress:
		return true
	}
	return false
}

// Marshal encodes the message. If integrityKey is non-nil, a
// MESSAGE-INTEGRITY attribute is appended and, when addFingerprint is true, a
// FINGERPRINT attribute follows it. Any pre-existing MESSAGE-INTEGRITY /
// FINGERPRINT attributes in the message are replaced.
func (m *Message) Marshal(integrityKey []byte, addFingerprint bool) ([]byte, error) {
	attrs := make([]Attribute, 0, len(m.Attributes)+2)
	for _, a := range m.Attributes {
		if a.Type == AttrMessageIntegrity || a.Type == AttrFingerprint {
			continue
		}
		attrs = append(attrs, a)
	}

	var body []byte
	for _, a := range attrs {
		body = appendAttr(body, a.Type, a.Raw)
	}

	header := make([]byte, HeaderSize)
	binary.BigEndian.PutUint16(header[0:2], MessageType(m.Method, m.Class))
	binary.BigEndian.PutUint32(header[4:8], MagicCookie)
	copy(header[8:20], m.TransactionID[:])

	if integrityKey == nil {
		binary.BigEndian.PutUint16(header[2:4], uint16(len(body)))
		return append(header, body...), nil
	}

	// MESSAGE-INTEGRITY HMAC is computed over the message up to (but not
	// including) the MI attribute, with the header length adjusted to cover
	// the 24-byte MI TLV (and everything preceding it).
	miLen := len(body) + 24
	binary.BigEndian.PutUint16(header[2:4], uint16(miLen))
	base := append(header, body...)
	mac := hmacSHA1(integrityKey, base)
	withMI := appendAttr(base, AttrMessageIntegrity, mac)

	if !addFingerprint {
		binary.BigEndian.PutUint16(withMI[2:4], uint16(miLen))
		return withMI, nil
	}

	// FINGERPRINT CRC-32 covers everything preceding it, including MI, with
	// the header length adjusted for the final 8-byte FINGERPRINT TLV.
	fpLen := len(withMI) - HeaderSize + 8
	binary.BigEndian.PutUint16(withMI[2:4], uint16(fpLen))
	fp := crc32IEEE(withMI) ^ FingerprintXOR
	fpBuf := make([]byte, 4)
	binary.BigEndian.PutUint32(fpBuf, fp)
	out := appendAttr(withMI, AttrFingerprint, fpBuf)
	return out, nil
}

func appendAttr(dst []byte, typ uint16, value []byte) []byte {
	hdr := make([]byte, 4)
	binary.BigEndian.PutUint16(hdr[0:2], typ)
	binary.BigEndian.PutUint16(hdr[2:4], uint16(len(value)))
	dst = append(dst, hdr...)
	dst = append(dst, value...)
	for pad := pad4(len(value)) - len(value); pad > 0; pad-- {
		dst = append(dst, 0)
	}
	return dst
}

// VerifyIntegrity recomputes the long-term-credential HMAC-SHA1 and compares
// it against the carried MESSAGE-INTEGRITY. FINGERPRINT bytes are excluded
// from the authenticated content per RFC 8489 §14.6.
func (m *Message) VerifyIntegrity(key []byte) error {
	if m.integrityOffset < 0 || m.wire == nil {
		return ErrMissingIntegrity
	}
	// The HMAC input ends immediately before the MESSAGE-INTEGRITY TLV.
	buf := append([]byte(nil), m.wire[:HeaderSize+m.integrityOffset]...)
	// Rewrite the header length so it covers the MI TLV (24 bytes) plus all
	// preceding attributes; FINGERPRINT is excluded from this length.
	miCovered := m.integrityOffset + 24
	binary.BigEndian.PutUint16(buf[2:4], uint16(miCovered))
	want := hmacSHA1(key, buf)
	got := m.wire[HeaderSize+m.integrityOffset+4 : HeaderSize+m.integrityOffset+24]
	if !hmac.Equal(got, want) {
		return ErrBadIntegrity
	}
	return nil
}

// VerifyFingerprint recomputes the CRC-32 FINGERPRINT over every byte up to
// the FINGERPRINT TLV, with the header length adjusted to include it.
func (m *Message) VerifyFingerprint() error {
	if m.fingerprintOffset < 0 || m.wire == nil {
		return ErrBadFingerprint
	}
	buf := append([]byte(nil), m.wire...)
	fpCovered := m.fingerprintOffset + 8
	binary.BigEndian.PutUint16(buf[2:4], uint16(fpCovered))
	want := crc32IEEE(buf[:HeaderSize+m.fingerprintOffset]) ^ FingerprintXOR
	got := binary.BigEndian.Uint32(m.wire[HeaderSize+m.fingerprintOffset+4:])
	if got != want {
		return ErrBadFingerprint
	}
	return nil
}

// HasIntegrity / HasFingerprint report attribute presence.
func (m *Message) HasIntegrity() bool   { return m.integrityOffset >= 0 }
func (m *Message) HasFingerprint() bool { return m.fingerprintOffset >= 0 }

// NewTransactionID returns 96 random bits.
func NewTransactionID() ([12]byte, error) {
	var id [12]byte
	if _, err := rand.Read(id[:]); err != nil {
		return id, err
	}
	return id, nil
}

// ChannelData is a 4-byte framed TURN channel message (RFC 8656 §11.1).
type ChannelData struct {
	Number uint16
	Data   []byte
}

// MarshalChannelData encodes a ChannelData frame; the application data is
// zero-padded to a 4-byte boundary while Length records the unpadded size.
func MarshalChannelData(number uint16, data []byte) []byte {
	out := make([]byte, 4+pad4(len(data)))
	binary.BigEndian.PutUint16(out[0:2], number)
	binary.BigEndian.PutUint16(out[2:4], uint16(len(data)))
	copy(out[4:], data)
	return out
}

// UnmarshalChannelData parses a ChannelData frame, rejecting channel numbers
// outside 0x4000-0x7FFF and inconsistent lengths.
func UnmarshalChannelData(p []byte) (*ChannelData, error) {
	if len(p) < 4 {
		return nil, ErrShortMessage
	}
	number := binary.BigEndian.Uint16(p[0:2])
	if number < MinChannelNumber || number > MaxChannelNumber {
		return nil, fmt.Errorf("stun: channel number %#x outside 0x4000-0x7FFF", number)
	}
	dataLen := int(binary.BigEndian.Uint16(p[2:4]))
	if 4+pad4(dataLen) != len(p) {
		return nil, ErrBadLength
	}
	return &ChannelData{Number: number, Data: append([]byte(nil), p[4:4+dataLen]...)}, nil
}

// Demux classifies a datagram using the two most significant bits of its
// first byte: 00 => STUN message, 01 => ChannelData (RFC 8656 §5).
func Demux(p []byte) (kind int, err error) {
	if len(p) < 1 {
		return 0, ErrNotSTUN
	}
	switch p[0] >> 6 {
	case 0x00:
		return FrameSTUN, nil
	case 0x01:
		return FrameChannel, nil
	default:
		return 0, ErrNotSTUN
	}
}

package smpp

import (
	"encoding/binary"
	"fmt"
)

// ParseTLVs parses a contiguous Optional TLV region. Every declared length is
// checked against the remaining bytes, so a malformed TLV cannot make the
// parser advance outside the PDU.
func ParseTLVs(data []byte) ([]TLV, error) {
	var tlvs []TLV
	for len(data) > 0 {
		if len(data) < 4 {
			return tlvs, fmt.Errorf("%w: %d trailing octet(s)", ErrTLVTruncated, len(data))
		}
		tag := binary.BigEndian.Uint16(data[0:2])
		valueLength := int(binary.BigEndian.Uint16(data[2:4]))
		data = data[4:]
		if valueLength > len(data) {
			return tlvs, fmt.Errorf("%w: tag=0x%04x length=%d remaining=%d",
				ErrTLVLength, tag, valueLength, len(data))
		}
		tlvs = append(tlvs, TLV{Tag: tag, Value: data[:valueLength]})
		data = data[valueLength:]
	}
	return tlvs, nil
}

// AppendTLV appends one big-endian TLV to dst.
func AppendTLV(dst []byte, tlv TLV) ([]byte, error) {
	if len(tlv.Value) > MaxTLVValueLength {
		return nil, fmt.Errorf("%w: tag=0x%04x value length=%d",
			ErrTLVLength, tlv.Tag, len(tlv.Value))
	}
	var header [4]byte
	binary.BigEndian.PutUint16(header[0:2], tlv.Tag)
	binary.BigEndian.PutUint16(header[2:4], uint16(len(tlv.Value)))
	dst = append(dst, header[:]...)
	dst = append(dst, tlv.Value...)
	return dst, nil
}

// EncodeTLV returns the wire encoding of one TLV.
func EncodeTLV(tlv TLV) ([]byte, error) {
	return AppendTLV(nil, tlv)
}

// FindTLV returns the first TLV with tag and true when present.
func FindTLV(tlvs []TLV, tag uint16) (TLV, bool) {
	for _, tlv := range tlvs {
		if tlv.Tag == tag {
			return tlv, true
		}
	}
	return TLV{}, false
}

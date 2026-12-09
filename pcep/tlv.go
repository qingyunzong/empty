package pcep

import "encoding/binary"

// TLV is a PCEP object TLV. Length is the value length; wire padding is
// added to a four-byte boundary and is not included in Length.
type TLV struct {
	Type   uint16
	Length uint16
	Value  []byte
	Raw    []byte
}

// DecodeTLVs strictly walks a PCEP TLV region. Every declared value and its
// alignment padding must remain inside data.
func DecodeTLVs(data []byte) ([]TLV, error) {
	if len(data) == 0 {
		return nil, nil
	}

	tlvs := make([]TLV, 0, 2)
	pos := 0
	for pos < len(data) {
		if len(data)-pos < ObjectHeaderSize {
			return nil, lengthError(CodeInvalidTLV, pos, "tlv-header", ObjectHeaderSize, len(data)-pos, "short TLV header")
		}

		typ := binary.BigEndian.Uint16(data[pos : pos+2])
		valueLength := int(binary.BigEndian.Uint16(data[pos+2 : pos+4]))
		valueStart := pos + 4
		valueEnd := valueStart + valueLength
		if valueEnd > len(data) {
			return nil, lengthError(CodeInvalidTLV, pos+2, "tlv-length", len(data)-pos-4, valueLength, "TLV value exceeds object")
		}

		wireLength := align4(4 + valueLength)
		wireEnd := pos + wireLength
		if wireEnd > len(data) {
			return nil, lengthError(CodeInvalidTLV, pos+2, "tlv-padding", len(data)-pos, wireLength, "TLV alignment padding exceeds object")
		}

		tlvs = append(tlvs, TLV{
			Type:   typ,
			Length: uint16(valueLength),
			Value:  data[valueStart:valueEnd],
			Raw:    data[pos:wireEnd],
		})
		pos = wireEnd
	}
	return tlvs, nil
}

// Marshal encodes the TLV value with RFC 5440 four-byte padding.
func (t TLV) Marshal() []byte {
	wireLength := align4(4 + len(t.Value))
	out := make([]byte, wireLength)
	binary.BigEndian.PutUint16(out[0:2], t.Type)
	binary.BigEndian.PutUint16(out[2:4], uint16(len(t.Value)))
	copy(out[4:], t.Value)
	return out
}

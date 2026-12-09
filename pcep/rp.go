package pcep

import "encoding/binary"

// RP is the RFC 5440 Request Parameters object (class 2, type 1).
type RP struct {
	RequestID              uint32
	Flags                  uint16
	UnsatisfiedConstrained bool
	Reserved               uint16
	TLVs                   []TLV
}

// DecodeRP decodes an RP object body (the bytes after the common object header).
func DecodeRP(body []byte) (*RP, error) {
	if len(body) < 8 {
		return nil, lengthError(CodeShortRP, 0, "rp-body", 8, len(body), "RP fixed body is RP-ID, Flags and Reserved")
	}

	rp := &RP{
		RequestID: binary.BigEndian.Uint32(body[0:4]),
		Flags:     binary.BigEndian.Uint16(body[4:6]),
		Reserved:  binary.BigEndian.Uint16(body[6:8]),
	}
	rp.UnsatisfiedConstrained = rp.Flags&0x0001 != 0

	if len(body) > 8 {
		tlvs, err := DecodeTLVs(body[8:])
		if err != nil {
			return nil, err
		}
		rp.TLVs = tlvs
	}
	return rp, nil
}

// MarshalObject encodes the complete RP object including its common header.
func (r *RP) MarshalObject() ([]byte, error) {
	if r == nil {
		return nil, protocolError(CodeShortRP, -1, "rp", "nil RP object")
	}
	flags := r.Flags
	if r.UnsatisfiedConstrained {
		flags |= 0x0001
	}

	body := make([]byte, 8)
	binary.BigEndian.PutUint32(body[0:4], r.RequestID)
	binary.BigEndian.PutUint16(body[4:6], flags)
	binary.BigEndian.PutUint16(body[6:8], r.Reserved)

	var extra []byte
	for _, tlv := range r.TLVs {
		if len(tlv.Raw) > 0 {
			extra = append(extra, tlv.Raw...)
		} else {
			extra = append(extra, tlv.Marshal()...)
		}
	}
	body = append(body, extra...)
	return wrapObject(ClassRP, ObjectTypeRP, false, false, body)
}

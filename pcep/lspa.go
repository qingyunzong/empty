package pcep

import "encoding/binary"

const (
	lspaLocalProtectionMask       byte = 0x01
	lspaProtectionEnforcementMask byte = 0x02
)

// LSPA is the RFC 5440 LSP Attributes object (class 9, type 1).
type LSPA struct {
	ExcludeAny            uint32
	IncludeAny            uint32
	IncludeAll            uint32
	SetupPriority         uint8
	HoldingPriority       uint8
	Flags                 uint8
	LocalProtection       bool
	ProtectionEnforcement bool
	Reserved              uint8
	TLVs                  []TLV
}

// DecodeLSPA decodes an LSPA object body. The fixed part is three affinity
// words followed by setup/holding priority, flags and reserved bytes.
func DecodeLSPA(body []byte) (*LSPA, error) {
	if len(body) < 16 {
		return nil, lengthError(CodeShortLSPA, 0, "lspa-body", 16, len(body), "LSPA fixed body is sixteen bytes")
	}

	lspa := &LSPA{
		ExcludeAny:      binary.BigEndian.Uint32(body[0:4]),
		IncludeAny:      binary.BigEndian.Uint32(body[4:8]),
		IncludeAll:      binary.BigEndian.Uint32(body[8:12]),
		SetupPriority:   body[12],
		HoldingPriority: body[13],
		Flags:           body[14],
		Reserved:        body[15],
	}
	lspa.LocalProtection = lspa.Flags&lspaLocalProtectionMask != 0
	lspa.ProtectionEnforcement = lspa.Flags&lspaProtectionEnforcementMask != 0

	if lspa.SetupPriority > 7 || lspa.HoldingPriority > 7 {
		return nil, lengthError(CodeInvalidPriority, 12, "priority", 7, int(maxUint8(lspa.SetupPriority, lspa.HoldingPriority)), "setup and holding priorities are in 0..7")
	}

	if len(body) > 16 {
		tlvs, err := DecodeTLVs(body[16:])
		if err != nil {
			return nil, err
		}
		lspa.TLVs = tlvs
	}
	return lspa, nil
}

func maxUint8(a, b uint8) uint8 {
	if a > b {
		return a
	}
	return b
}

// MarshalObject encodes the complete LSPA object including its common header.
func (l *LSPA) MarshalObject() ([]byte, error) {
	if l == nil {
		return nil, protocolError(CodeShortLSPA, -1, "lspa", "nil LSPA object")
	}
	if l.SetupPriority > 7 || l.HoldingPriority > 7 {
		return nil, lengthError(CodeInvalidPriority, -1, "priority", 7, int(l.SetupPriority), "setup and holding priorities are in 0..7")
	}

	body := make([]byte, 16)
	binary.BigEndian.PutUint32(body[0:4], l.ExcludeAny)
	binary.BigEndian.PutUint32(body[4:8], l.IncludeAny)
	binary.BigEndian.PutUint32(body[8:12], l.IncludeAll)
	body[12] = l.SetupPriority
	body[13] = l.HoldingPriority
	body[14] = l.Flags
	if l.LocalProtection {
		body[14] |= lspaLocalProtectionMask
	}
	if l.ProtectionEnforcement {
		body[14] |= lspaProtectionEnforcementMask
	}
	body[15] = l.Reserved

	for _, tlv := range l.TLVs {
		if len(tlv.Raw) > 0 {
			body = append(body, tlv.Raw...)
		} else {
			body = append(body, tlv.Marshal()...)
		}
	}
	return wrapObject(ClassLSPA, ObjectTypeLSPA, false, false, body)
}

package openflow

import "encoding/binary"

// MatchField is one OXM TLV to encode. Mask must be empty for non-maskable
// fields and exactly as long as Value otherwise; it is encoded with the
// hasmask flag set when present.
type MatchField struct {
	Class uint16
	Field uint8
	Value []byte
	Mask  []byte
}

// MarshalMatch serialises OXM fields into a complete, 8-byte aligned
// ofp_match structure suitable for embedding in a message body.
func MarshalMatch(fields []MatchField) ([]byte, error) {
	tlvLen := 0
	for i := range fields {
		fld := &fields[i]
		if len(fld.Value) == 0 || len(fld.Value) > 255 {
			return nil, ErrOXMLength
		}
		if len(fld.Mask) != 0 && len(fld.Mask) != len(fld.Value) {
			return nil, ErrOXMMask
		}
		tlvLen += 4 + len(fld.Value) + len(fld.Mask)
	}
	total := (4 + tlvLen + 7) &^ 7
	out := make([]byte, total)
	binary.BigEndian.PutUint16(out[0:2], MatchTypeOXM)
	binary.BigEndian.PutUint16(out[2:4], uint16(tlvLen))
	off := 4
	for i := range fields {
		fld := &fields[i]
		binary.BigEndian.PutUint16(out[off:off+2], fld.Class)
		hm := (fld.Field << 1) & 0xfe
		if len(fld.Mask) != 0 {
			hm |= 1
		}
		out[off+2] = hm
		out[off+3] = byte(len(fld.Value))
		off += 4
		off += copy(out[off:], fld.Value)
		off += copy(out[off:], fld.Mask)
	}
	// Tail beyond matchLen is already zero, satisfying the alignment padding rule.
	return out, nil
}

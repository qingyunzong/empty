package openflow

import "encoding/binary"

// OpenFlow message type selectors that carry an ofp_match in their body.
const (
	OFPTPacketIn    uint8 = 10
	OFPTFlowRemoved uint8 = 11
	OFPTFlowMod     uint8 = 14

	OFPMPFlow      uint16 = 1
	OFPMPAggregate uint16 = 2
)

type oxmEntry struct {
	length   byte
	maskable bool
}

// oxmStandard is the OF1.3.x OXM class 0x8000 field table indexed by the
// 7-bit field number.
var oxmStandard = map[uint8]oxmEntry{
	0:  {4, false},  // in_port
	1:  {4, false},  // in_phy_port
	2:  {8, true},   // metadata
	3:  {6, true},   // eth_dst
	4:  {6, true},   // eth_src
	5:  {2, false},  // eth_type
	6:  {2, true},   // vlan_vid
	7:  {1, false},  // vlan_pcp
	8:  {1, false},  // ip_dscp
	9:  {1, false},  // ip_ecn
	10: {1, false},  // ip_proto
	11: {4, true},   // ipv4_src
	12: {4, true},   // ipv4_dst
	13: {2, false},  // tcp_src
	14: {2, false},  // tcp_dst
	15: {2, false},  // udp_src
	16: {2, false},  // udp_dst
	17: {2, false},  // sctp_src
	18: {2, false},  // sctp_dst
	19: {1, false},  // icmpv4_type
	20: {1, false},  // icmpv4_code
	21: {2, false},  // arp_op
	22: {4, true},   // arp_spa
	23: {4, true},   // arp_tpa
	24: {6, true},   // arp_sha
	25: {6, true},   // arp_tha
	26: {16, true},  // ipv6_src
	27: {16, true},  // ipv6_dst
	28: {4, true},   // ipv6_flabel
	29: {1, false},  // icmpv6_type
	30: {1, false},  // icmpv6_code
	31: {16, false}, // ipv6_nd_target
	32: {6, false},  // nd_sll
	33: {6, false},  // nd_tll
	34: {4, false},  // mpls_label
	35: {1, false},  // mpls_tc
	36: {1, false},  // mpls_bos
	37: {3, true},   // pbb_isid
	38: {8, true},   // tunnel_id
	39: {2, true},   // ipv6_exthdr
	40: {1, false},  // pbb_uca
}

// OXM is one decoded type-length-value match field. Value and Mask slices alias
// the originating frame and must be copied if retained past Frame.Release.
type OXM struct {
	Class   uint16
	Field   uint8
	HasMask bool
	Value   []byte
	Mask    []byte
}

// MatchOffset reports the body offset of the ofp_match structure for messages
// that carry one. ok is false for message types whose body has no match.
func MatchOffset(msgType uint8) (offset int, ok bool) {
	switch msgType {
	case OFPTPacketIn:
		return 16, true
	case OFPTFlowRemoved:
		return 40, true
	case OFPTFlowMod:
		return 36, true
	default:
		return 0, false
	}
}

// ParseOXM strictly validates an ofp_match area and returns its TLV fields.
// matchArea is the slice beginning at the ofp_match type/length header.
func ParseOXM(matchArea []byte) ([]OXM, error) {
	if err := validateMatch(matchArea, true); err != nil {
		return nil, err
	}
	if len(matchArea) < 4 {
		return nil, ErrBodyTruncated
	}
	ml := int(binary.BigEndian.Uint16(matchArea[2:4]))
	area := matchArea[4 : 4+ml]
	out := make([]OXM, 0, len(area)/8)
	for off := 0; off < len(area); {
		class := binary.BigEndian.Uint16(area[off : off+2])
		fieldHM := area[off+2]
		field := fieldHM >> 1
		hasMask := fieldHM&1 == 1
		flen := int(area[off+3])
		val := area[off+4 : off+4+flen]
		oxm := OXM{Class: class, Field: field, HasMask: hasMask, Value: val}
		if hasMask {
			oxm.Mask = area[off+4+flen : off+4+2*flen]
		}
		out = append(out, oxm)
		off += 4 + flen
		if hasMask {
			off += flen
		}
	}
	return out, nil
}

// validateMatch enforces every structural rule of ofp_match: known type,
// in-bounds length, zero 8-byte alignment padding and well-formed OXM TLVs.
func validateMatch(matchArea []byte, strict bool) error {
	if len(matchArea) < 4 {
		return ErrBodyTruncated
	}
	if binary.BigEndian.Uint16(matchArea[0:2]) != MatchTypeOXM {
		return ErrMatchType
	}
	ml := int(binary.BigEndian.Uint16(matchArea[2:4]))
	if ml < 0 || 4+ml > len(matchArea) {
		return ErrMatchLen
	}
	// ml counts the OXM TLV bytes only; the whole ofp_match (4-byte header
	// plus TLV area) is 8-byte aligned.
	padded := (4 + ml + 7) &^ 7
	if padded > len(matchArea) {
		return ErrMatchLen
	}
	for _, b := range matchArea[4+ml : padded] {
		if b != 0 {
			return ErrMatchLen
		}
	}
	return validateOXM(matchArea[4:4+ml], strict)
}

func validateOXM(area []byte, strict bool) error {
	for off := 0; off < len(area); {
		if off+4 > len(area) {
			return ErrOXMTruncated
		}
		class := binary.BigEndian.Uint16(area[off : off+2])
		fieldHM := area[off+2]
		field := fieldHM >> 1
		hasMask := fieldHM&OXMHasMaskBit != 0
		flen := int(area[off+3])
		if flen == 0 {
			return ErrOXMLength
		}

		// Only after validation is the payload length trusted for indexing.
		payload := flen
		if hasMask {
			payload = 2 * flen
		}
		if off+4+payload > len(area) {
			return ErrOXMTruncated
		}

		// Standard-class fields have a fully specified schema: once bounds are
		// proven, judge canonical length, mask usage and field identity.
		if class == OXMClassOpenFlow {
			entry, known := oxmStandard[field]
			if !known {
				if strict {
					return ErrOXMUnknown
				}
			} else {
				if flen != int(entry.length) {
					return ErrOXMLength
				}
				if hasMask && !entry.maskable {
					return ErrOXMMask
				}
			}
		}
		off += 4 + payload
	}
	return nil
}

// validateFrame performs body-level, never-read-past-end checks. Anomalies are
// attached to the frame; framing itself is already guaranteed by Next.
func (r *Reader) validateFrame(f *Frame) {
	body := f.Body
	switch f.Type {
	case OFPTPacketIn:
		r.checkMatchAt(f, body, 16)
	case OFPTFlowRemoved:
		r.checkMatchAt(f, body, 40)
	case OFPTFlowMod:
		r.checkMatchAt(f, body, 36)
	case OFPTMultipartRequest:
		r.validateMultipartRequest(f, body)
	case OFPTMultipartReply:
		r.validateMultipartReply(f, body)
	}
}

func (r *Reader) checkMatchAt(f *Frame, body []byte, offset int) {
	if len(body) < offset {
		f.setErr(ErrBodyTruncated)
		return
	}
	f.setErr(validateMatch(body[offset:], !r.lenientOXM))
}

func (r *Reader) validateMultipartRequest(f *Frame, body []byte) {
	if len(body) < 8 {
		f.setErr(ErrBodyTruncated)
		return
	}
	mpType := binary.BigEndian.Uint16(body[0:2])
	// Flow and aggregate requests both end with an ofp_match at body offset 32.
	if mpType == OFPMPFlow || mpType == OFPMPAggregate {
		r.checkMatchAt(f, body, 32)
	}
}

func (r *Reader) validateMultipartReply(f *Frame, body []byte) {
	if len(body) < 8 {
		f.setErr(ErrBodyTruncated)
		return
	}
	if binary.BigEndian.Uint16(body[0:2]) != OFPMPFlow {
		return
	}
	p := body[8:]
	for len(p) > 0 {
		if len(p) < 4 {
			f.setErr(ErrBodyTruncated)
			return
		}
		entryLen := int(binary.BigEndian.Uint16(p[0:2]))
		// 32 fixed bytes plus at least the 4-byte match header, 8-aligned.
		if entryLen < 36 || entryLen > len(p) || entryLen%8 != 0 {
			f.setErr(ErrBodyTruncated)
			return
		}
		f.setErr(validateMatch(p[32:entryLen], !r.lenientOXM))
		p = p[entryLen:]
	}
}

func (f *Frame) setErr(err error) {
	if err != nil && f.Err == nil {
		f.Err = err
	}
}

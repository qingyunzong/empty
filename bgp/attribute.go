package bgp

import (
	"encoding/binary"
	"fmt"
)

// Path attribute flags (RFC 4271 section 4.3).
const (
	FlagOptional   uint8 = 0x80
	FlagTransitive uint8 = 0x40
	FlagPartial    uint8 = 0x20
	FlagExtended   uint8 = 0x10
)

// Well-known path attribute type codes.
const (
	AttrOrigin          uint8 = 1
	AttrASPath          uint8 = 2
	AttrNextHop         uint8 = 3
	AttrMED             uint8 = 4
	AttrLocalPref       uint8 = 5
	AttrAtomicAggregate uint8 = 6
	AttrAggregator      uint8 = 7
	AttrCommunities     uint8 = 8
	AttrMPReachNLRI     uint8 = 14
	AttrMPUnreachNLRI   uint8 = 15
)

// PathAttr is one path attribute. Value holds a typed payload:
// Origin, ASPath, NextHop, MED, LocalPref, AtomicAggregate, Aggregator,
// Communities, MPReach, MPUnreach, or RawAttr for unrecognized codes.
type PathAttr struct {
	Flags uint8
	Code  uint8
	Value interface{}
}

type Origin uint8

const (
	OriginIGP        Origin = 0
	OriginEGP        Origin = 1
	OriginIncomplete Origin = 2
)

// ASSegment is one AS_PATH segment (AS_SET, AS_SEQUENCE, or confed).
type ASSegment struct {
	Type uint8
	ASNs []uint32
}

type ASPath []ASSegment

type NextHop [4]byte

type MED uint32

type LocalPref uint32

type AtomicAggregate struct{}

// Aggregator carries the AGGREGATOR attribute; AS is 2- or 4-byte on
// the wire depending on the negotiated ASN capability.
type Aggregator struct {
	AS   uint32
	Addr [4]byte
}

type Communities []uint32

// MPReach is the MP_REACH_NLRI attribute (RFC 4760).
type MPReach struct {
	AFI     uint16
	SAFI    uint8
	NextHop []byte
	NLRI    []Prefix
}

// MPUnreach is the MP_UNREACH_NLRI attribute (RFC 4760).
type MPUnreach struct {
	AFI       uint16
	SAFI      uint8
	Withdrawn []Prefix
}

// RawAttr preserves an unrecognized attribute verbatim.
type RawAttr []byte

// parseAttributes decodes a path-attribute block, rejecting truncated
// headers, extended-length contradictions, overruns and duplicates.
func parseAttributes(b []byte) ([]PathAttr, error) {
	var attrs []PathAttr
	var seen [256]bool
	for len(b) > 0 {
		if len(b) < 2 {
			return nil, fmt.Errorf("%w: attribute header needs 2 bytes, have %d", ErrTruncated, len(b))
		}
		flags, code := b[0], b[1]
		if flags&0x0f != 0 {
			return nil, fmt.Errorf("%w: reserved bits set in %#02x", ErrAttrFlags, flags)
		}
		var ln, hdr int
		if flags&FlagExtended != 0 {
			if len(b) < 4 {
				return nil, fmt.Errorf("%w: extended length flag set but only %d bytes remain",
					ErrAttrLength, len(b))
			}
			ln, hdr = int(binary.BigEndian.Uint16(b[2:4])), 4
		} else {
			if len(b) < 3 {
				return nil, fmt.Errorf("%w: short length flag but only %d bytes remain",
					ErrAttrLength, len(b))
			}
			ln, hdr = int(b[2]), 3
		}
		if ln > len(b)-hdr {
			return nil, fmt.Errorf("%w: attribute %d declares %d bytes, only %d remain",
				ErrAttrLength, code, ln, len(b)-hdr)
		}
		if seen[code] {
			return nil, fmt.Errorf("%w: attribute code %d", ErrDuplicateAttr, code)
		}
		seen[code] = true
		v, err := parseAttrValue(code, b[hdr:hdr+ln])
		if err != nil {
			return nil, err
		}
		attrs = append(attrs, PathAttr{Flags: flags, Code: code, Value: v})
		b = b[hdr+ln:]
	}
	return attrs, nil
}

func parseAttrValue(code uint8, v []byte) (interface{}, error) {
	c := &cursor{b: v}
	switch code {
	case AttrOrigin:
		if len(v) != 1 {
			return nil, fmt.Errorf("%w: ORIGIN length %d, want 1", ErrAttrValue, len(v))
		}
		o := Origin(v[0])
		if o > OriginIncomplete {
			return nil, fmt.Errorf("%w: ORIGIN value %d", ErrAttrValue, o)
		}
		return o, nil
	case AttrASPath:
		var path ASPath
		for !c.empty() {
			segType, count := c.u8(), c.u8()
			if c.err != nil {
				return nil, c.err
			}
			if segType < 1 || segType > 4 {
				return nil, fmt.Errorf("%w: AS_PATH segment type %d", ErrAttrValue, segType)
			}
			raw := c.take(int(count) * 2)
			if c.err != nil {
				return nil, fmt.Errorf("%w: AS_PATH segment of %d ASNs", ErrTruncated, count)
			}
			seg := ASSegment{Type: segType, ASNs: make([]uint32, count)}
			for i := range seg.ASNs {
				seg.ASNs[i] = uint32(binary.BigEndian.Uint16(raw[i*2:]))
			}
			path = append(path, seg)
		}
		return path, nil
	case AttrNextHop:
		if len(v) != 4 {
			return nil, fmt.Errorf("%w: NEXT_HOP length %d, want 4", ErrAttrValue, len(v))
		}
		var nh NextHop
		copy(nh[:], v)
		return nh, nil
	case AttrMED:
		if len(v) != 4 {
			return nil, fmt.Errorf("%w: MULTI_EXIT_DISC length %d, want 4", ErrAttrValue, len(v))
		}
		return MED(binary.BigEndian.Uint32(v)), nil
	case AttrLocalPref:
		if len(v) != 4 {
			return nil, fmt.Errorf("%w: LOCAL_PREF length %d, want 4", ErrAttrValue, len(v))
		}
		return LocalPref(binary.BigEndian.Uint32(v)), nil
	case AttrAtomicAggregate:
		if len(v) != 0 {
			return nil, fmt.Errorf("%w: ATOMIC_AGGREGATE length %d, want 0", ErrAttrValue, len(v))
		}
		return AtomicAggregate{}, nil
	case AttrAggregator:
		var ag Aggregator
		switch len(v) {
		case 6:
			ag.AS = uint32(binary.BigEndian.Uint16(v))
			copy(ag.Addr[:], v[2:])
		case 8:
			ag.AS = binary.BigEndian.Uint32(v)
			copy(ag.Addr[:], v[4:])
		default:
			return nil, fmt.Errorf("%w: AGGREGATOR length %d, want 6 or 8", ErrAttrValue, len(v))
		}
		return ag, nil
	case AttrCommunities:
		if len(v)%4 != 0 {
			return nil, fmt.Errorf("%w: COMMUNITIES length %d not a multiple of 4", ErrAttrValue, len(v))
		}
		comms := make(Communities, len(v)/4)
		for i := range comms {
			comms[i] = binary.BigEndian.Uint32(v[i*4:])
		}
		return comms, nil
	case AttrMPReachNLRI:
		afi, safi := c.u16(), c.u8()
		nh := c.take(int(c.u8()))
		c.take(int(c.u8())) // SNPAs, deprecated; skip
		if c.err != nil {
			return nil, fmt.Errorf("%w: MP_REACH_NLRI header", ErrTruncated)
		}
		nlri, err := decodePrefixes(c, maxPrefixBits(afi))
		if err != nil {
			return nil, err
		}
		return MPReach{AFI: afi, SAFI: safi, NextHop: append([]byte(nil), nh...), NLRI: nlri}, nil
	case AttrMPUnreachNLRI:
		afi, safi := c.u16(), c.u8()
		if c.err != nil {
			return nil, fmt.Errorf("%w: MP_UNREACH_NLRI header", ErrTruncated)
		}
		wd, err := decodePrefixes(c, maxPrefixBits(afi))
		if err != nil {
			return nil, err
		}
		return MPUnreach{AFI: afi, SAFI: safi, Withdrawn: wd}, nil
	default:
		return RawAttr(append([]byte(nil), v...)), nil
	}
}

// marshalValue encodes the attribute value (without flags/code/length).
func (a PathAttr) marshalValue() ([]byte, error) {
	switch v := a.Value.(type) {
	case Origin:
		if v > OriginIncomplete {
			return nil, fmt.Errorf("%w: ORIGIN value %d", ErrAttrValue, v)
		}
		return []byte{byte(v)}, nil
	case ASPath:
		var out []byte
		for _, seg := range v {
			if len(seg.ASNs) > 255 {
				return nil, fmt.Errorf("%w: AS_PATH segment with %d ASNs", ErrAttrValue, len(seg.ASNs))
			}
			out = append(out, seg.Type, byte(len(seg.ASNs)))
			for _, asn := range seg.ASNs {
				if asn > 0xffff {
					return nil, fmt.Errorf("%w: 4-byte ASN %d needs AS4_PATH", ErrAttrValue, asn)
				}
				out = binary.BigEndian.AppendUint16(out, uint16(asn))
			}
		}
		return out, nil
	case NextHop:
		return append([]byte(nil), v[:]...), nil
	case MED:
		return binary.BigEndian.AppendUint32(nil, uint32(v)), nil
	case LocalPref:
		return binary.BigEndian.AppendUint32(nil, uint32(v)), nil
	case AtomicAggregate:
		return nil, nil
	case Aggregator:
		out := make([]byte, 0, 8)
		if v.AS > 0xffff {
			out = binary.BigEndian.AppendUint32(out, v.AS)
		} else {
			out = binary.BigEndian.AppendUint16(out, uint16(v.AS))
		}
		return append(out, v.Addr[:]...), nil
	case Communities:
		out := make([]byte, 0, len(v)*4)
		for _, c := range v {
			out = binary.BigEndian.AppendUint32(out, c)
		}
		return out, nil
	case MPReach:
		if len(v.NextHop) > 255 {
			return nil, fmt.Errorf("%w: MP_REACH next hop of %d bytes", ErrAttrValue, len(v.NextHop))
		}
		out := binary.BigEndian.AppendUint16(nil, v.AFI)
		out = append(out, v.SAFI, byte(len(v.NextHop)))
		out = append(out, v.NextHop...)
		out = append(out, 0) // SNPA length
		return appendPrefixes(out, v.NLRI)
	case MPUnreach:
		out := binary.BigEndian.AppendUint16(nil, v.AFI)
		out = append(out, v.SAFI)
		return appendPrefixes(out, v.Withdrawn)
	case RawAttr:
		return append([]byte(nil), v...), nil
	default:
		return nil, fmt.Errorf("%w: cannot marshal attribute value of type %T", ErrAttrValue, a.Value)
	}
}

// appendAttr encodes one attribute, promoting to extended length when
// the value exceeds 255 bytes.
func appendAttr(dst []byte, a PathAttr) ([]byte, error) {
	val, err := a.marshalValue()
	if err != nil {
		return nil, err
	}
	flags := a.Flags & 0xf0
	if len(val) > 255 {
		flags |= FlagExtended
	}
	dst = append(dst, flags, a.Code)
	if flags&FlagExtended != 0 {
		dst = binary.BigEndian.AppendUint16(dst, uint16(len(val)))
	} else {
		dst = append(dst, byte(len(val)))
	}
	return append(dst, val...), nil
}

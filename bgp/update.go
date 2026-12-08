package bgp

import (
	"encoding/binary"
	"fmt"
	"net/netip"
	"strconv"
)

// Prefix is one BGP IP prefix.  Bytes contains exactly the octets implied by
// Bits: ceil(Bits/8).  It is a zero-copy slice into the decoded PDU.
type Prefix struct {
	AFI   uint16
	Bits  uint8
	Bytes []byte
}

// ByteLength returns the number of wire octets used by the prefix.
func (p Prefix) ByteLength() int { return prefixByteLength(p.Bits) }

func prefixByteLength(bits uint8) int { return int((uint16(bits) + 7) / 8) }

// String renders IPv4/IPv6 prefixes in conventional notation and falls back
// to a hex representation for unknown address families.
func (p Prefix) String() string {
	if p.AFI == AFIIPv6 || len(p.Bytes) == 16 {
		var addr [16]byte
		copy(addr[:], p.Bytes)
		return netip.AddrFrom16(addr).Unmap().String() + "/" + strconv.Itoa(int(p.Bits))
	}
	if len(p.Bytes) <= 4 {
		var addr [4]byte
		copy(addr[:], p.Bytes)
		return netip.AddrFrom4(addr).String() + "/" + strconv.Itoa(int(p.Bits))
	}
	return fmt.Sprintf("afi=%d bytes=%x/%d", p.AFI, p.Bytes, p.Bits)
}

// ASPathSegment is one RFC 4271/RFC 5065 AS_PATH segment.
type ASPathSegment struct {
	Type   uint8
	Length uint8
	ASNs   []uint32
}

// AS_PATH segment types (RFC 4271 and RFC 5065).
const (
	ASPathSegmentSet      uint8 = 1
	ASPathSegmentSequence uint8 = 2
	ASPathConfedSequence  uint8 = 3
	ASPathConfedSet       uint8 = 4
)

// ASPath is a decoded AS_PATH or AS4_PATH attribute value.
type ASPath struct {
	// Width is 2 for RFC 4271 ASNs and 4 for RFC 6793 AS4 encoding.
	Width    int
	Segments []ASPathSegment
}

// String renders the AS path as an ordered sequence of segment lists.
func (p *ASPath) String() string {
	if p == nil {
		return ""
	}
	out := ""
	for _, seg := range p.Segments {
		if out != "" {
			out += " "
		}
		out += "[" + segmentTypeName(seg.Type) + "]"
		for i, asn := range seg.ASNs {
			if i > 0 {
				out += ","
			}
			out += strconv.FormatUint(uint64(asn), 10)
		}
	}
	return out
}

func segmentTypeName(t uint8) string {
	switch t {
	case 1:
		return "AS_SET"
	case 2:
		return "AS_SEQUENCE"
	case 3:
		return "AS_CONFED_SEQUENCE"
	case 4:
		return "AS_CONFED_SET"
	default:
		return fmt.Sprintf("UNKNOWN_%d", t)
	}
}

// Aggregator is the decoded AGGREGATOR attribute.
type Aggregator struct {
	FourByte bool
	ASN      uint32
	RouterID [4]byte
}

// MPNLRI contains the decoded value of MP_REACH_NLRI or MP_UNREACH_NLRI.
type MPNLRI struct {
	AFI             uint16
	SAFI            uint8
	NextHopLength   uint8
	NextHop         []byte
	Reserved        uint8
	WithdrawnLength uint16
	Withdrawn       []Prefix
	NLRI            []Prefix
}

// PathAttribute is one raw TLV and its decoded known-type content.
type PathAttribute struct {
	Flags     uint8
	Type      uint8
	Length    uint16
	Value     []byte
	Raw       []byte
	Duplicate bool

	Origin      uint8
	ASPath      *ASPath
	NextHop     []byte
	MED         uint32
	LocalPref   uint32
	Atomic      bool
	Aggregator  *Aggregator
	Communities []uint32
	MPReach     *MPNLRI
	MPUnreach   *MPNLRI
}

// UpdateMessage is a decoded BGP UPDATE.
type UpdateMessage struct {
	WithdrawnRoutes []Prefix
	Attributes      []PathAttribute
	NLRI            []Prefix

	Origin          uint8
	HasOrigin       bool
	ASPath          *ASPath
	AS4Path         *ASPath
	NextHop         []byte
	MED             uint32
	HasMED          bool
	LocalPref       uint32
	HasLocalPref    bool
	AtomicAggregate bool
	Aggregator      *Aggregator
	Communities     []uint32
	MPReach         *MPNLRI
	MPUnreach       *MPNLRI

	// DuplicateTypes records non-MP attribute types whose later occurrences
	// were discarded according to RFC 7606 section 3.
	DuplicateTypes []uint8
	// DiscardedDuplicates contains the later duplicate TLVs.
	DiscardedDuplicates []PathAttribute
}

// EffectiveNLRI returns the advertised NLRI from MP_REACH when present,
// otherwise the legacy IPv4 NLRI field.
func (u *UpdateMessage) EffectiveNLRI() []Prefix {
	if u == nil {
		return nil
	}
	if u.MPReach != nil {
		return u.MPReach.NLRI
	}
	return u.NLRI
}

// EffectiveWithdrawn returns MP_UNREACH withdrawals when present, otherwise
// the legacy IPv4 Withdrawn Routes field.
func (u *UpdateMessage) EffectiveWithdrawn() []Prefix {
	if u == nil {
		return nil
	}
	if u.MPUnreach != nil {
		return u.MPUnreach.Withdrawn
	}
	return u.WithdrawnRoutes
}

func decodeUpdate(data []byte, opts DecodeOptions) (*UpdateMessage, *BGPError) {
	u := &UpdateMessage{}
	var errs []*BGPError
	add := func(e *BGPError) {
		if e != nil {
			errs = append(errs, e)
		}
	}

	withdrawnLength := int(binary.BigEndian.Uint16(data[19:21]))
	attributeLengthOffset := 21 + withdrawnLength
	if attributeLengthOffset+2 > len(data) {
		e := updateError(UpdateSubcodeMalformedAttributeList, 0, ActionSessionReset,
			"Withdrawn Routes Length overlaps the Total Attribute Length field")
		e.Offset = 19
		return u, mergeErrors(append(errs, e))
	}

	attributeLength := int(binary.BigEndian.Uint16(data[attributeLengthOffset : attributeLengthOffset+2]))
	attributeStart := attributeLengthOffset + 2
	attributeEnd := attributeStart + attributeLength
	if attributeEnd > len(data) {
		e := updateError(UpdateSubcodeMalformedAttributeList, 0, ActionSessionReset,
			"Withdrawn Routes Length + Total Attribute Length + 23 exceeds message length")
		e.Offset = attributeLengthOffset
		if withdrawnLength <= len(data)-21 {
			withdrawn, prefixErr := parsePrefixList(data[21:attributeLengthOffset], AFIIPv4, 32)
			u.WithdrawnRoutes = withdrawn
			add(prefixErr)
		}
		return u, mergeErrors(append(errs, e))
	}

	withdrawnBytes := data[21:attributeLengthOffset]
	withdrawn, prefixErr := parsePrefixList(withdrawnBytes, AFIIPv4, 32)
	u.WithdrawnRoutes = withdrawn
	if prefixErr != nil {
		prefixErr.Offset = 21
		add(prefixErr)
	}

	attributeBlock := data[attributeStart:attributeEnd]
	parsePathAttributes(attributeBlock, attributeStart, u, opts, &errs)

	nlriBytes := data[attributeEnd:]
	nlri, nlriErr := parsePrefixList(nlriBytes, AFIIPv4, 32)
	u.NLRI = nlri
	if nlriErr != nil {
		nlriErr.Offset = attributeEnd
		add(nlriErr)
	}

	return u, mergeErrors(errs)
}

func parsePathAttributes(block []byte, baseOffset int, u *UpdateMessage, opts DecodeOptions, errs *[]*BGPError) {
	add := func(e *BGPError) {
		if e != nil {
			*errs = append(*errs, e)
		}
	}

	if cap(u.Attributes) == 0 {
		hint := len(block)/6 + 1
		if hint > 32 {
			hint = 32
		}
		u.Attributes = make([]PathAttribute, 0, hint)
	}

	var seen [256]bool
	seenMPReach := false
	seenMPUnreach := false

	for pos := 0; pos < len(block); {
		start := pos
		if len(block)-pos < 2 {
			e := updateError(UpdateSubcodeMalformedAttributeList, 0, ActionTreatAsWithdraw,
				"truncated path attribute Flags/Type header")
			e.Offset = baseOffset + pos
			add(e)
			return
		}
		flags := block[pos]
		attributeType := block[pos+1]
		pos += 2

		var declaredLength int
		if flags&AttrFlagExtendedLength != 0 {
			if len(block)-pos < 2 {
				e := updateError(UpdateSubcodeMalformedAttributeList, attributeType, ActionTreatAsWithdraw,
					"Extended-Length flag is set but two-octet Attribute Length is truncated")
				e.Offset = baseOffset + pos
				add(e)
				return
			}
			declaredLength = int(binary.BigEndian.Uint16(block[pos : pos+2]))
			pos += 2
		} else {
			if len(block)-pos < 1 {
				e := updateError(UpdateSubcodeMalformedAttributeList, attributeType, ActionTreatAsWithdraw,
					"ordinary Attribute Length octet is truncated")
				e.Offset = baseOffset + pos
				add(e)
				return
			}
			declaredLength = int(block[pos])
			pos++
		}

		valueStart := pos
		valueEnd := valueStart + declaredLength
		if valueEnd > len(block) {
			e := updateError(UpdateSubcodeMalformedAttributeList, attributeType, ActionTreatAsWithdraw,
				fmt.Sprintf("attribute flags=0x%02x type=%d declares length %d but only %d attribute-block bytes remain",
					flags, attributeType, declaredLength, len(block)-valueStart))
			e.Offset = baseOffset + start
			e.Data = append([]byte(nil), block[start:]...)
			add(e)
			u.Attributes = append(u.Attributes, PathAttribute{
				Flags:  flags,
				Type:   attributeType,
				Length: uint16(declaredLength),
				Value:  block[valueStart:],
				Raw:    block[start:],
			})
			return
		}

		value := block[valueStart:valueEnd]
		raw := block[start:valueEnd]
		attr := PathAttribute{
			Flags:  flags,
			Type:   attributeType,
			Length: uint16(declaredLength),
			Value:  value,
			Raw:    raw,
		}

		switch attributeType {
		case AttrMPReachNLRI:
			if seenMPReach {
				e := updateError(UpdateSubcodeMalformedAttributeList, attributeType, ActionSessionReset,
					"MP_REACH_NLRI appears more than once")
				e.Offset = baseOffset + start
				e.Data = append([]byte(nil), raw...)
				add(e)
			}
			seenMPReach = true
		case AttrMPUnreachNLRI:
			if seenMPUnreach {
				e := updateError(UpdateSubcodeMalformedAttributeList, attributeType, ActionSessionReset,
					"MP_UNREACH_NLRI appears more than once")
				e.Offset = baseOffset + start
				e.Data = append([]byte(nil), raw...)
				add(e)
			}
			seenMPUnreach = true
		default:
			if seen[attributeType] {
				attr.Duplicate = true
				u.DuplicateTypes = appendUniqueUint8(u.DuplicateTypes, attributeType)
				u.DiscardedDuplicates = append(u.DiscardedDuplicates, attr)
			}
		}
		seen[attributeType] = true

		if flagErr := validateAttributeFlags(attr); flagErr != nil {
			flagErr.Offset = baseOffset + start
			add(flagErr)
		}
		parseAttributeValue(&attr, u, opts, errs, baseOffset+start)
		u.Attributes = append(u.Attributes, attr)
		pos = valueEnd
	}
}

func appendUniqueUint8(values []uint8, value uint8) []uint8 {
	for _, existing := range values {
		if existing == value {
			return values
		}
	}
	return append(values, value)
}

func validateAttributeFlags(a PathAttribute) *BGPError {
	var wantSet, wantClear uint8
	known := true
	switch a.Type {
	case AttrOrigin, AttrASPath, AttrNextHop, AttrLocalPref, AttrAtomicAggregate:
		wantSet = AttrFlagTransitive
		wantClear = AttrFlagOptional | AttrFlagPartial
	case AttrMED, AttrOriginatorID, AttrClusterList:
		wantSet = AttrFlagOptional
		wantClear = AttrFlagTransitive | AttrFlagPartial
	case AttrAggregator, AttrCommunities, AttrExtendedCommunities, AttrMPReachNLRI,
		AttrMPUnreachNLRI, AttrAS4Path, AttrAS4Aggregator, AttrLargeCommunities:
		wantSet = AttrFlagOptional | AttrFlagTransitive
	default:
		known = false
	}
	if a.Flags&AttrFlagReservedMask != 0 {
		return updateError(UpdateSubcodeAttributeFlagsError, a.Type, classifyAttributeAction(a.Type),
			"reserved attribute flag bits are set")
	}
	if known && (a.Flags&wantSet) != wantSet {
		return updateError(UpdateSubcodeAttributeFlagsError, a.Type, classifyAttributeAction(a.Type),
			fmt.Sprintf("attribute flags 0x%02x do not contain required bits 0x%02x", a.Flags, wantSet))
	}
	if known && a.Flags&wantClear != 0 {
		return updateError(UpdateSubcodeAttributeFlagsError, a.Type, classifyAttributeAction(a.Type),
			fmt.Sprintf("attribute flags 0x%02x contain forbidden bits 0x%02x", a.Flags, wantClear))
	}
	return nil
}

func classifyAttributeAction(attributeType uint8) Action {
	switch attributeType {
	case AttrAtomicAggregate, AttrAggregator:
		return ActionDiscardAttribute
	case 0:
		return ActionTreatAsWithdraw
	default:
		return ActionTreatAsWithdraw
	}
}

func parseAttributeValue(a *PathAttribute, u *UpdateMessage, opts DecodeOptions, errs *[]*BGPError, baseOffset int) {
	add := func(e *BGPError) {
		if e != nil {
			e.Offset = baseOffset
			*errs = append(*errs, e)
		}
	}

	switch a.Type {
	case AttrOrigin:
		if len(a.Value) != 1 || a.Value[0] > 2 {
			add(updateError(UpdateSubcodeInvalidOrigin, a.Type, ActionTreatAsWithdraw,
				"ORIGIN must be one octet with value 0, 1, or 2"))
			return
		}
		a.Origin = a.Value[0]
		if !u.HasOrigin {
			u.Origin = a.Value[0]
			u.HasOrigin = true
		}

	case AttrASPath:
		path, err := parseASPath(a.Value, opts.ASNWidth)
		if err != nil {
			err.AttributeType = a.Type
			add(err)
			return
		}
		a.ASPath = path
		if u.ASPath == nil {
			u.ASPath = path
		}

	case AttrAS4Path:
		width := opts.ASNWidth
		if width == 0 {
			width = 4
		}
		path, err := parseASPath(a.Value, width)
		if err != nil {
			err.AttributeType = a.Type
			add(err)
			return
		}
		a.ASPath = path
		if u.AS4Path == nil {
			u.AS4Path = path
		}

	case AttrNextHop:
		if len(a.Value) != 4 {
			add(updateError(UpdateSubcodeInvalidNextHop, a.Type, ActionTreatAsWithdraw,
				"legacy NEXT_HOP must contain exactly four IPv4 octets"))
			return
		}
		a.NextHop = a.Value
		if u.NextHop == nil {
			u.NextHop = a.Value
		}

	case AttrMED:
		if len(a.Value) != 4 {
			add(updateError(UpdateSubcodeAttributeLengthError, a.Type, ActionTreatAsWithdraw,
				"MULTI_EXIT_DISC must be four octets"))
			return
		}
		a.MED = binary.BigEndian.Uint32(a.Value)
		u.MED = a.MED
		u.HasMED = true

	case AttrLocalPref:
		if len(a.Value) != 4 {
			add(updateError(UpdateSubcodeAttributeLengthError, a.Type, ActionTreatAsWithdraw,
				"LOCAL_PREF must be four octets"))
			return
		}
		a.LocalPref = binary.BigEndian.Uint32(a.Value)
		u.LocalPref = a.LocalPref
		u.HasLocalPref = true

	case AttrAtomicAggregate:
		if len(a.Value) != 0 {
			add(updateError(UpdateSubcodeAttributeLengthError, a.Type, ActionDiscardAttribute,
				"ATOMIC_AGGREGATE must have zero length"))
			return
		}
		a.Atomic = true
		u.AtomicAggregate = true

	case AttrAggregator:
		agg, err := parseAggregator(a.Value)
		if err != nil {
			add(err)
			return
		}
		a.Aggregator = agg
		if u.Aggregator == nil {
			u.Aggregator = agg
		}

	case AttrCommunities:
		if len(a.Value) == 0 || len(a.Value)%4 != 0 {
			add(updateError(UpdateSubcodeOptionalAttributeError, a.Type, ActionTreatAsWithdraw,
				"COMMUNITIES length must be a non-zero multiple of four"))
			return
		}
		communities := make([]uint32, len(a.Value)/4)
		for i := range communities {
			communities[i] = binary.BigEndian.Uint32(a.Value[i*4:])
		}
		a.Communities = communities
		u.Communities = append(u.Communities, communities...)

	case AttrExtendedCommunities:
		if len(a.Value) == 0 || len(a.Value)%8 != 0 {
			add(updateError(UpdateSubcodeOptionalAttributeError, a.Type, ActionTreatAsWithdraw,
				"EXTENDED_COMMUNITIES length must be a non-zero multiple of eight"))
		}

	case AttrLargeCommunities:
		if len(a.Value) == 0 || len(a.Value)%12 != 0 {
			add(updateError(UpdateSubcodeOptionalAttributeError, a.Type, ActionTreatAsWithdraw,
				"LARGE_COMMUNITIES length must be a non-zero multiple of twelve"))
		}

	case AttrMPReachNLRI:
		mp, err := parseMPReach(a.Value)
		if err != nil {
			add(err)
			return
		}
		a.MPReach = mp
		if u.MPReach == nil {
			u.MPReach = mp
		}

	case AttrMPUnreachNLRI:
		mp, err := parseMPUnreach(a.Value)
		if err != nil {
			add(err)
			return
		}
		a.MPUnreach = mp
		if u.MPUnreach == nil {
			u.MPUnreach = mp
		}
	}
}

func parseAggregator(value []byte) (*Aggregator, *BGPError) {
	switch len(value) {
	case 6:
		return &Aggregator{
			ASN:      uint32(binary.BigEndian.Uint16(value[0:2])),
			RouterID: [4]byte(value[2:6]),
		}, nil
	case 8:
		return &Aggregator{
			FourByte: true,
			ASN:      binary.BigEndian.Uint32(value[0:4]),
			RouterID: [4]byte(value[4:8]),
		}, nil
	default:
		return nil, updateError(UpdateSubcodeAttributeLengthError, AttrAggregator, ActionDiscardAttribute,
			"AGGREGATOR length must be six octets (2-byte AS) or eight octets (4-byte AS)")
	}
}

func parseASPath(value []byte, width int) (*ASPath, *BGPError) {
	if width == 0 {
		if asPathShapeValid(value, 4) {
			return parseASPathWidth(value, 4)
		}
		return parseASPathWidth(value, 2)
	}
	return parseASPathWidth(value, width)
}

func asPathShapeValid(value []byte, width int) bool {
	for pos := 0; pos < len(value); {
		if len(value)-pos < 2 {
			return false
		}
		segmentType := value[pos]
		asCount := int(value[pos+1])
		if segmentType < 1 || segmentType > 4 || asCount == 0 {
			return false
		}
		segmentEnd := pos + 2 + asCount*width
		if segmentEnd > len(value) {
			return false
		}
		pos = segmentEnd
	}
	return true
}

func parseASPathWidth(value []byte, width int) (*ASPath, *BGPError) {
	path := &ASPath{Width: width, Segments: make([]ASPathSegment, 0)}
	for pos := 0; pos < len(value); {
		if len(value)-pos < 2 {
			return nil, updateError(UpdateSubcodeMalformedASPath, AttrASPath, ActionTreatAsWithdraw,
				"truncated AS_PATH segment header")
		}
		segmentType := value[pos]
		asCount := int(value[pos+1])
		if segmentType < 1 || segmentType > 4 {
			return nil, updateError(UpdateSubcodeMalformedASPath, AttrASPath, ActionTreatAsWithdraw,
				fmt.Sprintf("unknown AS_PATH segment type %d", segmentType))
		}
		if asCount == 0 {
			return nil, updateError(UpdateSubcodeMalformedASPath, AttrASPath, ActionTreatAsWithdraw,
				"AS_PATH segment length (AS count) is zero")
		}
		valueLength := asCount * width
		segmentEnd := pos + 2 + valueLength
		if segmentEnd > len(value) {
			return nil, updateError(UpdateSubcodeMalformedASPath, AttrASPath, ActionTreatAsWithdraw,
				fmt.Sprintf("AS_PATH segment type=%d count=%d requires %d AS-value octets but segment/attribute has only %d bytes from header",
					segmentType, asCount, valueLength, len(value)-pos-2))
		}
		segment := ASPathSegment{Type: segmentType, Length: uint8(asCount), ASNs: make([]uint32, asCount)}
		asBytes := value[pos+2 : segmentEnd]
		for i := 0; i < asCount; i++ {
			if width == 4 {
				segment.ASNs[i] = binary.BigEndian.Uint32(asBytes[i*4:])
			} else {
				segment.ASNs[i] = uint32(binary.BigEndian.Uint16(asBytes[i*2:]))
			}
		}
		path.Segments = append(path.Segments, segment)
		pos = segmentEnd
	}
	return path, nil
}

func addressPrefixLimits(afi uint16) (uint8, bool) {
	switch afi {
	case AFIIPv4:
		return 32, true
	case AFIIPv6:
		return 128, true
	default:
		return 255, false
	}
}

func parsePrefixList(field []byte, afi uint16, maxBits uint8) ([]Prefix, *BGPError) {
	capacityHint := 0
	if len(field) > 0 {
		capacityHint = len(field)/4 + 1
	}
	prefixes := make([]Prefix, 0, capacityHint)
	for pos := 0; pos < len(field); {
		bits := field[pos]
		byteLength := prefixByteLength(bits)
		if maxBits != 0 && bits > maxBits {
			return prefixes, updateError(UpdateSubcodeInvalidNetworkField, 0, ActionSessionReset,
				fmt.Sprintf("prefix bit length %d exceeds maximum %d for AFI %d", bits, maxBits, afi))
		}
		if pos+1+byteLength > len(field) {
			return prefixes, updateError(UpdateSubcodeInvalidNetworkField, 0, ActionSessionReset,
				fmt.Sprintf("prefix with %d bits needs %d address octet(s) but field has %d remaining",
					bits, byteLength, len(field)-pos-1))
		}
		prefixes = append(prefixes, Prefix{
			AFI:   afi,
			Bits:  bits,
			Bytes: field[pos+1 : pos+1+byteLength],
		})
		pos += 1 + byteLength
	}
	return prefixes, nil
}

func parseMPReach(value []byte) (*MPNLRI, *BGPError) {
	if len(value) < 4 {
		return nil, updateError(UpdateSubcodeMalformedAttributeList, AttrMPReachNLRI, ActionSessionReset,
			"MP_REACH_NLRI truncated before AFI/SAFI/Next-Hop Length")
	}
	afi := binary.BigEndian.Uint16(value[0:2])
	safi := value[2]
	nextHopLength := int(value[3])
	pos := 4
	if pos+nextHopLength > len(value) {
		return nil, updateError(UpdateSubcodeMalformedAttributeList, AttrMPReachNLRI, ActionSessionReset,
			"MP_REACH Next Hop value overruns attribute")
	}
	nextHop := value[pos : pos+nextHopLength]
	pos += nextHopLength
	if pos >= len(value) {
		return nil, updateError(UpdateSubcodeMalformedAttributeList, AttrMPReachNLRI, ActionSessionReset,
			"MP_REACH missing Reserved octet")
	}
	reserved := value[pos]
	pos++

	if err := validateMPNextHopLength(afi, nextHopLength); err != nil {
		err.AttributeType = AttrMPReachNLRI
		return nil, err
	}

	maxBits, _ := addressPrefixLimits(afi)
	nlri, err := parsePrefixList(value[pos:], afi, maxBits)
	if err != nil {
		err.AttributeType = AttrMPReachNLRI
		return nil, err
	}
	return &MPNLRI{
		AFI:           afi,
		SAFI:          safi,
		NextHopLength: uint8(nextHopLength),
		NextHop:       nextHop,
		Reserved:      reserved,
		NLRI:          nlri,
	}, nil
}

func parseMPUnreach(value []byte) (*MPNLRI, *BGPError) {
	if len(value) < 5 {
		return nil, updateError(UpdateSubcodeMalformedAttributeList, AttrMPUnreachNLRI, ActionSessionReset,
			"MP_UNREACH_NLRI truncated before AFI/SAFI/Withdrawn Length")
	}
	afi := binary.BigEndian.Uint16(value[0:2])
	safi := value[2]
	withdrawnLength := int(binary.BigEndian.Uint16(value[3:5]))
	pos := 5
	if pos+withdrawnLength > len(value) {
		return nil, updateError(UpdateSubcodeMalformedAttributeList, AttrMPUnreachNLRI, ActionSessionReset,
			"MP_UNREACH Withdrawn Routes Length overruns attribute")
	}
	if pos+withdrawnLength != len(value) {
		return nil, updateError(UpdateSubcodeMalformedAttributeList, AttrMPUnreachNLRI, ActionSessionReset,
			"MP_UNREACH Withdrawn Routes Length does not cover the attribute value")
	}
	maxBits, _ := addressPrefixLimits(afi)
	withdrawn, err := parsePrefixList(value[pos:pos+withdrawnLength], afi, maxBits)
	if err != nil {
		err.AttributeType = AttrMPUnreachNLRI
		return nil, err
	}
	return &MPNLRI{
		AFI:             afi,
		SAFI:            safi,
		WithdrawnLength: uint16(withdrawnLength),
		Withdrawn:       withdrawn,
	}, nil
}

func validateMPNextHopLength(afi uint16, nextHopLength int) *BGPError {
	switch afi {
	case AFIIPv4:
		if nextHopLength != 4 {
			return updateError(UpdateSubcodeInvalidNextHop, AttrMPReachNLRI, ActionSessionReset,
				fmt.Sprintf("IPv4 MP_REACH next hop length must be 4, got %d", nextHopLength))
		}
	case AFIIPv6:
		if nextHopLength != 16 && nextHopLength != 32 {
			return updateError(UpdateSubcodeInvalidNextHop, AttrMPReachNLRI, ActionSessionReset,
				fmt.Sprintf("IPv6 MP_REACH next hop length must be 16 or 32, got %d", nextHopLength))
		}
	}
	return nil
}

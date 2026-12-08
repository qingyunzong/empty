package ospfv3

import (
	"encoding/binary"
	"math"
)

// RouterLSA is the body of a Router-LSA.
type RouterLSA struct {
	Flags uint16
	Links []RouterLink
}

// RouterLink is one 16-byte link entry in a Router-LSA.
type RouterLink struct {
	Type                uint16
	Metric              uint16
	InterfaceID         uint32
	NeighborInterfaceID uint32
	NeighborRouterID    uint32
}

// NetworkLSA is the body of a Network-LSA.
type NetworkLSA struct {
	LinkLocalAddress [16]byte
	Neighbors        []uint32
}

// InterAreaRouterLSA is the body of an Inter-Area-Router-LSA.
type InterAreaRouterLSA struct {
	DestinationRouterID uint32
}

// Prefix is one variable-length IPv6 prefix entry.
type Prefix struct {
	PrefixLength  uint8
	PrefixOptions uint8
	Address       [16]byte
}

// PrefixLSA is the body of an Inter-Area-Prefix-LSA (exactly one prefix)
// or an Intra-Area-Prefix-LSA (one or more prefixes).
type PrefixLSA struct {
	Prefixes []Prefix
}

// ASExternalLSA is shared by AS-External-LSA and NSSA-External-LSA.
type ASExternalLSA struct {
	Flags             uint8
	Metric            uint32
	Prefix            Prefix
	ReferencedLSAType uint32
	ForwardingAddress [16]byte
	ExternalRouteTag  uint32
}

// LinkLocalLSA is the body of a Link-Local-LSA.
type LinkLocalLSA struct {
	LinkLocalAddress [16]byte
}

// UnknownLSA preserves the body of an LSA whose function is not
// interpreted by this package. Payload is owned by the LSA and survives
// reuse of the input buffer.
type UnknownLSA struct {
	Payload []byte
}

// LSA is a decoded Link State Advertisement. Exactly one body pointer is
// populated for a valid LSA.
type LSA struct {
	Header          LSAHeader
	Router          *RouterLSA
	Network         *NetworkLSA
	InterAreaRouter *InterAreaRouterLSA
	Prefix          *PrefixLSA
	ASExternal      *ASExternalLSA
	NSSAExternal    *ASExternalLSA
	LinkLocal       *LinkLocalLSA
	Unknown         *UnknownLSA
}

// Reset drops all body references.
func (l *LSA) Reset() {
	*l = LSA{}
}

// DecodeLSA parses and fully validates one complete LSA. The returned
// body slices alias data; the input buffer must remain unchanged while
// the LSA is in use. Unknown LSAs copy their payload for safe passthrough.
func DecodeLSA(data []byte) (*LSA, error) {
	l := &LSA{}
	if err := l.UnmarshalBinary(data); err != nil {
		return nil, err
	}
	return l, nil
}

// ValidateLSA validates a complete LSA without allocating result
// structures. It is the preferred fast path for untrusted input.
func ValidateLSA(data []byte) error {
	h, err := DecodeLSAHeader(data)
	if err != nil {
		return err
	}
	if len(data) < int(h.Length) {
		return at("lsa length", 18, ErrShortBuffer)
	}
	if len(data) > int(h.Length) {
		return at("lsa length", int(h.Length), ErrTrailingData)
	}
	if !fletcherValid(data[:h.Length]) {
		return at("lsa checksum", 16, ErrChecksum)
	}
	return validateLSABody(h, data[LSAHeaderLen:], LSAHeaderLen)
}

// UnmarshalBinary implements encoding.BinaryUnmarshaler. It reuses
// already allocated body slices when the receiver was previously used.
func (l *LSA) UnmarshalBinary(data []byte) error {
	h, err := DecodeLSAHeader(data)
	if err != nil {
		return err
	}
	if len(data) < int(h.Length) {
		return at("lsa length", 18, ErrShortBuffer)
	}
	if len(data) > int(h.Length) {
		return at("lsa length", int(h.Length), ErrTrailingData)
	}
	body := data[LSAHeaderLen:h.Length]
	if !fletcherValid(data[:h.Length]) {
		return at("lsa checksum", 16, ErrChecksum)
	}
	if err := validateLSABody(h, body, LSAHeaderLen); err != nil {
		return err
	}
	return l.setValidated(h, body)
}

// setValidated adopts a header/body pair that already passed
// validateLSABody and reuses the receiver's previous body allocation.
func (l *LSA) setValidated(h LSAHeader, body []byte) error {
	old := *l
	l.Reset()
	l.Header = h
	switch h.Type.FunctionCode() {
	case LSAFunctionRouter:
		l.Router = old.Router
	case LSAFunctionNetwork:
		l.Network = old.Network
	case LSAFunctionInterAreaRouter:
		l.InterAreaRouter = old.InterAreaRouter
	case LSAFunctionInterAreaPrefix, LSAFunctionIntraAreaPrefix:
		l.Prefix = old.Prefix
	case LSAFunctionASExternal:
		l.ASExternal = old.ASExternal
	case LSAFunctionNSSAExternal:
		l.NSSAExternal = old.NSSAExternal
	case LSAFunctionLinkLocal:
		l.LinkLocal = old.LinkLocal
	default:
		l.Unknown = old.Unknown
	}
	return buildLSABody(h, body, l)
}

func validateLSABody(h LSAHeader, body []byte, base int) error {
	switch h.Type.FunctionCode() {
	case LSAFunctionRouter:
		return validateRouterBody(body, base)
	case LSAFunctionNetwork:
		return validateNetworkBody(body, base)
	case LSAFunctionInterAreaRouter:
		return validateInterAreaRouterBody(body, base)
	case LSAFunctionInterAreaPrefix:
		if err := validateOnePrefix(body, base); err != nil {
			return err
		}
		return nil
	case LSAFunctionASExternal, LSAFunctionNSSAExternal:
		return validateASExternalBody(body, base)
	case LSAFunctionLinkLocal:
		return validateLinkLocalBody(body, base)
	case LSAFunctionIntraAreaPrefix:
		return validateIntraAreaPrefixBody(body, base)
	default:
		// Group Membership and unassigned/future types are opaque. Their
		// bytes have already been length and checksum checked.
		return nil
	}
}

func validateRouterBody(body []byte, base int) error {
	if len(body) < 4 {
		return at("router lsa", base, ErrBodyLength)
	}
	flags := binary.BigEndian.Uint16(body[0:2])
	if flags&0xfff0 != 0 {
		return at("router flags", base, ErrReserved)
	}
	count := int(binary.BigEndian.Uint16(body[2:4]))
	need := 4 + count*16
	if need != len(body) {
		return at("router links", base+4, ErrBodyLength)
	}
	for off := 4; off < need; off += 16 {
		linkType := binary.BigEndian.Uint16(body[off : off+2])
		if linkType < RouterLinkPointToPoint || linkType > RouterLinkPointToMultiPoint {
			return at("router link type", base+off, ErrLSAType)
		}
	}
	return nil
}

func validateNetworkBody(body []byte, base int) error {
	if len(body) < 20 {
		return at("network lsa", base, ErrBodyLength)
	}
	if binary.BigEndian.Uint32(body[0:4]) != 0 {
		return at("network reserved", base, ErrReserved)
	}
	if (len(body)-20)%4 != 0 {
		return at("network neighbors", base+20, ErrBodyLength)
	}
	return nil
}

func validateInterAreaRouterBody(body []byte, base int) error {
	if len(body) != 8 {
		return at("inter-area router lsa", base, ErrBodyLength)
	}
	if binary.BigEndian.Uint32(body[0:4]) != 0 {
		return at("inter-area router reserved", base, ErrReserved)
	}
	return nil
}

func validateLinkLocalBody(body []byte, base int) error {
	if len(body) != 20 {
		return at("link-local lsa", base, ErrBodyLength)
	}
	if binary.BigEndian.Uint32(body[0:4]) != 0 {
		return at("link-local reserved", base, ErrReserved)
	}
	return nil
}

func validateIntraAreaPrefixBody(body []byte, base int) error {
	if len(body) < 4 {
		return at("intra-area prefix lsa", base, ErrBodyLength)
	}
	count := int(binary.BigEndian.Uint16(body[0:2]))
	if binary.BigEndian.Uint16(body[2:4]) != 0 {
		return at("intra-area prefix reserved", base+2, ErrReserved)
	}
	off := 4
	for i := 0; i < count; i++ {
		n, err := validatePrefixAt(body, off, base)
		if err != nil {
			return err
		}
		off += n
	}
	if off != len(body) {
		return at("intra-area prefixes", base+off, ErrPrefixCount)
	}
	return nil
}

func validateOnePrefix(body []byte, base int) error {
	n, err := validatePrefixAt(body, 0, base)
	if err != nil {
		return err
	}
	if n != len(body) {
		return at("prefix padding", base+n, ErrPrefixAlign)
	}
	return nil
}

// validatePrefixAt validates one prefix at body-relative offset off and
// returns its total encoded size.
func validatePrefixAt(body []byte, off, base int) (int, error) {
	if off < 0 || off > len(body) || len(body)-off < 4 {
		return 0, at("prefix header", base+off, ErrBodyLength)
	}
	plen := int(body[off])
	if plen > 128 {
		return 0, at("prefix length", base+off, ErrPrefixLength)
	}
	if binary.BigEndian.Uint16(body[off+2:off+4]) != 0 {
		return 0, at("prefix reserved", base+off+2, ErrReserved)
	}
	nbytes := (plen + 7) / 8
	aligned := (nbytes + 3) &^ 3
	if len(body)-off-4 < aligned {
		return 0, at("prefix address", base+off+4, ErrPrefixAlign)
	}
	addr := body[off+4 : off+4+nbytes]
	if plen&7 != 0 {
		mask := byte(0xff << uint(8-plen&7))
		if addr[nbytes-1]&^mask != 0 {
			return 0, at("prefix address bits", base+off+4+nbytes-1, ErrPrefixLength)
		}
	}
	for _, v := range body[off+4+nbytes : off+4+aligned] {
		if v != 0 {
			return 0, at("prefix padding", base+off+4+nbytes, ErrReserved)
		}
	}
	return 4 + aligned, nil
}

func validateASExternalBody(body []byte, base int) error {
	if len(body) < 4+4+4+16+4 {
		return at("as-external lsa", base, ErrBodyLength)
	}
	if body[0]&0xf8 != 0 {
		return at("as-external flags", base, ErrReserved)
	}
	pn, err := validatePrefixAt(body, 4, base)
	if err != nil {
		return err
	}
	off := 4 + pn
	if len(body)-off != 24 {
		return at("as-external trailer", base+off, ErrBodyLength)
	}
	if binary.BigEndian.Uint32(body[off:off+4])&0xffff0000 != 0 {
		return at("referenced ls type", base+off, ErrReserved)
	}
	return nil
}

func buildLSABody(h LSAHeader, body []byte, l *LSA) error {
	switch h.Type.FunctionCode() {
	case LSAFunctionRouter:
		if l.Router == nil {
			l.Router = &RouterLSA{}
		}
		r := l.Router
		r.Flags = binary.BigEndian.Uint16(body[0:2])
		count := int(binary.BigEndian.Uint16(body[2:4]))
		r.Links = resizeRouterLinks(r.Links, count)
		for i := 0; i < count; i++ {
			off := 4 + i*16
			r.Links[i] = RouterLink{
				Type:                binary.BigEndian.Uint16(body[off : off+2]),
				Metric:              binary.BigEndian.Uint16(body[off+2 : off+4]),
				InterfaceID:         binary.BigEndian.Uint32(body[off+4 : off+8]),
				NeighborInterfaceID: binary.BigEndian.Uint32(body[off+8 : off+12]),
				NeighborRouterID:    binary.BigEndian.Uint32(body[off+12 : off+16]),
			}
		}
	case LSAFunctionNetwork:
		if l.Network == nil {
			l.Network = &NetworkLSA{}
		}
		n := l.Network
		copy(n.LinkLocalAddress[:], body[4:20])
		count := (len(body) - 20) / 4
		n.Neighbors = resizeUint32(n.Neighbors, count)
		for i := 0; i < count; i++ {
			n.Neighbors[i] = binary.BigEndian.Uint32(body[20+i*4 : 24+i*4])
		}
	case LSAFunctionInterAreaRouter:
		if l.InterAreaRouter == nil {
			l.InterAreaRouter = &InterAreaRouterLSA{}
		}
		l.InterAreaRouter.DestinationRouterID = binary.BigEndian.Uint32(body[4:8])
	case LSAFunctionInterAreaPrefix, LSAFunctionIntraAreaPrefix:
		if l.Prefix == nil {
			l.Prefix = &PrefixLSA{}
		}
		p := l.Prefix
		if h.Type.FunctionCode() == LSAFunctionInterAreaPrefix {
			p.Prefixes = resizePrefixes(p.Prefixes, 1)
			p.Prefixes[0] = parsePrefix(body[0:])
		} else {
			count := int(binary.BigEndian.Uint16(body[0:2]))
			p.Prefixes = resizePrefixes(p.Prefixes, count)
			off := 4
			for i := 0; i < count; i++ {
				n, _ := prefixEncodedLenFromWire(body[off:])
				p.Prefixes[i] = parsePrefix(body[off:])
				off += n
			}
		}
	case LSAFunctionASExternal, LSAFunctionNSSAExternal:
		var dst *ASExternalLSA
		if h.Type.FunctionCode() == LSAFunctionASExternal {
			if l.ASExternal == nil {
				l.ASExternal = &ASExternalLSA{}
			}
			dst = l.ASExternal
		} else {
			if l.NSSAExternal == nil {
				l.NSSAExternal = &ASExternalLSA{}
			}
			dst = l.NSSAExternal
		}
		dst.Flags = body[0]
		dst.Metric = uint32(body[1])<<16 | uint32(body[2])<<8 | uint32(body[3])
		n, _ := prefixEncodedLenFromWire(body[4:])
		dst.Prefix = parsePrefix(body[4:])
		off := 4 + n
		dst.ReferencedLSAType = binary.BigEndian.Uint32(body[off : off+4])
		copy(dst.ForwardingAddress[:], body[off+4:off+20])
		dst.ExternalRouteTag = binary.BigEndian.Uint32(body[off+20 : off+24])
	case LSAFunctionLinkLocal:
		if l.LinkLocal == nil {
			l.LinkLocal = &LinkLocalLSA{}
		}
		copy(l.LinkLocal.LinkLocalAddress[:], body[4:20])
	default:
		if l.Unknown == nil {
			l.Unknown = &UnknownLSA{}
		}
		l.Unknown.Payload = append(l.Unknown.Payload[:0], body...)
	}
	return nil
}

func resizeRouterLinks(s []RouterLink, n int) []RouterLink {
	if cap(s) >= n {
		return s[:n]
	}
	return make([]RouterLink, n)
}

func resizeUint32(s []uint32, n int) []uint32 {
	if cap(s) >= n {
		return s[:n]
	}
	return make([]uint32, n)
}

func resizePrefixes(s []Prefix, n int) []Prefix {
	if cap(s) >= n {
		return s[:n]
	}
	return make([]Prefix, n)
}

func prefixEncodedLenFromWire(body []byte) (int, error) {
	if len(body) < 4 {
		return 0, ErrBodyLength
	}
	plen := int(body[0])
	if plen > 128 {
		return 0, ErrPrefixLength
	}
	nbytes := (plen + 7) / 8
	return 4 + ((nbytes + 3) &^ 3), nil
}

func parsePrefix(b []byte) Prefix {
	nbytes := (int(b[0]) + 7) / 8
	p := Prefix{PrefixLength: b[0], PrefixOptions: b[1]}
	copy(p.Address[:], b[4:4+nbytes])
	return p
}

// Len returns the encoded length of the LSA. The result is zero when the
// LSA is structurally incomplete.
func (l *LSA) Len() int {
	n, err := l.bodyLen()
	if err != nil {
		return 0
	}
	return LSAHeaderLen + n
}

func (l *LSA) bodyLen() (int, error) {
	t := l.effectiveType()
	if err := l.checkBodyType(t); err != nil {
		return 0, err
	}
	n := 0
	set := 0
	if l.Router != nil {
		if len(l.Router.Links) > (math.MaxUint16-4)/16 {
			return 0, ErrLSALength
		}
		n = 4 + 16*len(l.Router.Links)
		set++
	}
	if l.Network != nil {
		if len(l.Network.Neighbors) > (math.MaxUint16-20)/4 {
			return 0, ErrLSALength
		}
		n = 20 + 4*len(l.Network.Neighbors)
		set++
	}
	if l.InterAreaRouter != nil {
		n = 8
		set++
	}
	if l.Prefix != nil {
		if t.FunctionCode() == LSAFunctionInterAreaPrefix {
			if len(l.Prefix.Prefixes) != 1 {
				return 0, ErrPrefixCount
			}
		}
		if len(l.Prefix.Prefixes) > math.MaxUint16 {
			return 0, ErrLSALength
		}
		m := 0
		if t.FunctionCode() == LSAFunctionIntraAreaPrefix {
			m = 4
		}
		for _, p := range l.Prefix.Prefixes {
			pn, err := prefixWireLen(p)
			if err != nil {
				return 0, err
			}
			m += pn
		}
		n = m
		set++
	}
	if l.ASExternal != nil {
		pn, err := prefixWireLen(l.ASExternal.Prefix)
		if err != nil {
			return 0, err
		}
		n = 4 + pn + 24
		set++
	}
	if l.NSSAExternal != nil {
		pn, err := prefixWireLen(l.NSSAExternal.Prefix)
		if err != nil {
			return 0, err
		}
		n = 4 + pn + 24
		set++
	}
	if l.LinkLocal != nil {
		n = 20
		set++
	}
	if l.Unknown != nil {
		n = len(l.Unknown.Payload)
		set++
	}
	if set != 1 {
		if set == 0 {
			return 0, ErrMissingBody
		}
		return 0, ErrBodyMismatch
	}
	if n > math.MaxUint16-LSAHeaderLen {
		return 0, ErrLSALength
	}
	return n, nil
}

func prefixWireLen(p Prefix) (int, error) {
	if p.PrefixLength > 128 {
		return 0, ErrPrefixLength
	}
	nbytes := (int(p.PrefixLength) + 7) / 8
	if err := validateAddressBits(p); err != nil {
		return 0, err
	}
	return 4 + ((nbytes + 3) &^ 3), nil
}

func validateAddressBits(p Prefix) error {
	nbytes := (int(p.PrefixLength) + 7) / 8
	if p.PrefixLength&7 != 0 {
		mask := byte(0xff << uint(8-p.PrefixLength&7))
		if p.Address[nbytes-1]&^mask != 0 {
			return ErrPrefixLength
		}
	}
	for _, v := range p.Address[nbytes:] {
		if v != 0 {
			return ErrPrefixLength
		}
	}
	return nil
}

// Marshal returns a canonical, fully checksummed LSA.
func (l *LSA) Marshal() ([]byte, error) {
	b := make([]byte, l.Len())
	n, err := l.MarshalTo(b)
	if err != nil {
		return nil, err
	}
	return b[:n], nil
}

// MarshalTo writes a canonical LSA into dst and returns the number of
// bytes written. Age, type and body are validated; length and checksum
// are derived from the body.
func (l *LSA) MarshalTo(dst []byte) (int, error) {
	bodyLen, err := l.bodyLen()
	if err != nil {
		return 0, err
	}
	total := LSAHeaderLen + bodyLen
	if len(dst) < total {
		return 0, at("lsa", len(dst), ErrBufferTooSmall)
	}
	h := l.Header
	h.Type = l.effectiveType()
	if h.Type == 0 {
		return 0, at("ls type", 2, ErrLSAType)
	}
	if !h.Type.valid() {
		return 0, at("ls type", 2, ErrLSAType)
	}
	if h.AgeSeconds() > MaxAge {
		return 0, at("ls age", 0, ErrAge)
	}
	h.Length = uint16(total)
	h.Checksum = 0
	off, err := h.MarshalTo(dst[:LSAHeaderLen])
	if err != nil {
		return 0, err
	}
	if err := l.writeBody(dst[off:total]); err != nil {
		return 0, err
	}
	x, y := fletcherChecksum(dst[:total])
	dst[16], dst[17] = x, y
	return total, nil
}

func (l *LSA) defaultType() LSAType {
	switch {
	case l.Router != nil:
		return LSATypeRouter
	case l.Network != nil:
		return LSATypeNetwork
	case l.InterAreaRouter != nil:
		return LSATypeInterAreaRouter
	case l.Prefix != nil:
		if l.Header.Type != 0 {
			return l.Header.Type
		}
		return LSATypeIntraAreaPrefix
	case l.ASExternal != nil:
		return LSATypeASExternal
	case l.NSSAExternal != nil:
		return LSATypeNSSAExternal
	case l.LinkLocal != nil:
		return LSATypeLinkLocal
	}
	return 0
}

func (l *LSA) effectiveType() LSAType {
	if l.Header.Type != 0 {
		return l.Header.Type
	}
	return l.defaultType()
}

func (l *LSA) checkBodyType(t LSAType) error {
	code := t.FunctionCode()
	switch {
	case l.Router != nil && code != LSAFunctionRouter:
		return ErrBodyMismatch
	case l.Network != nil && code != LSAFunctionNetwork:
		return ErrBodyMismatch
	case l.InterAreaRouter != nil && code != LSAFunctionInterAreaRouter:
		return ErrBodyMismatch
	case l.Prefix != nil && code != LSAFunctionInterAreaPrefix && code != LSAFunctionIntraAreaPrefix:
		return ErrBodyMismatch
	case l.ASExternal != nil && code != LSAFunctionASExternal:
		return ErrBodyMismatch
	case l.NSSAExternal != nil && code != LSAFunctionNSSAExternal:
		return ErrBodyMismatch
	case l.LinkLocal != nil && code != LSAFunctionLinkLocal:
		return ErrBodyMismatch
	case l.Unknown != nil && t == 0:
		return ErrLSAType
	}
	return nil
}

func (l *LSA) writeBody(dst []byte) error {
	t := l.effectiveType()
	switch {
	case l.Router != nil:
		if l.Router.Flags&0xfff0 != 0 {
			return ErrReserved
		}
		binary.BigEndian.PutUint16(dst[0:2], l.Router.Flags)
		binary.BigEndian.PutUint16(dst[2:4], uint16(len(l.Router.Links)))
		for i, link := range l.Router.Links {
			if link.Type < RouterLinkPointToPoint || link.Type > RouterLinkPointToMultiPoint {
				return ErrLSAType
			}
			off := 4 + 16*i
			binary.BigEndian.PutUint16(dst[off:off+2], link.Type)
			binary.BigEndian.PutUint16(dst[off+2:off+4], link.Metric)
			binary.BigEndian.PutUint32(dst[off+4:off+8], link.InterfaceID)
			binary.BigEndian.PutUint32(dst[off+8:off+12], link.NeighborInterfaceID)
			binary.BigEndian.PutUint32(dst[off+12:off+16], link.NeighborRouterID)
		}
	case l.Network != nil:
		dst[0], dst[1], dst[2], dst[3] = 0, 0, 0, 0
		copy(dst[4:20], l.Network.LinkLocalAddress[:])
		for i, id := range l.Network.Neighbors {
			binary.BigEndian.PutUint32(dst[20+4*i:24+4*i], id)
		}
	case l.InterAreaRouter != nil:
		dst[0], dst[1], dst[2], dst[3] = 0, 0, 0, 0
		binary.BigEndian.PutUint32(dst[4:8], l.InterAreaRouter.DestinationRouterID)
	case l.Prefix != nil:
		if t.FunctionCode() == LSAFunctionIntraAreaPrefix {
			binary.BigEndian.PutUint16(dst[0:2], uint16(len(l.Prefix.Prefixes)))
			dst[2], dst[3] = 0, 0
			off := 4
			for _, p := range l.Prefix.Prefixes {
				n, err := writePrefix(dst[off:], p)
				if err != nil {
					return err
				}
				off += n
			}
		} else {
			if _, err := writePrefix(dst, l.Prefix.Prefixes[0]); err != nil {
				return err
			}
		}
	case l.ASExternal != nil:
		return writeASExternal(dst, l.ASExternal)
	case l.NSSAExternal != nil:
		return writeASExternal(dst, l.NSSAExternal)
	case l.LinkLocal != nil:
		dst[0], dst[1], dst[2], dst[3] = 0, 0, 0, 0
		copy(dst[4:20], l.LinkLocal.LinkLocalAddress[:])
	case l.Unknown != nil:
		copy(dst, l.Unknown.Payload)
	default:
		return ErrMissingBody
	}
	return nil
}

func writeASExternal(dst []byte, x *ASExternalLSA) error {
	if x.Flags&0xf8 != 0 {
		return ErrReserved
	}
	if x.Metric > 0xffffff {
		return ErrBodyLength
	}
	if x.ReferencedLSAType&0xffff0000 != 0 {
		return ErrReserved
	}
	dst[0] = x.Flags
	dst[1] = byte(x.Metric >> 16)
	dst[2] = byte(x.Metric >> 8)
	dst[3] = byte(x.Metric)
	n, err := writePrefix(dst[4:], x.Prefix)
	if err != nil {
		return err
	}
	off := 4 + n
	binary.BigEndian.PutUint32(dst[off:off+4], x.ReferencedLSAType)
	copy(dst[off+4:off+20], x.ForwardingAddress[:])
	binary.BigEndian.PutUint32(dst[off+20:off+24], x.ExternalRouteTag)
	return nil
}

func writePrefix(dst []byte, p Prefix) (int, error) {
	n, err := prefixWireLen(p)
	if err != nil {
		return 0, err
	}
	if len(dst) < n {
		return 0, ErrBufferTooSmall
	}
	dst[0] = p.PrefixLength
	dst[1] = p.PrefixOptions
	dst[2], dst[3] = 0, 0
	nbytes := (int(p.PrefixLength) + 7) / 8
	copy(dst[4:4+nbytes], p.Address[:nbytes])
	for i := 4 + nbytes; i < n; i++ {
		dst[i] = 0
	}
	return n, nil
}

// MarshalBinary implements encoding.BinaryMarshaler.
func (l *LSA) MarshalBinary() ([]byte, error) { return l.Marshal() }

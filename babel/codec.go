package babel

import (
	"encoding/binary"
	"fmt"
	"net/netip"
	"sort"
)

const (
	// HelloUnicastFlag marks a Unicast Hello.
	HelloUnicastFlag uint16 = 0x8000

	// UpdatePrefixFlag tells the receiver to install a new default prefix.
	UpdatePrefixFlag uint8 = 0x80
	// UpdateRouterIDFlag tells the receiver to derive a default router-id from
	// the low-order 8 octets of the advertised IPv6 prefix.
	UpdateRouterIDFlag uint8 = 0x40
)

// TLV is implemented by every decoded Babel TLV.
type TLV interface {
	Kind() uint8
}

// Pad1 is the one-octet Pad1 TLV.
type Pad1 struct{}

func (Pad1) Kind() uint8 { return TypePad1 }

// PadN is a padding TLV with zero-filled body bytes.
type PadN struct {
	Length uint8
}

func (PadN) Kind() uint8 { return TypePadN }

// Hello is the RFC 8966 Hello TLV.
type Hello struct {
	Flags    uint16
	SeqNo    SeqNo
	Interval uint16
}

func (Hello) Kind() uint8 { return TypeHello }

// IHU is the RFC 8966 I Heard You TLV.  Address is the destination address of
// the neighbour being acknowledged.
type IHU struct {
	AE       AddressEncoding
	RxCost   uint16
	Interval uint16
	Address  netip.Addr
}

func (IHU) Kind() uint8 { return TypeIHU }

// RouterIDTLV installs a default router-id for subsequent Update TLVs.
type RouterIDTLV struct {
	RouterID RouterID
}

func (RouterIDTLV) Kind() uint8 { return TypeRouterID }

// NextHopTLV installs a default next-hop for subsequent Update TLVs.
type NextHopTLV struct {
	AE      AddressEncoding
	NextHop netip.Addr
}

func (NextHopTLV) Kind() uint8 { return TypeNextHop }

// Update advertises one route.  Prefix is the fully expanded prefix.  Omitted
// is the number of leading prefix octets inherited from the current default
// prefix during wire encoding.  RouterID and NextHop are filled in by the
// decoder; on encoding they are supplied by preceding Router-Id and Next-Hop
// TLVs (or by the R flag while using a full IPv6 prefix).
type Update struct {
	AE       AddressEncoding
	Flags    uint8
	Prefix   netip.Prefix
	Omitted  uint8
	Interval uint16
	SeqNo    SeqNo
	Metric   uint16

	RouterID    RouterID
	HasRouterID bool
	NextHop     netip.Addr
	HasNextHop  bool
}

func (Update) Kind() uint8 { return TypeUpdate }

// RouteRequest requests an update for one prefix.  A zero Prefix denotes a
// wildcard full-table request.
type RouteRequest struct {
	AE     AddressEncoding
	Prefix netip.Prefix
}

func (RouteRequest) Kind() uint8 { return TypeRouteRequest }

// SeqNoRequest asks the source identified by RouterID for a new sequence
// number.
type SeqNoRequest struct {
	AE       AddressEncoding
	Prefix   netip.Prefix
	SeqNo    SeqNo
	HopCount uint8
	RouterID RouterID
}

func (SeqNoRequest) Kind() uint8 { return TypeSeqNoRequest }

// AckRequest asks a neighbour to acknowledge a packet.
type AckRequest struct {
	Opaque   uint16
	Interval uint16
}

func (AckRequest) Kind() uint8 { return TypeAckRequest }

// Ack acknowledges a packet and echoes the opaque value of the request.
type Ack struct {
	Opaque uint16
}

func (Ack) Kind() uint8 { return TypeAck }

// UnknownTLV preserves an uninterpreted TLV body.
type UnknownTLV struct {
	TypeCode uint8
	Body     []byte
}

func (u UnknownTLV) Kind() uint8 { return u.TypeCode }

// Packet is a Babel packet body.
type Packet struct {
	TLVs []TLV
}

// Encode serializes a Babel packet in big-endian RFC 8966 format.
func Encode(p *Packet) ([]byte, error) {
	if p == nil {
		return nil, fmt.Errorf("babel: nil packet")
	}
	state := newEncoderState()
	body := make([]byte, 0, 256)
	for _, tlv := range p.TLVs {
		wire, err := encodeTLV(tlv, state)
		if err != nil {
			return nil, err
		}
		if len(body)+len(wire) > MaxPacketBody {
			return nil, fmt.Errorf("babel: packet body exceeds %d octets", MaxPacketBody)
		}
		body = append(body, wire...)
	}
	out := make([]byte, HeaderSize+len(body))
	out[0] = Magic
	out[1] = Version
	binary.BigEndian.PutUint16(out[2:4], uint16(len(body)))
	copy(out[4:], body)
	return out, nil
}

// EncodePacket is a synonym for Encode.
func EncodePacket(p *Packet) ([]byte, error) { return Encode(p) }

// Decode parses a Babel packet.  If source is supplied, it is used as the
// implicit next-hop for updates, as required by RFC 8966.
func Decode(data []byte, source ...netip.Addr) (*Packet, error) {
	if len(data) < HeaderSize {
		return nil, fmt.Errorf("babel: packet shorter than %d-octet header", HeaderSize)
	}
	if data[0] != Magic {
		return nil, fmt.Errorf("babel: bad magic %d", data[0])
	}
	if data[1] != Version {
		return nil, fmt.Errorf("babel: unsupported version %d", data[1])
	}
	bodyLen := int(binary.BigEndian.Uint16(data[2:4]))
	if len(data) < HeaderSize+bodyLen {
		return nil, fmt.Errorf("babel: body length %d exceeds packet size %d", bodyLen, len(data)-HeaderSize)
	}
	state := newDecoderState()
	if len(source) > 0 && source[0].IsValid() {
		state.setSource(source[0])
	}
	body := data[HeaderSize : HeaderSize+bodyLen]
	packet := &Packet{}
	for off := 0; off < len(body); {
		typ := body[off]
		if typ == TypePad1 {
			packet.TLVs = append(packet.TLVs, Pad1{})
			off++
			continue
		}
		if off+2 > len(body) {
			return nil, fmt.Errorf("babel: truncated TLV header at octet %d", off)
		}
		length := int(body[off+1])
		if off+2+length > len(body) {
			return nil, fmt.Errorf("babel: TLV type %d length %d exceeds body", typ, length)
		}
		tlv, err := decodeTLV(typ, body[off+2:off+2+length], state)
		if err != nil {
			return nil, err
		}
		packet.TLVs = append(packet.TLVs, tlv)
		off += 2 + length
	}
	return packet, nil
}

// DecodePacket is a synonym for Decode.
func DecodePacket(data []byte, source ...netip.Addr) (*Packet, error) {
	return Decode(data, source...)
}

type encoderState struct {
	defaultPrefix   map[AddressEncoding]netip.Prefix
	defaultRouterID RouterID
	hasRouterID     bool
}

func newEncoderState() *encoderState {
	return &encoderState{defaultPrefix: make(map[AddressEncoding]netip.Prefix)}
}

func encodeTLV(tlv TLV, state *encoderState) ([]byte, error) {
	if tlv == nil {
		return nil, fmt.Errorf("babel: nil TLV")
	}
	switch v := tlv.(type) {
	case Pad1:
		return []byte{TypePad1}, nil
	case *Pad1:
		return []byte{TypePad1}, nil
	case PadN:
		return encodeBody(TypePadN, make([]byte, v.Length))
	case *PadN:
		return encodeBody(TypePadN, make([]byte, v.Length))
	case Hello:
		body := make([]byte, 6)
		binary.BigEndian.PutUint16(body[0:2], v.Flags)
		binary.BigEndian.PutUint16(body[2:4], v.SeqNo)
		binary.BigEndian.PutUint16(body[4:6], v.Interval)
		return encodeBody(TypeHello, body)
	case *Hello:
		return encodeTLV(*v, state)
	case IHU:
		return encodeIHU(v)
	case *IHU:
		return encodeTLV(*v, state)
	case RouterIDTLV:
		body := v.RouterID
		out, err := encodeBody(TypeRouterID, body[:])
		if err == nil {
			state.defaultRouterID = v.RouterID
			state.hasRouterID = true
		}
		return out, err
	case *RouterIDTLV:
		return encodeTLV(*v, state)
	case NextHopTLV:
		body, err := encodeAddress(v.AE, v.NextHop, true)
		if err != nil {
			return nil, err
		}
		return encodeBody(TypeNextHop, body)
	case *NextHopTLV:
		return encodeTLV(*v, state)
	case Update:
		return encodeUpdate(v, state)
	case *Update:
		return encodeTLV(*v, state)
	case RouteRequest:
		return encodeRouteRequest(v)
	case *RouteRequest:
		return encodeTLV(*v, state)
	case SeqNoRequest:
		return encodeSeqNoRequest(v)
	case *SeqNoRequest:
		return encodeTLV(*v, state)
	case AckRequest:
		if v.Interval == 0 {
			return nil, fmt.Errorf("babel: Ack Request interval must be non-zero")
		}
		body := make([]byte, 4)
		binary.BigEndian.PutUint16(body[0:2], v.Opaque)
		binary.BigEndian.PutUint16(body[2:4], v.Interval)
		return encodeBody(TypeAckRequest, body)
	case *AckRequest:
		return encodeTLV(*v, state)
	case Ack:
		body := make([]byte, 2)
		binary.BigEndian.PutUint16(body, v.Opaque)
		return encodeBody(TypeAck, body)
	case *Ack:
		return encodeTLV(*v, state)
	case UnknownTLV:
		if v.TypeCode == TypePad1 {
			return nil, fmt.Errorf("babel: Pad1 cannot carry a body")
		}
		return encodeBody(v.TypeCode, v.Body)
	case *UnknownTLV:
		return encodeTLV(*v, state)
	default:
		return nil, fmt.Errorf("babel: unsupported TLV type %T", tlv)
	}
}

func encodeBody(typ uint8, body []byte) ([]byte, error) {
	if typ == TypePad1 {
		if len(body) != 0 {
			return nil, fmt.Errorf("babel: Pad1 body must be empty")
		}
		return []byte{TypePad1}, nil
	}
	if len(body) > 255 {
		return nil, fmt.Errorf("babel: TLV type %d body length %d exceeds 255", typ, len(body))
	}
	out := make([]byte, 2+len(body))
	out[0] = typ
	out[1] = uint8(len(body))
	copy(out[2:], body)
	return out, nil
}

func encodeAddress(ae AddressEncoding, addr netip.Addr, allowLinkLocal bool) ([]byte, error) {
	if !addr.IsValid() {
		return nil, fmt.Errorf("babel: invalid address")
	}
	wantAE := AEIPv4
	if addr.Is6() {
		wantAE = AEIPv6
		if allowLinkLocal && addr.IsLinkLocalUnicast() {
			wantAE = AELinkLocalIPv6
		}
	}
	if ae == 0 {
		ae = wantAE
	}
	if ae != wantAE {
		return nil, fmt.Errorf("babel: AE %d does not match address %s", ae, addr)
	}
	var body [18]byte
	body[0] = byte(ae)
	body[1] = 0
	if addr.Is4() {
		a4 := addr.As4()
		copy(body[2:6], a4[:])
		return body[:6], nil
	}
	if ae == AELinkLocalIPv6 {
		if !addr.IsLinkLocalUnicast() {
			return nil, fmt.Errorf("babel: AE 3 requires a link-local IPv6 address")
		}
		a16 := addr.As16()
		copy(body[2:10], a16[8:])
		return body[:10], nil
	}
	a16 := addr.As16()
	copy(body[2:18], a16[:])
	return body[:18], nil
}

func encodeIHU(v IHU) ([]byte, error) {
	if v.AE == AEIPv4ViaIPv6 || (v.AE != 0 && v.AE.AddrBits() == 0) {
		return nil, fmt.Errorf("babel: invalid IHU AE %d", v.AE)
	}
	if v.Interval == 0 {
		return nil, fmt.Errorf("babel: IHU interval must be non-zero")
	}
	bodyLen := 6
	if v.AE != 0 {
		bodyLen += addrWireLen(v.AE)
	}
	body := make([]byte, bodyLen)
	body[0] = byte(v.AE)
	body[1] = 0
	binary.BigEndian.PutUint16(body[2:4], v.RxCost)
	binary.BigEndian.PutUint16(body[4:6], v.Interval)
	if v.AE != 0 {
		if err := putAddress(body[6:], v.AE, v.Address); err != nil {
			return nil, err
		}
	}
	return encodeBody(TypeIHU, body)
}

func encodeUpdate(v Update, state *encoderState) ([]byte, error) {
	if v.AE == 0 || v.AE.AddrBits() == 0 {
		return nil, fmt.Errorf("babel: invalid Update AE %d", v.AE)
	}
	if !v.Prefix.IsValid() {
		return nil, fmt.Errorf("babel: invalid Update prefix")
	}
	v.Prefix = v.Prefix.Masked()
	if err := validatePrefixAE(v.AE, v.Prefix); err != nil {
		return nil, err
	}
	if v.Interval == 0 {
		return nil, fmt.Errorf("babel: Update interval must be non-zero")
	}
	if v.Prefix.Bits() > v.AE.AddrBits() {
		return nil, fmt.Errorf("babel: Update prefix length exceeds AE")
	}
	var full [16]byte
	if v.Prefix.Addr().Is4() {
		a4 := v.Prefix.Addr().As4()
		copy(full[:], a4[:])
	} else {
		full = v.Prefix.Addr().As16()
	}
	needed := (v.Prefix.Bits() + 7) / 8
	omitted := int(v.Omitted)
	if omitted < 0 || omitted > needed {
		return nil, fmt.Errorf("babel: omitted prefix octets %d out of range", omitted)
	}
	if omitted > 0 {
		def, ok := state.defaultPrefix[v.AE]
		if !ok {
			return nil, fmt.Errorf("babel: prefix compression without a default prefix")
		}
		var defFull [16]byte
		if def.Addr().Is4() {
			a4 := def.Addr().As4()
			copy(defFull[:], a4[:])
		} else {
			defFull = def.Addr().As16()
		}
		if !equalBytes(full[:omitted], defFull[:omitted]) {
			return nil, fmt.Errorf("babel: omitted prefix bytes do not match default prefix")
		}
	}
	if v.Flags&UpdateRouterIDFlag != 0 {
		if v.AE != AEIPv6 && v.AE != AELinkLocalIPv6 {
			return nil, fmt.Errorf("babel: R flag requires an IPv6 prefix")
		}
		derived, ok := RouterIDFromAddr(v.Prefix.Addr())
		if !ok {
			return nil, fmt.Errorf("babel: cannot derive router-id from prefix")
		}
		if !v.RouterID.IsZero() && v.RouterID != derived {
			return nil, fmt.Errorf("babel: router-id %s does not match prefix-derived %s", v.RouterID, derived)
		}
	}
	body := make([]byte, 10+needed-omitted)
	body[0] = byte(v.AE)
	body[1] = v.Flags
	body[2] = uint8(v.Prefix.Bits())
	body[3] = uint8(omitted)
	binary.BigEndian.PutUint16(body[4:6], v.Interval)
	binary.BigEndian.PutUint16(body[6:8], v.SeqNo)
	binary.BigEndian.PutUint16(body[8:10], v.Metric)
	copy(body[10:], full[omitted:needed])
	if v.Flags&UpdatePrefixFlag != 0 {
		state.defaultPrefix[v.AE] = v.Prefix
	}
	return encodeBody(TypeUpdate, body)
}

func encodeRouteRequest(v RouteRequest) ([]byte, error) {
	if v.AE == 0 {
		if v.Prefix.IsValid() && v.Prefix.Bits() != 0 {
			return nil, fmt.Errorf("babel: wildcard request must have zero plen")
		}
		return encodeBody(TypeRouteRequest, []byte{0, 0})
	}
	if !v.Prefix.IsValid() {
		return nil, fmt.Errorf("babel: invalid requested prefix")
	}
	if err := validatePrefixAE(v.AE, v.Prefix); err != nil {
		return nil, err
	}
	bytes, err := PrefixBytes(v.Prefix)
	if err != nil {
		return nil, err
	}
	body := make([]byte, 2+len(bytes))
	body[0] = byte(v.AE)
	body[1] = uint8(v.Prefix.Bits())
	copy(body[2:], bytes)
	return encodeBody(TypeRouteRequest, body)
}

func encodeSeqNoRequest(v SeqNoRequest) ([]byte, error) {
	if v.AE == 0 || !v.Prefix.IsValid() {
		return nil, fmt.Errorf("babel: seqno request requires a concrete prefix")
	}
	if err := validatePrefixAE(v.AE, v.Prefix); err != nil {
		return nil, err
	}
	if v.HopCount == 0 {
		return nil, fmt.Errorf("babel: seqno request hop count must be non-zero")
	}
	bytes, err := PrefixBytes(v.Prefix)
	if err != nil {
		return nil, err
	}
	body := make([]byte, 14+len(bytes))
	body[0] = byte(v.AE)
	body[1] = uint8(v.Prefix.Bits())
	binary.BigEndian.PutUint16(body[2:4], v.SeqNo)
	body[4] = v.HopCount
	body[5] = 0
	copy(body[6:14], v.RouterID[:])
	copy(body[14:], bytes)
	return encodeBody(TypeSeqNoRequest, body)
}

type decoderState struct {
	defaultPrefix   map[AddressEncoding]netip.Prefix
	defaultRouterID RouterID
	hasRouterID     bool
	nextHop         map[string]netip.Addr
}

func newDecoderState() *decoderState {
	return &decoderState{
		defaultPrefix: make(map[AddressEncoding]netip.Prefix),
		nextHop:       make(map[string]netip.Addr),
	}
}

func (s *decoderState) setSource(addr netip.Addr) {
	family := "ipv4"
	if addr.Is6() {
		family = "ipv6"
	}
	s.nextHop[family] = addr
}

func decodeTLV(typ uint8, body []byte, state *decoderState) (TLV, error) {
	switch typ {
	case TypePad1:
		if len(body) != 0 {
			return nil, fmt.Errorf("babel: Pad1 with a body")
		}
		return Pad1{}, nil
	case TypePadN:
		return PadN{Length: uint8(len(body))}, nil
	case TypeHello:
		if len(body) != 6 {
			return nil, fmt.Errorf("babel: Hello TLV length %d, want 6", len(body))
		}
		return Hello{
			Flags:    binary.BigEndian.Uint16(body[0:2]),
			SeqNo:    binary.BigEndian.Uint16(body[2:4]),
			Interval: binary.BigEndian.Uint16(body[4:6]),
		}, nil
	case TypeIHU:
		return decodeIHU(body)
	case TypeRouterID:
		if len(body) != 8 {
			return nil, fmt.Errorf("babel: Router-Id TLV length %d, want 8", len(body))
		}
		var id RouterID
		copy(id[:], body)
		state.defaultRouterID = id
		state.hasRouterID = true
		return RouterIDTLV{RouterID: id}, nil
	case TypeNextHop:
		ae, addr, err := decodeAddress(body)
		if err != nil {
			return nil, fmt.Errorf("babel: Next Hop: %w", err)
		}
		if ae == AEIPv4ViaIPv6 {
			return nil, fmt.Errorf("babel: Next Hop must not use AE 4")
		}
		state.nextHop[ae.AddressFamily()] = addr
		return NextHopTLV{AE: ae, NextHop: addr}, nil
	case TypeUpdate:
		return decodeUpdate(body, state)
	case TypeRouteRequest:
		return decodeRouteRequest(body)
	case TypeSeqNoRequest:
		return decodeSeqNoRequest(body)
	case TypeAckRequest:
		if len(body) != 4 {
			return nil, fmt.Errorf("babel: Ack Request TLV length %d, want 4", len(body))
		}
		req := AckRequest{
			Opaque:   binary.BigEndian.Uint16(body[0:2]),
			Interval: binary.BigEndian.Uint16(body[2:4]),
		}
		if req.Interval == 0 {
			return nil, fmt.Errorf("babel: Ack Request interval must be non-zero")
		}
		return req, nil
	case TypeAck:
		if len(body) != 2 {
			return nil, fmt.Errorf("babel: Ack TLV length %d, want 2", len(body))
		}
		return Ack{Opaque: binary.BigEndian.Uint16(body)}, nil
	default:
		return UnknownTLV{TypeCode: typ, Body: append([]byte(nil), body...)}, nil
	}
}

func decodeIHU(body []byte) (IHU, error) {
	if len(body) < 6 {
		return IHU{}, fmt.Errorf("babel: IHU TLV too short")
	}
	ae := AddressEncoding(body[0])
	if ae == AEIPv4ViaIPv6 || (ae != 0 && ae.AddrBits() == 0) {
		return IHU{}, fmt.Errorf("babel: invalid IHU AE %d", ae)
	}
	if ae == 0 {
		if len(body) != 6 {
			return IHU{}, fmt.Errorf("babel: wildcard IHU TLV length %d, want 6", len(body))
		}
		if binary.BigEndian.Uint16(body[4:6]) == 0 {
			return IHU{}, fmt.Errorf("babel: IHU interval must be non-zero")
		}
		return IHU{
			AE:       0,
			RxCost:   binary.BigEndian.Uint16(body[2:4]),
			Interval: binary.BigEndian.Uint16(body[4:6]),
		}, nil
	}
	want := 6 + addrWireLen(ae)
	if len(body) != want {
		return IHU{}, fmt.Errorf("babel: IHU TLV length %d, want %d", len(body), want)
	}
	if binary.BigEndian.Uint16(body[4:6]) == 0 {
		return IHU{}, fmt.Errorf("babel: IHU interval must be non-zero")
	}
	addr, err := getAddress(body[6:], ae)
	if err != nil {
		return IHU{}, err
	}
	return IHU{
		AE:       ae,
		RxCost:   binary.BigEndian.Uint16(body[2:4]),
		Interval: binary.BigEndian.Uint16(body[4:6]),
		Address:  addr,
	}, nil
}

func decodeUpdate(body []byte, state *decoderState) (Update, error) {
	if len(body) < 10 {
		return Update{}, fmt.Errorf("babel: Update TLV too short")
	}
	ae := AddressEncoding(body[0])
	if ae == 0 || ae.AddrBits() == 0 {
		return Update{}, fmt.Errorf("babel: invalid Update AE %d", ae)
	}
	flags := body[1]
	plen := int(body[2])
	omitted := int(body[3])
	if plen > ae.AddrBits() {
		return Update{}, fmt.Errorf("babel: Update plen %d exceeds AE", plen)
	}
	if binary.BigEndian.Uint16(body[4:6]) == 0 {
		return Update{}, fmt.Errorf("babel: Update interval must be non-zero")
	}
	needed := (plen + 7) / 8
	if omitted < 0 || omitted > needed {
		return Update{}, fmt.Errorf("babel: Update omitted %d out of range", omitted)
	}
	suffix := needed - omitted
	if len(body) < 10+suffix {
		return Update{}, fmt.Errorf("babel: Update prefix truncated")
	}
	var full [16]byte
	if omitted > 0 {
		def, ok := state.defaultPrefix[ae]
		if !ok {
			return Update{}, fmt.Errorf("babel: compressed Update without default prefix")
		}
		if def.Addr().Is4() {
			a4 := def.Addr().As4()
			copy(full[:], a4[:])
		} else {
			full = def.Addr().As16()
		}
	}
	copy(full[omitted:needed], body[10:10+suffix])
	prefix, err := PrefixAddress(ae, full[:needed], plen)
	if err != nil {
		return Update{}, err
	}
	up := Update{
		AE:       ae,
		Flags:    flags,
		Prefix:   prefix,
		Omitted:  uint8(omitted),
		Interval: binary.BigEndian.Uint16(body[4:6]),
		SeqNo:    binary.BigEndian.Uint16(body[6:8]),
		Metric:   binary.BigEndian.Uint16(body[8:10]),
	}
	if flags&UpdatePrefixFlag != 0 {
		state.defaultPrefix[ae] = prefix
	}
	if flags&UpdateRouterIDFlag != 0 {
		derived, ok := RouterIDFromAddr(prefix.Addr())
		if !ok {
			return Update{}, fmt.Errorf("babel: R flag on non-IPv6 prefix")
		}
		state.defaultRouterID = derived
		state.hasRouterID = true
	}
	if state.hasRouterID {
		up.RouterID = state.defaultRouterID
		up.HasRouterID = true
	}
	family := ae.AddressFamily()
	if nh, ok := state.nextHop[family]; ok {
		up.NextHop = nh
		up.HasNextHop = true
	}
	return up, nil
}

func decodeRouteRequest(body []byte) (RouteRequest, error) {
	if len(body) < 2 {
		return RouteRequest{}, fmt.Errorf("babel: Route Request TLV too short")
	}
	ae := AddressEncoding(body[0])
	plen := int(body[1])
	if ae == 0 {
		if plen != 0 || len(body) != 2 {
			return RouteRequest{}, fmt.Errorf("babel: malformed wildcard request")
		}
		return RouteRequest{AE: 0}, nil
	}
	bytes, err := PrefixBytesFromWire(ae, plen, body[2:])
	if err != nil {
		return RouteRequest{}, err
	}
	prefix, err := PrefixAddress(ae, bytes, plen)
	if err != nil {
		return RouteRequest{}, err
	}
	return RouteRequest{AE: ae, Prefix: prefix}, nil
}

func decodeSeqNoRequest(body []byte) (SeqNoRequest, error) {
	if len(body) < 14 {
		return SeqNoRequest{}, fmt.Errorf("babel: Seqno Request TLV too short")
	}
	ae := AddressEncoding(body[0])
	if ae == 0 || ae.AddrBits() == 0 {
		return SeqNoRequest{}, fmt.Errorf("babel: invalid Seqno Request AE %d", ae)
	}
	plen := int(body[1])
	bytes, err := PrefixBytesFromWire(ae, plen, body[14:])
	if err != nil {
		return SeqNoRequest{}, err
	}
	prefix, err := PrefixAddress(ae, bytes, plen)
	if err != nil {
		return SeqNoRequest{}, err
	}
	var id RouterID
	copy(id[:], body[6:14])
	hop := body[4]
	if hop == 0 {
		return SeqNoRequest{}, fmt.Errorf("babel: Seqno Request hop count is zero")
	}
	return SeqNoRequest{
		AE:       ae,
		Prefix:   prefix,
		SeqNo:    binary.BigEndian.Uint16(body[2:4]),
		HopCount: hop,
		RouterID: id,
	}, nil
}

func decodeAddress(body []byte) (AddressEncoding, netip.Addr, error) {
	if len(body) < 2 {
		return 0, netip.Addr{}, fmt.Errorf("babel: short address TLV")
	}
	ae := AddressEncoding(body[0])
	if ae.AddrBits() == 0 {
		return 0, netip.Addr{}, fmt.Errorf("babel: invalid AE %d", ae)
	}
	want := 2 + addrWireLen(ae)
	if len(body) != want {
		return 0, netip.Addr{}, fmt.Errorf("babel: address body length %d, want %d", len(body), want)
	}
	addr, err := getAddress(body[2:], ae)
	return ae, addr, err
}

func addrWireLen(ae AddressEncoding) int {
	return ae.WireBytes()
}

func putAddress(dst []byte, ae AddressEncoding, addr netip.Addr) error {
	family := ae.AddressFamily()
	if family == "" {
		return fmt.Errorf("babel: unsupported AE %d", ae)
	}
	if addr.Is4() && family != "ipv4" {
		return fmt.Errorf("babel: IPv4 address with AE %d", ae)
	}
	if addr.Is6() && family != "ipv6" {
		return fmt.Errorf("babel: IPv6 address with AE %d", ae)
	}
	if len(dst) != addrWireLen(ae) {
		return fmt.Errorf("babel: address buffer has length %d", len(dst))
	}
	if addr.Is4() {
		a4 := addr.As4()
		copy(dst, a4[:])
	} else {
		if ae == AELinkLocalIPv6 {
			if !addr.IsLinkLocalUnicast() {
				return fmt.Errorf("babel: AE 3 requires a link-local IPv6 address")
			}
			a16 := addr.As16()
			copy(dst, a16[8:])
			return nil
		}
		a16 := addr.As16()
		copy(dst, a16[:])
	}
	return nil
}

func getAddress(src []byte, ae AddressEncoding) (netip.Addr, error) {
	switch ae {
	case AEIPv4, AEIPv4ViaIPv6:
		if len(src) != 4 {
			return netip.Addr{}, fmt.Errorf("babel: IPv4 address needs 4 octets")
		}
		return netip.AddrFrom4([4]byte{src[0], src[1], src[2], src[3]}), nil
	case AEIPv6:
		if len(src) != 16 {
			return netip.Addr{}, fmt.Errorf("babel: IPv6 address needs 16 octets")
		}
		var a [16]byte
		copy(a[:], src)
		return netip.AddrFrom16(a), nil
	case AELinkLocalIPv6:
		if len(src) != 8 {
			return netip.Addr{}, fmt.Errorf("babel: link-local IPv6 address needs 8 octets")
		}
		a := [16]byte{0xfe, 0x80}
		copy(a[8:], src)
		return netip.AddrFrom16(a), nil
	default:
		return netip.Addr{}, fmt.Errorf("babel: unsupported AE %d", ae)
	}
}

func PrefixBytesFromWire(ae AddressEncoding, plen int, body []byte) ([]byte, error) {
	bits := ae.AddrBits()
	if bits == 0 {
		return nil, fmt.Errorf("babel: unsupported AE %d", ae)
	}
	if plen < 0 || plen > bits {
		return nil, fmt.Errorf("babel: prefix length %d out of range", plen)
	}
	need := (plen + 7) / 8
	if len(body) < need {
		return nil, fmt.Errorf("babel: prefix body has %d octets, need %d", len(body), need)
	}
	return append([]byte(nil), body[:need]...), nil
}

func equalBytes(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

// TLVTypeStrings is useful for diagnostics and stable test output.
var TLVTypeStrings = map[uint8]string{
	TypePad1:         "Pad1",
	TypePadN:         "PadN",
	TypeAckRequest:   "Ack Req",
	TypeAck:          "Ack",
	TypeHello:        "Hello",
	TypeIHU:          "IHU",
	TypeRouterID:     "Router-Id",
	TypeNextHop:      "Next Hop",
	TypeUpdate:       "Update",
	TypeRouteRequest: "Route Request",
	TypeSeqNoRequest: "Seqno Request",
}

// SortTLVsByType is deterministic and convenient for tests.  The wire order of
// update-affecting TLVs must not be changed by callers.
func SortTLVsByType(tlvs []TLV) {
	sort.SliceStable(tlvs, func(i, j int) bool { return tlvs[i].Kind() < tlvs[j].Kind() })
}

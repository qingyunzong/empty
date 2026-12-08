package ospfv3

import (
	"encoding/binary"
	"math"
)

// Hello is the Hello packet body.
type Hello struct {
	InterfaceID            uint32
	RouterPriority         uint8
	Options                uint32 // 24 bits
	HelloInterval          uint16
	DeadInterval           uint16
	DesignatedRouter       uint32
	BackupDesignatedRouter uint32
	Neighbors              []uint32
}

// DatabaseDescription is the Database Description packet body.
type DatabaseDescription struct {
	Options  uint32 // 24 bits
	Flags    uint8
	MTU      uint16
	Reserved uint16
	LSAs     []LSAHeader
}

// LSRRequest is one Link State Request entry.
type LSRRequest struct {
	Type              LSAType
	LinkStateID       uint32
	AdvertisingRouter uint32
}

// LinkStateRequest is the Link State Request packet body.
type LinkStateRequest struct {
	Requests []LSRRequest
}

// LinkStateUpdate is the Link State Update packet body.
type LinkStateUpdate struct {
	LSAs []*LSA
}

// LinkStateAck is the Link State Acknowledgment packet body.
type LinkStateAck struct {
	Headers []LSAHeader
}

// Packet is a decoded OSPFv3 packet. Exactly one body pointer is set.
type Packet struct {
	Header Header
	Hello  *Hello
	DD     *DatabaseDescription
	LSR    *LinkStateRequest
	LSU    *LinkStateUpdate
	LSAck  *LinkStateAck // LSAck is the RFC 5340 Link State Acknowledgment packet.
}

// DecodePacket parses and fully validates one complete OSPFv3 packet.
// LSA fields in the result alias data; the input must stay unchanged while
// the packet is in use. Unknown LSA payloads are copied.
func DecodePacket(data []byte) (*Packet, error) {
	p := &Packet{}
	if err := p.UnmarshalBinary(data); err != nil {
		return nil, err
	}
	return p, nil
}

// ValidatePacket validates an OSPFv3 packet without returning decoded
// structures. It still checks every body, LSA and checksum.
func ValidatePacket(data []byte) error {
	if len(data) < HeaderLen {
		return at("packet", len(data), ErrShortBuffer)
	}
	h, err := DecodeHeader(data)
	if err != nil {
		return err
	}
	if int(h.PacketLength) != len(data) {
		return at("packet length", 2, ErrPacketLength)
	}
	if got := internetChecksum(data, 12); got != h.Checksum {
		return at("packet checksum", 12, ErrChecksum)
	}
	return validatePacketBody(h.Type, data[HeaderLen:], HeaderLen)
}

// Reset clears the packet, dropping all body references.
func (p *Packet) Reset() { *p = Packet{} }

// UnmarshalBinary implements encoding.BinaryUnmarshaler.
func (p *Packet) UnmarshalBinary(data []byte) error {
	if len(data) < HeaderLen {
		return at("packet", len(data), ErrShortBuffer)
	}
	h, err := DecodeHeader(data)
	if err != nil {
		return err
	}
	if int(h.PacketLength) != len(data) {
		return at("packet length", 2, ErrPacketLength)
	}
	if got := internetChecksum(data, 12); got != h.Checksum {
		return at("packet checksum", 12, ErrChecksum)
	}
	body := data[HeaderLen:]
	p.Reset()
	p.Header = h
	return buildPacketBody(h.Type, body, p)
}

func validatePacketBody(t PacketType, body []byte, base int) error {
	switch t {
	case PacketHello:
		return validateHello(body, base)
	case PacketDatabaseDescription:
		return validateDD(body, base)
	case PacketLinkStateRequest:
		return validateLSR(body, base)
	case PacketLinkStateUpdate:
		return validateLSU(body, base)
	case PacketLinkStateAck:
		return validateLSAck(body, base)
	default:
		return at("packet type", 1, ErrPacketType)
	}
}

func buildPacketBody(t PacketType, body []byte, p *Packet) error {
	switch t {
	case PacketHello:
		hello, err := parseHello(body)
		if err != nil {
			return err
		}
		p.Hello = hello
	case PacketDatabaseDescription:
		dd, err := parseDD(body)
		if err != nil {
			return err
		}
		p.DD = dd
	case PacketLinkStateRequest:
		lsr, err := parseLSR(body)
		if err != nil {
			return err
		}
		p.LSR = lsr
	case PacketLinkStateUpdate:
		lsu, err := parseLSU(body)
		if err != nil {
			return err
		}
		p.LSU = lsu
	case PacketLinkStateAck:
		ack, err := parseLSAck(body)
		if err != nil {
			return err
		}
		p.LSAck = ack
	default:
		return at("packet type", 1, ErrPacketType)
	}
	return nil
}

func validateHello(body []byte, base int) error {
	if len(body) < 20 {
		return at("hello", base, ErrBodyLength)
	}
	if (len(body)-20)%4 != 0 {
		return at("hello neighbors", base+20, ErrBodyLength)
	}
	return nil
}

func parseHello(body []byte) (*Hello, error) {
	if err := validateHello(body, HeaderLen); err != nil {
		return nil, err
	}
	h := &Hello{
		InterfaceID:            binary.BigEndian.Uint32(body[0:4]),
		RouterPriority:         body[4],
		Options:                uint32(body[5])<<16 | uint32(body[6])<<8 | uint32(body[7]),
		HelloInterval:          binary.BigEndian.Uint16(body[8:10]),
		DeadInterval:           binary.BigEndian.Uint16(body[10:12]),
		DesignatedRouter:       binary.BigEndian.Uint32(body[12:16]),
		BackupDesignatedRouter: binary.BigEndian.Uint32(body[16:20]),
	}
	n := (len(body) - 20) / 4
	h.Neighbors = make([]uint32, n)
	for i := range h.Neighbors {
		h.Neighbors[i] = binary.BigEndian.Uint32(body[20+i*4 : 24+i*4])
	}
	return h, nil
}

func validateDD(body []byte, base int) error {
	if len(body) < 8 {
		return at("database description", base, ErrBodyLength)
	}
	if body[3]&0xf0 != 0 {
		return at("dd flags", base+3, ErrReserved)
	}
	if binary.BigEndian.Uint16(body[6:8]) != 0 {
		return at("dd reserved", base+6, ErrReserved)
	}
	if (len(body)-8)%LSAHeaderLen != 0 {
		return at("dd lsa headers", base+8, ErrBodyLength)
	}
	for off := 8; off < len(body); off += LSAHeaderLen {
		h, err := DecodeLSAHeader(body[off : off+LSAHeaderLen])
		if err != nil {
			return err
		}
		if int(h.Length) < LSAHeaderLen {
			return at("dd lsa length", base+off+18, ErrLSALength)
		}
	}
	return nil
}

func parseDD(body []byte) (*DatabaseDescription, error) {
	if err := validateDD(body, HeaderLen); err != nil {
		return nil, err
	}
	dd := &DatabaseDescription{
		Options: uint32(body[0])<<16 | uint32(body[1])<<8 | uint32(body[2]),
		Flags:   body[3],
		MTU:     binary.BigEndian.Uint16(body[4:6]),
	}
	n := (len(body) - 8) / LSAHeaderLen
	dd.LSAs = make([]LSAHeader, n)
	for i := 0; i < n; i++ {
		h, _ := DecodeLSAHeader(body[8+i*LSAHeaderLen : 8+(i+1)*LSAHeaderLen])
		dd.LSAs[i] = h
	}
	return dd, nil
}

func validateLSR(body []byte, base int) error {
	if len(body)%12 != 0 {
		return at("link state request", base, ErrBodyLength)
	}
	for off := 0; off < len(body); off += 12 {
		if binary.BigEndian.Uint16(body[off:off+2]) != 0 {
			return at("lsr reserved", base+off, ErrReserved)
		}
		if !LSAType(binary.BigEndian.Uint16(body[off+2 : off+4])).valid() {
			return at("lsr type", base+off+2, ErrLSAType)
		}
	}
	return nil
}

func parseLSR(body []byte) (*LinkStateRequest, error) {
	if err := validateLSR(body, HeaderLen); err != nil {
		return nil, err
	}
	n := len(body) / 12
	r := &LinkStateRequest{Requests: make([]LSRRequest, n)}
	for i := 0; i < n; i++ {
		off := i * 12
		r.Requests[i] = LSRRequest{
			Type:              LSAType(binary.BigEndian.Uint16(body[off+2 : off+4])),
			LinkStateID:       binary.BigEndian.Uint32(body[off+4 : off+8]),
			AdvertisingRouter: binary.BigEndian.Uint32(body[off+8 : off+12]),
		}
	}
	return r, nil
}

func validateLSU(body []byte, base int) error {
	if len(body) < 4 {
		return at("link state update", base, ErrBodyLength)
	}
	count := binary.BigEndian.Uint32(body[0:4])
	if count > uint32((len(body)-4)/LSAHeaderLen) {
		return at("lsa count", base, ErrLSACount)
	}
	off := 4
	for i := uint32(0); i < count; i++ {
		if len(body)-off < LSAHeaderLen {
			return at("lsa header", base+off, ErrShortBuffer)
		}
		h, err := DecodeLSAHeader(body[off : off+LSAHeaderLen])
		if err != nil {
			return err
		}
		end := off + int(h.Length)
		if end > len(body) {
			return at("lsa length", base+off+18, ErrLSALength)
		}
		if err := ValidateLSA(body[off:end]); err != nil {
			return err
		}
		off = end
	}
	if off != len(body) {
		return at("lsa count", base+off, ErrTrailingData)
	}
	return nil
}

func parseLSU(body []byte) (*LinkStateUpdate, error) {
	if err := validateLSU(body, HeaderLen); err != nil {
		return nil, err
	}
	count := int(binary.BigEndian.Uint32(body[0:4]))
	u := &LinkStateUpdate{LSAs: make([]*LSA, count)}
	off := 4
	for i := 0; i < count; i++ {
		h, _ := DecodeLSAHeader(body[off : off+LSAHeaderLen])
		l := &LSA{}
		if err := l.setValidated(h, body[off+LSAHeaderLen:off+int(h.Length)]); err != nil {
			return nil, err
		}
		u.LSAs[i] = l
		off += int(h.Length)
	}
	return u, nil
}

func validateLSAck(body []byte, base int) error {
	if len(body)%LSAHeaderLen != 0 {
		return at("lsa acknowledgment", base, ErrBodyLength)
	}
	for off := 0; off < len(body); off += LSAHeaderLen {
		if _, err := DecodeLSAHeader(body[off : off+LSAHeaderLen]); err != nil {
			return err
		}
	}
	return nil
}

func parseLSAck(body []byte) (*LinkStateAck, error) {
	if err := validateLSAck(body, HeaderLen); err != nil {
		return nil, err
	}
	n := len(body) / LSAHeaderLen
	a := &LinkStateAck{Headers: make([]LSAHeader, n)}
	for i := 0; i < n; i++ {
		h, _ := DecodeLSAHeader(body[i*LSAHeaderLen : (i+1)*LSAHeaderLen])
		a.Headers[i] = h
	}
	return a, nil
}

// Len returns the encoded packet length, or zero if the body is not a
// single well-formed packet body.
func (p *Packet) Len() int {
	n, err := p.bodyLen()
	if err != nil {
		return 0
	}
	return HeaderLen + n
}

func (p *Packet) packetBodyType() (PacketType, int, error) {
	set := 0
	var t PacketType
	n := 0
	if p.Hello != nil {
		if len(p.Hello.Neighbors) > (math.MaxUint16-20)/4 {
			return 0, 0, ErrBodyLength
		}
		n = 20 + 4*len(p.Hello.Neighbors)
		t = PacketHello
		set++
	}
	if p.DD != nil {
		if len(p.DD.LSAs) > (math.MaxUint16-8)/LSAHeaderLen {
			return 0, 0, ErrBodyLength
		}
		n = 8 + LSAHeaderLen*len(p.DD.LSAs)
		t = PacketDatabaseDescription
		set++
	}
	if p.LSR != nil {
		if len(p.LSR.Requests) > (math.MaxUint16)/12 {
			return 0, 0, ErrBodyLength
		}
		n = 12 * len(p.LSR.Requests)
		t = PacketLinkStateRequest
		set++
	}
	if p.LSU != nil {
		n = 4
		for _, l := range p.LSU.LSAs {
			if l == nil {
				return 0, 0, ErrMissingBody
			}
			ln, err := l.bodyLen()
			if err != nil {
				return 0, 0, err
			}
			n += LSAHeaderLen + ln
			if n > math.MaxUint16 {
				return 0, 0, ErrLSALength
			}
		}
		t = PacketLinkStateUpdate
		set++
	}
	if p.LSAck != nil {
		if len(p.LSAck.Headers) > math.MaxUint16/20 {
			return 0, 0, ErrBodyLength
		}
		n = LSAHeaderLen * len(p.LSAck.Headers)
		t = PacketLinkStateAck
		set++
	}
	if set == 0 {
		return 0, 0, ErrMissingBody
	}
	if set != 1 {
		return 0, 0, ErrBodyMismatch
	}
	if n > MaxPacketLen-HeaderLen {
		return 0, 0, ErrPacketLength
	}
	return t, n, nil
}

func (p *Packet) bodyLen() (int, error) {
	_, n, err := p.packetBodyType()
	return n, err
}

// Marshal returns a canonical packet with a derived PacketLength and
// Internet checksum.
func (p *Packet) Marshal() ([]byte, error) {
	_, n, err := p.packetBodyType()
	if err != nil {
		return nil, err
	}
	b := make([]byte, HeaderLen+n)
	written, err := p.MarshalTo(b)
	if err != nil {
		return nil, err
	}
	return b[:written], nil
}

// MarshalTo writes a canonical packet into dst. The body pointer selects
// the packet type; a non-zero Header.Type must agree with it.
func (p *Packet) MarshalTo(dst []byte) (int, error) {
	t, bodyLen, err := p.packetBodyType()
	if err != nil {
		return 0, err
	}
	gotType := p.Header.Type
	if gotType != 0 && gotType != t {
		return 0, at("packet type", 1, ErrBodyMismatch)
	}
	total := HeaderLen + bodyLen
	if len(dst) < total {
		return 0, at("packet", len(dst), ErrBufferTooSmall)
	}
	h := p.Header
	h.Type = t
	if h.Version == 0 {
		h.Version = Version
	}
	if h.Version != Version {
		return 0, at("version", 0, ErrVersion)
	}
	if h.Reserved != 0 {
		return 0, at("reserved", 15, ErrReserved)
	}
	h.PacketLength = uint16(total)
	h.Checksum = 0
	if _, err := h.MarshalTo(dst[:HeaderLen]); err != nil {
		return 0, err
	}
	if err := p.writeBody(t, dst[HeaderLen:total]); err != nil {
		return 0, err
	}
	binary.BigEndian.PutUint16(dst[12:14], internetChecksum(dst[:total], 12))
	return total, nil
}

func (p *Packet) writeBody(t PacketType, dst []byte) error {
	switch t {
	case PacketHello:
		h := p.Hello
		if h.Options > 0xffffff {
			return ErrBodyLength
		}
		binary.BigEndian.PutUint32(dst[0:4], h.InterfaceID)
		dst[4] = h.RouterPriority
		dst[5], dst[6], dst[7] = byte(h.Options>>16), byte(h.Options>>8), byte(h.Options)
		binary.BigEndian.PutUint16(dst[8:10], h.HelloInterval)
		binary.BigEndian.PutUint16(dst[10:12], h.DeadInterval)
		binary.BigEndian.PutUint32(dst[12:16], h.DesignatedRouter)
		binary.BigEndian.PutUint32(dst[16:20], h.BackupDesignatedRouter)
		for i, id := range h.Neighbors {
			binary.BigEndian.PutUint32(dst[20+4*i:24+4*i], id)
		}
	case PacketDatabaseDescription:
		dd := p.DD
		if dd.Options > 0xffffff || dd.Flags&0xf0 != 0 || dd.Reserved != 0 {
			return ErrReserved
		}
		dst[0], dst[1], dst[2], dst[3] = byte(dd.Options>>16), byte(dd.Options>>8), byte(dd.Options), dd.Flags
		binary.BigEndian.PutUint16(dst[4:6], dd.MTU)
		binary.BigEndian.PutUint16(dst[6:8], 0)
		for i := range dd.LSAs {
			if _, err := dd.LSAs[i].MarshalTo(dst[8+i*LSAHeaderLen : 8+(i+1)*LSAHeaderLen]); err != nil {
				return err
			}
		}
	case PacketLinkStateRequest:
		reqs := p.LSR.Requests
		for i, r := range reqs {
			if !r.Type.valid() {
				return ErrLSAType
			}
			off := i * 12
			binary.BigEndian.PutUint16(dst[off:off+2], 0)
			binary.BigEndian.PutUint16(dst[off+2:off+4], uint16(r.Type))
			binary.BigEndian.PutUint32(dst[off+4:off+8], r.LinkStateID)
			binary.BigEndian.PutUint32(dst[off+8:off+12], r.AdvertisingRouter)
		}
	case PacketLinkStateUpdate:
		binary.BigEndian.PutUint32(dst[0:4], uint32(len(p.LSU.LSAs)))
		off := 4
		for _, l := range p.LSU.LSAs {
			n, err := l.MarshalTo(dst[off:])
			if err != nil {
				return err
			}
			off += n
		}
	case PacketLinkStateAck:
		for i := range p.LSAck.Headers {
			if _, err := p.LSAck.Headers[i].MarshalTo(dst[i*LSAHeaderLen : (i+1)*LSAHeaderLen]); err != nil {
				return err
			}
		}
	default:
		return ErrPacketType
	}
	return nil
}

// MarshalBinary implements encoding.BinaryMarshaler.
func (p *Packet) MarshalBinary() ([]byte, error) { return p.Marshal() }

// ParsePacket is an alias for DecodePacket.
func ParsePacket(data []byte) (*Packet, error) { return DecodePacket(data) }

// ParseLSA is an alias for DecodeLSA.
func ParseLSA(data []byte) (*LSA, error) { return DecodeLSA(data) }

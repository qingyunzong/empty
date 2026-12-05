// Package dhcp4 implements RFC 2131 DHCPv4 packet encoding/decoding,
// RFC 3046 Relay Agent Information (Option 82) policy handling, a full
// DORA/RENEW/REBIND/RELEASE/DECLINE/INFORM control-plane server and the glue
// between allocation decisions and the failover package state machine.
package dhcp4

import (
	"encoding/binary"
	"errors"
	"net"
	"net/netip"
)

// RFC 2131 fixed layout constants.
const (
	MagicCookie uint32 = 0x63825363

	MinPacketLen = 236 // fixed 236 bytes without the options area
	MaxPacketLen = 576 // RFC 2131 minimum IP reassembly size

	snameLen = 64
	fileLen  = 128

	flagBroadcast uint16 = 0x8000
)

// BOOTP opcodes.
const (
	OpBootRequest = 1
	OpBootReply   = 2
)

// DHCP message types (Option 53).
type MessageType byte

const (
	MsgDiscover MessageType = 1
	MsgOffer    MessageType = 2
	MsgRequest  MessageType = 3
	MsgDecline  MessageType = 4
	MsgAck      MessageType = 5
	MsgNak      MessageType = 6
	MsgRelease  MessageType = 7
	MsgInform   MessageType = 8
)

func (m MessageType) String() string {
	switch m {
	case MsgDiscover:
		return "DISCOVER"
	case MsgOffer:
		return "OFFER"
	case MsgRequest:
		return "REQUEST"
	case MsgDecline:
		return "DECLINE"
	case MsgAck:
		return "ACK"
	case MsgNak:
		return "NAK"
	case MsgRelease:
		return "RELEASE"
	case MsgInform:
		return "INFORM"
	default:
		return "UNKNOWN"
	}
}

// Standard option codes used by the implementation.
const (
	OptPad           byte = 0
	OptSubnetMask    byte = 1
	OptRouter        byte = 3
	OptDNS           byte = 6
	OptHostName      byte = 12
	OptRequestedIP   byte = 50
	OptLeaseTime     byte = 51
	OptOverload      byte = 52
	OptMsgType       byte = 53
	OptServerID      byte = 54
	OptParameterList byte = 55
	OptMessage       byte = 56
	OptMaxMsgSize    byte = 57
	OptRenewalTime   byte = 58
	OptRebindingTime byte = 59
	OptClientID      byte = 61
	OptRelayAgent    byte = 82
	OptEnd           byte = 255
)

// Overload (Option 52) values.
const (
	OverloadFile  byte = 1
	OverloadSName byte = 2
	OverloadBoth  byte = 3
)

// Option is one TLV option. Options are kept ordered so Option 82 and other
// raw payloads can be echoed byte-for-byte.
type Option struct {
	Code byte
	Data []byte
}

// Packet models a DHCPv4 message plus its overflow areas.
type Packet struct {
	Op      byte
	HType   byte
	HLen    byte
	Hops    byte
	XID     uint32
	Secs    uint16
	Flags   uint16
	CIAddr  netip.Addr
	YIAddr  netip.Addr
	SIAddr  netip.Addr
	GIAddr  netip.Addr
	CHAddr  net.HardwareAddr
	SName   []byte
	File    []byte
	Options []Option
}

// Errors returned by ParsePacket / Serialize.
var (
	ErrShortPacket = errors.New("dhcp4: packet shorter than 236 bytes")
	ErrBadCookie   = errors.New("dhcp4: missing DHCP magic cookie")
	ErrTruncated   = errors.New("dhcp4: truncated option area")
	ErrOversized   = errors.New("dhcp4: option does not fit into packet areas")
)

// ParsePacket decodes a full RFC 2131 message including Option 52 overflow.
func ParsePacket(b []byte) (*Packet, error) {
	if len(b) < MinPacketLen {
		return nil, ErrShortPacket
	}
	if binary.BigEndian.Uint32(b[236:240]) != MagicCookie {
		return nil, ErrBadCookie
	}

	hLen := b[2]
	chLen := int(hLen)
	if chLen > 16 {
		chLen = 16
	}
	chaddr := make(net.HardwareAddr, chLen)
	copy(chaddr, b[28:28+chLen])

	p := &Packet{
		Op:     b[0],
		HType:  b[1],
		HLen:   hLen,
		Hops:   b[3],
		XID:    binary.BigEndian.Uint32(b[4:8]),
		Secs:   binary.BigEndian.Uint16(b[8:10]),
		Flags:  binary.BigEndian.Uint16(b[10:12]),
		CIAddr: addrFrom4(b[12:16]),
		YIAddr: addrFrom4(b[16:20]),
		SIAddr: addrFrom4(b[20:24]),
		GIAddr: addrFrom4(b[24:28]),
		CHAddr: chaddr,
		SName:  copyBytes(b[44 : 44+snameLen]),
		File:   copyBytes(b[108 : 108+fileLen]),
	}

	// First scan only the main options area to discover Option 52. Overflow
	// areas are not touched unless overload actually points at them.
	mainOpts, err := parseOptions(b[240:])
	if err != nil {
		return nil, err
	}

	overload := byte(0)
	if o, ok := firstOption(mainOpts, OptOverload); ok && len(o.Data) > 0 {
		overload = o.Data[0]
	}

	if overload == 0 {
		p.Options = mainOpts
		return p, nil
	}

	// RFC 2131 section 4.1: file area, then sname area, then main area;
	// duplicate codes in later areas are ignored.
	var areas [][]byte
	if overload == OverloadFile || overload == OverloadBoth {
		areas = append(areas, p.File)
	}
	if overload == OverloadSName || overload == OverloadBoth {
		areas = append(areas, p.SName)
	}
	areas = append(areas, b[240:])

	seen := make(map[byte]bool)
	merged := make([]Option, 0, len(mainOpts)+8)
	for _, area := range areas {
		opts, err := parseOptions(area)
		if err != nil {
			return nil, err
		}
		for _, opt := range opts {
			if seen[opt.Code] {
				continue
			}
			seen[opt.Code] = true
			merged = append(merged, opt)
		}
	}
	p.Options = merged
	return p, nil
}

func parseOptions(area []byte) ([]Option, error) {
	var opts []Option
	i := 0
	for i < len(area) {
		code := area[i]
		if code == OptEnd {
			return opts, nil
		}
		if code == OptPad {
			i++
			continue
		}
		// A missing length byte, or a length byte that is itself padding/END,
		// means graceful end of stream in an unused or fully-padded area.
		if i+1 >= len(area) {
			return opts, nil
		}
		length := int(area[i+1])
		if i+2+length > len(area) {
			return nil, ErrTruncated
		}
		data := make([]byte, length)
		copy(data, area[i+2:i+2+length])
		opts = append(opts, Option{Code: code, Data: data})
		i += 2 + length
	}
	return opts, nil
}

// Serialize encodes the packet. When the options do not fit the main area the
// encoder greedily spills into file and then sname, inserting Option 52 as
// prescribed by RFC 2131.
func (p *Packet) Serialize() ([]byte, error) {
	return p.SerializeMax(MaxPacketLen)
}

// SerializeMax encodes with an explicit upper bound.
func (p *Packet) SerializeMax(maxLen int) ([]byte, error) {
	if maxLen < MinPacketLen+4 {
		maxLen = MinPacketLen + 4
	}
	buf := make([]byte, maxLen)
	buf[0] = p.Op
	buf[1] = p.HType
	buf[2] = p.HLen
	buf[3] = p.Hops
	binary.BigEndian.PutUint32(buf[4:8], p.XID)
	binary.BigEndian.PutUint16(buf[8:10], p.Secs)
	binary.BigEndian.PutUint16(buf[10:12], p.Flags)
	putAddr(buf[12:16], p.CIAddr)
	putAddr(buf[16:20], p.YIAddr)
	putAddr(buf[20:24], p.SIAddr)
	putAddr(buf[24:28], p.GIAddr)

	hLen := int(p.HLen)
	if hLen == 0 && len(p.CHAddr) > 0 {
		hLen = len(p.CHAddr)
		buf[2] = byte(hLen)
	}
	if hLen > 16 {
		hLen = 16
	}
	copy(buf[28:28+hLen], p.CHAddr)
	binary.BigEndian.PutUint32(buf[236:240], MagicCookie)

	// Area sizes include one END byte each. splitOptions works in TLV bytes,
	// so every capacity is the full area minus one END marker.
	mainArea := maxLen - MinPacketLen
	fileArea := fileLen
	snameArea := snameLen
	mainCap := mainArea - 1 // END marker
	fileCap := fileArea - 1
	snameCap := snameArea - 1

	for _, opt := range p.Options {
		if len(opt.Data) > 255 {
			return nil, ErrOversized
		}
	}

	// Split with Option 52 (3 TLV bytes) and END already reserved; if nothing
	// spills, the reserved headroom is simply unused and no Option 52 is added.
	main, spill := splitOptions(p.Options, mainCap-3)
	var fileOpts, snameOpts []Option
	overload := byte(0)
	if len(spill) > 0 {
		fileOpts, spill = splitOptions(spill, fileCap)
		overload = OverloadFile
		if len(spill) > 0 {
			snameOpts, spill = splitOptions(spill, snameCap)
			overload = OverloadBoth
			if len(spill) > 0 {
				return nil, ErrOversized
			}
		}
		// RFC 2131: the overload option must be present in the main options
		// area; place it first so it is always reachable.
		main = append([]Option{{Code: OptOverload, Data: []byte{overload}}}, main...)
	}

	writeOptions(buf[240:maxLen], main)
	if len(fileOpts) > 0 {
		writeOptions(buf[108:108+fileLen], fileOpts)
	} else if len(p.File) > 0 {
		copy(buf[108:108+fileLen], p.File)
	}
	if len(snameOpts) > 0 {
		writeOptions(buf[44:44+snameLen], snameOpts)
	} else if len(p.SName) > 0 {
		copy(buf[44:44+snameLen], p.SName)
	}

	// RFC 2131: clients must accept messages of at least 300 octets; pad up.
	length := maxLen
	if length < 300 {
		length = 300
	}
	return buf[:length], nil
}

// splitOptions partitions options so as many as possible fit in an area with
// 2-byte TLV headers each.
func splitOptions(opts []Option, capacity int) (fit, rest []Option) {
	used := 0
	for i, opt := range opts {
		need := 2 + len(opt.Data)
		if used+need > capacity {
			if i == 0 {
				return nil, opts
			}
			return opts[:i], opts[i:]
		}
		used += need
	}
	return opts, nil
}

func writeOptions(area []byte, opts []Option) {
	i := 0
	for _, opt := range opts {
		if len(opt.Data) > 255 {
			// RFC 2131 option length is a single octet.
			return
		}
		end := i + 2 + len(opt.Data)
		// splitOptions reserved the END byte, so fitting TLVs end at most one
		// byte before the area boundary; anything else is a programming error.
		if end > len(area) {
			break
		}
		area[i] = opt.Code
		area[i+1] = byte(len(opt.Data))
		copy(area[i+2:], opt.Data)
		i = end
	}
	if i >= len(area) {
		i = len(area) - 1
	}
	area[i] = OptEnd
	for j := i + 1; j < len(area); j++ {
		area[j] = OptPad
	}
}

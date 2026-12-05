package dhcp4

import (
	"encoding/binary"
	"net"
	"net/netip"
	"time"
)

func firstOption(opts []Option, code byte) (Option, bool) {
	for _, o := range opts {
		if o.Code == code {
			return o, true
		}
	}
	return Option{}, false
}

// GetOption returns the first option with code (first occurrence wins across
// overflow areas).
func (p *Packet) GetOption(code byte) (Option, bool) {
	return firstOption(p.Options, code)
}

// AddOption appends an option preserving order.
func (p *Packet) AddOption(code byte, data []byte) {
	p.Options = append(p.Options, Option{Code: code, Data: copyBytes(data)})
}

// SetOption replaces the first occurrence or appends a new option.
func (p *Packet) SetOption(code byte, data []byte) {
	for i := range p.Options {
		if p.Options[i].Code == code {
			p.Options[i].Data = copyBytes(data)
			return
		}
	}
	p.AddOption(code, data)
}

// DeleteOption removes every occurrence of code.
func (p *Packet) DeleteOption(code byte) {
	kept := make([]Option, 0, len(p.Options))
	for _, o := range p.Options {
		if o.Code != code {
			kept = append(kept, o)
		}
	}
	p.Options = kept
}

// MessageType extracts Option 53.
func (p *Packet) MessageType() (MessageType, bool) {
	o, ok := p.GetOption(OptMsgType)
	if !ok || len(o.Data) == 0 {
		return 0, false
	}
	return MessageType(o.Data[0]), true
}

// Broadcast reports whether the client set the BROADCAST flag bit.
func (p *Packet) Broadcast() bool { return p.Flags&flagBroadcast != 0 }

// ClientKey returns the stable client identifier. Per RFC 2131 section 9.2
// the Client-Identifier option (61), when present, takes precedence over
// chaddr; otherwise the hardware address is used.
func (p *Packet) ClientKey() (id string, hw string) {
	if o, ok := p.GetOption(OptClientID); ok && len(o.Data) > 0 {
		return string(o.Data), p.CHAddr.String()
	}
	return "", p.CHAddr.String()
}

// RequestedIP returns Option 50.
func (p *Packet) RequestedIP() (netip.Addr, bool) {
	o, ok := p.GetOption(OptRequestedIP)
	if !ok || len(o.Data) < 4 {
		return netip.Addr{}, false
	}
	return addrFrom4(o.Data[:4]), true
}

// ServerID returns Option 54.
func (p *Packet) ServerID() (netip.Addr, bool) {
	o, ok := p.GetOption(OptServerID)
	if !ok || len(o.Data) < 4 {
		return netip.Addr{}, false
	}
	return addrFrom4(o.Data[:4]), true
}

// LeaseDuration returns Option 51.
func (p *Packet) LeaseDuration() (time.Duration, bool) {
	o, ok := p.GetOption(OptLeaseTime)
	if !ok || len(o.Data) < 4 {
		return 0, false
	}
	return time.Duration(binary.BigEndian.Uint32(o.Data[:4])) * time.Second, true
}

// Option builders used by the server.

func msgTypeOption(t MessageType) Option {
	return Option{Code: OptMsgType, Data: []byte{byte(t)}}
}

func ipOption(code byte, addr netip.Addr) Option {
	return Option{Code: code, Data: addr.AsSlice()}
}

func ipListOption(code byte, addrs ...netip.Addr) Option {
	data := make([]byte, 0, 4*len(addrs))
	for _, a := range addrs {
		data = append(data, a.AsSlice()...)
	}
	return Option{Code: code, Data: data}
}

func durationOption(code byte, d time.Duration) Option {
	secs := uint32(d / time.Second)
	data := make([]byte, 4)
	binary.BigEndian.PutUint32(data, secs)
	return Option{Code: code, Data: data}
}

func maskOption(mask net.IPMask) Option {
	return Option{Code: OptSubnetMask, Data: append([]byte(nil), mask...)}
}

func messageOption(text string) Option {
	return Option{Code: OptMessage, Data: []byte(text)}
}

// addrFrom4 converts a 4-byte slice to a canonical IPv4 address.
func addrFrom4(b []byte) netip.Addr {
	if len(b) < 4 {
		return netip.Addr{}
	}
	var arr [4]byte
	copy(arr[:], b[:4])
	return netip.AddrFrom4(arr)
}

func putAddr(dst []byte, addr netip.Addr) {
	if !addr.IsValid() {
		return
	}
	a := addr.As4()
	copy(dst, a[:])
}

func copyBytes(b []byte) []byte {
	out := make([]byte, len(b))
	copy(out, b)
	return out
}

// prefixMask returns the 4-byte mask of an IPv4 prefix.
func prefixMask(p netip.Prefix) net.IPMask {
	ones := p.Masked().Bits()
	return net.CIDRMask(ones, 32)
}

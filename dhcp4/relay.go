package dhcp4

import (
	"errors"
	"net/netip"
)

// RFC 3046 / RFC 3527 / RFC 3993 relay agent sub-option codes.
const (
	RelaySubCircuitID byte = 1  // Agent Circuit ID
	RelaySubRemoteID  byte = 2  // Agent Remote ID
	RelaySubLinkSel   byte = 5  // Link Selection (RFC 3527)
	RelaySubServerID  byte = 11 // DHCP Server Identifier Override (RFC 5107)
)

// ErrBadRelayOption indicates malformed Option 82 payload.
var ErrBadRelayOption = errors.New("dhcp4: malformed relay agent information option")

// SubOption is one TLV inside Option 82.
type SubOption struct {
	Code byte
	Data []byte
}

// RelayInfo is the parsed Relay Agent Information option.
type RelayInfo struct {
	CircuitID []byte
	RemoteID  []byte
	Link      netip.Addr
	ServerID  netip.Addr
	Raw       []byte // original bytes, used for verbatim echo
}

// ParseRelaySubOptions decodes the Option 82 TLV stream.
func ParseRelaySubOptions(data []byte) ([]SubOption, error) {
	var subs []SubOption
	i := 0
	for i < len(data) {
		if i+2 > len(data) {
			return nil, ErrBadRelayOption
		}
		code := data[i]
		length := int(data[i+1])
		if i+2+length > len(data) {
			return nil, ErrBadRelayOption
		}
		payload := make([]byte, length)
		copy(payload, data[i+2:i+2+length])
		subs = append(subs, SubOption{Code: code, Data: payload})
		i += 2 + length
	}
	return subs, nil
}

// EncodeRelaySubOptions serializes sub-options back into an Option 82 payload.
func EncodeRelaySubOptions(subs []SubOption) []byte {
	size := 0
	for _, s := range subs {
		size += 2 + len(s.Data)
	}
	out := make([]byte, 0, size)
	for _, s := range subs {
		out = append(out, s.Code, byte(len(s.Data)))
		out = append(out, s.Data...)
	}
	return out
}

// RelayAgentInfo extracts and decodes Option 82, retaining the raw payload so
// the server can echo it unchanged.
func (p *Packet) RelayAgentInfo() (*RelayInfo, error) {
	opt, ok := p.GetOption(OptRelayAgent)
	if !ok {
		return nil, nil
	}
	subs, err := ParseRelaySubOptions(opt.Data)
	if err != nil {
		return nil, err
	}
	info := &RelayInfo{Raw: copyBytes(opt.Data)}
	for _, sub := range subs {
		switch sub.Code {
		case RelaySubCircuitID:
			info.CircuitID = copyBytes(sub.Data)
		case RelaySubRemoteID:
			info.RemoteID = copyBytes(sub.Data)
		case RelaySubLinkSel:
			if len(sub.Data) >= 4 {
				info.Link = addrFrom4(sub.Data[:4])
			}
		case RelaySubServerID:
			if len(sub.Data) >= 4 {
				info.ServerID = addrFrom4(sub.Data[:4])
			}
		}
	}
	return info, nil
}

// CircuitID returns the raw Agent Circuit ID bytes (empty when absent).
func (r *RelayInfo) CircuitIDString() string {
	if r == nil {
		return ""
	}
	return string(r.CircuitID)
}

// RemoteIDString returns the raw Agent Remote ID bytes (empty when absent).
func (r *RelayInfo) RemoteIDString() string {
	if r == nil {
		return ""
	}
	return string(r.RemoteID)
}

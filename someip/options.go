package someip

import (
	"encoding/binary"
	"errors"
	"net"
)

// L4 protocol numbers used inside endpoint options.
const (
	L4TCP byte = 0x06
	L4UDP byte = 0x11
)

var (
	// ErrOptionType means the option cannot be decoded as an endpoint option.
	ErrOptionType = errors.New("someip: option is not an endpoint option")
	// ErrEndpointLength means the endpoint option body has the wrong size.
	ErrEndpointLength = errors.New("someip: endpoint option length mismatch")
)

// Endpoint is the decoded transport address of an IPv4/IPv6 endpoint,
// multicast or SD-endpoint option.
type Endpoint struct {
	IP       net.IP
	Protocol byte
	Port     uint16
}

const (
	ipv4EndpointBody = 9  // 4 addr + 1 reserved + 1 proto + 2 port + 1 reserved
	ipv6EndpointBody = 21 // 16 addr + 1 reserved + 1 proto + 2 port + 1 reserved
)

// Endpoint decodes an IPv4/IPv6 endpoint-family option. It returns
// ErrOptionType for option types without an endpoint layout and
// ErrEndpointLength when the declared length does not match the type.
func (o *Option) Endpoint() (*Endpoint, error) {
	switch o.Type {
	case OptionIPv4Endpoint, OptionIPv4Multicast, OptionIPv4SDEndpoint:
		if o.Length != ipv4EndpointBody || len(o.Body) != ipv4EndpointBody {
			return nil, ErrEndpointLength
		}
		ip := make(net.IP, net.IPv4len)
		copy(ip, o.Body[0:4])
		return &Endpoint{
			IP:       ip,
			Protocol: o.Body[5],
			Port:     binary.BigEndian.Uint16(o.Body[6:8]),
		}, nil
	case OptionIPv6Endpoint, OptionIPv6Multicast, OptionIPv6SDEndpoint:
		if o.Length != ipv6EndpointBody || len(o.Body) != ipv6EndpointBody {
			return nil, ErrEndpointLength
		}
		ip := make(net.IP, net.IPv6len)
		copy(ip, o.Body[0:16])
		return &Endpoint{
			IP:       ip,
			Protocol: o.Body[17],
			Port:     binary.BigEndian.Uint16(o.Body[18:20]),
		}, nil
	default:
		return nil, ErrOptionType
	}
}

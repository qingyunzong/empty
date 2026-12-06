// Package turn implements the RFC 8656 TURN relay state machine on top of the
// strict RFC 8489 STUN codec in package prescreen.local/ps-a0cd69618e/stun.
//
// It covers allocation lifecycle (authentication challenge, nonce rotation,
// lifetime renewal and immediate teardown, EVEN-PORT / RESERVATION-TOKEN
// reservations), the 300-second permission table, 600-second channel bindings
// with conflict detection, and filtered Send/Data indication and ChannelData
// forwarding. Only the Go standard library is required.
package turn

import (
	"net"
	"strconv"
	"time"
)

// Protocol identifies the transport of a client 5-tuple.
type Protocol byte

const (
	UDP Protocol = 17
)

func (p Protocol) String() string {
	switch p {
	case UDP:
		return "udp"
	default:
		return strconv.Itoa(int(p))
	}
}

// FiveTuple uniquely identifies an allocation (RFC 8656 §2.2).
type FiveTuple struct {
	Client   net.Addr
	Server   net.Addr
	Protocol Protocol
}

func tupleKey(t FiveTuple) string {
	return t.Protocol.String() + "|" + t.Client.String() + "|" + t.Server.String()
}

func ipKey(ip net.IP) string {
	normalized := ip.To4()
	if normalized == nil {
		normalized = ip.To16()
	}
	return normalized.String()
}

func peerKey(ip net.IP, port int) string {
	return ipKey(ip) + ":" + strconv.Itoa(port)
}

// Permission is an IP-level (port-agnostic) inbound/outbound authorization
// with a 300-second lifetime (RFC 8656 §9).
type Permission struct {
	IP       net.IP
	ExpireAt time.Time
}

// Alive reports whether the permission is valid at instant now.
func (p *Permission) Alive(now time.Time) bool { return now.Before(p.ExpireAt) }

// Channel is a ChannelBind entry with a 600-second lifetime (RFC 8656 §11).
type Channel struct {
	Number   uint16
	PeerIP   net.IP
	PeerPort int
	ExpireAt time.Time
}

// Peer returns the bound 5-tuple peer endpoint.
func (c *Channel) Peer() (net.IP, int) { return c.PeerIP, c.PeerPort }

// Alive reports whether the binding is valid at instant now.
func (c *Channel) Alive(now time.Time) bool { return now.Before(c.ExpireAt) }

// Allocation is a single relayed address bound to one client 5-tuple.
type Allocation struct {
	Tuple       FiveTuple
	RelayIP     net.IP
	RelayPort   int
	Username    string
	Realm       string
	Key         []byte
	CreatedAt   time.Time
	ExpireAt    time.Time
	Permissions map[string]*Permission
	Channels    map[uint16]*Channel
	// peerChannel indexes (peer IP,port) -> channel number while bound.
	peerChannel map[string]uint16
	// reservationToken is non-zero when this allocation created an even-port
	// reservation available to a subsequent Allocate.
	reservationToken []byte
}

// Remaining returns the allocation lifetime at instant now.
func (a *Allocation) Remaining(now time.Time) time.Duration {
	if !a.Alive(now) {
		return 0
	}
	return a.ExpireAt.Sub(now)
}

// Alive reports whether the allocation itself has not expired.
func (a *Allocation) Alive(now time.Time) bool { return now.Before(a.ExpireAt) }

// Authenticator resolves the long-term credential key for a username/realm
// pair. Returning an error rejects the request with 401 Unauthorized.
type Authenticator func(username, realm string) (key []byte, err error)

// PacketSink receives every datagram the relay decides to emit. Production
// code wires this to UDP sockets; tests use an in-memory sink.
type PacketSink interface {
	// SendToClient delivers a STUN message or ChannelData frame to a client.
	SendToClient(tuple FiveTuple, packet []byte)
	// SendToPeer delivers application data toward a peer.
	SendToPeer(relay *Allocation, peer *net.UDPAddr, data []byte)
	// PeerReply delivers data arriving from a peer toward the relay back to
	// the owning client as a Data indication or ChannelData frame.
}

// Stats is a point-in-time snapshot exposed for diagnostics.
type Stats struct {
	Allocations int
	Nonces      int
}

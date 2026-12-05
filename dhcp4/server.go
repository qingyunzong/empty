package dhcp4

import (
	"errors"
	"net"
	"net/netip"
	"time"

	"prescreen.local/ps-b22c5dcdd7/failover"
)

// StaticBinding pins a client to an address, either by Option 61 identity or
// by the relay-injected Option 82 circuit / remote identifier.
type StaticBinding struct {
	IP        netip.Addr
	ClientID  string
	CircuitID string
	RemoteID  string
}

// Subnet describes one broadcast domain served via a relay or directly.
type Subnet struct {
	Prefix    netip.Prefix
	PoolStart netip.Addr
	PoolEnd   netip.Addr
	Router    netip.Addr
	DNS       []netip.Addr
	ServerID  netip.Addr
	LeaseTime time.Duration
	Bindings  []StaticBinding

	byCircuit map[string]StaticBinding
	byRemote  map[string]StaticBinding
	byClient  map[string]StaticBinding
}

func (s *Subnet) init() {
	s.byCircuit = make(map[string]StaticBinding)
	s.byRemote = make(map[string]StaticBinding)
	s.byClient = make(map[string]StaticBinding)
	for _, b := range s.Bindings {
		if b.CircuitID != "" {
			s.byCircuit[b.CircuitID] = b
		}
		if b.RemoteID != "" {
			s.byRemote[b.RemoteID] = b
		}
		if b.ClientID != "" {
			s.byClient[b.ClientID] = b
		}
	}
}

func (s *Subnet) binding(clientID, circuit, remote string) (StaticBinding, bool) {
	if clientID != "" {
		if b, ok := s.byClient[clientID]; ok {
			return b, true
		}
	}
	if circuit != "" {
		if b, ok := s.byCircuit[circuit]; ok {
			return b, true
		}
	}
	if remote != "" {
		if b, ok := s.byRemote[remote]; ok {
			return b, true
		}
	}
	return StaticBinding{}, false
}

// Config builds an embedded DHCPv4 control-plane server.
type Config struct {
	ServerID netip.Addr
	Peer     *failover.Peer
	Subnets  []*Subnet
	Clock    failover.Clock
	// DirectClientSubnet serves clients on the local link when no relay
	// giaddr / Option 82 link selection is present.
	DirectClientSubnet *Subnet
}

// Server processes DHCPv4 packets against a failover peer.
type Server struct {
	cfg   Config
	clock failover.Clock
}

// New validates the configuration, splits every pool between the two failover
// roles and returns a ready server.
func New(cfg Config) (*Server, error) {
	if cfg.Peer == nil {
		return nil, errors.New("dhcp4: failover peer is required")
	}
	if !cfg.ServerID.IsValid() || cfg.ServerID.IsUnspecified() {
		return nil, errors.New("dhcp4: server identifier is required")
	}
	clock := cfg.Clock
	if clock == nil {
		clock = systemClock{}
	}
	s := &Server{cfg: cfg, clock: clock}
	now := clock.Now()
	allSubnets := append([]*Subnet(nil), cfg.Subnets...)
	if cfg.DirectClientSubnet != nil {
		allSubnets = append(allSubnets, cfg.DirectClientSubnet)
	}
	seenSubnet := make(map[*Subnet]bool)
	for _, sub := range allSubnets {
		if seenSubnet[sub] {
			continue
		}
		seenSubnet[sub] = true
		sub.init()
		if sub.LeaseTime <= 0 {
			sub.LeaseTime = 24 * time.Hour
		}
		if !sub.ServerID.IsValid() {
			sub.ServerID = cfg.ServerID
		}
		failover.SplitPool(cfg.Peer.Store(), sub.Prefix, sub.PoolStart, sub.PoolEnd,
			cfg.Peer.Role(), now)
	}
	return s, nil
}

// Peer exposes the failover peer driving allocation decisions.
func (s *Server) Peer() *failover.Peer { return s.cfg.Peer }

// Reply is a fully resolved outbound message: encoded packet plus the UDP
// destination chosen from giaddr / ciaddr / broadcast flag / yiaddr.
type Reply struct {
	Packet    *Packet
	Target    netip.Addr
	Port      int
	Broadcast bool
}

// DHCP ports.
const (
	PortServer = 67
	PortClient = 68
)

var broadcastAddr = netip.MustParseAddr("255.255.255.255")

func isUsable(addr netip.Addr) bool {
	return addr.IsValid() && !addr.IsUnspecified()
}

// ServePacket is the main entry point for the embedded control plane. A nil
// reply means the message was consumed silently (RELEASE/DECLINE) or dropped.
func (s *Server) ServePacket(pkt *Packet) *Reply {
	mt, ok := pkt.MessageType()
	if !ok {
		return nil
	}
	relay, _ := pkt.RelayAgentInfo()
	switch mt {
	case MsgDiscover:
		return s.handleDiscover(pkt, relay)
	case MsgRequest:
		return s.handleRequest(pkt, relay)
	case MsgRelease:
		s.handleRelease(pkt)
		return nil
	case MsgDecline:
		s.handleDecline(pkt)
		return nil
	case MsgInform:
		return s.handleInform(pkt, relay)
	default:
		return nil
	}
}

func (s *Server) selectSubnet(pkt *Packet, relay *RelayInfo) *Subnet {
	if relay != nil && isUsable(relay.Link) {
		if sub := s.subnetContaining(relay.Link); sub != nil {
			return sub
		}
	}
	if isUsable(pkt.GIAddr) {
		if sub := s.subnetContaining(pkt.GIAddr); sub != nil {
			return sub
		}
	}
	if isUsable(pkt.CIAddr) {
		if sub := s.subnetContaining(pkt.CIAddr); sub != nil {
			return sub
		}
	}
	// A relay with an unrecognized giaddr must not be silently served from a
	// local-link pool; the direct-client fallback applies only without relay.
	if isUsable(pkt.GIAddr) {
		return nil
	}
	if s.cfg.DirectClientSubnet != nil {
		return s.cfg.DirectClientSubnet
	}
	return nil
}

func (s *Server) subnetContaining(addr netip.Addr) *Subnet {
	for _, sub := range s.cfg.Subnets {
		if sub.Prefix.Contains(addr) {
			return sub
		}
	}
	return nil
}

func (s *Server) baseReply(req *Packet, mt MessageType) *Packet {
	reply := &Packet{
		Op:     OpBootReply,
		HType:  req.HType,
		HLen:   req.HLen,
		XID:    req.XID,
		Secs:   req.Secs,
		Flags:  req.Flags,
		CIAddr: req.CIAddr,
		GIAddr: req.GIAddr,
		CHAddr: append(net.HardwareAddr(nil), req.CHAddr...),
		SIAddr: s.cfg.ServerID,
	}
	reply.AddOption(OptMsgType, []byte{byte(mt)})
	reply.AddOption(OptServerID, s.cfg.ServerID.AsSlice())
	// RFC 3046: relay agent information is echoed verbatim.
	if opt, ok := req.GetOption(OptRelayAgent); ok {
		reply.AddOption(OptRelayAgent, opt.Data)
	}
	return reply
}

func (s *Server) nak(req *Packet, reason string) *Reply {
	reply := s.baseReply(req, MsgNak)
	if reason != "" {
		reply.AddOption(OptMessage, []byte(reason))
	}
	return s.direct(req, reply)
}

func (s *Server) direct(req, reply *Packet) *Reply {
	out := &Reply{Packet: reply, Port: PortClient, Target: broadcastAddr, Broadcast: true}
	if isUsable(req.GIAddr) {
		out.Target = req.GIAddr
		out.Port = PortServer
		out.Broadcast = false
		return out
	}
	if isUsable(req.CIAddr) {
		out.Target = req.CIAddr
		out.Broadcast = false
		return out
	}
	if !req.Broadcast() && isUsable(reply.YIAddr) {
		out.Target = reply.YIAddr
		out.Broadcast = false
	}
	return out
}

func (s *Server) addSubnetOptions(reply *Packet, sub *Subnet, leaseTime time.Duration) {
	reply.AddOption(OptSubnetMask, prefixMask(sub.Prefix))
	if isUsable(sub.Router) {
		reply.AddOption(OptRouter, sub.Router.AsSlice())
	}
	if len(sub.DNS) > 0 {
		reply.AddOption(OptDNS, flattenAddrs(sub.DNS))
	}
	if leaseTime > 0 {
		reply.AddOption(OptLeaseTime, u32Seconds(leaseTime))
		reply.AddOption(OptRenewalTime, u32Seconds(leaseTime/2))
		reply.AddOption(OptRebindingTime, u32Seconds(leaseTime*7/8))
	}
}

func flattenAddrs(addrs []netip.Addr) []byte {
	out := make([]byte, 0, 4*len(addrs))
	for _, a := range addrs {
		out = append(out, a.AsSlice()...)
	}
	return out
}

func u32Seconds(d time.Duration) []byte {
	out := make([]byte, 4)
	out[0] = byte(uint32(d/time.Second) >> 24)
	out[1] = byte(uint32(d/time.Second) >> 16)
	out[2] = byte(uint32(d/time.Second) >> 8)
	out[3] = byte(uint32(d / time.Second))
	return out
}

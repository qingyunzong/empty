package dhcp4

import (
	"context"
	"net"
	"net/netip"
	"testing"
	"time"

	"prescreen.local/ps-b22c5dcdd7/failover"
)

const testMCLT = 10 * time.Second

type testEnv struct {
	clock     *failover.ManualClock
	pair      *failover.HAPair
	primary   *Server
	secondary *Server
	subnet    *Subnet
}

func newTestEnv(t *testing.T) *testEnv {
	t.Helper()
	start := time.Date(2026, 12, 6, 10, 0, 0, 0, time.UTC)
	clock := failover.NewManualClock(start)
	pair := failover.NewHAPair("lab", testMCLT,
		failover.NewMemoryStore(), failover.NewMemoryStore(), clock, 256)
	t.Cleanup(func() { _ = pair.Close() })

	subnet := &Subnet{
		Prefix:    mustPrefix(t, "10.0.0.0/24"),
		PoolStart: mustAddr(t, "10.0.0.10"),
		PoolEnd:   mustAddr(t, "10.0.0.19"), // 10 addresses: 5 primary, 5 secondary
		Router:    mustAddr(t, "10.0.0.1"),
		DNS:       []netip.Addr{mustAddr(t, "10.0.0.53")},
		LeaseTime: time.Hour,
	}

	primary, err := New(Config{
		ServerID:           mustAddr(t, "10.0.0.254"),
		Peer:               pair.Primary,
		Subnets:            []*Subnet{subnet},
		DirectClientSubnet: subnet,
		Clock:              clock,
	})
	if err != nil {
		t.Fatalf("primary server: %v", err)
	}
	secondary, err := New(Config{
		ServerID:           mustAddr(t, "10.0.0.253"),
		Peer:               pair.Secondary,
		Subnets:            []*Subnet{subnet},
		DirectClientSubnet: subnet,
		Clock:              clock,
	})
	if err != nil {
		t.Fatalf("secondary server: %v", err)
	}
	return &testEnv{
		clock:     clock,
		pair:      pair,
		primary:   primary,
		secondary: secondary,
		subnet:    subnet,
	}
}

func newRequest(mt MessageType, xid uint32, hw net.HardwareAddr) *Packet {
	pkt := &Packet{
		Op:     OpBootRequest,
		HType:  1,
		HLen:   byte(len(hw)),
		XID:    xid,
		CHAddr: hw,
		Flags:  flagBroadcast,
	}
	pkt.AddOption(OptMsgType, []byte{byte(mt)})
	return pkt
}

func withClientID(pkt *Packet, id string) *Packet {
	pkt.SetOption(OptClientID, []byte(id))
	return pkt
}

func withRequestedIP(pkt *Packet, addr netip.Addr) *Packet {
	pkt.SetOption(OptRequestedIP, addr.AsSlice())
	return pkt
}

func withServerID(pkt *Packet, addr netip.Addr) *Packet {
	pkt.SetOption(OptServerID, addr.AsSlice())
	return pkt
}

func withRelay(pkt *Packet, giaddr netip.Addr, subs ...SubOption) *Packet {
	pkt.GIAddr = giaddr
	pkt.Hops = 1
	pkt.SetOption(OptRelayAgent, EncodeRelaySubOptions(subs))
	return pkt
}

func waitIdle(t *testing.T, peer *failover.Peer) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	if err := peer.WaitIdle(ctx); err != nil {
		t.Fatalf("BNDUPD did not settle: %v", err)
	}
}

func TestDORAFullLifecycleAndRelayEcho(t *testing.T) {
	env := newTestEnv(t)
	hw := net.HardwareAddr{2, 0, 0, 0, 0, 1}
	xid := uint32(4242)

	discover := withRelay(newRequest(MsgDiscover, xid, hw),
		mustAddr(t, "10.0.0.1"),
		SubOption{Code: RelaySubCircuitID, Data: []byte("vlan10/gi1/0/1")},
		SubOption{Code: RelaySubRemoteID, Data: []byte("rack7")},
	)
	offer := env.primary.ServePacket(discover)
	if offer == nil {
		t.Fatalf("expected OFFER")
	}
	if offer.Packet.YIAddr.String() == "" || offer.Packet.YIAddr.IsUnspecified() {
		t.Fatalf("offer has no yiaddr")
	}
	if offer.Target != mustAddr(t, "10.0.0.1") || offer.Port != PortServer {
		t.Fatalf("relay reply must go back to giaddr:67, got %v:%d", offer.Target, offer.Port)
	}
	echo, ok := offer.Packet.GetOption(OptRelayAgent)
	if !ok {
		t.Fatalf("Option 82 not echoed")
	}
	orig, _ := discover.GetOption(OptRelayAgent)
	if string(echo.Data) != string(orig.Data) {
		t.Fatalf("Option 82 not echoed verbatim: %x vs %x", echo.Data, orig.Data)
	}
	offered := offer.Packet.YIAddr

	// Fresh unacknowledged lead lease must be MCLT-clamped, not the full hour.
	lease, _ := env.pair.Primary.Store().Get(offered)
	if lease.IAExpire.Sub(env.clock.Now()) != testMCLT {
		t.Fatalf("initial lease TTL = %v, want MCLT %v",
			lease.IAExpire.Sub(env.clock.Now()), testMCLT)
	}
	waitIdle(t, env.pair.Primary)

	request := withRelay(withRequestedIP(withServerID(
		newRequest(MsgRequest, xid, hw), mustAddr(t, "10.0.0.254")), offered),
		mustAddr(t, "10.0.0.1"),
		SubOption{Code: RelaySubCircuitID, Data: []byte("vlan10/gi1/0/1")},
		SubOption{Code: RelaySubRemoteID, Data: []byte("rack7")},
	)
	ack := env.primary.ServePacket(request)
	if ack == nil {
		t.Fatalf("expected ACK")
	}
	if mt, _ := ack.Packet.MessageType(); mt != MsgAck {
		t.Fatalf("reply type = %v", mt)
	}
	ackTTL, ok := ack.Packet.LeaseDuration()
	if !ok || ackTTL != time.Hour {
		t.Fatalf("ACK Option 51 = %v ok=%v, want full 1h lease after BNDACK", ackTTL, ok)
	}
	lease, _ = env.pair.Primary.Store().Get(offered)
	if lease.State != failover.StateAllocated || !lease.Bound {
		t.Fatalf("lease not bound: %+v", lease)
	}
	waitIdle(t, env.pair.Primary)

	// The partner must hold the synchronized BNDUPD lease.
	peerLease, ok := env.pair.Secondary.Store().Get(offered)
	if !ok || peerLease.State != failover.StateAllocated {
		t.Fatalf("partner did not receive BNDUPD lease: %+v ok=%v", peerLease, ok)
	}

	// RENEW via unicast ciaddr.
	renew := newRequest(MsgRequest, xid, hw)
	renew.CIAddr = offered
	renew.Flags = 0
	renewReply := env.primary.ServePacket(renew)
	if renewReply == nil || renewReply.Target != offered || renewReply.Broadcast {
		t.Fatalf("renew reply must unicast to ciaddr %v, got %+v", offered, renewReply)
	}

	// RELEASE frees the binding; no reply is emitted.
	release := newRequest(MsgRelease, xid, hw)
	release.CIAddr = offered
	release.Flags = 0
	if r := env.primary.ServePacket(release); r != nil {
		t.Fatalf("RELEASE must not produce a reply")
	}
	lease, _ = env.pair.Primary.Store().Get(offered)
	if lease.State != failover.StateReleased {
		t.Fatalf("release state = %v", lease.State)
	}
}

func TestDeclineAbandonsAddress(t *testing.T) {
	env := newTestEnv(t)
	hw := net.HardwareAddr{2, 0, 0, 0, 0, 2}

	discover := newRequest(MsgDiscover, 7, hw)
	offer := env.primary.ServePacket(discover)
	if offer == nil {
		t.Fatalf("expected offer")
	}
	ip := offer.Packet.YIAddr

	decline := withRequestedIP(newRequest(MsgDecline, 7, hw), ip)
	if r := env.primary.ServePacket(decline); r != nil {
		t.Fatalf("DECLINE must be silent")
	}
	lease, _ := env.pair.Primary.Store().Get(ip)
	if lease.State != failover.StateAbandoned {
		t.Fatalf("state after DECLINE = %v, want ABANDONED", lease.State)
	}

	// A subsequent REQUEST for that address must be NAKed and it must never be
	// re-offered to a different client.
	req := withRequestedIP(withServerID(
		newRequest(MsgRequest, 8, net.HardwareAddr{2, 0, 0, 0, 0, 9}),
		mustAddr(t, "10.0.0.254")), ip)
	nak := env.primary.ServePacket(req)
	if nak == nil {
		t.Fatalf("expected NAK for abandoned address")
	}
	if mt, _ := nak.Packet.MessageType(); mt != MsgNak {
		t.Fatalf("expected NAK, got %v", mt)
	}

	// The primary FREE slice is now exhausted (its other addresses are held by
	// prior tests within the shared store), so the secondary peer must serve a
	// different client from its own disjoint slice.
	otherDiscover := withClientID(newRequest(MsgDiscover, 9,
		net.HardwareAddr{2, 0, 0, 0, 0, 9}), "other-client")
	otherOffer := env.secondary.ServePacket(otherDiscover)
	if otherOffer == nil {
		t.Fatalf("expected offer from secondary FREE pool")
	}
	if otherOffer.Packet.YIAddr == ip {
		t.Fatalf("abandoned IP %v was re-allocated", ip)
	}
}

func TestInformAndBroadcastRouting(t *testing.T) {
	env := newTestEnv(t)
	hw := net.HardwareAddr{2, 0, 0, 0, 0, 3}

	inform := newRequest(MsgInform, 11, hw)
	inform.CIAddr = mustAddr(t, "10.0.0.77")
	inform.Flags = 0
	reply := env.primary.ServePacket(inform)
	if reply == nil {
		t.Fatalf("expected INFORM ACK")
	}
	if reply.Target != mustAddr(t, "10.0.0.77") || reply.Broadcast {
		t.Fatalf("INFORM with ciaddr and no broadcast must unicast, got %+v", reply)
	}
	if _, ok := reply.Packet.GetOption(OptLeaseTime); ok {
		t.Fatalf("INFORM ACK must not carry lease time")
	}

	// No ciaddr + broadcast flag => limited broadcast.
	inform2 := newRequest(MsgInform, 12, hw)
	reply2 := env.primary.ServePacket(inform2)
	if reply2 == nil || !reply2.Broadcast || reply2.Target != broadcastAddr {
		t.Fatalf("expected limited broadcast reply, got %+v", reply2)
	}
}

func TestLinkSelectionSuboption5(t *testing.T) {
	env := newTestEnv(t)
	hw := net.HardwareAddr{2, 0, 0, 0, 0, 4}
	// giaddr is an unrelated relay address; sub-option 5 drives subnet choice.
	discover := withRelay(newRequest(MsgDiscover, 13, hw),
		mustAddr(t, "198.51.100.1"),
		SubOption{Code: RelaySubLinkSel, Data: mustAddr(t, "10.0.0.2").AsSlice()},
	)
	reply := env.primary.ServePacket(discover)
	if reply == nil {
		t.Fatalf("link selection should resolve subnet despite unknown giaddr")
	}
	if !env.subnet.Prefix.Contains(reply.Packet.YIAddr) {
		t.Fatalf("offer %v outside expected subnet", reply.Packet.YIAddr)
	}
	if reply.Target != mustAddr(t, "198.51.100.1") {
		t.Fatalf("reply still targets giaddr, got %v", reply.Target)
	}
}

func TestStaticBindingByCircuitID(t *testing.T) {
	env := newTestEnv(t)
	env.subnet.Bindings = []StaticBinding{{
		IP:        mustAddr(t, "10.0.0.15"),
		CircuitID: "vlan10/static-port",
	}}
	env.subnet.init()

	hw := net.HardwareAddr{2, 0, 0, 0, 0, 5}
	discover := withRelay(newRequest(MsgDiscover, 14, hw),
		mustAddr(t, "10.0.0.1"),
		SubOption{Code: RelaySubCircuitID, Data: []byte("vlan10/static-port")},
	)
	reply := env.primary.ServePacket(discover)
	if reply == nil || reply.Packet.YIAddr != mustAddr(t, "10.0.0.15") {
		t.Fatalf("static binding not honored, got %+v", reply)
	}
}

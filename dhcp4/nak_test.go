package dhcp4

import (
	"net"
	"testing"
)

func TestRequestNAKOnWrongSubnet(t *testing.T) {
	env := newTestEnv(t)
	hw := net.HardwareAddr{3, 0, 0, 0, 0, 1}

	// SELECTING REQUEST with an address outside every served subnet.
	req := withRequestedIP(withServerID(
		newRequest(MsgRequest, 21, hw), mustAddr(t, "10.0.0.254")),
		mustAddr(t, "192.0.2.99"))
	reply := env.primary.ServePacket(req)
	if reply == nil {
		t.Fatalf("expected NAK for off-subnet request")
	}
	if mt, _ := reply.Packet.MessageType(); mt != MsgNak {
		t.Fatalf("reply = %v, want NAK", mt)
	}
}

func TestRequestForeignServerIDIgnored(t *testing.T) {
	env := newTestEnv(t)
	hw := net.HardwareAddr{3, 0, 0, 0, 0, 2}
	req := withRequestedIP(withServerID(
		newRequest(MsgRequest, 22, hw), mustAddr(t, "10.0.0.99")),
		mustAddr(t, "10.0.0.10"))
	if reply := env.primary.ServePacket(req); reply != nil {
		t.Fatalf("REQUEST for a foreign Server ID must be ignored, got %+v", reply)
	}
}

func TestUnknownSubnetSilent(t *testing.T) {
	env := newTestEnv(t)
	hw := net.HardwareAddr{3, 0, 0, 0, 0, 3}

	// A relay from an unknown network and no link-selection sub-option means
	// the server cannot choose a pool and must stay silent.
	disc := withRelay(newRequest(MsgDiscover, 23, hw),
		mustAddr(t, "172.31.255.254"))
	if reply := env.primary.ServePacket(disc); reply != nil {
		t.Fatalf("expected no reply for unknown relay subnet, got %+v", reply)
	}
}

func TestRenewWithoutBindingNAK(t *testing.T) {
	env := newTestEnv(t)
	hw := net.HardwareAddr{3, 0, 0, 0, 0, 4}

	renew := newRequest(MsgRequest, 24, hw)
	renew.CIAddr = mustAddr(t, "10.0.0.11")
	renew.Flags = 0
	reply := env.primary.ServePacket(renew)
	if reply == nil {
		t.Fatalf("expected NAK for unknown client renewal")
	}
	if mt, _ := reply.Packet.MessageType(); mt != MsgNak {
		t.Fatalf("reply = %v, want NAK", mt)
	}
	if reply.Target != mustAddr(t, "10.0.0.11") || reply.Broadcast {
		t.Fatalf("unicast renew NAK must target ciaddr, got %+v", reply)
	}
}

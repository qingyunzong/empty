package dhcp4

import (
	"net"
	"testing"
)

func TestPlainRoundTrip(t *testing.T) {
	hw := net.HardwareAddr{0, 0x0c, 0x29, 0xab, 0xcd, 0xef}
	pkt := &Packet{
		Op:     OpBootRequest,
		HType:  1,
		HLen:   6,
		XID:    0xdeadbeef,
		Flags:  flagBroadcast,
		GIAddr: mustAddr(t, "10.0.0.1"),
		CHAddr: hw,
	}
	pkt.AddOption(OptMsgType, []byte{byte(MsgRequest)})
	pkt.AddOption(OptRequestedIP, mustAddr(t, "10.0.0.20").AsSlice())
	pkt.AddOption(OptClientID, []byte{0x01, 0x02, 0x03})

	wire, err := pkt.Serialize()
	if err != nil {
		t.Fatalf("serialize: %v", err)
	}
	if len(wire) < 300 {
		t.Fatalf("wire %d bytes shorter than 300-octet minimum", len(wire))
	}
	if _, exists := pkt.GetOption(OptOverload); exists {
		t.Fatalf("small packet must not use Option 52")
	}

	parsed, err := ParsePacket(wire)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if parsed.Op != OpBootRequest || parsed.XID != 0xdeadbeef {
		t.Fatalf("fixed fields mismatch: op=%d xid=%x", parsed.Op, parsed.XID)
	}
	if parsed.CHAddr.String() != hw.String() {
		t.Fatalf("chaddr = %s, want %s", parsed.CHAddr, hw)
	}
	if parsed.GIAddr.String() != "10.0.0.1" || !parsed.Broadcast() {
		t.Fatalf("giaddr/flags mismatch: %v broadcast=%v", parsed.GIAddr, parsed.Broadcast())
	}
	if _, ok := parsed.GetOption(OptOverload); ok {
		t.Fatalf("parser must not synthesize Option 52")
	}
	req, ok := parsed.RequestedIP()
	if !ok || req.String() != "10.0.0.20" {
		t.Fatalf("requested IP = %v ok=%v", req, ok)
	}
	id, _ := parsed.ClientKey()
	if id != string([]byte{0x01, 0x02, 0x03}) {
		t.Fatalf("client id = %x", id)
	}
}

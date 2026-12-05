package dhcp4

import (
	"bytes"
	"net"
	"net/netip"
	"testing"
)

func mustPrefix(t *testing.T, cidr string) netip.Prefix {
	t.Helper()
	p, err := netip.ParsePrefix(cidr)
	if err != nil {
		t.Fatalf("parse prefix: %v", err)
	}
	return p
}

func mustAddr(t *testing.T, s string) netip.Addr {
	t.Helper()
	a, err := netip.ParseAddr(s)
	if err != nil {
		t.Fatalf("parse addr %q: %v", s, err)
	}
	return a
}

// TestOption52Overload forces options beyond the main area capacity and
// verifies RFC 2131 spill into file (overload=1) and file+sname (overload=3).
func TestOption52Overload(t *testing.T) {
	pkt := &Packet{
		Op:     OpBootRequest,
		HType:  1,
		HLen:   6,
		XID:    0x12345678,
		CHAddr: net.HardwareAddr{0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff},
	}
	pkt.AddOption(OptMsgType, []byte{byte(MsgDiscover)})
	// Many 50-byte options exceed main+file capacity and still fit individually
	// inside the 63-byte sname overflow area, forcing file+sname overflow.
	for i := 0; i < 8; i++ {
		pkt.AddOption(OptHostName, bytes.Repeat([]byte{byte('A' + i%26)}, 50))
	}
	pkt.AddOption(OptClientID, []byte{0x00, 'c', 'l', 'i', 'e', 'n', 't'})
	pkt.AddOption(OptRelayAgent, EncodeRelaySubOptions([]SubOption{
		{Code: RelaySubCircuitID, Data: []byte("vlan10/port3")},
		{Code: RelaySubRemoteID, Data: []byte("olt-17")},
	}))

	wire, err := pkt.Serialize()
	if err != nil {
		t.Fatalf("serialize: %v", err)
	}
	if len(wire) > MaxPacketLen {
		t.Fatalf("wire length %d exceeds %d", len(wire), MaxPacketLen)
	}

	// Overload must be present in the main area and must require file+sname.
	overloadOff := 240
	if wire[overloadOff] != OptOverload {
		t.Fatalf("first main option code = %d, want Option 52 (%d)",
			wire[overloadOff], OptOverload)
	}
	if wire[overloadOff+2] != OverloadBoth {
		t.Fatalf("overload value = %d, want %d (both areas)", wire[overloadOff+2], OverloadBoth)
	}

	parsed, err := ParsePacket(wire)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	mt, ok := parsed.MessageType()
	if !ok || mt != MsgDiscover {
		t.Fatalf("message type = %v ok=%v, want DISCOVER", mt, ok)
	}
	host, ok := parsed.GetOption(OptHostName)
	if !ok || len(host.Data) != 50 {
		t.Fatalf("overflow hostname not reconstructed (ok=%v len=%d)", ok, len(host.Data))
	}
	cid, ok := parsed.GetOption(OptClientID)
	if !ok || string(cid.Data) != string([]byte{0x00, 'c', 'l', 'i', 'e', 'n', 't'}) {
		t.Fatalf("client id from overflow area not decoded")
	}
	relay, err := parsed.RelayAgentInfo()
	if err != nil || relay == nil {
		t.Fatalf("relay info parse: %v %+v", err, relay)
	}
	if string(relay.CircuitID) != "vlan10/port3" || string(relay.RemoteID) != "olt-17" {
		t.Fatalf("relay sub-options mismatch: %+v", relay)
	}
}

// TestOverloadFirstOccurrence verifies RFC 2131 ordering: the file area option
// stream wins over the main options area when a code appears in both.
func TestOverloadFirstOccurrence(t *testing.T) {
	fileDNS := []byte{10, 0, 0, 53}
	mainDNS := []byte{192, 0, 2, 1}

	pkt := &Packet{
		Op:     OpBootRequest,
		HType:  1,
		HLen:   6,
		CHAddr: net.HardwareAddr{1, 2, 3, 4, 5, 6},
	}
	// Two 150-byte host names exhaust the main area once Option 52 is
	// reserved, so the first DNS spills into the file area while the second
	// stays in the main area; each option stays within the 255-octet limit.
	pkt.AddOption(OptMsgType, []byte{byte(MsgRequest)})
	pkt.AddOption(OptHostName, bytes.Repeat([]byte("X"), 150))
	pkt.AddOption(OptHostName, bytes.Repeat([]byte("Y"), 150))
	pkt.AddOption(OptDNS, fileDNS)
	pkt.AddOption(OptDNS, mainDNS)

	wire, err := pkt.Serialize()
	if err != nil {
		t.Fatalf("serialize: %v", err)
	}
	parsed, err := ParsePacket(wire)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	dns, ok := parsed.GetOption(OptDNS)
	if !ok || !bytes.Equal(dns.Data, fileDNS) {
		t.Fatalf("file-area first occurrence must win, got %v ok=%v", dns.Data, ok)
	}
}

func TestMagicCookieAndTruncation(t *testing.T) {
	if _, err := ParsePacket(make([]byte, 200)); err != ErrShortPacket {
		t.Fatalf("short packet err = %v, want ErrShortPacket", err)
	}
	bad := make([]byte, 300)
	if _, err := ParsePacket(bad); err != ErrBadCookie {
		t.Fatalf("bad cookie err = %v, want ErrBadCookie", err)
	}

	// A TLV whose declared payload runs past the area is genuine truncation.
	trunc := make([]byte, 300)
	trunc[236], trunc[237], trunc[238], trunc[239] = 0x63, 0x82, 0x53, 0x63
	trunc[240] = OptHostName
	trunc[241] = 59 // only 58 area bytes remain, payload overflows
	if _, err := ParsePacket(trunc); err != ErrTruncated {
		t.Fatalf("truncated TLV err = %v, want ErrTruncated", err)
	}
}

func TestClientIdentifierPrecedence(t *testing.T) {
	pkt := &Packet{
		HType:  1,
		HLen:   6,
		CHAddr: net.HardwareAddr{0xde, 0xad, 0xbe, 0xef, 0x00, 0x01},
	}
	id, hw := pkt.ClientKey()
	if id != "" || hw != "de:ad:be:ef:00:01" {
		t.Fatalf("without opt61: id=%q hw=%q", id, hw)
	}
	pkt.AddOption(OptClientID, []byte{0xff, 'a', 'b'})
	id, hw = pkt.ClientKey()
	if id != string([]byte{0xff, 'a', 'b'}) || hw != "de:ad:be:ef:00:01" {
		t.Fatalf("opt61 must take precedence: id=%q hw=%q", id, hw)
	}
}

func TestRelayLinkAndServerOverride(t *testing.T) {
	pkt := &Packet{Op: OpBootRequest}
	pkt.AddOption(OptRelayAgent, EncodeRelaySubOptions([]SubOption{
		{Code: RelaySubLinkSel, Data: mustAddr(t, "10.20.30.1").AsSlice()},
		{Code: RelaySubServerID, Data: mustAddr(t, "172.16.0.254").AsSlice()},
	}))
	relay, err := pkt.RelayAgentInfo()
	if err != nil {
		t.Fatalf("parse relay: %v", err)
	}
	if relay.Link.String() != "10.20.30.1" {
		t.Fatalf("link selection = %v", relay.Link)
	}
	if relay.ServerID.String() != "172.16.0.254" {
		t.Fatalf("server override = %v", relay.ServerID)
	}
	// Raw bytes must remain available for verbatim echo.
	round := EncodeRelaySubOptions(mustSubs(t, relay.Raw))
	if !bytes.Equal(round, relay.Raw) {
		t.Fatalf("raw option 82 not stable: %x vs %x", round, relay.Raw)
	}
}

func mustSubs(t *testing.T, raw []byte) []SubOption {
	t.Helper()
	subs, err := ParseRelaySubOptions(raw)
	if err != nil {
		t.Fatalf("sub-options: %v", err)
	}
	return subs
}

func TestBroadcastFlag(t *testing.T) {
	pkt := &Packet{Flags: 0x8000}
	if !pkt.Broadcast() {
		t.Fatalf("broadcast flag not detected")
	}
	pkt.Flags = 0
	if pkt.Broadcast() {
		t.Fatalf("unexpected broadcast flag")
	}
}

func TestPrefixMask(t *testing.T) {
	got := prefixMask(mustPrefix(t, "192.0.2.0/24"))
	if got.String() != "ffffff00" {
		t.Fatalf("mask = %s", got.String())
	}
}

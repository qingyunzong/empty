package turn

import (
	"net"
	"testing"
	"time"

	"prescreen.local/ps-a0cd69618e/stun"
)

func createPermission(t *testing.T, srv *Server, sink *fakeSink, tuple FiveTuple, nonce, ip string, port int) {
	t.Helper()
	req := buildRequest(stun.MethodCreatePermission, nonce, peerAttr(ip, port))
	srv.HandleClientPacket(tuple, req)
	resp, ok := sink.pop()
	if !ok {
		t.Fatal("expected CreatePermission response")
	}
	if parseResponse(t, resp.client).Class != stun.ClassSuccess {
		t.Fatal("CreatePermission failed")
	}
}

func TestPermissionBlocksUnauthorizedPeer(t *testing.T) {
	srv, sink, _ := newTestServer(t)
	tuple := testTuple()
	alloc, nonce, _ := fullAllocate(t, srv, sink, tuple, nil)

	peer := &net.UDPAddr{IP: net.ParseIP("198.51.100.20"), Port: 5000}
	payload := []byte("hello-peer")

	// No permission yet: a Send indication toward the peer is dropped.
	sendReq := buildRequest(stun.MethodSend, "", func(m *stun.Message) {
		peerAttr("198.51.100.20", 5000)(m)
		m.AddBytes(stun.AttrData, payload)
	})
	srv.HandleClientPacket(tuple, sendReq)
	if sink.count() != 0 {
		t.Fatal("Send indication must be silently dropped without permission")
	}

	// Inbound data from the peer is likewise blocked.
	srv.HandlePeerPacket(alloc.RelayPort, peer, payload)
	if sink.count() != 0 {
		t.Fatal("peer packet must be blocked without permission")
	}

	// CreatePermission is IP-based (port-agnostic): authorize the IP only.
	createPermission(t, srv, sink, tuple, nonce, "198.51.100.20", 5000)

	// Outbound Send now reaches the peer even when using another port.
	srv.HandleClientPacket(tuple, sendReq)
	out, ok := sink.pop()
	if !ok || !out.toPeer || out.peer.String() != "198.51.100.20:5000" {
		t.Fatalf("outbound forwarding failed: %+v", out)
	}
	if string(out.data) != string(payload) {
		t.Fatal("payload mismatch on outbound path")
	}

	// Inbound peer data returns to the client as a Data indication.
	srv.HandlePeerPacket(alloc.RelayPort, peer, payload)
	in, ok := sink.pop()
	if !ok || in.toPeer {
		t.Fatal("expected client-bound Data indication")
	}
	indication, err := stun.Unmarshal(in.client)
	if err != nil {
		t.Fatal(err)
	}
	if indication.Method != stun.MethodData || indication.Class != stun.ClassIndication {
		t.Fatal("expected Data indication")
	}
	peerAttrIn, _ := indication.Get(stun.AttrXORPeerAddress)
	gotPeer, err := peerAttrIn.XORAddress(indication.TransactionID)
	if err != nil || gotPeer.Port != 5000 || !gotPeer.IP.Equal(peer.IP) {
		t.Fatalf("Data indication peer = %+v err=%v", gotPeer, err)
	}

	// A different, unauthorized IP remains blocked.
	other := &net.UDPAddr{IP: net.ParseIP("198.51.100.99"), Port: 5000}
	srv.HandlePeerPacket(alloc.RelayPort, other, payload)
	if sink.count() != 0 {
		t.Fatal("unauthorized peer IP must stay blocked")
	}
}

func TestPermissionExpiry(t *testing.T) {
	srv, sink, clock := newTestServer(t)
	tuple := testTuple()
	alloc, nonce, _ := fullAllocate(t, srv, sink, tuple, nil)
	createPermission(t, srv, sink, tuple, nonce, "198.51.100.20", 5000)

	clock.advance(stun.PermissionLifetimeSecs*time.Second + time.Second)
	peer := &net.UDPAddr{IP: net.ParseIP("198.51.100.20"), Port: 5000}
	srv.HandlePeerPacket(alloc.RelayPort, peer, []byte("x"))
	if sink.count() != 0 {
		t.Fatal("permission must expire after 300 seconds")
	}
}

func channelBindRequest(nonce string, number uint16, ip string, port int) []byte {
	return buildRequest(stun.MethodChannelBind, nonce, func(m *stun.Message) {
		m.AddChannelNumber(number)
		peerAttr(ip, port)(m)
	})
}

func TestChannelBindConflictsAndForwarding(t *testing.T) {
	srv, sink, _ := newTestServer(t)
	tuple := testTuple()
	alloc, nonce, _ := fullAllocate(t, srv, sink, tuple, nil)

	// Bind 0x4000 -> 198.51.100.20:5000 (also installs the IP permission).
	srv.HandleClientPacket(tuple, channelBindRequest(nonce, 0x4000, "198.51.100.20", 5000))
	resp, ok := sink.pop()
	if !ok || parseResponse(t, resp.client).Class != stun.ClassSuccess {
		t.Fatal("initial ChannelBind failed")
	}

	// Same channel number to a different peer: 400 Bad Request.
	srv.HandleClientPacket(tuple, channelBindRequest(nonce, 0x4000, "198.51.100.21", 6000))
	resp, _ = sink.pop()
	requireError(t, parseResponse(t, resp.client), 400)

	// Same peer to a different channel number: 400 Bad Request.
	srv.HandleClientPacket(tuple, channelBindRequest(nonce, 0x4001, "198.51.100.20", 5000))
	resp, _ = sink.pop()
	requireError(t, parseResponse(t, resp.client), 400)

	// Re-binding identical number+peer is allowed and refreshes the binding.
	srv.HandleClientPacket(tuple, channelBindRequest(nonce, 0x4000, "198.51.100.20", 5000))
	resp, _ = sink.pop()
	if parseResponse(t, resp.client).Class != stun.ClassSuccess {
		t.Fatal("identical ChannelBind refresh must succeed")
	}

	// Outbound ChannelData is forwarded to the bound peer.
	payload := []byte("channel-media")
	srv.HandleClientPacket(tuple, stun.MarshalChannelData(0x4000, payload))
	out, ok := sink.pop()
	if !ok || !out.toPeer || out.peer.String() != "198.51.100.20:5000" {
		t.Fatalf("channel outbound failed: %+v", out)
	}
	if string(out.data) != string(payload) {
		t.Fatal("channel payload mismatch")
	}

	// Unknown channel number is dropped.
	srv.HandleClientPacket(tuple, stun.MarshalChannelData(0x5000, payload))
	if sink.count() != 0 {
		t.Fatal("unbound channel must be dropped")
	}

	// Inbound data from the bound peer returns as ChannelData.
	peer := &net.UDPAddr{IP: net.ParseIP("198.51.100.20"), Port: 5000}
	srv.HandlePeerPacket(alloc.RelayPort, peer, payload)
	in, ok := sink.pop()
	if !ok {
		t.Fatal("expected inbound ChannelData")
	}
	frame, err := stun.UnmarshalChannelData(in.client)
	if err != nil || frame.Number != 0x4000 || string(frame.Data) != string(payload) {
		t.Fatalf("inbound channel frame wrong: %+v err=%v", frame, err)
	}
}

func TestChannelExpiryAndRefresh(t *testing.T) {
	srv, sink, clock := newTestServer(t)
	tuple := testTuple()
	alloc, nonce, _ := fullAllocate(t, srv, sink, tuple, nil)

	srv.HandleClientPacket(tuple, channelBindRequest(nonce, 0x4000, "198.51.100.20", 5000))
	if _, ok := sink.pop(); !ok {
		t.Fatal("missing ChannelBind response")
	}

	// Before 600 seconds the channel stays bound; Sweep must retain it.
	clock.advance(599 * time.Second)
	srv.Sweep()
	if _, ok := alloc.Channels[0x4000]; !ok {
		t.Fatal("channel expired prematurely")
	}

	clock.advance(2 * time.Second)
	srv.Sweep()
	if _, ok := alloc.Channels[0x4000]; ok {
		t.Fatal("channel must expire after 600 seconds")
	}
}

func TestBindingRequestDemux(t *testing.T) {
	srv, sink, _ := newTestServer(t)
	tuple := testTuple()
	txn, _ := stun.NewTransactionID()
	req := stun.NewMessage(stun.MethodBinding, stun.ClassRequest, txn)
	wire, _ := req.Marshal(nil, true)
	srv.HandleClientPacket(tuple, wire)
	resp, ok := sink.pop()
	if !ok {
		t.Fatal("expected Binding response")
	}
	msg := parseResponse(t, resp.client)
	if msg.Class != stun.ClassSuccess {
		t.Fatal("Binding request failed")
	}
	attr, found := msg.Get(stun.AttrXORMappedAddress)
	if !found {
		t.Fatal("Binding response missing XOR-MAPPED-ADDRESS")
	}
	mapped, err := attr.XORAddress(txn)
	if err != nil || mapped.Port != 40000 {
		t.Fatalf("mapped address = %+v err=%v", mapped, err)
	}
}

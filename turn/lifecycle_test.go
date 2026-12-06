package turn

import (
	"errors"
	"net"
	"testing"
	"time"

	"prescreen.local/ps-a0cd69618e/stun"
)

var errBadCreds = errors.New("bad credentials")

func Test401AuthenticationHandshake(t *testing.T) {
	srv, sink, _ := newTestServer(t)
	tuple := testTuple()

	alloc, nonce, _ := fullAllocate(t, srv, sink, tuple, nil)
	if alloc.Username != testUser {
		t.Fatalf("allocation username = %q", alloc.Username)
	}

	// A second Allocate on the same live 5-tuple yields 437.
	srv.HandleClientPacket(tuple, allocateRequest(nonce, nil))
	resp, ok := sink.pop()
	if !ok {
		t.Fatal("expected 437 response")
	}
	requireError(t, parseResponse(t, resp.client), 437)

	// Wrong password must fail HMAC validation with 441.
	txn, _ := stun.NewTransactionID()
	badMsg := stun.NewMessage(stun.MethodRefresh, stun.ClassRequest, txn)
	badMsg.AddString(stun.AttrUsername, testUser)
	badMsg.AddString(stun.AttrRealm, testRealm)
	badMsg.AddString(stun.AttrNonce, nonce)
	badMsg.AddUint32(stun.AttrLifetime, 600)
	wrongKey := stun.LongTermKey(testUser, testRealm, "not-the-password")
	bad, err := badMsg.Marshal(wrongKey, true)
	if err != nil {
		t.Fatal(err)
	}
	srv.HandleClientPacket(tuple, bad)
	resp, ok = sink.pop()
	if !ok {
		t.Fatal("expected 441 response")
	}
	requireError(t, parseResponse(t, resp.client), 441)

	// An unauthenticated request (no NONCE/REALM) gets a fresh 401.
	srv.HandleClientPacket(tuple, allocateRequest("", nil))
	resp, _ = sink.pop()
	requireError(t, parseResponse(t, resp.client), 401)
}

func TestFingerprintDamageRejected(t *testing.T) {
	srv, sink, _ := newTestServer(t)
	tuple := testTuple()
	_, nonce, _ := fullAllocate(t, srv, sink, tuple, nil)

	wire := buildRequest(stun.MethodRefresh, nonce, func(m *stun.Message) {
		m.AddBytes(stun.AttrRequestedTransport, []byte{17, 0, 0, 0})
	})
	corrupt := append([]byte(nil), wire...)
	corrupt[len(corrupt)-2] ^= 0xAA
	srv.HandleClientPacket(tuple, corrupt)
	resp, ok := sink.pop()
	if !ok {
		t.Fatal("expected 400 Bad Request for damaged FINGERPRINT")
	}
	requireError(t, parseResponse(t, resp.client), 400)
}

func TestStaleNonceRotation(t *testing.T) {
	srv, sink, clock := newTestServer(t)
	tuple := testTuple()

	_, nonce, _ := fullAllocate(t, srv, sink, tuple, nil)

	// Expire the issued nonce; the next request gets a 438 with a new nonce.
	clock.advance(11 * time.Minute)
	srv.HandleClientPacket(tuple, buildRequest(stun.MethodRefresh, nonce, func(m *stun.Message) {
		m.AddUint32(stun.AttrLifetime, 600)
	}))
	resp, ok := sink.pop()
	if !ok {
		t.Fatal("expected 438 stale nonce response")
	}
	msg := parseResponse(t, resp.client)
	requireError(t, msg, 438)
	newNonceAttr, ok := msg.Get(stun.AttrNonce)
	if !ok || newNonceAttr.String() == nonce {
		t.Fatal("438 must carry a fresh nonce")
	}

	// The rotated nonce allows the Refresh to succeed.
	srv.HandleClientPacket(tuple, buildRequest(stun.MethodRefresh, newNonceAttr.String(), func(m *stun.Message) {
		m.AddUint32(stun.AttrLifetime, 600)
	}))
	resp, ok = sink.pop()
	if !ok {
		t.Fatal("expected refresh success")
	}
	if parseResponse(t, resp.client).Class != stun.ClassSuccess {
		t.Fatal("refresh did not succeed after nonce rotation")
	}
}

func TestLifetimeRenewalAndZeroTeardown(t *testing.T) {
	srv, sink, clock := newTestServer(t)
	tuple := testTuple()
	alloc, nonce, _ := fullAllocate(t, srv, sink, tuple, nil)

	clock.advance(time.Minute)
	srv.HandleClientPacket(tuple, buildRequest(stun.MethodRefresh, nonce, func(m *stun.Message) {
		m.AddUint32(stun.AttrLifetime, 900)
	}))
	resp, ok := sink.pop()
	if !ok {
		t.Fatal("expected refresh response")
	}
	success := parseResponse(t, resp.client)
	ltAttr, _ := success.Get(stun.AttrLifetime)
	if secs, _ := ltAttr.Uint32(); secs != 900 {
		t.Fatalf("refreshed LIFETIME = %d, want 900", secs)
	}
	wantExpiry := clock.now().Add(900 * time.Second)
	if !alloc.ExpireAt.Equal(wantExpiry) {
		t.Fatalf("ExpireAt = %v, want %v", alloc.ExpireAt, wantExpiry)
	}

	// Requested lifetime above the cap is clamped.
	srv.HandleClientPacket(tuple, buildRequest(stun.MethodRefresh, nonce, func(m *stun.Message) {
		m.AddUint32(stun.AttrLifetime, 99999)
	}))
	resp, _ = sink.pop()
	clamped := parseResponse(t, resp.client)
	ltAttr, _ = clamped.Get(stun.AttrLifetime)
	if secs, _ := ltAttr.Uint32(); secs != stun.MaxLifetimeSecs {
		t.Fatalf("clamped LIFETIME = %d, want %d", secs, stun.MaxLifetimeSecs)
	}

	// LIFETIME=0 destroys the allocation immediately.
	srv.HandleClientPacket(tuple, buildRequest(stun.MethodRefresh, nonce, func(m *stun.Message) {
		m.AddUint32(stun.AttrLifetime, 0)
	}))
	resp, _ = sink.pop()
	if parseResponse(t, resp.client).Class != stun.ClassSuccess {
		t.Fatal("teardown refresh must succeed")
	}
	if srv.Allocation(tuple) != nil {
		t.Fatal("allocation still present after LIFETIME=0")
	}
	if srv.pool.UsedCount() != 0 {
		t.Fatalf("relay port not released, used=%d", srv.pool.UsedCount())
	}
}

func TestEvenPortReservation(t *testing.T) {
	srv, sink, _ := newTestServer(t)
	tupleA := testTuple()

	// First Allocate with EVEN-PORT: even relay port + RESERVATION-TOKEN.
	allocA, nonce, success := fullAllocate(t, srv, sink, tupleA, func(m *stun.Message) {
		m.Add(stun.AttrEvenPort, []byte{0})
	})
	if allocA.RelayPort%2 != 0 {
		t.Fatalf("first relay port %d is not even", allocA.RelayPort)
	}
	tokenAttr, ok := success.Get(stun.AttrReservationToken)
	if !ok {
		t.Fatal("EVEN-PORT response must carry RESERVATION-TOKEN")
	}
	token := tokenAttr.Raw

	// Second Allocate on a distinct 5-tuple consumes the token and must
	// receive the adjacent odd port.
	tupleB := FiveTuple{
		Client:   &net.UDPAddr{IP: net.IPv4(198, 51, 100, 3), Port: 41000},
		Server:   tupleA.Server,
		Protocol: UDP,
	}
	allocB, _, _ := fullAllocate(t, srv, sink, tupleB, func(m *stun.Message) {
		m.AddBytes(stun.AttrReservationToken, token)
	})
	if allocB.RelayPort != allocA.RelayPort+1 || allocB.RelayPort%2 != 1 {
		t.Fatalf("reserved port = %d, want adjacent odd %d", allocB.RelayPort, allocA.RelayPort+1)
	}

	// The token is single-use: presenting it again fails on a fresh tuple.
	tupleC := FiveTuple{
		Client:   &net.UDPAddr{IP: net.IPv4(198, 51, 100, 4), Port: 42000},
		Server:   tupleA.Server,
		Protocol: UDP,
	}
	srv.HandleClientPacket(tupleC, allocateRequest(nonce, func(m *stun.Message) {
		m.AddBytes(stun.AttrReservationToken, token)
	}))
	resp, _ := sink.pop()
	requireError(t, parseResponse(t, resp.client), 508)
}

func TestEvenPortAndTokenMutuallyExclusive(t *testing.T) {
	srv, sink, _ := newTestServer(t)
	tuple := testTuple()
	_, nonce, _ := fullAllocate(t, srv, sink, tuple, nil)

	// A second tuple attempts both EVEN-PORT and RESERVATION-TOKEN at once.
	other := FiveTuple{
		Client:   &net.UDPAddr{IP: net.IPv4(198, 51, 100, 5), Port: 43000},
		Server:   tuple.Server,
		Protocol: UDP,
	}
	req := allocateRequest(nonce, func(m *stun.Message) {
		m.Add(stun.AttrEvenPort, []byte{0})
		m.AddBytes(stun.AttrReservationToken, []byte("deadbeef"))
	})
	srv.HandleClientPacket(other, req)
	resp, ok := sink.pop()
	if !ok {
		t.Fatal("expected 400 response")
	}
	requireError(t, parseResponse(t, resp.client), 400)
}

func TestOperationsWithoutAllocationReject437(t *testing.T) {
	srv, sink, _ := newTestServer(t)
	tuple := testTuple()

	// Obtain a valid nonce via an Allocate challenge, but never allocate.
	srv.HandleClientPacket(tuple, allocateRequest("", nil))
	challenge, _ := sink.pop()
	nonce, _ := parseResponse(t, challenge.client).Get(stun.AttrNonce)

	srv.HandleClientPacket(tuple, buildRequest(stun.MethodRefresh, nonce.String(), func(m *stun.Message) {
		m.AddUint32(stun.AttrLifetime, 600)
	}))
	resp, ok := sink.pop()
	if !ok {
		t.Fatal("expected Refresh response")
	}
	requireError(t, parseResponse(t, resp.client), 437)

	srv.HandleClientPacket(tuple, buildRequest(stun.MethodCreatePermission, nonce.String(),
		peerAttr("198.51.100.20", 5000)))
	resp, _ = sink.pop()
	requireError(t, parseResponse(t, resp.client), 437)

	srv.HandleClientPacket(tuple, channelBindRequest(nonce.String(), 0x4000, "198.51.100.20", 5000))
	resp, _ = sink.pop()
	requireError(t, parseResponse(t, resp.client), 437)
}

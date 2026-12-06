package turn

import (
	"net"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-a0cd69618e/stun"
)

const (
	testRealm = "relay.example"
	testUser  = "alice"
	testPass  = "wonderland"
)

type fakeClock struct{ t time.Time }

func (c *fakeClock) now() time.Time          { return c.t }
func (c *fakeClock) advance(d time.Duration) { c.t = c.t.Add(d) }

type emitted struct {
	tuple  FiveTuple
	client []byte
	peer   *net.UDPAddr
	data   []byte
	toPeer bool
}

type fakeSink struct {
	mu      sync.Mutex
	packets []emitted
}

func (f *fakeSink) SendToClient(tuple FiveTuple, packet []byte) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.packets = append(f.packets, emitted{tuple: tuple, client: append([]byte(nil), packet...)})
}

func (f *fakeSink) SendToPeer(relay *Allocation, peer *net.UDPAddr, data []byte) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.packets = append(f.packets, emitted{
		tuple:  relay.Tuple,
		peer:   peer,
		data:   append([]byte(nil), data...),
		toPeer: true,
	})
}

func (f *fakeSink) pop() (emitted, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if len(f.packets) == 0 {
		return emitted{}, false
	}
	p := f.packets[0]
	f.packets = f.packets[1:]
	return p, true
}

func (f *fakeSink) count() int {
	f.mu.Lock()
	defer f.mu.Unlock()
	return len(f.packets)
}

func newTestServer(t *testing.T) (*Server, *fakeSink, *fakeClock) {
	t.Helper()
	clock := &fakeClock{t: time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)}
	sink := &fakeSink{}
	auth := func(username, realm string) ([]byte, error) {
		if username != testUser || realm != testRealm {
			return nil, errBadCreds
		}
		return stun.LongTermKey(testUser, testRealm, testPass), nil
	}
	srv := NewServer(Config{
		Realm:        testRealm,
		RelayIP:      net.IPv4(203, 0, 113, 10),
		MinRelayPort: 50000,
		MaxRelayPort: 50099,
		Now:          clock.now,
	}, auth, sink)
	return srv, sink, clock
}

func testTuple() FiveTuple {
	return FiveTuple{
		Client:   &net.UDPAddr{IP: net.IPv4(198, 51, 100, 2), Port: 40000},
		Server:   &net.UDPAddr{IP: net.IPv4(203, 0, 113, 10), Port: 3478},
		Protocol: UDP,
	}
}

func testKey() []byte { return stun.LongTermKey(testUser, testRealm, testPass) }

// buildRequest constructs a signed client STUN request for the given method.
// nonce/realm/username are attached when nonce is non-empty.
func buildRequest(method uint16, nonce string, mutate func(*stun.Message)) []byte {
	txn, _ := stun.NewTransactionID()
	msg := stun.NewMessage(method, stun.ClassRequest, txn)
	if nonce != "" {
		msg.AddString(stun.AttrUsername, testUser)
		msg.AddString(stun.AttrRealm, testRealm)
		msg.AddString(stun.AttrNonce, nonce)
	}
	if mutate != nil {
		mutate(msg)
	}
	key := testKey()
	wire, err := msg.Marshal(key, true)
	if err != nil {
		panic(err)
	}
	return wire
}

func parseResponse(t *testing.T, packet []byte) *stun.Message {
	t.Helper()
	msg, err := stun.Unmarshal(packet)
	if err != nil {
		t.Fatalf("response parse: %v", err)
	}
	return msg
}

func requireError(t *testing.T, msg *stun.Message, wantCode int) {
	t.Helper()
	attr, ok := msg.Get(stun.AttrErrorCode)
	if !ok {
		t.Fatalf("want ERROR-CODE %d, got success", wantCode)
	}
	code, _, err := attr.ErrorCode()
	if err != nil || code != wantCode {
		t.Fatalf("error code = %d (err=%v), want %d", code, err, wantCode)
	}
}

func allocateRequest(nonce string, mutate func(*stun.Message)) []byte {
	return buildRequest(stun.MethodAllocate, nonce, func(m *stun.Message) {
		m.AddBytes(stun.AttrRequestedTransport, []byte{17, 0, 0, 0})
		if mutate != nil {
			mutate(m)
		}
	})
}

// fullAllocate drives the 401 challenge -> authenticated Allocate handshake
// and returns the resulting allocation plus the nonce used.
func fullAllocate(t *testing.T, srv *Server, sink *fakeSink, tuple FiveTuple, mutate func(*stun.Message)) (*Allocation, string, *stun.Message) {
	t.Helper()
	srv.HandleClientPacket(tuple, allocateRequest("", mutate))
	resp, ok := sink.pop()
	if !ok {
		t.Fatal("expected 401 challenge")
	}
	challenge := parseResponse(t, resp.client)
	requireError(t, challenge, 401)
	nonceAttr, ok := challenge.Get(stun.AttrNonce)
	if !ok {
		t.Fatal("challenge missing NONCE")
	}
	if realmAttr, ok := challenge.Get(stun.AttrRealm); !ok || realmAttr.String() != testRealm {
		t.Fatal("challenge missing REALM")
	}
	nonce := nonceAttr.String()

	// Ask for the maximum lifetime so test-controlled clocks do not reap the
	// allocation before permission/channel timers are exercised.
	mutateWithLifetime := func(m *stun.Message) {
		m.AddUint32(stun.AttrLifetime, stun.MaxLifetimeSecs)
		if mutate != nil {
			mutate(m)
		}
	}
	srv.HandleClientPacket(tuple, allocateRequest(nonce, mutateWithLifetime))
	resp, ok = sink.pop()
	if !ok {
		t.Fatal("expected Allocate success")
	}
	success := parseResponse(t, resp.client)
	if success.Class != stun.ClassSuccess {
		errAttr, _ := success.Get(stun.AttrErrorCode)
		code, reason, _ := errAttr.ErrorCode()
		t.Fatalf("Allocate failed: %d %s", code, reason)
	}
	if err := success.VerifyFingerprint(); err != nil {
		t.Fatalf("success fingerprint: %v", err)
	}
	if err := success.VerifyIntegrity(testKey()); err != nil {
		t.Fatalf("success integrity: %v", err)
	}
	alloc := srv.Allocation(tuple)
	if alloc == nil {
		t.Fatal("allocation not registered")
	}
	return alloc, nonce, success
}

func peerAttr(ip string, port int) func(*stun.Message) {
	return func(m *stun.Message) {
		m.AddXORAddress(stun.AttrXORPeerAddress, &stun.AddrValue{
			Family: stun.FamilyIPv4,
			Port:   uint16(port),
			IP:     net.ParseIP(ip).To4(),
		})
	}
}

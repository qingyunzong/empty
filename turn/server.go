package turn

import (
	"net"
	"sync"
	"time"

	"prescreen.local/ps-a0cd69618e/stun"
)

// Config parameterizes a Server.
type Config struct {
	Realm           string
	RelayIP         net.IP
	MinRelayPort    int
	MaxRelayPort    int
	NonceLifetime   time.Duration
	DefaultLifetime time.Duration
	MaxLifetime     time.Duration
	// Now is overridable in tests; nil defaults to time.Now.
	Now func() time.Time
}

// Server is the TURN relay state machine. It is safe for concurrent use.
type Server struct {
	cfg    Config
	auth   Authenticator
	sink   PacketSink
	pool   *PortPool
	nonces *NonceManager

	mu          sync.Mutex
	allocations map[string]*Allocation
	tokenIndex  map[string]string // hex token -> allocation key
}

// NewServer constructs a relay state machine.
func NewServer(cfg Config, auth Authenticator, sink PacketSink) *Server {
	if cfg.NonceLifetime == 0 {
		cfg.NonceLifetime = 10 * time.Minute
	}
	if cfg.DefaultLifetime == 0 {
		cfg.DefaultLifetime = stun.DefaultLifetimeSecs * time.Second
	}
	if cfg.MaxLifetime == 0 {
		cfg.MaxLifetime = stun.MaxLifetimeSecs * time.Second
	}
	if cfg.Now == nil {
		cfg.Now = time.Now
	}
	return &Server{
		cfg:         cfg,
		auth:        auth,
		sink:        sink,
		pool:        NewPortPool(cfg.MinRelayPort, cfg.MaxRelayPort),
		nonces:      newNonceManager(cfg.Realm, cfg.NonceLifetime),
		allocations: make(map[string]*Allocation),
		tokenIndex:  make(map[string]string),
	}
}

// Stats returns a diagnostic snapshot.
func (s *Server) Stats() Stats {
	s.mu.Lock()
	defer s.mu.Unlock()
	return Stats{Allocations: len(s.allocations), Nonces: len(s.nonces.entries)}
}

// Allocation fetches the allocation for a tuple, or nil.
func (s *Server) Allocation(tuple FiveTuple) *Allocation {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.allocations[tupleKey(tuple)]
}

// HandleClientPacket processes one datagram received from a client on the
// given 5-tuple. STUN messages and ChannelData frames are demultiplexed by
// the leading two bits (RFC 8656 §5). Indications never produce a response.
func (s *Server) HandleClientPacket(tuple FiveTuple, packet []byte) {
	kind, err := stun.Demux(packet)
	if err != nil {
		return
	}
	switch kind {
	case stun.FrameChannel:
		s.handleChannelData(tuple, packet)
	case stun.FrameSTUN:
		msg, err := stun.Unmarshal(packet)
		if err != nil {
			return
		}
		if len(msg.UnknownRequired) > 0 && msg.Class == stun.ClassRequest {
			s.rejectUnknown(msg, tuple)
			return
		}
		// FINGERPRINT, if present, must validate before anything else.
		if msg.HasFingerprint() {
			if err := msg.VerifyFingerprint(); err != nil {
				s.reject(msg, tuple, 400, "Bad Fingerprint", nil)
				return
			}
		}
		switch msg.Method {
		case stun.MethodBinding:
			s.handleBinding(msg, tuple)
		case stun.MethodAllocate:
			s.handleAllocate(msg, tuple)
		case stun.MethodRefresh:
			s.handleRefresh(msg, tuple)
		case stun.MethodCreatePermission:
			s.handleCreatePermission(msg, tuple)
		case stun.MethodChannelBind:
			s.handleChannelBind(msg, tuple)
		case stun.MethodSend:
			s.handleSendIndication(msg, tuple)
		case stun.MethodData:
			// Data indications travel server -> client only; ignore.
		default:
			s.reject(msg, tuple, 400, "Unsupported Method", nil)
		}
	}
}

// rejectUnknown answers 420 Unknown Attribute with the offending types.
func (s *Server) rejectUnknown(msg *stun.Message, tuple FiveTuple) {
	resp := stun.NewMessage(msg.Method, stun.ClassErrorResponse, msg.TransactionID)
	resp.AddErrorCode(420, "Unknown Attribute")
	values := make([]byte, 0, 2*len(msg.UnknownRequired))
	for _, typ := range msg.UnknownRequired {
		values = append(values, byte(typ>>8), byte(typ))
	}
	resp.AddBytes(stun.AttrUnknownAttributes, values)
	out, err := resp.Marshal(nil, true)
	if err != nil {
		return
	}
	s.sink.SendToClient(tuple, out)
}

func (s *Server) now() time.Time { return s.cfg.Now() }

// reject emits a signed error response when a key is available, otherwise an
// unsigned challenge-style error.
func (s *Server) reject(msg *stun.Message, tuple FiveTuple, code int, reason string, key []byte) {
	resp := stun.NewMessage(msg.Method, stun.ClassErrorResponse, msg.TransactionID)
	resp.AddErrorCode(code, reason)
	out, err := resp.Marshal(key, key != nil)
	if err != nil {
		return
	}
	s.sink.SendToClient(tuple, out)
}

// challenge sends 401 (or 438) with fresh NONCE and REALM.
func (s *Server) challenge(msg *stun.Message, tuple FiveTuple, stale bool) {
	nonce, err := s.nonces.Issue(s.now())
	if err != nil {
		return
	}
	resp := stun.NewMessage(msg.Method, stun.ClassErrorResponse, msg.TransactionID)
	if stale {
		resp.AddErrorCode(438, "Stale Nonce")
	} else {
		resp.AddErrorCode(401, "Unauthorized")
	}
	resp.AddString(stun.AttrNonce, nonce)
	resp.AddString(stun.AttrRealm, s.cfg.Realm)
	out, err := resp.Marshal(nil, true)
	if err != nil {
		return
	}
	s.sink.SendToClient(tuple, out)
}

func (s *Server) handleBinding(msg *stun.Message, tuple FiveTuple) {
	resp := stun.NewMessage(stun.MethodBinding, stun.ClassSuccess, msg.TransactionID)
	addr := addrFromNetAddr(tuple.Client)
	if addr != nil {
		resp.AddXORAddress(stun.AttrXORMappedAddress, addr)
	}
	out, err := resp.Marshal(nil, true)
	if err != nil {
		return
	}
	s.sink.SendToClient(tuple, out)
}

// authResult carries the outcome of long-term credential validation.
type authResult struct {
	key      []byte
	username string
	stale    bool
	ok       bool
}

// authenticate performs the 401/438 challenge dance and HMAC verification.
func (s *Server) authenticate(msg *stun.Message, tuple FiveTuple) authResult {
	nonceAttr, hasNonce := msg.Get(stun.AttrNonce)
	userAttr, hasUser := msg.Get(stun.AttrUsername)
	realmAttr, hasRealm := msg.Get(stun.AttrRealm)

	if !hasNonce || !hasUser || !hasRealm {
		s.challenge(msg, tuple, false)
		return authResult{}
	}
	nonce := nonceAttr.String()
	username := userAttr.String()
	realm := realmAttr.String()

	if !s.nonces.validate(nonce, s.now()) {
		s.challenge(msg, tuple, true)
		return authResult{stale: true}
	}
	if !msg.HasIntegrity() {
		s.reject(msg, tuple, 401, "Unauthorized", nil)
		return authResult{}
	}
	key, err := s.auth(username, realm)
	if err != nil || realm != s.cfg.Realm {
		s.rejectAuthError(msg, tuple, 401, "Unauthorized", nonce)
		return authResult{}
	}
	if err := msg.VerifyIntegrity(key); err != nil {
		s.rejectAuthError(msg, tuple, 441, "Wrong Credentials", nonce)
		return authResult{}
	}
	return authResult{key: key, username: username, ok: true}
}

// rejectAuthError emits an error response that still echoes NONCE/REALM so
// the client can retry without restarting the full challenge exchange.
func (s *Server) rejectAuthError(msg *stun.Message, tuple FiveTuple, code int, reason, nonce string) {
	resp := stun.NewMessage(msg.Method, stun.ClassErrorResponse, msg.TransactionID)
	resp.AddErrorCode(code, reason)
	resp.AddString(stun.AttrNonce, nonce)
	resp.AddString(stun.AttrRealm, s.cfg.Realm)
	out, err := resp.Marshal(nil, true)
	if err != nil {
		return
	}
	s.sink.SendToClient(tuple, out)
}

// success builds, signs and delivers a success response.
func (s *Server) success(msg *stun.Message, tuple FiveTuple, key []byte, mutate func(*stun.Message)) {
	resp := stun.NewMessage(msg.Method, stun.ClassSuccess, msg.TransactionID)
	if mutate != nil {
		mutate(resp)
	}
	out, err := resp.Marshal(key, true)
	if err != nil {
		return
	}
	s.sink.SendToClient(tuple, out)
}

func addrFromNetAddr(a net.Addr) *stun.AddrValue {
	switch v := a.(type) {
	case *net.UDPAddr:
		family := stun.FamilyIPv4
		if v.IP.To4() == nil {
			family = stun.FamilyIPv6
		}
		return &stun.AddrValue{Family: family, Port: uint16(v.Port), IP: append(net.IP(nil), v.IP...)}
	}
	return nil
}

// deleteAllocation tears down an allocation and releases its relay port.
func (s *Server) deleteAllocation(key string) {
	alloc, ok := s.allocations[key]
	if !ok {
		return
	}
	s.pool.Release(alloc.RelayPort)
	if len(alloc.reservationToken) > 0 {
		tok := string(alloc.reservationToken)
		if _, stillReserved := s.pool.tokens[tok]; stillReserved {
			s.pool.DropReservation(alloc.reservationToken)
		}
		delete(s.tokenIndex, tok)
	}
	delete(s.allocations, key)
}

// Sweep reaps expired allocations, permissions, channels and nonces.
func (s *Server) Sweep() {
	now := s.now()
	s.mu.Lock()
	defer s.mu.Unlock()
	for key, alloc := range s.allocations {
		if !alloc.Alive(now) {
			s.deleteAllocation(key)
			continue
		}
		for ip, perm := range alloc.Permissions {
			if !perm.Alive(now) {
				delete(alloc.Permissions, ip)
			}
		}
		for num, ch := range alloc.Channels {
			if !ch.Alive(now) {
				delete(alloc.Channels, num)
				delete(alloc.peerChannel, peerKey(ch.PeerIP, ch.PeerPort))
			}
		}
	}
	s.nonces.sweep(now)
}

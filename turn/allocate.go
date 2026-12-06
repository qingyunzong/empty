package turn

import (
	"net"
	"time"

	"prescreen.local/ps-a0cd69618e/stun"
)

func (s *Server) handleAllocate(msg *stun.Message, tuple FiveTuple) {
	auth := s.authenticate(msg, tuple)
	if !auth.ok {
		return
	}

	rtAttr, ok := msg.Get(stun.AttrRequestedTransport)
	if !ok || len(rtAttr.Raw) < 1 || rtAttr.Raw[0] != stun.RequestedTransportUDP {
		s.reject(msg, tuple, 442, "Unsupported Transport Protocol", auth.key)
		return
	}

	_, evenPortPresent := msg.Get(stun.AttrEvenPort)
	tokenAttr, hasToken := msg.Get(stun.AttrReservationToken)
	if evenPortPresent && hasToken {
		s.reject(msg, tuple, 400, "Bad Request", auth.key)
		return
	}

	now := s.now()
	s.mu.Lock()
	defer s.mu.Unlock()

	// 5-tuple uniqueness: an existing live allocation rejects re-Allocate
	// with 437; an expired one is replaced.
	if existing := s.allocations[tupleKey(tuple)]; existing != nil {
		if existing.Alive(now) {
			s.rejectLocked(msg, tuple, 437, "Allocation Mismatch", auth.key)
			return
		}
		s.deleteAllocation(tupleKey(tuple))
	}

	var (
		relayPort    int
		reserveToken []byte
		err          error
	)
	switch {
	case hasToken:
		relayPort, err = s.pool.ConsumeReservation(tokenAttr.Raw, auth.username)
		if err != nil {
			s.rejectLocked(msg, tuple, 508, "Insufficient Port Capacity", auth.key)
			return
		}
		delete(s.tokenIndex, string(tokenAttr.Raw))
	case evenPortPresent:
		relayPort, reserveToken, err = s.pool.AllocateEvenPair(auth.username)
		if err != nil {
			s.rejectLocked(msg, tuple, 508, "Insufficient Port Capacity", auth.key)
			return
		}
	default:
		relayPort, err = s.pool.Allocate()
		if err != nil {
			s.rejectLocked(msg, tuple, 508, "Insufficient Port Capacity", auth.key)
			return
		}
	}

	lifetime := s.clampLifetime(msg)
	alloc := &Allocation{
		Tuple:            tuple,
		RelayIP:          append(net.IP(nil), s.cfg.RelayIP...),
		RelayPort:        relayPort,
		Username:         auth.username,
		Realm:            s.cfg.Realm,
		Key:              append([]byte(nil), auth.key...),
		CreatedAt:        now,
		ExpireAt:         now.Add(lifetime),
		Permissions:      make(map[string]*Permission),
		Channels:         make(map[uint16]*Channel),
		peerChannel:      make(map[string]uint16),
		reservationToken: reserveToken,
	}
	s.allocations[tupleKey(tuple)] = alloc
	if reserveToken != nil {
		s.tokenIndex[string(reserveToken)] = tupleKey(tuple)
	}

	s.successLocked(msg, tuple, auth.key, func(resp *stun.Message) {
		resp.AddXORAddress(stun.AttrXORRelayedAddress, &stun.AddrValue{
			Family: familyOf(s.cfg.RelayIP),
			Port:   uint16(relayPort),
			IP:     append(net.IP(nil), s.cfg.RelayIP...),
		})
		resp.AddXORAddress(stun.AttrXORMappedAddress, addrFromNetAddr(tuple.Client))
		resp.AddUint32(stun.AttrLifetime, uint32(lifetime/time.Second))
		if reserveToken != nil {
			resp.AddBytes(stun.AttrReservationToken, reserveToken)
		}
	})
}

func (s *Server) handleRefresh(msg *stun.Message, tuple FiveTuple) {
	auth := s.authenticate(msg, tuple)
	if !auth.ok {
		return
	}
	now := s.now()
	s.mu.Lock()
	defer s.mu.Unlock()

	alloc := s.allocations[tupleKey(tuple)]
	if alloc == nil || !alloc.Alive(now) {
		s.rejectLocked(msg, tuple, 437, "Allocation Mismatch", auth.key)
		return
	}

	// LIFETIME=0 destroys the allocation immediately (RFC 8656 §7.2).
	if lt, ok := msg.Get(stun.AttrLifetime); ok {
		secs, err := lt.Uint32()
		if err != nil {
			s.rejectLocked(msg, tuple, 400, "Bad Request", auth.key)
			return
		}
		if secs == 0 {
			s.deleteAllocation(tupleKey(tuple))
			s.successLocked(msg, tuple, auth.key, func(resp *stun.Message) {
				resp.AddUint32(stun.AttrLifetime, 0)
			})
			return
		}
	}

	lifetime := s.clampLifetime(msg)
	alloc.ExpireAt = now.Add(lifetime)
	s.successLocked(msg, tuple, auth.key, func(resp *stun.Message) {
		resp.AddUint32(stun.AttrLifetime, uint32(lifetime/time.Second))
	})
}

// clampLifetime resolves the requested LIFETIME against server limits.
func (s *Server) clampLifetime(msg *stun.Message) time.Duration {
	requested := s.cfg.DefaultLifetime
	if lt, ok := msg.Get(stun.AttrLifetime); ok {
		if secs, err := lt.Uint32(); err == nil {
			requested = time.Duration(secs) * time.Second
		}
	}
	max := s.cfg.MaxLifetime
	if requested > max {
		requested = max
	}
	return requested
}

func familyOf(ip net.IP) byte {
	if ip.To4() == nil {
		return stun.FamilyIPv6
	}
	return stun.FamilyIPv4
}

// Locked variants of reject/success used while Server.mu is held; the sink
// call itself does not touch server state.
func (s *Server) rejectLocked(msg *stun.Message, tuple FiveTuple, code int, reason string, key []byte) {
	s.reject(msg, tuple, code, reason, key)
}

func (s *Server) successLocked(msg *stun.Message, tuple FiveTuple, key []byte, mutate func(*stun.Message)) {
	s.success(msg, tuple, key, mutate)
}

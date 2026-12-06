package turn

import (
	"net"
	"time"

	"prescreen.local/ps-a0cd69618e/stun"
)

func (s *Server) handleCreatePermission(msg *stun.Message, tuple FiveTuple) {
	auth := s.authenticate(msg, tuple)
	if !auth.ok {
		return
	}
	peers := msg.All(stun.AttrXORPeerAddress)
	if len(peers) == 0 {
		s.reject(msg, tuple, 400, "Bad Request", auth.key)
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

	expire := now.Add(stun.PermissionLifetimeSecs * time.Second)
	for _, attr := range peers {
		addr, err := attr.XORAddress(msg.TransactionID)
		if err != nil {
			s.rejectLocked(msg, tuple, 400, "Bad Request", auth.key)
			return
		}
		if isForbiddenIP(addr.IP) {
			s.rejectLocked(msg, tuple, 403, "Forbidden Peer Address", auth.key)
			return
		}
		alloc.Permissions[ipKey(addr.IP)] = &Permission{
			IP:       append(net.IP(nil), addr.IP...),
			ExpireAt: expire,
		}
	}
	s.successLocked(msg, tuple, auth.key, nil)
}

func (s *Server) handleChannelBind(msg *stun.Message, tuple FiveTuple) {
	auth := s.authenticate(msg, tuple)
	if !auth.ok {
		return
	}
	numAttr, ok := msg.Get(stun.AttrChannelNumber)
	if !ok {
		s.reject(msg, tuple, 400, "Bad Request", auth.key)
		return
	}
	number, err := numAttr.ChannelNumber()
	if err != nil || number < stun.MinChannelNumber || number > stun.MaxChannelNumber {
		s.reject(msg, tuple, 400, "Bad Request", auth.key)
		return
	}
	peerAttrs := msg.All(stun.AttrXORPeerAddress)
	if len(peerAttrs) != 1 {
		s.reject(msg, tuple, 400, "Bad Request", auth.key)
		return
	}
	peer, err := peerAttrs[0].XORAddress(msg.TransactionID)
	if err != nil {
		s.reject(msg, tuple, 400, "Bad Request", auth.key)
		return
	}
	if isForbiddenIP(peer.IP) {
		s.reject(msg, tuple, 403, "Forbidden Peer Address", auth.key)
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

	key := peerKey(peer.IP, int(peer.Port))

	// Same channel number still bound to a different peer: 400.
	if existing, ok := alloc.Channels[number]; ok && existing.Alive(now) {
		if peerKey(existing.PeerIP, existing.PeerPort) != key {
			s.rejectLocked(msg, tuple, 400, "Bad Request", auth.key)
			return
		}
	}
	// Same peer already bound to a different channel number: 400.
	if boundNum, ok := alloc.peerChannel[key]; ok && boundNum != number {
		if existing, ok := alloc.Channels[boundNum]; ok && existing.Alive(now) {
			s.rejectLocked(msg, tuple, 400, "Bad Request", auth.key)
			return
		}
	}

	channelExpire := now.Add(stun.ChannelLifetimeSecs * time.Second)
	// Re-binding the same number to the same peer refreshes the binding.
	alloc.Channels[number] = &Channel{
		Number:   number,
		PeerIP:   append(net.IP(nil), peer.IP...),
		PeerPort: int(peer.Port),
		ExpireAt: channelExpire,
	}
	alloc.peerChannel[key] = number

	// ChannelBind installs/refreshes a permission for the peer IP (RFC 8656
	// §9: a ChannelBind refreshes the permission for that IP).
	alloc.Permissions[ipKey(peer.IP)] = &Permission{
		IP:       append(net.IP(nil), peer.IP...),
		ExpireAt: channelExpire,
	}

	s.successLocked(msg, tuple, auth.key, nil)
}

// permissionValid reports whether the peer IP has a live permission.
func (a *Allocation) permissionValid(ip net.IP, now time.Time) bool {
	perm, ok := a.Permissions[ipKey(ip)]
	return ok && perm.Alive(now)
}

// isForbiddenIP blocks broadcast/multicast/unspecified peers per RFC 8656 §9.2.
func isForbiddenIP(ip net.IP) bool {
	if ip == nil {
		return true
	}
	if ip.IsMulticast() || ip.IsUnspecified() {
		return true
	}
	return false
}

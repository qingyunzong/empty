package turn

import (
	"net"

	"prescreen.local/ps-a0cd69618e/stun"
)

// handleSendIndication processes a TURN Send indication. Indications carry
// no MESSAGE-INTEGRITY and never elicit a response; unauthorized peers are
// silently dropped.
func (s *Server) handleSendIndication(msg *stun.Message, tuple FiveTuple) {
	peerAttrs := msg.All(stun.AttrXORPeerAddress)
	dataAttr, hasData := msg.Get(stun.AttrData)
	if len(peerAttrs) != 1 || !hasData {
		return
	}
	peer, err := peerAttrs[0].XORAddress(msg.TransactionID)
	if err != nil {
		return
	}

	now := s.now()
	s.mu.Lock()
	alloc := s.allocations[tupleKey(tuple)]
	if alloc == nil || !alloc.Alive(now) || !alloc.permissionValid(peer.IP, now) {
		s.mu.Unlock()
		return
	}
	udpPeer := &net.UDPAddr{IP: append(net.IP(nil), peer.IP...), Port: int(peer.Port)}
	data := append([]byte(nil), dataAttr.Raw...)
	s.mu.Unlock()

	s.sink.SendToPeer(alloc, udpPeer, data)
}

// handleChannelData forwards a ChannelData frame toward its bound peer. A
// live channel binding implies a matching IP permission.
func (s *Server) handleChannelData(tuple FiveTuple, packet []byte) {
	frame, err := stun.UnmarshalChannelData(packet)
	if err != nil {
		return
	}
	now := s.now()
	s.mu.Lock()
	defer s.mu.Unlock()

	alloc := s.allocations[tupleKey(tuple)]
	if alloc == nil || !alloc.Alive(now) {
		return
	}
	channel, ok := alloc.Channels[frame.Number]
	if !ok || !channel.Alive(now) || !alloc.permissionValid(channel.PeerIP, now) {
		return
	}
	peer := &net.UDPAddr{
		IP:   append(net.IP(nil), channel.PeerIP...),
		Port: channel.PeerPort,
	}
	s.sink.SendToPeer(alloc, peer, frame.Data)
}

// HandlePeerPacket relays data that arrived at a relayed address from a peer
// back toward the owning client. The client must hold a permission for the
// peer IP; a bound channel causes ChannelData framing, otherwise a Data
// indication is used (RFC 8656 §10.2 / §11.4).
func (s *Server) HandlePeerPacket(relayPort int, peer *net.UDPAddr, data []byte) {
	if peer == nil || isForbiddenIP(peer.IP) {
		return
	}
	now := s.now()
	s.mu.Lock()
	defer s.mu.Unlock()

	var owner *Allocation
	for _, alloc := range s.allocations {
		if alloc.RelayPort == relayPort && alloc.Alive(now) {
			owner = alloc
			break
		}
	}
	if owner == nil || !owner.permissionValid(peer.IP, now) {
		return
	}

	if number, ok := owner.peerChannel[peerKey(peer.IP, peer.Port)]; ok {
		if channel, ok := owner.Channels[number]; ok && channel.Alive(now) {
			s.sink.SendToClient(owner.Tuple, stun.MarshalChannelData(number, data))
			return
		}
	}

	txnID, err := stun.NewTransactionID()
	if err != nil {
		return
	}
	indication := stun.NewMessage(stun.MethodData, stun.ClassIndication, txnID)
	indication.AddXORAddress(stun.AttrXORPeerAddress, &stun.AddrValue{
		Family: familyOf(peer.IP),
		Port:   uint16(peer.Port),
		IP:     append(net.IP(nil), peer.IP...),
	})
	indication.AddBytes(stun.AttrData, data)
	out, err := indication.Marshal(nil, false)
	if err != nil {
		return
	}
	s.sink.SendToClient(owner.Tuple, out)
}

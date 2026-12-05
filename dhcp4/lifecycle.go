package dhcp4

import (
	"net/netip"
	"time"

	"prescreen.local/ps-b22c5dcdd7/failover"
)

func relayKeys(relay *RelayInfo) (circuit, remote string) {
	if relay == nil {
		return "", ""
	}
	return relay.CircuitIDString(), relay.RemoteIDString()
}

func (s *Server) now() time.Time { return s.clock.Now() }

// findClientLease returns the live lease the client already holds, if any.
func (s *Server) findClientLease(clientID, hw string) (failover.Lease, bool) {
	lease, ok := s.cfg.Peer.Store().FindClient(clientID, hw)
	if !ok {
		return failover.Lease{}, false
	}
	if lease.Expired(s.now()) {
		lease.State = failover.StateExpired
		s.cfg.Peer.Store().Put(lease)
		return lease, true
	}
	return lease, true
}

// allocate implements pool selection with failover-state gating: static
// bindings first, then the client's existing lease, the requested hint, and
// finally a scan for a canAllocate() address.
func (s *Server) allocate(sub *Subnet, pkt *Packet, relay *RelayInfo,
	hint netip.Addr) (failover.Lease, bool) {
	clientID, hw := pkt.ClientKey()
	circuit, remote := relayKeys(relay)
	peer := s.cfg.Peer

	if binding, ok := sub.binding(clientID, circuit, remote); ok {
		lease, exists := peer.Store().Get(binding.IP)
		if !exists || lease.State == failover.StateFree || lease.State == failover.StateBackup {
			lease.IP = binding.IP
			lease.Subnet = sub.Prefix
			lease.Owner = peer.Role()
		}
		lease.ClientID = clientID
		lease.HwAddr = hw
		return lease, true
	}

	if lease, ok := s.findClientLease(clientID, hw); ok && lease.Subnet == sub.Prefix {
		if peer.CanAllocate(lease) || lease.State == failover.StateOffered ||
			lease.State == failover.StateAllocated {
			return lease, true
		}
	}

	if isUsable(hint) && sub.Prefix.Contains(hint) {
		if lease, ok := peer.Store().Get(hint); ok && peer.CanAllocate(lease) {
			return lease, true
		}
	}

	var picked failover.Lease
	found := false
	peer.Store().Range(func(lease failover.Lease) bool {
		if lease.Subnet != sub.Prefix || !peer.CanAllocate(lease) {
			return true
		}
		picked = lease
		found = true
		return false
	})
	return picked, found
}

// grant marks a lease in the requested state, applies MCLT clamping for new
// unacknowledged bindings and sends BNDUPD to the partner asynchronously.
func (s *Server) grant(lease *failover.Lease, state failover.LeaseState,
	clientID, hw string, desired time.Duration, fullTTL bool) time.Duration {
	peer := s.cfg.Peer
	now := s.now()

	ttl := peer.GrantTTL(desired, fullTTL)
	lease.State = state
	lease.ClientID = clientID
	lease.HwAddr = hw
	lease.IAStartTime = now
	lease.IAExpire = now.Add(ttl)
	lease.UpdatedAt = now
	// BNDUPD is sent for every state change; an ALLOCATED binding is committed
	// locally and reconciled by the partner BNDACK, so later renewals grant the
	// full lifetime while a fresh OFFER remains an MCLT-bounded lead lease.
	lease.Bound = lease.Bound || state == failover.StateAllocated
	peer.Store().Put(*lease)

	_ = peer.SendBindingUpdate(failover.AsLeaseInfo(*lease))
	return ttl
}

func (s *Server) handleDiscover(pkt *Packet, relay *RelayInfo) *Reply {
	sub := s.selectSubnet(pkt, relay)
	if sub == nil {
		return nil
	}
	hint, _ := pkt.RequestedIP()
	lease, ok := s.allocate(sub, pkt, relay, hint)
	if !ok {
		return nil // pool exhausted or locked by failover policy: stay silent
	}
	clientID, hw := pkt.ClientKey()
	s.grant(&lease, failover.StateOffered, clientID, hw, sub.LeaseTime, false)

	reply := s.baseReply(pkt, MsgOffer)
	reply.YIAddr = lease.IP
	granted := lease.IAExpire.Sub(s.now())
	s.addSubnetOptions(reply, sub, granted)
	return s.direct(pkt, reply)
}

func (s *Server) handleRequest(pkt *Packet, relay *RelayInfo) *Reply {
	sub := s.selectSubnet(pkt, relay)
	clientID, hw := pkt.ClientKey()

	if sid, hasSID := pkt.ServerID(); hasSID {
		// SELECTING/INIT-REBOOT: explicit server selection.
		if sid != s.cfg.ServerID {
			return nil
		}
		req, ok := pkt.RequestedIP()
		if !ok || sub == nil || !sub.Prefix.Contains(req) {
			return s.nak(pkt, "requested address not available on this subnet")
		}
		return s.confirmRequest(pkt, relay, sub, req)
	}

	if isUsable(pkt.CIAddr) {
		// RENEW/REBIND: the client already holds an address and unicasts.
		if sub == nil {
			return s.nak(pkt, "unknown subnet")
		}
		lease, ok := s.findClientLease(clientID, hw)
		if !ok || lease.IP != pkt.CIAddr {
			return s.nak(pkt, "no binding for client")
		}
		desired, _ := pkt.LeaseDuration()
		if desired <= 0 {
			desired = sub.LeaseTime
		}
		granted := s.grant(&lease, failover.StateAllocated, clientID, hw, desired, true)
		reply := s.baseReply(pkt, MsgAck)
		reply.YIAddr = lease.IP
		s.addSubnetOptions(reply, sub, granted)
		return s.direct(pkt, reply)
	}

	// INIT-REBOOT without Server ID: validate Requested IP.
	req, ok := pkt.RequestedIP()
	if !ok || sub == nil || !sub.Prefix.Contains(req) {
		return s.nak(pkt, "requested address invalid")
	}
	return s.confirmRequest(pkt, relay, sub, req)
}

func (s *Server) confirmRequest(pkt *Packet, relay *RelayInfo, sub *Subnet,
	req netip.Addr) *Reply {
	clientID, hw := pkt.ClientKey()
	circuit, remote := relayKeys(relay)
	peer := s.cfg.Peer

	if binding, ok := sub.binding(clientID, circuit, remote); ok && binding.IP != req {
		return s.nak(pkt, "address conflicts with static binding")
	}

	lease, ok := peer.Store().Get(req)
	if !ok {
		return s.nak(pkt, "unknown lease")
	}
	if lease.State == failover.StateAbandoned {
		return s.nak(pkt, "address abandoned after conflict")
	}
	// A live lease belonging to a different client cannot be reassigned.
	if lease.ClientID != "" && lease.ClientID != clientID {
		return s.nak(pkt, "lease belongs to another client")
	}
	if !peer.CanAllocate(lease) && lease.State != failover.StateOffered &&
		lease.State != failover.StateAllocated && lease.State != failover.StateExpired &&
		lease.State != failover.StateReleased {
		return s.nak(pkt, "address not available under failover policy")
	}

	// The client's REQUEST turns the MCLT-bounded lead into a committed
	// binding; the full lifetime is granted while BNDUPD reconciles the peer.
	granted := s.grant(&lease, failover.StateAllocated, clientID, hw, sub.LeaseTime, true)
	reply := s.baseReply(pkt, MsgAck)
	reply.YIAddr = lease.IP
	s.addSubnetOptions(reply, sub, granted)
	return s.direct(pkt, reply)
}

func (s *Server) handleRelease(pkt *Packet) {
	clientID, hw := pkt.ClientKey()
	lease, ok := s.findClientLease(clientID, hw)
	if !ok || lease.IP != pkt.CIAddr {
		return
	}
	lease.State = failover.StateReleased
	lease.IAExpire = s.now()
	lease.UpdatedAt = s.now()
	lease.Bound = false
	s.cfg.Peer.Store().Put(lease)
	_ = s.cfg.Peer.SendBindingUpdate(failover.AsLeaseInfo(lease))
}

// handleDecline quarantines the conflicting address as ABANDONED so it is not
// re-offered until an administrator or reconciliation reclaims it.
func (s *Server) handleDecline(pkt *Packet) {
	req, ok := pkt.RequestedIP()
	if !ok {
		return
	}
	lease, exists := s.cfg.Peer.Store().Get(req)
	if !exists {
		return
	}
	lease.State = failover.StateAbandoned
	lease.IAExpire = s.now()
	lease.UpdatedAt = s.now()
	lease.Bound = false
	s.cfg.Peer.Store().Put(lease)
	_ = s.cfg.Peer.SendBindingUpdate(failover.AsLeaseInfo(lease))
}

func (s *Server) handleInform(pkt *Packet, relay *RelayInfo) *Reply {
	sub := s.selectSubnet(pkt, relay)
	reply := s.baseReply(pkt, MsgAck)
	if sub != nil {
		s.addSubnetOptions(reply, sub, 0)
	}
	// INFORM carries no lease: yiaddr stays zero and no lease time is sent.
	reply.DeleteOption(OptLeaseTime)
	reply.DeleteOption(OptRenewalTime)
	reply.DeleteOption(OptRebindingTime)
	return s.direct(pkt, reply)
}

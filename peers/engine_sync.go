package peers

import (
	"prescreen.local/ps-997a4e951a/sticktable"
)

// PeerStatus is a point-in-time copy of a peer's replication water marks.
type PeerStatus struct {
	NodeID     sticktable.NodeID
	Online     bool
	Teaching   bool
	PushedID   uint64
	AckedID    uint64
	BaselineID uint64
}

// AddPeer registers a remote node. With teaching=true the peer starts from a
// full snapshot (new node); with false it resumes incrementally from the
// retained log (reconnect after a short outage).
func (e *Engine) AddPeer(id sticktable.NodeID, teaching bool) error {
	if id == "" || id == e.nodeID {
		return errBadPeer(id)
	}
	e.mu.Lock()
	if existing, exists := e.peers[id]; exists {
		// The peer may already have been auto-registered by an inbound Hello.
		// Make AddPeer idempotent and reconcile the requested teaching mode
		// only when a full snapshot was explicitly requested.
		existing.online = true
		if teaching && !existing.teaching {
			existing.teaching = true
			nextID, _, _ := e.log.stats()
			existing.baselineID = nextID - 1
			existing.pushedID = existing.baselineID
			existing.ackedID = existing.baselineID
			existing.pending = nil
			existing.taughtKeys = nil
		}
		e.mu.Unlock()
		e.enqueueReply(Message{
			Type:      MsgHello,
			From:      e.nodeID,
			To:        id,
			Timestamp: e.cfg.Clock.Now(),
		})
		e.drainOutbox()
		e.signal()
		return nil
	}
	nextID, baseID, _ := e.log.stats()
	p := &peerState{id: id, online: true, teaching: teaching}
	if teaching {
		// Snapshot baseline is the ID currently about to be assigned.
		p.baselineID = nextID - 1
		p.pushedID = p.baselineID
		p.ackedID = p.baselineID
	} else if baseID > 1 {
		// The log has already been pruned: incremental resume is impossible.
		e.mu.Unlock()
		return ErrRequiresTeaching
	} else {
		p.pushedID = baseID - 1
		p.ackedID = baseID - 1
	}
	e.peers[id] = p
	e.mu.Unlock()

	e.enqueueReply(Message{
		Type:      MsgHello,
		From:      e.nodeID,
		To:        id,
		AckID:     e.logBaseID() - 1,
		Timestamp: e.cfg.Clock.Now(),
	})
	e.drainOutbox()
	e.signal()
	return nil
}

// RemovePeer drops all replication state for id.
func (e *Engine) RemovePeer(id sticktable.NodeID) {
	e.mu.Lock()
	delete(e.peers, id)
	e.mu.Unlock()
}

// ReconnectPeer marks an existing peer online and resumes streaming. If the
// retained log still covers its ack water mark, transmission continues from
// the first unacknowledged record; otherwise a full re-teach is forced.
func (e *Engine) ReconnectPeer(id sticktable.NodeID) error {
	e.mu.Lock()
	p, ok := e.peers[id]
	e.mu.Unlock()
	if !ok {
		return ErrUnknownNode
	}

	e.mu.Lock()
	p.online = true
	p.helloSent = false
	p.teaching = false
	if !e.log.has(p.ackedID+1) && p.ackedID+1 < e.logNextID() {
		// The peer's resume point was pruned: fall back to a full snapshot.
		p.teaching = true
		p.baselineID = e.logNextID() - 1
		p.pushedID = p.baselineID
		p.pending = nil
		p.taughtKeys = nil
	}
	e.mu.Unlock()

	e.enqueueReply(Message{
		Type:      MsgHello,
		From:      e.nodeID,
		To:        id,
		AckID:     e.logBaseID() - 1,
		Timestamp: e.cfg.Clock.Now(),
	})
	e.drainOutbox()
	e.signal()
	return nil
}

// DisconnectPeer marks a peer offline; water marks are retained so a later
// reconnect resumes without re-teaching when the log still covers the gap.
func (e *Engine) DisconnectPeer(id sticktable.NodeID) error {
	e.mu.Lock()
	defer e.mu.Unlock()
	p, ok := e.peers[id]
	if !ok {
		return ErrUnknownNode
	}
	p.online = false
	p.helloSent = false
	return nil
}

// Peers reports a snapshot of all peer states.
func (e *Engine) Peers() []PeerStatus {
	e.mu.Lock()
	defer e.mu.Unlock()
	out := make([]PeerStatus, 0, len(e.peers))
	for _, p := range e.peers {
		out = append(out, PeerStatus{
			NodeID:     p.id,
			Online:     p.online,
			Teaching:   p.teaching,
			PushedID:   p.pushedID,
			AckedID:    p.ackedID,
			BaselineID: p.baselineID,
		})
	}
	return out
}

func (e *Engine) logNextID() uint64 {
	next, _, _ := e.log.stats()
	return next
}

func (e *Engine) logBaseID() uint64 {
	_, base, _ := e.log.stats()
	return base
}

// flushAll pushes pending data to every online peer.
func (e *Engine) flushAll() {
	e.mu.Lock()
	ids := make([]sticktable.NodeID, 0, len(e.peers))
	for id, p := range e.peers {
		if p.online {
			ids = append(ids, id)
		}
	}
	e.mu.Unlock()

	for _, id := range ids {
		e.flushPeer(id)
	}
}

// flushPeer advances one peer, sending either teaching pages or incremental
// batches depending on its state.
func (e *Engine) flushPeer(id sticktable.NodeID) {
	e.mu.Lock()
	p, ok := e.peers[id]
	if !ok || !p.online {
		e.mu.Unlock()
		return
	}

	if p.teaching {
		out := e.buildTeachingLocked(p)
		e.mu.Unlock()
		e.deliver(id, out)
		return
	}

	// Incremental mode: send everything after pushedID.
	records := e.log.since(p.pushedID, e.cfg.BatchSize)
	if len(records) == 0 {
		e.mu.Unlock()
		return
	}
	last := records[len(records)-1].ID
	msg := Message{
		Type:  MsgUpdate,
		From:  e.nodeID,
		To:    id,
		Batch: records,
	}
	e.mu.Unlock()
	if err := e.transport.Send(msg); err != nil {
		return
	}
	e.mu.Lock()
	p.pushedID = last
	e.mu.Unlock()
}

// buildTeachingLocked prepares the next teaching page(s). All transport
// activity happens after the engine lock is released to avoid head-of-line
// blocking across peers. Caller holds e.mu.
func (e *Engine) buildTeachingLocked(p *peerState) []Message {
	if p.pending == nil {
		// First page: open the teaching exchange and flatten the snapshot.
		p.baselineID = e.logNextID() - 1
		p.taughtKeys = map[sticktable.Key]struct{}{}
		snap := e.table.Snapshot()
		records := make([]Record, 0)
		for _, entry := range snap {
			p.taughtKeys[entry.Key] = struct{}{}
			for _, sh := range entry.Shards {
				records = append(records, Record{Op: OpUpsert, Key: entry.Key, Shard: sh})
			}
		}
		p.pending = records
		out := []Message{{
			Type:       MsgBegin,
			From:       e.nodeID,
			To:         p.id,
			Teaching:   true,
			BaselineID: p.baselineID,
		}}
		return append(out, e.nextTeachingPagesLocked(p)...)
	}
	return e.nextTeachingPagesLocked(p)
}

// nextTeachingPagesLocked returns at most one Update page and, when the
// snapshot is exhausted, the terminating End message. Caller holds e.mu.
func (e *Engine) nextTeachingPagesLocked(p *peerState) []Message {
	var out []Message
	if len(p.pending) > 0 {
		n := e.cfg.BatchSize
		if n > len(p.pending) {
			n = len(p.pending)
		}
		page := p.pending[:n]
		p.pending = p.pending[n:]
		out = append(out, Message{
			Type:     MsgUpdate,
			From:     e.nodeID,
			To:       p.id,
			Teaching: true,
			Batch:    append([]Record(nil), page...),
		})
	}

	if len(p.pending) == 0 {
		out = append(out, Message{
			Type:       MsgEnd,
			From:       e.nodeID,
			To:         p.id,
			Teaching:   true,
			BaselineID: p.baselineID,
		})
	}
	return out
}

// deliver sends prepared messages in order, re-queueing teaching pages on a
// transport failure so the next flush retries without losing data.
func (e *Engine) deliver(id sticktable.NodeID, msgs []Message) {
	for _, msg := range msgs {
		if err := e.transport.Send(msg); err != nil {
			if !msg.Teaching {
				return
			}
			e.requeueTeaching(id, msg)
			return
		}
	}
}

// requeueTeaching restores a teaching message that could not be sent.
func (e *Engine) requeueTeaching(id sticktable.NodeID, msg Message) {
	e.mu.Lock()
	defer e.mu.Unlock()
	p, ok := e.peers[id]
	if !ok || !p.teaching {
		return
	}
	switch msg.Type {
	case MsgUpdate:
		p.pending = append(append([]Record(nil), msg.Batch...), p.pending...)
	case MsgEnd:
		// Nothing was drained beyond the last page; End is regenerated once
		// pending empties again, so simply leave teaching active.
	case MsgBegin:
		// Restart the whole snapshot on the next flush.
		p.pending = nil
		p.taughtKeys = nil
	}
}

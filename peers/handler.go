package peers

import (
	"errors"

	"prescreen.local/ps-997a4e951a/sticktable"
)

// Replication error sentinels.
var (
	ErrUnknownNode      = errors.New("peers: node is not a registered peer")
	ErrRequiresTeaching = errors.New("peers: retained log cannot cover peer; full teaching required")
)

func errBadPeer(id sticktable.NodeID) error {
	return errors.New("peers: invalid peer node id: " + string(id))
}

// teachingRX tracks an inbound full snapshot for a remote source.
type teachingRX struct {
	source     sticktable.NodeID
	baselineID uint64
	stale      map[sticktable.Key]struct{}
}

// handle dispatches one inbound protocol message.
func (e *Engine) handle(msg Message) {
	switch msg.Type {
	case MsgHello:
		e.handleHello(msg)
	case MsgBegin:
		e.handleBegin(msg)
	case MsgUpdate:
		e.handleUpdate(msg)
	case MsgEnd:
		e.handleEnd(msg)
	case MsgAck:
		e.handleAck(msg)
	}
}

func (e *Engine) handleHello(msg Message) {
	e.mu.Lock()
	p, known := e.peers[msg.From]
	if !known {
		// Symmetric mesh: accept an incoming peer and stream back from our
		// own earliest retained record.
		_, baseID, _ := e.log.stats()
		p = &peerState{
			id:       msg.From,
			online:   true,
			pushedID: baseID - 1,
			ackedID:  baseID - 1,
		}
		e.peers[msg.From] = p
		p.helloSent = true
	} else {
		p.online = true
	}
	needHello := !p.helloSent
	p.helloSent = true
	e.mu.Unlock()

	if needHello {
		e.enqueueReply(Message{
			Type:      MsgHello,
			From:      e.nodeID,
			To:        msg.From,
			Timestamp: e.cfg.Clock.Now(),
		})
	}
	e.signal()
}

func (e *Engine) handleBegin(msg Message) {
	stale := map[sticktable.Key]struct{}{}
	for _, k := range e.table.Keys() {
		stale[k] = struct{}{}
	}
	e.mu.Lock()
	p, ok := e.peers[msg.From]
	if !ok {
		p = &peerState{id: msg.From, online: true, pushedID: msg.BaselineID, ackedID: msg.BaselineID}
		e.peers[msg.From] = p
		p.online = true
	} else {
		p.online = true
	}
	p.rx = &teachingRX{source: msg.From, baselineID: msg.BaselineID, stale: stale}
	e.mu.Unlock()
}

func (e *Engine) handleUpdate(msg Message) {
	var rx *teachingRX
	e.mu.Lock()
	if p, ok := e.peers[msg.From]; ok {
		rx = p.rx
	}
	e.mu.Unlock()

	var maxID uint64
	for _, rec := range msg.Batch {
		switch rec.Op {
		case OpUpsert:
			res, err := e.table.MergeShard(rec.Shard)
			if err != nil {
				continue
			}
			// LRU pressure while ingesting a snapshot must be replicated so
			// all nodes converge on the same eviction decision.
			if res.Applied {
				for _, k := range res.Evicted {
					e.appendPurge(k)
				}
			}
			if rx != nil {
				delete(rx.stale, rec.Key)
			}
		case OpPurge:
			if rx != nil {
				// A purge inside a teaching snapshot is authoritative.
				delete(rx.stale, rec.Key)
				e.table.Delete(rec.Key)
			} else {
				e.table.Delete(rec.Key)
			}
		}
		if rec.ID > maxID {
			maxID = rec.ID
		}
	}

	if !msg.Teaching && maxID > 0 {
		e.ack(msg.From, maxID)
	}
	if msg.Teaching {
		// Acknowledge pages loosely; the authoritative confirmation is End.
		e.signal()
	}
}

func (e *Engine) handleEnd(msg Message) {
	e.mu.Lock()
	p, ok := e.peers[msg.From]
	var rx *teachingRX
	if ok {
		rx = p.rx
		p.rx = nil
	}
	e.mu.Unlock()

	if rx != nil {
		// Remove any shard the teacher did not include. Only the teaching
		// source's shards are pruned; other sources remain authoritative.
		for k := range rx.stale {
			e.table.DeleteShard(k, rx.source)
		}
	}

	// Snapshot now matches the teacher through BaselineID; confirm and switch
	// to incremental mode.
	e.enqueueReply(Message{
		Type:     MsgAck,
		From:     e.nodeID,
		To:       msg.From,
		Teaching: true,
		AckID:    msg.BaselineID,
	})
}

func (e *Engine) handleAck(msg Message) {
	e.mu.Lock()
	p, ok := e.peers[msg.From]
	if !ok {
		e.mu.Unlock()
		return
	}
	if msg.Teaching {
		if p.teaching {
			p.teaching = false
			p.baselineID = msg.AckID
			p.pushedID = msg.AckID
			p.ackedID = msg.AckID
			p.pending = nil
			p.taughtKeys = nil
		}
		e.mu.Unlock()
		e.signal()
		return
	}
	if msg.AckID > p.ackedID {
		p.ackedID = msg.AckID
	}
	// Only prune up to the lowest water mark across online, non-teaching
	// peers; offline and teaching peers may still need older records.
	lowest := msg.AckID
	for _, other := range e.peers {
		if other.teaching || !other.online {
			continue
		}
		if other.ackedID < lowest {
			lowest = other.ackedID
		}
	}
	e.mu.Unlock()

	// Garbage-collect records every durable online peer has acknowledged.
	e.log.prune(lowest)
}

// ack sends an incremental ack for the highest applied record ID.
func (e *Engine) ack(from sticktable.NodeID, maxID uint64) {
	e.enqueueReply(Message{
		Type:  MsgAck,
		From:  e.nodeID,
		To:    from,
		AckID: maxID,
	})
}

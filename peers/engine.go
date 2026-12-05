package peers

import (
	"errors"
	"sync"
	"time"

	"prescreen.local/ps-997a4e951a/sticktable"
)

// EngineConfig configures an Engine.
type EngineConfig struct {
	// NodeID is the unique identity of this node in the peer mesh.
	NodeID sticktable.NodeID
	// Capacity bounds the embedded stick-table (LRU).
	Capacity int
	// RatePeriods declares the tracked http_req_rate windows.
	RatePeriods []time.Duration
	// DefaultTTL applies to locally written entries.
	DefaultTTL time.Duration
	// Clock defaults to the system clock and may be mocked.
	Clock sticktable.Clock
	// Transport carries messages to peers (required).
	Transport Transport
	// LogLimit bounds the retained incremental update log. When a peer falls
	// behind the retained window it is re-taught with a full snapshot.
	LogLimit int
	// BatchSize caps records per MsgUpdate (default 256).
	BatchSize int
	// FlushInterval is the idle batching tick (default 10ms).
	FlushInterval time.Duration
	// SweepInterval runs TTL reaping; zero disables the background ticker.
	SweepInterval time.Duration
	// InboxSize caps the inbound message channel (default 1024).
	InboxSize int
}

// Engine is an embedded stick-table plus Peers replication state machine.
type Engine struct {
	cfg       EngineConfig
	table     *sticktable.Table
	log       *updateLog
	transport Transport
	nodeID    sticktable.NodeID

	mu    sync.Mutex
	peers map[sticktable.NodeID]*peerState

	inbox chan Message
	wake  chan struct{}
	done  chan struct{}
	once  sync.Once
	wg    sync.WaitGroup

	// outbox holds replies assembled while e.mu is held; the event loop
	// drains it outside the lock so transport back pressure never blocks
	// other peers or local writers.
	outboxMu sync.Mutex
	outbox   []Message
}

type peerState struct {
	id sticktable.NodeID

	online    bool
	helloSent bool

	// Incremental water marks.
	pushedID uint64 // highest local update ID handed to the transport
	ackedID  uint64 // highest local update ID acknowledged by the peer

	// Full-snapshot teaching state.
	teaching   bool
	baselineID uint64
	pending    []Record // flattened snapshot pages still to send
	taughtKeys map[sticktable.Key]struct{}

	// rx is non-nil while this engine is receiving a teaching snapshot from
	// the remote peer identified by id.
	rx *teachingRX
}

// NewEngine builds the engine and its embedded stick-table.
func NewEngine(cfg EngineConfig) (*Engine, error) {
	if cfg.NodeID == "" {
		return nil, errors.New("peers: NodeID is required")
	}
	if cfg.Transport == nil {
		return nil, errors.New("peers: Transport is required")
	}
	if cfg.BatchSize <= 0 {
		cfg.BatchSize = 256
	}
	if cfg.FlushInterval <= 0 {
		cfg.FlushInterval = 10 * time.Millisecond
	}
	if cfg.SweepInterval <= 0 {
		cfg.SweepInterval = time.Second
	}
	if cfg.InboxSize <= 0 {
		cfg.InboxSize = 1024
	}

	tbl, err := sticktable.New(sticktable.Config{
		NodeID:      cfg.NodeID,
		Capacity:    cfg.Capacity,
		RatePeriods: cfg.RatePeriods,
		DefaultTTL:  cfg.DefaultTTL,
		Clock:       cfg.Clock,
	})
	if err != nil {
		return nil, err
	}

	e := &Engine{
		cfg:       cfg,
		table:     tbl,
		log:       newUpdateLog(cfg.LogLimit),
		transport: cfg.Transport,
		nodeID:    cfg.NodeID,
		peers:     map[sticktable.NodeID]*peerState{},
		inbox:     make(chan Message, cfg.InboxSize),
		wake:      make(chan struct{}, 1),
		done:      make(chan struct{}),
	}
	tbl.OnEvict = func(k sticktable.Key) { e.appendPurge(k) }
	return e, nil
}

// Table exposes the embedded stick-table for direct reads.
func (e *Engine) Table() *sticktable.Table { return e.table }

// Start launches the protocol event loop.
func (e *Engine) Start() {
	e.wg.Add(1)
	go e.run()
}

// Close stops the event loop.
func (e *Engine) Close() error {
	e.once.Do(func() { close(e.done) })
	e.wg.Wait()
	return nil
}

func (e *Engine) run() {
	defer e.wg.Done()
	flush := time.NewTicker(e.cfg.FlushInterval)
	defer flush.Stop()
	sweep := time.NewTicker(e.cfg.SweepInterval)
	defer sweep.Stop()
	for {
		select {
		case msg := <-e.inbox:
			e.handle(msg)
			e.drainOutbox()
		case <-e.wake:
			e.flushAll()
			e.drainOutbox()
		case <-flush.C:
			e.flushAll()
			e.drainOutbox()
		case <-sweep.C:
			e.table.Sweep()
		case <-e.done:
			return
		}
	}
}

// enqueueReply appends a message for lock-free delivery. Caller may hold mu.
func (e *Engine) enqueueReply(msg Message) {
	e.outboxMu.Lock()
	defer e.outboxMu.Unlock()
	e.outbox = append(e.outbox, msg)
}

// drainOutbox sends queued replies in FIFO order without holding e.mu.
func (e *Engine) drainOutbox() {
	e.outboxMu.Lock()
	pending := e.outbox
	e.outbox = nil
	e.outboxMu.Unlock()
	for _, msg := range pending {
		_ = e.transport.Send(msg)
	}
}

// signal schedules an immediate flush without blocking the writer.
func (e *Engine) signal() {
	select {
	case e.wake <- struct{}{}:
	default:
	}
}

// appendUpsert records a local shard mutation in the ordered update log.
func (e *Engine) appendUpsert(sh sticktable.Shard) {
	e.log.append(Record{Op: OpUpsert, Key: sh.K, Shard: sh})
}

// appendPurge records a full-key removal (LRU eviction or explicit purge).
func (e *Engine) appendPurge(k sticktable.Key) {
	e.log.append(Record{Op: OpPurge, Key: k})
}

// IncrGPC mutates gpc0 and queues the update for peers.
func (e *Engine) IncrGPC(k sticktable.Key, delta int64) error {
	sh, _, err := e.table.IncrGPC(k, delta)
	if err != nil {
		return err
	}
	e.appendUpsert(sh)
	e.signal()
	return nil
}

// SetConn updates the local current-connection gauge.
func (e *Engine) SetConn(k sticktable.Key, conn int64) error {
	sh, _, err := e.table.SetConn(k, conn)
	if err != nil {
		return err
	}
	e.appendUpsert(sh)
	e.signal()
	return nil
}

// SetServer updates the LWW backend server binding.
func (e *Engine) SetServer(k sticktable.Key, serverID string) error {
	sh, _, err := e.table.SetServer(k, serverID)
	if err != nil {
		return err
	}
	e.appendUpsert(sh)
	e.signal()
	return nil
}

// ObserveHTTP records one HTTP request into every configured rate window.
func (e *Engine) ObserveHTTP(k sticktable.Key) error {
	sh, _, err := e.table.ObserveHTTP(k)
	if err != nil {
		return err
	}
	e.appendUpsert(sh)
	e.signal()
	return nil
}

// Touch refreshes the TTL of an entry and replicates the new deadline.
func (e *Engine) Touch(k sticktable.Key) error {
	sh, _, err := e.table.Touch(k)
	if err != nil {
		return err
	}
	e.appendUpsert(sh)
	e.signal()
	return nil
}

// Purge removes a key and replicates the removal to every peer.
func (e *Engine) Purge(k sticktable.Key) error {
	if !k.Valid() {
		return errors.New("peers: invalid key")
	}
	e.table.Delete(k)
	e.appendPurge(k)
	e.signal()
	return nil
}

// SweepNow performs an immediate TTL sweep (the background loop also sweeps).
func (e *Engine) SweepNow() []sticktable.Key { return e.table.Sweep() }

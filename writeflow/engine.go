package writeflow

import (
	"context"
	"errors"
	"fmt"
	"runtime"
	"sort"
	"sync"
	"sync/atomic"
	"time"

	"prescreen.local/ps-da32f4c3eb/checkpipe"
	"prescreen.local/ps-da32f4c3eb/recovery"
	"prescreen.local/ps-da32f4c3eb/walbacklog"
)

var ErrClosed = errors.New("writeflow: engine closed")

type Config struct {
	WALPath          string
	PipelineCapacity int
	CheckWorkers     int
	Hasher           checkpipe.ChecksumFunc
	Throttle         walbacklog.Config
	BatchRecords     int
	BatchBytes       int64
	BatchMaxAge      time.Duration
	ThrottleInterval time.Duration
	SyncBoundary     bool
}

func DefaultConfig(walPath string) Config {
	return Config{
		WALPath:          walPath,
		PipelineCapacity: 8192,
		CheckWorkers:     runtime.GOMAXPROCS(0),
		Hasher:           checkpipe.DefaultChecksum,
		Throttle:         walbacklog.DefaultConfig(),
		BatchRecords:     64,
		BatchBytes:       1 << 20,
		BatchMaxAge:      10 * time.Millisecond,
		ThrottleInterval: 2 * time.Millisecond,
		SyncBoundary:     true,
	}
}

func (c *Config) normalize() error {
	if c.WALPath == "" {
		return errors.New("writeflow: WALPath is required")
	}
	if c.PipelineCapacity <= 0 {
		c.PipelineCapacity = 8192
	}
	if c.CheckWorkers <= 0 {
		c.CheckWorkers = runtime.GOMAXPROCS(0)
		if c.CheckWorkers < 1 {
			c.CheckWorkers = 1
		}
	}
	if c.Hasher == nil {
		c.Hasher = checkpipe.DefaultChecksum
	}
	if c.BatchRecords <= 0 {
		c.BatchRecords = 64
	}
	if c.BatchBytes <= 0 {
		c.BatchBytes = 1 << 20
	}
	if c.BatchMaxAge <= 0 {
		c.BatchMaxAge = 10 * time.Millisecond
	}
	if c.ThrottleInterval < 0 {
		c.ThrottleInterval = 2 * time.Millisecond
	}
	if _, err := c.Throttle.Normalized(); err != nil {
		return err
	}
	return nil
}

type WriteResult struct {
	BatchID       uint64
	Seq           uint32
	FrameOffset   int64
	PayloadOffset int64
	Backlog       int64
}

type batchGroup struct {
	id        uint64
	createdAt time.Time

	mu        sync.Mutex
	records   int
	bytes     int64
	backlog   int64
	sealed    bool
	committed bool
	checksums map[uint32]uint64
}

func newBatchGroup(id uint64) *batchGroup {
	return &batchGroup{
		id:        id,
		createdAt: time.Now(),
		checksums: make(map[uint32]uint64),
	}
}

func (g *batchGroup) reserve(length int, config Config) (uint32, bool) {
	g.mu.Lock()
	defer g.mu.Unlock()

	if g.sealed {
		return 0, false
	}
	if g.records >= config.BatchRecords {
		return 0, false
	}
	if g.records > 0 && g.bytes+int64(length) > config.BatchBytes {
		return 0, false
	}
	if g.records > 0 && time.Since(g.createdAt) >= config.BatchMaxAge {
		return 0, false
	}

	seq := uint32(g.records)
	g.records++
	g.bytes += int64(length)
	g.backlog += int64(recovery.HeaderSize + length)
	if g.records >= config.BatchRecords || g.bytes >= config.BatchBytes {
		g.sealed = true
	}
	return seq, true
}

func (g *batchGroup) seal() {
	g.mu.Lock()
	g.sealed = true
	g.mu.Unlock()
}

func (g *batchGroup) addResult(result checkpipe.Result) (bool, error) {
	g.mu.Lock()
	defer g.mu.Unlock()

	if result.Err != nil {
		return false, result.Err
	}
	g.checksums[uint32(result.Seq)] = result.Checksum
	return len(g.checksums) == g.records && g.sealed, nil
}

type Engine struct {
	config   Config
	wal      *recovery.Writer
	pipeline *checkpipe.Pipeline
	throttle *walbacklog.Controller

	throttleCtx    context.Context
	throttleCancel context.CancelFunc

	activeMu sync.Mutex
	active   *batchGroup
	groups   sync.Map

	nextBatchID atomic.Uint64
	closed      atomic.Bool
	closeOnce   sync.Once
	writeMu     sync.RWMutex

	fatalMu sync.Mutex
	fatal   error
}

func New(config Config) (*Engine, error) {
	if err := config.normalize(); err != nil {
		return nil, err
	}

	wal, err := recovery.OpenWriter(config.WALPath)
	if err != nil {
		return nil, err
	}
	throttle, err := walbacklog.New(config.Throttle)
	if err != nil {
		_ = wal.Close()
		return nil, err
	}

	throttleCtx, throttleCancel := context.WithCancel(context.Background())
	engine := &Engine{
		config:         config,
		wal:            wal,
		throttle:       throttle,
		throttleCtx:    throttleCtx,
		throttleCancel: throttleCancel,
	}
	engine.pipeline = checkpipe.New(checkpipe.Config{
		Capacity:      config.PipelineCapacity,
		Workers:       config.CheckWorkers,
		Hasher:        config.Hasher,
		ResultHandler: engine.handleResult,
	})
	if config.ThrottleInterval > 0 {
		go throttle.Run(throttleCtx, config.ThrottleInterval)
	}
	return engine, nil
}

func (e *Engine) Write(ctx context.Context, payload []byte) (WriteResult, error) {
	if ctx == nil {
		ctx = context.Background()
	}

	e.writeMu.RLock()
	defer e.writeMu.RUnlock()
	if e.closed.Load() {
		return WriteResult{}, ErrClosed
	}

	if err := e.throttle.Acquire(ctx, int64(len(payload))); err != nil {
		return WriteResult{}, err
	}

	group, seq := e.reserveBatch(len(payload))
	frameOffset, err := e.wal.AppendData(group.id, seq, payload)
	if err != nil {
		e.setFatal(err)
		return WriteResult{}, err
	}

	payloadOffset := frameOffset + recovery.HeaderSize
	frameWeight := int64(recovery.HeaderSize + len(payload))
	e.throttle.AddBacklog(frameWeight)

	request := checkpipe.Request{
		BatchID: group.id,
		Seq:     uint64(seq),
		LoadPayload: func() ([]byte, error) {
			return e.wal.ReadPayloadAt(payloadOffset, uint32(len(payload)))
		},
	}
	if _, err := e.pipeline.Submit(ctx, request); err != nil {
		e.setFatal(err)
		return WriteResult{}, err
	}

	return WriteResult{
		BatchID:       group.id,
		Seq:           seq,
		FrameOffset:   frameOffset,
		PayloadOffset: payloadOffset,
		Backlog:       e.throttle.Backlog(),
	}, nil
}

func (e *Engine) Close(ctx context.Context) error {
	if ctx == nil {
		ctx = context.Background()
	}

	e.closeOnce.Do(func() {
		e.closed.Store(true)
		e.throttleCancel()
	})

	e.writeMu.Lock()
	defer e.writeMu.Unlock()

	e.activeMu.Lock()
	if e.active != nil {
		e.active.seal()
	}
	e.activeMu.Unlock()

	if err := e.pipeline.Close(ctx); err != nil {
		return err
	}
	if err := e.wal.Sync(); err != nil {
		return err
	}
	if err := e.wal.Close(); err != nil {
		return err
	}
	return e.fatalError()
}

func (e *Engine) ThrottleStats() walbacklog.Stats {
	return e.throttle.Stats()
}

func (e *Engine) PipelineLen() int {
	return e.pipeline.Len()
}

func (e *Engine) WALPath() string {
	return e.config.WALPath
}

func (e *Engine) reserveBatch(length int) (*batchGroup, uint32) {
	for {
		e.activeMu.Lock()
		group := e.active
		if group == nil {
			group = e.newGroupLocked()
			e.active = group
		}
		seq, accepted := group.reserve(length, e.config)
		if accepted {
			e.activeMu.Unlock()
			return group, seq
		}

		group.seal()
		e.active = e.newGroupLocked()
		e.activeMu.Unlock()
	}
}

func (e *Engine) newGroupLocked() *batchGroup {
	group := newBatchGroup(e.nextBatchID.Add(1))
	e.groups.Store(group.id, group)
	return group
}

func (e *Engine) handleResult(result checkpipe.Result) {
	value, ok := e.groups.Load(result.BatchID)
	if !ok {
		e.setFatal(fmt.Errorf("writeflow: unknown batch %d", result.BatchID))
		return
	}
	group := value.(*batchGroup)

	ready, err := group.addResult(result)
	if err != nil {
		e.setFatal(fmt.Errorf("writeflow: batch %d seq %d check: %w", result.BatchID, result.Seq, err))
		return
	}
	if !ready {
		return
	}
	if err := e.commitGroup(group); err != nil {
		e.setFatal(err)
	}
}

func (e *Engine) commitGroup(group *batchGroup) error {
	group.mu.Lock()
	if group.committed {
		group.mu.Unlock()
		return nil
	}

	entries := make([]recovery.CheckEntry, 0, len(group.checksums))
	for seq, checksum := range group.checksums {
		entries = append(entries, recovery.CheckEntry{Seq: seq, Checksum: checksum})
	}
	sort.Slice(entries, func(i, j int) bool {
		return entries[i].Seq < entries[j].Seq
	})
	if len(entries) != group.records {
		group.mu.Unlock()
		return fmt.Errorf("writeflow: batch %d has %d checksums for %d records", group.id, len(entries), group.records)
	}

	if _, err := e.wal.AppendBoundary(group.id, entries, false); err != nil {
		group.mu.Unlock()
		return err
	}
	if e.config.SyncBoundary {
		if err := e.wal.Sync(); err != nil {
			group.mu.Unlock()
			return err
		}
	}
	group.committed = true
	backlog := group.backlog
	group.mu.Unlock()

	e.throttle.ReleaseBacklog(backlog)
	e.groups.Delete(group.id)
	return nil
}

func (e *Engine) setFatal(err error) {
	if err == nil {
		return
	}
	e.fatalMu.Lock()
	if e.fatal == nil {
		e.fatal = err
	}
	e.fatalMu.Unlock()
}

func (e *Engine) fatalError() error {
	e.fatalMu.Lock()
	defer e.fatalMu.Unlock()
	return e.fatal
}

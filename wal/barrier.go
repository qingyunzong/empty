package wal

import (
	"context"
	"sync"
	"sync/atomic"
	"time"
)

// BatchConfig tunes the group-commit barrier.
type BatchConfig struct {
	// MaxBatch is the maximum number of records coalesced into one batch.
	// Default 128.
	MaxBatch int
	// MaxBytes caps the encoded batch size. Default 8 MiB.
	MaxBytes int
	// MaxLinger is the maximum time the committer waits for more records
	// after receiving the first one. Zero disables lingering (it drains
	// whatever is already queued). Default 2ms.
	MaxLinger time.Duration
	// QueueSize is the buffered submission channel capacity. Default 4096.
	QueueSize int
}

func (c BatchConfig) withDefaults() BatchConfig {
	if c.MaxBatch <= 0 {
		c.MaxBatch = 128
	}
	if c.MaxBytes <= 0 {
		c.MaxBytes = 8 << 20
	}
	if c.MaxLinger == 0 {
		// Distinguish "unset" from an explicit zero? Callers that want
		// immediate drain set a negative value; zero means default linger.
		c.MaxLinger = 2 * time.Millisecond
	}
	if c.MaxLinger < 0 {
		c.MaxLinger = 0
	}
	if c.QueueSize <= 0 {
		c.QueueSize = 4096
	}
	return c
}

// Stats is a point-in-time snapshot of barrier counters.
type Stats struct {
	Submitted       int64
	Batches         int64
	Records         int64
	Fsyncs          int64
	FlushBarriers   int64
	FailedBatches   int64
	TotalBatchBytes int64
	MaxBatchSize    int64
}

// Metrics holds atomically updated barrier counters.
type Metrics struct {
	submitted       atomic.Int64
	batches         atomic.Int64
	records         atomic.Int64
	fsyncs          atomic.Int64
	flushBarriers   atomic.Int64
	failedBatches   atomic.Int64
	totalBatchBytes atomic.Int64
	maxBatchSize    atomic.Int64
}

// Snapshot returns the counters as a plain value.
func (m *Metrics) Snapshot() Stats {
	if m == nil {
		return Stats{}
	}
	return Stats{
		Submitted:       m.submitted.Load(),
		Batches:         m.batches.Load(),
		Records:         m.records.Load(),
		Fsyncs:          m.fsyncs.Load(),
		FlushBarriers:   m.flushBarriers.Load(),
		FailedBatches:   m.failedBatches.Load(),
		TotalBatchBytes: m.totalBatchBytes.Load(),
		MaxBatchSize:    m.maxBatchSize.Load(),
	}
}

// Ticket is a per-request wake handle. The committer resolves it exactly once
// after the containing batch has been written and fsync'd.
type Ticket struct {
	done   chan struct{}
	result AppendResult
	err    error
}

// Wait blocks until the batch barrier wakes the ticket. It is intentionally
// not context-aware: once a record has entered the batch, the commit must
// finish and become durable even if the upstream caller timed out.
func (t *Ticket) Wait() (AppendResult, error) {
	<-t.done
	return t.result, t.err
}

func (t *Ticket) resolve(res AppendResult) {
	t.result = res
	close(t.done)
}

func (t *Ticket) fail(err error) {
	t.err = err
	close(t.done)
}

type job struct {
	rec    Record
	ticket *Ticket
	// flush is non-nil for a barrier marker; the committer acknowledges it
	// after flushing every data job preceding the marker in FIFO order.
	flush chan error
}

// GroupCommit is a lock-free-on-the-hot-path batch commit and wake barrier.
//
// Producers only send jobs onto a buffered channel (runtime queue, no explicit
// mutex on the submit/wake path). A single committer goroutine coalesces jobs
// into batches, performs one append+fsync per batch, and wakes every ticket
// by closing its done channel. Flush enqueues an ordered marker that acts as
// a durability barrier.
//
// Replay/index rebuild happens before the GroupCommit is created, so log
// scanning never shares a lock with or blocks the group-commit wake path.
type GroupCommit struct {
	cfg       BatchConfig
	log       *Log
	queue     chan *job
	stop      chan struct{}
	done      chan struct{}
	closeOnce sync.Once

	metrics Metrics
}

// NewGroupCommit starts the committer goroutine.
func NewGroupCommit(log *Log, cfg BatchConfig) *GroupCommit {
	cfg = cfg.withDefaults()
	g := &GroupCommit{
		cfg:   cfg,
		log:   log,
		queue: make(chan *job, cfg.QueueSize),
		stop:  make(chan struct{}),
		done:  make(chan struct{}),
	}
	go g.run()
	return g
}

// Metrics returns the barrier counters.
func (g *GroupCommit) Metrics() *Metrics { return &g.metrics }

// Submit enqueues rec for the next batch and returns its ticket. The context
// only bounds the enqueue step (backpressure); after enqueue the ticket is
// always resolved by the committer.
func (g *GroupCommit) Submit(ctx context.Context, rec Record) (*Ticket, error) {
	// Deterministic closed check: a buffered channel send could otherwise
	// win the select against the closed stop channel and enqueue an orphan
	// job after the committer has exited.
	select {
	case <-g.stop:
		return nil, ErrClosed
	default:
	}
	ticket := &Ticket{done: make(chan struct{})}
	j := &job{rec: rec, ticket: ticket}
	g.metrics.submitted.Add(1)
	select {
	case g.queue <- j:
		return ticket, nil
	case <-g.stop:
		g.metrics.submitted.Add(-1)
		return nil, ErrClosed
	case <-ctx.Done():
		g.metrics.submitted.Add(-1)
		return nil, ctx.Err()
	}
}

// Flush is a barrier: when it returns nil, every record submitted before the
// call has been appended and fsync'd.
func (g *GroupCommit) Flush(ctx context.Context) error {
	select {
	case <-g.stop:
		return ErrClosed
	default:
	}
	ack := make(chan error, 1)
	j := &job{flush: ack}
	g.metrics.flushBarriers.Add(1)
	select {
	case g.queue <- j:
	case <-g.stop:
		return ErrClosed
	case <-ctx.Done():
		return ctx.Err()
	}
	select {
	case err := <-ack:
		return err
	case <-ctx.Done():
		return ctx.Err()
	}
}

// Close flushes all queued work via a final barrier and stops the committer.
// Callers should quiesce Submit calls first (the engine waits for its commit
// pipelines before calling Close).
func (g *GroupCommit) Close(ctx context.Context) error {
	var barrierErr error
	g.closeOnce.Do(func() {
		if err := g.Flush(ctx); err != nil {
			barrierErr = err
		}
		close(g.stop)
	})
	<-g.done
	return barrierErr
}

func (g *GroupCommit) run() {
	defer close(g.done)
	for {
		batch, flushes, continueRunning := g.collect()
		g.flushBatch(batch, flushes)
		if !continueRunning {
			return
		}
	}
}

// collect gathers one batch. It returns the data jobs, flush markers seen
// while gathering, and whether the run loop should continue. A false
// continueRunning means the stop channel fired; the returned batch is still
// flushed for best-effort shutdown.
func (g *GroupCommit) collect() ([]*job, []chan error, bool) {
	batch := make([]*job, 0, g.cfg.MaxBatch)
	var flushes []chan error

	select {
	case j := <-g.queue:
		if j.flush != nil {
			flushes = append(flushes, j.flush)
			return batch, flushes, true
		}
		batch = append(batch, j)
	case <-g.stop:
		return nil, nil, false
	}

	byteCount := frameSize(batch[0].rec)

	if g.cfg.MaxLinger == 0 {
		for len(batch) < g.cfg.MaxBatch && byteCount < g.cfg.MaxBytes {
			select {
			case j := <-g.queue:
				if j.flush != nil {
					flushes = append(flushes, j.flush)
					return batch, flushes, true
				}
				batch = append(batch, j)
				byteCount += frameSize(j.rec)
			default:
				return batch, flushes, true
			}
		}
		return batch, flushes, true
	}

	timer := time.NewTimer(g.cfg.MaxLinger)
	defer timer.Stop()
	for len(batch) < g.cfg.MaxBatch && byteCount < g.cfg.MaxBytes {
		select {
		case j := <-g.queue:
			if j.flush != nil {
				// A barrier marker is ordered after the current batch; flush
				// the data now and acknowledge the marker right after.
				flushes = append(flushes, j.flush)
				return batch, flushes, true
			}
			batch = append(batch, j)
			byteCount += frameSize(j.rec)
		case <-timer.C:
			return batch, flushes, true
		case <-g.stop:
			return batch, flushes, false
		}
	}
	return batch, flushes, true
}

// frameSize returns the encoded frame size for batch-threshold accounting.
func frameSize(rec Record) int {
	return frameHeaderSize + len(rec.ID) + len(rec.Payload) + crcSize
}

func (g *GroupCommit) flushBatch(batch []*job, flushes []chan error) {
	if len(batch) == 0 {
		for _, ack := range flushes {
			ack <- nil
		}
		return
	}

	recs := make([]Record, len(batch))
	batchBytes := 0
	maxSize := 0
	for i, j := range batch {
		recs[i] = j.rec
		sz := frameSize(j.rec)
		batchBytes += sz
		if sz > maxSize {
			maxSize = sz
		}
	}

	results, err := g.log.AppendBatch(recs)
	g.metrics.batches.Add(1)
	g.metrics.records.Add(int64(len(batch)))
	g.metrics.fsyncs.Add(1)
	g.metrics.totalBatchBytes.Add(int64(batchBytes))
	for {
		prev := g.metrics.maxBatchSize.Load()
		cur := int64(len(batch))
		if cur <= prev || g.metrics.maxBatchSize.CompareAndSwap(prev, cur) {
			break
		}
	}

	if err != nil {
		g.metrics.failedBatches.Add(1)
		for _, j := range batch {
			j.ticket.fail(err)
		}
		for _, ack := range flushes {
			ack <- err
		}
		return
	}
	for i, j := range batch {
		j.ticket.resolve(results[i])
	}
	for _, ack := range flushes {
		ack <- nil
	}
}

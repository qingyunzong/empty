package doublebuf

import (
	"context"
	"sync"
	"sync/atomic"
	"time"
)

// memGate is the exact-charge admission gate enforcing the high/low
// watermarks. Every buffered payload byte is charged before it enters a
// buffer and released once its batch is durable or spilled.
//
// Once usage crosses the high watermark the gate enters a blocked state and
// all new producers wait. It leaves that state only when a release brings
// usage below the low watermark (hysteresis), which keeps throughput smooth
// instead of oscillating on every byte.
//
// Context cancellation is supported without per-wait goroutines: each
// blocked waiter registers a token with a single background watcher, which
// broadcasts the cond when that context ends. Tokens are unregistered when
// the wait completes, so no goroutine outlives its acquire call.
type memGate struct {
	mu      sync.Mutex
	cond    sync.Cond
	inUse   int64
	blocked bool
	closed  bool

	high int64
	low  int64

	tokenSeq atomic.Uint64
	tokens   map[uint64]context.Context

	register   chan gateReg
	unregister chan uint64
	shutdown   chan struct{}

	highWatermarkHits atomic.Int64
	blockedWaitNanos  atomic.Int64
}

type gateReg struct {
	id  uint64
	ctx context.Context
}

func newMemGate(high, low int64) *memGate {
	g := &memGate{
		high:       high,
		low:        low,
		tokens:     make(map[uint64]context.Context),
		register:   make(chan gateReg),
		unregister: make(chan uint64),
		shutdown:   make(chan struct{}),
	}
	g.cond = sync.Cond{L: &g.mu}
	go g.cancelWatcher()
	return g
}

// cancelWatcher owns the token set and spawns at most one short-lived
// goroutine per active waiter, cleaned up deterministically on unregister.
func (g *memGate) cancelWatcher() {
	for {
		select {
		case reg := <-g.register:
			g.tokens[reg.id] = reg.ctx
			go func(id uint64, ctx context.Context) {
				select {
				case <-ctx.Done():
					g.mu.Lock()
					if _, ok := g.tokens[id]; ok {
						delete(g.tokens, id)
						g.cond.Broadcast()
					}
					g.mu.Unlock()
				case <-g.shutdown:
				}
			}(reg.id, reg.ctx)
		case id := <-g.unregister:
			if _, ok := g.tokens[id]; ok {
				delete(g.tokens, id)
			}
		case <-g.shutdown:
			return
		}
	}
}

// acquire charges n bytes, blocking while the gate is above the high
// watermark or draining toward the low watermark. It returns the blocked
// wait duration.
func (g *memGate) acquire(ctx context.Context, n int64) (time.Duration, error) {
	if n > g.high {
		// A single write larger than the whole budget can never be admitted.
		return 0, ErrValueTooLarge
	}

	g.mu.Lock()
	if g.closed {
		g.mu.Unlock()
		return 0, ErrStoreClosed
	}
	shouldBlock := g.blocked || g.inUse+n > g.high
	if shouldBlock && !g.blocked {
		g.blocked = true
		g.highWatermarkHits.Add(1)
	}

	var waited time.Duration
	if shouldBlock {
		id := g.tokenSeq.Add(1)
		g.mu.Unlock()
		g.register <- gateReg{id: id, ctx: ctx}
		g.mu.Lock()
		start := time.Now()
		for (g.blocked || g.inUse+n > g.high) && !g.closed && ctx.Err() == nil {
			g.cond.Wait()
		}
		waited = time.Since(start)
		g.mu.Unlock()
		g.unregister <- id
		g.mu.Lock()
		g.blockedWaitNanos.Add(waited.Nanoseconds())

		if g.closed {
			g.mu.Unlock()
			return waited, ErrStoreClosed
		}
		if err := ctx.Err(); err != nil {
			g.mu.Unlock()
			return waited, err
		}
	}
	g.inUse += n
	g.mu.Unlock()
	return waited, nil
}

// release refunds n bytes and reopens the gate once the low watermark is
// reached.
func (g *memGate) release(n int64) {
	if n <= 0 {
		return
	}
	g.mu.Lock()
	g.inUse -= n
	if g.inUse < 0 {
		g.inUse = 0
	}
	if g.blocked && g.inUse < g.low {
		g.blocked = false
		g.cond.Broadcast()
	}
	g.mu.Unlock()
}

// close releases every blocked writer and stops the cancel watcher.
func (g *memGate) close() {
	g.mu.Lock()
	g.closed = true
	g.cond.Broadcast()
	g.mu.Unlock()
	close(g.shutdown)
}

func (g *memGate) usage() int64 {
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.inUse
}

func (g *memGate) isBlocked() bool {
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.blocked
}

package pagecache

import (
	"context"
	"errors"
	"sync/atomic"
	"time"
)

const syncPollInterval = 100 * time.Microsecond

// ErrNotPinned is returned by Update when the supplied Page has already been
// unpinned and may no longer be modified.
var ErrNotPinned = errors.New("pagecache: update on unpinned page")

// Get pins and returns the page with the given id. The first concurrent miss
// performs a single-flight load; all other callers block until that load
// completes and receive the very same *Page. The caller must call Page.Unpin
// once when done.
func (c *Cache) Get(ctx context.Context, id uint64) (*Page, error) {
	if !c.beginOp() {
		return nil, ErrClosed
	}
	defer c.endOp()

	sh := c.shardFor(id)
	sh.mu.RLock()
	p := sh.pages[id]
	if p != nil {
		atomic.AddInt32(&p.refs, 1)
		loading := p.loading.Load()
		resident := p.resident.Load()
		sh.mu.RUnlock()
		if loading {
			c.misses.Add(1)
			return c.waitReady(ctx, p)
		}
		if !resident {
			c.misses.Add(1)
			return c.materialize(ctx, p)
		}
		c.hits.Add(1)
		return p, nil
	}
	sh.mu.RUnlock()

	return c.loadPage(ctx, id, sh)
}

// materialize lazily loads an on-disk page that was registered during
// recovery but never touched. Single-flight is provided by a loading flag
// under the page lock, mirroring the miss-path placeholder protocol.
func (c *Cache) materialize(ctx context.Context, p *Page) (*Page, error) {
	p.mu.Lock()
	if p.resident.Load() {
		p.mu.Unlock()
		return p, nil
	}
	if p.loading.Load() {
		ready := p.ready
		p.mu.Unlock()
		select {
		case <-ready:
		case <-ctx.Done():
			p.Unpin()
			return nil, ctx.Err()
		case <-c.closeCh:
			p.Unpin()
			return nil, ErrClosed
		}
		if err := p.loadError(); err != nil {
			p.Unpin()
			return nil, err
		}
		return p, nil
	}
	p.loading.Store(true)
	p.ready = make(chan struct{})
	p.mu.Unlock()

	err := c.readIntoPage(p)

	p.mu.Lock()
	p.loading.Store(false)
	if err == nil {
		p.resident.Store(true)
	}
	p.mu.Unlock()
	p.storeLoadError(err)
	close(p.ready)
	if err != nil {
		p.Unpin()
		return nil, err
	}
	return p, nil
}

func (c *Cache) readIntoPage(p *Page) error {
	p.mu.Lock()
	dst := make([]byte, c.pageSize)
	p.mu.Unlock()

	ok, lsn, err := c.ds.readPage(p.id, dst)
	if err != nil {
		return err
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	if ok {
		copy(p.data, dst)
		p.lsn = lsn
	}
	return nil
}

func (c *Cache) waitReady(ctx context.Context, p *Page) (*Page, error) {
	select {
	case <-p.ready:
	case <-ctx.Done():
		p.Unpin()
		return nil, ctx.Err()
	case <-c.closeCh:
		p.Unpin()
		return nil, ErrClosed
	}
	if err := p.loadError(); err != nil {
		p.Unpin()
		return nil, err
	}
	return p, nil
}

// loadPage is the slow miss path. The placeholder is inserted under the
// shard lock before any I/O, which is what makes concurrent misses collapse
// onto one load instead of producing duplicate copies.
func (c *Cache) loadPage(ctx context.Context, id uint64, sh *shard) (*Page, error) {
	sh.mu.Lock()
	if p := sh.pages[id]; p != nil {
		atomic.AddInt32(&p.refs, 1)
		loading := p.loading.Load()
		sh.mu.Unlock()
		if loading {
			c.misses.Add(1)
			return c.waitReady(ctx, p)
		}
		c.hits.Add(1)
		return p, nil
	}

	c.evictIfNeeded(sh)
	p := &Page{
		id:    id,
		data:  make([]byte, c.pageSize),
		ready: make(chan struct{}),
		refs:  1,
	}
	p.loading.Store(true)
	p.resident.Store(true)
	sh.pages[id] = p
	sh.ring.pushBack(p)
	sh.mu.Unlock()

	c.misses.Add(1)
	c.loads.Add(1)

	err := c.fillPage(ctx, p)

	sh.mu.Lock()
	p.mu.Lock()
	p.loading.Store(false)
	p.mu.Unlock()
	if err != nil {
		sh.ring.remove(p.elem)
		delete(sh.pages, id)
	}
	sh.mu.Unlock()
	p.storeLoadError(err)
	close(p.ready)

	if err != nil {
		atomic.AddInt32(&p.refs, -1)
		return nil, err
	}
	return p, nil
}

// fillPage runs the loader without holding any shard lock. A canceled
// context or closing cache unblocks the waiter even if the loader itself is
// slow; the loader keeps writing only into the now-unreachable page buffer.
func (c *Cache) fillPage(ctx context.Context, p *Page) error {
	if c.loader == nil {
		return nil
	}
	done := make(chan error, 1)
	go func() { done <- c.loader(p.id, p.data) }()
	select {
	case err := <-done:
		return err
	case <-ctx.Done():
		return ctx.Err()
	case <-c.closeCh:
		return ErrClosed
	}
}

// Update applies mutate to the pinned page under its own lock, appends a
// framed WAL record and group-fsyncs the log before reporting success, then
// schedules the page for ordered asynchronous data-file flushing. It returns
// the LSN assigned to the update.
func (c *Cache) Update(ctx context.Context, p *Page, mutate func(data []byte) error) (uint64, error) {
	if !c.beginOp() {
		return 0, ErrClosed
	}
	defer c.endOp()
	if err := c.fatalErr(); err != nil {
		return 0, err
	}

	p.mu.Lock()
	if atomic.LoadInt32(&p.refs) <= 0 {
		p.mu.Unlock()
		return 0, ErrNotPinned
	}
	if mutate != nil {
		if err := mutate(p.data); err != nil {
			p.mu.Unlock()
			return 0, err
		}
	}
	lsn := c.nextLSN.Add(1)
	wasDirty := p.dirty.Swap(true)
	p.lsn = lsn
	if !wasDirty {
		p.dirtySeq.Store(c.dirtySeq.Add(1))
	}
	frame := encodeFrame(p.id, lsn, p.data)
	p.mu.Unlock()

	// WAL durability must precede every data-file write of this page.
	if err := c.wal.commit(ctx, frame); err != nil {
		c.markFatal(err)
		c.fq.enqueue(p)
		return lsn, err
	}
	c.framesCount.Add(1)
	c.fq.enqueue(p)
	return lsn, nil
}

// Sync blocks until every update acknowledged so far (and all earlier ones)
// is durable both in the WAL and in the data file.
func (c *Cache) Sync(ctx context.Context) error {
	if err := c.fatalErr(); err != nil {
		return err
	}
	return c.waitDurable(ctx, c.nextLSN.Load())
}

func (c *Cache) waitDurable(ctx context.Context, target uint64) error {
	if c.durableLSN.Load() >= target {
		return nil
	}
	ticker := time.NewTicker(syncPollInterval)
	defer ticker.Stop()
	for {
		if c.durableLSN.Load() >= target {
			return nil
		}
		if err := c.fatalErr(); err != nil {
			return err
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-c.closeCh:
			return ErrClosed
		case <-ticker.C:
		}
	}
}

// Checkpoint waits for all acknowledged updates to reach the data file and
// then truncates the WAL. It is safe to call concurrently with updates; the
// truncation is serialized against WAL appends inside the WAL writer.
func (c *Cache) Checkpoint(ctx context.Context) error {
	if !c.beginOp() {
		return ErrClosed
	}
	defer c.endOp()
	if err := c.waitDurable(ctx, c.nextLSN.Load()); err != nil {
		return err
	}
	if err := c.wal.checkpoint(); err != nil {
		c.markFatal(err)
		return err
	}
	c.framesCount.Store(0)
	return nil
}

// Stats returns a consistent snapshot of cache counters.
func (c *Cache) Stats() Stats {
	s := Stats{
		Hits:       c.hits.Load(),
		Misses:     c.misses.Load(),
		Loads:      c.loads.Load(),
		Evictions:  c.evictions.Load(),
		DurableLSN: c.durableLSN.Load(),
		NextLSN:    c.nextLSN.Load(),
		Queued:     c.fq.len(),
	}
	for _, sh := range c.shards {
		sh.mu.RLock()
		s.Resident += len(sh.pages)
		for _, p := range sh.pages {
			if p.dirty.Load() {
				s.Dirty++
			}
		}
		sh.mu.RUnlock()
	}
	return s
}

// Close stops background workers, drains every dirty page through the data
// file, checkpoints (truncates) the WAL, and closes all files. It is
// idempotent and returns ErrClosed on redundant calls.
func (c *Cache) Close() error {
	c.closeMu.Lock()
	if c.closed {
		c.closeMu.Unlock()
		return ErrClosed
	}
	c.closed = true
	close(c.closeCh)
	c.closeMu.Unlock()

	// Wait for every Get/Update in flight to finish pinning or enqueuing.
	c.inflight.Wait()

	close(c.stopFlusher)
	<-c.doneFlusher
	c.wal.close()

	var errs []error
	if err := c.wal.checkpoint(); err != nil {
		errs = append(errs, err)
	}
	c.framesCount.Store(0)
	if err := c.ds.close(); err != nil {
		errs = append(errs, err)
	}
	return errors.Join(errs...)
}

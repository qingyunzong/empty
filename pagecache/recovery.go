package pagecache

import (
	"os"
	"sort"
)

// Open opens (or creates) a crash-safe cache backed by files inside dir.
// The directory is created if missing. Recovery runs synchronously before
// Open returns, so the returned cache reflects exactly the last fsynced
// prefix of the WAL.
func Open(dir string, opts Options) (*Cache, error) {
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, err
	}
	pageSize := opts.PageSize
	if pageSize <= 0 {
		pageSize = defaultPageSize
	}
	shardCount := opts.ShardCount
	if shardCount <= 0 {
		shardCount = defaultShardCount
	}
	shardCount = nextPowerOfTwo(shardCount)
	capacity := opts.Capacity
	if capacity <= 0 {
		capacity = defaultCapacity
	}

	ds, _, err := openOrCreateData(dir, pageSize)
	if err != nil {
		return nil, err
	}

	diskPageLSNs, diskMaxLSN, err := ds.scanPages()
	if err != nil {
		_ = ds.f.Close()
		return nil, err
	}

	frames, _, err := readWALFrames(dir, pageSize)
	if err != nil {
		_ = ds.f.Close()
		return nil, err
	}

	c := newCache(ds, pageSize, shardCount, capacity, opts)

	// Register every on-disk page as a non-resident placeholder so that the
	// first Get after restart single-flights a lazy load from the data file.
	for id := range diskPageLSNs {
		sh := c.shardFor(id)
		sh.mu.Lock()
		if sh.pages[id] == nil {
			p := &Page{id: id, data: make([]byte, c.pageSize), ready: make(chan struct{})}
			close(p.ready)
			sh.pages[id] = p
			sh.ring.pushBack(p)
		}
		sh.mu.Unlock()
	}

	// Replay the WAL forward. Base pages stay on disk and are only loaded
	// for ids that actually receive redo, keeping recovery memory bounded.
	type redo struct {
		page *Page
		lsn  uint64
	}
	var redos []redo
	maxLSN := diskMaxLSN

	for _, fr := range frames {
		if fr.lsn > maxLSN {
			maxLSN = fr.lsn
		}
		sh := c.shardFor(fr.id)
		sh.mu.Lock()
		p := sh.pages[fr.id]
		if p == nil {
			p = c.newRecoveredPage(fr.id, sh)
		}
		p.mu.Lock()
		sh.mu.Unlock()

		base := diskPageLSNs[fr.id]
		if fr.lsn <= base {
			// Duplicate or already-applied frame: skip, log order wins.
			p.mu.Unlock()
			continue
		}
		copy(p.data, fr.data)
		p.lsn = fr.lsn
		p.resident.Store(true)
		diskPageLSNs[fr.id] = fr.lsn
		p.dirty.Store(true)
		p.dirtySeq.Store(c.dirtySeq.Add(1))
		p.mu.Unlock()
		redos = append(redos, redo{page: p, lsn: fr.lsn})
	}

	// Re-flush redone pages strictly in LSN order, then make the data file
	// durable before truncating the log: crash at any point leaves either
	// the WAL frame or a checksum-valid newer page to recover from.
	if len(redos) > 0 {
		sort.Slice(redos, func(i, j int) bool { return redos[i].lsn < redos[j].lsn })
		snaps := make([]pageSnapshot, 0, len(redos))
		for _, r := range redos {
			p := r.page
			p.mu.Lock()
			snaps = append(snaps, pageSnapshot{
				page: p,
				data: append(make([]byte, 0, pageSize), p.data...),
				lsn:  p.lsn,
			})
			p.mu.Unlock()
		}
		if err := ds.writePages(snaps); err != nil {
			_ = ds.f.Close()
			return nil, err
		}
		if err := ds.sync(); err != nil {
			_ = ds.f.Close()
			return nil, err
		}
		for _, r := range redos {
			p := r.page
			p.mu.Lock()
			p.dirty.Store(false)
			p.mu.Unlock()
		}
		c.advanceDurable(maxLSN)
	}

	// WAL contents are now redundant; truncate only after the fsync above.
	wal, err := openWAL(dir)
	if err != nil {
		_ = ds.f.Close()
		return nil, err
	}
	if len(redos) > 0 {
		if err := wal.checkpoint(); err != nil {
			wal.close()
			_ = ds.f.Close()
			return nil, err
		}
	}
	c.wal = wal
	c.nextLSN.Store(maxLSN)

	c.stopFlusher = make(chan struct{})
	c.doneFlusher = make(chan struct{})
	go c.flusher()

	return c, nil
}

func newCache(ds *dataStore, pageSize, shardCount, capacity int, opts Options) *Cache {
	perShard := capacity/shardCount + 1
	if perShard < minPerShard {
		perShard = minPerShard
	}
	shards := make([]*shard, shardCount)
	for i := range shards {
		shards[i] = &shard{
			pages: make(map[uint64]*Page, perShard),
			ring:  newPageRing(),
		}
	}
	c := &Cache{
		pageSize:       pageSize,
		shards:         shards,
		perShard:       perShard,
		loader:         opts.Loader,
		ds:             ds,
		fq:             newFlushQueue(),
		autoCheckpoint: opts.AutoCheckpoint,
		closeCh:        make(chan struct{}),
	}
	return c
}

// newRecoveredPage inserts a clean, zero-ref placeholder page for recovery.
// The caller must hold the shard lock (and keep it until it unlocks itself);
// the returned page is unlocked and left for the caller to lock.
func (c *Cache) newRecoveredPage(id uint64, sh *shard) *Page {
	c.evictIfNeeded(sh)
	p := &Page{
		id:    id,
		data:  make([]byte, c.pageSize),
		ready: make(chan struct{}),
	}
	close(p.ready)
	sh.pages[id] = p
	sh.ring.pushBack(p)
	return p
}

func nextPowerOfTwo(n int) int {
	p := 1
	for p < n {
		p <<= 1
	}
	return p
}

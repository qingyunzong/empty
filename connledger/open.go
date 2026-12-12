package connledger

import (
	"os"
	"path/filepath"
	"time"
)

// Open opens (or creates) a persistent ledger in dir. The directory is created
// if missing and locked exclusively for this process.
func Open(dir string, cfg Config) (*Ledger, error) {
	cfg, err := cfg.withDefaults()
	if err != nil {
		return nil, err
	}
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, err
	}
	lock, err := acquireLock(dir)
	if err != nil {
		return nil, err
	}
	if err := removeTempFiles(dir); err != nil {
		_ = lock.release()
		return nil, err
	}

	l := &Ledger{
		dir:      dir,
		cfg:      cfg,
		shards:   make([]*shard, cfg.Shards),
		stopFlux: make(chan struct{}),
		lockFile: lock,
	}

	for i := 0; i < cfg.Shards; i++ {
		sh := &shard{
			id:      i,
			dir:     dir,
			cfg:     cfg,
			tenants: make(map[string]*tenantState),
		}
		if err := sh.recover(); err != nil {
			_ = lock.release()
			return nil, err
		}
		l.shards[i] = sh
	}

	if cfg.Sync == SyncInterval {
		l.flushWg.Add(1)
		go l.flusher()
	}

	return l, nil
}

// flusher periodically fsyncs every dirty shard.
func (l *Ledger) flusher() {
	defer l.flushWg.Done()
	interval := time.Duration(l.cfg.SyncIntervalMS) * time.Millisecond
	ticker := time.NewTicker(interval)
	defer ticker.Stop()
	for {
		select {
		case <-l.stopFlux:
			return
		case <-ticker.C:
			for _, sh := range l.shards {
				if l.closed.Load() {
					return
				}
				_ = sh.sync()
			}
		}
	}
}

// recover rebuilds one shard from its snapshot (if any) plus all WAL segments
// in sequence order, truncating any torn tail so it can never block loading.
func (s *shard) recover() error {
	if err := s.loadSnapshot(); err != nil {
		return err
	}

	seqs, err := listSegmentSeqs(s.dir, s.id)
	if err != nil {
		return err
	}
	var maxSeq uint64
	for _, seq := range seqs {
		path := s.segmentPath(seq)
		raw, err := readSegment(path)
		if err != nil {
			return err
		}
		validBytes, err := s.replay(raw)
		if err != nil {
			return err
		}
		// A torn tail: drop the garbage so future appends stay contiguous.
		if int64(validBytes) < int64(len(raw)) {
			if err := os.Truncate(path, int64(validBytes)); err != nil {
				return err
			}
			if err := syncDir(s.dir); err != nil {
				return err
			}
		}
		if info, err := os.Stat(path); err == nil {
			s.walBytes += info.Size()
		}
		if seq > maxSeq {
			maxSeq = seq
		}
	}

	// No segments yet, or after a snapshot compaction: start a fresh segment.
	if len(seqs) == 0 {
		maxSeq = 1
		f, err := openSegment(s.segmentPath(maxSeq))
		if err != nil {
			return err
		}
		s.f, s.segSeq, s.segSize = f, maxSeq, 0
		return syncDir(s.dir)
	}

	s.segSeq = maxSeq
	f, err := openSegment(s.segmentPath(maxSeq))
	if err != nil {
		return err
	}
	s.f = f
	if info, err := f.Stat(); err == nil {
		s.segSize = info.Size()
	}
	return nil
}

// replay applies every valid frame in raw and returns the byte offset of the
// first invalid/torn frame (== len(raw) when the whole buffer was valid).
func (s *shard) replay(raw []byte) (int, error) {
	r := frameReader{data: raw}
	for {
		payload, err := r.next()
		if err != nil {
			if err == errEndOfLog {
				return r.off, nil
			}
			// errBadCRC / errTruncatedFrame / errBadMagic at a frame boundary
			// all indicate a torn or half-written tail: stop at the last good
			// frame and let the caller truncate the remainder.
			return r.off, nil
		}
		if err := s.applyPayload(payload); err != nil {
			return 0, err
		}
	}
}

// applyPayload folds one WAL record into the in-memory state. All mutations
// are idempotent at the set level, which is what makes replay safe after a
// crash at any point.
func (s *shard) applyPayload(payload []byte) error {
	op := payload[0]
	switch op {
	case opLimit:
		tenant, limit, err := decodeLimitPayload(payload)
		if err != nil {
			return err
		}
		t := s.getOrCreate(tenant)
		t.limit = limit
	default:
		opType, tenant, connID, err := decodeConnPayload(payload)
		if err != nil {
			return err
		}
		t := s.getOrCreate(tenant)
		switch opType {
		case opAcquire:
			t.conns[connID] = struct{}{}
		case opRelease, opKick:
			delete(t.conns, connID)
		}
	}
	return nil
}

func (s *shard) getOrCreate(tenant string) *tenantState {
	t := s.tenants[tenant]
	if t == nil {
		t = newTenantState()
		s.tenants[tenant] = t
	}
	return t
}

// loadSnapshot restores a shard snapshot when a valid one is present. A
// corrupted snapshot is removed (the WAL remains the source of truth) rather
// than blocking startup.
func (s *shard) loadSnapshot() error {
	path := s.snapshotPath()
	raw, err := os.ReadFile(path)
	if os.IsNotExist(err) {
		return nil
	}
	if err != nil {
		return err
	}
	snap, err := decodeSnapshot(raw)
	if err != nil || snap.shardID != s.id {
		_ = os.Remove(path)
		_ = syncDir(filepath.Dir(path))
		return nil
	}
	for _, st := range snap.tenants {
		t := newTenantState()
		t.limit = st.limit
		for _, c := range st.conns {
			t.conns[c] = struct{}{}
		}
		s.tenants[st.name] = t
	}
	return nil
}

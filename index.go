package delayidx

import (
	"errors"
	"fmt"
	"os"
	"sort"
	"sync"
	"time"
)

var errNoState = errors.New("delayidx: no persistent state")

// Delivery is one due message returned by Advance.
type Delivery struct {
	ID          string
	Due         time.Time
	DueUnixNano int64
	Payload     []byte
	Sequence    uint64
}

// Stats is a point-in-time view of the index.
type Stats struct {
	Pending      int
	Delivered    int
	WheelEntries int
	WALBytes     int64
	LSN          uint64
	Generation   uint64
}

// Index is a crash-safe delayed-message index. It is safe for concurrent use.
type Index struct {
	mu sync.Mutex

	dir       string
	cfg       Config
	tickNanos int64
	lock      *fileLock

	entries map[string]*entry
	wheel   *wheel

	wal     *wal
	gen     uint64
	nextLSN uint64
	scratch []byte

	closed    bool
	stopCh    chan struct{}
	closeOnce sync.Once
}

// Open opens or creates a persistent index rooted at dir.
func Open(dir string, opts ...Option) (*Index, error) {
	cfg := DefaultConfig()
	for _, opt := range opts {
		if opt != nil {
			opt(&cfg)
		}
	}
	cfg.normalize()

	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, err
	}
	var lock *fileLock
	var err error
	if !cfg.DisableLock {
		lock, err = acquireDirLock(dir)
		if err != nil {
			return nil, err
		}
	}
	cleanupTempFiles(dir)

	st, err := recoverStore(dir, cfg)
	if errors.Is(err, errNoState) {
		st, err = initializeStore(dir, cfg)
	}
	if err != nil {
		if lock != nil {
			lock.release()
		}
		return nil, err
	}

	if st.tickNanos > 0 {
		cfg.Tick = time.Duration(st.tickNanos)
	}
	nowTick := cfg.Now().UnixNano() / int64(cfg.Tick)
	ix := &Index{
		dir:       dir,
		cfg:       cfg,
		tickNanos: int64(cfg.Tick),
		lock:      lock,
		entries:   st.entries,
		wheel:     newWheel(nowTick),
		wal:       st.wal,
		gen:       st.gen,
		nextLSN:   st.lastLSN + 1,
		stopCh:    make(chan struct{}),
	}
	for _, e := range ix.entries {
		e.state = entryPending
		e.level = -1
		e.slot = -1
		ix.wheel.insert(e)
	}
	if cfg.Sync == SyncInterval {
		go ix.syncLoop()
	}
	return ix, nil
}

// OpenWithConfig is Open with a complete Config value.
func OpenWithConfig(dir string, cfg Config) (*Index, error) {
	return Open(dir, func(dst *Config) { *dst = cfg })
}

type recoveredState struct {
	gen       uint64
	entries   map[string]*entry
	wal       *wal
	lastLSN   uint64
	tickNanos int64
}

func initializeStore(dir string, cfg Config) (*recoveredState, error) {
	gen := uint64(1)
	if gens := listGenerations(dir); len(gens) > 0 {
		return nil, fmt.Errorf("%w: no recoverable generation", ErrCorrupt)
	}
	if _, err := writeSnapshot(dir, gen, 0, int64(cfg.Tick), nil); err != nil {
		return nil, err
	}
	w, err := createWAL(walPath(dir, gen), gen, 1, cfg.WALInitialSize, cfg.WALMaxSize, cfg.MaxRecordSize)
	if err != nil {
		os.Remove(snapshotPath(dir, gen))
		return nil, err
	}
	if err := writeManifest(dir, manifest{gen: gen, snapshotLSN: 0, walBase: 1}); err != nil {
		w.close()
		os.Remove(walPath(dir, gen))
		os.Remove(snapshotPath(dir, gen))
		return nil, err
	}
	return &recoveredState{
		gen:       gen,
		entries:   make(map[string]*entry),
		wal:       w,
		lastLSN:   0,
		tickNanos: int64(cfg.Tick),
	}, nil
}

func recoverStore(dir string, cfg Config) (*recoveredState, error) {
	m, mErr := readManifest(dir)
	if mErr == nil {
		if st, err := loadCandidate(dir, m.gen, cfg); err == nil {
			return st, nil
		}
	}

	gens := listGenerations(dir)
	if len(gens) == 0 {
		return nil, errNoState
	}
	var best *recoveredState
	for _, g := range gens {
		st, err := loadCandidate(dir, g, cfg)
		if err != nil {
			continue
		}
		if best == nil || st.lastLSN > best.lastLSN ||
			(st.lastLSN == best.lastLSN && st.gen > best.gen) {
			if best != nil {
				best.wal.close()
			}
			best = st
		} else {
			st.wal.close()
		}
	}
	if best == nil {
		return nil, fmt.Errorf("%w: no recoverable generation", ErrCorrupt)
	}
	return best, nil
}

func loadCandidate(dir string, gen uint64, cfg Config) (*recoveredState, error) {
	entries, snapLSN, tickNanos, err := loadSnapshot(snapshotPath(dir, gen), gen)
	if err != nil {
		return nil, err
	}
	apply := func(r recordPrefix, body []byte) error {
		switch r.op {
		case opSchedule:
			keyLen := int(r.keyLen)
			if keyLen <= 0 || keyLen > len(body) {
				return ErrCorrupt
			}
			id := string(body[:keyLen])
			var payload []byte
			if len(body) > keyLen {
				payload = append([]byte(nil), body[keyLen:]...)
			}
			if old := entries[id]; old != nil {
				delete(entries, id)
			}
			tick := tickNanos
			if tick <= 0 {
				tick = int64(cfg.Tick)
			}
			entries[id] = &entry{
				id: id, due: floorTick(r.due, tick), dueNanos: r.due,
				rev: r.lsn, payload: payload,
				state: entryPending, level: -1, slot: -1,
			}
		case opCancel:
			keyLen := int(r.keyLen)
			if keyLen <= 0 || keyLen != len(body) {
				return ErrCorrupt
			}
			id := string(body[:keyLen])
			if e := entries[id]; e != nil && e.rev == uint64(r.due) {
				delete(entries, id)
			}
		case opAckBatch:
			items, ok := recordAckItems(body)
			if !ok {
				return ErrCorrupt
			}
			for _, it := range items {
				if e := entries[it.id]; e != nil && e.rev == it.rev {
					delete(entries, it.id)
				}
			}
		}
		return nil
	}
	w, lastLSN, err := openWAL(
		walPath(dir, gen), gen, snapLSN+1,
		cfg.WALInitialSize, cfg.WALMaxSize, maxScanRecord, apply,
	)
	if err != nil {
		return nil, err
	}
	return &recoveredState{
		gen: gen, entries: entries, wal: w, lastLSN: lastLSN, tickNanos: tickNanos,
	}, nil
}

// Schedule inserts id with an absolute deadline. An id may only have one live
// message; scheduling an id that is pending or delivered-but-unacked returns
// ErrDuplicate. Ids become reusable after Cancel or Ack.
func (ix *Index) Schedule(id string, due time.Time, payload []byte) error {
	return ix.ScheduleUnixNano(id, due.UnixNano(), payload)
}

// ScheduleAfter inserts a message delayed by d from the configured clock.
func (ix *Index) ScheduleAfter(id string, d time.Duration, payload []byte) error {
	return ix.ScheduleUnixNano(id, ix.cfg.Now().Add(d).UnixNano(), payload)
}

// ScheduleUnixNano inserts a message with an absolute Unix-nanosecond deadline.
func (ix *Index) ScheduleUnixNano(id string, due int64, payload []byte) error {
	if id == "" {
		return ErrEmptyID
	}
	if len(id) > 0xffff {
		return ErrPayloadTooLarge
	}
	maxPayload := ix.cfg.MaxRecordSize - recordHeaderSize - len(id)
	if len(payload) > maxPayload {
		return ErrPayloadTooLarge
	}

	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.closed {
		return ErrClosed
	}
	if _, exists := ix.entries[id]; exists {
		return ErrDuplicate
	}
	dueTick := floorTick(due, ix.tickNanos)
	if dueTick > ix.wheel.cur && dueTick-ix.wheel.cur >= wheelSpan {
		return ErrTooFar
	}
	lsn := ix.nextLSN
	ix.scratch = encodeScheduleRecord(ix.scratch, lsn, dueTick, id, payload)
	if err := ix.appendLocked(ix.scratch); err != nil {
		return err
	}
	ix.nextLSN++
	var syncErr error
	if ix.cfg.Sync == SyncAlways {
		syncErr = ix.wal.sync()
	}
	e := &entry{
		id: id, due: dueTick, dueNanos: due, rev: lsn, state: entryPending,
		level: -1, slot: -1,
	}
	if len(payload) > 0 {
		e.payload = append([]byte(nil), payload...)
	}
	ix.entries[id] = e
	ix.wheel.insert(e)
	return syncErr
}

func floorTick(due, tick int64) int64 {
	if due >= 0 {
		return due / tick
	}
	return -((-due + tick - 1) / tick)
}

// Cancel removes a pending message. It returns false if the id is unknown or
// has already been returned by Advance. Cancellation is durable before the
// call returns.
func (ix *Index) Cancel(id string) (bool, error) {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.closed {
		return false, ErrClosed
	}
	e := ix.entries[id]
	if e == nil || e.state != entryPending {
		return false, nil
	}
	lsn := ix.nextLSN
	ix.scratch = encodeCancelRecord(ix.scratch, lsn, e.rev, id)
	if err := ix.appendLocked(ix.scratch); err != nil {
		return false, err
	}
	ix.nextLSN++
	var syncErr error
	if ix.cfg.Sync == SyncAlways {
		syncErr = ix.wal.sync()
	}
	ix.wheel.remove(e)
	delete(ix.entries, id)
	return true, syncErr
}

// Advance returns every message whose deadline is at or before now. Returned
// messages are not automatically acknowledged; call Ack after processing.
// A message is returned at most once per process between Schedule and Ack.
func (ix *Index) Advance(now time.Time) ([]Delivery, error) {
	return ix.AdvanceUnixNano(now.UnixNano())
}

// AdvanceUnixNano is Advance with an absolute Unix-nanosecond clock.
func (ix *Index) AdvanceUnixNano(now int64) ([]Delivery, error) {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.closed {
		return nil, ErrClosed
	}
	target := now / ix.tickNanos
	var due []*entry
	ix.wheel.advance(target, ix.cfg.RebuildThreshold, &due)
	if len(due) == 0 {
		return nil, nil
	}
	out := make([]Delivery, 0, len(due))
	for _, e := range due {
		if e.state != entryPending {
			continue
		}
		if e.dueNanos > now {
			// The wheel slot was reached, but the exact deadline has not.
			// Keep the entry in the current slot for the next Advance.
			ix.wheel.insert(e)
			continue
		}
		e.state = entryDelivered
		out = append(out, Delivery{
			ID:          e.id,
			Due:         time.Unix(0, e.dueNanos),
			DueUnixNano: e.dueNanos,
			Payload:     append([]byte(nil), e.payload...),
			Sequence:    e.rev,
		})
	}
	sort.Slice(out, func(i, j int) bool {
		if out[i].DueUnixNano != out[j].DueUnixNano {
			return out[i].DueUnixNano < out[j].DueUnixNano
		}
		return out[i].Sequence < out[j].Sequence
	})
	return out, nil
}

// AdvanceUnixMilli is Advance with an absolute Unix-millisecond clock.
func (ix *Index) AdvanceUnixMilli(now int64) ([]Delivery, error) {
	return ix.AdvanceUnixNano(now * int64(time.Millisecond))
}

// Ack acknowledges message ids. Acknowledging an unknown, cancelled or
// already-acked id is a no-op. The batch is committed as one WAL record.
func (ix *Index) Ack(ids ...string) (int, error) {
	if len(ids) == 0 {
		return 0, nil
	}
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.closed {
		return 0, ErrClosed
	}
	seen := make(map[string]uint64, len(ids))
	for _, id := range ids {
		if e := ix.entries[id]; e != nil {
			seen[id] = e.rev
		}
	}
	if len(seen) == 0 {
		return 0, nil
	}
	items := make([]ackItem, 0, len(seen))
	for id, rev := range seen {
		items = append(items, ackItem{rev: rev, id: id})
	}
	return ix.ackItemsLocked(items)
}

// AckDelivery acknowledges one delivery, verifying that the id has not been
// reused by a newer Schedule.
func (ix *Index) AckDelivery(d Delivery) (bool, error) {
	n, err := ix.AckDeliveries([]Delivery{d})
	return n == 1, err
}

// AckDeliveries acknowledges a batch of deliveries. Sequence numbers are
// checked, so an old delivery cannot acknowledge a newer message that reuses
// the same id. The whole batch is committed as one WAL record.
func (ix *Index) AckDeliveries(ds []Delivery) (int, error) {
	if len(ds) == 0 {
		return 0, nil
	}
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.closed {
		return 0, ErrClosed
	}
	seen := make(map[string]uint64, len(ds))
	for _, d := range ds {
		if e := ix.entries[d.ID]; e != nil && e.rev == d.Sequence {
			seen[d.ID] = e.rev
		}
	}
	if len(seen) == 0 {
		return 0, nil
	}
	items := make([]ackItem, 0, len(seen))
	for id, rev := range seen {
		items = append(items, ackItem{rev: rev, id: id})
	}
	return ix.ackItemsLocked(items)
}

func (ix *Index) ackItemsLocked(items []ackItem) (int, error) {
	sort.Slice(items, func(i, j int) bool { return items[i].id < items[j].id })
	payloadLen := 4
	for _, it := range items {
		payloadLen += 10 + len(it.id)
	}
	if recordHeaderSize+payloadLen > ix.cfg.MaxRecordSize {
		return 0, ErrRecordTooLarge
	}
	lsn := ix.nextLSN
	ix.scratch = encodeAckRecord(ix.scratch, lsn, items)
	if err := ix.appendLocked(ix.scratch); err != nil {
		return 0, err
	}
	ix.nextLSN++
	var syncErr error
	if ix.cfg.Sync == SyncAlways {
		syncErr = ix.wal.sync()
	}
	for _, it := range items {
		if e := ix.entries[it.id]; e != nil && e.rev == it.rev {
			if e.state == entryPending {
				ix.wheel.remove(e)
			}
			delete(ix.entries, it.id)
		}
	}
	return len(items), syncErr
}

func (ix *Index) appendLocked(rec []byte) error {
	n := len(rec)
	if n > ix.cfg.MaxRecordSize {
		return ErrRecordTooLarge
	}
	if !ix.wal.fits(n) {
		if err := ix.ensureSpaceLocked(n); err != nil {
			return err
		}
	}
	return ix.wal.appendRecord(rec)
}

func (ix *Index) ensureSpaceLocked(n int) error {
	next := int64(len(ix.wal.data)) * 2
	need := int64(ix.wal.end + n)
	if next < need {
		next = need
	}
	if next <= ix.wal.maxSize {
		if err := ix.wal.grow(next); err == nil && ix.wal.fits(n) {
			return nil
		}
	}
	if err := ix.compactLocked(); err != nil {
		return err
	}
	if ix.wal.fits(n) {
		return nil
	}
	need = int64(ix.wal.end + n)
	if need > ix.wal.maxSize {
		return ErrWALFull
	}
	return ix.wal.grow(need)
}

// Compact writes a fresh snapshot and starts a new WAL generation. It is
// called automatically when the log fills.
func (ix *Index) Compact() error {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.closed {
		return ErrClosed
	}
	return ix.compactLocked()
}

func (ix *Index) compactLocked() error {
	lastLSN := ix.nextLSN - 1
	if err := ix.wal.sync(); err != nil {
		return err
	}
	entries := make([]snapEntry, 0, len(ix.entries))
	for _, e := range ix.entries {
		entries = append(entries, snapEntry{
			rev: e.rev, due: e.dueNanos, id: e.id, payload: e.payload,
		})
	}
	newGen := ix.gen + 1
	if _, err := writeSnapshot(ix.dir, newGen, lastLSN, ix.tickNanos, entries); err != nil {
		return err
	}
	newWAL, err := createWAL(
		walPath(ix.dir, newGen), newGen, lastLSN+1,
		ix.cfg.WALInitialSize, ix.cfg.WALMaxSize, ix.cfg.MaxRecordSize,
	)
	if err != nil {
		os.Remove(snapshotPath(ix.dir, newGen))
		return err
	}
	if err := writeManifest(ix.dir, manifest{
		gen: newGen, snapshotLSN: lastLSN, walBase: lastLSN + 1,
	}); err != nil {
		newWAL.close()
		os.Remove(walPath(ix.dir, newGen))
		os.Remove(snapshotPath(ix.dir, newGen))
		return err
	}
	old := ix.wal
	ix.wal = newWAL
	ix.gen = newGen
	old.close()
	cleanupGenerations(ix.dir, newGen)
	return nil
}

// Sync forces the WAL through msync. It is only necessary when the configured
// SyncMode does not already flush often enough.
func (ix *Index) Sync() error {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.closed {
		return ErrClosed
	}
	return ix.wal.sync()
}

// Pending reports the number of messages that are scheduled and not yet
// acknowledged. Delivered-but-unacked messages are included.
func (ix *Index) Pending() int {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	return len(ix.entries)
}

// Len is an alias for Pending.
func (ix *Index) Len() int { return ix.Pending() }

// Stats returns a point-in-time snapshot of index counters.
func (ix *Index) Stats() Stats {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	delivered := 0
	for _, e := range ix.entries {
		if e.state == entryDelivered {
			delivered++
		}
	}
	var walBytes int64
	if ix.wal != nil {
		walBytes = int64(ix.wal.end)
	}
	return Stats{
		Pending:      len(ix.entries),
		Delivered:    delivered,
		WheelEntries: ix.wheel.length,
		WALBytes:     walBytes,
		LSN:          ix.nextLSN - 1,
		Generation:   ix.gen,
	}
}

// Close flushes, closes files, and releases the directory lock. It is
// idempotent. It does not cancel unacknowledged messages.
func (ix *Index) Close() error {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.closed {
		return nil
	}
	ix.closed = true
	ix.closeOnce.Do(func() { close(ix.stopCh) })
	var first error
	if ix.wal != nil {
		if err := ix.wal.sync(); err != nil {
			first = err
		}
		if err := ix.wal.close(); err != nil && first == nil {
			first = err
		}
		ix.wal = nil
	}
	if ix.lock != nil {
		if err := ix.lock.release(); err != nil && first == nil {
			first = err
		}
		ix.lock = nil
	}
	return first
}

func (ix *Index) syncLoop() {
	ticker := time.NewTicker(ix.cfg.SyncInterval)
	defer ticker.Stop()
	for {
		select {
		case <-ix.stopCh:
			return
		case <-ticker.C:
			_ = ix.Sync()
		}
	}
}

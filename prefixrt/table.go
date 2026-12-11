package prefixrt

import (
	"context"
	"net/netip"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"time"
)

// view is an immutable routing snapshot. Readers load the atomic pointer once
// and traverse without taking any lock, so concurrent readers never race with
// a writer: writers publish a brand-new view instead of mutating this one.
type view struct {
	rootV4     *node
	rootV6     *node
	countV4    int
	countV6    int
	generation uint64
}

// Table is a durable, concurrency-safe prefix routing table.
type Table struct {
	mu  sync.Mutex
	cur atomic.Pointer[view]
	wl  *wal
	now func() time.Time

	closed        atomic.Bool
	sweepInterval time.Duration
	syncInterval  time.Duration
	stopSweep     context.CancelFunc
	sweepDone     chan struct{}
	stopFlusher   context.CancelFunc
	flusherDone   chan struct{}
}

// Option customizes a Table at construction.
type Option func(*Table)

// WithSyncMode selects the WAL durability mode (default SyncAlways).
func WithSyncMode(mode SyncMode) Option {
	return func(t *Table) { t.wl.mode = mode }
}

// WithSyncInterval sets the group-commit flush period for SyncInterval. The
// default is 5ms.
func WithSyncInterval(d time.Duration) Option {
	return func(t *Table) { t.syncInterval = d }
}

// WithSweeper enables a background goroutine that periodically purges expired
// routes and persists the change. Disabled by default; expiry is also enforced
// lazily at lookup time regardless.
func WithSweeper(interval time.Duration) Option {
	return func(t *Table) { t.sweepInterval = interval }
}

// WithClock overrides the time source, mainly for deterministic tests.
func WithClock(now func() time.Time) Option {
	return func(t *Table) { t.now = now }
}

// Open recovers a table from dir, creating it if necessary.
func Open(dir string, opts ...Option) (*Table, error) {
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, err
	}
	t := &Table{now: time.Now, syncInterval: 5 * time.Millisecond}
	wl, err := openWAL(dir, SyncAlways)
	if err != nil {
		return nil, err
	}
	t.wl = wl
	for _, opt := range opts {
		opt(t)
	}

	if err := t.recover(dir); err != nil {
		wl.close()
		return nil, err
	}

	if t.wl.mode == SyncInterval {
		ctx, cancel := context.WithCancel(context.Background())
		t.stopFlusher = cancel
		t.flusherDone = make(chan struct{})
		go t.flushLoop(ctx, t.flusherDone)
	}
	if t.sweepInterval > 0 {
		ctx, cancel := context.WithCancel(context.Background())
		t.stopSweep = cancel
		t.sweepDone = make(chan struct{})
		go t.sweepLoop(ctx, t.sweepDone)
	}
	return t, nil
}

func (t *Table) recover(dir string) error {
	snap, err := readSnapshot(dir)
	if err != nil {
		return err
	}
	v := &view{}
	if snap != nil {
		v.generation = snap.generation
		for _, r := range snap.routes {
			t.applyOne(v, r)
		}
	}

	entries, validBytes, err := readWAL(filepath.Join(dir, walName))
	if err != nil {
		return err
	}
	if err := repairWAL(filepath.Join(dir, walName), validBytes); err != nil {
		return err
	}

	snapGen := v.generation
	for _, e := range entries {
		switch e.recType {
		case recMarker:
			if len(e.payload) < 8 {
				return errCorrupt
			}
			gen := beU64(e.payload)
			if gen >= snapGen {
				v = &view{generation: gen}
			}
		case recUpsert:
			r, rest, derr := decodeRoute(e.payload)
			if derr != nil || len(rest) != 0 {
				return errCorrupt
			}
			t.applyOne(v, r)
		case recBatch:
			ops, derr := decodeBatch(e.payload)
			if derr != nil {
				return errCorrupt
			}
			for i := range ops {
				if err := t.applyOp(v, &ops[i]); err != nil {
					return err
				}
			}
		default:
			return errCorrupt
		}
	}
	t.cur.Store(v)
	return nil
}

func beU64(b []byte) uint64 {
	return uint64(b[0])<<56 | uint64(b[1])<<48 | uint64(b[2])<<40 |
		uint64(b[3])<<32 | uint64(b[4])<<24 | uint64(b[5])<<16 |
		uint64(b[6])<<8 | uint64(b[7])
}

func (t *Table) familyRoot(v *view, f Family) **node {
	if f == V4 {
		return &v.rootV4
	}
	return &v.rootV6
}

func (t *Table) familyCount(v *view, f Family) *int {
	if f == V4 {
		return &v.countV4
	}
	return &v.countV6
}

// applyOne inserts a decoded route, replacing any existing prefix entry.
func (t *Table) applyOne(v *view, r *Route) {
	f := r.Prefix.family
	root := t.familyRoot(v, f)
	existed := exactGet(*root, r.Prefix.addr, r.Prefix.bits, 0) != nil
	*root = insert(*root, r.Prefix.addr, r.Prefix.bits, r, 0)
	if !existed {
		*t.familyCount(v, f)++
	}
}

func (t *Table) applyOp(v *view, op *Op) error {
	switch op.Kind {
	case OpUpsert:
		r := op.Route.withExpiry(t.now())
		t.applyOne(v, r)
	case OpDelete:
		f := op.Route.Prefix.family
		if f != V4 && f != V6 {
			return errCorrupt
		}
		root := t.familyRoot(v, f)
		if exactGet(*root, op.Route.Prefix.addr, op.Route.Prefix.bits, 0) != nil {
			*root = remove(*root, op.Route.Prefix.addr, op.Route.Prefix.bits, 0)
			*t.familyCount(v, f)--
		}
	case OpSwitchHop:
		v.rootV4, _ = switchNextHop(v.rootV4, op.OldHop, op.NewHop)
		v.rootV6, _ = switchNextHop(v.rootV6, op.OldHop, op.NewHop)
	default:
		return errCorrupt
	}
	return nil
}

// Upsert inserts or replaces one route and waits for it to be durable
// according to the configured SyncMode.
func (t *Table) Upsert(r Route) error {
	return t.Batch([]Op{Upsert(r)})
}

// Delete removes a prefix route if present.
func (t *Table) Delete(p Prefix) error {
	return t.Batch([]Op{Delete(p)})
}

// SwitchNextHop atomically re-homes every route using oldHop onto newHop.
func (t *Table) SwitchNextHop(oldHop, newHop string) (int, error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.closed.Load() {
		return 0, ErrClosed
	}
	payload, err := encodeBatch([]Op{SwitchNextHop(oldHop, newHop)})
	if err != nil {
		return 0, err
	}
	if err := t.wl.append(recBatch, payload); err != nil {
		return 0, err
	}
	v := t.cloneView()
	var c4, c6 int
	v.rootV4, c4 = switchNextHop(v.rootV4, oldHop, newHop)
	v.rootV6, c6 = switchNextHop(v.rootV6, oldHop, newHop)
	t.cur.Store(v)
	return c4 + c6, nil
}

// Batch applies ops as a single atomic mutation. Readers and crash recovery
// observe either the complete batch or none of it, never a partial result.
func (t *Table) Batch(ops []Op) error {
	if len(ops) == 0 {
		return nil
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.closed.Load() {
		return ErrClosed
	}
	payload, err := encodeBatch(ops)
	if err != nil {
		return err
	}
	if err := t.wl.append(recBatch, payload); err != nil {
		return err
	}
	v := t.cloneView()
	for i := range ops {
		if err := t.applyOp(v, &ops[i]); err != nil {
			return err
		}
	}
	t.cur.Store(v)
	return nil
}

func (t *Table) cloneView() *view {
	old := t.cur.Load()
	nv := *old
	nv.generation = old.generation + 1
	return &nv
}

func normalizeIP(ip netip.Addr) (Addr, Family, bool) {
	var a Addr
	if !ip.IsValid() {
		return a, 0, false
	}
	if ip.Is4In6() {
		ip = ip.Unmap()
	}
	raw := ip.As16()
	if ip.Is4() {
		copy(a[:4], raw[12:16])
		return a, V4, true
	}
	copy(a[:], raw[:])
	return a, V6, true
}

// Lookup performs longest-prefix matching for an IP string.
func (t *Table) Lookup(ip string) (*Route, bool) {
	a, f, valid := parseAddr(ip)
	if !valid {
		return nil, false
	}
	var out Route
	if !t.lookupInto(a, f, &out) {
		return nil, false
	}
	return &out, true
}

// LookupTo performs longest-prefix matching for an IP string and writes the
// matched route into dst without allocating. It reports whether a match exists.
// This is the allocation-free hot-path entry point for high-rate forwarding.
func (t *Table) LookupTo(ip string, dst *Route) bool {
	a, f, valid := parseAddr(ip)
	if !valid {
		return false
	}
	return t.lookupInto(a, f, dst)
}

// LookupAddrTo is the netip.Addr variant of LookupTo.
func (t *Table) LookupAddrTo(ip netip.Addr, dst *Route) bool {
	a, f, valid := normalizeIP(ip)
	if !valid {
		return false
	}
	return t.lookupInto(a, f, dst)
}

func (t *Table) lookupInto(a Addr, f Family, dst *Route) bool {
	v := t.cur.Load()
	root := v.rootV6
	if f == V4 {
		root = v.rootV4
	}
	r := longestPrefix(root, a, t.now().UnixNano())
	if r == nil {
		return false
	}
	*dst = *r
	return true
}

// LookupAddr performs longest-prefix matching for a parsed address.
func (t *Table) LookupAddr(ip netip.Addr) (*Route, bool) {
	a, f, valid := normalizeIP(ip)
	if !valid {
		return nil, false
	}
	var out Route
	if !t.lookupInto(a, f, &out) {
		return nil, false
	}
	return &out, true
}

// Get returns the route for an exact prefix, without longer/shorter matching.
func (t *Table) Get(p Prefix) (*Route, bool) {
	v := t.cur.Load()
	root := v.rootV6
	if p.family == V4 {
		root = v.rootV4
	}
	r := exactGet(root, p.addr, p.bits, 0)
	if r == nil || !alive(r, t.now()) {
		return nil, false
	}
	cp := *r
	return &cp, true
}

// Count returns the number of routes in each family (v4, v6).
func (t *Table) Count() (int, int) {
	v := t.cur.Load()
	return v.countV4, v.countV6
}

// Snapshot atomically persists a point-in-time index and rotates the WAL. After
// it returns successfully, the snapshot alone is sufficient for recovery.
func (t *Table) Snapshot() error {
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.closed.Load() {
		return ErrClosed
	}
	v := t.cur.Load()
	routes := make([]*Route, 0, v.countV4+v.countV6)
	walk(v.rootV4, func(r *Route) { c := *r; routes = append(routes, &c) })
	walk(v.rootV6, func(r *Route) { c := *r; routes = append(routes, &c) })

	gen := v.generation
	if err := writeSnapshot(t.wl.dir, gen, routes); err != nil {
		return err
	}
	var marker [8]byte
	putU64(marker[:], gen)
	if err := t.wl.append(recMarker, marker[:]); err != nil {
		return err
	}
	return t.wl.rotate()
}

// Flush forces buffered WAL records to stable storage.
func (t *Table) Flush() error { return t.wl.Flush() }

// Close stops background work and flushes the WAL. It is safe to call once.
func (t *Table) Close() error {
	if !t.closed.CompareAndSwap(false, true) {
		return ErrClosed
	}
	if t.stopFlusher != nil {
		t.stopFlusher()
		<-t.flusherDone
	}
	if t.stopSweep != nil {
		t.stopSweep()
		<-t.sweepDone
	}
	return t.wl.close()
}

func (t *Table) flushLoop(ctx context.Context, done chan struct{}) {
	defer close(done)
	ticker := time.NewTicker(t.syncInterval)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			_ = t.wl.Flush()
			return
		case <-ticker.C:
			_ = t.wl.Flush()
		}
	}
}

func (t *Table) sweepLoop(ctx context.Context, done chan struct{}) {
	defer close(done)
	ticker := time.NewTicker(t.sweepInterval)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			_ = t.sweepExpired()
		}
	}
}

// sweepExpired atomically removes every route whose TTL has elapsed. The
// deletion is recorded as one WAL batch so crash recovery cannot see a partial
// purge.
func (t *Table) sweepExpired() error {
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.closed.Load() {
		return ErrClosed
	}
	v := t.cur.Load()
	now := t.now().UnixNano()
	var ops []Op
	collect := func(r *Route) {
		if r.ExpiresAt != 0 && r.ExpiresAt <= now {
			ops = append(ops, Delete(r.Prefix))
		}
	}
	walk(v.rootV4, collect)
	walk(v.rootV6, collect)
	if len(ops) == 0 {
		return nil
	}
	payload, err := encodeBatch(ops)
	if err != nil {
		return err
	}
	if err := t.wl.append(recBatch, payload); err != nil {
		return err
	}
	nv := t.cloneView()
	for i := range ops {
		if err := t.applyOp(nv, &ops[i]); err != nil {
			return err
		}
	}
	t.cur.Store(nv)
	return nil
}

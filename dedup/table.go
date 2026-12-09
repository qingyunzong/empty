// Package dedup provides a persistent sliding-window deduplication index.
//
// SlidingTable answers the hot question "has this upstream request ID already
// been committed?" in O(1) time. The index itself is a map plus an
// admission-order queue; its durable memory is reconstructed from the commit
// WAL and an atomic snapshot (see SaveSnapshot/LoadSnapshot). A process
// restart therefore restores the recent-request window without scanning the
// whole WAL on the serving path.
package dedup

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"sync"
	"time"
)

const (
	snapshotMagic   = "DDSNAP01" // exactly 8 bytes
	snapshotVersion = uint16(1)

	// compactHeadThreshold triggers queue compaction once the consumed prefix
	// grows large relative to the queue.
	compactHeadThreshold = 4096
)

// ErrSnapshotCorrupt indicates that a snapshot file failed magic/version/CRC
// validation. Callers may fall back to a full WAL replay.
var ErrSnapshotCorrupt = errors.New("dedup: snapshot is corrupt")

var crcTable = crc32.MakeTable(crc32.Castagnoli)

// Entry is one admitted request inside the sliding window.
type Entry struct {
	// ID is the upstream request identifier.
	ID string
	// Seq is the WAL sequence number assigned to the commit record.
	Seq uint64
	// Offset is the start offset of the record frame in the WAL.
	Offset int64
	// EndOffset is the offset immediately after the record frame.
	EndOffset int64
	// At is the admission time (used by the optional TTL window).
	At time.Time
	// Receipt is the opaque, caller-facing commit receipt, persisted in the
	// snapshot so retries after restart return the original outcome.
	Receipt []byte
}

// Snapshot is a point-in-time copy of the window and the WAL offset covered
// by it.
type Snapshot struct {
	LastSeq   uint64
	EndOffset int64
	CreatedAt time.Time
	Entries   []Entry
}

// Options configures a SlidingTable.
type Options struct {
	// MaxEntries is the sliding window capacity in committed records. Zero
	// means no count-based eviction (bounded only by TTL or memory).
	MaxEntries int
	// TTL evicts entries whose admission age exceeds TTL. Zero disables
	// time-based eviction. Both bounds may be combined.
	TTL time.Duration
	// Now injects the clock (mainly for tests). Defaults to time.Now.
	Now func() time.Time
}

// SlidingTable is a concurrency-safe sliding-window dedup index.
//
// All critical sections are tiny map/queue operations; the table never
// performs disk I/O while holding its lock.
type SlidingTable struct {
	mu  sync.RWMutex
	max int
	ttl time.Duration
	now func() time.Time

	items map[string]Entry

	// queue is admission order. queue[head:] is the live FIFO tail; IDs
	// deleted out of band (TTL lookup expiry) may remain as stale slots and
	// are skipped lazily or removed by compaction.
	queue []string
	head  int

	lastSeq uint64
	walEnd  int64
}

// New creates an empty SlidingTable.
func New(opts Options) *SlidingTable {
	now := opts.Now
	if now == nil {
		now = time.Now
	}
	max := opts.MaxEntries
	if max < 0 {
		max = 0
	}
	capHint := max
	if capHint == 0 {
		capHint = 1024
	}
	return &SlidingTable{
		max:   max,
		ttl:   opts.TTL,
		now:   now,
		items: make(map[string]Entry, capHint),
		queue: make([]string, 0, capHint),
	}
}

// Lookup reports whether id is present in the current window. A TTL-expired
// entry is treated as absent and reclaimed lazily.
func (t *SlidingTable) Lookup(id string) (Entry, bool) {
	t.mu.RLock()
	e, ok := t.items[id]
	expired := ok && t.ttl > 0 && t.now().Sub(e.At) > t.ttl
	t.mu.RUnlock()
	if !ok || !expired {
		return e, ok
	}

	t.mu.Lock()
	defer t.mu.Unlock()
	if cur, ok := t.items[id]; ok && (t.ttl == 0 || t.now().Sub(cur.At) <= t.ttl) {
		return cur, true
	}
	delete(t.items, id)
	t.compactQueueLocked()
	return Entry{}, false
}

// Admit inserts a committed entry. Duplicate admissions are ignored (the
// first record wins). It returns entries evicted by the sliding bounds.
func (t *SlidingTable) Admit(e Entry) []Entry {
	t.mu.Lock()
	defer t.mu.Unlock()
	return t.admitLocked(e)
}

// Purge removes all TTL-expired entries and returns them.
func (t *SlidingTable) Purge() []Entry {
	t.mu.Lock()
	defer t.mu.Unlock()
	return t.purgeExpiredLocked()
}

// Len returns the number of entries currently in the window.
func (t *SlidingTable) Len() int {
	t.mu.RLock()
	defer t.mu.RUnlock()
	return len(t.items)
}

// LastSeq returns the highest admitted WAL sequence.
func (t *SlidingTable) LastSeq() uint64 {
	t.mu.RLock()
	defer t.mu.RUnlock()
	return t.lastSeq
}

// WALEnd returns the WAL offset covered by the newest admitted frame.
func (t *SlidingTable) WALEnd() int64 {
	t.mu.RLock()
	defer t.mu.RUnlock()
	return t.walEnd
}

// IDs returns the window IDs in admission order.
func (t *SlidingTable) IDs() []string {
	t.mu.RLock()
	defer t.mu.RUnlock()
	ids := make([]string, 0, len(t.items))
	for _, id := range t.queue[t.head:] {
		if _, ok := t.items[id]; ok {
			ids = append(ids, id)
		}
	}
	return ids
}

// Snapshot copies the current window into a serializable Snapshot.
func (t *SlidingTable) Snapshot() *Snapshot {
	t.mu.RLock()
	defer t.mu.RUnlock()
	snap := &Snapshot{
		LastSeq:   t.lastSeq,
		EndOffset: t.walEnd,
		CreatedAt: t.now(),
		Entries:   make([]Entry, 0, len(t.items)),
	}
	for _, id := range t.queue[t.head:] {
		e, ok := t.items[id]
		if !ok {
			continue
		}
		cp := e
		if len(e.Receipt) > 0 {
			cp.Receipt = append([]byte(nil), e.Receipt...)
		}
		snap.Entries = append(snap.Entries, cp)
	}
	return snap
}

// Restore replaces the table contents with snap. The configured window bounds
// are still enforced, so an older snapshot taken with a larger window is
// trimmed to the current capacity.
func (t *SlidingTable) Restore(snap *Snapshot) {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.items = make(map[string]Entry, len(snap.Entries))
	t.queue = make([]string, 0, len(snap.Entries))
	t.head = 0
	t.lastSeq = snap.LastSeq
	t.walEnd = snap.EndOffset
	for _, e := range snap.Entries {
		t.admitLocked(e)
	}
	if snap.LastSeq > t.lastSeq {
		t.lastSeq = snap.LastSeq
	}
	if snap.EndOffset > t.walEnd {
		t.walEnd = snap.EndOffset
	}
}

// admitLocked is the lock-held insertion used by Admit and Restore.
func (t *SlidingTable) admitLocked(e Entry) []Entry {
	if _, exists := t.items[e.ID]; exists {
		return nil
	}
	if e.At.IsZero() {
		e.At = t.now()
	}
	if e.Seq > t.lastSeq {
		t.lastSeq = e.Seq
	}
	if e.EndOffset > t.walEnd {
		t.walEnd = e.EndOffset
	}

	t.queue = append(t.queue, e.ID)
	t.items[e.ID] = e

	var evicted []Entry
	if t.max > 0 {
		for len(t.queue)-t.head > t.max {
			oldID := t.queue[t.head]
			t.head++
			if old, ok := t.items[oldID]; ok {
				delete(t.items, oldID)
				evicted = append(evicted, old)
			}
		}
	}
	if t.head >= compactHeadThreshold && t.head*2 >= len(t.queue) {
		t.compactQueueLocked()
	}
	if t.ttl > 0 {
		evicted = append(evicted, t.purgeExpiredLocked()...)
	}
	return evicted
}

// purgeExpiredLocked advances the FIFO head past expired/stale oldest entries.
func (t *SlidingTable) purgeExpiredLocked() []Entry {
	var evicted []Entry
	for t.head < len(t.queue) {
		oldestID := t.queue[t.head]
		old, ok := t.items[oldestID]
		if !ok {
			// Stale queue slot for an entry removed out of band.
			t.head++
			continue
		}
		if t.ttl <= 0 || t.now().Sub(old.At) <= t.ttl {
			break
		}
		t.head++
		delete(t.items, oldestID)
		evicted = append(evicted, old)
	}
	if t.head >= compactHeadThreshold && t.head*2 >= len(t.queue) {
		t.compactQueueLocked()
	}
	return evicted
}

// compactQueueLocked rebuilds the queue from live entries in order and resets
// the head. Caller must hold t.mu (write lock).
func (t *SlidingTable) compactQueueLocked() {
	kept := make([]string, 0, len(t.items))
	for _, id := range t.queue[t.head:] {
		if _, ok := t.items[id]; ok {
			kept = append(kept, id)
		}
	}
	t.queue = kept
	t.head = 0
}

// snapshot wire layout (all integers little-endian):
//
//	[0:8]   magic "DDSNAP01"
//	[8:10]  version u16
//	[10:14] body length u32
//	body:
//	  lastSeq u64, endOffset i64, createdAtNano i64, count u32
//	  per entry: idLen u32, id, seq u64, offset i64, endOffset i64,
//	             atNano i64, receiptLen u32, receipt
//	[tail]  CRC32C over every preceding byte (u32)
func encodeSnapshot(snap *Snapshot) []byte {
	body := make([]byte, 0, 128+len(snap.Entries)*64)
	body = appendU64(body, snap.LastSeq)
	body = appendI64(body, snap.EndOffset)
	body = appendI64(body, snap.CreatedAt.UnixNano())
	body = appendU32(body, uint32(len(snap.Entries)))
	for _, e := range snap.Entries {
		body = appendU32(body, uint32(len(e.ID)))
		body = append(body, e.ID...)
		body = appendU64(body, e.Seq)
		body = appendI64(body, e.Offset)
		body = appendI64(body, e.EndOffset)
		body = appendI64(body, e.At.UnixNano())
		body = appendU32(body, uint32(len(e.Receipt)))
		body = append(body, e.Receipt...)
	}
	out := make([]byte, 0, 14+len(body)+4)
	out = append(out, snapshotMagic...)
	out = appendU16(out, snapshotVersion)
	out = appendU32(out, uint32(len(body)))
	out = append(out, body...)
	crc := crc32.Checksum(out, crcTable)
	out = appendU32(out, crc)
	return out
}

func decodeSnapshot(data []byte) (*Snapshot, error) {
	if len(data) < 8+2+4+4 {
		return nil, fmt.Errorf("%w: short header", ErrSnapshotCorrupt)
	}
	if string(data[0:8]) != snapshotMagic {
		return nil, fmt.Errorf("%w: bad magic", ErrSnapshotCorrupt)
	}
	version := binary.LittleEndian.Uint16(data[8:10])
	if version != snapshotVersion {
		return nil, fmt.Errorf("%w: unsupported version %d", ErrSnapshotCorrupt, version)
	}
	bodyLen := int(binary.LittleEndian.Uint32(data[10:14]))
	if 14+bodyLen+4 != len(data) {
		return nil, fmt.Errorf("%w: length mismatch", ErrSnapshotCorrupt)
	}
	wantCRC := binary.LittleEndian.Uint32(data[len(data)-4:])
	gotCRC := crc32.Checksum(data[:len(data)-4], crcTable)
	if wantCRC != gotCRC {
		return nil, fmt.Errorf("%w: crc mismatch", ErrSnapshotCorrupt)
	}
	body := data[14 : 14+bodyLen]
	r := &byteReader{b: body}
	snap := &Snapshot{}
	snap.LastSeq = r.u64()
	snap.EndOffset = r.i64()
	created := r.i64()
	snap.CreatedAt = time.Unix(0, created)
	count := int(r.u32())
	if r.err != nil {
		return nil, fmt.Errorf("%w: header: %v", ErrSnapshotCorrupt, r.err)
	}
	snap.Entries = make([]Entry, 0, count)
	for i := 0; i < count; i++ {
		idLen := int(r.u32())
		id := string(r.bytes(idLen))
		e := Entry{ID: id, Seq: r.u64(), Offset: r.i64(), EndOffset: r.i64(), At: time.Unix(0, r.i64())}
		receiptLen := int(r.u32())
		e.Receipt = append([]byte(nil), r.bytes(receiptLen)...)
		if r.err != nil {
			return nil, fmt.Errorf("%w: entry %d: %v", ErrSnapshotCorrupt, i, r.err)
		}
		snap.Entries = append(snap.Entries, e)
	}
	if r.err != nil || r.pos != len(body) {
		return nil, fmt.Errorf("%w: trailing bytes", ErrSnapshotCorrupt)
	}
	return snap, nil
}

// SaveSnapshot atomically writes snap to path: a temp file in the same
// directory is fsync'd, renamed over path, and the directory is fsync'd so
// the rename survives power loss.
func SaveSnapshot(path string, snap *Snapshot) error {
	if snap == nil {
		return errors.New("dedup: nil snapshot")
	}
	data := encodeSnapshot(snap)
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(dir, ".dedup-snap-*")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tmpName)
		}
	}()
	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpName, path); err != nil {
		return err
	}
	cleanup = false
	return fsyncDir(dir)
}

// LoadSnapshot reads and validates path. A missing file returns (nil, nil).
func LoadSnapshot(path string) (*Snapshot, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	return decodeSnapshot(data)
}

func fsyncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}

// byteReader is a tiny bounds-checked little-endian reader.
type byteReader struct {
	b   []byte
	pos int
	err error
}

func (r *byteReader) need(n int) []byte {
	if r.err != nil {
		return nil
	}
	if r.pos+n > len(r.b) {
		r.err = io.ErrUnexpectedEOF
		return nil
	}
	out := r.b[r.pos : r.pos+n]
	r.pos += n
	return out
}

func (r *byteReader) u32() uint32 {
	b := r.need(4)
	if b == nil {
		return 0
	}
	return binary.LittleEndian.Uint32(b)
}

func (r *byteReader) u64() uint64 {
	b := r.need(8)
	if b == nil {
		return 0
	}
	return binary.LittleEndian.Uint64(b)
}

func (r *byteReader) i64() int64 { return int64(r.u64()) }

func (r *byteReader) bytes(n int) []byte { return r.need(n) }

func appendU16(b []byte, v uint16) []byte {
	var buf [2]byte
	binary.LittleEndian.PutUint16(buf[:], v)
	return append(b, buf[:]...)
}

func appendU32(b []byte, v uint32) []byte {
	var buf [4]byte
	binary.LittleEndian.PutUint32(buf[:], v)
	return append(b, buf[:]...)
}

func appendU64(b []byte, v uint64) []byte {
	var buf [8]byte
	binary.LittleEndian.PutUint64(buf[:], v)
	return append(b, buf[:]...)
}

func appendI64(b []byte, v int64) []byte { return appendU64(b, uint64(v)) }

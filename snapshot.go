package mvcc

import (
	"fmt"
	"runtime"
	"sync"
	"sync/atomic"
)

// Snapshot is an immutable, point-in-time view of the index. It remains valid
// until Close or Release is called. A finalizer releases the snapshot if the
// caller loses the close notification and the snapshot becomes unreachable.
//
// Snapshot values are always private copies.
type Snapshot struct {
	idx       *Index
	id        uint64
	seq       uint64
	err       error
	closed    atomic.Bool
	closeOnce sync.Once
}

// Reader is an alias for Snapshot.
type Reader = Snapshot

// Transaction is an alias for Snapshot.
type Transaction = Snapshot

// Snapshot creates a consistent read-only view at the current committed
// sequence. Snapshot registration is serialized with reclamation so the view
// can never lose a version it is entitled to read.
func (idx *Index) Snapshot() *Snapshot {
	if idx.closed.Load() {
		return &Snapshot{idx: idx, err: ErrClosed}
	}
	// writeMu prevents observing a committed sequence while a writer is in
	// the middle of publishing a newer version but has not advanced the
	// committed sequence yet.
	idx.writeMu.Lock()
	if idx.closed.Load() {
		idx.writeMu.Unlock()
		return &Snapshot{idx: idx, err: ErrClosed}
	}
	seq := idx.seq.Load()
	idx.readerMu.Lock()
	idx.nextRead++
	id := idx.nextRead
	idx.readers[id] = seq
	idx.snapshots.Add(1)
	idx.readerGen.Add(1)
	idx.readerMu.Unlock()
	idx.writeMu.Unlock()

	s := &Snapshot{idx: idx, id: id, seq: seq}
	runtime.SetFinalizer(s, func(s *Snapshot) { s.release(false) })
	return s
}

// NewSnapshot is an alias for Snapshot.
func (idx *Index) NewSnapshot() *Snapshot { return idx.Snapshot() }

// CreateSnapshot is an alias for Snapshot.
func (idx *Index) CreateSnapshot() *Snapshot { return idx.Snapshot() }

// GetSnapshot is an alias for Snapshot.
func (idx *Index) GetSnapshot() *Snapshot { return idx.Snapshot() }

// AcquireSnapshot is an alias for Snapshot.
func (idx *Index) AcquireSnapshot() *Snapshot { return idx.Snapshot() }

// BeginSnapshot is an alias for Snapshot. It differs from Begin, which
// follows the (snapshot, error) convention.
func (idx *Index) BeginSnapshot() *Snapshot { return idx.Snapshot() }

// Reader is an alias for Snapshot.
func (idx *Index) Reader() *Snapshot { return idx.Snapshot() }

// Begin creates a snapshot and follows the conventional (value, error)
// form. A closed index returns a non-nil error and a nil snapshot.
func (idx *Index) Begin() (*Snapshot, error) {
	s := idx.Snapshot()
	if s.err != nil {
		return nil, s.err
	}
	return s, nil
}

// TrySnapshot is the error-returning form of Snapshot.
func (idx *Index) TrySnapshot() (*Snapshot, error) { return idx.Begin() }

// View runs fn with a snapshot and always releases it afterwards.
func (idx *Index) View(fn func(*Snapshot) error) error {
	s := idx.Snapshot()
	if s.err != nil {
		return s.err
	}
	defer s.Close()
	return fn(s)
}

// Err reports whether this snapshot is usable.
func (s *Snapshot) Err() error {
	if s == nil {
		return ErrSnapshotClosed
	}
	if s.err != nil {
		return s.err
	}
	if s.closed.Load() {
		return ErrSnapshotClosed
	}
	return nil
}

// Seq returns the snapshot's committed sequence number.
func (s *Snapshot) Seq() uint64 { return s.seq }

// Version returns the snapshot's committed sequence number.
func (s *Snapshot) Version() uint64 { return s.seq }

// Index returns the owning index.
func (s *Snapshot) Index() *Index {
	if s == nil {
		return nil
	}
	return s.idx
}

// Get returns the value visible at the snapshot sequence. The byte slice is a
// private copy. Missing and deleted keys return (nil, false).
func (s *Snapshot) Get(key any) ([]byte, bool) {
	if s.Err() != nil {
		return nil, false
	}
	k, err := keyToString(key)
	if err != nil {
		return nil, false
	}
	s.idx.reads.Add(1)
	return s.getByString(k)
}

func (s *Snapshot) getByString(k string) ([]byte, bool) {
	sh := s.idx.shardFor(k)
	sh.mu.RLock()
	head := sh.entries[k]
	sh.mu.RUnlock()
	for v := head; v != nil; v = v.next {
		if v.seq <= s.seq {
			if v.deleted {
				return nil, false
			}
			return cloneBytes(v.val), true
		}
	}
	return nil, false
}

// GetBytes is an alias for Get.
func (s *Snapshot) GetBytes(key any) ([]byte, bool) { return s.Get(key) }

// Lookup is an alias for Get.
func (s *Snapshot) Lookup(key any) ([]byte, bool) { return s.Get(key) }

// Read is an alias for Get.
func (s *Snapshot) Read(key any) ([]byte, bool) { return s.Get(key) }

// GetString returns a string value visible at the snapshot sequence.
func (s *Snapshot) GetString(key any) (string, bool) {
	if s.Err() != nil {
		return "", false
	}
	k, err := keyToString(key)
	if err != nil {
		return "", false
	}
	s.idx.reads.Add(1)
	v, ok := s.getByString(k)
	if !ok {
		return "", false
	}
	return string(v), true
}

// Has reports whether a live value was visible at the snapshot sequence.
func (s *Snapshot) Has(key any) bool {
	_, ok := s.Get(key)
	return ok
}

// Exists is an alias for Has.
func (s *Snapshot) Exists(key any) bool { return s.Has(key) }

// Contains is an alias for Has.
func (s *Snapshot) Contains(key any) bool { return s.Has(key) }

// Keys returns the visible keys at the snapshot sequence as a stable copy.
func (s *Snapshot) Keys() [][]byte {
	if s.Err() != nil {
		return nil
	}
	var keys [][]byte
	for i := range s.idx.shards {
		for _, k := range s.shardKeys(i) {
			if _, ok := s.getByString(k); ok {
				keys = append(keys, []byte(k))
			}
		}
	}
	return keys
}

func (s *Snapshot) shardKeys(i int) []string {
	sh := &s.idx.shards[i]
	sh.mu.RLock()
	keys := make([]string, 0, len(sh.entries))
	for k := range sh.entries {
		keys = append(keys, k)
	}
	sh.mu.RUnlock()
	return keys
}

// Len returns the number of visible live keys at the snapshot sequence.
func (s *Snapshot) Len() int {
	if s.Err() != nil {
		return 0
	}
	n := 0
	for i := range s.idx.shards {
		for _, k := range s.shardKeys(i) {
			if _, ok := s.getByString(k); ok {
				n++
			}
		}
	}
	return n
}

// Size is an alias for Len.
func (s *Snapshot) Size() int { return s.Len() }

// Range calls fn for every visible key/value. The key and value slices are
// private copies and remain valid after the callback returns. Returning false
// stops iteration. The snapshot's error, if any, is returned.
func (s *Snapshot) Range(fn func(key, value []byte) bool) error {
	if fn == nil {
		return fmt.Errorf("mvcc: nil range callback")
	}
	if err := s.Err(); err != nil {
		return err
	}
	it := s.NewIterator()
	defer it.Close()
	for it.Next() {
		if !fn(it.Key(), it.Value()) {
			break
		}
	}
	return it.Err()
}

// Scan is an alias for Range.
func (s *Snapshot) Scan(fn func(key, value []byte) bool) error { return s.Range(fn) }

// Close releases the snapshot registration. It is idempotent and safe for
// concurrent callers.
func (s *Snapshot) Close() error {
	if s == nil {
		return nil
	}
	s.release(false)
	return nil
}

// Release releases the snapshot registration. It is an alias for Close.
func (s *Snapshot) Release() { s.Close() }

// Done releases the snapshot registration. It is intended for defer.
func (s *Snapshot) Done() { s.Close() }

func (s *Snapshot) release(fromFinalizer bool) {
	if s == nil {
		return
	}
	s.closeOnce.Do(func() {
		s.closed.Store(true)
		if !fromFinalizer {
			runtime.SetFinalizer(s, nil)
		}
		if s.id == 0 || s.idx == nil {
			return
		}
		idx := s.idx
		idx.readerMu.Lock()
		delete(idx.readers, s.id)
		idx.snapshots.Add(-1)
		idx.readerGen.Add(1)
		idx.readerMu.Unlock()
		if idx.opts.GCOnSnapshotClose {
			idx.collect()
		}
	})
}

// NewIterator creates an iterator over the snapshot.
func (s *Snapshot) NewIterator() *Iterator {
	return &Iterator{snap: s, shard: 0, pos: 0}
}

// Iterator iterates over a snapshot in unspecified key order.
type Iterator struct {
	snap  *Snapshot
	shard int
	pos   int
	keys  []string
	key   string
	val   []byte
	ok    bool
	err   error
	done  bool
}

// Next advances to the next visible key/value pair.
func (it *Iterator) Next() bool {
	if it == nil || it.done || it.err != nil {
		return false
	}
	if err := it.snap.Err(); err != nil {
		it.err = err
		return false
	}
	for {
		if it.pos < len(it.keys) {
			k := it.keys[it.pos]
			it.pos++
			if v, ok := it.snap.getByString(k); ok {
				it.key = k
				it.val = v
				it.ok = true
				return true
			}
			continue
		}
		if it.shard >= len(it.snap.idx.shards) {
			it.done = true
			it.ok = false
			return false
		}
		it.keys = it.snap.shardKeys(it.shard)
		it.shard++
		it.pos = 0
	}
}

// Key returns the current key. Each call returns a private copy.
func (it *Iterator) Key() []byte {
	if it == nil || !it.ok {
		return nil
	}
	return []byte(it.key)
}

// Value returns the current value. Each call returns a private copy.
func (it *Iterator) Value() []byte {
	if it == nil || !it.ok {
		return nil
	}
	return cloneBytes(it.val)
}

// KeyString returns the current key as a string.
func (it *Iterator) KeyString() string {
	if it == nil || !it.ok {
		return ""
	}
	return it.key
}

// Err returns the first iteration error.
func (it *Iterator) Err() error { return it.err }

// Close stops iteration. It does not release the underlying snapshot.
func (it *Iterator) Close() error {
	if it == nil {
		return nil
	}
	it.done = true
	it.ok = false
	it.keys = nil
	return nil
}

// Release is an alias for Close.
func (it *Iterator) Release() { it.Close() }

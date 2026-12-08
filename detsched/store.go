package detsched

import (
	"bytes"
	"encoding/binary"
	"sort"
	"sync"
)

// defaultStoreShards is a fixed power of two. It is part of the package
// behavior, not derived from runtime.NumCPU, so snapshot bytes never depend on
// the host machine.
const defaultStoreShards = 64

type shard struct {
	mu sync.RWMutex
	kv map[string][]byte
}

// Store is the deterministic key/value state machine. Values committed under
// the same key are fully replaced (last-writer-wins); the scheduler guarantees
// that "last" is always the highest sequence number on a dependency edge.
type Store struct {
	shards [defaultStoreShards]*shard
}

// NewStore returns an empty store.
func NewStore() *Store {
	s := &Store{}
	for i := range s.shards {
		s.shards[i] = &shard{kv: make(map[string][]byte)}
	}
	return s
}

// keyHash is an allocation-free inline FNV-1a 64-bit hash.
func keyHash(key []byte) uint64 {
	const (
		offset64 = 14695981039346656037
		prime64  = 1099511628211
	)
	h := uint64(offset64)
	for _, b := range key {
		h ^= uint64(b)
		h *= prime64
	}
	return h
}

func (s *Store) shardIndex(h uint64) *shard {
	return s.shards[h&(defaultStoreShards-1)]
}

// Put installs a defensive copy of value under key.
func (s *Store) Put(key, value []byte) {
	s.putHash(keyHash(key), key, value)
}

func (s *Store) putHash(h uint64, key, value []byte) {
	sh := s.shardIndex(h)
	sh.mu.Lock()
	sh.kv[string(key)] = append([]byte(nil), value...)
	sh.mu.Unlock()
}

// Get returns a defensive copy of the value for key. The boolean reports
// whether the key exists; an existing empty value returns ([]byte{}, true).
func (s *Store) Get(key []byte) ([]byte, bool) {
	sh := s.shardIndex(keyHash(key))
	sh.mu.RLock()
	v, ok := sh.kv[string(key)]
	sh.mu.RUnlock()
	if !ok {
		return nil, false
	}
	return append([]byte(nil), v...), true
}

// Len returns the number of distinct keys currently stored.
func (s *Store) Len() int {
	n := 0
	for i := range s.shards {
		sh := s.shards[i]
		sh.mu.RLock()
		n += len(sh.kv)
		sh.mu.RUnlock()
	}
	return n
}

// Snapshot returns the full state as one deterministic byte string:
//
//	u32 entryCount
//	entryCount * (u32 klen + key + u32 vlen + value)
//
// Entries are ordered by raw key bytes, so two stores replaying the same log
// on different nodes, with different worker counts, compare byte for byte.
func (s *Store) Snapshot() []byte {
	type entry struct{ k, v []byte }
	entries := make([]entry, 0, s.Len())
	for i := range s.shards {
		sh := s.shards[i]
		sh.mu.RLock()
		for k, v := range sh.kv {
			entries = append(entries, entry{[]byte(k), append([]byte(nil), v...)})
		}
		sh.mu.RUnlock()
	}
	sort.Slice(entries, func(i, j int) bool {
		return bytes.Compare(entries[i].k, entries[j].k) < 0
	})

	var buf [4]byte
	out := make([]byte, 0, 16)
	binary.LittleEndian.PutUint32(buf[:], uint32(len(entries)))
	out = append(out, buf[:]...)
	for _, e := range entries {
		binary.LittleEndian.PutUint32(buf[:], uint32(len(e.k)))
		out = append(out, buf[:]...)
		out = append(out, e.k...)
		binary.LittleEndian.PutUint32(buf[:], uint32(len(e.v)))
		out = append(out, buf[:]...)
		out = append(out, e.v...)
	}
	return out
}

// Digest returns the 64-bit FNV-1a digest of the deterministic snapshot, a
// compact stand-in for byte equality across replay runs.
func (s *Store) Digest() uint64 {
	return keyHash(s.Snapshot())
}

package mvcc

import "sort"

// Collect runs an incremental reclamation pass and returns the number of
// versions it removed. It is safe to call concurrently with all other
// operations. A concurrent collection is allowed to finish; the caller then
// performs its own pass.
func (idx *Index) Collect() int {
	return idx.collect()
}

// GC is an alias for Collect.
func (idx *Index) GC() int { return idx.collect() }

// RunGC is an alias for Collect.
func (idx *Index) RunGC() int { return idx.collect() }

// Reclaim is an alias for Collect.
func (idx *Index) Reclaim() int { return idx.collect() }

// Compact is an alias for Collect.
func (idx *Index) Compact() error {
	idx.collect()
	return nil
}

func (idx *Index) collect() int {
	// gcMu serializes collection passes. readerMu is held for the actual
	// compaction, not merely for computing a cutoff: a snapshot created after
	// the cutoff was computed could otherwise need a version that this pass
	// has already discarded.
	idx.gcMu.Lock()
	defer idx.gcMu.Unlock()

	idx.readerMu.Lock()
	defer idx.readerMu.Unlock()

	active := make([]uint64, 0, len(idx.readers))
	for _, seq := range idx.readers {
		active = append(active, seq)
	}
	active = sortSeqs(active)
	gen := idx.readerGen.Load()

	var dropped int
	for i := range idx.shards {
		dropped += idx.collectShard(&idx.shards[i], active, gen)
	}
	if dropped > 0 {
		idx.versionCount.Add(int64(-dropped))
		idx.reclaimed.Add(uint64(dropped))
	}
	idx.collections.Add(1)
	return dropped
}

func (idx *Index) collectShard(sh *shard, active []uint64, gen uint64) int {
	sh.mu.Lock()
	defer sh.mu.Unlock()

	forceStale := sh.staleGen != gen
	if len(sh.dirty) == 0 && (!forceStale || len(sh.stale) == 0) {
		return 0
	}
	// Swap the dirty set under the shard lock. New writes after this point
	// populate a fresh set and are handled by a later pass.
	dirty := sh.dirty
	sh.dirty = nil
	var stale map[string]struct{}
	if forceStale {
		stale = sh.stale
		sh.stale = nil
		sh.staleGen = gen
	}

	dropped := 0
	for k := range dirty {
		dropped += compactEntry(sh, k, active)
		if stale != nil {
			delete(stale, k)
		}
	}
	for k := range stale {
		dropped += compactEntry(sh, k, active)
	}
	return dropped
}

func compactEntry(sh *shard, k string, active []uint64) int {
	head := sh.entries[k]
	if head == nil || head.next == nil {
		delete(sh.stale, k)
		return 0
	}
	n, dropped := compactChain(head, active)
	if dropped > 0 {
		sh.entries[k] = n
	}
	if n.next != nil {
		// The chain still contains a pivot for a long-running snapshot.
		// Revisit it after the snapshot set changes even if no new version is
		// written in the meantime.
		if sh.stale == nil {
			sh.stale = make(map[string]struct{}, 8)
		}
		sh.stale[k] = struct{}{}
	} else {
		delete(sh.stale, k)
	}
	return dropped
}

// compactChain returns the head of a compacted chain. The input chain is
// never modified; kept nodes are shallow copies whose immutable value bytes
// are shared. Keeping required pivots for every active snapshot makes the
// pass exact instead of merely retaining everything newer than the oldest
// snapshot.
func compactChain(head *version, active []uint64) (*version, int) {
	if head == nil || head.next == nil || len(active) == 0 && head.next == nil {
		return head, 0
	}

	// First determine which nodes are needed. The newest version is always
	// needed for current reads and future snapshots. An older version is
	// needed when an active snapshot sequence falls in [cur.seq, prev.seq),
	// i.e. it is that snapshot's newest visible version.
	type keptNode struct {
		v *version
	}
	var kept []keptNode
	kept = append(kept, keptNode{head})
	prev := head
	for cur := head.next; cur != nil; cur = cur.next {
		if pivotNeeded(cur.seq, prev.seq, active) {
			kept = append(kept, keptNode{cur})
		}
		prev = cur
	}
	dropped := chainLen(head) - len(kept)
	if dropped == 0 {
		return head, 0
	}

	// Build a fresh chain so a reader that already holds the old head can
	// continue traversing the old immutable list race-free.
	var newHead *version
	var tail *version
	for i := range kept {
		nv := &version{
			seq:     kept[i].v.seq,
			val:     kept[i].v.val,
			deleted: kept[i].v.deleted,
		}
		if newHead == nil {
			newHead = nv
			tail = nv
		} else {
			tail.next = nv
			tail = nv
		}
	}
	return newHead, dropped
}

func pivotNeeded(curSeq, prevSeq uint64, active []uint64) bool {
	if len(active) == 0 || curSeq >= prevSeq {
		return false
	}
	i := sort.Search(len(active), func(i int) bool { return active[i] >= curSeq })
	return i < len(active) && active[i] < prevSeq
}

func chainLen(head *version) int {
	n := 0
	for v := head; v != nil; v = v.next {
		n++
	}
	return n
}

// ReclaimableVersions reports how many versions could be dropped if a
// collection pass ran now. It is advisory and does not itself reclaim.
func (idx *Index) ReclaimableVersions() int {
	idx.readerMu.Lock()
	active := make([]uint64, 0, len(idx.readers))
	for _, seq := range idx.readers {
		active = append(active, seq)
	}
	active = sortSeqs(active)
	idx.readerMu.Unlock()

	reclaimable := 0
	for i := range idx.shards {
		sh := &idx.shards[i]
		sh.mu.RLock()
		for _, head := range sh.entries {
			if head == nil || head.next == nil {
				continue
			}
			kept := 1
			prev := head
			for cur := head.next; cur != nil; cur = cur.next {
				if pivotNeeded(cur.seq, prev.seq, active) {
					kept++
				}
				prev = cur
			}
			reclaimable += chainLen(head) - kept
		}
		sh.mu.RUnlock()
	}
	return reclaimable
}

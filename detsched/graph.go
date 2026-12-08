package detsched

// Graph is the dependency DAG of one sequenced batch (or one whole log).
//
// Nodes are indexed by transaction position 0..N-1, matching the dense Seq
// values Seq=index+1. Succ[i] lists nodes that may only commit after node i;
// Indeg[i] counts the distinct predecessors node i waits on. Every edge goes
// from a lower sequence number to a higher one, which by construction makes
// the graph acyclic and orders every conflicting pair exactly by sequence.
type Graph struct {
	N     int
	Succ  [][]int
	Indeg []int
	edgeN int
}

// EdgeCount returns the number of distinct dependency edges.
func (g *Graph) EdgeCount() int { return g.edgeN }

// Per-key dependency lock-queue state, indexed by the dense key id. The slices
// hold only integers, so this hot structure contains no heap pointers and is
// invisible to GC scanning.
type keyQueue struct {
	lastWriter int
	stamp      int
	readers    []int
}

// BuildGraph constructs the dependency DAG from sequenced records. The input
// must be in sequence order with dense Seq values starting at 1; the log
// reader guarantees this.
//
// Conflict rules per key, in sequence-order lock-queue semantics:
//
//   - write-after-write and read-after-write: the new touch depends on the
//     key's last writer.
//   - write-after-read: the new writer depends on every earlier reader.
//
// Read-read pairs never conflict. The node-level inSeen stamp deduplicates
// edges implied by several shared keys, keeping the graph simple.
func BuildGraph(recs []Record) *Graph {
	n := len(recs)
	g := &Graph{
		N:     n,
		Succ:  make([][]int, n),
		Indeg: make([]int, n),
	}

	// One touch-count upper bound sizes the custom hash table up front.
	touchHint := 0
	for _, rec := range recs {
		touchHint += len(rec.Writes) + len(rec.Reads)
	}
	keyIDs := newKeyMap(touchHint + 1)
	queues := make([]keyQueue, 0, touchHint)

	// inSeen[pred] == seq means pred is already a predecessor of seq.
	inSeen := make([]int, n)
	for i := range inSeen {
		inSeen[i] = -1
	}
	seen := make([]int, 0, 8)
	writeQ := make([]int, 0, 8)
	readQ := make([]int, 0, 8)

	keyID := func(key []byte) int {
		id, created := keyIDs.lookupOrInsert(key)
		if created {
			queues = append(queues, keyQueue{lastWriter: -1, stamp: -1})
		}
		return id - 1
	}

	for seq, rec := range recs {
		seen = seen[:0]
		writeQ = writeQ[:0]
		readQ = readQ[:0]
		addPred := func(pred int) {
			if pred != seq && inSeen[pred] != seq {
				inSeen[pred] = seq
				seen = append(seen, pred)
			}
		}

		for _, write := range rec.Writes {
			id := keyID(write.Key)
			q := &queues[id]
			if q.stamp != seq {
				q.stamp = seq
				writeQ = append(writeQ, id)
			}
			// WAW / RAW on the last writer, then WAR against every reader.
			if pred := q.lastWriter; pred >= 0 {
				addPred(pred)
			}
			for _, pred := range q.readers {
				addPred(pred)
			}
		}

		// A pure reader depends only on the last writer; reads never block
		// other reads. A key already in this transaction's write set is skipped.
		for _, rk := range rec.Reads {
			id := keyID(rk)
			q := &queues[id]
			if q.stamp == seq {
				continue
			}
			q.stamp = seq
			readQ = append(readQ, id)
			if pred := q.lastWriter; pred >= 0 {
				addPred(pred)
			}
		}

		for _, pred := range seen {
			g.Succ[pred] = append(g.Succ[pred], seq)
			g.Indeg[seq]++
			g.edgeN++
		}

		// Advance the per-key lock queues after edges are recorded. A writer
		// also becomes the latest reader for later RAW/WAR edges.
		for _, id := range writeQ {
			q := &queues[id]
			q.lastWriter = seq
			q.readers = append(q.readers, seq)
		}
		for _, id := range readQ {
			q := &queues[id]
			q.readers = append(q.readers, seq)
		}
	}
	return g
}

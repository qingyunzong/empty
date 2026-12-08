package detsched

import "sync"

// Stats summarizes one scheduler run.
type Stats struct {
	Transactions int
	Edges        int
	ReadOnly     int
	Workers      int
}

// Scheduler executes a sequenced batch over a Store using a fixed pool of
// worker goroutines driven by the dependency DAG. A transaction becomes
// runnable only once every predecessor has committed, so:
//
//   - transactions joined by an edge commit strictly in sequence order, which
//     rules out out-of-order flushes and replay forks;
//   - transactions with disjoint read/write sets run fully concurrently.
//
// The scheduling decision uses only sequence numbers and declared sets, so
// any worker count (including 1) produces the same committed state.
type Scheduler struct {
	store   *Store
	workers int

	// OnCommit, when non-nil, is invoked after each writing transaction has
	// committed, in the worker that applied it, with its sequence number. It
	// exists for tests and observability; it must not block for long.
	OnCommit func(seq uint64)
}

// NewScheduler builds a Scheduler writing into store. Workers defaults to
// GOMAXPROCS when workers <= 0.
func NewScheduler(store *Store, workers int) *Scheduler {
	if workers <= 0 {
		workers = maxProcs()
	}
	return &Scheduler{store: store, workers: workers}
}

// Execute builds the dependency graph for recs and runs it to completion. It
// blocks until every transaction has committed and returns run statistics.
func (s *Scheduler) Execute(recs []Record) Stats {
	g := BuildGraph(recs)
	n := g.N
	readOnly := 0

	// Single-worker fast path: no goroutines, mutex or cond are needed, which
	// keeps the GOMAXPROCS=1 path tight while preserving identical semantics
	// (a node is applied only after all its predecessors have been applied).
	if s.workers <= 1 {
		indeg := append([]int(nil), g.Indeg...)
		ready := make([]int, 0, n)
		for i := 0; i < n; i++ {
			if indeg[i] == 0 {
				ready = append(ready, i)
			}
		}
		for len(ready) > 0 {
			node := ready[len(ready)-1]
			ready = ready[:len(ready)-1]
			rec := recs[node]
			if len(rec.Writes) == 0 {
				readOnly++
			} else {
				for _, w := range rec.Writes {
					s.store.Put(w.Key, w.Value)
				}
				if s.OnCommit != nil {
					s.OnCommit(rec.Seq)
				}
			}
			for _, nxt := range g.Succ[node] {
				indeg[nxt]--
				if indeg[nxt] == 0 {
					ready = append(ready, nxt)
				}
			}
		}
		return Stats{Transactions: n, Edges: g.EdgeCount(), ReadOnly: readOnly, Workers: 1}
	}

	indeg := append([]int(nil), g.Indeg...)
	var ready []int
	for i := 0; i < n; i++ {
		if indeg[i] == 0 {
			ready = append(ready, i)
		}
	}

	var mu sync.Mutex
	cond := sync.NewCond(&mu)
	remaining := n

	worker := func() {
		for {
			mu.Lock()
			for len(ready) == 0 && remaining > 0 {
				cond.Wait()
			}
			if remaining == 0 {
				mu.Unlock()
				cond.Broadcast()
				return
			}
			last := len(ready) - 1
			node := ready[last]
			ready = ready[:last]
			mu.Unlock()

			rec := recs[node]
			for _, w := range rec.Writes {
				s.store.Put(w.Key, w.Value)
			}
			if len(rec.Writes) == 0 {
				mu.Lock()
				readOnly++
				mu.Unlock()
			} else if s.OnCommit != nil {
				s.OnCommit(rec.Seq)
			}

			mu.Lock()
			woke := false
			for _, nxt := range g.Succ[node] {
				indeg[nxt]--
				if indeg[nxt] == 0 {
					ready = append(ready, nxt)
					woke = true
				}
			}
			remaining--
			if woke || remaining == 0 {
				cond.Broadcast()
			}
			mu.Unlock()
		}
	}

	var wg sync.WaitGroup
	wg.Add(s.workers)
	for i := 0; i < s.workers; i++ {
		go func() {
			defer wg.Done()
			worker()
		}()
	}
	wg.Wait()

	return Stats{
		Transactions: n,
		Edges:        g.EdgeCount(),
		ReadOnly:     readOnly,
		Workers:      s.workers,
	}
}

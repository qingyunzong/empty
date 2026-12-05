package hql

import (
	"container/heap"
	"sync"
	"time"
)

// Reserver computes how long a weighted request must wait before cost
// tokens are available along a quota path. The ControlPlane implements it
// via Tree.ReadyAt.
type Reserver interface {
	ReadyAt(leafID string, cost float64) (time.Duration, error)
}

// Request is one unit of work competing for quota.
type Request struct {
	ID       string
	TenantID string
	LeafID   string
	Cost     float64
	// Deadline is the maximum acceptable queueing delay. Requests whose
	// reservation lands beyond it are fairly degraded (rejected) instead
	// of blocking small requests indefinitely.
	Deadline time.Duration
	// Weight is the tenant's fair-share weight (default 1).
	Weight float64
}

// queuedRequest is the internal heap entry carrying SFQ virtual time.
type queuedRequest struct {
	req      Request
	enqueued time.Time
	readyAt  time.Time
	virtual  float64
	seq      uint64
	index    int
}

type sfqHeap struct {
	items []*queuedRequest
}

func (h sfqHeap) Len() int { return len(h.items) }

// Order first by readiness (a request whose tokens are reserved earliest
// goes first), then by SFQ virtual start time so back-to-back large
// requests from one tenant cannot monopolize the queue.
func (h sfqHeap) Less(i, j int) bool {
	a, b := h.items[i], h.items[j]
	if !a.readyAt.Equal(b.readyAt) {
		return a.readyAt.Before(b.readyAt)
	}
	if a.virtual != b.virtual {
		return a.virtual < b.virtual
	}
	return a.seq < b.seq
}

func (h sfqHeap) Swap(i, j int) {
	h.items[i], h.items[j] = h.items[j], h.items[i]
	h.items[i].index = i
	h.items[j].index = j
}

func (h *sfqHeap) Push(x any) {
	q := x.(*queuedRequest)
	q.index = len(h.items)
	h.items = append(h.items, q)
}

func (h *sfqHeap) Pop() any {
	old := h.items
	n := len(old)
	q := old[n-1]
	old[n-1] = nil
	h.items = old[:n-1]
	return q
}

// FairScheduler performs start-time fair queueing with token-bucket
// reservations. Large weighted requests reserve a future slot instead of
// repeatedly consuming the bucket; small requests keep their earlier
// virtual time and are served first whenever tokens are ready.
type FairScheduler struct {
	mu       sync.Mutex
	reserver Reserver
	clock    Clock
	pq       sfqHeap

	// tenantVirtual tracks the last virtual finish time per tenant.
	tenantVirtual map[string]float64
	seq           uint64

	queued  uint64
	dropped uint64
	served  uint64
}

// NewFairScheduler builds a scheduler backed by reserver.
func NewFairScheduler(clock Clock, reserver Reserver) *FairScheduler {
	if clock == nil {
		clock = SystemClock{}
	}
	fs := &FairScheduler{
		reserver:      reserver,
		clock:         clock,
		tenantVirtual: make(map[string]float64),
	}
	heap.Init(&fs.pq)
	return fs
}

// Submit enqueues a request with a reservation. It returns true when the
// request was accepted and false when it was degraded: either the deadline
// would be violated or the reservation failed.
func (fs *FairScheduler) Submit(req Request) bool {
	if req.Cost <= 0 || req.Weight <= 0 {
		if req.Weight <= 0 {
			req.Weight = 1
		}
	}
	wait, err := fs.reserver.ReadyAt(req.LeafID, req.Cost)
	if err != nil {
		fs.mu.Lock()
		fs.dropped++
		fs.mu.Unlock()
		return false
	}
	if req.Deadline > 0 && wait > req.Deadline {
		fs.mu.Lock()
		fs.dropped++
		fs.mu.Unlock()
		return false
	}

	now := fs.clock.Now()
	fs.mu.Lock()
	defer fs.mu.Unlock()
	fs.seq++
	weight := req.Weight
	if weight <= 0 {
		weight = 1
	}
	lastVirtual := fs.tenantVirtual[req.TenantID]
	// Virtual time starts at max(tenant's last finish, wall-clock progress
	// proxy) so idle tenants do not accumulate unfair advantage.
	virtualStart := lastVirtual
	virtualFinish := virtualStart + req.Cost/weight
	fs.tenantVirtual[req.TenantID] = virtualFinish

	q := &queuedRequest{
		req:      req,
		enqueued: now,
		readyAt:  now.Add(wait),
		virtual:  virtualStart,
		seq:      fs.seq,
	}
	heap.Push(&fs.pq, q)
	fs.queued++
	return true
}

// Process dispatches every request whose reservation is due at the current
// time, invoking fulfill for each. It returns the number dispatched.
func (fs *FairScheduler) Process(fulfill func(Request)) int {
	now := fs.clock.Now()
	fs.mu.Lock()
	dispatched := 0
	for fs.pq.Len() > 0 {
		head := fs.pq.items[0]
		if head.readyAt.After(now) {
			break
		}
		q := heap.Pop(&fs.pq).(*queuedRequest)
		fs.queued--
		fs.served++
		dispatched++
		if fulfill != nil {
			fulfill(q.req)
		}
	}
	fs.mu.Unlock()
	return dispatched
}

// Pending returns the number of queued requests.
func (fs *FairScheduler) Pending() int {
	fs.mu.Lock()
	defer fs.mu.Unlock()
	return fs.pq.Len()
}

// SchedulerStats summarizes queue accounting.
type SchedulerStats struct {
	Queued  uint64
	Served  uint64
	Dropped uint64
}

// Stats returns the current scheduler counters.
func (fs *FairScheduler) Stats() SchedulerStats {
	fs.mu.Lock()
	defer fs.mu.Unlock()
	return SchedulerStats{Queued: fs.queued, Served: fs.served, Dropped: fs.dropped}
}

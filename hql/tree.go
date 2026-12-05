package hql

import (
	"errors"
	"sync"
	"time"
)

// ErrNoSuchNode is returned when a quota path references a missing node.
var ErrNoSuchNode = errors.New("hql: quota node does not exist")

// NodeConfig declares one node of the hierarchy. A node with no ParentID
// is a root.
type NodeConfig struct {
	ID       string
	ParentID string
	Rate     float64
	Burst    float64
	// Borrowable lets this node lend idle tokens to its children. The
	// root is always treated as non-borrowable: it enforces the global
	// hard limit and only serves tokens it actually holds.
	Borrowable bool
}

// Node is one level of the Global -> Tenant -> Service -> Route tree.
type Node struct {
	cfg    NodeConfig
	bucket *Bucket
	parent *Node

	borrowedOut float64 // tokens lent to descendants, informational
	mu          sync.Mutex
}

// ID returns the node identifier.
func (n *Node) ID() string { return n.cfg.ID }

// Bucket exposes the underlying bucket for inspection and for control
// plane lease issuance.
func (n *Node) Bucket() *Bucket { return n.bucket }

// Tree is the full hierarchical quota model.
type Tree struct {
	mu    sync.RWMutex
	nodes map[string]*Node
	roots []*Node
	clock Clock
}

// NewTree builds a tree. Configs may arrive in any order; nodes are linked
// once all of them are known.
func NewTree(clock Clock, cfgs ...NodeConfig) (*Tree, error) {
	if clock == nil {
		clock = SystemClock{}
	}
	t := &Tree{nodes: make(map[string]*Node), clock: clock}
	for _, cfg := range cfgs {
		if _, dup := t.nodes[cfg.ID]; dup {
			return nil, errors.New("hql: duplicate node id " + cfg.ID)
		}
		t.nodes[cfg.ID] = &Node{
			cfg:    cfg,
			bucket: NewBucket(BucketConfig{Rate: cfg.Rate, Burst: cfg.Burst, Clock: clock}),
		}
	}
	for _, n := range t.nodes {
		if n.cfg.ParentID == "" {
			t.roots = append(t.roots, n)
			continue
		}
		parent, ok := t.nodes[n.cfg.ParentID]
		if !ok {
			return nil, errors.New("hql: unknown parent " + n.cfg.ParentID + " for node " + n.cfg.ID)
		}
		n.parent = parent
	}
	return t, nil
}

// Node looks up a node by id.
func (t *Tree) Node(id string) (*Node, bool) {
	t.mu.RLock()
	defer t.mu.RUnlock()
	n, ok := t.nodes[id]
	return n, ok
}

// pathToRoot returns the leaf-to-root chain for leafID.
func (t *Tree) pathToRoot(leafID string) ([]*Node, error) {
	t.mu.RLock()
	defer t.mu.RUnlock()
	n, ok := t.nodes[leafID]
	if !ok {
		return nil, ErrNoSuchNode
	}
	path := []*Node{n}
	for cur := n; cur.parent != nil; cur = cur.parent {
		path = append(path, cur.parent)
	}
	return path, nil
}

// TakeResult reports what one hierarchical Take actually did at each level.
type TakeResult struct {
	LeafID  string
	Cost    float64
	Granted float64
	// Charged maps node id -> tokens removed from that node. Borrowed
	// amounts show up against the ancestor that actually paid.
	Charged map[string]float64
	// Borrowed marks nodes whose charge was a loan to a descendant.
	Borrowed map[string]bool
}

// TotalCharged sums the tokens removed across the path.
func (r TakeResult) TotalCharged() float64 {
	var sum float64
	for _, v := range r.Charged {
		sum += v
	}
	return sum
}

// Take atomically removes cost tokens along the leaf-to-root path.
//
// The root (and any non-borrowable node) uses hard semantics: if it cannot
// cover the full cost, every earlier deduction is rolled back and the call
// returns the wait time at the blocking node. Borrowable nodes serve their
// idle tokens first and, when empty, borrow the remainder from the next
// ancestor, so a hot leaf can preempt idle sibling quota while no ancestor
// hard limit is ever exceeded.
func (t *Tree) Take(leafID string, cost float64) (TakeResult, time.Duration, error) {
	path, err := t.pathToRoot(leafID)
	if err != nil {
		return TakeResult{}, 0, err
	}
	if cost <= 0 {
		return TakeResult{LeafID: leafID, Charged: map[string]float64{}}, 0, nil
	}

	res := TakeResult{LeafID: leafID, Cost: cost, Charged: map[string]float64{}}
	type charge struct {
		node     *Node
		amount   float64
		borrowed bool
	}
	var charges []charge

	rollback := func() {
		for i := len(charges) - 1; i >= 0; i-- {
			c := charges[i]
			c.node.bucket.Put(c.amount)
			if c.borrowed {
				c.node.recordBorrow(-c.amount)
			}
		}
	}

	remaining := cost
	for depth, n := range path {
		hard := n.parent == nil || !n.cfg.Borrowable
		if hard {
			// The root and any non-borrowable subtree cap are hard. They
			// must cover the full original cost: soft nodes only manage
			// local reservations and borrowing, the hard node enforces
			// the absolute throughput ceiling for this whole request.
			got, wait := n.bucket.TakeHard(cost)
			if got < cost {
				if got > 0 {
					n.bucket.Put(got)
				}
				rollback()
				return TakeResult{LeafID: leafID, Cost: cost, Charged: map[string]float64{}}, wait, nil
			}
			charges = append(charges, charge{n, got, false})
			remaining = 0
			// Non-root hard nodes may still have borrowable descendants
			// to process, but there is nothing above a root.
			if n.parent == nil {
				break
			}
			continue
		}

		if depth == 0 {
			// The leaf always spends its own native tokens (never a loan).
			got := n.bucket.Take(remaining)
			if got > 0 {
				charges = append(charges, charge{n, got, false})
			}
			remaining -= got
			continue
		}

		// Borrowable ancestor: lend idle tokens to the hot subtree.
		if remaining > 0 {
			got := n.bucket.Take(remaining)
			if got > 0 {
				charges = append(charges, charge{n, got, true})
				n.recordBorrow(got)
			}
			remaining -= got
		}
	}
	if remaining > 0 {
		// All borrowable ancestors are empty and no hard node remained
		// (should be impossible: the path always ends in a root).
		rollback()
		root := path[len(path)-1]
		return TakeResult{LeafID: leafID, Cost: cost, Charged: map[string]float64{}},
			root.bucket.WaitFor(cost), nil
	}

	for _, c := range charges {
		res.Charged[c.node.cfg.ID] += c.amount
	}
	res.Borrowed = make(map[string]bool)
	for _, c := range charges {
		if c.borrowed {
			res.Borrowed[c.node.cfg.ID] = true
		}
	}
	res.Granted = cost
	return res, 0, nil
}

func (n *Node) recordBorrow(delta float64) {
	n.mu.Lock()
	n.borrowedOut += delta
	n.mu.Unlock()
}

// BorrowedOut reports tokens currently lent to descendant subtrees.
func (n *Node) BorrowedOut() float64 {
	n.mu.Lock()
	defer n.mu.Unlock()
	return n.borrowedOut
}

// Put returns a previously granted TakeResult, crediting every node that
// paid tokens and unwinding borrow markers. Bucket capacity is clamped at
// Burst, so a return can never exceed a node's hard cap.
func (t *Tree) Put(r TakeResult) {
	t.PutMeasured(r)
}

// PutMeasured behaves like Put but returns the number of tokens actually
// accepted across all charged nodes. The difference from the requested
// amount is burst-clamp rejection (capacity that cannot be restocked).
func (t *Tree) PutMeasured(r TakeResult) float64 {
	path, err := t.pathToRoot(r.LeafID)
	if err != nil {
		return 0
	}
	var accepted float64
	for i := len(path) - 1; i >= 0; i-- {
		n := path[i]
		amount := r.Charged[n.cfg.ID]
		if amount <= 0 {
			continue
		}
		accepted += n.bucket.Put(amount)
		if r.Borrowed[n.cfg.ID] {
			n.recordBorrow(-amount)
		}
	}
	return accepted
}

// MaxHardServable is the largest immediate grant bounded only by hard
// nodes (the root and non-borrowable subtree caps). Soft, borrowable
// nodes are intentionally ignored because idle ancestor quota can be
// lent to the requesting subtree.
func (t *Tree) MaxHardServable(leafID string, want float64) float64 {
	path, err := t.pathToRoot(leafID)
	if err != nil {
		return 0
	}
	servable := want
	for _, n := range path {
		hard := n.parent == nil || !n.cfg.Borrowable
		if !hard {
			continue
		}
		avail := n.bucket.Available()
		if avail < servable {
			servable = avail
		}
		if servable <= 0 {
			return 0
		}
	}
	return servable
}

// ReadyAt reports the worst-case wait until cost tokens are immediately
// available at every hard node (the root and any non-borrowable node) on
// the leaf-to-root path.
func (t *Tree) ReadyAt(leafID string, cost float64) (time.Duration, error) {
	path, err := t.pathToRoot(leafID)
	if err != nil {
		return 0, err
	}
	var worst time.Duration
	for _, n := range path {
		hard := n.parent == nil || !n.cfg.Borrowable
		if !hard {
			continue
		}
		if w := n.bucket.WaitFor(cost); w > worst {
			worst = w
		}
	}
	return worst, nil
}

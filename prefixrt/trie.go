package prefixrt

import "time"

// node is an immutable Patricia (compressed binary trie) node.
//
// Every node stores the absolute prefix it represents: key holds the prefix
// bits (zero beyond bit) and bit is the prefix length in bits. The compressed
// edge from a node's parent is implicit: it spans the bits in
// (parent.bit, node.bit]. Because nodes are never mutated after publication
// and updates allocate fresh nodes along the changed path (copy-on-write),
// readers may traverse any published root without locks.
type node struct {
	bit   int
	key   Addr
	route *Route
	left  *node
	right *node
}

func cloneNode(n *node) *node {
	c := *n
	return &c
}

func truncateKey(key Addr, klen int) Addr {
	return subBits(key, 0, klen)
}

// edgeCommon returns the absolute bit position of the first mismatch between
// key and n.key while scanning n's incoming edge beginning at depth, capped at
// klen. A returned value of n.bit means the whole edge matched.
func edgeCommon(n *node, key Addr, depth, klen int) int {
	limit := n.bit
	if klen < limit {
		limit = klen
	}
	for j := depth; j < limit; j++ {
		if key.bit(j) != n.key.bit(j) {
			return j
		}
	}
	return limit
}

// insert returns a new trie root containing (key/klen -> route). Existing
// nodes are reused; only the touched path is cloned.
func insert(n *node, key Addr, klen int, route *Route, depth int) *node {
	if n == nil {
		return &node{bit: klen, key: truncateKey(key, klen), route: route}
	}

	cpl := edgeCommon(n, key, depth, klen)
	if cpl < n.bit {
		existing := cloneNode(n)
		if cpl == klen {
			// The inserted prefix is shorter and ends on this edge.
			created := &node{bit: klen, key: truncateKey(key, klen), route: route}
			if n.key.bit(klen) == 0 {
				created.left = existing
			} else {
				created.right = existing
			}
			return created
		}
		// The keys diverge inside the edge: insert a branching node.
		parent := &node{bit: cpl, key: truncateKey(key, cpl)}
		created := &node{bit: klen, key: truncateKey(key, klen), route: route}
		if key.bit(cpl) == 0 {
			parent.left = created
			parent.right = existing
		} else {
			parent.left = existing
			parent.right = created
		}
		return parent
	}

	if klen == n.bit {
		replica := cloneNode(n)
		replica.route = route
		return replica
	}

	// klen > n.bit: the edge matched, descend into the appropriate child.
	replica := cloneNode(n)
	if key.bit(n.bit) == 0 {
		replica.left = insert(n.left, key, klen, route, n.bit)
	} else {
		replica.right = insert(n.right, key, klen, route, n.bit)
	}
	return replica
}

// remove returns a new trie root with the route for key/klen deleted.
func remove(n *node, key Addr, klen, depth int) *node {
	if n == nil {
		return nil
	}
	cpl := edgeCommon(n, key, depth, klen)
	if cpl < n.bit {
		return n
	}
	if klen == n.bit {
		replica := cloneNode(n)
		replica.route = nil
		return compress(replica)
	}

	replica := cloneNode(n)
	if key.bit(n.bit) == 0 {
		replica.left = remove(n.left, key, klen, n.bit)
	} else {
		replica.right = remove(n.right, key, klen, n.bit)
	}
	return compress(replica)
}

// compress preserves the Patricia invariants: a node without a route must have
// two children, and a leaf must carry a route. After a deletion, empty nodes
// are dropped and unary nodes are merged into their sole surviving child, so
// no node can ever point back into its own edge (which would loop forever).
func compress(n *node) *node {
	if n.route != nil {
		return n
	}
	if n.left == nil && n.right == nil {
		return nil
	}
	if n.left != nil && n.right != nil {
		return n
	}
	survivor := n.left
	if survivor == nil {
		survivor = n.right
	}
	return survivor
}

// exactGet returns the route for the exact prefix key/klen, or nil.
func exactGet(n *node, key Addr, klen, depth int) *Route {
	if n == nil {
		return nil
	}
	cpl := edgeCommon(n, key, depth, klen)
	if cpl < n.bit {
		return nil
	}
	if klen == n.bit {
		return n.route
	}
	if key.bit(n.bit) == 0 {
		return exactGet(n.left, key, klen, n.bit)
	}
	return exactGet(n.right, key, klen, n.bit)
}

// longestPrefix returns the best (longest, non-expired) route matching addr.
func longestPrefix(n *node, addr Addr, nowNs int64) *Route {
	var best *Route
	depth := 0
	for n != nil {
		limit := n.bit
		matched := true
		for j := depth; j < limit; j++ {
			if addr.bit(j) != n.key.bit(j) {
				matched = false
				break
			}
		}
		if !matched {
			return best
		}
		if n.route != nil && (n.route.ExpiresAt == 0 || n.route.ExpiresAt > nowNs) {
			best = n.route
		}
		if n.bit == len(addr)*8 {
			return best
		}
		depth = n.bit
		if addr.bit(n.bit) == 0 {
			n = n.left
		} else {
			n = n.right
		}
	}
	return best
}

// walk invokes fn for every stored route in prefix order.
func walk(n *node, fn func(*Route)) {
	if n == nil {
		return
	}
	if n.route != nil {
		fn(n.route)
	}
	walk(n.left, fn)
	walk(n.right, fn)
}

// switchNextHop replaces NextHop on every route whose current NextHop equals
// oldHop, returning the new root and the number of routes changed.
func switchNextHop(n *node, oldHop, newHop string) (*node, int) {
	if n == nil {
		return nil, 0
	}
	replica := cloneNode(n)
	changed := 0
	if replica.route != nil && replica.route.NextHop == oldHop {
		r := *replica.route
		r.NextHop = newHop
		replica.route = &r
		changed++
	}
	var lc, rc int
	replica.left, lc = switchNextHop(n.left, oldHop, newHop)
	replica.right, rc = switchNextHop(n.right, oldHop, newHop)
	return replica, changed + lc + rc
}

func alive(r *Route, now time.Time) bool {
	return r.ExpiresAt == 0 || r.ExpiresAt > now.UnixNano()
}

package wtinylfu

// segment identifies which LRU chain a node currently belongs to.
type segment uint8

const (
	segNone segment = iota
	segWindow
	segProbation
	segProtected
)

// node is a single cache entry embedded in one of the three LRU chains.
type node[K comparable, V any] struct {
	key      K
	val      V
	hash     uint64
	weight   int64
	expireAt int64 // unix nano; zero means no expiry
	seg      segment
	prev     *node[K, V]
	next     *node[K, V]
}

// bucket is a generic intrusive doubly linked LRU chain with a root sentinel.
// The front is the most-recently-used position, the back is the LRU position.
type bucket[K comparable, V any] struct {
	root   node[K, V]
	n      int
	weight int64
}

func (l *bucket[K, V]) init() {
	l.root.prev = &l.root
	l.root.next = &l.root
}

func (l *bucket[K, V]) pushFront(n *node[K, V]) {
	n.prev = &l.root
	n.next = l.root.next
	l.root.next.prev = n
	l.root.next = n
	l.n++
	l.weight += n.weight
}

func (l *bucket[K, V]) remove(n *node[K, V]) {
	n.prev.next = n.next
	n.next.prev = n.prev
	n.prev = nil
	n.next = nil
	l.n--
	l.weight -= n.weight
}

func (l *bucket[K, V]) moveFront(n *node[K, V]) {
	if l.root.next == n {
		return
	}
	n.prev.next = n.next
	n.next.prev = n.prev
	n.prev = &l.root
	n.next = l.root.next
	l.root.next.prev = n
	l.root.next = n
}

func (l *bucket[K, V]) front() *node[K, V] {
	if l.root.next == &l.root {
		return nil
	}
	return l.root.next
}

func (l *bucket[K, V]) back() *node[K, V] {
	if l.root.prev == &l.root {
		return nil
	}
	return l.root.prev
}

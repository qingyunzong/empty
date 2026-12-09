package intervallock

type indexNode struct {
	lock     *Lock
	priority uint64
	left     *indexNode
	right    *indexNode
	minLow   Bound
	maxHigh  Bound
}

type intervalIndex struct {
	root *indexNode
}

func newIntervalIndex() *intervalIndex {
	return &intervalIndex{}
}

func indexPriority(id uint64) uint64 {
	x := id + 0x9e3779b97f4a7c15
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9
	x = (x ^ (x >> 27)) * 0x94d049bb133111eb
	return x ^ (x >> 31)
}

func newIndexNode(lock *Lock) *indexNode {
	node := &indexNode{lock: lock, priority: indexPriority(lock.ID)}
	node.refresh()
	return node
}

func (n *indexNode) refresh() {
	n.minLow = n.lock.Range.Low
	n.maxHigh = n.lock.Range.High
	if n.left != nil {
		n.minLow = minLowBound(n.left.minLow, n.minLow)
		n.maxHigh = maxHighBound(n.left.maxHigh, n.maxHigh)
	}
	if n.right != nil {
		n.minLow = minLowBound(n.minLow, n.right.minLow)
		n.maxHigh = maxHighBound(n.maxHigh, n.right.maxHigh)
	}
}

func compareLockSort(a, b *Lock) int {
	if c := CompareRange(a.Range, b.Range); c != 0 {
		return c
	}
	switch {
	case a.ID < b.ID:
		return -1
	case a.ID > b.ID:
		return 1
	default:
		return 0
	}
}

func rotateRight(root *indexNode) *indexNode {
	child := root.left
	root.left = child.right
	child.right = root
	root.refresh()
	child.refresh()
	return child
}

func rotateLeft(root *indexNode) *indexNode {
	child := root.right
	root.right = child.left
	child.left = root
	root.refresh()
	child.refresh()
	return child
}

func insertIndexNode(root, node *indexNode) *indexNode {
	if root == nil {
		return node
	}
	if compareLockSort(node.lock, root.lock) < 0 {
		root.left = insertIndexNode(root.left, node)
		if root.left.priority > root.priority {
			root = rotateRight(root)
		}
	} else {
		root.right = insertIndexNode(root.right, node)
		if root.right.priority > root.priority {
			root = rotateLeft(root)
		}
	}
	root.refresh()
	return root
}

func mergeIndexNodes(left, right *indexNode) *indexNode {
	if left == nil {
		return right
	}
	if right == nil {
		return left
	}
	if left.priority > right.priority {
		left.right = mergeIndexNodes(left.right, right)
		left.refresh()
		return left
	}
	right.left = mergeIndexNodes(left, right.left)
	right.refresh()
	return right
}

func removeIndexNode(root *indexNode, lock *Lock) *indexNode {
	if root == nil {
		return nil
	}
	cmp := compareLockSort(lock, root.lock)
	switch {
	case cmp < 0:
		root.left = removeIndexNode(root.left, lock)
	case cmp > 0:
		root.right = removeIndexNode(root.right, lock)
	default:
		return mergeIndexNodes(root.left, root.right)
	}
	root.refresh()
	return root
}

func (idx *intervalIndex) insert(lock *Lock) {
	idx.root = insertIndexNode(idx.root, newIndexNode(lock))
}

func (idx *intervalIndex) remove(lock *Lock) {
	idx.root = removeIndexNode(idx.root, lock)
}

func (idx *intervalIndex) query(rangeValue Range, visit func(*Lock)) {
	idx.root.query(rangeValue, visit)
}

func (n *indexNode) query(rangeValue Range, visit func(*Lock)) {
	if n == nil {
		return
	}
	if upperBeforeLower(n.maxHigh, rangeValue.Low) {
		return
	}
	if upperBeforeLower(rangeValue.High, n.minLow) {
		return
	}
	if n.lock.Range.Overlaps(rangeValue) {
		visit(n.lock)
	}
	n.left.query(rangeValue, visit)
	n.right.query(rangeValue, visit)
}

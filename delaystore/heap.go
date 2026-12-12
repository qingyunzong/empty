package delaystore

// entry is the in-memory index node for a single scheduled task.
type entry struct {
	id        string
	due       int64 // unix nanoseconds
	payload   []byte
	cancelled bool // lazy deletion marker, skipped when popped from the heap
}

// taskHeap is a min-heap ordered by absolute due time. Scanning for due
// tasks only touches expired heads, so advance cost is O(expired), not O(n).
type taskHeap []*entry

func (h taskHeap) Len() int           { return len(h) }
func (h taskHeap) Less(i, j int) bool { return h[i].due < h[j].due }
func (h taskHeap) Swap(i, j int)      { h[i], h[j] = h[j], h[i] }

func (h *taskHeap) Push(x any) {
	*h = append(*h, x.(*entry))
}

func (h *taskHeap) Pop() any {
	old := *h
	n := len(old)
	e := old[n-1]
	old[n-1] = nil
	*h = old[:n-1]
	return e
}

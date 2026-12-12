package tracebatch

import "fmt"

type dsuNode struct {
	parent uint64
	rank   uint8
	isSpan bool
}

// graphValidator checks duplicate span IDs, timestamp order and parent cycles.
//
// The parent relation is a functional directed graph: every span has at most
// one parent edge and span IDs are unique. A disjoint-set union over edge
// endpoints detects the moment an edge closes an undirected cycle; in this
// graph shape every such cycle is a directed parent cycle.
type graphValidator struct {
	nodes map[uint64]dsuNode
}

func newGraphValidator(expectedSpans int) *graphValidator {
	return &graphValidator{
		nodes: make(map[uint64]dsuNode, expectedSpans),
	}
}

// ValidateBatch validates a fully decoded batch without retaining the decoder.
func ValidateBatch(batch *Batch) error {
	if batch == nil {
		return decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "batch", "nil batch")
	}
	validator := newGraphValidator(len(batch.Spans))
	for index := range batch.Spans {
		if err := validator.observe(index, -1, batch.Spans[index]); err != nil {
			return err
		}
	}
	return nil
}

func (v *graphValidator) observe(index int, offset int64, span Span) error {
	id := uint64(span.SpanID)
	node, exists := v.nodes[id]
	if exists && node.isSpan {
		return decodeError(
			ErrDuplicateSpanID, CodeDuplicateSpanID, offset, index, "span.span_id",
			fmt.Sprintf("span ID %016x appears more than once", id),
		)
	}

	v.ensure(id)
	node = v.nodes[id]
	node.isSpan = true
	v.nodes[id] = node

	if span.EndTime < span.StartTime {
		return decodeError(
			ErrTimestampInversion, CodeTimestampInversion, offset, index, "span.end_time",
			fmt.Sprintf("end time %d is earlier than start time %d", span.EndTime, span.StartTime),
		)
	}

	parent := uint64(span.ParentSpanID)
	if parent == 0 {
		return nil
	}

	v.ensure(parent)
	idRoot := v.find(id)
	parentRoot := v.find(parent)
	if idRoot == parentRoot {
		return decodeError(
			ErrParentCycle, CodeParentCycle, offset, index, "span.parent_span_id",
			fmt.Sprintf("parent reference %016x closes a cycle from span %016x", parent, id),
		)
	}
	v.union(idRoot, parentRoot)
	return nil
}

func (v *graphValidator) ensure(id uint64) {
	if _, exists := v.nodes[id]; !exists {
		v.nodes[id] = dsuNode{parent: id}
	}
}

func (v *graphValidator) find(id uint64) uint64 {
	root := id
	for v.nodes[root].parent != root {
		root = v.nodes[root].parent
	}

	current := id
	for v.nodes[current].parent != current {
		node := v.nodes[current]
		next := node.parent
		node.parent = root
		v.nodes[current] = node
		current = next
	}
	return root
}

func (v *graphValidator) union(left, right uint64) {
	leftNode := v.nodes[left]
	rightNode := v.nodes[right]
	leftRank := leftNode.rank
	rightRank := rightNode.rank

	if leftRank < rightRank {
		leftNode.parent = right
		v.nodes[left] = leftNode
		return
	}

	if leftRank == rightRank {
		leftNode.rank++
	}
	rightNode.parent = left
	v.nodes[right] = rightNode
	v.nodes[left] = leftNode
}

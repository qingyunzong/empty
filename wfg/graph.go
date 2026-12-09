// Package wfg implements a generic wait-for graph with directed-cycle
// detection.
//
// A wait-for graph has one node per transaction (or goroutine) and a directed
// edge T -> H whenever T is blocked waiting for a lock held by H. A directed
// cycle is exactly a deadlock: every participant waits for the next one and
// none can make progress.
//
// Graph values are not safe for concurrent use; callers (for example the lock
// manager) hold their own synchronization while building and querying it.
package wfg

import "sort"

// ID is a node identifier, normally a transaction id.
type ID string

// Graph is a directed adjacency graph. The zero value is ready to use.
type Graph struct {
	adj map[ID]map[ID]struct{}
}

// New returns an empty graph.
func New() *Graph {
	return &Graph{adj: make(map[ID]map[ID]struct{})}
}

// AddEdge adds the directed edge from -> to. Nodes are created implicitly.
// It reports whether the edge was newly added.
func (g *Graph) AddEdge(from, to ID) bool {
	if g.adj == nil {
		g.adj = make(map[ID]map[ID]struct{})
	}
	edges, ok := g.adj[from]
	if !ok {
		edges = make(map[ID]struct{})
		g.adj[from] = edges
	}
	if _, exists := edges[to]; exists {
		return false
	}
	edges[to] = struct{}{}
	return true
}

// DeleteEdge removes the edge from -> to. It is a no-op when absent.
func (g *Graph) DeleteEdge(from, to ID) {
	if edges, ok := g.adj[from]; ok {
		delete(edges, to)
		if len(edges) == 0 {
			delete(g.adj, from)
		}
	}
}

// DeleteNode removes a node and every edge incident to it.
func (g *Graph) DeleteNode(node ID) {
	delete(g.adj, node)
	for _, edges := range g.adj {
		delete(edges, node)
	}
}

// Adjacency returns a snapshot of the graph with edge slices sorted for
// deterministic traversal.
func (g *Graph) Adjacency() map[ID][]ID {
	out := make(map[ID][]ID, len(g.adj))
	for from, edges := range g.adj {
		ids := make([]ID, 0, len(edges))
		for to := range edges {
			ids = append(ids, to)
		}
		sort.Slice(ids, func(i, j int) bool { return ids[i] < ids[j] })
		out[from] = ids
	}
	return out
}

// Cycle returns one directed cycle as a list of distinct nodes
// [c0, c1, ..., ck-1] such that edges c_i -> c_{i+1} and c_{k-1} -> c0
// exist. It returns nil when the graph is acyclic.
func (g *Graph) Cycle() []ID {
	return DetectCycle(g.Adjacency())
}

// HasCycle reports whether the graph contains a directed cycle.
func (g *Graph) HasCycle() bool {
	return g.Cycle() != nil
}

const (
	colorWhite uint8 = 0
	colorGray  uint8 = 1
	colorBlack uint8 = 2
)

// DetectCycle runs depth-first search over adjacency and returns a cycle in
// edge order. Node iteration is sorted so the result is stable for a given
// adjacency map; edge order follows the supplied slices. If adjacency edge
// slices are unsorted the chosen cycle may vary between maps with the same
// topology, but the returned cycle is always valid.
func DetectCycle(adj map[ID][]ID) []ID {
	color := make(map[ID]uint8, len(adj))
	stack := make([]ID, 0, 8)
	var cycle []ID

	var dfs func(node ID) bool
	dfs = func(node ID) bool {
		color[node] = colorGray
		stack = append(stack, node)

		for _, next := range adj[node] {
			switch color[next] {
			case colorGray:
				start := indexOf(stack, next)
				found := make([]ID, len(stack)-start)
				copy(found, stack[start:])
				cycle = found
				return true
			case colorWhite:
				if dfs(next) {
					return true
				}
			}
		}

		stack = stack[:len(stack)-1]
		color[node] = colorBlack
		return false
	}

	nodes := make([]ID, 0, len(adj))
	for node := range adj {
		nodes = append(nodes, node)
	}
	sort.Slice(nodes, func(i, j int) bool { return nodes[i] < nodes[j] })

	for _, node := range nodes {
		if color[node] == colorWhite && dfs(node) {
			return cycle
		}
	}
	return nil
}

func indexOf(xs []ID, target ID) int {
	for i, x := range xs {
		if x == target {
			return i
		}
	}
	return -1
}

package chaosguard

import (
	"errors"
	"fmt"
	"sort"
)

// TargetKind identifies the type of a fault-injection target.
type TargetKind int

const (
	// TargetNode faults every instance of a single service node.
	TargetNode TargetKind = iota + 1
	// TargetAvailabilityZone faults every node instance inside one AZ.
	TargetAvailabilityZone
	// TargetEdge faults the dependency connection from NodeID toward EdgeTo.
	TargetEdge
)

// Target is a single fault-injection target. Edge targets additionally use
// EdgeTo, optionally narrowed to EdgeID when several edges share an endpoint.
type Target struct {
	Kind   TargetKind
	NodeID string
	EdgeTo string
	EdgeID string
}

// Node is a service vertex annotated with its availability zone, instance
// count and the fraction of external entry traffic it terminates.
type Node struct {
	ID           string
	AZ           string
	Instances    int
	IngressShare float64
}

// Edge is a directed dependency From -> To carrying a call-probability
// weight in [0,1].
type Edge struct {
	ID     string
	From   string
	To     string
	Weight float64
}

// Topology is an immutable, validated directed dependency graph.
type Topology struct {
	nodes     map[string]Node
	azOf      map[string]string
	edges     []Edge
	edgeByID  map[string]Edge
	out       map[string][]Edge
	in        map[string][]Edge
	nodeIDs   []string
	totalInst int
}

// NewTopology validates and constructs a Topology. Weights must stay within
// [0,1], node references must resolve and node/edge identifiers must be unique.
func NewTopology(nodes []Node, edges []Edge) (*Topology, error) {
	t := &Topology{
		nodes:    make(map[string]Node),
		azOf:     make(map[string]string),
		edgeByID: make(map[string]Edge),
		out:      make(map[string][]Edge),
		in:       make(map[string][]Edge),
	}
	for _, n := range nodes {
		if n.ID == "" {
			return nil, errors.New("chaosguard: node id must not be empty")
		}
		if _, exists := t.nodes[n.ID]; exists {
			return nil, fmt.Errorf("chaosguard: duplicate node id %q", n.ID)
		}
		if n.Instances < 0 {
			return nil, fmt.Errorf("chaosguard: node %q has negative instance count", n.ID)
		}
		if n.IngressShare < 0 || n.IngressShare > 1 {
			return nil, fmt.Errorf("chaosguard: node %q ingress share out of range [0,1]", n.ID)
		}
		t.nodes[n.ID] = n
		t.azOf[n.ID] = n.AZ
		t.nodeIDs = append(t.nodeIDs, n.ID)
		t.totalInst += n.Instances
	}
	sort.Strings(t.nodeIDs)

	seenEdgeID := map[string]bool{}
	seenPair := map[string]bool{}
	for _, e := range edges {
		if e.ID == "" {
			return nil, errors.New("chaosguard: edge id must not be empty")
		}
		if seenEdgeID[e.ID] {
			return nil, fmt.Errorf("chaosguard: duplicate edge id %q", e.ID)
		}
		if _, ok := t.nodes[e.From]; !ok {
			return nil, fmt.Errorf("chaosguard: edge %q references unknown source %q", e.ID, e.From)
		}
		if _, ok := t.nodes[e.To]; !ok {
			return nil, fmt.Errorf("chaosguard: edge %q references unknown target %q", e.ID, e.To)
		}
		if e.Weight < 0 || e.Weight > 1 {
			return nil, fmt.Errorf("chaosguard: edge %q weight out of range [0,1]", e.ID)
		}
		pair := e.From + "\x00" + e.To
		if seenPair[pair] {
			return nil, fmt.Errorf("chaosguard: parallel edges between %q and %q are not supported", e.From, e.To)
		}
		seenEdgeID[e.ID] = true
		seenPair[pair] = true
		t.edges = append(t.edges, e)
		t.edgeByID[e.ID] = e
		t.out[e.From] = append(t.out[e.From], e)
		t.in[e.To] = append(t.in[e.To], e)
	}
	sort.Slice(t.edges, func(i, j int) bool {
		if t.edges[i].From != t.edges[j].From {
			return t.edges[i].From < t.edges[j].From
		}
		if t.edges[i].To != t.edges[j].To {
			return t.edges[i].To < t.edges[j].To
		}
		return t.edges[i].ID < t.edges[j].ID
	})
	for from := range t.out {
		sort.Slice(t.out[from], func(i, j int) bool { return t.out[from][i].To < t.out[from][j].To })
	}
	for to := range t.in {
		sort.Slice(t.in[to], func(i, j int) bool { return t.in[to][i].From < t.in[to][j].From })
	}
	return t, nil
}

// Nodes returns all nodes in stable identifier order.
func (t *Topology) Nodes() []Node {
	out := make([]Node, 0, len(t.nodeIDs))
	for _, id := range t.nodeIDs {
		out = append(out, t.nodes[id])
	}
	return out
}

// Edges returns all edges in stable source/destination order.
func (t *Topology) Edges() []Edge {
	out := make([]Edge, len(t.edges))
	copy(out, t.edges)
	return out
}

// TotalInstances returns the sum of instance counts across every node.
func (t *Topology) TotalInstances() int { return t.totalInst }

func (t *Topology) findEdge(target Target) (Edge, bool) {
	if target.EdgeID != "" {
		e, ok := t.edgeByID[target.EdgeID]
		return e, ok
	}
	for _, e := range t.out[target.NodeID] {
		if e.To == target.EdgeTo {
			return e, true
		}
	}
	return Edge{}, false
}

// BlastRadius is the deterministic upstream-propagated impact surface of a
// target set. All ratios use the closed interval [0,1].
type BlastRadius struct {
	Targets           []Target
	AffectedNodes     []string
	AffectedAZs       []string
	AffectedInstances int
	TotalInstances    int
	InstanceRatio     float64
	CrossAZCount      int
	TrafficRatio      float64
}

// BlastRadius computes the impact surface of targets. Faults propagate along
// reversed dependency edges: a failure in a callee compromises every caller
// that can reach it, transitively.
func (t *Topology) BlastRadius(targets []Target) (BlastRadius, error) {
	seedNodes := make(map[string]bool)
	affected := make(map[string]bool)
	faultEdges := make(map[string]bool)

	for _, target := range targets {
		switch target.Kind {
		case TargetNode:
			n, ok := t.nodes[target.NodeID]
			if !ok {
				return BlastRadius{}, fmt.Errorf("chaosguard: unknown node target %q", target.NodeID)
			}
			seedNodes[n.ID] = true
			affected[n.ID] = true
		case TargetAvailabilityZone:
			matched := false
			for _, id := range t.nodeIDs {
				if t.nodes[id].AZ == target.NodeID {
					seedNodes[id] = true
					affected[id] = true
					matched = true
				}
			}
			if !matched {
				return BlastRadius{}, fmt.Errorf("chaosguard: unknown availability zone target %q", target.NodeID)
			}
		case TargetEdge:
			e, ok := t.findEdge(target)
			if !ok {
				return BlastRadius{}, fmt.Errorf("chaosguard: unknown edge target from %q to %q", target.NodeID, target.EdgeTo)
			}
			faultEdges[e.ID] = true
			seedNodes[e.To] = true
			affected[e.To] = true
		default:
			return BlastRadius{}, fmt.Errorf("chaosguard: unknown target kind %d", target.Kind)
		}
	}

	// Upstream flood: any node that can reach an affected node through a
	// dependency path becomes affected itself. Faulted edges are followed
	// explicitly so edge-only faults still propagate to their callers.
	queue := make([]string, 0, len(affected))
	for id := range affected {
		queue = append(queue, id)
	}
	for len(queue) > 0 {
		cur := queue[0]
		queue = queue[1:]
		for _, e := range t.in[cur] {
			reachable := affected[cur] || faultEdges[e.ID]
			if reachable && !affected[e.From] {
				affected[e.From] = true
				queue = append(queue, e.From)
			}
		}
	}

	nodeList := make([]string, 0, len(affected))
	azSet := make(map[string]bool)
	affectedInstances := 0
	for id := range affected {
		nodeList = append(nodeList, id)
		n := t.nodes[id]
		if n.AZ != "" {
			azSet[n.AZ] = true
		}
		affectedInstances += n.Instances
	}
	sort.Strings(nodeList)
	azList := make([]string, 0, len(azSet))
	for az := range azSet {
		azList = append(azList, az)
	}
	sort.Strings(azList)

	instanceRatio := 0.0
	if t.totalInst > 0 {
		instanceRatio = float64(affectedInstances) / float64(t.totalInst)
	}
	trafficRatio := t.computeTrafficRatio(seedNodes, faultEdges)

	copied := make([]Target, len(targets))
	copy(copied, targets)
	return BlastRadius{
		Targets:           copied,
		AffectedNodes:     nodeList,
		AffectedAZs:       azList,
		AffectedInstances: affectedInstances,
		TotalInstances:    t.totalInst,
		InstanceRatio:     instanceRatio,
		CrossAZCount:      len(azList),
		TrafficRatio:      trafficRatio,
	}, nil
}

// computeTrafficRatio sums, over every entry node, the ingress share
// multiplied by the probability that a request starting there traverses a
// faulted edge or reaches a direct fault-seed node. Flooded-only callers are
// counted through the path probability rather than treated as fully faulted.
// The DFS memoizes by (node, on-path set) so dependency cycles terminate
// deterministically.
func (t *Topology) computeTrafficRatio(seedNodes map[string]bool, faultEdges map[string]bool) float64 {
	type memoKey struct {
		node string
		path string
	}
	memo := make(map[memoKey]float64)

	var visit func(node string, onPath map[string]bool) float64
	visit = func(node string, onPath map[string]bool) float64 {
		if onPath[node] {
			return 0
		}
		key := memoKey{node: node, path: sortedPathKey(onPath)}
		if cached, ok := memo[key]; ok {
			return cached
		}
		onPath[node] = true
		result := 0.0
		if seedNodes[node] {
			result = 1
		} else {
			for _, e := range t.out[node] {
				if faultEdges[e.ID] {
					result += e.Weight
					continue
				}
				result += e.Weight * visit(e.To, onPath)
			}
			if result > 1 {
				result = 1
			}
		}
		onPath[node] = false
		memo[key] = result
		return result
	}

	total := 0.0
	for _, id := range t.nodeIDs {
		n := t.nodes[id]
		if n.IngressShare > 0 {
			total += n.IngressShare * visit(id, make(map[string]bool))
		}
	}
	if total > 1 {
		total = 1
	}
	return total
}

func sortedPathKey(onPath map[string]bool) string {
	ids := make([]string, 0, len(onPath))
	for id := range onPath {
		ids = append(ids, id)
	}
	sort.Strings(ids)
	key := ""
	for _, id := range ids {
		key += id + "\x00"
	}
	return key
}
